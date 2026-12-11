/*
 * pkdaemon - pi-keyboard phase 0001 critical-path daemon
 *
 * Reads key events from the physical keyboard through evdev (exclusive
 * grab), translates them to HID reports and forwards them to the Pico
 * over UART using the pi-keyboard COBS/CRC32 protocol. Written in C,
 * event-driven (epoll), non-blocking UART, no allocation in the hot path.
 *
 * Key privacy: this daemon never logs key values. Diagnostics expose
 * counters and timing only.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>
#include <sched.h>

#include "pk_protocol.h"
#include "pk_keymap.h"

#define PKD_MAX_INPUTS 8
#define PKD_UART_TXBUF 2048
#define PKD_MAX_EVENTS 32
#define PKD_WATCHDOG_KICK_MS 500

struct input_dev {
    int fd;
    char name[256];
};

static struct input_dev inputs[PKD_MAX_INPUTS];
static int input_count;
static int uart_fd = -1;
static int epoll_fd = -1;
static volatile int running = 1;

/* UART TX ring buffer, static memory only */
static uint8_t txbuf[PKD_UART_TXBUF];
static size_t tx_head, tx_tail; /* head=write pos, tail=read pos */
static uint32_t tx_overruns;

/* keyboard state */
static uint8_t mod_state;
static uint8_t key_slots[6];
static uint16_t consumer_state;
static bool kbd_dirty;
static bool consumer_dirty;

/* protocol state */
static uint16_t sequence = 1;
static pk_rx_parser_t parser;

/* statistics (no key data, timing only) */
static uint64_t stat_events;
static uint64_t stat_reports_sent;
static uint64_t stat_uart_bytes;
static uint64_t stat_write_errors;
static uint64_t stat_evdev_to_uart_us_total;
static uint64_t stat_evdev_to_uart_us_max;
static uint64_t stat_completions;
static uint64_t stat_roundtrip_us_total;
static uint64_t stat_roundtrip_us_max;

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

/* ---------- UART ---------- */

static speed_t baud_constant(uint32_t baud) {
    switch (baud) {
        case 115200: return B115200;
        case 460800: return B460800;
        case 921600: return B921600;
        case 1000000: return B1000000;
        case 2000000: return B2000000;
        default: return B115200;
    }
}

static int uart_open(const char *path, uint32_t baud) {
    int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) return -1;
    struct termios tio;
    if (tcgetattr(fd, &tio) != 0) {
        close(fd);
        return -1;
    }
    cfmakeraw(&tio);
    tio.c_cflag |= CLOCAL | CREAD;
    tio.c_cc[VMIN] = 0;
    tio.c_cc[VTIME] = 0;
    speed_t spd = baud_constant(baud);
    cfsetispeed(&tio, spd);
    cfsetospeed(&tio, spd);
    if (tcsetattr(fd, TCSANOW, &tio) != 0) {
        close(fd);
        return -1;
    }
    tcflush(fd, TCIOFLUSH);
    return fd;
}

static int uart_set_baud(int fd, uint32_t baud) {
    struct termios tio;
    if (tcgetattr(fd, &tio) != 0) return -1;
    speed_t spd = baud_constant(baud);
    cfsetispeed(&tio, spd);
    cfsetospeed(&tio, spd);
    return tcsetattr(fd, TCSANOW, &tio);
}

static size_t txbuf_used(void) {
    return (tx_head - tx_tail) % PKD_UART_TXBUF;
}

static size_t txbuf_free(void) {
    return PKD_UART_TXBUF - 1 - txbuf_used();
}

/* queue bytes for transmission; drops on overflow, never blocks */
static void txbuf_queue(const uint8_t *data, size_t len) {
    if (len > txbuf_free()) {
        tx_overruns++;
        return;
    }
    for (size_t i = 0; i < len; i++) {
        txbuf[tx_head] = data[i];
        tx_head = (tx_head + 1) % PKD_UART_TXBUF;
    }
}

