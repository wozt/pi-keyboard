/*
 * Linux input event code -> USB HID usage translation.
 * Static tables, no allocation. Sources: linux/input-event-codes.h and
 * USB HID Usage Tables 1.4 (keyboard page 0x07, consumer page 0x0C).
 */
#ifndef PK_KEYMAP_H
#define PK_KEYMAP_H

#include <linux/input.h>
#include <stdint.h>

/* modifier bits in the HID boot keyboard report */
static inline uint8_t pk_linux_to_hid_modifier(uint16_t code) {
    switch (code) {
        case KEY_LEFTCTRL:   return 0x01;
        case KEY_LEFTSHIFT:  return 0x02;
        case KEY_LEFTALT:    return 0x04;
        case KEY_LEFTMETA:   return 0x08;
        case KEY_RIGHTCTRL:  return 0x10;
        case KEY_RIGHTSHIFT: return 0x20;
        case KEY_RIGHTALT:   return 0x40;
        case KEY_RIGHTMETA:  return 0x80;
        default: return 0;
    }
}

/* keyboard page usage, 0 when the key is not a keyboard-page key */
static inline uint8_t pk_linux_to_hid(uint16_t code) {
    if (code >= KEY_1 && code <= KEY_9) return (uint8_t)(0x1e + (code - KEY_1));
    switch (code) {
        case KEY_A: return 0x04;
        case KEY_B: return 0x05;
        case KEY_C: return 0x06;
        case KEY_D: return 0x07;
        case KEY_E: return 0x08;
        case KEY_F: return 0x09;
        case KEY_G: return 0x0a;
        case KEY_H: return 0x0b;
        case KEY_I: return 0x0c;
        case KEY_J: return 0x0d;
        case KEY_K: return 0x0e;
        case KEY_L: return 0x0f;
        case KEY_M: return 0x10;
        case KEY_N: return 0x11;
        case KEY_O: return 0x12;
        case KEY_P: return 0x13;
        case KEY_Q: return 0x14;
        case KEY_R: return 0x15;
        case KEY_S: return 0x16;
        case KEY_T: return 0x17;
        case KEY_U: return 0x18;
        case KEY_V: return 0x19;
        case KEY_W: return 0x1a;
        case KEY_X: return 0x1b;
        case KEY_Y: return 0x1c;
        case KEY_Z: return 0x1d;
        case KEY_0:          return 0x27;
        case KEY_ENTER:      return 0x28;
        case KEY_ESC:        return 0x29;
        case KEY_BACKSPACE:  return 0x2a;
        case KEY_TAB:        return 0x2b;
        case KEY_SPACE:      return 0x2c;
        case KEY_MINUS:      return 0x2d;
        case KEY_EQUAL:      return 0x2e;
        case KEY_LEFTBRACE:  return 0x2f;
        case KEY_RIGHTBRACE: return 0x30;
        case KEY_BACKSLASH:  return 0x31;
        case KEY_SEMICOLON:  return 0x33;
        case KEY_APOSTROPHE: return 0x34;
        case KEY_GRAVE:      return 0x35;
        case KEY_COMMA:      return 0x36;
        case KEY_DOT:        return 0x37;
        case KEY_SLASH:      return 0x38;
        case KEY_CAPSLOCK:   return 0x39;
        case KEY_F1:         return 0x3a;
        case KEY_F2:         return 0x3b;
        case KEY_F3:         return 0x3c;
        case KEY_F4:         return 0x3d;
        case KEY_F5:         return 0x3e;
        case KEY_F6:         return 0x3f;
        case KEY_F7:         return 0x40;
        case KEY_F8:         return 0x41;
        case KEY_F9:         return 0x42;
        case KEY_F10:        return 0x43;
        case KEY_F11:        return 0x44;
        case KEY_F12:        return 0x45;
        case KEY_SYSRQ:      return 0x46;
        case KEY_SCROLLLOCK: return 0x47;
        case KEY_PAUSE:      return 0x48;
        case KEY_INSERT:     return 0x49;
        case KEY_HOME:       return 0x4a;
        case KEY_PAGEUP:     return 0x4b;
        case KEY_DELETE:     return 0x4c;
        case KEY_END:        return 0x4d;
        case KEY_PAGEDOWN:   return 0x4e;
        case KEY_RIGHT:      return 0x4f;
        case KEY_LEFT:       return 0x50;
        case KEY_DOWN:       return 0x51;
        case KEY_UP:         return 0x52;
        case KEY_NUMLOCK:    return 0x53;
        case KEY_KPSLASH:    return 0x54;
        case KEY_KPASTERISK: return 0x55;
        case KEY_KPMINUS:    return 0x56;
        case KEY_KPPLUS:     return 0x57;
        case KEY_KPENTER:    return 0x58;
        case KEY_KP1:        return 0x59;
        case KEY_KP2:        return 0x5a;
        case KEY_KP3:        return 0x5b;
        case KEY_KP4:        return 0x5c;
        case KEY_KP5:        return 0x5d;
        case KEY_KP6:        return 0x5e;
        case KEY_KP7:        return 0x5f;
        case KEY_KP8:        return 0x60;
        case KEY_KP9:        return 0x61;
        case KEY_KP0:        return 0x62;
        case KEY_KPDOT:      return 0x63;
        case KEY_102ND:      return 0x64;
        case KEY_COMPOSE:    return 0x65;
        case KEY_KPEQUAL:    return 0x67;
        case KEY_F13:        return 0x68;
        case KEY_F14:        return 0x69;
        case KEY_F15:        return 0x6a;
        case KEY_F16:        return 0x6b;
        case KEY_F17:        return 0x6c;
        case KEY_F18:        return 0x6d;
        case KEY_F19:        return 0x6e;
        case KEY_F20:        return 0x6f;
        case KEY_F21:        return 0x70;
        case KEY_F22:        return 0x71;
        case KEY_F23:        return 0x72;
        case KEY_F24:        return 0x73;
        case KEY_KPLEFTPAREN:  return 0xb6;
        case KEY_KPRIGHTPAREN: return 0xb7;
        default: return 0;
    }
}

