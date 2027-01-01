// SPDX-License-Identifier: GPL-2.0-or-later
#include "scheduler.h"

#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusReply>
#include <QDBusServiceWatcher>
#include <QDateTime>
#include <QDir>
#include <QLoggingCategory>
#include <QPointer>
#include <QSettings>

#include <algorithm>
#include <ctime>
#include <limits>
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
const auto PropertiesInterface = u"org.freedesktop.DBus.Properties"_s;

const auto PowerDevilService = u"org.kde.Solid.PowerManagement"_s;
const auto PowerDevilPath = u"/org/kde/Solid/PowerManagement"_s;
const auto PowerDevilInterface = u"org.kde.Solid.PowerManagement"_s;

const auto LogindService = u"org.freedesktop.login1"_s;
const auto LogindPath = u"/org/freedesktop/login1"_s;
const auto LogindInterface = u"org.freedesktop.login1.Manager"_s;

// after a resume without a wake state, wait this long for the callback of our own wakeup before runs are caught up
constexpr int ResumeSettleMs = 2000;
// a wakeup asked of PowerDevil lies at least this far in the future (seconds)
constexpr qulonglong MinWakeupLeadS = 2;
// exact times an application may have open at a time, over all its registrations
constexpr qsizetype MaxExact = 64;
// the fallback timer fires after PowerDevil's wakeup, so that the callback takes the window
constexpr qint64 TimerLagMs = 2000;
// a wakeup that comes this much before its tick still counts for it
constexpr qint64 TickSlackMs = 1000;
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

quint64 clockUs(clockid_t clock)
{
    timespec ts{};
    clock_gettime(clock, &ts);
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

// The rights a key of the configuration gives. Words that are no right are reported and give nothing.
Apps::Allowed rights(const QSettings &settings, const QString &file, const QString &key)
{
    // a value with commas is read as a list
    const QString value = settings.value(key).toStringList().join(u',');
    QStringList unknown;
    const Apps::Allowed allowed = Apps::Allowed::parse(value, &unknown);
    if (!unknown.isEmpty() || value.trimmed().isEmpty()) {
        qCWarning(lcWindow).noquote() << file + u": "_s + key + u": not understood, ignored: \""_s + unknown.join(u", "_s) + u'"';
    }
    return allowed;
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
        config.grid.tickS = settings.value(u"tick"_s, config.grid.tickS).toUInt();
        config.grid.largeEvery = settings.value(u"large-every"_s, config.grid.largeEvery).toUInt();
        config.budgetTickMs = uint(settings.value(u"budget-tick"_s, config.budgetTickMs / 1000.0).toDouble() * 1000);
        config.budgetMs = uint(settings.value(u"budget"_s, config.budgetMs / 1000.0).toDouble() * 1000);
        config.thawAll = settings.value(u"thaw-all"_s, config.thawAll).toBool();
        config.thawAllIdleMs = uint(settings.value(u"thaw-all-idle"_s, config.thawAllIdleMs / 1000.0).toDouble() * 1000);
        config.networkWaitMs = uint(settings.value(u"network-wait"_s, config.networkWaitMs / 1000.0).toDouble() * 1000);
        config.networkWaitTickMs = uint(settings.value(u"network-wait-tick"_s, config.networkWaitTickMs / 1000.0).toDouble() * 1000);
        config.earlyShare = settings.value(u"early-share"_s, config.earlyShare).toDouble();
        config.switchBudgetMs = uint(settings.value(u"switch-budget"_s, config.switchBudgetMs / 1000.0).toDouble() * 1000);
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
        if (settings.contains(u"registered"_s)) {
            // "no" leaves nothing but the large windows
            config.registered = rights(settings, file, u"registered"_s);
            if (config.registered.always) {
                qCWarning(lcWindow).noquote() << file + u": registered: \"always\" is only for single applications, ignored"_s;
                config.registered.always = false;
            }
        }
        settings.endGroup();
        settings.beginGroup(u"allow"_s);
        const QStringList ids = settings.childKeys();
        for (const QString &id : ids) {
            if (settings.value(id).toString().trimmed() == u"default"_s) {
                // what an earlier file says does not count: the application is one without an entry
                config.allowed.remove(id);
            } else {
                config.allowed.insert(id, rights(settings, file, id));
            }
        }
    }
    config.grid.tickS = std::clamp(config.grid.tickS, 2u, 3600u);
    config.grid.largeEvery = std::clamp(config.grid.largeEvery, 1u, 1440u);
    config.budgetMs = std::clamp(config.budgetMs, 1000u, 25000u);
    config.budgetTickMs = std::clamp(config.budgetTickMs, 500u, config.budgetMs);
    config.thawAllIdleMs = std::clamp(config.thawAllIdleMs, 200u, config.budgetMs);
    config.networkWaitTickMs = std::min(config.networkWaitTickMs, config.budgetTickMs);
    config.earlyShare = std::clamp(config.earlyShare, 0.0, 0.5);
    config.idleMs = std::clamp(config.idleMs, 200u, 10000u);
    config.serviceIdleMs = std::clamp(config.serviceIdleMs, 100u, 10000u);
    config.busyLimitMs = std::clamp(config.busyLimitMs, 1000u, 120000u);
    config.packetWaitMs = std::clamp(config.packetWaitMs, 100u, 5000u);
    return config;
}

Registration::Registration(Scheduler *scheduler, uint id, const QString &owner, const QString &appId, const QString &unit)
    : QObject(scheduler)
    , m_scheduler(scheduler)
    , m_id(id)
    , m_owner(owner)
    , m_appId(appId)
    , m_unit(unit)
{
}

QString Registration::path() const
{
    return ManagerPath + u"/registration/"_s + QString::number(m_id);
}

// unknown keys are ignored, a missing key keeps what was set before
void Registration::applyOptions(const QVariantMap &options)
{
    if (options.contains(u"interval-s"_s)) {
        requestedS = options.value(u"interval-s"_s).toULongLong();
    }
    if (options.contains(u"network"_s)) {
        const QString value = options.value(u"network"_s).toString();
        network = value == u"required"_s ? Network::Required : value == u"wanted"_s ? Network::Wanted : Network::None;
    }
    if (options.contains(u"window"_s)) {
        largeOnly = options.value(u"window"_s).toString() == u"large"_s;
    }
    if (options.contains(u"packets"_s)) {
        wantsPackets = options.value(u"packets"_s).toBool();
    }
    if (options.contains(u"work-ms"_s)) {
        workMs = options.value(u"work-ms"_s).toUInt();
    }
    if (options.contains(u"name"_s)) {
        name = options.value(u"name"_s).toString();
    }
}

bool Registration::setGrant(const QVariantMap &grant)
{
    QVariantMap before = m_grant;
    QVariantMap after = grant;
    before.remove(u"next-run"_s);
    after.remove(u"next-run"_s);
    m_grant = grant;
    return before != after;
}

bool Registration::fromOwner()
{
    if (!calledFromDBus() || message().service() == m_owner) {
        return true;
    }
    sendErrorReply(QDBusError::AccessDenied, u"Only the owner may use this registration"_s);
    return false;
}

void Registration::Done(uint run, const QVariantMap &)
{
    if (fromOwner()) {
        m_scheduler->done(this, run);
    }
}

uint Registration::Extend(uint run, uint ms)
{
    return fromOwner() ? m_scheduler->extend(this, run, ms) : 0;
}

void Registration::Update(const QVariantMap &options)
{
    if (fromOwner()) {
        applyOptions(options);
        m_scheduler->optionsChanged(this);
    }
}