/* drain as much as possible without blocking; returns true when empty */
static bool txbuf_drain(void) {
    while (tx_tail != tx_head) {
        uint8_t chunk[256];
        size_t n = 0;
        while (tx_tail != tx_head && n < sizeof(chunk)) {
            chunk[n++] = txbuf[tx_tail];
            tx_tail = (tx_tail + 1) % PKD_UART_TXBUF;
        }
        ssize_t wr = write(uart_fd, chunk, n);
        if (wr < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                /* put back what was not written */
                tx_tail = (tx_tail + PKD_UART_TXBUF - n) % PKD_UART_TXBUF;
                return false;
            }
            stat_write_errors++;
            return false;
        }
        stat_uart_bytes += (uint64_t)wr;
        if ((size_t)wr < n) {
            tx_tail = (tx_tail + PKD_UART_TXBUF - (n - (size_t)wr)) % PKD_UART_TXBUF;
            return false;
        }
    }
    return true;
}

/* ---------- protocol send ---------- */

static void send_frame(uint8_t type, const uint8_t *payload, uint16_t len) {
    uint8_t encoded[PK_MAX_ENCODED_SIZE];
    size_t n = pk_encode_message(type, sequence, payload, len, encoded, sizeof(encoded));
    sequence = (uint16_t)((sequence + 1) & 0xffff);
    if (!sequence) sequence = 1;
    if (n) txbuf_queue(encoded, n);
}

/* ---------- keyboard state -> HID reports ---------- */

static void rebuild_keyboard_report(uint8_t out[8]) {
    out[0] = mod_state;
    out[1] = 0;
    memcpy(out + 2, key_slots, 6);
}

static void push_key(uint8_t hid) {
    for (int i = 0; i < 6; i++) {
        if (key_slots[i] == hid) return;
    }
    for (int i = 0; i < 6; i++) {
        if (key_slots[i] == 0) {
            key_slots[i] = hid;
            return;
        }
    }
    /* 6KRO overflow: phantom state, like a real keyboard; drop extra key */
}

static void release_key(uint8_t hid) {
    for (int i = 0; i < 6; i++) {
        if (key_slots[i] == hid) {
            memmove(&key_slots[i], &key_slots[i + 1], (size_t)(5 - i));
            key_slots[5] = 0;
            return;
        }
    }
}

static void handle_key_event(uint16_t code, int32_t value, uint64_t event_ts_us) {
    uint8_t hid = pk_linux_to_hid(code);
    uint8_t modbit = pk_linux_to_hid_modifier(code);
    uint16_t consumer = pk_linux_to_consumer(code);
    bool pressed = value != 0;

    if (modbit) {
        uint8_t before = mod_state;
        if (pressed) mod_state |= modbit;
        else mod_state &= (uint8_t)~modbit;
        if (before != mod_state) kbd_dirty = true;
    } else if (hid) {
        if (pressed) push_key(hid);
        else release_key(hid);
        kbd_dirty = true;
    } else if (consumer) {
        uint16_t before = consumer_state;
        if (pressed) consumer_state = consumer;
        else if (consumer_state == consumer) consumer_state = 0;
        if (before != consumer_state) consumer_dirty = true;
    }
    (void)event_ts_us;
}

static void flush_reports(void) {
    if (kbd_dirty) {
        uint8_t report[8];
        rebuild_keyboard_report(report);
        send_frame(PK_MSG_HID_REPORT, report, sizeof(report));
        stat_reports_sent++;
        kbd_dirty = false;
    }
    if (consumer_dirty) {
        uint8_t payload[2];
        pk_put_u16le(payload, consumer_state);
        send_frame(PK_MSG_HID_CONSUMER, payload, sizeof(payload));
        stat_reports_sent++;
        consumer_dirty = false;
    }
}

/* release everything, used on exit and on UART loss */
static void release_all(void) {
    mod_state = 0;
    memset(key_slots, 0, sizeof(key_slots));
    consumer_state = 0;
    kbd_dirty = true;
    consumer_dirty = true;
    flush_reports();
}

/* ---------- evdev ---------- */

