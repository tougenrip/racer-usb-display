# RACERTECH "USB DISP" (34c7:2114) — protocol notes

Source: macOS driver `UsbDisplay.app` (x86_64 slice), decompiled with Ghidra 12.2.
Windows driver `IddUSBDriver.dll` (UMDF IddCx, talks USB directly) covers the same PIDs:
2103, 2104, 2105, 2113, 2114, 2115, 9903, 9904, 9905.

## USB layout
- One vendor-specific interface (class 0xFF). `wIndex` of every control request = that interface number.
- Frame data goes out on **bulk OUT pipe 1**, 500 ms timeouts. On stall: clear stall and retry (up to 3x).
- Quirk: the driver writes `length + 1` bytes per bulk write.

## Control requests (all vendor, recipient = interface)
| Name | bmRequestType | bRequest | wValue | wLength | Data |
|---|---|---|---|---|---|
| GetStatus | 0xC1 (IN) | 0x40 | 0 | 2 | u16, 0 = ready (driver polls until 0 before power-on) |
| GetEDID size | 0xC1 | 0x41 | 0 | 2 | u16 EDID length |
| GetEDID block 0 | 0xC1 | 0x41 | 1 | 128 | EDID bytes 0–127 |
| GetEDID block 1 | 0xC1 | 0x41 | 2 | 128 | only if size > 128 |
| GetDeviceID | 0xC1 | 0x50 | 0 | 4 | u32 |
| GetProductType | 0xC1 | 0x51 | 0 | 2 | |
| GetFeatures | 0xC1 | 0x52 | 0 | 2 | rotation / mirror / splice bits |
| SetResolution | 0x41 (OUT) | 0x81 | 0 | 4 | u16 width, u16 height (LE). **0,0 = power off** |
| SetQuantTable | 0x41 | 0x83 | 1 | 138 | JPEG quant tables (encoder default quality 95) |

Power on = wait for GetStatus == 0, then SetResolution(w, h) (retry 3x).

### All requests the official drivers send (complete list, 2026-12-03)
Taken from every control transfer in the Mac app and the Windows driver's control helper
(`FUN_180013644`: type = 0x41 for OUT, 0xC1 for IN).

| Request | Dir | Len | Meaning | Used by |
|---|---|---|---|---|
| 0x40 | IN | 2 | status | both |
| 0x41 | IN | 2 / 128 | EDID size / blocks | both |
| **0x48** | IN | 1 | **brightness, 0-100 %** (verified: reads 100 at full) | Windows (private IOCTL `0xFFDC6000`) |
| 0x49 | IN | 1 | rotation-sensor status | both |
| 0x50 | IN | 4 | device ID | both |
| 0x51 / 0x52 / 0x53 | IN | 1-2 | product type / features / mirror status (0x51, 0x52 stall on the S700) | both |
| 0x58 | IN | 1 | video-wall (panel wall) status | both |
| 0x81 | OUT | 4 | SetResolution / power | both |
| 0x83 | OUT | 138 | SetQuantTable | both |
| 0x84 | OUT | 1 | unknown; one value sent to all screens (private IOCTL `0xFFDCA00C`) | Windows |
| **0x8C** | OUT | 1 | **set brightness, 0-100 %** (verified on hardware: 25 visibly dims, read back as 25) | Windows (private IOCTL `0xFFDCA004`) |
| 0x8F | OUT | 4 | set device ID | both |
| 0x91 | OUT | 1 | video-wall mode | both |

The Windows driver pauses the picture stream while sending 0x8C (it waits for the frame in
flight to finish), so racerd sends brightness only between frames. Neither driver has anything
named "brightness"; the private IOCTLs are presumably used by a vendor tool that is not shipped.

## Frame format (custom, not JFIF)
- Screen is split into **32x8 pixel tiles**, numbered row-major: `index = row * (width/32) + col`.
- **The screen double-buffers.** Each frame is drawn into the buffer that was shown two frames ago, and then the screen flips to it. So a tile must be sent if it differs from what that buffer holds, which is the content as of two sent frames ago, not the last frame. Sending only the changes since the last frame leaves trails of old cursor positions and smeared windows.
  **A frame only appears once the next frame arrives.** If the host stops sending as soon as the desktop stops changing (for example a cursor that stops moving), the last frame sits in the hidden buffer and the screen keeps showing the one before it. `racerd` keeps encoding on the following ticks after any frame it sends, even with no new damage, until the encoder has nothing left to send (both buffers match). That's usually one or two tiny frames.
  The host keeps two copies (one per screen buffer) and alternates between them on every frame it sends (a frame with no tiles isn't sent and doesn't flip). After a power-on both buffers are unknown, so the first **two** frames go out whole. This matches the driver's `checkBlock:`, which compares against both of the last two frames.
