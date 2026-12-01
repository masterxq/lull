#!/usr/bin/env python3
# PC test only: minimal logind and NetworkManager on a private system bus (DBUS_SYSTEM_BUS_ADDRESS), plus the
# kernel side of rfkill and the display below LULL_TEST_ROOT (see src/wifi.cpp).
#
# logind: Inhibit (reports when the inhibitor is released), InhibitDelayMaxUSec, PrepareForSleep.
# NetworkManager: one Wi-Fi device wlan0 and one mobile connection, Connectivity, CheckConnectivity, Device
# StateChanged, PropertiesChanged. Before a sleep it takes Wi-Fi down unless $ROOT/wowlan/wlan0 says "on"; after
# the resume it reconnects Wi-Fi unless the radio is blocked; a blocked radio takes Wi-Fi down at once.
#
# Control (interface io.github.masterxq.LullTest on /org/freedesktop/login1):
#   Sleep(b)            emit PrepareForSleep
#   Set(s key, s value) check = full|limited|deny|none (answer of CheckConnectivity), check-ms = delay of the
#                       answer, connectivity = value of the property (emits PropertiesChanged), wifi = up|down
import os, sys, time
import dbus, dbus.service
from dbus.mainloop.glib import DBusGMainLoop
from gi.repository import GLib

ROOT = os.environ["LULL_TEST_ROOT"]

def log(text):
    print(text, flush=True)

def read(path, default=""):
    try:
        with open(os.path.join(ROOT, path)) as f:
            return f.read().strip()
    except OSError:
        return default

def write(path, value):
    with open(os.path.join(ROOT, path), "w") as f:
        f.write(value + "\n")

PROPS = "org.freedesktop.DBus.Properties"
NM = "org.freedesktop.NetworkManager"
AC = "org.freedesktop.NetworkManager.Connection.Active"
DEV = "org.freedesktop.NetworkManager.Device"
NMP = "/org/freedesktop/NetworkManager"
WIFI_AC = NMP + "/ActiveConnection/1"
GSM_AC = NMP + "/ActiveConnection/2"
WIFI_DEV = NMP + "/Devices/1"


class PropObject(dbus.service.Object):
    def __init__(self, bus, path, props):
        super().__init__(bus, path)
        self.props = props  # interface -> {name: value}

    @dbus.service.method(PROPS, in_signature="ss", out_signature="v")
    def Get(self, interface, name):
        return self.props[interface][name]

    @dbus.service.method(PROPS, in_signature="s", out_signature="a{sv}")
    def GetAll(self, interface):
        return self.props.get(interface, {})

    @dbus.service.signal(PROPS, signature="sa{sv}as")
    def PropertiesChanged(self, interface, changed, invalidated):
        pass

    def set(self, interface, name, value):
        self.props[interface][name] = value
        self.PropertiesChanged(interface, {name: value}, [])


class Device(PropObject):
    def __init__(self, bus):
        super().__init__(bus, WIFI_DEV, {DEV: {"Interface": "wlan0", "State": dbus.UInt32(100)}})

    @dbus.service.signal(DEV, signature="uuu")
    def StateChanged(self, new, old, reason):
        pass

    def state(self, new):
        old = self.props[DEV]["State"]
        self.props[DEV]["State"] = dbus.UInt32(new)
        self.StateChanged(dbus.UInt32(new), old, dbus.UInt32(0))


