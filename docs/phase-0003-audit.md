# Audit phase 0003 — état des lieux (12/12/2025)

## Terminé et validé matériellement
- Chemin filaire complet clavier NKRO (bitmap 128 usages) + consumer + LEDs
  caps/num (chaîne PC->Pico->UART->daemon->clavier, O_RDWR).
- Souris forwardée filaire (composite USB 3 interfaces HID sur le Pico).
- Hotplug claviers/souris (inotify), filtrage vc4-hdmi/pico-keyboard/pkrecv.
- Persistance boot complète : pkdaemon.service + pk-usb-recovery.service
  (rebind Logitech, validé 2 reboots réels), hotplug reprend les devices tardifs.
- Latence mesurée : médiane bout-en-bout ~1.5-2ms (segments instrumentés).
- Touche Pause interceptée, jamais forwardée, combos pause+1/2/3 (modes),
  digits rangée+pavé, pas de fuite des touches du combo.
- Transport UDP via Zero VALIDÉ en mode wireless pur : clavier+souris,
  pkrecv uinput sur PC (service systemd persistant).
- A/B firmware update par UART, flash lockout corrigé, watchdog actif.

## Partiellement implémenté
- pause+0 cycle : spec demandée, pas encore implémenté (sc_cycle existe
  dans la config mais combo vide par défaut).
- Raccourcis : pas d'activation/désactivation individuelle par raccourci,
  pas d'actions custom au-delà des modes.
- Edge cases Pause : pas de gestion des claviers sans événement release,
  séquences spéciales non traitées (aucune observée sur l'Evision).
- Modes : la bascule existe, release_all sur changement de mode,
  mais wireless ne libère pas explicitement la sortie filaire et inversement
  (release_all couvre les deux, à vérifier).
- pkrecv : fonctionne, tests automatisés absents, diagnostics réseau sommaires.
- Incohérence doc/code : README probablement en retard sur souris/UDP/Pause.

## Absent
- Interface web (zero/web n'existe pas) — priorité absolue du cahier.
- UDP via Pico WiFi, Bluetooth HID, USB/IP.
- Auth protection des actions admin.
- Update Pico depuis interface web.
- Tests automatisés section 8.

## Contraintes rappelées
Pas de journalisation des frappes, pas de télémétrie, CPU/RAM faibles,
ne pas dégrader le chemin UART/USB, rien déclarer validé sans test réel.
