// Copyright 2026
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Tri-mode driver: implements QMK's custom Bluetooth driver API
// (drivers/bluetooth/bluetooth.h) on top of the CH58x module's AT protocol.
// BT1-3 and the 2.4G dongle are module "slots" 1-3 and 5; to QMK all four are
// CONNECTION_HOST_BLUETOOTH. Protocol reference: wireless/README.md.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "quantum.h"
#include "bluetooth.h"
#include "connection.h"
#include "usb_main.h"
#include "usb_descriptor.h"
#include "suspend.h"
#include "raw_hid.h"
#include "send_string.h"
#include "wireless.h"
#include "module.h"
#include "lpm.h"
#ifdef RGB_MATRIX_ENABLE
#    include "rgb/zoom75_rgb.h"
#endif

/* Log: to the QMK console (when debug is on) and to a RAM ring that survives
 * USB drops and holds the boot messages; read it with raw HID 0xB8/0x02.
 * The ring is in no-init RAM, so it also survives a reset (not a power loss):
 * what happened just before an unexpected restart can be read afterwards. */
#define LOG_RING 4096
#define LOG_MAGIC 0x7A75104CU
static __attribute__((section(".ram0"))) char     log_ring[LOG_RING];
static __attribute__((section(".ram0"))) uint16_t log_head, log_tail; // write / read positions
static __attribute__((section(".ram0"))) uint32_t log_magic;
static bool     park_disconnected; // module_park() for idle / WL_OFF: the next key reconnects
static uint32_t park_settle_until; // after AT+DEEPSLEEP's OK, until the radio is in standby (0 = not waiting)
static bool     diag_hold;          // diagnostics: the PC drives the module, the driver stands still
static bool     ota_mode;           // radio in its BLE firmware-update mode: the driver stands still
static uint32_t ota_since;
#ifndef WIRELESS_OTA_MAX_MS
#    define WIRELESS_OTA_MAX_MS 600000U // give up and restart the radio after 10 min
#endif
static bool     bootloader_jump_pending; // after the raw HID reply has gone out
/* Diag 0x0F: unattended test of the battery idle path while the cable is in.
 * VBUS is ignored (looks like battery), so the keyboard goes wireless, sleeps,
 * drops the link after WIRELESS_LINK_IDLE_MS, then wakes itself as if a key had
 * been pressed and reconnects. Ends when connected (or after 20 s); VBUS is then
 * seen again and USB comes back. Results are in the log ("selftest:"). */
enum { ST_OFF, ST_IDLE_RUN, ST_RECONNECT };
static uint8_t  selftest;
static uint32_t selftest_t;
#define SELFTEST_WAKE_MS 30000

static void log_put(const char *str) {
    if (log_magic != LOG_MAGIC || log_head >= LOG_RING || log_tail >= LOG_RING) {
        log_magic = LOG_MAGIC; // after power-up the no-init RAM holds junk
        log_head = log_tail = 0;
    }
    for (; *str; str++) {
        log_ring[log_head] = *str;
        log_head           = (log_head + 1) % LOG_RING;
        if (log_head == log_tail) log_tail = (log_tail + 1) % LOG_RING; // overwrite oldest
    }
}

__attribute__((format(printf, 1, 2))) static void wl_log(const char *fmt, ...) {
    char    line[112];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    char ts[12];
    snprintf(ts, sizeof(ts), "%lu ", (unsigned long)timer_read32());
    log_put(ts);
    log_put(line);
    dprint(line);
}

void send_raw_hid(uint8_t *data, uint8_t length); // tmk_core/protocol/chibios/usb_main.c
void last_matrix_activity_trigger(void);              // quantum/keyboard.c (not in keyboard.h)

#ifndef USB_GETSTATUS_REMOTE_WAKEUP_ENABLED
#    define USB_GETSTATUS_REMOTE_WAKEUP_ENABLED (2U) // as in tmk_core/protocol/chibios/chibios.c
#endif

_Static_assert(NKRO_REPORT_BITS >= 16, "module NKRO frame needs 16 bitmap bytes");

/* ======================================================================= */
/* Persistent settings (the 32-bit kb word in EEPROM)                      */
/* ======================================================================= */

typedef union {
    uint32_t raw;
    struct {
        uint8_t preferred;     // wl_mode_t the user picked
        uint8_t last_wireless; // last BT/2.4G mode, used when USB is picked but unplugged
        uint8_t keymap_rev;    // keymap fixes applied to VIA's stored keymap (zoom75_tri_mode.c)
        uint8_t magic;
    };
} wl_config_t;

#define WL_CONFIG_MAGIC 0x5A

static wl_config_t cfg;

static void cfg_load(void) {
    cfg.raw = eeconfig_read_kb();
    if (cfg.magic != WL_CONFIG_MAGIC || cfg.preferred >= WL_MODE_COUNT || cfg.last_wireless == WL_MODE_USB || cfg.last_wireless >= WL_MODE_COUNT) {
        cfg.raw           = 0;
        cfg.preferred     = WL_MODE_USB;
        cfg.last_wireless = WL_MODE_2G4;
        cfg.magic         = WL_CONFIG_MAGIC;
        eeconfig_update_kb(cfg.raw);
    }
}

static void cfg_save(void) {
    eeconfig_update_kb(cfg.raw);
}

uint8_t wl_keymap_rev(void) {
    return cfg.keymap_rev;
}

void wl_set_keymap_rev(uint8_t rev, uint8_t keys_fixed) {
    wl_log("keymap: rev %d -> %d, %d key(s) fixed\n", cfg.keymap_rev, rev, keys_fixed);
    cfg.keymap_rev = rev;
    cfg_save();
}

/* ======================================================================= */
/* State                                                                   */
/* ======================================================================= */

static wl_mode_t active = WL_MODE_USB;
static wl_link_t link   = WL_LINK_OFF;

static bool module_ready;  // probed and configured
static bool module_dozing; // module said +EVENT:40/80 (idle/standby): wake before talking
static bool module_parked; // we sent AT+DEEPSLEEP
static bool link_verify;   // after MCU sleep: hold HID until AT+CONN? answers
static bool power_dirty;   // AUTOIDLE/BATCHARGE changed while the module was parked
static bool force_sleep;   // WL_OFF: sleep as soon as the module is parked

static uint8_t  conn_attempts;
static uint32_t link_deadline;
static uint32_t backoff_until;
static uint8_t  conn_query_result; // 0 = disconnected, 1 = connected, 2 = discovering

static uint8_t  host_leds;
static uint8_t  bat_pct = 0xFF;
static uint16_t bat_mv;
static uint8_t  bat_flags;
#ifdef WIRELESS_DIAG
// Diag 0x18: fake the battery level and cable state the LEDs see (tests).
static uint8_t bat_fake_pct = 0xFF;
static bool    bat_fake_unplugged;
#endif

static char     module_version[24];
static uint8_t  reset_cause; // CRM_CTRLSTS[31:24] at power-up

static bool vbus;
static bool charging;

static bool raw_from_wireless; // VIA request arrived over 2.4G: reply the same way

#define WAKE_SETTLE_MS 50
/* Pacing: the module never answers HID frames (not even AT+HID=), and frames sent
 * ~1 ms apart get lost on 2.4G (measured 2026-12-13: missing keys and shift).
 * So frames are spaced at least this far apart. Tuned with the diag burst test. */
/* Measured with the diag burst test: 1500/1500 raw frames at 2 ms, losses at <2 ms.
 * 2.4G uses twice that. Bluetooth is untested and gets more room. */
#ifndef HID_GAP_MS_2G4
#    define HID_GAP_MS_2G4 4
#endif
#ifndef HID_GAP_MS_BT
#    define HID_GAP_MS_BT 10
#endif
// Measured (2026-12-13): after a PC2 reset the module prints "System is up" ~1.0 s later and
// +EVENT:0020 ~0.2 s after that. Waking it out of standby/deep sleep restarts it the same way
// (~0.5 s). Commands sent before then are lost.
#define BOOT_UP_MS 2000
#define UP_TO_READY_MS 300
// Config commands at boot. The radio answers in ~3 ms, but drops a command sent just
// as it reconnects by itself (~15 ms after +EVENT:0020): retry soon.
#define CFG_TIMEOUT_MS 100
#define CONNECT_TIMEOUT_MS 8000
#define PAIR_TIMEOUT_MS 65000
#define CONNECT_ATTEMPTS 3
#define FRAME_MAX_AGE_MS 5000
#define BATTERY_POLL_MS 120000

static inline bool mode_is_wireless(wl_mode_t m) {
    return m != WL_MODE_USB;
}

static inline uint8_t mode_slot(wl_mode_t m) {
    return m == WL_MODE_2G4 ? 5 : (uint8_t)m;
}

static const char *mode_name(wl_mode_t m) {
    switch (m) {
        case WL_MODE_BT1:
            return "BT1";
        case WL_MODE_BT2:
            return "BT2";
        case WL_MODE_BT3:
            return "BT3";
        case WL_MODE_2G4:
            return "2.4G";
        default:
            return "USB";
    }
}

/* ======================================================================= */
/* AT command queue: one command in flight, wait for OK / ERROR / timeout   */
/* ======================================================================= */

typedef enum {
    TAG_NONE,
    TAG_PROBE,
    TAG_UART_SET,
    TAG_VERSION,
    TAG_CONFIG_DONE,
    TAG_CONNECT,
    TAG_DISCOVER,
    TAG_CONN_QUERY,
    TAG_DEEPSLEEP,
    TAG_OTA,
    TAG_NAME,
    TAG_POWER, // AUTOIDLE / BATCHARGE: the radio is busy until it answers (see hid_task())
} at_tag_t;

typedef struct {
    char     cmd[40];
    uint16_t timeout_ms;
    uint16_t delay_ms; // wait this long before sending
    uint8_t  tries;
    uint8_t  tag;
} at_cmd_t;

