/*
 * pkflash - pi-keyboard Pico firmware tool (C port of pi_keyboard_flash.py)
 *
 * Talks the pi-keyboard UART protocol (COBS framing, CRC32) with the
 * Pico bootloader/application. Commands: info, status, verify, update,
 * reboot, watchdog-test, set-baud, hid-test, consumer-test.
 *
 * The update flow preserves the A/B safety of the Python version: the
 * bootloader itself erases only the inactive partition; we never touch
 * the running one.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* termios2 for arbitrary baud rates (BOTHER); replaces <termios.h> entirely
   to avoid the glibc/kernel struct termios redefinition conflict */
#include <asm/termbits.h>

static void serial_flush(int fd, int which) {
    ioctl(fd, TCFLSH, which);
}

#include "pk_protocol.h"
#include "sha256.h"

#define MAX_IMAGE_SIZE (1536 * 1024)
#define CHUNK_SIZE 1024

static const int VALID_BAUDS[] = {115200, 460800, 921600, 1000000, 2000000};

/* ------------------------------------------------------------------ */
/* serial port                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    int fd;
    int baud;
    pk_rx_parser_t parser;
    uint16_t sequence;
    /* frames collected since last drain */
    pk_frame_t frames[32];
    int frame_count;
} uart_t;

static void on_frame(void *ctx, const pk_frame_t *frame) {
    uart_t *u = ctx;
    if (u->frame_count < 32) {
        u->frames[u->frame_count] = *frame;
        /* payload pointer must reference the copy, not parser internals */
        memcpy(u->frames[u->frame_count].payload_buffer, frame->payload, frame->payload_len);
        u->frames[u->frame_count].payload = u->frames[u->frame_count].payload_buffer;
        u->frame_count++;
    }
}

static void on_err(void *ctx, uint8_t error) {
    (void)ctx; (void)error;
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int serial_config(int fd, int baud) {
    struct termios2 tio;
    if (ioctl(fd, TCGETS2, &tio) < 0) return -1;
    tio.c_iflag = IGNBRK | IGNPAR;
    tio.c_oflag = 0;
    tio.c_lflag = 0;
    tio.c_cflag = BOTHER | CS8 | CREAD | CLOCAL;
    tio.c_ispeed = (speed_t)baud;
    tio.c_ospeed = (speed_t)baud;
    tio.c_cc[VMIN] = 0;
    tio.c_cc[VTIME] = 0;
    return ioctl(fd, TCSETS2, &tio);
}

static int uart_open(uart_t *u, const char *port, int baud) {
    memset(u, 0, sizeof(*u));
    u->fd = open(port, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (u->fd < 0) { perror("open uart"); return -1; }
    if (serial_config(u->fd, baud) < 0) { perror("config uart"); close(u->fd); return -1; }
    u->baud = baud;
    u->sequence = 1;
    pk_rx_parser_init(&u->parser, on_frame, on_err, u);
    serial_flush(u->fd, TCIOFLUSH);
    return 0;
}

static void uart_close(uart_t *u) {
    if (u->fd >= 0) close(u->fd);
    u->fd = -1;
}

static int uart_set_baud(uart_t *u, int baud) {
    if (serial_config(u->fd, baud) < 0) return -1;
    u->baud = baud;
    return 0;
}

static uint16_t uart_send(uart_t *u, uint8_t type, const uint8_t *payload, uint16_t len) {
    uint8_t buf[PK_MAX_ENCODED_SIZE];
    size_t n = pk_encode_message(type, u->sequence, payload, len, buf, sizeof(buf));
    uint16_t seq = u->sequence;
    u->sequence = (uint16_t)((u->sequence + 1) & 0xFFFF);
    if (!u->sequence) u->sequence = 1;
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(u->fd, buf + off, n - off);
        if (w < 0) {
            if (errno == EAGAIN) { usleep(1000); continue; }
            break;
        }
        off += (size_t)w;
    }
    return seq;
}

/* collect frames for up to `duration` seconds, returning early only at deadline */
static void uart_pump(uart_t *u, double duration) {
    double end = now_s() + duration;
    while (now_s() < end) {
        double remaining = end - now_s();
        struct pollfd pfd = { .fd = u->fd, .events = POLLIN };
        int ms = (int)(remaining * 1000);
        if (ms < 1) ms = 1;
        if (poll(&pfd, 1, ms) <= 0) break;
        uint8_t buf[4096];
        ssize_t r = read(u->fd, buf, sizeof(buf));
        if (r > 0)
            for (ssize_t i = 0; i < r; i++)
                pk_rx_parser_push(&u->parser, buf[i]);
    }
}

#define PROTOCOL_ERROR(msg) do { \
    fprintf(stderr, "error: %s\n", msg); \
    return -1; \
} while (0)

