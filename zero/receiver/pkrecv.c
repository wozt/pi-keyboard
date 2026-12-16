/*
 * pkrecv - pi-keyboard wireless receiver for Linux hosts
 *
 * Listens for pi-keyboard UDP radio packets and injects them into a
 * uinput virtual keyboard. Run on the destination host:
 *     pkrecv [--port 7210]
 * Requires access to /dev/uinput (root or uinput group).
 *
 * packet acceptance policy lives in pkrecv_core.c — relative mouse
 * movements are NOT idempotent and duplicates are never replayed;
 * stale keyboard states are never re-applied over newer ones.
 *
 * sends lightweight acknowledgements (PKA2, at most 1/s per emitter,
 * only while traffic actually flows) so the daemon can tell a proven
 * reception path from a best-effort one. no permanent probe traffic.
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

#include "pkrecv_core.h"
#include "../../common/gamepad/pkgamepad.h"

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

/* HID usage -> Linux key code, minimal generated table shared with daemon */
#include "pk_hid_to_linux.h"

static int create_uinput(const char *name) {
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
    snprintf(us.name, sizeof(us.name), "%s",
             name && name[0] ? name : "pkrecv-input");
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

#define PKRECV_MAX_GAMEPADS 8
struct recv_gamepad { int fd; struct pkgp_report state; };
static struct recv_gamepad gamepads[PKRECV_MAX_GAMEPADS];

static int create_gamepad_uinput(int id) {
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) fd = open("/dev/input/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) return -1;
    static const uint16_t buttons[] = { BTN_SOUTH, BTN_EAST, BTN_WEST, BTN_NORTH,
        BTN_TL, BTN_TR, BTN_TL2, BTN_TR2, BTN_SELECT, BTN_START, BTN_MODE,
        BTN_THUMBL, BTN_THUMBR, BTN_DPAD_UP, BTN_DPAD_DOWN, BTN_DPAD_LEFT, BTN_DPAD_RIGHT };
    static const uint16_t axes[] = { ABS_X, ABS_Y, ABS_RX, ABS_RY, ABS_Z, ABS_RZ };
    ioctl(fd, UI_SET_EVBIT, EV_KEY); ioctl(fd, UI_SET_EVBIT, EV_ABS); ioctl(fd, UI_SET_EVBIT, EV_SYN);
    for (size_t i = 0; i < sizeof(buttons) / sizeof(buttons[0]); i++) ioctl(fd, UI_SET_KEYBIT, buttons[i]);
    for (size_t i = 0; i < sizeof(axes) / sizeof(axes[0]); i++) ioctl(fd, UI_SET_ABSBIT, axes[i]);
    struct uinput_setup us = {0};
    snprintf(us.name, sizeof(us.name), "PK Gamepad %d", id + 1);
    us.id.bustype = BUS_VIRTUAL; us.id.vendor = 0x1209; us.id.product = (uint16_t)(0x0006 + id); us.id.version = 1;
    if (ioctl(fd, UI_DEV_SETUP, &us) < 0) { close(fd); return -1; }
    for (size_t i = 0; i < sizeof(axes) / sizeof(axes[0]); i++) {
        struct uinput_abs_setup abs = { .code = axes[i] };
        abs.absinfo.minimum = i < 4 ? -32767 : 0;
        abs.absinfo.maximum = i < 4 ? 32767 : 65535;
        if (ioctl(fd, UI_ABS_SETUP, &abs) < 0) { close(fd); return -1; }
    }
    if (ioctl(fd, UI_DEV_CREATE) < 0) { close(fd); return -1; }
    return fd;
}

static void apply_gamepad(int id, const uint8_t *wire) {
    if (id < 0 || id >= PKRECV_MAX_GAMEPADS) return;
    struct recv_gamepad *g = &gamepads[id];
    struct pkgp_report next;
    pkgp_decode(&next, wire);
    /* Neutralization is broadcast to every possible logical id during a
     * topology change.  It must release an existing virtual pad, but must
     * not materialize eight phantom controllers on a fresh receiver. */
    if (g->fd < 0 && !next.buttons && !next.lx && !next.ly && !next.rx &&
        !next.ry && !next.lt && !next.rt) return;
    if (g->fd < 0 && (g->fd = create_gamepad_uinput(id)) < 0) { perror("create gamepad uinput"); return; }
    static const uint16_t buttons[] = { BTN_SOUTH, BTN_EAST, BTN_WEST, BTN_NORTH,
        BTN_TL, BTN_TR, BTN_TL2, BTN_TR2, BTN_SELECT, BTN_START, BTN_MODE,
        BTN_THUMBL, BTN_THUMBR, BTN_DPAD_UP, BTN_DPAD_DOWN, BTN_DPAD_LEFT, BTN_DPAD_RIGHT };
    for (int b = 0; b < (int)(sizeof(buttons) / sizeof(buttons[0])); b++) {
        uint32_t change = g->state.buttons ^ next.buttons;
        if (change & (1u << b)) emit(g->fd, EV_KEY, buttons[b], (next.buttons >> b) & 1);
    }
    const int16_t *old_axes = &g->state.lx, *new_axes = &next.lx;
    static const uint16_t axes[] = { ABS_X, ABS_Y, ABS_RX, ABS_RY, ABS_Z, ABS_RZ };
    for (int a = 0; a < 4; a++) if (old_axes[a] != new_axes[a]) emit(g->fd, EV_ABS, axes[a], new_axes[a]);
    if (g->state.lt != next.lt) emit(g->fd, EV_ABS, ABS_Z, next.lt);
    if (g->state.rt != next.rt) emit(g->fd, EV_ABS, ABS_RZ, next.rt);
    g->state = next;
    emit(g->fd, EV_SYN, SYN_REPORT, 0);
}

static void release_gamepads(void) {
    uint8_t zero[PKGP_REPORT_LEN] = {0};
    for (int i = 0; i < PKRECV_MAX_GAMEPADS; i++) if (gamepads[i].fd >= 0) apply_gamepad(i, zero);
}

/* currently-pressed state as reported by the wire */
static uint8_t cur_mods;
static uint8_t cur_bitmap[16]; /* NKRO bitmap, same layout as the wire */
static uint16_t cur_consumer;
static uint64_t last_packet_us;
static uint64_t last_stats_us;
static uint64_t stat_releases;
static struct pkrecv_core core;

/* device lifetime: the uinput device exists only while the daemon
 * streams this path — created lazily on the first packet and torn
 * down after ~6 s of silence (the daemon's periodic NAME frames keep
 * it alive while the link is solicited). an unsolicited path leaves
 * no zombie device on the desktop */
static char dev_name[64];
static uint64_t last_wire_us;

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

/* wire format: buttons, dx, dy, wheel - deltas are relative.
 * only ever called for packets the core accepted as strictly newer,
 * so a movement is never applied twice and never replayed stale. */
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
    if (ufd < 0) return;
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
    release_gamepads();
}

