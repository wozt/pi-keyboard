#!/usr/bin/env python3
"""pi-keyboard host agent — headless bt auto-pair + usbip-virt attach.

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
  - a usbip-virt link "connecting"/"active" for our pc_id means the
    zero exports a virtual device for us: usbip attach --tcp-port
    <usbip_port> -d <link target>, auto-accepted. unwired/deselected
    link -> detach. needs root (vhci_hcd) — the service is a system
    unit.

conf: /etc/pi-keyboard-agent.conf (root) or
~/.config/pi-keyboard-companion.conf — host=, pass=, pc_id=,
usbip_port= (default 3250). pc_id must match the zero's model.
"""
import json
import os
import re
import shutil
import socket
import subprocess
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
USBIP = "/usr/sbin/usbip"
USBIP_DEF_PORT = "3250"
USBIP_DEF_DEV = "usbip-vudc.0"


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


def graph(cfg):
    host, token = cfg.get("host"), cfg.get("pass", "")
    if not host:
        return None
    req = urllib.request.Request(
        f"http://{host}:8080/api/graph",
        headers={"Authorization": f"Bearer {token}"})
    try:
        return json.loads(urllib.request.urlopen(req, timeout=3).read())
    except Exception:
        return None


def bt_wanted(g, cfg):
    """solicited bt link for our pc? returns the advertised agg name."""
    pc = cfg.get("pc_id")
    if g is None or not pc:
        return None
    names = {a["id"]: a.get("name", "") for a in g.get("aggregators", [])}
    for l in g.get("links", []):
        if (l.get("transport") == "bt-zero" and l.get("pc") == pc
                and l.get("status") in ("connecting", "active")):
            return names.get(l.get("src"), "")
    return None


def uv_wanted(g, cfg):
    """usbip exports wanted for our pc: {device: (port, flag)} —
    virt: -d <vudc> on :3250, real: -b <busid> on :3240."""
    pc = cfg.get("pc_id")
    if g is None or not pc:
        return None
    out = {}
    for l in g.get("links", []):
        tr, status = l.get("transport"), l.get("status")
        if l.get("pc") != pc or status not in ("connecting", "active"):
            continue
        t = l.get("target", "")
        if tr == "usbip-virt":
            out[t if t and t != "any" else USBIP_DEF_DEV] = \
                (cfg.get("usbip_port", USBIP_DEF_PORT), "-d")
        elif tr == "usbip-real" and t and t != "any":
            out[t] = (cfg.get("usbip_real_port", "3240"), "-b")
    return out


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

    def tick(self, g):
        # the adapter stays powered unconditionally — a solicited
        # zero's outbound dial must find it listening at all times
        self.adapter_set("Powered", True)
        name = bt_wanted(g, conf())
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


class Uv:
    """usbip-virt client: attach the exported gadget while its link is
    solicited for our pc, detach it otherwise. vhci_hcd must be loaded;
    usbip attach/detach need root (the service unit provides it)."""

    def __init__(self):
        self.attached = set()          # device names we attached
        self.modprobed = False

    def ports(self):
        """vhci port per exported device: {'usbip-vudc.0': '00'}"""
        try:
            out = subprocess.run([USBIP, "port"], capture_output=True,
                                 text=True, timeout=5).stdout
        except Exception:
            return {}
        dev2port, port = {}, None
        for line in out.splitlines():
            m = re.match(r"Port (\d+):", line)
            if m:
                port = m.group(1)
                continue
            m = re.search(r"usbip://[^:]+:\d+/(\S+)", line)
            if m and port is not None:
                dev2port[m.group(1)] = port
        return dev2port

    def tick(self, g):
        if not self.modprobed:
            subprocess.run(["modprobe", "vhci_hcd"],
                           capture_output=True, timeout=5)
            self.modprobed = True
        cfg = conf()
        want = uv_wanted(g, cfg)
        if want is None:               # graph unreadable — keep state
            return True
        host = cfg.get("host", "")
        known = self.ports()
        # the server may drop our attach (unbind, device reset or a
        # hardware mode change): a port that vanished must be
        # re-attached, not trusted from local bookkeeping
        self.attached &= set(known)
        for dev in sorted(set(want) - self.attached):
            if dev in known:           # already attached (not by us)
                self.attached.add(dev)
                continue
            port, flag = want[dev]
            r = subprocess.run(
                [USBIP, "--tcp-port", port, "attach", "-r", host, flag, dev],
                capture_output=True, text=True, timeout=10)
            if r.returncode == 0:
                self.attached.add(dev)
                print(f"pk-agent: usbip attached {dev} (:{port})",
                      flush=True)
            else:
                # vhci may have been lost — retry the load once
                subprocess.run(["modprobe", "vhci_hcd"],
                               capture_output=True, timeout=5)
                print(f"pk-agent: usbip attach {dev} failed "
                      f"({r.stderr.strip()})", flush=True)
        for dev in sorted(self.attached - set(want)):
            p = known.get(dev)
            if p is not None:
                subprocess.run([USBIP, "detach", "-p", p],
                               capture_output=True, timeout=5)
                print(f"pk-agent: usbip detached {dev} (port {p})",
                      flush=True)
            self.attached.discard(dev)
        return True


def caps_report(cfg, ux):
    """PKCAP1|<pc_id>|<secret>|<fields> on udp/7214 — the daemon never
    probes pcs itself; the agent reports what it actually sees:
    usbip installed / vhci_hcd loaded / an attach held."""
    host, pcid = cfg.get("host"), cfg.get("pc_id")
    secret = cfg.get("secret", "")
    if not host or not pcid:
        return
    # systemd's default PATH omits /usr/sbin on Debian, even though usbip
    # is installed there.  Probe the configured absolute path first so the
    # graph does not make the usbip-real endpoint flicker as "not installed".
    i = 1 if os.path.isfile(USBIP) and os.access(USBIP, os.X_OK) else 0
    try:
        c = 1 if "vhci_hcd" in open("/proc/modules").read() else 0
    except OSError:
        c = 0
    a = 1 if ux.attached else 0
    fields = f"agent=pk;usbipv={i},{c},{a};usbipr={i},{c},{a}"
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.sendto(f"PKCAP1|{pcid}|{secret}|{fields}".encode(), (host, 7214))
        s.close()
    except OSError:
        pass


def main():
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    bus = dbus.SystemBus()
    Agent(bus, AGENT_PATH)
    mgr = dbus.Interface(bus.get_object("org.bluez", "/org/bluez"),
                         "org.bluez.AgentManager1")
    mgr.RegisterAgent(AGENT_PATH, "NoInputNoOutput")
    mgr.RequestDefaultAgent(AGENT_PATH)
    bt, ux = Bt(bus), Uv()

    def tick():
        c = conf()
        g = graph(c)
        bt.tick(g)
        ux.tick(g)
        caps_report(c, ux)
        return True

    GLib.timeout_add(POLL_MS, tick)
    tick()
    print("pk-agent: in service", flush=True)
    GLib.MainLoop().run()


if __name__ == "__main__":
    main()
