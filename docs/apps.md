# Guide for applications

How an application behaves so that the phone can sleep and the application still gets its work done. The interface
itself is described in the [README](../README.md#interface) and in
[io.github.masterxq.Lull1.xml](../data/io.github.masterxq.Lull1.xml).

## lull is optional

- Check whether `io.github.masterxq.Lull1` exists on the session bus. If it does, register; while the phone sleeps,
  that is the only way to get CPU time.
- Keep a wake-up concept of your own for systems without lull, but never use it when lull is there: wake-ups that
  lull does not know about are not aligned with the others and break the idea of one wake-up for all. An application
  on the allow list with an interval gets windows also without registering: it is thawed, and the phone stays awake
  until it is done as for data (above); its own scheduled wakeups then come after lull's windows and do not fire as
  long as it plans them from its last run.
- Do not schedule wake-ups yourself (for example through the power manager) while registered.

## Frozen while the display is off

- Before the phone sleeps, lull freezes the applications (units of `app.slice` with a desktop entry in the launcher).
  They stay frozen while the phone wakes up briefly with the display off and run again when a display is on. A frozen
  application gets neither CPU time nor timers; data for it waits in the socket.
- An application runs while the display is off only when the allow list of the user names it, and then only when it
  is its turn: data that woke the phone for it, its window. A registered application is thawed for its `Run`.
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
  the user turned it off for the sleep). Then lull sends you an extra `Run` right after `PrepareForSleep(true)`,
  with a short budget (a few seconds) and the connections that are left in `network` (usually mobile data). Move the
  connection there and call `Done`; the phone sleeps when all are done. This run does not count for your interval.
- For messages that must arrive at once, use [UnifiedPush](https://unifiedpush.org/): one connection of the push
  distributor serves all applications. A connection of your own that the server expects to be pinged every few
  seconds keeps the phone awake.

## In your window

- `Run(window, budget, network)` gives you `budget` milliseconds. `network` says which connections are up (1 mobile
  data, 2 Wi-Fi, 4 other, 0 none). If you registered as needing the network, `Run` comes only after NetworkManager
  confirmed that the internet is reachable; if that does not happen within a few seconds, `Run` comes with
  `network` 0.
- In wakeups that leave the display off, Wi-Fi that was disconnected for the sleep stays off; you get mobile data.
- Assume that any connection you kept may have been broken while the phone slept (address change, NAT timeout, server
  restart). Test it with a short timeout, about 2 s; if it does not answer, connect again.
- With `network` 0, do not try to connect; do only what works offline.
- Call `Done(window)` as soon as you are finished, also when your work failed. The phone goes back to sleep when all
  applications of the window are done; every second you keep it awake costs battery.

## Data that wakes the phone

Incoming data on a connection kept open in the sleep (Wi-Fi with wake-on-WLAN, mobile data) wakes the phone outside
of any window, and the display stays off.

- With the system part of lull (`lull-system`), lull knows which socket received the data. If your application is
  allowed, lull thaws it and keeps the phone awake until you are done: you read the data, use no CPU for a moment
  (1.5 s by default) and hold no sleep inhibitor; at most 20 s by default. If your application is not allowed, it stays
  frozen and the phone sleeps again at once; you read the data when the display is on.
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

- Register with the longest gap between two runs that you can tolerate, not the shortest you would like. lull runs
  you at most that long after your last run and never more often than its minimum period.
- Change it with `SetInterval` when your needs change (for example a longer interval while nothing is pending).
