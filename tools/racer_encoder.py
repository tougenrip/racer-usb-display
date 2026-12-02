#!/usr/bin/env python3
"""Frame encoder for RACERTECH USB DISP (34c7:2114), reimplemented from the macOS driver.

Frame = changed 32x8 tiles, each a baseline-JPEG scan (4:4:4, standard Annex K tables,
quality 95, DC predictors reset per tile) ending in FF D9, behind a 4-byte header.
See racer-usb-protocol.md.
"""
import math, struct

TILE_W, TILE_H, QUALITY = 32, 8, 95

ZIGZAG = [0, 1, 5, 6, 14, 15, 27, 28, 2, 4, 7, 13, 16, 26, 29, 42, 3, 8, 12, 17, 25, 30, 41, 43,
          9, 11, 18, 24, 31, 40, 44, 53, 10, 19, 23, 32, 39, 45, 52, 54, 20, 22, 33, 38, 46, 51, 55, 60,
          21, 34, 37, 47, 50, 56, 59, 61, 35, 36, 48, 49, 57, 58, 62, 63]  # natural pos -> zigzag index
STD_LUMA_Q = [16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55, 14, 13, 16, 24, 40, 57, 69, 56,
              14, 17, 22, 29, 51, 87, 80, 62, 18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92,
              49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99]
STD_CHROMA_Q = [17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99, 99, 99,
                47, 66, 99, 99, 99, 99, 99, 99] + [99] * 32
# Standard Huffman tables (bits[1..16], values), identical to the bytes in the driver.
DC_LUMA = ([0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0], list(range(12)))
DC_CHROMA = ([0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0], list(range(12)))
AC_LUMA = ([0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7D], bytes.fromhex(
    "01020300041105122131410613516107227114328191a1082342b1c11552d1f02433627282090a161718191a25262728292a"
    "3435363738393a434445464748494a535455565758595a636465666768696a737475767778797a838485868788898a929394"
    "95969798999aa2a3a4a5a6a7a8a9aab2b3b4b5b6b7b8b9bac2c3c4c5c6c7c8c9cad2d3d4d5d6d7d8d9dae1e2e3e4e5e6e7e8"
    "e9eaf1f2f3f4f5f6f7f8f9fa"))
AC_CHROMA = ([0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77], bytes.fromhex(
    "000102031104052131061241510761711322328108144291a1b1c109233352f0156272d10a162434e125f11718191a262728"
    "292a35363738393a434445464748494a535455565758595a636465666768696a737475767778797a82838485868788898a92"
    "939495969798999aa2a3a4a5a6a7a8a9aab2b3b4b5b6b7b8b9bac2c3c4c5c6c7c8c9cad2d3d4d5d6d7d8d9dae2e3e4e5e6e7"
    "e8e9eaf2f3f4f5f6f7f8f9fa"))