- Each tile is converted RGB→YCbCr (3 x 256 bytes) and baseline-JPEG entropy coded.
- Per tile packet: 4-byte LE header, then coded data padded to 4 bytes:
  - header = `0xD0000001`, bits 2..9 = `(codedLen - 1) & 0x3FC`, bits 10..25 = tile index
  - last tile in the frame: header byte 3 `|= 0x08` (end-of-frame flag)
- After the last tile, pad with u32 `0xFFFFD9FF` (bytes `FF D9 FF FF`) up to a multiple of 128 bytes.
  **Always write at least one pad word** (the driver uses a do/while loop). If the tiles already end on a 128-byte boundary, that means 128 bytes of padding. Without it, the screen waits forever for the frame to end, stops accepting data, and needs a power cycle. This caused the freezes and flicker in the first live run.

## Verified on hardware (2026-12-02, both screens, `probe.py`)
Access needs `/etc/udev/rules.d/70-racer-usb-display.rules` (installed).

| Request | Result |
|---|---|
| GetStatus 0x40 | 1 byte `00` (ready). Returns 1 byte, not 2. |
| GetDeviceID 0x50 | `ffffffff` (unset / not used on this model) |
| GetProductType 0x51 | **stalls** (not supported on this firmware) |
| GetFeatures 0x52 | **stalls** (no rotation/mirror features) |
| GetEDID 0x41 | size 256, valid EDID 1.3, checksum ok |

EDID: maker `RAC`, product 0x0038, name `S700`, modes **1920x1080@60** (preferred), 1600x896@60, 1280x720@60.
Both screens report identical EDID and device ID, so the USB port path is the only way to tell them apart.

## Tile encoding (decoded 2026-12-02, implemented in `racer_encoder.py`)
- Colour: full-range BT.601 YCbCr (JFIF), **4:4:4**, no subsampling. The driver's converter is libjpeg-turbo's SIMD `rgb_ycc_convert`.
- Each 32x8 tile = 4 MCUs left to right; each MCU = one 8x8 block each of Y, Cb, Cr.
- Level shift -128, forward DCT (driver uses AAN "ifast"), quantize, baseline Huffman coding with byte stuffing.
- **DC predictors reset to 0 at the start of every tile.**
- Tables: standard JPEG Annex K quant tables scaled with libjpeg's formula at **quality 95** (scale 10%, clamped 1..255), and the standard Annex K DC/AC Huffman tables (luma for Y, chroma for Cb and Cr). All bytes were checked against the binary.
- Each tile's scan ends with `FF D9`. The header length field counts the coded bytes including `FF D9`, so a tile can be at most 1024 coded bytes.
- SetQuantTable payload (138 bytes) = `FF DB 00 43 00` + 64 luma values + `FF DB 00 43 01` + 64 chroma values, **in natural row-major order, not zigzag** (this is what the driver sends).

### Startup sequence (from the driver)
1. GetStatus until ready
2. SetQuantTable (138 bytes)
3. SetResolution(1920, 1080)
4. Bulk-write frames on pipe 1 (the driver sends frame length + 1 bytes)

Self-check: `python3 test_racer_encoder.py` wraps tiles in standard JPEG headers and decodes them with libjpeg (`djpeg`). All pass, max pixel error 0–3.
Speed: the pure-Python encoder needs about 12 s per full 1920x1080 frame (about 160–310 KB). That's fine for a test picture, but live mirroring needs a C or libjpeg-turbo encoder.

## Confirmed on hardware (2026-12-02)
`send_test.py` ran the startup sequence on screen 1 and sent a full 1920x1080 colour-bar frame (156 KB).
**The screen showed correct colour bars.** That confirms the tile format, the natural-order quant tables, 1-bit end padding and the length+1 bulk write.

Screen 2: the first bulk write right after power-on timed out after 16 KB, and a retry a moment later worked. A panel that's just waking up can stall the first frame, so senders must retry (`racerd` clears the halt and resends everything).

