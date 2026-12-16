# Documentation index

## Current state — read these

| File | What it covers |
|---|---|
| `architecture.md` | **Start here.** System diagram, components, routing model (patchbay + pkrouter), transport matrix, protocols, security, update path |
| `patchbay.md` | The declarative graph: devices/functions/links, `pkm_link_validate` rules, legacy-mode migration |
| `ble-hogp.md` | Both BLE transports (bt-pico btstack + bt-zero BlueZ), GATT layout, every pitfall found, lifecycle/bonding gates |
| `usbip.md` | USB/IP on the Zero: real `usbip-host` export + virtual configfs→VUDC gadgets, measured traps, state machine |
| `security.md` | WireGuard `pk0` overlay, HTTPS (Caddy + local CA), BLE pairing limits, provisioning workflow |
| `build.md` | Pinned toolchain (SDK 2.3.1, picotool 2.3.1…), reproduce scripts, artifacts, initial flash procedure |

## `incidents/` — post-mortems

| File | Bug |
|---|---|
| `0001-uart-lockup.md` | keyboard lost ~1 h: pkrecv reorder rejection + duplicated sends + baud desync (+ contaminated test methodology) |
| `0002-hid-hold-timeout.md` | 500 ms Pico hold timeout killed auto-repeat → unlimited hold + explicit sync |
| `0003-btpico-rf-wedge.md` | cyw43439 Classic baseband deaf-on-air — superseded by the BLE migration |
| `0004-bootrom-unverified-image.md` | RP2350 bootrom needs hashed IMAGE_DEF to pick an image |
| `0005-hogp-dead-first-attach.md` | bluez 5.82 hog-lib drops `0x23` multi-notifications → patched bluetoothd (`pc/bluez/`) |

## `history/` — context only

Phase progress logs, validation sessions, research notes and
**superseded architecture docs** (`phase-0002`, `phase-0004` — read
`architecture.md` instead). Everything there is marked historical;
the decisions it records are final (e.g. Pico native radio = dead end).
