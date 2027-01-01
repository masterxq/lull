// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QDBusConnection>
#include <QDBusContext>
#include <QDBusObjectPath>
#include <QDBusUnixFileDescriptor>
#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QTimer>
#include <QVariantMap>

#include "apps.h"
#include "network.h"
#include "plan.h"
#include "powerstate.h"
#include "wakes.h"
#include "wifi.h"
#include "work.h"

class QDBusServiceWatcher;
class Scheduler;

struct Config {
    // the grid of the windows: a tick (seconds) and how many ticks lie between two large windows
    Plan::Grid grid;
    // time an application has for a run at a tick and in a large window (milliseconds)
    uint budgetTickMs = 3000;
    uint budgetMs = 15000;
    // in the large window all frozen applications run, also those that are not on the allow list
    bool thawAll = true;
    // such an application counts as done after this long without activity (milliseconds)
    uint thawAllIdleMs = 3000;
    // longest wait for a reachable network before Run is sent to applications that use it, in a large window and
    // at a tick (milliseconds)
    uint networkWaitMs = 10000;
    uint networkWaitTickMs = 1000;
    // time the applications that use the network have in the window before the system sleeps when Wi-Fi goes
    // away (milliseconds); at most what logind lets a delay inhibitor hold up the suspend
    uint switchBudgetMs = 4000;
    // Wi-Fi that disconnects for the system sleep stays off until the display is on again
    bool wifiOffWhileDark = true;
    // a run due within this share of its interval happens early when the system woke up for something else
    double earlyShare = 0.25;
    // applications are frozen before the system sleeps and stay so in wakeups that leave the display off
    bool freezeApps = true;
    // an application that handles data or runs in a window without registration is done after this long without
    // activity (milliseconds)
    uint idleMs = 1500;
    // and keeps a wakeup by the network at most this long (milliseconds)
    uint busyLimitMs = 20000;
    // a service (not an application) that received the packet is done after this long without activity
    uint serviceIdleMs = 300;
    // after a wakeup by the network, longest wait for the first packet that reaches a socket (milliseconds)
    uint packetWaitMs = 1500;
    // what a registered application without an entry in the section [allow] may have: all it asks for
    Apps::Allowed registered{.packets = true, .interval = 1, .exact = true};
    // applications with rights of their own: section [allow]
    QHash<QString, Apps::Allowed> allowed;

    static Config load();
};

// One registration (io.github.masterxq.Lull1.Registration)
class Registration : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "io.github.masterxq.Lull1.Registration")
    Q_PROPERTY(QVariantMap Grant READ grant)

public:
    enum class Network { None, Wanted, Required };

    Registration(Scheduler *scheduler, uint id, const QString &owner, const QString &appId, const QString &unit);
    // an application of the allow list with an interval that knows nothing of lull: no owner, no Run; it runs while
    // the window keeps the system awake, until it is idle
    bool internal() const { return m_owner.isEmpty(); }

    QString path() const;
    uint id() const { return m_id; }
    const QString &owner() const { return m_owner; }
    // the application as the allow list names it and its systemd unit, from the process that registered
    const QString &appId() const { return m_appId; }
    const QString &unit() const { return m_unit; }
    QVariantMap grant() const { return m_grant; }
    // true if something but the time of the next run changed
    bool setGrant(const QVariantMap &grant);
    void applyOptions(const QVariantMap &options);
    bool usesNetwork() const { return network != Network::None; }

    // options of the application
    QString name;
    quint64 requestedS = 0;
    Network network = Network::None;
    bool largeOnly = false;
    bool wantsPackets = false;
    uint workMs = 0;

    // interval in ticks as granted now, 0 for no regular runs
    uint ticks = 0;
    // steps the interval is stretched by, see Plan::granted()
    uint stretch = 0;
    // realtime (ms) of the last change of the stretch
    qint64 stretchedAt = 0;
    // tick its last regular run covered (of the registration before the first run)
    qint64 lastRunTick = 0;
    // run it was sent Run for and has not answered yet, 0 if none
    uint pendingRun = 0;
    // the run is not part of a window (a packet, an exact time, a test)
    bool solo = false;
    // the pending run counts when it takes too long (the display was off when it started)
    bool counted = false;
    // start and end of the time of the pending run (monotonic ms)
    qint64 runStart = 0;
    qint64 deadline = 0;
    // runs that took longer than their time, in total and in a row
    uint overruns = 0;
    // realtime (ms since the epoch) of the last run that ended in time, 0 if none
    qint64 lastInTime = 0;
    // exact times by id
    struct Exact {
        // the time asked for and the time planned (seconds since the epoch), see Scheduler::planExact()
        qulonglong at = 0;
        qulonglong wake = 0;
        // cookie of the power manager and number of the newest request for it
        uint cookie = 0;
        quint64 request = 0;
    };
    QHash<uint, Exact> exact;
    // exact times that came and wait for their run, and when the first one of them got it (monotonic ms, 0: none yet)
    QList<uint> exactQueue;
    qint64 exactSince = 0;

