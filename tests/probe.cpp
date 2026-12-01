// SPDX-License-Identifier: GPL-2.0-or-later
// Test client: registers one or more applications with moblix-maintenance and answers every Run after a short
// piece of work. Usage: maintenance-probe [-n] [-w <ms>] <interval>...  (-n: the applications need the network;
// -w: work time per run, default 300 ms). Prints one line per event with the wall clock time.
#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusReply>
#include <QDateTime>
#include <QTimer>

#include <cstdio>

using namespace Qt::StringLiterals;

static void say(const QString &text)
{
    std::printf("%s %s\n", qPrintable(QDateTime::currentDateTime().toString(u"HH:mm:ss.zzz"_s)), qPrintable(text));
    std::fflush(stdout);
}

class ProbeApp : public QObject
{
    Q_OBJECT
public:
    ProbeApp(const QString &name, uint interval, uint flags, int workMs, QObject *parent)
        : QObject(parent), m_name(name), m_workMs(workMs)
    {
        auto bus = QDBusConnection::sessionBus();
        auto msg = QDBusMessage::createMethodCall(u"org.moblix.Maintenance1"_s, u"/org/moblix/Maintenance1"_s,
                                                  u"org.moblix.Maintenance1.Manager"_s, u"Register"_s);
        msg << name << interval << flags;
        const QDBusReply<QDBusObjectPath> reply = bus.call(msg);
        if (!reply.isValid()) {
            say(name + u" register failed: "_s + reply.error().message());
            return;
        }
        m_path = reply.value().path();
        bus.connect(u"org.moblix.Maintenance1"_s, m_path, u"org.moblix.Maintenance1.Registration"_s, u"Run"_s, this,
                    SLOT(onRun(uint, uint, uint)));
        say(name + u" registered interval "_s + QString::number(interval) + u" at "_s + m_path);
    }

private Q_SLOTS:
    void onRun(uint window, uint budget, uint network)
    {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        say(m_name + u" run window "_s + QString::number(window) + u" budget "_s + QString::number(budget) + u" network "_s
            + QString::number(network) + (m_last ? u" gap "_s + QString::number((now - m_last) / 1000) + u" s"_s : QString()));
        m_last = now;
        QTimer::singleShot(m_workMs, this, [this, window] {
            auto msg = QDBusMessage::createMethodCall(u"org.moblix.Maintenance1"_s, m_path,
                                                      u"org.moblix.Maintenance1.Registration"_s, u"Done"_s);
            msg << window;
            QDBusConnection::sessionBus().call(msg, QDBus::NoBlock);
        });
    }

private:
    QString m_name;
    QString m_path;
    int m_workMs;
    qint64 m_last = 0;
};

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QStringList args = app.arguments().mid(1);
    uint flags = 0;
    int workMs = 300;
    int n = 0;
    while (!args.isEmpty()) {
        const QString arg = args.takeFirst();
        if (arg == u"-n"_s) {
            flags |= 1;
        } else if (arg == u"-w"_s && !args.isEmpty()) {
            workMs = args.takeFirst().toInt();
        } else {
            new ProbeApp(u"probe-"_s + QString::number(++n), arg.toUInt(), flags, workMs, &app);
        }
    }
    return app.exec();
}

#include "probe.moc"
