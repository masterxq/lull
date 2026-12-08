// SPDX-License-Identifier: GPL-2.0-or-later
#include "scheduler.h"

#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusReply>
#include <QDBusServiceWatcher>
#include <QDateTime>
#include <QDir>
#include <QLoggingCategory>
#include <QSettings>

#include <algorithm>
#include <ctime>
#include <utility>

using namespace Qt::StringLiterals;

Q_LOGGING_CATEGORY(lcWindow, "lull.windows", QtInfoMsg)

namespace
{
const auto Service = u"io.github.masterxq.Lull1"_s;
const auto ManagerPath = u"/io/github/masterxq/Lull1"_s;
const auto WakeupPath = u"/io/github/masterxq/Lull1/wakeup"_s;
const auto WakesPath = u"/io/github/masterxq/Lull1/wakes"_s;
const auto RegistrationInterface = u"io.github.masterxq.Lull1.Registration"_s;

const auto PowerDevilService = u"org.kde.Solid.PowerManagement"_s;
const auto PowerDevilPath = u"/org/kde/Solid/PowerManagement"_s;
const auto PowerDevilInterface = u"org.kde.Solid.PowerManagement"_s;

const auto LogindService = u"org.freedesktop.login1"_s;
const auto LogindPath = u"/org/freedesktop/login1"_s;
const auto LogindInterface = u"org.freedesktop.login1.Manager"_s;

// registrations ask for at least this interval (seconds)
constexpr uint MinInterval = 10;
// after a resume, wait this long for the callback of our own wakeup before running a window early
constexpr int ResumeSettleMs = 2000;
// a wakeup asked of PowerDevil lies at least this far in the future (seconds)
constexpr qulonglong MinWakeupLeadS = 2;
// the fallback timer fires after PowerDevil's wakeup, so that the callback takes the window
constexpr qint64 TimerLagMs = 2000;
// longest wait for NetworkManager to take a Wi-Fi link down after PrepareForSleep(true)
constexpr int WifiDownWaitMs = 1500;
// the window before the system sleeps ends this long before logind stops waiting for the inhibitor
constexpr qint64 SleepLockMarginMs = 500;
// it needs at least this much time for the applications, else it does not start
constexpr qint64 SwitchMinBudgetMs = 1000;
// after the resume, longest wait for the wake state of the power manager
constexpr int StateWaitMs = 3000;
// applications lull waits for are checked this often
constexpr int WorkPollMs = 250;
// a holder of a delay inhibitor is frozen once it released it, checked this often before the suspend
constexpr int FreezeRetryMs = 100;

quint64 monotonicUs()
{
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return quint64(ts.tv_sec) * 1000000 + quint64(ts.tv_nsec) / 1000;
}

qint64 now()
{
    return QDateTime::currentMSecsSinceEpoch();
}

QString when(qint64 ms)
{
    return QDateTime::fromMSecsSinceEpoch(ms).toString(u"HH:mm:ss"_s);
}
}

