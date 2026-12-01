# Wake statistics (outlook)

Not implemented yet. The goal: see at a glance which source and which app woke the phone how often, so that a
battery drain in sleep can be traced to its cause.

![wake statistics](wake-statistics.png)

For every wake-up lull keeps one record: time, wake type, source, app, time awake, and whether a window ran. Three
inputs fill it:

- **Power manager**: the wake type (timer, network, call, user).
- **Kernel wakeup sources**: which device woke the system (RTC, modem, Wi-Fi, button), from the event counters in
  `/sys/class/wakeup`.
- **Packet ingress**: for a wake-up by the network, a BPF program at the ingress of the root cgroup
  (`cgroup_skb/ingress`) notes the first packet delivered to a socket after the wake-up. The cgroup of that socket
  names the app, since every app runs in its own systemd group. This works for TCP and UDP alike and needs no
  kernel change. A packet that woke the phone but reached no socket (a connection that was already closed) is
  recorded as "network, no app": a hint that the modem or the Wi-Fi chip should filter it. The program needs
  privileges, so it belongs to the system part of lull.

A command line tool reads the statistics over D-Bus, later a page in the settings:

    Today 37 wake-ups: 20 windows · 12 network (9 Messenger, 2 Mail, 1 no app) · 5 user

The source of the drawing is [wake-statistics.html](wake-statistics.html).
