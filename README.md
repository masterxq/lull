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

Implemented: the shared windows on a common grid with a client library for applications, the handling of Wi-Fi around
system sleep, freezing of applications in wakeups that leave the display off except for those that registered or are
on an allow list, the attribution of the packets that wake the phone and the wake statistics (session service `lulld`,
system service `lull-system`). Freezing hidden applications while the phone is in use, closing connections, wake
filters in the hardware and the wake budget are not implemented yet.

## Applications while the display is off

Applications are the units of the session's `app.slice` (`app-*.scope`, `app-*.service`, as desktop environments
start them) whose desktop entry is shown in the launcher. Autostarted agents and daemons without such an entry are
services of the session and are never frozen, nor is anything outside the session.

- **Freezing**: before the system sleeps, lulld freezes the applications (cgroup freezer through `FreezeUnit` of
  the systemd user manager). They stay frozen in wakeups that leave the display off and are thawed as soon as a
  display is on. An application that still holds a sleep inhibitor of logind is frozen only after it released it
  (it would hold up every suspend), and not at all while it holds a block inhibitor.
- **Registered applications** get what they ask for (an interval, runs for data, exact times) within the limits of
  the system: the key `registered` of the configuration, by default everything down to a run a minute. Registering is
  enough, no setup per application. Exact times keep to the shortest interval as well: the first one is exact, those
  that follow within the interval come together at its end (at most a minute late by default).
- **Allow list** (section `[allow]` of the configuration, by desktop entry id), a list of rights for a single
  application, which replaces that key for it, also to limit it (`interval=900`):
  `always` is never frozen (the dialer, the SMS application and their services by default); `packets` is thawed
  for the data that wakes the phone for it; `interval=<s>` is the shortest interval between its runs, without it
  an application runs in the large windows only; `exact` allows runs at exact times (alarms), as close together as
  the application asks for; `no` is an entry without rights: the large windows only, whatever the application asks
  for. `default` takes back the entry of an earlier file. An application that is limited this way is not locked in:
  the entry holds for the systemd unit it runs in.
- **Everybody in the large window** (`thaw-all`, on by default): every 15 minutes all frozen applications run
  until they are idle, also those that know nothing of lull or are blocked in the allow list. Mail,
  calendars and messengers keep working without any setup, only less often. The phone wakes for these windows
  only while an application is frozen.
- **Data that wakes the phone**: the system part tells lulld which socket received the first packet after a wakeup
  by the network. An application that may run for it (registered with `packets`, or on the allow list with it) is
  thawed and the phone stays awake (block inhibitor) until it is done, with several registrations until all that
  asked for packets are; a
  service gets the time to read the data; a packet for an application that may not run, or no packet at all, lets
  the phone sleep again at once. Such applications and services that receive further packets while lulld holds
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
atomic operations and `bpf_link`); without the system part lulld attributes nothing, thaws all applications that may
run for data on every wakeup by the network and leaves the end of the wakeup to the power manager.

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
application, and each wakeup keeps it awake for a while, the modem even longer. lull takes the scheduling away
from the applications: they say how long they can go without a run, and lull runs them on a common grid, once for
all that are due. Each gets a `Run` signal, does its work and answers `Done`. When all have answered (or their
time is over) and the window woke the system, the system goes back to sleep right away.

Incoming data still wakes the phone at once; that is not part of the windows. When the phone is awake anyway (woken
by data, a call or the user), runs that are overdue or due soon happen then instead of waking the phone later.

## The grid

- Time is divided into **ticks** (60 s by default) that lie on the wall clock (full minutes). Every 15th tick is a
  **large window**.
- An application asks for the longest time between two runs it accepts and gets the next shorter step of the
  grid: 1, 3, 5 or 15 ticks (the divisors of 15, so that all steps meet in the large window) or a multiple of the
  large window. An application with a 5 minute interval runs at every tick whose minute is a multiple of five; no
  application waits longer than it asked for, and applications with different intervals share their wakeups.
- How short an interval may be is a setting of the system (`registered`, or the entry of the application in the
  allow list). Ticks cost a wakeup each, shared by all applications that run at them: on one phone a wakeup a minute
  with a messenger added 1 to 2 mA to the 8.4 to 8.8 mA it needs asleep over Wi-Fi; over mobile data it can be a
  multiple of that. An application asks for a short interval only when it needs it. Without such applications the
  phone is not woken at ticks.
- A run at a tick has a short budget (3 s by default), one in a large window a longer one (15 s). An application
  can ask for more time in a run (`Extend`), up to the budget of a large window.
