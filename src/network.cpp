// SPDX-License-Identifier: GPL-2.0-or-later
#include "network.h"

#include <QDBusArgument>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusReply>
#include <QDBusVariant>
#include <QLoggingCategory>

using namespace Qt::StringLiterals;

Q_DECLARE_LOGGING_CATEGORY(lcWindow)

namespace
{
const auto NmService = u"org.freedesktop.NetworkManager"_s;
const auto NmPath = u"/org/freedesktop/NetworkManager"_s;
const auto NmInterface = u"org.freedesktop.NetworkManager"_s;
const auto NmActiveInterface = u"org.freedesktop.NetworkManager.Connection.Active"_s;
const auto NmDeviceInterface = u"org.freedesktop.NetworkManager.Device"_s;
const auto PropertiesInterface = u"org.freedesktop.DBus.Properties"_s;

// NM_CONNECTIVITY_FULL
constexpr uint NmConnectivityFull = 4;
// NM_ACTIVE_CONNECTION_STATE_ACTIVATED
constexpr uint NmActiveActivated = 2;
// NM_DEVICE_STATE_ACTIVATED
constexpr uint NmDeviceActivated = 100;
}

QVariant dbusProperty(const QDBusConnection &bus, const QString &service, const QString &path, const QString &interface,
                      const QString &name)
{
    auto msg = QDBusMessage::createMethodCall(service, path, PropertiesInterface, u"Get"_s);
    msg << interface << name;
    const QDBusReply<QDBusVariant> reply = bus.call(msg, QDBus::Block, 2000);
    return reply.isValid() ? reply.value().variant() : QVariant();
}

NetworkMonitor::NetworkMonitor(const QDBusConnection &system, QObject *parent)
    : QObject(parent)
    , m_system(system)
{
    m_reachableTimer.setSingleShot(true);
    // a coarse timer may be 5 % early
    m_reachableTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_reachableTimer, &QTimer::timeout, this, [this] {
        finishReachable(false);
    });
    m_downTimer.setSingleShot(true);
    connect(&m_downTimer, &QTimer::timeout, this, [this] {
        finishDown(false);
    });
}

void NetworkMonitor::start()
{
    m_system.connect(NmService, NmPath, PropertiesInterface, u"PropertiesChanged"_s, this,
                     SLOT(onPropertiesChanged(QString, QVariantMap, QStringList)));
    m_system.connect(NmService, NmPath, NmInterface, u"StateChanged"_s, this, SLOT(onStateChanged(uint)));
    refreshWifi();
}

void NetworkMonitor::setFrozen(bool frozen)
{
    m_frozen = frozen;
    if (!frozen) {
        refreshWifi();
    }
}

// An activated connection changes the state of NetworkManager, one that starts or ends changes ActiveConnections.
void NetworkMonitor::onStateChanged(uint)
{
    if (!m_frozen) {
        refreshWifi();
    }
}

void NetworkMonitor::refreshWifi()
{
    m_wifi.clear();
    const auto active = qdbus_cast<QList<QDBusObjectPath>>(
        dbusProperty(m_system, NmService, NmPath, NmInterface, u"ActiveConnections"_s).value<QDBusArgument>());
    for (const QDBusObjectPath &path : active) {
        if (dbusProperty(m_system, NmService, path.path(), NmActiveInterface, u"Type"_s).toString() != u"802-11-wireless"_s
            || dbusProperty(m_system, NmService, path.path(), NmActiveInterface, u"State"_s).toUInt() != NmActiveActivated) {
            continue;
        }
        const auto devices = qdbus_cast<QList<QDBusObjectPath>>(
            dbusProperty(m_system, NmService, path.path(), NmActiveInterface, u"Devices"_s).value<QDBusArgument>());
        for (const QDBusObjectPath &device : devices) {
            const QString interface = dbusProperty(m_system, NmService, device.path(), NmDeviceInterface, u"Interface"_s).toString();
            if (!interface.isEmpty()) {
                m_wifi.append({device.path(), interface});
            }
        }
    }
}

bool NetworkMonitor::available() const
{
    return m_system.interface() && m_system.interface()->isServiceRegistered(NmService);
}

uint NetworkMonitor::connectivity() const
{
    return dbusProperty(m_system, NmService, NmPath, NmInterface, u"Connectivity"_s).toUInt();
}

uint NetworkMonitor::active(QString *signature) const
{
    uint kinds = 0;
    QStringList paths;
    const auto active = qdbus_cast<QList<QDBusObjectPath>>(
        dbusProperty(m_system, NmService, NmPath, NmInterface, u"ActiveConnections"_s).value<QDBusArgument>());
    for (const QDBusObjectPath &path : active) {
        if (dbusProperty(m_system, NmService, path.path(), NmActiveInterface, u"State"_s).toUInt() != NmActiveActivated) {
            continue;
        }
        const QString type = dbusProperty(m_system, NmService, path.path(), NmActiveInterface, u"Type"_s).toString();
        if (type == u"gsm"_s || type == u"cdma"_s) {
            kinds |= Mobile;
        } else if (type == u"802-11-wireless"_s) {
            kinds |= Wifi;
        } else if (type != u"loopback"_s) {
            kinds |= Other;
        } else {
            continue;
        }
        paths << path.path();
    }
    if (signature) {
        paths.sort();
        *signature = paths.join(u' ');
    }
    return kinds;
}

