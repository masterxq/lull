# Guide for applications

How an application behaves so that the phone can sleep and the application still gets its work done. The interface
itself is described in the [README](../README.md#interface) and in
[io.github.masterxq.Lull1.xml](../data/io.github.masterxq.Lull1.xml).

## The client library

For Qt there is a small library in [client/](../client) (`Lull::Client`, a static library with one header): with
the package `lull-dev` installed, `find_package(LullClient)` and link `Lull::Client`; or add the directory to your
build with `add_subdirectory` or `FetchContent`. It registers, follows what
was granted, registers again when the service restarts and, where there is no lull, drives the same signal from a
timer of its own, so that your application has one code path:

```cpp
Lull::Options options;
options.intervalS = 85;                               // the server drops an idle connection after 85 s
options.network = Lull::Options::Network::Required;
options.packets = true;                               // a run when data for us wakes the phone
auto *lull = new Lull::Client(options, this);
connect(lull, &Lull::Client::run, this, [this, lull](const Lull::Run &run) {
    // run.reason: window, packet, exact, network-change; run.network: what is connected; run.budgetMs: your time
    doTheWork(run, [lull, run] { lull->done(run); });  // always answer, also when the work failed
});
connect(lull, &Lull::Client::grantChanged, this, [this, lull] {
    // lull->intervalS() is what you really get; choose how to work from it (see "What you get")
});
```

`tests/probe.cpp` is a complete application on the library. Other languages use the D-Bus interface directly.

## lull is optional

- With the library nothing is to do: without the service its runs come from a timer (`run.fallback`), which does
  not wake a sleeping system. If you need wakeups on a system without lull, keep a concept of your own for that
  case, but never use it when lull is there (`Lull::Client::managed()`): wakeups lull does not know about are not
  aligned with the others and break the idea of one wakeup for all.
- Do not schedule wakeups yourself (for example through the power manager) while registered. For a run at an exact
  time (an alarm) there is `scheduleExact`; the grant says whether you may (`exact`).
- An application that does not register is not lost: in the large window (every 15 minutes by default) lull thaws
  every frozen application until it is idle. It gets no signal, though, and cannot say when it is done.

## What you get

You get what you ask for, within the limits of the system: the key `registered` of the configuration (by default
everything down to a run a minute), or an entry of the user for your application in the allow list. Ask for what you
need and no more; every short interval costs battery. The grant tells you the outcome; do not assume, read it:

- `interval-s`: how often you really run. You ask for the longest time you can accept and get the next shorter
  step of the grid (a tick is 60 s by default, the steps are 1, 3, 5 and 15 minutes and multiples of 15), but not
  less than the limits allow. 0 means no regular runs at all.
- `packets`: whether data for you wakes you. If not, you learn of new data in your next run.
- `exact`: whether you may ask for runs at exact times. They keep to the shortest interval you may have (a minute by
  default), over all your registrations: the first one comes exactly, times that follow within the interval come
  together at its end, times further apart are not touched. Two times at the same second come one after the other in
  the same wakeup. At most 64 may be open; ask for the next ones, not for a whole year. An application that needs exact
  times closer together needs `exact` in the allow list.
- `kept`: which connections usually stay up while the phone sleeps. Without Wi-Fi in it, a connection over Wi-Fi
  is gone with the sleep.
- Examples: a messenger that wants a keepalive every 85 s and gets 60 s keeps its connection open and pings in
  every run. If it gets 900 s instead, a connection kept open would only be dropped by the server and wake the
  phone for nothing: it closes the connection before the sleep and fetches in its runs, or relies on `packets`.
- The grant changes (the user edits the list, your runs took too long): follow `grantChanged`.

## Taking too long

- A run has a budget: a few seconds at a tick, more in a large window (`budget-ms`, `budget-large-ms`). Ask for
  more with `extend` when you see that you need it, up to the budget of a large window.
- A run without `done` in its time is cut off: the phone sleeps, you are frozen and go on in your next run. Your
  interval then grows by one step, and shrinks by one step after 15 minutes without another long run. A slow
  network costs you a few minutes, not your place: you never lose the large window, and everything is reset when the
  display comes on.
- So: bound every network operation by the time you have left, and call `done` also when the work failed.

## Frozen while the display is off

- Before the phone sleeps, lull freezes the applications (units of `app.slice` with a desktop entry in the launcher).
  They stay frozen while the phone wakes up briefly with the display off and run again when a display is on. A frozen
  application gets neither CPU time nor timers; data for it waits in the socket.
- An application runs while the display is off only when it is its turn: data that woke the phone for it, its window. A
  registered application is thawed for its `Run`. One that does not register needs an entry in the allow list for
  more than the large window.
- Release a delay inhibitor of logind quickly after `PrepareForSleep(true)`: lull freezes an application only after it
  released it, and the phone sleeps only then.
- Daemons that must react at any time (calls, alarms) run as services without a desktop entry in the launcher; those
  are never frozen.

## Before the phone sleeps

- Listen for `PrepareForSleep(true)` of logind (`org.freedesktop.login1.Manager`). It works with and without lull.
- Close the network connections you do not need while the phone sleeps, so that only traffic that matters can wake
  it. A connection you close yourself is cleaner than one the system breaks: the server learns that you are gone
  and stops sending.
- A connection you keep open in the sleep may run over Wi-Fi that goes away with the sleep (no wake-on-WLAN, or
  the user turned it off for the sleep). Then lull sends you an extra run with reason `network-change` right after
  `PrepareForSleep(true)`, with a short budget (a few seconds) and the connections that are left in `network`
  (usually mobile data). Move the connection there and call `done`; the phone sleeps when all are done. This run
  does not count for your interval.
- For messages that must arrive at once, use [UnifiedPush](https://unifiedpush.org/): one connection of the push
  distributor serves all applications. A connection of your own that the server expects to be pinged every few
  seconds keeps the phone awake.

## In your run

- A run gives you `budgetMs` milliseconds. `network` says which connections are up (1 mobile data, 2 Wi-Fi,
  4 other, 0 none). If you registered as using the network and the connections changed since lull last confirmed
  that the internet is reachable, the run comes only after a new confirmation (`networkChecked`); if that does not
  happen within the wait (1 s at a tick, longer in a large window), it comes with `network` 0. While the
  connections stay the same there is no check, so test your own connection as described below.
- Runs come on the same grid while the display is on (`awake`), so you need no timers of your own for periodic
  work.
- In wakeups that leave the display off, Wi-Fi that was disconnected for the sleep stays off; you get mobile data.
- Assume that any connection you kept may have been broken while the phone slept (address change, NAT timeout, server
  restart). Test it with a short timeout, about 2 s; if it does not answer, connect again.
- With `network` 0, do not try to connect; do only what works offline.
- Call `done` as soon as you are finished, also when your work failed. The phone goes back to sleep when all
  applications of the window are done; every second you keep it awake costs battery.

## Data that wakes the phone

Incoming data on a connection kept open in the sleep (Wi-Fi with wake-on-WLAN, mobile data) wakes the phone outside
of any window, and the display stays off.

- With the system part of lull (`lull-system`), lull knows which socket received the data. If your application
  registered with the option `packets` and got it (`packets` in the grant), it is thawed and gets a run with
  reason `packet`: read the data, handle it, call `done`. lull knows the application, not which of its registrations
  the data is for: with several, each that asked for `packets` gets a run, and the phone stays awake until all are
  done. An application that has `packets` in the allow list but did not register for them is thawed as well; lull
  keeps the phone awake until it looks done: it read the data, uses no CPU for a moment (1.5 s by default) and holds
  no sleep inhibitor; at most 20 s by default. If your application may not, it stays frozen and the phone sleeps
  again at once; you read the data in your next run or when the display is on.
- Read the data right away. If handling it takes longer, take a suspend inhibition while you work: logind
  `Inhibit("sleep", <name>, <why>, "block")` and close the returned file descriptor when done, or
  `Inhibit(<name>, <why>)` of `org.freedesktop.PowerManagement.Inhibit` (object `/org/freedesktop/PowerManagement/Inhibit`)
  and `UnInhibit(cookie)`. A `delay` or `block-weak` inhibitor does not keep the phone awake. The phone sleeps as soon
  as the last inhibition is released.
- Without the system part the power manager decides: PowerDevil lets the phone sleep again 5 s after a wakeup by the
  network alone, unless the user touches it or a suspend inhibition is held; wakeups by the RTC and by the modem keep
  the longer time (30 s). Take the inhibition within those 5 s.
- The same holds for work you start on every resume (for example a fetch after `PrepareForSleep(false)`): prefer a
  lull window for periodic work. A frozen application sees `PrepareForSleep(false)` only when it is thawed.
- Show the user what matters with a notification; turning the display on is up to the user or to a call. Play a
  notification sound through the sound server; whether a playing stream keeps the phone awake is up to the system
  (a service that holds a sleep inhibitor while playback runs).

## Interval

- Ask for the longest time between two runs that you can accept, not the shortest you would like; what you get is
  in the grant (above).
- Change it with `setOptions` when your needs change (for example a longer interval while nothing is pending).
- Testing: `lullctl run <application id>` sends you a run at once, `lullctl grants` shows what every registration
  asked for and got, its last run in time and its overruns.