Config Config::load()
{
    Config config;
    QStringList files{u"/usr/share/lull/lull.conf"_s, u"/etc/lull.conf"_s,
                      QDir::homePath() + u"/.config/lull.conf"_s};
    const QString extra = qEnvironmentVariable("LULL_CONF");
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
        config.switchBudgetMs = settings.value(u"switch-budget"_s, config.switchBudgetMs / 1000).toUInt() * 1000;
        settings.endGroup();
        settings.beginGroup(u"wifi"_s);
        config.wifiOffWhileDark = settings.value(u"off-while-dark"_s, config.wifiOffWhileDark).toBool();
        settings.endGroup();
        settings.beginGroup(u"apps"_s);
        config.freezeApps = settings.value(u"freeze"_s, config.freezeApps).toBool();
        config.idleMs = uint(settings.value(u"idle"_s, config.idleMs / 1000.0).toDouble() * 1000);
        config.busyLimitMs = settings.value(u"busy-limit"_s, config.busyLimitMs / 1000).toUInt() * 1000;
        config.serviceIdleMs = uint(settings.value(u"service-idle"_s, config.serviceIdleMs / 1000.0).toDouble() * 1000);
        config.packetWaitMs = uint(settings.value(u"packet-wait"_s, config.packetWaitMs / 1000.0).toDouble() * 1000);
        settings.endGroup();
        // <application id>=always | packets | <window interval in seconds> | no
        settings.beginGroup(u"allow"_s);
        const QStringList ids = settings.childKeys();
        for (const QString &id : ids) {
            const QString value = settings.value(id).toString().trimmed();
            bool ok = false;
            const uint interval = value.toUInt(&ok);
            if (value == u"always"_s) {
                config.allowed.insert(id, {true, 0});
            } else if (value == u"packets"_s || (ok && interval > 0)) {
                config.allowed.insert(id, {false, ok ? interval : 0});
            } else {
                config.allowed.remove(id);
            }
        }
    }
    config.minPeriod = std::max(config.minPeriod, MinInterval);
    config.maxPeriod = std::max(config.maxPeriod, config.minPeriod);
    config.budgetMs = std::clamp(config.budgetMs, 1000u, 25000u);
    config.earlyShare = std::clamp(config.earlyShare, 0.0, 0.5);
    config.idleMs = std::clamp(config.idleMs, 200u, 10000u);
    config.serviceIdleMs = std::clamp(config.serviceIdleMs, 100u, 10000u);
    config.busyLimitMs = std::clamp(config.busyLimitMs, 1000u, 120000u);
    config.packetWaitMs = std::clamp(config.packetWaitMs, 100u, 5000u);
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
    , m_network(m_system)
    , m_power(m_session)
    , m_apps(m_session, m_system)
    , m_packets(m_system)
    , m_log(new WakeLog(this))
{
    m_clock.start();
    m_apps.setAllowed(m_config.allowed);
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
    connect(&m_power, &PowerState::changed, this, &Scheduler::onPowerState);
    m_stateTimer.setSingleShot(true);
    m_stateTimer.setInterval(StateWaitMs);
    connect(&m_stateTimer, &QTimer::timeout, this, [this] {
        if (m_wakePending) {
            qCWarning(lcWindow) << "no wake state from the power manager after the resume";
            m_wakePending = false;
            startWake();
        }
    });
    m_packetTimer.setSingleShot(true);
    connect(&m_packetTimer, &QTimer::timeout, this, [this] {
        if (m_wake.waitingForPacket) {
            m_wake.waitingForPacket = false;
            qCInfo(lcWindow) << "no packet after the wakeup by the network";
            if (WakeEntry *entry = m_log->current()) {
                entry->outcome = u"no packet"_s;
            }
            tryFinishWake();
        }
    });
    m_workTimer.setInterval(WorkPollMs);
    connect(&m_workTimer, &QTimer::timeout, this, &Scheduler::pollWork);
    m_freezeRetry.setSingleShot(true);
    connect(&m_freezeRetry, &QTimer::timeout, this, &Scheduler::freezeBeforeSleep);
    connect(&m_packets, &PacketReports::packet, this, &Scheduler::onPacket);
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
    m_network.start();
    const QVariant delayMax = dbusProperty(m_system, LogindService, LogindPath, LogindInterface, u"InhibitDelayMaxUSec"_s);
    if (delayMax.isValid()) {
        m_inhibitDelayMaxMs = qint64(delayMax.toULongLong() / 1000);
    }
    takeSleepLock();
    m_power.start();
    // awake now: the time until the first suspend counts as a wakeup without statistics
    m_wake.active = true;
    m_wake.clock.start();
    m_packets.start();
    if (!m_session.registerObject(WakesPath, m_log, QDBusConnection::ExportScriptableSlots)) {
        qCWarning(lcWindow) << "cannot export the wake statistics";
    }
    // applications of the allow list with an interval get windows without registering
    for (auto it = m_config.allowed.cbegin(); it != m_config.allowed.cend(); ++it) {
        if (it->interval) {
            auto *registration = new Registration(this, m_nextId++, QString(), it.key(), it->interval, FlagNetwork);
            registration->lastRun = now();
            m_registrations.insert(registration->path(), registration);
            qCInfo(lcWindow) << "window for" << it.key() << "at least every" << registration->interval() << "s";
        }
    }
    if (!m_registrations.isEmpty()) {
        replan();
    }
    if (m_radio.blocked()) {
        // left blocked by a previous instance
        qCInfo(lcWindow) << "Wi-Fi radio on again";
        m_radio.unblock();
    }
    qCInfo(lcWindow) << "windows every" << m_config.minPeriod << ".." << m_config.maxPeriod << "s, budget"
                     << m_config.budgetMs << "ms";
    return true;
}