uint NetworkMonitor::kinds() const
{
    return active(nullptr);
}

bool NetworkMonitor::settled(uint *kinds)
{
    QString signature;
    *kinds = active(&signature);
    return *kinds && !m_confirmed.isEmpty() && signature == m_confirmed && connectivity() == NmConnectivityFull;
}

void NetworkMonitor::checkReachable(int timeoutMs, std::function<void(bool)> done)
{
    cancelReachable();
    m_reachableDone = std::move(done);
    const quint64 request = ++m_reachableRequest;
    if (!available()) {
        QTimer::singleShot(0, this, [this, request] {
            if (request == m_reachableRequest) {
                finishReachable(false);
            }
        });
        return;
    }
    m_reachableTimer.start(timeoutMs);
    // CheckConnectivity answers with the connectivity after a fresh check, early once a device reports full
    // connectivity; without a configured check URI NetworkManager reports full connectivity for a device with a
    // default route. The answer may be "limited" while a connection is still coming up: then a later change of the
    // Connectivity property (NetworkManager checks again when a device activates) completes the request.
    auto msg = QDBusMessage::createMethodCall(NmService, NmPath, NmInterface, u"CheckConnectivity"_s);
    // the timer decides when the wait is over, not the call timeout
    auto *watcher = new QDBusPendingCallWatcher(m_system.asyncCall(msg, timeoutMs + 5000), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, request](QDBusPendingCallWatcher *watcher) {
        watcher->deleteLater();
        if (request != m_reachableRequest || !m_reachableDone) {
            return;
        }
        const QDBusPendingReply<uint> reply = *watcher;
        if (reply.isError()) {
            if (reply.error().type() == QDBusError::NoReply || reply.error().type() == QDBusError::Timeout) {
                return;
            }
            // not allowed to trigger a check (polkit) or no such method: rely on the state NetworkManager keeps up
            // to date itself
            if (!m_checkDenied) {
                qCWarning(lcWindow) << "no connectivity check, NetworkManager:" << reply.error().message();
                m_checkDenied = true;
            }
            if (connectivity() == NmConnectivityFull) {
                finishReachable(true);
            }
            return;
        }
        m_checkDenied = false;
        qCDebug(lcWindow) << "connectivity check:" << reply.value();
        if (reply.value() == NmConnectivityFull) {
            finishReachable(true);
        }
    });
}

void NetworkMonitor::cancelReachable()
{
    ++m_reachableRequest;
    m_reachableTimer.stop();
    m_reachableDone = nullptr;
}

void NetworkMonitor::finishReachable(bool full)
{
    m_reachableTimer.stop();
    if (full) {
        active(&m_confirmed);
    } else {
        m_confirmed.clear();
    }
    auto done = std::move(m_reachableDone);
    m_reachableDone = nullptr;
    ++m_reachableRequest;
    if (done) {
        done(full);
    }
}

void NetworkMonitor::onPropertiesChanged(const QString &interface, const QVariantMap &changed, const QStringList &)
{
    if (interface != NmInterface) {
        return;
    }
    if (!m_frozen && changed.contains(u"ActiveConnections"_s)) {
        refreshWifi();
    }
    if (!m_reachableDone) {
        return;
    }
    const auto it = changed.constFind(u"Connectivity"_s);
    if (it != changed.cend() && it->toUInt() == NmConnectivityFull) {
        finishReachable(true);
    }
}

bool NetworkMonitor::anyActivated(const QStringList &devices) const
{
    return std::any_of(devices.cbegin(), devices.cend(), [this](const QString &device) {
        return dbusProperty(m_system, NmService, device, NmDeviceInterface, u"State"_s).toUInt() == NmDeviceActivated;
    });
}

void NetworkMonitor::waitDown(const QStringList &devices, int timeoutMs, std::function<void(bool)> done)
{
    cancelWaitDown();
    m_downDone = std::move(done);
    m_downDevices = devices;
    for (const QString &device : devices) {
        m_system.connect(NmService, device, NmDeviceInterface, u"StateChanged"_s, this,
                         SLOT(onDeviceStateChanged(uint, uint, uint)));
    }
    m_downTimer.start(timeoutMs);
    // the state may have changed before the subscription
    if (!anyActivated(devices)) {
        finishDown(true);
    }
}

void NetworkMonitor::cancelWaitDown()
{
    m_downTimer.stop();
    for (const QString &device : std::as_const(m_downDevices)) {
        m_system.disconnect(NmService, device, NmDeviceInterface, u"StateChanged"_s, this,
                            SLOT(onDeviceStateChanged(uint, uint, uint)));
    }
    m_downDevices.clear();
    m_downDone = nullptr;
}

void NetworkMonitor::finishDown(bool down)
{
    auto done = std::move(m_downDone);
    cancelWaitDown();
    if (done) {
        done(down);
    }
}

void NetworkMonitor::onDeviceStateChanged(uint newState, uint, uint)
{
    if (m_downDone && newState != NmDeviceActivated && !anyActivated(m_downDevices)) {
        finishDown(true);
    }
}
