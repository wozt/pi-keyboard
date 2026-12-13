# Phase 5 — patchbay USB/HID : modèle et matrice

Étape A du ticket SWE 2 : remplacement du routage « par PC et mode » par un
graphe de connexions périphériques → transports → PC, inspiré de qpwgraph.

## Modèle commun — `common/patchbay/`

Code pur, sans I/O ni allocation (même discipline que `pkrouter`) — testable
hors matériel, partageable entre le daemon, l'API web et les tests.

| Fichier | Contenu |
|---|---|
| `pkcap.h/c` | Enumerations : classes de périphériques (`PKDEV_*`), fonctions HID (`PKFN_*`), transports (`PKT_*`), statuts de support (`PKS_*`). Matrices fonction→transport et classe→transport. `PKT_IS_LOGICAL` / `PKT_IS_RAW`. |
| `pkmodel.h/c` | Graphe : `pkdevice` (identité stable + busid volatile + état observé), `pkfn` (fonction HID `<busid>:<kind>`), `pkpc` (masque de transports), `pklink` (liaison primaire ou `backup`). Validation `pkm_link_validate` → codes `PKL_*` + raison texte pour l'inspecteur web. |

### Règles appliquées par `pkm_link_validate`

1. Source : fonction → transport logique uniquement ; périphérique entier →
   `PKT_USBIP_REAL` uniquement.
2. Matrice : `UNSUPPORTED` → refus (« nécessite usb/ip réel ») ;
   `PLANNED` → refus (« prévu mais non implémenté ») ;
   `EXPERIMENTAL` → accepté avec avertissement (`PKL_OK_EXPERIMENTAL`).
3. Capacité du PC destinataire (`transports_mask`).
4. Exclusivité USB/IP réel : un seul PC attaché ; refus si capture locale ou
   routes logiques actives → `PKL_ERR_CAPTURE_CONFLICT` (bascule confirmée).
5. Anti-doublon logique : une seule liaison **primaire** fn→PC ; les replis
   doivent être marqués `backup`.
6. Stockage : refus tant qu'un volume est monté (`PKL_ERR_STORAGE_BUSY`).
7. Hubs : jamais exportables (`PKL_ERR_HUB`).

### Machine à états USB/IP (`enum pkusbip_state`)

`AVAILABLE → PREPARING → EXPORTED → ATTACHED → RELEASING → AVAILABLE`,
plus `DISCONNECTED`, `ERROR`, `RECOVERING` — portée par `pkdevice.usbip_state`,
pilotée par le daemon (Étape E).

## Plan de migration (non destructif)

La config actuelle (`pkdaemon.conf` : mode, endpoints UDP par PC, prio,
raccourcis) est importée au démarrage du daemon en liaisons `pklink` :

| Ancien réglage | Devient |
|---|---|
| `mode wired` + `udp_ip:N` | fn clavier/souris/consumer → `usb-pico` → PC par défaut (primaire) + fn → `udp-zero` → PC N (`backup` ou primaire selon mode) |
| `mode wireless` | fn → `udp-zero` → PC (primaire) |
| `mode both` | deux liaisons primaires… `usb-pico` et `udp-zero` vers le **même** PC : fusion en une liaison primaire + repli, sauf si les endpoints désignent des PC distincts (diffusion légitime) |
| `pcs[]` | `pkpc` avec `transports_mask` déduit des services détectés |
| Raccourcis Pause+N | `pkr_mode`/profils : bascule atomique primaire↔repli, inchangés |

Le comportement initial après migration = profil actuel, sans régression du
chemin filaire. Les anciens endpoints de l'API (`/api/mode`, `/api/pcs`)
restent fonctionnels pendant la transition et s'expriment en termes de
liaisons ; leur suppression est prévue à l'Étape F.

## Tests — `tests/unit/test_pkpatchbay.c`

38 vérifications : acceptations/refus de la matrice, diffusion multi-PC,
exclusivité réel, conflit capture, stockage monté, hub, backup, pc sans
capacité, déconnexion, suppression. Compilation :

    gcc -std=c11 -Wall -Wextra -O2 -Icommon/patchbay \
        tests/unit/test_pkpatchbay.c common/patchbay/pkcap.c \
        common/patchbay/pkmodel.c -o test_pkpatchbay

## Agrégateurs HID — étape B/C

Le modèle contient désormais `pkagg` et `pkagg_input`. Un agrégateur est une
entité distincte, avec un profil (`hid-composite`, `keyboard`, `mouse` ou
`gamepad` futur), des entrées de fonctions HID typées et des sorties vers les
transports logiques. Il ne peut jamais être relié à USB/IP réel.

`pkdaemon` persiste les agrégateurs et leurs liens dans le schéma de
configuration `graph_schema=1`. Le graphe expose deux états sans ambiguïté :

- `legacy-hid` est la projection **runtime** du routeur historique. Les
  fonctions HID capturées y entrent, puis ses sorties correspondent au flux
  réellement exécuté aujourd'hui.
- Les agrégateurs créés dans l'interface sont **déclaratifs** : leurs entrées
  et sorties sont validées et sauvegardées, mais elles ne modifient pas le
  moteur HID de production. Le raccordement des états par source (NKRO,
  boutons souris, déconnexions) reste l'étape D.

Cette séparation évite de présenter une connexion dessinée comme active. Les
anciens modes et raccourcis restent uniquement comme chemin de compatibilité
du daemon pendant la migration.