static bool device_already_open(const char *path) {
    (void)path;
    return false;
}

static int open_keyboard_devices(const char *match_substring) {
    DIR *dir = opendir("/dev/input");
    if (!dir) return -1;
    struct dirent *ent;
    int count = 0;
    while ((ent = readdir(dir)) != NULL && count < PKD_MAX_INPUTS) {
        if (strncmp(ent->d_name, "event", 5) != 0) continue;
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;
        char name[256] = {0};
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) < 0) {
            close(fd);
            continue;
        }
        /* match configured keyboard, skip our own pico-keyboard output device */
        if (strstr(name, "pico-keyboard") != NULL) {
            close(fd);
            continue;
        }
        if (match_substring && !strstr(name, match_substring)) {
            close(fd);
            continue;
        }
        /* must have key events */
        unsigned long evbits[(EV_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {0};
        if (ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0 ||
            !(evbits[EV_KEY / (8 * sizeof(long))] & (1ul << (EV_KEY % (8 * sizeof(long)))))) {
            close(fd);
            continue;
        }
        if (ioctl(fd, EVIOCGRAB, 1) < 0) {
            close(fd);
            continue;
        }
        inputs[count].fd = fd;
        strncpy(inputs[count].name, name, sizeof(inputs[count].name) - 1);
        count++;
    }
    closedir(dir);
    return count;
}

/* ---------- UART RX handling ---------- */

static uint64_t last_hid_send_us;
static bool hid_complete_pending;
static uint64_t hid_roundtrip_us;

static void on_frame(void *context, const pk_frame_t *frame) {
    (void)context;
    if (frame->type == PK_MSG_HID_COMPLETE) {
        stat_completions++;
        uint64_t delta = now_us() - last_hid_send_us;
        stat_roundtrip_us_total += delta;
        if (delta > stat_roundtrip_us_max) stat_roundtrip_us_max = delta;
        hid_roundtrip_us = delta;
        hid_complete_pending = false;
    }
}

static void on_error(void *context, uint8_t error) {
    (void)context;
    (void)error;
}

static void uart_read_available(void) {
    uint8_t buf[512];
    for (;;) {
        ssize_t n = read(uart_fd, buf, sizeof(buf));
        if (n <= 0) break;
        for (ssize_t i = 0; i < n; i++) {
            pk_rx_parser_push(&parser, buf[i]);
        }
        if (n < (ssize_t)sizeof(buf)) break;
    }
}

/* ---------- main ---------- */

static void print_stats(void) {
    fprintf(stderr,
            "pkdaemon stats: events=%llu reports=%llu uart_bytes=%llu overruns=%u write_errors=%llu\n"
            "  evdev_to_uart_us: avg=%llu max=%llu\n"
            "  hid_roundtrip_us: n=%llu avg=%llu max=%llu\n",
            (unsigned long long)stat_events,
            (unsigned long long)stat_reports_sent,
            (unsigned long long)stat_uart_bytes,
            tx_overruns,
            (unsigned long long)stat_write_errors,
            stat_events ? (unsigned long long)(stat_evdev_to_uart_us_total / stat_events) : 0ull,
            (unsigned long long)stat_evdev_to_uart_us_max,
            (unsigned long long)stat_completions,
            stat_completions ? (unsigned long long)(stat_roundtrip_us_total / stat_completions) : 0ull,
            (unsigned long long)stat_roundtrip_us_max);
}