void Scheduler::stop()
{
    m_apps.thawAll(true);
    if (m_radio.blocked()) {
        qCInfo(lcWindow) << "Wi-Fi radio on again";
        m_radio.unblock();
    }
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

    // PowerDevil refuses a time in the past: an overdue window wakes the system shortly after it fell asleep
    qulonglong at = nextWindow();
    const qulonglong soonest = qulonglong(now() / 1000) + MinWakeupLeadS;
    if (at && at < soonest) {
        at = soonest;
    }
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
    // PowerDevil may call back before logind reports the resume
    if (m_wake.active) {
        m_wake.managed = true;
        // a callback later in a wakeup (PowerDevil also calls back while the system is awake) did not wake it
        WakeEntry *entry = m_log->current();
        if (entry && m_wake.clock.elapsed() < ResumeSettleMs) {
            entry->kind = u"window"_s;
        }
    } else {
        m_ownWakeupPending = true;
    }
    runWindow(Trigger::OwnWakeup);
}

void Scheduler::runWindow(Trigger trigger)
{
    if (m_windowOpen) {
        if (trigger == Trigger::OwnWakeup) {
            // the window before the sleep is still open when the own wakeup comes: the window follows the resume
            if (m_windowTrigger == Trigger::Switch) {
                m_ownWindowAfterSwitch = true;
            } else {
                m_windowOwnWakeup = true;
            }
        }
        return;
    }
    if (trigger == Trigger::Switch) {
        // the system is about to sleep and Wi-Fi went away: the applications that need the network move their
        // connections to what is left (mobile data) while the sleep inhibitor holds the suspend up
        // applications without registration handle PrepareForSleep themselves
        m_toRun.clear();
        for (Registration *registration : std::as_const(m_registrations)) {
            if (registration->flags() & FlagNetwork && !registration->internal()) {
                m_toRun << registration;
            }
        }
        const qint64 left = m_prepareStart + m_inhibitDelayMaxMs - SleepLockMarginMs - m_clock.elapsed();
        if (m_toRun.isEmpty() || left < SwitchMinBudgetMs) {
            qCInfo(lcWindow) << "no window before the sleep:" << m_toRun.size() << "registrations need the network,"
                             << left << "ms left";
            finishBeforeSleep();
            return;
        }
        m_windowNominal = now();
        m_windowStart = m_windowNominal;
        m_windowOpen = true;
        m_windowOwnWakeup = false;
        m_windowTrigger = trigger;
        ++m_window;
        qCInfo(lcWindow) << "window" << m_window << "( Wi-Fi gone before the sleep )" << m_toRun.size() << "need the network";
        m_waitingForNetwork = true;
        const uint window = m_window;
        const int wait = int(std::min<qint64>(m_config.networkWaitMs, left - SwitchMinBudgetMs));
        m_network.checkReachable(std::max(wait, 0), [this, window](bool reachable) {
            if (!m_windowOpen || window != m_window) {
                return;
            }
            if (!reachable) {
                endWindow("no reachable network");
                return;
            }
            startRuns(m_network.kinds());
        });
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
    m_windowTrigger = trigger;
    ++m_window;

    m_toRun.clear();
    for (Registration *registration : std::as_const(m_registrations)) {
        const qint64 due = registration->lastRun + std::max(qint64(registration->interval()) * 1000, p);
        if (due < m_windowNominal + p - margin) {
            m_toRun << registration;
        }
    }
    static const char *const names[] = {"own wakeup", "timer", "early", "switch"};
    qCInfo(lcWindow) << "window" << m_window << "(" << names[int(trigger)] << ", planned" << when(m_windowNominal)
                     << ")" << m_toRun.size() << "of" << m_registrations.size() << "due";

    // the next window follows on the grid; plan it now, so that it is armed whatever happens in this one. A window
    // that ran late (the system slept through its time) skips the grid points that are past already.
    m_nextAt = m_windowNominal + p;
    while (m_nextAt <= m_windowStart) {
        m_nextAt += p;
    }
    schedule();

    if (m_toRun.isEmpty()) {
        endWindow("nothing due");
        return;
    }
    const bool needsNetwork = std::any_of(m_toRun.cbegin(), m_toRun.cend(), [](const Registration *registration) {
        return registration->flags() & FlagNetwork;
    });
    if (!needsNetwork) {
        startRuns(m_network.kinds());
        return;
    }
    // Run only once the internet is known to be reachable, else with network 0 after the wait
    m_waitingForNetwork = true;
    const uint window = m_window;
    m_network.checkReachable(int(m_config.networkWaitMs), [this, window](bool reachable) {
        if (!m_windowOpen || window != m_window) {
            return;
        }
        if (!reachable) {
            qCInfo(lcWindow) << "window" << m_window << "no reachable network after" << now() - m_windowStart << "ms";
        }
        startRuns(reachable ? m_network.kinds() : 0);
    });
}

void Scheduler::startRuns(uint network)
{
    m_waitingForNetwork = false;
    if (!m_windowOpen) {
        return;
    }
    if (m_windowTrigger == Trigger::Switch) {
        const qint64 left = m_prepareStart + m_inhibitDelayMaxMs - SleepLockMarginMs - m_clock.elapsed();
        m_windowBudgetMs = uint(std::clamp<qint64>(left, 0, m_config.switchBudgetMs));
    } else {
        m_windowBudgetMs = m_config.budgetMs;
    }
    const qint64 start = now();
    QList<Registration *> nothingToDo;
    for (Registration *registration : std::as_const(m_toRun)) {
        registration->pendingWindow = m_window;
        if (m_windowTrigger != Trigger::Switch) {
            // the extra window before the sleep does not count as a run of the interval
            registration->lastRun = start;
        }
        if (!registration->internal()) {
            thawOwner(registration);
            sendRun(registration, network);
            continue;
        }
        // without a reachable network the application would only wait for it
        const Apps::Unit unit = m_apps.unitOfApp(registration->appId());
        if (unit.name.isEmpty() || (registration->flags() & FlagNetwork && !network)) {
            nothingToDo << registration;
            continue;
        }
        startWork(unit.name, m_apps.cgroupOfUnit(unit.name), unit.appId, std::nullopt, registration, int(m_config.idleMs),
                  int(m_windowBudgetMs));
    }
    qCInfo(lcWindow) << "window" << m_window << "runs" << m_toRun.size() << "after" << start - m_windowStart
                     << "ms, network" << network << "budget" << m_windowBudgetMs << "ms";
    m_budgetTimer.start(int(m_windowBudgetMs));
    if (m_toRun.isEmpty()) {
        endWindow("nothing due");
        return;
    }
    const uint window = m_window;
    for (Registration *registration : std::as_const(nothingToDo)) {
        done(registration, window);
    }
}

// a registered application may be frozen (the system slept): it gets the window
void Scheduler::thawOwner(Registration *registration)
{
    if (!m_apps.anyFrozen() || !m_session.interface()) {
        return;
    }
    const QDBusReply<uint> pid = m_session.interface()->servicePid(registration->owner());
    if (!pid.isValid()) {
        return;
    }
    const Apps::Unit unit = m_apps.unitOfPid(pid.value());
    if (!unit.name.isEmpty() && m_apps.isFrozen(unit.name)) {
        qCInfo(lcWindow).noquote() << "window" << m_window << "thaws" << unit.name;
        m_apps.thaw(unit.name);
        m_thawedForWake.insert(unit.name);
    }
}

void Scheduler::sendRun(Registration *registration, uint network)
{
    auto msg = QDBusMessage::createTargetedSignal(registration->owner(), registration->path(), RegistrationInterface, u"Run"_s);
    msg << m_window << m_windowBudgetMs << network;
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
    // work of applications in this window that is still going on is cut short with it
    for (auto it = m_work.begin(); it != m_work.end();) {
        if (it.value()) {
            it.key()->deleteLater();
            it = m_work.erase(it);
        } else {
            ++it;
        }
    }
    m_budgetTimer.stop();
    m_network.cancelReachable();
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
    const bool own = m_windowOwnWakeup;
    m_windowOwnWakeup = false;
    if (m_windowTrigger == Trigger::Switch) {
        finishBeforeSleep();
        return;
    }
    replan();
    if (own) {
        // the window woke the system: it may sleep again once nothing else holds it up
        m_wake.managed = true;
    }
    tryFinishWake();
}

// A delay inhibitor lets lulld act between PrepareForSleep(true) and the suspend; it is released as soon as there
// is nothing (more) to do and taken again after the resume.
void Scheduler::takeSleepLock()
{
    if (m_sleepLock.isValid()) {
        return;
    }
    auto msg = QDBusMessage::createMethodCall(LogindService, LogindPath, LogindInterface, u"Inhibit"_s);
    msg << u"sleep"_s << u"lull"_s << u"Applications move their connections when Wi-Fi goes away"_s << u"delay"_s;
    const quint64 request = ++m_lockRequest;
    auto *watcher = new QDBusPendingCallWatcher(m_system.asyncCall(msg), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, request](QDBusPendingCallWatcher *watcher) {
        watcher->deleteLater();
        const QDBusPendingReply<QDBusUnixFileDescriptor> reply = *watcher;
        if (reply.isError()) {
            qCWarning(lcWindow) << "no sleep inhibitor, logind:" << reply.error().message();
            return;
        }
        // an answer that comes after PrepareForSleep(true) would hold up the suspend: drop it
        if (request == m_lockRequest && !m_preparingSleep) {
            m_sleepLock = reply.value();
        }
    });
}

