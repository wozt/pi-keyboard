/*
 * pkrecv - pi-keyboard wireless receiver for Linux hosts
 *
 * Listens for pi-keyboard UDP radio packets and injects them into a
 * uinput virtual keyboard. Run on the destination host:
 *     pkrecv [--port 7210]
 * Requires access to /dev/uinput (root or uinput group).
 *
 * Privacy: never logs key values, counters only.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/uinput.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define PKR_TYPE_KEYBOARD 1
#define PKR_TYPE_CONSUMER 2
#define PKR_TYPE_RELEASE_ALL 3
#define PKR_TYPE_MOUSE 4

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

/* HID usage -> Linux key code, minimal generated table shared with daemon */
#include "pk_hid_to_linux.h"

static int create_uinput(void) {
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) fd = open("/dev/input/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) { perror("open uinput"); exit(1); }
    ioctl(fd, UI_SET_EVBIT, EV_KEY);
    ioctl(fd, UI_SET_EVBIT, EV_SYN);
    ioctl(fd, UI_SET_EVBIT, EV_REL);
    ioctl(fd, UI_SET_RELBIT, REL_X);
    ioctl(fd, UI_SET_RELBIT, REL_Y);
    ioctl(fd, UI_SET_RELBIT, REL_WHEEL);
    for (int k = KEY_ESC; k < 248; k++) ioctl(fd, UI_SET_KEYBIT, k);
    /* consumer keys range */
    for (int k = 248; k <= KEY_MAX && k < 0x280; k++) ioctl(fd, UI_SET_KEYBIT, k);
    struct uinput_setup us = {0};
    snprintf(us.name, sizeof(us.name), "pkrecv-input");
    us.id.bustype = BUS_USB;
    us.id.vendor = 0x1209;
    us.id.product = 0x0003;
    us.id.version = 1;
    if (ioctl(fd, UI_DEV_SETUP, &us) < 0) { perror("UI_DEV_SETUP"); exit(1); }
    if (ioctl(fd, UI_DEV_CREATE) < 0) { perror("UI_DEV_CREATE"); exit(1); }
    return fd;
}

static void emit(int fd, uint16_t type, uint16_t code, int32_t val) {
    struct input_event ev = {0};
    ev.type = type;
    ev.code = code;
    ev.value = val;
    if (write(fd, &ev, sizeof(ev)) != sizeof(ev)) perror("write event");
}

/* currently-pressed state as reported by the wire */
static uint8_t cur_mods;
static uint8_t cur_bitmap[16]; /* NKRO bitmap, same layout as the wire */
static uint16_t cur_consumer;
static uint64_t last_packet_us;
static uint64_t last_stats_us;
static uint16_t last_seq;
static uint64_t stat_packets, stat_bad, stat_gaps, stat_reorder, stat_releases;
static uint64_t stat_stale, stat_generations;
static uint32_t last_emitter, last_generation;

static const uint8_t mod_linux[8] = {
    KEY_LEFTCTRL, KEY_LEFTSHIFT, KEY_LEFTALT, KEY_LEFTMETA,
    KEY_RIGHTCTRL, KEY_RIGHTSHIFT, KEY_RIGHTALT, KEY_RIGHTMETA
};

/* apply a full NKRO keyboard report diffed against current state */
static void apply_keyboard(int ufd, uint8_t mods, const uint8_t bitmap[16]) {
    for (int b = 0; b < 8; b++) {
        bool was = (cur_mods >> b) & 1, is = (mods >> b) & 1;
        if (was != is) emit(ufd, EV_KEY, mod_linux[b], is ? 1 : 0);
    }
    for (int u = 0; u < 128; u++) {
        bool was = (cur_bitmap[u >> 3] >> (u & 7)) & 1;
        bool is = (bitmap[u >> 3] >> (u & 7)) & 1;
        if (was == is) continue;
        uint16_t lc = pk_hid_to_linux((uint8_t)u);
        if (lc) emit(ufd, EV_KEY, lc, is ? 1 : 0);
    }
    cur_mods = mods;
    memcpy(cur_bitmap, bitmap, 16);
    emit(ufd, EV_SYN, SYN_REPORT, 0);
}

