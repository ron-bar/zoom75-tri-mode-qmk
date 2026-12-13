// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// USART2 <-> wireless module
#define HAL_USE_SERIAL TRUE
// Queues must hold a whole +DATA frame (32 B raw HID) plus several key frames.
#define SERIAL_BUFFERS_SIZE 256

#include_next <halconf.h>
