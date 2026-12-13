// Copyright 2026
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Per-key RGB for the Zoom75 tri-mode PCB: QMK rgb_matrix "custom" driver.
// Reverse-engineered from the stock firmware (stock_kb_WQ206A1UBTG2_20250412);
// see rgb/README.md for the addresses and the reasoning.
//
// Hardware:
//   - 3 daisy-chained 16-channel constant-current LED drivers with on-chip
//     frame memory (S-PWM type), fed over SPI1: PA5 SCK, PA7 MOSI, PA4 latch.
//     Data is 16 bits per channel, 48 words (3 chips x 16) per scan line.
//   - 6 scan lines (common anode) switched by the MCU: PC8 PC7 PC6 PB10 PF5 PF4,
//     active high.
//   - GCLK on PA8 = TMR1 CH1, 2 MHz, 128 clocks per scan line, then one extra
//     clock by hand while the lines are switched.
//   - PB2 = LED power rail (high = on).
//
// Stock chains TMR1 -> TMR2 (counts 128 GCLKs) -> DMA (stops TMR1) -> TMR2 IRQ.
// ChibiOS uses TMR2 as its system tick here, so this driver gets the same 128
// GCLKs from TMR1 alone: one-pulse mode with repetition counter 127 stops the
// timer after exactly 128 periods and raises the overflow interrupt.
#include <string.h>
#include "quantum.h"
#include "rgb_matrix.h"
#include "zoom75_rgb.h"
#include "wireless/wireless.h"

#define SCAN_LINES 6
#define LINE_WORDS 48
#define LED_TOTAL 83

#ifndef ZOOM75_RGB_IRQ_PRIORITY
#    define ZOOM75_RGB_IRQ_PRIORITY 4
#endif
// On battery the stock firmware divides every colour by 3.
#ifndef ZOOM75_RGB_BATTERY_DIV
#    define ZOOM75_RGB_BATTERY_DIV 3
#endif
// Order of the three words per LED as stock writes them (FUN_0800caf8 /
// FUN_08012f5c(index, r, g, b)): slot 0, 1, 2 = first, second, third argument.
#ifndef ZOOM75_RGB_SLOT_R
#    define ZOOM75_RGB_SLOT_R 0
#    define ZOOM75_RGB_SLOT_G 1
#    define ZOOM75_RGB_SLOT_B 2
#endif

// White balance: per-colour scale, 255 = full. These LEDs look purple at equal
// R/G/B (green is the weakest), so red and blue are scaled down. Stock does no
// correction. Tunable live with diag 0x10 (tools/diag/rgbwb.py).
#ifndef ZOOM75_RGB_WB_R
#    define ZOOM75_RGB_WB_R 255
#    define ZOOM75_RGB_WB_G 255
#    define ZOOM75_RGB_WB_B 255
#endif
static uint8_t wb[3] = {ZOOM75_RGB_WB_R, ZOOM75_RGB_WB_G, ZOOM75_RGB_WB_B};

// Test overrides (diag 0x12): fixed colours for chosen LEDs, the rest dark,
// to find which key each LED really is. Cleared by index 0xFF.
static uint8_t test_on[83];
static uint8_t test_rgb[83][3];
static bool    test_mode;

_Static_assert(RGB_MATRIX_LED_COUNT == LED_TOTAL, "keyboard.json rgb_matrix layout must have 83 LEDs (stock order)");

static const pin_t line_pins[SCAN_LINES] = {C8, C7, C6, B10, F5, F4};

/* LED index (stock order = keyboard.json rgb_matrix order) ->
 * (scan line << 4) | driver channel. Stock table at 0x080196E2. */
static const uint8_t led_pos[LED_TOTAL] = {
    0x00, 0x10, 0x20, 0x30, 0x40, 0x50, 0x01, 0x11, 0x21, 0x31, 0x41, 0x51, 0x0a, 0x02, 0x12, 0x22, 0x32,
    0x42, 0x52, 0x03, 0x13, 0x23, 0x33, 0x43, 0x53, 0x1a, 0x2a, 0x3a, 0x4a, 0x04, 0x14, 0x24, 0x34, 0x44,
    0x54, 0x05, 0x15, 0x25, 0x35, 0x45, 0x55, 0x0b, 0x1b, 0x2b, 0x06, 0x16, 0x26, 0x36, 0x46, 0x56, 0x07,
    0x17, 0x27, 0x37, 0x47, 0x57, 0x0c, 0x1c, 0x08, 0x18, 0x28, 0x38, 0x48, 0x58, 0x09, 0x19, 0x29, 0x39,
    0x49, 0x59, 0x2c, 0x3c, 0x0d, 0x1d, 0x2d, 0x3d, 0x4d, 0x5d, 0x0e, 0x1e, 0x2e, 0x3e, 0x4e,
};

