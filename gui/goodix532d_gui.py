#!/usr/bin/env python3
"""Goodix 532d fingerprint tester - Qt front end for the goodix532d
libfprint-tod driver: live image, finger map, enrol, verify, identify.

All reader work happens in fpworker.py (a separate process, JSON lines over
stdin/stdout), so the window never blocks. Runs as the normal user (needs
the udev 'uaccess' rule for 27c6:532d) and must not run while fprintd is
using the reader.
"""
import glob
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import cv2  # noqa: E402
from coverage import CoverageMap  # noqa: E402
from PyQt6.QtCore import QProcess, Qt  # noqa: E402
from PyQt6.QtGui import QFont, QImage, QPixmap  # noqa: E402
from PyQt6.QtWidgets import (QApplication, QComboBox, QGroupBox, QHBoxLayout,  # noqa: E402
                             QLabel, QListWidget, QMainWindow, QMessageBox,
                             QProgressBar, QPushButton, QSpinBox, QVBoxLayout,
                             QWidget)

STORE = os.path.join(os.environ.get("XDG_DATA_HOME", os.path.expanduser("~/.local/share")),
                     "goodix532d-gui")

FINGERS = [  # (label, libfprint nick)
    ("Right index", "right-index"), ("Right middle", "right-middle"),
    ("Right thumb", "right-thumb"), ("Right ring", "right-ring"),
    ("Right little", "right-little"), ("Left index", "left-index"),
    ("Left middle", "left-middle"), ("Left thumb", "left-thumb"),
    ("Left ring", "left-ring"), ("Left little", "left-little"),
]
LABEL = {nick: label for label, nick in FINGERS}

GUIDE = [  # (up to touch number, instruction)
    (3, "Start with the CENTRE of your fingertip."),
    (8, "Now creep towards the TIP of your finger - small steps."),
    (13, "Now work towards the LEFT edge of your finger - small steps."),
    (18, "Now the RIGHT edge - small steps."),
    (99, "Now the LOWER part of the pad, and a slight roll each side."),
]

BLUE, GREEN, ORANGE, RED = "#2980b9", "#27ae60", "#d35400", "#c0392b"


def guide_for(touch):
    for upto, text in GUIDE:
        if touch <= upto:
            return text
    return GUIDE[-1][1]


