// SPDX-License-Identifier: GPL-2.0-or-later
#include "scheduler.h"

#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusReply>
#include <QDBusServiceWatcher>
#include <QDBusVariant>
#include <QDateTime>
#include <QDir>
#include <QLoggingCategory>
#include <QSettings>

#include <algorithm>

using namespace Qt::StringLiterals;

Q_LOGGING_CATEGORY(lcWindow, "moblix.maintenance", QtInfoMsg)

namespace
{
const auto Service = u"org.moblix.Maintenance1"_s;
const auto ManagerPath = u"/org/moblix/Maintenance1"_s;
const auto WakeupPath = u"/org/moblix/Maintenance1/wakeup"_s;
const auto RegistrationInterface = u"org.moblix.Maintenance1.Registration"_s;

const auto PowerDevilService = u"org.kde.Solid.PowerManagement"_s;
const auto PowerDevilPath = u"/org/kde/Solid/PowerManagement"_s;
const auto PowerDevilInterface = u"org.kde.Solid.PowerManagement"_s;

const auto LogindService = u"org.freedesktop.login1"_s;
const auto LogindPath = u"/org/freedesktop/login1"_s;
const auto LogindInterface = u"org.freedesktop.login1.Manager"_s;

const auto NmService = u"org.freedesktop.NetworkManager"_s;
const auto NmPath = u"/org/freedesktop/NetworkManager"_s;
const auto NmInterface = u"org.freedesktop.NetworkManager"_s;
const auto PropertiesInterface = u"org.freedesktop.DBus.Properties"_s;

// NM_STATE_CONNECTED_SITE: a connection with a default route may still lack connectivity
constexpr uint NmStateConnectedSite = 60;
// NM_ACTIVE_CONNECTION_STATE_ACTIVATED
constexpr uint NmActiveActivated = 2;
// registrations ask for at least this interval (seconds)
constexpr uint MinInterval = 10;
// after a resume, wait this long for the callback of our own wakeup before running a window early
constexpr int ResumeSettleMs = 2000;
// the fallback timer fires after PowerDevil's wakeup, so that the callback takes the window
constexpr qint64 TimerLagMs = 2000;

qint64 now()
{
    return QDateTime::currentMSecsSinceEpoch();
}

QString when(qint64 ms)
{
    return QDateTime::fromMSecsSinceEpoch(ms).toString(u"HH:mm:ss"_s);
}

QVariant dbusProperty(const QDBusConnection &bus, const QString &service, const QString &path, const QString &interface,
                  const QString &name)
{
    auto msg = QDBusMessage::createMethodCall(service, path, PropertiesInterface, u"Get"_s);
    msg << interface << name;
    const QDBusReply<QDBusVariant> reply = bus.call(msg, QDBus::Block, 2000);
    return reply.isValid() ? reply.value().variant() : QVariant();
}
}

Config Config::load()
{
    Config config;
    QStringList files{u"/usr/share/moblix-maintenance/moblix-maintenance.conf"_s, u"/etc/moblix-maintenance.conf"_s,
                      QDir::homePath() + u"/.config/moblix-maintenance.conf"_s};
    const QString extra = qEnvironmentVariable("MOBLIX_MAINTENANCE_CONF");
    if (!extra.isEmpty()) {
        files << extra;
    }
    for (const QString &file : std::as_const(files)) {
        if (!QFile::exists(file)) {
            continue;
        }
        QSettings settings(file, QSettings::IniFormat);
        settings.beginGroup(u"windows"_s);
        config.minPeriod = settings.value(u"min-period"_s, config.minPeriod).toUInt();
        config.maxPeriod = settings.value(u"max-period"_s, config.maxPeriod).toUInt();
        config.budgetMs = settings.value(u"budget"_s, config.budgetMs / 1000).toUInt() * 1000;
        config.networkWaitMs = settings.value(u"network-wait"_s, config.networkWaitMs / 1000).toUInt() * 1000;
        config.earlyShare = settings.value(u"early-share"_s, config.earlyShare).toDouble();
    }
    config.minPeriod = std::max(config.minPeriod, MinInterval);
    config.maxPeriod = std::max(config.maxPeriod, config.minPeriod);
    config.budgetMs = std::clamp(config.budgetMs, 1000u, 25000u);
    config.earlyShare = std::clamp(config.earlyShare, 0.0, 0.5);
    return config;
}

