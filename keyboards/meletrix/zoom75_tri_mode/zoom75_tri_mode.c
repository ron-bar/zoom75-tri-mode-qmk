// Copyright 2022 QMK
// SPDX-License-Identifier: GPL-2.0-or-later
#include "quantum.h"
#include "usb_main.h"
#include "usb_descriptor.h"
#include "wireless/wireless.h"
#include "rgb/zoom75_rgb.h"
#ifdef RGB_MATRIX_ENABLE
#    include "lib/lib8tion/lib8tion.h" // sin8, scale8 (charge breathing)
#endif

#ifdef DYNAMIC_KEYMAP_ENABLE
#    include "dynamic_keymap.h"
#    include "keymap_introspection.h"
/*
 * VIA keeps the keymap in EEPROM, and quantum/via.c only resets it when the
 * firmware was built on another day. After updating to a build from the same
 * day as the last reset, keys added to keymap.c since then are still
 * "transparent" (KC_TRNS) in the stored keymap: Fn+Enter typed Enter instead
 * of showing the battery. Once per revision, copy each newly added keycode
 * from keymap.c into the stored keymap where that position is still KC_TRNS.
 * A key the user remapped to something else in VIA is left alone.
 *   rev 1: WL_BATL (Fn+Enter, v1.1.0)
 */
#    define KEYMAP_REV 1

#    ifdef VIA_ENABLE
#        include "nvm_via.h"
static bool bcd_ok(uint8_t b, uint8_t lo, uint8_t hi) {
    if ((b >> 4) > 9 || (b & 15) > 9) return false;
    uint8_t v = (b >> 4) * 10 + (b & 15);
    return v >= lo && v <= hi;
}

/*
 * Keep VIA's keymap and macros across firmware updates. Stock QMK erases them
 * whenever the new firmware was built on another day (the EEPROM magic is the
 * build date), which silently undid the user's VIA remaps on every update.
 * Runs before via_init()'s check: if VIA had finished setting up its data
 * (its magic is a real date; it is written last, and is FF FF FF during a
 * reset), accept it as valid for this build too. New keys still reach the
 * stored keymap through keymap_migrate(). A change to the layer count or
 * matrix would need a real reset: do it there with eeconfig_init_via().
 * A full EEPROM clear (Bootmagic: hold Esc while plugging in) still resets.
 */
void via_init_kb(void) {
    uint8_t m0, m1, m2;
    nvm_via_read_magic(&m0, &m1, &m2);
    if (!via_eeprom_is_valid() && bcd_ok(m0, 0, 99) && bcd_ok(m1, 1, 12) && bcd_ok(m2, 1, 31)) {
        via_eeprom_set_valid(true);
    }
}
#    endif
static void keymap_migrate(void) {
    if (wl_keymap_rev() >= KEYMAP_REV) return;
    uint8_t fixed  = 0;
    uint8_t layers = MIN(dynamic_keymap_get_layer_count(), keymap_layer_count_raw());
    for (uint8_t l = 0; l < layers; l++) {
        for (uint8_t r = 0; r < MATRIX_ROWS; r++) {
            for (uint8_t c = 0; c < MATRIX_COLS; c++) {
                if (keycode_at_keymap_location_raw(l, r, c) == WL_BATL && dynamic_keymap_get_keycode(l, r, c) == KC_TRNS) {
                    dynamic_keymap_set_keycode(l, r, c, WL_BATL);
                    fixed++;
                }
            }
        }
    }
    wl_set_keymap_rev(KEYMAP_REV, fixed);
}
#endif

void keyboard_post_init_kb(void) {
#ifdef DYNAMIC_KEYMAP_ENABLE
    keymap_migrate();
#endif
#ifdef WIRELESS_DEBUG
    // Driver log ("wl:", "md>", "md<") on the QMK console: qmk console / QMK Toolbox.
    debug_enable = true;
#endif
    keyboard_post_init_user();
}

#ifdef RGB_MATRIX_ENABLE
static uint32_t battery_show_until; // WL_BATL: battery bar until then (0 = off)
#endif

