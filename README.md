# racer-usb-display

A Linux driver for RACERTECH **"USB DISP"** screens (USB ID `34c7:2114`), such as the S700
portable dual-screen laptop extender. The vendor only ships Windows and macOS drivers. This one
was written from their protocol, reverse-engineered from those drivers (see
[docs/PROTOCOL.md](docs/PROTOCOL.md)).

Each screen plugged into the computer becomes a normal monitor. Arrange, rotate, mirror or extend
it in **Settings → Displays**, the same as any other screen.

## How it works

- `racerd` runs as a root systemd service. For each screen that is plugged in, it creates an
  [evdi](https://github.com/DisplayLink/evdi) virtual monitor that reports the screen's own EDID
  (name, resolutions). The desktop renders into that monitor like a real one.
- Changed 32×8 tiles are JPEG-encoded on 8 cores and streamed over USB, the format the screen's
  firmware decodes. It handles the screen's two internal buffers, draws the mouse cursor, and
  power-cycles a screen that stops responding.
- Adaptive quality: the screen accepts about 18–20 MB/s, so big changes (window dragging, video)
  go out at lower JPEG quality for about 60 fps. Once motion stops, those areas are re-sent at full
  quality.
- Screens can be plugged and unplugged at any time.
- Brightness: the screens' firmware has a backlight setting (found in the Windows driver, not
  exposed by the vendor). Control it from a quick-settings slider or with `racerctl`.
- Night Light: evdi monitors have no gamma table, so GNOME can't tint them itself. A small user
  service (`racerd-nightlight`) reports GNOME's current colour temperature, and `racerd` applies
  the same warm tint to the picture before encoding.

## Install

Requirements: Ubuntu/Debian with `evdi-dkms` (DKMS signs the module for Secure Boot with your
MOK key).

```bash
sudo apt install evdi-dkms libevdi-dev libusb-1.0-0-dev libjpeg-turbo8-dev
make test
make deb
sudo apt install ./build/racer-usb-display_1.3.0_amd64.deb
```

The package enables and starts `racerd`, loads `evdi` (and at every boot), and installs a udev
rule so the diagnostic tools work without sudo. Remove it with
`sudo apt remove racer-usb-display`.

Without packaging: `make && sudo make install` (and `sudo make uninstall`).

## Settings

`/etc/racerd.conf`:

| Setting | Default | |
|---|---|---|
| `quality` | 95 | JPEG quality for normal updates (the official drivers use 95) |
| `motion_quality` | 60 | JPEG quality while much of the screen changes. Lower is smoother, higher is sharper |
| `night_light` | 1 | follow GNOME's Night Light (`0` = never tint these screens) |
| `stats` | 0 | `1` logs frame rate, encode/USB times and data rate per screen every second |

Apply changes with `sudo systemctl restart racerd`.

## Brightness

The screens have a backlight setting in their firmware (0-100 %). The vendor never exposed it;
it was found in the Windows driver (see [docs/PROTOCOL.md](docs/PROTOCOL.md)). GNOME's own slider
only controls the laptop panel, so racer-usb-display adds its own:

- **Quick settings:** the "USB Screens" slider sets both screens; its menu (the arrow) has a
  slider per screen, labelled left/right by your layout. It comes with the package as the
  GNOME 50 extension `racer-brightness@racer-usb-display`. Turn it on once, then log out and
  back in (GNOME on Wayland only picks up newly installed extensions at login):

  ```bash
  gnome-extensions enable racer-brightness@racer-usb-display
  ```

- **Command line**, no sudo needed:

  ```bash
  racerctl brightness            # each screen's port, connector and brightness
  racerctl brightness 40         # all screens to 40 %
  racerctl brightness 1-11.1 70  # one screen
  ```

The physical buttons keep working, and both always show the screen's current value.

Both talk to `racerd` through `/run/racerd/control` (one text command per connection:
`list`, or `set <port|all> <0-100>`). `racerd` also answers standard DDC/CI brightness
(VCP 0x10) on each screen's I2C bus, so tools that send DDC/CI directly work too. `ddcutil` (and
desktops built on it, such as KDE) currently won't: it rejects evdi's I2C buses during its own
detection, before any DDC/CI is sent.

## Troubleshooting

```bash
systemctl status racerd
journalctl -u racerd -f          # live log: screens connecting, powering on/off, errors
lsusb -d 34c7:2114               # are the screens seen on USB?
python3 tools/probe.py           # read status and EDID from each screen (read-only)
```

- **Screen detected but black:** check that it is enabled in Settings → Displays and save the
  layout once (Apply, then Keep Changes). Without a saved layout, GNOME may leave new screens off
  after they reconnect.
- **A screen stays dark after a restart or replug until you move the mouse onto it:** evdi
  tells racerd a screen's mode only at the desktop's next frame for that screen, and GNOME
  doesn't redraw a screen where nothing changed. The bundled GNOME extension (see Brightness)
  notices a screen in this state and makes GNOME redraw, so it comes on within a few seconds.
  `racerctl brightness` shows such a screen as `waiting`.
- **Two screens swapped places:** the screens report identical EDIDs, so the desktop tells them
  apart only by connector name (`DVI-I-1`, `DVI-I-2`). `racerd` keeps each USB port on the same
  evdi device, recorded in `/var/lib/racerd/ports` (`<usb port> evdi.N` per line). To swap them
  for good, swap the two device names in that file and `sudo systemctl restart racerd`.
- **`no evdi device available`:** the evdi module is not loaded: `sudo modprobe evdi`. On Secure
  Boot systems the DKMS module must be signed with an enrolled MOK key.
- **Night Light not applied:** `systemctl --user status racerd-nightlight` (it starts with
  each graphical login; right after installing, log out and back in once, or run
  `systemctl --user start racerd-nightlight`). `cat $XDG_RUNTIME_DIR/racerd-nightlight` shows
  the temperature racerd is told (6500 = off).
- Running `racerd` by hand for debugging: `sudo systemctl stop racerd && sudo build/racerd -v`.

## Layout

| Path | |
|---|---|
| `src/racerd.c` | the service: USB hotplug, evdi monitors, cursor, frame pacing, recovery |
| `src/racer_enc.c` | parallel tile encoder: double-buffer tracking, adaptive quality |
| `tools/` | `probe.py` (read-only check), `send_test.py` (colour bars), `racer_encoder.py` (reference encoder in Python) |
| `tests/` | `make test`: encoder self-checks, tiles decoded with libjpeg |
| `data/`, `packaging/` | systemd unit, udev rule, config, `.deb` metadata |
| `docs/PROTOCOL.md` | the USB protocol and everything learned about the screen |

## License

MIT, see [LICENSE](LICENSE). Not affiliated with Racer Tech; "RACERTECH" is used only to name the
hardware this driver supports.