/* consumer usage -> linux keycode minimal mapping */
static uint16_t consumer_to_linux(uint16_t usage) {
    switch (usage) {
        case 0x00e9: return KEY_VOLUMEUP;
        case 0x00ea: return KEY_VOLUMEDOWN;
        case 0x00e2: return KEY_MUTE;
        case 0x00cd: return KEY_PLAYPAUSE;
        case 0x00b5: return KEY_NEXTSONG;
        case 0x00b6: return KEY_PREVIOUSSONG;
        case 0x00b7: return KEY_STOPCD;
        case 0x018a: return KEY_MAIL;
        case 0x0192: return KEY_CALC;
        case 0x0194: return KEY_FILE;
        case 0x0221: return KEY_SEARCH;
        case 0x0223: return KEY_HOMEPAGE;
        case 0x0224: return KEY_BACK;
        case 0x0225: return KEY_FORWARD;
        case 0x0226: return KEY_STOP;
        case 0x0227: return KEY_REFRESH;
        case 0x022a: return KEY_BOOKMARKS;
    }
    return 0;
}

static uint8_t cur_mouse_buttons;
static const uint16_t mouse_btn_linux[5] = {
    BTN_LEFT, BTN_RIGHT, BTN_MIDDLE, BTN_SIDE, BTN_EXTRA
};

/* wire format: buttons, dx, dy, wheel - deltas are relative */
static void apply_mouse(int ufd, const uint8_t *p) {
    uint8_t buttons = p[0];
    int8_t dx = (int8_t)p[1], dy = (int8_t)p[2], wheel = (int8_t)p[3];
    for (int b = 0; b < 5; b++) {
        bool was = (cur_mouse_buttons >> b) & 1, is = (buttons >> b) & 1;
        if (was != is) emit(ufd, EV_KEY, mouse_btn_linux[b], is ? 1 : 0);
    }
    cur_mouse_buttons = buttons;
    if (dx) emit(ufd, EV_REL, REL_X, dx);
    if (dy) emit(ufd, EV_REL, REL_Y, dy);
    if (wheel) emit(ufd, EV_REL, REL_WHEEL, wheel);
    emit(ufd, EV_SYN, SYN_REPORT, 0);
}

static void release_all_local(int ufd) {
    uint8_t empty[16] = {0};
    apply_keyboard(ufd, 0, empty);
    if (cur_mouse_buttons) {
        for (int b = 0; b < 5; b++) {
            if ((cur_mouse_buttons >> b) & 1) emit(ufd, EV_KEY, mouse_btn_linux[b], 0);
        }
        cur_mouse_buttons = 0;
        emit(ufd, EV_SYN, SYN_REPORT, 0);
    }
    if (cur_consumer) {
        uint16_t lc = consumer_to_linux(cur_consumer);
        if (lc) emit(ufd, EV_KEY, lc, 0);
        cur_consumer = 0;
        emit(ufd, EV_SYN, SYN_REPORT, 0);
    }
}

