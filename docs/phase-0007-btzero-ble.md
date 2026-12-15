# Phase 0007 — bt-zero BLE HID (HOGP) migration

The Zero's Bluetooth transport (`zero/bluetooth/pkbt.c`) was migrated
from Bluetooth Classic HID (BlueZ `ProfileManager1` + L2CAP sockets on
PSM 17/19 + SDP record) to BLE HID over GATT (HOGP). Same mechanism as
the Pico (phase-0006) but implemented on top of BlueZ's D-Bus APIs —
`GattManager1` + `LEAdvertisingManager1` — instead of a raw btstack
ATT server. BlueZ owns SMP pairing, CCCD bookkeeping and attribute
permissions; pkbt only exports objects and answers `ReadValue` /
`WriteValue` / `StartNotify`.

## What stayed identical

- The daemon-facing socket protocol: `KBD`, `CONSUMER`, `MOUSE`,
  `GAMEPAD`, `UP`, `DOWN`, `PAIR`, `STATUS`, `LED`, `HOSTSTATE`,
  solicitation gating (advertise only while the daemon solicits the
  `bt-zero` link), coalescing of report writes.
- The report map is the same `common/hid/pk_composite_desc.h`
  (940 bytes, ids 1 kbd / 2 consumer / 3 mouse / 4–11 gamepads) with a
  Report 0x2A4D characteristic per id + keyboard-LED output report.

## GATT layout on BlueZ

Exported via `GetManagedObjects`: GAP chars are provided by BlueZ
itself (deviceinfo plugin gives DIS), so the app registers only
HID 0x1812 — HID Information, Protocol Mode (dynamic write),
HID Control Point, Report Map (read via `read_reply` with blob-offset
slicing), per-id Report characteristics with CCCDs handled by BlueZ.

## Pitfalls found (all fixed)

1. **`RegisterApplication` must be async.** BlueZ calls back into our
   `GetManagedObjects` *during* the register call — a synchronous
   `g_dbus_connection_call_sync` deadlocks on our own main loop.
   Same for `RegisterAdvertisement`.
2. **`opts_offset` index.** `ReadValue`'s only argument is the options
   dict at params index **0** (there is no `ay` argument); reading it
   at index 1 crashed `g_variant_get_child_value`.
3. **Advertising interval.** BlueZ defaults `MinInterval`/`MaxInterval`
   to ~1280 ms, and the PC's LE-initiating accept-list windows
   (~650 ms) missed every advertising event → `Connect Failed` /
   `Page Timeout`. Set to 100 ms in the `LEAdvertisement1` properties.
4. **Stale-bond self-heal on the Zero.** When the PC forgets the bond
   (`RemoveDevice`) the Zero keeps `PeripheralLongTermKey` in
   `/var/lib/bluetooth/<adapter>/<peer>/info` → every reconnect
   attempts `LE Start Encryption` with the dead LTK →
   connect/encrypt-fail/disconnect loop forever. Fix in pkbt: a bonded
   peer that connects and drops without `ServicesResolved` is struck;
   at ≥3 strikes `RemoveDevice` is issued adapter-side
   (`pkbt: bond stale oublie`), after which the PC's fresh pairing
   succeeds. Mirrors pk-agent's client-side self-heal.
5. **`BT_ATT_MAX_VALUE_LEN = 512` — the big one.** BlueZ's
   `gatt-database.c: read_reply_cb` truncates *every* external-app
   `ReadValue` reply to 512 bytes before the ATT server slices to
   MTU-1. Our 940-byte map therefore went on air as a **512-byte Read
   Response while MTU was 517** — strictly shorter than `mtu-1`, which
   per ATT spec signals *end of value*: hog-lib never sends a Read Blob
   and the kernel probes a truncated map →
   `hid-generic … item fetching failed at offset 511/512` →
   `probe failed with error -22`, no input nodes.
   (The Pico never hit this: btstack fragments at MTU-1, so the client
   correctly continued with blob reads.)
   **Fix — host-side config on the Zero:**
   `/etc/bluetooth/main.conf`, section `[GATT]`:

   ```
   ExchangeMTU = 513
   ```

   The Exchange-MTU response then caps the effective MTU at 513, so
   the truncated 512-byte reply is *exactly* `mtu-1` → client
   continues with `Read Blob` at 512 → pkbt's `read_reply` honours the
   `offset` option → remaining 428 bytes delivered. Verified on air:
   512 + 428 = 940, kernel probe clean.

   This is a **required runtime config** on the Zero; without it any
   attribute >512 bytes served through the BlueZ D-Bus app API is
   silently truncated and unreachable.

## Verified

- `pk-agent` auto-pairs/connects the solicited link end to end
  (discovery → `Pair()` → `Trusted` → `Connect()`), same flow as the
  Pico; `pause+5` selects `bt-zero` through the daemon unchanged.
- Bonded reconnect after `systemctl restart pkbt`: advertising →
  host connects → `Encryption Change Success` → `input-hog` attaches
  → `mousekeycombo` Keyboard + Mouse + composite + gamepad `js` nodes.
- Kernel: `hid-generic 0005:1D6B:0246` probes cleanly; no more
  `offset 511/512` failures.

## Known limitations

- Bond persistence: BlueZ stores LTKs on disk on the Zero side — a
  Zero reflash loses them, but both sides now self-heal stale bonds.
- Same HOGP caveat as the Pico: only keyboard path exercised
  end-to-end so far.

## Connection lifecycle (refonte — patchbay is the only truth)

The daemon is the single source of truth for which pc may hold a bt
link; nothing may connect or stay connected without solicitation.

- **Strict peer gate** (`pkbt.c`, `pk_bt.c`): with a target mac set,
  ONLY it may hold a connection — a bonded peer that lost its
  solicitation is dropped like a stranger. On UP with a changed target
  the current peer is dropped first, then the new one is admitted.
  `scan_devices()` admits/rejects peers already Connected through the
  same gate (restart window). `bt-pico`/`bt-zero` links must pin a
  host mac — `pkm_agg_link_validate` rejects `any`/empty targets.
- **Archive = BlueZ `Blocked`** (`pk-agent.c`): a de-solicited device
  is disconnected and Blocked — the bond files stay put, reconnection
  is refused in both directions, and restoring is a property write
  (no file surgery racing bluetoothd). Re-soliciting the same pc
  unblocks and reuses the existing bond — no new pairing. Per-device
  remote addresses are remembered in `/var/lib/pi-keyboard/pk-agent.state`
  (0600) so the right entry is managed even when the link is not
  wanted; unsolicited fallbacks identify our peripherals by name
  suffix `-pico`/`W66`/pico OUI resp. RPI-OUI+paired for the Zero.
- **`solicit` in the graph**: agents act on the per-link `solicit`
  field — not on the display `status`, which folds back to the route
  projection once the peer is up (that was the restore/block flap).
  `bstate`/`bpeer`/`benc`/`bbond`/`blast` report the real radio facts:
  padlock = confirmed encryption, `blast` = last associated pc
  (persisted daemon-side). The daemon never solicits a bt link whose
  target is unpinned, so `any` can no longer open the gate.
