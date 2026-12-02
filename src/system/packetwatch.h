// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QList>
#include <QString>

// Notes the first packets that reach a socket after a resume: a BPF program at the ingress of the root cgroup
// (cgroup_skb) records, while armed, every packet that arrives after the system slept (CLOCK_BOOTTIME has moved
// away from CLOCK_MONOTONIC since arming) together with the cgroup of the receiving socket.
class PacketWatch
{
public:
    struct Packet {
        quint64 monotonicNs = 0; // CLOCK_MONOTONIC at reception
        quint64 cgroupId = 0; // cgroup v2 id (inode number) of the socket's cgroup
        quint32 ifindex = 0;
        quint32 family = 0; // AF_INET, AF_INET6
        quint32 protocol = 0; // IPPROTO_TCP, IPPROTO_UDP, ...
        quint16 localPort = 0;
        quint16 remotePort = 0;
    };
    // packets recorded per arming
    static constexpr int Slots = 64;

    PacketWatch() = default;
    ~PacketWatch();
    PacketWatch(const PacketWatch &) = delete;
    PacketWatch &operator=(const PacketWatch &) = delete;

    // Loads the program and attaches it to the root cgroup; false with error() set on failure.
    bool start(const QString &cgroupRoot);
    QString error() const { return m_error; }

    // Records the packets that arrive after the next resume (and drops what was recorded before).
    bool arm();
    // Stops recording.
    void disarm();
    // Packets recorded since arm(), at most Slots, in order of reception.
    QList<Packet> packets() const;

private:
    bool writeState(bool armed);

    int m_map = -1;
    int m_prog = -1;
    int m_link = -1;
    QString m_error;
};
