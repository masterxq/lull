// SPDX-License-Identifier: GPL-2.0-or-later
// lull-system: tells the session services of lull which application received the packets that woke the system
#include "packetwatch.h"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusContext>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusReply>
#include <QDBusServiceWatcher>
#include <QDBusUnixFileDescriptor>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QElapsedTimer>
#include <QHash>
#include <QLoggingCategory>
#include <QRegularExpression>
#include <QSet>
#include <QTimer>

#include <net/if.h>
#include <sys/stat.h>

using namespace Qt::StringLiterals;

Q_LOGGING_CATEGORY(lcSystem, "lull.system", QtInfoMsg)

namespace
{
const auto Service = u"io.github.masterxq.Lull1.System"_s;
const auto Path = u"/io/github/masterxq/Lull1/System"_s;
const auto Interface = u"io.github.masterxq.Lull1.System"_s;
const auto LogindService = u"org.freedesktop.login1"_s;
const auto LogindPath = u"/org/freedesktop/login1"_s;
const auto LogindInterface = u"org.freedesktop.login1.Manager"_s;

// after a resume, packets are reported for this long (the longest a session service keeps a dark wakeup up for
// an application); the recording stops then
constexpr int ReportMs = 20000;
// the map is read this often in the first seconds after a resume, when the packet that woke the system comes,
// and less often later
constexpr int PollMs = 40;
constexpr int FirstPollsMs = 3000;
constexpr int LaterPollMs = 250;

QString cgroupRoot()
{
    const QString root = qEnvironmentVariable("LULL_CGROUP_ROOT");
    return root.isEmpty() ? u"/sys/fs/cgroup"_s : root;
}
}

class SystemService : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "io.github.masterxq.Lull1.System")

public:
    SystemService()
        : m_bus(QDBusConnection::systemBus())
    {
        m_watchers.setConnection(m_bus);
        m_watchers.setWatchMode(QDBusServiceWatcher::WatchForUnregistration);
        connect(&m_watchers, &QDBusServiceWatcher::serviceUnregistered, this, [this](const QString &name) {
            m_watcherUids.remove(name);
            m_watchers.removeWatchedService(name);
        });
        m_poll.setInterval(PollMs);
        connect(&m_poll, &QTimer::timeout, this, &SystemService::report);
    }

    bool start()
    {
        if (!m_packets.start(cgroupRoot())) {
            qCCritical(lcSystem).noquote() << "cannot watch packets:" << m_packets.error();
            return false;
        }
        if (!m_bus.registerObject(Path, this, QDBusConnection::ExportScriptableContents)
            || !m_bus.registerService(Service)) {
            qCCritical(lcSystem) << "cannot own" << Service << m_bus.lastError().message();
            return false;
        }
        m_bus.connect(LogindService, LogindPath, LogindInterface, u"PrepareForSleep"_s, this, SLOT(onPrepareForSleep(bool)));
        takeSleepLock();
        qCInfo(lcSystem) << "watching the packets after each resume";
        return true;
    }

public Q_SLOTS:
    // the caller gets Packet until it leaves the bus; the cgroup is empty for sockets of other users (except for root)
    Q_SCRIPTABLE void Watch()
    {
        const QString name = message().service();
        const QDBusReply<uint> uid = m_bus.interface()->serviceUid(name);
        if (!uid.isValid()) {
            sendErrorReply(QDBusError::AccessDenied, u"unknown caller"_s);
            return;
        }
        m_watcherUids.insert(name, uid.value());
        m_watchers.addWatchedService(name);
        qCDebug(lcSystem) << "watcher" << name << "uid" << uid.value();
    }

Q_SIGNALS:
    // sent only to the watchers, see report()
    Q_SCRIPTABLE void Packet(const QString &interface, const QString &cgroup, uint family, uint protocol, ushort localPort,
                             ushort remotePort, qulonglong timeUs);

private Q_SLOTS:
    void onPrepareForSleep(bool sleeping)
    {
        if (sleeping) {
            m_poll.stop();
            m_packets.arm();
            m_sleepLock = QDBusUnixFileDescriptor();
            ++m_lockRequest;
            return;
        }
        takeSleepLock();
        m_reported.clear();
        m_reportClock.start();
        report();
        m_poll.start(PollMs);
    }

