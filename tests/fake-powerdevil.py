#!/usr/bin/env python3
# PC test only: minimal org.kde.Solid.PowerManagement with scheduleWakeup/clearWakeup/wakeupHandled; a wakeup
# calls org.kde.PowerManagement.wakeupCallback at its time (no suspend).
import time
import dbus, dbus.service
from dbus.mainloop.glib import DBusGMainLoop
from gi.repository import GLib

class PD(dbus.service.Object):
    def __init__(self, bus):
        super().__init__(bus, "/org/kde/Solid/PowerManagement")
        self.bus, self.cookie, self.timers = bus, 0, {}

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
GLib.MainLoop().run()
