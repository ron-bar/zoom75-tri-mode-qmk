# meletrix/zoom75_tri_mode

QMK for the Meletrix Zoom75 tri-mode PCB (`WQ206A1UBTG2`, AT32F415): USB, Bluetooth 1-3, 2.4G dongle, battery, deep sleep and per-key RGB.

* Hardware supported: Zoom75 tri-mode (wireless) PCB, radio firmware V2.0.3
* Hardware availability: [Meletrix](https://meletrix.com/collections/zoom75-collection)

Make example for this keyboard (after setting up your build environment):

    qmk compile -kb meletrix/zoom75_tri_mode -km default

Flashing example for this keyboard:

    qmk flash -kb meletrix/zoom75_tri_mode -km default

See the [build environment setup](https://docs.qmk.fm/#/getting_started_build_tools) and the [make instructions](https://docs.qmk.fm/#/getting_started_make_guide) for more information. Brand new to QMK? Start with our [Complete Newbs Guide](https://docs.qmk.fm/#/newbs).

## Bootloader

Enter the bootloader (AT32 DFU, USB `2E3C:DF11`) in 3 ways:

* **Bootmagic reset**: hold Esc while plugging in the cable
* **Keycode in layout**: Fn+Esc (`QK_BOOT`)
* **Physical reset button**: hold the button on the back of the PCB while plugging in the cable

## Code

* `wireless/`: radio driver (CH58x module on USART2), connection modes, battery, deep sleep. See `wireless/README.md`.
* `rgb/`: `rgb_matrix` driver for the stock LED drivers (3 x 16-channel, SPI, 6 scan lines). See `rgb/README.md`.
* `keymaps/default`: stock layout and Fn shortcuts, VIA enabled. `via.json` is the VIA definition.
