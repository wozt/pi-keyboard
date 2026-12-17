#include "tusb.h"
#include "pico/time.h"

#define USB_VID 0x1209u
#define USB_PID 0x0001u
#define USB_BCD 0x0200u

static tusb_desc_device_t const desc_device = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = USB_BCD,
    .bDeviceClass = 0x00,
    .bDeviceSubClass = 0x00,
    .bDeviceProtocol = 0x00,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = USB_VID,
    .idProduct = USB_PID,
    .bcdDevice = 0x0002,
    .iManufacturer = 0x01,
    .iProduct = 0x02,
    .iSerialNumber = 0x03,
    .bNumConfigurations = 0x01
};

uint8_t const *tud_descriptor_device_cb(void) {
    return (uint8_t const *)&desc_device;
}

/* NKRO keyboard: 1 modifier byte + a 128-bit key bitmap (usages 0x00-0x7f,
 * bit i of byte b = usage b*8+i) + the standard 5-bit LED output report.
 * This is the design used by real NKRO mechanical keyboards. In boot
 * protocol mode the firmware converts the bitmap to the fixed 8-byte boot
 * format, so BIOS/UEFI keeps working. */
static uint8_t const desc_hid_report_keyboard[] = {
    HID_USAGE_PAGE(HID_USAGE_PAGE_DESKTOP),
    HID_USAGE(HID_USAGE_DESKTOP_KEYBOARD),
    HID_COLLECTION(HID_COLLECTION_APPLICATION),
        /* byte 0: 8 modifier bits */
        HID_USAGE_PAGE(HID_USAGE_PAGE_KEYBOARD),
        HID_USAGE_MIN(224),
        HID_USAGE_MAX(231),
        HID_LOGICAL_MIN(0),
        HID_LOGICAL_MAX(1),
        HID_REPORT_COUNT(8),
        HID_REPORT_SIZE(1),
        HID_INPUT(HID_DATA | HID_VARIABLE | HID_ABSOLUTE),
        /* bytes 1-16: bitmap of usages 0x00-0x7f */
        HID_USAGE_PAGE(HID_USAGE_PAGE_KEYBOARD),
        HID_USAGE_MIN(0),
        HID_USAGE_MAX(127),
        HID_LOGICAL_MIN(0),
        HID_LOGICAL_MAX(1),
        HID_REPORT_COUNT(128),
        HID_REPORT_SIZE(1),
        HID_INPUT(HID_DATA | HID_VARIABLE | HID_ABSOLUTE),
        /* output: 5 LED bits + padding */
        HID_USAGE_PAGE(HID_USAGE_PAGE_LED),
        HID_USAGE_MIN(1),
        HID_USAGE_MAX(5),
        HID_REPORT_COUNT(5),
        HID_REPORT_SIZE(1),
        HID_OUTPUT(HID_DATA | HID_VARIABLE | HID_ABSOLUTE),
        HID_REPORT_COUNT(1),
        HID_REPORT_SIZE(3),
        HID_OUTPUT(HID_CONSTANT),
    HID_COLLECTION_END
};

static uint8_t const desc_hid_report_consumer[] = {
    TUD_HID_REPORT_DESC_CONSUMER()
};

/* boot mouse: buttons + dx + dy + wheel, relative */
static uint8_t const desc_hid_report_mouse[] = {
    TUD_HID_REPORT_DESC_MOUSE()
};

/* HID Gamepad: 15 button usages (with C/Z reservations), a Hat switch,
 * four signed sticks and two unsigned triggers.  The report is 16 bytes. */
