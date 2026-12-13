r"""Zoom75 tri-mode QMK: status, log and bootloader over raw HID (USB cable or 2.4G dongle).

Usage:
  python zoom75.py status       battery, charger, connection, radio version
  python zoom75.py log          the keyboard's debug log (wireless, sleep)
  python zoom75.py bootloader   restart into the bootloader for flashing (cable only)

Needs Python 3 and the `hid` package (pip install hid; on Windows also hidapi.dll,
or run it with QMK MSYS's python, which has both).
"""
import sys
import hid

MODES = ["USB", "BT1", "BT2", "BT3", "2.4G"]
LINKS = ["off", "booting", "disconnected", "reconnecting", "pairing", "connected", "failed"]


def open_keyboard(cable_only=False):
    targets = [(0x1EA7, 0xCED3)] + ([] if cable_only else [(0x6D66, 0x8888)])  # keyboard, then 2.4G dongle
    for vid, pid in targets:
        for d in hid.enumerate(vid, pid):
            if d["usage_page"] == 0xFF60:
                if vid == 0x6D66:
                    print("(through the 2.4G dongle)")
                return hid.Device(path=d["path"])
    sys.exit("keyboard not found" + (" on USB" if cable_only else " (cable or dongle)"))


def xfer(h, payload):
    h.write(bytes([0]) + bytes(payload) + bytes(32 - len(payload)))
    return bytes(h.read(32, 1500))


def status(h):
    r = xfer(h, [0xB7])
    if len(r) < 16 or r[0] != 0xB7:
        sys.exit("no answer (keyboard asleep? press a key)")
    radio = r[16:].split(b"\0")[0].decode(errors="replace")
    print(f"battery   {r[5]}%  {(r[6] | r[7] << 8) / 1000:.2f} V")
    print(f"usb       {'yes' if r[8] & 1 else 'no'}, {'charging' if r[8] & 2 else 'not charging'}")
    print(f"mode      {MODES[r[10]] if r[10] < 5 else r[10]} (selected {MODES[r[9]] if r[9] < 5 else r[9]})")
    print(f"link      {LINKS[r[11]] if r[11] < 7 else r[11]}")
    print(f"radio     {radio or '?'}")


def log(h):
    out = b""
    while True:
        r = xfer(h, [0xB8, 0x02])
        if len(r) < 3 or r[0] != 0xB8 or r[2] == 0:
            break
        out += r[3:3 + r[2]]
    sys.stdout.write(out.decode(errors="replace"))


def bootloader(h):
    r = xfer(h, [0xB8, 0x0B, ord("D"), ord("F"), ord("U")])
    print("restarting into the bootloader" if r[:3] == bytes([0xB8, 0x0B, 1]) else "refused")


if __name__ == "__main__":
    cmd = sys.argv[1] if len(sys.argv) > 1 else "status"
    if cmd not in ("status", "log", "bootloader"):
        sys.exit(__doc__)
    h = open_keyboard(cable_only=(cmd == "bootloader"))
    {"status": status, "log": log, "bootloader": bootloader}[cmd](h)
