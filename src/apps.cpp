// SPDX-License-Identifier: GPL-2.0-or-later
#include "apps.h"

#include <QDBusArgument>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusReply>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QSaveFile>
#include <QSettings>

#include <unistd.h>

using namespace Qt::StringLiterals;

Q_DECLARE_LOGGING_CATEGORY(lcWindow)

namespace
{
const auto SystemdService = u"org.freedesktop.systemd1"_s;
const auto SystemdPath = u"/org/freedesktop/systemd1"_s;
const auto SystemdManager = u"org.freedesktop.systemd1.Manager"_s;
const auto LogindService = u"org.freedesktop.login1"_s;
const auto LogindPath = u"/org/freedesktop/login1"_s;
const auto LogindInterface = u"org.freedesktop.login1.Manager"_s;
constexpr int FreezeTimeoutMs = 2000;

QString testRoot()
{
    static const QString root = qEnvironmentVariable("LULL_TEST_ROOT");
    return root;
}

QString cgroupRoot()
{
    return testRoot() + u"/sys/fs/cgroup"_s;
}

QString stateFile()
{
    QString dir = qEnvironmentVariable("XDG_STATE_HOME");
    if (dir.isEmpty()) {
        dir = QDir::homePath() + u"/.local/state"_s;
    }
    return dir + u"/lull/frozen"_s;
}

QString readFile(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString();
}

// systemd unit name escaping: \xNN
QString unescape(const QString &name)
{
    QString result;
    result.reserve(name.size());
    for (int i = 0; i < name.size(); ++i) {
        if (name.at(i) == u'\\' && i + 3 < name.size() && name.at(i + 1) == u'x') {
            bool ok = false;
            const int value = QStringView(name).mid(i + 2, 2).toInt(&ok, 16);
            if (ok) {
                result += QChar(value);
                i += 3;
                continue;
            }
        }
        result += name.at(i);
    }
    return result;
}

QStringList applicationDirs()
{
    QStringList dirs;
    QString home = qEnvironmentVariable("XDG_DATA_HOME");
    if (home.isEmpty()) {
        home = QDir::homePath() + u"/.local/share"_s;
    }
    dirs << home + u"/applications"_s;
    QString data = qEnvironmentVariable("XDG_DATA_DIRS");
    if (data.isEmpty()) {
        data = u"/usr/local/share:/usr/share"_s;
    }
    for (const QString &dir : data.split(u':', Qt::SkipEmptyParts)) {
        dirs << dir + u"/applications"_s;
    }
    dirs << u"/var/lib/flatpak/exports/share/applications"_s << home + u"/flatpak/exports/share/applications"_s;
    dirs.removeDuplicates();
    return dirs;
}

// 1: desktop entry of an application that is shown, 0: hidden or not an application, -1: no entry
int desktopEntry(const QString &id)
{
    static const QStringList dirs = applicationDirs();
    for (const QString &dir : dirs) {
        const QString path = dir + u'/' + id + u".desktop"_s;
        if (!QFile::exists(path)) {
            continue;
        }
        QSettings entry(path, QSettings::IniFormat);
        entry.beginGroup(u"Desktop Entry"_s);
        const bool hidden = entry.value(u"NoDisplay"_s).toString() == u"true"_s || entry.value(u"Hidden"_s).toString() == u"true"_s;
        const QString type = entry.value(u"Type"_s, u"Application"_s).toString();
        return !hidden && type == u"Application"_s ? 1 : 0;
    }
    return -1;
}

bool isUnitName(const QString &name)
{
    return name.endsWith(u".service"_s) || name.endsWith(u".scope"_s);
}
}