- **Runs that take too long**: a run without `Done` in its time is cut off, and the interval of the application
  grows by one step. A step is taken back by a run that ends in time once 15 minutes have passed without another
  long run. The application never loses the large window, and everything is reset when the display comes on. An application that misbehaves cannot keep the phone awake,
  and an application that is slow for a while (a bad network) is not shut out.
- **Missed wakeups**: when a tick was missed (the system did not wake, or suspended late), the runs are caught
  up in the next wakeup, whatever caused it.
- Applications that use the network get `Run` only once the internet is reachable. While the active connections
  are the ones the last check confirmed, there is no new check (the applications test their own connection
  anyway); after a change lulld triggers a connectivity check of NetworkManager (`CheckConnectivity`) and sends
  `Run` as soon as NetworkManager reports full connectivity. Without it after `network-wait-tick` (1 s, at a tick)
  or `network-wait` (10 s, in a large window) `Run` comes with `network` 0. NetworkManager reports full
  connectivity for every connection with a default route when no check URI is configured (Debian: package
  `network-manager-config-connectivity-debian`). Without NetworkManager `network` is always 0.
- The budgets stay below the time PowerDevil keeps the phone awake after a wakeup that left the display off (30 s).

Configuration: `/usr/share/lull/lull.conf` (defaults, with all keys explained), overridden key by key by
`/etc/lull.conf` and `~/.config/lull.conf`. It is read when lulld starts (`systemctl --user restart lull`); words it
does not know are reported in the log.

## Interface

Session bus, service `io.github.masterxq.Lull1` (D-Bus activatable), described with all options in
[data/io.github.masterxq.Lull1.xml](data/io.github.masterxq.Lull1.xml). Options, grants and the details of a run
are dictionaries, so that the interface can grow without breaking applications: unknown keys are ignored, a key
never changes its meaning, a missing key has a documented default; the property `Features` says what the service
implements.

- `io.github.masterxq.Lull1.Windows.Register(a{sv} options) -> o handle` at `/io/github/masterxq/Lull1`. Options:
  `interval-s`, `network` (none, wanted, required), `window` (any, large), `packets`, `work-ms`, `name`. The
  registration ends with `Unregister` or when the caller leaves the bus. Who registers is taken from the systemd
  unit of the caller; its rights come from the configuration.
- On the handle (`io.github.masterxq.Lull1.Registration`):
  - property `Grant` (`a{sv}`): what the application really gets, with `PropertiesChanged`: `interval-s`,
    `next-run`, `packets`, `exact`, `budget-ms`, `budget-large-ms`, `kept` (connections that stay up in the sleep),
    `stretch`;
  - signal `Run(u run, a{sv} info)`, sent only to the owner: `reason` (window, packet, exact, network-change,
    test), `budget-ms`, `network`, `network-checked`, `awake`, `large`, `exact-id`;
  - `Done(u run, a{sv} result)`, `Extend(u run, u ms) -> u granted`, `Update(a{sv} options)`,
    `ScheduleExact(t time, a{sv} options) -> u id`, `CancelExact(u id)`, `Unregister()`.
- Properties `Features`, `Tick` and `NextWindow` on `/io/github/masterxq/Lull1` (interface `Windows`); `List()`
  and `Trigger(s app, s reason)` for tools.

Applications in Qt use the client library in [client/](client) (package `lull-dev`: `find_package(LullClient)`,
target `Lull::Client`) instead of the D-Bus calls; it also covers systems
without lull and a restart of the service. How an application should behave around sleep and runs, with an
example: [docs/apps.md](docs/apps.md).

`lullctl grants` lists the registrations with what they asked for and got, their last run in time and their
overruns; `lullctl run <app>` sends an application a run at once.

Tests: `lull-plan-test` runs the grid over simulated days and `tests/conf-test.sh` checks the shipped
configuration (both through `ctest`); `tests/windows-test.sh <build directory>` runs lulld
with the test application `lull-probe` (on the client library, with faults that can be switched on) against fake
logind, NetworkManager, systemd and PowerDevil on private buses and checks itself; `tests/net-test.sh` and
`tests/apps-test.sh` print annotated logs for the handling of Wi-Fi around the sleep and of packets.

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

- `org.kde.Solid.PowerManagement.scheduleWakeup()` for one wakeup for the next window and one per exact time;
  PowerDevil calls `org.kde.PowerManagement.wakeupCallback` on `/io/github/masterxq/Lull1/wakeup`. The device must report RTC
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
- logind `PrepareForSleep` to notice resumes and to act before the suspend (delay inhibitor), a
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
