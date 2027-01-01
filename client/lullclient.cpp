// SPDX-License-Identifier: GPL-2.0-or-later
#include "lullclient.h"

#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusReply>
#include <QDBusServiceWatcher>
#include <QDBusVariant>
#include <QLoggingCategory>

using namespace Qt::StringLiterals;

Q_LOGGING_CATEGORY(lcLullClient, "lull.client", QtInfoMsg)

namespace
{
const auto Service = u"io.github.masterxq.Lull1"_s;
const auto ManagerPath = u"/io/github/masterxq/Lull1"_s;
const auto WindowsInterface = u"io.github.masterxq.Lull1.Windows"_s;
const auto RegistrationInterface = u"io.github.masterxq.Lull1.Registration"_s;
const auto PropertiesInterface = u"org.freedesktop.DBus.Properties"_s;
// ids of runs the client makes up lie above those of the service
constexpr uint FallbackBase = 0x80000000;
}

namespace Lull
{
Client::Client(const Options &options, QObject *parent, const QDBusConnection &bus)
    : QObject(parent)
    , m_bus(bus)
    , m_options(options)
    , m_watcher(new QDBusServiceWatcher(Service, bus, QDBusServiceWatcher::WatchForOwnerChange, this))
{
    qRegisterMetaType<Lull::Run>();
    m_fallback.setSingleShot(true);
    connect(&m_fallback, &QTimer::timeout, this, &Client::fallbackRun);
    // the service restarted or went away: its registrations are gone with it
    connect(m_watcher, &QDBusServiceWatcher::serviceOwnerChanged, this, [this](const QString &, const QString &, const QString &owner) {
        unmanaged();
        if (!owner.isEmpty()) {
            registerNow();
        }
    });
    armFallback();
    registerNow();
}

Client::~Client()
{
    if (managed()) {
        m_bus.call(QDBusMessage::createMethodCall(Service, m_path, RegistrationInterface, u"Unregister"_s), QDBus::NoBlock);
    }
}

QVariantMap Client::optionMap() const
{
    static const QString networks[] = {u"none"_s, u"wanted"_s, u"required"_s};
    return {
        {u"interval-s"_s, qulonglong(m_options.intervalS)},
        {u"network"_s, networks[int(m_options.network)]},
        {u"window"_s, m_options.largeOnly ? u"large"_s : u"any"_s},
        {u"packets"_s, m_options.packets},
        {u"work-ms"_s, m_options.workMs},
        {u"name"_s, m_options.name},
    };
}

void Client::setOptions(const Options &options)
{
    m_options = options;
    if (managed()) {
        auto msg = QDBusMessage::createMethodCall(Service, m_path, RegistrationInterface, u"Update"_s);
        msg << optionMap();
        m_bus.call(msg, QDBus::NoBlock);
        fetchGrant();
    }
    armFallback();
}

quint64 Client::intervalS() const
{
    return managed() ? m_grant.value(u"interval-s"_s).toULongLong() : m_options.intervalS;
}

void Client::registerNow()
{
    auto msg = QDBusMessage::createMethodCall(Service, ManagerPath, WindowsInterface, u"Register"_s);
    const QVariantMap sent = optionMap();
    msg << sent;
    const quint64 request = ++m_registering;
    auto *watcher = new QDBusPendingCallWatcher(m_bus.asyncCall(msg), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, request, sent](QDBusPendingCallWatcher *watcher) {
        watcher->deleteLater();
        const QDBusPendingReply<QDBusObjectPath> reply = *watcher;
        if (request != m_registering) {
            // Registered twice: the call that started the service is answered after the service appeared on the bus
            // and was registered with again. Nobody would answer the runs of this registration.
            if (!reply.isError() && reply.value().path() != m_path) {
                m_bus.call(QDBusMessage::createMethodCall(Service, reply.value().path(), RegistrationInterface, u"Unregister"_s),
                           QDBus::NoBlock);
            }
            return;
        }
        if (reply.isError()) {
            qCInfo(lcLullClient) << "no lull service, running on a timer:" << reply.error().message();
            return;
        }
        m_path = reply.value().path();
        m_bus.connect(Service, m_path, RegistrationInterface, u"Run"_s, this, SLOT(onRun(uint, QVariantMap)));
        m_bus.connect(Service, m_path, PropertiesInterface, u"PropertiesChanged"_s, this,
                      SLOT(onPropertiesChanged(QString, QVariantMap, QStringList)));
        qCInfo(lcLullClient).noquote() << "registered with lull at" << m_path;
        // options set while the registration was on its way
        if (optionMap() != sent) {
            auto update = QDBusMessage::createMethodCall(Service, m_path, RegistrationInterface, u"Update"_s);
            update << optionMap();
            m_bus.call(update, QDBus::NoBlock);
        }
        // exact times set before, or lost with a restart of the service
        for (auto it = m_exact.begin(); it != m_exact.end(); ++it) {
            delete it->timer;
            it->timer = nullptr;
            sendExact(it.key());
        }
        Q_EMIT managedChanged();
        fetchGrant();
    });
}