/* consumer page usage (16 bits), 0 when not a consumer control */
static inline uint16_t pk_linux_to_consumer(uint16_t code) {
    switch (code) {
        case KEY_POWER:         return 0x0030;
        case KEY_SLEEP:         return 0x0032;
        case KEY_WAKEUP:        return 0x0083;
        case KEY_MUTE:          return 0x00e2;
        case KEY_VOLUMEUP:      return 0x00e9;
        case KEY_VOLUMEDOWN:    return 0x00ea;
        case KEY_PLAYPAUSE:     return 0x00cd;
        case KEY_STOPCD:        return 0x00b7;
        case KEY_NEXTSONG:      return 0x00b5;
        case KEY_PREVIOUSSONG:  return 0x00b6;
        case KEY_FASTFORWARD:   return 0x00b3;
        case KEY_REWIND:        return 0x00b4;
        case KEY_RECORD:        return 0x00b2;
        case KEY_EJECTCD:       return 0x00b8;
        case KEY_HOMEPAGE:      return 0x0223;
        case KEY_BACK:          return 0x0224;
        case KEY_FORWARD:       return 0x0225;
        case KEY_REFRESH:       return 0x0227;
        case KEY_BOOKMARKS:     return 0x022a;
        case KEY_SEARCH:        return 0x0221;
        case KEY_MAIL:          return 0x018a;
        case KEY_CALC:          return 0x0192;
        case KEY_COMPUTER:      return 0x0194;
        case KEY_FILE:          return 0x0194;
        case KEY_BRIGHTNESSUP:   return 0x006f;
        case KEY_BRIGHTNESSDOWN: return 0x0070;
        default: return 0;
    }
}

#endif
