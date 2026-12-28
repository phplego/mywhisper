#!/bin/sh
set -eu
cd "$(dirname "$0")"
uid=${1:-${SUDO_UID:-}}
case "$uid" in ''|0|*[!0-9]*) echo "Usage: sudo ./install.sh USER_UID" >&2; exit 1;; esac
[ "$(id -u)" = 0 ] || { echo "Run this installer with sudo." >&2; exit 1; }
getent passwd "$uid" >/dev/null || { echo "Unknown user UID: $uid" >&2; exit 1; }
[ -x mywhisper-input-helper ] || { echo "Run make build first." >&2; exit 1; }
install -D -m 0755 mywhisper-input-helper /usr/local/libexec/mywhisper-input-helper
install -m 0644 mywhisper-input@.service /etc/systemd/system/mywhisper-input@.service
systemctl daemon-reload
systemctl enable "mywhisper-input@$uid.service"
systemctl restart "mywhisper-input@$uid.service"
systemctl is-active --quiet "mywhisper-input@$uid.service"
echo "Input helper installed. Run ./mywhisper-gtk as your ordinary user."
