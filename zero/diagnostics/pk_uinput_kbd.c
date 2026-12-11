/*
 * Virtual test keyboard over uinput: creates a keyboard device named
 * "pktest-keyboard" and injects key events on demand. Used to validate
 * pkdaemon end-to-end with synthetic events only.
 *
 * usage: pk_uinput_kbd create           (create device, print nothing, stay)
 *        pk_uinput_kbd type KEY_A 5     (press+release KEY_A five times)
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <linux/uinput.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>
#include <unistd.h>

static int create_device(void) {
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) {
        fd = open("/dev/input/uinput", O_WRONLY | O_NONBLOCK);
        if (fd < 0) { perror("open uinput"); exit(1); }
    }
    ioctl(fd, UI_SET_EVBIT, EV_KEY);
    ioctl(fd, UI_SET_EVBIT, EV_SYN);
    ioctl(fd, UI_SET_EVBIT, EV_MSC);
    for (int k = KEY_ESC; k <= KEY_MAX && k < 248; k++) ioctl(fd, UI_SET_KEYBIT, k);
    struct uinput_setup us = {0};
    snprintf(us.name, sizeof(us.name), "pktest-keyboard");
    us.id.bustype = BUS_USB;
    us.id.vendor = 0x1209;
    us.id.product = 0x0002;
    us.id.version = 1;
    if (ioctl(fd, UI_DEV_SETUP, &us) < 0) { perror("UI_DEV_SETUP"); exit(1); }
    if (ioctl(fd, UI_DEV_CREATE) < 0) { perror("UI_DEV_CREATE"); exit(1); }
    return fd;
}

static void emit(int fd, uint16_t type, uint16_t code, int32_t val) {
    struct input_event ev = {0};
    gettimeofday(&ev.time, NULL);
    ev.type = type;
    ev.code = code;
    ev.value = val;
    if (write(fd, &ev, sizeof(ev)) != sizeof(ev)) perror("write event");
}

static void key(int fd, uint16_t code, int pressed) {
    emit(fd, EV_MSC, MSC_SCAN, code);
    emit(fd, EV_KEY, code, pressed);
    emit(fd, EV_SYN, SYN_REPORT, 0);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: pk_uinput_kbd create | type <keycode> [count]\n");
        return 2;
    }
    int fd = create_device();
    if (!strcmp(argv[1], "create")) {
        for (;;) pause();
    }
    if (!strcmp(argv[1], "type") && argc >= 3) {
        uint16_t code = (uint16_t)atoi(argv[2]);
        int count = argc >= 4 ? atoi(argv[3]) : 1;
        long predelay = argc >= 5 ? atol(argv[4]) : 300;
        usleep((useconds_t)predelay * 1000); /* let listeners notice the device */
        for (int i = 0; i < count; i++) {
            key(fd, code, 1);
            usleep(30000);
            key(fd, code, 0);
            usleep(30000);
        }
    }
    ioctl(fd, UI_DEV_DESTROY);
    close(fd);
    return 0;
}