bool process_record_kb(uint16_t keycode, keyrecord_t *record) {
    if (keycode == WL_BATL) {
#ifdef RGB_MATRIX_ENABLE
        if (record->event.pressed) battery_show_until = timer_read32() + 3000;
#endif
        return false;
    }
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
static void rgb_off_task(void);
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
    rgb_off_task();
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
 *   - Holding Fn, or for 3 s after Fn+Enter (WL_BATL): battery on F1-F12
 *     (~8 % per key; green, yellow below 50 %, red below 20 %; pulses while
 *     charging) and the active mode key lit in its colour.
 *   - Cable in: F1-F12 breathe white while charging, solid green when full.
 *   - On battery below 15 %: Esc blinks red.
 *   With RGB off (Fn+\), all of these except the Fn-held bar still show: see
 *   rgb_off_task().
 */
#define LAYER_FN 1

static void ind_set(uint8_t row, uint8_t col, uint8_t r, uint8_t g, uint8_t b, uint8_t led_min, uint8_t led_max) {
    uint8_t i = g_led_config.matrix_co[row][col];
    if (i == NO_LED) return;
    RGB_MATRIX_INDICATOR_SET_COLOR(i, r, g, b);
}

static bool status_overlay(bool fn_held, uint8_t v, uint8_t led_min, uint8_t led_max);

static bool battery_shown(void) {
    return battery_show_until && !timer_expired32(timer_read32(), battery_show_until);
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

// Battery on F1-F12 (12 keys, ~8 % each, rounded up) and the active mode key
// in its colour.
static void battery_bar(uint8_t v, uint8_t led_min, uint8_t led_max) {
    uint8_t pct = wl_battery_percent();
    mode_key_set(wl_active_mode(), v, led_min, led_max);
    if (pct > 100) return; // not known yet
    uint8_t n   = (pct * 12 + 99) / 100; // 1-12 keys
    uint8_t r   = pct < 50 ? v : 0;
    uint8_t g   = pct < 20 ? 0 : v;
    bool    dim = wl_charging() && ((timer_read32() / 600) & 1);
    for (uint8_t k = 0; k < 12; k++) {
        if (k < n) {
            ind_set(0, 1 + k, dim ? r / 4 : r, dim ? g / 4 : g, 0, led_min, led_max);
        } else {
            ind_set(0, 1 + k, 0, 0, 0, led_min, led_max);
        }
    }
}

// Cable in: F1-F12 breathe white while charging, solid green once the charger
// reports done. Returns false when there is nothing to show.
static bool charge_row(uint8_t v, uint8_t led_min, uint8_t led_max) {
    if (!wl_usb_present()) return false;
    uint8_t r, g, b;
    if (wl_charging()) {
        uint8_t s = sin8((timer_read32() / 16) & 0xFF); // ~4 s per breath
        r = g = b = scale8(v, scale8(s, s));             // squared: smoother to the eye near dark
    } else if (wl_battery_percent() >= 90 && wl_battery_percent() <= 100) {
        r = b = 0;
        g     = v; // the charger has stopped: full
    } else {
        return false; // not charging and not full (charger fault, or no reading yet)
    }
    for (uint8_t k = 1; k <= 12; k++) ind_set(0, k, r, g, b, led_min, led_max);
    return true;
}

// Battery and charge feedback, drawn with RGB on (indicators) or off
// (rgb_off_task). Returns false when nothing is drawn.
static bool status_overlay(bool fn_held, uint8_t v, uint8_t led_min, uint8_t led_max) {
    if (fn_held || battery_shown()) {
        battery_bar(v, led_min, led_max);
        return true;
    }
    if (charge_row(v, led_min, led_max)) return true;
    if (low_battery() && ((timer_read32() / 600) & 1)) {
        ind_set(0, 0, v, 0, 0, led_min, led_max);
        return true;
    }
    return false;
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

    status_overlay(IS_LAYER_ON(LAYER_FN), v, led_min, led_max);
    return false;
}

/* While RGB is off (Fn+\) QMK runs no effects or indicators, so the overlay
 * above (Fn+Enter battery bar, charge row, low-battery blink) is drawn and
 * flushed here on an otherwise dark board. The LED driver powers its rail only
 * while something is lit, so a dark board costs nothing. */
static bool overlay_drawn;

static void rgb_off_clear(void) {
    if (!overlay_drawn) return;
    overlay_drawn = false;
    rgb_matrix_set_color_all(0, 0, 0);
    rgb_matrix_update_pwm_buffers();
}

static void rgb_off_task(void) {
    static uint32_t last_flush;
    if (rgb_matrix_is_enabled()) {
        overlay_drawn = false; // the RGB task owns the LEDs
        return;
    }
    if (overlay_drawn && timer_elapsed32(last_flush) < 16) return; // refresh like the RGB task (the chips need it)
    rgb_matrix_set_color_all(0, 0, 0);
    if (!status_overlay(false, ind_level(), 0, RGB_MATRIX_LED_COUNT)) {
        rgb_off_clear(); // flushes the dark frame once
        return;
    }
    overlay_drawn = true;
    last_flush    = timer_read32();
    rgb_matrix_update_pwm_buffers();
}

// USB suspend (host asleep): the main loop stops, so don't leave the overlay lit.
void suspend_power_down_kb(void) {
    rgb_off_clear();
    suspend_power_down_user();
}
#endif
