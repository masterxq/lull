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
#include <QVariantMap>
#include <QTextStream>

using namespace Qt::StringLiterals;

namespace
{
int usage()
{
    QTextStream(stderr) << "usage: lullctl wakes [hours]        wakeups of the last hours (default 24): summary and list\n"
                           "       lullctl grants               the registrations and what they were granted\n"
                           "       lullctl run <app> [reason]   send Run to the registrations of an application now\n"
                           "                                    (reason: test, window, packet, exact)\n";
    return 2;
}

int grants()
{
    qDBusRegisterMetaType<QList<QVariantMap>>();
    const QDBusReply<QList<QVariantMap>> reply = QDBusConnection::sessionBus().call(
        QDBusMessage::createMethodCall(u"io.github.masterxq.Lull1"_s, u"/io/github/masterxq/Lull1"_s,
                                       u"io.github.masterxq.Lull1.Windows"_s, u"List"_s));
    if (!reply.isValid()) {
        QTextStream(stderr) << "lullctl: " << reply.error().message() << '\n';
        return 1;
    }
    QTextStream out(stdout);
    const auto time = [](qulonglong seconds) {
        return seconds ? QDateTime::fromSecsSinceEpoch(qint64(seconds)).toString(u"HH:mm:ss"_s) : u"-"_s;
    };
    out << u"%1 %2 %3 %4 %5 %6 %7 %8 %9\n"_s.arg(u"application"_s, -32)
               .arg(u"asks s"_s, 7)
               .arg(u"gets s"_s, 7)
               .arg(u"stretch"_s, 7)
               .arg(u"next run"_s, 9)
               .arg(u"in time"_s, 9)
               .arg(u"overruns"_s, 8)
               .arg(u"rights"_s, -15)
               .arg(u"state"_s);
    for (const QVariantMap &entry : reply.value()) {
        QString app = entry.value(u"app"_s).toString();
        const QString name = entry.value(u"name"_s).toString();
        if (app.isEmpty()) {
            app = u"(no unit)"_s;
        }
        if (!name.isEmpty() && name != app) {
            app += u" ["_s + name + u']';
        }
        QStringList rights;
        if (entry.value(u"packets"_s).toBool()) {
            rights << u"packets"_s;
        }
        if (entry.value(u"exact"_s).toBool()) {
            rights << u"exact"_s;
        }
        out << u"%1 %2 %3 %4 %5 %6 %7 %8 %9\n"_s.arg(app, -32)
                   .arg(entry.value(u"requested-s"_s).toULongLong(), 7)
                   .arg(entry.value(u"interval-s"_s).toUInt(), 7)
                   .arg(entry.value(u"stretch"_s).toUInt(), 7)
                   .arg(time(entry.value(u"next-run"_s).toULongLong()), 9)
                   .arg(time(entry.value(u"last-in-time"_s).toULongLong()), 9)
                   .arg(entry.value(u"overruns"_s).toUInt(), 8)
                   .arg(rights.isEmpty() ? u"-"_s : rights.join(u','), -15)
                   .arg(entry.value(u"running"_s).toBool() ? u"running"_s
                            : entry.value(u"registered"_s).toBool() ? u"registered"_s : u"allow list"_s);
    }
    return 0;
}

int run(const QString &app, const QString &reason)
{
    auto msg = QDBusMessage::createMethodCall(u"io.github.masterxq.Lull1"_s, u"/io/github/masterxq/Lull1"_s,
                                              u"io.github.masterxq.Lull1.Windows"_s, u"Trigger"_s);
    msg << app << reason;
    const QDBusReply<uint> reply = QDBusConnection::sessionBus().call(msg);
    if (!reply.isValid()) {
        QTextStream(stderr) << "lullctl: " << reply.error().message() << '\n';
        return 1;
    }
    QTextStream(stdout) << "Run sent to " << reply.value() << " registration(s)\n";
    return reply.value() ? 0 : 1;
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
    if (args.size() == 1 && args.first() == u"grants"_s) {
        return grants();
    }
    if ((args.size() == 2 || args.size() == 3) && args.first() == u"run"_s) {
        return run(args.at(1), args.value(2));
    }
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