uint Registration::ScheduleExact(qulonglong time, const QVariantMap &)
{
    if (!fromOwner()) {
        return 0;
    }
    QString error;
    const uint id = m_scheduler->scheduleExact(this, time, &error);
    if (!id && calledFromDBus()) {
        sendErrorReply(QDBusError::AccessDenied, error);
    }
    return id;
}

void Registration::CancelExact(uint id)
{
    if (fromOwner()) {
        m_scheduler->cancelExact(this, id);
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
    qDBusRegisterMetaType<QList<QVariantMap>>();
    m_clock.start();
    m_apps.setAllowed(m_config.allowed);
    m_watcher->setConnection(m_session);
    m_watcher->setWatchMode(QDBusServiceWatcher::WatchForUnregistration);
    connect(m_watcher, &QDBusServiceWatcher::serviceUnregistered, this, &Scheduler::onOwnerGone);

    m_timer.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, [this] {
        if (m_nextTick && now() + TimerLagMs >= m_config.grid.timeOf(m_nextTick)) {
            runWindow(Cause::Timer);
        } else {
            armTimer();
        }
    });
    m_deadlineTimer.setSingleShot(true);
    connect(&m_deadlineTimer, &QTimer::timeout, this, &Scheduler::checkDeadlines);
    connect(&m_power, &PowerState::changed, this, &Scheduler::onPowerState);
    connect(&m_power, &PowerState::restarted, this, &Scheduler::forgetWakeups);
    connect(&m_power, &PowerState::returned, this, &Scheduler::planWakeups);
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
    connect(&m_resumeTimer, &QTimer::timeout, this, &Scheduler::catchUp);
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
    const qint64 tickNow = m_config.grid.tickOf(now());
    m_lastLargeTick = tickNow;
    m_kept = keptConnections();
    // applications of the allow list with an interval get a place in the large windows without registering
    for (auto it = m_config.allowed.cbegin(); it != m_config.allowed.cend(); ++it) {
        if (it->interval && !it->always) {
            auto *registration = new Registration(this, m_nextId++, QString(), it.key(), QString());
            registration->requestedS = it->interval;
            registration->largeOnly = true;
            registration->network = it->network == u"none"_s ? Registration::Network::None
                : it->network == u"wanted"_s ? Registration::Network::Wanted : Registration::Network::Required;
            registration->lastRunTick = tickNow;
            m_registrations.insert(registration->path(), registration);
            regrant(registration, false);
            qCInfo(lcWindow).noquote() << "large window for" << it.key() << "every" << registration->ticks * m_config.grid.tickS << "s";
        }
    }
    replan();
    if (m_radio.blocked()) {
        // left blocked by a previous instance
        qCInfo(lcWindow) << "Wi-Fi radio on again";
        m_radio.unblock();
    }
    qCInfo(lcWindow) << "tick" << m_config.grid.tickS << "s, large window every" << m_config.grid.largeS() << "s, budget"
                     << m_config.budgetTickMs << "/" << m_config.budgetMs << "ms, all applications in the large window:"
                     << m_config.thawAll;
    return true;
}

void Scheduler::stop()
{
    // Wakeups left at the power manager would still wake the system, and nobody would end those wakeups early.
    QList<uint> cookies;
    if (m_cookie) {
        cookies << m_cookie;
    }
    for (const Registration *registration : std::as_const(m_registrations)) {
        for (const Registration::Exact &exact : registration->exact) {
            if (exact.cookie) {
                cookies << exact.cookie;
            }
        }
    }
    for (uint cookie : std::as_const(cookies)) {
        auto clear = QDBusMessage::createMethodCall(PowerDevilService, PowerDevilPath, PowerDevilInterface, u"clearWakeup"_s);
        clear << int(cookie);
        m_session.call(clear, QDBus::Block, 1000);
    }
    m_cookie = 0;
    m_apps.thawAll(true);
    if (m_radio.blocked()) {
        qCInfo(lcWindow) << "Wi-Fi radio on again";
        m_radio.unblock();
    }
}

QStringList Scheduler::features() const
{
    QStringList features{u"windows"_s, u"grant"_s, u"extend"_s, u"exact"_s};
    if (m_packets.available()) {
        features << u"packets"_s;
    }
    return features;
}

qulonglong Scheduler::nextWindow() const
{
    return m_nextTick > 0 ? qulonglong(m_config.grid.timeOf(m_nextTick) / 1000) : 0;
}

// connections that usually stay up while the system sleeps: mobile data, Wi-Fi only with wake-on-WLAN
uint Scheduler::keptConnections() const
{
    uint kinds = m_network.kinds();
    if (kinds & NetworkMonitor::Wifi) {
        const auto links = m_network.activeWifi();
        const bool kept = std::any_of(links.cbegin(), links.cend(), [](const NetworkMonitor::WifiLink &link) {
            return WifiRadio::wowlan(link.interface) != WifiRadio::Wowlan::Off;
        });
        if (!kept) {
            kinds &= ~NetworkMonitor::Wifi;
        }
    }
    return kinds;
}

std::optional<Apps::Allowed> Scheduler::rightsOf(const Registration *registration) const
{
    if (const auto allowed = m_apps.allowedFor(registration->appId())) {
        return allowed;
    }
    return registration->internal() ? std::nullopt : std::optional(m_config.registered);
}

// Without an entry in the allow list only an application that registered and asked for it runs for packets.
bool Scheduler::mayRunForPackets(const Apps::Unit &unit) const
{
    if (const auto allowed = m_apps.allowedFor(unit.appId)) {
        return allowed->forPackets();
    }
    return m_config.registered.forPackets() && !unit.name.isEmpty()
        && std::any_of(m_registrations.cbegin(), m_registrations.cend(), [&unit](const Registration *registration) {
               return !registration->internal() && registration->unit() == unit.name && registration->wantsPackets;
           });
}

// Shortest interval an application may have; without one of its own the large window, if all applications run in it
// anyway.
uint Scheduler::minIntervalS(const Registration *registration) const
{
    const auto allowed = rightsOf(registration);
    if (allowed && allowed->always) {
        return m_config.grid.tickS;
    }
    if (allowed && allowed->interval) {
        return allowed->interval;
    }
    return m_config.thawAll ? m_config.grid.largeS() : 0;
}

QVariantMap Scheduler::grantOf(const Registration *registration) const
{
    const auto allowed = rightsOf(registration);
    const Plan::Grid &grid = m_config.grid;
    QVariantMap grant;
    grant.insert(u"interval-s"_s, registration->ticks * grid.tickS);
    const qint64 next = Plan::nextDue(registration->ticks, registration->lastRunTick, grid.tickOf(now()));
    grant.insert(u"next-run"_s, qulonglong(next ? grid.timeOf(next) / 1000 : 0));
    grant.insert(u"packets"_s, allowed && allowed->forPackets() && m_packets.available());
    grant.insert(u"exact"_s, allowed && (allowed->exact || allowed->always));
    grant.insert(u"budget-ms"_s, m_config.budgetTickMs);
    grant.insert(u"budget-large-ms"_s, m_config.budgetMs);
    grant.insert(u"kept"_s, m_kept);
    grant.insert(u"stretch"_s, registration->stretch);
    return grant;
}

