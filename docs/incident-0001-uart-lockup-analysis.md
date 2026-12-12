# Incident 0001 — analyse post-mortem : perte totale du clavier (12 déc. 2026)

## Résumé

Pendant une session de durcissement UART, le clavier a été totalement perdu
(filaire + sans-fil) pendant environ une heure. Trois causes distinctes se
sont combinées. Deux étaient des régressions introduites ce jour-là, une est
une faiblesse structurelle du système. Toutes sont corrigées ou documentées.

## Cause 1 — pkrecv : rejet des paquets réordonnés (sans-fil mort)

Le durcissement de pkrecv (commit a9348f3) rejetait tout paquet UDP dont le
numéro de séquence n'était pas strictement croissant. En production, les
séquences se désynchronisent (redémarrages du daemon, logique de renvoi) et
le rejet atteignait 100 % des paquets : 1720 paquets rejetés sur 1721 mesurés.
Le clavier sans-fil était mort alors que le daemon émettait correctement.

**Correctif (a7e4cce)** : les rapports clavier/souris sont des états complets
(NKRO bitmap), appliquer un paquet dupliqué ou légèrement en retard est
idempotent et auto-correcteur. Les paquets sont maintenant toujours appliqués,
les compteurs de réordonnancement restent pour le diagnostic.

**Leçon** : un contrôle de cohérence transport ne doit jamais être destructeur
quand la sémantique applicative est idempotente.

## Cause 2 — envoi dupliqué USB+UDP en mode `both` (leds et frappes)

`emit_keyboard_report` envoyait chaque rapport à la fois sur UART (USB) et en
UDP en mode `both`. L'hôte recevait chaque frappe en double. Invisible pour
les lettres (auto-répétition/absorption), mais catastrophe pour les touches
de verrouillage : numlock basculait deux fois par pression — la LED
s'allumait, s'éteignait, revenait de façon incohérente.

**Correctif** : routage USB-prioritaire. Un seul envoi par frappe : filaire
si le lien est sain, sans-fil uniquement en repli (erreur d'écriture UART).
Le filaire reprend la main dès qu'une trame valide arrive. Pas de sondage
périodique : la détection de panne est événementielle.

## Cause 3 — faiblesse structurelle : désynchronisation de baud

Le daemon négocie 2 Mbaud au démarrage, sans vérifier l'acquittement, puis ne
renégocie jamais. Si le Pico redémarre pour quelque raison que ce soit
(watchdog, reset, coupure), il revient à 115200 bauds pendant que le daemon
reste à 2 Mbaud : désynchronisation permanente jusqu'au redémarrage du
daemon. C'est la cause du « ça marche, ça ne marche plus ».

**Non corrigé** — correctif conçu mais non déployé : la renégociation
automatique par le daemon quand le Pico ne répond plus. À implémenter avec
précaution (voir ci-dessous).

## Cause aggravante — méthodologie de test défaillante

Le test de reproduction du wedge UART utilisait `sudo /tmp/uart_spam &` suivi
de `kill -9 $!`. Le PID capturé était celui du wrapper `sudo`, pas du
spammer : le processus enfant root a survécu et floodé l'UART à 2 Mbaud
pendant 20 minutes. Toutes les mesures de « wedge persistant » étaient
contaminées par ce zombie, conduisant à des conclusions fausses (firmware
auto-recovery développé contre un problème peut-être inexistant, lui-même
source d'instabilité).

**Leçons** :
- vérifier la mort des processus par PID réel (`pgrep -x`), jamais par supposition
- ne jamais tester sur le système en production — le clavier de l'utilisateur
  dépend de cette machine
- le firmware auto-recovery et le heartbeat daemon ont été retirés ; le
  système est revenu à l'état stable validé

## État actuel (validé empiriquement par l'utilisateur)

- mode `both` : USB prioritaire, un seul envoi, fallback sans-fil sur panne
- LEDs caps/num/scroll : une requête au démarrage du daemon
  (PK_MSG_HID_LED_QUERY — le Pico répond avec le dernier état poussé par
  l'hôte USB), puis synchronisation événementielle à chaque changement
- pkrecv tolérant aux duplications de séquence
- aucun heartbeat, aucune auto-récupération firmware

## Reste à faire (avec précaution, hors production)

1. Renégociation de baud par le daemon sur perte de réponses du Pico
   (cause 3) — à tester sur banc, pas en production
2. Le « wedge UART » original n'a jamais été reproduit proprement ; son
   existence même est incertaine après la découverte du spammer zombie
