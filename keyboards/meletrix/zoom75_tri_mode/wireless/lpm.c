// Copyright 2026
// SPDX-License-Identifier: GPL-2.0-or-later
//
// AT32F415 deep sleep, modelled on the stock firmware's idle path
// (FUN_0800e28c -> FUN_080031a0 / FUN_0800201c / FUN_08002da0):
//   1. system clock back to HICK, PLL and HEXT off;
//   2. every pin analog except the ones that must hold a level;
//   3. rows driven low, columns pulled up, EXINT *events* on every column
//      (falling edge) and on encoder A (both edges);
//   4. PWC: deep sleep (not standby), LDO in low-power mode; WFE.
// On wake: GPIO restored from a snapshot, clocks re-initialised, USB left off
// until VBUS appears.
//
// The column pins all sit on distinct EXINT lines (0,1,2,3,4,5,6,7,8,9,11,
// 12,13,14,15) and encoder A (C10) takes line 10, so every key can wake us.
//
// The knob: only A can wake us (B, C11, would need line 11, a column's). The
// encoder driver polls the pins from the main loop, which runs only after the
// clocks are back (a few ms), so the edge that woke us, and in one direction
// the B edge before it, used to arrive as one two-step jump, which the driver
// drops; and with no step counted we slept again 50 ms later. So a turn after
// the 10 s doze was lost detent after detent until one was slow enough. Now the
// core samples A and B microseconds after the wake, the steps are replayed to
// the driver in order, and an encoder wake keeps us up ENC_WAKE_HOLD_MS.
#include <hal.h>
#include "quantum.h"
#include "usb_main.h"
#include "wireless.h"
#include "lpm.h"
#ifdef RGB_MATRIX_ENABLE
#    include "rgb/zoom75_rgb.h"
#endif

static const pin_t lpm_rows[] = MATRIX_ROW_PINS;
static const pin_t lpm_cols[] = MATRIX_COL_PINS;
#ifdef ENCODER_A_PINS
static const pin_t lpm_enc[]   = ENCODER_A_PINS;
static const pin_t lpm_enc_b[] = ENCODER_B_PINS;
// From drivers/encoder/encoder_quadrature.c (public, no header).
extern void encoder_quadrature_handle_read(uint8_t index, uint8_t pin_a_state, uint8_t pin_b_state);
// After a knob wake, stay up this long even if no detent was counted yet.
#    define ENC_WAKE_HOLD_MS 1000
#endif

static bool     usb_stopped;
static uint32_t sleeps;
static uint32_t last_slept_ms; // ERTC-counted time of the last sleep (0 without a timeout)
static uint32_t wake_why;      // why the last sleep ended: LPM_WAKE_* | EXINT_INTSTS bits << 8
static uint32_t key_woke_at;   // a key woke us: stay up until the matrix has seen it (debounce)
static uint32_t key_woke_hold; // ms to stay up after that wake
static bool     key_woke;

/* --------------------------------------------------------------- GPIO */

static GPIO_TypeDef *const ports[] = {GPIOA, GPIOB, GPIOC, GPIOD, GPIOF};

typedef struct {
    uint32_t cfglr, cfghr, odt;
} port_snap_t;

static port_snap_t snap[ARRAY_SIZE(ports)];

static void gpio_snapshot(void) {
    for (uint8_t i = 0; i < ARRAY_SIZE(ports); i++) {
        snap[i].cfglr = ports[i]->CFGLR;
        snap[i].cfghr = ports[i]->CFGHR;
        snap[i].odt   = ports[i]->ODT;
    }
}

static void gpio_restore(void) {
    for (uint8_t i = 0; i < ARRAY_SIZE(ports); i++) {
        ports[i]->ODT   = snap[i].odt;
        ports[i]->CFGLR = snap[i].cfglr;
        ports[i]->CFGHR = snap[i].cfghr;
    }
}

static int8_t port_index(pin_t pin) {
    GPIO_TypeDef *p = (GPIO_TypeDef *)PAL_PORT(pin);
    for (uint8_t i = 0; i < ARRAY_SIZE(ports); i++) {
        if (ports[i] == p) return i;
    }
    return -1;
}

/* One pin's configuration back from the snapshot (ODT is never changed in
 * sleep, so a pulled-up input is pulled up again). */
