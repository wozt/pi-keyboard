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
#include <glob.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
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
/* 32 buttons, four signed sticks and two unsigned triggers: 16 bytes. */
static const uint8_t UV_DESC_GAMEPAD[] = {
    0x05,0x01, 0x09,0x05, 0xa1,0x01,
    0x05,0x09, 0x19,0x01, 0x29,0x20, 0x15,0x00, 0x25,0x01,
    0x95,0x20, 0x75,0x01, 0x81,0x02,
    0x05,0x01, 0x09,0x30, 0x09,0x31, 0x09,0x33, 0x09,0x34,
    0x16,0x01,0x80, 0x26,0xff,0x7f, 0x75,0x10, 0x95,0x04, 0x81,0x02,
    0x09,0x32, 0x09,0x35, 0x15,0x00, 0x26,0xff,0xff,
    0x75,0x10, 0x95,0x02, 0x81,0x02, 0xc0
};

struct uv_fn {                    /* one /dev/hidgN channel per kind */
    const char    *cfg;           /* function dir name */
    int            protocol, subclass, report_length;
    const uint8_t *desc; size_t   desc_len;
};
#define UV_GAMEPADS 8
#define UV_FN_COUNT (3 + UV_GAMEPADS)
static const struct uv_fn UV_FNS[UV_FN_COUNT] = {
    { "hid.usb0", 1, 1, 17, UV_DESC_KBD,   sizeof(UV_DESC_KBD)   },
    { "hid.usb1", 0, 0,  2, UV_DESC_CONS,  sizeof(UV_DESC_CONS)  },
    { "hid.usb2", 2, 0,  4, UV_DESC_MOUSE, sizeof(UV_DESC_MOUSE) },
    { "hid.usb3", 0, 0, 16, UV_DESC_GAMEPAD, sizeof(UV_DESC_GAMEPAD) },
    { "hid.usb4", 0, 0, 16, UV_DESC_GAMEPAD, sizeof(UV_DESC_GAMEPAD) },
    { "hid.usb5", 0, 0, 16, UV_DESC_GAMEPAD, sizeof(UV_DESC_GAMEPAD) },
    { "hid.usb6", 0, 0, 16, UV_DESC_GAMEPAD, sizeof(UV_DESC_GAMEPAD) },
    { "hid.usb7", 0, 0, 16, UV_DESC_GAMEPAD, sizeof(UV_DESC_GAMEPAD) },
    { "hid.usb8", 0, 0, 16, UV_DESC_GAMEPAD, sizeof(UV_DESC_GAMEPAD) },
    { "hid.usb9", 0, 0, 16, UV_DESC_GAMEPAD, sizeof(UV_DESC_GAMEPAD) },
    { "hid.usb10",0, 0, 16, UV_DESC_GAMEPAD, sizeof(UV_DESC_GAMEPAD) },
};

