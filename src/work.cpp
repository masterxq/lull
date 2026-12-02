// SPDX-License-Identifier: GPL-2.0-or-later
#include "work.h"

#include "apps.h"

#include <QDir>
#include <QFile>

#include <sys/socket.h>

using namespace Qt::StringLiterals;

namespace
{
// CPU time per second below which a unit counts as idle (microseconds)
constexpr qint64 IdleCpuUsecPerSecond = 20000;

QString procRoot()
{
    static const QString root = qEnvironmentVariable("LULL_TEST_ROOT") + u"/proc"_s;
    return root;
}
}

AppWork::AppWork(const QString &unit, const QString &cgroup, const QString &appId, std::optional<Socket> socket, int idleMs,
                 int limitMs, QObject *parent)
    : QObject(parent)
    , m_unit(unit)
    , m_cgroup(cgroup)
    , m_appId(appId)
    , m_socket(socket)
    , m_idleMs(idleMs)
    , m_limitMs(limitMs)
{
    m_clock.start();
    m_lastCpu = Apps::cpuUsec(m_cgroup);
}

void AppWork::poll(const QSet<QString> &inhibitors)
{
    if (m_done) {
        return;
    }
    const qint64 now = m_clock.elapsed();
    if (now >= m_limitMs) {
        m_done = true;
        Q_EMIT finished(u"limit"_s);
        return;
    }
    const qint64 cpu = Apps::cpuUsec(m_cgroup);
    const qint64 span = std::max<qint64>(now - m_lastPoll, 1);
    if (cpu >= 0 && m_lastCpu >= 0 && (cpu - m_lastCpu) * 1000 > IdleCpuUsecPerSecond * span) {
        m_lastBusy = now;
    }
    m_lastCpu = cpu;
    m_lastPoll = now;
    if (inhibitors.contains(m_unit) || (m_socket && unread() > 0)) {
        m_lastBusy = now;
    }
    if (now - m_lastBusy >= m_idleMs && now >= m_idleMs) {
        m_done = true;
        Q_EMIT finished(u"idle"_s);
    }
}

qint64 AppWork::unread() const
{
    QString table;
    if (m_socket->protocol == 6) {
        table = u"tcp"_s;
    } else if (m_socket->protocol == 17) {
        table = u"udp"_s;
    } else {
        return 0;
    }
    if (m_socket->family == AF_INET6) {
        table += u'6';
    }
    QFile file(procRoot() + u"/net/"_s + table);
    if (!file.open(QIODevice::ReadOnly)) {
        return 0;
    }
    // "  sl  local_address rem_address   st tx_queue:rx_queue ...", addresses as hex address:port
    const QString local = u':' + QString::number(m_socket->localPort, 16).toUpper().rightJustified(4, u'0');
    const QString remote = u':' + QString::number(m_socket->remotePort, 16).toUpper().rightJustified(4, u'0');
    qint64 unread = 0;
    file.readLine();
    while (!file.atEnd()) {
        const QStringList fields = QString::fromLatin1(file.readLine()).split(u' ', Qt::SkipEmptyParts);
        if (fields.size() < 5 || !fields.at(1).endsWith(local) || !fields.at(2).endsWith(remote)) {
            continue;
        }
        unread += fields.at(4).section(u':', 1).toLongLong(nullptr, 16);
    }
    return unread;
}

bool AppWork::soundPlaying()
{
    const QDir asound(procRoot() + u"/asound"_s);
    for (const QString &card : asound.entryList({u"card*"_s}, QDir::Dirs | QDir::NoDotAndDotDot)) {
        const QDir cardDir(asound.filePath(card));
        for (const QString &pcm : cardDir.entryList({u"pcm*p"_s}, QDir::Dirs | QDir::NoDotAndDotDot)) {
            const QDir pcmDir(cardDir.filePath(pcm));
            for (const QString &sub : pcmDir.entryList({u"sub*"_s}, QDir::Dirs | QDir::NoDotAndDotDot)) {
                QFile status(pcmDir.filePath(sub) + u"/status"_s);
                if (status.open(QIODevice::ReadOnly) && !status.readLine().startsWith("closed")) {
                    return true;
                }
            }
        }
    }
    return false;
}