__attribute__((unused)) static void gpio_restore_pin(pin_t pin) {
    int8_t i = port_index(pin);
    if (i < 0) return;
    uint32_t pad = PAL_PAD(pin);
    if (pad < 8) {
        uint32_t m      = 0xFU << (pad * 4);
        ports[i]->CFGLR = (ports[i]->CFGLR & ~m) | (snap[i].cfglr & m);
    } else {
        uint32_t m      = 0xFU << ((pad - 8) * 4);
        ports[i]->CFGHR = (ports[i]->CFGHR & ~m) | (snap[i].cfghr & m);
    }
}

/* Everything analog (no Schmitt trigger, no leakage from floating inputs)
 * except the pins listed, which keep their current configuration and level. */
static void gpio_analog_except(const pin_t *keep, uint8_t n) {
    uint32_t keep_lo[ARRAY_SIZE(ports)] = {0};
    uint32_t keep_hi[ARRAY_SIZE(ports)] = {0};
    for (uint8_t k = 0; k < n; k++) {
        int8_t i = port_index(keep[k]);
        if (i < 0) continue;
        uint32_t pad = PAL_PAD(keep[k]);
        if (pad < 8) {
            keep_lo[i] |= 0xFU << (pad * 4);
        } else {
            keep_hi[i] |= 0xFU << ((pad - 8) * 4);
        }
    }
    for (uint8_t i = 0; i < ARRAY_SIZE(ports); i++) {
        ports[i]->CFGLR &= keep_lo[i]; // MODE=00 CNF=00 = analog
        ports[i]->CFGHR &= keep_hi[i];
    }
}

/* -------------------------------------------------------------- EXINT */

static uint32_t exint_mask;

static void exint_arm(pin_t pin, bool rising, bool falling) {
    uint32_t pad = PAL_PAD(pin);
    uint32_t bit = 1U << pad;
    if (exint_mask & bit) return; // line taken by another pin
    // Port code = (port - GPIOA) / 0x400, same as ChibiOS' PAL (GPIOF = 5).
    uint32_t portidx = (((uint32_t)PAL_PORT(pin) - (uint32_t)GPIOA) >> 10U) & 0xFU;
    uint32_t cr      = pad >> 2;
    uint32_t off     = (pad & 3U) * 4U;
    IOMUX->EXINTC[cr] = (IOMUX->EXINTC[cr] & ~(0xFU << off)) | (portidx << off);
    if (rising) EXINT->POLCFG1 |= bit;
    if (falling) EXINT->POLCFG2 |= bit;
    exint_mask |= bit;
}

static void exint_disarm(void) {
    EXINT->EVTEN &= ~exint_mask;
    EXINT->POLCFG1 &= ~exint_mask;
    EXINT->POLCFG2 &= ~exint_mask;
    EXINT->INTSTS = exint_mask;
    exint_mask    = 0;
}

/* -------------------------------------------------------------- clock */

static void clock_to_hick(void) {
    // Same as stock FUN_080031a0: run from HICK, PLL and HEXT off.
    CRM->CTRL |= CRM_CTRL_HICKEN;
    while (!(CRM->CTRL & CRM_CTRL_HICKSTBL)) {
    }
    CRM->CFG &= ~CRM_CFG_SCLKSEL;
    while ((CRM->CFG & CRM_CFG_SCLKSTS) != CRM_CFG_SCLKSTS_HICK) {
    }
    CRM->CTRL &= ~(CRM_CTRL_PLLEN | CRM_CTRL_HEXTEN);
}

/* --------------------------------------------------------------- ERTC */
/* The ERTC wakeup timer runs from LICK (~40 kHz) in deep sleep, while SysTick
 * does not. While a sleep has a timeout it wakes the core every ERTC_TICK_MS
 * to count time (a few microseconds on HICK, then back to sleep), so the
 * radio link can be dropped after WIRELESS_LINK_IDLE_MS, like stock. A key
 * wake loses less than one tick. The event reaches the core on EXINT line 22,
 * which no key uses. LICK is not precise (datasheet range 30-60 kHz), so the
 * counted time is approximate. (The ERTC calendar did not read back correctly
 * across deep sleep, so it isn't used.) */
#define ERTC_TICK_MS 1000U
#define ERTC_EXINT (1U << 22)
#define LICK_HZ 40000U

static bool ertc_ready;

