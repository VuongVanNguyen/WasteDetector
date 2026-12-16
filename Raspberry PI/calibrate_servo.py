"""
calibrate_servo.py — Hiệu chuẩn dải tần âm thanh bằng CHÍNH servo SG90 gõ (không gõ tay)
=========================================================================================

VÌ SAO KHÔNG GÕ TAY
-------------------
Lúc vận hành, âm thanh do servo SG90 gõ với lực/góc cố định, vật nằm trong ống PVC
(ống cộng hưởng) dưới mic M-306. Gõ tay cho phổ khác hẳn → dải tần calibrate bằng tay
lệch so với lúc chạy thật. Script này chạy ĐÚNG quy trình thu của main_controller:
  start_sequence → KNOCK x KNOCK_COUNT qua ESP32 → finish_sequence_segments → analyze_fft
nên mẫu hiệu chuẩn khớp điều kiện vận hành.


CHUẨN BỊ (xem thêm CLAUDE.md)
-----------------------------
1. ESP32 đã nạp firmware, nối UART với Pi (GPIO14/15 ↔ GPIO16/17 + GND), Pi đã reboot sau
   khi bật UART (`ls -l /dev/serial0`).
2. Servo SG90 cấp từ buck 5.2V (có tụ 1000µF), KHÔNG cấp từ USB laptop — dòng giật làm
   polyfuse ngắt, servo tịt từng lúc → số đo sai.
3. Chưa cấp 12V cho DRV8871 nếu chỉ thử gõ: boot-home của ESP32 sẽ báo lỗi (bình thường)
   rồi vẫn nhận KNOCK. Cấp nguồn ESP32 xong CHỜ ~30s cho boot-home chạy hết trước khi
   gõ, nếu không lệnh KNOCK bị trễ và mic thu hụt nhịp.
4. M-306 cắm USB, đã chỉnh gain (alsamixer) để không CLIPPED. Nên đo nhiễu nền trước:
   `python3 pi_audio_classifier.py` → chế độ 3.
5. Đặt vật vào ống ĐÚNG chỗ nó nằm lúc vận hành (dưới servo gõ). Đổi tư thế vật giữa các
   lượt gõ.
6. Không chạy cùng lúc với main_controller (mic + serial chỉ một tiến trình dùng được):
   `sudo systemctl stop wastedetector` nếu đã cài service.


CÁCH DÙNG
---------
  python3 calibrate_servo.py

  1. Hiệu chuẩn MỘT vật liệu    — N lượt × KNOCK_COUNT cú gõ, tính dải tần, lưu
                                  audio_calibration.json (áp dụng ngay cho lần chạy sau).
  2. Hiệu chuẩn CẢ 4 vật liệu   — lần lượt Kim loại, Thủy tinh, Nhựa, Giấy.
  3. Thử phân loại              — servo gõ, in kết quả từng cú + đồng thuận (audio_consensus),
                                  tính độ chính xác nếu bạn khai báo vật liệu đang đặt.
  4. Xem dải tần hiện tại       — kèm cảnh báo dải chồng lấn.

  5. Tính lại dải từ mẫu đã lưu  — sau khi đổi cách tính dải, khỏi gõ lại.

Dải tần mỗi vật liệu = phân vị 5%-95% của tần số chủ đạo các mẫu, nới 10% mỗi phía
(xem ESP32AudioClassifier._make_band). Không dùng trung bình ± 2σ vì một vật lật tư thế
cho nhiều đỉnh phổ khác nhau.
Sau khi calibrate xong cả 4, script in cảnh báo nếu hai dải chồng lấn nhiều — khi đó phân
loại bằng năng lượng dải sẽ nhập nhằng; thu thêm mẫu, đổi vị trí mic hoặc cho camera
gánh phần đó (CAMERA_WEIGHT cao hơn trong pi_config).
"""

from __future__ import annotations

import logging
import sys
from threading import Event

import numpy as np

from pi_config import (
    WASTE_PLASTIC, WASTE_GLASS, WASTE_PAPER, WASTE_METAL, WASTE_NAMES,
    KNOCK_COUNT, KNOCK_INTERVAL_S, AUDIO_SEQUENCE_MARGIN_S,
)
from pi_communication import ESP32Comm
from pi_audio_classifier import ESP32AudioClassifier, AUDIO_SILENT, AUDIO_CLIPPED
from pi_classifier_fusion import ClassifierFusion

