// SPDX-License-Identifier: GPL-2.0-or-later
#include "wakes.h"

#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusServiceWatcher>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QSaveFile>
#include <QSet>

using namespace Qt::StringLiterals;

Q_DECLARE_LOGGING_CATEGORY(lcWindow)

namespace
{
const auto SystemService = u"io.github.masterxq.Lull1.System"_s;
const auto SystemPath = u"/io/github/masterxq/Lull1/System"_s;
const auto SystemInterface = u"io.github.masterxq.Lull1.System"_s;
constexpr qint64 KeepMs = 14LL * 24 * 3600 * 1000;

QString sysfs()
{
    static const QString root = qEnvironmentVariable("LULL_TEST_ROOT") + u"/sys"_s;
    return root;
}

QString readLine(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    return QString::fromUtf8(file.readLine()).trimmed();
}

QString canonical(const QString &path)
{
    return QFileInfo(path).canonicalFilePath();
}

QString logFile()
{
    QString dir = qEnvironmentVariable("XDG_STATE_HOME");
    if (dir.isEmpty()) {
        dir = QDir::homePath() + u"/.local/state"_s;
    }
    return dir + u"/lull/wakes"_s;
}

QString clean(QString text)
{
    return text.replace(u'\t', u' ').replace(u'\n', u' ');
}
}

void WakeSources::snapshot()
{
    m_counts.clear();
    const QDir dir(sysfs() + u"/class/wakeup"_s);
    const QStringList entries = dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::System);
    for (const QString &entry : entries) {
        bool ok = false;
        const quint64 count = readLine(dir.filePath(entry) + u"/event_count"_s).toULongLong(&ok);
        if (ok) {
            m_counts.insert(dir.filePath(entry), count);
        }
    }
}

WakeSources::Cause WakeSources::cause() const
{
    Cause cause;
    if (m_counts.isEmpty()) {
        return cause;
    }
    // network devices: own sysfs directory and the device they hang off
    struct NetDevice {
        QString name;
        QString path;
        QString parent;
    };
    QList<NetDevice> netDevices;
    const QDir net(sysfs() + u"/class/net"_s);
    for (const QString &name : net.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::System)) {
        netDevices.append({name, canonical(net.filePath(name)), canonical(net.filePath(name) + u"/device"_s)});
    }
    QSet<QString> devicesWithSource;
    QList<std::pair<QString, QString>> fired; // name, device
    for (auto it = m_counts.cbegin(); it != m_counts.cend(); ++it) {
        const QString device = canonical(it.key() + u"/device"_s);
        if (device.isEmpty() || device.contains(u"/devices/virtual/"_s)) {
            continue;
        }
        devicesWithSource.insert(device);
        bool ok = false;
        const quint64 count = readLine(it.key() + u"/event_count"_s).toULongLong(&ok);
        if (ok && count > it.value()) {
            fired.append({readLine(it.key() + u"/name"_s), device});
        }
    }
    bool timer = false;
    bool network = false;
    for (const auto &[name, device] : std::as_const(fired)) {
        cause.sources << name;
        QStringList interfaces;
        for (const NetDevice &netDevice : std::as_const(netDevices)) {
            if (netDevice.path == device) {
                interfaces = {netDevice.name};
                break;
            }
            // reported at the parent device (e.g. a Wi-Fi chip): counts for its network devices unless they report
            // wakeups themselves
            if (netDevice.parent == device && !devicesWithSource.contains(netDevice.path)) {
                interfaces << netDevice.name;
            }
        }
        if (!interfaces.isEmpty()) {
            network = true;
            for (const QString &interface : std::as_const(interfaces)) {
                if (!cause.interfaces.contains(interface)) {
                    cause.interfaces << interface;
                }
            }
        } else if (QFileInfo::exists(device + u"/rtc"_s) || device.contains(u"/rtc/"_s)
                   || canonical(device + u"/subsystem"_s).endsWith(u"/rtc"_s)) {
            timer = true;
        }
    }
    if (network) {
        cause.kind = Kind::Network;
    } else if (timer) {
        cause.kind = Kind::Timer;
    } else if (!fired.isEmpty()) {
        cause.kind = Kind::Other;
    }
    return cause;
}

