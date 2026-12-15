#!/usr/bin/env python3
"""pi-keyboard host agent — headless bt auto-pair + usbip-virt attach.

The zero advertises as the feeding aggregator's name while a bt link
toward this pc is armed (discoverable + pairable, agent auto-accepts),
then dials our mac every few seconds like a real keyboard. This agent
covers the host side with zero interaction:

  - NoInputNoOutput agent on org.bluez: confirmations and service
    authorizations are automatic only for the currently solicited Zero/Pico;
    unsolicited devices are rejected
  - polls the zero's /api/graph: a bt link "connecting"/"active" for
    our pc_id means the zero wants us — bounded discovery, then
    Pair + Trusted automatically (trusted is what lets the second hid
    channel in without a prompt). covers both transports: "bt-zero"
    advertises the aggregator name, "bt-pico" the same with a -pico
    suffix (its own bdaddr, different OUI)
  - keeps the local adapter powered (survives reboots, no AutoEnable)
  - a usbip-virt link "connecting"/"active" for our pc_id means the
    zero exports a virtual device for us: usbip attach --tcp-port
    <usbip_port> -d <link target>, auto-accepted. unwired/deselected
    link -> detach. needs root (vhci_hcd) — the service is a system
    unit.

conf: /etc/pi-keyboard-agent.conf (root) or
~/.config/pi-keyboard-companion.conf — wg_zero_ip=, api_host=, tls_ca=,
pass=, pc_id=, usbip_port= (default 3250). pc_id must match the zero's model.
"""
import json
import os
import re
import shutil
import socket
import ssl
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
BLE_ALLOWED_NAMES = set()


class Agent(dbus.service.Object):
    """NoInputNoOutput for the currently selected Zero/Pico only."""

    def __init__(self, bus, path):
        super().__init__(bus, path)
        self.bus = bus

    def allowed(self, device):
        try:
            props = dbus.Interface(self.bus.get_object("org.bluez", device),
                                   "org.freedesktop.DBus.Properties").GetAll(
                                       "org.bluez.Device1")
            return str(props.get("Name", props.get("Alias", ""))) in BLE_ALLOWED_NAMES
        except dbus.DBusException:
            return False

    @staticmethod
    def reject():
        raise dbus.exceptions.DBusException("org.bluez.Error.Rejected",
                                            "pi-keyboard device not selected")

    @dbus.service.method("org.bluez.Agent1", in_signature="o", out_signature="s")
    def RequestPinCode(self, device):
        if not self.allowed(device): self.reject()
        return "0000"

    @dbus.service.method("org.bluez.Agent1", in_signature="o", out_signature="u")
    def RequestPasskey(self, device):
        if not self.allowed(device): self.reject()
        return dbus.UInt32(0)

    @dbus.service.method("org.bluez.Agent1", in_signature="os", out_signature="")
    def DisplayPinCode(self, device, pincode):
        pass

    @dbus.service.method("org.bluez.Agent1", in_signature="ouq", out_signature="")
    def DisplayPasskey(self, device, passkey, entered):
        pass

    @dbus.service.method("org.bluez.Agent1", in_signature="ou", out_signature="")
    def RequestConfirmation(self, device, passkey):
        if not self.allowed(device): self.reject()

    @dbus.service.method("org.bluez.Agent1", in_signature="o", out_signature="")
    def RequestAuthorization(self, device):
        if not self.allowed(device): self.reject()

    @dbus.service.method("org.bluez.Agent1", in_signature="os", out_signature="")
    def AuthorizeService(self, device, uuid):
        if not self.allowed(device): self.reject()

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


def secure_endpoint(cfg):
    """The agent never falls back to the LAN API address.

    api_host is normally the Zero's WireGuard address.  A CA file is
    mandatory: accepting an unknown local certificate would defeat TLS.
    """
    host = cfg.get("api_host") or cfg.get("wg_zero_ip")
    ca = cfg.get("tls_ca", "/etc/pi-keyboard/ca.crt")
    if not host or not os.path.isfile(ca):
        return None
    return host, ca


def graph(cfg):
    endpoint = secure_endpoint(cfg)
    token = cfg.get("pass", "")
    if not endpoint:
        return None
    host, ca = endpoint
    port = cfg.get("https_port", "8443")
    req = urllib.request.Request(
        f"https://{host}:{port}/api/graph",
        headers={"Authorization": f"Bearer {token}"})
    try:
        ctx = ssl.create_default_context(cafile=ca)
        return json.loads(urllib.request.urlopen(req, timeout=3, context=ctx).read())
    except Exception:
        return None


