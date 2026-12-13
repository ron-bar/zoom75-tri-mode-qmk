# Zoom75 tri-mode QMK

QMK firmware for the Meletrix Zoom75 with the tri-mode (wireless) PCB. Wired, Bluetooth and the 2.4G dongle all work,
along with battery reporting, sleep and per-key RGB, so you don't give anything up compared to stock. You get QMK and VIA on top.

Unofficial and not affiliated with Meletrix or Wuque Studio. You can flash stock back at any time.

## What works

- USB, Bluetooth (3 devices) and the 2.4G dongle, with the same Fn keys and pairing as stock
- Battery: Fn shows the level on the F-row, Fn+B types it out, Bluetooth hosts show it natively
- Sleep on battery: the MCU sleeps after 10 s idle and the wireless link drops after 60 s, same as stock. Any key wakes it.
- Per-key RGB with all QMK RGB Matrix effects. Dimmed to a third on battery, like stock.
- VIA over USB and over the 2.4G dongle (keymap, layout options, macros, lighting)
- Knob, Win/Mac mode, Win key lock, factory reset
- Radio firmware update mode (Fn+Right Shift+U), so you can update the radio without going back to stock

Not done yet: the screen module (Fn+Del, Fn+PgUp/PgDn) and the LED test (Fn+/).

## Requirements

- Zoom75 tri-mode PCB (`WQ206A1UBTG2`, AT32F415). For the wired-only Zoom75, use upstream QMK's `meletrix/zoom75`.
- Radio firmware V2.0.3. Older radios (V1.0.2 shipped in 2023) can't pair with the current dongle.
  Fn+B prints the version; see [Updating the radio](#updating-the-radio) if yours is older.
- Dongle firmware v2.0.2 (what I tested with).

## Installing

1. Grab `firmware/zoom75_tri_mode_qmk.bin`.
2. Put the keyboard in its bootloader. It shows up as USB device `2E3C:DF11`.
   - Coming from stock: use "switch to DFU" in Meletrix's updater, or hold the reset button on the back of the PCB while plugging in.
   - Already on this firmware: Fn+Esc, or hold Esc while plugging in.
3. Flash it to `0x08000000`. Either:
   - [QMK Toolbox](https://github.com/qmk/qmk_toolbox/releases): open the .bin and hit Flash.
   - dfu-util: `dfu-util -a 0 -s 0x08000000:leave -D zoom75_tri_mode_qmk.bin`.
     On Windows, install the WinUSB driver for `2E3C:DF11` with [Zadig](https://zadig.akeo.ie/) first.
     A `get_status` / `LIBUSB_ERROR_PIPE` error at the very end is harmless: the board has already rebooted.
4. If your devices don't reconnect, pair them again (hold Fn+Z/X/C/V for 3 s).

### VIA

VIA doesn't have this board built in, so load the definition once:
Settings → Show Design tab, then Design → Load draft definition → [`firmware/zoom75_tri_mode_via.json`](firmware/zoom75_tri_mode_via.json).
The ISO, split backspace/shift and spacebar options are under Layouts, and the wireless keys are under Custom.

## Keys

The default layout is the stock one. Fn combos (\* = not on stock):

| Keys | Does |
|---|---|
| Fn+Z / X / C | Bluetooth 1 / 2 / 3. Tap to switch, hold 3 s to pair. |
| Fn+V | 2.4G dongle. Tap to switch, hold 3 s to pair. |
| Fn+Space | USB |
| Fn+Caps Lock | radio off and sleep; any key wakes it |
| Fn+\ | RGB on/off |
| Fn+] | next effect |
| Fn+P / ; | hue up / down |
| Fn+[ / ' | saturation up / down |
| Fn+Up / Down, Fn+knob\* | brightness up / down |
| Fn+Right / Left | effect speed up / down |
| Fn+Q / W | Windows / Mac mode (Mac swaps Alt and Cmd) |
| Fn+Left Win | lock the Windows key |
| Fn+F1 / F2 | monitor brightness down / up |
| Fn+F7 to F12 | previous, play/pause, next, mute, volume down, volume up |
| Fn+Right Shift+R | factory reset (also resets the VIA keymap) |
| Fn+Right Shift+U | radio update mode; press again to leave |
| Fn+Esc\* | bootloader |
| Fn+B\* | types something like `2.4G 87% 3.98V radio V2.0.3` |

What the LEDs show while RGB is on:
- Holding Fn: battery on F1-F10, 10 % per key. Green above 50 %, yellow below 50 %, red below 20 %. It pulses while charging.
  The key for the current mode lights up too (Z/X/C/V, or the spacebar for USB).
- Pairing: the mode key blinks fast (BT1 green, BT2 blue, BT3 yellow, 2.4G white). Reconnecting: it blinks slowly.
- Caps Lock: the Caps Lock key turns white.
- Battery below 15 %: Esc blinks red.

The keyboard remembers the last mode. With the cable in it uses USB once you've pressed Fn+Space. Unplug it and it goes back to the last wireless mode.

## Updating the radio

The radio has its own firmware, which you update from your phone with Meletrix's app (`BLEOTA` on Android, `WQBLEOTA` on iOS)
and `Three-mode_kbd_module_v2.0.3_20250302.hex` from Meletrix's wireless firmware download. This works the same from stock or from this firmware.

1. Switch to Bluetooth or 2.4G (Fn+Z or Fn+V) and press Fn+Right Shift+U.
2. In the app, pick `KEY_BOARD_MODULE_OTA`, choose the .hex and start. The radio restarts when it's done.
   To back out without updating, press Fn+Right Shift+U again or switch modes. After 10 minutes it gives up on its own.
3. Fn+B should now say `radio V2.0.3`. Pair the dongle again: hold Fn+V for 3 s, then unplug and replug the dongle.

## Going back to stock

Enter the bootloader and flash Meletrix's stock firmware for the tri-mode PCB (`stock_kb_WQ206A1UBTG2_...`) the same way, or use their updater.

## Building

This repo contains only the keyboard folder; QMK itself needs no changes. Built against QMK master `261e936c14`.

```sh
cp -r keyboards/meletrix/zoom75_tri_mode <qmk_firmware>/keyboards/meletrix/
qmk compile -kb meletrix/zoom75_tri_mode -km default
```

The radio and sleep code is documented in [wireless/README.md](keyboards/meletrix/zoom75_tri_mode/wireless/README.md),
and the LED driver in [rgb/README.md](keyboards/meletrix/zoom75_tri_mode/rgb/README.md).

`tools/zoom75.py` prints the battery, connection and radio version, or dumps the keyboard's debug log (`python zoom75.py log`).
Please attach the log if you open an issue. It needs `pip install hid`.
`tools/zoom75-battery.html` shows the battery level in Chrome or Edge, over USB or the dongle.

## Known issues

- Plugging in the cable resets the keyboard (about 1.5 s).
- Bluetooth has had less testing than USB and 2.4G.

## Credits

Built on the Zoom75 tri-mode QMK port by Mark Hooijberg, with help from alaudbrother, B4zookaw, Drashna, Horrortroll,
matthijsboog, Ozwaldorf and SigProf. The wireless, sleep and RGB drivers were written by working out how the stock firmware drives the hardware.

## License

GPL-2.0-or-later, same as QMK.
