# Goodix 27c6:532d fingerprint reader on Linux

An open-source [libfprint](https://fprint.freedesktop.org/) driver for the
**Goodix 27c6:532d** fingerprint reader (53xd family, GF5298 / GM168SEC), as
found in the **Dell XPS 13 9310 2-in-1**. With it, fprintd can use the reader for
login, the lock screen and `sudo`.

It is built as a libfprint **TOD** ("Touch OEM Drivers") module, so it plugs into
the libfprint that Ubuntu already ships. It doesn't replace any system package.

> **Unofficial and experimental.** Not affiliated with Goodix or Dell. Before you
> start, read [Before you start](#before-you-start): setting up the reader
> **permanently replaces its pairing key, so Windows Hello fingerprint will stop
> working** on that laptop.

Tested on: Dell XPS 13 9310 2-in-1, Ubuntu 26.04, KDE Plasma 6.6 (Wayland),
libfprint 1.95.1+tod1, fprintd 1.94.5, firmware `GF5298_GM168SEC_APP_13016`.

## Contents

- [What's here](#whats-here)
- [Before you start](#before-you-start)
- [Setup](#setup)
  1. [Install build dependencies](#1-install-build-dependencies)
  2. [Check the reader (read-only)](#2-check-the-reader-read-only)
  3. [Re-key the reader (one-time, irreversible)](#3-re-key-the-reader-one-time-irreversible)
  4. [Build and test the driver](#4-build-and-test-the-driver)
  5. [Install and enable fingerprint login](#5-install-and-enable-fingerprint-login)
  6. [Enrol your fingers](#6-enrol-your-fingers)
- [What the installer changes (manual setup)](#what-the-installer-changes-manual-setup)
- [The GUI tester](#the-gui-tester)
- [Tuning](#tuning)
- [Troubleshooting](#troubleshooting)
- [How it works](#how-it-works)
- [Security notes](#security-notes)
- [Uninstall](#uninstall)
- [Credits and licence](#credits-and-licence)

## What's here

| Path | What it is |
|---|---|
| `driver/` | The libfprint-tod driver (`goodix532d.c`) and the bundled **sigfm** matcher (SIFT-based, from libfprint-sigfm). `make` builds `libfprint-tod-goodix-532d.so`. |
| `gui/` | A Qt tester: live fingerprint image, **finger coverage map while enrolling**, enrol / verify / identify, adjustable match threshold. |
| `provision/` | One-time re-keying of the reader (uses goodix-fp-dump), plus a read-only probe. |
| `system/` | `install.sh` / `uninstall.sh`, the PAM profile for Ubuntu, a udev rule, and the KDE lock screen tweaks. |
| `tools/` | `fptest.py` (command-line enrol/verify) and `import-gui-print.py` (copy a GUI-enrolled finger into fprintd). |

Compared with the earlier community work on 53xd readers, this adds:

- **A working libfprint driver for 532d** with on-device-style matching (sigfm) that suits the tiny
  3 × 4 mm sensor; the default NBIS matcher finds almost no minutiae on it.
- **Per-chip calibration** read from the chip's OTP memory, and a finger-detect
  baseline measured live before every scan, instead of hard-coded values
  that over-expose images and trigger false touches on some units.
- **Background-frame subtraction** to remove the sensor's fixed-pattern grid noise.
- **Tolerance for a missing ACK** that this chip sometimes skips.
- **Fast feedback**: each touch is reported as soon as the image is taken;
  waiting for the finger to lift happens at the start of the next scan.
- **The GUI tester** with a Windows-style coverage map of the finger.
- **Ubuntu PAM profile** with sensible retry limits, and **KDE Plasma 6 lock
  screen fixes**: unlock by touching the sensor straight from the clock screen.

## Before you start

- **Re-keying is permanent.** The reader ships paired with Windows using a
  secret key. Linux can't talk to it until the key is replaced with the
  open-source (all-zero) key. That means erasing and re-flashing the reader's firmware.
  Afterwards **Windows Hello fingerprint stops working** on this machine. There
  is no way back to the original key.
- **Flashing carries some risk.** The script stops at the first unexpected state
  and never touches the reader's bootloader, so a failed flash can be retried. Still:
  only proceed if you accept the risk of losing the reader.
- **Keep your password.** Fingerprint is added *in front of* the password, and
  the password always works as a fallback. Keep a root shell open while you test.
- Only USB ID **27c6:532d** has been tested. Check yours with `lsusb | grep 27c6`.

## Setup

Clone this repo, and next to it goodix-fp-dump (needed only for step 3):

```sh
git clone https://github.com/harrytwigg/goodix-532d-linux.git
git clone --recurse-submodules https://github.com/goodix-fp-linux-dev/goodix-fp-dump.git
cd goodix-532d-linux
```

### 1. Install build dependencies

Ubuntu / Debian:

```sh
sudo apt install build-essential pkg-config libfprint-2-tod-dev libgusb-dev \
                 libssl-dev libopencv-dev fprintd libpam-fprintd
# for the GUI tester and tools:
sudo apt install python3-gi gir1.2-fprint-2.0 python3-pyqt6 python3-opencv
```

`libfprint-2-tod-dev` pulls in `libfprint-2-tod1`, Ubuntu's TOD-enabled
libfprint, which loads extra drivers from
`/usr/lib/x86_64-linux-gnu/libfprint-2/tod-1/`.

For provisioning (step 3) you need a Python environment with goodix-fp-dump's
requirements (`spidev` isn't needed for USB readers):

```sh
python3 -m venv ~/goodix-venv
~/goodix-venv/bin/pip install pyusb crcmod python-periphery pycryptodome crccheck
```

Let your user open the reader without root (also needed by the GUI):

```sh
sudo install -m 0644 system/70-goodix-532d.rules /etc/udev/rules.d/
sudo udevadm control --reload-rules && sudo udevadm trigger
```

### 2. Check the reader (read-only)

```sh
~/goodix-venv/bin/python provision/probe_532d.py
```

This sends only read commands (a guard blocks anything else) and prints the
firmware version, whether the open-source key is already installed, and the
OTP calibration data. Expect firmware `GF5298_GM168SEC_APP_13016`. If the
script reports `matches open-source (all-zero) key: True`, skip step 3.

### 3. Re-key the reader (one-time, irreversible)

**Read [Before you start](#before-you-start) first.**

```sh
~/goodix-venv/bin/python provision/reprovision_532d.py
```

Set `GOODIX_FP_DUMP=/path/to/goodix-fp-dump` if it isn't next to this repo.
The script:

1. checks the firmware file and the reader's current state
2. erases the application firmware (the bootloader stays)
3. confirms the reader is in its bootloader (`MILAN_GM168SEC_IAP_10007`)
4. writes the open-source key and verifies it
5. flashes the same firmware back (about 95 chunks) and verifies firmware and key

It stops at the first unexpected state. If flashing fails, the reader stays
in bootloader mode, where re-running the script can flash it again.

### 4. Build and test the driver

```sh
make -C driver
sudo systemctl stop fprintd          # it must not hold the reader
python3 tools/fptest.py capture      # touch the sensor
python3 tools/fptest.py enroll       # 25 touches, moving slightly each time
python3 tools/fptest.py verify
```

Or use the [GUI tester](#the-gui-tester): `python3 gui/goodix532d_gui.py`.
Both use the freshly built driver in `driver/` without installing it.

### 5. Install and enable fingerprint login

```sh
sudo sh system/install.sh                 # driver + sudo/login PAM + KDE lock screen
# or: sudo sh system/install.sh --driver-only   (no login changes)
#     sudo sh system/install.sh --no-kde        (skip the KDE lock screen tweaks)
```

Keep a `sudo -i` shell open until you've tested `sudo` and the lock screen.
[What the installer changes](#what-the-installer-changes-manual-setup)
describes each step, if you prefer to do it by hand.

### 6. Enrol your fingers

Any of:

- **KDE**: System Settings → Users → Configure Fingerprint Authentication
- **Terminal**: `fprintd-enroll -f right-index-finger` (25 touches)
- **GUI tester**: enrol with the coverage map, then copy the result into fprintd.
  Close the GUI first, then:

  ```sh
  sudo python3 tools/import-gui-print.py $USER right-index
  fprintd-list $USER
  ```

Test with `fprintd-verify`, then try `sudo -k; sudo true` and the lock screen.
Also check that **other fingers are rejected**.

**Enrolment tips.** The sensor is tiny (about 3 × 4 mm), so each touch sees only a small
patch of the finger. Start in the centre, then move a little between touches:
towards the tip, then the left edge, the right edge, and the lower pad. Small
overlapping steps work much better than big jumps. Lift fully between touches.

## What the installer changes (manual setup)

### Driver

```sh
sudo make -C driver install
# = install -m 0644 libfprint-tod-goodix-532d.so /usr/lib/x86_64-linux-gnu/libfprint-2/tod-1/
sudo systemctl restart fprintd
fprintd-list $USER      # should show "Goodix 27c6:532d Fingerprint Sensor (53xd)"
```

### PAM on Ubuntu / Debian: sudo, login screen, polkit

Ubuntu builds `/etc/pam.d/common-auth` from profiles in
`/usr/share/pam-configs/` using `pam-auth-update`. Ubuntu's stock `fprintd`
profile allows **one** try with a 10 s timeout. This repo ships its own profile,
`system/pam-configs/goodix532d-fprintd`, which allows 5 tries and 20 s:

```
Name: Fingerprint authentication (Goodix 532d: 5 tries, 20 s)
Default: no
Priority: 260
Conflicts: fprint fprintd
Auth-Type: Primary
Auth:
	[success=end default=ignore]	pam_fprintd.so max-tries=5 timeout=20
```

```sh
sudo install -m 0644 system/pam-configs/goodix532d-fprintd /usr/share/pam-configs/
sudo pam-auth-update --disable fprintd
sudo pam-auth-update --enable goodix532d-fprintd
grep pam_fprintd /etc/pam.d/common-auth
# auth  [success=2 default=ignore]  pam_fprintd.so max-tries=5 timeout=20
```

(Or run `sudo pam-auth-update` and tick the entry in the menu.) Everything
that includes `common-auth` then asks for a fingerprint first and falls back to
the password: `sudo`, SDDM/GDM login, polkit prompts and so on. In a terminal,
**Ctrl+C** skips straight to the password.

Notes:

- Logging in to the desktop with a fingerprint **doesn't unlock KWallet or
  GNOME Keyring**, because they need the password. Expect one password prompt for saved secrets.
- `sudo-rs` (Ubuntu's default `sudo` since 25.10) works, but needs a real
  terminal. It won't authenticate from a background script.

### KDE Plasma 6 lock screen

Plasma's lock screen runs **two PAM services in parallel**: `kde` (password)
and `kde-fingerprint`. On Ubuntu both are in `/usr/lib/pam.d/`, and a file of the same
name in `/etc/pam.d/` overrides it. Three problems come up once fingerprint is enabled:

1. `kde` includes `common-auth`, which now contains `pam_fprintd` too. Both
   services then try to claim the reader ("device busy").
   **Fix:** `/etc/pam.d/kde` is a copy of `/usr/lib/pam.d/kde` with
   `@include common-auth` replaced by a password-only block:
   ```
   auth	[success=1 default=ignore]	pam_unix.so nullok try_first_pass
   auth	requisite			pam_deny.so
   auth	required			pam_permit.so
   ```
2. `kde-fingerprint` gives up after 3 tries / 30 s.
   **Fix:** `/etc/pam.d/kde-fingerprint` is a copy of the stock file with
   `pam_fprintd.so max-tries=10 timeout=300`.
3. Stock Plasma **only starts listening for the fingerprint after you press a key or
   move the mouse**, so touching the sensor on the clock screen does nothing.
   **Fix:** a two-line patch to
   `/usr/share/plasma/shells/org.kde.plasma.desktop/contents/lockscreen/LockScreenUi.qml`.
   It calls `authenticator.startAuthenticating()` when the lock screen appears, and again
   1.5 s after the fingerprint check times out or fails.

`sudo sh system/kde-lockscreen.sh` applies all three. It keeps backups in
`/var/lib/goodix532d/` and is safe to re-run. **A Plasma update can overwrite
the QML file**, bringing back "press a key first". Just re-run the script.
`--undo` restores stock behaviour.

## The GUI tester

```sh
python3 gui/goodix532d_gui.py
```

- Live preview of each fingerprint image.
- **Enrol** with a progress bar, step-by-step guidance (centre → tip → left →
  right → lower pad) and a **coverage map**. Each touch is stitched onto a
  finger outline by matching SIFT features between touches, so you can see
  which parts of the finger are covered. Touches that don't overlap anything yet
  are listed as "not joined", so you know to move in smaller steps.
- **Verify** and **"Which finger is this?"** (identify), showing the match score.
  Use these to pick a match threshold.
- Prints are stored in `~/.local/share/goodix532d-gui/`, separate from fprintd.

It runs the reader in a separate helper process (`gui/fpworker.py`), so the
window never blocks. It can't run while fprintd holds the reader. fprintd only
holds it during an authentication, or stop it with `sudo systemctl stop fprintd`.

## Tuning

The driver reads a few environment variables:

| Variable | Default | Meaning |
|---|---|---|
| `GOODIX532D_THRESHOLD` | `40` | sigfm score needed for a match. In testing, the same finger scored roughly 200–11,000 and different fingers 0–30. |
| `GOODIX532D_ENROLL_STAGES` | `25` | Touches per enrolment (1–50). |
| `GOODIX532D_DUMP_DIR` | unset | If set, every finger image is saved there as PGM. **These are your fingerprints.** Don't share them. |

To set the threshold for fprintd, add a systemd drop-in:

```sh
sudo systemctl edit fprintd
# [Service]
# Environment=GOODIX532D_THRESHOLD=60
```

Measure your own numbers in the GUI first: about 10 verifies with the enrolled
finger, about 10 with other fingers. Pick a threshold well above the highest wrong-finger score.

## Troubleshooting

- **`fprintd-list` shows no device.** Check `ls /usr/lib/x86_64-linux-gnu/libfprint-2/tod-1/`,
  then `sudo systemctl restart fprintd` and `journalctl -u fprintd`.
- **"Could not open reader" in the GUI or tools.** fprintd or another program
  holds it. Run `sudo systemctl stop fprintd`. Also check that the udev rule is installed.
- **"Not enough detail".** The touch was too light or too small. Press flatter and hold briefly.
- **Same finger sometimes not recognised.** The sensor sees only a small patch.
  Re-enrol and cover the finger in small overlapping steps; the GUI map helps.
- **Lock screen needs a key press again.** A Plasma update replaced the QML file.
  Run `sudo sh system/kde-lockscreen.sh` again.
- **Debug log:** `sudo systemctl stop fprintd; sudo G_MESSAGES_DEBUG=all /usr/libexec/fprintd`

## How it works

- **Transport.** USB bulk, 64-byte packets. Messages are wrapped in packs
  (`flags`, length, checksum). Protocol commands carry `cmd`, length, payload and checksum.
- **Pairing.** The host and reader set up TLS 1.2 with a pre-shared key
  (PSK-AES128-CBC-SHA256), with the reader acting as TLS client. Images arrive TLS-encrypted.
  Re-keying installs the all-zero PSK that open-source drivers use.
- **Calibration.** On open, the driver resets the chip, reads its OTP and
  derives the frame and finger DAC values (OTP bytes 41–46). It then uploads the
  53xd sensor config and does the TLS handshake in memory with OpenSSL.
- **Scan.** Take an FDT (finger-detect) reference reading, capture a
  background frame, arm finger-down detection, then capture the finger
  frame. The 64 × 80 12-bit image is background-subtracted, cropped to 60 × 78,
  contrast-normalised and scaled 2× to 120 × 156. The result is reported straight
  away; waiting for the finger to lift is done at the start of the next scan.
- **Matching.** sigfm finds SIFT keypoints and scores geometrically consistent
  matches against every enrolled touch. Touches with fewer than 25 or more than 250
  keypoints are rejected and retried. Prints are stored as raw sigfm data in the
  fprintd print file.

## Security notes

- The all-zero pairing key is public. Anyone with physical or USB-level access
  could read or spoof the traffic between reader and host. Matching happens on the host.
- Fingerprint data (sigfm keypoints) is stored by fprintd in
  `/var/lib/fprint/<user>/`, readable by root only.
- A tiny sensor with a host-side matcher is less discriminating than vendor
  match-on-chip. Treat it as a convenience, check that other fingers are rejected,
  and use a strong password.

## Uninstall

```sh
sudo sh system/uninstall.sh          # add --keep-prints to keep enrolled fingers
```

This removes the driver, PAM profile, udev rule and KDE tweaks. The reader keeps the
open-source key; there is no way to restore the Windows pairing.

## Credits and licence

- [goodix-fp-linux-dev/goodix-fp-dump](https://github.com/goodix-fp-linux-dev/goodix-fp-dump)
  (MIT): reverse-engineered protocol, 53xd config, firmware and flashing tools.
  `driver/goodix532d_data.h` and `provision/` are derived from it. See
  `LICENSE.goodix-fp-dump-MIT`.
- [goodix-fp-linux-dev/libfprint](https://github.com/goodix-fp-linux-dev/libfprint)
  (LGPL-2.1+): the earlier goodixtls driver work (branch `goodixtls`) and the
  sigfm matcher by Matthieu Charette, Natasha England-Elbro and Timur Mangliev
  (branch `0x00002a/libfprint-sigfm`), bundled in `driver/sigfm/`.
- [libfprint](https://gitlab.freedesktop.org/libfprint/libfprint) and
  [fprintd](https://gitlab.freedesktop.org/libfprint/fprintd).

This project is licensed under the **GNU LGPL v2.1 or later** (see `LICENSE`).
Parts derived from goodix-fp-dump remain under its MIT licence.
