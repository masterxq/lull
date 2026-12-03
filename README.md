# lull

Keeps a phone's apps quiet in the background and while the phone sleeps.

A phone sleeps most of the time, yet some apps must stay reachable: messengers, mail clients, push services.
Desktop apps were never written for that and drain the battery when left running in the background or when they
wake the phone at will. lull holds one policy for apps nobody is looking at: what may run in the background, what
may wake the phone, and when background work is done.

lull is a standalone component without ties to a particular distribution; it talks to the usual services of a Linux
phone (systemd, the compositor, the power manager, NetworkManager, ModemManager).

## Target architecture

![lull target architecture](docs/architecture.png)

- **Allow list**: apps that may run in the background or wake the phone. Apps can ask through the background portal
  of xdg-desktop-portal.
- **Shared windows**: apps do not schedule wake-ups themselves. They register with the longest gap they tolerate;
  lull wakes the phone once for all of them and lets it sleep again as soon as all are done.
- **App freezing**: hidden apps and apps during short wake-ups that left the display off are frozen unless they
  are allowed.
- **Connections**: before the phone sleeps, connections that may not wake it are closed; allowed connections
  become wake filters in the Wi-Fi chip or stay open through the modem, with keep-alives offloaded where the
  hardware can.
- **Wake budget**: apps that wake the phone too often lose that right.

The source of the drawing is [docs/architecture.html](docs/architecture.html).

## Status

Implemented: the shared windows, the handling of Wi-Fi around system sleep, freezing of applications in wakeups that
leave the display off with an allow list, the attribution of the packets that wake the phone and the wake
statistics (session service `lulld`, system service `lull-system`). Freezing hidden applications while the phone is
in use, closing connections, wake filters in the hardware and the wake budget are not implemented yet.

## Applications while the display is off

Applications are the units of the session's `app.slice` (`app-*.scope`, `app-*.service`, as desktop environments
start them) whose desktop entry is shown in the launcher. Autostarted agents and daemons without such an entry are
services of the session and are never frozen, nor is anything outside the session.

- **Freezing**: before the system sleeps, lulld freezes the applications (cgroup freezer through `FreezeUnit` of
  the systemd user manager). They stay frozen in wakeups that leave the display off and are thawed as soon as a
  display is on. An application that still holds a sleep inhibitor of logind is frozen only after it released it
  (it would hold up every suspend), and not at all while it holds a block inhibitor.
- **Allow list** (section `[allow]` of the configuration, by desktop entry id): `always` is never frozen (the dialer,
  the SMS application and their services by default); `packets` is thawed for the data that wakes the phone for
  it; an interval in seconds adds a window at least that often, also for applications that know nothing of lull (by
  default the Signal client Sigmo, every 15 minutes).
- **Data that wakes the phone**: the system part tells lulld which socket received the first packet after a wakeup
  by the network. An allowed application is thawed and the phone stays awake (block inhibitor) until it is done; a
  service gets the time to read the data; a packet for an application that may not run, or no packet at all, lets
  the phone sleep again at once. Allowed applications and services that receive further packets while lulld holds
  the wakeup up (on any interface) get their time as well.
- **Done** without registration means: the unit used no CPU for `idle` seconds, holds no sleep inhibitor and left
  no unread data on the socket of the packet; at most `busy-limit` seconds. A notification sound that is still
  playing is up to the system: a service that holds a sleep inhibitor while a playback stream runs keeps the phone
  awake until it ends.
- **Display state**: lulld follows the wake state of the power manager (`Awake`, `Dark`, `Suspending`, see below).
  Without it nothing is frozen and Wi-Fi is not blocked; windows work as before.

## System part

`lull-system` (system service, root) loads a BPF program at the ingress of the root cgroup (`cgroup_skb`). While
armed, from `PrepareForSleep(true)` until 20 seconds after the resume, it records the first 64 packets that reach
a socket after the system slept, with the cgroup of the socket; the cgroup names the application. Watchers on the
system bus (`Watch()`) get a `Packet` signal per network interface and cgroup, described in
[data/io.github.masterxq.Lull1.System.xml](data/io.github.masterxq.Lull1.System.xml); the cgroups of other users
stay unnamed. The program needs a kernel with `CONFIG_CGROUP_BPF` and `CONFIG_SOCK_CGROUP_DATA` (5.12 or newer, for
atomic operations and `bpf_link`); without the system part lulld attributes nothing, thaws the allowed applications
on every wakeup by the network and leaves the end of the wakeup to the power manager.