void Client::unmanaged()
{
    ++m_registering;
    if (!managed()) {
        return;
    }
    m_bus.disconnect(Service, m_path, RegistrationInterface, u"Run"_s, this, SLOT(onRun(uint, QVariantMap)));
    m_bus.disconnect(Service, m_path, PropertiesInterface, u"PropertiesChanged"_s, this,
                     SLOT(onPropertiesChanged(QString, QVariantMap, QStringList)));
    m_path.clear();
    m_grant.clear();
    for (auto it = m_exact.begin(); it != m_exact.end(); ++it) {
        it->remote = 0;
        exactLocally(it.key());
    }
    qCInfo(lcLullClient) << "lull service gone, running on a timer";
    armFallback();
    Q_EMIT managedChanged();
    Q_EMIT grantChanged();
}

void Client::fetchGrant()
{
    auto msg = QDBusMessage::createMethodCall(Service, m_path, PropertiesInterface, u"Get"_s);
    msg << RegistrationInterface << u"Grant"_s;
    const QString path = m_path;
    auto *watcher = new QDBusPendingCallWatcher(m_bus.asyncCall(msg), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, path](QDBusPendingCallWatcher *watcher) {
        watcher->deleteLater();
        const QDBusPendingReply<QDBusVariant> reply = *watcher;
        if (reply.isError() || path != m_path) {
            return;
        }
        m_grant = qdbus_cast<QVariantMap>(reply.value().variant());
        armFallback();
        Q_EMIT grantChanged();
    });
}

void Client::onPropertiesChanged(const QString &interface, const QVariantMap &changed, const QStringList &)
{
    if (interface != RegistrationInterface || !changed.contains(u"Grant"_s)) {
        return;
    }
    m_grant = qdbus_cast<QVariantMap>(changed.value(u"Grant"_s));
    armFallback();
    Q_EMIT grantChanged();
}

// Without the service the timer is the schedule. With it the timer only catches a run that did not come for twice
// the interval: the timer stands still while the system sleeps and while the application is frozen, so it counts
// the time the application could have worked.
void Client::armFallback()
{
    const quint64 interval = intervalS();
    if (!interval) {
        m_fallback.stop();
        return;
    }
    const quint64 seconds = managed() ? 2 * interval + 30 : interval;
    m_fallback.start(int(std::min<quint64>(seconds * 1000, 0x7fffffff)));
}

void Client::fallbackRun()
{
    if (managed()) {
        qCWarning(lcLullClient) << "no run from lull for twice the interval, running once without it";
    }
    Run run;
    run.id = FallbackBase + ++m_fallbackId;
    run.reason = u"window"_s;
    run.fallback = true;
    armFallback();
    Q_EMIT this->run(run);
}