#define ATQ_LEN 16

static at_cmd_t atq[ATQ_LEN];
static uint8_t  atq_head, atq_count;
static at_cmd_t at_cur;
static bool     at_busy;
static bool     at_delaying;
static uint32_t at_deadline;
static uint8_t  at_hard_failures; // consecutive commands that never got any reply
static uint32_t hid_next;        // earliest time for the next frame (see frame_send)
static uint8_t  hid_gap_ms; // 0 = per mode (diag 0x0D overrides)
static uint32_t wake_settle_until; // after a wake pulse: no commands until the junk reply has passed

static void module_wake_now(void) {
    md_wake();
    module_dozing     = false;
    module_parked     = false;
    wake_settle_until = timer_read32() + WAKE_SETTLE_MS;
}

static void at_done(uint8_t tag, bool ok);
static void module_reboot(bool hard);
static void ota_leave(void);

static bool at_push(const char *cmd, uint8_t tag, uint16_t timeout_ms, uint8_t tries, uint16_t delay_ms) {
    if (atq_count >= ATQ_LEN) {
        wl_log("wl: AT queue full, dropped %s\n", cmd);
        return false;
    }
    at_cmd_t *c = &atq[(atq_head + atq_count) % ATQ_LEN];
    strlcpy(c->cmd, cmd, sizeof(c->cmd));
    c->timeout_ms = timeout_ms;
    c->delay_ms   = delay_ms;
    c->tries      = tries ? tries : 1;
    c->tag        = tag;
    atq_count++;
    return true;
}

static bool frames_waiting(void); // key frames queued (defined with the queue)

static void at_clear(void) {
    atq_count   = 0;
    at_delaying = false;
}

static void at_send_cur(void) {
    wl_log("md> %s\n", at_cur.cmd);
    md_write_str(at_cur.cmd);
    md_write_str("\r\n");
    at_deadline = timer_read32() + at_cur.timeout_ms;
}

static void at_finish(bool ok) {
    at_busy = false;
    at_done(at_cur.tag, ok);
}

static void at_task(void) {
    uint32_t now = timer_read32();

    if (at_busy) {
        if (timer_expired32(now, at_deadline)) {
            if (--at_cur.tries) {
                at_send_cur();
            } else {
                wl_log("wl: timeout: %s\n", at_cur.cmd);
                at_finish(false);
                if (at_cur.tag != TAG_PROBE && ++at_hard_failures >= 3) {
                    // The module stopped answering altogether: start over.
                    at_hard_failures = 0;
                    module_reboot(true);
                }
            }
        }
        return;
    }

    if (!atq_count) return;

    // A dozing or parked module has to be woken before it listens. The wake
    // pulse can produce a junk line ("ERROR"), so give it time to pass.
    if (module_dozing || module_parked) {
        // Waking it from standby restarts it: go through boot + config, after which
        // apply_mode() queues whatever the current mode needs again.
        module_reboot(false);
        return;
    }
    if (!timer_expired32(now, wake_settle_until)) return;

    // Key frames first. A command between the frames of a burst (the queue
    // draining after a reconnect) cost keys: power config there (AUTOIDLE,
    // BATCHARGE) lost ~11 of 30 (firstkeytest --sleep --burst=30), and the radio
    // ignored the command. The queue drains in well under 0.5 s.
    if (link == WL_LINK_CONNECTED && !link_verify && frames_waiting()) return;

    at_cmd_t *next = &atq[atq_head];
    if (next->delay_ms) {
        if (!at_delaying) {
            at_delaying = true;
            at_deadline = now + next->delay_ms;
            return;
        }
        if (!timer_expired32(now, at_deadline)) return;
    }
    at_delaying = false;

    at_cur    = *next;
    atq_head  = (atq_head + 1) % ATQ_LEN;
    atq_count--;
    at_busy = true;
    at_send_cur();
}

/* ======================================================================= */
/* HID frames: "HID=" [N][type|flags][payload] "\r\n"                       */
/* ======================================================================= */

enum {
    FT_KEYBOARD = 0x01,
    FT_CONSUMER = 0x02,
    FT_SYSTEM   = 0x03,
    FT_MOUSE    = 0x05,
    FT_NKRO     = 0x06,
    FT_RAW      = 0x14, // 2.4G only: 32-byte raw HID (VIA) back to the dongle
};

typedef struct {
    uint32_t t;
    uint8_t  len;     // bytes in buf
    uint8_t  buf[36]; // [N][type][payload...], N = len - 1
} frame_t;

static void frame_send(const frame_t *f);


// Frames wait here while the link is down. A key press after the 60 s idle park
// restarts the radio (~1.5 s); a fast typist (130 wpm, ~11 keys/s, 2+ frames per
// key) fills ~35 frames meanwhile. 128 frames (5.6 KB) hold ~50 keys; older than
// FRAME_MAX_AGE_MS they are dropped anyway.
#define HIDQ_LEN 128

static frame_t hidq[HIDQ_LEN];
static uint8_t hidq_head, hidq_count;
static bool    hid_resync; // frames were dropped: re-send the current state afterwards

// Latest state per report type, re-sent after drops so nothing stays stuck.
static frame_t last_kb, last_consumer, last_system, last_mouse;

static void kick_link(void);
static void push_status(bool changed);

static bool frames_waiting(void) {
    return hidq_count != 0;
}

static void hidq_clear(void) {
    hidq_count = 0;
    hid_resync = false;
}

static void hidq_push(const uint8_t *buf, uint8_t len) {
    if (!mode_is_wireless(active) || len > sizeof(hidq[0].buf)) return;

    // Merge consecutive mouse moves with the same buttons into one frame
    // (within the 8-bit range the dongle/stock use).
    if (hidq_count && buf[1] == FT_MOUSE) {
        frame_t *tail = &hidq[(hidq_head + hidq_count - 1) % HIDQ_LEN];
        if (tail->buf[1] == FT_MOUSE && tail->buf[2] == buf[2]) {
            int32_t x  = (int16_t)(tail->buf[3] | tail->buf[4] << 8) + (int16_t)(buf[3] | buf[4] << 8);
            int32_t y  = (int16_t)(tail->buf[5] | tail->buf[6] << 8) + (int16_t)(buf[5] | buf[6] << 8);
            int32_t wh = (int8_t)tail->buf[7] + (int8_t)buf[7];
            int32_t pn = (int8_t)tail->buf[8] + (int8_t)buf[8];
            if (x >= -127 && x <= 127 && y >= -127 && y <= 127 && wh >= -127 && wh <= 127 && pn >= -127 && pn <= 127) {
                tail->buf[3] = x & 0xFF;
                tail->buf[4] = (x >> 8) & 0xFF;
                tail->buf[5] = y & 0xFF;
                tail->buf[6] = (y >> 8) & 0xFF;
                tail->buf[7] = (uint8_t)(int8_t)wh;
                tail->buf[8] = (uint8_t)(int8_t)pn;
                return;
            }
        }
    }

    if (hidq_count == HIDQ_LEN) {
        static bool draining;
        if (link == WL_LINK_CONNECTED && !link_verify && !module_dozing && !draining) {
            // Bursts (send_string, macros) outrun the main loop: send the oldest
            // frame now, at the module's pace, instead of dropping it.
            draining = true;
            while (!timer_expired32(timer_read32(), hid_next)) md_rx_task();
            while (!timer_expired32(timer_read32(), backoff_until)) md_rx_task();
            draining = false;
            frame_send(&hidq[hidq_head]);
        } else {
            wl_log("wl: hid queue full, dropping\n");
            hid_resync = true;
        }
        hidq_head = (hidq_head + 1) % HIDQ_LEN;
        hidq_count--;
    }
    frame_t *f = &hidq[(hidq_head + hidq_count) % HIDQ_LEN];
    f->t       = timer_read32();
    f->len     = len;
    memcpy(f->buf, buf, len);
    hidq_count++;

    kick_link();
}

static void frame_send(const frame_t *f) {
    uint8_t out[4 + sizeof(f->buf) + 2];
    memcpy(out, "HID=", 4);
    memcpy(out + 4, f->buf, f->len);
    // Same flags as stock (0x08004124): 0x80 always, 0x40 charging, 0x20 USB power.
    out[5] |= 0x80 | (charging ? 0x40 : 0) | (vbus ? 0x20 : 0);
    out[4 + f->len]     = '\r';
    out[4 + f->len + 1] = '\n';
    md_write(out, 4 + f->len + 2);
    hid_next = timer_read32() + (hid_gap_ms ? hid_gap_ms : active == WL_MODE_2G4 ? HID_GAP_MS_2G4 : HID_GAP_MS_BT);
#ifdef WIRELESS_DEBUG_FRAMES
    wl_log("hid> %02x %02x %02x %02x\n", out[4], out[5], out[6], f->len > 3 ? out[7] : 0);
#endif
}

static void remember(frame_t *slot, const uint8_t *buf, uint8_t len) {
    slot->len = len;
    memcpy(slot->buf, buf, len);
}