void Scheduler::releaseSleepLock()
{
    m_network.cancelWaitDown();
    m_preparingSleep = false;
    ++m_lockRequest;
    m_sleepLock = QDBusUnixFileDescriptor();
}

// Wi-Fi without wake-on-WLAN disconnects for the sleep: NetworkManager takes it down now (or cfg80211 in the
// suspend). With wake-on-WLAN the connection stays and nothing happens here.
void Scheduler::beforeSleep()
{
    QStringList interfaces;
    QStringList devices;
    const auto links = m_network.activeWifi();
    for (const NetworkMonitor::WifiLink &link : links) {
        if (WifiRadio::wowlan(link.interface) == WifiRadio::Wowlan::Off) {
            interfaces << link.interface;
            devices << link.device;
        }
    }
    if (interfaces.isEmpty()) {
        finishBeforeSleep();
        return;
    }
    qCInfo(lcWindow).noquote() << "Wi-Fi" << interfaces.join(u", "_s) << "disconnects for the sleep";
    // the radio stays off in wakeups that leave the display off; without a display state it would never come back
    if (m_config.wifiOffWhileDark && m_power.available() && m_radio.block(interfaces)) {
        qCInfo(lcWindow) << "Wi-Fi radio off until the display is on";
    }
    const bool needsNetwork = std::any_of(m_registrations.cbegin(), m_registrations.cend(), [](const Registration *registration) {
        return registration->flags() & FlagNetwork && !registration->internal();
    });
    if (!needsNetwork) {
        finishBeforeSleep();
        return;
    }
    m_network.waitDown(devices, WifiDownWaitMs, [this](bool down) {
        afterWifiDown(down);
    });
}

