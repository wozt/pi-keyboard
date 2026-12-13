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
   [note 0004 : les transports natifs du pico ont été abandonnés —
   dead end matériel, voir phase-0004-progress.md]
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

## Validation clavier réel (11/12/2025 soir) — VALIDÉ

- Frappe quotidienne complète à travers la chaîne (message tapé par l'utilisateur).
- Toutes les lettres corrigées (bug ordre de scan Linux vs alphabétique HID).
- Appui long : répétition continue validée (heartbeat 100 ms dans le daemon).
- Multi-appuis : NKRO bitmap 128 touches implémenté de bout en bout
  (descripteur custom, conversion boot protocol dans le firmware pour BIOS).
- LEDs caps/num : chaîne complète validée. PC envoie output report au
  pico-keyboard -> Pico forwarde via UART (PK_MSG_HID_LED) -> daemon écrit
  EV_LED dans le clavier physique. Bug clé : le daemon ouvrait les devices
  en O_RDONLY, les écritures LED échouaient silencieusement (corrigé O_RDWR).
- Arrêt défil / scroll lock : ignoré volontairement. Preuve par evtest que
  le clavier Evision n'émet AUCUN événement pour cette touche (matériel),
  et Linux/Wayland ignore scroll lock même avec un clavier en direct.
- Hotplug validé en architecture (inotify), à tester plus en profondeur.
- Limitation restante : la limite de rollover constatée dépend de la matrice
  du clavier physique branché, pas de notre chaîne (128 usages NKRO).

## DÉCISION DESIGN POUR LA SUITE (à implémenter)

**La touche Pause/Attn (Pause/Break) est la "special key" remplaçant Fn.**
Elle doit être TOTALEMENT bypassée : jamais transmise aux destinataires,
elle sert de touche modificatrice pour les raccourcis système
(Pause+1/2/3 pour les modes, etc.). Le daemon doit l'intercepter comme
modificateur spécial dans le moteur de raccourcis. Linux KEY_PAUSE = 119,
HID usage 0x48. Attention : certains claviers émettent Pause avec une
séquence spéciale (ctrl+numlock historiquement) — à vérifier sur evtest.

## Souris forwardée — VALIDÉ (11/12/2025 nuit)

- Architecture : périphérique composite USB (PAS un hub — un hub ne s'émule
  pas côté device). 3 interfaces HID : clavier NKRO, consumer, souris boot.
- PK_MSG_HID_MOUSE (0x13) : 4 octets buttons/dx/dy/wheel, accumulés par
  tranche de 127 max par rapport.
- Bugs trouvés au diagnostic :
  1. match_cfg par défaut "Evision" rejetait la Logitech -> défaut vide.
  2. vc4-hdmi (CEC) grabée -> exclusion par nom "vc4".
  3. BUG PRINCIPAL : classification is_mouse testait ioctl(EVIOCGBIT)==0
     or l'ioctl retourne le nombre d'octets copiés (>0) -> jamais vrai,
     les souris n'étaient jamais reconnues. Corrigé en >0.
- Diagnostic par instrumentation : compteurs par device dans STATUS
  (inputN=name mouse= ev= rel=), wired_active, mouse_dirty.
- Test automatisé moitié firmware : injection UART directe de trames
  souris -> reçues sur le PC (evtest event30). Puis vraie souris validée.
- Note : souris ET clavier simultanés sur le même canal UART, trames
  indépendantes par type.

## Persistance au boot (11/12/2025 nuit)

- Service systemd pkdaemon.service (zero/daemon/pkdaemon.service,
  install-service.sh) : démarre au boot, redémarre en cas de crash.
- UART enable_uart=1 déjà persistant, pas de console série conflictuelle.
- Le Pico est ALIMENTÉ PAR LE PC : un reboot du Zero ne l'affecte pas.
  Il reste énuméré USB, se remet à forwarder dès que le daemon revient.

## Récupération USB au boot (11/12/2025 nuit)

- Bug : le dongle Logitech (046d:c534) échoue parfois son probe driver au
  boot (error -71 EPROTO, timing d'enumération USB) -> aucun device input.
- Fix : pk-usb-recovery.sh + service oneshot : détecte l'absence de node
  input Logitech malgré le dongle présent, unbind/rebind, 3 essais max.
- VALIDÉ : le hotplug du daemon grabbe automatiquement les devices qui
  apparaissent tardivement (preuve : hotplug grabbed Logitech en live).
- Test reboot #1 : service OK, clavier OK, souris absente (probe fail) ->
  c'est ce bug. Rebind manuel a immédiatement récupéré la souris.

## Test reboot #2 — VALIDÉ COMPLET (11/12/2025 nuit)

Séquence automatique validée après reboot du Zero, zéro intervention :
1. boot -> pkdaemon.service démarre seul (systemd, Restart=always)
2. le dongle Logitech rate encore son probe (bug kernel/timing USB)
3. pk-usb-recovery détecte l'absence, rebind -> "recovered after attempt 1"
4. hotplug inotify du daemon grabbe la souris automatiquement
5. daemon renégocie l'UART avec le Pico (resté alimenté par le PC)
6. chaîne complète clavier+souris fonctionnelle (ev souris=795, rel=488)

-> Le système est désormais COMPLÈTEMENT autonome au reboot.

## Mesure de latence bout-en-bout (11/12/2025 nuit) — VALIDÉ

Méthodologie : segments mesurés séparément (pas de synchro d'horloge
inter-machines), sommés.

- S1 capture Zero (timestamp kernel evdev CLOCK_MONOTONIC -> daemon) :
  min 28us, p50 37us, p95 70us, p99 90us, max 138us (n=2366, fiable)
- S2+S3 transport UART + traitement Pico + livraison USB (horloge unique
  firmware, UART-RX -> completion transfert USB host) : ~1ms typique
- Roundtrip médian 1,4ms, cohérent.
- ESTIMATION BOUT-EN-BOUT MEDIANE : 1,5-2 ms = niveau d'un vrai clavier
  USB. VALIDÉ par l'utilisateur, mesures actives désactivées ensuite.
- Caveats documentés : queues de distribution roundtrip corrompues par
  non-appariement des complétions (artefacts 100ms+ sans signification),
  fw max 20ms non investigué (probablement artefact similaire).
- Instrumentation passive conservée dans STATUS (kernel_evdev percentiles,
  compteurs par device) - zero cout. ACK + polling stats désactivés.

## Touche Pause modificateur spécial — VALIDÉ (12/12/2025)

- KEY_PAUSE (119) totallement intercepté par le daemon, jamais forwardé.
- Raccourcis par défaut : pause+1 = filaire, pause+2 = sans fil, pause+3 =
  simultané. Configurables/persistants (config daemon + socket SET).
- Les chiffres matchent la rangée du haut ET le pavé numérique.
- Le combo supprime la touche trigger + modificateurs (aucune fuite),
  release_all propre à la bascule.
- Vérifié par evtest brut : l'Evision émet bien KEY_PAUSE (press/release/
  repeat) contrairement à scroll lock.
- Validé live : shortcuts=3, mode_switches=2, pas de fuite du trigger.

## Transport sans fil UDP via Zero — VALIDÉ (12/12/2025)

- Chemin : clavier/souris USB -> Zero (daemon) -> WiFi UDP -> PC (pkrecv
  uinput). Le Pico n'est PAS impliqué dans ce chemin.
- pkrecv (zero/receiver/pkrecv.c, compilé /usr/local/bin/pkrecv sur PC) :
  clavier NKRO bitmap diffe, consumer, souris (boutons/dx/dy/molette),
  watchdog release-all apres 1s de silence, seq gap detection.
- Protocole : magic PK01 + type + seq16 + payload. Types: keyboard(17o),
  consumer(2o), release_all, mouse(4o buttons/dx/dy/wheel).
- Bug corrigé : flush_reports gâtait la souris par wired_active() seul,
  en mode wireless jamais émis.
- Config daemon persistée : udp_enabled, udp_target=PC:7210, mode.
- Validé live par l'utilisateur en mode wireless pur : clavier + souris.
- NOTE SECU/limites : pas de chiffrement ni d'auth sur UDP (LAN trusted),
  UDP = pertes possibles, le protocole tolère via etats complets + release
  watchdog. Latence WiFi a mesurer (vs filaire 1.5-2ms).
