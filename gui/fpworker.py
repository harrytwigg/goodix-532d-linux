#!/usr/bin/env python3
"""Fingerprint worker process for the Goodix 532d tester GUI.

Owns the reader and talks to the GUI over stdin/stdout, one JSON object per
line, so the GUI never blocks on libfprint.

Commands (stdin):  {"cmd": "enroll"|"verify", "finger": "<nick>"}
                   {"cmd": "identify"} {"cmd": "capture"} {"cmd": "cancel"}
                   {"cmd": "threshold", "value": N} {"cmd": "quit"}
Events (stdout):   ready, error, busy, finger_down, accepted, rejected, progress,
                   image, enrolled, verify, identify, captured, cancelled
"""
import glob
import json
import os
import re
import sys
import tempfile

# prefer the driver built in this checkout (../driver), else the installed one
DRIVER_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "driver")
if os.path.exists(os.path.join(DRIVER_DIR, "libfprint-tod-goodix-532d.so")):
    os.environ.setdefault("FP_TOD_DRIVERS_DIR", os.path.abspath(DRIVER_DIR))
DUMP_DIR = tempfile.mkdtemp(prefix="goodix532d-")
os.environ["GOODIX532D_DUMP_DIR"] = DUMP_DIR

import gi  # noqa: E402
gi.require_version("FPrint", "2.0")
from gi.repository import FPrint, Gio, GLib  # noqa: E402

STORE = os.path.join(GLib.get_user_data_dir(), "goodix532d-gui")
os.makedirs(STORE, exist_ok=True)

RETRY_TEXT = {
    FPrint.DeviceRetry.TOO_SHORT: "Touch was too short - hold a little longer",
    FPrint.DeviceRetry.CENTER_FINGER: "Not enough detail - press flatter / centre your finger",
    FPrint.DeviceRetry.REMOVE_FINGER: "Lift your finger and try again",
    FPrint.DeviceRetry.GENERAL: "Please try again",
}


def emit(ev, **kw):
    kw["ev"] = ev
    sys.stdout.write(json.dumps(kw) + "\n")
    sys.stdout.flush()


def newest_dump():
    files = glob.glob(os.path.join(DUMP_DIR, "*.pgm"))
    return max(files, key=os.path.getmtime) if files else None


def finger_from_nick(nick):
    for f in FPrint.Finger.__enum_values__.values():
        if f.value_nick == nick:
            return f
    raise ValueError(nick)