Which source woke the system lulld reads itself from the event counters of the kernel wakeup sources
(`/sys/class/wakeup`): a source on a network device, or on the parent device of network devices without sources of
their own (a Wi-Fi chip), is a wakeup by the network; a real-time clock is a timer.

## Wake statistics

lulld records every wakeup: time, kind (window, timer, network, other), source, the application or service that
received the first packet, time awake and what ended it. `lullctl wakes [hours]` prints a summary and the list,
the D-Bus method is `io.github.masterxq.Lull1.Wakes.List`; details in [docs/wake-statistics.md](docs/wake-statistics.md).

## Shared windows

Messengers, mail clients and push services need to do a little work now and then while the phone sleeps: send a
keepalive, fetch what arrived. If every application schedules its own wakeup, the phone wakes once per
application, and each wakeup keeps it awake for a while. lull takes the scheduling away from the applications: they
register with the longest gap they tolerate between two runs, and lull wakes the system at times it chooses, once
for all of them. In such a window every application that would otherwise be overdue before the next window gets a
`Run` signal, does its work and answers `Done`. When all have answered (or the budget is used up) and the window
woke the system, the system goes back to sleep right away.

Incoming data still wakes the phone at once; that is not part of the windows. When the phone is awake anyway (woken
by data, a call or the user) and a window is near, the window runs early instead of waking the phone later.

## Interface

Session bus, service `io.github.masterxq.Lull1` (D-Bus activatable), described with all arguments in
[data/io.github.masterxq.Lull1.xml](data/io.github.masterxq.Lull1.xml):

- `io.github.masterxq.Lull1.Windows.Register(s app_id, u interval, u flags) -> o handle` at
  `/io/github/masterxq/Lull1`; flag 1: the application needs the network in its run. The registration ends with
  `Unregister` or when the caller leaves the bus.
- On the handle (`io.github.masterxq.Lull1.Registration`): signal `Run(u window, u budget_ms, u network)`, sent only
  to the owner; method `Done(u window)`; `SetInterval(u)`; `Unregister()`.
- Properties `Period` and `NextWindow` on `/io/github/masterxq/Lull1` (interface `Windows`).

A minimal client with Qt:

```cpp
auto bus = QDBusConnection::sessionBus();
auto call = QDBusMessage::createMethodCall("io.github.masterxq.Lull1", "/io/github/masterxq/Lull1",
                                           "io.github.masterxq.Lull1.Windows", "Register");
call << QStringLiteral("org.example.App") << 900u << 1u;   // every 15 min at most, needs the network
QString handle = QDBusReply<QDBusObjectPath>(bus.call(call)).value().path();
bus.connect("io.github.masterxq.Lull1", handle, "io.github.masterxq.Lull1.Registration", "Run",
            this, SLOT(onRun(uint, uint, uint)));
// onRun(): do the work within the budget, then call Done(window) on the handle
```

How an application should behave around sleep and windows: [docs/apps.md](docs/apps.md).

`tests/probe.cpp` (`lull-probe`) is a complete client used for testing. `tests/net-test.sh <build directory>` runs
lulld against fake logind, NetworkManager, PowerDevil and kernel interfaces on private buses, `tests/apps-test.sh`
in the same way against a fake systemd user manager and system part for freezing, packets and statistics.

## Scheduling

- The period between windows is the shortest interval of all registrations, limited to `min-period` and
  `max-period` of the configuration (defaults 15 and 60 minutes). An application cannot make windows more frequent
  than `min-period`.
- Windows lie on a grid with the period as spacing. A window runs every registration that would be overdue at the
  next window; registrations with a longer interval skip windows. No application waits longer than its interval
  (rounded to the start of a window), and there is one wakeup per period however many applications register.
- Applications that need the network get `Run` only once the internet is reachable: lulld triggers one
  connectivity check of NetworkManager per window (`CheckConnectivity`) and sends `Run` as soon as NetworkManager
  reports full connectivity, from that check or from a later one (NetworkManager checks again when a connection
  comes up). Without full connectivity after `network-wait` seconds `Run` comes with `network` 0. `network` says
  which kinds of connection are active. NetworkManager reports full connectivity for every connection with a
  default route when no check URI is configured (Debian: package `network-manager-config-connectivity-debian`).
  Without NetworkManager `network` is always 0.