void Scheduler::regrant(Registration *registration, bool announce)
{
    registration->ticks = Plan::granted(m_config.grid, registration->requestedS, minIntervalS(registration),
                                        registration->largeOnly, registration->stretch);
    if (!registration->setGrant(grantOf(registration)) || !announce || registration->internal()) {
        return;
    }
    qCInfo(lcWindow).noquote() << registration->appId() << "granted" << registration->ticks * m_config.grid.tickS << "s"
                               << (registration->stretch ? u"(stretched %1)"_s.arg(registration->stretch) : QString());
    auto msg = QDBusMessage::createTargetedSignal(registration->owner(), registration->path(), PropertiesInterface,
                                                  u"PropertiesChanged"_s);
    msg << RegistrationInterface << QVariantMap{{u"Grant"_s, registration->grant()}} << QStringList();
    m_session.send(msg);
}

void Scheduler::regrantAll()
{
    m_kept = keptConnections();
    for (Registration *registration : std::as_const(m_registrations)) {
        regrant(registration);
    }
}

// an application that registered itself does not also get the place its entry in the allow list would give it
bool Scheduler::shadowed(const Registration *registration) const
{
    if (!registration->internal()) {
        return false;
    }
    // an application of the allow list that is not running needs no window; the system is not woken for it
    if (m_asleepApps && !m_asleepApps->contains(registration->appId())) {
        return true;
    }
    return std::any_of(m_registrations.cbegin(), m_registrations.cend(), [registration](const Registration *other) {
        return !other->internal() && other->appId() == registration->appId();
    });
}

Registration *Scheduler::registrationOfUnit(const QString &unit) const
{
    if (unit.isEmpty()) {
        return nullptr;
    }
    for (Registration *registration : m_registrations) {
        if (!registration->internal() && registration->unit() == unit) {
            return registration;
        }
    }
    return nullptr;
}

QDBusObjectPath Scheduler::Register(const QVariantMap &options)
{
    const QString owner = calledFromDBus() ? message().service() : QString();
    // who registers is taken from its process, not from what it says: the rights hang on it
    Apps::Unit unit;
    if (m_session.interface() && !owner.isEmpty()) {
        const QDBusReply<uint> pid = m_session.interface()->servicePid(owner);
        if (pid.isValid()) {
            unit = m_apps.unitOfPid(pid.value());
        }
    }
    auto *registration = new Registration(this, m_nextId++, owner, unit.appId, unit.name);
    registration->applyOptions(options);
    registration->lastRunTick = m_config.grid.tickOf(now());
    if (!m_session.registerObject(registration->path(), registration,
                                  QDBusConnection::ExportScriptableSlots | QDBusConnection::ExportScriptableSignals
                                      | QDBusConnection::ExportAllProperties)) {
        delete registration;
        sendErrorReply(QDBusError::Failed, u"cannot export the registration"_s);
        return {};
    }
    m_registrations.insert(registration->path(), registration);
    if (!owner.isEmpty()) {
        m_watcher->addWatchedService(owner);
    }
    regrant(registration, false);
    qCInfo(lcWindow).noquote() << "registered" << (unit.appId.isEmpty() ? u"(no unit)"_s : unit.appId) << registration->name
                               << owner << "asks for" << registration->requestedS << "s, gets"
                               << registration->ticks * m_config.grid.tickS << "s";
    if (!m_windowOpen) {
        replan();
    }
    return QDBusObjectPath(registration->path());
}

QList<QVariantMap> Scheduler::List()
{
    QList<QVariantMap> list;
    for (const Registration *registration : std::as_const(m_registrations)) {
        if (shadowed(registration)) {
            continue;
        }
        QVariantMap entry = grantOf(registration);
        entry.insert(u"app"_s, registration->appId());
        entry.insert(u"name"_s, registration->name);
        entry.insert(u"registered"_s, !registration->internal());
        entry.insert(u"requested-s"_s, qulonglong(registration->requestedS));
        entry.insert(u"overruns"_s, registration->overruns);
        entry.insert(u"last-in-time"_s, qulonglong(registration->lastInTime / 1000));
        entry.insert(u"running"_s, registration->pendingRun != 0);
        list << entry;
    }
    return list;
}

uint Scheduler::Trigger(const QString &app, const QString &reason)
{
    // a tool for people: an application could use it to run as often as it likes
    if (calledFromDBus() && m_session.interface()) {
        const QDBusReply<uint> pid = m_session.interface()->servicePid(message().service());
        if (pid.isValid() && m_apps.unitOfPid(pid.value()).isApp) {
            sendErrorReply(QDBusError::AccessDenied, u"Not for applications"_s);
            return 0;
        }
    }
    uint count = 0;
    const auto registrations = m_registrations.values();
    for (Registration *registration : registrations) {
        if (!registration->internal() && (registration->appId() == app || registration->name == app)
            && soloRun(registration, reason.isEmpty() ? u"test"_s : reason)) {
            ++count;
        }
    }
    return count;
}