static uint8_t const desc_hid_report_gamepad[] = {
    HID_USAGE_PAGE(HID_USAGE_PAGE_DESKTOP),
    HID_USAGE(HID_USAGE_DESKTOP_GAMEPAD),
    HID_COLLECTION(HID_COLLECTION_APPLICATION),
        HID_USAGE_PAGE(HID_USAGE_PAGE_BUTTON),
        HID_USAGE_MIN(1), HID_USAGE_MAX(15),
        HID_LOGICAL_MIN(0), HID_LOGICAL_MAX(1),
        HID_REPORT_COUNT(15), HID_REPORT_SIZE(1),
        HID_INPUT(HID_DATA | HID_VARIABLE | HID_ABSOLUTE),
        HID_REPORT_COUNT(1), HID_REPORT_SIZE(1), HID_INPUT(HID_CONSTANT),
        HID_USAGE_PAGE(HID_USAGE_PAGE_DESKTOP),
        HID_USAGE(HID_USAGE_DESKTOP_HAT_SWITCH),
        HID_LOGICAL_MIN(0), HID_LOGICAL_MAX(7),
        HID_PHYSICAL_MIN(0), HID_PHYSICAL_MAX_N(315, 2), HID_UNIT(0x14),
        HID_REPORT_COUNT(1), HID_REPORT_SIZE(4),
        HID_INPUT(HID_DATA | HID_VARIABLE | HID_ABSOLUTE | HID_NULL_STATE),
        HID_REPORT_COUNT(1), HID_REPORT_SIZE(4), HID_INPUT(HID_CONSTANT),
        HID_REPORT_COUNT(1), HID_REPORT_SIZE(8), HID_INPUT(HID_CONSTANT),
        HID_USAGE_PAGE(HID_USAGE_PAGE_DESKTOP),
        HID_USAGE(HID_USAGE_DESKTOP_X), HID_USAGE(HID_USAGE_DESKTOP_Y),
        HID_USAGE(HID_USAGE_DESKTOP_RX), HID_USAGE(HID_USAGE_DESKTOP_RY),
        HID_LOGICAL_MIN_N(0x8001, 2), HID_LOGICAL_MAX_N(0x7fff, 2),
        HID_REPORT_COUNT(4), HID_REPORT_SIZE(16),
        HID_INPUT(HID_DATA | HID_VARIABLE | HID_ABSOLUTE),
        HID_USAGE(HID_USAGE_DESKTOP_Z), HID_USAGE(HID_USAGE_DESKTOP_RZ),
        HID_LOGICAL_MIN(0), HID_LOGICAL_MAX_N(0xffff, 2),
        HID_REPORT_COUNT(2), HID_REPORT_SIZE(16),
        HID_INPUT(HID_DATA | HID_VARIABLE | HID_ABSOLUTE),
    HID_COLLECTION_END
};

uint8_t const *tud_hid_descriptor_report_cb(uint8_t instance) {
    if (instance == 0) return desc_hid_report_keyboard;
    if (instance == 1) return desc_hid_report_consumer;
    if (instance == 2) return desc_hid_report_mouse;
    return desc_hid_report_gamepad;
}

enum {
    ITF_NUM_HID_KEYBOARD,
    ITF_NUM_HID_CONSUMER,
    ITF_NUM_HID_MOUSE,
    ITF_NUM_HID_GAMEPAD0,
    ITF_NUM_HID_GAMEPAD1,
    ITF_NUM_HID_GAMEPAD2,
    ITF_NUM_HID_GAMEPAD3,
    ITF_NUM_HID_GAMEPAD4,
    ITF_NUM_HID_GAMEPAD5,
    ITF_NUM_HID_GAMEPAD6,
    ITF_NUM_HID_GAMEPAD7,
    ITF_NUM_TOTAL
};

#define CONFIG_TOTAL_LEN (TUD_CONFIG_DESC_LEN + 11 * TUD_HID_DESC_LEN)
#define EPNUM_HID_KEYBOARD 0x81u
#define EPNUM_HID_CONSUMER 0x82u
#define EPNUM_HID_MOUSE 0x83u
#define EPNUM_HID_GAMEPAD0 0x84u
#define GP_MAX 8u

/* the config descriptor is built at runtime: only as many gamepad
 * interfaces as the daemon currently routes (PK_MSG_GP_COUNT) —
 * a gamepad port per live source, no fixed bank of eight */
static uint8_t gp_count = GP_MAX;
static uint8_t desc_config_dyn[CONFIG_TOTAL_LEN];
static uint16_t desc_config_len;
static bool usb_want = true;   /* pk_usb_set_id gates enumeration on
                                * solicitation — set_gpcount must not
                                * re-attach a deliberately detached gadget */
/* a reshape (gpcount, product string, solicit change) re-enumerates by
 * cycling the pullup — but a same-cycle disconnect+connect is a
 * microsecond blip the host hub never registers, so it keeps stale
 * descriptors. keep the pullup down ~120ms so the host really drops
 * the device, then re-attach. */
static uint32_t replug_at_ms;

static void usb_reattach(void) {
    tud_disconnect();
    replug_at_ms = to_ms_since_boot(get_absolute_time()) + 120;
}

/* host vbus edge from the sense in main.c — self-powered semantics:
 * pullup follows the cable. the re-attach is UNCONDITIONAL: the
 * enumeration itself is the plug detection (mount_cb pushes USB_LINK
 * so the daemon can switch to usb) — gating it on usb_want would make
 * the cable invisible after a daemon-initiated detach. if the path
 * isn't solicited the daemon answers USB_ID "" and we detach again */
void pk_usb_cable(int up) {
    if (!up) {
        replug_at_ms = 0;
        tud_disconnect();
    } else {
        replug_at_ms = 0;   /* real plug — any pending reshape window is moot */
        tud_connect();
    }
}

/* core0: fire the deferred re-attach — only while solicited + vbus up */
void pk_usb_task(int vbus_up) {
    if (replug_at_ms &&
        (int32_t)(to_ms_since_boot(get_absolute_time()) - replug_at_ms) >= 0) {
        replug_at_ms = 0;
        if (usb_want && vbus_up) tud_connect();
    }
}

