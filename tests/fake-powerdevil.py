#!/usr/bin/env python3
# PC test only: minimal org.kde.Solid.PowerManagement with scheduleWakeup/clearWakeup/wakeupHandled; a wakeup
# calls org.kde.PowerManagement.wakeupCallback at its time (no suspend). The wake state follows PrepareForSleep of
# logind on the system bus (Suspending, then Dark) and io.github.masterxq.LullTest.Display(b) on the session bus.
import time
import dbus, dbus.service
from dbus.mainloop.glib import DBusGMainLoop
from gi.repository import GLib

PROPS = "org.freedesktop.DBus.Properties"


def log(text):
    print(f"{time.strftime('%H:%M:%S')} {text}", flush=True)


class PD(dbus.service.Object):
    def __init__(self, bus):
        super().__init__(bus, "/org/kde/Solid/PowerManagement")
        self.bus, self.cookie, self.timers = bus, 0, {}
        self.state, self.reason, self.seq = 1, "display-off", 1
        self.types, self.sources, self.names = 0, [], []

    def prepare_for_sleep(self, sleeping):
        if sleeping:
            self.set_state(2, "external")
        else:
            self.set_state(1, "wakeup")

    @dbus.service.method("io.github.masterxq.LullTest", in_signature="b")
    def Display(self, on):
        self.set_state(0 if on else 1, "user" if on else "display-off")

    # org.kde.Solid.PowerManagement.WakeState: 0 Awake, 1 Dark, 2 Suspending
    def wake_props(self):
        return dbus.Dictionary({"State": dbus.UInt32(self.state), "Reason": dbus.String(self.reason),
                                "Sequence": dbus.UInt64(self.seq),
                                "LastWakeup": dbus.Dictionary({"types": dbus.UInt32(self.types),
                                                               "sources": dbus.Array(self.sources, signature="s"),
                                                               "names": dbus.Array(self.names, signature="s"),
                                                               "cookies": dbus.Array([], signature="u")},
                                                              signature="sv")}, signature="sv")

    def set_state(self, state, reason):
        self.state, self.reason, self.seq = state, reason, self.seq + 1
        log(f"pd: state {('Awake', 'Dark', 'Suspending')[state]} ({reason})")
        self.PropertiesChanged("org.kde.Solid.PowerManagement.WakeState", self.wake_props(), dbus.Array([], signature="s"))

    @dbus.service.method(PROPS, in_signature="s", out_signature="a{sv}")
    def GetAll(self, interface):
        if interface != "org.kde.Solid.PowerManagement.WakeState":
            raise dbus.exceptions.DBusException("no such interface")
        return self.wake_props()

    @dbus.service.signal(PROPS, signature="sa{sv}as")
    def PropertiesChanged(self, interface, changed, invalidated):
        pass

    @dbus.service.method("org.kde.Solid.PowerManagement", in_signature="sot", out_signature="u")
    def scheduleWakeup(self, service, path, ts):
        self.cookie += 1
        c = self.cookie
        delay = max(0, int(ts) - time.time())
        print(f"{time.strftime('%H:%M:%S')} pd: schedule {c} in {delay:.1f}s", flush=True)
        def fire():
            print(f"{time.strftime('%H:%M:%S')} pd: fire {c}", flush=True)
            self.timers.pop(c, None)
            self.bus.get_object(service, path).wakeupCallback(dbus.Int32(c), dbus_interface="org.kde.PowerManagement",
                                                              ignore_reply=True)
            return False
        self.timers[c] = GLib.timeout_add(int(delay * 1000), fire)
        return c

    @dbus.service.method("org.kde.Solid.PowerManagement", in_signature="i")
    def clearWakeup(self, c):
        t = self.timers.pop(int(c), None)
        if t: GLib.source_remove(t)
        print(f"{time.strftime('%H:%M:%S')} pd: clear {c} {'ok' if t else 'unknown'}", flush=True)

    @dbus.service.method("org.kde.Solid.PowerManagement")
    def wakeupHandled(self):
        print(f"{time.strftime('%H:%M:%S')} pd: wakeupHandled", flush=True)

DBusGMainLoop(set_as_default=True)
bus = dbus.SessionBus()
name = dbus.service.BusName("org.kde.Solid.PowerManagement", bus)
pd = PD(bus)
dbus.SystemBus().add_signal_receiver(lambda sleeping: pd.prepare_for_sleep(bool(sleeping)), "PrepareForSleep",
                                     "org.freedesktop.login1.Manager", None, "/org/freedesktop/login1")
GLib.MainLoop().run()