Apps::Apps(const QDBusConnection &session, const QDBusConnection &system, QObject *parent)
    : QObject(parent)
    , m_session(session)
    , m_system(system)
{
    m_userCgroup = qEnvironmentVariable("LULL_USER_CGROUP");
    if (m_userCgroup.isEmpty()) {
        // 0::/user.slice/user-1000.slice/user@1000.service/background.slice/lull.service
        const QString own = readFile(u"/proc/self/cgroup"_s).section(u'\n', 0, 0).section(u"::"_s, 1);
        const QStringList parts = own.split(u'/', Qt::SkipEmptyParts);
        for (int i = 0; i < parts.size(); ++i) {
            if (parts.at(i).startsWith(u"user@"_s) && parts.at(i).endsWith(u".service"_s)) {
                m_userCgroup = u'/' + parts.mid(0, i + 1).join(u'/');
                break;
            }
        }
    }
    // left frozen by a previous instance
    const QStringList left = readFile(stateFile()).split(u'\n', Qt::SkipEmptyParts);
    for (const QString &unit : left) {
        m_frozen.insert(unit);
    }
    if (!left.isEmpty()) {
        qCInfo(lcWindow).noquote() << "thawing what a previous instance froze:" << left.join(u", "_s);
        thawAll();
    }
}

// always | packets | <seconds> (packets and a window at least that often) | a comma separated list of
// packets, interval=<seconds>, exact, start, network=none|wanted|required | no (none of them)
Apps::Allowed Apps::Allowed::parse(const QString &value, QStringList *unknown)
{
    Allowed allowed;
    bool none = false;
    const QStringList parts = value.split(u',', Qt::SkipEmptyParts);
    for (const QString &raw : parts) {
        const QString part = raw.trimmed();
        bool number = false;
        const uint seconds = part.toUInt(&number);
        if (part == u"no"_s) {
            none = true;
        } else if (part == u"always"_s) {
            allowed.always = true;
        } else if (part == u"packets"_s) {
            allowed.packets = true;
        } else if (number && seconds > 0) {
            allowed.packets = true;
            allowed.interval = seconds;
        } else if (part.startsWith(u"interval="_s) && part.mid(9).toUInt() > 0) {
            allowed.interval = part.mid(9).toUInt();
        } else if (part == u"exact"_s) {
            allowed.exact = true;
        } else if (part == u"start"_s) {
            allowed.start = true;
        } else if (part == u"network=none"_s || part == u"network=wanted"_s || part == u"network=required"_s) {
            allowed.network = part.mid(8);
        } else {
            *unknown << part;
        }
    }
    // next to rights "no" wins
    return none ? Allowed() : allowed;
}

std::optional<Apps::Allowed> Apps::allowedFor(const QString &appId) const
{
    const auto it = m_allowed.constFind(appId);
    if (it == m_allowed.cend()) {
        return std::nullopt;
    }
    return *it;
}

QString Apps::appIdOf(const QString &unit, bool *isApp)
{
    const auto cached = m_appIds.constFind(unit);
    if (cached != m_appIds.cend()) {
        *isApp = cached->second;
        return cached->first;
    }
    // app[-<launcher>]-<id>[@<random>].service, app[-<launcher>]-<id>-<random>.scope (XDG desktop on systemd)
    QString base = unit;
    if (base.startsWith(u"app-"_s)) {
        base = base.mid(4);
    }
    if (base.endsWith(u".service"_s)) {
        base.chop(8);
        const int at = base.indexOf(u'@');
        if (at >= 0) {
            base.truncate(at);
        }
    } else if (base.endsWith(u".scope"_s)) {
        base.chop(6);
        const int dash = base.lastIndexOf(u'-');
        if (dash > 0) {
            base.truncate(dash);
        }
    }
    QStringList candidates{unescape(base)};
    const int dash = base.indexOf(u'-');
    if (dash > 0) {
        candidates << unescape(base.mid(dash + 1));
    }
    QString id = candidates.first();
    bool app = false;
    for (const QString &candidate : std::as_const(candidates)) {
        const int entry = desktopEntry(candidate);
        if (entry >= 0) {
            id = candidate;
            app = entry == 1;
            break;
        }
    }
    if (m_appIds.size() > 1024) {
        m_appIds.clear();
    }
    m_appIds.insert(unit, {id, app});
    *isApp = app;
    return id;
}

