// Copyright 2026
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdbool.h>
#include <stdint.h>

void     zoom75_rgb_sleep(void);                              // LED rail off now (MCU deep sleep); the next flush powers it up again
bool     zoom75_rgb_powered(void);                            // LED rail on and scanning
uint32_t zoom75_rgb_frames(void);                             // frames written to the drivers (diagnostics)
uint32_t zoom75_rgb_lines(void);                              // scan-line interrupts so far (diagnostics, ~15 kHz while lit)
void     zoom75_rgb_get_wb(uint8_t out[3]);                   // white balance r, g, b (255 = full)
void     zoom75_rgb_set_wb(const uint8_t in[3]);              // until reboot (defaults: ZOOM75_RGB_WB_R/G/B in config.h)
bool     zoom75_rgb_test(uint8_t index, const uint8_t rgb[3]); // LED test: index lit in rgb, the rest dark; 0xFF ends it
