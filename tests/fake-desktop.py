#!/usr/bin/env python3
# PC test only: the services lulld talks to for applications and wakeups, on a private system bus
# (DBUS_SYSTEM_BUS_ADDRESS) and the session bus:
#   system:  logind (Inhibit with pid, ListInhibitors, PrepareForSleep, InhibitDelayMaxUSec), NetworkManager with a
#            mobile connection and full connectivity, lull-system (Watch, Packet)
#   session: systemd user manager (ListUnitsByPatterns, FreezeUnit, ThawUnit), PowerDevil (scheduleWakeup,
#            clearWakeup, wakeupHandled; a wakeup calls back at its time, no suspend)
# Units and the kernel side (wakeup sources, cgroups, /proc) are files below LULL_TEST_ROOT, set up by apps-test.sh.
#
# Control (interface io.github.masterxq.LullTest on /org/freedesktop/login1, system bus):
#   Sleep(b)                      emit PrepareForSleep
#   Hold(s mode, u pid, u ms)     a sleep inhibitor (delay|block) held by pid for ms
#   Packet(s if, s cgroup)        lull-system reports a packet (TCP, local port 5000, remote port 443)
#   OnThaw(s unit, u pid, u ms)   when the unit is thawed, pid takes a block inhibitor for ms
import os, time
import dbus, dbus.service, dbus.lowlevel
from dbus.mainloop.glib import DBusGMainLoop
from gi.repository import GLib

ROOT = os.environ["LULL_TEST_ROOT"]
PROPS = "org.freedesktop.DBus.Properties"
T0 = time.monotonic()


def log(text):
    print(text, flush=True)


class Logind(dbus.service.Object):
    def __init__(self, bus):
        super().__init__(bus, "/org/freedesktop/login1")
        self.inhibitors = {}  # id -> (what, who, why, mode, uid, pid)
        self.next = 0
        self.on_thaw = {}

    def add(self, what, who, why, mode, pid):
        self.next += 1
        self.inhibitors[self.next] = (what, who, why, mode, os.getuid(), pid)
        return self.next

    @dbus.service.method("org.freedesktop.login1.Manager", in_signature="ssss", out_signature="h", sender_keyword="sender")
    def Inhibit(self, what, who, why, mode, sender=None):
        r, w = os.pipe()
        ident = self.add(what, who, why, mode, 1)

        def released(fd, cond):
            log(f"inhibitor {what}/{mode} by {who} released")
            self.inhibitors.pop(ident, None)
            os.close(fd)
            return False
        GLib.io_add_watch(r, GLib.IO_HUP | GLib.IO_IN, released)
        log(f"inhibitor {what}/{mode} by {who}")
        fd = dbus.types.UnixFd(w)
        os.close(w)
        return fd

    @dbus.service.method("org.freedesktop.login1.Manager", out_signature="a(ssssuu)")
    def ListInhibitors(self):
        return dbus.Array([dbus.Struct((a, b, c, d, dbus.UInt32(e), dbus.UInt32(f))) for a, b, c, d, e, f in self.inhibitors.values()],
                          signature="(ssssuu)")

    @dbus.service.method(PROPS, in_signature="ss", out_signature="v")
    def Get(self, interface, name):
        if name == "InhibitDelayMaxUSec":
            return dbus.UInt64(5000000)
        raise dbus.exceptions.DBusException("no such property")

    @dbus.service.signal("org.freedesktop.login1.Manager", signature="b")
    def PrepareForSleep(self, sleeping):
        pass

    @dbus.service.method("io.github.masterxq.LullTest", in_signature="b")
    def Sleep(self, sleeping):
        log(f"PrepareForSleep({bool(sleeping)})")
        self.PrepareForSleep(sleeping)

    def hold(self, mode, pid, ms):
        ident = self.add("sleep", f"pid {pid}", "test", mode, pid)
        log(f"pid {pid} holds a {mode} inhibitor for {ms} ms")

        def drop():
            self.inhibitors.pop(ident, None)
            log(f"pid {pid} released its {mode} inhibitor")
            return False
        GLib.timeout_add(ms, drop)

    @dbus.service.method("io.github.masterxq.LullTest", in_signature="suu")
    def Hold(self, mode, pid, ms):
        self.hold(str(mode), int(pid), int(ms))

    @dbus.service.method("io.github.masterxq.LullTest", in_signature="ss")
    def Packet(self, interface, cgroup):
        lull_system.report(str(interface), str(cgroup))

    @dbus.service.method("io.github.masterxq.LullTest", in_signature="suu")
    def OnThaw(self, unit, pid, ms):
        self.on_thaw[str(unit)] = (int(pid), int(ms))