void Scheduler::unregister(Registration *registration)
{
    qCInfo(lcWindow).noquote() << "unregistered" << registration->appId() << registration->name;
    for (Registration::Exact &exact : registration->exact) {
        clearExact(exact);
    }
    registration->exact.clear();
    registration->exactQueue.clear();
    m_registrations.remove(registration->path());
    planExact(registration->appId());
    m_session.unregisterObject(registration->path());
    m_toRun.removeAll(registration);
    const QString owner = registration->owner();
    const bool pending = registration->pendingRun != 0;
    const bool solo = registration->solo;
    registration->pendingRun = 0;
    registration->deleteLater();
    if (!owner.isEmpty() && std::none_of(m_registrations.cbegin(), m_registrations.cend(), [&owner](const Registration *other) {
            return other->owner() == owner;
        })) {
        m_watcher->removeWatchedService(owner);
    }
    if (pending) {
        armDeadline();
        if (solo) {
            tryFinishWake();
        } else {
            checkWindowDone();
        }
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

void Scheduler::optionsChanged(Registration *registration)
{
    regrant(registration);
    if (!m_windowOpen) {
        replan();
    }
}

// the large window is wanted for the applications that do not register
bool Scheduler::wantsLarge() const
{
    return m_config.thawAll && m_thawAllWanted;
}

// The next window lies at the first tick at which a registration is due.
void Scheduler::replan()
{
    const Plan::Grid &grid = m_config.grid;
    const qint64 tickNow = grid.tickOf(now());
    qint64 next = 0;
    for (const Registration *registration : std::as_const(m_registrations)) {
        if (!registration->ticks || shadowed(registration)) {
            continue;
        }
        const qint64 due = Plan::nextDue(registration->ticks, registration->lastRunTick, tickNow);
        next = next ? std::min(next, due) : due;
    }
    if (wantsLarge()) {
        const qint64 due = Plan::nextDue(grid.largeEvery, m_lastLargeTick, tickNow);
        next = next ? std::min(next, due) : due;
    }
    m_nextTick = next;
    schedule();
}

void Scheduler::armTimer()
{
    m_timer.stop();
    if (m_nextTick) {
        m_timer.start(std::max<qint64>(0, m_config.grid.timeOf(m_nextTick) + TimerLagMs - now()));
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

// One wakeup at PowerDevil for the windows at a time: the planned one. A request whose reply comes after a newer
// request is dropped again.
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
        qCDebug(lcWindow) << "next window" << when(m_config.grid.timeOf(m_nextTick));
    });
}

// The power manager keeps the wakeups in its memory only. The next one counts its cookies from 1 again: clearing one of
// the old ones could take the wakeup of another program.
void Scheduler::forgetWakeups()
{
    m_cookie = 0;
    m_requestedAt = 0;
    ++m_request;
    m_requestPending = false;
    m_firedCookies.clear();
    for (Registration *registration : std::as_const(m_registrations)) {
        for (Registration::Exact &exact : registration->exact) {
            exact.cookie = 0;
            exact.wake = 0;
            exact.request = ++m_exactRequest;
        }
    }
}

// Everything that is planned, asked of a power manager that does not know it yet
void Scheduler::planWakeups()
{
    qCInfo(lcWindow) << "the power manager is back, asking for the wakeups again";
    if (!m_windowOpen) {
        replan();
    }
    QSet<QString> apps;
    for (const Registration *registration : std::as_const(m_registrations)) {
        if (!registration->exact.isEmpty()) {
            apps.insert(registration->appId());
        }
    }
    for (const QString &appId : std::as_const(apps)) {
        planExact(appId);
    }
}

void Scheduler::ownWakeup(int cookie)
{
    m_firedCookies.insert(uint(cookie));
    if (!m_cookie || uint(cookie) != m_cookie) {
        const auto registrations = m_registrations.values();
        for (Registration *registration : registrations) {
            for (auto it = registration->exact.cbegin(); it != registration->exact.cend(); ++it) {
                if (it->cookie == uint(cookie)) {
                    exactFired(registration, it.key());
                    return;
                }
            }
        }
        qCDebug(lcWindow) << "stale wakeup" << cookie;
        return;
    }
    m_cookie = 0; // fired, PowerDevil forgot it
    m_requestedAt = 0;
    // PowerDevil may call back before logind reports the resume
    if (m_wake.active) {
        // a callback later in a wakeup (PowerDevil also calls back while the system is awake) did not wake it
        m_wake.managed = true;
        WakeEntry *entry = m_log->current();
        if (entry && m_wake.clock.elapsed() < ResumeSettleMs) {
            entry->kind = u"window"_s;
        }
    } else {
        m_ownWakeupPending = true;
    }
    runWindow(Cause::OwnWakeup);
    tryFinishWake();
}

// a run that is due soon happens now, when the system is awake for something else
bool Scheduler::early(const Registration *registration, qint64 tick) const
{
    if (!registration->ticks) {
        return false;
    }
    const Plan::Grid &grid = m_config.grid;
    const qint64 next = Plan::nextDue(registration->ticks, registration->lastRunTick, tick);
    return grid.timeOf(next) - now() <= qint64(m_config.earlyShare * registration->ticks * grid.tickS * 1000);
}

// The system woke up for something else, or a tick was missed: runs that are overdue or due soon happen now.
void Scheduler::catchUp()
{
    if (m_windowOpen || m_preparingSleep) {
        return;
    }
    const Plan::Grid &grid = m_config.grid;
    const qint64 tickNow = grid.tickOf(now());
    bool any = wantsLarge() && tickNow - m_lastLargeTick >= grid.largeEvery;
    for (const Registration *registration : std::as_const(m_registrations)) {
        if (any) {
            break;
        }
        if (!shadowed(registration)
            && (Plan::due(registration->ticks, registration->lastRunTick, tickNow) || early(registration, tickNow))) {
            any = true;
        }
    }
    if (any) {
        runWindow(Cause::Early);
    }
}

void Scheduler::runWindow(Cause cause)
{
    if (m_windowOpen) {
        if (cause == Cause::OwnWakeup) {
            // the window before the sleep is still open when the own wakeup comes: the window follows the resume
            if (m_windowTrigger == Cause::Switch) {
                m_ownWindowAfterSwitch = true;
            } else {
                m_windowOwnWakeup = true;
            }
        }
        return;
    }
    const Plan::Grid &grid = m_config.grid;
    const bool dark = m_power.available() && m_power.state() != PowerState::State::Awake;
    if (cause == Cause::Switch) {
        // the system is about to sleep and Wi-Fi went away: the applications that use the network move their
        // connections to what is left (mobile data) while the sleep inhibitor holds the suspend up
        // applications without registration handle PrepareForSleep themselves
        m_toRun.clear();
        for (Registration *registration : std::as_const(m_registrations)) {
            if (registration->usesNetwork() && !registration->internal() && !registration->pendingRun) {
                m_toRun << registration;
            }
        }
        const qint64 left = m_prepareStart + m_inhibitDelayMaxMs - SleepLockMarginMs - m_clock.elapsed();
        if (m_toRun.isEmpty() || left < SwitchMinBudgetMs) {
            qCInfo(lcWindow) << "no window before the sleep:" << m_toRun.size() << "registrations use the network,"
                             << left << "ms left";
            m_toRun.clear();
            finishBeforeSleep();
            return;
        }
        m_windowStart = now();
        m_windowOpen = true;
        m_windowOwnWakeup = false;
        m_windowLarge = false;
        m_windowDark = false;
        m_windowTrigger = cause;
        ++m_window;
        qCInfo(lcWindow) << "window" << m_window << "( Wi-Fi gone before the sleep )" << m_toRun.size() << "use the network";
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
            startRuns(m_network.kinds(), true);
        });
        return;
    }

    const qint64 tickNow = grid.tickOf(now() + TickSlackMs);
    // the large window: at its place on the grid, or overdue, or early with the runs that are caught up
    const qint64 nextLarge = Plan::nextDue(grid.largeEvery, m_lastLargeTick, tickNow);
    bool large = Plan::due(grid.largeEvery, m_lastLargeTick, tickNow) && (grid.isLarge(tickNow) || wantsLarge());
    qint64 largeTick = tickNow;
    if (!large && cause == Cause::Early && wantsLarge()
        && grid.timeOf(nextLarge) - now() <= qint64(m_config.earlyShare * grid.largeS() * 1000)) {
        large = true;
        largeTick = nextLarge;
    }
    m_toRun.clear();
    for (Registration *registration : std::as_const(m_registrations)) {
        if (shadowed(registration)) {
            continue;
        }
        if (Plan::due(registration->ticks, registration->lastRunTick, tickNow)) {
            registration->lastRunTick = tickNow;
        } else if (cause == Cause::Early && early(registration, tickNow)) {
            registration->lastRunTick = Plan::nextDue(registration->ticks, registration->lastRunTick, tickNow);
        } else {
            continue;
        }
        if (registration->ticks >= grid.largeEvery && Plan::due(grid.largeEvery, m_lastLargeTick, tickNow)) {
            large = true;
        }
        m_toRun << registration;
    }
    if (large) {
        m_lastLargeTick = largeTick;
    }
    const bool others = large && dark && m_config.thawAll && m_apps.anyFrozen();
    static const char *const names[] = {"own wakeup", "timer", "early", "switch"};
    if (m_toRun.isEmpty() && !others) {
        qCDebug(lcWindow) << "tick" << when(grid.timeOf(tickNow)) << "(" << names[int(cause)] << "): nothing due";
        replan();
        return;
    }
    m_windowTick = tickNow;
    m_windowStart = now();
    m_windowOpen = true;
    m_windowOwnWakeup = cause == Cause::OwnWakeup;
    m_windowLarge = large;
    m_windowDark = dark;
    m_windowTrigger = cause;
    m_windowBudgetMs = large ? m_config.budgetMs : m_config.budgetTickMs;
    ++m_window;
    qCInfo(lcWindow).noquote() << "window" << m_window << "(" << names[int(cause)] << (large ? "large" : "tick")
                               << when(grid.timeOf(tickNow)) << ")" << m_toRun.size() << "due";
    if (WakeEntry *entry = m_log->current(); entry && entry->kind == u"window"_s && entry->source.isEmpty()) {
        entry->source = large ? u"large"_s : u"tick"_s;
    }

    // the next window is planned now, so that it is armed whatever happens in this one
    replan();

    const bool usesNetwork = std::any_of(m_toRun.cbegin(), m_toRun.cend(), [](const Registration *registration) {
        return registration->usesNetwork();
    });
    uint kinds = 0;
    if (!usesNetwork) {
        startRuns(m_network.kinds(), false);
        return;
    }
    // no check when the connections are the ones the last check confirmed: the applications test their own
    // connection anyway
    if (m_network.settled(&kinds)) {
        startRuns(kinds, false);
        return;
    }
    // else Run only once the internet is known to be reachable, with network 0 after the wait
    m_waitingForNetwork = true;
    const uint window = m_window;
    m_network.checkReachable(int(large ? m_config.networkWaitMs : m_config.networkWaitTickMs), [this, window](bool reachable) {
        if (!m_windowOpen || window != m_window) {
            return;
        }
        if (!reachable) {
            qCInfo(lcWindow) << "window" << m_window << "no reachable network after" << now() - m_windowStart << "ms";
        }
        startRuns(reachable ? m_network.kinds() : 0, reachable);
    });
}

