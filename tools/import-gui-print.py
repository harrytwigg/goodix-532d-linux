#!/usr/bin/env python3
"""Copy a finger enrolled in the GUI tester into fprintd, so you don't have to
enrol it again (the GUI's enrolment has the finger map, fprintd-enroll doesn't).

    sudo python3 tools/import-gui-print.py <user> [finger]

finger is a GUI file name such as right-index (default: all of them).
Stop the GUI first. Prints are read from ~<user>/.local/share/goodix532d-gui/.
"""
import glob
import os
import pwd
import subprocess
import sys

import gi
gi.require_version("FPrint", "2.0")
from gi.repository import FPrint  # noqa: E402

if os.geteuid() != 0 or len(sys.argv) < 2:
    sys.exit(__doc__)
user = sys.argv[1]
home = pwd.getpwnam(user).pw_dir
store = os.path.join(home, ".local/share/goodix532d-gui")
want = sys.argv[2] if len(sys.argv) > 2 else "*"
files = sorted(glob.glob(os.path.join(store, f"{want}.print")))
if not files:
    sys.exit(f"no prints matching {want} in {store}")

for path in files:
    with open(path, "rb") as f:
        p = FPrint.Print.deserialize(f.read())
    finger = int(p.get_finger())
    if finger == 0:
        print(f"skip {path}: finger unknown")
        continue
    p.set_username(user)
    # fprintd's file storage layout: /var/lib/fprint/<user>/<driver>/<device id>/<finger hex>
    d = os.path.join("/var/lib/fprint", user, p.get_driver(), p.get_device_id())
    os.makedirs(d, mode=0o700, exist_ok=True)
    out = os.path.join(d, "%x" % finger)
    with open(out, "wb") as f:
        f.write(p.serialize())
    os.chmod(out, 0o600)
    print(f"{path} -> {out}")

subprocess.call(["systemctl", "try-restart", "fprintd.service"])
print("Check with: fprintd-list", user)