class NetworkManager(dbus.service.Object):
    def __init__(self, bus):
        super().__init__(bus, "/org/freedesktop/NetworkManager")
        self.ac = ActiveConnection(bus)

    @dbus.service.method(PROPS, in_signature="ss", out_signature="v")
    def Get(self, interface, name):
        return {"Connectivity": dbus.UInt32(4), "State": dbus.UInt32(70),
                "ActiveConnections": dbus.Array([dbus.ObjectPath(self.ac.path)], signature="o")}[name]

    @dbus.service.method("org.freedesktop.NetworkManager", out_signature="u")
    def CheckConnectivity(self):
        return dbus.UInt32(4)


class ActiveConnection(dbus.service.Object):
    path = "/org/freedesktop/NetworkManager/ActiveConnection/1"

    def __init__(self, bus):
        super().__init__(bus, self.path)

    @dbus.service.method(PROPS, in_signature="ss", out_signature="v")
    def Get(self, interface, name):
        return {"State": dbus.UInt32(2), "Type": "gsm", "Devices": dbus.Array([], signature="o")}[name]


class LullSystem(dbus.service.Object):
    def __init__(self, bus):
        super().__init__(bus, "/io/github/masterxq/Lull1/System")
        self.bus = bus
        self.watchers = []

    @dbus.service.method("io.github.masterxq.Lull1.System", sender_keyword="sender")
    def Watch(self, sender=None):
        log(f"lull-system: watcher {sender}")
        self.watchers.append(sender)

    def report(self, interface, cgroup):
        log(f"lull-system: packet on {interface} for {cgroup}")
        for watcher in self.watchers:
            msg = dbus.lowlevel.SignalMessage("/io/github/masterxq/Lull1/System", "io.github.masterxq.Lull1.System", "Packet")
            msg.set_destination(watcher)
            msg.append(interface, cgroup, dbus.UInt32(2), dbus.UInt32(6), dbus.UInt16(5000), dbus.UInt16(443),
                       dbus.UInt64(int(time.monotonic() * 1e6)), signature="ssuuqqt")
            self.bus.send_message(msg)


class Systemd(dbus.service.Object):
    def __init__(self, bus):
        super().__init__(bus, "/org/freedesktop/systemd1")

    def units(self):
        with open(os.path.join(ROOT, "units")) as f:
            return [line.strip() for line in f if line.strip()]

    @dbus.service.method("org.freedesktop.systemd1.Manager", in_signature="asas", out_signature="a(ssssssouso)")
    def ListUnitsByPatterns(self, states, patterns):
        return dbus.Array([dbus.Struct((u, "", "loaded", "active", "running", "", dbus.ObjectPath("/unit"), dbus.UInt32(0), "",
                                        dbus.ObjectPath("/"))) for u in self.units()], signature="(ssssssouso)")

    @dbus.service.method("org.freedesktop.systemd1.Manager", in_signature="s")
    def FreezeUnit(self, unit):
        log(f"systemd: freeze {unit}")

    @dbus.service.method("org.freedesktop.systemd1.Manager", in_signature="s")
    def ThawUnit(self, unit):
        log(f"systemd: thaw {unit}")
        hold = logind.on_thaw.pop(str(unit), None)
        if hold:
            logind.hold("block", *hold)


class PowerDevil(dbus.service.Object):
    def __init__(self, bus):
        super().__init__(bus, "/org/kde/Solid/PowerManagement")
        self.bus, self.cookie, self.timers = bus, 0, {}

    @dbus.service.method("org.kde.Solid.PowerManagement", in_signature="sot", out_signature="u")
    def scheduleWakeup(self, service, path, ts):
        self.cookie += 1
        c = self.cookie
        delay = max(0, int(ts) - time.time())

        def fire():
            log(f"pd: wakeup {c}")
            self.timers.pop(c, None)
            self.bus.get_object(service, path).wakeupCallback(dbus.Int32(c), dbus_interface="org.kde.PowerManagement",
                                                              ignore_reply=True)
            return False
        self.timers[c] = GLib.timeout_add(int(delay * 1000), fire)
        return c

    @dbus.service.method("org.kde.Solid.PowerManagement", in_signature="i")
    def clearWakeup(self, c):
        t = self.timers.pop(int(c), None)
        if t:
            GLib.source_remove(t)

    @dbus.service.method("org.kde.Solid.PowerManagement")
    def wakeupHandled(self):
        log("pd: wakeupHandled")


DBusGMainLoop(set_as_default=True)
system = dbus.SystemBus()
session = dbus.SessionBus()
names = [dbus.service.BusName(n, system) for n in ("org.freedesktop.login1", "org.freedesktop.NetworkManager",
                                                  "io.github.masterxq.Lull1.System")]
names += [dbus.service.BusName(n, session) for n in ("org.freedesktop.systemd1", "org.kde.Solid.PowerManagement")]
logind = Logind(system)
nm = NetworkManager(system)
lull_system = LullSystem(system)
systemd = Systemd(session)
pd = PowerDevil(session)
log("ready")
GLib.MainLoop().run()