- The budget of a window (`budget`, default 20 s, at most 25 s) stays below the time PowerDevil keeps the phone
  awake after a wakeup that left the display off (30 s).

Configuration: `/usr/share/lull/lull.conf` (defaults, with all keys explained), overridden key by key by
`/etc/lull.conf` and `~/.config/lull.conf`.

## Wi-Fi and system sleep

lulld holds a delay inhibitor of logind for sleep while the system is awake. On `PrepareForSleep(true)` it looks
at the active Wi-Fi connections: an interface without wake-on-WLAN triggers (nl80211) loses its connection in the
sleep, NetworkManager disconnects it before the suspend or the kernel during it. With wake-on-WLAN the connection
stays and lulld releases the inhibitor at once.

- **Window before the sleep**: when such a Wi-Fi connection goes away and applications that need the network are
  registered (applications that only have windows by the allow list handle `PrepareForSleep` themselves), lulld
  waits until NetworkManager has taken the Wi-Fi device down and runs a window for these applications with the connections that are left (usually mobile data that stays connected in the sleep), after
  a connectivity check as in every window. Its budget is `switch-budget`, at most the time logind waits for delay
  inhibitors (`InhibitDelayMaxUSec`, 5 s by default) minus 0.5 s. Without a reachable network there is no `Run`.
  This window does not count as a run of the interval. Then lulld releases the inhibitor.
- **Wi-Fi off while dark**: lulld also soft-blocks the radio of such an interface (rfkill) before the sleep, so
  that wakeups that leave the display off (windows, incoming data, calls before the display comes on) neither
  reconnect nor scan; applications get mobile data there. The block goes away as soon as the power manager reports
  the state `Awake` (display on), when lulld exits and, after a crash, when it starts again. It needs write access to
  `/dev/rfkill` (systemd grants it to the user of the active seat) and the wake state of the power manager;
  `off-while-dark=false` in section `[wifi]` turns it off. A Wi-Fi connection that wake-on-WLAN
  keeps in the sleep is not touched; if it is lost during the sleep, NetworkManager reconnects as usual.

## Power management backend

lulld uses PowerDevil (Plasma):

- `org.kde.Solid.PowerManagement.scheduleWakeup()` for exactly one wakeup, the next window; PowerDevil calls
  `org.kde.PowerManagement.wakeupCallback` on `/io/github/masterxq/Lull1/wakeup`. The device must report RTC
  wakeups as `timer` wakeups so that PowerDevil leaves the display off.
- `org.kde.Solid.PowerManagement.wakeupHandled()` at the end of a dark wakeup lull decides on (its own windows, and
  wakeups by the network with the system part): it ends lull's part of the wakeup (the network, its own scheduled
  wakeup); PowerDevil then suspends once the other consumers of the wakeup are done and no suspend inhibition is
  held. Without that method (unpatched PowerDevil) the phone sleeps again after PowerDevil's idle time.
- `org.kde.Solid.PowerManagement.WakeState` (properties `State`, `Sequence`, `LastWakeup`, signal
  `PropertiesChanged`): whether the display is on (`Awake`), off (`Dark`) or the system suspends; after a resume
  lulld starts its handling of the wakeup once the state after the suspend is reported. `LastWakeup` names the
  kind of the wakeup and the devices of the wakeup sources, from which lulld takes the network interfaces of a
  wakeup by the network. Without this interface lulld freezes nothing and does not block Wi-Fi.
- logind `PrepareForSleep` to notice resumes for early windows and to act before the suspend (delay inhibitor), a
  block inhibitor while an application handles data that woke the phone, `ListInhibitors` for the inhibitors of
  applications, NetworkManager for the connections and the connectivity check (permission `network-control`,
  granted to active sessions by default; without it lulld relies on the connectivity state NetworkManager keeps
  itself), the systemd user manager for freezing.

## Building

    cmake -B build -G Ninja -DCMAKE_INSTALL_PREFIX=/usr && ninja -C build

Needs Qt 6 (Core, DBus) and the Linux UAPI headers. Installs `lulld` and `lull-system` to `libexec`, `lullctl`, a
D-Bus activation file, a systemd user unit (`lull.service`, part of the graphical session), a systemd system unit
(`lull-system.service`) with its D-Bus policy, the interface descriptions and the default configuration.

## License

GPL-2.0-or-later. Parts of this project were written with the help of an AI assistant.
