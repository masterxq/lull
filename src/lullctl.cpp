// SPDX-License-Identifier: GPL-2.0-or-later
// lullctl: what lull knows, on the command line
#include "wakeentry.h"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusReply>
#include <QDateTime>
#include <QMap>
#include <QTextStream>

using namespace Qt::StringLiterals;

namespace
{
int usage()
{
    QTextStream(stderr) << "usage: lullctl wakes [hours]   wakeups of the last hours (default 24): summary and list\n";
    return 2;
}

QString summary(const QList<WakeEntry> &entries, double hours)
{
    QMap<QString, int> kinds;
    QMap<QString, int> receivers;
    int displayOn = 0;
    quint64 awake = 0;
    for (const WakeEntry &entry : entries) {
        ++kinds[entry.kind];
        if (entry.kind == u"network"_s) {
            ++receivers[entry.app.isEmpty() ? u"no application"_s : entry.app];
        }
        if (entry.outcome == u"display on"_s) {
            ++displayOn;
        }
        awake += entry.awakeMs;
    }
    QStringList parts;
    for (auto it = kinds.cbegin(); it != kinds.cend(); ++it) {
        QString part = QString::number(it.value()) + u' ' + it.key();
        if (it.key() == u"network"_s && !receivers.isEmpty()) {
            QStringList list;
            for (auto r = receivers.cbegin(); r != receivers.cend(); ++r) {
                list << QString::number(r.value()) + u' ' + r.key();
            }
            part += u" ("_s + list.join(u", "_s) + u')';
        }
        parts << part;
    }
    return u"last %1 h: %2 wakeups, awake %3 s in total; %4; display on in %5\n"_s.arg(hours)
        .arg(entries.size())
        .arg(awake / 1000.0, 0, 'f', 1)
        .arg(parts.isEmpty() ? u"-"_s : parts.join(u", "_s))
        .arg(displayOn);
}
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const QStringList args = app.arguments().mid(1);
    if (args.isEmpty() || args.first() != u"wakes"_s || args.size() > 2) {
        return usage();
    }
    bool ok = true;
    const double hours = args.size() == 2 ? args.at(1).toDouble(&ok) : 24.0;
    if (!ok || hours <= 0) {
        return usage();
    }
    qDBusRegisterMetaType<WakeEntry>();
    qDBusRegisterMetaType<QList<WakeEntry>>();
    auto msg = QDBusMessage::createMethodCall(u"io.github.masterxq.Lull1"_s, u"/io/github/masterxq/Lull1/wakes"_s,
                                              u"io.github.masterxq.Lull1.Wakes"_s, u"List"_s);
    const qint64 since = QDateTime::currentSecsSinceEpoch() - qint64(hours * 3600);
    msg << qulonglong(std::max<qint64>(since, 0));
    const QDBusReply<QList<WakeEntry>> reply = QDBusConnection::sessionBus().call(msg);
    QTextStream out(stdout);
    if (!reply.isValid()) {
        QTextStream(stderr) << "lullctl: " << reply.error().message() << '\n';
        return 1;
    }
    const QList<WakeEntry> entries = reply.value();
    out << summary(entries, hours) << '\n';
    out << u"%1  %2 %3 %4 %5  %6\n"_s.arg(u"time"_s, -19)
               .arg(u"kind"_s, -8)
               .arg(u"source"_s, -16)
               .arg(u"application"_s, -28)
               .arg(u"awake s"_s, 8)
               .arg(u"outcome"_s);
    for (const WakeEntry &entry : entries) {
        out << u"%1  %2 %3 %4 %5  %6\n"_s.arg(QDateTime::fromMSecsSinceEpoch(qint64(entry.time)).toString(u"yyyy-MM-dd HH:mm:ss"_s), -19)
                   .arg(entry.kind, -8)
                   .arg(entry.source.isEmpty() ? u"-"_s : entry.source, -16)
                   .arg(entry.app.isEmpty() ? u"-"_s : entry.app, -28)
                   .arg(entry.awakeMs ? QString::number(entry.awakeMs / 1000.0, 'f', 1) : u"awake"_s, 8)
                   .arg(entry.outcome.isEmpty() ? u"-"_s : entry.outcome);
    }
    return 0;
}
