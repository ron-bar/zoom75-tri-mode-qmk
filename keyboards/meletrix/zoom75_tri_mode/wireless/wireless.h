// Copyright 2026
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Tri-mode (USB / BT1-3 / 2.4G) support for the Meletrix Zoom75 on top of
// QMK's BLUETOOTH_DRIVER = custom. The radio is a CH58x module speaking an AT
// protocol over USART2 (reverse-engineered, see wireless/README.md).
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "action.h"

typedef enum {
    WL_MODE_USB = 0,
    WL_MODE_BT1 = 1,
    WL_MODE_BT2 = 2,
    WL_MODE_BT3 = 3,
    WL_MODE_2G4 = 4,
    WL_MODE_COUNT
} wl_mode_t;

typedef enum {
    WL_LINK_OFF,          // USB mode, module parked in deep sleep
    WL_LINK_BOOTING,      // resetting / probing / configuring the module
    WL_LINK_DISCONNECTED, // wireless mode, no host (next key press reconnects)
    WL_LINK_RECONNECTING, // AT+CONN=3 in progress
    WL_LINK_PAIRING,      // AT+DISCOVER=2 in progress
    WL_LINK_CONNECTED,
    WL_LINK_FAILED,       // module never answered
} wl_link_t;

/* Keycodes (also listed in keymaps/default/via.json as custom keycodes). */
enum zoom75_keycodes {
    WL_BT1 = QK_KB_0, // tap: switch to BT1; hold 3 s: pair BT1
    WL_BT2,           // "
    WL_BT3,           // "
    WL_2G4,           // tap: switch to 2.4G dongle; hold 3 s: pair dongle
    WL_USB,           // use USB when the cable is in (falls back to wireless otherwise)
    WL_BATT,          // types e.g. "BT1 87% 3.98V charging radio V2.0.3"
    WL_OFF,           // radio off + MCU deep sleep now; any key wakes
    WL_PAIR,          // pair the current wireless slot now
    WL_OTA,           // radio firmware update mode (stock: Fn+Right Shift+U); press again to leave
    WL_BATL,          // battery level on F1-F12 for 3 s, also with RGB off (zoom75_tri_mode.c)
};

/* Status for the keymap, the raw-HID battery query and debugging. */
wl_mode_t wl_preferred_mode(void); // what the user selected (saved)
wl_mode_t wl_active_mode(void);    // what is in use now
wl_link_t wl_link_state(void);
bool      wl_wireless_active(void);
bool      wl_usb_present(void);
bool      wl_charging(void);
uint8_t   wl_battery_percent(void); // 0..100, 0xFF = unknown yet
uint16_t  wl_battery_mv(void);      // 0 = unknown

void wl_select_mode(wl_mode_t mode);
void wl_pair(wl_mode_t mode);
void wl_power_off(void);
uint8_t wl_keymap_rev(void); // stored keymap fix level (see keymap_migrate())
void    wl_set_keymap_rev(uint8_t rev, uint8_t keys_fixed);
void wl_ota_toggle(void); // radio firmware update mode on/off (WL_OTA)

bool wl_process_record(uint16_t keycode, keyrecord_t *record);
bool wl_via_command(uint8_t *data, uint8_t length);

/* Used by lpm.c */
bool wl_can_sleep(void);
bool wl_force_sleep(void); // WL_OFF pressed: sleep without waiting for the idle timeout
void wl_before_sleep(void);
void wl_after_wake(bool timed_out);
// Deep sleep should wake by itself after this many ms (0 = only on a key):
// the radio link is dropped then, as stock does after a minute without keys.
uint32_t wl_sleep_timeout_ms(void);
