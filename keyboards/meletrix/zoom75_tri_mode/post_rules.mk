# Development commands over raw HID (0xB8: radio console, pin control, test
# hooks). Off in release builds; status, log and the bootloader jump stay.
# Turn on in a keymap's rules.mk or with: qmk compile -e WIRELESS_DIAG=yes
WIRELESS_DIAG ?= no
ifeq ($(strip $(WIRELESS_DIAG)), yes)
    OPT_DEFS += -DWIRELESS_DIAG
endif