def bt_wanted(g, cfg):
    """solicited bt links for our pc → {advertised name: transport}.
    None = graph unreachable (keep current state), {} = nothing wanted."""
    pc = cfg.get("pc_id")
    if g is None or not pc:
        return None
    names = {a["id"]: a.get("name", "") for a in g.get("aggregators", [])}
    for k in ("fns", "functions", "devices"):
        for a in g.get(k, []):
            names.setdefault(a["id"], a.get("name", ""))
    out = {}
    for l in g.get("links", []):
        tr, status = l.get("transport"), l.get("status")
        if l.get("pc") != pc or status not in ("connecting", "active"):
            continue
        base = names.get(l.get("src"), "")
        if tr == "bt-zero" and base:
            out[base] = tr
        elif tr == "bt-pico" and base:
            out[base + "-pico"] = tr
    return out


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
        self.strikes = {}              # path -> ticks paired but not working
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
        wanted = bt_wanted(g, conf())
        global BLE_ALLOWED_NAMES
        if wanted is None:
            BLE_ALLOWED_NAMES = set()
            return True                    # graph down — keep state
        BLE_ALLOWED_NAMES = set(wanted)
        missing = False
        for name in wanted:
            dev = self.find(name)
            if not dev:
                missing = True
                self.start_discovery(name)
                continue
            path, props = dev
            if not props.get("Paired"):
                print(f"pk-agent: pairing {path} ({name})", flush=True)
                try:
                    dbus.Interface(self.bus.get_object("org.bluez", path),
                                   "org.bluez.Device1").Pair()
                    print(f"pk-agent: paired {path}", flush=True)
                except dbus.DBusException as e:
                    # stale host-side key vs a reborn device — forget and
                    # let the next tick rediscover + pair cleanly
                    print(f"pk-agent: pair failed ({e}) — forgetting", flush=True)
                    try:
                        dbus.Interface(self.adap, "org.bluez.Adapter1") \
                            .RemoveDevice(dbus.ObjectPath(path))
                    except dbus.DBusException:
                        pass
                    missing = True
                continue
            if not props.get("Trusted"):
                self.props(path).Set("org.bluez.Device1", "Trusted",
                                     dbus.Boolean(True))
                print(f"pk-agent: trusted {path}", flush=True)
            if props.get("Connected") and props.get("ServicesResolved"):
                self.strikes.pop(path, None)
                continue
            # solicited but never streaming: a reborn device (pico
            # reboot drops its ram bonds) wedges as a connect/encrypt/
            # disconnect flap the host bond alone cannot heal. forget it
            # after a few strikes so the next tick re-pairs cleanly —
            # the pico's pair window stays open while solicited.
            self.strikes[path] = self.strikes.get(path, 0) + 1
            if self.strikes[path] >= 8:
                print(f"pk-agent: {name} paired but never resolves "
                      f"({self.strikes[path]} ticks) — forgetting",
                      flush=True)
                try:
                    dbus.Interface(self.adap, "org.bluez.Adapter1") \
                        .RemoveDevice(dbus.ObjectPath(path))
                except dbus.DBusException:
                    pass
                self.strikes.pop(path, None)
                missing = True
                continue
            if not props.get("Connected"):
                # the devices dial us, but a host-side connect nudge
                # heals links stuck after a device/power bounce
                try:
                    dbus.Interface(self.bus.get_object("org.bluez", path),
                                   "org.bluez.Device1").Connect()
                except dbus.DBusException:
                    pass
        if not missing:
            self.stop_discovery()
        return True

    def find(self, name):
        om = dbus.Interface(self.bluez, "org.freedesktop.DBus.ObjectManager")
        # the oui shortcut only applies to the zero's own radio — the
        # pico advertises on its own bdaddr (different oui), matched
        # purely by name
        oui_ok = not name.endswith("-pico")
        for path, ifaces in om.GetManagedObjects().items():
            props = ifaces.get("org.bluez.Device1")
            if not props or "/hci0/" not in str(path):
                continue
            if (props.get("Name") == name or props.get("Alias") == name
                    or (oui_ok and str(props.get("Address", ""))
                        .startswith(RPI_OUI))):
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
        # USB/IP is deliberately pinned to the overlay.  A missing tunnel
        # means no attach, never a transparent fallback to cfg['host'].
        host = cfg.get("wg_zero_ip", "")
        if not host or not wg_healthy():
            return True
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


def wg_healthy():
    try:
        out = subprocess.run(["wg", "show", "pk0", "latest-handshakes"],
                             capture_output=True, text=True, timeout=3).stdout.split()
        return bool(out and any(int(v) > 0 for v in out[1::2]))
    except (OSError, subprocess.SubprocessError, ValueError):
        return False


def caps_report(cfg, ux):
    """PKCAP1|<pc_id>|<secret>|<fields> on udp/7214 — the daemon never
    probes pcs itself; the agent reports what it actually sees:
    usbip installed / vhci_hcd loaded / an attach held."""
    host, pcid = cfg.get("wg_zero_ip"), cfg.get("pc_id")
    secret = cfg.get("secret", "")
    if not host or not pcid or not wg_healthy():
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
    fields = f"agent=pk;wg=1,1,1;usbipv={i},{c},{a};usbipr={i},{c},{a}"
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