static void hid_task(void) {
    uint32_t now = timer_read32();

    if (link != WL_LINK_CONNECTED || link_verify) {
        // Not connected: keep recent frames for when the link comes back.
        while (hidq_count && timer_elapsed32(hidq[hidq_head].t) > FRAME_MAX_AGE_MS) {
            hidq_head = (hidq_head + 1) % HIDQ_LEN;
            hidq_count--;
            hid_resync = true;
        }
        return;
    }
    if (!timer_expired32(now, backoff_until)) return;

    if ((hidq_count || hid_resync) && module_dozing) {
        // The module went to sleep under an open link; waking it restarts it, after
        // which it reconnects and the queued frames go out.
        module_reboot(false);
        return;
    }

    if (!timer_expired32(now, hid_next)) return;
    // Changing its power mode keeps the radio busy (~80 ms instead of ~3 ms to
    // answer) and a frame sent meanwhile was lost: wait for the answer.
    if (at_busy && at_cur.tag == TAG_POWER) return;

    while (hidq_count) {
        frame_t *f = &hidq[hidq_head];
        hidq_head  = (hidq_head + 1) % HIDQ_LEN;
        hidq_count--;
        if (timer_elapsed32(f->t) > FRAME_MAX_AGE_MS) {
            hid_resync = true;
            continue;
        }
        frame_send(f);
        return;
    }

    if (hid_resync) {
        // Frames were lost: queue the current state of everything once more.
        hid_resync = false;
        frame_t *last[] = {&last_kb, &last_consumer, &last_system, &last_mouse};
        for (uint8_t i = 0; i < ARRAY_SIZE(last); i++) {
            if (!last[i]->len || hidq_count == HIDQ_LEN) continue;
            frame_t *f = &hidq[(hidq_head + hidq_count++) % HIDQ_LEN];
            *f         = *last[i];
            f->t       = now;
        }
    }
}

/* ======================================================================= */
/* Module boot: wake / probe baud / configure                              */
/* ======================================================================= */

typedef enum { BOOT_IDLE, BOOT_WAIT, BOOT_PROBE, BOOT_CONFIG, BOOT_DONE, BOOT_FAILED } boot_t;

static const uint32_t probe_bauds[] = {230400, 115200, 57600, 38400, 19200, 9600};

static boot_t   boot;
static uint8_t  probe_idx;
static bool     probe_after_reset;
static bool     waited_for_up;  // already waited for "System is up" in this boot attempt
static uint16_t boot_wait_ms;
static bool     pair_pending;   // a pairing was cut short by a module restart: redo it
static bool     ota_pending;    // WL_OTA pressed while the radio was still starting: enter once it's ready
static uint8_t  restarts;       // unexpected module restarts in the current window
static uint32_t restart_window;
static bool     uart_set_tried;
static uint32_t boot_timer;
static uint8_t  boot_failures;
static uint32_t image_switch_at; // != 0: restart the radio then (see "+OTA:02")

/* The radio runs one firmware for 2.4G and another for Bluetooth. Connecting a slot
 * of the other kind makes it announce +OTA:02 and switch at the next reset. Measured
 * 2026-12-14 (tools/diag/switchtest.py, BT1 paired): about 1 in 4 times it answers
 * OK but keeps its 2.4G firmware and reconnects to the dongle, and that +EVENT:0004
 * was taken as "BT1 connected": keys went to the wrong host until the next mode
 * change. So while a switch is due, "connected" only counts after the restart; if
 * the old firmware reconnects and no switch starts, reset the radio (a reset is
 * what makes it switch), at most SWITCH_RESETS times per mode change. */
enum { FAMILY_UNKNOWN, FAMILY_2G4, FAMILY_BT };
static uint8_t  radio_family;    // firmware the radio runs (as far as we know)
static bool     switch_pending;  // connecting a slot of the other family
static bool     switch_started;  // +OTA:02 seen: the reset that follows switches it
static uint32_t switch_check_at; // != 0: old firmware reported connected; reset if still no switch then
static uint8_t  switch_resets;
#define SWITCH_RESETS 2
#define SWITCH_WAIT_MS 3000 // +OTA:02 comes ~1 s after AT+CONN=3, sometimes after a stale +EVENT:0004

static void apply_mode(bool force);

static void probe_current(void) {
    md_uart_start(probe_bauds[probe_idx]);
    at_push("AT", TAG_PROBE, 100, 3, 0);
}

static uint8_t named_slot;  // slot the module's name was last set for (0 = unknown)
static uint8_t naming_slot; // AT+NAME in flight for this slot

static void boot_reset_state(void) {
    named_slot = 0;
    at_clear();
    at_busy       = false;
    at_delaying   = false;
    module_ready  = false;
    module_dozing = false;
    module_parked = false;
    link_verify   = false;
    if (link == WL_LINK_PAIRING) pair_pending = true;
    link           = WL_LINK_BOOTING;
    uart_set_tried = false;
    boot           = BOOT_WAIT;
    boot_timer     = timer_read32();
}

static void module_reboot(bool hard) {
    boot_reset_state();
    md_uart_start(MD_BAUD_DEFAULT);
    if (hard) {
        md_hw_reset();
        probe_after_reset = true;
        waited_for_up     = true;
        boot_wait_ms      = BOOT_UP_MS; // cut short by "System is up"
    } else {
        // Stock does not reset on boot: wake it. An awake module answers at once;
        // a sleeping one restarts and announces itself.
        module_wake_now();
        probe_after_reset = false;
        waited_for_up     = false;
        boot_wait_ms      = WAKE_SETTLE_MS;
    }
}

/* "System is up": the module (re)started. Wait for its ready event, then probe
 * and configure it again; its runtime settings are gone. */
static void module_restarted(void) {
    if (ota_mode) {
        wl_log("wl: radio restarted, update mode over\n");
        ota_mode          = false;
        module_version[0] = 0; // it may have been updated: ask again
    }
    if (boot == BOOT_DONE) {
        if (timer_elapsed32(restart_window) > 30000) {
            restart_window = timer_read32();
            restarts       = 0;
        }
        if (++restarts > 4) {
            // Something keeps resetting it (brown-out?): stop poking it.
            wl_log("wl: module keeps restarting, giving up\n");
            boot_reset_state();
            boot          = BOOT_FAILED;
            boot_failures = 3;
            link          = WL_LINK_FAILED;
            return;
        }
        wl_log("wl: module restarted\n");
    }
    if (link == WL_LINK_CONNECTED) hid_resync = true; // re-send the key state once reconnected
    boot_reset_state();
    probe_after_reset = true;
    waited_for_up     = true;
    boot_wait_ms      = UP_TO_READY_MS; // cut short by +EVENT:0020
}

static void push_power_config(void) {
    char buf[40];
    // Module idles itself on battery only (stock: DISABLE when USB or charging).
    at_push((vbus || charging) ? "AT+AUTOIDLE=DISABLE" : "AT+AUTOIDLE=ENABLE", TAG_POWER, CFG_TIMEOUT_MS, 3, 0);
    snprintf(buf, sizeof(buf), "AT+BATCHARGE=%d", (charging ? 2 : 0) | (vbus ? 1 : 0));
    at_push(buf, TAG_POWER, CFG_TIMEOUT_MS, 3, 0);
    power_dirty = false;
}

static void start_config(void) {
    char buf[40];
    boot = BOOT_CONFIG;
    // This runs on every radio restart, including the one a key press after the
    // idle park causes, so it is on the first key's path: keep it short. The
    // version only changes with a radio update (cleared then, see module_restarted()).
    if (!module_version[0]) at_push("AT+VERSION?", TAG_VERSION, CFG_TIMEOUT_MS, 3, 0);
    push_power_config();
    snprintf(buf, sizeof(buf), "AT+IDLETIMES=%d", WIRELESS_MODULE_IDLE_S);
    at_push(buf, TAG_NONE, CFG_TIMEOUT_MS, 3, 0);
    at_push("AT+VIDPID=" WIRELESS_VIDPID, TAG_NONE, CFG_TIMEOUT_MS, 3, 0);
    at_push("AT+EVENT=00FF", TAG_NONE, CFG_TIMEOUT_MS, 3, 0);
    at_push("AT+AUTOEVENT=ENABLE", TAG_NONE, 20, 1, 0); // the module never answers this one
    at_push("AT+MODULETYPE=09", TAG_CONFIG_DONE, CFG_TIMEOUT_MS, 3, 0);
}

static void boot_task(void) {
    switch (boot) {
        case BOOT_WAIT:
            // After reset the module prints "System is up" (~120 ms on stock); don't wait forever.
            if (timer_elapsed32(boot_timer) >= boot_wait_ms) {
                boot      = BOOT_PROBE;
                probe_idx = 0;
                probe_current();
            }
            break;
        case BOOT_FAILED:
            // Module dead or unpowered. Retry a few times, slowly, then give up.
            // The first retry comes quickly: after its firmware switch the radio
            // sometimes ignores the first probe for a second or two.
            if (boot_failures < 3 && timer_elapsed32(boot_timer) > (boot_failures <= 1 ? 1000U : 5000U)) {
                module_reboot(true);
            }
            break;
        default:
            break;
    }
}

/* ======================================================================= */
/* Link control                                                            */
/* ======================================================================= */

static uint8_t mode_family(wl_mode_t mode) {
    return mode == WL_MODE_2G4 ? FAMILY_2G4 : mode_is_wireless(mode) ? FAMILY_BT : FAMILY_UNKNOWN;
}

static void module_connect(bool pair) {
    char buf[40];
    uint8_t slot = mode_slot(active);

    bool pending = radio_family != FAMILY_UNKNOWN && mode_family(active) != radio_family;
    if (!pending || !switch_pending) {
        // A new switch (or none): forget the old one. A connect repeated during the
        // same switch keeps what is known (+OTA:02 already seen).
        switch_started  = false;
        switch_check_at = 0;
    }
    switch_pending = pending;
    if (pending) wl_log("wl: radio firmware switch due\n");

    at_clear();
    if (power_dirty) push_power_config();
    snprintf(buf, sizeof(buf), "AT+KEYBOARD=%d", slot);
    at_push(buf, TAG_NONE, 300, 3, 0);
    // The name lives in module flash: only rewrite it when the slot changes.
    if (named_slot != slot) {
        naming_slot = slot;
        if (slot == 5) {
            at_push("AT+NAME=" WIRELESS_NAME_2G4, TAG_NAME, 300, 3, 0);
        } else {
            snprintf(buf, sizeof(buf), "AT+NAME=" WIRELESS_NAME_BT "%d", slot);
            at_push(buf, TAG_NAME, 300, 3, 0);
        }
    }
    if (pair) {
        at_push("AT+DISCOVER=2", TAG_DISCOVER, 500, 2, 0);
        link          = WL_LINK_PAIRING;
        link_deadline = timer_read32() + PAIR_TIMEOUT_MS;
    } else {
        at_push("AT+CONN=3", TAG_CONNECT, 500, 2, 0);
        link          = WL_LINK_RECONNECTING;
        link_deadline = timer_read32() + CONNECT_TIMEOUT_MS;
    }
    link_verify = false;
    wl_log("wl: %s %s (slot %d)\n", pair ? "pair" : "connect", mode_name(active), slot);
}