/* 'PKA2' + emitter + generation + last applied seq — 1/s max, only
 * while traffic actually flows. no background probe. */
#define PKR_ACK_RATE_US 1000000ull
static uint64_t last_ack_us;

static void send_ack(int sfd, const struct sockaddr_in *src,
                     uint32_t emitter, uint32_t generation, uint16_t seq) {
    uint64_t now = now_us();
    if (now - last_ack_us < PKR_ACK_RATE_US) return;
    last_ack_us = now;
    uint8_t pkt[15];
    pkt[0] = 'P'; pkt[1] = 'K'; pkt[2] = 'A'; pkt[3] = '2';
    pkt[4] = (uint8_t)(emitter & 0xff);
    pkt[5] = (uint8_t)((emitter >> 8) & 0xff);
    pkt[6] = (uint8_t)((emitter >> 16) & 0xff);
    pkt[7] = (uint8_t)((emitter >> 24) & 0xff);
    pkt[8] = (uint8_t)(generation & 0xff);
    pkt[9] = (uint8_t)((generation >> 8) & 0xff);
    pkt[10] = (uint8_t)((generation >> 16) & 0xff);
    pkt[11] = (uint8_t)((generation >> 24) & 0xff);
    pkt[12] = (uint8_t)(seq & 0xff);
    pkt[13] = (uint8_t)(seq >> 8);
    sendto(sfd, pkt, 14, MSG_DONTWAIT, (const struct sockaddr *)src, sizeof(*src));
}