void Scheduler::afterWifiDown(bool down)
{
    if (!m_preparingSleep) {
        return;
    }
    if (!down) {
        qCInfo(lcWindow) << "Wi-Fi still connected after" << WifiDownWaitMs << "ms";
        finishBeforeSleep();
        return;
    }
    runWindow(Trigger::Switch);
}

bool Scheduler::freezing() const
{
    // without the wake state of the power manager nobody would thaw them
    return m_config.freezeApps && m_power.available();
}

void Scheduler::onPowerState()
{
    if (!m_power.available()) {
        // the power manager went away: nothing is held back without it
        awake();
        startWakeWhenKnown();
        return;
    }
    if (m_power.state() == PowerState::State::Suspending) {
        return;
    }
    // the power manager may report the resume before logind
    if (m_asleep && m_power.sequence() != m_sleepSequence) {
        resumed();
    }
    startWakeWhenKnown();
    if (m_power.state() == PowerState::State::Awake) {
        awake();
    }
}

// The display came on (the user, a call or a notification woke the system fully): everything runs again.
void Scheduler::awake()
{
    if (m_radio.blocked()) {
        qCInfo(lcWindow) << "display on: Wi-Fi radio on again";
        m_radio.unblock();
    }
    if (m_apps.anyFrozen()) {
        qCInfo(lcWindow) << "display on: applications thawed";
        m_apps.thawAll();
    }
    if (m_wake.active && m_wake.dark) {
        m_wake.dark = false;
        if (WakeEntry *entry = m_log->current()) {
            entry->outcome = u"display on"_s;
        }
        // the work of the applications goes on without lull holding the system up
        m_wake.waitingForPacket = false;
        m_packetTimer.stop();
        for (auto it = m_work.begin(); it != m_work.end();) {
            if (!it.value()) {
                it.key()->deleteLater();
                it = m_work.erase(it);
            } else {
                ++it;
            }
        }
        releaseWakeLock();
    }
}

// The delay inhibitor is released once the work before the sleep is done: the window for the network and the
// freezing of the applications.
void Scheduler::finishBeforeSleep()
{
    if (!m_preparingSleep) {
        return;
    }
    if (!freezing()) {
        releaseSleepLock();
        return;
    }
    freezeBeforeSleep();
}

void Scheduler::freezeBeforeSleep()
{
    if (!m_preparingSleep) {
        return;
    }
    m_apps.freeze({}, [this](const QStringList &postponed) {
        if (!m_preparingSleep) {
            return;
        }
        // holders of a delay inhibitor get frozen once they released it, as long as logind waits for us
        const qint64 left = m_prepareStart + m_inhibitDelayMaxMs - SleepLockMarginMs - m_clock.elapsed();
        if (postponed.isEmpty() || left < FreezeRetryMs) {
            releaseSleepLock();
            return;
        }
        m_freezeRetry.start(FreezeRetryMs);
    });
}