static void module_park(void) {
    // Stock sleep sequence (0x08014BF4): 100 ms, DISCONN, 800 ms, DEEPSLEEP.
    at_clear();
    at_push("AT+BATSTATE?", TAG_NONE, 300, 1, 0);
    at_push("AT+DISCONN", TAG_NONE, 1000, 1, 100);
    at_push("AT+DEEPSLEEP", TAG_DEEPSLEEP, 1000, 1, 800);
    link        = WL_LINK_OFF;
    link_verify = false;
}

/* The radio is down after a park (standby event, or 1.5 s without one). Keys
 * that came in meanwhile reconnect now instead of aging out of the queue. */
static void park_settled(void) {
    park_settle_until = 0;
    if (!force_sleep && (hidq_count || hid_resync)) {
        wl_log("wl: key during park, reconnecting\n");
        kick_link();
    }
}

static void kick_link(void) {
    // A key press while disconnected: try to get the host back.
    if (link == WL_LINK_DISCONNECTED && module_ready && mode_is_wireless(active)) {
        conn_attempts = 0;
        module_connect(false);
    }
}

static void connect_failed(void) {
    if (link == WL_LINK_PAIRING) {
        // Pairing failed or timed out: back to the previous host, like stock.
        wl_log("wl: pairing failed\n");
        conn_attempts = 0;
        module_connect(false);
    } else if (link == WL_LINK_RECONNECTING) {
        if (++conn_attempts < CONNECT_ATTEMPTS) {
            at_push("AT+CONN=3", TAG_CONNECT, 500, 2, 200);
            link_deadline = timer_read32() + CONNECT_TIMEOUT_MS;
        } else {
            wl_log("wl: host not found\n");
            link = WL_LINK_DISCONNECTED;
        }
    }
}

static void link_task(void) {
    if ((link == WL_LINK_PAIRING || link == WL_LINK_RECONNECTING) && timer_expired32(timer_read32(), link_deadline)) {
        connect_failed();
    }

    // Battery: the module measures; ask now and then while we are awake anyway.
    static uint32_t last_poll;
    if (link == WL_LINK_CONNECTED && !at_busy && !atq_count && timer_elapsed32(last_poll) > BATTERY_POLL_MS) {
        last_poll = timer_read32();
        at_push("AT+BATSTATE?", TAG_NONE, 300, 1, 0);
    }
}

static void at_done(uint8_t tag, bool ok) {
    switch (tag) {
        case TAG_NAME:
            if (ok) named_slot = naming_slot;
            break;
        case TAG_OTA:
            if (ok) {
                // The radio now advertises as KEY_BOARD_MODULE_OTA for the
                // vendor's phone app; it restarts when done or after ~20 s idle.
                wl_log("wl: radio update mode\n");
                hidq_clear();
                ota_mode  = true;
                ota_since = timer_read32();
            }
            break;
        case TAG_PROBE:
            if (ok) {
                if (probe_bauds[probe_idx] != MD_BAUD_DEFAULT && !uart_set_tried) {
                    uart_set_tried = true;
                    at_push("AT+UART=230400", TAG_UART_SET, 300, 1, 0);
                } else {
                    boot_failures = 0;
                    start_config();
                }
            } else if (probe_idx == 0 && !waited_for_up) {
                // No answer right after the wake pulse: it was asleep and is restarting.
                waited_for_up = true;
                boot          = BOOT_WAIT;
                boot_timer    = timer_read32();
                boot_wait_ms  = BOOT_UP_MS;
            } else if (++probe_idx < ARRAY_SIZE(probe_bauds)) {
                probe_current();
            } else if (!probe_after_reset) {
                // No answer at any speed: reset it (stock's error path does the same).
                module_reboot(true);
            } else {
                wl_log("wl: module not responding\n");
                boot_failures++;
                boot       = BOOT_FAILED;
                boot_timer = timer_read32();
                link       = WL_LINK_FAILED;
                md_uart_stop();
            }
            break;

        case TAG_UART_SET:
            md_uart_start(MD_BAUD_DEFAULT);
            probe_idx = 0;
            at_push("AT", TAG_PROBE, 100, 3, 20);
            break;

        case TAG_CONFIG_DONE:
            boot         = BOOT_DONE;
            module_ready = true;
            wl_log("wl: module ready (%s)\n", module_version);
            apply_mode(true);
            if (pair_pending && mode_is_wireless(active)) module_connect(true);
            pair_pending = false;
            if (ota_pending && mode_is_wireless(active)) at_push("AT+OTA", TAG_OTA, 1000, 2, 0);
            ota_pending = false;
            break;

        case TAG_CONN_QUERY:
            link_verify = false;
            if (!mode_is_wireless(active)) break;
            if (conn_query_result == 1) {
                link = WL_LINK_CONNECTED;
            } else {
                link          = WL_LINK_DISCONNECTED;
                conn_attempts = 0;
                module_connect(false);
            }
            break;

        case TAG_DEEPSLEEP:
            module_parked = true;
            if (force_sleep || park_disconnected) {
                // WL_OFF / idle: the next key press reconnects.
                link = WL_LINK_DISCONNECTED;
                // The radio goes into standby ~0.6 s after this OK (+EVENT:0080).
                // A key pressed during the shut-down found the link off, which
                // reconnects nothing; reconnect for it once the radio is down
                // (park_settled()), since anything sooner is undone by the standby.
                park_settle_until = timer_read32() + 1500;
                if (!park_settle_until) park_settle_until = 1;
            }
            park_disconnected = false;
            break;

        default:
            break;
    }
}

/* ======================================================================= */
/* Module -> keyboard messages                                             */
/* ======================================================================= */

static void handle_event(uint32_t ev) {
    wl_log("wl: event %lx (link %d)\n", ev, link);
    switch (ev) {
        case 0x04: // connected
            if (!mode_is_wireless(active)) break;
            if (!module_ready) {
                // After a restart the radio reconnects by itself while we are still
                // configuring it; the config's own AT+CONN=3 then redoes the link.
                // Key frames sent in between were lost (firstkeytest --sleep --burst:
                // 27/30 and 0/30 arrived). Wait for the connect after the config.
                break;
            }
            if (switch_pending) {
                // The old firmware's link (the switch comes with the restart): not ours.
                if (!switch_started && !switch_check_at) {
                    switch_check_at = timer_read32() + SWITCH_WAIT_MS;
                    if (!switch_check_at) switch_check_at = 1;
                }
                break;
            }
            radio_family  = mode_family(active);
            link          = WL_LINK_CONNECTED;
            link_verify   = false;
            conn_attempts = 0;
            module_dozing = false;
            at_push("AT+LEDPAGE?", TAG_NONE, 300, 1, 0);
            at_push("AT+BATSTATE?", TAG_NONE, 300, 1, 0);
            break;
        case 0x01: // disconnected
        case 0x08: // link lost
            if (link == WL_LINK_CONNECTED) link = WL_LINK_DISCONNECTED;
            // During a reconnect this means the attempt failed. The radio often
            // recovers by itself within ~0.3 s (+EVENT:0004); if not, retry after
            // 3 s instead of waiting out the whole connect timeout. (After an abrupt
            // radio reset Windows refuses it for ~9 s: 3 attempts still cover that.)
            if (link == WL_LINK_RECONNECTING && ev == 0x08) {
                uint32_t soon = timer_read32() + 3000;
                if (!timer_expired32(soon, link_deadline)) link_deadline = soon;
            }
            break;
        case 0x10: // connect / pair failed or timed out
            connect_failed();
            break;
        case 0x40: // deep sleep: some parks end with this instead of 0x80
        case 0x80: // standby (seen after AT+DEEPSLEEP and after ~25 s idle unconfigured):
                   // the next byte we send restarts it
            module_dozing = true;
            if (park_settle_until) park_settled();
            break;
        case 0x100: // module awake again
            module_dozing = false;
            break;
        case 0x200: // module busy: back off (stock: 20 ms on 2.4G, 50 ms on BT)
            backoff_until = timer_read32() + (active == WL_MODE_2G4 ? 20 : 50);
            break;
        case 0x20: // ready after a restart: probe now instead of waiting out the timer
            if (boot == BOOT_WAIT && waited_for_up) boot_wait_ms = 0;
            break;
        default: // 0x02 advertising
            break;
    }
}