static uint8_t  colors[LED_TOTAL][3]; // r, g, b as set by rgb_matrix
static uint16_t frame[SCAN_LINES][LINE_WORDS];

/* Scan state shared with the ISR (stock keeps it at 0x20000044). */
#define ST_STARTED 0x01 // first frame written, timer running
#define ST_RUNNING 0x08 // a frame has been latched: drive the lines
#define ST_PENDING 0x80 // a new frame is in the chips: VSYNC at the next line change
static volatile uint8_t scan_state;
static volatile uint8_t scan_line;
static volatile uint32_t isr_count; // line interrupts (diagnostics)

static bool     hw_on;      // LED rail powered and driver set up
static bool     frame_dirty;
static uint32_t frames_written;

/* ----------------------------------------------------------------- pins */
/* Direct register access: some of this runs in the line interrupt. */

#define PA4_HIGH() (GPIOA->SCR = 1U << 4)
#define PA4_LOW() (GPIOA->CLR = 1U << 4)
#define PA5_HIGH() (GPIOA->SCR = 1U << 5)
#define PA5_LOW() (GPIOA->CLR = 1U << 5)
#define PA8_HIGH() (GPIOA->SCR = 1U << 8)
#define PA8_LOW() (GPIOA->CLR = 1U << 8)

// CFG nibbles (AT32F415 = STM32F1-style): 0x3 = GPIO push-pull 50 MHz, 0xB = AF push-pull 50 MHz.
static inline void pa5_mode(uint32_t m) {
    GPIOA->CFGLR = (GPIOA->CFGLR & ~(0xFU << 20)) | (m << 20);
}
static inline void pa8_mode(uint32_t m) {
    GPIOA->CFGHR = (GPIOA->CFGHR & ~0xFU) | m;
}

static inline void lines_off(void) {
    GPIOC->CLR  = (1U << 8) | (1U << 7) | (1U << 6);
    GPIOB->CLR  = 1U << 10;
    GPIOF->CLR  = (1U << 5) | (1U << 4);
}

static inline void line_on(uint8_t l) {
    switch (l) {
        case 0: GPIOC->SCR = 1U << 8; break;
        case 1: GPIOC->SCR = 1U << 7; break;
        case 2: GPIOC->SCR = 1U << 6; break;
        case 3: GPIOB->SCR = 1U << 10; break;
        case 4: GPIOF->SCR = 1U << 5; break;
        default: GPIOF->SCR = 1U << 4; break;
    }
}

static inline void wait_cycles(uint32_t n) {
    uint32_t start = DWT->CYCCNT;
    while (DWT->CYCCNT - start < n) {
    }
}

// Blanking between scan lines: stock waits FUN_08009120(1) = SysTick period
// (0.5 ms) / 500 = 1 us.
static inline void short_delay(void) {
    wait_cycles(144);
}

// Hand-made clock pulses (the extra GCLK per line, the VSYNC clocks): each
// level is held ~100 ns. Back-to-back register writes toggle in a few ns; the
// drivers then miss some edges and their line counter ends up one line off
// (colours land on the key one scan line away). Stock toggles through
// bit-band, which is slower.
#define PULSE_CYCLES 15
static inline void hold(void) {
    wait_cycles(PULSE_CYCLES);
}

/* VSYNC: latch the new frame (stock FUN_0800d3dc): latch high, five SCK
 * pulses by hand, latch low. */
static void vsync(void) {
    PA4_HIGH();
    pa5_mode(0x3);
    PA5_LOW();
    hold();
    for (uint8_t i = 0; i < 5; i++) {
        PA5_HIGH();
        hold();
        PA5_LOW();
        hold();
    }
    pa5_mode(0xB);
    PA4_LOW();
}

/* ------------------------------------------------------------ line ISR */

OSAL_IRQ_HANDLER(AT32_TMR1_OVF_TMR10_HANDLER) {
    OSAL_IRQ_PROLOGUE();
    TMR1->ISTS = 0; // clear the overflow flag
    isr_count++;

    uint8_t st = scan_state;
    if (st & ST_RUNNING) {
        // Line change: all lines off, one extra GCLK by hand.
        lines_off();
        pa8_mode(0x3);
        PA8_LOW();
        hold();
        PA8_HIGH();
        hold();
        PA8_LOW();
        short_delay();
    }
    uint8_t l = scan_line + 1;
    if (l >= SCAN_LINES) l = 0;
    if (st & ST_PENDING) {
        st = (st & 0x0F) | ST_RUNNING;
        scan_state = st;
        vsync();
        l = 0;
    }
    scan_line = l;
    if (st & ST_RUNNING) {
        line_on(l);
        pa8_mode(0xB);
    }
    TMR1->CTRL1 |= 1U; // next 128 GCLKs (one-pulse mode stops it again)

    OSAL_IRQ_EPILOGUE();
}

