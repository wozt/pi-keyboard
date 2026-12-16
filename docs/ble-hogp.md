# BLE HID (HOGP) transports — bt-pico and bt-zero

Both Bluetooth transports are BLE HID-over-GATT peripherals. The host is
always the GATT client and initiates; solicitation gates everything.
The report map is the shared `common/hid/pk_composite_desc.h` (940 B,
ids 1 kbd / 2 consumer / 3 mouse / 4–11 gamepads + keyboard-LED output).

Two independent implementations of the same design:

| | `bt-pico` | `bt-zero` |
|---|---|---|
| stack | btstack on Pico core1 | BlueZ `GattManager1` + `LEAdvertisingManager1` (pkbt) |
| bonds | RAM-only (le_device_db_tlv) | on disk (`/var/lib/bluetooth`) |
| input to stack | UART `PK_MSG_BT_HID [id][report]` | daemon socket `KBD/MOUSE/CONSUMER/GAMEPAD` |
| solicited by | `BT_UP` target MAC → `want_host` | `UP <mac>` → strict peer gate |

The PC side is `pk-agent`: auto Pair/Trust/Connect the solicited link,
`Blocked` on de-solicited peers, heals dead hog attaches and stale
bonds, pushes LE conn params. The PC's `bluetoothd` must carry the
patches in `pc/bluez/` (see "host-side traps" below).

---

## bt-pico — btstack on core1 (`pico/firmware/pk_bt.c`)

GAP peripheral advertising → GATT server: GAP, DIS, HID 0x1812, SM
SC+bonding. `att_db_util` auto-adds a DYNAMIC CCCD on each NOTIFY char —
never add a static 0x2902 on top (hog-lib wrote ours →
WRITE_NOT_PERMITTED → broken subscription).

### Pitfalls (all fixed)

1. `NVM_NUM_DEVICE_DB_ENTRIES` compiles out `le_device_db_memory.c`:
   bonds went into `btstack_tlv_none`, a black hole → reconnect failed
   `LE Start Encryption`. Fixed with an in-RAM `btstack_tlv_t`;
   `store_tag` must return 0 on success.
2. `att_copy_value`'s static path ignores `offset` (upstream bug since
   2012) → Read Blob returned offset 0 → truncated/corrupt map.
   Fix: mark the map `ATT_PROPERTY_DYNAMIC` + `att_read_cb` blob path.
3. Writes need `ATT_PROPERTY_DYNAMIC` — `att_db_util` never sets it on
   value attributes (Protocol Mode, Control Point, output report
   silently dropped). `mark_dynamic()` post-pass fixes the built db.
4. `sm_request_pairing` on connect spams bonded hosts (SMP 0x0b) —
   now only sent to unbonded peers.
5. Reboots cost one re-pair (RAM bonds): pk-agent self-heals a solicited
   device stuck paired-but-never-resolved (~8 polls) by forgetting and
   re-pairing. A reserved flash sector for `le_device_db_tlv` is the
   documented future step.

---

## bt-zero — BlueZ D-Bus app (`zero/bluetooth/pkbt.c`)

BlueZ owns SMP pairing, CCCD bookkeeping, attribute permissions; pkbt
only exports objects and answers `ReadValue`/`WriteValue`/`StartNotify`.
GAP chars come from BlueZ itself; the app registers only HID 0x1812.

### Pitfalls (all fixed)

1. `RegisterApplication` and `RegisterAdvertisement` must be async —
   BlueZ calls back into `GetManagedObjects` during the call;
   synchronous `g_dbus_connection_call_sync` deadlocks our own loop.
2. `ReadValue`'s only arg is the options dict at params index 0
   (there is no `ay` argument).
3. Advertising interval: BlueZ defaults ~1280 ms and the PC's
   accept-list windows missed every event → `Page Timeout`.
   Set to 100 ms.
4. Stale-bond self-heal: a bonded peer that connects and drops without
   `ServicesResolved` is struck; ≥3 strikes → adapter-side
   `RemoveDevice` (`pkbt: bond stale oublie`). Mirrors the agent.
5. **`BT_ATT_MAX_VALUE_LEN = 512`**: BlueZ truncates every external-app
   `ReadValue` reply to 512 B before ATT slices to MTU−1 — our 940 B
   map went out as a strictly-shorter-than-MTU response = "end of
   value", so hog-lib never issued the Read Blob and the kernel probed
   a truncated map. **Required host-side config on the Zero**,
   `/etc/bluetooth/main.conf`, `[GATT]`: `ExchangeMTU = 513` — the
   512-byte reply is then exactly `mtu-1` → client continues with
   Read Blob → 512 + 428 = 940 delivered.

### Host-side traps (PC `bluetoothd` — patched in `pc/bluez/`)

- hog-lib in 5.82 registers only `0x1b` notify handlers, never `0x23`
  (Handle Multiple Value Notification) — and the PC advertises
  `NFY_MULTI` in CSF unconditionally, so servers batch notifications
  into 0x23 PDUs = silently dropped → dead uhid + 10 ms batch delay.
- `cli_feat` is `|=`-accumulated in server memory — once NFY_MULTI was
  written once, the Zero batches until **its** bluetoothd restarts.
- hog attach can still stall (a gatt req never completes → no
  `read_report_map` → no uhid). pk-agent heals in ~2 s
  (`ATTACH_DEAD_MS`). See `incidents/0005`.

---

## Connection lifecycle — patchbay is the only truth

- The daemon is the sole arbiter; nothing connects or stays connected
  without solicitation. `PCTR`/Pause+N flips `solicit` per link.
- **Strict peer gate**: with a target MAC set, only it may hold the
  link — a bonded peer that lost solicitation is dropped like a
  stranger. Links must pin a host MAC (`pkm_agg_link_validate` rejects
  `any`/empty targets).
- **Archive = BlueZ `Blocked`**: de-solicited device → disconnected +
  Blocked, bonds stay, restore = property write. Per-device addresses
  remembered in `/var/lib/pi-keyboard/pk-agent.state` (0600).
- Pairing window: Just Works only granted while `PAIR` is open or the
  peer is already bonded; `sm_request_pairing` only to unbonded peers.
- `bstate`/`bpeer`/`benc`/`bbond`/`blast` report the real radio facts;
  the graph's `solicit` field is what agents act on — never the
  display `status` (which folds back once the peer is up).

## Verified

- End-to-end on both links: discovery → JW SC pairing → bonded
  reconnect → `Encryption Change Success` → `input-hog` attach →
  composite nodes + input flowing (~7 s typical cycle).
- Report map read + blob byte-identical on both sides.
- Patched PC bluetoothd: plain `0x1b` notifications, `lecup` 7.5–10 ms
  interval — fluid mouse on both links.

## Known limitations

- Pico bonds RAM-only: reflash/reboot → re-pair (self-healed).
- bt-pico reconnect occasionally needs a second attach (same hogp
  stall family).
- `bluetoothctl`-driven `ReadValue` can poison BlueZ's gatt cache with
  a truncated map — restart bluetoothd to clear.
