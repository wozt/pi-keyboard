# Environnement de build — pi-keyboard phase 0001

## Versions retenues et vérifiées

| Composant | Version / commit | Source |
|---|---:|---|
| Raspberry Pi Pico SDK | 2.3.1 — `079c6f39023649b154152db30f1d781e884879bc` | https://github.com/raspberrypi/pico-sdk/releases/tag/2.3.1 |
| picotool | 2.3.1, binaire officiel `pico-sdk-tools` | https://github.com/raspberrypi/picotool/releases/tag/2.3.1 |
| TinyUSB | `86ad6e56c1700e85f1c5678607a762cfe3aa2f47` | sous-module du SDK 2.3.1 |
| cyw43-driver | `055d64274b014dd7b1c2fc94d26e8a18face7124` | sous-module du SDK 2.3.1 |
| mbedtls | `0bebf8b8c7f07abe3571ded48a11aa907a1ffb20` | sous-module du SDK 2.3.1 |
| carte Pico | `PICO_BOARD=pico2_w` | en-tête officiel `boards/pico2_w.h` |
| toolchain ARM Debian | GCC 14.2.1 (`15:14.2.rel1-1`) | paquet Debian 13 |
| CMake | 3.31.6 | paquet Debian 13 |
| Ninja | 1.12.1 | paquet Debian 13 |
| Python | 3.13.5 | Debian 13 PC et Zero |
| pyserial | 3.5 | Debian 13 |

Empreintes SHA256 des archives officielles picotool 2.3.1 utilisées par le script :

- x86_64 : `878a1a1e7d8336b8be60300c7218f366d9790c0d3a211b181d6d172e80b1248e`
- aarch64 : `8cce5579c92e77c0439f34d4f49d37b1dc7d1e7c455233398f2e7b49599f67aa`

## Installation reproductible

PC de développement Debian 13 :

```sh
./tools/build/install-deps-debian.sh
```

Le script :

1. installe les paquets Debian nécessaires si des commandes manquent ;
2. clone ou met à jour `../pi-keyboard-external/pico-sdk` sur le tag officiel `2.3.1` ;
3. initialise seulement les sous-modules nécessaires (`tinyusb`, `cyw43-driver`, `mbedtls`) ;
4. télécharge le binaire officiel picotool 2.3.1, vérifie son SHA256 et conserve l'arborescence CMake attendue par le SDK.

Raspberry Pi OS Lite 64 bits / Debian aarch64 pour le Zero :

```sh
./tools/build/install-deps-zero.sh
```

## Compilation et vérification logicielle

```sh
./tools/build/verify-build.sh
```

Cette commande effectue :

- configuration CMake avec `PICO_BOARD=pico2_w` et SDK 2.3.1 ;
- compilation du bootloader, des firmwares `0001-A` et `0001-B`, et du firmware CYW43 séparé ;
- vérification de la présence des artefacts ;
- compilation hôte du protocole C commun avec GCC ;
- byte-compilation des composants Python du Zero ;
- tests unitaires Python du protocole ;
- inspection picotool des métadonnées principales.

`./tools/build/build-pico.sh` et `./tools/build/build-zero.sh` peuvent aussi être utilisés séparément. `CLEAN_BUILD=1 ./tools/build/build-pico.sh` recrée le dossier de build.

## Artefacts actuellement générés

Les tailles peuvent évoluer légèrement, mais la compilation vérifiée produit :

- `build/pico/pk_bootloader_full.uf2` — bootloader avec table de partitions embarquée ;
- `build/pico/pk_bootloader_wifi_firmware.uf2` — firmware CYW43 à flasher une fois ;
- `build/pico/pk_firmware_0001a.uf2` et `.bin` — image initiale non-TBYB version 1.0 ;
- `build/pico/pk_firmware_0001b.uf2` et `.bin` — image de mise à jour TBYB version 1.1.

Lors de la dernière compilation vérifiée : bootloader environ 35 Kio, applications environ 41 Kio, firmware CYW43 environ 228 Kio.

## Corrections issues des recherches