def scaled_quant(base, quality=QUALITY):
    scale = 5000 // quality if quality < 50 else 200 - 2 * quality  # libjpeg scaling, as in the driver
    return [min(255, max(1, (q * scale + 50) // 100)) for q in base]


Q_LUMA, Q_CHROMA = scaled_quant(STD_LUMA_Q), scaled_quant(STD_CHROMA_Q)


def dqt_payload(zigzag=False):
    """The 138 bytes for SetQuantTable (0x83): two DQT segments.
    The driver writes the values in natural (row-major) order, not JPEG's zigzag order;
    zigzag=True gives standard DQT, used only to wrap tiles for the libjpeg self-check."""
    out = b""
    for tid, q in ((0, Q_LUMA), (1, Q_CHROMA)):
        vals = q
        if zigzag:
            vals = [0] * 64
            for i, v in enumerate(q):
                vals[ZIGZAG[i]] = v
        out += b"\xff\xdb\x00\x43" + bytes([tid] + vals)
    return out


def build_huff(table):
    bits, vals = table
    codes, code, k = {}, 0, 0
    for length in range(1, 17):
        for _ in range(bits[length - 1]):
            codes[vals[k]] = (code, length)
            code, k = code + 1, k + 1
        code <<= 1
    return codes


HUFF = {"dcl": build_huff(DC_LUMA), "acl": build_huff(AC_LUMA),
        "dcc": build_huff(DC_CHROMA), "acc": build_huff(AC_CHROMA)}
COS = [[(math.sqrt(0.5) if u == 0 else 1) * math.cos((2 * x + 1) * u * math.pi / 16) / 2
        for x in range(8)] for u in range(8)]


def fdct_quant(block, q):
    """block: 64 level-shifted samples (row-major). Returns 64 quantized coeffs in zigzag order."""
    tmp = [[sum(COS[u][x] * block[y * 8 + x] for x in range(8)) for u in range(8)] for y in range(8)]
    out = [0] * 64
    for v in range(8):
        for u in range(8):
            c = sum(COS[v][y] * tmp[y][u] for y in range(8))
            out[ZIGZAG[v * 8 + u]] = int(round(c / q[v * 8 + u]))
    return out


class BitWriter:
    def __init__(self):
        self.out, self.acc, self.n = bytearray(), 0, 0

    def put(self, code, length):
        self.acc, self.n = (self.acc << length) | code, self.n + length
        while self.n >= 8:
            self.n -= 8
            b = (self.acc >> self.n) & 0xFF
            self.out.append(b)
            if b == 0xFF:
                self.out.append(0)  # byte stuffing

    def flush(self):
        if self.n:  # ponytail: pads with 1-bits (JPEG standard); driver may pad with 0s, decoders ignore it
            self.put((1 << (8 - self.n)) - 1, 8 - self.n)


def magnitude(v):
    n = abs(v).bit_length()
    return n, (v if v >= 0 else v + (1 << n) - 1)


def encode_du(bw, coeffs, pred, dc, ac):
    diff = coeffs[0] - pred
    n, bits = magnitude(diff)
    bw.put(*dc[n])
    if n:
        bw.put(bits, n)
    run = 0
    for k in range(1, 64):
        v = coeffs[k]
        if v == 0:
            run += 1
            continue
        while run > 15:
            bw.put(*ac[0xF0])
            run -= 16
        n, bits = magnitude(v)
        bw.put(*ac[(run << 4) | n])
        bw.put(bits, n)
        run = 0
    if run:
        bw.put(*ac[0x00])
    return coeffs[0]


def rgb_to_ycc(r, g, b):
    return (0.299 * r + 0.587 * g + 0.114 * b,
            -0.168736 * r - 0.331264 * g + 0.5 * b + 128,
            0.5 * r - 0.418688 * g - 0.081312 * b + 128)


def encode_tile(pixels):
    """pixels: 8 rows x 32 (r,g,b). Returns the entropy-coded scan + FF D9."""
    planes = [[], [], []]
    for row in pixels:
        for px in row:
            for p, val in zip(planes, rgb_to_ycc(*px)):
                p.append(max(0, min(255, int(val + 0.5))) - 128)
    bw, preds = BitWriter(), [0, 0, 0]
    for mx in range(0, TILE_W, 8):  # 4 MCUs left to right, each Y, Cb, Cr
        for ci in range(3):
            block = [planes[ci][y * TILE_W + mx + x] for y in range(8) for x in range(8)]
            q, dc, ac = (Q_LUMA, HUFF["dcl"], HUFF["acl"]) if ci == 0 else (Q_CHROMA, HUFF["dcc"], HUFF["acc"])
            preds[ci] = encode_du(bw, fdct_quant(block, q), preds[ci], dc, ac)
    bw.flush()
    return bytes(bw.out) + b"\xff\xd9"


def tile_packet(index, coded):
    if len(coded) > 1024:  # header length field is 8 bits of 4-byte words
        raise ValueError(f"tile {index} coded to {len(coded)} bytes, limit is 1024")
    hdr = 0xD0000001 | ((len(coded) - 1) & 0x3FC) | ((index << 10) & 0x3FFFC00)
    return bytearray(struct.pack("<I", hdr) + coded + b"\x00" * (-len(coded) % 4))


def encode_frame(get_pixel, width, height, tiles=None):
    """get_pixel(x, y) -> (r,g,b). tiles: iterable of tile indices to send (default: all).
    Returns the bulk payload (padded to 128 bytes), or None if nothing to send."""
    cols = width // TILE_W
    total = cols * (height // TILE_H)
    packets = []
    for idx in (range(total) if tiles is None else tiles):
        tx, ty = (idx % cols) * TILE_W, (idx // cols) * TILE_H
        pixels = [[get_pixel(tx + x, ty + y) for x in range(TILE_W)] for y in range(TILE_H)]
        packets.append(tile_packet(idx, encode_tile(pixels)))
    if not packets:
        return None
    packets[-1][3] |= 0x08  # end-of-frame flag on the last tile
    out = b"".join(packets) + b"\xff\xd9\xff\xff"  # always at least one end word: the screen hangs without it
    return out + b"\xff\xd9\xff\xff" * ((-len(out) % 128) // 4)


def wrap_tile_as_jfif(coded):
    """Self-check helper: wrap one tile's scan in standard JPEG headers so any decoder can read it."""
    def seg(marker, body):
        return struct.pack(">BBH", 0xFF, marker, len(body) + 2) + body
    sof = struct.pack(">BHHB", 8, TILE_H, TILE_W, 3) + bytes([1, 0x11, 0, 2, 0x11, 1, 3, 0x11, 1])
    dht = b""
    for cls_id, (bits, vals) in ((0x00, DC_LUMA), (0x10, AC_LUMA), (0x01, DC_CHROMA), (0x11, AC_CHROMA)):
        dht += bytes([cls_id] + list(bits)) + bytes(vals)
    sos = bytes([3, 1, 0x00, 2, 0x11, 3, 0x11, 0, 63, 0])
    return b"\xff\xd8" + dqt_payload(zigzag=True) + seg(0xC0, sof) + seg(0xC4, dht) + seg(0xDA, sos) + coded