void Scheduler::startRuns(uint network, bool checked)
{
    m_waitingForNetwork = false;
    if (!m_windowOpen) {
        return;
    }
    const bool beforeSleep = m_windowTrigger == Cause::Switch;
    if (beforeSleep) {
        const qint64 left = m_prepareStart + m_inhibitDelayMaxMs - SleepLockMarginMs - m_clock.elapsed();
        m_windowBudgetMs = uint(std::clamp<qint64>(left, 0, m_config.switchBudgetMs));
    }
    const qint64 waited = now() - m_windowStart;
    // the time of the window starts with the runs, the wait for the network does not count
    for (Registration *registration : std::as_const(m_toRun)) {
        if (!registration->internal()) {
            // an application busy with a run (a packet came) reads what is there anyway
            if (!registration->pendingRun) {
                thawOwner(registration);
                sendRun(registration, beforeSleep ? u"network-change"_s : u"window"_s, m_windowBudgetMs, network, checked);
            }
            continue;
        }
        // an application that does not register: without a reachable network it would only wait for it
        const Apps::Unit unit = m_apps.unitOfApp(registration->appId());
        if (unit.name.isEmpty() || (registration->network == Registration::Network::Required && !network)) {
            continue;
        }
        startWork(unit.name, m_apps.cgroupOfUnit(unit.name), unit.appId, std::nullopt, {registration, true}, int(m_config.idleMs),
                  int(m_windowBudgetMs));
    }
    if (m_windowLarge && m_windowDark && m_config.thawAll && !beforeSleep) {
        thawRest();
    }
    qCInfo(lcWindow) << "window" << m_window << "runs" << m_toRun.size() << "after" << waited << "ms, network" << network
                     << (checked ? "(checked)" : "") << "budget" << m_windowBudgetMs << "ms";
    armDeadline();
    checkWindowDone();
}

// In the large window the frozen applications that do not register run as well, until they are idle.
void Scheduler::thawRest()
{
    const auto units = m_apps.units();
    QStringList thawed;
    for (const Apps::Unit &unit : units) {
        if (!unit.isApp || !m_apps.isFrozen(unit.name) || registrationOfUnit(unit.name)) {
            continue;
        }
        const bool atWork = std::any_of(m_work.keyBegin(), m_work.keyEnd(), [&unit](const AppWork *work) {
            return work->unit() == unit.name;
        });
        if (atWork) {
            continue;
        }
        thawed << unit.appId;
        startWork(unit.name, m_apps.cgroupOfUnit(unit.name), unit.appId, std::nullopt, {nullptr, true},
                  int(m_config.thawAllIdleMs), int(m_windowBudgetMs));
    }
    if (!thawed.isEmpty()) {
        qCInfo(lcWindow).noquote() << "window" << m_window << "thaws" << thawed.join(u", "_s);
    }
}

// a registered application may be frozen (the system slept): it gets its run
void Scheduler::thawOwner(Registration *registration)
{
    const QString &unit = registration->unit();
    if (!unit.isEmpty() && m_apps.isFrozen(unit)) {
        qCInfo(lcWindow).noquote() << "thawing" << unit << "for its run";
        m_apps.thaw(unit);
        m_thawedForWake.insert(unit);
    }
}

void Scheduler::sendRun(Registration *registration, const QString &reason, uint budgetMs, uint network, bool checked,
                        const QVariantMap &extra)
{
    const bool awake = m_power.available() && m_power.state() == PowerState::State::Awake;
    registration->pendingRun = ++m_runId;
    registration->solo = false;
    registration->counted = m_power.available() && !awake && reason != u"network-change"_s;
    registration->runStart = m_clock.elapsed();
    registration->deadline = registration->runStart + budgetMs;
    QVariantMap info = extra;
    info.insert(u"reason"_s, reason);
    info.insert(u"budget-ms"_s, budgetMs);
    info.insert(u"network"_s, network);
    info.insert(u"network-checked"_s, checked);
    info.insert(u"awake"_s, awake);
    info.insert(u"large"_s, m_windowOpen && m_windowLarge);
    auto msg = QDBusMessage::createTargetedSignal(registration->owner(), registration->path(), RegistrationInterface, u"Run"_s);
    msg << registration->pendingRun << info;
    m_session.send(msg);
}

// A run outside the windows: data that woke the system, an exact time, a test.
bool Scheduler::soloRun(Registration *registration, const QString &reason, const QVariantMap &extra)
{
    if (registration->pendingRun) {
        return false;
    }
    thawOwner(registration);
    sendRun(registration, reason, m_config.budgetMs, m_network.kinds(), false, extra);
    registration->solo = true;
    qCInfo(lcWindow).noquote() << "run" << registration->pendingRun << "for" << registration->appId() << "(" << reason << ")";
    armDeadline();
    return true;
}

void Scheduler::done(Registration *registration, uint run)
{
    if (!run || registration->pendingRun != run) {
        return;
    }
    qCInfo(lcWindow).noquote() << "run" << run << registration->appId() << "done after"
                               << m_clock.elapsed() - registration->runStart << "ms";
    runEnded(registration, true);
}

uint Scheduler::extend(Registration *registration, uint run, uint ms)
{
    if (!run || registration->pendingRun != run) {
        return 0;
    }
    // up to the time of a large window in total; nothing in the window before the sleep, logind does not wait
    const bool beforeSleep = !registration->solo && m_windowOpen && m_windowTrigger == Cause::Switch;
    const qint64 latest = beforeSleep ? registration->deadline : registration->runStart + m_config.budgetMs;
    const qint64 deadline = std::clamp(registration->deadline + qint64(ms), registration->deadline, std::max(latest, registration->deadline));
    const uint granted = uint(deadline - registration->deadline);
    registration->deadline = deadline;
    qCInfo(lcWindow).noquote() << "run" << run << registration->appId() << "asks for" << ms << "ms more, gets" << granted;
    armDeadline();
    return granted;
}

