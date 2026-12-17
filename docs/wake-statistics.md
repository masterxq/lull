# Wake statistics

See at a glance which source and which application woke the phone how often, so that a battery drain in sleep can
be traced to its cause.

![wake statistics](wake-statistics.png)

For every wakeup lulld keeps one record: time, kind, source, application, time awake and what ended it. Three inputs
fill it:

- **Wakeup sources**: which device woke the system, as the power manager reports it with its wake state
  (`LastWakeup` of `org.kde.Solid.PowerManagement.WakeState`: the kinds and the devices of the wakeup sources). A
  source on a network device, or on the parent device of network devices without sources of their own (a Wi-Fi
  chip), is a wakeup by that interface; a timer wakeup is a timer, one that lull itself asked for a window. For a
  window the source says which: `tick`, `large` (the large window) or `exact` (a run at an exact time, with the
  application). Without the wake state lull records no source.
- **Packet ingress**: for a wakeup by the network, the system part (`lull-system`) notes the first packet delivered to
  a socket after the resume with a BPF program at the ingress of the root cgroup (`cgroup_skb/ingress`). The cgroup of
  that socket names the application, since every application runs in its own systemd unit. This works for TCP and UDP
  alike and needs no kernel change. A wakeup by the network without a packet for a socket (a connection that was
  already closed, a broadcast) is recorded as "no packet": a hint that the modem or the Wi-Fi chip should filter it.
- **The end**: window, done, application, service, not allowed, no packet, display on (the user, a call or a
  notification woke the phone fully), power manager (lull did not decide). The meanings are listed with the method
  in [io.github.masterxq.Lull1.xml](../data/io.github.masterxq.Lull1.xml).

The records of two weeks are kept in `$XDG_STATE_HOME/lull/wakes`. `lullctl wakes [hours]` prints a summary and the
list, for example:

    last 24 h: 37 wakeups, awake 61.0 s in total; 12 network (9 org.sigmo.Sigmo, 2 org.kde.kdeconnect, 1 no application), 5 other, 20 window; display on in 5

The source of the drawing is [wake-statistics.html](wake-statistics.html).
