// Copyright 2022 QMK
// SPDX-License-Identifier: GPL-2.0-or-later
#include "quantum.h"
#include "usb_main.h"
#include "usb_descriptor.h"
#include "wireless/wireless.h"
#include "rgb/zoom75_rgb.h"

void keyboard_post_init_kb(void) {
#ifdef WIRELESS_DEBUG
    // Driver log ("wl:", "md>", "md<") on the QMK console: qmk console / QMK Toolbox.
    debug_enable = true;
#endif
    keyboard_post_init_user();
}

bool process_record_kb(uint16_t keycode, keyrecord_t *record) {
    if (!wl_process_record(keycode, record)) return false;
    return process_record_user(keycode, record);
}

#ifdef VIA_ENABLE
bool via_command_kb(uint8_t *data, uint8_t length) {
    return wl_via_command(data, length);
}
#endif

/*
 * USB stall watchdog (kept from the old fork as a safety net).
 *
 * After the PC slept, the old AT32 OTG driver could come back with the keyboard
 * IN endpoint "busy" forever. Current ChibiOS-Contrib re-enables endpoint IRQs
 * on wakeup, which fixes the cause; this only restarts USB if it ever happens
 * again. While the bus is active the host polls every 1 ms, so a report that
 * has not left after USB_STALL_RESTART_MS means the endpoint is wedged.
 */
#ifdef RGB_MATRIX_ENABLE
static void low_battery_rgb_off_task(void);
#endif

#ifndef USB_STALL_RESTART_MS
#    define USB_STALL_RESTART_MS 1000
#endif

void housekeeping_task_kb(void) {
    static bool     pending = false;
    static uint32_t pending_since;

    bool busy = !wl_wireless_active() && USB_DRIVER.state == USB_ACTIVE && usbGetTransmitStatusI(&USB_DRIVER, KEYBOARD_IN_EPNUM);

    if (!busy) {
        pending = false;
    } else if (!pending) {
        pending       = true;
        pending_since = timer_read32();
    } else if (timer_elapsed32(pending_since) > USB_STALL_RESTART_MS) {
        pending = false;
        restart_usb_driver(&USB_DRIVER);
    }

#ifdef RGB_MATRIX_ENABLE
    low_battery_rgb_off_task();
#endif
    housekeeping_task_user();
}

#ifdef RGB_MATRIX_ENABLE
/*
 * Indicators on top of the current effect (while RGB is on). Mode keys
 * and colours follow stock: Fn+Z / X / C = BT1 (green) / BT2 (blue) /
 * BT3 (yellow), Fn+V = 2.4G (white), Fn+Space = USB.
 *   - Caps Lock on: Caps Lock key white.
 *   - Pairing: the mode key blinks fast in its colour. Reconnecting or no
 *     host: the same, slowly.
 *   - Holding Fn: battery on F1-F10 (10 % per key; green, yellow below 50 %,
 *     red below 20 %; pulses while charging), F11/F12 dark, and the active
 *     mode key lit in its colour.
 *   - On battery below 15 %: Esc blinks red (also while RGB is off, see
 *     low_battery_rgb_off_task()).
 */
#define LAYER_FN 1

static void ind_set(uint8_t row, uint8_t col, uint8_t r, uint8_t g, uint8_t b, uint8_t led_min, uint8_t led_max) {
    uint8_t i = g_led_config.matrix_co[row][col];
    if (i == NO_LED) return;
    RGB_MATRIX_INDICATOR_SET_COLOR(i, r, g, b);
}

// On battery and below 15 %: Esc blinks red, with RGB on or off.
static bool low_battery(void) {
    return !wl_usb_present() && wl_battery_percent() < 15;
}

static uint8_t ind_level(void) {
    uint8_t v = rgb_matrix_get_val();
    return v < 64 ? 64 : v; // indicators stay visible at low brightness
}

