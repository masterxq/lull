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

using namespace Qt::StringLiterals;

Q_LOGGING_CATEGORY(lcWindow, "lull.windows", QtInfoMsg)

namespace
{
const auto Service = u"io.github.masterxq.Lull1"_s;
const auto ManagerPath = u"/io/github/masterxq/Lull1"_s;
const auto WakeupPath = u"/io/github/masterxq/Lull1/wakeup"_s;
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
// the fallback timer fires after PowerDevil's wakeup, so that the callback takes the window
constexpr qint64 TimerLagMs = 2000;
// longest wait for NetworkManager to take a Wi-Fi link down after PrepareForSleep(true)
constexpr int WifiDownWaitMs = 1500;
// the window before the system sleeps ends this long before logind stops waiting for the inhibitor
constexpr qint64 SleepLockMarginMs = 500;
// it needs at least this much time for the applications, else it does not start
constexpr qint64 SwitchMinBudgetMs = 1000;
// while the Wi-Fi radio is off and the system awake, the display state is checked this often
constexpr int DisplayPollMs = 500;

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
    , m_network(m_system)
{
    m_clock.start();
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
    m_displayTimer.setInterval(DisplayPollMs);
    connect(&m_displayTimer, &QTimer::timeout, this, &Scheduler::checkDisplay);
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
    if (trigger == Trigger::Switch) {
        // the system is about to sleep and Wi-Fi went away: the applications that need the network move their
        // connections to what is left (mobile data) while the sleep inhibitor holds the suspend up
        m_toRun.clear();
        for (Registration *registration : std::as_const(m_registrations)) {
            if (registration->flags() & FlagNetwork) {
                m_toRun << registration;
            }
        }
        const qint64 left = m_prepareStart + m_inhibitDelayMaxMs - SleepLockMarginMs - m_clock.elapsed();
        if (m_toRun.isEmpty() || left < SwitchMinBudgetMs) {
            qCInfo(lcWindow) << "no window before the sleep:" << m_toRun.size() << "registrations need the network,"
                             << left << "ms left";
            releaseSleepLock();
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
    for (Registration *registration : std::as_const(m_toRun)) {
        registration->pendingWindow = m_window;
        if (m_windowTrigger != Trigger::Switch) {
            // the extra window before the sleep does not count as a run of the interval
            registration->lastRun = start;
        }
        sendRun(registration, network);
    }
    qCInfo(lcWindow) << "window" << m_window << "runs" << m_toRun.size() << "after" << start - m_windowStart
                     << "ms, network" << network << "budget" << m_windowBudgetMs << "ms";
    m_budgetTimer.start(int(m_windowBudgetMs));
    if (m_toRun.isEmpty()) {
        endWindow("nothing due");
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
    if (m_windowOwnWakeup) {
        // the window woke the system: PowerDevil lets it sleep again unless the user woke it meanwhile
        m_session.call(QDBusMessage::createMethodCall(PowerDevilService, PowerDevilPath, PowerDevilInterface, u"wakeupHandled"_s),
                       QDBus::NoBlock);
    }
    m_windowOwnWakeup = false;
    if (m_windowTrigger == Trigger::Switch) {
        releaseSleepLock();
        return;
    }
    replan();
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
        releaseSleepLock();
        return;
    }
    qCInfo(lcWindow).noquote() << "Wi-Fi" << interfaces.join(u", "_s) << "disconnects for the sleep";
    // the radio stays off in wakeups that leave the display off; without a display state it would never come back
    if (m_config.wifiOffWhileDark && WifiRadio::displayOn().has_value() && m_radio.block(interfaces)) {
        qCInfo(lcWindow) << "Wi-Fi radio off until the display is on";
    }
    const bool needsNetwork = std::any_of(m_registrations.cbegin(), m_registrations.cend(), [](const Registration *registration) {
        return registration->flags() & FlagNetwork;
    });
    if (!needsNetwork) {
        releaseSleepLock();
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
        releaseSleepLock();
        return;
    }
    runWindow(Trigger::Switch);
}

void Scheduler::checkDisplay()
{
    if (!m_radio.blocked()) {
        m_displayTimer.stop();
        return;
    }
    const std::optional<bool> on = WifiRadio::displayOn();
    if (!on.has_value() || *on) {
        qCInfo(lcWindow) << "display on: Wi-Fi radio on again";
        m_radio.unblock();
        m_displayTimer.stop();
    }
}

void Scheduler::onPrepareForSleep(bool sleeping)
{
    if (sleeping) {
        m_resumeTimer.stop();
        m_displayTimer.stop();
        m_preparingSleep = true;
        m_prepareStart = m_clock.elapsed();
        m_network.setFrozen(true);
        if (m_windowOpen) {
            // the user or PowerDevil suspends during the window: the applications are frozen anyway
            m_windowOwnWakeup = false;
            endWindow("system suspends");
        }
        beforeSleep();
        return;
    }
    if (m_windowOpen && m_windowTrigger == Trigger::Switch) {
        endWindow("system resumed");
    }
    releaseSleepLock();
    takeSleepLock();
    m_network.setFrozen(false);
    // resumed: the monotonic timer stood still; a window near enough runs now unless our own wakeup comes
    armTimer();
    m_resumeTimer.start();
    if (m_radio.blocked()) {
        checkDisplay();
        if (m_radio.blocked()) {
            m_displayTimer.start();
        }
    }
}
