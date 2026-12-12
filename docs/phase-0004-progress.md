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

## 0004-C — Bluetooth HID Zero — validé sur matériel réel (commits `eb96c66`+)

Tests réels sur PC Debian 13 (adaptateur USB TP-Link, BlueZ 5.82) :

| Élément | Résultat |
|---|---|
| Découverte depuis le PC | ✅ pi-keyboard visible en BR/EDR |
| Appairage | ✅ Pairing successful, Bonded |
| Enregistrement SDP | ✅ Human Interface Device 0x1124 publié, structure kvmd |
| Connexion HID | ✅ canaux contrôle+interruption |
| Périphériques input Linux | ✅ "pi-keyboard Keyboard" + "pi-keyboard Mouse" créés par l'hôte |
| Événements clavier | ✅ 12/12 événements Shift reçus (injection uinput, broadcast multi-PC) |
| Événements souris | ✅ 215 événements relatifs reçus |
| Reconnexion après disconnect | ✅ quelques secondes de renégociation |
| Pause+B | câblé (même machinerie que les raccourcis modes validés en production) ; combo spécifique non testé au clavier |
| LED reverse | câblé, non validé en conditions réelles |
| Descripteur HID | un octet nul terminal ajouté par la chaîne bluez — warning kernel "unknown main item tag" cosmétique, sans effet sur les événements |

Correction méthodologique majeure : la prétendue « coexistence radio » était
une erreur de test — la découverte bluez appartient au client et s'arrête
dès que bluetoothctl quitte. Avec une session maintenue, la découverte est
fiable à 100 %.

Points de robustesse restant à traiter (documentés, non bloquants) :

- filtrage des hôtes par bdaddr appairé sur les listeners L2CAP
- connexions incomplètes (ctrl sans intr) à purger par timeout
- re-enregistrement du profil si bluetoothd redémarre pendant que pkbt tourne

## Interface web — déployée et vérifiée (correctif majeur)

Cause de l'interface obsolète : les statiques installés dans
`/usr/local/share/pi-keyboard/web` n'étaient pas rafraîchis lors des commits —
le dépôt était à jour, l'installation non. Correctif : redéploiement complet,
cache-busting `?v=`, vérification md5 du `/app.js` servi (identique au dépôt),
validation visuelle navigateur des onglets Tableau de bord et PC & Routage
avec données réelles (état Bluetooth live : hôte connecté `proven`).

## Compagnon GTK — validé sur le PC

Lancé en utilisateur normal (pas root) : statut pkrecv réel (service actif,
paquets reçus, émetteur/génération v2 suivis, trous/réordonnés/obsolètes),
contrôles service, accès interface web. Capture d'écran de validation dans
l'historique de session.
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
