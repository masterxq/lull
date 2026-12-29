// SPDX-License-Identifier: GPL-2.0-or-later
#include "powerstate.h"

#include <QDBusArgument>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusServiceWatcher>
#include <QDBusVariant>
#include <QLoggingCategory>

#include <utility>

using namespace Qt::StringLiterals;

Q_DECLARE_LOGGING_CATEGORY(lcWindow)

namespace
{
const auto Service = u"org.kde.Solid.PowerManagement"_s;
const auto Path = u"/org/kde/Solid/PowerManagement"_s;
const auto Interface = u"org.kde.Solid.PowerManagement.WakeState"_s;
const auto PropertiesInterface = u"org.freedesktop.DBus.Properties"_s;

QStringList stringList(const QVariant &value)
{
    if (value.canConvert<QDBusArgument>()) {
        QStringList list;
        value.value<QDBusArgument>() >> list;
        return list;
    }
    return value.toStringList();
}

QList<uint> uintList(const QVariant &value)
{
    QList<uint> list;
    if (value.canConvert<QDBusArgument>()) {
        value.value<QDBusArgument>() >> list;
    } else {
        for (const QVariant &item : value.toList()) {
            list << item.toUInt();
        }
    }
    return list;
}

QVariantMap variantMap(const QVariant &value)
{
    if (value.canConvert<QDBusArgument>()) {
        QVariantMap map;
        value.value<QDBusArgument>() >> map;
        return map;
    }
    return value.toMap();
}
}

PowerState::PowerState(const QDBusConnection &session, QObject *parent)
    : QObject(parent)
    , m_session(session)
    , m_watcher(new QDBusServiceWatcher(Service, session, QDBusServiceWatcher::WatchForOwnerChange, this))
{
    connect(m_watcher, &QDBusServiceWatcher::serviceOwnerChanged, this, [this](const QString &, const QString &before, const QString &owner) {
        if (!before.isEmpty()) {
            Q_EMIT restarted();
        }
        if (owner.isEmpty()) {
            if (m_available) {
                qCInfo(lcWindow) << "wake state of the power manager gone";
                m_available = false;
                Q_EMIT changed();
            }
            return;
        }
        m_returning = true;
        fetch();
    });
}

void PowerState::start()
{
    m_session.connect(Service, Path, PropertiesInterface, u"PropertiesChanged"_s, this,
                      SLOT(onPropertiesChanged(QString, QVariantMap, QStringList)));
    fetch();
}

void PowerState::fetch()
{
    auto msg = QDBusMessage::createMethodCall(Service, Path, PropertiesInterface, u"GetAll"_s);
    msg << Interface;
    const quint64 request = ++m_fetch;
    auto *watcher = new QDBusPendingCallWatcher(m_session.asyncCall(msg), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, request](QDBusPendingCallWatcher *watcher) {
        watcher->deleteLater();
        const QDBusPendingReply<QVariantMap> reply = *watcher;
        if (request != m_fetch) {
            return;
        }
        if (std::exchange(m_returning, false)) {
            Q_EMIT returned();
        }
        if (reply.isError() || !reply.value().contains(u"State"_s)) {
            if (m_available) {
                m_available = false;
                Q_EMIT changed();
            }
            qCInfo(lcWindow) << "no wake state from the power manager, applications are not frozen";
            return;
        }
        const bool was = m_available;
        m_available = true;
        if (!was) {
            qCInfo(lcWindow) << "following the wake state of the power manager";
        }
        apply(reply.value());
    });
}

void PowerState::onPropertiesChanged(const QString &interface, const QVariantMap &changed, const QStringList &invalidated)
{
    Q_UNUSED(invalidated)
    if (interface != Interface || !changed.contains(u"State"_s)) {
        return;
    }
    m_available = true;
    apply(changed);
}

void PowerState::apply(const QVariantMap &properties)
{
    if (properties.contains(u"State"_s)) {
        m_state = State(properties.value(u"State"_s).toUInt());
    }
    if (properties.contains(u"Reason"_s)) {
        m_reason = properties.value(u"Reason"_s).toString();
    }
    if (properties.contains(u"Sequence"_s)) {
        m_sequence = properties.value(u"Sequence"_s).toULongLong();
    }
    if (properties.contains(u"LastWakeup"_s)) {
        const QVariantMap wakeup = variantMap(properties.value(u"LastWakeup"_s));
        m_lastWakeup.types = wakeup.value(u"types"_s).toUInt();
        m_lastWakeup.sources = stringList(wakeup.value(u"sources"_s));
        m_lastWakeup.names = stringList(wakeup.value(u"names"_s));
        m_lastWakeup.cookies = uintList(wakeup.value(u"cookies"_s));
        m_lastWakeup.boottimeUs = wakeup.value(u"boottime"_s).toULongLong();
    }
    Q_EMIT changed();
}
