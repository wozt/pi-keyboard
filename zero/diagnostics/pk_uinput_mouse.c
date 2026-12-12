/* virtual test mouse over uinput: injects relative movement + buttons */
#include <fcntl.h>
#include <linux/uinput.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

static int create_device(void) {
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) { fd = open("/dev/input/uinput", O_WRONLY | O_NONBLOCK); if (fd < 0) { perror("open"); exit(1); } }
    ioctl(fd, UI_SET_EVBIT, EV_KEY);
    ioctl(fd, UI_SET_EVBIT, EV_REL);
    ioctl(fd, UI_SET_EVBIT, EV_SYN);
    ioctl(fd, UI_SET_KEYBIT, BTN_LEFT);
    ioctl(fd, UI_SET_KEYBIT, BTN_RIGHT);
    ioctl(fd, UI_SET_RELBIT, REL_X);
    ioctl(fd, UI_SET_RELBIT, REL_Y);
    ioctl(fd, UI_SET_RELBIT, REL_WHEEL);
    struct uinput_setup us = {0};
    snprintf(us.name, sizeof(us.name), "pktest-mouse");
    us.id.bustype = BUS_USB;
    us.id.vendor = 0x1209;
    us.id.product = 0x0003;
    if (ioctl(fd, UI_DEV_SETUP, &us) < 0) { perror("setup"); exit(1); }
    if (ioctl(fd, UI_DEV_CREATE) < 0) { perror("create"); exit(1); }
    return fd;
}

static void emit(int fd, uint16_t type, uint16_t code, int32_t val) {
    struct input_event ev = {0};
    gettimeofday(&ev.time, NULL);
    ev.type = type; ev.code = code; ev.value = val;
    if (write(fd, &ev, sizeof(ev)) != sizeof(ev)) perror("write");
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: pk_uinput_mouse create | move <ms>\n"); return 2; }
    int fd = create_device();
    if (!strcmp(argv[1], "create")) { for (;;) pause(); }
    if (!strcmp(argv[1], "move")) {
        int ms = argc >= 3 ? atoi(argv[2]) : 10000;
        usleep(1200000); /* grab delay */
        /* mouvement continu type utilisateur: petites oscillations, ~60Hz */
        int steps = ms * 60 / 1000;
        for (int i = 0; i < steps; i++) {
            int dx = (i % 40 < 20) ? 3 : -3;
            int dy = (i % 60 < 30) ? 2 : -2;
            emit(fd, EV_REL, REL_X, dx);
            emit(fd, EV_REL, REL_Y, dy);
            emit(fd, EV_SYN, SYN_REPORT, 0);
            usleep(16000);
        }
    }
    ioctl(fd, UI_DEV_DESTROY);
    close(fd);
    return 0;
}
