# Phase 0004 — architecture multi-PC / multi-transport

## Décision architecturale définitive (recadrage)

**Pico 2 W = pont USB HID physique uniquement.** Réception des rapports
HID par UART, émission USB HID vers le PC (NKRO, souris, consumer
control), retour d'état LED, bootloader A/B, diagnostics. Aucune
opération réseau : les transports natifs du pico (UDP wi-fi 0004-D,
bluetooth 0004-E, USB/IP 0004-G) sont abandonnés — le wi-fi natif du
CYW43 a produit des gels matériels non rattrapables par le watchdog,
incompatibles avec un clavier de production (cf. phase-0004-progress).

**Zero 2 W = toute l'intelligence.** Capture evdev, routage, multi-PC,
priorités/failover/hystérésis, transports UDP wi-fi, Bluetooth HID et
USB/IP (à développer), interface web, communication UART avec le pico.

## Matrice des fonctionnalités (audit au début de 0004-A)

| Fonctionnalité | État réel |
|---|---|
| Chaîne USB : périphériques → Zero → UART → Pico → HID PC | Validée en production |
| UDP Zero → pkrecv | Validée en production |
| Routage USB prioritaire + fallback UDP (mode both) | Validé (e09d2fc) |
| Sync LED : requête au démarrage + événementielle | Validé (e09d2fc) |
| Raccourcis Pause+0/1/2/3 | Implémentés, validés |
| Hotplug claviers/souris | Implémenté |
| Interface web C (auth, config, flash, logs) | Validée en production |
| Updater UART A/B en C | Validé par flashs réels |
| pkrecv tolérant aux duplicatas | Validé (a7e4cce) |
| UDP depuis le Pico (Wi-Fi RP2350) | Absent |
| Bluetooth HID Zero | Service pkbt implémenté, chemin de données validé sur banc (L2CAP brut, rapports NKRO corrects) ; appairage hôte réel non validé (outillage banc) ; Bluetooth Pico absent |
| USB/IP | Absent |
| Multi-PC / identités persistantes | Absent — en cours dans 0004-A |
| Renégociation UART après reset Pico | Absent — faiblesse documentée (incident-0001) |
| tests/unit, tests/integration, tests/hardware | Répertoires vides — seul test_pk_protocol existe |

## Modèle

### Destinataire (PC)

```
pc {
  id          identifiant persistant unique (config)
  name        nom affichable
  usb_owner   vrai si le chemin USB physique (Pico) mène à ce PC
  endpoints[] transports joignables: udp_zero (host:port), bt_zero,
              usbip…  — tous émis par le zero (transports pico: dead end)
  broadcast   participe à la diffusion en mode multi-PC
}
```

Un transport n'est pas un PC. Un PC peut être joint par plusieurs
transports ; l'identité est configurée explicitement, jamais devinée.

### États de transport

disabled, available, pending, connecting, connected, active, fallback,
degraded, error. Le moteur ne marque jamais « connecté » sur la seule
base d'une écriture locale : l'état reflète des preuves (trames reçues,
acquittements) quand elles existent, sinon « available/best-effort ».

### Moteur de routage (pkrouter)

Entrées : configuration (pcs, endpoints, priorités), santé observée des
transports, mode de routage. Sortie : pour chaque émission, la liste des
cibles effectives (pc, transport) — au plus une par PC, jamais de
doublon logique.

- Mode single : un seul PC actif, sélectionné par config/raccourci/API.
- Mode broadcast : chaque PC marqué broadcast reçoit une copie, via son
  meilleur transport sain.
- Priorité par PC : usb > udp > usbip > bt, sous-ordre configurable.
- Hystérésis au retour du transport prioritaire : délai de stabilité
  configurable (défaut 3 s) avant promotion, transitions atomiques.

### Compatibilité

La configuration pré-0004 (mode wired/wireless/both + udp_target) est
traduite au chargement en un PC unique « default » possédant le chemin
USB et les endpoints UDP, en mode single : comportement strictement
identique, y compris le fallback USB→UDP de e09d2fc.

### Synchronisation HID lors des bascules

Changement de transport ou de PC actif :
1. release/neutralisation sur l'ancien chemin (état complet NKRO = re-émission
   de l'état vide)
2. re-émission de l'état courant sur le nouveau chemin
3. souris relative : jamais rejouée — seuls les boutons sont resynchronisés
4. verrous (caps/num) : pas de re-génération d'événement, état LED resync
   par la prochaine trame host

## Séparation des décisions

Le daemon du Zero est le seul arbitre. Le Pico reste un moteur de
transport piloté : il ne décide jamais du destinataire.