QList<Apps::Unit> Apps::units()
{
    QList<Unit> result;
    auto msg = QDBusMessage::createMethodCall(SystemdService, SystemdPath, SystemdManager, u"ListUnitsByPatterns"_s);
    msg << QStringList{u"active"_s, u"activating"_s} << QStringList{u"app-*.scope"_s, u"app-*.service"_s};
    const QDBusMessage reply = m_session.call(msg, QDBus::Block, 2000);
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty()) {
        return result;
    }
    // a(ssssssouso): name first
    const QDBusArgument arg = reply.arguments().constFirst().value<QDBusArgument>();
    arg.beginArray();
    while (!arg.atEnd()) {
        QString name, description, load, active, sub, following, jobType;
        QDBusObjectPath path, jobPath;
        uint jobId = 0;
        arg.beginStructure();
        arg >> name >> description >> load >> active >> sub >> following >> path >> jobId >> jobType >> jobPath;
        arg.endStructure();
        Unit unit;
        unit.name = name;
        unit.appId = appIdOf(name, &unit.isApp);
        result << unit;
    }
    arg.endArray();
    return result;
}

Apps::Unit Apps::unitOfCgroup(const QString &cgroup)
{
    Unit unit;
    const QStringList parts = cgroup.split(u'/', Qt::SkipEmptyParts);
    const bool ours = !m_userCgroup.isEmpty() && (cgroup == m_userCgroup || cgroup.startsWith(m_userCgroup + u'/'));
    for (const QString &part : parts) {
        if (ours && part.startsWith(u"app-"_s) && isUnitName(part)) {
            unit.name = part;
            unit.appId = appIdOf(part, &unit.isApp);
            return unit;
        }
    }
    // a service of the system or of the session: the innermost unit names it
    for (auto it = parts.crbegin(); it != parts.crend(); ++it) {
        if (isUnitName(*it)) {
            unit.name = *it;
            QString id = unescape(*it);
            id.truncate(id.lastIndexOf(u'.'));
            unit.appId = id;
            break;
        }
    }
    return unit;
}

Apps::Unit Apps::unitOfPid(uint pid)
{
    const QString line = readFile(testRoot() + u"/proc/"_s + QString::number(pid) + u"/cgroup"_s).section(u'\n', 0, 0);
    return unitOfCgroup(line.section(u"::"_s, 1));
}

Apps::Unit Apps::unitOfApp(const QString &appId)
{
    const auto all = units();
    for (const Unit &unit : all) {
        if (unit.appId == appId) {
            return unit;
        }
    }
    return {};
}

QString Apps::cgroupOfUnit(const QString &unit) const
{
    if (m_userCgroup.isEmpty()) {
        return {};
    }
    return m_userCgroup + u"/app.slice/"_s + unit;
}

qint64 Apps::cpuUsec(const QString &cgroup)
{
    if (cgroup.isEmpty()) {
        return -1;
    }
    const QString stat = readFile(cgroupRoot() + cgroup + u"/cpu.stat"_s);
    const int at = stat.indexOf(u"usage_usec "_s);
    if (at < 0) {
        return -1;
    }
    bool ok = false;
    const qint64 value = stat.mid(at + 11).section(u'\n', 0, 0).toLongLong(&ok);
    return ok ? value : -1;
}

QSet<QString> Apps::sleepInhibitors(bool blockOnly)
{
    QSet<QString> result;
    const QDBusMessage reply = m_system.call(QDBusMessage::createMethodCall(LogindService, LogindPath, LogindInterface, u"ListInhibitors"_s),
                                             QDBus::Block, 2000);
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty()) {
        return result;
    }
    const QDBusArgument arg = reply.arguments().constFirst().value<QDBusArgument>();
    arg.beginArray();
    while (!arg.atEnd()) {
        QString what, who, why, mode;
        uint inhibitorUid = 0, pid = 0;
        arg.beginStructure();
        arg >> what >> who >> why >> mode >> inhibitorUid >> pid;
        arg.endStructure();
        if (!what.split(u':').contains(u"sleep"_s) || (blockOnly && mode != u"block"_s)) {
            continue;
        }
        const Unit unit = unitOfPid(pid);
        if (!unit.name.isEmpty()) {
            result.insert(unit.name);
        }
    }
    arg.endArray();
    return result;
}