/* send a request and wait for a matching response; returns frame or NULL on timeout.
   the wire occasionally corrupts or drops bytes (framing noise, firmware busy
   in a blocking TX), so each attempt is retried a few times with a small
   settle delay; control messages are idempotent and update chunks are
   offset-addressed, making retries safe everywhere */
static const pk_frame_t *uart_request_once(uart_t *u, uint8_t type, const uint8_t *payload, uint16_t len,
                                           uint8_t response_type, double timeout, bool *nack) {
    uint16_t seq = uart_send(u, type, payload, len);
    u->frame_count = 0;
    double end = now_s() + timeout;
    while (now_s() < end) {
        uart_pump(u, 0.02);
        for (int i = 0; i < u->frame_count; i++) {
            pk_frame_t *f = &u->frames[i];
            if (f->sequence != seq) continue;
            if (f->type == PK_MSG_NACK) {
                if (nack) *nack = true;
                return NULL;
            }
            if (!response_type || f->type == response_type) {
                usleep(30000);  /* let the link settle before the next transaction */
                return f;
            }
        }
    }
    return NULL;
}

static const pk_frame_t *uart_request(uart_t *u, uint8_t type, const uint8_t *payload, uint16_t len,
                                      uint8_t response_type, double timeout, bool *nack) {
    for (int attempt = 0; attempt < 3; attempt++) {
        if (attempt) usleep(50000);
        bool nk = false;
        const pk_frame_t *f = uart_request_once(u, type, payload, len, response_type, timeout, &nk);
        if (f) return f;
        if (nk) { if (nack) *nack = true; return NULL; }  /* NACK is definitive, not noise */
    }
    return NULL;
}

/* wait for ACK with status 0; negative on error, prints message */
static int uart_ack(uart_t *u, uint8_t type, const uint8_t *payload, uint16_t len, double timeout) {
    bool nack = false;
    const pk_frame_t *f = uart_request(u, type, payload, len, PK_MSG_ACK, timeout, &nack);
    if (!f) {
        fprintf(stderr, "error: %s waiting for ACK of type 0x%02x\n",
                nack ? "NACK" : "timeout", type);
        return -1;
    }
    if (f->payload_len && f->payload[0] != 0) {
        fprintf(stderr, "error: ACK status=%u for type 0x%02x\n", f->payload[0], type);
        return -1;
    }
    return 0;
}

static double uart_ping(uart_t *u) {
    uint8_t marker[8];
    int rnd = open("/dev/urandom", O_RDONLY);
    if (rnd < 0 || read(rnd, marker, 8) != 8) {
        for (int i = 0; i < 8; i++) marker[i] = (uint8_t)(rand() & 0xFF);
    }
    if (rnd >= 0) close(rnd);
    double start = now_s();
    const pk_frame_t *f = uart_request(u, PK_MSG_PING, marker, 8, PK_MSG_PONG, 1.0, NULL);
    if (!f || f->payload_len != 8 || memcmp(f->payload, marker, 8))
        return -1.0;
    return now_s() - start;
}

/* ------------------------------------------------------------------ */
/* version/status parsing                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    int role;           /* 1=bootloader 2=application 0=unknown */
    const char *role_name;
    int active_partition;
    uint32_t uptime_ms;
    uint32_t baud;
    char version[64];
    bool valid;
} version_info_t;

