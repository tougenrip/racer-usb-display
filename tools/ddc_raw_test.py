#!/usr/bin/env python3
"""Talk DDC/CI brightness (VCP 0x10) to a screen over its evdi I2C bus, without ddcutil.

usage: sudo python3 tools/ddc_raw_test.py <i2c bus number> [percent]
  Reads the brightness; with a percent, sets it for 5 s and then restores the original.
Bus numbers: readlink /sys/class/drm/card*-DVI-I-*/ddc
"""
import fcntl, os, sys, time

I2C_SLAVE = 0x0703
DDC_ADDR = 0x37


def packet(*payload):
    """Host -> display DDC/CI packet (written to I2C address 0x37)."""
    body = bytes([0x51, 0x80 | len(payload), *payload])
    chk = 0x6E
    for b in body:
        chk ^= b
    return body + bytes([chk])


def get_brightness(fd):
    os.write(fd, packet(0x01, 0x10))
    time.sleep(0.05)
    r = os.read(fd, 11)
    chk = 0x50
    for b in r[:10]:
        chk ^= b
    if r[0] != 0x6E or r[2] != 0x02 or r[4] != 0x10 or chk != r[10]:
        raise RuntimeError(f"bad reply {r.hex(' ')}")
    if r[3]:
        raise RuntimeError("display says VCP 0x10 is unsupported")
    return r[8] << 8 | r[9], r[6] << 8 | r[7]  # current, max


def set_brightness(fd, v):
    os.write(fd, packet(0x03, 0x10, v >> 8, v & 0xFF))
    time.sleep(0.05)


def main():
    bus = int(sys.argv[1])
    fd = os.open(f"/dev/i2c-{bus}", os.O_RDWR)
    fcntl.ioctl(fd, I2C_SLAVE, DDC_ADDR)
    cur, mx = get_brightness(fd)
    print(f"i2c-{bus}: brightness {cur} of {mx}")
    if len(sys.argv) > 2:
        want = int(sys.argv[2])
        set_brightness(fd, want)
        time.sleep(0.5)
        print(f"  set {want}: reads {get_brightness(fd)[0]}  (watch the screen for 5 s)")
        time.sleep(5)
        set_brightness(fd, cur)
        time.sleep(0.5)
        print(f"  restored {cur}: reads {get_brightness(fd)[0]}")
    os.close(fd)


if __name__ == "__main__":
    main()