int main(int argc, char **argv) {
    int port = 7210;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--port") && i + 1 < argc) port = atoi(argv[++i]);
    }
    int ufd = create_uinput();
    int sfd = socket(AF_INET, SOCK_DGRAM, 0);
    if (sfd < 0) { perror("socket"); return 1; }
    struct sockaddr_in sin = {0};
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)port);
    sin.sin_addr.s_addr = INADDR_ANY;
    if (bind(sfd, (struct sockaddr *)&sin, sizeof(sin)) < 0) { perror("bind"); return 1; }
    fprintf(stderr, "pkrecv listening udp/%d\n", port);
    last_packet_us = now_us();
    last_stats_us = last_packet_us;
    for (;;) {
        uint8_t buf[64];
        struct timeval tv = { .tv_sec = 0, .tv_usec = 200000 };
        setsockopt(sfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        ssize_t n = recv(sfd, buf, sizeof(buf), 0);
        uint64_t now = now_us();
        if (n < 0) {
            /* idle watchdog: release keys after 1000 ms of silence */
            bool any_key = cur_mods || cur_consumer || cur_mouse_buttons;
            if (!any_key)
                for (int i = 0; i < 16; i++)
                    if (cur_bitmap[i]) { any_key = true; break; }
            if (any_key && now - last_packet_us > 1000000ull) {
                release_all_local(ufd);
                stat_releases++;
            }
            /* fichier de statut pour l'application compagnon — compteurs
             * uniquement, jamais de données de frappe */
            if (now - last_stats_us > 1000000ull) {
                const char *dir = "/run/pi-keyboard-recv";
                mkdir(dir, 0755);
                FILE *sf = fopen("/run/pi-keyboard-recv/status.tmp", "w");
                if (sf) {
                    fprintf(sf, "packets=%llu\nbad=%llu\ngaps=%llu\nreordered=%llu\n"
                                "watchdog_releases=%llu\nstale=%llu\ngenerations=%llu\n"
                                "last_packet_age_ms=%llu\nemitter=%08x\ngeneration=%u\n",
                            (unsigned long long)stat_packets, (unsigned long long)stat_bad,
                            (unsigned long long)stat_gaps, (unsigned long long)stat_reorder,
                            (unsigned long long)stat_releases, (unsigned long long)stat_stale,
                            (unsigned long long)stat_generations,
                            last_packet_us ? (now - last_packet_us) / 1000ull : 0ull,
                            last_emitter, last_generation);
                    fclose(sf);
                    rename("/run/pi-keyboard-recv/status.tmp", "/run/pi-keyboard-recv/status");
                }
            }
            /* periodic diagnostics, counters only */
            if (now - last_stats_us > 60000000ull) {
                last_stats_us = now;
                fprintf(stderr, "pkrecv stats: packets=%llu bad=%llu gaps=%llu reordered=%llu watchdog_releases=%llu stale=%llu generations=%llu\n",
                        (unsigned long long)stat_packets, (unsigned long long)stat_bad,
                        (unsigned long long)stat_gaps, (unsigned long long)stat_reorder,
                        (unsigned long long)stat_releases, (unsigned long long)stat_stale,
                        (unsigned long long)stat_generations);
            }
            continue;
        }
        /* protocole v1 'PK01': header 7 octets.
         * protocole v2 'PK02': header 15 octets, +emetteur +generation.
         * les paquets d'une génération révolue (avant redémarrage de
         * l'émetteur) sont ignorés — jamais appliqués en aveugle. */
        uint32_t magic = (uint32_t)(buf[0] | (buf[1] << 8) | (buf[2] << 16) | ((uint32_t)buf[3] << 24));
        size_t hdr;
        uint32_t emitter = 0, generation = 0;
        if (magic == 0x31304b50u) hdr = 7;         /* 'PK01' LE */
        else if (magic == 0x32304b50u) hdr = 15;   /* 'PK02' LE */
        else { stat_bad++; continue; }
        if ((size_t)n < hdr) { stat_bad++; continue; }
        uint8_t type = buf[4];
        uint16_t seq = (uint16_t)(buf[5] | (buf[6] << 8));
        if (hdr == 15) {
            if ((size_t)n < hdr + 1) { stat_bad++; continue; }
            emitter = (uint32_t)(buf[7] | (buf[8] << 8) | (buf[9] << 16) | ((uint32_t)buf[10] << 24));
            generation = (uint32_t)(buf[11] | (buf[12] << 8) | (buf[13] << 16) | ((uint32_t)buf[14] << 24));
            if (emitter == last_emitter && generation < last_generation) {
                stat_stale++;
                continue;
            }
            if (emitter != last_emitter || generation != last_generation) {
                /* nouvel emetteur ou redémarrage explicite: reset seq */
                last_emitter = emitter;
                last_generation = generation;
                last_seq = 0;
                stat_generations++;
            }
        }
        stat_packets++;
        last_packet_us = now;
        if (last_seq) {
            int16_t delta = (int16_t)(seq - last_seq);
            /* reordered/duplicate packets are counted but still applied:
               keyboard and mouse reports carry full state, so applying
               them is idempotent and self-correcting, while dropping them
               breaks the link entirely when sequences desynchronise
               (observed in production: 100% false-positive reorder drops) */
            if (delta <= 0) stat_reorder++;
            if (delta > 1) stat_gaps++;
        }
        last_seq = seq;
        if (type == PKR_TYPE_KEYBOARD && (size_t)n >= hdr + 17) {
            apply_keyboard(ufd, buf[hdr], buf + hdr + 1);
        } else if (type == PKR_TYPE_CONSUMER && (size_t)n >= hdr + 2) {
            uint16_t usage = (uint16_t)(buf[hdr] | (buf[hdr + 1] << 8));
            if (cur_consumer) {
                uint16_t lc = consumer_to_linux(cur_consumer);
                if (lc) emit(ufd, EV_KEY, lc, 0);
            }
            cur_consumer = usage;
            if (usage) {
                uint16_t lc = consumer_to_linux(usage);
                if (lc) emit(ufd, EV_KEY, lc, 1);
            }
            emit(ufd, EV_SYN, SYN_REPORT, 0);
        } else if (type == PKR_TYPE_MOUSE && (size_t)n >= hdr + 4) {
            apply_mouse(ufd, buf + hdr);
        } else if (type == PKR_TYPE_RELEASE_ALL) {
            release_all_local(ufd);
        }
    }
    return 0;
}