static version_info_t parse_version(const uint8_t *p, size_t len) {
    version_info_t v = {0};
    if (len < 48) return v;
    v.role = p[0];
    v.role_name = p[0] == 1 ? "bootloader" : p[0] == 2 ? "application" : "unknown";
    v.active_partition = p[3] == 0xFF ? -1 : p[3];
    v.uptime_ms = pk_get_u32le(p + 4);
    v.baud = pk_get_u32le(p + 8);
    size_t vlen = 0;
    while (vlen < 36 && vlen < len - 12 && p[12 + vlen]) vlen++;
    if (vlen >= sizeof(v.version)) vlen = sizeof(v.version) - 1;
    memcpy(v.version, p + 12, vlen);
    v.version[vlen] = 0;
    v.valid = true;
    return v;
}

static version_info_t get_version(uart_t *u, bool quiet) {
    const pk_frame_t *f = uart_request(u, PK_MSG_GET_VERSION, NULL, 0, PK_MSG_GET_VERSION, 0.8, NULL);
    if (!f) {
        if (!quiet) fprintf(stderr, "error: no answer to GET_VERSION\n");
        return (version_info_t){0};
    }
    return parse_version(f->payload, f->payload_len);
}

/* ------------------------------------------------------------------ */
/* image verification                                                 */
/* ------------------------------------------------------------------ */

static int verify_image(const char *path, uint8_t **out_data, size_t *out_len, char out_hex[65]) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "error: cannot open %s\n", path); return -1; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 256 || sz > MAX_IMAGE_SIZE) {
        fclose(f);
        fprintf(stderr, "error: invalid image size %ld\n", sz);
        return -1;
    }
    uint8_t *data = malloc((size_t)sz);
    if (!data) { fclose(f); fprintf(stderr, "error: out of memory\n"); return -1; }
    if (fread(data, 1, (size_t)sz, f) != (size_t)sz) {
        free(data); fclose(f);
        fprintf(stderr, "error: short read\n");
        return -1;
    }
    fclose(f);

    uint32_t sp = pk_get_u32le(data);
    uint32_t reset = pk_get_u32le(data + 4);
    if (sp < 0x20000000 || sp > 0x20082000 || (sp & 3)) {
        free(data);
        fprintf(stderr, "error: invalid initial stack pointer 0x%08x\n", sp);
        return -1;
    }
    if ((reset & 0xFF000001) != 0x10000001) {
        free(data);
        fprintf(stderr, "error: invalid reset vector 0x%08x\n", reset);
        return -1;
    }
    /* RP2350 IMAGE_DEF marker: literal bytes d3 de ff ff in the first KiB */
    static const uint8_t marker[] = {0xd3, 0xde, 0xff, 0xff};
    bool found = false;
    size_t scan = (size_t)sz < 1024 ? (size_t)sz - 3 : 1024;
    for (size_t i = 0; i + 3 < scan + 3 && i < scan; i++) {
        if (!memcmp(data + i, marker, 4)) { found = true; break; }
    }
    if (!found) {
        free(data);
        fprintf(stderr, "error: RP2350 IMAGE_DEF block marker not found in first KiB\n");
        return -1;
    }
    uint8_t digest[32];
    pk_sha256(data, (size_t)sz, digest);
    for (int i = 0; i < 32; i++) snprintf(out_hex + i * 2, 3, "%02x", digest[i]);
    out_hex[64] = 0;
    *out_data = data;
    *out_len = (size_t)sz;
    return 0;
}