int main(int argc, char **argv) {
    int port = 7210;
    const char *bind_addr = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--port") && i + 1 < argc) port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--bind") && i + 1 < argc) bind_addr = argv[++i];
    }
    int ufd = -1;
    for (int i = 0; i < PKRECV_MAX_GAMEPADS; i++) gamepads[i].fd = -1;
    int sfd = socket(AF_INET, SOCK_DGRAM, 0);
    if (sfd < 0) { perror("socket"); return 1; }
    struct sockaddr_in sin = {0};
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)port);
    if (bind_addr && inet_pton(AF_INET, bind_addr, &sin.sin_addr) != 1) {
        fprintf(stderr, "invalid --bind address\n"); return 2;
    }
    if (!bind_addr) sin.sin_addr.s_addr = INADDR_ANY;
    if (bind(sfd, (struct sockaddr *)&sin, sizeof(sin)) < 0) { perror("bind"); return 1; }
    fprintf(stderr, "pkrecv listening %s udp/%d\n", bind_addr ? bind_addr : "any", port);
    pkrecv_core_init(&core);
    last_packet_us = now_us();
    last_stats_us = last_packet_us;
    for (;;) {
        uint8_t buf[64];
        struct timeval tv = { .tv_sec = 0, .tv_usec = 200000 };
        setsockopt(sfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        struct sockaddr_in src = {0};
        socklen_t srclen = sizeof(src);
        ssize_t n = recvfrom(sfd, buf, sizeof(buf), 0, (struct sockaddr *)&src, &srclen);
        uint64_t now = now_us();
        if (n < 0) {
            /* ~6 s of total silence = the path is no longer streamed:
             * tear the device down so an unsolicited path leaves no
             * zombie on the desktop */
            if (ufd >= 0 && now - last_wire_us > 6000000ull) {
                release_all_local(ufd);
                ioctl(ufd, UI_DEV_DESTROY);
                close(ufd);
                ufd = -1;
                for (int i = 0; i < PKRECV_MAX_GAMEPADS; i++)
                    if (gamepads[i].fd >= 0) {
                        ioctl(gamepads[i].fd, UI_DEV_DESTROY);
                        close(gamepads[i].fd);
                        gamepads[i].fd = -1;
                    }
            }
            /* idle watchdog: release keys after 1000 ms of silence */
            bool any_key = cur_mods || cur_consumer || cur_mouse_buttons;
            if (!any_key)
                for (int i = 0; i < 16; i++)
                    if (cur_bitmap[i]) { any_key = true; break; }
            if (any_key && now - last_packet_us > 1000000ull) {
                release_all_local(ufd);
                stat_releases++;
            }
            /* status file for the companion app — counters
             * only, never keystroke data */
            if (now - last_stats_us > 1000000ull) {
                const char *dir = "/run/pi-keyboard-recv";
                mkdir(dir, 0755);
                FILE *sf = fopen("/run/pi-keyboard-recv/status.tmp", "w");
                if (sf) {
                    fprintf(sf, "packets=%llu\nbad=%llu\ngaps=%llu\nreordered=%llu\nduplicates=%llu\n"
                                "watchdog_releases=%llu\nstale=%llu\nsessions=%llu\nemitters=%d\n"
                                "last_packet_age_ms=%llu\nemitter=%08x\ngeneration=%u\n",
                            (unsigned long long)core.packets, (unsigned long long)core.bad,
                            (unsigned long long)core.gaps, (unsigned long long)core.reordered,
                            (unsigned long long)core.duplicates,
                            (unsigned long long)stat_releases, (unsigned long long)core.stale,
                            (unsigned long long)core.sessions,
                            core.em_count,
                            last_packet_us ? (now - last_packet_us) / 1000ull : 0ull,
                            core.last_emitter, core.last_generation);
                    fclose(sf);
                    rename("/run/pi-keyboard-recv/status.tmp", "/run/pi-keyboard-recv/status");
                }
            }
            /* periodic diagnostics, counters only */
            if (now - last_stats_us > 60000000ull) {
                last_stats_us = now;
                fprintf(stderr, "pkrecv stats: packets=%llu bad=%llu gaps=%llu reordered=%llu dup=%llu watchdog_releases=%llu stale=%llu sessions=%llu\n",
                        (unsigned long long)core.packets, (unsigned long long)core.bad,
                        (unsigned long long)core.gaps, (unsigned long long)core.reordered,
                        (unsigned long long)core.duplicates,
                        (unsigned long long)stat_releases, (unsigned long long)core.stale,
                        (unsigned long long)core.sessions);
            }
            continue;
        }
        uint8_t type = 0;
        const uint8_t *payload = NULL;
        size_t payload_len = 0;
        uint32_t emitter = 0, generation = 0;
        uint16_t seq = 0;
        int verdict = pkrecv_process(&core, buf, (size_t)n, &type, &payload, &payload_len,
                                     &emitter, &generation, &seq);
        if (verdict == PKRECV_DROP_BAD || verdict == PKRECV_DROP_STALE ||
            verdict == PKRECV_DROP_DUP)
            continue;
        last_wire_us = now;
        if (type == PKR_TYPE_NAME && payload_len) {
            /* the device takes the "<agg>-<transport>" name carried by
             * the stream — a drift renames by recreate, a fresh name
             * materializes the device even before any input */
            char nm[64];
            size_t nl = payload_len < sizeof(nm) - 1 ? payload_len : sizeof(nm) - 1;
            memcpy(nm, payload, nl); nm[nl] = 0;
            if (ufd >= 0 && strcmp(dev_name, nm)) {
                release_all_local(ufd);
                ioctl(ufd, UI_DEV_DESTROY);
                close(ufd);
                ufd = -1;
            }
            snprintf(dev_name, sizeof(dev_name), "%s", nm);
            if (ufd < 0) ufd = create_uinput(dev_name);
            if (emitter) send_ack(sfd, &src, emitter, generation, seq);
            continue;
        }
        /* input frames only — PROBE/NAME must not hold the release
         * watchdog hostage while the link streams idly */
        last_packet_us = now;
        if (ufd < 0) ufd = create_uinput(dev_name);
        if (verdict == PKRECV_NEW_SESSION) {
            /* recognized restart: the previous HID state is no longer
             * trustworthy — release everything before applying the new
             * session, or keys stay stuck */
            release_all_local(ufd);
        }
        if (emitter) send_ack(sfd, &src, emitter, generation, seq);
        if (type == PKR_TYPE_KEYBOARD && payload_len >= 17) {
            apply_keyboard(ufd, payload[0], payload + 1);
        } else if (type == PKR_TYPE_CONSUMER && payload_len >= 2) {
            uint16_t usage = (uint16_t)(payload[0] | (payload[1] << 8));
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
        } else if (type == PKR_TYPE_MOUSE && payload_len >= 4) {
            apply_mouse(ufd, payload);
        } else if (type == PKR_TYPE_GAMEPAD && payload_len == PKGP_REPORT_LEN + 1) {
            apply_gamepad(payload[0], payload + 1);
        } else if (type == PKR_TYPE_RELEASE_ALL) {
            release_all_local(ufd);
        }
    }
    return 0;
}
