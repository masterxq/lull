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

#include "apps.h"
#include "network.h"
#include "powerstate.h"
#include "wakes.h"
#include "wifi.h"
#include "work.h"

class QDBusServiceWatcher;
class Scheduler;

struct Config {
    // windows are never closer together than this, whatever the registrations ask for (seconds)
    uint minPeriod = 900;
    // and never further apart while there is a registration (seconds)
    uint maxPeriod = 3600;
    // time the applications of one window have for their work (milliseconds); below the 30 s PowerDevil waits
    // after a wakeup that left the display off
    uint budgetMs = 20000;
    // longest wait for a reachable network before Run is sent to applications that need it (milliseconds)
    uint networkWaitMs = 10000;
    // time the applications that need the network have in the window before the system sleeps when Wi-Fi goes
    // away (milliseconds); at most what logind lets a delay inhibitor hold up the suspend
    uint switchBudgetMs = 4000;
    // Wi-Fi that disconnects for the system sleep stays off until the display is on again
    bool wifiOffWhileDark = true;
    // a window due within this share of the period runs early when the system is awake anyway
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
    // applications that run while the display is off: section [allow]
    QHash<QString, Apps::Allowed> allowed;

    static Config load();
};

// One registration (io.github.masterxq.Lull1.Registration)
class Registration : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "io.github.masterxq.Lull1.Registration")

public:
    Registration(Scheduler *scheduler, uint id, const QString &owner, const QString &appId, uint interval, uint flags);
    // an application of the allow list with an interval that knows nothing of lull: no owner, no Run; it runs while
    // the window keeps the system awake, until it is idle
    bool internal() const { return m_owner.isEmpty(); }

    QString path() const;
    uint id() const { return m_id; }
    const QString &owner() const { return m_owner; }
    const QString &appId() const { return m_appId; }
    uint interval() const { return m_interval; }
    uint flags() const { return m_flags; }

    // realtime (ms since the epoch) of the last run, or of the registration before the first run
    qint64 lastRun = 0;
    // window this registration was sent Run for and has not answered yet, 0 if none
    uint pendingWindow = 0;

public Q_SLOTS:
    Q_SCRIPTABLE void Done(uint window);
    Q_SCRIPTABLE void SetInterval(uint interval);
    Q_SCRIPTABLE void Unregister();

Q_SIGNALS:
    // sent as a signal targeted at the owner, see Scheduler::sendRun()
    Q_SCRIPTABLE void Run(uint window, uint budget, uint network);

private:
    bool fromOwner();

    Scheduler *m_scheduler;
    uint m_id;
    QString m_owner;
    QString m_appId;
    uint m_interval;
    uint m_flags;
};

// io.github.masterxq.Lull1.Windows and the window logic
class Scheduler : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "io.github.masterxq.Lull1.Windows")
    Q_PROPERTY(uint Period READ period)
    Q_PROPERTY(qulonglong NextWindow READ nextWindow)

public:
    static constexpr uint FlagNetwork = 1;

    explicit Scheduler(const Config &config, QObject *parent = nullptr);
    bool start();
    // before the service exits
    void stop();

    uint period() const;
    qulonglong nextWindow() const;

    // from Registration
    void done(Registration *registration, uint window);
    void intervalChanged(Registration *registration);
    void unregister(Registration *registration);

public Q_SLOTS:
    Q_SCRIPTABLE QDBusObjectPath Register(const QString &appId, uint interval, uint flags);

private Q_SLOTS:
    void onOwnerGone(const QString &service);
    void onPrepareForSleep(bool sleeping);

private:
    friend class WakeupReceiver;
    enum class Trigger { OwnWakeup, Timer, Early, Switch };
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

    void replan();
    void schedule();
    void armTimer();
    void clearCookie();
    void runWindow(Trigger trigger);
    void startRuns(uint network);
    void sendRun(Registration *registration, uint network);
    void endWindow(const char *reason);
    void ownWakeup(int cookie);
    void takeSleepLock();
    void releaseSleepLock();
    void beforeSleep();
    void afterWifiDown(bool down);
    void onPowerState();
    void awake();
    void resumed();
    void startWakeWhenKnown();
    bool freezing() const;
    void finishBeforeSleep();
    void freezeBeforeSleep();
    void startWake();
    void endWake();
    void onPacket(const PacketReports::Packet &packet);
    void laterPacket(const PacketReports::Packet &packet);
    void startWork(const QString &unit, const QString &cgroup, const QString &appId, std::optional<AppWork::Socket> socket,
                   Registration *registration, int idleMs, int limitMs);
    void pollWork();
    void tryFinishWake();
    void takeWakeLock();
    void releaseWakeLock();
    void thawOwner(Registration *registration);

    Config m_config;
    QDBusConnection m_session;
    QDBusConnection m_system;
    QDBusServiceWatcher *m_watcher;
    QHash<QString, Registration *> m_registrations; // by path
    uint m_nextId = 1;

    // planned window: realtime ms since the epoch, 0 if none
    qint64 m_nextAt = 0;
    // fallback timer while awake (monotonic, stops in suspend)
    QTimer m_timer;
    // PowerDevil cookie of the planned wakeup, 0 if none
    uint m_cookie = 0;
    // time of the newest request to PowerDevil (s since the epoch), its sequence number, reply outstanding
    qulonglong m_requestedAt = 0;
    quint64 m_request = 0;
    bool m_requestPending = false;
    bool m_powerDevil = true;

    // the running window
    uint m_window = 0;
    bool m_windowOpen = false;
    bool m_windowOwnWakeup = false;
    qint64 m_windowNominal = 0;
    qint64 m_windowStart = 0;
    Trigger m_windowTrigger = Trigger::Timer;
    uint m_windowBudgetMs = 0;
    QList<Registration *> m_toRun;
    QTimer m_budgetTimer;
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
    // sequence number of the wake state before the suspend
    quint64 m_sleepSequence = 0;
    // longest wait for the wake state after the resume
    QTimer m_stateTimer;

    // resume seen, waiting whether it was our own wakeup before an early window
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
    // applications lull waits for, by unit; the registration if it runs in a window
    QHash<AppWork *, Registration *> m_work;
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
