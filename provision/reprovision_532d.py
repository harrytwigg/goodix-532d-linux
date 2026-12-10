"""Step-by-step re-key of the Goodix 27c6:532d, using goodix-fp-dump's driver_53xd.

Order: preflight -> erase app firmware -> confirm bootloader (IAP) -> write
open-source key -> flash same firmware back -> verify. Stops at the first
unexpected state. The IAP bootloader is never erased, so a failed flash
leaves the chip in IAP mode where it can be flashed again.
Run from the goodix-fp-dump directory (firmware path is relative).
"""
import os
import sys
import time
import types

# Path to a checkout of https://github.com/goodix-fp-linux-dev/goodix-fp-dump
# (with its firmware submodule). Override with GOODIX_FP_DUMP=/path.
SRC = os.environ.get("GOODIX_FP_DUMP", os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..", "goodix-fp-dump"))
if not os.path.isdir(SRC):
    sys.exit(f"goodix-fp-dump not found at {SRC} - set GOODIX_FP_DUMP=/path/to/goodix-fp-dump")
sys.path.insert(0, SRC)
sys.modules.setdefault("spidev", types.ModuleType("spidev"))
os.chdir(SRC)

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ackfix  # noqa: E402
import driver_53xd as d  # noqa: E402

PRODUCT = 0x532d


def stop(msg):
    print(f"\n*** STOPPED: {msg}")
    sys.exit(1)


def connect(retries=20):
    last = None
    for _ in range(retries):
        try:
            return d.init_device(PRODUCT)
        except Exception as e:  # device may be re-enumerating
            last = e
            time.sleep(0.5)
    stop(f"could not reconnect to device: {last}")


def state(dev):
    fw = dev.firmware_version()
    psk = d.check_psk(dev)
    print(f"    firmware={fw}  open-source key={psk}")
    return fw, psk


print("== STEP 0: preflight ==")
fw_path = f"firmware/53xd/{d.TARGET_FIRMWARE}.bin"
blob = open(fw_path, "rb").read()
if d.TARGET_FIRMWARE.encode() not in blob or len(blob) < 10000:
    stop("firmware file looks wrong")
print(f"    firmware file ok: {len(blob)} bytes")

dev = connect()
fw, psk = state(dev)
if fw != d.TARGET_FIRMWARE:
    stop(f"unexpected firmware {fw}")
if psk:
    print("    key already open-source; nothing to do")
    sys.exit(0)

print("\n== STEP 1: erase app firmware (bootloader stays) ==")
d.erase_firmware(dev)
time.sleep(1)
try:
    fw, psk = state(dev)
except Exception as e:
    print(f"    (re-enumerating: {e})")
    dev = connect()
    fw, psk = state(dev)

if fw != d.IAP_FIRMWARE:
    stop(f"expected bootloader {d.IAP_FIRMWARE}, got {fw}. Not writing anything.")

print("\n== STEP 2: write open-source key ==")
if not psk:
    if not d.write_psk(dev):
        stop("key write failed (chip is in bootloader, still recoverable)")
print("    key verified")

print("\n== STEP 3: flash firmware back ==")
d.update_firmware(dev)   # on failure it re-erases -> stays in IAP, recoverable

print("\n== STEP 4: verify ==")
time.sleep(1)
dev = connect()
fw, psk = state(dev)
if fw == d.TARGET_FIRMWARE and psk:
    print("\nSUCCESS: firmware restored and open-source key active.")
else:
    stop(f"post-flash state unexpected: firmware={fw} key={psk}")
