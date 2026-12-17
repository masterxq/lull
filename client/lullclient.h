// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QDBusConnection>
#include <QDateTime>
#include <QHash>
#include <QObject>
#include <QTimer>
#include <QVariantMap>

class QDBusServiceWatcher;

// Client of lull (io.github.masterxq.Lull1) for an application that does background work.
//
// The application says how long it can go without a run and does its work when run() comes, then calls done().
// Without the service (another system, the service is not installed or not running) the client drives the same
// signal from a plain timer, so that the application has one code path; such runs have fallback set and do not
// wake a sleeping system.
namespace Lull
{
struct Options {
    enum class Network { None, Wanted, Required };

    // longest time between two runs the application accepts (seconds), 0 for no regular runs
    quint64 intervalS = 0;
    // what the work needs of the network
    Network network = Network::None;
    // only in the large windows
    bool largeOnly = false;
    // a run when data for the application wakes the system
    bool packets = false;
    // usual duration of the work (milliseconds), a hint
    uint workMs = 0;
    // for logs and statistics
    QString name;
};

struct Run {
    uint id = 0;
    // window, packet, exact, network-change, test
    QString reason;
    // time for the work in milliseconds, 0 for no limit
    uint budgetMs = 0;
    // connections that are up: bit 0 mobile data, bit 1 Wi-Fi, bit 2 another one
    uint network = 0;
    // the service confirmed that the internet is reachable right before the run
    bool networkChecked = false;
    // the display is on
    bool awake = false;
    // a large window
    bool large = false;
    // for reason exact: what scheduleExact() returned
    uint exactId = 0;
    // not from the service: its own timer, or a run of the service that did not come
    bool fallback = false;
};

class Client : public QObject
{
    Q_OBJECT

public:
    explicit Client(const Options &options, QObject *parent = nullptr,
                    const QDBusConnection &bus = QDBusConnection::sessionBus());
    ~Client() override;

    void setOptions(const Options &options);
    const Options &options() const { return m_options; }

    // registered with the service
    bool managed() const { return !m_path.isEmpty(); }
    // what the service granted: see the description of the interface; empty while not managed
    QVariantMap grant() const { return m_grant; }
    // interval between two runs in seconds: as granted, or as asked for without the service; 0 for none
    quint64 intervalS() const;
    bool packetsGranted() const { return m_grant.value(QStringLiteral("packets")).toBool(); }
    bool exactGranted() const { return m_grant.value(QStringLiteral("exact")).toBool(); }

    // the work of the run is over, also when it failed
    void done(const Run &run);
    // asks for more time, returns the milliseconds granted (blocks for the answer)
    uint extend(const Run &run, uint ms);

    // a run at this time; returns an id that stays valid when the service restarts. Without the service or the
    // right for it the run comes from a timer and only while the system is awake.
    uint scheduleExact(const QDateTime &time);
    void cancelExact(uint id);

Q_SIGNALS:
    void run(const Lull::Run &run);
    void grantChanged();
    void managedChanged();

private Q_SLOTS:
    void onRun(uint id, const QVariantMap &info);
    void onPropertiesChanged(const QString &interface, const QVariantMap &changed, const QStringList &invalidated);

private:
    struct Exact {
        QDateTime time;
        // id at the service, 0 if not scheduled there
        uint remote = 0;
        QTimer *timer = nullptr;
    };

    QVariantMap optionMap() const;
    void registerNow();
    void unmanaged();
    void fetchGrant();
    void armFallback();
    void fallbackRun();
    void sendExact(uint id);
    void exactLocally(uint id);

    QDBusConnection m_bus;
    Options m_options;
    QDBusServiceWatcher *m_watcher;
    QString m_path;
    QVariantMap m_grant;
    quint64 m_registering = 0;
    // while not managed: the interval; while managed: twice the granted interval, for a run that did not come
    QTimer m_fallback;
    uint m_fallbackId = 0;
    QHash<uint, Exact> m_exact;
    uint m_exactId = 0;
};
}

Q_DECLARE_METATYPE(Lull::Run)
