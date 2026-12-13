# Incident 0002 — maintien de touche cassé par le timeout HID du Pico

## Symptôme

Maintenir une touche ne produisait qu'un seul caractère sur le PC cible :
l'auto-répétition ne démarrait jamais. Pressions, relâchements et
modificateurs fonctionnaient normalement.

## Cause racine

`pico/firmware/main.c` définissait `PK_HID_TIMEOUT_US = 500 ms` : sans
nouvelle trame HID reçue pendant 500 ms, le firmware neutralisait tous les
rapports — protection historique contre les touches collées.

Or l'architecture est événementielle : le Zero émet un rapport à la
pression, **rien pendant le maintien** (la répétition est générée par l'OS
de l'hôte, pas par le matériel), un rapport au relâchement. Toute touche
maintenue plus de 500 ms était donc relâchée artificiellement par le Pico.

## Correctif : maintien illimité + synchronisation explicite

### Firmware (`pico/firmware/main.c`)

- Timeout de maintien **supprimé** : l'absence de trafic UART n'est
  jamais une instruction de relâchement. Un état HID valide reste stable
  indéfiniment.
- `PK_MSG_HID_RELEASE_ALL` (0x16) : libération générale explicite.
- `PK_MSG_HID_SYNC_REQUEST` (0x15) émis par le Pico :
  - au boot, toutes les 1 s jusqu'à la première trame valide reçue ;
  - à la remontée USB (`tud_mount_cb`) — l'hôte repart d'un état vierge ;
  - à la reprise du lien UART après un silence > 10 s
    (`PK_LINK_GAP_US`) — le daemon sonde le statut toutes les 5 s, un tel
    silence signifie donc une vraie coupure.
- Une trame corrompue n'atteint jamais `handle_frame`, elle ne peut pas
  prolonger la fenêtre de silence.

### Daemon (`zero/daemon/pkdaemon.c`)

- **Compteurs de pression par usage** dans `agg_rt` (`key_counts`,
  `mod_counts`, `btn_counts`) : deux claviers tenant la même touche la
  gardent enfoncée tant que l'un la tient. Une répétition (`value=2`) sur
  un compteur nul resynchronise l'état — la répétition prouve que la
  touche est tenue.
- **État tenu par périphérique** (`input_dev.held*`) : à la déconnexion
  d'un clavier, seule sa contribution est retirée — plus de
  `release_all()` global.
- **`EVIOCGKEY` au grab** : après un redémarrage du daemon, les touches
  physiquement maintenues sont resemées dans les agrégateurs une fois le
  moteur compilé (`held_pending`).
- **`engine_sync()`** : réémet l'état complet sur tous les endpoints —
  réponse à `SYNC_REQUEST`, après renégociation UART, et quand la
  topologie des sorties change.
- `release_all()` émet en plus la trame `PK_MSG_HID_RELEASE_ALL`.
- Commandes socket `RELEASEALL` (libération volontaire) et `RESYNC`
  (repousse l'état complet), exposées via `/api/pc-cmd` et deux boutons
  dans l'onglet Administration.

### Limite documentée

Si la liaison UART est définitivement perdue pendant qu'une touche est
enfoncée, le Pico ne peut pas connaître son relâchement physique : la
touche reste logiquement pressée côté PC jusqu'à la reconnexion
(resynchronisation) ou une commande `RELEASEALL`. C'est le prix du
maintien illimité — les boutons admin couvrent la récupération manuelle.

## Vérifié en production

- Maintien injecté 6 s : 1 rapport à la pression, 0 pendant le maintien
  (avant : relâchement à 500 ms), 1 au relâchement.
- Auto-répétition confirmée sur le PC réel.
- Flash A/B via `pkweb-firmware-update.sh`, image `PI-KEYBOARD 0001-B`.