void wl_on_line(char *line) {
    wl_log("md< %s\n", line);
    char *p;

    if (!strcmp(line, "OK")) {
        if (at_busy) {
            at_hard_failures = 0;
            at_finish(true);
        }
        return;
    }
    if (!strncmp(line, "ERROR", 5)) {
        if (at_busy) {
            at_hard_failures = 0;
            // For the baud probe any well-formed reply proves the speed is right.
            at_finish(at_cur.tag == TAG_PROBE);
        }
        return;
    }
    if (strstr(line, "System is up")) {
        image_switch_at = 0;
        if (switch_started) {
            radio_family   = mode_family(active);
            switch_pending = switch_started = false;
            wl_log("wl: radio now runs its %s firmware\n", radio_family == FAMILY_2G4 ? "2.4G" : "Bluetooth");
        }
        module_restarted();
        return;
    }
    if (strstr(line, "+OTA:02") && !ota_mode && !(at_busy && at_cur.tag == TAG_OTA)) {
        // Measured 2026-12-14: asked to pair or connect Bluetooth while running its
        // 2.4G firmware, the radio answers +OTA:02 and then waits (70+ s) until it is
        // reset, after which it starts its Bluetooth firmware. Stock has a reset step
        // (AT+RESET + PC2 pulse) at this point of its pairing sequence. Give it a moment
        // to finish any flash write, then reset it; pairing resumes after the restart.
        // It may have reported "connected" (event 4) from its old firmware just before:
        // hold key frames until the real link is up.
        wl_log("wl: radio switching firmware, restart in 2 s\n");
        switch_started  = true;
        switch_check_at = 0;
        if (link == WL_LINK_CONNECTED) link = WL_LINK_RECONNECTING;
        link_deadline   = timer_read32() + CONNECT_TIMEOUT_MS;
        image_switch_at = timer_read32() + 2000;
        if (!image_switch_at) image_switch_at = 1;
        return;
    }
    if ((p = strstr(line, "+EVENT:"))) {
        handle_event(strtoul(p + 7, NULL, 16));
        return;
    }
    if ((p = strstr(line, "+LEDPAGE:"))) {
        host_leds = (uint8_t)strtoul(p + 9, NULL, 16);
        return;
    }
    if ((p = strstr(line, "+BATSTATE:"))) {
        // flags (b0 USB, b1 charging), percent, raw ADC, millivolts (module firmware 0x7534)
        int a = 0, b = 0, c = 0, d = 0;
        if (sscanf(p + 10, "%d,%d,%d,%d", &a, &b, &c, &d) == 4 && b >= 0 && b <= 100) {
            bool changed = bat_pct != b;
            bat_flags    = a;
            bat_pct      = b;
            bat_mv       = d;
            push_status(changed);
        }
        return;
    }
    if (at_busy && at_cur.tag == TAG_CONN_QUERY) {
        if (strstr(line, "Disconnect")) {
            conn_query_result = 0;
        } else if (strstr(line, "Connected")) {
            conn_query_result = 1;
        } else if (strstr(line, "Discover")) {
            conn_query_result = 2;
        }
        return;
    }
    if (at_busy && at_cur.tag == TAG_VERSION && line[0] != 'A') {
        const char *v = strstr(line, "VERSION:");
        strlcpy(module_version, v ? v + 8 : line, sizeof(module_version));
        char *sp = strchr(module_version, ' '); // "V2.0.3 Mar  2 2025 ..." -> "V2.0.3"
        if (sp) *sp = 0;
    }
}

void wl_on_data(uint8_t *data, uint8_t len) {
    // Raw HID from the host via the 2.4G dongle (usage page FF60, 32 bytes): VIA etc.
#ifdef RAW_ENABLE
    if (len == RAW_EPSIZE) {
        // VIA over 2.4G counts as activity, like typing: while the configurator is
        // in use the keyboard stays awake (it can't hear the radio in deep sleep)
        // and the link timeout starts over.
        last_matrix_activity_trigger();
        raw_from_wireless = true;
        raw_hid_receive(data, len);
        raw_from_wireless = false;
    }
#endif
}

/* ======================================================================= */
/* Mode selection                                                          */
/* ======================================================================= */

static void apply_mode(bool force) {
    wl_mode_t want = (wl_mode_t)cfg.preferred;
    if (want == WL_MODE_USB && !vbus) {
        // USB picked but no cable: keep typing over the last wireless link.
        want = (wl_mode_t)cfg.last_wireless;
    }
    if (want == active && !force) return;

    wl_mode_t prev = active;
    active         = want;
    wl_log("wl: mode %s -> %s\n", mode_name(prev), mode_name(want));

    if (!mode_is_wireless(want)) {
        connection_set_host_noeeprom(CONNECTION_HOST_USB);
        hidq_clear();
        if (module_ready) {
            module_park();
        } else if (boot == BOOT_DONE || boot == BOOT_FAILED) {
            link = WL_LINK_OFF;
        }
    } else {
        connection_set_host_noeeprom(CONNECTION_HOST_BLUETOOTH);
        if (mode_slot(prev) != mode_slot(want)) hidq_clear();
        if (module_ready) {
            conn_attempts = 0;
            module_connect(false);
        }
    }
}

static void revive_if_failed(void) {
    if (boot == BOOT_FAILED) {
        boot_failures = 0;
        module_reboot(true);
    }
}

void wl_select_mode(wl_mode_t mode) {
    if (mode >= WL_MODE_COUNT) return;
    if (ota_mode) ota_leave();
    ota_pending = false;
    force_sleep = false;
    revive_if_failed();
    if (mode_is_wireless(mode)) cfg.last_wireless = mode;
    switch_resets = 0;
    bool same     = cfg.preferred == mode;
    cfg.preferred = mode;
    cfg_save();
    if (same && mode_is_wireless(mode) && active == mode && link != WL_LINK_CONNECTED && module_ready) {
        // Re-selecting the current slot while disconnected: try again now.
        conn_attempts = 0;
        module_connect(false);
        return;
    }
    apply_mode(false);
}

void wl_pair(wl_mode_t mode) {
    if (!mode_is_wireless(mode)) return;
    if (ota_mode) ota_leave();
    ota_pending       = false;
    force_sleep       = false;
    revive_if_failed();
    if (!module_ready) pair_pending = true; // runs once the module is up
    switch_resets = 0;
    cfg.preferred     = mode;
    cfg.last_wireless = mode;
    cfg_save();
    if (active != mode) {
        hidq_clear();
        active = mode;
        connection_set_host_noeeprom(CONNECTION_HOST_BLUETOOTH);
    }
    if (module_ready) module_connect(true);
}

/* Radio firmware update (stock: Fn+Right Shift+U). Only from a wireless mode,
 * where the radio is awake. Pressing again leaves by restarting the radio. */
static void ota_leave(void) {
    wl_log("wl: leaving radio update mode\n");
    ota_mode      = false;
    boot_failures = 0;
    module_reboot(true); // it comes back configured, in whatever mode is selected by then
}

void wl_ota_toggle(void) {
    if (ota_mode) {
        ota_leave();
        return;
    }
    if (!mode_is_wireless(active)) return;
    if (!module_ready) {
        ota_pending = true;
        return;
    }
    at_clear();
    at_push("AT+OTA", TAG_OTA, 1000, 2, 0);
}

void wl_power_off(void) {
    if (ota_mode) ota_leave();
    if (!mode_is_wireless(active) || !module_ready) return;
    hidq_clear();
    module_park();
    park_disconnected = true;
    force_sleep       = true;
}

/* ======================================================================= */
/* Power: VBUS / charger / USB suspend                                     */
/* ======================================================================= */

static void power_task(void) {
    static uint32_t t;
    static uint8_t  vbus_cnt, chg_cnt;
    if (timer_elapsed32(t) < 10) return;
    t = timer_read32();

    bool changed = false;
    bool v       = selftest ? false : gpio_read_pin(WIRELESS_VBUS_PIN);
    bool c       = !gpio_read_pin(WIRELESS_CHARGE_PIN);

    // Debounce: VBUS 5 samples (50 ms); charger status 32 samples, as stock.
    vbus_cnt = (v != vbus) ? vbus_cnt + 1 : 0;
    if (vbus_cnt >= 5) {
        vbus     = v;
        vbus_cnt = 0;
        changed  = true;
        wl_log("wl: vbus %d\n", vbus);
        if (vbus) lpm_usb_resume();
    }
    chg_cnt = (c != charging) ? chg_cnt + 1 : 0;
    if (chg_cnt >= 32) {
        charging = c;
        chg_cnt  = 0;
        changed  = true;
        wl_log("wl: charging %d\n", charging);
    }

    if (changed) {
        if (module_ready && !module_parked && link != WL_LINK_OFF) {
            push_power_config();
        } else {
            power_dirty = true;
        }
        apply_mode(false);
    }
}

static void usb_suspend_task(void) {
    // QMK's own suspend loop is off (NO_USB_STARTUP_CHECK) so wireless keeps
    // running on battery. Run the same loop here, in USB mode only.
    if (active != WL_MODE_USB || USB_DRIVER.state != USB_SUSPENDED) return;
    while (USB_DRIVER.state == USB_SUSPENDED) {
        suspend_power_down();
        if (suspend_wakeup_condition() && (USB_DRIVER.status & USB_GETSTATUS_REMOTE_WAKEUP_ENABLED)) {
            usbWakeupHost(&USB_DRIVER);
        }
        if (!gpio_read_pin(WIRELESS_VBUS_PIN)) {
            // Unplugged: fall back to wireless. No USB wakeup event comes in this
            // case, so run QMK's wakeup here; otherwise RGB (and anything else that
            // follows the suspend state) stays in its suspended, dark state.
            suspend_wakeup_init();
            break;
        }
    }
}

#ifdef WIRELESS_DIAG
/* Diag 0x1A: tap a key n times, gap ms per press/release (automated link tests).
 * Runs from the main loop so it goes through the normal report path. */
static uint16_t tap_left, tap_kc;
static uint8_t  tap_gap;
static bool     tap_down;
static uint32_t tap_next;

static uint32_t park_at;     // diag 0x1B: park the radio then (as after 60 s idle)
static uint8_t  tap_on_wake; // diag 0x1B arg[4]: 1 tap at the self test's self-wake, 2 at the idle-timeout wake
static uint16_t tap_count;   // diag 0x1B arg[5]: taps per round (0 = 1)