/* scan for "PI-KEYBOARD 0001-X" version string in the image */
static void find_expected_version(const uint8_t *data, size_t len, char out[32]) {
    out[0] = 0;
    static const char needle[] = "PI-KEYBOARD 0001-";
    size_t nlen = sizeof(needle) - 1;
    for (size_t i = 0; i + nlen < len; i++) {
        if (!memcmp(data + i, needle, nlen)) {
            char c = (char)data[i + nlen];
            if (c >= 'A' && c <= 'Z') {
                snprintf(out, 32, "%s%c", needle, c);
                return;
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* update flow                                                        */
/* ------------------------------------------------------------------ */

/* scan every valid baud rate until the device answers GET_VERSION.
   Required because the baud is never persisted: application and bootloader
   both boot at 115200, but pkdaemon negotiates a faster rate (2M) at startup.
   After an interrupted flash the device sits in the bootloader at 115200;
   after normal operation it may be at 2M. Returns 0 when the device answers,
   with `u` reconfigured to the answering baud. */
static int scan_device(uart_t *u, version_info_t *out) {
    int start = u->baud;
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < sizeof(VALID_BAUDS) / sizeof(VALID_BAUDS[0]); i++) {
            int baud = VALID_BAUDS[i];
            if (pass == 0 && baud != start) continue; /* first pass: current baud only */
            if (pass == 1 && baud == start) continue; /* then the others */
            if (pass == 0 || uart_set_baud(u, baud) == 0) {
                serial_flush(u->fd, TCIOFLUSH);
                usleep(30000);
                version_info_t v = get_version(u, true);
                if (v.valid) {
                    if (u->baud != baud) printf("device answers at %d baud\n", baud);
                    *out = v;
                    return 0;
                }
            }
        }
    }
    fprintf(stderr, "error: no answer at any baud rate\n");
    return -1;
}

/* bring the application down to 115200 so the whole update flow runs at the
   boot default: both application and bootloader reboot at 115200, so once we
   are aligned there is no baud mismatch across the ENTER_UPDATE reboot. */
static int align_baud_115200(uart_t *u, version_info_t *v) {
    if (u->baud == 115200) return 0;
    printf("application at %d baud; switching to 115200 for the update\n", u->baud);
    uint8_t payload[4];
    pk_put_u32le(payload, 115200u);
    if (uart_ack(u, PK_MSG_SET_BAUD, payload, 4, 1.0) < 0) {
        fprintf(stderr, "error: SET_BAUD 115200 not acknowledged\n");
        return -1;
    }
    usleep(80000);
    if (uart_set_baud(u, 115200) < 0) return -1;
    serial_flush(u->fd, TCIFLUSH);
    double deadline = now_s() + 3.0;
    while (now_s() < deadline) {
        version_info_t chk = get_version(u, true);
        if (chk.valid) { *v = chk; return 0; }
        usleep(100000);
    }
    fprintf(stderr, "error: no answer at 115200 after baud switch\n");
    return -1;
}

/* the bootloader only accepts ENTER_UPDATE during its 700 ms boot window,
   then chains to the application. the application is never asked to
   enter update mode itself (its handler writes flash while core1 runs the
   cyw43 — fragile on every firmware generation): it is rebooted with the
   plain REBOOT command and the window is caught by sending ENTER_UPDATE
   in a tight burst at the boot baud (115200). */
static int catch_boot_window(uart_t *u, double seconds) {
    /* only harmless GET_VERSION probes until the bootloader itself answers:
       ENTER_UPDATE must never reach an application by accident */
    double deadline = now_s() + seconds;
    while (now_s() < deadline) {
        const pk_frame_t *f = uart_request_once(u, PK_MSG_GET_VERSION, NULL, 0, PK_MSG_GET_VERSION, 0.03, NULL);
        if (!f || f->payload_len < 1 || f->payload[0] != 1) continue;
        bool nack = false;
        if (uart_request_once(u, PK_MSG_ENTER_UPDATE, NULL, 0, PK_MSG_ACK, 0.1, &nack)) return 0;
    }
    return -1;
}

static int enter_bootloader(uart_t *u, version_info_t *out) {
    version_info_t v = {0};
    if (scan_device(u, &v) < 0) return -1;
    if (v.role == 1) {
        /* already in the bootloader: lock update mode before the window ends */
        if (catch_boot_window(u, 0.5) == 0) {
            version_info_t chk = get_version(u, true);
            if (chk.valid && chk.role == 1) { *out = chk; return 0; }
        }
    } else if (v.role != 2) {
        fprintf(stderr, "error: unexpected device role %d\n", v.role);
        return -1;
    }
    for (int attempt = 1; attempt <= 3; attempt++) {
        if (align_baud_115200(u, &v) < 0) {
            if (scan_device(u, &v) < 0) return -1;
            if (align_baud_115200(u, &v) < 0) return -1;
        }
        if (v.role == 2 && uart_ack(u, PK_MSG_REBOOT, NULL, 0, 1.0) < 0)
            fprintf(stderr, "warning: REBOOT not acknowledged (attempt %d)\n", attempt);
        if (catch_boot_window(u, 15.0) == 0) {
            version_info_t chk = get_version(u, true);
            if (chk.valid && chk.role == 1) { *out = chk; return 0; }
        }
        fprintf(stderr, "warning: boot window missed (attempt %d)\n", attempt);
        usleep(300000);
        if (scan_device(u, &v) < 0) return -1;
        if (v.role == 1 && catch_boot_window(u, 0.5) == 0) { *out = v; return 0; }
    }
    fprintf(stderr, "error: Pico did not enter bootloader update mode\n");
    return -1;
}

static int cmd_update(const char *port, int baud, const char *path) {
    uint8_t *data = NULL;
    size_t len = 0;
    char hex[65];
    if (verify_image(path, &data, &len, hex) < 0) return 1;
    char expected[32];
    find_expected_version(data, len, expected);
    printf("image=%s size=%zu sha256=%s expected_version=%s\n",
           path, len, hex, expected[0] ? expected : "(none)");

    uart_t u;
    if (uart_open(&u, port, baud) < 0) { free(data); return 1; }
    int rc = 1;
    version_info_t bl;
    if (enter_bootloader(&u, &bl) < 0) goto out;
    printf("bootloader: %s\n", bl.version);
    if (uart_ack(&u, PK_MSG_ENTER_UPDATE, NULL, 0, 2.0) < 0) goto out;
    printf("bootloader update mode confirmed\n");

    {
        uint8_t payload[4 + 32];
        pk_put_u32le(payload, (uint32_t)len);
        /* binary sha256 digest, like the python tool */
        for (int i = 0; i < 32; i++) {
            unsigned b;
            sscanf(hex + i * 2, "%02x", &b);
            payload[4 + i] = (uint8_t)b;
        }
        if (uart_ack(&u, PK_MSG_UPDATE_BEGIN, payload, sizeof(payload), 15.0) < 0) goto out;
    }
    printf("update begin accepted; target partition erased\n");

    {
        double started = now_s();
        size_t padded = (len + 255) & ~255u;
        size_t offset = 0;
        int last_percent = -1;
        while (offset < padded) {
            uint8_t chunk[4 + CHUNK_SIZE + 256];
            pk_put_u32le(chunk, (uint32_t)offset);
            size_t avail = len > offset ? len - offset : 0;
            size_t take = avail < CHUNK_SIZE ? avail : CHUNK_SIZE;
            memcpy(chunk + 4, data + offset, take);
            size_t chunk_len = CHUNK_SIZE;
            if (take < CHUNK_SIZE) {
                memset(chunk + 4 + take, 0, CHUNK_SIZE - take);
            }
            /* round to 256 multiple as in the python version */
            if (chunk_len % 256) {
                size_t pad = 256 - (chunk_len % 256);
                memset(chunk + 4 + chunk_len, 0, pad);
                chunk_len += pad;
            }
            if (uart_ack(&u, PK_MSG_UPDATE_CHUNK, chunk, (uint16_t)(4 + chunk_len), 4.0) < 0) goto out;
            offset += chunk_len;
            int percent = (int)(offset * 100 / padded);
            if (percent > 100) percent = 100;
            if (percent != last_percent) {
                printf("progress %3d%% (%zu/%zu bytes)\n", percent,
                       offset < len ? offset : len, len);
                fflush(stdout);
                last_percent = percent;
            }
        }
        if (uart_ack(&u, PK_MSG_UPDATE_END, NULL, 0, 3.0) < 0) goto out;
        printf("transfer finished in %.2fs; waiting for application reboot\n", now_s() - started);
    }
    usleep(1800000);
    serial_flush(u.fd, TCIFLUSH);
    {
        version_info_t final = get_version(&u, true);
        double deadline = now_s() + 4;
        while (!final.valid && now_s() < deadline) {
            usleep(100000);
            final = get_version(&u, true);
        }
        printf("final version: %s role=%s\n", final.valid ? final.version : "(no response)",
               final.valid ? final.role_name : "?");
        if (!final.valid || final.role != 2) {
            fprintf(stderr, "error: device did not reboot into application\n");
            goto out;
        }
        if (expected[0] && strcmp(final.version, expected)) {
            fprintf(stderr, "error: version mismatch after update: expected '%s', got '%s'\n",
                    expected, final.version);
            goto out;
        }
    }
    printf("UART firmware update verified\n");
    rc = 0;
out:
    uart_close(&u);
    free(data);
    return rc;
}

/* ------------------------------------------------------------------ */
/* other commands                                                     */
/* ------------------------------------------------------------------ */

static int cmd_verify(const char *path) {
    uint8_t *data;
    size_t len;
    char hex[65];
    if (verify_image(path, &data, &len, hex) < 0) return 1;
    printf("valid image candidate: size=%zu sha256=%s\n", len, hex);
    free(data);
    return 0;
}

static int cmd_info(const char *port, int baud) {
    uart_t u;
    if (uart_open(&u, port, baud) < 0) return 1;
    const pk_frame_t *hello = uart_request(&u, PK_MSG_HELLO, NULL, 0, PK_MSG_HELLO, 1.0, NULL);
    if (hello) printf("hello: %.*s\n", hello->payload_len, (const char *)hello->payload);
    version_info_t v = get_version(&u, false);
    if (v.valid)
        printf("version: role=%s version=%s baud=%u uptime_ms=%u partition=%d\n",
               v.role_name, v.version, v.baud, v.uptime_ms, v.active_partition);
    const pk_frame_t *caps = uart_request(&u, PK_MSG_GET_CAPABILITIES, NULL, 0, PK_MSG_GET_CAPABILITIES, 1.0, NULL);
    if (caps) {
        printf("capabilities: ");
        for (uint16_t i = 0; i < caps->payload_len; i++) printf("%02x", caps->payload[i]);
        printf("\n");
    }
    double rtt = uart_ping(&u);
    if (rtt >= 0) printf("ping_rtt_ms: %.3f\n", rtt * 1000);
    else printf("ping failed\n");
    uart_close(&u);
    return v.valid ? 0 : 1;
}

static int cmd_status(const char *port, int baud) {
    uart_t u;
    if (uart_open(&u, port, baud) < 0) return 1;
    version_info_t v = get_version(&u, false);
    if (v.valid)
        printf("version: role=%s version=%s baud=%u uptime_ms=%u\n",
               v.role_name, v.version, v.baud, v.uptime_ms);
    const pk_frame_t *st = uart_request(&u, PK_MSG_GET_STATUS, NULL, 0, PK_MSG_GET_STATUS, 1.0, NULL);
    if (st && st->payload_len >= 24) {
        printf("status: flags=%02x%02x%02x%02x uptime_ms=%u baud=%u counters=%u,%u,%u\n",
               st->payload[0], st->payload[1], st->payload[2], st->payload[3],
               pk_get_u32le(st->payload + 4), pk_get_u32le(st->payload + 8),
               pk_get_u32le(st->payload + 12), pk_get_u32le(st->payload + 16),
               pk_get_u32le(st->payload + 20));
        printf("status raw[%u]:", st->payload_len);
        for (uint16_t i = 0; i < st->payload_len; i++) printf(" %02x", st->payload[i]);
        printf("\n");
        if (st->payload_len >= 64) {
            printf("  target_part=%u pt_rc=%d pick_rc=%d chain_rc=%d,%d parts=%d,%d chain_attempts=%u last_boot_type=%u\n"
                   "  control: valid=%u req=%u active=%d boot_attempts=%u\n"
                   "  flash_update_base=0x%08x prev_stage=0x%08x prev_panic=0x%08x prev_chain=0x%08x\n",
                   st->payload[2], (int32_t)pk_get_u32le(st->payload + 24),
                   (int32_t)pk_get_u32le(st->payload + 28),
                   (int32_t)pk_get_u32le(st->payload + 32), (int32_t)pk_get_u32le(st->payload + 36),
                   st->payload[40], st->payload[41], st->payload[42], st->payload[43],
                   pk_get_u32le(st->payload + 44) & 0xff, (pk_get_u32le(st->payload + 44) >> 8) & 0xff,
                   (int8_t)((pk_get_u32le(st->payload + 44) >> 16) & 0xff),
                   pk_get_u32le(st->payload + 44) >> 24,
                   pk_get_u32le(st->payload + 48), pk_get_u32le(st->payload + 52),
                   pk_get_u32le(st->payload + 56), pk_get_u32le(st->payload + 60));
        }
    }
    const pk_frame_t *stats = uart_request(&u, PK_MSG_GET_STATS, NULL, 0, PK_MSG_GET_STATS, 1.0, NULL);
    if (stats && stats->payload_len >= 32) {
        printf("pico stats: rx=%u tx=%u rx_err=%u hid=%u dropped=%u timeouts=%u "
               "usb_latency_last_us=%u usb_latency_max_us=%u\n",
               pk_get_u32le(stats->payload), pk_get_u32le(stats->payload + 4),
               pk_get_u32le(stats->payload + 8), pk_get_u32le(stats->payload + 12),
               pk_get_u32le(stats->payload + 16), pk_get_u32le(stats->payload + 20),
               pk_get_u32le(stats->payload + 24), pk_get_u32le(stats->payload + 28));
        if (stats->payload_len >= 48)
            printf("pico postmortem: prev_boot=0x%08x prev_panic=0x%08x\n",
                   pk_get_u32le(stats->payload + 40), pk_get_u32le(stats->payload + 44));
    }
    uart_close(&u);
    return v.valid ? 0 : 1;
}

static int cmd_reboot(const char *port, int baud) {
    uart_t u;
    if (uart_open(&u, port, baud) < 0) return 1;
    int rc = uart_ack(&u, PK_MSG_REBOOT, NULL, 0, 1.0);
    uart_close(&u);
    if (rc < 0) return 1;
    sleep(2);
    if (uart_open(&u, port, baud) < 0) return 1;
    version_info_t v = get_version(&u, false);
    printf("version after normal reboot: %s role=%s\n", v.version, v.role_name);
    uart_close(&u);
    return (v.valid && v.role == 2) ? 0 : 1;
}

static int cmd_watchdog_test(const char *port, int baud) {
    uart_t u;
    if (uart_open(&u, port, baud) < 0) return 1;
    int rc = uart_ack(&u, PK_MSG_WATCHDOG_TEST, NULL, 0, 1.0);
    uart_close(&u);
    if (rc < 0) return 1;
    if (uart_open(&u, port, baud) < 0) return 1;
    version_info_t v = {0};
    double deadline = now_s() + 12.0;
    while (now_s() < deadline) {
        v = get_version(&u, true);
        if (v.valid && v.role == 2 && v.uptime_ms < 10000) break;
        usleep(300000);
    }
    printf("version after watchdog reset: %s role=%s\n", v.version, v.role_name);
    uart_close(&u);
    if (v.valid && v.role == 2) {
        printf("watchdog automatic recovery verified\n");
        return 0;
    }
    fprintf(stderr, "error: watchdog reset did not auto-recover to application\n");
    return 1;
}

static int cmd_set_baud(const char *port, int baud, int new_baud) {
    bool valid = false;
    for (size_t i = 0; i < sizeof(VALID_BAUDS) / sizeof(VALID_BAUDS[0]); i++)
        if (VALID_BAUDS[i] == new_baud) valid = true;
    if (!valid) { fprintf(stderr, "error: unsupported baud rate\n"); return 1; }
    uart_t u;
    if (uart_open(&u, port, baud) < 0) return 1;
    uint8_t payload[4];
    pk_put_u32le(payload, (uint32_t)new_baud);
    if (uart_ack(&u, PK_MSG_SET_BAUD, payload, 4, 1.0) < 0) { uart_close(&u); return 1; }
    usleep(80000);
    if (uart_set_baud(&u, new_baud) < 0) { uart_close(&u); return 1; }
    double rtt = uart_ping(&u);
    if (rtt >= 0) printf("baud %d active, ping_rtt_ms=%.3f\n", new_baud, rtt * 1000);
    else { fprintf(stderr, "error: ping failed after baud switch\n"); uart_close(&u); return 1; }
    uart_close(&u);
    return 0;
}

static int cmd_hid_test(const char *port, int baud, int count) {
    uart_t u;
    if (uart_open(&u, port, baud) < 0) return 1;
    version_info_t v = get_version(&u, false);
    if (!v.valid || v.role != 2) {
        fprintf(stderr, "error: application required for hid-test\n");
        uart_close(&u);
        return 1;
    }
    uint8_t one = 1, zero = 0;
    if (uart_ack(&u, PK_MSG_HID_ACK_CTRL, &one, 1, 1.0) < 0) { uart_close(&u); return 1; }
    if (uart_ack(&u, PK_MSG_RESET_STATS, NULL, 0, 1.0) < 0) { uart_close(&u); return 1; }
    serial_flush(u.fd, TCIFLUSH);
    int errors = 0;
    double sum = 0, min = 1e9, max = 0;
    int done = 0;
    for (int i = 0; i < count; i++) {
        uint8_t report[8] = {0, 0, 0x28, 0, 0, 0, 0, 0};
        double start = now_s();
        uint16_t seq = uart_send(&u, PK_MSG_HID_REPORT, report, 8);
        u.frame_count = 0;
        bool completed = false;
        double deadline = now_s() + 1.0;
        while (now_s() < deadline) {
            uart_pump(&u, 0.02);
            for (int j = 0; j < u.frame_count; j++) {
                if (u.frames[j].type == PK_MSG_HID_COMPLETE && u.frames[j].sequence == seq) {
                    double ms = (now_s() - start) * 1000;
                    sum += ms;
                    if (ms < min) min = ms;
                    if (ms > max) max = ms;
                    done++;
                    completed = true;
                    break;
                }
            }
            if (completed) break;
        }
        if (!completed) errors++;
        uint8_t rel[8] = {0};
        uart_send(&u, PK_MSG_HID_REPORT, rel, 8);
        usleep(4000);
    }
    uart_ack(&u, PK_MSG_HID_ACK_CTRL, &zero, 1, 1.0);
    printf("hid report roundtrip uart+usb (errors=%d): n=%d min=%.3f avg=%.3f max=%.3f ms\n",
           errors, done, done ? min : 0, done ? sum / done : 0, max);
    uart_close(&u);
    return errors ? 1 : 0;
}

static int cmd_consumer_test(const char *port, int baud, uint16_t usage) {
    uart_t u;
    if (uart_open(&u, port, baud) < 0) return 1;
    uint8_t payload[2];
    pk_put_u16le(payload, usage);
    uart_send(&u, PK_MSG_HID_CONSUMER, payload, 2);
    usleep(100000);
    payload[0] = payload[1] = 0;
    uart_send(&u, PK_MSG_HID_CONSUMER, payload, 2);
    printf("consumer usage 0x%04x sent and released\n", usage);
    uart_close(&u);
    return 0;
}

/* ------------------------------------------------------------------ */

static void usage(const char *prog) {
    fprintf(stderr,
        "usage: %s [--port PATH] [--baud N] <command> [args]\n"
        "commands: info | status | verify <fw.bin> | update <fw.bin> | reboot |\n"
        "          watchdog-test | set-baud <n> | hid-test [count] | consumer-test <usage>\n",
        prog);
}

int main(int argc, char **argv) {
    const char *port = "/dev/serial0";
    int baud = 115200;
    int i = 1;
    while (i < argc && argv[i][0] == '-') {
        if (!strcmp(argv[i], "--port") && i + 1 < argc) { port = argv[i + 1]; i += 2; }
        else if (!strcmp(argv[i], "--baud") && i + 1 < argc) { baud = atoi(argv[i + 1]); i += 2; }
        else { usage(argv[0]); return 2; }
    }
    if (i >= argc) { usage(argv[0]); return 2; }
    const char *cmd = argv[i++];

    if (!strcmp(cmd, "verify") && i < argc) return cmd_verify(argv[i]);
    if (!strcmp(cmd, "update") && i < argc) return cmd_update(port, baud, argv[i]);
    if (!strcmp(cmd, "info")) return cmd_info(port, baud);
    if (!strcmp(cmd, "status")) return cmd_status(port, baud);
    if (!strcmp(cmd, "reboot")) return cmd_reboot(port, baud);
    if (!strcmp(cmd, "watchdog-test")) return cmd_watchdog_test(port, baud);
    if (!strcmp(cmd, "set-baud") && i < argc) return cmd_set_baud(port, baud, atoi(argv[i]));
    if (!strcmp(cmd, "hid-test")) return cmd_hid_test(port, baud, i < argc ? atoi(argv[i]) : 200);
    if (!strcmp(cmd, "consumer-test") && i < argc)
        return cmd_consumer_test(port, baud, (uint16_t)strtoul(argv[i], NULL, 0));
    usage(argv[0]);
    return 2;
}
