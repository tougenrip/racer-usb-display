#!/usr/bin/env python3
"""Self-check: encoded tiles must decode with real libjpeg (djpeg) back to the source pixels."""
import os, struct, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
BUILD = os.path.join(ROOT, "build")
import racer_encoder as enc  # noqa: E402


def decode_with_djpeg(jpeg):
    ppm = subprocess.run(["djpeg", "-pnm"], input=jpeg, capture_output=True, check=True).stdout
    header, data = ppm.split(b"\n255\n", 1)
    w, h = map(int, header.split()[1:3])
    return [[tuple(data[(y * w + x) * 3:(y * w + x) * 3 + 3]) for x in range(w)] for y in range(h)]


def check_tile(name, pixels, tol):
    decoded = decode_with_djpeg(enc.wrap_tile_as_jfif(enc.encode_tile(pixels)))
    err = max(abs(a - b) for y in range(8) for x in range(32) for a, b in zip(pixels[y][x], decoded[y][x]))
    assert err <= tol, f"{name}: max error {err} > {tol}"
    print(f"ok  {name:<10} max pixel error {err}")


def main():
    assert len(enc.dqt_payload()) == 138  # matches SetQuantTable wLength in the driver
    assert enc.Q_LUMA[:4] == [2, 1, 1, 2]  # quality 95 -> scale 10%

    check_tile("solid red", [[(255, 0, 0)] * 32 for _ in range(8)], 2)
    check_tile("white", [[(255, 255, 255)] * 32 for _ in range(8)], 2)
    check_tile("gradient", [[(x * 8, y * 32, 255 - x * 8) for x in range(32)] for y in range(8)], 6)
    check_tile("stripes", [[(255, 255, 255) if x % 4 < 2 else (0, 0, 0) for x in range(32)] for _ in range(8)], 40)

    # Frame packet layout: 64x16 -> 4 tiles, last one flagged, padded to 128 with FF D9 FF FF.
    frame = enc.encode_frame(lambda x, y: (0, 128, 255), 64, 16)
    assert len(frame) % 128 == 0
    pos, seen = 0, []
    while pos < len(frame) and frame[pos:pos + 4] != b"\xff\xd9\xff\xff":
        hdr = struct.unpack_from("<I", frame, pos)[0]
        assert hdr & 0xF4000003 == 0xD0000001, hex(hdr)
        seen.append(((hdr >> 10) & 0xFFFF, bool(hdr & 0x08000000)))
        pos += 4 + (hdr & 0x3FC) + 4
    assert seen == [(0, False), (1, False), (2, False), (3, True)], seen
    print(f"ok  frame layout {seen}, {len(frame)} bytes")

    # Regression: a frame whose tiles end exactly on a 128-byte boundary still needs an end word.
    aligned = 0
    for n in range(1, 64):  # n identical tiles; some n land exactly on 128
        f = enc.encode_frame(lambda x, y: (0, 128, 255), 32 * n, 8)
        body = n * (4 + (struct.unpack_from("<I", f, 0)[0] & 0x3FC) + 4)
        aligned += body % 128 == 0
        assert f[body:body + 4] == b"\xff\xd9\xff\xff", n
    assert aligned, "no 128-aligned case exercised"
    print("ok  end word always present")
    check_c_encoder()


def check_tinted(path):
    """The C encoder's colour table (red halved, blue removed) must land on the right channels."""
    from send_test import BARS
    frame = open(path, "rb").read()
    pos, worst = 0, 0
    while frame[pos:pos + 4] != b"\xff\xd9\xff\xff":
        hdr = struct.unpack_from("<I", frame, pos)[0]
        idx, size = (hdr >> 10) & 0xFFFF, (hdr & 0x3FC) + 4
        if idx < 60:  # first tile row covers all 8 bars
            px = decode_with_djpeg(enc.wrap_tile_as_jfif(frame[pos + 4:pos + 4 + size]))
            r, g, b = BARS[(idx * 32 + 16) * 8 // 1920]
            want = (r // 2, g, 0)
            worst = max(worst, *(abs(a - w) for a, w in zip(px[4][16], want)))
        pos += 4 + size
    assert worst <= 3, f"colour table applied to the wrong channels (max error {worst})"
    print(f"ok  colour table on the right channels, max pixel error {worst}")


def check_c_encoder():
    """Decode every tile of the C encoder's colour-bar frame with libjpeg (`make test` builds it)."""
    bars, tint = os.path.join(BUILD, "bars_c.bin"), os.path.join(BUILD, "bars_tint.bin")
    subprocess.run([os.path.join(BUILD, "racer_enc_test"), bars, tint], check=True, capture_output=True)
    check_tinted(tint)
    frame = open(bars, "rb").read()
    assert len(frame) % 128 == 0
    import racer_encoder as e
    from send_test import BARS
    pos, count, worst, last_flag = 0, 0, 0, False
    while frame[pos:pos + 4] != b"\xff\xd9\xff\xff":
        hdr = struct.unpack_from("<I", frame, pos)[0]
        idx, size = (hdr >> 10) & 0xFFFF, (hdr & 0x3FC) + 4
        assert idx == count, (idx, count)
        last_flag = bool(hdr & 0x08000000)
        if idx % 7 == 0:  # decode a spread of tiles; all 8100 would take a while
            px = decode_with_djpeg(e.wrap_tile_as_jfif(frame[pos + 4:pos + 4 + size]))
            x0 = (idx % 60) * 32
            for y in range(8):
                for x in range(32):
                    worst = max(worst, *(abs(a - b) for a, b in zip(px[y][x], BARS[(x0 + x) * 8 // 1920])))
        pos, count = pos + 4 + size, count + 1
    assert count == 8100 and last_flag and worst <= 3, (count, last_flag, worst)
    print(f"ok  C encoder: {count} tiles, end flag set, max pixel error {worst}")


if __name__ == "__main__":
    main()
