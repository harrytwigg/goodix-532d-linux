"""If the chip skips the ACK that should precede a reply, synthesize one and
queue the real reply for the next read. Only kicks in when the first message
after a command is not an ACK."""
import goodix
import protocol

_w, _r = protocol.USBProtocol.write, protocol.USBProtocol.read
STATS = {"synth": 0}

def write(self, data, timeout=5):
    self._pending = getattr(self, "_pending", [])
    self._expect_ack = data[4] if len(data) > 4 and data[0] == goodix.FLAGS_MESSAGE_PROTOCOL else None
    return _w(self, data, timeout)

def read(self, size=0x10000, timeout=5):
    self._pending = getattr(self, "_pending", [])
    if self._pending:
        return self._pending.pop(0)
    data = _r(self, size, timeout)
    cmd = getattr(self, "_expect_ack", None)
    self._expect_ack = None
    if cmd is not None and len(data) > 4 and data[4] != goodix.COMMAND_ACK:
        self._pending.append(data)
        STATS["synth"] += 1
        return goodix.encode_message_pack(goodix.encode_message_protocol(bytes([cmd, 0x01]), goodix.COMMAND_ACK))
    return data

protocol.USBProtocol.write, protocol.USBProtocol.read = write, read
