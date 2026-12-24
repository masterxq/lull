// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QDBusConnection>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QStringList>
#include <QTimer>

#include <functional>
#include <optional>

// Applications of the session as systemd user units (app-*.scope, app-*.service in app.slice): which unit belongs
// to which application, freezing and thawing them (cgroup freezer through the user manager), their CPU time and
// the sleep inhibitors they hold.
//
// An application is a unit whose id has a desktop entry in the applications directories that is not hidden; the
// units of autostarted agents and daemons without such an entry are services of the session and never frozen.
class Apps : public QObject
{
    Q_OBJECT

public:
    // What an application may do while the display is off (section [allow] of the configuration)
    struct Allowed {
        // never frozen
        bool always = false;
        // thawed for the packets that wake the system for it
        bool packets = false;
        // shortest interval between its runs (seconds), 0 for none of its own; an application that does not
        // register gets a place in the large window at least this often
        uint interval = 0;
        // may ask for runs at exact times
        bool exact = false;
        // may be started for a window when it is not running (reserved, not acted on yet)
        bool start = false;
        // what the application needs of the network when it does not register: "" (unknown), none, wanted, required
        QString network;

        // may run for data that woke the system
        bool forPackets() const { return always || packets; }
        // the words it does not know are left in unknown
        static Allowed parse(const QString &value, QStringList *unknown);
    };

    struct Unit {
        QString name; // systemd unit name
        QString appId; // desktop entry id without .desktop, or the id taken from the unit name
        bool isApp = false;
    };

    Apps(const QDBusConnection &session, const QDBusConnection &system, QObject *parent = nullptr);

    void setAllowed(const QHash<QString, Allowed> &allowed) { m_allowed = allowed; }
    const QHash<QString, Allowed> &allowed() const { return m_allowed; }
    std::optional<Allowed> allowedFor(const QString &appId) const;

    // units of the session's application slice that are running now
    QList<Unit> units();
    // unit and application of a cgroup path (as in /proc/<pid>/cgroup), empty name if it is no unit of an application
    // slice
    Unit unitOfCgroup(const QString &cgroup);
    Unit unitOfPid(uint pid);
    // running unit of an application, empty name if none
    Unit unitOfApp(const QString &appId);

    // frozen by us
    bool anyFrozen() const { return !m_frozen.isEmpty(); }
    bool isFrozen(const QString &unit) const { return m_frozen.contains(unit); }
    // Freezes the applications except those allowed "always", those in keep and those holding a sleep inhibitor.
    // done(postponed) once systemd answered, postponed = units left out because of an inhibitor.
    void freeze(const QSet<QString> &keep, std::function<void(QStringList postponed)> done);
    void thaw(const QString &unit);
    // wait: blocking calls, before the service exits (an asynchronous call might not leave the process)
    void thawAll(bool wait = false);

    // cgroup of a unit of the application slice below the cgroup root, empty if unknown
    QString cgroupOfUnit(const QString &unit) const;
    // CPU time of a cgroup (path below the cgroup root) in microseconds, -1 if unknown
    static qint64 cpuUsec(const QString &cgroup);
    // units (of any user) holding a sleep inhibitor of logind: delay or block, or only block (many services hold a
    // delay inhibitor all the time)
    QSet<QString> sleepInhibitors(bool blockOnly = false);

private:
    QString appIdOf(const QString &unit, bool *isApp);
    void saveState();

    QDBusConnection m_session;
    QDBusConnection m_system;
    QHash<QString, Allowed> m_allowed;
    // cgroup of the user manager below the cgroup root (e.g. /user.slice/user-1000.slice/user@1000.service)
    QString m_userCgroup;
    QSet<QString> m_frozen;
    QHash<QString, std::pair<QString, bool>> m_appIds; // unit -> app id, is an application
};
