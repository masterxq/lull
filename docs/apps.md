# Guide for applications

How an application behaves so that the phone can sleep and the application still gets its work done. The interface
itself is described in the [README](../README.md#interface) and in
[io.github.masterxq.Lull1.xml](../data/io.github.masterxq.Lull1.xml).

## lull is optional

- Check whether `io.github.masterxq.Lull1` exists on the session bus. If it does, register; while the phone sleeps,
  that is the only way to get CPU time.
- Keep a wake-up concept of your own for systems without lull, but never use it when lull is there: wake-ups that
  lull does not know about are not aligned with the others and break the idea of one wake-up for all.
- Do not schedule wake-ups yourself (for example through the power manager) while registered.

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

## Interval

- Register with the longest gap between two runs that you can tolerate, not the shortest you would like. lull runs
  you at most that long after your last run and never more often than its minimum period.
- Change it with `SetInterval` when your needs change (for example a longer interval while nothing is pending).
