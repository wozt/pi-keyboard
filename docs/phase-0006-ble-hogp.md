# Phase 0006 — Pico BLE HID (HOGP) migration

The Pico 2 W's Bluetooth transport was migrated from Bluetooth
Classic HID (L2CAP PSM 17/19 + SDP, initiated by the Pico) to BLE HID
over GATT (HOGP). The Classic transport is fully removed from
`pico/firmware/pk_bt.c`; the Zero's own Bluetooth stays Classic and is
untouched.

Reference project: `github.com/shiomachisoft/pico_usb_ble_hid_bridge`
(BSD-3 / BlueKitchen btstack — concepts adapted, no file copied).

## Architecture

```text
Zero: pkdaemon --UART/COBS--> Pico core0 (TinyUSB + UART)
                              -> core1: cyw43439 + btstack BLE
                                 GAP peripheral advertising
                                 GATT server: GAP, DIS, HID 0x1812
                                 SM: SC+bonding, RAM bond store
```

The daemon's `bt-pico` transport is unchanged at the protocol level:
BT_UP arms advertising, `PK_MSG_BT_HID` frames carry `[report_id][report]`
and become ATT Handle Value Notifications. The host is the GATT client
and initiates connections — the Pico never dials.

## GATT layout

- GAP 0x1800: name, appearance 0x03C0, PPCP
- DIS 0x180A: manufacturer, PnP ID
- HID 0x1812: HID Information 0x2A4A, Protocol Mode 0x2A4E (dynamic),
  HID Control Point 0x2A4C (dynamic), Report Map 0x2A4B (dynamic,
  serves `pk_composite_desc`, 940 bytes, blob reads honoured), then one
  Report 0x2A4D characteristic per parsed Report ID (1 NKRO kbd, 2
  consumer, 3 mouse, 4–11 gamepads) + output report for the keyboard
  LEDs (drives `PK_MSG_HID_LED` back to the Zero).
- `att_db_util` auto-adds a DYNAMIC CCCD on each NOTIFY characteristic —
  do NOT add a static 0x2902 on top (hog-lib wrote ours and got
  WRITE_NOT_PERMITTED, which is what originally broke subscription).

## btstack pitfalls found (all fixed in this tree)

1. **`NVM_NUM_DEVICE_DB_ENTRIES` compiles out `le_device_db_memory.c`.**
   With the define present (required by the SDK's unconditional build of
   `le_device_db_tlv.c`), the device DB is `le_device_db_tlv` backed by
   `btstack_tlv_none` — a black hole. Pairing works once; every
   reconnect fails `LE Start Encryption` with PIN/Key Missing.
   Fix: a small in-RAM `btstack_tlv_t` in pk_bt.c + `le_device_db_tlv_configure()`.
   Bonds live for the boot only — a Pico reboot costs one re-pair.
2. **`btstack_tlv_t::store_tag` must return 0 on success** —
   `le_device_db_tlv_store` checks `result == 0`.
3. **`att_copy_value`'s static path ignores `offset`** (upstream btstack
   bug present since 2012, also in current master): Read Blob on a
   static attribute returns data from offset 0. Hosts therefore got a
   corrupted report map (`item fetching failed at offset 939/940`,
   sometimes truncated at 512). Fix: mark the Report Map
   `ATT_PROPERTY_DYNAMIC` and serve it through `att_read_cb` with
   `att_read_callback_handle_blob` — the same pattern upstream's own
   `hids_device` uses, which is why the bug went unnoticed.
4. **Writes require `ATT_PROPERTY_DYNAMIC`.** `att_db_util` never sets
   it on value attributes, so writes to Protocol Mode / Control Point /
   output reports were silently dropped. `mark_dynamic()` post-passes
   the built db and sets the flag on the writable handles.
5. **`sm_request_pairing` on connect spams bonded hosts** — kernel logs
   "unexpected SMP command 0x0b". Now only sent to unbonded peers;
   bonded hosts restore encryption via `LE Start Encryption` themselves.

## Security / host selection

- `sm_set_authentication_requirements(SC | BONDING)`, IO: no-in/no-out
  (Just Works).
- `want_host` from the BT_UP target MAC: with a target set, ONLY that
  peer may hold the link — a bonded peer that lost its solicitation is
  dropped on retarget like any stranger; a solicited peer may always
  (re)pair, which heals stale host bonds after a pico reboot wiped the
  RAM bond store.
- Just Works / numeric compare / authorization requests are only
  granted while the PAIR window is open or the peer is already bonded.

## Verified on hardware (debian-pc)

- Discovery: `mousekeycombo-pico` seen at -54 dBm, HID service UUID.
- Pairing: Just Works SC completes; `Paired+Bonded+ServicesResolved`.
- Reconnect: `LE Start Encryption` → `Encryption Change Success`
  (RAM TLV bond store); no disconnect loop.
- Kernel: `hid-generic 0005:2E8A:6155` probes cleanly and creates
  `mousekeycombo-pico` Keyboard + Mouse + composite nodes.
- Input: injected `KEY_G` → UART `PK_MSG_BT_HID` → ATT notifications
  on air → evdev events on the PC. USB transport verified unchanged.
- Report map: full 940 bytes read via Read + Read Blob, byte-identical
  to `pk_composite_desc`.

## Known limitations / TODO

- Bond persistence is RAM-only: reflashing or rebooting the Pico
  invalidates the bond. pk-agent self-heals: a solicited device that
  stays paired-but-never-resolved for ~8 polls (~32 s) is forgotten
  and re-paired (the pair window is re-asserted by the daemon every
  15 s while the link is solicited and unconnected). A reserved flash
  sector for `le_device_db_tlv` is the documented future step — must
  not overlap bootloader/A-B partitions.
- BlueZ's `ReadValue` D-Bus API returns only the first MTU chunk and
  can poison the gatt cache with a truncated map — hog-lib then feeds
  the kernel the cached partial value. A `bluetoothctl` restart clears it.
- Mouse/gamepad end-to-end reports share the same queue path as the
  keyboard but were not exercised with a physical gamepad.
- `sm.c` D6/D7 re-encryption events not specially handled — standard.
- LED output report path written but not host-verified.

## Rollback

`git checkout main` + reflash `pk_firmware_0001a.bin` over UART.
The UART protocol, partitions A/B, bootloader and USB HID are
unchanged; Classic HID only exists on `main`.
