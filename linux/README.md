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
| Bluetooth link to the radio       | Bluetooth (BlueZ) or **USB** link to the radio                   |
| Settings web page (`WebServer`)   | the same page, on port 8080                                      |

The privacy rule holds here too: `tools/privacy_check.py` passes, and nothing from your own radio is sent to
CoreScope or anywhere else.

## What you need
- A 64-bit Linux with a C++20 compiler. Tested on Raspberry Pi OS (Trixie) Lite on a Pi 4, and Ubuntu 24.04
  under WSL2 on Windows 11.
- Packages: `sudo apt install g++ make pkg-config libsdl2-dev libcurl4-openssl-dev libsystemd-dev`
  (`libsystemd-dev` is for Bluetooth. Without it MESHtop still builds and the USB link works; the build says
  so, and the radio status says "Bluetooth support wasn't built".)
- LVGL and ArduinoJson as PlatformIO downloads them for the panel build, in `.pio/libdeps/crowpanel7`. Run
  `pio pkg install -e crowpanel7` (or any panel build) once. On a Pi, it's simpler to run it on your PC and
  copy the `.pio/libdeps/crowpanel7` folder across.

## Build
From the project folder:

    make -C linux -j4

The program is `linux/build/meshtop`. A Pi 4 builds it in about 2½ minutes; later builds only redo what
changed.

### A sharper picture on a big screen
MESHtop draws an 800×480 picture and scales it to the window or screen, which looks blocky on a big monitor.
`SIZE` builds it for more pixels:

    make -C linux -j4 SIZE=1600x960

The map and lists get the extra room; text and buttons keep their size in pixels, so they look smaller.
- The smallest size is 800×480 and the largest 1792×1116. The build stops and says so if a size is too small, or
  so big that the map could need more tiles than it can hold.
- For a bigger screen, or to make the text larger, pick a smaller size of the same shape: it still fills the
  screen. For 1920×1080 that is `SIZE=1600x900` or `SIZE=1280x720`; for 1920×1200, `SIZE=1600x1000` or
  `SIZE=1280x800`.
- The size is fixed when MESHtop is built: resizing the window still scales the picture.
- Give `SIZE` each time you build. Without it the next build is 800×480 again.
- On a Raspberry Pi, build with `SIZE` and then run `install.sh` as below. On a Pi 4 with a 10" 1920×1200 screen,
  `SIZE=1280x800` is easy to read and runs smoothly.

## Run it on a desktop
    ./linux/build/meshtop

It opens an 800×480 window, or the `SIZE` it was built for (resizable; the picture scales). Click to touch.
Settings and saved data go in `~/.local/share/meshtop`. The settings page is at http://localhost:8080/

The log is printed (on a Pi, `journalctl -u meshtop` has it) and, as on the panel since 3.1.49, kept in the data
folder too: `logs/meshtop-log.txt`, up to 1 MB, then it becomes `meshtop-log-previous.txt` and a new one starts.
"Download the log" on the settings page fetches either. It is written every 5 seconds and once more when MESHtop
quits, so only a crash or a power cut leaves the last few seconds out of it; it isn't written with less than 20
MB free, and unticking "Keep a log on the SD card" stops it. The log's `[boot] started because:` line always says
"unknown" here (that is the panel's reset reason); the journal says why the service started.

## Raspberry Pi kiosk (starts at boot)
After building on the Pi:

    sudo sh linux/pi/install.sh

This sets MESHtop up as a service that starts at boot, full screen, and restarts itself if it ever stops:
- a `meshtop` system account that can use the screen, touch screen, USB radio and Bluetooth, and nothing else
- Bluetooth unblocked, if rfkill has it switched off (Raspberry Pi OS can come that way); it says so when it
  does. MESHtop itself only reads rfkill.
- the program in `/opt/meshtop`, settings and saved maps in `/var/lib/meshtop`
- `meshtop.service` (`systemctl status meshtop`, `journalctl -u meshtop` for the log)
- `/boot/firmware/meshtop.conf`, the few options a Pi needs, editable from any PC with the SD card in a
  reader: screen rotation, backlight, settings-page port, radio port. It's only written if it isn't there,
  so running `install.sh` again (after a rebuild, say) keeps your changes.

Raspberry Pi OS Lite is enough: with no desktop, MESHtop draws straight to the screen.

Undo: `sudo systemctl disable --now meshtop && sudo rm -r /opt/meshtop /etc/systemd/system/meshtop.service`

## Your radio: USB or Bluetooth
`MESHTOP_RADIO` chooses: `ble` for Bluetooth only, `serial` for USB only, or a `/dev/...` path for USB on that
port (as does a `/dev/...` path in the radio name setting). Any other value is ignored, and the log says so.
Without it, MESHtop uses:
1. Bluetooth, once a Bluetooth radio has been paired (until **Forget radio**);
2. otherwise a USB serial device, if it answers like a MeshCore radio within 10 s. One that doesn't (a GPS
   receiver, or a Bluetooth radio charging from the USB port), or can't be opened twice, 2 s apart, is hung
   up on and left alone until it is unplugged;
