# 0004-F — Hybrid USB/IP on the Zero: study and architecture

**Date**: Dec 13, 2026 — sub-phase 0004-F1 (inventory + feasibility).
**Rule**: the Pico remains a pure wired USB HID bridge; all USB/IP lives on
the Zero 2 W.

---

## 1. Kernel state (measured, not assumed)

Kernel: `6.18.65+rpt-rpi-v8` (Raspberry Pi OS / Debian 13 trixie, aarch64).

| Feature | Config | State on the Zero |
|---|---|---|
| `CONFIG_USBIP_CORE` | `=m` | `usbip-core.ko.xz` present, **loaded** |
| `CONFIG_USBIP_HOST` | `=m` | `usbip-host.ko.xz` present, **loaded** |
| `CONFIG_USBIP_VHCI_HCD` | `=m` | `usbip-vhci-hcd` — PC side only |
| `CONFIG_USBIP_VUDC` | `=m` | `usbip-vudc.ko.xz` present, **loaded** → `usbip-vudc.0` active |
| `CONFIG_USB_LIBCOMPOSITE` | `=m` | loaded → `/sys/kernel/config/usb_gadget/` |
| `CONFIG_USB_F_HID` | `=m` | loaded |
| `CONFIG_USB_CONFIGFS` | `=m` | loaded |
| `CONFIG_USB_GADGETFS` | `=m` | present (not required) |
| `CONFIG_USB_DUMMY_HCD` | **not compiled** | absent — **not required** (VUDC replaces it) |
| `CONFIG_INPUT_UINPUT` | `=m` | loaded (pkrecv/pkbt injection) |
| dwc2 / dwc_otg | `=y` host | the Zero's only USB port acts as host — physical gadget impossible |

**Major conclusion**: no kernel module compilation needed.
The stock rpi kernel provides the full path. Only the userspace
`usbip` package (usbipd + cli, `1:2.0+6.18.65-1+rpt1` in the rpi repos)
is missing.

## 2. Architecture A — real export (usbip-host)

```
physical device ──unbind usbhid──> usbip-host ──> usbipd:3240 ──> network
linux PC: usbip attach -r zero -b 1-1.2  →  vhci_hcd → real local USB device
```

