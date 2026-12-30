#!/usr/bin/env python3
"""mo_khoa.py — Gỡ chốt MOTION_FAULT của ESP32 từ Pi.

Dùng: sudo systemctl stop wastedetector ; python3 mo_khoa.py

Lệnh KHÔNG quay motor. ESP32 chỉ mở khóa khi cảm biến Thủy tinh đang thấy ống.
Cảm biến không biết dây còn xoắn hay không nên phải có người nhìn và xác nhận.
"""

import queue
import subprocess
import sys
import time

from pi_communication import ESP32Comm
from pi_config import WASTE_GLASS, WASTE_NAMES

TIMEOUT_S = 8.0


def _controller_running() -> bool:
    try:
        return subprocess.run(["pgrep", "-f", "main_controller.py"],
                              stdout=subprocess.DEVNULL).returncode == 0
    except OSError:
        return False


def _names(codes) -> str:
    return ", ".join(WASTE_NAMES.get(c, str(c)) for c in codes) or "không có"


def _explain(st: dict):
    covered = st.get("covered", [])
    others = [c for c in covered if c != WASTE_GLASS and c not in st.get("dead", [])]
    if WASTE_GLASS not in covered:
        print("→ Cảm biến Thủy tinh KHÔNG thấy ống. Nhích ống tới khi đèn module đó báo rồi chạy lại.")
        print("  Ống đúng chỗ mà đèn vẫn không báo: vặn biến trở, kiểm tra dây/tấm phản quang.")
    if others:
        print(f"→ Cảm biến {_names(others)} cũng đang báo có vật: vặn biến trở tới khi hết báo rồi chạy lại.")


def main() -> int:
    if _controller_running():
        print("main_controller đang chạy và giữ cổng UART. Dừng trước:\n  sudo systemctl stop wastedetector")
        return 1

    print("Nhìn tận mắt: (1) dây KHÔNG còn xoắn vòng nào, (2) ống đứng ở ngăn Thủy tinh.")
    if input("Đúng cả hai thì gõ 'ok': ").strip().lower() != "ok":
        print("Đã hủy, chưa gửi gì.")
        return 1

    events: queue.Queue = queue.Queue()
    comm = ESP32Comm()
    comm.on_event = events.put
    if not comm.connect():
        return 1
    try:
        while not events.empty():       # bỏ event cũ, chỉ xét phản hồi của UNLOCK
            events.get_nowait()
        comm.send_unlock()
        status = None
        deadline = time.monotonic() + TIMEOUT_S
        while (left := deadline - time.monotonic()) > 0:
            try:
                ev = events.get(timeout=left)
            except queue.Empty:
                break
            name = ev.get("event")
            if name == "IR_STATUS":
                status = ev
                print(f"\nĐang khóa:              {'CÓ' if ev.get('fault') else 'không'}")
                print(f"Lý do khóa gần nhất:    {ev.get('why', 'không có')}")
                print(f"Cảm biến đang báo:      {_names(ev.get('covered', []))}")
                print(f"Cảm biến đánh dấu chết: {_names(ev.get('dead', []))}\n")
            elif status is not None and name == "READY":
                print("ĐÃ MỞ KHÓA. Chạy lại máy: sudo systemctl start wastedetector")
                return 0
            elif status is not None and name == "ERROR":
                print(f"CHƯA mở được (ESP32 báo {ev.get('code')}).")
                _explain(status)
                return 1
        if status is None:
            print("ESP32 không trả lời lệnh UNLOCK: chưa nạp firmware mới, hoặc hỏng dây UART.")
        else:
            print("ESP32 không báo kết quả. Chạy lại lệnh.")
        return 1
    finally:
        comm.disconnect()


if __name__ == "__main__":
    sys.exit(main())