class Worker:
    def __init__(self):
        self.ctx = FPrint.Context()
        self.dev = None
        self.cancellable = None
        self.pending = []
        self.last_ok = False
        self.score = None
        self.total = 0
        levels = (GLib.LogLevelFlags.LEVEL_INFO | GLib.LogLevelFlags.LEVEL_DEBUG
                  | GLib.LogLevelFlags.LEVEL_MESSAGE)
        GLib.log_set_handler("libfprint-goodix532d", levels, self.on_driver_log, None)
        GLib.log_set_handler("libfprint-device", levels, self.on_core_log, None)

    # ---------------------------------------------------------- logs -> events
    def on_driver_log(self, domain, level, message, *_):
        sys.stderr.write(message + "\n")
        if message.startswith("finger down"):
            emit("finger_down")
        k = re.search(r"keypoints: (\d+)", message)
        if k:
            self.last_ok = 25 <= int(k.group(1)) <= 250
            img = newest_dump()
            emit("accepted" if self.last_ok else "rejected", image=img)
        s = re.search(r"score(?:\[\d+\])? (-?\d+)", message)
        if s:
            v = int(s.group(1))
            self.score = v if self.score is None else max(self.score, v)

    def on_core_log(self, domain, level, message, *_):
        m = re.search(r"reported (\d+) of (\d+) have been completed", message)
        if m:
            emit("progress", stage=int(m.group(1)), total=int(m.group(2)), ok=self.last_ok)

    # ---------------------------------------------------------- commands
    def open(self):
        devs = [d for d in self.ctx.get_devices() if d.get_driver() == "goodix532d"]
        if not devs:
            emit("error", msg="Reader not found. Is the goodix532d driver installed?")
            return False
        self.dev = devs[0]
        try:
            self.dev.open_sync()
        except GLib.Error as e:
            emit("error", msg=f"Could not open reader: {e.message} (is fprintd or another "
                 "program using it? do you have permission?)")
            return False
        emit("ready", stages=self.dev.get_nr_enroll_stages())
        return True

    def on_stdin(self, channel, cond):
        data = os.read(sys.stdin.fileno(), 65536)
        if not data:
            GLib.idle_add(self.quit)
            return False
        self.inbuf = getattr(self, "inbuf", b"") + data
        while b"\n" in self.inbuf:
            line, self.inbuf = self.inbuf.split(b"\n", 1)
            try:
                self.handle(json.loads(line))
            except ValueError:
                pass
        return True

    def handle(self, cmd):
        c = cmd.get("cmd")
        if c == "cancel":
            if self.cancellable:
                self.cancellable.cancel()
        elif c == "threshold":
            os.environ["GOODIX532D_THRESHOLD"] = str(int(cmd["value"]))
        elif c == "quit":
            if self.cancellable:
                self.cancellable.cancel()
            GLib.idle_add(self.quit)
        else:
            # run from an idle source so this watch stays free (for "cancel")
            GLib.idle_add(self.run, cmd)

    def run(self, cmd):
        self.cancellable = Gio.Cancellable()
        self.score = None
        emit("busy", cmd=cmd["cmd"])
        try:
            getattr(self, "do_" + cmd["cmd"])(cmd)
        except GLib.Error as e:
            if e.matches(Gio.io_error_quark(), Gio.IOErrorEnum.CANCELLED):
                emit("cancelled")
            elif e.domain.endswith("retry-quark"):
                emit("retry", msg=RETRY_TEXT.get(FPrint.DeviceRetry(e.code), e.message))
            else:
                emit("error", msg=e.message)
        except Exception as e:  # keep the worker alive
            emit("error", msg=f"{type(e).__name__}: {e}")
        self.cancellable = None
        return False

    def path(self, nick):
        return os.path.join(STORE, f"{nick}.print")

    def do_enroll(self, cmd):
        finger = finger_from_nick(cmd["finger"])
        tmpl = FPrint.Print.new(self.dev)
        tmpl.set_finger(finger)
        p = self.dev.enroll_sync(tmpl, self.cancellable, None, None)
        with open(self.path(cmd["finger"]), "wb") as f:
            f.write(p.serialize())
        emit("enrolled", finger=cmd["finger"])

    def do_verify(self, cmd):
        p = FPrint.Print.deserialize(open(self.path(cmd["finger"]), "rb").read())
        match, _ = self.dev.verify_sync(p, self.cancellable, None, None)
        emit("verify", match=bool(match), score=self.score)

    def do_identify(self, cmd):
        prints = []
        for path in sorted(glob.glob(os.path.join(STORE, "*.print"))):
            try:
                prints.append(FPrint.Print.deserialize(open(path, "rb").read()))
            except GLib.Error:
                pass
        match, _ = self.dev.identify_sync(prints, self.cancellable, None, None)
        emit("identify", finger=match.get_finger().value_nick if match else None,
             score=self.score)

    def do_capture(self, cmd):
        img = self.dev.capture_sync(True, self.cancellable)
        path = os.path.join(DUMP_DIR, "capture.pgm")
        w, h = img.get_width(), img.get_height()
        with open(path, "wb") as f:
            f.write(b"P5\n%d %d\n255\n" % (w, h) + bytes(img.get_data()))
        emit("captured", image=path)

    def quit(self):
        if self.dev and self.dev.is_open():
            try:
                self.dev.close_sync()
            except GLib.Error:
                pass
        self.loop.quit()
        return False

    def main(self):
        self.loop = GLib.MainLoop()
        if not self.open():
            return 1
        GLib.io_add_watch(GLib.IOChannel.unix_new(sys.stdin.fileno()),
                          GLib.PRIORITY_DEFAULT, GLib.IOCondition.IN | GLib.IOCondition.HUP,
                          self.on_stdin)
        self.loop.run()
        return 0


if __name__ == "__main__":
    sys.exit(Worker().main())
