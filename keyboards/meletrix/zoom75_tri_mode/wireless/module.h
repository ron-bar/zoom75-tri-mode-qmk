// Copyright 2026
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Byte-level link to the CH58x tri-mode radio module: USART2, reset line,
// wake pulse and the receive parser. Protocol notes: wireless/README.md.
#pragma once

#include <stdint.h>
#include <stdbool.h>

#define MD_BAUD_DEFAULT 230400

void md_init_pins(void);
void md_uart_start(uint32_t baud);
void md_uart_stop(void);
bool md_uart_running(void);

/* Pulse PC2 low to reset the module. Blocks ~10 ms. */
void md_hw_reset(void);
/* Wake a sleeping module: PA2 low/high/low pulse as GPIO, then back to UART.
 * Blocks ~5 ms. Sends a bare CRLF afterwards to flush any half-received line. */
void md_wake(void);

void md_write(const void *data, uint16_t len);
void md_write_str(const char *s);

/* Drain the receive queue and dispatch complete messages to the callbacks below. */
void md_rx_task(void);
/* Drop any partial line or binary frame in progress (after baud change, reset). */
void md_rx_reset(void);

/* Implemented by wireless.c */
void wl_on_line(char *line);                      // one text line, CR/LF stripped
void wl_on_data(uint8_t *data, uint8_t len);      // payload of a "+DATA:<n>" frame
