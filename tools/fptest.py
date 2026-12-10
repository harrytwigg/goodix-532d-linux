#!/usr/bin/env python3
"""Minimal command-line test of the goodix532d driver through libfprint.

    python3 tools/fptest.py list | capture | enroll | verify

Uses the driver built in ../driver if present (else the installed one).
Stop fprintd first if it is holding the reader. The enrolled print is kept in
./enrolled.print (current directory). Set FPTEST_TIMEOUT (seconds) to change
the 180 s safety timeout.
"""
import os
import signal
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
DRIVER_DIR = os.path.join(HERE, "..", "driver")
if os.path.exists(os.path.join(DRIVER_DIR, "libfprint-tod-goodix-532d.so")):
    os.environ.setdefault("FP_TOD_DRIVERS_DIR", os.path.abspath(DRIVER_DIR))

import gi  # noqa: E402
gi.require_version("FPrint", "2.0")
from gi.repository import FPrint  # noqa: E402

signal.alarm(int(os.environ.get("FPTEST_TIMEOUT", "180")))
mode = sys.argv[1] if len(sys.argv) > 1 else "list"
ctx = FPrint.Context()
print("devices:", [(d.get_driver(), d.get_name()) for d in ctx.get_devices()])
devs = [d for d in ctx.get_devices() if d.get_driver() == "goodix532d"]
if not devs:
    sys.exit("goodix532d not found")
dev = devs[0]
if mode == "list":
    sys.exit(0)

store = "enrolled.print"
dev.open_sync()
try:
    if mode == "capture":
        print("Place finger on the sensor...", flush=True)
        img = dev.capture_sync(True)
        print(f"CAPTURED {img.get_width()}x{img.get_height()}")
    elif mode == "enroll":
        tmpl = FPrint.Print.new(dev)
        tmpl.set_finger(FPrint.Finger.RIGHT_INDEX)
        # (no progress callback: libfprint's GObject-introspection annotations
        #  for it are broken, so Python can't receive it)
        print(f"Touch the sensor {dev.get_nr_enroll_stages()} times, lifting between "
              "touches and moving slightly each time", flush=True)
        p = dev.enroll_sync(tmpl, None, None, None)
        with open(store, "wb") as f:
            f.write(p.serialize())
        print(f"ENROLLED OK -> {store}")
    elif mode == "verify":
        with open(store, "rb") as f:
            p = FPrint.Print.deserialize(f.read())
        print("Touch the sensor to verify...", flush=True)
        match, _ = dev.verify_sync(p)
        print("VERIFY MATCH" if match else "VERIFY NO MATCH")
    else:
        sys.exit(f"unknown mode {mode}")
finally:
    dev.close_sync()
