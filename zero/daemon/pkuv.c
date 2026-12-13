/* pkuv — usbip-virt gadget manager (phase 0004-F).
 *
 * materializes a virtual USB composite HID device for the usbip-virt
 * transport: configfs gadget -> usbip-vudc.N -> usbipd -e (port 3250)
 * -> attached by the pc's client. engine reports are written to the
 * gadget's /dev/hidgN functions (one per kind, order kbd/cons/mouse —
 * same payloads the usb-pico path emits: 17/2/4 bytes).
 *
 * configfs writes need root — the daemon runs as root already. a
 * stale gadget dir from an older run is destroyed before rebuilding;
 * a product-name change just rebinds (cheap). */
#include "pkuv.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define UV_GDIR   "/sys/kernel/config/usb_gadget"
#define UV_GNAME  "pkv0"
#define UV_UDC    "usbip-vudc.0"
#define UV_MAXP   100          /* mA declared on the config */

/* report descriptors — byte-for-byte the pico firmware's composite
 * (usb_descriptors.c): NKRO kbd 17B, consumer 2B, mouse 4B. */
static const uint8_t UV_DESC_KBD[] = {
    0x05,0x01, 0x09,0x06, 0xa1,0x01,
    0x05,0x07, 0x19,0xe0, 0x29,0xe7, 0x15,0x00, 0x25,0x01,
    0x95,0x08, 0x75,0x01, 0x81,0x02,
    0x05,0x07, 0x19,0x00, 0x29,0x7f, 0x15,0x00, 0x25,0x01,
    0x95,0x80, 0x75,0x01, 0x81,0x02,
    0x05,0x08, 0x19,0x01, 0x29,0x05, 0x95,0x05, 0x75,0x01, 0x91,0x02,
    0x95,0x01, 0x75,0x03, 0x91,0x01,
    0xc0
};
static const uint8_t UV_DESC_CONS[] = {
    0x05,0x0c, 0x09,0x01, 0xa1,0x01,
    0x15,0x00, 0x26,0xff,0x03, 0x19,0x00, 0x2a,0xff,0x03,
    0x75,0x10, 0x95,0x01, 0x81,0x00,
    0xc0
};
static const uint8_t UV_DESC_MOUSE[] = {
    0x05,0x01, 0x09,0x02, 0xa1,0x01, 0x09,0x01, 0xa1,0x00,
    0x05,0x09, 0x19,0x01, 0x29,0x03, 0x15,0x00, 0x25,0x01,
    0x95,0x03, 0x75,0x01, 0x81,0x02,
    0x95,0x01, 0x75,0x05, 0x81,0x01,
    0x05,0x01, 0x09,0x30, 0x09,0x31, 0x09,0x38,
    0x15,0x81, 0x25,0x7f, 0x75,0x08, 0x95,0x03, 0x81,0x06,
    0xc0, 0xc0
};

struct uv_fn {                    /* one /dev/hidgN channel per kind */
    const char    *cfg;           /* function dir name */
    int            protocol, subclass, report_length;
    const uint8_t *desc; size_t   desc_len;
};
static const struct uv_fn UV_FNS[3] = {
    { "hid.usb0", 1, 1, 17, UV_DESC_KBD,   sizeof(UV_DESC_KBD)   },
    { "hid.usb1", 0, 0,  2, UV_DESC_CONS,  sizeof(UV_DESC_CONS)  },
    { "hid.usb2", 2, 0,  4, UV_DESC_MOUSE, sizeof(UV_DESC_MOUSE) },
};

static struct {
    bool built, bound;
    char prod[64];            /* product string actually armed */
    int  hidg[3];             /* kind-indexed fds, -1 closed */
} uv = { .hidg = { -1, -1, -1 } };

static int wtext(const char *path, const char *val) {
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    ssize_t w = write(fd, val, strlen(val));
    close(fd);
    return w == (ssize_t)strlen(val) ? 0 : -1;
}

static int wbin(const char *path, const uint8_t *b, size_t n) {
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    ssize_t w = write(fd, b, n);
    close(fd);
    return w == (ssize_t)n ? 0 : -1;
}

static int wnum(const char *path, unsigned fmt, unsigned v) {
    char b[16];
    snprintf(b, sizeof(b), fmt == 'x' ? "0x%x" : "%u", v);
    return wtext(path, b);
}

static void mkp(const char *path) { mkdir(path, 0755); }

