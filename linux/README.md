# MESHtop on Linux and Raspberry Pi

The same MESHtop, running on a Linux computer instead of the CrowPanel: in a window on a desktop, or full
screen on a Raspberry Pi with an HDMI or DSI screen (touch works). It's a build target, not a fork: it
compiles the panel's own `src/` code unchanged (`setup()`, `loop()`, the screens, CoreScope, the
companion-radio protocol) and swaps in Linux versions of the few parts that touch the ESP32. Nothing outside
this folder is changed.

| Panel (ESP32)                     | Linux (this folder)                                              |
|-----------------------------------|------------------------------------------------------------------|
| RGB screen + touch controller     | SDL2 window, or full screen on the Pi's KMS/DRM (no desktop needed) |
| Wi-Fi + HTTPS + WebSocket         | the computer's network, libcurl, a small WebSocket client          |
| SD card (`/scopething`)           | a data folder (see below)                                        |
| NVS settings (`Preferences`)      | a settings file in the data folder, same keys                    |
| Bluetooth link to the radio       | **USB** link to the radio (Bluetooth: not yet)                   |
| Settings web page (`WebServer`)   | the same page, on port 8080                                      |

The privacy rule holds here too: `tools/privacy_check.py` passes, and nothing from your own radio is sent to
CoreScope or anywhere else.

## What you need
- A 64-bit Linux with a C++20 compiler. Tested on Raspberry Pi OS (Trixie) Lite on a Pi 4, and Ubuntu 24.04
  under WSL2 on Windows 11.
- Packages: `sudo apt install g++ make pkg-config libsdl2-dev libcurl4-openssl-dev`
- LVGL and ArduinoJson as PlatformIO downloads them for the panel build, in `.pio/libdeps/crowpanel7`. Run
  `pio pkg install -e crowpanel7` (or any panel build) once. On a Pi, it's simpler to run it on your PC and
  copy the `.pio/libdeps/crowpanel7` folder across.

## Build
From the project folder:

    make -C linux -j4

The program is `linux/build/meshtop`. A Pi 4 builds it in about 2½ minutes; later builds only redo what
changed.

## Run it on a desktop
    ./linux/build/meshtop

It opens an 800×480 window (resizable; the picture scales). Click to touch. Settings and saved data go in
`~/.local/share/meshtop`. The settings page is at http://localhost:8080/

## Raspberry Pi kiosk (starts at boot)
After building on the Pi:

    sudo sh linux/pi/install.sh

This sets MESHtop up as a service that starts at boot, full screen, and restarts itself if it ever stops:
- a `meshtop` system account that can use the screen, touch screen and USB radio, and nothing else
- the program in `/opt/meshtop`, settings and saved maps in `/var/lib/meshtop`
- `meshtop.service` (`systemctl status meshtop`, `journalctl -u meshtop` for the log)
- `/boot/firmware/meshtop.conf`, the few options a Pi needs, editable from any PC with the SD card in a
  reader: screen rotation, backlight, settings-page port, radio port. It's only written if it isn't there,
  so running `install.sh` again (after a rebuild, say) keeps your changes.

Raspberry Pi OS Lite is enough: with no desktop, MESHtop draws straight to the screen.

Undo: `sudo systemctl disable --now meshtop && sudo rm -r /opt/meshtop /etc/systemd/system/meshtop.service`

## Your radio, over USB
Plug in a MeshCore radio running **companion USB** firmware (not the Bluetooth or repeater firmware) and turn
the radio on in MESHtop's settings, as on the panel. It's found by itself: the first of
`/dev/serial/by-id/*`, `/dev/ttyACM*`, `/dev/ttyUSB*`. With more than one USB serial device, pick it with
`MESHTOP_RADIO=/dev/ttyUSB0` (in `meshtop.conf` on a Pi), or type the `/dev/...` path in the radio name
setting. Unplugging and plugging back in is handled.

On a desktop, your account must be in the `dialout` group to open it (`sudo usermod -aG dialout $USER`, then
log in again). The Pi installer does this for its `meshtop` account.

Tested with a Heltec V3 (CP2102) on a Pi 4: it connects, syncs and shows your contacts.

## Options
Environment variables, all optional:

| Variable              | What it does                                                               |
|-----------------------|----------------------------------------------------------------------------|
| `MESHTOP_DATA`        | the data folder (default `~/.local/share/meshtop`; the Pi service uses `/var/lib/meshtop`) |
| `MESHTOP_PORT`        | the settings page's port (default 8080)                                    |
| `MESHTOP_RADIO`       | the radio's serial port, when there's more than one                         |
| `MESHTOP_ROTATE`      | 0, 90, 180 or 270: for a screen mounted sideways or upside down           |
| `MESHTOP_BACKLIGHT`   | a `/sys/class/backlight/...` folder to dim; with none, the picture is darkened instead |
| `MESHTOP_WINDOW`      | 1 for a window, 0 for full screen (default: a window if there's a desktop) |
| `MESHTOP_SIZE`        | the window's starting size, e.g. `1600x960`                               |
| `SDL_VIDEODRIVER`     | SDL's own: the Pi service sets `kmsdrm`                                   |

For testing: `MESHTOP_SCREENSHOT=<seconds>:<file>` saves the screen once, and `MESHTOP_TAP=<seconds>:<x>,<y>`
taps a screen pixel (checks the touch mapping on a rotated screen).

## Not done yet
- Bluetooth link to the radio (BlueZ). The USB link is written so Bluetooth can feed the same events.
- A ready-made Raspberry Pi SD card image.
- CARTO's map tiles the 3.1.38 to 3.1.40 way: on Linux a CARTO tile saved earlier still comes first and
  other saved tiles fill in as before (no stand-ins swapped later), and the day map is always OpenStreetMap.

## Files
- `main_linux.cpp`: runs `src/main.cpp` and provides what the Arduino core did (time, log, data folder)
- `board_linux.cpp`: screen, touch, backlight and rotation (SDL2)
- `net_linux.cpp`: the network side of `src/device/net.cpp`: CoreScope downloads and live feed, map tiles
- `ble_linux.cpp`: the radio link (USB for now)
- `compat/`: stand-ins for the ESP32/Arduino headers `src/` includes (`Preferences`, `WebServer`, ...)
- `pi/`: the Raspberry Pi service, its launcher, `meshtop.conf` and the installer
