// Copyright 2026
// SPDX-License-Identifier: GPL-2.0-or-later
#include <string.h>
#include <stdlib.h>
#include <hal.h>
#include "quantum.h"
#include "module.h"

static SerialConfig md_cfg = {
    .speed = MD_BAUD_DEFAULT,
    .ctrl1 = 0,
    .ctrl2 = 0,
    .ctrl3 = 0,
};
static bool md_running = false;

void md_init_pins(void) {
    // Hold the module out of reset.
    gpio_set_pin_output(WIRELESS_RESET_PIN);
    gpio_write_pin_high(WIRELESS_RESET_PIN);
    // Idle-high TX before the UART takes the pin, so the module never sees a break.
    palSetLine(WIRELESS_TX_PIN);
    palSetLineMode(WIRELESS_TX_PIN, PAL_MODE_OUTPUT_PUSHPULL);
    palSetLineMode(WIRELESS_RX_PIN, PAL_MODE_INPUT_PULLUP);
}

void md_uart_start(uint32_t baud) {
    if (md_running) {
        sdStop(&WIRELESS_SD);
    }
    md_cfg.speed = baud;
    palSetLineMode(WIRELESS_TX_PIN, PAL_MODE_ALTERNATE_PUSHPULL);
    palSetLineMode(WIRELESS_RX_PIN, PAL_MODE_INPUT_PULLUP);
    sdStart(&WIRELESS_SD, &md_cfg);
    md_running = true;
    md_rx_reset();
}

void md_uart_stop(void) {
    if (!md_running) return;
    // Let queued bytes leave before the clock goes away (256 B ~ 11 ms at 230400).
    for (uint8_t i = 0; i < 20 && !oqIsEmptyI(&WIRELESS_SD.oqueue); i++) {
        wait_ms(1);
    }
    wait_ms(1);
    sdStop(&WIRELESS_SD);
    md_running = false;
    // Park TX high as GPIO: an undriven line would look like a start bit.
    palSetLine(WIRELESS_TX_PIN);
    palSetLineMode(WIRELESS_TX_PIN, PAL_MODE_OUTPUT_PUSHPULL);
}

bool md_uart_running(void) {
    return md_running;
}

void md_hw_reset(void) {
    gpio_set_pin_output(WIRELESS_RESET_PIN);
    gpio_write_pin_low(WIRELESS_RESET_PIN);
    wait_ms(10);
    gpio_write_pin_high(WIRELESS_RESET_PIN);
    md_rx_reset();
}

void md_wake(void) {
    // Same waveform as stock (0x08014ACC): low 2 ms, high 1 ms, low 1 ms, idle high.
    palSetLineMode(WIRELESS_TX_PIN, PAL_MODE_OUTPUT_PUSHPULL);
    palClearLine(WIRELESS_TX_PIN);
    wait_ms(2);
    palSetLine(WIRELESS_TX_PIN);
    wait_ms(1);
    palClearLine(WIRELESS_TX_PIN);
    wait_ms(1);
    palSetLine(WIRELESS_TX_PIN);
    if (md_running) {
        palSetLineMode(WIRELESS_TX_PIN, PAL_MODE_ALTERNATE_PUSHPULL);
    }
    wait_ms(2);
    md_rx_reset();
    if (md_running) {
        md_write_str("\r\n");
    }
}

void md_write(const void *data, uint16_t len) {
    if (!md_running || len == 0) return;
    // 256-byte queue at 230400 baud drains in ~11 ms; never stall the scan for long.
    chnWriteTimeout(&WIRELESS_SD, (const uint8_t *)data, len, TIME_MS2I(15));
}

void md_write_str(const char *s) {
    md_write(s, strlen(s));
}

/* ---------------------------------------------------------------- receive */

#define RX_LINE_MAX 96
#define RX_DATA_MAX 64

static char    rx_line[RX_LINE_MAX];
static uint8_t rx_len;
static bool    rx_overflow;
static uint8_t rx_data[RX_DATA_MAX];
static uint8_t rx_data_len;
static uint8_t rx_data_want; // >0 while reading the binary part of a +DATA frame

void md_rx_reset(void) {
    rx_len       = 0;
    rx_overflow  = false;
    rx_data_want = 0;
    rx_data_len  = 0;
}

static void rx_byte(uint8_t c) {
    if (rx_data_want) {
        rx_data[rx_data_len++] = c;
        if (rx_data_len >= rx_data_want) {
            uint8_t n    = rx_data_want;
            rx_data_want = 0;
            rx_data_len  = 0;
            wl_on_data(rx_data, n);
        }
        return;
    }

    if (c == '\n') {
        // Strip trailing CRs.
        while (rx_len && rx_line[rx_len - 1] == '\r') rx_len--;
        rx_line[rx_len] = 0;
        if (!rx_overflow && rx_len) {
            // "+DATA:<n>\r\n" is followed by n raw bytes (2.4G raw HID from the host).
            char *d = strstr(rx_line, "+DATA:");
            if (d) {
                int n = atoi(d + 6);
                if (n > 0 && n <= RX_DATA_MAX) {
                    rx_data_want = (uint8_t)n;
                    rx_data_len  = 0;
                }
            } else {
                wl_on_line(rx_line);
            }
        }
        rx_len      = 0;
        rx_overflow = false;
        return;
    }

    if (rx_len < RX_LINE_MAX - 1) {
        rx_line[rx_len++] = (char)c;
    } else {
        rx_overflow = true;
    }
}

void md_rx_task(void) {
    if (!md_running) return;
    for (uint16_t budget = 512; budget; budget--) {
        msg_t c = sdGetTimeout(&WIRELESS_SD, TIME_IMMEDIATE);
        if (c < 0) break;
        rx_byte((uint8_t)c);
    }
}
