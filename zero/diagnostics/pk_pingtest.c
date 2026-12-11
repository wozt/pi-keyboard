/* ping RTT measurement over UART using the pi-keyboard protocol, no python */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "pk_protocol.h"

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
    tcgetattr(fd, &tio);
    cfmakeraw(&tio);
    tio.c_cflag |= CLOCAL | CREAD;
    tio.c_cc[VMIN] = 0;
    tio.c_cc[VTIME] = 0;
    speed_t spd = baud_constant(baud);
    cfsetispeed(&tio, spd);
    cfsetospeed(&tio, spd);
    tcsetattr(fd, TCSANOW, &tio);
    tcflush(fd, TCIOFLUSH);
    return fd;
}

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static pk_rx_parser_t parser;
static volatile int got_pong;
static volatile uint16_t pong_seq;

static void on_frame(void *ctx, const pk_frame_t *frame) {
    (void)ctx;
    if (frame->type == PK_MSG_PONG) {
        got_pong = 1;
        pong_seq = frame->sequence;
    }
}
static void on_error(void *ctx, uint8_t e) { (void)ctx; (void)e; }

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "/dev/serial0";
    uint32_t baud = argc > 2 ? (uint32_t)atoi(argv[2]) : 115200;
    int count = argc > 3 ? atoi(argv[3]) : 200;
    int fd = uart_open(path, baud);
    if (fd < 0) {
        fprintf(stderr, "open %s: %s\n", path, strerror(errno));
        return 1;
    }
    pk_rx_parser_init(&parser, on_frame, on_error, NULL);
    uint8_t encoded[128];
    uint64_t *samples = calloc((size_t)count, sizeof(uint64_t));
    int errors = 0;
    for (int i = 0; i < count + 5; i++) {
        uint8_t payload[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, (uint8_t)i};
        size_t n = pk_encode_message(PK_MSG_PING, (uint16_t)(i + 1), payload, 8, encoded, sizeof(encoded));
        got_pong = 0;
        uint64_t t0 = now_us();
        ssize_t wr = write(fd, encoded, n);
        if (wr != (ssize_t)n) { errors++; continue; }
        uint64_t deadline = t0 + 300000;
        while (!got_pong && now_us() < deadline) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(fd, &rfds);
            struct timeval tv = {0, 5000};
            if (select(fd + 1, &rfds, NULL, NULL, &tv) > 0) {
                uint8_t buf[256];
                ssize_t rn = read(fd, buf, sizeof(buf));
                for (ssize_t k = 0; k < rn; k++) pk_rx_parser_push(&parser, buf[k]);
            }
        }
        uint64_t t1 = now_us();
        if (!got_pong) {
            errors++;
        } else if (i >= 5) {
            samples[i - 5] = t1 - t0;
        }
    }
    qsort(samples, (size_t)count, sizeof(uint64_t), cmp_u64);
    double sum = 0;
    for (int i = 0; i < count; i++) sum += (double)samples[i];
    printf("baud=%u n=%d errors=%d min=%llu avg=%.0f median=%llu p95=%llu p99=%llu max=%llu us\n",
           baud, count, errors,
           (unsigned long long)samples[0],
           sum / count,
           (unsigned long long)samples[count / 2],
           (unsigned long long)samples[(count * 95) / 100],
           (unsigned long long)samples[(count * 99) / 100],
           (unsigned long long)samples[count - 1]);
    free(samples);
    close(fd);
    return errors ? 1 : 0;
}