# Thứ tự hiệu chuẩn cả 4 (cũng là thứ tự hiển thị)
_MATERIALS = (WASTE_METAL, WASTE_GLASS, WASTE_PLASTIC, WASTE_PAPER)

_DEFAULT_ROUNDS = 8       # số lượt (mỗi lượt KNOCK_COUNT cú) cho 1 vật liệu → 24 mẫu
_MIN_SAMPLES = 6          # ít hơn thế không đủ để tính dải tần
_OVERLAP_WARN = 0.5       # dải chồng lấn > 50% dải hẹp hơn thì cảnh báo

# Chờ KNOCK_DONE cuối — cùng công thức main_controller._KNOCK_TIMEOUT_S
_KNOCK_TIMEOUT_S = KNOCK_COUNT * KNOCK_INTERVAL_S + AUDIO_SEQUENCE_MARGIN_S + 1.0


class KnockRig:
    """ESP32 + mic. run_sequence() = servo gõ KNOCK_COUNT lần, mic thu liên tục."""

    def __init__(self, esp32: ESP32Comm, audio: ESP32AudioClassifier):
        self.esp32 = esp32
        self.audio = audio
        self._events: list[Event] = []
        esp32.on_event = self._on_event

    def _on_event(self, event: dict):
        name = event.get("event")
        if name == "KNOCK_DONE":
            seq, events = event.get("seq"), self._events
            if isinstance(seq, int) and 1 <= seq <= len(events):
                events[seq - 1].set()
        elif name == "ERROR":
            code = str(event.get("code", "UNKNOWN"))
            hint = " (bình thường nếu chưa cấp 12V cho motor)" if code in ("HOME_FAILED", "MOTOR_TIMEOUT") else ""
            print(f"  [ESP32] ERROR: {code}{hint}")

    def run_sequence(self):
        """Gõ + thu 1 lượt. Trả list đoạn THÔ (có thể ngắn hơn KNOCK_COUNT), hoặc None nếu mic lỗi."""
        self._events = [Event() for _ in range(KNOCK_COUNT)]
        if not self.audio.start_sequence(KNOCK_COUNT):      # TRƯỚC send_knock — như vận hành
            return None
        try:
            self.esp32.send_knock(KNOCK_COUNT)
            if not self._events[-1].wait(timeout=_KNOCK_TIMEOUT_S):
                done = sum(e.is_set() for e in self._events)
                print(f"  ⚠ Chỉ nhận {done}/{KNOCK_COUNT} KNOCK_DONE sau {_KNOCK_TIMEOUT_S:.1f}s — "
                      "ESP32 còn bận boot-home, mất UART hoặc servo không gõ?")
            return self.audio.finish_sequence_segments()
        except BaseException:
            self.audio.abort_sequence()
            raise


def _ask_int(prompt: str, default: int) -> int:
    try:
        return max(1, int(input(prompt).strip() or default))
    except ValueError:
        return default


def _choose_material(prompt: str = "Chọn vật liệu") -> int | None:
    print()
    for i, wt in enumerate(_MATERIALS, 1):
        print(f"  {i}. {WASTE_NAMES[wt]}")
    raw = input(f"{prompt} [1-{len(_MATERIALS)}, Enter = hủy]: ").strip()
    if not raw.isdigit() or not 1 <= int(raw) <= len(_MATERIALS):
        return None
    return _MATERIALS[int(raw) - 1]