public Q_SLOTS:
    Q_SCRIPTABLE void Done(uint run, const QVariantMap &result);
    Q_SCRIPTABLE uint Extend(uint run, uint ms);
    Q_SCRIPTABLE void Update(const QVariantMap &options);
    Q_SCRIPTABLE uint ScheduleExact(qulonglong time, const QVariantMap &options);
    Q_SCRIPTABLE void CancelExact(uint id);
    Q_SCRIPTABLE void Unregister();

Q_SIGNALS:
    // sent as a signal targeted at the owner, see Scheduler::sendRun()
    Q_SCRIPTABLE void Run(uint run, const QVariantMap &info);

private:
    bool fromOwner();

    Scheduler *m_scheduler;
    uint m_id;
    QString m_owner;
    QString m_appId;
    QString m_unit;
    QVariantMap m_grant;
};

// io.github.masterxq.Lull1.Windows and the window logic
class Scheduler : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "io.github.masterxq.Lull1.Windows")
    Q_PROPERTY(QStringList Features READ features)
    Q_PROPERTY(uint Tick READ tick)
    Q_PROPERTY(qulonglong NextWindow READ nextWindow)

public:
    explicit Scheduler(const Config &config, QObject *parent = nullptr);
    bool start();
    // before the service exits
    void stop();

    QStringList features() const;
    uint tick() const { return m_config.grid.tickS; }
    qulonglong nextWindow() const;

    // from Registration
    void done(Registration *registration, uint run);
    uint extend(Registration *registration, uint run, uint ms);
    void optionsChanged(Registration *registration);
    // 0 with the reason in error if it is refused
    uint scheduleExact(Registration *registration, qulonglong time, QString *error);
    void cancelExact(Registration *registration, uint id);
    void unregister(Registration *registration);

public Q_SLOTS:
    Q_SCRIPTABLE QDBusObjectPath Register(const QVariantMap &options);
    // the registrations with what they were granted, for lullctl
    Q_SCRIPTABLE QList<QVariantMap> List();
    // sends Run to the registrations of an application right away; not for applications themselves
    Q_SCRIPTABLE uint Trigger(const QString &app, const QString &reason);

private Q_SLOTS:
    void onOwnerGone(const QString &service);
    void onPrepareForSleep(bool sleeping);

