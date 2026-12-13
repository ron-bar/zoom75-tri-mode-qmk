MCU_LDSCRIPT = AT32F415xC

# Wireless: CH58x tri-mode module (BT1-3 + 2.4G dongle) over USART2.
BLUETOOTH_ENABLE = yes
BLUETOOTH_DRIVER = custom

VPATH += $(KEYBOARD_PATH_1)/wireless
SRC += wireless/module.c \
       wireless/wireless.c \
       wireless/lpm.c

# Per-key RGB: stock LED driver chips on SPI1 + 6 scan lines (rgb/README.md).
SRC += rgb/zoom75_rgb.c
