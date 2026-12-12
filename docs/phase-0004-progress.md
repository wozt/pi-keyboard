# Phase 0004 — progression

État au commit `eb96c66` (branche main).

## 0004-A — moteur de routage (commit `10f5181`)

| Élément | État |
|---|---|
| pkrouter : PC/transports, PC unique + diffusion, failover, hystérésis, anti-doublon | Implémenté, testé automatiquement (44/44 x86) |
| Migration automatique config existante | Testée matériellement (production) |
| Neutralisation des anciens transports en bascule | Implémenté |
| API PCLIST/PCADD/PCDEL/PCRENAME/PCSUBPRIO/PCENABLE/PCUDPADD/PCBTADD/PCUSB/PCBROADCAST/ROUTEMODE/PCACTIVE | Implémentée, exercée sur production |

## 0004-B — robustesse UDP + multi-PC + compagnon + web (commit `a5f5dd9`)

| Élément | État |
|---|---|
| Protocole UDP v2 (émetteur + génération monotone persistée), compat v1 | Implémenté, validé end-to-end automatisé |
| pkrecv : noyau testable multi-émetteur, séquences par type, dédup souris (mouvements relatifs non idempotents) | 29/29 tests x86, validé end-to-end |
| Accusés de réception légers + santé endpoint (proven/dégradé) | Implémenté, observé `proven` en production |
| Abstraction backends (USB/UDP implémentés, BT/USBIP explicitement indisponibles) | Implémenté |
| Découverte UDP broadcast | Implémentée |
| Compagnon GTK3 complet (découverte, statut, contrôle service, API HTTP Zero) | Compilé, non déployé sur PC utilisateur |
| Page web « PC & Routage » | Implémentée, syntaxe JS validée |
| Identités persistantes des PC | Basique (nom) — à renforcer |

## 0004-C — Bluetooth HID Zero (commit `eb96c66`)

| Élément | État |
|---|---|
| Service pkbt (profil HID classique composite NKRO+souris+consumer via BlueZ ProfileManager1) | Implémenté |
| Enregistrement SDP (imbrication correcte des descripteurs) | Implémenté, validé |
| Listeners L2CAP propres PSM 17/19 (BlueZ ne lie pas les PSM des profils externes) | Implémenté, validé sur banc |
| Adaptateur Connectable permanent, fenêtres d'association temporisées | Implémenté |
| Backend BT dans pkdaemon + isolation processus | Implémenté |
| **Chemin de données HID end-to-end** (uinput → routage broadcast multi-PC → pkbt → L2CAP → hôte) | **Validé automatiquement sur banc** : 599 octets de rapports NKRO corrects reçus, production USB non perturbée |
| Appairage hôte réel (Linux bluez côté PC) | **Bloqué banc** : découverte bluetoothctl intermittente sur le PC de test alors que hcitool/connexion L2CAP brute fonctionnent ; le chemin HID lui-même est prouvé. À reprendre avec un second adaptateur BT ou investigation bluez PC |
| Pause+B (association) | Intégré daemon+API, BTPAIR fonctionnel ; combo clavier non testé sur banc matériel |
| Pause+N (BT Pico) | Réservé, non implémenté — ne pas déclarer terminé |
| LED reverse via BT | Câblé, non validé en conditions réelles |
| Réception HIDP complète (SET_PROTOCOL etc. d'un vrai hôte) | Répondeur implémenté, non exercé avec un hôte réel |

## Sécurité BT — points de durcissement à prévoir

- Les listeners L2CAP acceptent actuellement toute connexion pendant la
  fenêtre d'association ; hors fenêtre le service reste connectable
  (reconnexion d'hôtes connus). Le filtrage par bdaddr appairé et les
  options BT_SECURITY sont à ajouter avant usage réel.
- Le plugin input de BlueZ est exclu sur le Zero (conflit UUID HID).

## Tests automatisés disponibles

- `tests/unit/test_pkrouter` : 44/44
- `tests/unit/test_pkrecv_core` : 29/29
- Banc uinput (`zero/diagnostics/pk_uinput_kbd`, `pk_uinput_mouse`) — injections automatisées, zéro sollicitation utilisateur
