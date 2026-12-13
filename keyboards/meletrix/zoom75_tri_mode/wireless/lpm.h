// Copyright 2026
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Low-power mode for the AT32F415: MCU deep sleep (Cortex-M SLEEPDEEP, LDO in
// low-power mode) with wake on any matrix column or the encoder.
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Call from the main loop. Puts the MCU to sleep when the wireless driver
 * allows it and there has been no input for WIRELESS_LPM_TIMEOUT_MS. */
void lpm_task(void);

/* USB is stopped while sleeping on battery; call when VBUS comes back. */
void lpm_usb_resume(void);

/* Number of times the MCU has slept since boot (debug). */
uint32_t lpm_sleep_count(void);

/* ERTC-counted length of the last sleep in ms (0 when it had no timeout). */
uint32_t lpm_last_sleep_ms(void);

/* Diagnostics: the ERTC wakeup flag is set although it should have been cleared. */
bool lpm_ertc_flag_stuck(void);
// Why the last sleep ended (low byte) | EXINT_INTSTS bits that fired << 8.
enum { LPM_WAKE_EXINT = 1, LPM_WAKE_COLUMN = 2, LPM_WAKE_ENCODER = 3, LPM_WAKE_TIMEOUT = 4 };
uint32_t lpm_wake_why(void);
void lpm_ertc_arm(bool on); // diagnostics: arm/disarm the ERTC wakeup timer while awake