static void tap_task(void) {
    if (park_at && timer_expired32(timer_read32(), park_at)) {
        park_at = 0;
        wl_log("diag: parking the radio\n");
        hidq_clear();
        module_park();
        park_disconnected = true;
    }
    if (!tap_left || !timer_expired32(timer_read32(), tap_next)) return;
    tap_down = !tap_down;
    if (tap_down) last_matrix_activity_trigger(); // counts as typing, like a real key
    if (tap_kc >= QK_KB_0 && tap_kc <= QK_KB_31) {
        // Keyboard keycodes (WL_*) only exist in process_record_kb.
        keyrecord_t rec = {.event = {.pressed = tap_down, .time = timer_read() | 1}};
        process_record_kb(tap_kc, &rec);
    } else if (tap_down) {
        register_code16(tap_kc);
    } else {
        unregister_code16(tap_kc);
    }
    if (!tap_down) tap_left--;
    tap_next = timer_read32() + tap_gap;
}
#endif

static void selftest_task(void) {
    if (selftest != ST_RECONNECT) return;
    if (link == WL_LINK_CONNECTED) {
        wl_log("selftest: reconnected %lu ms after the self-wake. Done.\n", (unsigned long)timer_elapsed32(selftest_t));
        selftest = ST_OFF;
    } else if (timer_elapsed32(selftest_t) > 20000) {
        wl_log("selftest: no reconnect within 20 s (link %d). Done.\n", link);
        selftest = ST_OFF;
    }
}

/* ======================================================================= */
/* Keycodes                                                                */
/* ======================================================================= */

static uint16_t hold_key;
static uint32_t hold_since;
static bool     hold_fired;

static wl_mode_t key_mode(uint16_t kc) {
    switch (kc) {
        case WL_BT1:
            return WL_MODE_BT1;
        case WL_BT2:
            return WL_MODE_BT2;
        case WL_BT3:
            return WL_MODE_BT3;
        case WL_2G4:
            return WL_MODE_2G4;
        default:
            return WL_MODE_USB;
    }
}

static void hold_task(void) {
    if (hold_key && !hold_fired && timer_elapsed32(hold_since) >= WIRELESS_PAIR_HOLD_MS) {
        hold_fired = true;
        wl_pair(key_mode(hold_key));
    }
}

static void send_status_string(void) {
    char s[64];
    int  n = snprintf(s, sizeof(s), "%s", mode_name(active));
    if (bat_pct <= 100) {
        n += snprintf(s + n, sizeof(s) - n, " %u%%", bat_pct);
        if (bat_mv) n += snprintf(s + n, sizeof(s) - n, " %u.%02uV", bat_mv / 1000, (bat_mv % 1000) / 10);
    } else {
        n += snprintf(s + n, sizeof(s) - n, " battery ?");
    }
    n += snprintf(s + n, sizeof(s) - n, "%s", charging ? " charging" : (vbus ? " usb" : ""));
    if (module_version[0]) snprintf(s + n, sizeof(s) - n, " radio %s", module_version);
    send_string(s);
}

bool wl_process_record(uint16_t keycode, keyrecord_t *record) {
    bool pressed = record->event.pressed;
    switch (keycode) {
        case WL_BT1:
        case WL_BT2:
        case WL_BT3:
        case WL_2G4:
            if (pressed) {
                hold_key   = keycode;
                hold_since = timer_read32();
                hold_fired = false;
            } else if (hold_key == keycode) {
                if (!hold_fired) wl_select_mode(key_mode(keycode));
                hold_key = 0;
            }
            return false;
        case WL_USB:
            if (pressed) wl_select_mode(WL_MODE_USB);
            return false;
        case WL_PAIR:
            if (pressed) wl_pair(mode_is_wireless(active) ? active : (wl_mode_t)cfg.last_wireless);
            return false;
        case WL_BATT:
            if (pressed) send_status_string();
            return false;
        case WL_OFF:
            if (pressed) wl_power_off();
            return false;
        case WL_OTA:
            if (pressed) wl_ota_toggle();
            return false;
        // QMK's generic connection keycodes, mapped onto this board's modes.
        case QK_BLUETOOTH_PROFILE1:
        case QK_BLUETOOTH_PROFILE2:
        case QK_BLUETOOTH_PROFILE3:
            if (pressed) wl_select_mode(WL_MODE_BT1 + (keycode - QK_BLUETOOTH_PROFILE1));
            return false;
        case QK_OUTPUT_2P4GHZ:
            if (pressed) wl_select_mode(WL_MODE_2G4);
            return false;
        case QK_OUTPUT_USB:
            if (pressed) wl_select_mode(WL_MODE_USB);
            return false;
        case QK_OUTPUT_BLUETOOTH:
            if (pressed) wl_select_mode(cfg.last_wireless == WL_MODE_2G4 ? WL_MODE_BT1 : (wl_mode_t)cfg.last_wireless);
            return false;
        case QK_BLUETOOTH_UNPAIR:
            if (pressed) wl_pair(mode_is_wireless(active) ? active : (wl_mode_t)cfg.last_wireless);
            return false;
        default:
            return true;
    }
}

/* ======================================================================= */
/* Raw HID battery query (VIA channel, works over USB and 2.4G)            */
/* ======================================================================= */

#define WL_VIA_CMD_STATUS 0xB7

/* Status report, also pushed unsolicited over 2.4G (see push_status()):
 *  [0] 0xB7  [1..3] "Z75"  [4] version 1  [5] battery %  (0xFF unknown)
 *  [6..7] battery mV (LE)  [8] b0 USB power, b1 charging, b2 module ready
 *  [9] preferred mode  [10] active mode  [11] link state  [12] module flags
 *  [16..] module firmware version string */
static void fill_status(uint8_t *data, uint8_t length) {
    memset(data, 0, length);
    data[0]  = WL_VIA_CMD_STATUS;
    data[1]  = 'Z';
    data[2]  = '7';
    data[3]  = '5';
    data[4]  = 1;
    data[5]  = bat_pct;
    data[6]  = bat_mv & 0xFF;
    data[7]  = bat_mv >> 8;
    data[8]  = (vbus ? 1 : 0) | (charging ? 2 : 0) | (module_ready ? 4 : 0);
    data[9]  = cfg.preferred;
    data[10] = active;
    data[11] = link;
    data[12] = bat_flags;
    uint32_t up = timer_read32() / 1000;
    data[13]    = up > 0xFFFF ? 0xFF : up & 0xFF;
    data[14]    = up > 0xFFFF ? 0xFF : up >> 8;
    data[15]    = reset_cause;
    if (length > 16) strlcpy((char *)data + 16, module_version, length - 16);
}

/* Diagnostics (raw HID 0xB8, sub-command in [1]): drive the module from the PC.
 *  01 text..  send text + CRLF to the module     02  read log (reply [2]=n, [3..]=text)
 *  03 ms      PC2 reset pulse of ms              04  wake pulse
 *  05 baud32  restart the UART at baud (LE)      06 b  hold the driver (1) / release (0)
 *  07 h       driver reboot (h=1 hard)           08 lvl  drive PC2 (0/1)
 *  09 lvl     drive PA2 as GPIO (0/1), 0x0A: PA2 back to UART
 *  0B "DFU"   jump to the bootloader (for flashing without Fn+Esc)
 *  0C n16 gap 2.4G burst test                   0D ms   frame gap override
 *  0E         RGB driver state (powered, frames, line IRQs)
 *  0F 1/0     idle-timeout self test on / abort (last wireless mode, host in range)
 *  14 peek, 15 ERTC timer, 16 select mode, 17 radio update mode,
 *  18 fake battery level for the LEDs, 19 pair, 1A tap a key n times, 1B park the radio + tap (tests)
 * Release builds keep 02 (log) and 0B (bootloader); the rest needs
 * WIRELESS_DIAG = yes (keymap rules.mk or qmk compile -e WIRELESS_DIAG=yes). */
#define WL_VIA_CMD_DIAG 0xB8

