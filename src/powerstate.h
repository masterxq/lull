// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QDBusConnection>
#include <QObject>
#include <QStringList>
#include <QVariantMap>

class QDBusServiceWatcher;

// The wake state the power manager publishes (org.kde.Solid.PowerManagement.WakeState of PowerDevil): Awake while
// the display is on, Dark while it is off (also in a wakeup that left it off), Suspending from PrepareForSleep(true)
// until the resume; with what woke the system last. Without it lull freezes nothing.
class PowerState : public QObject
{
    Q_OBJECT

public:
    enum class State : uint { Awake = 0, Dark = 1, Suspending = 2 };
    // bits of LastWakeup.types
    static constexpr uint TypeTimer = 1;
    static constexpr uint TypeNetwork = 4;
    static constexpr uint TypeTelephony = 8;

    struct Wakeup {
        uint types = 0;
        QStringList sources; // sysfs paths of the devices of the wakeup sources
        QStringList names; // names of the wakeup sources
        QList<uint> cookies; // scheduled wakeups that fired with it
        quint64 boottimeUs = 0; // CLOCK_BOOTTIME when the power manager saw the resume, 0 if it does not tell
    };

    explicit PowerState(const QDBusConnection &session, QObject *parent = nullptr);
    void start();

    bool available() const { return m_available; }
    State state() const { return m_state; }
    QString reason() const { return m_reason; }
    quint64 sequence() const { return m_sequence; }
    const Wakeup &lastWakeup() const { return m_lastWakeup; }

Q_SIGNALS:
    // also when it becomes available or goes away
    void changed();
    // the power manager ended or was replaced: it has forgotten the wakeups it was asked for
    void restarted();
    // another one is there and can be asked
    void returned();

private Q_SLOTS:
    void onPropertiesChanged(const QString &interface, const QVariantMap &changed, const QStringList &invalidated);

private:
    void fetch();
    void apply(const QVariantMap &properties);

    QDBusConnection m_session;
    QDBusServiceWatcher *m_watcher;
    bool m_available = false;
    State m_state = State::Awake;
    QString m_reason;
    quint64 m_sequence = 0;
    Wakeup m_lastWakeup;
    quint64 m_fetch = 0;
    bool m_returning = false;
};