Registration::Registration(Scheduler *scheduler, uint id, const QString &owner, const QString &appId, uint interval,
                           uint flags)
    : QObject(scheduler)
    , m_scheduler(scheduler)
    , m_id(id)
    , m_owner(owner)
    , m_appId(appId)
    , m_interval(std::max(interval, MinInterval))
    , m_flags(flags)
{
}

QString Registration::path() const
{
    return ManagerPath + u"/registration/"_s + QString::number(m_id);
}

bool Registration::fromOwner()
{
    if (!calledFromDBus() || message().service() == m_owner) {
        return true;
    }
    sendErrorReply(QDBusError::AccessDenied, u"Only the owner may use this registration"_s);
    return false;
}

void Registration::Done(uint window)
{
    if (fromOwner()) {
        m_scheduler->done(this, window);
    }
}

void Registration::SetInterval(uint interval)
{
    if (fromOwner()) {
        m_interval = std::max(interval, MinInterval);
        m_scheduler->intervalChanged(this);
    }
}

void Registration::Unregister()
{
    if (fromOwner()) {
        m_scheduler->unregister(this);
    }
}

WakeupReceiver::WakeupReceiver(Scheduler *scheduler)
    : QObject(scheduler)
    , m_scheduler(scheduler)
{
}

void WakeupReceiver::wakeupCallback(int cookie)
{
    m_scheduler->ownWakeup(cookie);
}

Scheduler::Scheduler(const Config &config, QObject *parent)
    : QObject(parent)
    , m_config(config)
    , m_session(QDBusConnection::sessionBus())
    , m_system(QDBusConnection::systemBus())
    , m_watcher(new QDBusServiceWatcher(this))
{
    m_watcher->setConnection(m_session);
    m_watcher->setWatchMode(QDBusServiceWatcher::WatchForUnregistration);
    connect(m_watcher, &QDBusServiceWatcher::serviceUnregistered, this, &Scheduler::onOwnerGone);

    m_timer.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, [this] {
        if (m_nextAt && now() + TimerLagMs >= m_nextAt) {
            runWindow(Trigger::Timer);
        } else {
            armTimer();
        }
    });
    m_budgetTimer.setSingleShot(true);
    connect(&m_budgetTimer, &QTimer::timeout, this, [this] {
        endWindow("budget used up");
    });
    m_networkTimer.setSingleShot(true);
    connect(&m_networkTimer, &QTimer::timeout, this, [this] {
        if (m_waitingForNetwork) {
            qCInfo(lcWindow) << "window" << m_window << "no network after" << m_config.networkWaitMs << "ms";
            startRuns();
        }
    });
    m_resumeTimer.setSingleShot(true);
    m_resumeTimer.setInterval(ResumeSettleMs);
    connect(&m_resumeTimer, &QTimer::timeout, this, [this] {
        const qint64 early = qint64(m_config.earlyShare * period() * 1000);
        if (!m_windowOpen && m_nextAt && m_nextAt - now() <= early) {
            runWindow(Trigger::Early);
        }
    });
}

bool Scheduler::start()
{
    if (!m_session.registerObject(ManagerPath, this, QDBusConnection::ExportScriptableSlots | QDBusConnection::ExportAllProperties)
        || !m_session.registerObject(WakeupPath, new WakeupReceiver(this), QDBusConnection::ExportScriptableSlots)) {
        qCCritical(lcWindow) << "cannot export the objects";
        return false;
    }
    if (!m_session.registerService(Service)) {
        qCCritical(lcWindow) << "cannot own" << Service << m_session.lastError().message();
        return false;
    }
    m_system.connect(LogindService, LogindPath, LogindInterface, u"PrepareForSleep"_s, this, SLOT(onPrepareForSleep(bool)));
    m_system.connect(NmService, NmPath, NmInterface, u"StateChanged"_s, this, SLOT(onNetworkStateChanged(uint)));
    qCInfo(lcWindow) << "windows every" << m_config.minPeriod << ".." << m_config.maxPeriod << "s, budget"
                     << m_config.budgetMs << "ms";
    return true;
}

