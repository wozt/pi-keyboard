# Incident 0003 — cyw43439 BT radio wedged, deaf on-air

## Symptom

The bt-pico link worked end-to-end (paired, HID open, fluid input on
debian-pc), then after a series of firmware reflashes the Pico stopped
being discoverable and stopped connecting entirely:

- `hcitool -i hci0 inq` on debian-pc: zero results (the Pico does not
  respond to inquiry).
- `hcitool cc 2C:CF:67:DD:39:E4`: `Input/output error` (page timeout).
- btmon on the PC during the Pico's dial loop: no inbound connection
  attempts from `2C:CF:67:DD:39:E4` at all.
- Pico-side diag (`GET_STATUS`): `btp_diag=0x17` (want_armed, stack
  inited, armed, hci_working all true), `ev=0x6e`
  (HCI_EVENT_TRANSPORT_PACKET_SENT — outgoing packets flow), a forced
  `Write_Scan_Enable(3)` + `Read_Scan_Enable` probe reads back **0**.

## What was ruled out

- **Firmware logic**: reflashing the last known-good image (commit
  6a0fc84) produced the same deafness — the regression is not in
  `pk_bt.c`.
- **Daemon / UART path**: BT_UP, PAIR and LKEY frames reach core1
  (diag counters + `disc_until_ms` flag confirm the discoverable window
  is open per `hci_stack->discoverable`).
- **PC adapter**: bluez on debian-pc issues real HCI Inquiry commands
  and successfully pages the Zero's radio (`B8:27:EB:FF:BC:77`).
  A `power off/on` cycle on the adapter was needed once — it had its
  own wedge returning empty inquiries.
- **Software reset**: `pkflash reboot` and full firmware reflash do
  not restore RF. A physical USB replug did not either.

## Current hypothesis

The cyw43439's BT baseband is wedged below the level that
`cyw43_arch_init` + the cybt firmware download resets — HCI commands
to the chip complete (it accepts the patchram download and init
sequence) but the baseband performs no RF activity in either
direction. Possibly a latch-up from the earlier core1 stack-overflow
corruption (garbage SPI writes during the corrupted `return`), or a
hardware fault.

## Diagnostics left in place

`GET_STATUS` reports (daemon `STATUS` socket, `pico_bt_diag` field):

- `diag` byte: bit0 want_armed, bit1 stack inited, bit2 armed,
  bit3 host connected, bit4 hci working.
- `ring` byte: `watchdog->scratch[3]` breadcrumb (0xa0 apply_up
  entered, 0xb0 armed; 0x40-0x4e inside `hci_power_control`).
- `ev`/`sub`/`st`/`disc`: last hci event, hid subevent, open status,
  disconnect reason.
- `lkey=n/m`: n = BT_LKEY cmds seen (bit7 = PAIR seen), m = out[5]:
  bit0 key retrievable for wanted host, bit1 key pushed, bit2
  discoverable window open, bit3 bond known, high nibble = scan_enable
  readback probe.

A debug probe in `pk_bt_core1_step` writes `scan_enable=3` and reads
it back every 3 s while armed — remove once the radio is healthy.

## Next steps to try

- `cyw43_arch_deinit()` + re-init, or a GPIO pulse on WL_REG_ON, to
  force a real power cycle of the combo chip without a replug.
- Check for `HCI_EVENT_HARDWARE_ERROR` (0x10) events.
- Diff the cybt patchram download log (enable hci_dump to UART stdio)
  against a known-good boot.
- Try `hci_reset` mid-session to see if the baseband recovers.
- If the chip is dead, replace the Pico W or fall back to bt-zero.

## Controlled recovery trial — 2026-12-14

The diagnostic/recovery firmware was deployed to the Zero and exercised
without changing the Pico bootloader or its USB HID configuration:

- A mid-session `HCI_Reset` was accepted by the CYW43 SPI transport
  (`HCI_EVENT_TRANSPORT_PACKET_SENT`) but never produced its Command
  Complete event. The diagnostic remained `reset=0x01` (pending).
- `BTRECOVER full` then ran `cyw43_arch_deinit()` followed by
  `cyw43_arch_init()` on core1. This is a real `WL_REG_ON` cycle (20 ms
  low / 250 ms high in the SDK), re-downloads the controller firmware,
  and completed as `recover=0x02`.
- After that complete cycle the controller again reached
  `HCI_STATE_WORKING`, but forced `Write_Scan_Enable(3)` still read back
  zero. No HCI hardware-error or vendor event was reported.
- On debian-pc, inquiry still found no Pico and a privileged direct page
  to `2C:CF:67:DD:39:E4` failed with `Input/output error`; the same host
  continued to discover other nearby devices.
- A subsequent manual Pico reboot reproduced the same sequence from a
  cold controller: the radio reached `HCI_STATE_WORKING`, `HCI_Reset`
  again remained pending, and a following full recovery completed but
  left `scan_enable=0` and no discoverable Pico.

This rules out a recoverable BTstack state or an omitted CYW43 reset as
the cause. The evidence now points to a failed/wedged CYW43439 baseband
or RF hardware. Keep the diagnostic firmware for future evidence, then
replace the Pico W or move this PC to the bt-zero transport.

## Architecture landed in this commit (unaffected by the wedge)

- Daemon persists link keys to `/var/lib/pi-keyboard/btkeys`
  (`<mac> <key-hex> <type>`), pushes them back via `PK_MSG_BT_LKEY`
  (0x1d) on arm; Pico mirrors learned keys up via
  `PK_MSG_BT_LKEY_RPT` (0x1e).
- `btp_push_up` re-asserts BT_UP every ~5 s while solicited and
  unconnected — covers frames lost during baud renegotiation and pico
  reboots (wired_healthy only clears on write error).
- PAIR opens a timed discoverable window; the dial
  (L2CAP → refused-security → `gap_request_security_level` →
  AUTHENTICATION_COMPLETE → `hid_device_connect`, 4 s retry) doubles
  as the pairing path since the agent auto-accepts bonding.
- bd_addr convention: MSB-first on the wire and in storage; raw HCI
  event payloads are LSB-first (`reverse_bd_addr` on report).
- Companion agent (`pc/agent/pk-agent.py`) pairs/trusts/connects
  `*-pico` devices identically to bt-zero.

## Resolution

Superseded: the Classic HID transport was replaced by BLE HOGP on
`feature/pico-ble-hid` (see `docs/phase-0006-ble-hogp.md`). BLE
advertising, pairing, encryption restore and HID notifications all work
on the same cyw43439 hardware — the RF wedge was specific to the
Classic baseband path, and the diagnosis work above (watchdog
breadcrumbs, ACL counters) remains useful for any future Classic work.
