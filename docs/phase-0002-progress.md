# État d'avancement phase 0002 (fichier de suivi de session)

## Fait et compilé, PAS ENCORE TESTÉ sur matériel

1. `zero/daemon/pkdaemon.c` v2 : modes wired/wireless/both, bascule immédiate
   avec release_all, raccourcis configurables (ctrl+alt+1/2/3 défaut,
   parse_combo supporte ctrl/shift/alt/meta + lettres/chiffres/f1-f12,
   désactivable), socket de contrôle unix `/run/pi-keyboard/control.sock`
   (fallback /tmp) avec commandes STATUS/SETMODE/GETMODE/SET k=v/GETCONF/PING,
   config persistée `/etc/pi-keyboard/pkdaemon.conf` (fallback ./),
   sortie UDP non bloquante multi-cibles (format radio PK01, port 7210),
   statistiques percentiles (ring 256 échantillons roundtrip).
   COMPILÉ sur le Zero (gcc natif, warnings mineurs seulement).
   Binaire sur le Zero : pi-keyboard/zero/daemon/pkdaemon (compilé avec
   `gcc -O2 -Wall -Wextra -o pkdaemon pkdaemon.c ../../common/protocol/src/pk_protocol.c -I../../common/protocol/include`)
2. `zero/receiver/pkrecv.c` + `pk_hid_to_linux.h` : récepteur UDP → uinput
   pour hôte Linux distant. COMPILÉ sur PC x86. Table reverse générée
   (dédoublonnée, consumer filtré). JAMAIS TESTÉ.
3. Architecture complète dans `docs/phase-0002-architecture.md`.

## Prochaines étapes immédiates (dans l'ordre)

1. rsync dépôt vers Zero (déjà fait une fois), recompiler pkdaemon.
2. Test non-régression filaire : pk_uinput_kbd → pkdaemon → UART → Pico →
   capture PC (avec grab EVIOCGRAB protecteur, méthode éprouvée phase 0001 :
   harnais python sur /dev/input/eventX des 2 interfaces).
   Vérifier : modificateurs, appuis simultanés, répétitions, consumer,
   zéro perte/doublon/touche bloquée.
3. Test udp-zero : lancer pkrecv sur le PC local (uinput), configurer
   pkdaemon mode=both udp_target=192.168.2.x, vérifier injection.
4. Mesure latence bout-en-bout segmentée (déjà instrumentée dans daemon).
5. Ensuite : web UI (zero/web/), puis udp-pico (firmware WiFi core1/lwIP),
   bt-hid (BTstack), usbip (scripts). Firmware : ajouter PK_MSG_SET_OUTPUTS.
6. Validation clavier physique avec l'utilisateur à la fin.

## Pièges connus

- Le clavier physique sur le Zero s'appelle " USB Keyboard" (event2-4) ;
  le match par défaut du daemon est "Evision" qui est sur le PC. Configurer
  match dans pkdaemon.conf ou --match.
- Toujours grabber EVIOCGRAB côté PC pendant les tests d'injection.
- Le daemon v2 release_all émet inconditionnellement sur UART même en mode
  wireless au démarrage : vérifier la logique (mode==MODE_WIRED forcé dans
  release_all pour le cas exit) — à relire.
- compile pkrecv cible : hôte distant Linux quelconque (tester sur le PC
  local d'abord).
