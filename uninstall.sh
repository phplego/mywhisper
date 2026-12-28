#!/bin/sh
set -eu
uid=${1:-${SUDO_UID:-}}
case "$uid" in ''|0|*[!0-9]*) echo "Usage: sudo ./uninstall.sh USER_UID" >&2; exit 1;; esac
[ "$(id -u)" = 0 ] || { echo "Run this uninstaller with sudo." >&2; exit 1; }
if [ -f /etc/systemd/system/mywhisper-input@.service ]; then
    systemctl disable --now "mywhisper-input@$uid.service"
fi
pattern='mywhisper-input@*.service'
enabled=$(systemctl list-unit-files "$pattern" --state=enabled,enabled-runtime --no-legend)
running=$(systemctl list-units "$pattern" --state=active,activating,reloading,deactivating --no-legend)
if [ -n "$enabled$running" ]; then
    echo "Another helper is enabled or running; shared files retained."
else
    rm -f /etc/systemd/system/mywhisper-input@.service /usr/local/libexec/mywhisper-input-helper
    systemctl daemon-reload
fi
echo "Input helper removed for UID $uid. Application files, settings and Launch at login are unchanged."