static const uint8_t blk_kbd[] = {
    TUD_HID_DESCRIPTOR(ITF_NUM_HID_KEYBOARD, 0, HID_ITF_PROTOCOL_KEYBOARD,
                       sizeof(desc_hid_report_keyboard), EPNUM_HID_KEYBOARD, CFG_TUD_HID_EP_BUFSIZE, 1),
};
static const uint8_t blk_cons[] = {
    TUD_HID_DESCRIPTOR(ITF_NUM_HID_CONSUMER, 0, HID_ITF_PROTOCOL_NONE,
                       sizeof(desc_hid_report_consumer), EPNUM_HID_CONSUMER, CFG_TUD_HID_EP_BUFSIZE, 1),
};
static const uint8_t blk_mouse[] = {
    TUD_HID_DESCRIPTOR(ITF_NUM_HID_MOUSE, 0, HID_ITF_PROTOCOL_MOUSE,
                       sizeof(desc_hid_report_mouse), EPNUM_HID_MOUSE, CFG_TUD_HID_EP_BUFSIZE, 1),
};
static const uint8_t blk_gp[] = {
    /* gamepads poll at 4ms — 8 endpoints at 1ms starve the hub's
     * transaction translator and dilute the mouse's own polling */
    TUD_HID_DESCRIPTOR(0, 0, HID_ITF_PROTOCOL_NONE,
                       sizeof(desc_hid_report_gamepad), 0, CFG_TUD_HID_EP_BUFSIZE, 4),
};

static void build_config_desc(void) {
    static const uint8_t cfg_head[] = {
        TUD_CONFIG_DESCRIPTOR(1, 0, 0, 0, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
    };
    uint8_t *w = desc_config_dyn;
    memcpy(w, cfg_head, sizeof(cfg_head));               w += sizeof(cfg_head);
    memcpy(w, blk_kbd, sizeof(blk_kbd));                 w += sizeof(blk_kbd);
    memcpy(w, blk_cons, sizeof(blk_cons));               w += sizeof(blk_cons);
    memcpy(w, blk_mouse, sizeof(blk_mouse));             w += sizeof(blk_mouse);
    for (uint8_t i = 0; i < gp_count; i++) {
        memcpy(w, blk_gp, sizeof(blk_gp));
        w[2] = (uint8_t)(ITF_NUM_HID_GAMEPAD0 + i);      /* bInterfaceNumber */
        w[20] = (uint8_t)(EPNUM_HID_GAMEPAD0 + i);       /* bEndpointAddress */
        w += sizeof(blk_gp);
    }
    desc_config_len = (uint16_t)(w - desc_config_dyn);
    desc_config_dyn[2] = (uint8_t)(desc_config_len & 0xff);
    desc_config_dyn[3] = (uint8_t)(desc_config_len >> 8);
    desc_config_dyn[4] = (uint8_t)(3 + gp_count);        /* bNumInterfaces */
}

uint8_t pk_usb_gpcount_get(void) {
    return gp_count;
}

void pk_usb_set_gpcount(uint8_t n) {
    if (n > GP_MAX) n = GP_MAX;
    if (n == gp_count) return;
    gp_count = n;
    build_config_desc();
    usb_reattach();               /* re-enumerate under the new shape */
}

uint8_t const *tud_descriptor_configuration_cb(uint8_t index) {
    (void)index;
    if (!desc_config_len) build_config_desc();
    return desc_config_dyn;
}

/* product string is mutable: the daemon drives the identity via
 * PK_MSG_USB_ID so the gadget shows the feeding aggregator's name +
 * the transport tag, and stays detached while the path isn't
 * solicited (no zombie device on the host) */
static char usb_product[32] = "pico-keyboard";

static char const *string_desc_arr[] = {
    (const char[]){0x09, 0x04},
    "pi-keyboard project",
    usb_product,
    "PK0001-TEST",
};

static uint16_t desc_str[32];

void pk_usb_set_id(const char *prod) {
    bool want = prod && prod[0];
    bool chg = want && strncmp(usb_product, prod, sizeof(usb_product) - 1);
    if (chg) snprintf(usb_product, sizeof(usb_product), "%s", prod);
    if (!chg && want == usb_want) return;
    usb_want = want;
    if (want) usb_reattach();
    else { replug_at_ms = 0; tud_disconnect(); }
}

uint16_t const *tud_descriptor_string_cb(uint8_t index, uint16_t langid) {
    (void)langid;
    size_t chr_count;
    if (index == 0) {
        memcpy(&desc_str[1], string_desc_arr[0], 2);
        chr_count = 1;
    } else {
        if (index >= sizeof(string_desc_arr) / sizeof(string_desc_arr[0])) return NULL;
        const char *str = string_desc_arr[index];
        chr_count = strlen(str);
        if (chr_count > 31) chr_count = 31;
        for (size_t i = 0; i < chr_count; i++) desc_str[1 + i] = (uint8_t)str[i];
    }
    desc_str[0] = (uint16_t)((TUSB_DESC_STRING << 8) | (2 * chr_count + 2));
    return desc_str;
}
