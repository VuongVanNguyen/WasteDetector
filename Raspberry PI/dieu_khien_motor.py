#!/usr/bin/env python3
"""dieu_khien_motor.py — Quay ống bằng bàn phím laptop, qua SSH vào Pi.

Dùng: sudo systemctl stop wastedetector ; python3 dieu_khien_motor.py

  Giữ → (hoặc d)  quay CW  (về phía Giấy → Kim loại)     thả = dừng
  Giữ ← (hoặc a)  quay CCW (về phía Nhựa)                thả = dừng
  Space           DỪNG (cả lệnh quay tới ngăn)
  1 2 3 4         quay tới Nhựa / Thủy tinh / Giấy / Kim loại
  h               về HOME (Thủy tinh)
  q               thoát

⚠️ Giữ phím quay là quay TỰ DO: bỏ qua cảm biến và giới hạn xoắn dây. PHẢI NHÌN ỐNG.

Terminal không báo "đã thả phím", chỉ thấy phím lặp lại khi giữ. Vì vậy thả phím =
không còn phím lặp trong REPEAT_GAP_S; riêng lần nhấn đầu phải chờ FIRST_REPEAT_S vì
hệ điều hành trễ rồi mới lặp. Hệ quả: chạm nhẹ một cái ống vẫn quay ~0.6s. Muốn dừng
sớm hơn thì bấm Space.
"""

import os
import queue
import select
import signal
import sys
import time

from mo_khoa import _controller_running
from pi_communication import ESP32Comm
from pi_config import ROTATE_TIMEOUT_S, WASTE_GLASS, WASTE_NAMES

FIRST_REPEAT_S = 0.6     # chờ phím lặp đầu tiên (Windows mặc định ~0.5s)
REPEAT_GAP_S = 0.25      # đang lặp mà im lặng ngần này = đã thả
HEARTBEAT_S = 0.1        # gửi lại JOG; ESP32 tự phanh sau 0.5s im lặng
JOG_REPLY_S = 1.0        # không thấy JOG_START sau ngần này → báo người dùng

_KEYS = {b"\x1b[C": "CW", b"\x1bOC": "CW", b"d": "CW", b"D": "CW",
         b"\x1b[D": "CCW", b"\x1bOD": "CCW", b"a": "CCW", b"A": "CCW"}


def parse_keys(data: bytes) -> list[str]:
    """Byte từ terminal → danh sách phím: "CW", "CCW" hoặc ký tự thường."""
    out = []
    while data:
        n = 3 if data[:2] in (b"\x1b[", b"\x1bO") else 1
        token, data = data[:n], data[n:]
        out.append(_KEYS.get(token) or token.decode("latin-1").lower())
    return out


class HoldTracker:
    """Suy ra phím quay nào đang được giữ từ các lần phím lặp."""

    def __init__(self):
        self.dir: str | None = None
        self._deadline = 0.0

    def press(self, direction: str, now: float):
        gap = REPEAT_GAP_S if direction == self.dir else FIRST_REPEAT_S
        # max: lần lặp đầu đến sớm không được rút ngắn khoảng chờ đang có
        self._deadline = max(self._deadline, now + gap) if direction == self.dir else now + gap
        self.dir = direction

    def release(self):
        self.dir = None

    def held(self, now: float) -> str | None:
        if self.dir and now >= self._deadline:
            self.dir = None
        return self.dir


