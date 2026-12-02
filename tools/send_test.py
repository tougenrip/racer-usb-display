#!/usr/bin/env python3
"""Send a colour-bar test picture to one RACERTECH USB DISP screen.

usage: send_test.py [screen#]        power on + show colour bars (screen 1 by default)
       send_test.py [screen#] off    power the screen off (SetResolution 0x0)
"""
import ctypes as C, os, sys, time
import racer_encoder as enc
from probe import lib, Desc, VID, PID, IFACE, ctrl_in

W, H, EP_OUT = 1920, 1080, 0x01
lib.libusb_bulk_transfer.argtypes = [C.c_void_p, C.c_uint8, C.c_void_p, C.c_int, C.POINTER(C.c_int), C.c_uint]
BARS = [(255, 255, 255), (255, 255, 0), (0, 255, 255), (0, 255, 0),
        (255, 0, 255), (255, 0, 0), (0, 0, 255), (0, 0, 0)]


def ctrl_out(h, req, value, data):
    buf = (C.c_uint8 * len(data)).from_buffer_copy(data)
    n = lib.libusb_control_transfer(h, 0x41, req, value, IFACE, buf, len(data), 1000)
    if n != len(data):
        raise OSError(f"OUT req 0x{req:02x}: libusb error {n}")


def bulk_out(h, data):
    data = data + b"\x00"  # driver sends length+1 so the transfer never ends on a 512-byte boundary
    buf = (C.c_uint8 * len(data)).from_buffer_copy(data)
    done = C.c_int()
    rc = lib.libusb_bulk_transfer(h, EP_OUT, buf, len(data), C.byref(done), 5000)
    if rc:
        raise OSError(f"bulk write: libusb error {rc}, sent {done.value}/{len(data)}")
    return done.value


def open_screen(n):
    ctx, devs = C.c_void_p(), C.POINTER(C.c_void_p)()
    lib.libusb_init(C.byref(ctx))
    count, found = lib.libusb_get_device_list(ctx, C.byref(devs)), 0
    for i in range(count):
        desc = Desc()
        lib.libusb_get_device_descriptor(C.c_void_p(devs[i]), C.byref(desc))
        if (desc.idVendor, desc.idProduct) == (VID, PID):
            found += 1
            if found == n:
                h = C.c_void_p()
                if lib.libusb_open(C.c_void_p(devs[i]), C.byref(h)) or lib.libusb_claim_interface(h, IFACE):
                    sys.exit("cannot open/claim the screen")
                return h
    sys.exit(f"screen {n} not found ({found} connected)")


def colour_bars_frame():
    cache = os.path.join(os.path.dirname(os.path.abspath(__file__)), "colourbars_1920x1080.bin")
    if os.path.exists(cache):
        return open(cache, "rb").read()
    print("encoding colour bars (about 12 s, cached afterwards)...")
    frame = enc.encode_frame(lambda x, y: BARS[x * len(BARS) // W], W, H)
    open(cache, "wb").write(frame)
    return frame


def main():
    screen = int(sys.argv[1]) if len(sys.argv) > 1 else 1
    off = len(sys.argv) > 2 and sys.argv[2] == "off"
    h = open_screen(screen)
    try:
        if off:
            ctrl_out(h, 0x81, 0, (0).to_bytes(2, "little") * 2)
            print(f"screen {screen}: powered off")
            return
        frame = colour_bars_frame()
        for _ in range(50):  # wait for ready, like the driver
            if ctrl_in(h, 0x40, 0, 2)[:1] == b"\x00":
                break
            time.sleep(0.05)
        ctrl_out(h, 0x83, 1, enc.dqt_payload())
        print("SetQuantTable ok")
        ctrl_out(h, 0x81, 0, W.to_bytes(2, "little") + H.to_bytes(2, "little"))
        print(f"SetResolution {W}x{H} ok")
        for i in range(3):  # a few repeats in case the first frame is dropped while the panel wakes
            print(f"frame {i + 1}: sent {bulk_out(h, frame)} bytes")
            time.sleep(0.5)
        print(f"screen {screen} status after: {ctrl_in(h, 0x40, 0, 2).hex()}")
    finally:
        lib.libusb_release_interface(h, IFACE)
        lib.libusb_close(h)


if __name__ == "__main__":
    main()