static void diag(uint8_t *d, uint8_t length) {
    uint8_t sub = d[1];
    uint8_t arg[32];
    memcpy(arg, d + 2, MIN(length - 2, (int)sizeof(arg)));
    memset(d + 2, 0, length - 2);
    d[2] = 1; // ok

    switch (sub) {
        case 0x02: { // read log
            uint8_t n = 0;
            while (log_tail != log_head && 3 + n < length) {
                d[3 + n++] = log_ring[log_tail];
                log_tail   = (log_tail + 1) % LOG_RING;
            }
            d[2] = n;
            break;
        }
        case 0x0B: // jump to the DFU bootloader (needs [2..4] = "DFU" to avoid accidents)
            if (arg[0] == 'D' && arg[1] == 'F' && arg[2] == 'U') {
                bootloader_jump_pending = true;
            } else {
                d[2] = 0;
            }
            break;
#ifdef WIRELESS_DIAG
        // Development commands: not in release builds (see post_rules.mk).
        case 0x01: { // raw text to the module
            char text[31];
            memcpy(text, arg, sizeof(text) - 1);
            text[sizeof(text) - 1] = 0;
            wl_log("diag> %s\n", text);
            md_write_str(text);
            md_write_str("\r\n");
            break;
        }
        case 0x03:
            wl_log("diag: reset %u ms\n", arg[0]);
            gpio_set_pin_output(WIRELESS_RESET_PIN);
            gpio_write_pin_low(WIRELESS_RESET_PIN);
            wait_ms(arg[0] ? arg[0] : 10);
            gpio_write_pin_high(WIRELESS_RESET_PIN);
            break;
        case 0x04:
            wl_log("diag: wake\n");
            md_wake();
            break;
        case 0x05: {
            uint32_t baud = arg[0] | arg[1] << 8 | (uint32_t)arg[2] << 16 | (uint32_t)arg[3] << 24;
            wl_log("diag: baud %lu\n", (unsigned long)baud);
            md_uart_start(baud);
            break;
        }
        case 0x06:
            diag_hold = arg[0];
            wl_log("diag: hold %d\n", diag_hold);
            break;
        case 0x07:
            wl_log("diag: reboot %d\n", arg[0]);
            boot_failures = 0;
            module_reboot(arg[0]);
            break;
        case 0x08:
            gpio_set_pin_output(WIRELESS_RESET_PIN);
            gpio_write_pin(WIRELESS_RESET_PIN, arg[0]);
            wl_log("diag: PC2=%d\n", arg[0]);
            break;
        case 0x09:
            palSetLineMode(WIRELESS_TX_PIN, PAL_MODE_OUTPUT_PUSHPULL);
            palWriteLine(WIRELESS_TX_PIN, arg[0] ? PAL_HIGH : PAL_LOW);
            wl_log("diag: PA2=%d\n", arg[0]);
            break;
        case 0x0A:
            palSetLineMode(WIRELESS_TX_PIN, PAL_MODE_ALTERNATE_PUSHPULL);
            wl_log("diag: PA2=uart\n");
            break;
        case 0x0C: { // burst test: n numbered raw frames (2.4G -> dongle FF60) arg[2] ms apart
            uint16_t n   = arg[0] | arg[1] << 8;
            uint8_t  gap = arg[2];
            if (active != WL_MODE_2G4 || link != WL_LINK_CONNECTED || (uint32_t)n * gap > 3000) {
                d[2] = 0;
                break;
            }
            wl_log("diag: burst %u x %u ms\n", n, gap);
            for (uint16_t i = 0; i < n; i++) {
                frame_t f = {.len = 2 + RAW_EPSIZE, .buf = {RAW_EPSIZE + 1, FT_RAW, 0xB9, i & 0xFF, i >> 8, gap}};
                frame_send(&f);
                if (gap) wait_ms(gap);
            }
            break;
        }
#ifdef RGB_MATRIX_ENABLE
        case 0x0E: { // RGB driver state: [3] powered, [4..7] frames, [8..11] line IRQs
            uint32_t f = zoom75_rgb_frames(), l = zoom75_rgb_lines();
            d[3] = zoom75_rgb_powered();
            memcpy(&d[4], &f, 4);
            memcpy(&d[8], &l, 4);
            break;
        }
        case 0x10: // RGB white balance: arg[0] 1 = set from arg[1..3]; reply [3..5] = r, g, b
            if (arg[0]) zoom75_rgb_set_wb(&arg[1]);
            zoom75_rgb_get_wb(&d[3]);
            break;
        case 0x12: // LED test: arg[0] LED index (0xFF = end the test), arg[1..3] r, g, b
            if (!zoom75_rgb_test(arg[0], &arg[1])) d[2] = 0;
            break;
#endif
        case 0x14: { // peek: arg[0..3] address (LE), arg[4] word count (max 6); reply [3..] words
            uint32_t a;
            memcpy(&a, &arg[0], 4);
            uint8_t n = arg[4] > 6 ? 6 : arg[4];
            if ((a & 3) || !((a >= 0x40000000U && a < 0x40030000U) || (a >= 0x20000000U && a < 0x20008000U) || (a >= 0xE0000000U))) {
                d[2] = 0;
                break;
            }
            for (uint8_t i = 0; i < n; i++) {
                uint32_t v = ((volatile uint32_t *)a)[i];
                memcpy(&d[3 + 4 * i], &v, 4);
            }
            break;
        }
        case 0x16: // select a connection mode, as the WL_* keys do (automated tests)
            wl_log("diag: select mode %u\n", arg[0]);
            if (arg[0] < WL_MODE_COUNT) {
                wl_select_mode((wl_mode_t)arg[0]);
            } else {
                d[2] = 0;
            }
            break;
        case 0x17: // radio update mode on/off, as WL_OTA (automated tests)
            wl_log("diag: ota toggle\n");
            wl_ota_toggle();
            break;
        case 0x15: // ERTC wakeup timer on/off while awake (diagnostics)
            lpm_ertc_arm(arg[0]);
            break;
        case 0x0F: // idle-timeout self test (see selftest above); arg 0 aborts
            if (arg[0] && module_ready) {
                selftest = ST_IDLE_RUN;
                last_matrix_activity_trigger(); // count the idle time from now
                wl_log("selftest: start (fake battery, link timeout %u ms)\n", WIRELESS_LINK_IDLE_MS);
            } else {
                d[2]     = arg[0] ? 0 : 1;
                selftest = ST_OFF;
            }
            break;
        case 0x19: // pair arg[0] mode, as holding its key (automated tests)
            wl_log("diag: pair %u\n", arg[0]);
            if (arg[0] < WL_MODE_COUNT && mode_is_wireless((wl_mode_t)arg[0])) {
                wl_pair((wl_mode_t)arg[0]);
            } else {
                d[2] = 0;
            }
            break;
        case 0x1A: // tap: arg[0..1] keycode, arg[2..3] count, arg[4] ms per press/release
            tap_kc   = arg[0] | arg[1] << 8;
            tap_left = arg[2] | arg[3] << 8;
            tap_gap  = arg[4];
            tap_down = false;
            tap_next = timer_read32();
            break;
        case 0x1B: // first key after a link drop: park the radio in 300 ms (reply goes out
                   // first), then tap arg[2..3] once, arg[0..1] ms after that; with arg[4] = 1
                   // at the self test's self-wake from deep sleep instead (run 0F first); with
                   // arg[4] = 2 no park: tap at the wake 60 s idle (link up, radio dozing);
                   // arg[5] taps instead of one (a burst, as typing through the reconnect),
                   // arg[6] ms per press/release (0 = 40)
            park_at = arg[4] == 2 ? 0 : timer_read32() + 300; // 2: link stays up
            if (arg[4] != 2 && !park_at) park_at = 1;
            tap_kc      = arg[2] | arg[3] << 8;
            tap_on_wake = arg[4];
            tap_count   = arg[5] ? arg[5] : 1;
            tap_left    = tap_on_wake ? 0 : tap_count;
            tap_gap     = arg[6] ? arg[6] : 40;
            tap_down    = false;
            tap_next    = park_at + (arg[0] | arg[1] << 8);
            break;
        case 0x18: // LED battery view: arg[0] fake percent (0xFF = real), arg[1] 1 = look unplugged
            bat_fake_pct       = arg[0];
            bat_fake_unplugged = arg[1];
            wl_log("diag: fake battery %u, unplugged %u\n", arg[0], arg[1]);
            break;
        case 0x0D: // set the frame gap (ms)
            hid_gap_ms = arg[0];
            wl_log("diag: frame gap %u ms\n", hid_gap_ms);
            break;
#endif
        default:
            d[2] = 0;
            break;
    }
}

bool wl_via_command(uint8_t *data, uint8_t length) {
    if (length < 16) return false;
    if (data[0] == WL_VIA_CMD_DIAG) {
        diag(data, length);
        raw_hid_send(data, length);
        return true;
    }
    if (data[0] != WL_VIA_CMD_STATUS) return false;
    fill_status(data, length);
    raw_hid_send(data, length);
    return true;
}

/* 2.4G: the PC cannot poll without keeping the radio awake (and the MCU can't
 * hear it while asleep), so the keyboard pushes its status to the dongle's raw
 * HID interface instead: on battery change, else at most every 5 minutes, and
 * only while it is awake anyway. tools/zoom75-battery.html listens for it. */
#define STATUS_PUSH_MS 300000

static void push_status(bool changed) {
#ifdef RAW_ENABLE
    static uint32_t last;
    static bool     pushed_once;
    if (active != WL_MODE_2G4 || link != WL_LINK_CONNECTED) return;
    if (!changed && pushed_once && timer_elapsed32(last) < STATUS_PUSH_MS) return;
    pushed_once = true;
    last        = timer_read32();
    uint8_t f[2 + RAW_EPSIZE] = {RAW_EPSIZE + 1, FT_RAW};
    fill_status(&f[2], RAW_EPSIZE);
    hidq_push(f, sizeof(f));
#endif
}

/* ======================================================================= */
/* QMK Bluetooth driver API                                                */
/* ======================================================================= */

void bluetooth_init(void) {
    reset_cause = CRM->CTRLSTS >> 24;
    CRM->CTRLSTS |= CRM_CTRLSTS_RSTFC;
    wl_log("wl: boot, reset cause %02x\n", reset_cause);
    gpio_set_pin_input(WIRELESS_VBUS_PIN);
    gpio_set_pin_input_high(WIRELESS_CHARGE_PIN);
#ifdef BOARD_LED_POWER_PIN
    gpio_set_pin_output(BOARD_LED_POWER_PIN);
    gpio_write_pin_low(BOARD_LED_POWER_PIN);
#endif
#ifdef BOARD_AUX_ENABLE_PIN
    gpio_set_pin_output(BOARD_AUX_ENABLE_PIN);
    gpio_write_pin_high(BOARD_AUX_ENABLE_PIN);
#endif
    md_init_pins();

    wait_us(50);
    vbus     = gpio_read_pin(WIRELESS_VBUS_PIN);
    charging = !gpio_read_pin(WIRELESS_CHARGE_PIN);
    wl_log("wl: at boot vbus %d, charging %d\n", vbus, charging);

    cfg_load();
    radio_family = mode_family((wl_mode_t)cfg.last_wireless); // it keeps the firmware it last ran
    active = WL_MODE_USB;
    link   = WL_LINK_BOOTING;
    apply_mode(true); // picks the host; the module follows once it is ready

    module_reboot(false);
}

