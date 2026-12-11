# Validation expérimentale — phase 0001

Date : 2026-12-11. Carte : Raspberry Pi Pico 2 W, RP2350 révision A2, flash 4 Mio, puce `b77e0f083cf7a174`. Hôte UART : Raspberry Pi Zero aarch64 à `192.168.2.62`, `/dev/serial0 -> ttyAMA0`, 115200 bauds.

## Résultats mesurés

### Compilation et artefacts

`./tools/build/verify-build.sh` réussit avec SDK 2.3.1 et picotool 2.3.1. Les artefacts sont générés dans `build/pico/`. `pk_firmware_0001b.uf2` porte `tbyb: not bought` et la version image 1.3.

Ce résultat est une validation logicielle de compilation, pas une validation matérielle à lui seul.

### Flash USB initial et énumération

Après flash initial avec `tools/build/flash-initial.sh`, le Pico s'énumère en USB en `1209:0001` avec :

- fabricant : `pi-keyboard project`
- produit : `pico-keyboard`
- interface : HID boot keyboard

Point critique mesuré : sans `--ignore-partitions`, picotool peut écrire le bootloader dans une partition applicative lorsqu'une table de partitions existe déjà. La procédure corrigée force le bootloader en espace absolu et l'application initiale en partition 0.

### Liaison UART Zero ↔ Pico

Un heartbeat de diagnostic temporaire a produit 12 trames valides en 12 secondes, sans erreur COBS/CRC côté Python. Ce diagnostic a ensuite été retiré du firmware final.

La cause de l'échec initial n'était pas électrique : les réponses `GET_VERSION`, `GET_STATUS`, `GET_CAPABILITIES` et `GET_STATS` renvoyaient une séquence interne au lieu de la séquence de la requête. Après correction, `info` réussit complètement.

Mesure finale :

```text
hello: pi-keyboard-application
version: role application, active_partition 1, baud 115200, version PI-KEYBOARD 0001-B
ping_rtt_ms: 27.856
```

### Mise à jour UART sans coupure d'alimentation

Mise à jour mesurée vers l'image `PI-KEYBOARD 0001-B` version 1.3 :

```text
size=41272 sha256=868a3ff8b1605c98478ef67e93bff06e1c44e3f819fe39d7e8bf89fb392019f2
transfer finished in 4.80s
final version: role application, active_partition 1, version PI-KEYBOARD 0001-B
UART firmware update verified
```

Aucune déconnexion USB ni coupure d'alimentation n'a été nécessaire pour cette mise à jour. Le mécanisme utilise :

1. commande `ENTER_UPDATE` depuis l'application ;
2. écriture d'un bloc de contrôle en flash ;
3. redémarrage logiciel ;
4. passage en bootloader UART ;
5. effacement de la partition inactive ;
6. écriture par chunks de 1024 octets ;
7. vérification SHA-256 ;
8. reboot `FLASH_UPDATE` ;
9. vérification UART de la version applicative finale.

### TBYB et état applicatif

La commande `status` après mise à jour retourne `flags: [1, 1, 1, 1]`, ce qui indique notamment périphérique USB monté, HID prêt, partition active 1 et `explicit_buy` effectué. L'image 0001-B est construite avec `PICO_CRT0_IMAGE_TYPE_TBYB=1` et appelle `rom_explicit_buy` uniquement après un boot `FLASH_UPDATE`.

### Redémarrage logiciel normal

La commande `reboot` a été exécutée sur le build final. Résultat mesuré :

```text
version after normal reboot: role application, active_partition 1, uptime_ms 708, version PI-KEYBOARD 0001-B
```

L'uptime réinitialisé démontre le redémarrage ; le retour applicatif démontre le chaînage normal bootloader → application hors mise à jour.

### Watchdog synthétique

La commande `WATCHDOG_TEST` provoque volontairement une boucle sans rafraîchissement du watchdog. Résultat mesuré après environ 4 secondes :

```text
version after watchdog: role bootloader, uptime_ms 2158, version PI-KEYBOARD-BOOT 0001
```

Le watchdog matériel ramène donc automatiquement le système dans le bootloader UART, sans coupure électrique. Une mise à jour UART effectuée ensuite a restauré l'application en 10,78 s lors du test concerné.

Limitation actuelle : après ce type de watchdog, le système reste volontairement en bootloader en attente d'une action UART. Il ne relance pas encore automatiquement l'application après une temporisation. Le dernier firmware valide est conservé en flash, mais la politique de reprise automatique anti-boucle reste à implémenter/valider.

### LED embarquée

Le code utilise la LED du Pico 2 W via `WL_GPIO0` du CYW43 :

- application active : luminosité faible par modulation logicielle ;
- écriture UART active dans le bootloader : clignotement rapide.

La validation électrique/fonctionnelle du chemin CYW43 est indirectement favorable car l'application et l'UART fonctionnent, mais l'observation visuelle utilisateur reste à confirmer explicitement.

## Limites connues

- Le bootloader actuellement flashé contient les corrections essentielles de séquence, validation SP et flash. Le source contient en plus une commande `REBOOT` bootloader qui n'a pas encore été reflashée en BOOTSEL ; elle n'est pas nécessaire aux mises à jour validées.
- Une corruption du bootloader, de la table de partitions ou du chemin de boot peut encore exiger une récupération BOOTSEL physique.
- Le watchdog ne garantit pas la récupération de tous les blocages possibles.
- Le test HID actuel est synthétique et ne journalise pas les frappes réelles.

## Confirmation visuelle LED et alternance A/B

L'utilisateur a confirmé visuellement la LED faiblement allumée pendant l'exécution applicative, puis le clignotement rapide pendant une mise à jour témoin. Cette mise à jour témoin a également fait passer la partition active de 1 à 0, confirmant l'alternance A/B :

```text
transfer finished in 4.80s
final version: role application, active_partition 0, version PI-KEYBOARD 0001-B
UART firmware update verified
```

## Nom USB et affichage lsusb

Le descripteur USB du périphérique est correctement `iProduct = "pico-keyboard"`, confirmé par `lsusb -v` et par `/sys/bus/usb/devices/*/product`. En revanche, la ligne courte de `lsusb` n'utilise pas ce descripteur : usbutils 018 interroge la hwdb udev (`ID_VENDOR_FROM_DATABASE` / `ID_MODEL_FROM_DATABASE`), alimentée en amont par `usb.ids`, où le couple `1209:0001` est enregistré comme `Generic pid.codes Test PID`.

Solution retenue : règle hwdb locale `/etc/udev/hwdb.d/90-pico-keyboard.hwdb` installée par `tools/host/install-usb-names.sh` sur la machine hôte. Après installation, la ligne courte affiche :

```text
Bus 003 Device 055: ID 1209:0001 pi-keyboard pico-keyboard
```

Le format est le format standard vendeur + produit (comme `Logitech, Inc. M185...`). Cette correction est côté hôte et reproductible ; le couple `1209:0001` reste un identifiant de test pour la phase 0001.
