// SPDX-License-Identifier: GPL-2.0-or-later
// Test application on the client library: registers with lulld and answers every run after a piece of work.
//   lull-probe [options] <interval s>
//     -n            the work needs the network (network=required), -N it only uses it (network=wanted)
//     -p            runs for packets
//     -L            only large windows
//     -w <ms>       work time per run (default 300)
//     -s <n>:<ms>   every n-th run takes <ms> instead
//     -x <n>        every n-th run is never answered
//     -c <n>        exit in the n-th run without answering
//     -e <s>        ask for more time once per slow run: <s> seconds
//     -a <s>        a run at an exact time, <s> seconds from now; may be given several times
//     -r            asks for the next exact time, right now, in every run at an exact time
//     -u            set the interval only after the client was created
//     -l <name>     label
// Prints one line per event with the wall clock time.
#include "../client/lullclient.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QTimer>

#include <cstdio>
#include <unistd.h>

using namespace Qt::StringLiterals;

static QString label = u"probe"_s;

static void say(const QString &text)
{
    std::printf("%s %s %s\n", qPrintable(QDateTime::currentDateTime().toString(u"HH:mm:ss.zzz"_s)), qPrintable(label),
                qPrintable(text));
    std::fflush(stdout);
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QStringList args = app.arguments().mid(1);
    Lull::Options options;
    int workMs = 300, slowEvery = 0, slowMs = 0, hangEvery = 0, crashAt = 0, extendS = 0;
    QList<int> exactS;
    bool late = false, repeat = false;
    while (!args.isEmpty()) {
        const QString arg = args.takeFirst();
        if (arg == u"-n"_s) {
            options.network = Lull::Options::Network::Required;
        } else if (arg == u"-N"_s) {
            options.network = Lull::Options::Network::Wanted;
        } else if (arg == u"-p"_s) {
            options.packets = true;
        } else if (arg == u"-L"_s) {
            options.largeOnly = true;
        } else if (arg == u"-w"_s && !args.isEmpty()) {
            workMs = args.takeFirst().toInt();
        } else if (arg == u"-s"_s && !args.isEmpty()) {
            const QString value = args.takeFirst();
            slowEvery = value.section(u':', 0, 0).toInt();
            slowMs = value.section(u':', 1).toInt();
        } else if (arg == u"-x"_s && !args.isEmpty()) {
            hangEvery = args.takeFirst().toInt();
        } else if (arg == u"-c"_s && !args.isEmpty()) {
            crashAt = args.takeFirst().toInt();
        } else if (arg == u"-e"_s && !args.isEmpty()) {
            extendS = args.takeFirst().toInt();
        } else if (arg == u"-a"_s && !args.isEmpty()) {
            exactS << args.takeFirst().toInt();
        } else if (arg == u"-r"_s) {
            repeat = true;
        } else if (arg == u"-u"_s) {
            late = true;
        } else if (arg == u"-l"_s && !args.isEmpty()) {
            label = args.takeFirst();
        } else {
            options.intervalS = arg.toULongLong();
        }
    }
    options.name = label;
    options.workMs = uint(workMs);
    // -u: the interval is set right after the start, while the registration is still on its way
    const quint64 interval = options.intervalS;
    if (late) {
        options.intervalS = 0;
    }
    Lull::Client client(options);
    if (late) {
        options.intervalS = interval;
        client.setOptions(options);
    }
    int runs = 0;
    qint64 last = 0;
    QObject::connect(&client, &Lull::Client::managedChanged, &app, [&client] {
        say(client.managed() ? u"registered"_s : u"not registered"_s);
    });
    QObject::connect(&client, &Lull::Client::grantChanged, &app, [&client] {
        const QVariantMap grant = client.grant();
        say(u"grant interval %1 s packets %2 exact %3 kept %4 stretch %5"_s.arg(grant.value(u"interval-s"_s).toUInt())
                .arg(grant.value(u"packets"_s).toBool())
                .arg(grant.value(u"exact"_s).toBool())
                .arg(grant.value(u"kept"_s).toUInt())
                .arg(grant.value(u"stretch"_s).toUInt()));
    });
    QObject::connect(&client, &Lull::Client::run, &app, [&](const Lull::Run &run) {
        ++runs;
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        say(u"run %1 %2%3 budget %4 network %5%6%7%8"_s.arg(run.id & 0x7fffffff)
                .arg(run.reason, run.fallback ? u" (fallback)"_s : QString())
                .arg(run.budgetMs)
                .arg(run.network)
                .arg(run.networkChecked ? u" checked"_s : QString(), run.awake ? u" awake"_s : QString(),
                     run.large ? u" large"_s : QString())
            + (last ? u" gap %1 s"_s.arg((now - last + 500) / 1000) : QString()));
        last = now;
        if (repeat && run.reason == u"exact"_s) {
            client.scheduleExact(QDateTime::currentDateTime());
        }
        if (crashAt && runs == crashAt) {
            say(u"exits in the run"_s);
            _exit(3);
        }
        if (hangEvery && runs % hangEvery == 0) {
            say(u"does not answer"_s);
            return;
        }
        int ms = workMs;
        if (slowEvery && runs % slowEvery == 0) {
            ms = slowMs;
            if (extendS) {
                say(u"asks for %1 s more, gets %2 ms"_s.arg(extendS).arg(client.extend(run, uint(extendS) * 1000)));
            }
        }
        QTimer::singleShot(ms, &app, [&client, run] {
            say(u"done %1"_s.arg(run.id & 0x7fffffff));
            client.done(run);
        });
    });
    if (!exactS.isEmpty()) {
        QTimer::singleShot(500, &app, [&client, exactS] {
            const QDateTime now = QDateTime::currentDateTime();
            for (int seconds : exactS) {
                const uint id = client.scheduleExact(now.addSecs(seconds));
                say(u"exact time %1 in %2 s"_s.arg(id).arg(seconds));
            }
        });
    }
    return app.exec();
}