// A run that takes longer than its time stretches the interval of the application by a step. A step is taken back
// by a run that ends in time once the time of a large window has passed without another long run: an application
// that is slow now and then runs less often for a while, one that keeps being slow ends up in the large windows,
// and none loses those.
void Scheduler::runEnded(Registration *registration, bool inTime)
{
    const bool solo = registration->solo;
    const uint before = registration->stretch;
    registration->pendingRun = 0;
    registration->solo = false;
    if (inTime) {
        registration->lastInTime = now();
        if (registration->stretch && now() - registration->stretchedAt >= qint64(m_config.grid.largeS()) * 1000) {
            --registration->stretch;
            registration->stretchedAt = now();
        }
    } else if (registration->counted) {
        ++registration->overruns;
        registration->stretchedAt = now();
        if (registration->ticks && registration->ticks < m_config.grid.largeEvery) {
            ++registration->stretch;
        }
    }
    if (registration->stretch != before) {
        regrant(registration);
    }
    startQueuedExact(registration);
    armDeadline();
    if (solo) {
        if (!m_windowOpen && registration->stretch != before) {
            replan();
        }
        tryFinishWake();
    } else {
        checkWindowDone();
    }
}

void Scheduler::armDeadline()
{
    qint64 earliest = 0;
    for (const Registration *registration : std::as_const(m_registrations)) {
        if (registration->pendingRun && (!earliest || registration->deadline < earliest)) {
            earliest = registration->deadline;
        }
    }
    if (earliest) {
        m_deadlineTimer.start(int(std::max<qint64>(0, earliest - m_clock.elapsed())));
    } else {
        m_deadlineTimer.stop();
    }
}

void Scheduler::checkDeadlines()
{
    const qint64 t = m_clock.elapsed();
    const auto registrations = m_registrations.values();
    for (Registration *registration : registrations) {
        if (m_registrations.contains(registration->path()) && registration->pendingRun && registration->deadline <= t) {
            qCInfo(lcWindow).noquote() << "run" << registration->pendingRun << registration->appId() << "no answer after"
                                       << t - registration->runStart << "ms";
            runEnded(registration, false);
        }
    }
    armDeadline();
}

void Scheduler::checkWindowDone()
{
    if (!m_windowOpen || m_waitingForNetwork) {
        return;
    }
    const bool running = std::any_of(m_toRun.cbegin(), m_toRun.cend(), [](const Registration *registration) {
        return registration->pendingRun && !registration->solo;
    });
    const bool working = std::any_of(m_work.cbegin(), m_work.cend(), [](const Work &work) {
        return work.window;
    });
    if (!running && !working) {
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
        if (it->window) {
            it.key()->deleteLater();
            it = m_work.erase(it);
        } else {
            ++it;
        }
    }
    m_network.cancelReachable();
    m_waitingForNetwork = false;
    // runs still open here were cut by the system (it suspends or resumed), not by their time
    for (Registration *registration : std::as_const(m_toRun)) {
        if (registration->pendingRun && !registration->solo) {
            registration->pendingRun = 0;
            requeueExact(registration);
        }
    }
    m_toRun.clear();
    m_windowOpen = false;
    armDeadline();
    qCInfo(lcWindow) << "window" << m_window << "ends after" << now() - m_windowStart << "ms:" << reason;
    const bool own = m_windowOwnWakeup;
    m_windowOwnWakeup = false;
    if (m_windowTrigger == Cause::Switch) {
        finishBeforeSleep();
        return;
    }
    regrantAll();
    replan();
    if (own) {
        // the window woke the system: it may sleep again once nothing else holds it up
        m_wake.managed = true;
    }
    tryFinishWake();
}

uint Scheduler::scheduleExact(Registration *registration, qulonglong time, QString *error)
{
    const auto allowed = rightsOf(registration);
    if (!allowed || !(allowed->exact || allowed->always)) {
        *error = u"This application may not ask for runs at exact times"_s;
        return 0;
    }
    const QString appId = registration->appId();
    qsizetype open = 0;
    for (const Registration *other : std::as_const(m_registrations)) {
        if (!other->internal() && other->appId() == appId) {
            open += other->exact.size() + other->exactQueue.size();
        }
    }
    if (open >= MaxExact) {
        qCWarning(lcWindow).noquote() << appId << "has" << open << "exact times open, no more";
        *error = u"Too many exact times"_s;
        return 0;
    }
    // a time in the past is now; the upper limit keeps the times in milliseconds within their type
    const qulonglong at = std::clamp<qulonglong>(time, qulonglong(now() / 1000), qulonglong(std::numeric_limits<qint64>::max() / 2000));
    const uint id = ++m_exactId;
    registration->exact.insert(id, {.at = at});
    planExact(appId);
    return id;
}

// The user decides about an application with an entry in the allow list; exact times of all others are spaced.
bool Scheduler::spacesExact(const QString &appId) const
{
    return !m_apps.allowedFor(appId);
}

// Exact times do not get around the shortest interval an application without an entry may have.
uint Scheduler::exactGapS() const
{
    const uint interval = m_config.registered.interval;
    return std::max(interval ? interval : m_config.grid.largeS(), m_config.grid.tickS);
}

// Plans the exact times of an application, over all its registrations. Between two wakeups for them lies at least
// the shortest interval: the first time is kept exactly, times that follow within the interval come together at its
// end. So times further apart than that are always exact, equal times come together, and none comes later than an
// interval. A time planned differently than before is asked of the power manager again.
void Scheduler::planExact(const QString &appId)
{
    struct Entry {
        Registration *registration;
        uint id;
        qulonglong at;
    };
    QList<Entry> entries;
    for (Registration *registration : std::as_const(m_registrations)) {
        if (registration->internal() || registration->appId() != appId) {
            continue;
        }
        for (auto it = registration->exact.cbegin(); it != registration->exact.cend(); ++it) {
            entries << Entry{registration, it.key(), it->at};
        }
    }
    std::sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b) {
        return a.at != b.at ? a.at < b.at : a.id < b.id;
    });
    const bool spaced = spacesExact(appId);
    const uint gap = exactGapS();
    // the clock was set back: what lies in the future does not count
    qulonglong last = m_lastExact.value(appId);
    if (last > qulonglong(now() / 1000) + gap) {
        last = 0;
    }
    qulonglong slot = 0;
    for (const Entry &entry : std::as_const(entries)) {
        qulonglong wake = entry.at;
        if (spaced) {
            if (!slot || entry.at > slot) {
                slot = last ? std::max(entry.at, last + gap) : entry.at;
                last = slot;
            }
            wake = slot;
        }
        Registration::Exact &exact = entry.registration->exact[entry.id];
        if (exact.wake == wake) {
            continue;
        }
        clearExact(exact);
        exact.wake = wake;
        requestExact(entry.registration, entry.id);
    }
}

void Scheduler::clearExact(Registration::Exact &exact)
{
    if (exact.cookie) {
        auto clear = QDBusMessage::createMethodCall(PowerDevilService, PowerDevilPath, PowerDevilInterface, u"clearWakeup"_s);
        clear << int(exact.cookie);
        m_session.call(clear, QDBus::NoBlock);
        exact.cookie = 0;
    }
}

