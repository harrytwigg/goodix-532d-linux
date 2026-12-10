#!/bin/sh
# Install the goodix532d driver and turn on fingerprint login (Ubuntu/Debian).
#
#   sudo sh system/install.sh                  driver + PAM (sudo, login) + KDE lock screen
#   sudo sh system/install.sh --driver-only    just the driver (enrol/test, no login changes)
#   sudo sh system/install.sh --no-kde         skip the KDE lock screen tweaks
#
# Build the driver first:  make -C driver
# Undo everything:         sudo sh system/uninstall.sh
set -e
cd "$(dirname "$0")/.."
[ "$(id -u)" = 0 ] || { echo "run with sudo"; exit 1; }

DRIVER_ONLY=0; KDE=1
for a in "$@"; do
    case "$a" in
        --driver-only) DRIVER_ONLY=1 ;;
        --no-kde) KDE=0 ;;
        *) echo "unknown option $a"; exit 1 ;;
    esac
done

[ -f driver/libfprint-tod-goodix-532d.so ] || { echo "build first: make -C driver"; exit 1; }

echo "== driver"
make -C driver install
install -m 0644 system/70-goodix-532d.rules /etc/udev/rules.d/70-goodix-532d.rules
udevadm control --reload-rules && udevadm trigger --subsystem-match=usb --attr-match=idVendor=27c6 || true

[ "$DRIVER_ONLY" = 1 ] && { echo "Driver installed. Enrol with: fprintd-enroll"; exit 0; }

echo "== PAM (sudo, login screen, other services using common-auth)"
if [ -d /usr/share/pam-configs ] && command -v pam-auth-update >/dev/null; then
    mkdir -p /var/lib/goodix532d
    [ -f /var/lib/goodix532d/common-auth.orig ] || cp /etc/pam.d/common-auth /var/lib/goodix532d/common-auth.orig
    install -m 0644 system/pam-configs/goodix532d-fprintd /usr/share/pam-configs/goodix532d-fprintd
    DEBIAN_FRONTEND=noninteractive pam-auth-update --disable fprintd </dev/null || true
    DEBIAN_FRONTEND=noninteractive pam-auth-update --enable goodix532d-fprintd </dev/null
    grep -n pam_fprintd /etc/pam.d/common-auth
else
    echo "pam-auth-update not found (not Debian/Ubuntu?) - see README for manual PAM setup"
fi

if [ "$KDE" = 1 ]; then
    echo "== KDE lock screen"
    sh system/kde-lockscreen.sh
fi

echo
echo "Done. Enrol a finger:  fprintd-enroll -f right-index-finger   (or KDE System Settings > Users)"
echo "Keep a terminal with 'sudo -i' open until you have tested sudo and the lock screen."