// Light the key(s) of a connection mode, scaled to level v (0 = off).
static void mode_key_set(wl_mode_t mode, uint8_t v, uint8_t led_min, uint8_t led_max) {
    switch (mode) {
        case WL_MODE_BT1: ind_set(4, 2, 0, v, 0, led_min, led_max); break;     // Z, green
        case WL_MODE_BT2: ind_set(4, 3, 0, 0, v, led_min, led_max); break;     // X, blue
        case WL_MODE_BT3: ind_set(4, 4, v, v, 0, led_min, led_max); break;     // C, yellow
        case WL_MODE_2G4: ind_set(4, 5, v, v, v, led_min, led_max); break;     // V, white
        default: // USB: the spacebar LEDs
            ind_set(5, 3, v, v, v, led_min, led_max);
            ind_set(5, 6, v, v, v, led_min, led_max);
            ind_set(5, 7, v, v, v, led_min, led_max);
            break;
    }
}

bool rgb_matrix_indicators_advanced_kb(uint8_t led_min, uint8_t led_max) {
    if (!rgb_matrix_indicators_advanced_user(led_min, led_max)) return false;
    uint8_t   v    = ind_level();
    uint32_t  t    = timer_read32();
    bool      fast = (t / 150) & 1;
    bool      slow = (t / 600) & 1;
    wl_mode_t mode = wl_active_mode();
    wl_link_t link = wl_link_state();

    if (host_keyboard_led_state().caps_lock) ind_set(3, 0, v, v, v, led_min, led_max);

    if (mode != WL_MODE_USB) {
        if (link == WL_LINK_PAIRING) {
            mode_key_set(mode, fast ? v : 0, led_min, led_max);
        } else if (link == WL_LINK_RECONNECTING || link == WL_LINK_DISCONNECTED) {
            mode_key_set(mode, slow ? v : 0, led_min, led_max);
        }
    }

    uint8_t pct = wl_battery_percent();
    if (IS_LAYER_ON(LAYER_FN)) {
        mode_key_set(mode, v, led_min, led_max);
        if (pct <= 100) {
            uint8_t n   = (pct + 9) / 10; // 1-10 keys
            uint8_t r   = pct < 50 ? v : 0;
            uint8_t g   = pct < 20 ? 0 : v;
            bool    dim = wl_charging() && slow;
            for (uint8_t k = 0; k < 10; k++) {
                if (k < n) {
                    ind_set(0, 1 + k, dim ? r / 4 : r, dim ? g / 4 : g, 0, led_min, led_max);
                } else {
                    ind_set(0, 1 + k, 0, 0, 0, led_min, led_max);
                }
            }
            // F11 and F12 dark so the bar (F1-F10) reads as the whole row.
            ind_set(0, 11, 0, 0, 0, led_min, led_max);
            ind_set(0, 12, 0, 0, 0, led_min, led_max);
        }
    } else if (low_battery() && slow) {
        ind_set(0, 0, v, 0, 0, led_min, led_max);
    }
    return false;
}

/* The same low-battery blink while RGB is off (Fn+\), when QMK runs no effects
 * or indicators: Esc alone is drawn and flushed here. The LED driver powers its
 * rail only while something is lit, so the dark half of the blink costs nothing. */
static void low_battery_rgb_off_task(void) {
    static bool     lit;
    static uint32_t last_flush;
    bool            want = !rgb_matrix_is_enabled() && low_battery() && ((timer_read32() / 600) & 1);
    uint8_t         esc  = g_led_config.matrix_co[0][0];
    if (esc == NO_LED) return;
    if (want != lit) {
        lit = want;
        rgb_matrix_set_color(esc, want ? ind_level() : 0, 0, 0);
    } else if (!lit || timer_elapsed32(last_flush) < 16) {
        return; // while lit, refresh like the RGB task does (the chips need it)
    }
    last_flush = timer_read32();
    rgb_matrix_update_pwm_buffers();
}
#endif