// every exact time is a wakeup of its own at the power manager
void Scheduler::requestExact(Registration *registration, uint id)
{
    Registration::Exact &exact = registration->exact[id];
    const quint64 request = exact.request = ++m_exactRequest;
    const qulonglong at = std::max<qulonglong>(exact.wake, qulonglong(now() / 1000) + MinWakeupLeadS);
    auto msg = QDBusMessage::createMethodCall(PowerDevilService, PowerDevilPath, PowerDevilInterface, u"scheduleWakeup"_s);
    msg << Service << QDBusObjectPath(WakeupPath) << at;
    auto *watcher = new QDBusPendingCallWatcher(m_session.asyncCall(msg), this);
    const QPointer<Registration> guard(registration);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, guard, id, request](QDBusPendingCallWatcher *watcher) {
        watcher->deleteLater();
        const QDBusPendingReply<uint> reply = *watcher;
        const bool current = guard && m_registrations.contains(guard->path()) && guard->exact.contains(id)
            && guard->exact.value(id).request == request;
        if (reply.isError()) {
            qCWarning(lcWindow) << "no wakeup for an exact time, PowerDevil:" << reply.error().message();
            if (current) {
                // asked for again when the times are planned next
                guard->exact[id].wake = 0;
            }
            return;
        }
        if (!current) {
            auto clear = QDBusMessage::createMethodCall(PowerDevilService, PowerDevilPath, PowerDevilInterface, u"clearWakeup"_s);
            clear << int(reply.value());
            m_session.call(clear, QDBus::NoBlock);
            return;
        }
        Registration::Exact &exact = guard->exact[id];
        exact.cookie = reply.value();
        const QString asked = exact.wake > exact.at ? u"(asked for %1)"_s.arg(when(qint64(exact.at) * 1000)) : QString();
        qCInfo(lcWindow).noquote() << "exact time" << id << "for" << guard->appId() << "at" << when(qint64(exact.wake) * 1000)
                                   << asked;
    });
}

void Scheduler::cancelExact(Registration *registration, uint id)
{
    registration->exactQueue.removeAll(id);
    const auto it = registration->exact.find(id);
    if (it == registration->exact.end()) {
        return;
    }
    clearExact(*it);
    registration->exact.erase(it);
    planExact(registration->appId());
}

void Scheduler::exactFired(Registration *registration, uint id)
{
    const QString appId = registration->appId();
    const qulonglong slot = registration->exact.value(id).wake;
    if (m_wake.active) {
        m_wake.managed = true;
        if (m_wake.clock.elapsed() < ResumeSettleMs) {
            if (WakeEntry *entry = m_log->current()) {
                entry->kind = u"window"_s;
                entry->source = u"exact"_s;
                entry->app = appId;
            }
        }
    } else {
        m_ownWakeupPending = true;
    }
    // this wakeup is for all exact times of the application planned for it
    QList<Registration *> due;
    if (spacesExact(appId)) {
        const uint gap = exactGapS();
        const qulonglong t = qulonglong(now() / 1000);
        m_lastExact.removeIf([t, gap](const auto &it) {
            return it.value() + gap < t;
        });
        // a wakeup a moment late (it was asked for on short notice) does not put off the next one
        m_lastExact.insert(appId, t > slot + MinWakeupLeadS ? t : slot);
        for (Registration *other : std::as_const(m_registrations)) {
            if (other->internal() || other->appId() != appId) {
                continue;
            }
            QList<uint> ids;
            for (auto it = other->exact.begin(); it != other->exact.end();) {
                if (it->wake > slot) {
                    ++it;
                    continue;
                }
                if (it.key() != id) {
                    clearExact(*it);
                }
                ids << it.key();
                it = other->exact.erase(it);
            }
            if (!ids.isEmpty()) {
                std::sort(ids.begin(), ids.end());
                other->exactQueue << ids;
                due << other;
            }
        }
        qCInfo(lcWindow).noquote() << "exact times of" << appId << "due";
    } else {
        registration->exact.remove(id);
        registration->exactQueue << id;
        due << registration;
    }
    for (Registration *other : std::as_const(due)) {
        other->exactSince = 0;
        startQueuedExact(other);
    }
    planExact(appId);
}

// The exact times that came get their runs one after another. Spaced ones share the time of a large window, so that
// many of them do not add up: what is left then comes with the next wakeup for them.
void Scheduler::startQueuedExact(Registration *registration)
{
    if (registration->pendingRun || registration->exactQueue.isEmpty()) {
        return;
    }
    if (!registration->exactSince) {
        registration->exactSince = std::max<qint64>(1, m_clock.elapsed());
    } else if (spacesExact(registration->appId()) && m_clock.elapsed() - registration->exactSince >= m_config.budgetMs) {
        requeueExact(registration);
        return;
    }
    soloRun(registration, u"exact"_s, {{u"exact-id"_s, registration->exactQueue.takeFirst()}});
}