static void hidg_close_all(void) {
    for (int k = 0; k < 3; k++) {
        if (uv.hidg[k] >= 0) close(uv.hidg[k]);
        uv.hidg[k] = -1;
    }
}

static void pathg(char *b, size_t n, const char *tail) {
    snprintf(b, n, UV_GDIR "/" UV_GNAME "%s", tail ? tail : "");
}

/* open /dev/hidgN whose dev matches the function's "dev" file —
 * devtmpfs can lag a few ms behind the UDC bind, poll briefly */
static int hidg_open_fn(const char *fn_name) {
    char p[PATH_MAX], buf[32];
    pathg(p, sizeof(p), "/functions/");
    strncat(p, fn_name, sizeof(p) - strlen(p) - 1);
    strncat(p, "/dev", sizeof(p) - strlen(p) - 1);
    unsigned maj = 0, min = 0;
    for (int try = 0; try < 50; try++) {
        FILE *f = fopen(p, "r");
        if (f && fgets(buf, sizeof(buf), f) &&
            sscanf(buf, "%u:%u", &maj, &min) == 2) {
            fclose(f);
            break;
        }
        if (f) fclose(f);
        usleep(20000);
    }
    if (!maj) return -1;
    for (int try = 0; try < 50; try++) {
        int fd = -1;
        DIR *d = opendir("/dev");
        if (d) {
            struct dirent *e;
            while ((e = readdir(d)) && fd < 0) {
                if (strncmp(e->d_name, "hidg", 4)) continue;
                char dp[PATH_MAX];
                snprintf(dp, sizeof(dp), "/dev/%s", e->d_name);
                struct stat st;
                if (stat(dp, &st) || !S_ISCHR(st.st_mode)) continue;
                if (st.st_rdev != makedev(maj, min)) continue;
                fd = open(dp, O_RDWR | O_NONBLOCK);
            }
            closedir(d);
        }
        if (fd >= 0) return fd;
        usleep(20000);
    }
    return -1;
}

static void uv_unbind(void) {
    char p[PATH_MAX];
    pathg(p, sizeof(p), "/UDC");
    if (uv.bound) { wtext(p, ""); fprintf(stderr, "pkuv: released\n"); }
    uv.bound = false;
    hidg_close_all();
}

/* remove the whole gadget tree (stale or before rebuild) */
static void uv_destroy(void) {
    char p[PATH_MAX], sub[PATH_MAX];
    pathg(p, sizeof(p), "");
    struct stat st;
    if (stat(p, &st)) { uv.built = false; return; }
    uv_unbind();
    for (int k = 0; k < 3; k++) {
        pathg(sub, sizeof(sub), "/configs/c.1/");
        strncat(sub, UV_FNS[k].cfg, sizeof(sub) - strlen(sub) - 1);
        remove(sub);                       /* symlink */
    }
    pathg(sub, sizeof(sub), "/configs/c.1/strings/0x409");
    rmdir(sub);
    pathg(sub, sizeof(sub), "/configs/c.1");
    rmdir(sub);
    for (int k = 0; k < 3; k++) {
        pathg(sub, sizeof(sub), "/functions/");
        strncat(sub, UV_FNS[k].cfg, sizeof(sub) - strlen(sub) - 1);
        rmdir(sub);
    }
    pathg(sub, sizeof(sub), "/strings/0x409");
    rmdir(sub);
    rmdir(p);
    uv.built = false;
}

