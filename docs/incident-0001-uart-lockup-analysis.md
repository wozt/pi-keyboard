# Incident 0001 — post-mortem: total keyboard loss (Dec 12, 2026)

## Summary

During a UART hardening session, the keyboard was completely lost
(wired + wireless) for about an hour. Three distinct causes combined.
Two were regressions introduced that day, one is a structural weakness
of the system. All are fixed or documented.

## Cause 1 — pkrecv: rejection of reordered packets (wireless dead)

The pkrecv hardening (commit a9348f3) rejected any UDP packet whose
sequence number was not strictly increasing. In production, sequences
desynchronize (daemon restarts, resend logic) and rejection reached
100% of packets: 1720 packets rejected out of 1721 measured. The
wireless keyboard was dead while the daemon emitted correctly.

**Fix (a7e4cce)**: keyboard/mouse reports are complete states
(NKRO bitmap); applying a duplicated or slightly late packet is
idempotent and self-correcting. Packets are now always applied,
reordering counters remain for diagnostics.

**Lesson**: transport coherence checks must never be destructive
when application semantics are idempotent.

## Cause 2 — duplicated USB+UDP sending in `both` mode (leds and keystrokes)

`emit_keyboard_report` sent each report both over UART (USB) and UDP
in `both` mode. The host received every keystroke twice. Invisible for
letters (auto-repeat/absorption), but catastrophic for lock keys:
numlock toggled twice per press — the LED lit, went out, came back
incoherently.

**Fix**: USB-priority routing. One send per keystroke: wired
when the link is healthy, wireless only as fallback (UART write error).
Wired takes back over as soon as a valid frame arrives. No periodic
polling: failure detection is event-driven.

## Cause 3 — structural weakness: baud desynchronization

The daemon negotiates 2 Mbaud at startup, without verifying the ack,
then never renegotiates. If the Pico reboots for any reason
(watchdog, reset, power cut), it returns to 115200 baud while the
daemon stays at 2 Mbaud: permanent desynchronization until a daemon
restart. This is the cause of "it works, it no longer works".

**Not fixed** — fix designed but not deployed: automatic
renegotiation by the daemon when the Pico stops answering. To be
implemented carefully (see below).

## Aggravating cause — flawed test methodology

The UART wedge reproduction test used `sudo /tmp/uart_spam &` followed
by `kill -9 $!`. The captured PID was the `sudo` wrapper's, not the
spammer's: the root child process survived and flooded the UART at
2 Mbaud for 20 minutes. All "persistent wedge" measurements were
contaminated by this zombie, leading to false conclusions (firmware
auto-recovery developed against a possibly nonexistent problem, itself
a source of instability).

**Lessons**:
- verify process death by real PID (`pgrep -x`), never by assumption
- never test on the production system — the user's keyboard
  depends on this machine
- the firmware auto-recovery and daemon heartbeat were removed; the
  system returned to the validated stable state

## Current state (empirically validated by the user)

- `both` mode: USB priority, single send, wireless fallback on failure
- caps/num/scroll LEDs: one query at daemon startup
  (PK_MSG_HID_LED_QUERY — the Pico answers with the last state pushed
  by the USB host), then event-driven sync on every change
- pkrecv tolerant to sequence duplications
- no heartbeat, no firmware auto-recovery

## Remaining work (carefully, out of production)

1. Baud renegotiation by the daemon on loss of Pico responses
   (cause 3) — to be tested on a bench, not in production
2. The original "UART wedge" was never cleanly reproduced; its very
   existence is uncertain after the zombie spammer discovery
