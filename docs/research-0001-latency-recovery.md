# Recherches phase 0001 — latence et récupération automatique

## Sources consultées

1. ARM PrimeCell UART PL011 Technical Reference Manual (DDI0183G) — https://support.arm.com/documentation/ddi0183/g/I30238
2. RP2350 datasheet, section 12.1 UART — le UART RP2350 est un PL011 r1p5, FIFO 32 octets TX/RX, débit max UARTCLK/16 (~7,8 Mbaud à 125 MHz clk_peri, davantage à 150 MHz)
3. Forums Raspberry Pi, « CM4: Uart maximum baudrate » — https://forums.raspberrypi.com/viewtopic.php?t=338722 : UART0 (ttyAMA0) cadencé à 48 MHz par défaut (`init_uart_clock`), débit maximum = horloge/16
4. Documentation Raspberry Pi config.txt (`init_uart_clock`, défaut 48000000)
5. TinyUSB issue #239 — https://github.com/hathach/tinyusb/issues/239 : bInterval 1 = 1 ms en full-speed, 125 µs seulement en high-speed
6. UltimateHackingKeyboard firmware issue #282 — mesures réelles de polling 1000 Hz clavier
7. USB 2.0 spec §5.7.4 / HID 1.11 : endpoint interrupt IN full-speed, bInterval linéaire 1–255 trames de 1 ms
8. RP2350 bootrom A/B — datasheet section 5.1 : bootrom préfère la version la plus haute d'une paire A/B, TBYB protège contre les images non validées ; exemple officiel pico-examples `ota_update`
9. ticktrace.io RP2350 UART cookbook — table de diviseurs vérifiée pour clk_peri 150 MHz

## Faits retenus

### Débits UART

Les deux extrémités sont des PL011 avec FIFO 32 octets :

| Débit | Zero (UARTCLK 48 MHz) | RP2350 (clk_peri 150 MHz) | Erreur |
|---|---|---|---|
| 460800 | diviseur 6,51 (erreur ~0,2 %) | 20 + 22/64, +0,01 % | OK |
| 921600 | 3,25 → 923077, +0,16 % | 10 + 11/64, +0,01 % | OK |
| 1000000 | 3,0 exact | 9 + 24/64, 0,00 % | exact |
| 2000000 | 1,5 exact | 4 + 44/64, ~0,1 % | quasi exact |

Le choix final dépendra de la fiabilité mesurée sur le câblage réel (fils non torsadés, pas de contrôle de flux).

### Limite physique USB

Le RP2350 est full-speed uniquement : une trame USB = 1 ms, bInterval=1 déjà configuré. Même avec un système parfait, la transmission HID subit 0 à 1 ms d'attente de trame plus le temps de transfert (~50 µs pour 8 octets). La latence totale ajoutée ne peut donc pas être garantie sous 1 ms dans le pire cas ; on mesurera min/moy/médiane/P95/P99/max et on comparera à cette limite.

### Récupération A/B

Le mécanisme TBYB du bootrom empêche de démarrer une image non validée en boot normal, mais ne compte pas les échecs répétés : un firmware validé qui plante après validation peut boucler indéfiniment. Le compteur de tentatives doit être implémenté dans le bootloader, dans le bloc de contrôle en flash (persistant, survit aux resets watchdog et aux coupures).
