# Incident 0005 — hogp dead first-attach on bt-zero, failed workarounds

## Symptom

Every fresh solicitation of the `bt-zero` link (Pause+4) produces a
deterministically dead first hogp attach on debian-pc:

- `ServicesResolved=true`, uhid device created, pkbt logs
  `hote connecte` and emits notifications (`notify=11`, `sent`
  climbing) — but `hidraw` reads zero bytes, input is dead.
- btmon during the silent window: `Handle Multiple Value
  Notification (0x23)` PDUs arrive at hci0 normally.
- The report CCCDs read back `0x0001` (armed) over D-Bus.

So notifications cross the air link and the controller fine — the
report is lost inside bluetoothd between hogp's GATT client and its
uhid. The second completed attach after a `Disconnect`+`Connect`
always works. The deadness follows the **first completed attach of a
solicitation**, not the first connection: aborting the attach early
(bounce at `connected && !resolved`) only shifts the death onto the
next completed attach.

## What was ruled out

- **CCCD arming**: descriptors read back armed; calling `StartNotify`
  from a second D-Bus client does not revive hogp's delivery.
- **pkbt emission**: server-side `notify` mask is set, `hote
  connecte` logged, `sent` counter climbs.
- **Link-level / encryption**: `Encrypted=true`, `Paired=true`,
  `ServicesResolved=true` on the dead attach.
- **Radio path**: btmon shows the notification PDUs arriving while
  hidraw stays empty — the loss is post-HCI.

## Failed workarounds (reverted in fa5c2de)

Three agent-side strategies were tried and reverted; each made the
cycle worse than the simple "detect 2 s of silence, disconnect,
reattach" path:

1. **Preemptive instant re-attach** (`learned_dead` flag, persisted
   in the agent ledger): fire `Disconnect` the moment the dead attach
   completes. Worked as designed but only saved ~2 s — the whole
   re-attach still costs ~9 s of radio.
2. **Early bounce** (disconnect at `connected && !resolved`, before
   hogp finishes): useless — the *next* completed attach died in its
   place. The bug is a property of the first completed attach, not of
   the connection.
3. **Userspace HID relay**: agent opens `/dev/uhid`, reads the report
   map (`0x2a4b`) and report refs (`0x2908`) over D-Bus, calls
   `StartNotify` on the `0x2a4d` input reports and forwards
   `PropertiesChanged` values into the uhid. Worked mechanically
   (relay uhid created, 11 in / 1 out reports) but piled up new
   failure modes and hit ~50 s worst-case cycles:
   - The report-map `ReadValue` races hogp's own reads at attach
     time and needs retries.
   - bluez rebuilds the whole GATT object tree per connection, so the
     armed `StartNotify`s die on every reconnect and must be re-armed.
   - A `g_variant_lookup_value` result is still variant-wrapped —
     `get_fixed_array` on it returns NULL (fixed); an earlier
     `g_free` on a borrowed `&s` string crashed the agent (SEGV,
     restart loop, flickering relay uhids).
   - When hogp's attach *does* work, both uhids emit → the relay has
     to yield after 2 observed rx ticks to avoid doubled input.

## Deploy blunder worth remembering

`pkbt` was built on the x86 dev machine and scp'd to the ARM Zero →
`Exec format error`, pkbt crash-looped (status 203/EXEC) and the
whole bt-zero path looked dead for several minutes. **pkbt must
always be built on the Zero** (`zero/bluetooth/build.sh` over ssh or
in `~/pi-keyboard` on the Pi), never shipped cross-arch.

## Final state

Reverted to `1e81a8c` semantics: `ATTACH_DEAD_MS=2 s` silence
detection on fresh attaches → `Disconnect` → re-attach. Measured
cycle ~10-19 s end to end depending on dongle mood. A sub-10 s cycle
requires fixing the hogp attach itself inside bluez — out of scope
for agent-side workarounds.

## Other latent bugs seen during the investigation

- **hogp permanent-abandon**: when hogp ever observes the GATT
  without the HID service (e.g. during a pkbt restart while the app
  GATT is unregistered), it abandons attaching forever — `res=1` but
  no uhid ever again, until `systemctl restart bluetooth`. Strikes
  and heals cannot recover it.
- **Reconnect wedge**: the Realtek initiator wedges on
  reconnect-over-just-dropped-link; mitigated by a preemptive hci0
  power cycle (`reconnect` flag on `struct btlink`, widened to cover
  mid-attach drops).