void Apps::freeze(const QSet<QString> &keep, std::function<void(QStringList)> done)
{
    const QSet<QString> inhibitors = sleepInhibitors();
    const auto all = units();
    QStringList postponed;
    QStringList toFreeze;
    for (const Unit &unit : all) {
        if (!unit.isApp || m_frozen.contains(unit.name) || keep.contains(unit.name)) {
            continue;
        }
        const auto allowed = allowedFor(unit.appId);
        if (allowed && allowed->always) {
            continue;
        }
        // a frozen holder of a delay inhibitor would hold up every suspend, of a block inhibitor it forever
        if (inhibitors.contains(unit.name)) {
            postponed << unit.name;
            continue;
        }
        toFreeze << unit.name;
    }
    if (toFreeze.isEmpty()) {
        done(postponed);
        return;
    }
    auto pending = std::make_shared<int>(int(toFreeze.size()));
    for (const QString &name : std::as_const(toFreeze)) {
        auto msg = QDBusMessage::createMethodCall(SystemdService, SystemdPath, SystemdManager, u"FreezeUnit"_s);
        msg << name;
        // counted as frozen right away: a thaw that overtakes the answer must reach this unit
        m_frozen.insert(name);
        auto *watcher = new QDBusPendingCallWatcher(m_session.asyncCall(msg, FreezeTimeoutMs), this);
        connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, name, pending, postponed, done](QDBusPendingCallWatcher *watcher) {
            watcher->deleteLater();
            const QDBusPendingReply<> reply = *watcher;
            if (reply.isError()) {
                qCWarning(lcWindow).noquote() << "cannot freeze" << name << reply.error().message();
                if (reply.error().type() != QDBusError::NoReply && reply.error().type() != QDBusError::Timeout) {
                    m_frozen.remove(name);
                }
            }
            if (--*pending == 0) {
                saveState();
                done(postponed);
            }
        });
    }
    saveState();
    qCInfo(lcWindow).noquote() << "freezing" << toFreeze.join(u", "_s)
                               << (postponed.isEmpty() ? QString() : u"(not now, holding a sleep inhibitor: "_s + postponed.join(u", "_s) + u')');
}

void Apps::thaw(const QString &unit)
{
    if (!m_frozen.remove(unit)) {
        return;
    }
    auto msg = QDBusMessage::createMethodCall(SystemdService, SystemdPath, SystemdManager, u"ThawUnit"_s);
    msg << unit;
    auto *watcher = new QDBusPendingCallWatcher(m_session.asyncCall(msg, FreezeTimeoutMs), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [unit](QDBusPendingCallWatcher *watcher) {
        watcher->deleteLater();
        const QDBusPendingReply<> reply = *watcher;
        // a unit that is gone is no error here
        if (reply.isError() && reply.error().name() != u"org.freedesktop.systemd1.NoSuchUnit"_s) {
            qCWarning(lcWindow).noquote() << "cannot thaw" << unit << reply.error().message();
        }
    });
    saveState();
}

void Apps::thawAll(bool wait)
{
    const QStringList units = m_frozen.values();
    if (!units.isEmpty()) {
        qCInfo(lcWindow).noquote() << "thawing" << units.join(u", "_s);
    }
    for (const QString &unit : units) {
        if (!wait) {
            thaw(unit);
            continue;
        }
        auto msg = QDBusMessage::createMethodCall(SystemdService, SystemdPath, SystemdManager, u"ThawUnit"_s);
        msg << unit;
        m_session.call(msg, QDBus::Block, FreezeTimeoutMs);
        m_frozen.remove(unit);
    }
    saveState();
}

void Apps::saveState()
{
    const QString file = stateFile();
    if (m_frozen.isEmpty()) {
        QFile::remove(file);
        return;
    }
    QDir().mkpath(QFileInfo(file).path());
    QSaveFile save(file);
    if (save.open(QIODevice::WriteOnly)) {
        QStringList units = m_frozen.values();
        units.sort();
        save.write(units.join(u'\n').toUtf8() + '\n');
        save.commit();
    }
}