static bool uv_build(const char *prod_name) {
    char p[PATH_MAX], sub[PATH_MAX];
    uv_destroy();                          /* drop any stale tree */
    pathg(p, sizeof(p), "");
    mkp(p);
    pathg(sub, sizeof(sub), "/idVendor");      if (wnum(sub, 'x', 0x1209)) return false;
    pathg(sub, sizeof(sub), "/idProduct");     if (wnum(sub, 'x', 0x0005)) return false;
    pathg(sub, sizeof(sub), "/bcdDevice");     if (wnum(sub, 'x', 0x0100)) return false;
    pathg(sub, sizeof(sub), "/bcdUSB");        if (wnum(sub, 'x', 0x0200)) return false;
    pathg(sub, sizeof(sub), "/bDeviceClass");  if (wnum(sub, 'u', 0))      return false;
    pathg(sub, sizeof(sub), "/strings/0x409"); mkp(sub);
    strncat(sub, "/serialnumber", sizeof(sub) - strlen(sub) - 1);
    wtext(sub, "pk-virt-0001");
    pathg(sub, sizeof(sub), "/strings/0x409/manufacturer");
    wtext(sub, "pi-keyboard project");
    pathg(sub, sizeof(sub), "/strings/0x409/product");
    wtext(sub, prod_name && prod_name[0] ? prod_name : "pi-keyboard");
    for (int k = 0; k < 3; k++) {
        pathg(sub, sizeof(sub), "/functions/");
        strncat(sub, UV_FNS[k].cfg, sizeof(sub) - strlen(sub) - 1);
        mkp(sub);
        char f[PATH_MAX];
        snprintf(f, sizeof(f), "%s/protocol", sub);
        if (wnum(f, 'u', (unsigned)UV_FNS[k].protocol)) return false;
        snprintf(f, sizeof(f), "%s/subclass", sub);
        if (wnum(f, 'u', (unsigned)UV_FNS[k].subclass)) return false;
        snprintf(f, sizeof(f), "%s/report_length", sub);
        if (wnum(f, 'u', (unsigned)UV_FNS[k].report_length)) return false;
        snprintf(f, sizeof(f), "%s/report_desc", sub);
        if (wbin(f, UV_FNS[k].desc, UV_FNS[k].desc_len)) return false;
    }
    pathg(sub, sizeof(sub), "/configs/c.1");        mkp(sub);
    pathg(sub, sizeof(sub), "/configs/c.1/strings/0x409"); mkp(sub);
    strncat(sub, "/configuration", sizeof(sub) - strlen(sub) - 1);
    wtext(sub, "pk composite");
    pathg(sub, sizeof(sub), "/configs/c.1/MaxPower");
    wnum(sub, 'u', UV_MAXP);
    for (int k = 0; k < 3; k++) {
        char tgt[PATH_MAX], lnk[PATH_MAX];
        pathg(tgt, sizeof(tgt), "/functions/");
        strncat(tgt, UV_FNS[k].cfg, sizeof(tgt) - strlen(tgt) - 1);
        pathg(lnk, sizeof(lnk), "/configs/c.1/");
        strncat(lnk, UV_FNS[k].cfg, sizeof(lnk) - strlen(lnk) - 1);
        if (symlink(tgt, lnk)) return false;
    }
    uv.built = true;
    snprintf(uv.prod, sizeof(uv.prod), "%s",
             prod_name && prod_name[0] ? prod_name : "pi-keyboard");
    return true;
}

static bool uv_bind(void) {
    char p[PATH_MAX];
    pathg(p, sizeof(p), "/UDC");
    if (wtext(p, UV_UDC)) {
        fprintf(stderr, "pkuv: UDC bind write failed: %s\n", strerror(errno));
        return false;
    }
    for (int k = 0; k < 3; k++) {
        uv.hidg[k] = hidg_open_fn(UV_FNS[k].cfg);
        if (uv.hidg[k] < 0) {
            fprintf(stderr, "pkuv: %s — no hidg node, unbinding\n",
                    UV_FNS[k].cfg);
            hidg_close_all(); wtext(p, "");
            return false;
        }
    }
    uv.bound = true;
    fprintf(stderr, "pkuv: armed on %s\n", UV_UDC);
    return true;
}

/* rename without touching descriptors: unbind, rewrite product,
 * rebind — the host re-enumerates on its next attach anyway */
static bool uv_rename(const char *prod_name) {
    char p[PATH_MAX];
    bool was = uv.bound;
    uv_unbind();
    pathg(p, sizeof(p), "/strings/0x409/product");
    if (wtext(p, prod_name)) return false;
    snprintf(uv.prod, sizeof(uv.prod), "%s", prod_name);
    return !was || uv_bind();
}

void uv_wanted(bool want, const char *prod_name) {
    if (!want) { uv_unbind(); return; }
    if (!uv.built && !uv_build(prod_name)) return;
    if (prod_name && prod_name[0] && strcmp(prod_name, uv.prod))
        uv_rename(prod_name);
    if (!uv.bound) uv_bind();
}

bool uv_ready(void) {
    return uv.bound && uv.hidg[0] >= 0 && uv.hidg[1] >= 0 && uv.hidg[2] >= 0;
}

int uv_emit(int kind, const uint8_t *payload, size_t len) {
    if (kind < 0 || kind > 2 || !uv.bound || uv.hidg[kind] < 0) return -1;
    ssize_t w = write(uv.hidg[kind], payload, len);
    return w == (ssize_t)len ? 0 : -1;
}

const char *uv_device(void) { return UV_UDC; }
