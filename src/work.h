// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QElapsedTimer>
#include <QObject>
#include <QSet>
#include <QString>

#include <optional>

// Work of an application that does not tell lull when it is done (no registration, or data that woke the system):
// it counts as busy while its unit uses CPU, holds a sleep inhibitor or, for a packet, has unread data on that
// socket, and as done after being idle for a while; there is an upper limit.
class AppWork : public QObject
{
    Q_OBJECT

public:
    struct Socket {
        uint family = 0;
        uint protocol = 0;
        quint16 localPort = 0;
        quint16 remotePort = 0;
    };

    // unit: name for the sleep inhibitors, cgroup: path below the cgroup root for the CPU time (empty: unknown)
    AppWork(const QString &unit, const QString &cgroup, const QString &appId, std::optional<Socket> socket, int idleMs,
            int limitMs, QObject *parent = nullptr);

    const QString &unit() const { return m_unit; }
    const QString &appId() const { return m_appId; }
    qint64 elapsed() const { return m_clock.elapsed(); }
    // called regularly with the units that hold a block inhibitor for sleep
    void poll(const QSet<QString> &inhibitors);

    // a playback stream of a sound card is open (notification sounds); stays so for the suspend timeout of the
    // sound server after the end
    static bool soundPlaying();

Q_SIGNALS:
    void finished(const QString &reason);

private:
    // unread bytes on the socket, 0 if gone
    qint64 unread() const;

    QString m_unit;
    QString m_cgroup;
    QString m_appId;
    std::optional<Socket> m_socket;
    int m_idleMs;
    int m_limitMs;
    QElapsedTimer m_clock;
    qint64 m_lastBusy = 0;
    qint64 m_lastCpu = -1;
    qint64 m_lastPoll = 0;
    bool m_done = false;
};
