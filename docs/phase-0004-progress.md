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

## 0004-D — udp wi-fi natif du pico (DEAD END — chemin abandonné)

**Verdict (validation matérielle)** : le chemin radio natif du pico a été
poussé jusqu'au bout — association wpa2, client dhcp minimal maison
(discover→offer→request→ack, ip obtenue), tx ethernet/udp construit à la
main sans lwip, datagrammes `PK02` émis — **mais le matériel a montré des
gels profonds non rattrapables** : blocages des deux cœurs sans reset du
watchdog armé (2 s), corrélés systématiquement au trafic wi-fi réel
(join, rx broadcast, rafales tx). Suspect principal : droop
d'alimentation sur les pointes de courant tx du cyw43439 (+5 v injecté
sur vsys), la puce se fige dans un état où le watchdog ne peut plus
tirer le reset. Aucune piste logicielle restante n'expliquait un gel
survivant au watchdog (panics déjà convertis en reboot via
`PICO_PANIC_FUNCTION`, stubs `no_lwip_fail` surchargés, réentrance tx
depuis le callback rx éliminée, vidange d'anneau cadencée).

**Décision** : le pico redevient un pont usb physique pur ; tous les
transports sans-fil (udp, usbip, bluetooth) vivent côté zero. Le code
est conservé et compilé mais rendu inerte au compile-time par
`PK_WIFI_ENABLE 0` dans `pk_wifi.h` : `enabled` reste forcé à 0,
jamais de join/dhcp/rx/tx — le cyw43 ne sert plus qu'à la led (config
éprouvée des mois durant). Remettre le define à 1 réactive le chemin
complet si la question alimentation est un jour traitée.

**Acquis réutilisables de l'expérimentation** : les panics du firmware
redémarrent maintenant proprement (watchdog + étape post-mortem en
scratch), les stubs `no_lwip_fail` du driver sont surchargés
proprement, et `pkflash` sait capturer la fenêtre bootloader (récupération
sans bootsel, utilisée des dizaines de fois pendant la session).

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

**État de validation** : chemin testé de bout en bout sur matériel réel —
association, dhcp (`192.168.2.164` obtenue), émission udp v2 reçue par
pkrecv. Abandonné pour instabilité matérielle (voir verdict ci-dessus).
Daemon redeployé sans le code expérimental, endpoints `udp-pico`
désactivés, `pico_wifi_enabled=0` dans `pkdaemon.conf`.

## Recadrage définitif — pico = pont usb pur (nettoyage complet)

Le code expérimental 0004-D a été **entièrement retiré** du firmware et
du daemon (pas simplement désactivé) :

- **Firmware** : `pk_wifi.c/h` supprimés (join wpa2, client dhcp maison,
  pile ethernet/ipv4/udp, anneau spsc, gestion des destinations,
  génération de session, provisioning ssid/pass). Messages uart
  `PK_MSG_WIFI_CONFIG/CTRL/STATUS`, `PK_MSG_UDP_DESTS`, `PK_MSG_HID_UDP`
  retirés du protocole (identifiants 0x15-0x19 réservés, jamais réutilisés).
  Le cyw43 reste initialisé sous `arch_none` pour la seule led embarquée.
  Diagnostics post-mortem (étape boot/panic en scratch watchdog)
  déplacés dans `GET_STATS`, rc cyw43 exposé dans `GET_STATUS`.
- **Daemon** : backend `udp-pico`, commandes `PICOWIFI/PICOWIFICTRL/
  PICOWIFISTATUS/PCPICOUDP`, push de config/destinations, génération
  attribuée, santé par lien wi-fi — tout retiré. Les clés de conf
  `pcpicoudp` et `pico_wifi_*` sont ignorées silencieusement (migration
  douce des anciennes configurations). Télémétrie pico ajoutée
  (`GET_VERSION`/`GET_STATUS` périodique) pour la carte web.
