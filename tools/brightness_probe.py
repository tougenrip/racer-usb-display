#!/usr/bin/env python3
"""Probe the brightness requests found in the Windows driver (needs racerd stopped).

Reads request 0x48 (1 byte, "get brightness"?) from every screen, then on screen 1 shows colour
bars, writes request 0x8C (1 byte, "set brightness"?) with a lower value for a few seconds and
writes the original value back.

usage: sudo systemctl stop racerd; python3 tools/brightness_probe.py; sudo systemctl start racerd
"""
import ctypes as C, sys, time
from probe import lib, Desc, VID, PID, IFACE, ctrl_in
from send_test import open_screen, ctrl_out, bulk_out, colour_bars_frame
import racer_encoder as enc

W, H = 1920, 1080


def screens():
    ctx, devs = C.c_void_p(), C.POINTER(C.c_void_p)()
    lib.libusb_init(C.byref(ctx))
    count = lib.libusb_get_device_list(ctx, C.byref(devs))
    n = 0
    for i in range(count):
        d = Desc()
        lib.libusb_get_device_descriptor(C.c_void_p(devs[i]), C.byref(d))
        n += (d.idVendor, d.idProduct) == (VID, PID)
    return n


def main():
    n = screens()
    if not n:
        sys.exit("no screens found")
    for s in range(1, n + 1):
        h = open_screen(s)
        try:
            print(f"screen {s}: request 0x48 -> {ctrl_in(h, 0x48, 0, 1).hex()}")
        except OSError as e:
            print(f"screen {s}: request 0x48 failed: {e}")
        lib.libusb_release_interface(h, IFACE)
        lib.libusb_close(h)

    h = open_screen(1)
    frame = colour_bars_frame()
    ctrl_out(h, 0x81, 0, b"\0\0\0\0")
    time.sleep(0.3)
    ctrl_out(h, 0x83, 1, enc.dqt_payload())
    ctrl_out(h, 0x81, 0, W.to_bytes(2, "little") + H.to_bytes(2, "little"))
    time.sleep(0.3)
    bulk_out(h, frame), time.sleep(0.05), bulk_out(h, frame)
    orig = ctrl_in(h, 0x48, 0, 1)[0]
    low = 1 if orig <= 10 else orig // 4
    print(f"screen 1 shows colour bars; brightness byte is {orig}. In 3 s it is set to {low} for 5 s...")
    time.sleep(3)
    ctrl_out(h, 0x8C, 0, bytes([low]))
    time.sleep(0.5)
    print(f"  set to {low}; request 0x48 now reads {ctrl_in(h, 0x48, 0, 1)[0]}  <- is screen 1 dimmer?")
    time.sleep(5)
    ctrl_out(h, 0x8C, 0, bytes([orig]))
    time.sleep(0.5)
    print(f"  restored to {orig}; request 0x48 reads {ctrl_in(h, 0x48, 0, 1)[0]}")
    lib.libusb_release_interface(h, IFACE)
    lib.libusb_close(h)


if __name__ == "__main__":
    main()
