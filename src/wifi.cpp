// SPDX-License-Identifier: GPL-2.0-or-later
#include "wifi.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QSaveFile>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <linux/nl80211.h>
#include <linux/rfkill.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

using namespace Qt::StringLiterals;

Q_DECLARE_LOGGING_CATEGORY(lcWindow)

namespace
{
// LULL_TEST_ROOT (tests only): /sys and /dev/rfkill are taken below this directory, and the wake-on-WLAN state
// of an interface from the file wowlan/<interface> ("on" or "off") instead of nl80211.
QString root()
{
    static const QString root = qEnvironmentVariable("LULL_TEST_ROOT");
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

QString stateFile()
{
    QString dir = qEnvironmentVariable("XDG_STATE_HOME");
    if (dir.isEmpty()) {
        dir = QDir::homePath() + u"/.local/state"_s;
    }
    return dir + u"/lull/rfkill"_s;
}

class NetlinkSocket
{
public:
    NetlinkSocket()
    {
        m_fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
        if (m_fd >= 0) {
            const timeval timeout{1, 0};
            setsockopt(m_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        }
    }
    ~NetlinkSocket()
    {
        if (m_fd >= 0) {
            close(m_fd);
        }
    }
    bool valid() const { return m_fd >= 0; }

    static QByteArray attribute(quint16 type, const void *data, int size)
    {
        QByteArray attr(NLA_ALIGN(NLA_HDRLEN + size), '\0');
        auto *header = reinterpret_cast<nlattr *>(attr.data());
        header->nla_len = quint16(NLA_HDRLEN + size);
        header->nla_type = type;
        std::memcpy(attr.data() + NLA_HDRLEN, data, size);
        return attr;
    }

    static QByteArray find(const QByteArray &attrs, quint16 type)
    {
        int offset = 0;
        while (offset + NLA_HDRLEN <= attrs.size()) {
            const auto *header = reinterpret_cast<const nlattr *>(attrs.constData() + offset);
            if (header->nla_len < NLA_HDRLEN || offset + header->nla_len > attrs.size()) {
                break;
            }
            if ((header->nla_type & NLA_TYPE_MASK) == type) {
                return attrs.mid(offset + NLA_HDRLEN, header->nla_len - NLA_HDRLEN);
            }
            offset += NLA_ALIGN(header->nla_len);
        }
        return {};
    }

    static bool has(const QByteArray &attrs, quint16 type)
    {
        int offset = 0;
        while (offset + NLA_HDRLEN <= attrs.size()) {
            const auto *header = reinterpret_cast<const nlattr *>(attrs.constData() + offset);
            if (header->nla_len < NLA_HDRLEN || offset + header->nla_len > attrs.size()) {
                return false;
            }
            if ((header->nla_type & NLA_TYPE_MASK) == type) {
                return true;
            }
            offset += NLA_ALIGN(header->nla_len);
        }
        return false;
    }

    // Sends one generic netlink request and returns the attributes of the answer; on an error answer *error is
    // the (positive) errno and the result empty.
    QByteArray request(quint16 family, quint8 command, const QByteArray &attrs, int *error)
    {
        *error = 0;
        QByteArray msg(NLMSG_HDRLEN + GENL_HDRLEN, '\0');
        msg += attrs;
        auto *header = reinterpret_cast<nlmsghdr *>(msg.data());
        header->nlmsg_len = quint32(msg.size());
        header->nlmsg_type = family;
        header->nlmsg_flags = NLM_F_REQUEST;
        header->nlmsg_seq = ++m_seq;
        auto *genl = reinterpret_cast<genlmsghdr *>(msg.data() + NLMSG_HDRLEN);
        genl->cmd = command;
        genl->version = 1;
        sockaddr_nl kernel{};
        kernel.nl_family = AF_NETLINK;
        if (sendto(m_fd, msg.constData(), msg.size(), 0, reinterpret_cast<sockaddr *>(&kernel), sizeof(kernel)) < 0) {
            *error = errno;
            return {};
        }
        QByteArray buffer(16384, '\0');
        for (;;) {
            const ssize_t size = recv(m_fd, buffer.data(), buffer.size(), 0);
            if (size < 0) {
                *error = errno;
                return {};
            }
            const auto *answer = reinterpret_cast<const nlmsghdr *>(buffer.constData());
            if (!NLMSG_OK(answer, size)) {
                *error = EBADMSG;
                return {};
            }
            if (answer->nlmsg_seq != m_seq) {
                continue;
            }
            if (answer->nlmsg_type == NLMSG_ERROR) {
                const auto *err = static_cast<const nlmsgerr *>(NLMSG_DATA(answer));
                *error = err->error ? -err->error : EBADMSG;
                return {};
            }
            const int payload = int(answer->nlmsg_len) - NLMSG_HDRLEN - GENL_HDRLEN;
            if (payload < 0) {
                *error = EBADMSG;
                return {};
            }
            return QByteArray(buffer.constData() + NLMSG_HDRLEN + GENL_HDRLEN, payload);
        }
    }

    int family(const char *name)
    {
        int error = 0;
        const QByteArray attrs = request(GENL_ID_CTRL, CTRL_CMD_GETFAMILY,
                                         attribute(CTRL_ATTR_FAMILY_NAME, name, int(std::strlen(name)) + 1), &error);
        const QByteArray id = find(attrs, CTRL_ATTR_FAMILY_ID);
        if (error || id.size() < int(sizeof(quint16))) {
            return -1;
        }
        quint16 value;
        std::memcpy(&value, id.constData(), sizeof(value));
        return value;
    }

private:
    int m_fd = -1;
    quint32 m_seq = 0;
};
}

WifiRadio::WifiRadio()
{
    m_blocked = readLine(stateFile()).split(u' ', Qt::SkipEmptyParts);
}

WifiRadio::Wowlan WifiRadio::wowlan(const QString &interface)
{
    if (!root().isEmpty()) {
        const QString state = readLine(root() + u"/wowlan/"_s + interface);
        return state == u"on"_s ? Wowlan::On : state == u"off"_s ? Wowlan::Off : Wowlan::Unknown;
    }
    bool ok = false;
    const quint32 wiphy = readLine(u"/sys/class/net/"_s + interface + u"/phy80211/index"_s).toUInt(&ok);
    if (!ok) {
        return Wowlan::Unknown;
    }
    NetlinkSocket socket;
    const int family = socket.valid() ? socket.family("nl80211") : -1;
    if (family < 0) {
        return Wowlan::Unknown;
    }
    int error = 0;
    const QByteArray attrs = socket.request(quint16(family), NL80211_CMD_GET_WOWLAN,
                                            NetlinkSocket::attribute(NL80211_ATTR_WIPHY, &wiphy, sizeof(wiphy)), &error);
    if (error == EOPNOTSUPP) {
        // the wiphy has no wake-on-WLAN
        return Wowlan::Off;
    }
    if (error) {
        qCDebug(lcWindow) << "nl80211 wake-on-WLAN of" << interface << std::strerror(error);
        return Wowlan::Unknown;
    }
    return NetlinkSocket::has(attrs, NL80211_ATTR_WOWLAN_TRIGGERS) ? Wowlan::On : Wowlan::Off;
}

std::optional<bool> WifiRadio::displayOn()
{
    const QDir drm(root() + u"/sys/class/drm"_s);
    bool connected = false;
    const QStringList entries = drm.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::System);
    for (const QString &entry : entries) {
        // connectors are named card<n>-<type>-<n>
        if (!entry.startsWith(u"card"_s) || !entry.contains(u'-')) {
            continue;
        }
        const QString path = drm.filePath(entry);
        if (readLine(path + u"/status"_s) != u"connected"_s) {
            continue;
        }
        connected = true;
        if (readLine(path + u"/enabled"_s) == u"enabled"_s && readLine(path + u"/dpms"_s) == u"On"_s) {
            return true;
        }
    }
    if (!connected) {
        return std::nullopt;
    }
    return false;
}

bool WifiRadio::writeEvent(uint index, bool soft)
{
    const QByteArray device = (root() + u"/dev/rfkill"_s).toLocal8Bit();
    const int fd = open(device.constData(), O_WRONLY | O_CLOEXEC | (root().isEmpty() ? 0 : O_APPEND));
    if (fd < 0) {
        qCWarning(lcWindow) << "cannot open" << device << std::strerror(errno);
        return false;
    }
    rfkill_event event{};
    event.idx = index;
    event.op = RFKILL_OP_CHANGE;
    event.soft = soft ? 1 : 0;
    const bool ok = write(fd, &event, sizeof(event)) == ssize_t(sizeof(event));
    if (!ok) {
        qCWarning(lcWindow) << "cannot change rfkill" << index << std::strerror(errno);
    }
    close(fd);
    return ok;
}

bool WifiRadio::block(const QStringList &interfaces)
{
    bool any = false;
    for (const QString &interface : interfaces) {
        const QDir phy(root() + u"/sys/class/net/"_s + interface + u"/phy80211"_s);
        const QStringList switches = phy.entryList({u"rfkill*"_s}, QDir::Dirs | QDir::NoDotAndDotDot | QDir::System);
        for (const QString &entry : switches) {
            const QString path = phy.filePath(entry);
            const QString name = readLine(path + u"/name"_s);
            bool ok = false;
            const uint index = readLine(path + u"/index"_s).toUInt(&ok);
            if (!ok || name.isEmpty() || readLine(path + u"/soft"_s) != u"0"_s) {
                continue;
            }
            if (writeEvent(index, true)) {
                if (!m_blocked.contains(name)) {
                    m_blocked << name;
                }
                any = true;
            }
        }
    }
    saveState();
    return any;
}

void WifiRadio::unblock()
{
    if (m_blocked.isEmpty()) {
        return;
    }
    const QDir rfkill(root() + u"/sys/class/rfkill"_s);
    const QStringList entries = rfkill.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::System);
    for (const QString &entry : entries) {
        const QString path = rfkill.filePath(entry);
        bool ok = false;
        const uint index = readLine(path + u"/index"_s).toUInt(&ok);
        if (ok && m_blocked.contains(readLine(path + u"/name"_s)) && readLine(path + u"/type"_s) == u"wlan"_s
            && readLine(path + u"/soft"_s) == u"1"_s) {
            writeEvent(index, false);
        }
    }
    m_blocked.clear();
    saveState();
}

void WifiRadio::saveState()
{
    const QString file = stateFile();
    if (m_blocked.isEmpty()) {
        QFile::remove(file);
        return;
    }
    QDir().mkpath(QFileInfo(file).path());
    QSaveFile save(file);
    if (save.open(QIODevice::WriteOnly)) {
        save.write(m_blocked.join(u' ').toUtf8() + '\n');
        save.commit();
    }
}