- **Routeur** : types `PKRT_UDP_PICO`/`PKRT_BT_PICO` supprimés —
  reste usb + udp-zero + usbip + bt-zero, tous émis par le zero.
- **Web** : section wi-fi pico, provisioning et carte udp-pico retirés ;
  nouvelle carte « Pico 2 W — pont USB HID filaire » (uart, firmware,
  uptime, état usb, led). Cache-busting `v=0004r1`.
- **Phases abandonnées** : 0004-D (udp pico), 0004-E (bluetooth pico),
  0004-G (usb/ip pico). **Prochaine étape : 0004-F — usb/ip sur le
  zero 2 w**, jamais sur le pico.

## Build bootloader — cause racine et correctif (13 déc.)

**Erreur exacte** : `ERROR: Could not parse family ID from cyw43-firmware:
cyw43-firmware is not a valid family ID` — émise à l'étape post-build
`picotool partition create` de `pk_bootloader`.

**Cause** : le répertoire `pico/build/` configuré à la main pinait
`PICOTOOL_EXECUTABLE=/usr/bin/picotool` (v2.1.1 système). La famille uf2
`cyw43-firmware` (blob cyw43 en partition flash dédiée) n'est reconnue
que depuis picotool 2.2.0 — le JSON `pico/partition/main.json` et les
UF2 `<target>_wifi_firmware` du SDK l'exigent tous deux. Aucune
régression du code : le chemin canonique `tools/build/build-pico.sh`
épingle picotool 2.3.1 et a toujours fonctionné.

**La partition wifi reste nécessaire** : la led du bootloader dépend du
blob cyw43 (~230 Kio) qui ne tient pas dans l'espace non partitionné
de 64 Kio — `pico_use_wifi_firmware_partition(pk_bootloader)` est
maintenu. Les images firmware embarquent leur blob (self-contained).

**Correctifs** :
- Garde-fou configure-time dans `pico/CMakeLists.txt` : picotool < 2.2.0
  → `FATAL_ERROR` explicite au configure au lieu d'un échec cryptique en
  fin de build. Vérifié : 2.1.1 rejette, 2.3.1 passe.
- `pico/build/` reconfiguré avec picotool 2.3.1 ; `pk_bootloader` et
  tous les artefacts compilent.
- Nouveau job CI `.github/workflows/build.yml` : deps épinglées via
  `install-deps-debian.sh` (SDK 2.3.1 tag, picotool 2.3.1 + sha256),
  `CLEAN_BUILD=1 build-pico.sh`, contrôle explicite des 9 artefacts,
  `picotool info -a` sur les images, build zero + test protocole,
  upload des artefacts. Échec réel si une cible manque.

**Vérifications A/B (statique, hors matériel)** : `picotool info -a`
sur `pk_bootloader_full.uf2` — partition table singleton, hash
vérifié : app-a `0x10000→0x190000`, app-b `0x190000→0x310000` (liée),
wifi-a `0x310000→0x350000` (id `0x776966696669726d`), wifi-b
`0x350000→0x390000` (liée) — disposition inchangée, compatible avec
les appareils déployés et pkflash. Firmware a=1.0 / b=1.4+tbyb.

**Outils** : SDK 2.3.1, picotool 2.3.1, TinyUSB 86ad6e56c,
cyw43-driver 055d642, arm-none-eabi-gcc 14.2.1, cmake 3.31.6,
ninja 1.12.1.

**Reproduction** : `cmake -S pico -B build-x -DPICOTOOL_EXECUTABLE=/usr/bin/picotool`
→ refuse net au configure ; `CLEAN_BUILD=1 ./tools/build/build-pico.sh`
→ build complet (bootloader 71K uf2, wifi firmware 455K uf2, firmwares
264K bin / 527K uf2 chacun).

**Risque restant** : les autres configurations manuelles de build dirs
hors `tools/build/` peuvent encore se tromper d'outils — le garde-fou
couvre picotool; SDK/toolchain restent à la vigilance de l'opérateur.
