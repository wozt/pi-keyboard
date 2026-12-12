# Phase 0003 — progression

## Architecture: tout le code natif du projet est en C

Décision définitive (recadrage architectural): aucun Python dans le
projet. Le backend web et l'updater firmware ont été portés en C,
validés sur matériel, puis les composants Python supprimés.

| Composant | Langage | Rôle |
|---|---|---|
| `zero/daemon/pkdaemon.c` | C | capture evdev, routage, raccourcis Pause, UDP, UART |
| `zero/receiver/pkrecv.c` | C | récepteur UDP sur le PC cible (uinput) |
| `zero/updater/pkflash.c` | C | mise à jour firmware Pico par UART (A/B) |
| `zero/web/pkweb.c` | C | serveur HTTP + API JSON + statique |
| `zero/web/static/` | HTML/CSS/JS | frontend (autorisé) |
| `common/protocol/` | C | trames COBS+CRC32 partagées |
| `common/sha256/` | C | hash pour updater et auth web |
| scripts `*.sh` | shell | build/install uniquement |

## Installation (chemins système, plus de hardcodage /home/wozt)

- `/usr/local/bin/pkweb`, `/usr/local/bin/pkflash`,
  `/usr/local/bin/pi-keyboard-flash` (wrapper shell),
  `/usr/local/bin/pkweb-firmware-update` (stop/flash/start daemon)
- `/usr/local/share/pi-keyboard/web/` : fichiers statiques
- `/etc/pi-keyboard/pkdaemon.conf` : configuration persistée
- `/etc/pi-keyboard/web-password` : sha256 du mot de passe admin
  (défaut `changeme` quand absent, changement forcé au premier login)
- build on-device: `bash tools/build/build-zero.sh`
- install: `sudo bash zero/web/install-web.sh` et
  `sudo bash zero/updater/install-updater.sh`

## Interface web — validée sur le Zero (backend C)

- Login page, auth bearer sur **toutes** les routes `/api` (401 sans auth)
- Changement de mot de passe forcé si `changeme` détecté
  (actuel/nouveau/confirmation, déconnexion après changement)
- Dashboard temps réel (2,5 s), modes, raccourcis configurables,
  périphériques, réseau/UDP, maintenance (logs, restart daemon,
  flash firmware Pico avec progression live)
- Tests curl validés contre le daemon réel: login, auth-check, status
  (compteurs réels), config GET/POST, mode, logs, update-status,
  intégrité binaire de l'upload firmware (sha256 sur 200 Ko aléatoires)

## Updater C — validé par 2 flashs réels

- Flash manuel 0001-B → 0001-A, puis flash **via l'interface web**
  retour vers 0001-B, « UART firmware update verified » les deux fois
- Le wrapper arrête pkdaemon pendant le flash et le redémarre après
  (mode=both, inputs=4 retrouvés automatiquement)
- Sécurité A/B préservée: seule la partition inactive est effacée
  (par le bootloader), sha256 vérifié de bout en bout
- Correctif fiabilité UART: erreurs de tramage sur le lien (octets
  parasites) — IGNBRK/IGNPAR, retry x3 par requête (idempotent),
  délai de stabilisation 30 ms entre transactions

## pkrecv — fiabilisé

- Rejet des paquets désordonnés/dupliqués (les rapports NKRO portent
  l'état complet: un paquet ancien ressusciterait des touches)
- Watchdog de libération corrigé: bitmap NKRO complet + boutons souris
  (avant: seul l'octet 0 était surveillé)
- Diagnostics périodiques (compteurs uniquement): paquets, erreurs,
  trous de séquence, réordonnés, libérations watchdog
- Testé: survie aux paquets malformés (fuzz basique)

## Touche Pause/Attn — complète

- pause+1/2/3 modes, pause+0 cycle (configurables, persistés)
- Auto-release après 2 s sans événement (claviers sans release)
- release_all inconditionnel lors des bascules (clavier/consumer/souris)
- Validé live: aucune fuite de touche, mode_switches comptés

## Reste à faire (honest status)

- Tests matériels systématiques de la section 8 du cahier des charges
  (bascule pendant frappe, déconnexion UART/réseau, etc.)
- Wi-Fi natif du Pico 2 W et Bluetooth HID: non commencés
- Les statistiques pkrecv ne s'impriment que pendant les périodes
  creuses (comportement voulu, à documenter pour l'utilisateur)
- Mystère UART-mort-après-pkill: contourné par retries côté updater,
  cause racine firmware non élucidée
