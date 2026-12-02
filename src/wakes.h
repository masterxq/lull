// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "wakeentry.h"

#include <QDBusConnection>
#include <QDBusContext>
#include <QHash>
#include <QObject>
#include <QStringList>

class QDBusServiceWatcher;

// What woke the system: the kernel wakeup sources (/sys/class/wakeup) whose event count grew between the
// snapshot before the suspend and the resume. Only sources bound to a device count; a source on a network device,
// or on the parent device of network devices that have no source of their own, is a wakeup by the network.
class WakeSources
{
public:
    enum class Kind { Unknown, Timer, Network, Other };
    struct Cause {
        Kind kind = Kind::Unknown;
        QStringList sources; // names of the sources
        QStringList interfaces; // network interfaces, for Kind::Network
    };

    void snapshot();
    Cause cause() const;

private:
    QHash<QString, quint64> m_counts; // wakeup source directory -> event_count
};

// Client of the system part (lull-system): the first packets that reached a socket after a resume, with the cgroup
// of the socket. Optional; without it nothing is attributed.
class PacketReports : public QObject
{
    Q_OBJECT

public:
    struct Packet {
        QString interface;
        QString cgroup;
        uint family = 0;
        uint protocol = 0;
        quint16 localPort = 0;
        quint16 remotePort = 0;
        quint64 timeUs = 0; // CLOCK_MONOTONIC
    };

    explicit PacketReports(const QDBusConnection &system, QObject *parent = nullptr);
    void start();
    bool available() const { return m_available; }

Q_SIGNALS:
    void packet(const PacketReports::Packet &packet);

private Q_SLOTS:
    void onPacket(const QString &interface, const QString &cgroup, uint family, uint protocol, ushort localPort,
                  ushort remotePort, qulonglong timeUs);

private:
    void watch();

    QDBusConnection m_system;
    QDBusServiceWatcher *m_watcher;
    bool m_available = false;
};

// Statistics of the wakeups (io.github.masterxq.Lull1.Wakes on /io/github/masterxq/Lull1/wakes), kept in
// $XDG_STATE_HOME/lull/wakes for two weeks.
class WakeLog : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "io.github.masterxq.Lull1.Wakes")

public:
    explicit WakeLog(QObject *parent = nullptr);
    // the wakeup that just started
    void begin(const WakeEntry &entry);
    WakeEntry *current() { return m_open ? &m_entries.last() : nullptr; }
    // the system suspends
    void end(uint awakeMs);

public Q_SLOTS:
    // wakeups since the given time (seconds since the epoch), the newest last; the open one has awake 0
    Q_SCRIPTABLE QList<WakeEntry> List(qulonglong since);

private:
    void load();
    void append(const WakeEntry &entry);

    QList<WakeEntry> m_entries;
    bool m_open = false;
};