uint Scheduler::period() const
{
    if (m_registrations.isEmpty()) {
        return 0;
    }
    uint shortest = m_config.maxPeriod;
    for (const Registration *registration : m_registrations) {
        shortest = std::min(shortest, registration->interval());
    }
    return std::clamp(shortest, m_config.minPeriod, m_config.maxPeriod);
}

qulonglong Scheduler::nextWindow() const
{
    return m_nextAt > 0 ? qulonglong((m_nextAt + 999) / 1000) : 0;
}

QDBusObjectPath Scheduler::Register(const QString &appId, uint interval, uint flags)
{
    const QString owner = calledFromDBus() ? message().service() : QString();
    auto *registration = new Registration(this, m_nextId++, owner, appId, interval, flags);
    registration->lastRun = now();
    if (!m_session.registerObject(registration->path(), registration,
                                  QDBusConnection::ExportScriptableSlots | QDBusConnection::ExportScriptableSignals)) {
        delete registration;
        sendErrorReply(QDBusError::Failed, u"cannot export the registration"_s);
        return {};
    }
    m_registrations.insert(registration->path(), registration);
    if (!owner.isEmpty()) {
        m_watcher->addWatchedService(owner);
    }
    qCInfo(lcWindow) << "registered" << appId << owner << "interval" << registration->interval() << "flags" << flags;
    replan();
    return QDBusObjectPath(registration->path());
}

void Scheduler::unregister(Registration *registration)
{
    qCInfo(lcWindow) << "unregistered" << registration->appId();
    m_registrations.remove(registration->path());
    m_session.unregisterObject(registration->path());
    m_toRun.removeAll(registration);
    const QString owner = registration->owner();
    const bool pending = registration->pendingWindow != 0;
    registration->deleteLater();
    if (!owner.isEmpty() && std::none_of(m_registrations.cbegin(), m_registrations.cend(), [&owner](const Registration *other) {
            return other->owner() == owner;
        })) {
        m_watcher->removeWatchedService(owner);
    }
    if (pending) {
        registration->pendingWindow = 0;
        done(nullptr, m_window);
    }
    if (!m_windowOpen) {
        replan();
    }
}

void Scheduler::onOwnerGone(const QString &service)
{
    const auto registrations = m_registrations.values();
    for (Registration *registration : registrations) {
        if (registration->owner() == service) {
            unregister(registration);
        }
    }
}

void Scheduler::intervalChanged(Registration *registration)
{
    qCInfo(lcWindow) << registration->appId() << "interval" << registration->interval();
    if (!m_windowOpen) {
        replan();
    }
}

// Windows lie on a grid with the period as spacing. A registration is due one (effective) interval after its last
// run; the planned window never lies after the earliest due time, and a window runs every registration that would
// be overdue at the next one, so nobody waits longer than its interval.
void Scheduler::replan()
{
    if (m_registrations.isEmpty()) {
        m_nextAt = 0;
        schedule();
        return;
    }
    const qint64 p = qint64(period()) * 1000;
    qint64 earliest = 0;
    for (const Registration *registration : std::as_const(m_registrations)) {
        const qint64 due = registration->lastRun + std::max(qint64(registration->interval()) * 1000, p);
        earliest = earliest ? std::min(earliest, due) : due;
    }
    const qint64 latest = now() + qint64(m_config.maxPeriod) * 1000;
    m_nextAt = m_nextAt ? std::min(m_nextAt, earliest) : earliest;
    m_nextAt = std::min(m_nextAt, latest);
    schedule();
}

void Scheduler::armTimer()
{
    m_timer.stop();
    if (m_nextAt) {
        m_timer.start(std::max<qint64>(0, m_nextAt + TimerLagMs - now()));
    }
}

void Scheduler::clearCookie()
{
    if (m_cookie) {
        auto clear = QDBusMessage::createMethodCall(PowerDevilService, PowerDevilPath, PowerDevilInterface, u"clearWakeup"_s);
        clear << int(m_cookie);
        m_session.call(clear, QDBus::NoBlock);
        m_cookie = 0;
    }
}