void Client::onRun(uint id, const QVariantMap &info)
{
    Run run;
    run.id = id;
    run.reason = info.value(u"reason"_s, u"window"_s).toString();
    run.budgetMs = info.value(u"budget-ms"_s).toUInt();
    run.network = info.value(u"network"_s).toUInt();
    run.networkChecked = info.value(u"network-checked"_s).toBool();
    run.awake = info.value(u"awake"_s).toBool();
    run.large = info.value(u"large"_s).toBool();
    const uint remote = info.value(u"exact-id"_s).toUInt();
    if (remote) {
        for (auto it = m_exact.begin(); it != m_exact.end(); ++it) {
            if (it->remote == remote) {
                run.exactId = it.key();
                delete it->timer;
                m_exact.erase(it);
                break;
            }
        }
    }
    armFallback();
    Q_EMIT this->run(run);
}

void Client::done(const Run &run)
{
    if (run.fallback || !managed()) {
        return;
    }
    auto msg = QDBusMessage::createMethodCall(Service, m_path, RegistrationInterface, u"Done"_s);
    msg << run.id << QVariantMap();
    m_bus.call(msg, QDBus::NoBlock);
}

uint Client::extend(const Run &run, uint ms)
{
    if (run.fallback || !managed()) {
        return ms;
    }
    auto msg = QDBusMessage::createMethodCall(Service, m_path, RegistrationInterface, u"Extend"_s);
    msg << run.id << ms;
    const QDBusReply<uint> reply = m_bus.call(msg, QDBus::Block, 1000);
    return reply.isValid() ? reply.value() : 0;
}

uint Client::scheduleExact(const QDateTime &time)
{
    const uint id = ++m_exactId;
    m_exact.insert(id, {time, 0, nullptr});
    if (managed()) {
        sendExact(id);
    } else {
        exactLocally(id);
    }
    return id;
}

void Client::sendExact(uint id)
{
    auto msg = QDBusMessage::createMethodCall(Service, m_path, RegistrationInterface, u"ScheduleExact"_s);
    msg << qulonglong(m_exact.value(id).time.toSecsSinceEpoch()) << QVariantMap();
    const QString path = m_path;
    auto *watcher = new QDBusPendingCallWatcher(m_bus.asyncCall(msg), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, id, path](QDBusPendingCallWatcher *watcher) {
        watcher->deleteLater();
        const QDBusPendingReply<uint> reply = *watcher;
        const auto it = m_exact.find(id);
        if (it == m_exact.end() || path != m_path) {
            return;
        }
        if (reply.isError() || !reply.value()) {
            qCInfo(lcLullClient) << "exact time not taken by lull, on a timer:" << reply.error().message();
            exactLocally(id);
            return;
        }
        it->remote = reply.value();
    });
}

void Client::exactLocally(uint id)
{
    const auto it = m_exact.find(id);
    if (it == m_exact.end()) {
        return;
    }
    delete it->timer;
    it->timer = new QTimer(this);
    it->timer->setSingleShot(true);
    connect(it->timer, &QTimer::timeout, this, [this, id] {
        const auto it = m_exact.find(id);
        if (it == m_exact.end()) {
            return;
        }
        // the timer stands still while the system sleeps
        const qint64 left = QDateTime::currentDateTime().msecsTo(it->time);
        if (left > 0) {
            it->timer->start(int(std::min<qint64>(left, 60000)));
            return;
        }
        it->timer->deleteLater();
        m_exact.erase(it);
        Run run;
        run.id = FallbackBase + ++m_fallbackId;
        run.reason = u"exact"_s;
        run.exactId = id;
        run.fallback = true;
        Q_EMIT this->run(run);
    });
    it->timer->start(int(std::clamp<qint64>(QDateTime::currentDateTime().msecsTo(it->time), 0, 60000)));
}

void Client::cancelExact(uint id)
{
    const auto it = m_exact.find(id);
    if (it == m_exact.end()) {
        return;
    }
    if (it->remote && managed()) {
        auto msg = QDBusMessage::createMethodCall(Service, m_path, RegistrationInterface, u"CancelExact"_s);
        msg << it->remote;
        m_bus.call(msg, QDBus::NoBlock);
    }
    delete it->timer;
    m_exact.erase(it);
}
}