private:
    friend class WakeupReceiver;
    enum class Cause { OwnWakeup, Timer, Early, Switch };
    // the time between a resume and the next suspend
    struct Wake {
        bool active = false;
        // the display stayed off so far
        bool dark = false;
        // lull ends this wakeup (own window, or the network with packet attribution)
        bool managed = false;
        bool handled = false;
        bool waitingForPacket = false;
        QStringList interfaces;
        QElapsedTimer clock;
    };
    // an application lull waits for without a registration telling when it is done
    struct Work {
        Registration *registration = nullptr;
        // part of the open window
        bool window = false;
    };

    // the entry of the user for the application, else what the system allows applications that register
    std::optional<Apps::Allowed> rightsOf(const Registration *registration) const;
    bool mayRunForPackets(const Apps::Unit &unit) const;
    uint minIntervalS(const Registration *registration) const;
    void regrant(Registration *registration, bool announce = true);
    void regrantAll();
    QVariantMap grantOf(const Registration *registration) const;
    bool shadowed(const Registration *registration) const;
    bool wantsLarge() const;
    void replan();
    void schedule();
    void armTimer();
    void clearCookie();
    void runWindow(Cause trigger);
    void startRuns(uint network, bool checked);
    void thawRest();
    void sendRun(Registration *registration, const QString &reason, uint budgetMs, uint network, bool checked,
                 const QVariantMap &extra = {});
    bool soloRun(Registration *registration, const QString &reason, const QVariantMap &extra = {});
    void runEnded(Registration *registration, bool inTime);
    void armDeadline();
    void checkDeadlines();
    void checkWindowDone();
    void endWindow(const char *reason);
    bool early(const Registration *registration, qint64 tick) const;
    void catchUp();
    uint keptConnections() const;
    void ownWakeup(int cookie);
    void forgetWakeups();
    void planWakeups();
    void exactFired(Registration *registration, uint id);
    bool spacesExact(const QString &appId) const;
    uint exactGapS() const;
    void planExact(const QString &appId);
    void requestExact(Registration *registration, uint id);
    void clearExact(Registration::Exact &exact);
    void startQueuedExact(Registration *registration);
    void requeueExact(Registration *registration);
    void takeSleepLock();
    void releaseSleepLock();
    void beforeSleep();
    void afterWifiDown(bool down);
    void onPowerState();
    void awake();
    bool resumeReported() const;
    void resumed();
    void startWakeWhenKnown();
    bool freezing() const;
    void finishBeforeSleep();
    void freezeBeforeSleep();
    void startWake();
    void endWake();
    void onPacket(const PacketReports::Packet &packet);
    void laterPacket(const PacketReports::Packet &packet);
    bool packetRuns(const Apps::Unit &unit);
    void startWork(const QString &unit, const QString &cgroup, const QString &appId, std::optional<AppWork::Socket> socket,
                   Work kind, int idleMs, int limitMs);
    void pollWork();
    void tryFinishWake();
    void takeWakeLock();
    void releaseWakeLock();
    void thawOwner(Registration *registration);
    Registration *registrationOfUnit(const QString &unit) const;

    Config m_config;
    QDBusConnection m_session;
    QDBusConnection m_system;
    QDBusServiceWatcher *m_watcher;
    QHash<QString, Registration *> m_registrations; // by path
    uint m_nextId = 1;
    uint m_runId = 0;
    uint m_exactId = 0;
    quint64 m_exactRequest = 0;
    // last time runs at exact times came (seconds since the epoch) by application; it outlives the registrations
    QHash<QString, qulonglong> m_lastExact;
    // connections that stay up in the sleep, for the grants
    uint m_kept = 0;

    // planned window: its tick, 0 if none
    qint64 m_nextTick = 0;
    // tick of the last large window that ran
    qint64 m_lastLargeTick = 0;
    // applications that do not register are frozen (or will be before the sleep) and get the large window
    bool m_thawAllWanted = false;
    // applications that were running when the system went to sleep; unset while the display is on
    std::optional<QSet<QString>> m_asleepApps;
    // fallback timer while awake (monotonic, stops in suspend)
    QTimer m_timer;
    // PowerDevil cookie of the planned wakeup, 0 if none
    uint m_cookie = 0;
    // time of the newest request to PowerDevil (s since the epoch), its sequence number, reply outstanding
    qulonglong m_requestedAt = 0;
    quint64 m_request = 0;
    bool m_requestPending = false;
    bool m_powerDevil = true;
    // cookies of ours that fired since the last suspend
    QSet<uint> m_firedCookies;

    // the running window
    uint m_window = 0;
    bool m_windowOpen = false;
    bool m_windowOwnWakeup = false;
    bool m_windowLarge = false;
    bool m_windowDark = false;
    qint64 m_windowTick = 0;
    qint64 m_windowStart = 0;
    Cause m_windowTrigger = Cause::Timer;
    uint m_windowBudgetMs = 0;
    QList<Registration *> m_toRun;
    QTimer m_deadlineTimer;
    bool m_waitingForNetwork = false;

    NetworkMonitor m_network;
    WifiRadio m_radio;

    // logind delay inhibitor for sleep, held while awake
    QDBusUnixFileDescriptor m_sleepLock;
    quint64 m_lockRequest = 0;
    // between PrepareForSleep(true) and the release of the inhibitor, and its start (monotonic ms)
    bool m_preparingSleep = false;
    qint64 m_prepareStart = 0;
    QElapsedTimer m_clock;
    // logind InhibitDelayMaxUSec (milliseconds)
    qint64 m_inhibitDelayMaxMs = 5000;

    // the wake state of the power manager
    PowerState m_power;
    // between PrepareForSleep(true) and the resume
    bool m_asleep = false;
    // resumed, the wakeup starts once the power manager says what it is
    bool m_wakePending = false;
    // CLOCK_BOOTTIME (microseconds) at the last PrepareForSleep(true), and the sequence number of the wake state then
    // for a power manager that does not tell the time of a resume
    quint64 m_sleepBoottimeUs = 0;
    quint64 m_sleepSequence = 0;
    // longest wait for the wake state after the resume
    QTimer m_stateTimer;

    // resume seen without a wake state: waiting whether it was our own wakeup before runs are caught up
    QTimer m_resumeTimer;

    Apps m_apps;
    PacketReports m_packets;
    WakeLog *m_log;
    Wake m_wake;
    // PowerDevil called back for our wakeup before logind reported the resume
    bool m_ownWakeupPending = false;
    // and while the window before the sleep was open
    bool m_ownWindowAfterSwitch = false;
    // logind block inhibitor while lull holds a wakeup by the network up
    QDBusUnixFileDescriptor m_wakeLock;
    quint64 m_wakeLockRequest = 0;
    QTimer m_packetTimer;
    // packets reported after the resume but before the wakeup started (the wake state of the power manager comes
    // later than the first report of lull-system)
    QList<PacketReports::Packet> m_earlyPackets;
    // CLOCK_MONOTONIC (microseconds) at the last PrepareForSleep(true): a packet recorded before is from an earlier wakeup
    quint64 m_sleepUs = 0;
    // applications lull waits for
    QHash<AppWork *, Work> m_work;
    // units thawed in this wakeup (for a packet, a window), not frozen again before the next suspend
    QSet<QString> m_thawedForWake;
    QTimer m_workTimer;
    QTimer m_freezeRetry;
};

// object PowerDevil calls back on (org.kde.PowerManagement.wakeupCallback)
class WakeupReceiver : public QObject
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.kde.PowerManagement")

public:
    explicit WakeupReceiver(Scheduler *scheduler);

public Q_SLOTS:
    Q_SCRIPTABLE void wakeupCallback(int cookie);

private:
    Scheduler *m_scheduler;
};
