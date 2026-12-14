# Zoom75 tri-mode per-key RGB

`zoom75_rgb.c` is a QMK `rgb_matrix` driver (`"driver": "custom"` in keyboard.json) for the LED hardware on the tri-mode PCB.
It drives the hardware the same way the stock firmware does (timing, frame format, battery dimming).

## Hardware
| What | Where |
|---|---|
| LED rail enable | PB2, high = on |
| LED driver chips | 3 x 16-channel S-PWM, daisy-chained, on SPI1: PA5 SCK, PA7 MOSI, PA4 latch (GPIO) |
| SPI | master, 16-bit, mode 0, MSB first, 18 MHz |
| Scan lines | 6, active high: PC8, PC7, PC6, PB10, PF5, PF4 |
| GCLK | PA8 = TMR1 CH1, 2 MHz PWM, 50 %, active low |
| Line timing | 128 GCLKs per line, lines off, one extra GCLK by hand, 1 us blanking, next line on |

ChibiOS uses TMR2 as its system tick, so the driver counts the 128 GCLKs with TMR1 alone: one-pulse mode plus a repetition counter of 127
stops it after exactly 128 periods and raises the TMR1 overflow interrupt, which switches the scan line (~15k interrupts/s while lit).

### Frame
1. Latch low, 3 x (`0x003A`, `0x963F`) (one config word pair per chip), latch high.
2. For each of the 6 lines: latch low, 48 words (last chip first), latch high.
3. At the next line change the interrupt sends **VSYNC** (latch high, 5 SCK pulses by hand, latch low) and restarts at line 0.

Grey levels are 16-bit: `colour << 8`. Channel c (0-15) of a line uses three words: c 0-4 at `3c`, c 5-9 at `3c+1`, c 10-14 at `3c+2`;
channel 15 = words 15, 31, 47. The three words are red, green, blue.

Two details matter:
- **The frame is rewritten on every flush (~60/s), changed or not.** The VSYNC that comes with it keeps the chips' line counter in step with the scan lines.
- **Hand-made pulses (extra GCLK, VSYNC clocks) are ~100 ns per level.** Faster toggling makes the chips miss edges; their line counter then runs one
  line off and each colour shows on the key one scan line away.

### LED order
83 LEDs. keyboard.json `rgb_matrix.layout` lists them in the chips' order (`led_pos[]` in the driver maps each to scan line and channel).
F13 / Print Screen (on the knob module) and the knob have no LED.

## Options (config.h)
| Define | Default | |
|---|---|---|
| `ZOOM75_RGB_BATTERY_DIV` | 3 | divide all colours by this on battery (as stock) |
| `ZOOM75_RGB_WB_R` / `_G` / `_B` | 255 | per-colour scale (white balance), for when switch housings or keycaps tint the light. E.g. 180 / 255 / 190 gives a neutral white under light-purple housings |

## Power
- The rail is on only while something is lit. An all-black frame (RGB off, host asleep, `RGB_MATRIX_SLEEP`) stops the timer,
  drives the LED pins low (so the unpowered chips aren't fed through their inputs) and switches the rail off.
- Before MCU deep sleep the rail is switched off the same way; the first flush after waking switches it back on.

## Indicators
Drawn on top of the effect while RGB is on (`zoom75_tri_mode.c`):
- Caps Lock on: Caps Lock key white.
- Pairing: the mode key (Z/X/C = BT1-3 green/blue/yellow, V = 2.4G white) blinks fast; reconnecting: slowly.
- Holding Fn, or 3 s after Fn+Enter (also with RGB off): battery on F1-F12 (~8 % per key; green, yellow below 50 %, red below 20 %; pulses while charging) and the active mode key.
- On battery below 15 %: Esc blinks red, also while RGB is off.