def calibrate_material(rig: KnockRig, audio: ESP32AudioClassifier, waste_type: int, rounds: int) -> bool:
    """Thu `rounds` lượt (mỗi lượt KNOCK_COUNT cú) → tính dải tần → lưu. True nếu đã lưu."""
    name = WASTE_NAMES[waste_type]
    target = rounds * KNOCK_COUNT
    print(f"\n=== HIỆU CHUẨN: {name} — mục tiêu {target} mẫu ({rounds} lượt × {KNOCK_COUNT} cú) ===")
    print("Đặt vật vào ống, ĐÚNG chỗ nó nằm lúc vận hành. Đổi tư thế vật sau mỗi lượt.")

    samples: list[dict] = []
    while len(samples) < target:
        cmd = input(f"\n[{name} {len(samples)}/{target}] Enter = gõ, q = dừng và dùng số mẫu đã có: ").strip().lower()
        if cmd == "q":
            break
        segments = rig.run_sequence()
        if segments is None:
            print("  Không mở được mic — kiểm tra `arecord -l` / AUDIO_DEVICE_ID. Dừng.")
            return False
        if not segments:
            print("  Không tách được va đập nào (servo không gõ? mic quá xa/gain thấp? ESP32 còn bận?) — thử lại.")
            continue
        for i, seg in enumerate(segments, 1):
            status = audio.check_audio_confidence(seg)
            if status == AUDIO_SILENT:
                print(f"  cú {i}: im lặng — bỏ")
                continue
            if status == AUDIO_CLIPPED:
                print(f"  cú {i}: bị CLIP — giảm gain mic (alsamixer F4), bỏ")
                continue
            a = audio.analyze_fft(seg)
            samples.append({
                "dominant_freq": a["dominant_freq"],
                "sustain_time": a["sustain_time"],
                "energy_bands": {str(k): v for k, v in a["energy_bands"].items()},
            })
            print(f"  cú {i}: {a['dominant_freq']:7.1f} Hz, sustain {a['sustain_time']:.3f}s")
        if len(segments) < KNOCK_COUNT:
            print(f"  (chỉ tách được {len(segments)}/{KNOCK_COUNT} cú)")

    if len(samples) < _MIN_SAMPLES:
        print(f"\nChỉ có {len(samples)} mẫu (< {_MIN_SAMPLES}) — không đủ để tính dải, KHÔNG lưu.")
        return False

    r = audio.apply_calibration(waste_type, samples)
    lo, hi = r["freq_range"]
    print(f"\n>> {name}: {len(samples)} mẫu, tần số {r['avg_freq']:.1f} ± {r['std_freq']:.1f} Hz")
    print(f">> Dải áp dụng:        {lo:.0f} – {hi:.0f} Hz")
    print(f">> Sustain trung bình: {r['avg_sustain']:.3f}s")
    print("   (Tần số TB ± σ chỉ để tham khảo — dải lấy từ phân vị 5%-95% của các mẫu. "
          "σ lớn là bình thường khi vật cho nhiều đỉnh theo tư thế; điều cần xem là dải có "
          "chồng lấn vật liệu khác không — chạy mục 4.)")
    return True


def report_ranges(audio: ESP32AudioClassifier):
    """In dải tần hiện tại của 4 vật liệu + cảnh báo chồng lấn."""
    print("\n=== DẢI TẦN HIỆN TẠI ===")
    for wt in _MATERIALS:
        lo, hi = audio.freq_ranges[wt]
        src = "đã hiệu chuẩn" if str(wt) in audio.calibration_data else "MẶC ĐỊNH (chưa hiệu chuẩn)"
        print(f"  {WASTE_NAMES[wt]:12s} {lo:6.0f} – {hi:6.0f} Hz   [{src}]")

    warned = False
    for i, a in enumerate(_MATERIALS):
        for b in _MATERIALS[i + 1:]:
            (alo, ahi), (blo, bhi) = audio.freq_ranges[a], audio.freq_ranges[b]
            overlap = min(ahi, bhi) - max(alo, blo)
            narrower = min(ahi - alo, bhi - blo)
            if overlap > 0 and overlap > _OVERLAP_WARN * narrower:
                print(f"⚠ {WASTE_NAMES[a]} và {WASTE_NAMES[b]} chồng lấn {overlap:.0f} Hz "
                      f"({overlap / narrower:.0%} dải hẹp hơn) — âm thanh khó phân biệt hai loại này")
                warned = True
    if not warned:
        print("Không có cặp dải nào chồng lấn đáng kể.")