static struct {
    bool built, bound;
    char prod[64];            /* product string actually armed */
    int  hidg[UV_FN_COUNT];   /* kind-indexed fds, -1 closed */
} uv = { .hidg = { [0 ... UV_FN_COUNT - 1] = -1 } };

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
    for (int k = 0; k < UV_FN_COUNT; k++) {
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
    for (int k = 0; k < UV_FN_COUNT; k++) {
        pathg(sub, sizeof(sub), "/configs/c.1/");
        strncat(sub, UV_FNS[k].cfg, sizeof(sub) - strlen(sub) - 1);
        remove(sub);                       /* symlink */
    }
    pathg(sub, sizeof(sub), "/configs/c.1/strings/0x409");
    rmdir(sub);
    pathg(sub, sizeof(sub), "/configs/c.1");
    rmdir(sub);
    for (int k = 0; k < UV_FN_COUNT; k++) {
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
    /* configfs gadget api comes with libcomposite — absent after a
     * reboot until first loaded */
    if (access(UV_GDIR, F_OK) != 0) {
        system("/sbin/modprobe libcomposite 2>/dev/null");
        if (access(UV_GDIR, F_OK) != 0) {
            fprintf(stderr, "pkuv: libcomposite unavailable\n");
            return false;
        }
    }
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
    for (int k = 0; k < UV_FN_COUNT; k++) {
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
    for (int k = 0; k < UV_FN_COUNT; k++) {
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
    /* the UDC write is not idempotent: EBUSY while already bound —
     * only write when the gadget is free or held by another udc */
    char cur[64] = {0};
    FILE *f = fopen(p, "r");
    if (f) { if (!fgets(cur, sizeof(cur), f)) cur[0] = 0; fclose(f); }
    cur[strcspn(cur, "\n")] = 0;
    if (strcmp(cur, UV_UDC) && wtext(p, UV_UDC)) {
        fprintf(stderr, "pkuv: UDC bind write failed: %s\n", strerror(errno));
        return false;
    }
    for (int k = 0; k < UV_FN_COUNT; k++) {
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
    if (!uv.bound) return false;
    for (int k = 0; k < UV_FN_COUNT; k++) if (uv.hidg[k] < 0) return false;
    return true;
}

int uv_emit(int kind, const uint8_t *payload, size_t len) {
    if (kind < 0 || kind >= UV_FN_COUNT || !uv.bound || uv.hidg[kind] < 0) return -1;
    ssize_t w = write(uv.hidg[kind], payload, len);
    return w == (ssize_t)len ? 0 : -1;
}

const char *uv_device(void) { return UV_UDC; }

/* ---------- usbip-real: whole-device passthrough ----------
 *
 * sysfs only: write the busid to usbip-host/bind (+ match_busid so the
 * post-bind reset re-claims it), read usbip_status for attach state.
 * the bind triggers a device reset ~1.3 s later; if a local driver
 * wins the re-enumeration we re-bind with backoff, bounded. */
#define UVR_DRV   "/sys/bus/usb/drivers/usbip-host"
#define UVR_MAXRETRY 3
/* settle window: a usbip bind claims the device, then a usb reset
 * re-enumerates it (~1.3s+ observed, worse on flaky hardware) — during
 * that window the driver bounces through 'usb'/local drivers and a new
 * bind would only queue another reset. match_busid re-claims it on
 * its own once enumeration completes. */
#define UVR_RETRY_MS 6000

static struct {
    char want[16];                /* armed busid, "" = release */
    int  retries;
    uint64_t next_try_ms;
    bool bound;                   /* driver == usbip-host right now */
    bool attached;                /* usbip_status == 2 */
} uvr;

static uint64_t uvr_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static bool uvr_is_bound(const char *busid) {
    char p[PATH_MAX], lnk[PATH_MAX];
    snprintf(p, sizeof(p), "/sys/bus/usb/devices/%s/driver", busid);
    ssize_t n = readlink(p, lnk, sizeof(lnk) - 1);
    return n > 0 && (lnk[n] = 0, strstr(lnk, "usbip-host") != NULL);
}

static int uvr_status(const char *busid) {
    char p[PATH_MAX];
    snprintf(p, sizeof(p), UVR_DRV "/%s/usbip_status", busid);
    FILE *f = fopen(p, "r");
    if (!f) return -1;
    int s = -1;
    if (fscanf(f, "%d", &s) != 1) s = -1;
    fclose(f);
    return s;
}

static void uvr_bind(const char *busid) {
    /* local interface drivers must release the device FIRST: a driver
     * polling its endpoints during the usbip claim stalls ep0, which
     * aborts the claim into a port reset (observed with xpad). unbind
     * every <busid>:<iface> that still has a driver */
    char g[PATH_MAX];
    snprintf(g, sizeof(g), "/sys/bus/usb/devices/%s:*", busid);
    glob_t gl;
    if (!glob(g, 0, NULL, &gl)) {
        for (size_t i = 0; i < gl.gl_pathc; i++) {
            const char *iface = strrchr(gl.gl_pathv[i], '/');
            char drv[PATH_MAX], lnk[PATH_MAX];
            snprintf(drv, sizeof(drv), "%s/driver", gl.gl_pathv[i]);
            ssize_t n = readlink(drv, lnk, sizeof(lnk) - 1);
            if (n <= 0 || !iface) continue;
            lnk[n] = 0;
            const char *dname = strrchr(lnk, '/');
            char up[PATH_MAX];
            snprintf(up, sizeof(up), "/sys/bus/usb/drivers/%s/unbind",
                     dname ? dname + 1 : lnk);
            wtext(up, iface + 1);
        }
        globfree(&gl);
    }
    /* the generic 'usb' device driver still holds the device — the
     * driver-core bind attribute answers EBUSY while a driver is
     * bound (same thing 'usbip bind' does: unbind_other() first) */
    {
        char dp[PATH_MAX], lnk[PATH_MAX];
        snprintf(dp, sizeof(dp), "/sys/bus/usb/devices/%s/driver", busid);
        ssize_t n = readlink(dp, lnk, sizeof(lnk) - 1);
        if (n > 0 && !strstr((lnk[n] = 0, lnk), "usbip-host")) {
            const char *dname = strrchr(lnk, '/');
            char up[PATH_MAX];
            snprintf(up, sizeof(up), "/sys/bus/usb/drivers/%s/unbind",
                     dname ? dname + 1 : lnk);
            wtext(up, (char *)busid);
        }
    }
    /* deconfigure the device before export: the client always issues
     * SET_CONFIGURATION, and some firmwares stall a redundant set_config
     * (observed: Xbox pad answers -EPIPE → client port reset → drop).
     * With bConfigurationValue=0 the client's set_config is the first
     * one and succeeds. Harmless when already unconfigured. */
    {
        char cp[PATH_MAX];
        snprintf(cp, sizeof(cp),
                 "/sys/bus/usb/devices/%s/bConfigurationValue", busid);
        wtext(cp, "0");
    }
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s", busid);
    if (wtext(UVR_DRV "/bind", p) < 0)
        fprintf(stderr, "pkuv: real bind %s FAILED (%m)\n", busid);
    else
        fprintf(stderr, "pkuv: real bind %s\n", busid);
}

static void uvr_match(const char *busid) {
    char line[24];
    snprintf(line, sizeof(line), "add %s", busid);
    wtext(UVR_DRV "/match_busid", line);          /* keep through resets */
}

static void uvr_unbind(const char *busid) {
    /* NEVER 'del' the match_busid entry: del only marks it
     * STUB_BUSID_REMOV and 'add' early-returns on the existing name —
     * the slot stays poisoned and stub_probe refuses every later
     * claim. A leftover ADDED entry is inert (the usb skeleton wins
     * enumeration probes anyway), so just unbind. */
    wtext(UVR_DRV "/unbind", (char *)busid);
    fprintf(stderr, "pkuv: real unbind %s\n", busid);
}

void uvr_wanted(const char *busid) {
    if (busid && !busid[0]) busid = NULL;
    /* release when the armed device loses its link or changed */
    if (uvr.want[0] && (!busid || strcmp(busid, uvr.want))) {
        uvr_unbind(uvr.want);
        uvr.want[0] = 0;
        uvr.retries = 0;
        uvr.bound = uvr.attached = false;
    }
    if (!busid) { uvr.bound = uvr.attached = false; return; }
    if (!uvr.want[0]) {
        snprintf(uvr.want, sizeof(uvr.want), "%s", busid);
        uvr.retries = 0;
        uvr.next_try_ms = 0;
        uvr_match(uvr.want);         /* re-plugs auto-bind while armed */
    }
    /* fresh enumeration ⇒ fresh retry budget: the bind claim never
     * survives a reset (the 'usb' skeleton wins every probe), so a
     * re-plugged device needs another bind attempt */
    {
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "/sys/bus/usb/devices/%s", uvr.want);
        if (access(p, F_OK) != 0) uvr.retries = 0;
    }
    uvr.bound = uvr_is_bound(uvr.want);
    if (!uvr.bound && uvr.retries < UVR_MAXRETRY &&
        uvr_now_ms() >= uvr.next_try_ms) {
        uvr_bind(uvr.want);
        uvr.retries++;
        uvr.next_try_ms = uvr_now_ms() + UVR_RETRY_MS;
    }
}

/* fresh reads — the graph asks these on demand, no recompile lag */
bool uvr_exported(void) {
    return uvr.want[0] && uvr_is_bound(uvr.want) &&
           uvr_status(uvr.want) != 2;
}
bool uvr_attached(void) {
    return uvr.want[0] && uvr_is_bound(uvr.want) &&
           uvr_status(uvr.want) == 2;
}
bool uvr_failed(void) {
    return uvr.want[0] && !uvr.bound && uvr.retries >= UVR_MAXRETRY;
}
const char *uvr_busid(void) { return uvr.want; }
