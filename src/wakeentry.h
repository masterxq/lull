// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QDBusArgument>
#include <QList>
#include <QMetaType>
#include <QString>

// One wakeup of the system as io.github.masterxq.Lull1.Wakes.List reports it, D-Bus signature (tsssus)
struct WakeEntry {
    // time of the resume, milliseconds since the epoch
    quint64 time = 0;
    // window (own wakeup of lull), timer, network, other, unknown
    QString kind;
    // what woke the system: kernel wakeup sources, for the network the interface
    QString source;
    // application (or service) that received the first packet after the resume, empty if none
    QString app;
    // time between the resume and the next suspend (milliseconds), 0 while awake
    uint awakeMs = 0;
    // what ended it: see docs/wake-statistics.md
    QString outcome;
};
Q_DECLARE_METATYPE(WakeEntry)

inline QDBusArgument &operator<<(QDBusArgument &arg, const WakeEntry &entry)
{
    arg.beginStructure();
    arg << qulonglong(entry.time) << entry.kind << entry.source << entry.app << entry.awakeMs << entry.outcome;
    arg.endStructure();
    return arg;
}

inline const QDBusArgument &operator>>(const QDBusArgument &arg, WakeEntry &entry)
{
    qulonglong time = 0;
    arg.beginStructure();
    arg >> time >> entry.kind >> entry.source >> entry.app >> entry.awakeMs >> entry.outcome;
    arg.endStructure();
    entry.time = time;
    return arg;
}