void Scheduler::startWake()
{
    const bool own = m_ownWakeupPending || (m_windowOpen && m_windowOwnWakeup);
    m_ownWakeupPending = false;
    const QList<PacketReports::Packet> early = std::exchange(m_earlyPackets, {});
    m_wake = Wake();
    m_wake.active = true;
    m_wake.clock.start();
    m_wake.managed = own;

    // what woke the system and whether the display stayed off, as the power manager sees it
    const bool known = m_power.available() && m_power.state() != PowerState::State::Suspending;
    const PowerState::Wakeup &wakeup = m_power.lastWakeup();
    QString kind = u"unknown"_s;
    QStringList interfaces;
    if (own) {
        kind = u"window"_s;
    } else if (known && wakeup.types & PowerState::TypeNetwork) {
        kind = u"network"_s;
    } else if (known && wakeup.types & PowerState::TypeTimer) {
        kind = u"timer"_s;
    } else if (known && wakeup.types) {
        kind = u"other"_s;
    }
    if (known && wakeup.types & PowerState::TypeNetwork) {
        interfaces = WakeSources::interfaces(wakeup.sources);
    }
    WakeEntry entry;
    entry.time = quint64(now());
    entry.kind = kind;
    entry.source = (interfaces.isEmpty() && known ? wakeup.names : interfaces).join(u',');
    m_log->begin(entry);

    // without the wake state a wakeup counts as dark (windows end as before) but nothing is frozen or thawed
    m_wake.dark = !known || m_power.state() == PowerState::State::Dark;
    qCInfo(lcWindow).noquote() << "resumed:" << entry.kind << entry.source << (!known ? "no wake state" : m_wake.dark ? "display off" : "display on");
    if (!m_wake.dark) {
        awake();
        return;
    }
    // applications that held a sleep inhibitor while the system went to sleep, or that started in between
    if (freezing()) {
        m_apps.freeze(m_thawedForWake, [](const QStringList &) {});
    }
    if (known && kind == u"network"_s && !interfaces.isEmpty()) {
        m_wake.interfaces = interfaces;
        if (m_packets.available()) {
            // lull decides when this wakeup ends: at once if the packet is for nobody, else when the application is done
            m_wake.managed = true;
            m_wake.waitingForPacket = true;
            m_packetTimer.start(int(m_config.packetWaitMs));
            takeWakeLock();
        } else {
            // nothing tells which application the data is for: the allowed ones may take it, the power manager
            // ends the wakeup
            const auto units = m_apps.units();
            for (const Apps::Unit &unit : units) {
                if (m_apps.isFrozen(unit.name) && m_apps.allowedFor(unit.appId)) {
                    m_apps.thaw(unit.name);
                }
            }
            m_log->current()->outcome = u"power manager"_s;
        }
    }
    // the packet that woke the system usually reached its socket before the wake state was known
    for (const PacketReports::Packet &packet : early) {
        onPacket(packet);
    }
    // an own window may be over already
    tryFinishWake();
}

void Scheduler::endWake()
{
    if (!m_wake.active) {
        return;
    }
    m_log->end(uint(m_wake.clock.elapsed()));
    m_wake = Wake();
    m_packetTimer.stop();
    for (auto it = m_work.begin(); it != m_work.end();) {
        if (!it.value()) {
            it.key()->deleteLater();
            it = m_work.erase(it);
        } else {
            ++it;
        }
    }
    releaseWakeLock();
}

