#!/usr/bin/env python3
"""Read-only probe for RACERTECH USB DISP (34c7:2114). Sends only IN control requests."""
import ctypes as C, struct, sys

VID, PID, IFACE = 0x34C7, 0x2114, 0
lib = C.CDLL("libusb-1.0.so.0")
lib.libusb_get_device_list.restype = C.c_ssize_t
lib.libusb_control_transfer.argtypes = [C.c_void_p, C.c_uint8, C.c_uint8, C.c_uint16,
                                        C.c_uint16, C.c_void_p, C.c_uint16, C.c_uint]

class Desc(C.Structure):
    _fields_ = [("bLength", C.c_uint8), ("bDescriptorType", C.c_uint8), ("bcdUSB", C.c_uint16),
                ("cls", C.c_uint8), ("sub", C.c_uint8), ("proto", C.c_uint8), ("mps0", C.c_uint8),
                ("idVendor", C.c_uint16), ("idProduct", C.c_uint16), ("rest", C.c_uint8 * 6)]

def ctrl_in(h, req, value, length):
    buf = (C.c_uint8 * length)()
    n = lib.libusb_control_transfer(h, 0xC1, req, value, IFACE, buf, length, 1000)
    if n < 0:
        raise OSError(f"req 0x{req:02x} wValue {value}: libusb error {n}")
    return bytes(buf[:n])

def parse_edid(e):
    if len(e) < 128 or e[:8] != b"\x00\xff\xff\xff\xff\xff\xff\x00":
        return "not a valid EDID header"
    m = struct.unpack(">H", e[8:10])[0]
    maker = "".join(chr(((m >> s) & 31) + 64) for s in (10, 5, 0))
    out = [f"maker {maker}, product 0x{struct.unpack('<H', e[10:12])[0]:04x}, "
           f"EDID {e[18]}.{e[19]}, checksum {'ok' if sum(e[:128]) % 256 == 0 else 'BAD'}"]
    for i in range(4):
        d = e[54 + 18 * i: 72 + 18 * i]
        if d[0] or d[1]:  # detailed timing descriptor
            clk = struct.unpack("<H", d[0:2])[0] * 10_000
            ha, hb = d[2] | (d[4] & 0xF0) << 4, d[3] | (d[4] & 0x0F) << 8
            va, vb = d[5] | (d[7] & 0xF0) << 4, d[6] | (d[7] & 0x0F) << 8
            out.append(f"timing: {ha}x{va} @ {clk / ((ha + hb) * (va + vb)):.1f} Hz")
        elif d[3] in (0xFC, 0xFF):
            out.append(("name: " if d[3] == 0xFC else "serial: ") + d[5:18].split(b"\n")[0].decode(errors="replace"))
    return "\n    ".join(out)

def try_in(h, label, req, value, length):
    try:
        data = ctrl_in(h, req, value, length)
        print(f"  {label:<13}: {data.hex()} ({len(data)} bytes)")
        return data
    except OSError as e:
        print(f"  {label:<13}: {e}")

def probe(h):
    try_in(h, "status", 0x40, 0, 2)
    try_in(h, "device id", 0x50, 0, 4)
    try_in(h, "product type", 0x51, 0, 2)
    try_in(h, "features", 0x52, 0, 2)
    raw = try_in(h, "edid size", 0x41, 0, 2)
    if not raw:
        return
    size = int.from_bytes(raw, "little")
    edid = ctrl_in(h, 0x41, 1, 128) + (ctrl_in(h, 0x41, 2, 128) if size > 128 else b"")
    print(f"  edid         : {edid.hex()}")
    print(f"    {parse_edid(edid)}")

def main():
    ctx = C.c_void_p()
    assert lib.libusb_init(C.byref(ctx)) == 0
    devs = C.POINTER(C.c_void_p)()
    n = lib.libusb_get_device_list(ctx, C.byref(devs))
    found = 0
    for i in range(n):
        d, desc = devs[i], Desc()
        lib.libusb_get_device_descriptor(C.c_void_p(d), C.byref(desc))
        if (desc.idVendor, desc.idProduct) != (VID, PID):
            continue
        found += 1
        bus, addr = lib.libusb_get_bus_number(C.c_void_p(d)), lib.libusb_get_device_address(C.c_void_p(d))
        print(f"Screen {found}: bus {bus} device {addr}")
        h = C.c_void_p()
        rc = lib.libusb_open(C.c_void_p(d), C.byref(h))
        if rc:
            print(f"  cannot open (libusb error {rc}) - is the udev rule installed?")
            continue
        try:
            rc = lib.libusb_claim_interface(h, IFACE)
            if rc:
                print(f"  cannot claim interface (libusb error {rc})")
                continue
            probe(h)
            lib.libusb_release_interface(h, IFACE)
        except OSError as e:
            print(f"  {e}")
        finally:
            lib.libusb_close(h)
    lib.libusb_free_device_list(devs, 1)
    lib.libusb_exit(ctx)
    if not found:
        sys.exit("no 34c7:2114 devices found")

if __name__ == "__main__":
    main()