void Scheduler::requeueExact(Registration *registration)
{
    if (registration->exactQueue.isEmpty()) {
        return;
    }
    const QList<uint> ids = std::exchange(registration->exactQueue, {});
    for (uint id : ids) {
        registration->exact.insert(id, {.at = qulonglong(now() / 1000)});
    }
    planExact(registration->appId());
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
    const bool usesNetwork = std::any_of(m_registrations.cbegin(), m_registrations.cend(), [](const Registration *registration) {
        return registration->usesNetwork() && !registration->internal();
    });
    if (!usesNetwork) {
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
    runWindow(Cause::Switch);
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
    if (m_asleep) {
        // still about the wakeup before this sleep, or about nothing new
        if (!resumeReported()) {
            return;
        }
        // the power manager may report the resume before logind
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
    // a fresh start for the applications whose runs took too long
    bool changed = m_thawAllWanted || m_asleepApps.has_value();
    m_thawAllWanted = false;
    m_asleepApps.reset();
    for (Registration *registration : std::as_const(m_registrations)) {
        if (registration->stretch) {
            registration->stretch = 0;
            regrant(registration);
            changed = true;
        }
    }
    if (changed && !m_windowOpen) {
        replan();
    }
    // the work of the applications goes on without lull holding the system up
    for (auto it = m_work.begin(); it != m_work.end();) {
        if (!it->registration) {
            it.key()->deleteLater();
            it = m_work.erase(it);
        } else {
            ++it;
        }
    }
    if (m_wake.active && m_wake.dark) {
        m_wake.dark = false;
        if (WakeEntry *entry = m_log->current()) {
            entry->outcome = u"display on"_s;
        }
        m_wake.waitingForPacket = false;
        m_packetTimer.stop();
        releaseWakeLock();
    }
    checkWindowDone();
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
    // a wakeup of ours fired with it, its callback is on the way
    const bool expected = known && std::any_of(wakeup.cookies.cbegin(), wakeup.cookies.cend(), [this](uint cookie) {
        if (cookie == m_cookie || m_firedCookies.contains(cookie)) {
            return true;
        }
        return std::any_of(m_registrations.cbegin(), m_registrations.cend(), [cookie](const Registration *registration) {
            return std::any_of(registration->exact.cbegin(), registration->exact.cend(), [cookie](const Registration::Exact &exact) {
                return exact.cookie == cookie;
            });
        });
    });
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
    if (own && m_windowOpen) {
        entry.source = m_windowLarge ? u"large"_s : u"tick"_s;
    }
    m_log->begin(entry);

    // without the wake state a wakeup counts as dark (windows end as before) but nothing is frozen or thawed
    m_wake.dark = !known || m_power.state() == PowerState::State::Dark;
    qCInfo(lcWindow).noquote() << "resumed:" << entry.kind << entry.source << (!known ? "no wake state" : m_wake.dark ? "display off" : "display on");
    if (!m_wake.dark) {
        awake();
        if (!own && !expected) {
            catchUp();
        }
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
                if (m_apps.isFrozen(unit.name) && mayRunForPackets(unit)) {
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
    // runs that are overdue or due soon happen in this wakeup; without the wake state the callback of an own wakeup
    // may still come
    if (!own && !expected) {
        if (known) {
            catchUp();
        } else {
            m_resumeTimer.start();
        }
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
        if (!it->window) {
            it.key()->deleteLater();
            it = m_work.erase(it);
        } else {
            ++it;
        }
    }
    releaseWakeLock();
}

// A registered application that asked for it gets a run for data that woke the system, if it may. The packet names
// the unit, not which of its registrations the data is for: all that asked for packets get a run, and the wakeup
// lasts until all are done.
bool Scheduler::packetRuns(const Apps::Unit &unit)
{
    if (unit.name.isEmpty() || !mayRunForPackets(unit)) {
        return false;
    }
    bool any = false;
    for (Registration *registration : std::as_const(m_registrations)) {
        if (!registration->internal() && registration->unit() == unit.name && registration->wantsPackets) {
            // one that is busy with a run reads what is there anyway
            soloRun(registration, u"packet"_s);
            any = true;
        }
    }
    return any;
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
        if (!mayRunForPackets(unit)) {
            qCInfo(lcWindow).noquote() << "packet on" << packet.interface << "for" << receiver << "after" << after
                                       << "ms: application not allowed to run now";
            if (entry) {
                entry->outcome = u"not allowed"_s;
            }
            tryFinishWake();
            return;
        }
        if (entry) {
            entry->outcome = u"application"_s;
        }
        if (packetRuns(unit)) {
            qCInfo(lcWindow).noquote() << "packet on" << packet.interface << "for" << receiver << "after" << after << "ms: run";
            return;
        }
        qCInfo(lcWindow).noquote() << "packet on" << packet.interface << "for" << receiver << "after" << after
                                   << "ms: waiting until it is done";
        startWork(unit.name, packet.cgroup, unit.appId, socket, {}, int(m_config.idleMs), int(m_config.busyLimitMs));
        return;
    }
    if (entry) {
        entry->outcome = u"service"_s;
    }
    if (packetRuns(unit)) {
        qCInfo(lcWindow).noquote() << "packet on" << packet.interface << "for" << receiver << "after" << after << "ms: run";
        return;
    }
    qCInfo(lcWindow).noquote() << "packet on" << packet.interface << "for" << receiver << "after" << after
                               << "ms: service, waiting until it read the data";
    startWork(unit.name, packet.cgroup, receiver, socket, {}, int(m_config.serviceIdleMs), int(m_config.busyLimitMs));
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
        if (!mayRunForPackets(unit)) {
            return;
        }
        if (packetRuns(unit)) {
            return;
        }
        qCInfo(lcWindow).noquote() << "packet on" << packet.interface << "for" << unit.appId << "after"
                                   << m_wake.clock.elapsed() << "ms: waiting until it is done as well";
        startWork(unit.name, packet.cgroup, unit.appId, socket, {}, int(m_config.idleMs), int(m_config.busyLimitMs));
        return;
    }
    if (packetRuns(unit)) {
        return;
    }
    // A service is never frozen and reads what arrives by itself. Only a wakeup by the network waits for it: there
    // the data is what the system woke up for. In a wakeup for a window it would be held up at every tick by the
    // background traffic of the network (name resolution, router advertisements).
    if (m_wake.interfaces.isEmpty()) {
        return;
    }
    qCInfo(lcWindow).noquote() << "packet on" << packet.interface << "for" << unit.appId << "after"
                               << m_wake.clock.elapsed() << "ms: service, waiting until it read the data as well";
    startWork(unit.name, packet.cgroup, unit.appId, socket, {}, int(m_config.serviceIdleMs), int(m_config.busyLimitMs));
}

void Scheduler::startWork(const QString &unit, const QString &cgroup, const QString &appId, std::optional<AppWork::Socket> socket,
                          Work kind, int idleMs, int limitMs)
{
    if (m_apps.isFrozen(unit)) {
        m_apps.thaw(unit);
    }
    m_thawedForWake.insert(unit);
    auto *work = new AppWork(unit, cgroup, appId, socket, idleMs, limitMs, this);
    m_work.insert(work, kind);
    connect(work, &AppWork::finished, this, [this, work](const QString &reason) {
        const auto it = m_work.find(work);
        if (it == m_work.end()) {
            return;
        }
        const bool window = it->window;
        m_work.erase(it);
        work->deleteLater();
        qCInfo(lcWindow).noquote() << work->appId() << "done after" << work->elapsed() << "ms (" << reason << ")";
        if (m_work.isEmpty()) {
            m_workTimer.stop();
        }
        if (window) {
            checkWindowDone();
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

// A dark wakeup lull manages ends when nothing holds it up any more: no packet expected, no window, no run, no
// application at work. PowerDevil then suspends unless something else inhibits it.
void Scheduler::tryFinishWake()
{
    if (!m_wake.active || !m_wake.dark || !m_wake.managed || m_wake.handled || m_preparingSleep) {
        return;
    }
    if (m_wake.waitingForPacket || m_windowOpen || !m_work.isEmpty()
        || std::any_of(m_registrations.cbegin(), m_registrations.cend(), [](const Registration *registration) {
               return registration->pendingRun != 0;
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
        m_firedCookies.clear();
        m_sleepUs = clockUs(CLOCK_MONOTONIC);
        m_sleepBoottimeUs = clockUs(CLOCK_BOOTTIME);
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
        // a run outside a window is cut by the suspend as well
        for (Registration *registration : std::as_const(m_registrations)) {
            registration->pendingRun = 0;
            registration->solo = false;
            // exact times that waited for it wake the system again
            requeueExact(registration);
        }
        armDeadline();
        // what runs now is what can need a window in this sleep: the applications of the allow list among it,
        // and for the large windows those that get frozen and do not register
        {
            const auto units = m_apps.units();
            QSet<QString> running;
            for (const Apps::Unit &unit : units) {
                running.insert(unit.appId);
            }
            m_asleepApps = running;
            if (m_config.thawAll && freezing()) {
                m_thawAllWanted = std::any_of(units.cbegin(), units.cend(), [this](const Apps::Unit &unit) {
                    const auto allowed = m_apps.allowedFor(unit.appId);
                    return unit.isApp && !(allowed && allowed->always) && !registrationOfUnit(unit.name);
                });
            }
        }
        replan();
        beforeSleep();
        return;
    }
    resumed();
    startWakeWhenKnown();
}

// Whether the wake state is the one after the last PrepareForSleep(true). The reports of logind and of the power
// manager come over two buses and in no order between them: when the system goes to sleep again right after a resume,
// the state of that resume may come after the PrepareForSleep(true) of the next sleep. Its time tells them apart.
bool Scheduler::resumeReported() const
{
    if (m_power.state() == PowerState::State::Suspending) {
        return false;
    }
    if (const quint64 resumeUs = m_power.lastWakeup().boottimeUs) {
        return resumeUs > m_sleepBoottimeUs;
    }
    return m_power.sequence() != m_sleepSequence;
}

// The resume, from logind or from the wake state of the power manager, whichever comes first
void Scheduler::resumed()
{
    if (!m_asleep) {
        return;
    }
    m_asleep = false;
    if (m_windowOpen && m_windowTrigger == Cause::Switch) {
        endWindow("system resumed");
    }
    m_freezeRetry.stop();
    releaseSleepLock();
    takeSleepLock();
    m_network.setFrozen(false);
    // resumed: the monotonic timer stood still
    armTimer();
    if (m_ownWindowAfterSwitch) {
        m_ownWindowAfterSwitch = false;
        runWindow(Cause::OwnWakeup);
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
    if (m_power.available() && !resumeReported()) {
        return;
    }
    m_wakePending = false;
    m_stateTimer.stop();
    startWake();
}