class Window(QMainWindow):
    def __init__(self):
        super().__init__()
        self.setWindowTitle("Goodix 532d Fingerprint Tester")
        self.ready = False
        self.busy = False
        self.action = None
        self.cov = None
        self.pending_img = None
        self.total = 25
        self.build_ui()
        self.start_worker()

    # ---------------------------------------------------------------- UI
    def build_ui(self):
        root = QWidget()
        lay = QHBoxLayout(root)

        left = QVBoxLayout()
        self.image = QLabel("No image yet")
        self.image.setAlignment(Qt.AlignmentFlag.AlignCenter)
        self.image.setFixedSize(240, 312)
        self.image.setStyleSheet("background:#222; color:#aaa; border-radius:8px")
        left.addWidget(self.image)
        self.status = QLabel("Starting...")
        self.status.setWordWrap(True)
        self.status.setFixedWidth(240)
        f = QFont()
        f.setPointSize(12)
        f.setBold(True)
        self.status.setFont(f)
        left.addWidget(self.status)
        left.addStretch()
        lay.addLayout(left)

        right = QVBoxLayout()
        enroll_box = QGroupBox("Enrol a finger")
        el = QVBoxLayout(enroll_box)
        row = QHBoxLayout()
        self.finger = QComboBox()
        for label, _ in FINGERS:
            self.finger.addItem(label)
        row.addWidget(self.finger)
        self.enroll_btn = QPushButton("Enrol")
        self.enroll_btn.clicked.connect(self.enroll)
        row.addWidget(self.enroll_btn)
        el.addLayout(row)
        self.progress = QProgressBar()
        self.progress.setFormat("%v / %m touches")
        el.addWidget(self.progress)
        right.addWidget(enroll_box)

        test_box = QGroupBox("Test")
        tl = QVBoxLayout(test_box)
        row = QHBoxLayout()
        self.verify_btn = QPushButton("Verify selected finger")
        self.verify_btn.clicked.connect(self.verify)
        row.addWidget(self.verify_btn)
        self.identify_btn = QPushButton("Which finger is this?")
        self.identify_btn.clicked.connect(self.identify)
        row.addWidget(self.identify_btn)
        tl.addLayout(row)
        row = QHBoxLayout()
        self.capture_btn = QPushButton("Just show image")
        self.capture_btn.clicked.connect(
            lambda: self.send_action("capture", "Touch the sensor to see the image..."))
        row.addWidget(self.capture_btn)
        row.addWidget(QLabel("Match threshold:"))
        self.threshold = QSpinBox()
        self.threshold.setRange(1, 5000)
        self.threshold.setValue(40)
        self.threshold.valueChanged.connect(lambda v: self.send({"cmd": "threshold", "value": v}))
        row.addWidget(self.threshold)
        tl.addLayout(row)
        self.result = QLabel("")
        self.result.setAlignment(Qt.AlignmentFlag.AlignCenter)
        self.result.setMinimumHeight(48)
        rf = QFont()
        rf.setPointSize(16)
        rf.setBold(True)
        self.result.setFont(rf)
        tl.addWidget(self.result)
        right.addWidget(test_box)

        list_box = QGroupBox("Enrolled fingers (stored in this app only)")
        ll = QVBoxLayout(list_box)
        self.enrolled = QListWidget()
        ll.addWidget(self.enrolled)
        self.delete_btn = QPushButton("Delete selected")
        self.delete_btn.clicked.connect(self.delete_print)
        ll.addWidget(self.delete_btn)
        right.addWidget(list_box)

        self.cancel_btn = QPushButton("Cancel")
        self.cancel_btn.clicked.connect(lambda: self.send({"cmd": "cancel"}))
        right.addWidget(self.cancel_btn)
        lay.addLayout(right)

        mapcol = QVBoxLayout()
        title = QLabel("Finger map (while enrolling)")
        title.setAlignment(Qt.AlignmentFlag.AlignCenter)
        mapcol.addWidget(title)
        self.map = QLabel("The map fills in\nas you enrol")
        self.map.setAlignment(Qt.AlignmentFlag.AlignCenter)
        self.map.setFixedSize(230, 280)
        self.map.setStyleSheet("background:#282828; color:#888; border-radius:8px")
        mapcol.addWidget(self.map)
        self.map_info = QLabel("")
        self.map_info.setWordWrap(True)
        self.map_info.setFixedWidth(230)
        mapcol.addWidget(self.map_info)
        mapcol.addStretch()
        lay.addLayout(mapcol)

        self.setCentralWidget(root)
        self.refresh_list()
        self.update_buttons()

    def update_buttons(self):
        ok = self.ready and not self.busy
        for w in (self.enroll_btn, self.verify_btn, self.identify_btn, self.capture_btn,
                  self.delete_btn, self.finger):
            w.setEnabled(ok)
        self.cancel_btn.setEnabled(self.ready and self.busy)

    def say(self, text, color=None):
        self.status.setText(text)
        self.status.setStyleSheet(f"color:{color}" if color else "")

    def show_result(self, text, color):
        self.result.setText(text)
        self.result.setStyleSheet(f"color:white; background:{color}; border-radius:6px")

    def show_image(self, path):
        img = cv2.imread(path, cv2.IMREAD_GRAYSCALE) if path else None
        if img is None:
            return None
        h, w = img.shape
        q = QImage(img.tobytes(), w, h, w, QImage.Format.Format_Grayscale8)
        self.image.setPixmap(QPixmap.fromImage(q).scaled(
            self.image.size(), Qt.AspectRatioMode.KeepAspectRatio,
            Qt.TransformationMode.SmoothTransformation))
        return img

    def update_map(self):
        rgb = cv2.cvtColor(self.cov.render(), cv2.COLOR_BGR2RGB)
        h, w, _ = rgb.shape
        q = QImage(rgb.tobytes(), w, h, 3 * w, QImage.Format.Format_RGB888)
        self.map.setPixmap(QPixmap.fromImage(q).scaled(
            self.map.size(), Qt.AspectRatioMode.KeepAspectRatio,
            Qt.TransformationMode.SmoothTransformation))
        on, off = self.cov.counts()
        info = f"Covered: {self.cov.coverage():.0%} of the finger outline"
        if off:
            info += (f"\n{off} touch(es) landed elsewhere and aren't joined yet - "
                     "touch between them and the green area to connect them.")
        self.map_info.setText(info)

    def refresh_list(self):
        self.enrolled.clear()
        self.enrolled_nicks = []
        for path in sorted(glob.glob(os.path.join(STORE, "*.print"))):
            nick = os.path.basename(path)[:-len(".print")]
            self.enrolled_nicks.append(nick)
            self.enrolled.addItem(LABEL.get(nick, nick))

    def selected_nick(self):
        return FINGERS[self.finger.currentIndex()][1]

    # ---------------------------------------------------------- worker
    def start_worker(self):
        self.proc = QProcess(self)
        self.proc.readyReadStandardOutput.connect(self.on_output)
        self.proc.readyReadStandardError.connect(
            lambda: sys.stderr.write(bytes(self.proc.readAllStandardError()).decode(
                errors="replace")))
        self.proc.finished.connect(self.on_worker_exit)
        self.outbuf = b""
        self.proc.start(sys.executable, ["-u", os.path.join(HERE, "fpworker.py")])
        self.say("Opening reader...")

    def send(self, obj):
        if self.proc.state() == QProcess.ProcessState.Running:
            self.proc.write((json.dumps(obj) + "\n").encode())

    def on_worker_exit(self, *_):
        was_ready = self.ready
        self.ready = False
        self.busy = False
        self.update_buttons()
        if was_ready:
            self.say("The reader helper stopped. Restart the app.", RED)

    def on_output(self):
        self.outbuf += bytes(self.proc.readAllStandardOutput())
        while b"\n" in self.outbuf:
            line, self.outbuf = self.outbuf.split(b"\n", 1)
            try:
                ev = json.loads(line)
            except ValueError:
                continue
            handler = getattr(self, "ev_" + ev.pop("ev"), None)
            if handler:
                handler(**ev)

    def send_action(self, cmd, text, **kw):
        self.busy = True
        self.action = cmd
        self.result.setText("")
        self.result.setStyleSheet("")
        self.say(text, BLUE)
        self.update_buttons()
        self.send(dict(cmd=cmd, **kw))

    def done(self, text=None, color=None):
        self.busy = False
        self.action = None
        self.update_buttons()
        if text:
            self.say(text, color)

    # ---------------------------------------------------------- events
    def ev_ready(self, stages):
        self.ready = True
        self.total = stages
        self.say("Ready.", GREEN)
        self.send({"cmd": "threshold", "value": self.threshold.value()})
        self.update_buttons()

    def ev_error(self, msg):
        self.done(msg, RED)

    def ev_busy(self, cmd):
        pass

    def ev_finger_down(self):
        self.say("Hold still...", BLUE)

    def ev_accepted(self, image):
        img = self.show_image(image)
        if self.action == "enroll":
            self.say("Got it - lift your finger.", GREEN)
            self.pending_img = img

    def ev_rejected(self, image):
        self.show_image(image)
        self.say("Not enough detail - press flatter / centre your finger, then try again.",
                 ORANGE)

    def ev_progress(self, stage, total, ok):
        if self.action != "enroll":
            return
        self.progress.setMaximum(total)
        self.progress.setValue(stage)
        if not ok:
            return
        joined = True
        if self.pending_img is not None:
            joined = self.cov.add(self.pending_img)
            self.pending_img = None
            self.update_map()
        if stage < total:
            msg = f"Touch {stage} of {total} done.\n{guide_for(stage + 1)}"
            if not joined:
                self.say(msg + "\n\nThat touch didn't overlap the map - move LESS between "
                         "touches.", ORANGE)
            else:
                self.say(msg, BLUE)
        else:
            self.say("Saving...", BLUE)

    def ev_enrolled(self, finger):
        self.refresh_list()
        self.done(f"{LABEL.get(finger, finger)} enrolled!", GREEN)

    def ev_verify(self, match, score):
        s = f"  (score {score})" if score is not None else ""
        self.show_result(("MATCH" if match else "NO MATCH") + s, GREEN if match else RED)
        self.done("Done. Try again or test another finger.")

    def ev_identify(self, finger, score):
        s = f"  (score {score})" if score is not None else ""
        if finger:
            self.show_result(f"That is your {LABEL.get(finger, finger).lower()}{s}", GREEN)
        else:
            self.show_result(f"Not recognised{s}", RED)
        self.done("Done.")

    def ev_captured(self, image):
        self.show_image(image)
        self.done("Image captured.")

    def ev_retry(self, msg):
        self.done(msg, ORANGE)

    def ev_cancelled(self):
        self.done("Cancelled.")

    # ---------------------------------------------------------- actions
    def enroll(self):
        nick = self.selected_nick()
        if os.path.exists(os.path.join(STORE, nick + ".print")) and QMessageBox.question(
                self, "Replace?", f"{LABEL[nick]} is already enrolled. Replace it?"
        ) != QMessageBox.StandardButton.Yes:
            return
        self.cov = CoverageMap()
        self.pending_img = None
        self.map.setText("The map fills in\nas you enrol")
        self.map_info.setText("")
        self.progress.setMaximum(self.total)
        self.progress.setValue(0)
        self.send_action("enroll", f"Touch the sensor with your {LABEL[nick].lower()} finger.\n"
                         + guide_for(1) + "\nLift fully between touches.", finger=nick)

    def verify(self):
        nick = self.selected_nick()
        if not os.path.exists(os.path.join(STORE, nick + ".print")):
            return self.say("That finger isn't enrolled yet.", ORANGE)
        self.send_action("verify", "Touch the sensor to verify...", finger=nick)

    def identify(self):
        if not self.enrolled_nicks:
            return self.say("Enrol a finger first.", ORANGE)
        self.send_action("identify", "Touch the sensor with any finger...")

    def delete_print(self):
        row = self.enrolled.currentRow()
        if 0 <= row < len(self.enrolled_nicks):
            os.remove(os.path.join(STORE, self.enrolled_nicks[row] + ".print"))
            self.refresh_list()

    def closeEvent(self, event):
        self.send({"cmd": "quit"})
        if not self.proc.waitForFinished(3000):
            self.proc.kill()
        event.accept()


def main():
    app = QApplication(sys.argv)
    app.setApplicationName("Goodix 532d Fingerprint Tester")
    w = Window()
    w.resize(760, 470)
    w.show()
    sys.exit(app.exec())


if __name__ == "__main__":
    main()