3. otherwise Bluetooth.

So a paired Bluetooth radio wins over a USB radio plugged in at the same time, unless USB is forced
(`MESHTOP_RADIO=serial`, `MESHTOP_RADIO=/dev/...`, or a `/dev/...` path in the radio name setting).

It chooses again whenever the link drops, and when a USB device is plugged in while it is looking for a
first Bluetooth radio. The log says which it chose and why (`[radio] using Bluetooth (no USB radio plugged in)`).

## Your radio, over USB
Plug in a MeshCore radio running **companion USB** firmware (not the Bluetooth or repeater firmware) and turn
the radio on in MESHtop's settings, as on the panel. It's found by itself: the first of
`/dev/serial/by-id/*`, `/dev/ttyACM*`, `/dev/ttyUSB*` that answers (see above). To pick one yourself, use
`MESHTOP_RADIO=/dev/ttyUSB0` (in `meshtop.conf` on a Pi), or type the `/dev/...` path in the radio name
setting. Unplugging and plugging back in is handled.

On a desktop, your account must be in the `dialout` group to open it (`sudo usermod -aG dialout $USER`, then
log in again). The Pi installer does this for its `meshtop` account.

Tested with a Heltec V3 (CP2102) on a Pi 4: it connects, syncs and shows your contacts.

## Your radio, over Bluetooth
As on the panel: the radio runs MeshCore **companion BLE** firmware (not the USB or repeater firmware) and
must be disconnected from the phone app, because it takes one connection at a time. Turn the radio on in
MESHtop's settings. MESHtop looks for a radio offering MeshCore's service or named "MeshCore...", takes the
strongest, and pairs with the PIN from the settings (0 means MeshCore's default, 123456). To pick one radio
out of several, type part of its name in the radio name setting.

The first pairing trusts whichever matching radio has the strongest signal, and it hands that radio the
PIN. So before pairing, put something only your radio's name has in the radio name setting: its node
name, or the hex digits at the end of the name if it shows part of its Bluetooth address there. And pair
where you trust what's around you: a Seeed T1000-E, at least, pairs the old way (LE legacy pairing, which
the radio chooses, not the computer), where a device listening in can work the PIN out.

Once paired, MESHtop remembers that radio and connects to it alone, even when another MeshCore radio is
closer. **Forget radio** on the settings page clears it, and removes the pairing from the computer, so the
next scan can pick a different one.