## Live output: `racerd` (2026-12-02)
- `racer_enc.c`: libjpeg-turbo encodes one tiny JPEG per changed tile (BGRX input, ifast DCT, q95 4:4:4), and the scan after SOS is used as-is. Worst-case full noise frame: 45 ms. Unchanged tiles are skipped.
- `racerd.c`: pairs each USB screen with an evdi connector that carries the screen's own EDID. GNOME 50 on Wayland shows them as `DVI-I-1` / `DVI-I-2` (maker RAC). Updates are capped at 60 fps, and DPMS blanking powers the screen off.
- Setup: `evdi-dkms libevdi-dev libusb-1.0-0-dev`, `/etc/modprobe.d/evdi.conf` (`options evdi initial_device_count=2`), `/etc/modules-load.d/evdi.conf`.
- Cursor: GNOME draws the mouse cursor on a DRM cursor plane. When only the cursor moves, evdi reports no frame damage, so an old cursor stayed visible until something else changed. `racerd` turns on evdi cursor events, keeps the cursor image and position itself, and blends the cursor (premultiplied ARGB, top-left at the move position) into the frame only while encoding. A cursor move or shape change triggers a frame of its own. Confirmed on the screens: the cursor moves cleanly with no leftovers.
- Performance during big motion (window dragging, videos): `racerd` prints a stats line once a second while frames are flowing.
  - Before: one thread, serial encode, about 10 fps per screen (encode about 27 ms plus USB about 21 ms per roughly 400 KB frame, with the screens taking turns).
  - Now: the encoder splits each frame into 8 horizontal bands encoded in parallel (worst-case noise frame 45 ms → 12 ms), and each screen has its own thread. That gives 20–30 fps per screen with both moving (encode about 10 ms, USB about 22–27 ms).
  - USB is now the limit: both screens share one USB 2.0 hub, about 16–18 MB/s each when both are busy. Next levers: overlap encoding with the transfer (a sender thread per screen), or a lower JPEG quality (fewer bytes per frame).
  - Sender thread per screen: frame N+1 is encoded while frame N is on the wire.
- **Other formats:** the Windows driver (`IddUSBDriver.dll`, 2024, decompiled) uses exactly the same format as the Mac one: only the `0xD0000001` JPEG-tile packet, the same YCbCr conversion and padding, and no raw or RLE path. As far as we know, JPEG tiles are the only thing the firmware takes.
- **The screen is byte-limited:** full-frame tests on a busy picture gave a steady 18–20 MB/s at every quality, so fps scales directly with bytes per frame:

  | Quality | KB / full busy frame | Max fps |
  |---|---|---|
  | 95 | 1319 | 15.6 |
  | 85 | 839 | 22.3 |
  | 75 | 647 | 29.0 |
  | 60 | 466 | 39.6 |
  | 40 | 325 | 55.9 |
- **SetQuantTable can change between frames** without a power cycle. Switching 95↔40 on every frame for 40 frames: no errors, and the test card decoded correctly afterwards (confirmed by eye).
- **Adaptive quality (racerd):**
  - A frame where more than 1/16 of the tiles changed (window drags, video, animations) is encoded at the motion quality (`RACERD_MOTION_QUALITY`, default 60). Anything smaller uses the normal quality (`RACERD_QUALITY`, default 95).
  - The encoder records, per tile and per screen buffer, the quality the screen holds. Once motion stops, tiles held at low quality are re-sent at high quality, up to 1024 tiles per frame, to both buffers.
  - `racerd` sends SetQuantTable only when a frame's quality differs from the screen's current table, after the previous transfer has finished plus 2 ms.
  - The stats line shows the percentage of frames at motion quality.
- Debugging (how the end-word bug was found; the `RACERD_DUMP` option was removed in the sender-thread rewrite): save the last frame sent to each screen, and when a write stalls, keep that one. The frame *before* a stall is the one that hung the screen.
- Ruled out by testing: frame size (up to 700 KB is fine), back-to-back frames with no gap, and partial and scattered tile updates.
- Lessons: wait about 300 ms after SetResolution before the first frame. A failed or partial bulk write leaves the screen stuck, and only a full power cycle (SetResolution 0x0, then the startup sequence again) recovers it. The screen took a 528 KB full desktop frame in 25 ms (about 21 MB/s).

## Still to do
- USB hotplug (racerd must currently be restarted if a screen is unplugged).
- Starting automatically at login (systemd user service).