int main(int argc, char **argv) {
    const char *uart_path = "/dev/serial0";
    const char *match = "Evision";
    uint32_t baud = 115200;
    uint32_t target_baud = 0;
    bool realtime = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--uart") && i + 1 < argc) uart_path = argv[++i];
        else if (!strcmp(argv[i], "--match") && i + 1 < argc) match = argv[++i];
        else if (!strcmp(argv[i], "--baud") && i + 1 < argc) baud = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--rt")) realtime = true;
        else if (!strcmp(argv[i], "--help")) {
            printf("usage: pkdaemon [--uart /dev/serial0] [--match Evision] [--baud 115200] [--rt]\n");
            return 0;
        }
    }
    target_baud = baud;

    mlockall(MCL_CURRENT | MCL_FUTURE);
    if (realtime) {
        struct sched_param sp = { .sched_priority = 80 };
        if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0) {
            fprintf(stderr, "warning: SCHED_FIFO unavailable: %s\n", strerror(errno));
        }
    }

    uart_fd = uart_open(uart_path, 115200);
    if (uart_fd < 0) {
        fprintf(stderr, "cannot open %s: %s\n", uart_path, strerror(errno));
        return 1;
    }

    input_count = open_keyboard_devices(match);
    if (input_count <= 0) {
        fprintf(stderr, "no keyboard input device matching '%s' found/grabbed\n", match);
        close(uart_fd);
        return 1;
    }
    for (int i = 0; i < input_count; i++) {
        fprintf(stderr, "grabbed: %s\n", inputs[i].name);
    }

    /* negotiate baudrate upward if requested */
    if (target_baud != 115200) {
        uint32_t baud_le = target_baud;
        uint8_t payload[4];
        pk_put_u32le(payload, baud_le);
        send_frame(PK_MSG_SET_BAUD, payload, 4);
        txbuf_drain();
        usleep(30000);
        if (uart_set_baud(uart_fd, target_baud) == 0) {
            tcflush(uart_fd, TCIOFLUSH);
        }
    }

    epoll_fd = epoll_create1(0);
    if (epoll_fd < 0) {
        fprintf(stderr, "epoll_create1: %s\n", strerror(errno));
        return 1;
    }
    struct epoll_event ev;
    for (int i = 0; i < input_count; i++) {
        ev.events = EPOLLIN;
        ev.data.u32 = (uint32_t)(0x100 + i);
        epoll_ctl(epoll_fd, EPOLL_CTL_ADD, inputs[i].fd, &ev);
    }
    ev.events = EPOLLIN;
    ev.data.u32 = 0x200;
    epoll_ctl(epoll_fd, EPOLL_CTL_ADD, uart_fd, &ev);

    pk_rx_parser_init(&parser, on_frame, on_error, NULL);
    fprintf(stderr, "pkdaemon running baud=%u inputs=%d\n", target_baud ? target_baud : 115200, input_count);

    struct epoll_event events[PKD_MAX_EVENTS];
    while (running) {
        int n = epoll_wait(epoll_fd, events, PKD_MAX_EVENTS, 100);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        for (int i = 0; i < n; i++) {
            uint32_t tag = events[i].data.u32;
            if (tag == 0x200) {
                uart_read_available();
                continue;
            }
            int idx = (int)(tag & 0xff);
            if (idx >= input_count) continue;
            struct input_event iev[32];
            for (;;) {
                ssize_t rn = read(inputs[idx].fd, iev, sizeof(iev));
                if (rn < (ssize_t)sizeof(struct input_event)) break;
                int count = (int)(rn / (ssize_t)sizeof(struct input_event));
                for (int e = 0; e < count; e++) {
                    if (iev[e].type == EV_KEY) {
                        uint64_t t0 = now_us();
                        handle_key_event((uint16_t)iev[e].code, iev[e].value, t0);
                        stat_events++;
                        uint64_t t1 = now_us();
                        stat_evdev_to_uart_us_total += t1 - t0;
                        if (t1 - t0 > stat_evdev_to_uart_us_max) stat_evdev_to_uart_us_max = t1 - t0;
                    } else if (iev[e].type == EV_SYN && iev[e].code == SYN_REPORT) {
                        flush_reports();
                    }
                }
            }
        }
        flush_reports();
        bool empty = txbuf_drain();
        if (!empty) {
            /* TX backlog: poll again quickly; epoll timeout handles it */
        }
    }

    release_all();
    txbuf_drain();
    usleep(20000);
    print_stats();
    for (int i = 0; i < input_count; i++) {
        ioctl(inputs[i].fd, EVIOCGRAB, 0);
        close(inputs[i].fd);
    }
    close(uart_fd);
    return 0;
}
