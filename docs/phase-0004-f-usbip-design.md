# 0004-F — USB/IP hybride sur le Zero : étude et architecture

**Date** : 13 déc. 2026 — sous-phase 0004-F1 (inventaire + faisabilité).
**Règle** : le Pico reste un pont USB HID filaire pur ; tout USB/IP vit sur
le Zero 2 W.

---

## 1. État du noyau (mesuré, pas supposé)

Noyau : `6.18.65+rpt-rpi-v8` (Raspberry Pi OS / Debian 13 trixie, aarch64).

| Fonction | Config | État sur le Zero |
|---|---|---|
| `CONFIG_USBIP_CORE` | `=m` | `usbip-core.ko.xz` présent, **chargé** |
| `CONFIG_USBIP_HOST` | `=m` | `usbip-host.ko.xz` présent, **chargé** |
| `CONFIG_USBIP_VHCI_HCD` | `=m` | `usbip-vhci-hcd` — côté PC seulement |
| `CONFIG_USBIP_VUDC` | `=m` | `usbip-vudc.ko.xz` présent, **chargé** → `usbip-vudc.0` actif |
| `CONFIG_USB_LIBCOMPOSITE` | `=m` | chargé → `/sys/kernel/config/usb_gadget/` |
| `CONFIG_USB_F_HID` | `=m` | chargé |
| `CONFIG_USB_CONFIGFS` | `=m` | chargé |
| `CONFIG_USB_GADGETFS` | `=m` | présent (non requis) |
| `CONFIG_USB_DUMMY_HCD` | **non compilé** | absent — **non requis** (VUDC le remplace) |
| `CONFIG_INPUT_UINPUT` | `=m` | chargé (injection pkrecv/pkbt) |
| dwc2 / dwc_otg | `=y` host | l'unique port USB du Zero sert d'hôte — gadget physique impossible |

**Conclusion majeure** : aucune compilation de module noyau nécessaire.
Le noyau rpi stock fournit le chemin complet. Seul le paquet userspace
`usbip` (usbipd + cli, `1:2.0+6.18.65-1+rpt1` dans les dépôts rpi) manque.

## 2. Architecture A — export réel (usbip-host)

```
périph. physique ──unbind usbhid──> usbip-host ──> usbipd:3240 ──> réseau
PC linux : usbip attach -r zero -b 1-1.2  →  vhci_hcd → vrai périph. USB local
```

- `usbip bind -b <busid>` détache le pilote local et passe le périphérique
  sous `usbip-host` ; le PC distant énumère le **vrai périphérique**
  (descripteurs, interfaces, rapports natifs — vibration, LED… tout ce que
  les pilotes Linux du PC gèrent).
- Exclusivité obligatoire : un périphérique bindé n'a plus de pilote local,
  le daemon ne doit plus le lire. Machine à états
  `AVAILABLE → PREPARING → EXPORTED → ATTACHED → RELEASING → AVAILABLE`.
- `usbip unbind` restaure le périphérique local.
- Attachement possible depuis tout PC Linux avec `vhci_hcd` + `usbip`.

## 3. Architecture B — export virtuel (configfs gadget → VUDC → usbip)

```
événements evdev ──> daemon pk ──> /dev/hidgN ──> gadget usb_f_hid
      bindé à usbip-vudc.0 ──> usbipd:3240 ──> réseau
PC linux : usbip attach -r zero -d usbip-vudc.0
      → vhci_hcd → périphérique USB HID réel côté PC
```

**C'est un vrai USB/IP** : le PC voit un périphérique USB standard
énuméré par son propre noyau — pas un flux UDP propriétaire ni un uinput
distant. La part « virtuelle » est côté Zero (configfs + `usb_f_hid`).

Prototype F1 exécuté sur le Zero (résultat : succès) :

```
modprobe usbip-core usbip-host usbip-vudc libcomposite usb_f_hid
# → /sys/class/udc/usbip-vudc.0 + /sys/kernel/config/usb_gadget/
# gadget hid.usb0 (descripteur clavier 6KRO de test) bindé à usbip-vudc.0
# → /dev/hidg0 créé — le gadget est prêt à être exporté par usbipd
```