static void ertc_init(void) {
    CRM->APB1EN |= CRM_APB1EN_PWCEN;
    PWC->CTRL |= PWC_CTRL_BPWEN;
    CRM->CTRLSTS |= CRM_CTRLSTS_LICKEN;
    while (!(CRM->CTRLSTS & CRM_CTRLSTS_LICKSTBL)) {
    }
    const uint32_t want = CRM_BPDC_ERTCSEL_LICK | CRM_BPDC_ERTCEN;
    if ((CRM->BPDC & (CRM_BPDC_ERTCSEL | CRM_BPDC_ERTCEN)) != want) {
        // The stock firmware may have left the ERTC on another clock; the
        // source can only change after a battery-powered-domain reset.
        if (CRM->BPDC & CRM_BPDC_ERTCSEL) {
            CRM->BPDC |= CRM_BPDC_BPDRST;
            CRM->BPDC &= ~CRM_BPDC_BPDRST;
        }
        CRM->BPDC = (CRM->BPDC & ~CRM_BPDC_ERTCSEL) | CRM_BPDC_ERTCSEL_LICK;
        CRM->BPDC |= CRM_BPDC_ERTCEN;
    }
    ertc_ready = true;
}

static inline void ertc_unlock(void) {
    ERTC->WP = 0xCA;
    ERTC->WP = 0x53;
}

static inline void ertc_lock(void) {
    ERTC->WP = 0xFF;
}

/* Clear the wakeup flag, else the EXINT line stays high and the next tick
 * makes no edge. ERTC_STS is write protected on AT32 (the vendor library's
 * ertc_flag_clear() unlocks too). */
static void ertc_clear_flag(void) {
    ertc_unlock();
    ERTC->STS = ~(ERTC_STS_WATF | ERTC_STS_IMEN) | (ERTC->STS & ERTC_STS_IMEN);
    ertc_lock();
    EXINT->INTSTS = ERTC_EXINT;
}

/* Wake after ms (0 = timer off). */
static void ertc_wakeup(uint32_t ms) {
    if (!ertc_ready) {
        if (!ms) return;
        ertc_init();
    }
    PWC->CTRL |= PWC_CTRL_BPWEN; // ERTC writes need battery-domain access
    ertc_unlock();
    ERTC->CTRL &= ~(ERTC_CTRL_WATEN | ERTC_CTRL_WATIEN);
    if (ms) {
        uint32_t guard = 100000;
        while (!(ERTC->STS & ERTC_STS_WATWF) && --guard) {
        }
        uint32_t n = (LICK_HZ / 16U) * ms / 1000U; // WATCLK 000 = ERTC_CLK / 16
        ERTC->WAT  = n ? n - 1U : 0U;
        ERTC->CTRL = (ERTC->CTRL & ~ERTC_CTRL_WATCLK) | ERTC_CTRL_WATIEN;
        ERTC->CTRL |= ERTC_CTRL_WATEN;
    }
    ertc_lock();
    ertc_clear_flag();
}

void lpm_ertc_arm(bool on) {
    ertc_wakeup(on ? ERTC_TICK_MS : 0);
}

bool lpm_ertc_flag_stuck(void) {
    return ertc_ready && (ERTC->STS & ERTC_STS_WATF);
}

/* -------------------------------------------------------------- sleep */

static bool any_column_low(void) {
    for (uint8_t i = 0; i < ARRAY_SIZE(lpm_cols); i++) {
        if (!gpio_read_pin(lpm_cols[i])) return true;
    }
    return false;
}

static bool matrix_idle(void) {
    for (uint8_t r = 0; r < MATRIX_ROWS; r++) {
        if (matrix_get_row(r)) return false;
    }
    return true;
}