- `usbip bind -b <busid>` detaches the local driver and puts the device
  under `usbip-host`; the remote PC enumerates the **real device**
  (descriptors, interfaces, native reports — vibration, LED… everything
  the PC's Linux drivers handle).
- Mandatory exclusivity: a bound device has no local driver left,
  the daemon must no longer read it. State machine
  `AVAILABLE → PREPARING → EXPORTED → ATTACHED → RELEASING → AVAILABLE`.
- `usbip unbind` restores the local device.
- Attach possible from any Linux PC with `vhci_hcd` + `usbip`.

## 3. Architecture B — virtual export (configfs gadget → VUDC → usbip)

```
evdev events ──> pk daemon ──> /dev/hidgN ──> usb_f_hid gadget
      bound to usbip-vudc.0 ──> usbipd:3240 ──> network
linux PC: usbip attach -r zero -d usbip-vudc.0
      → vhci_hcd → real USB HID device on the PC side
```

**This is real USB/IP**: the PC sees a standard USB device
enumerated by its own kernel — not a proprietary UDP stream or a remote
uinput. The "virtual" part is on the Zero side (configfs + `usb_f_hid`).

F1 prototype run on the Zero (result: success):

```
modprobe usbip-core usbip-host usbip-vudc libcomposite usb_f_hid
# → /sys/class/udc/usbip-vudc.0 + /sys/kernel/config/usb_gadget/
# hid.usb0 gadget (test 6KRO keyboard descriptor) bound to usbip-vudc.0
# → /dev/hidg0 created — the gadget is ready to be exported by usbipd
```

Measured technical points:

- `usbip-vudc` creates one virtual UDC per instance (`usbip-vudc.N`);
  each bound gadget becomes a distinct exportable device —
  this is what enables composite / split / individual modes
  (one gadget per presentation, UDCs created on demand via
  `usbip vudc -c` or module param).
- The gadget does **not** appear in local `/sys/bus/usb/devices`: it
  only exists for export — by design (the remote PC enumerates).
- `/dev/hidgN` is the report channel: write = input report to
  the host, read = output report (keyboard LED, gamepad rumble).
- `report_length` = input report descriptor size;
  several `hid.usbN` functions in one gadget = composite HID
  interfaces (keyboard + mouse + consumer in a single device).

## 4. What each mode enables (ticket section 5)

| Presentation | Implementation |
|---|---|
| A — composite | 1 gadget, 3 `hid.usb0/1/2` functions (NKRO kbd + mouse + consumer) |
| B — split | 2 gadgets on 2 vudc UDCs (kbd[+consumer] / mouse) |
| C — individual | 3 gadgets on 3 vudc UDCs |
| real | `usbip bind` of the whole physical device (composite included — a box's interfaces cannot be split) |

The Pico firmware's HID descriptors (NKRO bitmap, mouse, consumer)
are reusable as-is in `report_desc` — proven maturity.

## 5. Inventory — stable identifiers

Source: `/sys/bus/usb/devices/<bus>-<port>/` — the `busid` (`1-1.2`) is
the stable identifier (topological, survives `eventX` renumbering).
sysfs fields: `idVendor/idProduct/product/manufacturer`,
`bDeviceClass`, `*:1.0` interfaces + `bInterfaceClass`, bound `driver`,
`authorized`, `devnum` (ephemeral — never persisted).

Exclude: `usb1` (dwc_otg root hub), `1-1` (Terminus external hub —
not exportable as real since its children become orphans; listed
"not eligible" with reason), any device without a detachable driver.

Current bench state:

| busid | VID:PID | role | candidate mode |
|---|---|---|---|
| 1-1.1 | 320f:505b | Evision RGB Keyboard (2 HID ifs) | virtual |
| 1-1.2 | 045e:0b12 | Xbox Controller (xpad, if1/2 unbound) | **real** (full native) or virtual |
| 1-1.4 | 046d:c534 | Logitech Nano Receiver (kbd+mouse, 2 ifs) | virtual; real = export of the whole receiver |

## 6. Known limits of standard USB/IP

- **No encryption or authentication**: TCP port 3240 in clear text.
  Per-host restriction required (`usbip` has none natively →
  nftables rule by source IP, or loopback listen + SSH tunnel).
- `usbip attach` on the PC requires root/vhci — GTK companion via
  `pkexec`/limited polkit rule (never an arbitrary shell).
- Latency: TCP + USB schedule → expected > light UDP. Measure in F3.
- Reconnection: lost `ATTACHED` ≠ destroyed device — the vudc gadget
  survives; on the real side, `bind` persists while `usbipd` lives.

## 7. Planned activation sequence (once `usbip` is installed)

```
apt install usbip                       # userspace: usbipd + cli
modprobe usbip-core usbip-host usbip-vudc libcomposite usb_f_hid
# virtual: configfs gadget → UDC usbip-vudc.N → usbipd -D exports automatically
# real   : usbip bind -b 1-1.2 → usbipd -D
# PC     : modprobe vhci-hcd && usbip attach -r <zero> -d <busid|vudc>
```

The daemon will manage configfs + bind via an internal whitelist (never
a shell from the web). Rollback: `usbip unbind` / configfs gadget
removal + `rmmod` — no persistent kernel change.

## 8. F2 validation — end-to-end real export (Dec 13)

Real test run on the Xbox controller (`045e:0b12`, non-critical test
device):

```
zero : apt install usbip && usbipd -D
zero : usbip bind -b 1-1.2          # xpad released, usbip-host claims
pc   : usbip attach -r <zero> -b 1-1.2
```

Measured result on the PC: `Bus 007 Dev 013: ID 045e:0b12`, native
**xpad driver**, `js1` + `event258`, `Phys=usb-vhci_hcd.0-1` — real
USB device with all original interfaces.

Reverse cycle: `usbip detach -p 00` + `usbip unbind -b 1-1.2` →
reset → xpad reclaims → local device restored. **Native rollback.**

**Identified trap — post-bind window**: after `usbip bind`,
usbip-host performs a reset ~1.3 s later; with no attach holding
the device, re-enumeration falls back to local drivers.
Consequences for the state machine:
- `bind` and the attach invitation must be coordinated — the
  `EXPORTED` state without a fast `ATTACHED` implicitly falls back
  to local (safe behavior: never an orphaned exported device).
- The daemon will have to watch `driver==usbip-host` + `stub up` in
  dmesg/udev rather than trusting `usbip bind` alone.
- `usbip list -r` only lists a device while it is actually
  claimed by usbip-host.

Versions: usbip-utils 2.0 on both sides (zero rpi 6.18, pc 6.12) —
frictionless interop.

## 9. F3 validation — end-to-end virtual export (Dec 13)

**Discovered architecture point**: `usbipd` has two modes —
`-D` (host: bound physical devices, port 3240) and
`-e` (device: vudc gadgets, **dedicated port** e.g. `-t 3250`).
Two instances required for a hybrid service.

Test `pkkbd` gadget (1 `hid.usb0` function, 17-byte NKRO descriptor
byte-for-byte identical to the Pico firmware, `protocol=0`/`subclass=0`,
`report_length=17`, VID:PID `1209:0005`) bound to `usbip-vudc.0`:

```
pc : usbip --tcp-port 3250 attach -r <zero> -d usbip-vudc.0
   → Bus 007 Dev 017: ID 1209:0005, real usbhid interfaces
zero: cat report17.bin > /dev/hidg0   # bit4 bitmap = usage 4 = 'a'
pc : evdev → MSC_SCAN 0x70004 + EV_KEY KEY_A(0x1e) press, autorepeat,
   release — correct decoding, OS handles repeat natively
```

**Virtual mode B is proven: a real USB HID device on the PC,
carried by standard USB/IP — not a proprietary protocol.**

Measured traps (to integrate into the daemon):
- `sh` (dash) does not interpret `\xNN` — always write reports in
  binary via C `write()`, never shell `printf`.
- A `write()` sized ≠ `report_length` desynchronizes the f_hid
  queue — always emit exactly `report_length` bytes.
- Gadget cannot be unbound (`UDC`) during an active attach —
  mandatory order: `detach` pc → `""` > UDC → modify → rebind.
- PC-side `usbip detach` frees the port; zero-side `usbip unbind`
  restores local drivers (clean rollback).
- `usbip-vudc` creates `usbip-vudc.0` by default; additional
  instances enable the split/individual modes.
