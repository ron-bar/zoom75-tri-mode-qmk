// Copyright 2024 MHooijberg <https://github.com/MHooijberg>
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// External clock configuration
#undef AT32_HEXTCLK
#define AT32_HEXTCLK 16000000

// Encoder configuration
#undef ENCODER_MAP_KEY_DELAY
#define ENCODER_MAP_KEY_DELAY 10

/* ---------------------------------------------------------------------------
 * Wireless (CH58x tri-mode module on USART2). See wireless/README.md.
 * ------------------------------------------------------------------------- */
#define WIRELESS_SD            SD2
#define WIRELESS_TX_PIN        A2   // USART2_TX -> module RX (also the wake pulse line)
#define WIRELESS_RX_PIN        A3   // USART2_RX <- module TX
#define WIRELESS_RESET_PIN     C2   // module reset, active low
#define WIRELESS_VBUS_PIN      A9   // USB VBUS present, active high
#define WIRELESS_CHARGE_PIN    A0   // charger "charging", active low

// Pins the stock firmware drives at boot. QMK used to leave them floating.
#define BOARD_LED_POWER_PIN    B2   // RGB LED rail enable, high = on (rgb/zoom75_rgb.c switches it)
#define BOARD_AUX_ENABLE_PIN   A10  // stock drives this high at boot and never changes it

// Names the radio advertises (stock: "zoom75 wireless", "zoom75 wireless BT1-3").
// The USB name is keyboard_name in keyboard.json ("Zoom75").
#define WIRELESS_NAME_2G4      "Zoom75"
#define WIRELESS_NAME_BT       "Zoom75 BT" // + slot digit

// The module reports this VID/PID to hosts over BT/2.4G (same as stock).
#define WIRELESS_VIDPID        "1EA8CED3"

// Hold a BT/2.4G key this long to start pairing on that slot.
#define WIRELESS_PAIR_HOLD_MS  3000

// On battery: MCU deep sleep after this much idle time. The radio link stays up,
// so the first key after a short pause is instant (~55 ms link check).
#define WIRELESS_LPM_TIMEOUT_MS   10000
// On battery: drop the radio link and park the radio after this much idle time,
// like stock (60 s). Counted through deep sleep by the ERTC wakeup timer
// (LICK-based, so approximate). The next key restarts the radio and reconnects (~1 s).
#define WIRELESS_LINK_IDLE_MS     60000
// Radio's own idle setting (AT+IDLETIMES, stock 600). It does not drop a 2.4G link
// (tested 2026-12-13); kept as stock sends it.
#define WIRELESS_MODULE_IDLE_S    600

// Log the module traffic to the QMK console (USB) as well. Test builds only; the
// in-RAM log (raw HID 0xB8/0x02) is always kept.
// #define WIRELESS_DEBUG

/* USB: the main loop must not block in the USB suspend loop while we are on
 * battery or in wireless mode (AT32 OTG ignores VBUS, so an unplugged cable
 * looks like a suspended bus). The driver runs that loop itself in USB mode.
 * NO_USB_STARTUP_CHECK comes from "no_startup_check" in keyboard.json. */