// The packet that woke the system decides: a frozen application that may not run now is no receiver (the system
// sleeps again at once, it reads the data when the display is on); an allowed application is thawed and the system
// waits until it is done; a service (of the system, the session or another user) is never frozen and gets the time
// to read the data.
void Scheduler::onPacket(const PacketReports::Packet &packet)
{
    // a report of the wakeup before the last suspend that came late
    if (packet.timeUs < m_sleepUs) {
        return;
    }
    if (!m_wake.active) {
        // resumed, the wakeup starts once the wake state is known
        if (m_wakePending) {
            m_earlyPackets << packet;
        }
        return;
    }
    if (!m_wake.managed) {
        return;
    }
    if (!m_wake.waitingForPacket) {
        laterPacket(packet);
        return;
    }
    if (!m_wake.interfaces.contains(packet.interface)) {
        return;
    }
    m_wake.waitingForPacket = false;
    m_packetTimer.stop();
    const Apps::Unit unit = packet.cgroup.isEmpty() ? Apps::Unit() : m_apps.unitOfCgroup(packet.cgroup);
    const QString receiver = !unit.appId.isEmpty() ? unit.appId : packet.cgroup.isEmpty() ? u"other user"_s : packet.cgroup;
    WakeEntry *entry = m_log->current();
    if (entry) {
        entry->app = receiver;
    }
    if (!m_wake.dark) {
        return;
    }
    const AppWork::Socket socket{packet.family, packet.protocol, packet.localPort, packet.remotePort};
    const qint64 after = m_wake.clock.elapsed();
    if (unit.isApp) {
        const auto allowed = m_apps.allowedFor(unit.appId);
        if (!allowed) {
            qCInfo(lcWindow).noquote() << "packet on" << packet.interface << "for" << receiver << "after" << after
                                       << "ms: application not allowed to run now";
            if (entry) {
                entry->outcome = u"not allowed"_s;
            }
            tryFinishWake();
            return;
        }
        qCInfo(lcWindow).noquote() << "packet on" << packet.interface << "for" << receiver << "after" << after
                                   << "ms: waiting until it is done";
        if (entry) {
            entry->outcome = u"application"_s;
        }
        startWork(unit.name, packet.cgroup, unit.appId, socket, nullptr, int(m_config.idleMs), int(m_config.busyLimitMs));
        return;
    }
    qCInfo(lcWindow).noquote() << "packet on" << packet.interface << "for" << receiver << "after" << after
                               << "ms: service, waiting until it read the data";
    if (entry) {
        entry->outcome = u"service"_s;
    }
    startWork(unit.name, packet.cgroup, receiver, socket, nullptr, int(m_config.serviceIdleMs), int(m_config.busyLimitMs));
}

// Further packets in a dark wakeup lull holds up (on any interface): an allowed application or a service that
// receives one gets its time as well; data for an application that may not run waits in its socket.
void Scheduler::laterPacket(const PacketReports::Packet &packet)
{
    if (!m_wake.dark || m_wake.handled || packet.cgroup.isEmpty()) {
        return;
    }
    const Apps::Unit unit = m_apps.unitOfCgroup(packet.cgroup);
    if (unit.name.isEmpty()) {
        return;
    }
    for (const AppWork *work : m_work.keys()) {
        if (work->unit() == unit.name) {
            return;
        }
    }
    const AppWork::Socket socket{packet.family, packet.protocol, packet.localPort, packet.remotePort};
    if (unit.isApp) {
        if (!m_apps.allowedFor(unit.appId)) {
            return;
        }
        qCInfo(lcWindow).noquote() << "packet on" << packet.interface << "for" << unit.appId << "after"
                                   << m_wake.clock.elapsed() << "ms: waiting until it is done as well";
        startWork(unit.name, packet.cgroup, unit.appId, socket, nullptr, int(m_config.idleMs), int(m_config.busyLimitMs));
        return;
    }
    qCInfo(lcWindow).noquote() << "packet on" << packet.interface << "for" << unit.appId << "after"
                               << m_wake.clock.elapsed() << "ms: service, waiting until it read the data as well";
    startWork(unit.name, packet.cgroup, unit.appId, socket, nullptr, int(m_config.serviceIdleMs), int(m_config.busyLimitMs));
}

void Scheduler::startWork(const QString &unit, const QString &cgroup, const QString &appId, std::optional<AppWork::Socket> socket,
                          Registration *registration, int idleMs, int limitMs)
{
    if (m_apps.isFrozen(unit)) {
        m_apps.thaw(unit);
    }
    m_thawedForWake.insert(unit);
    auto *work = new AppWork(unit, cgroup, appId, socket, idleMs, limitMs, this);
    m_work.insert(work, registration);
    const uint window = m_window;
    connect(work, &AppWork::finished, this, [this, work, window](const QString &reason) {
        const auto it = m_work.find(work);
        if (it == m_work.end()) {
            return;
        }
        Registration *registration = it.value();
        m_work.erase(it);
        work->deleteLater();
        qCInfo(lcWindow).noquote() << work->appId() << "done after" << work->elapsed() << "ms (" << reason << ")";
        if (m_work.isEmpty()) {
            m_workTimer.stop();
        }
        if (registration) {
            done(registration, window);
        } else {
            tryFinishWake();
        }
    });
    if (!m_workTimer.isActive()) {
        m_workTimer.start();
    }
}

