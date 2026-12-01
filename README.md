# moblix-maintenance

Shared maintenance windows for background work on a phone that sleeps most of the time.

Messengers, mail clients and push services need to do a little work now and then while the phone sleeps: send a
keepalive, fetch what arrived. If every application schedules its own wakeup, the phone wakes once per
application, and each wakeup keeps it awake for a while. This service takes the scheduling away from the
applications: they register with the longest gap they tolerate between two runs, and the service wakes the system
at times it chooses, once for all of them. In such a window every application that would otherwise be overdue
before the next window gets a `Run` signal, does its work and answers `Done`. When all have answered (or the
budget is used up) and the window woke the system, the system goes back to sleep right away.

Incoming data still wakes the phone at once; that is not part of the windows. When the phone is awake anyway (woken
by data, a call or the user) and a window is near, the window runs early instead of waking the phone later.

## Interface

Session bus, service `org.moblix.Maintenance1` (D-Bus activatable), described with all arguments in
[data/org.moblix.Maintenance1.xml](data/org.moblix.Maintenance1.xml):

- `org.moblix.Maintenance1.Manager.Register(s app_id, u interval, u flags) -> o handle` at
  `/org/moblix/Maintenance1`; flag 1: the application needs the network in its run. The registration ends with
  `Unregister` or when the caller leaves the bus.
- On the handle (`org.moblix.Maintenance1.Registration`): signal `Run(u window, u budget_ms, u network)`, sent only
  to the owner; method `Done(u window)`; `SetInterval(u)`; `Unregister()`.
- Properties `Period` and `NextWindow` on the manager.

A minimal client with Qt:

```cpp
auto bus = QDBusConnection::sessionBus();
auto call = QDBusMessage::createMethodCall("org.moblix.Maintenance1", "/org/moblix/Maintenance1",
                                           "org.moblix.Maintenance1.Manager", "Register");
call << QStringLiteral("org.example.App") << 900u << 1u;   // every 15 min at most, needs the network
QString handle = QDBusReply<QDBusObjectPath>(bus.call(call)).value().path();
bus.connect("org.moblix.Maintenance1", handle, "org.moblix.Maintenance1.Registration", "Run",
            this, SLOT(onRun(uint, uint, uint)));
// onRun(): do the work within the budget, then call Done(window) on the handle
```

`tests/probe.cpp` (`maintenance-probe`) is a complete client used for testing.

## Scheduling

- The period between windows is the shortest interval of all registrations, limited to `min-period` and
  `max-period` of the configuration (defaults 15 and 60 minutes). An application cannot make windows more frequent
  than `min-period`.
- Windows lie on a grid with the period as spacing. A window runs every registration that would be overdue at the
  next window; registrations with a longer interval skip windows. No application waits longer than its interval
  (rounded to the start of a window), and there is one wakeup per period however many applications register.
- Applications that need the network get `Run` once NetworkManager reports a connection (state connected-site or
  better), after at most `network-wait` seconds. `network` in `Run` says which kinds of connection are active.
  With mobile data kept connected while the phone sleeps the network is there at once; a connection that is
  re-established after the resume (Wi-Fi without wake-on-WLAN) is waited for.
- The budget of a window (`budget`, default 20 s, at most 25 s) stays below the time PowerDevil keeps the phone
  awake after a wakeup that left the display off (30 s).

Configuration: `/usr/share/moblix-maintenance/moblix-maintenance.conf` (defaults), overridden key by key by
`/etc/moblix-maintenance.conf` and `~/.config/moblix-maintenance.conf`.

## Power management backend

The service uses PowerDevil (Plasma):

- `org.kde.Solid.PowerManagement.scheduleWakeup()` for exactly one wakeup, the next window; PowerDevil calls
  `org.kde.PowerManagement.wakeupCallback` on `/org/moblix/Maintenance1/wakeup`. The device must report RTC
  wakeups as `timer` wakeups so that PowerDevil leaves the display off.
- `org.kde.Solid.PowerManagement.wakeupHandled()` at the end of a window it woke the system for; PowerDevil then
  suspends unless the user woke the phone, a call woke it or a suspend inhibition is held. Without that method
  (unpatched PowerDevil) the phone sleeps again after PowerDevil's idle time.
- logind `PrepareForSleep` to notice resumes for early windows, NetworkManager for the network state.

## Building

    cmake -B build -G Ninja -DCMAKE_INSTALL_PREFIX=/usr && ninja -C build

Needs Qt 6 (Core, DBus). Installs the service to `libexec`, a D-Bus activation file, a systemd user unit
(`moblix-maintenance.service`, part of the graphical session), the interface description and the default
configuration.

## License

GPL-2.0-or-later. Parts of this project were written with the help of an AI assistant.