/* ----------------------------------------------------------------- SPI */

static void spi_word(uint16_t w) {
    uint32_t guard = 2000;
    while (!(SPI1->STS & 0x02) && --guard) { // TDBE
    }
    SPI1->DT = w;
    guard = 2000;
    while (!(SPI1->STS & 0x01) && --guard) { // RDBF: the word is out
    }
    (void)SPI1->DT;
}

/* Same sequence as stock FUN_0800c218. */
static void frame_write(void) {
    // Wait (at most a few line times) until the ISR has taken the last frame.
    for (uint16_t t = 0; (scan_state & ST_PENDING) && t < 500; t++) wait_us(1);

    if (!(scan_state & ST_STARTED)) {
        PA4_HIGH();
        short_delay();
        vsync();
    }

    // Configuration register of each chip (value from stock).
    PA4_LOW();
    for (uint8_t i = 0; i < 3; i++) {
        spi_word(0x003A);
        spi_word(0x963F);
    }
    PA4_HIGH();

    // One latch per scan line; the last chip's words go first.
    for (uint8_t l = 0; l < SCAN_LINES; l++) {
        PA4_LOW();
        for (int8_t w = LINE_WORDS - 1; w >= 0; w--) spi_word(frame[l][w]);
        PA4_HIGH();
    }
    PA4_LOW();

    if (!(scan_state & ST_STARTED)) {
        scan_state |= ST_STARTED;
        TMR1->CTRL1 |= 1U;
    }
    chSysLock();
    scan_state |= ST_PENDING;
    chSysUnlock();
    frames_written++;
}

/* ------------------------------------------------------- power up/down */

static void hw_power_up(void) {
    // Cycle counter for the pulse and blanking delays.
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;

    // Rail on (stock: PB2 high, then 1 ms).
    gpio_set_pin_output(B2);
    gpio_write_pin_high(B2);
    wait_ms(1);

    for (uint8_t l = 0; l < SCAN_LINES; l++) {
        gpio_set_pin_output(line_pins[l]);
        gpio_write_pin_low(line_pins[l]);
    }

    // SPI1: master, 16-bit, mode 0, MSB first, software CS, APB2 / 4 (18 MHz).
    CRM->APB2EN |= (1U << 12) | (1U << 11); // SPI1, TMR1
    (void)CRM->APB2EN;
    gpio_set_pin_output(A4);
    PA4_LOW();
    palSetLineMode(A5, PAL_MODE_ALTERNATE_PUSHPULL);
    palSetLineMode(A7, PAL_MODE_ALTERNATE_PUSHPULL);
    SPI1->CTRL1 = 0;
    SPI1->CTRL2 = 0;
    SPI1->CTRL1 = (1U << 11) | (1U << 9) | (1U << 8) | (1U << 3) | (1U << 2);
    SPI1->CTRL1 |= 1U << 6;

    // TMR1: 144 MHz / 72 = 2 MHz on CH1 (PA8), PWM A, active low, 50 %.
    // One-pulse mode + repetition 127: stops after 128 periods, overflow IRQ.
    TMR1->CTRL1 = 0;
    TMR1->IDEN  = 0;
    TMR1->DIV   = 0;
    TMR1->PR    = 71;
    TMR1->RPR   = 127;
    TMR1->C1DT  = 36;
    TMR1->CM1   = (6U << 4) | (1U << 3); // C1OCTRL = PWM A, C1OBEN (preload)
    TMR1->CCTRL = (1U << 0) | (1U << 1); // C1EN, C1P (active low), as stock
    TMR1->BRK   = 1U << 15;              // OEN
    TMR1->CTRL1 = (1U << 7) | (1U << 3); // PRBEN, OCMEN (one pulse)
    TMR1->SWEVT = 1U;                    // load DIV / RPR now
    TMR1->ISTS  = 0;
    PA8_LOW();
    pa8_mode(0xB);

    scan_state = 0;
    scan_line  = 0;
    TMR1->IDEN = 1U; // OVFIEN
    nvicEnableVector(AT32_TMR1_OVF_TMR10_NUMBER, ZOOM75_RGB_IRQ_PRIORITY);
    hw_on = true;
}

static void hw_power_down(void) {
    if (!hw_on) return;
    TMR1->IDEN = 0;
    TMR1->CTRL1 &= ~1U;
    nvicDisableVector(AT32_TMR1_OVF_TMR10_NUMBER);
    TMR1->ISTS = 0;
    scan_state = 0;
    lines_off();
    SPI1->CTRL1 &= ~(1U << 6);
    // Don't feed the unpowered chips through their inputs.
    gpio_set_pin_output(A4);
    gpio_set_pin_output(A5);
    gpio_set_pin_output(A7);
    gpio_set_pin_output(A8);
    PA4_LOW();
    PA5_LOW();
    GPIOA->CLR = (1U << 7) | (1U << 8);
    gpio_write_pin_low(B2);
    hw_on = false;
}

