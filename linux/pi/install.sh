#!/bin/sh
# Installs MESHtop on a Raspberry Pi as a kiosk that starts at boot. Build it first, then run from the
# project root:
#     make -C linux -j4
#     sudo sh linux/pi/install.sh
#
# What it does (safe to run again, e.g. after rebuilding):
#   - a "meshtop" system account, with the screen and touch screen and nothing else
#   - Bluetooth unblocked, if rfkill had it switched off (MESHtop itself only reads rfkill)
#   - /opt/meshtop/meshtop and /opt/meshtop/meshtop-launch
#   - /etc/systemd/system/meshtop.service, enabled and (re)started
#   - /boot/firmware/meshtop.conf, only if there isn't one already (yours is never overwritten)
# Undo:  sudo systemctl disable --now meshtop && sudo rm -r /opt/meshtop /etc/systemd/system/meshtop.service
#        (settings and saved maps are in /var/lib/meshtop; the account is "meshtop")
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
BIN="$HERE/../build/meshtop"

[ "$(id -u)" -eq 0 ] || { echo "run it with sudo"; exit 1; }
[ -x "$BIN" ] || { echo "no $BIN: build it first (make -C linux -j4)"; exit 1; }

# The account: no login, no home of its own (its data folder is /var/lib/meshtop).
if ! id meshtop >/dev/null 2>&1; then
  useradd --system --no-create-home --home-dir /var/lib/meshtop --shell /usr/sbin/nologin meshtop
  echo "created the meshtop account"
fi
# video + render: the screen and the GPU; input: the touch screen; dialout: a USB radio; bluetooth: a
# Bluetooth radio, where BlueZ is limited to that group. A system missing one still starts (the service
# takes the account's groups as they are), but say so.
for g in video render input dialout bluetooth; do
  if getent group "$g" >/dev/null; then
    usermod -aG "$g" meshtop
  else
    echo "warning: no \"$g\" group on this system: the screen, touch screen, USB radio or Bluetooth may not work"
  fi
done

# Bluetooth that rfkill switched off (Raspberry Pi OS can come that way) can't be switched on by BlueZ,
# and MESHtop only reads rfkill, so unblock it here. A hardware switch can only be undone by hand.
for r in /sys/class/rfkill/rfkill*; do
  [ -r "$r/type" ] && [ "$(cat "$r/type")" = bluetooth ] || continue
  if [ "$(cat "$r/soft")" = 1 ]; then
    if command -v rfkill >/dev/null 2>&1; then
      rfkill unblock bluetooth || echo "warning: rfkill couldn't unblock Bluetooth"
    else
      echo 0 >"$r/soft" || echo "warning: couldn't unblock Bluetooth ($r)"
    fi
    if [ "$(cat "$r/soft")" = 0 ]; then echo "Bluetooth was turned off (rfkill soft block): unblocked it"; fi
  fi
  if [ "$(cat "$r/hard")" = 1 ]; then echo "warning: Bluetooth is blocked by a hardware switch (rfkill hard block)"; fi
done

install -d -m 755 /opt/meshtop
install -m 755 "$BIN" /opt/meshtop/meshtop
install -m 755 "$HERE/meshtop-launch" /opt/meshtop/meshtop-launch
install -m 644 "$HERE/meshtop.service" /etc/systemd/system/meshtop.service

CONF=/boot/firmware/meshtop.conf
if [ -d /boot/firmware ] && [ ! -e "$CONF" ]; then
  install -m 644 "$HERE/meshtop.conf" "$CONF"
  echo "wrote $CONF (edit it to rotate the picture)"
fi

systemctl daemon-reload
systemctl enable meshtop.service
systemctl restart meshtop.service
sleep 3
systemctl --no-pager --lines=0 status meshtop.service || true
echo "installed. Logs: journalctl -u meshtop -f"
