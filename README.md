# pi-keyboard

Clavier/souris hybride Raspberry Pi Zero 2 W ↔ Raspberry Pi Pico 2 W.

**Architecture** : le Pico est un pont USB HID physique pur — il reçoit
les rapports HID par UART et les émet vers le PC en USB (NKRO, souris,
consumer control). Le Zero porte toute l'intelligence : capture,
routage multi-PC, failover, transports réseau (UDP wi-fi, Bluetooth HID,
USB/IP à venir). Les transports natifs du Pico (wi-fi, bluetooth, usbip)
sont abandonnés — voir `docs/phase-0004-progress.md` (dead end matériel).

## Commandes principales

```sh
./tools/build/install-deps-debian.sh
./tools/build/verify-build.sh
./tools/build/flash-initial.sh   # Pico en BOOTSEL
```

Sur le Zero, après synchronisation du dépôt :

```sh
pi-keyboard-flash info
pi-keyboard-flash update build/pico/pk_firmware_0001b.bin
pi-keyboard-flash reboot
```

Documentation :

- `docs/build-environment.md` : versions, sources, dépendances, procédure de flash ;
- `docs/phase-0001-validation.md` : résultats expérimentaux et limites.