// One wakeup at PowerDevil at a time: the planned window. A request whose reply comes after a newer request is
// dropped again.
void Scheduler::schedule()
{
    armTimer();

    const qulonglong at = nextWindow();
    if (at && at == m_requestedAt && (m_cookie || m_requestPending)) {
        return;
    }
    clearCookie();
    m_requestedAt = at;
    const quint64 request = ++m_request;
    m_requestPending = at != 0;
    if (!at) {
        return;
    }
    auto msg = QDBusMessage::createMethodCall(PowerDevilService, PowerDevilPath, PowerDevilInterface, u"scheduleWakeup"_s);
    msg << Service << QDBusObjectPath(WakeupPath) << at;
    auto *watcher = new QDBusPendingCallWatcher(m_session.asyncCall(msg), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, request](QDBusPendingCallWatcher *watcher) {
        watcher->deleteLater();
        const QDBusPendingReply<uint> reply = *watcher;
        if (request == m_request) {
            m_requestPending = false;
        }
        if (reply.isError()) {
            if (m_powerDevil) {
                qCWarning(lcWindow) << "no wakeup from suspend, PowerDevil:" << reply.error().message();
            }
            m_powerDevil = false;
            if (request == m_request) {
                m_requestedAt = 0;
            }
            return;
        }
        m_powerDevil = true;
        if (request != m_request) {
            auto clear = QDBusMessage::createMethodCall(PowerDevilService, PowerDevilPath, PowerDevilInterface, u"clearWakeup"_s);
            clear << int(reply.value());
            m_session.call(clear, QDBus::NoBlock);
            return;
        }
        m_cookie = reply.value();
        qCInfo(lcWindow) << "next window" << when(m_nextAt) << "period" << period() << "s";
    });
}

void Scheduler::ownWakeup(int cookie)
{
    if (!m_cookie || uint(cookie) != m_cookie) {
        qCDebug(lcWindow) << "stale wakeup" << cookie;
        return;
    }
    m_cookie = 0; // fired, PowerDevil forgot it
    m_requestedAt = 0;
    runWindow(Trigger::OwnWakeup);
}

void Scheduler::runWindow(Trigger trigger)
{
    if (m_windowOpen) {
        if (trigger == Trigger::OwnWakeup) {
            m_windowOwnWakeup = true;
        }
        return;
    }
    if (!m_nextAt) {
        return;
    }
    const qint64 p = qint64(period()) * 1000;
    const qint64 margin = std::min<qint64>(60000, p / 10);
    m_windowNominal = m_nextAt;
    m_windowStart = now();
    m_windowOpen = true;
    m_windowOwnWakeup = trigger == Trigger::OwnWakeup;
    ++m_window;

    m_toRun.clear();
    for (Registration *registration : std::as_const(m_registrations)) {
        const qint64 due = registration->lastRun + std::max(qint64(registration->interval()) * 1000, p);
        if (due < m_windowNominal + p - margin) {
            m_toRun << registration;
        }
    }
    static const char *const names[] = {"own wakeup", "timer", "early"};
    qCInfo(lcWindow) << "window" << m_window << "(" << names[int(trigger)] << ", planned" << when(m_windowNominal)
                     << ")" << m_toRun.size() << "of" << m_registrations.size() << "due";

    // the next window follows on the grid; plan it now, so that it is armed whatever happens in this one
    m_nextAt = m_windowNominal + p;
    schedule();

    if (m_toRun.isEmpty()) {
        endWindow("nothing due");
        return;
    }
    const bool needsNetwork = std::any_of(m_toRun.cbegin(), m_toRun.cend(), [](const Registration *registration) {
        return registration->flags() & FlagNetwork;
    });
    if (needsNetwork && !networkReady()) {
        m_waitingForNetwork = true;
        m_networkTimer.start(int(m_config.networkWaitMs));
        return;
    }
    startRuns();
}

bool Scheduler::networkReady() const
{
    return dbusProperty(m_system, NmService, NmPath, NmInterface, u"State"_s).toUInt() >= NmStateConnectedSite;
}