void bluetooth_task(void) {
    if (bootloader_jump_pending) {
        wait_ms(50); // let the reply leave
        reset_keyboard();
    }
    md_rx_task();
    if (diag_hold) return;
    if (ota_mode) {
        at_task(); // replies only; nothing new is queued while updating
        if (timer_elapsed32(ota_since) > WIRELESS_OTA_MAX_MS) {
            wl_log("wl: radio update mode timed out\n");
            ota_mode      = false;
            boot_failures = 0;
            module_reboot(true);
        }
        return;
    }
    if (park_settle_until && timer_expired32(timer_read32(), park_settle_until)) park_settled(); // no standby event
    if (image_switch_at && timer_expired32(timer_read32(), image_switch_at)) {
        image_switch_at = 0;
        boot_failures   = 0;
        module_reboot(true);
    }
    if (switch_check_at && timer_expired32(timer_read32(), switch_check_at)) {
        switch_check_at = 0;
        if (switch_pending && !switch_started) {
            if (switch_resets < SWITCH_RESETS) {
                switch_resets++;
                wl_log("wl: radio kept its old firmware, resetting it (%d)\n", switch_resets);
                switch_started = true; // the reset switches it
                boot_failures  = 0;
                module_reboot(true);
            } else {
                // Don't loop: take the link as it is (logged; the next mode change tries again).
                wl_log("wl: radio did not switch firmware, giving up\n");
                radio_family   = mode_family(active);
                switch_pending = false;
                if (module_ready) module_connect(false);
            }
        }
    }
    power_task();
    boot_task();
    at_task();
    link_task();
    hid_task();
    hold_task();
    selftest_task();
#ifdef WIRELESS_DIAG
    tap_task();
#endif
    usb_suspend_task();
    lpm_task();
}

bool bluetooth_is_connected(void) {
    return link == WL_LINK_CONNECTED;
}

bool bluetooth_can_send_nkro(void) {
    return keymap_config.nkro;
}

uint8_t bluetooth_keyboard_leds(void) {
    return host_leds;
}

void bluetooth_send_keyboard(report_keyboard_t *report) {
    uint8_t f[9] = {8, FT_KEYBOARD, report->mods};
    memcpy(&f[3], report->keys, 6);
    remember(&last_kb, f, sizeof(f));
    hidq_push(f, sizeof(f));
}

void bluetooth_send_nkro(report_nkro_t *report) {
    // Module NKRO: modifiers + 128-bit bitmap for usages 0x00-0x7F (dongle descriptor).
    uint8_t f[19] = {0x12, FT_NKRO, report->mods};
    memcpy(&f[3], report->bits, 16);
    remember(&last_kb, f, sizeof(f));
    hidq_push(f, sizeof(f));
}

void bluetooth_send_mouse(report_mouse_t *report) {
    int16_t x  = report->x;
    int16_t y  = report->y;
    uint8_t f[9] = {8, FT_MOUSE, report->buttons, x & 0xFF, (x >> 8) & 0xFF, y & 0xFF, (y >> 8) & 0xFF, (uint8_t)report->v, (uint8_t)report->h};
    uint8_t rest[9] = {8, FT_MOUSE, report->buttons};
    remember(&last_mouse, rest, sizeof(rest));
    hidq_push(f, sizeof(f));
}

void bluetooth_send_consumer(uint16_t usage) {
    uint8_t f[8] = {7, FT_CONSUMER, usage & 0xFF, usage >> 8};
    remember(&last_consumer, f, sizeof(f));
    hidq_push(f, sizeof(f));
}

void bluetooth_send_system(uint16_t usage) {
    // Module/dongle system report: 1 = power down, 2 = sleep, 3 = wake (usage - 0x80).
    uint8_t code = (usage >= 0x81 && usage <= 0x83) ? usage - 0x80 : 0;
    uint8_t f[3] = {2, FT_SYSTEM, code};
    remember(&last_system, f, sizeof(f));
    hidq_push(f, sizeof(f));
}

void bluetooth_send_raw_hid(uint8_t *data, uint8_t length) {
#ifdef RAW_ENABLE
    if (!raw_from_wireless) {
        // The request came in over USB (cable plugged in while in wireless mode).
        send_raw_hid(data, length);
        return;
    }
    if (active != WL_MODE_2G4 || length > 32) return;
    uint8_t f[34] = {length + 1, FT_RAW};
    memcpy(&f[2], data, length);
    hidq_push(f, length + 2);
#endif
}

/* ======================================================================= */
/* Status + LPM hooks                                                      */
/* ======================================================================= */

wl_mode_t wl_preferred_mode(void) {
    return (wl_mode_t)cfg.preferred;
}
wl_mode_t wl_active_mode(void) {
    return active;
}
wl_link_t wl_link_state(void) {
    return link;
}
bool wl_wireless_active(void) {
    return mode_is_wireless(active);
}
bool wl_usb_present(void) {
#ifdef WIRELESS_DIAG
    if (bat_fake_unplugged) return false;
#endif
    return vbus;
}
bool wl_charging(void) {
    return charging;
}
uint8_t wl_battery_percent(void) {
#ifdef WIRELESS_DIAG
    if (bat_fake_pct <= 100) return bat_fake_pct;
#endif
    return bat_pct;
}
uint16_t wl_battery_mv(void) {
    return bat_mv;
}

bool wl_can_sleep(void) {
    if (!mode_is_wireless(active) || vbus) return false;
    if (hold_key || at_busy || atq_count || link_verify || park_settle_until) return false;
    // Frames waiting for the link keep us up, except with no host to send them to
    // (not found / PC off): the next key reconnects and re-sends the key state.
    if ((hidq_count || hid_resync) && link != WL_LINK_DISCONNECTED) return false;
    if (link == WL_LINK_BOOTING || link == WL_LINK_PAIRING || link == WL_LINK_RECONNECTING) return false;
    return true;
}

bool wl_force_sleep(void) {
    return force_sleep && module_parked;
}

void wl_before_sleep(void) {
    wl_log("wl: sleep (%s, link %d)\n", mode_name(active), link);
    md_uart_stop();
}

/* Idle time for the link timeout: awake time since the last input (QMK's timer
 * stops in deep sleep) plus the ERTC-counted time of every sleep since then.
 * Summing over sleeps matters: anything that wakes the MCU without input
 * (encoder noise, a stray edge) must not restart the minute. */
static uint32_t slept_idle_ms;      // counted sleep since the last input
static uint32_t slept_idle_mark;    // last_input_activity_time() it belongs to

static uint32_t link_idle_ms(void) {
    if (last_input_activity_time() != slept_idle_mark) {
        slept_idle_mark = last_input_activity_time();
        slept_idle_ms   = 0;
    }
    return last_input_activity_elapsed() + slept_idle_ms;
}

uint32_t wl_sleep_timeout_ms(void) {
    if (selftest == ST_IDLE_RUN && link == WL_LINK_DISCONNECTED && module_parked) return SELFTEST_WAKE_MS;
    if (vbus || !mode_is_wireless(active) || link != WL_LINK_CONNECTED) return 0;
    uint32_t idle = link_idle_ms();
    return idle >= WIRELESS_LINK_IDLE_MS ? 1 : WIRELESS_LINK_IDLE_MS - idle;
}

void wl_after_wake(bool timed_out) {
    wl_log("wl: wake%s (%lu sleeps, %lu ms counted asleep, why %lx%s)\n", timed_out ? " (idle timeout)" : "", (unsigned long)lpm_sleep_count(), (unsigned long)lpm_last_sleep_ms(), (unsigned long)lpm_wake_why(), lpm_ertc_flag_stuck() ? ", ERTC flag stuck" : "");
    force_sleep = false;
    link_idle_ms(); // reset the sum first if there was input before this sleep
    slept_idle_ms += lpm_last_sleep_ms();
    md_uart_start(MD_BAUD_DEFAULT);
    if (selftest == ST_IDLE_RUN && timed_out && link == WL_LINK_DISCONNECTED) {
        // The radio is parked and nobody is pressing keys: act as the key press.
        wl_log("selftest: self-wake, reconnecting as for a key press\n");
        selftest   = ST_RECONNECT;
        selftest_t = timer_read32();
#ifdef WIRELESS_DIAG
        if (tap_on_wake) { // a real key instead: its frame wakes the radio
            tap_on_wake = 0;
            tap_left    = tap_count;
            tap_next    = timer_read32();
            return;
        }
#endif
        kick_link();
        return;
    }
#ifdef WIRELESS_DIAG
    if (tap_on_wake == 2 && timed_out && link == WL_LINK_CONNECTED) {
        wl_log("diag: tap at this wake, as a key press would\n");
        tap_on_wake = 0;
        tap_left    = tap_count;
        tap_next    = timer_read32();
        timed_out   = false; // a key woke us: no park
    }
#endif
    if (timed_out && link == WL_LINK_CONNECTED && mode_is_wireless(active)) {
        // A minute without keys: drop the link and park the radio, like stock
        // (0x08014BF4). The next key wakes it, which restarts it, and reconnects.
        wl_log("wl: idle, parking the radio\n");
        hidq_clear();
        module_park();
        park_disconnected = true;
        return;
    }
    if (link == WL_LINK_FAILED) {
        boot_failures = 0;
        module_reboot(true);
        return;
    }
    if (!module_ready || !mode_is_wireless(active)) return;

    // A parked radio restarts when woken: leave it parked. The key press that woke
    // us queues a reconnect, and at_task() wakes it through module_reboot(), which
    // waits for "System is up" instead of talking into the restart (that cost three
    // AT+KEYBOARD timeouts). A wake without a key then costs the radio nothing.
    if (module_parked) return;
    // Events may have been missed while we slept (module idle, link drop), so
    // wake the module; it is harmless when it is already awake.
    module_wake_now();
    if (link == WL_LINK_CONNECTED) {
        // Hold key frames until the module confirms the link is still up.
        link_verify       = true;
        conn_query_result = 0;
        at_push("AT+CONN?", TAG_CONN_QUERY, 300, 2, 0);
    }
    // Otherwise the key press that woke us queues a frame, which reconnects.
}