MESHtop never pairs a paired radio again by itself. If the radio stops accepting this computer's pairing
(it was reset or reflashed, or something else is using its address), it keeps trying to connect without
pairing, and the status says: *"... no longer accepts this panel's pairing (was it reset or reflashed?).
Tap Forget radio to pair it again (or Change PIN, if the radio's PIN changed)."*

- **Forget radio** is the way to pair it again: the next radio found is paired as a first pairing (see
  above about where to do that).
- **Change PIN**, to a PIN other than the one set, lets it pair the same radio once more, once, within 10
  minutes; unused by then, it lapses (the log says so). It is for a radio whose PIN was changed. A new PIN
  typed while MESHtop is using a USB radio doesn't count.
- Re-typing the PIN that is already set is not a change and doesn't pair anything: use Forget radio.

On a Raspberry Pi:
- Bluetooth must be on: no `dtoverlay=disable-bt` in `/boot/firmware/config.txt`, and the `bluetooth`
  service running (`systemctl status bluetooth`).
- If rfkill has Bluetooth switched off, the radio status says so: *"Bluetooth is turned off on this computer
  (rfkill soft block). Run: sudo rfkill unblock bluetooth"*. `install.sh` does that for you. MESHtop
  carries on by itself once it is unblocked.
- The installer puts the `meshtop` account in the `bluetooth` group, for systems that limit Bluetooth to it.
- Tried on a Raspberry Pi 3 (Raspberry Pi OS Trixie, BlueZ 5.82) with a Seeed T1000-E: it paired and
  connected in about 3 s, and after Forget radio it paired the radio again correctly. Change PIN hasn't
  been tried on hardware yet.
- A T1000-E running companion BLE firmware also appears as a USB serial port while it is plugged in
  (`/dev/ttyACM0`, `/dev/serial/by-id/usb-Seeed_Studio_T1000-E-BOOT_...-if00`), but sends no MeshCore
  frames over it. An earlier version of this port took that port after a Bluetooth drop and stayed on
  "Connected, syncing"; now a found port must answer within 10 s, and a paired Bluetooth radio comes first.

MESHtop closes the Bluetooth link when it stops (`systemctl stop` or `restart`, closing the window, Ctrl+Q,
Reset Wi-Fi), within 4 s: BlueZ would keep it up otherwise, and a radio still connected can't be found by the
next start. A link left behind anyway (MESHtop killed, a crash) is closed when MESHtop next looks for the
radio. A link that another program on the computer is using (a second MESHtop, say) is left alone: the status
says *"Your radio ... is connected to another program on this computer. Close that program to use it here, or
tap Forget radio to use a different radio."*, and MESHtop takes the radio once that program lets go of it.
Forget radio removes the radio from the computer's Bluetooth, which ends that program's link too.

Its log lines start with `[ble]`. The PIN and the contents of your messages are never logged.

## Options
Environment variables, all optional:

| Variable              | What it does                                                               |
|-----------------------|----------------------------------------------------------------------------|
| `MESHTOP_DATA`        | the data folder (default `~/.local/share/meshtop`; the Pi service uses `/var/lib/meshtop`) |
| `MESHTOP_PORT`        | the settings page's port (default 8080)                                    |
| `MESHTOP_RADIO`       | `ble` or `serial` to choose the link, or the radio's `/dev/...` serial port; anything else is ignored |
| `MESHTOP_ROTATE`      | 0, 90, 180 or 270: for a screen mounted sideways or upside down           |
| `MESHTOP_BACKLIGHT`   | a `/sys/class/backlight/...` folder to dim; with none, the picture is darkened instead |
| `MESHTOP_WINDOW`      | 1 for a window, 0 for full screen (default: a window if there's a desktop) |
| `MESHTOP_SIZE`        | the window's starting size, e.g. `1600x960`: the picture is scaled to it (to draw more pixels, build with `SIZE`) |
| `SDL_VIDEODRIVER`     | SDL's own: the Pi service sets `kmsdrm`                                   |

For testing: `MESHTOP_SCREENSHOT=<seconds>:<file>` saves the screen once, and `MESHTOP_TAP=<seconds>:<x>,<y>`
taps a screen pixel (checks the touch mapping on a rotated screen).

## Tests
The radio link's tests run the real link code against a stand-in for BlueZ on a private D-Bus, so they need
no Bluetooth adapter and don't touch the computer's own Bluetooth:

    sudo apt install dbus-daemon python3-dbus python3-gi
    make -C linux ble-test

They cover pairing (right and wrong PIN), staying with the paired radio, refusing pairing requests for anything
else, the PIN never appearing in the output, the radio or BlueZ going away and coming back, both ways BlueZ
can carry frames, oversized and empty frames, Forget radio, switching the radio off, closing the link when
MESHtop stops (and BlueZ slow to answer), a link BlueZ kept from before MESHtop started, a link another
program is using (left alone until it lets go, closed if it dies), the adapter coming and
going, weeks of uptime (the millisecond clock wrapping), choosing USB or Bluetooth (with pretend USB radios
that answer, stay silent or can't be opened), a radio that refuses our pairing (never paired again without
Forget radio or a new PIN; a new PIN's go-ahead running out, or given while on USB), what to do staying on
screen through a BlueZ restart, the adapter being switched off, BlueZ refusing calls, and rfkill.
`make -C linux ble-test` fails if any of them does, or if a test leaves a process or a folder behind.

`make -C linux board-test` checks the board name the start-up line, the Status page and the settings page
show: the device tree's model (a Pi's), or "Linux" on a computer without one.

## Not done yet
- Change PIN (pairing again with a new PIN) and USB detection with real hardware.
- A ready-made Raspberry Pi SD card image.

## Files
- `main_linux.cpp`: runs `src/main.cpp` and provides what the Arduino core did (time, log, data folder)
- `board_linux.cpp`: screen, touch, backlight and rotation (SDL2)
- `board_name.cpp`: the board's name (`src/app/board_name.h`): the device tree's model, else "Linux"
- `net_linux.cpp`: the network side of `src/device/net.cpp`: CoreScope downloads and live feed, map tiles
- `ble_linux.cpp`: the radio link the UI sees: USB or Bluetooth, and the queues between it and the UI
- `radio_serial.cpp`: the USB link; `radio_ble.cpp`: the Bluetooth link (BlueZ over D-Bus, with sd-bus)
- `test/`: the radio link's tests (`run_ble_tests.py`, the stand-in BlueZ `fake_bluez.py`, `ble_harness.cpp`),
  and the board name's (`board_name_test.cpp`)
- `compat/`: stand-ins for the ESP32/Arduino headers `src/` includes (`Preferences`, `WebServer`, ...)
- `pi/`: the Raspberry Pi service, its launcher, `meshtop.conf` and the installer
