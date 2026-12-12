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

## 0004-C finalisation — durcissement bluetooth (validé sur banc réel)

**Sécurité des hôtes** : filtrage par adresse dans `pkbt` — seuls les hôtes
associés dans bluez (Paired) sont acceptés hors fenêtre d'association ;
pendant la fenêtre, l'accueil est explicite. Les deux canaux L2CAP (contrôle
psm 17, interruption psm 19) doivent provenir du même hôte — un hôte
différent est refusé même en reconnexion, aucun remplacement silencieux.
`BT_SECURITY_MEDIUM` (chiffrement) appliqué aux listeners et canaux.

**Connexions incomplètes** : l'état remonté au routeur n'est « connecté » que
lorsque les DEUX canaux sont établis. Un canal seul est une connexion
partielle, purgée après 5 s (validé : journal `connexion partielle expiree`,
jamais de `host_connected` sur canal unique). La perte d'un canal n'abat plus
l'autre immédiatement — fenêtre de rétablissement de 5 s.

**Résilience bluez** : surveillance `NameOwnerChanged` — après un redémarrage
de bluetoothd, réenregistrement automatique de l'agent et du profil, avec
vérification par relecture de l'état powered/connectable (course au
démarrage corrigée — validé : `systemctl restart bluetooth` puis
réenregistrement propre et reconnexion du PC). `AlreadyExists` traité comme
succès.

**Pause+B validé au banc uinput** : injection Pause+B → fenêtre d'association
ouverte (`tests/bench/pk_combo.c`, diag local uniquement).

## 0004-D — udp wi-fi natif du pico (implémenté, flash en attente)

**Architecture** : la pile lwIP+cyw43 vit entièrement sur core1 (variante
arch_poll) — le spi cyw43 bloque jusqu'à ~1 ms par transaction et reste
incompatible avec le chemin critique usb de core0, qui ne fait que pousser
des datagrammes complets dans un anneau spsc sans verrou de 64 slots.

**Routage par trame décidé par le zero** — point clé de conception : le
firmware ne retransmet PAS ce qu'il reçoit pour l'usb. Le daemon envoie des
messages uart dédiés `PK_MSG_HID_UDP [type][slot][rapport]` ; le firmware
paquetise en udp v2 (format exact `PK02` de pkrecv — aucun changement côté
récepteur) et émet vers le seul destinataire désigné par le slot. Zéro
duplication par construction, même en diffusion multi-pc.

**Identité** : émetteur dérivé de l'id unique de la carte rp2350, génération
de session monotone persistée en flash (secteur dédié 0x3e0000, incrémentée
au boot, réécriture seulement sur changement — pas d'usure).

**Daemon** : backend `udp-pico` implémenté ; table de destinations poussée
au pico avec slots déterministes partagés ; santé des endpoints = état réel
du lien wi-fi (interrogé toutes les 2 s, fraicheur 10 s exigée) — pas
d'accusés applicatifs sur ce transport pour l'instant (documenté) ;
commandes `PICOWIFI/PICOWIFICTRL/PICOWIFISTATUS/PCPICOUDP` ; mot de passe
jamais journalisé ni lisible — persistant uniquement dans le flash du pico.

**Web** : section wi-fi pico dans la page réseau (état lien, ip, signal,
compteurs, provisioning, activation) ; carte transport udp pico réelle ;
api `/api/picowifi`. Déployé et vérifié md5 sur le zero (v0004d1).

**État de validation** : firmware COMPILÉ (uf2 produit) mais NON FLASHÉ —
la validation matérielle exige le flashage du pico de production, soumis à
confirmation. Daemon compilé et pré-positionné sur le zero, redémarrage
non effectué (clavier de production). Compagnon gtk : les émetteurs udp
affichent automatiquement le pico (identité distincte) — pas de changement
requis.
