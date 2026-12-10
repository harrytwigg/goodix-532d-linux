#!/bin/sh
# KDE Plasma 6 lock screen tweaks for fingerprint unlock:
#  1. /etc/pam.d/kde (password) without pam_fprintd, so it doesn't fight Plasma's
#     separate 'kde-fingerprint' service for the reader ("device busy").
#  2. /etc/pam.d/kde-fingerprint: 10 tries and 5 min per attempt (stock: 3, 30 s).
#  3. Patch LockScreenUi.qml so fingerprint listening starts as soon as the lock
#     screen appears (stock Plasma only starts it after a key press / mouse move)
#     and restarts after a timeout. A Plasma update may undo this: re-run.
#
#   sudo sh system/kde-lockscreen.sh          apply (safe to re-run)
#   sudo sh system/kde-lockscreen.sh --undo   restore stock behaviour
set -e
QML=/usr/share/plasma/shells/org.kde.plasma.desktop/contents/lockscreen/LockScreenUi.qml
STATE=/var/lib/goodix532d
MARK="managed by goodix532d"

[ "$(id -u)" = 0 ] || { echo "run with sudo"; exit 1; }

vendor_pam() {  # stock file for service $1 (Ubuntu ships these in /usr/lib/pam.d)
    for d in /usr/lib/pam.d /usr/share/pam.d; do
        [ -f "$d/$1" ] && { echo "$d/$1"; return 0; }
    done
    return 1
}

if [ "$1" = "--undo" ]; then
    for s in kde kde-fingerprint; do
        if grep -qs "$MARK" /etc/pam.d/$s; then
            rm -f /etc/pam.d/$s
            [ -f "$STATE/pam.d-$s.orig" ] && mv "$STATE/pam.d-$s.orig" /etc/pam.d/$s
        fi
    done
    if grep -qs goodix532d "$QML" && [ -f "$STATE/LockScreenUi.qml.orig" ]; then
        cp "$STATE/LockScreenUi.qml.orig" "$QML"
    fi
    echo "KDE lock screen restored."
    exit 0
fi

[ -f "$QML" ] || { echo "Plasma 6 lock screen not found ($QML) - skipping."; exit 0; }
mkdir -p "$STATE"

write_pam() {  # write_pam <service> <source> : keep any pre-existing /etc copy
    if [ -f /etc/pam.d/$1 ] && ! grep -qs "$MARK" /etc/pam.d/$1; then
        cp /etc/pam.d/$1 "$STATE/pam.d-$1.orig"
    fi
    { echo "# $MARK (sudo sh system/kde-lockscreen.sh --undo to remove)"; cat; } > /etc/pam.d/$1.tmp
    mv /etc/pam.d/$1.tmp /etc/pam.d/$1
}

# 1. password-only kde service
if [ -f "$STATE/pam.d-kde.orig" ]; then
    SRC="$STATE/pam.d-kde.orig"                  # admin's own earlier copy
elif [ -f /etc/pam.d/kde ] && ! grep -qs "$MARK" /etc/pam.d/kde; then
    SRC=/etc/pam.d/kde
else
    SRC=$(vendor_pam kde) || SRC=/dev/null
fi
if grep -q '^@include common-auth' "$SRC"; then
    sed 's/^@include common-auth$/auth\t[success=1 default=ignore]\tpam_unix.so nullok try_first_pass\nauth\trequisite\t\t\tpam_deny.so\nauth\trequired\t\t\tpam_permit.so/' "$SRC" | write_pam kde
else
    echo "note: $SRC has no '@include common-auth'; left kde service alone"
fi

# 2. more patient fingerprint service
if SRC=$(vendor_pam kde-fingerprint); then
    sed 's/^\(auth[[:space:]]\+required[[:space:]]\+pam_fprintd\.so\)[^#]*$/\1 max-tries=10 timeout=300/' "$SRC" | write_pam kde-fingerprint
fi

# 3. start listening immediately
if grep -q goodix532d "$QML"; then
    echo "Lock screen QML already patched."
else
    cp "$QML" "$STATE/LockScreenUi.qml.orig"
    python3 -I - "$QML" <<'PY'
import sys
p = sys.argv[1]; s = open(p).read()
def rep(a, b):
    global s
    if s.count(a) != 1:
        sys.exit("LockScreenUi.qml has changed in this Plasma version; not patching")
    s = s.replace(a, b)
rep("""            if (kind != 0) { // if this is coming from the noninteractive authenticators
                return;""", """            if (kind != 0) { // if this is coming from the noninteractive authenticators
                fingerprintRestartTimer.restart(); // goodix532d: keep listening
                return;""")
rep("""        Component.onCompleted: launchAnimation.start();""",
"""        Component.onCompleted: {
            launchAnimation.start();
            authenticator.startAuthenticating(); // goodix532d: fingerprint from the clock screen
        }
        Timer { // goodix532d: restart fingerprint listening after a timeout / failure
            id: fingerprintRestartTimer
            interval: 1500
            onTriggered: authenticator.startAuthenticating();
        }""")
open(p, "w").write(s)
PY
fi
echo "KDE lock screen: done."
