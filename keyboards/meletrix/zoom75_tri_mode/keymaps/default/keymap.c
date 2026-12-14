// Copyright 2023 meletrix
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Default keymap: the stock layout and Fn shortcuts (decoded from the stock
// firmware), plus Fn+Esc (bootloader) and Fn+B (type the battery level).

#include QMK_KEYBOARD_H
#include "wireless/wireless.h"

enum layers {
    _BASE,
    _FN,    // hold Fn
    _FN2,   // hold Fn + Right Shift
    _SPARE, // free for VIA
};

/*
 * Fn layer (stock unless marked *):
 *   Fn+Z / X / C   Bluetooth 1 / 2 / 3   tap: switch, hold 3 s: pair
 *   Fn+V           2.4G dongle           tap: switch, hold 3 s: pair
 *   Fn+Space       USB (wired)
 *   Fn+Caps Lock   off (radio off, deep sleep; any key wakes)
 *   Fn+\           RGB on/off            Fn+]          next effect
 *   Fn+Enter *     battery on F1-F12 for 3 s (also with RGB off)
 *   Fn+P / ;       hue + / -             Fn+[ / '      saturation + / -
 *   Fn+Up / Down   brightness + / -      Fn+Right/Left speed + / -
 *   Fn+Q / W       Windows / Mac mode (Mac swaps Alt and Cmd)
 *   Fn+Left Win    Windows key lock
 *   Fn+F1 / F2     screen brightness     Fn+F7..F12    media, mute, volume
 *   Fn+Right Shift+R  factory reset (clears settings and VIA keymap)
 *   Fn+Right Shift+U  radio firmware update mode (Meletrix phone app); again to leave
 *   Fn+Esc *       bootloader (for flashing)
 *   Fn+B *         type the connection, battery and radio version, e.g. "2.4G 87% 3.98V radio V2.0.3"
 *   Fn+knob *      RGB brightness
 * Holding Fn shows the battery on F1-F12 and the active mode key.
 */

const uint16_t PROGMEM keymaps[][MATRIX_ROWS][MATRIX_COLS] = {
    [_BASE] = LAYOUT(
        KC_ESC,  KC_F1,   KC_F2,   KC_F3,   KC_F4,   KC_F5,   KC_F6,   KC_F7,   KC_F8,   KC_F9,   KC_F10,  KC_F11,  KC_F12,  KC_F13,  KC_MUTE,
        KC_GRV,  KC_1,    KC_2,    KC_3,    KC_4,    KC_5,    KC_6,    KC_7,    KC_8,    KC_9,    KC_0,    KC_MINS, KC_EQL,  KC_BSPC, KC_BSPC, KC_DEL,
        KC_TAB,  KC_Q,    KC_W,    KC_E,    KC_R,    KC_T,    KC_Y,    KC_U,    KC_I,    KC_O,    KC_P,    KC_LBRC, KC_RBRC, KC_BSLS,          KC_PGUP,
        KC_CAPS, KC_A,    KC_S,    KC_D,    KC_F,    KC_G,    KC_H,    KC_J,    KC_K,    KC_L,    KC_SCLN, KC_QUOT, KC_ENT,                    KC_PGDN,
        KC_LSFT, KC_LSFT, KC_Z,    KC_X,    KC_C,    KC_V,    KC_B,    KC_N,    KC_M,    KC_COMM, KC_DOT,  KC_SLSH, KC_RSFT, KC_UP,
        KC_LCTL, KC_LGUI, KC_LALT,          KC_SPC,           KC_SPC,           KC_SPC,           KC_RALT, MO(_FN),  KC_LEFT, KC_DOWN, KC_RGHT
    ),
    [_FN] = LAYOUT(
        QK_BOOT, KC_BRID, KC_BRIU, _______, _______, _______, _______, KC_MPRV, KC_MPLY, KC_MNXT, KC_MUTE, KC_VOLD, KC_VOLU, _______, _______,
        _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______,
        _______, AG_NORM, AG_SWAP, _______, _______, _______, _______, _______, _______, _______, RM_HUEU, RM_SATU, RM_NEXT, RM_TOGG,          _______,
        WL_OFF,  _______, _______, _______, _______, _______, _______, _______, _______, _______, RM_HUED, RM_SATD, WL_BATL,                   _______,
        _______, _______, WL_BT1,  WL_BT2,  WL_BT3,  WL_2G4,  WL_BATT, _______, _______, _______, _______, _______, MO(_FN2), RM_VALU,
        _______, GU_TOGG, _______,          WL_USB,           WL_USB,           WL_USB,           _______, _______, RM_SPDD, RM_VALD, RM_SPDU
    ),
    [_FN2] = LAYOUT(
        _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______,
        _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______,
        _______, _______, _______, _______, EE_CLR,  _______, _______, WL_OTA,  _______, _______, _______, _______, _______, _______,          _______,
        _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______,                   _______,
        _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______,
        _______, _______, _______,          _______,          _______,          _______,          _______, _______, _______, _______, _______
    ),
    [_SPARE] = LAYOUT(
        _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______,
        _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______,
        _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______,          _______,
        _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______,                   _______,
        _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______, _______,
        _______, _______, _______,          _______,          _______,          _______,          _______, _______, _______, _______, _______
    ),
};

#if defined(ENCODER_MAP_ENABLE)
const uint16_t PROGMEM encoder_map[][NUM_ENCODERS][NUM_DIRECTIONS] = {
    [_BASE]  = { ENCODER_CCW_CW(KC_VOLD, KC_VOLU) },
    [_FN]    = { ENCODER_CCW_CW(RM_VALD, RM_VALU) },
    [_FN2]   = { ENCODER_CCW_CW(_______, _______) },
    [_SPARE] = { ENCODER_CCW_CW(_______, _______) },
};
#endif