PacketReports::PacketReports(const QDBusConnection &system, QObject *parent)
    : QObject(parent)
    , m_system(system)
    , m_watcher(new QDBusServiceWatcher(SystemService, system, QDBusServiceWatcher::WatchForOwnerChange, this))
{
    connect(m_watcher, &QDBusServiceWatcher::serviceOwnerChanged, this, [this](const QString &, const QString &, const QString &owner) {
        m_available = false;
        if (!owner.isEmpty()) {
            watch();
        }
    });
}

void PacketReports::start()
{
    m_system.connect(SystemService, SystemPath, SystemInterface, u"Packet"_s, this,
                     SLOT(onPacket(QString, QString, uint, uint, ushort, ushort, qulonglong)));
    if (m_system.interface() && m_system.interface()->isServiceRegistered(SystemService)) {
        watch();
    }
}

void PacketReports::watch()
{
    auto *watcher = new QDBusPendingCallWatcher(
        m_system.asyncCall(QDBusMessage::createMethodCall(SystemService, SystemPath, SystemInterface, u"Watch"_s)), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *watcher) {
        watcher->deleteLater();
        const QDBusPendingReply<> reply = *watcher;
        m_available = !reply.isError();
        if (m_available) {
            qCInfo(lcWindow) << "packets after a resume are attributed (lull-system)";
        } else {
            qCWarning(lcWindow) << "no packet attribution, lull-system:" << reply.error().message();
        }
    });
}

void PacketReports::onPacket(const QString &interface, const QString &cgroup, uint family, uint protocol, ushort localPort,
                             ushort remotePort, qulonglong timeUs)
{
    Q_EMIT packet({interface, cgroup, family, protocol, localPort, remotePort, timeUs});
}

WakeLog::WakeLog(QObject *parent)
    : QObject(parent)
{
    qDBusRegisterMetaType<WakeEntry>();
    qDBusRegisterMetaType<QList<WakeEntry>>();
    load();
}

void WakeLog::load()
{
    QFile file(logFile());
    if (!file.open(QIODevice::ReadOnly)) {
        return;
    }
    const qint64 oldest = QDateTime::currentMSecsSinceEpoch() - KeepMs;
    bool pruned = false;
    while (!file.atEnd()) {
        const QStringList fields = QString::fromUtf8(file.readLine()).chopped(1).split(u'\t');
        if (fields.size() < 6) {
            pruned = true;
            continue;
        }
        WakeEntry entry;
        entry.time = fields.at(0).toULongLong();
        if (qint64(entry.time) < oldest) {
            pruned = true;
            continue;
        }
        entry.kind = fields.at(1);
        entry.source = fields.at(2);
        entry.app = fields.at(3);
        entry.awakeMs = fields.at(4).toUInt();
        entry.outcome = fields.at(5);
        m_entries << entry;
    }
    file.close();
    if (pruned) {
        QSaveFile save(logFile());
        if (save.open(QIODevice::WriteOnly)) {
            for (const WakeEntry &entry : std::as_const(m_entries)) {
                save.write(QStringList{QString::number(entry.time), entry.kind, clean(entry.source), clean(entry.app),
                                       QString::number(entry.awakeMs), clean(entry.outcome)}
                               .join(u'\t')
                               .toUtf8()
                           + '\n');
            }
            save.commit();
        }
    }
}

void WakeLog::append(const WakeEntry &entry)
{
    QDir().mkpath(QFileInfo(logFile()).path());
    QFile file(logFile());
    if (file.open(QIODevice::Append)) {
        file.write(QStringList{QString::number(entry.time), entry.kind, clean(entry.source), clean(entry.app),
                               QString::number(entry.awakeMs), clean(entry.outcome)}
                       .join(u'\t')
                       .toUtf8()
                   + '\n');
    }
}

void WakeLog::begin(const WakeEntry &entry)
{
    if (m_open) {
        end(0);
    }
    const qint64 oldest = QDateTime::currentMSecsSinceEpoch() - KeepMs;
    while (!m_entries.isEmpty() && qint64(m_entries.first().time) < oldest) {
        m_entries.removeFirst();
    }
    m_entries << entry;
    m_open = true;
}

void WakeLog::end(uint awakeMs)
{
    if (!m_open) {
        return;
    }
    m_open = false;
    m_entries.last().awakeMs = awakeMs;
    append(m_entries.last());
}

QList<WakeEntry> WakeLog::List(qulonglong since)
{
    QList<WakeEntry> result;
    for (const WakeEntry &entry : std::as_const(m_entries)) {
        if (entry.time >= since * 1000) {
            result << entry;
        }
    }
    return result;
}
