#!/bin/sh
# Undo system/install.sh.   sudo sh system/uninstall.sh [--keep-prints]
set -e
cd "$(dirname "$0")/.."
[ "$(id -u)" = 0 ] || { echo "run with sudo"; exit 1; }

sh system/kde-lockscreen.sh --undo || true
if command -v pam-auth-update >/dev/null; then
    DEBIAN_FRONTEND=noninteractive pam-auth-update --disable goodix532d-fprintd </dev/null || true
fi
rm -f /usr/share/pam-configs/goodix532d-fprintd
rm -f /etc/udev/rules.d/70-goodix-532d.rules
make -C driver uninstall || rm -f /usr/lib/*/libfprint-2/tod-1/libfprint-tod-goodix-532d.so
[ "$1" = "--keep-prints" ] || rm -rf /var/lib/fprint/*/goodix532d
systemctl try-restart fprintd.service || true
echo "Uninstalled. (Original common-auth copy, if any: /var/lib/goodix532d/common-auth.orig)"
