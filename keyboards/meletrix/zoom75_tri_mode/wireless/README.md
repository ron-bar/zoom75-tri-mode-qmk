# Zoom75 tri-mode wireless driver

USB, Bluetooth 1-3 and the 2.4G dongle for the Zoom75 tri-mode PCB, with battery, charging and deep sleep.
It implements QMK's `BLUETOOTH_DRIVER = custom` API, so QMK core is untouched. To QMK, BT1-3 and 2.4G all look like
`CONNECTION_HOST_BLUETOOTH`; the radio's slot picks the host.

The radio is a CH58x module, driven over USART2 (PA2/PA3, 230400 baud) with text AT commands, the same way the stock firmware does.
It needs radio firmware **V2.0.3** to pair with the current 2.4G dongle.

## Files
| File | What |
|---|---|
| `module.c/.h` | USART2, PC2 reset, PA2 wake pulse, receive parser (text lines and `+DATA:<n>` binary) |
| `wireless.c/.h` | mode and link state machine, AT command queue, HID frame queue, battery, keycodes, QMK driver API |
| `lpm.c/.h` | AT32F415 deep sleep with key, knob and ERTC timer wake |

## Keycodes
| Keycode | Tap | Hold 3 s |
|---|---|---|
| `WL_BT1` / `WL_BT2` / `WL_BT3` | switch to that Bluetooth slot (reconnects if already there) | pair that slot |
| `WL_2G4` | switch to the 2.4G dongle | pair with the dongle |
| `WL_USB` | USB (unplugged, it keeps using the last wireless mode) | |
| `WL_BATT` | types the status, e.g. `2.4G 89% 4.01V charging radio V2.0.3` | |
| `WL_OFF` | radio off and sleep now; any key wakes and reconnects | |
| `WL_PAIR` | pair the current slot | |
| `WL_OTA` | radio firmware update mode (for Meletrix's phone app); again to leave | |
| `WL_BATL` | battery level on F1-F12 for 3 s, also with RGB off (Fn+Enter) | |

They are the keyboard's custom keycodes (`QK_KB_0` onwards), in this order, so VIA lists them under "Custom".
QMK's `QK_BLUETOOTH_PROFILE1..3`, `QK_OUTPUT_USB`, `QK_OUTPUT_2P4GHZ`, `QK_OUTPUT_BLUETOOTH` and `QK_BLUETOOTH_UNPAIR` also work.
The chosen mode is saved in EEPROM (the kb word).

## Behaviour
- **Boot:** wake the module, probe its baud rate (230400 down to 9600; if not 230400, `AT+UART=230400`), then configure it
  (`AUTOIDLE`, `BATCHARGE`, `IDLETIMES`, `VIDPID`, `EVENT`, `MODULETYPE`). If nothing answers, reset it with PC2 and try again; after 3 rounds give up.
- **Connect:** `AT+KEYBOARD=<slot>` (BT 1-3, 2.4G 5), `AT+NAME=` when the slot changes (`Zoom75 BT1`..`BT3`), then `AT+CONN=3`,
  or `AT+DISCOVER=2` to pair. Connected = `+EVENT:4`. A reconnect gets 3 tries of 8 s (3 s when the radio reports the attempt failed, `+EVENT:8`);
  pairing waits up to 65 s, and a failed pairing goes back to the old host.
- **2.4G and Bluetooth** are two separate radio firmwares. Asked for the other one, the radio answers `+OTA:02` and waits until it
  is reset; the driver resets it 2 s later (stock's sequence has an `AT+RESET` + PC2 step there), then reconnects or resumes the
  pairing. Switching between 2.4G and Bluetooth takes about 5 s; switching between BT1-3 doesn't need it.
- **Bluetooth key range:** the radio's Bluetooth keyboard descriptor ends at usage 0x65, so F13-F24 and the international and
  language keys don't reach a Bluetooth host (they work over USB and 2.4G). Stock uses the same radio firmware.
- **Pacing:** the radio doesn't acknowledge HID frames and loses them when they come too close, so frames go out at least 4 ms apart on 2.4G
  (10 ms on Bluetooth). Longer bursts wait in a 24-frame queue instead of being dropped.
- **Keys while not connected** are queued (24 frames, 5 s max age) and trigger a reconnect. If anything is dropped the current state is
  sent again afterwards, so no key stays stuck.
- **Radio restarts** (`System is up`) are detected: the driver configures it again and reconnects (or resumes a pairing).
- **USB mode:** the radio is parked (`AT+DISCONN`, `AT+DEEPSLEEP`), as stock. QMK's USB suspend/remote-wakeup handling runs only in this mode,
  because the AT32's USB doesn't see VBUS: an unplugged cable would look like a suspended bus.
- **Charging:** PA9 = VBUS, PA0 = charging (active low, debounced). Reported to the radio (`AUTOIDLE`, `BATCHARGE`) and in every HID frame's flags.

### Power
| State | MCU | Radio |
|---|---|---|
| Typing | 144 MHz | connected |
| 10 s idle on battery | deep sleep (LDO low-power, clocks off, unused pins analog) | still connected, so the first key after it is instant |
| 60 s idle on battery | deep sleep | link dropped and radio parked, as stock; the next key restarts it and reconnects (~1 s on 2.4G, ~2 s on Bluetooth) |
| USB mode or cable in | awake | parked in USB mode |

- **Wake:** any key (each column has its own EXINT line), the knob (encoder A), and the ERTC wakeup timer (LICK, a 1 s tick while the
  link is up) which counts the minute and then drops the link.
- **After waking:** wake pulse, then `AT+CONN?`. Keys are held until it answers, since events may have been missed during sleep.
- **Knob wake:** only encoder A has an EXINT line (B would need line 11, a column's), and the encoder driver polls only once the clocks are back, so the waking edge (and in one direction the B edge before it) looked like one two-step jump, which the driver drops. The core now samples A and B microseconds after the wake and replays the steps in order (if both moved, B moved first), and stays up 1 s after a knob wake.
- `WIRELESS_LPM_TIMEOUT_MS` (10000) and `WIRELESS_LINK_IDLE_MS` (60000) in config.h set the two timeouts.

### Battery on the PC
- **Bluetooth:** the radio has the BLE Battery Service, so Windows shows the level under Settings > Bluetooth & devices.
- **2.4G:** the dongle has a raw HID interface (usage page FF60) that the radio bridges to the keyboard. VIA uses it, so **VIA works over 2.4G**;
  the keyboard also pushes a status report there when the battery level changes.
- **Status report** (raw HID command `0xB7`): `B7 'Z' '7' '5' ver pct mvL mvH flags pref active link modflags`, then the radio version from byte 16.

## Diagnostics
Raw HID command `0xB8` (USB or 2.4G). Every build has the log read and the bootloader jump; `tools/zoom75.py`
in the repo root uses them and the status report. The log is kept in RAM that survives a restart (not a power loss),
so it still shows what happened before an unexpected reset.

Development commands (raw AT commands, reset/wake pins, RGB driver state, faked battery level, idle-timeout self test)
are left out of release builds. Add them with `WIRELESS_DIAG = yes` in a keymap's `rules.mk`, or
`qmk compile -e WIRELESS_DIAG=yes ...`.
