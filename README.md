# pi-keyboard

Phase 0001 : socle hybride Raspberry Pi Zero 2 W ↔ Raspberry Pi Pico 2 W.

## Commandes principales

```sh
./tools/build/install-deps-debian.sh
./tools/build/verify-build.sh
./tools/build/flash-initial.sh   # Pico en BOOTSEL
```

Sur le Zero, après synchronisation du dépôt :

```sh
python3 zero/updater/pi_keyboard_flash.py info
python3 zero/updater/pi_keyboard_flash.py update build/pico/pk_firmware_0001b.bin
python3 zero/updater/pi_keyboard_flash.py reboot
```

Documentation :

- `docs/build-environment.md` : versions, sources, dépendances, procédure de flash ;
- `docs/phase-0001-validation.md` : résultats expérimentaux et limites.