1. **picotool trop ancien.** L'erreur `Incompatible picotool installation found` venait du picotool système 2.1.1 alors que SDK 2.3.1 exige au moins 2.3.0. La variable officielle est `picotool_DIR`, pas seulement `PICOTOOL_EXECUTABLE`.
2. **Arborescence picotool.** L'archive officielle doit garder sa hiérarchie `<prefix>/picotool/picotool` ; l'extraction aplatie cassait `picotoolTargets.cmake`.
3. **TBYB.** Le drapeau `PICO_CRT0_IMAGE_TYPE_TBYB=1` impose un boot `FLASH_UPDATE`. L'image initiale `0001-A` est donc non-TBYB ; `0001-B` est TBYB et doit appeler `rom_explicit_buy`.
4. **LED Pico 2 W.** Elle n'est pas sur GPIO25 mais sur `WL_GPIO0` du CYW43. L'API officielle est `pico_cyw43_arch_none` + `cyw43_arch_gpio_put`.
5. **Taille due au CYW43.** Le blob Wi-Fi est maintenant placé dans des partitions dédiées grâce au support officiel `CYW43_USE_FIRMWARE_PARTITION`, au lieu d'être embarqué dans chaque exécutable.

## Sources consultées

- Documentation officielle Pico SDK 2.3.1 : https://www.raspberrypi.com/documentation/pico-sdk/
- Notes SDK 2.3.1 : https://github.com/raspberrypi/pico-sdk/releases/tag/2.3.1
- Notes picotool 2.3.1 : https://github.com/raspberrypi/picotool/releases/tag/2.3.1
- Guide de construction picotool, notamment `picotool_DIR` : https://github.com/raspberrypi/picotool/blob/master/BUILDING.md
- Exemple officiel OTA/TBYB/A-B RP2350 : https://github.com/raspberrypi/pico-examples/blob/master/pico_w/wifi/ota_update/README.md
- Source de l'exemple OTA officiel : https://github.com/raspberrypi/pico-examples/blob/master/pico_w/wifi/ota_update/picow_ota_update.c
- Support partitions Wi-Fi, PR officielle : https://github.com/raspberrypi/pico-sdk/pull/1969
- Exemple officiel LED Pico W : https://github.com/raspberrypi/pico-examples/blob/master/pico_w/wifi/blink/picow_blink.c
- API `cyw43_arch` : https://github.com/raspberrypi/pico-sdk/blob/master/src/rp2_common/pico_cyw43_arch/include/pico/cyw43_arch.h
- Datasheet/bootrom RP2350, sections partitions, flash update boot, TBYB et translation d'adresses : https://datasheets.raspberrypi.com/rp2350/rp2350-datasheet.pdf
- Implementation bootrom UART RP2350 : https://github.com/raspberrypi/pico-bootrom-rp2350/blob/master/src/nsboot/nsboot_uart_client.S
- Issue picotool/SDK sur l'erreur de version : https://github.com/raspberrypi/pico-sdk/issues/1990

## Limites et blocages restants

- La compilation est validée, mais **aucune validation matérielle n'est implicite**. Les tests UART, HID, watchdog et mise à jour doivent être mesurés sur les deux Raspberry Pi.
- Le bootloader UART du projet reste une implémentation personnalisée. Le bootrom RP2350 possède un UART boot officiel, mais il utilise les lignes QSPI SD2/SD3 et non le câblage GPIO0/GPIO1 existant ; il n'est donc pas compatible avec la contrainte matérielle actuelle.
- Le watchdog ne peut pas garantir la récupération de tous les blocages. Une image qui corrompt le bootloader, la table de partitions ou le mécanisme de boot peut encore exiger le mode BOOTSEL physique.
- Le bootloader ne doit pas dépasser 64 Kio avec le plan flash actuel. Il mesure environ 35 Kio après externalisation du firmware CYW43.

## Procédure de flash initial corrigée

Utiliser `./tools/build/flash-initial.sh` lorsque le Pico est en BOOTSEL.

Point critique : le bootloader doit être chargé avec `--ignore-partitions`. Sinon, lorsqu'une table de partitions est déjà présente, picotool route le UF2 `rp2350-arm-s` vers une partition applicative au lieu de l'espace absolu en tête de flash. L'application initiale est volontairement forcée en partition 0 avec `-p 0` afin que la partition active soit connue.