private:
    void takeSleepLock()
    {
        auto msg = QDBusMessage::createMethodCall(LogindService, LogindPath, LogindInterface, u"Inhibit"_s);
        msg << u"sleep"_s << u"lull-system"_s << u"Recording the packets that wake the system"_s << u"delay"_s;
        const quint64 request = ++m_lockRequest;
        auto *watcher = new QDBusPendingCallWatcher(m_bus.asyncCall(msg), this);
        connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, request](QDBusPendingCallWatcher *watcher) {
            watcher->deleteLater();
            const QDBusPendingReply<QDBusUnixFileDescriptor> reply = *watcher;
            if (reply.isError()) {
                qCWarning(lcSystem) << "no sleep inhibitor, logind:" << reply.error().message();
            } else if (request == m_lockRequest) {
                m_sleepLock = reply.value();
            }
        });
    }

    void report()
    {
        const auto packets = m_packets.packets();
        for (const PacketWatch::Packet &packet : packets) {
            const auto key = qMakePair(packet.ifindex, packet.cgroupId);
            if (m_reported.contains(key)) {
                continue;
            }
            m_reported.insert(key);
            char name[IF_NAMESIZE] = {};
            const QString interface = if_indextoname(packet.ifindex, name) ? QString::fromLatin1(name) : QString::number(packet.ifindex);
            const QString cgroup = cgroupPath(packet.cgroupId);
            qCInfo(lcSystem).noquote() << "packet on" << interface << "for" << (cgroup.isEmpty() ? u"?"_s : cgroup)
                                       << protocolName(packet.protocol) << "port" << packet.localPort;
            send(interface, cgroup, packet);
        }
        if (m_reportClock.elapsed() >= FirstPollsMs && m_poll.interval() != LaterPollMs) {
            m_poll.setInterval(LaterPollMs);
        }
        if (m_reportClock.elapsed() >= ReportMs) {
            m_poll.stop();
            m_packets.disarm();
        }
    }

    void send(const QString &interface, const QString &cgroup, const PacketWatch::Packet &packet)
    {
        static const QRegularExpression userSlice(u"/user-(\\d+)\\.slice(/|$)"_s);
        const QRegularExpressionMatch match = userSlice.match(cgroup);
        const bool system = !match.hasMatch();
        const uint owner = system ? 0 : match.captured(1).toUInt();
        for (auto it = m_watcherUids.cbegin(); it != m_watcherUids.cend(); ++it) {
            // the sockets of another user are not named, only that a socket received the packet
            const bool named = system || it.value() == 0 || it.value() == owner;
            auto msg = QDBusMessage::createTargetedSignal(it.key(), Path, Interface, u"Packet"_s);
            msg << interface << (named ? cgroup : QString()) << packet.family << packet.protocol << QVariant::fromValue(packet.localPort)
                << QVariant::fromValue(packet.remotePort) << qulonglong(packet.monotonicNs / 1000);
            m_bus.send(msg);
        }
    }

    static QString protocolName(uint protocol)
    {
        switch (protocol) {
        case 6:
            return u"tcp"_s;
        case 17:
            return u"udp"_s;
        default:
            return u"proto "_s + QString::number(protocol);
        }
    }

    // path of a cgroup below the root, from its id (the inode number of its directory)
    QString cgroupPath(quint64 id)
    {
        if (!id) {
            return {};
        }
        const auto cached = m_cgroups.constFind(id);
        if (cached != m_cgroups.cend()) {
            return *cached;
        }
        const QString root = cgroupRoot();
        struct stat st{};
        if (stat(QFile::encodeName(root).constData(), &st) == 0 && quint64(st.st_ino) == id) {
            return u"/"_s;
        }
        QDirIterator it(root, QDir::Dirs | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString path = it.next();
            if (stat(QFile::encodeName(path).constData(), &st) == 0 && quint64(st.st_ino) == id) {
                const QString relative = path.mid(root.size());
                if (m_cgroups.size() > 512) {
                    m_cgroups.clear();
                }
                m_cgroups.insert(id, relative);
                return relative;
            }
        }
        return {};
    }

    QDBusConnection m_bus;
    PacketWatch m_packets;
    QDBusServiceWatcher m_watchers;
    QHash<QString, uint> m_watcherUids;
    QDBusUnixFileDescriptor m_sleepLock;
    quint64 m_lockRequest = 0;
    QTimer m_poll;
    QElapsedTimer m_reportClock;
    QSet<QPair<quint32, quint64>> m_reported;
    QHash<quint64, QString> m_cgroups;
};

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    app.setApplicationName(u"lull-system"_s);
    SystemService service;
    if (!service.start()) {
        return 1;
    }
    return app.exec();
}

#include "main.moc"