uint Scheduler::networkState() const
{
    uint state = 0;
    const auto active = qdbus_cast<QList<QDBusObjectPath>>(
        dbusProperty(m_system, NmService, NmPath, NmInterface, u"ActiveConnections"_s).value<QDBusArgument>());
    for (const QDBusObjectPath &path : active) {
        const QString interface = u"org.freedesktop.NetworkManager.Connection.Active"_s;
        if (dbusProperty(m_system, NmService, path.path(), interface, u"State"_s).toUInt() != NmActiveActivated) {
            continue;
        }
        const QString type = dbusProperty(m_system, NmService, path.path(), interface, u"Type"_s).toString();
        if (type == u"gsm"_s || type == u"cdma"_s) {
            state |= NetworkMobile;
        } else if (type == u"802-11-wireless"_s) {
            state |= NetworkWifi;
        } else if (type != u"loopback"_s) {
            state |= NetworkOther;
        }
    }
    return state;
}

void Scheduler::onNetworkStateChanged(uint state)
{
    if (m_waitingForNetwork && state >= NmStateConnectedSite) {
        startRuns();
    }
}

void Scheduler::startRuns()
{
    m_waitingForNetwork = false;
    m_networkTimer.stop();
    if (!m_windowOpen) {
        return;
    }
    const uint network = networkState();
    const qint64 start = now();
    for (Registration *registration : std::as_const(m_toRun)) {
        registration->pendingWindow = m_window;
        registration->lastRun = start;
        sendRun(registration);
    }
    qCInfo(lcWindow) << "window" << m_window << "runs" << m_toRun.size() << "after" << start - m_windowStart
                     << "ms, network" << network;
    m_budgetTimer.start(int(m_config.budgetMs));
    if (m_toRun.isEmpty()) {
        endWindow("nothing due");
    }
}

void Scheduler::sendRun(Registration *registration)
{
    auto msg = QDBusMessage::createTargetedSignal(registration->owner(), registration->path(), RegistrationInterface, u"Run"_s);
    msg << m_window << m_config.budgetMs << networkState();
    m_session.send(msg);
}

void Scheduler::done(Registration *registration, uint window)
{
    if (!m_windowOpen || window != m_window) {
        return;
    }
    if (registration) {
        if (registration->pendingWindow != window) {
            return;
        }
        registration->pendingWindow = 0;
        qCInfo(lcWindow) << "window" << m_window << registration->appId() << "done after" << now() - m_windowStart << "ms";
    }
    const bool open = std::any_of(m_toRun.cbegin(), m_toRun.cend(), [window](const Registration *other) {
        return other->pendingWindow == window;
    });
    if (!open && !m_waitingForNetwork) {
        endWindow("all done");
    }
}

void Scheduler::endWindow(const char *reason)
{
    if (!m_windowOpen) {
        return;
    }
    m_budgetTimer.stop();
    m_networkTimer.stop();
    m_waitingForNetwork = false;
    QStringList late;
    for (Registration *registration : std::as_const(m_toRun)) {
        if (registration->pendingWindow == m_window) {
            late << registration->appId();
            registration->pendingWindow = 0;
        }
    }
    m_toRun.clear();
    m_windowOpen = false;
    qCInfo(lcWindow).noquote() << "window" << m_window << "ends after" << now() - m_windowStart << "ms:" << reason
                               << (late.isEmpty() ? QString() : u"(no answer: "_s + late.join(u", "_s) + u")"_s);
    if (m_windowOwnWakeup) {
        // the window woke the system: PowerDevil lets it sleep again unless the user woke it meanwhile
        m_session.call(QDBusMessage::createMethodCall(PowerDevilService, PowerDevilPath, PowerDevilInterface, u"wakeupHandled"_s),
                       QDBus::NoBlock);
    }
    m_windowOwnWakeup = false;
    replan();
}

void Scheduler::onPrepareForSleep(bool sleeping)
{
    if (sleeping) {
        m_resumeTimer.stop();
        if (m_windowOpen) {
            // the user or PowerDevil suspends during the window: the applications are frozen anyway
            m_windowOwnWakeup = false;
            endWindow("system suspends");
        }
        return;
    }
    // resumed: the monotonic timer stood still; a window near enough runs now unless our own wakeup comes
    armTimer();
    m_resumeTimer.start();
}
