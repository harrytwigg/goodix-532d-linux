"""Read-only probe for the Goodix 27c6:532d fingerprint reader.

Sends only: NOP (0x00), FIRMWARE_VERSION (0xa8), PRESET_PSK_READ (0xe4),
READ_OTP (0xa6). Any other outgoing command is blocked before it reaches USB.
It never erases, flashes, resets or writes a key.
"""
import os
import sys
import types

# Path to a checkout of https://github.com/goodix-fp-linux-dev/goodix-fp-dump
# (with its firmware submodule). Override with GOODIX_FP_DUMP=/path.
SRC = os.environ.get("GOODIX_FP_DUMP", os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..", "goodix-fp-dump"))
if not os.path.isdir(SRC):
    sys.exit(f"goodix-fp-dump not found at {SRC} - set GOODIX_FP_DUMP=/path/to/goodix-fp-dump")
sys.path.insert(0, SRC)

# protocol.py imports spidev for SPI readers; we only use USB, so stub it.
sys.modules.setdefault("spidev", types.ModuleType("spidev"))

import protocol  # noqa: E402
import goodix  # noqa: E402
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ackfix  # noqa: E402,F401  (tolerate the chip's occasionally missing ACK)

ALLOWED = {
    goodix.COMMAND_NOP: "NOP",
    goodix.COMMAND_FIRMWARE_VERSION: "FIRMWARE_VERSION",
    goodix.COMMAND_PRESET_PSK_READ_R: "PRESET_PSK_READ",
    goodix.COMMAND_READ_OTP: "READ_OTP",
}

_real_write = protocol.USBProtocol.write


def guarded_write(self, data, timeout=5):
    if len(data) < 5 or data[0] != goodix.FLAGS_MESSAGE_PROTOCOL \
            or data[4] not in ALLOWED:
        raise SystemExit(f"SAFETY GUARD: blocked outgoing packet {bytes(data[:8]).hex()}")
    print(f"  -> sending {ALLOWED[data[4]]}")
    return _real_write(self, data, timeout)


protocol.USBProtocol.write = guarded_write

# Known PMK hash of the all-zero key the open-source driver installs.
ZERO_KEY_PMK_HASH = bytes.fromhex(
    "66687aadf862bd776c8fc18b8e9f8e20089714856ee233b3902a591d0d5f2925")

print("== Goodix 532d read-only probe ==")
dev = goodix.Device(0x532d, protocol.USBProtocol)
dev.nop()

fw = dev.firmware_version()
print(f"\nFIRMWARE: {fw}")

ok, flags, pmk = dev.preset_psk_read(0xbb020001, 32, 0)
if ok:
    print(f"KEY HASH READ: ok, flags={flags:#x}")
    print(f"  hash = {pmk.hex()}")
    print(f"  matches open-source (all-zero) key: {pmk == ZERO_KEY_PMK_HASH}")
else:
    print("KEY HASH READ: chip declined (no key stored or not readable)")

try:
    otp = dev.read_otp()
    print(f"OTP ({len(otp)} bytes): {otp.hex()}")
except Exception as e:  # OTP read is informational only
    print(f"OTP read failed (harmless): {e}")

print("\nDone. Nothing was written to the device.")