def test_classification(rig: KnockRig, audio: ESP32AudioClassifier, fusion: ClassifierFusion):
    """Servo gõ, in phân loại từng cú + đồng thuận; có khai báo vật liệu thì tính độ chính xác."""
    expected = _choose_material("Vật liệu ĐANG đặt trong ống (để tính độ chính xác)")
    trials = _ask_int("Số lượt thử [mặc định 5]: ", 5)
    exp_name = WASTE_NAMES[expected] if expected else "không khai báo"
    print(f"\n=== THỬ PHÂN LOẠI — {exp_name} — {trials} lượt ===")

    knock_ok = knock_total = trial_ok = trial_total = 0
    for n in range(1, trials + 1):
        input(f"\n[Lượt {n}/{trials}] Enter = gõ: ")
        segments = rig.run_sequence()
        if segments is None:
            print("  Không mở được mic. Dừng.")
            return
        results = []
        for i, seg in enumerate(segments, 1):
            try:
                wt, conf, _ = audio.classify(seg)
            except ValueError as e:
                print(f"  cú {i}: lỗi phân tích ({e})")
                continue
            results.append((wt, conf))
            print(f"  cú {i}: {WASTE_NAMES[wt]:12s} conf={conf:.2f}")
            if expected is not None:
                knock_total += 1
                knock_ok += (wt == expected)
        cons_type, cons_conf = fusion.audio_consensus(results)
        print(f"  >> đồng thuận: {WASTE_NAMES[cons_type]} (conf={cons_conf:.2f})")
        if expected is not None:
            trial_total += 1
            trial_ok += (cons_type == expected)

    if expected is not None and trial_total:
        print(f"\nĐộ chính xác: từng cú {knock_ok}/{knock_total}"
              f" ({knock_ok / max(1, knock_total):.0%}), "
              f"đồng thuận cả lượt {trial_ok}/{trial_total} ({trial_ok / trial_total:.0%})")


def _print_menu():
    print("\n=== HIỆU CHUẨN ÂM THANH BẰNG SERVO ===")
    print("1. Hiệu chuẩn MỘT vật liệu")
    print("2. Hiệu chuẩn CẢ 4 vật liệu (lần lượt)")
    print("3. Thử phân loại (servo gõ)")
    print("4. Xem dải tần hiện tại")
    print("5. Tính lại dải từ mẫu đã lưu (không cần gõ lại)")
    print("q. Thoát")


def main() -> int:
    # classify()/check_audio_confidence() log INFO rất nhiều — ở đây chỉ cần cảnh báo/lỗi
    logging.basicConfig(level=logging.WARNING, format="%(levelname)s %(name)s: %(message)s")

    audio = ESP32AudioClassifier()
    esp32 = ESP32Comm()
    if not esp32.connect():
        print("Không mở được cổng serial ESP32 (xem log ở trên). Kiểm tra /dev/serial0, UART đã bật, "
              "dây TX/RX/GND.")
        return 1
    if not esp32.ping():
        print("ESP32 không trả lời PING. Kiểm tra nguồn ESP32, dây TX/RX (chéo nhau) và GND chung, "
              "và đã CHỜ ~30s sau khi cấp nguồn chưa.")
        esp32.disconnect()
        return 1

    rig = KnockRig(esp32, audio)
    fusion = ClassifierFusion()
    print(f"Đã kết nối ESP32. Mic: {audio.device_id!r} (None = mặc định), "
          f"{audio.sample_rate} Hz, ngưỡng nhiễu {audio.noise_min_threshold:.4f}.")

    try:
        while True:
            _print_menu()
            choice = input("Chọn: ").strip().lower()
            if choice == "q":
                break
            if choice == "1":
                wt = _choose_material()
                if wt is not None:
                    calibrate_material(rig, audio, wt, _ask_int(f"Số lượt [mặc định {_DEFAULT_ROUNDS}]: ", _DEFAULT_ROUNDS))
            elif choice == "2":
                rounds = _ask_int(f"Số lượt MỖI vật liệu [mặc định {_DEFAULT_ROUNDS}]: ", _DEFAULT_ROUNDS)
                for wt in _MATERIALS:
                    if input(f"\nHiệu chuẩn {WASTE_NAMES[wt]}? (Enter = có, n = bỏ qua): ").strip().lower() == "n":
                        continue
                    if not calibrate_material(rig, audio, wt, rounds):
                        if input("Vật liệu này chưa lưu được. Tiếp tục vật liệu kế? (y/n): ").strip().lower() != "y":
                            break
                report_ranges(audio)
            elif choice == "3":
                test_classification(rig, audio, fusion)
            elif choice == "4":
                report_ranges(audio)
            elif choice == "5":
                changed = audio.rebuild_bands()
                print(f"Đã tính lại {len(changed)} vật liệu từ mẫu đã lưu." if changed
                      else "Chưa có mẫu đã lưu nào để tính lại.")
                report_ranges(audio)
    except KeyboardInterrupt:
        print("\nDừng.")
    finally:
        audio.abort_sequence()
        esp32.disconnect()
    return 0


if __name__ == "__main__":
    sys.exit(main())
