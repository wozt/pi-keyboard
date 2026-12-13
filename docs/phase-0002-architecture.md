# Architecture phase 0002

## Vue d'ensemble

```
clavier physique ──evdev──> pkdaemon (Zero, C, epoll)
                              │  1. raccourcis (consommés, jamais transmis)
                              │  2. routage selon mode : filaire / sans fil / simultané
                              ├──filaire──> UART 2Mbaud ──> Pico ──USB HID──> PC
                              ├──udp-zero──────────────UDP/IP──> pkrecv ──uinput──> hôte distant
                              └──(via Pico)──> UART ──> Pico ──WiFi UDP ou BT HID──> destinataire

contrôle : interface web (Zero) <──unix socket──> pkdaemon ; config persistée en fichier
```

## Modes

- `wired` : UART→USB uniquement.
- `wireless` : transport(s) sans fil actifs uniquement (le Pico n'émet pas en USB).
- `both` : filaire + sans fil simultanément.

Bascule immédiate par socket de contrôle ou raccourci. À chaque bascule :
libération de toutes les touches sur toutes les sorties avant activation du
nouveau routage (évite les touches bloquées).

## Transports sans fil (activables indépendamment)

| transport | chemin | destinataire | statut |
|---|---|---|---|
| `udp-zero` | daemon → UDP direct | `pkrecv` (uinput) sur hôte Linux | implémenté en premier |
| `udp-pico` | daemon → UART → Pico core1/CYW43/lwIP → UDP | `pkrecv` | ~~ensuite~~ abandonné (dead end, cf. phase-0004) |
| `bt-hid`   | daemon → UART → Pico BTstack HID device | hôte Bluetooth natif | ~~ensuite~~ remplacé par bt-hid zero |
| `usbip`    | export USB/IP côté PC hôte du Pico | hôte distant usbip-vhci | scripts + doc |

Contrainte absolue : aucun transport sans fil ne doit ralentir le chemin
filaire. Les envois UDP du daemon sont non bloquants (SOCK_DGRAM + O_NONBLOCK,
drop compté). Sur le Pico, le WiFi/BT tourne sur core1 ; core0 garde UART+USB.

## Protocole radio (UDP, ports 7210)

paquet binaire : magic 'PK01' (2) | type (1) | seq (2 LE) | payload
- type 1 = rapport clavier (8 octets identiques au rapport HID boot)
- type 2 = rapport consumer (2 octets LE)
- type 3 = tout relâcher
Perte de paquet => état incohérent possible : le daemon envoie l'état complet
à chaque événement (idempotent), et pkrecv applique le dernier état reçu.
Watchdog côté récepteur : si silence > 1000 ms avec touches actives, tout relâcher.

## Protocole UART étendu (daemon → Pico)

Nouvelles trames : PK_MSG_SET_OUTPUTS (bitmap usb/wifi/bt + IP/port cible),
PK_MSG_GET_OUTPUTS. Les rapports HID restent les mêmes ; le Pico les route
selon ses sorties actives.

## Raccourcis

Format config : liste de combinaisons `MOD+MOD+KEY` -> action
(`mode-wired`, `mode-wireless`, `mode-both`, `mode-cycle`, `none`).
Défaut : CTRL+ALT+1/2/3/0. Détection dans le daemon avant routage ; la
combinaison et ses relâchements ne sont jamais transmis. Persisté dans
`/etc/pi-keyboard/config.ini`. Désactivable (`none`).

## Interface web

Service Python léger (`zero/web/`) sur le Zero, port 8080, sans framework
lourd (http.server) : aucune dépendance, hors chemin critique.
Communique avec pkdaemon par socket unix `/run/pi-keyboard/control.sock`.
Fonctions : mode actif, changement de mode, config raccourcis, état
connexions, versions (daemon, protocole, firmware Pico via trame GET_VERSION),
déclenchement mise à jour Pico UART avec progression, statistiques de latence
et erreurs. Jamais de contenu de frappes : uniquement compteurs/timing.

## Mesure de latence bout-en-bout

Horloges Zero/PC non synchronisées au µs : la mesure honnête segmente :
1. evdev (timestamp noyau) → émission UART (daemon, déjà instrumenté)
2. UART → fin de transaction USB (compteur firmware, déjà mesuré)
3. HID_COMPLETE aller-retour (daemon)
Segment PC (fin IN → événement input) borné par la nature interrupt-IN
(transfert déjà complété à la réception) ; documenté, non mesurable sans
matériel externe. Validation complémentaire : test uinput de bout en bout
avec capture PC et comparaison des séquences exactes.