static void lpm_enter(uint32_t timeout_ms) {
    bool timed_out = false;
    wake_why       = 0;
    wl_before_sleep();

    if (!usb_stopped) {
        usbDisconnectBus(&USB_DRIVER);
        usbStop(&USB_DRIVER);
        usb_stopped = true;
    }

#ifdef RGB_MATRIX_ENABLE
    zoom75_rgb_sleep(); // LED rail off, scanning stopped; the first flush after wake restarts it
#endif
    gpio_snapshot(); // normal configuration, restored on wake

    // Wake source: every row low, every column pulled up.
    for (uint8_t r = 0; r < ARRAY_SIZE(lpm_rows); r++) {
        gpio_set_pin_output(lpm_rows[r]);
        gpio_write_pin_low(lpm_rows[r]);
    }
    for (uint8_t c = 0; c < ARRAY_SIZE(lpm_cols); c++) {
        gpio_set_pin_input_high(lpm_cols[c]);
    }
    wait_us(30);
    if (any_column_low()) {
        // A key went down while we were getting ready: don't sleep.
        wake_why      = LPM_WAKE_COLUMN;
        key_woke      = true;
        key_woke_at   = timer_read32();
        key_woke_hold = 50;
        gpio_restore();
        wl_after_wake(false);
        return;
    }

#ifdef ENCODER_A_PINS
    // Knob position as we go to sleep (B goes analog below, so read it now).
    uint8_t enc_a0[ARRAY_SIZE(lpm_enc)], enc_b0[ARRAY_SIZE(lpm_enc)];
    uint8_t enc_a1[ARRAY_SIZE(lpm_enc)], enc_b1[ARRAY_SIZE(lpm_enc)];
    for (uint8_t e = 0; e < ARRAY_SIZE(lpm_enc); e++) {
        enc_a0[e] = gpio_read_pin(lpm_enc[e]) ? 1 : 0;
        enc_b0[e] = gpio_read_pin(lpm_enc_b[e]) ? 1 : 0;
    }
#endif

    // Everything else analog, except pins that must hold a level.
    static pin_t keep[ARRAY_SIZE(lpm_rows) + ARRAY_SIZE(lpm_cols) + 8];
    uint8_t      nkeep = 0;
    for (uint8_t r = 0; r < ARRAY_SIZE(lpm_rows); r++) keep[nkeep++] = lpm_rows[r];
    for (uint8_t c = 0; c < ARRAY_SIZE(lpm_cols); c++) keep[nkeep++] = lpm_cols[c];
#ifdef ENCODER_A_PINS
    for (uint8_t e = 0; e < ARRAY_SIZE(lpm_enc); e++) keep[nkeep++] = lpm_enc[e];
#endif
    keep[nkeep++] = WIRELESS_TX_PIN;    // module RX must idle high
    keep[nkeep++] = WIRELESS_RESET_PIN; // module out of reset
#ifdef BOARD_LED_POWER_PIN
    keep[nkeep++] = BOARD_LED_POWER_PIN; // LED rail stays off
#endif
#ifdef BOARD_AUX_ENABLE_PIN
    keep[nkeep++] = BOARD_AUX_ENABLE_PIN;
#endif
    gpio_analog_except(keep, nkeep);

#ifdef ENCODER_A_PINS
    bool enc_level[ARRAY_SIZE(lpm_enc)];
    for (uint8_t e = 0; e < ARRAY_SIZE(lpm_enc); e++) enc_level[e] = gpio_read_pin(lpm_enc[e]);
#endif

    __disable_irq();

    exint_mask = 0;
    for (uint8_t c = 0; c < ARRAY_SIZE(lpm_cols); c++) exint_arm(lpm_cols[c], false, true);
#ifdef ENCODER_A_PINS
    for (uint8_t e = 0; e < ARRAY_SIZE(lpm_enc); e++) exint_arm(lpm_enc[e], true, true);
#endif
    EXINT->INTSTS = exint_mask;
    EXINT->EVTEN |= exint_mask;
    uint32_t slept_ms = 0;
    if (timeout_ms) {
        ertc_wakeup(ERTC_TICK_MS);
        EXINT->POLCFG1 |= ERTC_EXINT;
        EXINT->EVTEN |= ERTC_EXINT;
    }

    clock_to_hick();

    // Deep sleep (LPSEL=0), LDO in low-power mode (VRSEL=1).
    PWC->CTRL = (PWC->CTRL & ~PWC_CTRL_LPSEL) | PWC_CTRL_VRSEL;
    SCB->SCR |= SCB_SCR_SLEEPDEEP_Msk;
    sleeps++;
    for (;;) {
        __SEV();
        __WFE();
        __WFE();
        // Only an armed line counts; anything else (debug, stray event) sleeps again.
        if (EXINT->INTSTS & exint_mask) {
            wake_why = LPM_WAKE_EXINT | (EXINT->INTSTS & exint_mask) << 8;
            break;
        }
        // ERTC tick: count it and go straight back to sleep (still on HICK).
        // Test the ERTC's own flag: with the line set up as an event only
        // (EVTEN, no INTEN), EXINT_INTSTS bit 22 is never set on this chip, so
        // checking it missed every tick and left WATF set (no more edges).
        if (timeout_ms && (ERTC->STS & ERTC_STS_WATF)) {
            ertc_clear_flag();
            slept_ms += ERTC_TICK_MS;
            if (slept_ms >= timeout_ms) {
                timed_out = true;
                wake_why  = LPM_WAKE_TIMEOUT;
                break;
            }
        }
        if (any_column_low()) {
            wake_why = LPM_WAKE_COLUMN;
            break;
        }
#ifdef ENCODER_A_PINS
        bool moved = false;
        for (uint8_t e = 0; e < ARRAY_SIZE(lpm_enc); e++) moved |= gpio_read_pin(lpm_enc[e]) != enc_level[e];
        if (moved) {
            wake_why = LPM_WAKE_ENCODER;
            break;
        }
#endif
    }
    SCB->SCR &= ~SCB_SCR_SLEEPDEEP_Msk;
    last_slept_ms = slept_ms;

#ifdef ENCODER_A_PINS
    // Knob position now, microseconds after the edge (still on HICK): B back to
    // a pulled-up input, a few us for the pull-up, then read both.
    for (uint8_t e = 0; e < ARRAY_SIZE(lpm_enc); e++) gpio_restore_pin(lpm_enc_b[e]);
    for (volatile uint32_t i = 0; i < 40; i++) {
    }
    bool enc_woke = false;
    for (uint8_t e = 0; e < ARRAY_SIZE(lpm_enc); e++) {
        enc_a1[e] = gpio_read_pin(lpm_enc[e]) ? 1 : 0;
        enc_b1[e] = gpio_read_pin(lpm_enc_b[e]) ? 1 : 0;
        enc_woke |= enc_a1[e] != enc_a0[e] || enc_b1[e] != enc_b0[e];
    }
#endif

    if (timeout_ms) {
        EXINT->EVTEN &= ~ERTC_EXINT;
        EXINT->POLCFG1 &= ~ERTC_EXINT;
        ertc_wakeup(0);
    }
    exint_disarm();
    at32_clock_init(); // HEXT + PLL back to 144 MHz (also what reset does)

    __enable_irq();

    // Every pin exactly as before (rows unselected, UART TX parked high).
    gpio_restore();

    if (!timed_out) {
        key_woke      = true;
        key_woke_at   = timer_read32();
        key_woke_hold = 50;
    }
#ifdef ENCODER_A_PINS
    // Replay the knob's steps in order: the driver's last state is the position
    // we slept in, so the steps start there. Only A wakes us, within microseconds
    // of its edge, so if B moved too it moved first.
    for (uint8_t e = 0; e < ARRAY_SIZE(lpm_enc); e++) {
        encoder_quadrature_handle_read(e, enc_a0[e], enc_b0[e]);
        if (enc_a1[e] != enc_a0[e] && enc_b1[e] != enc_b0[e]) encoder_quadrature_handle_read(e, enc_a0[e], enc_b1[e]);
        encoder_quadrature_handle_read(e, enc_a1[e], enc_b1[e]);
    }
    if (enc_woke && !timed_out) key_woke_hold = ENC_WAKE_HOLD_MS;
#endif
    wl_after_wake(timed_out);
}

void lpm_usb_resume(void) {
    if (!usb_stopped) return;
    usb_stopped = false;
    init_usb_driver(&USB_DRIVER);
}

uint32_t lpm_sleep_count(void) {
    return sleeps;
}

uint32_t lpm_wake_why(void) {
    return wake_why;
}

uint32_t lpm_last_sleep_ms(void) {
    return last_slept_ms;
}

void lpm_task(void) {
    // Woken by a key: its press reaches the debounced matrix a few ms later, and
    // until then the matrix still looks idle. Give it time instead of trying to
    // sleep again (and bouncing straight back) in a loop.
    if (key_woke) {
        if (timer_elapsed32(key_woke_at) < key_woke_hold) return;
        key_woke = false;
    }
    if (!wl_can_sleep()) return;
    if (!wl_force_sleep() && last_input_activity_elapsed() < WIRELESS_LPM_TIMEOUT_MS) return;
    if (!matrix_idle()) return; // a held key gives no edge to wake on
    lpm_enter(wl_sleep_timeout_ms());
}