class Controller:
    def __init__(self, comm):
        self.comm = comm
        self.hold = HoldTracker()
        self.sent: str | None = None        # chiều đang gửi cho ESP32
        self.last_send = 0.0
        self.busy_until = 0.0               # đang chờ lệnh quay tới ngăn / HOME
        self.jog_wait: float | None = None  # hạn chờ JOG_START
        self.moved = False                  # đã làm ống rời HOME

    def stop(self):
        self.hold.release()
        self.sent = None
        self.jog_wait = None
        self.comm.send_stop()

    def on_key(self, key: str, now: float) -> bool:
        """Trả False = thoát."""
        if key in ("q", "\x03", "\x04"):
            return False
        if key == " ":
            self.stop()
            _say("DỪNG")
        elif key in ("CW", "CCW"):
            if now < self.busy_until:
                return True                 # đang tự quay tới ngăn; muốn ngắt thì Space
            self.hold.press(key, now)
        elif key in ("1", "2", "3", "4", "h"):
            if now < self.busy_until or self.hold.held(now):
                _say("Đang quay — bấm Space để dừng trước")
                return True
            self.busy_until = now + ROTATE_TIMEOUT_S
            self.moved = True
            if key == "h":
                _say("Về HOME (Thủy tinh)...")
                self.comm.send_home()
            else:
                _say(f"Quay tới {WASTE_NAMES[int(key)]}...")
                self.comm.send_rotate(int(key))
        return True

    def tick(self, now: float):
        """Gọi liên tục: gửi lặp JOG khi giữ, gửi dừng khi thả."""
        want = self.hold.held(now)
        if want != self.sent:
            if want and not self.sent:
                self.jog_wait = now + JOG_REPLY_S
            self.sent = want
            self.moved = True
            self.comm.send_jog(want)
            self.last_send = now
        elif want and now - self.last_send >= HEARTBEAT_S:
            self.comm.send_jog(want)
            self.last_send = now
        if self.jog_wait and now >= self.jog_wait:
            self.jog_wait = None
            _say("ESP32 không nhận lệnh quay: chưa nạp firmware mới, máy đang bận, hoặc hỏng dây UART")

    def on_event(self, ev: dict):
        name = ev.get("event")
        if name == "JOG_START":
            self.jog_wait = None
            _say(f"Đang quay {ev.get('dir')}")
        elif name == "JOG_DONE":
            _say("Chạm trần 20s — thả phím rồi nhấn lại" if ev.get("limit") else "Đã dừng")
        elif name in ("ROTATE_DONE", "READY"):
            self.busy_until = 0.0
            pos = ev.get("position")
            self.moved = name != "READY"
            _say(f"Ống đang ở {WASTE_NAMES.get(pos, pos)}")
        elif name == "ERROR":
            self.busy_until = 0.0
            code = ev.get("code")
            _say(f"ESP32 báo lỗi {code}" + (
                " — máy đang KHÓA: dùng phím mũi tên gỡ xoắn dây, đưa ống về Thủy tinh, "
                "thoát rồi chạy mo_khoa.py" if code == "MOTION_FAULT" else ""))


def _say(msg: str):
    print(f"\r{msg}\r\n", end="", flush=True)    # \r\n: terminal đang ở chế độ thô


def _on_signal(signum, frame):
    raise KeyboardInterrupt


def main() -> int:
    import termios
    import tty

    if not sys.stdin.isatty():
        print("Phải chạy trong terminal (ssh -t nếu gọi lệnh trực tiếp).")
        return 1
    if _controller_running():
        print("main_controller đang chạy và giữ cổng UART. Dừng trước:\n  sudo systemctl stop wastedetector")
        return 1

    events: queue.Queue = queue.Queue()
    comm = ESP32Comm()
    comm.on_event = events.put
    if not comm.connect():
        return 1
    print(__doc__.split("\n\n")[2])
    print("\n⚠️  Giữ phím quay là BỎ QUA cảm biến và giới hạn xoắn dây — phải nhìn ống.\n")

    ctl = Controller(comm)
    # Đóng cửa sổ SSH / kill → vẫn vào finally để dừng motor
    signal.signal(signal.SIGHUP, _on_signal)
    signal.signal(signal.SIGTERM, _on_signal)
    fd = sys.stdin.fileno()
    saved = termios.tcgetattr(fd)
    try:
        tty.setraw(fd)
        running = True
        while running:
            if select.select([fd], [], [], 0.02)[0]:
                data = os.read(fd, 256)
                if not data:
                    break                   # terminal đã đóng
                for key in parse_keys(data):
                    running = ctl.on_key(key, time.monotonic())
                    if not running:
                        break
            while not events.empty():
                ctl.on_event(events.get_nowait())
            if running:
                ctl.tick(time.monotonic())
            if comm.reconnect_needed:
                _say("Mất cổng UART — thoát")
                break
    except KeyboardInterrupt:
        pass
    finally:
        ctl.stop()
        try:
            termios.tcsetattr(fd, termios.TCSADRAIN, saved)
        except termios.error:
            pass                            # terminal đã đóng
        comm.disconnect()
    if ctl.moved:
        print(f"Ống có thể chưa ở {WASTE_NAMES[WASTE_GLASS]}. Trước khi cho máy tự chạy lại, nên mở lại "
              "chương trình này và bấm h.")
    print("Chạy lại máy: sudo systemctl start wastedetector")
    return 0


if __name__ == "__main__":
    sys.exit(main())