/* ------------------------------------------------------- driver API */

static void build_frame(bool *any) {
    uint8_t div = wl_usb_present() ? 1 : ZOOM75_RGB_BATTERY_DIV;
    memset(frame, 0, sizeof(frame));
    *any = false;
    for (uint8_t i = 0; i < LED_TOTAL; i++) {
        uint8_t line = led_pos[i] >> 4, ch = led_pos[i] & 0xF;
        const uint8_t *c = colors[i];
        static const uint8_t dark[3] = {0, 0, 0};
        if (test_mode) c = test_on[i] ? test_rgb[i] : dark;
        if (c[0] | c[1] | c[2]) *any = true;
        uint16_t v[3];
        // 8-bit colour x white balance -> 16-bit grey level (255, 255 -> 0xFFFF).
        v[ZOOM75_RGB_SLOT_R] = (uint16_t)(((uint32_t)c[0] * wb[0] * 257 / 255) / div);
        v[ZOOM75_RGB_SLOT_G] = (uint16_t)(((uint32_t)c[1] * wb[1] * 257 / 255) / div);
        v[ZOOM75_RGB_SLOT_B] = (uint16_t)(((uint32_t)c[2] * wb[2] * 257 / 255) / div);
        for (uint8_t s = 0; s < 3; s++) {
            // Stock word layout (FUN_0800caf8): channels 0-4 at 3c, 5-9 at 3c+1,
            // 10-14 at 3c+2; channel 15 is split over the three chips.
            uint8_t w = ch == 15 ? 15 + 16 * s : 3 * ch + ch / 5 + s;
            frame[line][w] = v[s];
        }
    }
}

static void z75_init(void) {
    memset(colors, 0, sizeof(colors));
    frame_dirty = true;
    // The rail stays off until something is lit.
    gpio_set_pin_output(B2);
    gpio_write_pin_low(B2);
}

static void z75_set_color(int index, uint8_t r, uint8_t g, uint8_t b) {
    if (index < 0 || index >= LED_TOTAL) return;
    if (colors[index][0] == r && colors[index][1] == g && colors[index][2] == b) return;
    colors[index][0] = r;
    colors[index][1] = g;
    colors[index][2] = b;
    frame_dirty      = true;
}

static void z75_set_color_all(uint8_t r, uint8_t g, uint8_t b) {
    for (uint8_t i = 0; i < LED_TOTAL; i++) z75_set_color(i, r, g, b);
}

static bool last_usb;

static void z75_flush(void) {
    bool usb = wl_usb_present();
    if (usb != last_usb) {
        last_usb    = usb;
        frame_dirty = true; // battery dimming changed
    }
    // Rewrite the frame on every flush (~16 ms), changed or not: stock does the
    // same (FUN_0800bfc4 calls FUN_0800c218 every 4th tick with no dirty
    // check). The VSYNC that comes with each frame keeps the chips' internal
    // line counter in step with the scan lines. Written only on change, the
    // chips drift and channels with empty positions (right side) flicker or
    // show another line's colour.
    if (frame_dirty || !hw_on) {
        frame_dirty = false;
        bool any;
        build_frame(&any);
        if (!any) {
            hw_power_down(); // all dark: rail off, no scanning
            return;
        }
    }
    if (!hw_on) hw_power_up();
    frame_write();
}

const rgb_matrix_driver_t rgb_matrix_driver = {
    .init          = z75_init,
    .flush         = z75_flush,
    .set_color     = z75_set_color,
    .set_color_all = z75_set_color_all,
};

/* ----------------------------------------------------------- hooks */

void zoom75_rgb_sleep(void) {
    hw_power_down();
    frame_dirty = true; // rebuild and power up on the next flush after wake
}

bool zoom75_rgb_powered(void) {
    return hw_on;
}

uint32_t zoom75_rgb_frames(void) {
    return frames_written;
}

void zoom75_rgb_get_wb(uint8_t out[3]) {
    memcpy(out, wb, 3);
}

void zoom75_rgb_set_wb(const uint8_t in[3]) {
    memcpy(wb, in, 3);
    frame_dirty = true;
}

bool zoom75_rgb_test(uint8_t index, const uint8_t rgb[3]) {
    if (index == 0xFF) {
        test_mode = false;
        memset(test_on, 0, sizeof(test_on));
    } else if (index < LED_TOTAL) {
        test_mode       = true;
        test_on[index]  = 1;
        memcpy(test_rgb[index], rgb, 3);
    } else {
        return false;
    }
    frame_dirty = true;
    return true;
}

uint32_t zoom75_rgb_lines(void) {
    return isr_count;
}
