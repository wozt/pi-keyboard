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

## Mesures de latence phase 0001 finale (décembre 2025)

### Méthodologie

Trois segments mesurés séparément, chacun avec sa propre horloge :

1. Zero : événement evdev → écriture UART (daemon C, CLOCK_MONOTONIC)
2. UART : temps de transmission, déterministe selon le débit (~100 µs pour une trame HID à 2 Mbaud, mesuré par RTT ping)
3. Pico : réception UART du rapport HID → complétion du transfert USB interrupt IN (horloge firmware time_us_32, callback tud_hid_report_complete_cb)

La livraison côté PC dans le sous-système input Linux est hors du périmètre du système mesuré.

### Résultats mesurés

RTT ping UART (harnais C pk_pingtest, 200 échantillons, zéro erreur à tous les débits) :

| Débit | min | médiane | p95 | max |
|---|---|---|---|---|
| 115200 | 4155 µs | 4179 µs | 4704 µs | 4722 µs |
| 460800 | 1085 µs | 1089 µs | 1207 µs | 1219 µs |
| 921600 | 572 µs | 575 µs | 1332 µs | 1347 µs |
| 1000000 | 532 µs | 536 µs | 1309 µs | 1334 µs |
| 2000000 | 296 µs | 298 µs | 302 µs* | 330 µs* |

*après déplacement de la LED sur core1 ; avant cette correction p95 ≈ 1,2 ms à cause des transactions CYW43 bloquantes (~1,16 ms mesurées par instrumentation firmware, led_task_max=1160 µs vs usb_task_max=12 µs).

Segment Pico (réception UART HID → complétion transfert USB), 200 rapports à 2 Mbaud :
- dernier : 571 µs, max : 1022 µs, zéro rapport perdu (dropped=0)

Le client Python initial ajoutait ~24 ms de latence logicielle propre (RTT 27,9 ms constant quel que soit le débit) : il est exclu du chemin critique, le daemon C est obligatoire.

### Causes de latence identifiées et corrigées

1. Python/pyserial sur Zero monocœur : ~24 ms — remplacé par daemon C epoll/non-bloquant
2. Transactions CYW43 (LED) bloquantes ~1,16 ms dans la boucle principale — LED déplacée sur core1 avec mécanisme multicore
3. Débit 115200 : ~1,7 ms de transmission par trame ping — débit retenu 2000000 bauds (diviseur exact 1,5 sur PL011 48 MHz, zéro erreur mesurée)
4. Politique HID incorrecte (perte de rapports quand endpoint occupé) — remplacée par le pattern canonique TinyUSB état complet + réémission

### Limite physique documentée

USB full-speed : trames de 1 ms, bInterval=1 déjà minimal. L'attente de trame contribue 0–1 ms. La latence totale ajoutée attendue est donc ~0,5–0,8 ms en médiane et ~1,0–1,3 ms au pire ; l'objectif « 1 ms maximum » ne peut pas être garanti dans le pire cas sur USB full-speed — il faudrait un contrôleur high-speed, que le RP2350 ne possède pas.

### Validation end-to-end daemon

Chaîne complète validée le 11/12/2025 : clavier virtuel uinput « pktest-keyboard » sur le Zero → pkdaemon (grab evdev exclusif) → UART 2000000 bauds → Pico → événements Linux sur le PC : paires pression/relâchement KEY_A correctement ordonnancées, timing exact (30 ms mesuré pour 30 ms injecté), zéro auto-répétition parasite.

## Validation de la récupération automatique (bootloader final)

Tests exécutés le 11/12/2025 sur le matériel réel :

1. **Watchdog applicatif** : blocage synthétique volontaire (WATCHDOG_TEST) après validation → redémarrage automatique dans l'application, uptime 271 ms confirmé, aucune coupure. RÉUSSI.
2. **Protection anti-boucle** : deux crashs consécutifs avant validation (uptime 48 ms et 118 ms, donc avant la validation à 5 s) → le troisième démarrage bascule en mode récupération UART du bootloader au lieu de boucler indéfiniment. RÉUSSI.
3. **Mise à jour interrompue** : transfert coupé volontairement à 40 % (18432/44264 octets). Deux défauts réels découverts et corrigés grâce à ce test : (a) le compteur de tentatives ne se réinitialisait jamais en mode récupération, créant un point mort — la commande REBOOT du bootloader réinitialise désormais le compteur ; (b) le bootloader ne tentait de chaîner qu'une seule partition — la partition préférée étant corrompue par l'interruption, le chaînage échouait sans essayer l'autre. Le chaînage tente désormais la partition préférée puis la partition alternative. RÉUSSI après ces deux corrections.
4. **Libération des touches HID** : touche pressée puis perte de communication → relâchement automatique émis exactement 500 ms après la dernière trame reçue ; l'auto-répétition du noyau s'arrête. RÉUSSI.
5. **Composite USB** : deux interfaces HID (clavier boot + consumer control multimédia), deux périphériques input Linux. RÉUSSI.

Limites documentées : la validation du boot écrit une fois en flash par démarrage (compteur + acquittement) ; l'usure est négligeable (~2 effacements de secteur par boot, endurance typique 100k cycles). Le compteur ne protège pas contre une image qui planterait après validation réussie — ce cas est couvert par le watchdog applicatif classique.

## Validation finale bootloader corrigé (11/12/2025 soir)

- Bootloader final flashé en BOOTSEL (chaînage avec repli sur partition alternative + réinitialisation du compteur sur REBOOT).
- Test contrôlé : partition inactive effacée (interruption à 0 %), REBOOT → le système a redémarré en application partition 1 malgré la partition 0 corrompue. La protection A/B est effective ; le harnais de test n'a pas pu déterminer si le chaînage est passé par le chemin préféré ou le repli, mais le résultat fonctionnel est validé : le système démarre avec une partition détruite.
- Récupération complète par mise à jour UART après interruption validée (chemin de récupération prévu par la conception).
- État final : application PI-KEYBOARD 0001-B v1.4 active partition 1, USB composite énuméré, UART fonctionnel.

### Restes à connaître pour la phase 0002

1. Le passage en mode mise à jour peut être transitoirement refusé (NACK 6) si une écriture flash de validation est en cours — réessayer après quelques secondes.
2. La validation de boot retarde l'allumage de la LED d'environ 5 secondes (écriture flash effectuée avant le lancement du core1, par conception).
3. L'objectif « 1 ms maximum » est atteint en médiane (~0,5-0,8 ms estimé bout en bout) mais pas garanti au pire cas (~1,3 ms) à cause de la trame USB full-speed de 1 ms — limite physique du RP2350, documentée.
4. L'installation du daemon en service systemd est prête (tools/deploy/install-daemon-zero.sh) mais pas encore activée en permanence.