void Scheduler::pollWork()
{
    if (m_work.isEmpty()) {
        m_workTimer.stop();
        return;
    }
    const QSet<QString> inhibitors = m_apps.sleepInhibitors(true);
    const auto works = m_work.keys();
    for (AppWork *work : works) {
        if (m_work.contains(work)) {
            work->poll(inhibitors);
        }
    }
}

// A dark wakeup lull manages ends when nothing holds it up any more: no packet expected, no window, no application
// at work, no notification sound. PowerDevil then suspends unless something else inhibits it.
void Scheduler::tryFinishWake()
{
    if (!m_wake.active || !m_wake.dark || !m_wake.managed || m_wake.handled || m_preparingSleep) {
        return;
    }
    if (m_wake.waitingForPacket || m_windowOpen
        || std::any_of(m_work.cbegin(), m_work.cend(), [](const Registration *registration) {
               return registration == nullptr;
           })) {
        return;
    }
    m_wake.handled = true;
    WakeEntry *entry = m_log->current();
    if (entry && entry->outcome.isEmpty()) {
        entry->outcome = entry->kind == u"window"_s ? u"window"_s : u"done"_s;
    }
    qCInfo(lcWindow) << "wakeup handled after" << m_wake.clock.elapsed() << "ms";
    // PowerDevil suspends right away, or when the last inhibitor goes
    m_session.call(QDBusMessage::createMethodCall(PowerDevilService, PowerDevilPath, PowerDevilInterface, u"wakeupHandled"_s),
                   QDBus::NoBlock);
    releaseWakeLock();
}

void Scheduler::takeWakeLock()
{
    if (m_wakeLock.isValid()) {
        return;
    }
    auto msg = QDBusMessage::createMethodCall(LogindService, LogindPath, LogindInterface, u"Inhibit"_s);
    msg << u"sleep"_s << u"lull"_s << u"Data woke the system, deciding who handles it"_s << u"block"_s;
    const quint64 request = ++m_wakeLockRequest;
    auto *watcher = new QDBusPendingCallWatcher(m_system.asyncCall(msg), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, request](QDBusPendingCallWatcher *watcher) {
        watcher->deleteLater();
        const QDBusPendingReply<QDBusUnixFileDescriptor> reply = *watcher;
        if (reply.isError()) {
            qCWarning(lcWindow) << "no block inhibitor, logind:" << reply.error().message();
            return;
        }
        // dropped when the wakeup ended before the answer
        if (request == m_wakeLockRequest) {
            m_wakeLock = reply.value();
        }
    });
}

void Scheduler::releaseWakeLock()
{
    ++m_wakeLockRequest;
    m_wakeLock = QDBusUnixFileDescriptor();
}

void Scheduler::onPrepareForSleep(bool sleeping)
{
    if (sleeping) {
        m_resumeTimer.stop();
        m_freezeRetry.stop();
        m_stateTimer.stop();
        m_wakePending = false;
        m_earlyPackets.clear();
        m_sleepUs = monotonicUs();
        m_asleep = true;
        m_sleepSequence = m_power.sequence();
        m_preparingSleep = true;
        m_prepareStart = m_clock.elapsed();
        m_network.setFrozen(true);
        endWake();
        m_thawedForWake.clear();
        if (m_windowOpen) {
            // the user or PowerDevil suspends during the window: the applications are frozen anyway
            m_windowOwnWakeup = false;
            endWindow("system suspends");
        }
        beforeSleep();
        return;
    }
    resumed();
    startWakeWhenKnown();
}

// The resume, from logind or from the wake state of the power manager, whichever comes first
void Scheduler::resumed()
{
    if (!m_asleep) {
        return;
    }
    m_asleep = false;
    if (m_windowOpen && m_windowTrigger == Trigger::Switch) {
        endWindow("system resumed");
    }
    m_freezeRetry.stop();
    releaseSleepLock();
    takeSleepLock();
    m_network.setFrozen(false);
    // resumed: the monotonic timer stood still; a window near enough runs now unless our own wakeup comes
    armTimer();
    m_resumeTimer.start();
    if (m_ownWindowAfterSwitch) {
        m_ownWindowAfterSwitch = false;
        runWindow(Trigger::OwnWakeup);
    }
    m_wakePending = true;
    m_stateTimer.start();
}

// The power manager decides whether the display stayed off and knows what woke the system: the wakeup starts once
// it reported the state after the suspend
void Scheduler::startWakeWhenKnown()
{
    if (!m_wakePending) {
        return;
    }
    if (m_power.available() && (m_power.sequence() == m_sleepSequence || m_power.state() == PowerState::State::Suspending)) {
        return;
    }
    m_wakePending = false;
    m_stateTimer.stop();
    startWake();
}