Points techniques mesurés :

- `usbip-vudc` crée un UDC virtuel par instance (`usbip-vudc.N`) ;
  chaque gadget bindé devient un périphérique exportable distinct —
  c'est ce qui permet les modes composite / séparé / individuel
  (un gadget par présentation, des UDC créés à la demande via
  `usbip vudc -c` ou module param).
- Le gadget n'apparaît **pas** dans `/sys/bus/usb/devices` local : il
  n'existe que pour l'export — conforme au design (le PC distant énumère).
- `/dev/hidgN` est le canal de rapports : écriture = input report vers
  l'hôte, lecture = output report (LED clavier, rumble manette).
- `report_length` = taille du descripteur de rapport d'entrée ;
  plusieurs fonctions `hid.usbN` dans un gadget = interfaces HID
  composites (clavier + souris + consumer dans un seul périphérique).

## 4. Ce que permet chaque mode (section 5 du ticket)

| Présentation | Implémentation |
|---|---|
| A — composite | 1 gadget, 3 fonctions `hid.usb0/1/2` (kbd NKRO + souris + consumer) |
| B — séparé | 2 gadgets sur 2 UDC vudc (kbd[+-consumer] / souris) |
| C — individuel | 3 gadgets sur 3 UDC vudc |
| réel | `usbip bind` du périphérique physique entier (composite inclus — les interfaces d'un même boîtier ne se séparent pas) |

Les descripteurs HID du firmware Pico (NKRO bitmap, souris, consumer)
sont réutilisables tels quels dans `report_desc` — maturité éprouvée.

## 5. Inventaire — identifiants stables

Source : `/sys/bus/usb/devices/<bus>-<port>/` — le `busid` (`1-1.2`) est
l'identifiant stable (topologique, survit aux renumérations `eventX`).
Champs sysfs : `idVendor/idProduct/product/manufacturer`,
`bDeviceClass`, `*:1.0` interfaces + `bInterfaceClass`, `driver` lié,
`authorized`, `devnum` (éphémère — jamais persisté).

Exclure : `usb1` (root hub dwc_otg), `1-1` (hub externe Terminus —
non exportable en réel car ses enfants deviennent orphelins ; listé
« non éligible » avec raison), tout périphérique sans pilote détachable.

État actuel du banc :

| busid | VID:PID | rôle | mode candidat |
|---|---|---|---|
| 1-1.1 | 320f:505b | Evision RGB Keyboard (2 if HID) | virtuel |
| 1-1.2 | 045e:0b12 | Xbox Controller (xpad, if1/2 non bindées) | **réel** (natif complet) ou virtuel |
| 1-1.4 | 046d:c534 | Logitech Nano Receiver (kbd+souris, 2 if) | virtuel ; réel = export du récepteur entier |

## 6. Limites connues d'USB/IP standard

- **Pas de chiffrement ni d'authentification** : port TCP 3240 en clair.
  Restriction nécessaire par hôte (`usbip` n'en a pas nativement →
  règle nftables par IP source, ou écoute loopback + tunnel SSH).
- `usbip attach` côté PC exige root/vhci — compagnon GTK via
  `pkexec`/polkit règle limitée (jamais de shell arbitraire).
- Latence : TCP + schedule USB → attendu > UDP léger. Mesure en F3.
- Reconnexion : `ATTACHED` perdu ≠ périphérique détruit — le gadget vudc
  survit ; côté réel, `bind` persiste tant que `usbipd` vit.

## 7. Séquence d'activation prévue (une fois `usbip` installé)

```
apt install usbip                       # userspace: usbipd + cli
modprobe usbip-core usbip-host usbip-vudc libcomposite usb_f_hid
# virtuel : configfs gadget → UDC usbip-vudc.N → usbipd -D exporte auto
# réel    : usbip bind -b 1-1.2 → usbipd -D
# PC      : modprobe vhci-hcd && usbip attach -r <zero> -d <busid|vudc>
```

Le daemon gérera configfs + bind via whitelist interne (jamais de shell
depuis le web). Retour arrière : `usbip unbind` / suppression du gadget
configfs + `rmmod` — aucun changement persistant noyau.

## 8. Validation F2 — export réel de bout en bout (13 déc.)

Test réel exécuté sur la manette Xbox (`045e:0b12`, périphérique de
test non critique) :

```
zero : apt install usbip && usbipd -D
zero : usbip bind -b 1-1.2          # xpad libéré, usbip-host claim
pc   : usbip attach -r <zero> -b 1-1.2
```

Résultat mesuré côté PC : `Bus 007 Dev 013: ID 045e:0b12`, pilote
**xpad natif**, `js1` + `event258`, `Phys=usb-vhci_hcd.0-1` — vrai
périphérique USB avec toutes les interfaces originales.

Cycle inverse : `usbip detach -p 00` + `usbip unbind -b 1-1.2` →
reset → xpad reclaim → périphérique local restauré. **Rollback natif.**

**Piège identifié — fenêtre post-bind** : après `usbip bind`,
usbip-host effectue un reset ~1,3 s plus tard ; sans attach tenant
le périphérique, la re-énumération retombe sur les pilotes locaux.
Conséquences pour la machine à états :
- `bind` et l'invitation d'attach doivent être coordonnés — l'état
  `EXPORTED` sans `ATTACHED` rapide retombe implicitement en local
  (comportement sûr : jamais de périphérique orphelin exporté).
- Le daemon devra surveiller `driver==usbip-host` + `stub up` dans
  dmesg/udev plutôt que de se fier à `usbip bind` seul.
- `usbip list -r` ne liste un périphérique que pendant qu'il est
  effectivement claimé par usbip-host.

Versionnés : usbip-utils 2.0 des deux côtés (zero rpi 6.18, pc 6.12) —
interopérable sans friction.

## 9. Validation F3 — export virtuel de bout en bout (13 déc.)

**Point d'architecture découvert** : `usbipd` a deux modes —
`-D` (host : périphériques physiques bindés, port 3240) et
`-e` (device : gadgets vudc, **port dédié** ex. `-t 3250`).
Deux instances requises pour un service hybride.

Gadget de test `pkkbd` (1 fonction `hid.usb0`, descripteur NKRO 17 o
byte-pour-byte identique au firmware Pico, `protocol=0`/`subclass=0`,
`report_length=17`, VID:PID `1209:0005`) bindé à `usbip-vudc.0` :

```
pc : usbip --tcp-port 3250 attach -r <zero> -d usbip-vudc.0
   → Bus 007 Dev 017: ID 1209:0005, interfaces usbhid réelles
zero: cat report17.bin > /dev/hidg0   # bitmap bit4 = usage 4 = 'a'
pc : evdev → MSC_SCAN 0x70004 + EV_KEY KEY_A(0x1e) press, autorepeat,
   release — décodage conforme, OS gère la répétition nativement
```

**Le mode virtuel B est prouvé : un vrai périphérique USB HID côté PC,
transporté par USB/IP standard — pas un protocole propriétaire.**

Pièges mesurés (à intégrer dans le daemon) :
- `sh` (dash) n'interprète pas `\xNN` — toujours écrire les rapports en
  binaire via `write()` C, jamais `printf` shell.
- Un `write()` de taille ≠ `report_length` désynchronise la file
  f_hid — toujours émettre exactement `report_length` octets.
- Gadget impossible à débinder (`UDC`) pendant un attach actif —
  ordre obligatoire : `detach` pc → `""` > UDC → modification → rebind.
- `usbip detach` côté pc libère le port ; `usbip unbind` côté zero
  restaure les pilotes locaux (retour arrière propre).
- `usbip-vudc` crée `usbip-vudc.0` par défaut ; des instances
  supplémentaires permettent les modes séparé/individuel.
