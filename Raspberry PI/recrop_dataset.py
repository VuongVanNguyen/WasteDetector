"""
recrop_dataset.py — Cắt lại dataset/ từ dataset_raw/ theo một ROI mới
====================================================================

Mode 3 của pi_camera_classifier.py lưu 2 bản mỗi ảnh: bản đã cắt ROI vào
dataset/<LỚP>/ và khung đầy đủ vào dataset_raw/<LỚP>/. Đổi ROI thì bản cắt cũ
không còn khớp — script này cắt lại TOÀN BỘ từ khung đầy đủ, giữ nguyên tên file.

    python3 recrop_dataset.py [--roi X Y W H] [--classes PET HDPE ...]
                              [--raw THƯ_MỤC] [--out THƯ_MỤC] [--dry-run]

  --roi      ROI dùng để cắt. Bỏ qua = đọc camera_roi.json (cùng thư mục file này).
  --classes  chỉ cắt các lớp này. Bỏ qua = mọi thư mục con của dataset_raw/.
  --raw      nơi chứa khung đầy đủ   (mặc định: dataset_raw/ cạnh file này).
  --out      nơi ghi ảnh đã cắt      (mặc định: dataset/ cạnh file này).
  --dry-run  chỉ in sẽ làm gì, không ghi file.

AN TOÀN: không xóa và không ghi đè. Thư mục lớp đích đã có ảnh → bỏ qua lớp đó và
báo (đổi tên dataset/ cũ thành dataset_old_roi/ trước, rồi chạy lại).
"""

from __future__ import annotations

import argparse
import json
import os
import sys

import cv2

_HERE = os.path.dirname(os.path.abspath(__file__))
_EXTS = (".jpg", ".jpeg", ".png")


def _load_saved_roi(path: str) -> dict:
    with open(path, "r", encoding="utf-8") as f:
        d = json.load(f)
    roi = {k: int(d[k]) for k in ("x", "y", "w", "h")}
    if "frame_w" in d and "frame_h" in d:
        roi["frame_w"], roi["frame_h"] = int(d["frame_w"]), int(d["frame_h"])
    return roi


def _scaled_box(roi: dict, fw: int, fh: int) -> tuple[int, int, int, int]:
    """(x, y, w, h) trong khung fw x fh; co giãn nếu ROI vẽ trên khung kích thước khác."""
    x, y, w, h = roi["x"], roi["y"], roi["w"], roi["h"]
    rw, rh = roi.get("frame_w", fw), roi.get("frame_h", fh)
    if (rw, rh) != (fw, fh):
        sx, sy = fw / rw, fh / rh
        x, y, w, h = round(x * sx), round(y * sy), round(w * sx), round(h * sy)
    return x, y, w, h


def main() -> int:
    ap = argparse.ArgumentParser(description="Cắt lại dataset/ từ dataset_raw/ theo ROI mới")
    ap.add_argument("--roi", nargs=4, type=int, metavar=("X", "Y", "W", "H"))
    ap.add_argument("--classes", nargs="+")
    ap.add_argument("--raw", default=os.path.join(_HERE, "dataset_raw"))
    ap.add_argument("--out", default=os.path.join(_HERE, "dataset"))
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()

    if args.roi:
        roi = dict(zip(("x", "y", "w", "h"), args.roi))
        src = "dòng lệnh --roi"
    else:
        roi_file = os.path.join(_HERE, "camera_roi.json")
        try:
            roi = _load_saved_roi(roi_file)
        except (OSError, ValueError, KeyError) as e:
            print(f"Không đọc được {roi_file} ({e}). Dùng --roi X Y W H.")
            return 1
        src = roi_file
    print(f"ROI: x={roi['x']} y={roi['y']} w={roi['w']} h={roi['h']}   (từ {src})")
    if abs(roi["w"] - roi["h"]) > 0.1 * max(roi["w"], roi["h"]):
        print("⚠️ ROI không vuông — model sẽ cắt giữa, mất phần dư ở cạnh dài.")

    if not os.path.isdir(args.raw):
        print(f"Không có thư mục khung đầy đủ: {args.raw}")
        return 1
    available = sorted(d for d in os.listdir(args.raw) if os.path.isdir(os.path.join(args.raw, d)))
    classes = args.classes or available
    unknown = [c for c in classes if c not in available]
    if unknown:
        print(f"Không có trong {args.raw}: {unknown}. Có: {available}")
        return 1

    total_ok = total_skip = 0
    for cls in classes:
        raw_dir = os.path.join(args.raw, cls)
        out_dir = os.path.join(args.out, cls)
        names = sorted(n for n in os.listdir(raw_dir) if n.lower().endswith(_EXTS))
        if os.path.isdir(out_dir) and any(n.lower().endswith(_EXTS) for n in os.listdir(out_dir)):
            print(f"[{cls}] BỎ QUA: {out_dir} đã có ảnh. Đổi tên/xóa thư mục cũ rồi chạy lại.")
            continue
        ok = bad = 0
        for name in names:
            frame = cv2.imread(os.path.join(raw_dir, name))
            if frame is None:
                print(f"  [{cls}] không đọc được {name} — bỏ qua")
                bad += 1
                continue
            fh, fw = frame.shape[:2]
            x, y, w, h = _scaled_box(roi, fw, fh)
            if x < 0 or y < 0 or w <= 0 or h <= 0 or x + w > fw or y + h > fh:
                print(f"  [{cls}] {name}: ROI ({x},{y},{w},{h}) vượt khung {fw}x{fh} — bỏ qua")
                bad += 1
                continue
            if not args.dry_run:
                os.makedirs(out_dir, exist_ok=True)
                cv2.imwrite(os.path.join(out_dir, name), frame[y:y + h, x:x + w],
                            [cv2.IMWRITE_JPEG_QUALITY, 95])
            ok += 1
        print(f"[{cls}] {'sẽ cắt' if args.dry_run else 'đã cắt'} {ok}/{len(names)} ảnh"
              f"{f', lỗi {bad}' if bad else ''} → {out_dir}")
        total_ok += ok
        total_skip += bad
    print(f"Xong{' (dry-run, chưa ghi gì)' if args.dry_run else ''}: {total_ok} ảnh"
          f"{f', {total_skip} lỗi' if total_skip else ''}.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