class NetworkManager(PropObject):
    def __init__(self, bus):
        super().__init__(bus, NMP, {NM: {
            "Connectivity": dbus.UInt32(4),
            "State": dbus.UInt32(70),
            "ActiveConnections": dbus.Array([dbus.ObjectPath(WIFI_AC), dbus.ObjectPath(GSM_AC)], signature="o"),
        }})
        self.bus = bus
        self.check, self.check_ms = "full", 200
        self.wifi_ac = PropObject(bus, WIFI_AC, {AC: {"State": dbus.UInt32(2), "Type": "802-11-wireless",
                                                     "Devices": dbus.Array([dbus.ObjectPath(WIFI_DEV)], signature="o")}})
        self.gsm_ac = PropObject(bus, GSM_AC, {AC: {"State": dbus.UInt32(2), "Type": "gsm",
                                                   "Devices": dbus.Array([], signature="o")}})
        self.device = Device(bus)
        self.wifi_up = True
        self.sleeping = False

    @dbus.service.method(NM, out_signature="u", async_callbacks=("ok", "err"))
    def CheckConnectivity(self, ok, err):
        log(f"CheckConnectivity ({self.check}, {self.check_ms} ms)")
        if self.check == "deny":
            err(dbus.exceptions.DBusException("Not authorized to recheck connectivity",
                                              name="org.freedesktop.NetworkManager.PermissionDenied"))
            return
        def answer():
            if self.check == "full":
                self.connectivity(4)
            elif self.check == "limited":
                self.connectivity(3)
            if self.check != "none":
                ok(self.props[NM]["Connectivity"])
            return False
        GLib.timeout_add(self.check_ms, answer)

    def connectivity(self, value):
        if self.props[NM]["Connectivity"] != value:
            self.set(NM, "Connectivity", dbus.UInt32(value))

    def wifi(self, up):
        if up == self.wifi_up:
            return
        self.wifi_up = up
        if up:
            self.device.state(100)
            self.set(NM, "ActiveConnections", dbus.Array([dbus.ObjectPath(WIFI_AC), dbus.ObjectPath(GSM_AC)], signature="o"))
            log("wlan0 connected")
        else:
            self.device.state(110)
            self.device.state(30)
            self.set(NM, "ActiveConnections", dbus.Array([dbus.ObjectPath(GSM_AC)], signature="o"))
            log("wlan0 disconnected")

    def prepare(self, sleeping):
        self.sleeping = sleeping
        if sleeping and read("wowlan/wlan0") != "on":
            # NetworkManager takes Wi-Fi down before lulld can ask for its state
            self.wifi(False)
        if not sleeping and not self.wifi_up:
            GLib.timeout_add(1000, self.reconnect)

    def reconnect(self):
        if read("sys/class/rfkill/rfkill0/soft") == "1":
            log("wlan0 radio blocked, no reconnect")
        elif not self.sleeping:
            self.wifi(True)
        return False


class Logind(dbus.service.Object):
    def __init__(self, bus, nm):
        super().__init__(bus, "/org/freedesktop/login1")
        self.nm = nm
        self.prepared = None

    @dbus.service.method("org.freedesktop.login1.Manager", in_signature="ssss", out_signature="h")
    def Inhibit(self, what, who, why, mode):
        r, w = os.pipe()
        def released(fd, cond):
            since = f" {1000 * (time.monotonic() - self.prepared):.0f} ms after PrepareForSleep" if self.prepared else ""
            log(f"inhibitor {who} released{since}")
            os.close(fd)
            return False
        GLib.io_add_watch(r, GLib.IO_HUP | GLib.IO_IN, released)
        log(f"inhibitor {what}/{mode} by {who}")
        fd = dbus.types.UnixFd(w)
        os.close(w)
        return fd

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
        self.prepared = time.monotonic() if sleeping else None
        self.PrepareForSleep(sleeping)
        self.nm.prepare(bool(sleeping))

    @dbus.service.method("io.github.masterxq.LullTest", in_signature="ss")
    def Set(self, key, value):
        log(f"set {key}={value}")
        if key == "check":
            self.nm.check = value
        elif key == "check-ms":
            self.nm.check_ms = int(value)
        elif key == "connectivity":
            self.nm.connectivity(int(value))
        elif key == "wifi":
            self.nm.wifi(value == "up")


class Rfkill:
    # applies the events lulld writes to $ROOT/dev/rfkill (struct rfkill_event: idx u32, type, op, soft, hard)
    def __init__(self, nm):
        self.nm, self.offset = nm, os.path.getsize(os.path.join(ROOT, "dev/rfkill"))
        GLib.timeout_add(20, self.poll)

    def poll(self):
        with open(os.path.join(ROOT, "dev/rfkill"), "rb") as f:
            f.seek(self.offset)
            data = f.read()
        while len(data) >= 8:
            event, data = data[:8], data[8:]
            self.offset += 8
            idx, op, soft = int.from_bytes(event[:4], "little"), event[5], event[6]
            log(f"rfkill {idx} op {op} soft {soft}")
            write("sys/class/rfkill/rfkill0/soft", str(soft))
            if soft:
                self.nm.wifi(False)
            elif not self.nm.sleeping:
                GLib.timeout_add(500, self.nm.reconnect)
        return True


DBusGMainLoop(set_as_default=True)
bus = dbus.SystemBus()
# FAKE_NO_NM=1: without NetworkManager on the bus
names = [dbus.service.BusName(n, bus) for n in ("org.freedesktop.login1",) + (() if os.environ.get("FAKE_NO_NM") else (NM,))]
nm = NetworkManager(bus)
logind = Logind(bus, nm)
rfkill = Rfkill(nm)
log("ready")
GLib.MainLoop().run()
