"""
roi_preview.py — Thử một ROI trên MỘT ảnh khung đầy đủ, KHÔNG đụng camera_roi.json
==================================================================================

Dùng khi muốn so sánh vài bộ số x y w h trước khi chốt bằng Mode 2.

    python3 roi_preview.py <x> <y> <w> <h> [ảnh.jpg] [--classify] [--out THƯ_MỤC]

  ảnh.jpg     mặc định roi_frame.jpg (khung 1280x960 do Mode 2 lưu). Phải là
              khung ĐẦY ĐỦ, không phải ảnh đã cắt trong dataset/.
  --classify  chạy thêm model hiện tại trên đúng vùng cắt, in xác suất từng lớp
              (cần openvino + model; không cần camera).
  --out       nơi ghi kết quả (mặc định: cùng thư mục file này).

Ghi ra 2 file:
  roi_preview.jpg      vùng đã cắt — đúng ảnh model sẽ thấy với ROI này.
  roi_preview_box.jpg  khung đầy đủ có vẽ hình chữ nhật xanh — xem ROI nằm đâu.

Lấy ảnh khung đầy đủ: `python3 pi_camera_classifier.py 2`, tới dấu nhắc `x y w h`
bấm Enter trống (hủy, không lưu ROI). Ảnh nằm ở roi_frame.jpg.
"""

from __future__ import annotations

import argparse
import os
import sys

import cv2

_HERE = os.path.dirname(os.path.abspath(__file__))


def main() -> int:
    ap = argparse.ArgumentParser(description="Thử ROI trên một ảnh, không lưu camera_roi.json")
    ap.add_argument("x", type=int)
    ap.add_argument("y", type=int)
    ap.add_argument("w", type=int)
    ap.add_argument("h", type=int)
    ap.add_argument("image", nargs="?", default=os.path.join(_HERE, "roi_frame.jpg"))
    ap.add_argument("--classify", action="store_true", help="chạy model trên vùng cắt")
    ap.add_argument("--out", default=_HERE, help="thư mục ghi kết quả")
    args = ap.parse_args()

    frame = cv2.imread(args.image)
    if frame is None:
        print(f"Không đọc được ảnh: {args.image}")
        return 1
    fh, fw = frame.shape[:2]
    x, y, w, h = args.x, args.y, args.w, args.h
    print(f"Ảnh {args.image}: {fw}x{fh}. Thử ROI x={x} y={y} w={w} h={h} "
          f"(vùng x {x}-{x + w}, y {y}-{y + h})")

    if w <= 0 or h <= 0 or x < 0 or y < 0 or x + w > fw or y + h > fh:
        print(f"ROI nằm ngoài khung {fw}x{fh} — không cắt. Sửa số rồi chạy lại.")
        return 1
    if abs(w - h) > 0.1 * max(w, h):
        print("⚠️ ROI không vuông — model sẽ cắt giữa, mất phần dư ở cạnh dài.")

    os.makedirs(args.out, exist_ok=True)
    crop = frame[y:y + h, x:x + w]
    crop_path = os.path.join(args.out, "roi_preview.jpg")
    box_path = os.path.join(args.out, "roi_preview_box.jpg")
    cv2.imwrite(crop_path, crop, [cv2.IMWRITE_JPEG_QUALITY, 95])
    boxed = frame.copy()
    cv2.rectangle(boxed, (x, y), (x + w - 1, y + h - 1), (0, 255, 0), 3)
    cv2.imwrite(box_path, boxed, [cv2.IMWRITE_JPEG_QUALITY, 90])
    print(f"Vùng cắt ({w}x{h}): {crop_path}")
    print(f"Khung có vẽ ROI:   {box_path}")

    if args.classify:
        from pi_camera_classifier import CameraClassifier   # nạp model nặng nên chỉ khi cần
        from pi_config import WASTE_NAMES
        clf = CameraClassifier(open_camera=False)
        if clf._model is None:
            print("Model không nạp được — xem log phía trên.")
            return 1
        clf._roi = {"x": x, "y": y, "w": w, "h": h}   # chỉ trong bộ nhớ, KHÔNG ghi file
        r = clf.analyze(frame)
        print("Xác suất từng lớp (ROI thử):")
        for name, p in sorted(r["class_probs"].items(), key=lambda kv: -kv[1]):
            print(f"  {name:8s} {p * 100:6.2f}%")
        print(f">> {WASTE_NAMES[r['waste_type']]} ({r['confidence'] * 100:.1f}%)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
