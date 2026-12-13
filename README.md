<div align="center">

# Zoom75 Tri-Mode QMK

QMK + VIA for the Meletrix Zoom75 wireless PCB, with no loss of stock features.

[![Build](https://github.com/ron-bar/zoom75-tri-mode-qmk/actions/workflows/build.yml/badge.svg)](https://github.com/ron-bar/zoom75-tri-mode-qmk/actions/workflows/build.yml)
[![Release](https://img.shields.io/github/v/release/ron-bar/zoom75-tri-mode-qmk)](https://github.com/ron-bar/zoom75-tri-mode-qmk/releases/latest)
[![License](https://img.shields.io/badge/license-GPL--2.0-blue)](LICENSE)

**[Download](https://github.com/ron-bar/zoom75-tri-mode-qmk/releases/latest)** · [Install](#install) · [Keys](#keys) · [Radio update](#radio-update)

</div>

## Highlights

- **Full wireless in QMK:** Bluetooth ×3 and the 2.4G dongle, running on a driver written from scratch for the Zoom75's radio module
- **Stock power saving:** real MCU deep sleep and the stock 60 s link timeout, with instant wake on any key
- **Battery:** level on the F-row while holding Fn, Fn+B types it, and Bluetooth hosts show it natively
- **VIA over 2.4G:** remap, macros and lighting without plugging in
- **Per-key RGB:** new driver for the stock LED chips, flicker-free, all QMK effects
- **Nothing lost:** stock layout, Fn combos, Win/Mac mode, pairing colours and radio updates all work

Not supported yet: the screen module and the LED test (Fn+/).

## Requirements

- Zoom75 **tri-mode** PCB (`WQ206A1UBTG2`). Wired-only boards use upstream QMK's `meletrix/zoom75`.
- Radio firmware **V2.0.3**. Fn+B shows yours; older ones can't pair with the dongle ([update it](#radio-update)).
- Dongle firmware v2.0.2.

## Install

1. Download the `.bin` from [Releases](https://github.com/ron-bar/zoom75-tri-mode-qmk/releases/latest).
2. Enter the bootloader: **Fn+Esc**, or hold **Esc** while plugging in.
   From stock, use "switch to DFU" in Meletrix's updater, or hold the reset button on the back.
3. Flash with [QMK Toolbox](https://github.com/qmk/qmk_toolbox/releases) or dfu-util.
4. Re-pair if needed (hold Fn+Z / X / C / V for 3 s).

<details>
<summary>dfu-util</summary>

```sh
dfu-util -a 0 -s 0x08000000:leave -D zoom75_tri_mode_qmk.bin
```
On Windows, first install the WinUSB driver for `2E3C:DF11` with [Zadig](https://zadig.akeo.ie/).
A `get_status` error at the very end is harmless.
</details>

<details>
<summary>VIA setup</summary>

VIA doesn't have this board built in, so load `zoom75_tri_mode_via.json` (from the release) once:
Settings → Show Design tab, then Design → Load draft definition.
The wireless keys show up under Custom.
</details>

<details>
<summary>Back to stock</summary>

Enter the bootloader and flash Meletrix's stock firmware (`stock_kb_WQ206A1UBTG2_…`) the same way.
</details>

## Keys

Stock layout and Fn combos. \* = not on stock.

| Fn + | | Fn + | |
|---|---|---|---|
| Z / X / C | Bluetooth 1-3 (hold: pair) | \\ | RGB on/off |
| V | 2.4G (hold: pair) | ] | next effect |
| Space | USB | P / ; | hue ± |
| Caps Lock | off / sleep | [ / ' | saturation ± |
| Q / W | Win / Mac | ↑ / ↓, knob\* | brightness ± |
| Left Win | Win lock | → / ← | speed ± |
| F1 / F2 | monitor brightness | F7–F12 | media, volume |
| Esc\* | bootloader | B\* | type battery + radio version |
| R Shift+R | factory reset | R Shift+U | radio update mode |

<details>
<summary>What the LEDs mean</summary>

- **Hold Fn:** battery on F1–F10 (10 % per key: green, yellow < 50 %, red < 20 %, pulsing while charging) and the current mode key.
- **Pairing:** mode key blinks fast (BT1 green, BT2 blue, BT3 yellow, 2.4G white). Slow blink = reconnecting.
- **Caps Lock** key white while on. **Esc** blinks red below 15 % battery.
</details>

## Radio update

The radio has its own firmware. You update it from your phone with Meletrix's app (`BLEOTA` / iOS `WQBLEOTA`) using `Three-mode_kbd_module_v2.0.3_20250302.hex`:

1. Switch to Bluetooth or 2.4G, press **Fn+Right Shift+U**.
2. In the app, pick `KEY_BOARD_MODULE_OTA`, choose the .hex, start. Press the keys again to back out.
3. Fn+B should say `radio V2.0.3`. Re-pair the dongle: hold Fn+V, then replug it.

## Building

QMK itself needs no changes. CI builds against QMK `261e936c14` (and checks the latest QMK weekly).

```sh
cp -r keyboards/meletrix/zoom75_tri_mode <qmk_firmware>/keyboards/meletrix/
qmk compile -kb meletrix/zoom75_tri_mode -km default
```

Driver notes: [wireless](keyboards/meletrix/zoom75_tri_mode/wireless/README.md) · [RGB](keyboards/meletrix/zoom75_tri_mode/rgb/README.md).
For bug reports, attach the output of `python tools/zoom75.py log` (needs `pip install hid`).

## Known issues

- Plugging in the cable resets the keyboard (~1.5 s).
- Bluetooth has had less testing than USB and 2.4G.

## Credits

Based on [Mark Hooijberg's Zoom75 tri-mode port](https://github.com/MHooijberg/Zoom75-Wireless-Firmware), with help from
alaudbrother, B4zookaw, Drashna, Horrortroll, matthijsboog, Ozwaldorf and SigProf. Licensed GPL-2.0-or-later, like QMK.
