// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QDBusConnection>
#include <QObject>
#include <QStringList>
#include <QTimer>

#include <functional>

// value of a D-Bus property, invalid on error
QVariant dbusProperty(const QDBusConnection &bus, const QString &service, const QString &path, const QString &interface,
                      const QString &name);

// What lulld needs from NetworkManager: the kinds of active connections, the Wi-Fi links, whether the internet
// is reachable (NetworkManager's connectivity check) and when a Wi-Fi link went down.
class NetworkMonitor : public QObject
{
    Q_OBJECT

public:
    static constexpr uint Mobile = 1;
    static constexpr uint Wifi = 2;
    static constexpr uint Other = 4;

    struct WifiLink {
        QString device; // NetworkManager device object
        QString interface;
    };

    explicit NetworkMonitor(const QDBusConnection &system, QObject *parent = nullptr);
    void start();

    // NetworkManager owns its name on the system bus
    bool available() const;
    // kinds of activated connections (Mobile, Wifi, Other)
    uint kinds() const;
    // The internet counts as reachable without a new check: NetworkManager reports full connectivity and the
    // activated connections are the ones a check confirmed last. kinds is set as by kinds().
    bool settled(uint *kinds);
    // activated Wi-Fi links as of the last change NetworkManager reported while not frozen: NetworkManager starts
    // to take Wi-Fi down as soon as it sees PrepareForSleep(true), before lulld can ask
    QList<WifiLink> activeWifi() const { return m_wifi; }
    void setFrozen(bool frozen);

    // Triggers one connectivity check and calls done(true) as soon as NetworkManager reports full connectivity
    // that the check or a later state change confirmed, done(false) after timeoutMs or without NetworkManager.
    // A new call or cancelReachable() drops the previous request.
    void checkReachable(int timeoutMs, std::function<void(bool)> done);
    void cancelReachable();

    // Calls done(true) as soon as none of the devices is activated any more, done(false) after timeoutMs.
    void waitDown(const QStringList &devices, int timeoutMs, std::function<void(bool)> done);
    void cancelWaitDown();

private Q_SLOTS:
    void onPropertiesChanged(const QString &interface, const QVariantMap &changed, const QStringList &invalidated);
    void onDeviceStateChanged(uint newState, uint oldState, uint reason);
    void onStateChanged(uint state);

private:
    void finishReachable(bool full);
    void finishDown(bool down);
    bool anyActivated(const QStringList &devices) const;
    uint connectivity() const;
    // activated connections: their kinds and their object paths as one string
    uint active(QString *signature) const;
    void refreshWifi();

    QDBusConnection m_system;
    QList<WifiLink> m_wifi;
    bool m_frozen = false;

    std::function<void(bool)> m_reachableDone;
    QTimer m_reachableTimer;
    quint64 m_reachableRequest = 0;
    bool m_checkDenied = false;
    // activated connections when a check confirmed full connectivity last
    QString m_confirmed;

    std::function<void(bool)> m_downDone;
    QStringList m_downDevices;
    QTimer m_downTimer;
};
