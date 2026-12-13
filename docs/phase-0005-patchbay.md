# Phase 5 — USB/HID patchbay: model and matrix

Step A of the SWE 2 ticket: replacing "per-PC and mode" routing with a
graph of device → transport → PC connections, inspired by qpwgraph.

## Common model — `common/patchbay/`

Pure code, no I/O or allocation (same discipline as `pkrouter`) — testable
without hardware, shareable between the daemon, the web API and tests.

| File | Contents |
|---|---|
| `pkcap.h/c` | Enumerations: device classes (`PKDEV_*`), HID functions (`PKFN_*`), transports (`PKT_*`), support statuses (`PKS_*`). Function→transport and class→transport matrices. `PKT_IS_LOGICAL` / `PKT_IS_RAW`. |
| `pkmodel.h/c` | Graph: `pkdevice` (stable identity + volatile busid + observed state), `pkfn` (HID function `<busid>:<kind>`), `pkpc` (transport mask), `pklink` (primary or `backup` link). `pkm_link_validate` validation → `PKL_*` codes + text reason for the web inspector. |

### Rules applied by `pkm_link_validate`

1. Source: function → logical transport only; whole device →
   `PKT_USBIP_REAL` only.
2. Matrix: `UNSUPPORTED` → refusal ("requires real usb/ip");
   `PLANNED` → refusal ("planned but not implemented");
   `EXPERIMENTAL` → accepted with warning (`PKL_OK_EXPERIMENTAL`).
3. Destination PC capability (`transports_mask`).
4. Real USB/IP exclusivity: a single attached PC; refusal on local capture
   or active logical routes → `PKL_ERR_CAPTURE_CONFLICT` (confirmed switch).
5. Logical anti-duplicate: a single **primary** fn→PC link; fallbacks
   must be marked `backup`.
6. Storage: refusal while a volume is mounted (`PKL_ERR_STORAGE_BUSY`).
7. Hubs: never exportable (`PKL_ERR_HUB`).

### USB/IP state machine (`enum pkusbip_state`)

`AVAILABLE → PREPARING → EXPORTED → ATTACHED → RELEASING → AVAILABLE`,
plus `DISCONNECTED`, `ERROR`, `RECOVERING` — carried by `pkdevice.usbip_state`,
driven by the daemon (Step E).

## Migration plan (non-destructive)

The current config (`pkdaemon.conf`: mode, UDP endpoints per PC, prio,
shortcuts) is imported at daemon startup as `pklink` links:

| Old setting | Becomes |
|---|---|
| `mode wired` + `udp_ip:N` | keyboard/mouse/consumer fn → `usb-pico` → default PC (primary) + fn → `udp-zero` → PC N (`backup` or primary per mode) |
| `mode wireless` | fn → `udp-zero` → PC (primary) |
| `mode both` | two primary links… `usb-pico` and `udp-zero` to the **same** PC: merged into one primary link + fallback, unless the endpoints point to distinct PCs (legitimate broadcast) |
| `pcs[]` | `pkpc` with `transports_mask` deduced from detected services |
| Pause+N shortcuts | `pkr_mode`/profiles: atomic primary↔fallback switch, unchanged |

The initial behavior after migration = current profile, no regression of
the wired path. The old API endpoints (`/api/mode`, `/api/pcs`)
stay functional during the transition and express themselves in terms of
links; their removal is planned for Step F.

## Tests — `tests/unit/test_pkpatchbay.c`

38 checks: matrix acceptances/refusals, multi-PC broadcast,
real exclusivity, capture conflict, mounted storage, hub, backup, pc without
capability, disconnection, removal. Build:

    gcc -std=c11 -Wall -Wextra -O2 -Icommon/patchbay \
        tests/unit/test_pkpatchbay.c common/patchbay/pkcap.c \
        common/patchbay/pkmodel.c -o test_pkpatchbay

## HID aggregators — step B/C

The model now contains `pkagg` and `pkagg_input`. An aggregator is a
distinct entity, with a profile (`hid-composite`, `keyboard`, `mouse` or
future `gamepad`), typed HID function inputs and outputs to the
logical transports. It can never be linked to real USB/IP.

`pkdaemon` persists aggregators and their links in the
`graph_schema=1` configuration schema. The graph exposes two states without
ambiguity:

- `legacy-hid` is the historical router's **runtime** projection.
  Captured HID functions enter it, then its outputs match the flow
  actually executed today.
- Aggregators created in the interface are **declarative**: their inputs
  and outputs are validated and saved, but they don't modify the
  production HID engine. Wiring the per-source states (NKRO,
  mouse buttons, disconnections) remains step D.

This separation avoids presenting a drawn connection as active. The
old modes and shortcuts remain only as the daemon's compatibility path
during the migration.
