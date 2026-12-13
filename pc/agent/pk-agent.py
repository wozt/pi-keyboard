#!/usr/bin/env python3
"""pi-keyboard bluetooth agent — headless auto-pair for linux hosts.

The zero advertises as the feeding aggregator's name while a bt link
toward this pc is armed (discoverable + pairable, agent auto-accepts),
then dials our mac every few seconds like a real keyboard. This agent
covers the host side with zero interaction:

  - NoInputNoOutput agent on org.bluez: ssp confirmations and service
    authorizations are auto-accepted in both directions
  - polls the zero's /api/graph: a bt link "connecting"/"active" for
    our pc_id means the zero wants us — bounded discovery, then
    Pair + Trusted automatically (trusted is what lets the second hid
    channel in without a prompt)
  - keeps the local adapter powered (survives reboots, no AutoEnable)

conf: ~/.config/pi-keyboard-companion.conf — same file as the gtk
companion (host=, pass=, pc_id=). pc_id must match the zero's model.
"""
import json
import os
import urllib.request

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

AGENT_PATH = "/org/pikeyboard/agent"
CONF = ("/etc/pi-keyboard-agent.conf" if os.geteuid() == 0
        else os.path.expanduser("~/.config/pi-keyboard-companion.conf"))
ADAPTER = "/org/bluez/hci0"
POLL_MS = 4000
RPI_OUI = "B8:27:EB"


class Agent(dbus.service.Object):
    """NoInputNoOutput: everything is accepted without user input."""

    @dbus.service.method("org.bluez.Agent1", in_signature="o", out_signature="s")
    def RequestPinCode(self, device):
        return "0000"

    @dbus.service.method("org.bluez.Agent1", in_signature="o", out_signature="u")
    def RequestPasskey(self, device):
        return dbus.UInt32(0)

    @dbus.service.method("org.bluez.Agent1", in_signature="os", out_signature="")
    def DisplayPinCode(self, device, pincode):
        pass

    @dbus.service.method("org.bluez.Agent1", in_signature="ouq", out_signature="")
    def DisplayPasskey(self, device, passkey, entered):
        pass

    @dbus.service.method("org.bluez.Agent1", in_signature="ou", out_signature="")
    def RequestConfirmation(self, device, passkey):
        pass

    @dbus.service.method("org.bluez.Agent1", in_signature="o", out_signature="")
    def RequestAuthorization(self, device):
        pass

    @dbus.service.method("org.bluez.Agent1", in_signature="os", out_signature="")
    def AuthorizeService(self, device, uuid):
        pass

    @dbus.service.method("org.bluez.Agent1", in_signature="", out_signature="")
    def Release(self):
        pass

    @dbus.service.method("org.bluez.Agent1", in_signature="", out_signature="")
    def Cancel(self):
        pass


def conf():
    out = {}
    try:
        for line in open(CONF):
            k, _, v = line.strip().partition("=")
            out[k] = v
    except OSError:
        pass
    return out


def wanted(cfg):
    """solicited bt link for our pc? returns the advertised agg name."""
    host, pc, token = cfg.get("host"), cfg.get("pc_id"), cfg.get("pass", "")
    if not host or not pc:
        return None
    req = urllib.request.Request(
        f"http://{host}:8080/api/graph",
        headers={"Authorization": f"Bearer {token}"})
    try:
        g = json.loads(urllib.request.urlopen(req, timeout=3).read())
    except Exception:
        return None
    names = {a["id"]: a.get("name", "") for a in g.get("aggregators", [])}
    for l in g.get("links", []):
        if (l.get("transport") == "bt-zero" and l.get("pc") == pc
                and l.get("status") in ("connecting", "active")):
            return names.get(l.get("src"), "")
    return None


class Bt:
    def __init__(self, bus):
        self.bus = bus
        self.bluez = bus.get_object("org.bluez", "/")
        self.adap = bus.get_object("org.bluez", ADAPTER)
        self.discovering = False
        self.props = lambda path: dbus.Interface(
            bus.get_object("org.bluez", path), "org.freedesktop.DBus.Properties")

    def adapter_set(self, prop, val):
        try:
            self.props(ADAPTER).Set("org.bluez.Adapter1", prop, dbus.Boolean(val))
        except dbus.DBusException:
            pass

    def tick(self):
        # the adapter stays powered unconditionally — a solicited
        # zero's outbound dial must find it listening at all times
        self.adapter_set("Powered", True)
        name = wanted(conf())
        if name is None:
            self.stop_discovery()
            return True
        dev = self.find(name)
        if dev:
            path, props = dev
            if not props.get("Paired"):
                print(f"pk-agent: pairing {path} ({name})", flush=True)
                try:
                    dbus.Interface(self.bus.get_object("org.bluez", path),
                                   "org.bluez.Device1").Pair()
                    print(f"pk-agent: paired {path}", flush=True)
                except dbus.DBusException as e:
                    # stale host-side key vs a reborn zero — forget and
                    # let the next tick rediscover + pair cleanly
                    print(f"pk-agent: pair failed ({e}) — forgetting", flush=True)
                    try:
                        dbus.Interface(self.adap, "org.bluez.Adapter1") \
                            .RemoveDevice(dbus.ObjectPath(path))
                    except dbus.DBusException:
                        pass
            elif not props.get("Trusted"):
                self.props(path).Set("org.bluez.Device1", "Trusted",
                                     dbus.Boolean(True))
                print(f"pk-agent: trusted {path}", flush=True)
            self.stop_discovery()
        else:
            self.start_discovery(name)
        return True

    def find(self, name):
        om = dbus.Interface(self.bluez, "org.freedesktop.DBus.ObjectManager")
        for path, ifaces in om.GetManagedObjects().items():
            props = ifaces.get("org.bluez.Device1")
            if not props or "/hci0/" not in str(path):
                continue
            if (props.get("Name") == name or props.get("Alias") == name
                    or str(props.get("Address", "")).startswith(RPI_OUI)):
                return str(path), props
        return None

    def start_discovery(self, name):
        if self.discovering:
            return
        try:
            dbus.Interface(self.adap, "org.bluez.Adapter1").StartDiscovery()
            self.discovering = True
            print(f"pk-agent: discovery on ({name})", flush=True)
        except dbus.DBusException:
            pass

    def stop_discovery(self):
        if not self.discovering:
            return
        try:
            dbus.Interface(self.adap, "org.bluez.Adapter1").StopDiscovery()
        except dbus.DBusException:
            pass
        self.discovering = False


def main():
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    bus = dbus.SystemBus()
    Agent(bus, AGENT_PATH)
    mgr = dbus.Interface(bus.get_object("org.bluez", "/org/bluez"),
                         "org.bluez.AgentManager1")
    mgr.RegisterAgent(AGENT_PATH, "NoInputNoOutput")
    mgr.RequestDefaultAgent(AGENT_PATH)
    bt = Bt(bus)
    GLib.timeout_add(POLL_MS, bt.tick)
    bt.tick()
    print("pk-agent: in service", flush=True)
    GLib.MainLoop().run()


if __name__ == "__main__":
    main()
