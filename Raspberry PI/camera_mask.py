"""
camera_mask.py — Căn ống về vị trí chuẩn rồi tô xám mọi thứ ngoài lòng ống
==========================================================================

Dùng chung cho lúc tạo dataset (mask_tool.py) và lúc chạy thật, để model luôn
thấy cùng một kiểu ảnh. Vùng che vẽ bằng mask_tool.py, lưu ở camera_mask.json.

Vì sao phải CĂN trước khi che: ống dừng không đều và camera từng bị xê dịch, nên
trong ảnh ống lệch nhau tới vài chục pixel. Căn bằng cách tìm "mốc" (một mẩu ảnh
gắn liền với ống) rồi dịch cả khung cho mốc về đúng chỗ trong ảnh chuẩn.
"""

from __future__ import annotations

import base64
import json

import cv2
import numpy as np

FILL_BGR = (114, 114, 114)
SEARCH_PX = 130          # tìm mốc trong phạm vi ± bấy nhiêu pixel (khung 1280x960)
MIN_ALIGN_SCORE = 0.33   # dưới mức này = không tìm được mốc → không dịch. Ảnh khó nhất trong 271
                         # ảnh đã chụp (tối, chai nặng làm ống nghiêng) đạt 0.34 và vẫn căn đúng


def _edges(img: np.ndarray) -> np.ndarray:
    """Ảnh cạnh trên thang log — ít phụ thuộc ảnh sáng hay tối."""
    gray = cv2.cvtColor(img, cv2.COLOR_BGR2GRAY) if img.ndim == 3 else img
    g = np.log1p(cv2.GaussianBlur(gray, (5, 5), 0).astype(np.float32))
    return cv2.magnitude(cv2.Sobel(g, cv2.CV_32F, 1, 0), cv2.Sobel(g, cv2.CV_32F, 0, 1))


def make_mask(points, ref_frame: np.ndarray, anchor_box) -> dict:
    """points: đỉnh vùng GIỮ LẠI; anchor_box: (x, y, w, h) của mốc. Tọa độ khung đầy đủ."""
    x, y, w, h = (int(v) for v in anchor_box)
    ok, png = cv2.imencode(".png", cv2.cvtColor(ref_frame[y:y + h, x:x + w], cv2.COLOR_BGR2GRAY))
    if not ok:
        raise ValueError("không mã hóa được ảnh mốc")
    return {
        "frame_w": ref_frame.shape[1], "frame_h": ref_frame.shape[0],
        "points": [[int(px), int(py)] for px, py in points],
        "anchor": {"x": x, "y": y, "w": w, "h": h, "png": base64.b64encode(png).decode()},
    }


def save_mask(mask: dict, path: str):
    with open(path, "w", encoding="utf-8") as f:
        json.dump(mask, f, indent=1)


def load_mask(path: str) -> dict:
    """Raise OSError/ValueError/KeyError nếu file thiếu hoặc hỏng."""
    with open(path, "r", encoding="utf-8") as f:
        mask = json.load(f)
    if len(mask["points"]) < 3:
        raise ValueError("vùng che cần ít nhất 3 điểm")
    _anchor_edges(mask)
    return mask


def _anchor_edges(mask: dict) -> np.ndarray:
    raw = np.frombuffer(base64.b64decode(mask["anchor"]["png"]), np.uint8)
    patch = cv2.imdecode(raw, cv2.IMREAD_GRAYSCALE)
    if patch is None:
        raise ValueError("ảnh mốc hỏng")
    return _edges(patch)


def align(frame: np.ndarray, mask: dict) -> tuple[np.ndarray, int, int, float]:
    """(khung đã dịch, dx, dy, điểm khớp). Điểm < MIN_ALIGN_SCORE → giữ nguyên khung."""
    fh, fw = frame.shape[:2]
    if (fw, fh) != (mask["frame_w"], mask["frame_h"]):
        raise ValueError(f"khung {fw}x{fh} khác lúc vẽ vùng che {mask['frame_w']}x{mask['frame_h']}")
    a = mask["anchor"]
    x0, y0 = max(0, a["x"] - SEARCH_PX), max(0, a["y"] - SEARCH_PX)
    x1, y1 = min(fw, a["x"] + a["w"] + SEARCH_PX), min(fh, a["y"] + a["h"] + SEARCH_PX)
    # Bỏ viền 3px: mốc đã cắt sẵn nên cạnh ở mép của nó không đáng tin
    tpl = _anchor_edges(mask)[3:-3, 3:-3]
    res = cv2.matchTemplate(_edges(frame[y0:y1, x0:x1]), tpl, cv2.TM_CCOEFF_NORMED)
    _, score, _, loc = cv2.minMaxLoc(res)
    if score < MIN_ALIGN_SCORE:
        return frame, 0, 0, float(score)
    dx, dy = a["x"] + 3 - (x0 + loc[0]), a["y"] + 3 - (y0 + loc[1])
    moved = cv2.warpAffine(frame, np.float32([[1, 0, dx], [0, 1, dy]]), (fw, fh),
                           flags=cv2.INTER_NEAREST, borderValue=FILL_BGR)
    return moved, dx, dy, float(score)


def fill_outside(frame: np.ndarray, points) -> np.ndarray:
    keep = np.zeros(frame.shape[:2], np.uint8)
    cv2.fillPoly(keep, [np.array(points, np.int32)], 255)
    out = frame.copy()
    out[keep == 0] = FILL_BGR
    return out


def apply_mask(frame: np.ndarray, mask: dict) -> np.ndarray:
    """Căn + che. Gọi trên khung ĐẦY ĐỦ, trước khi cắt ROI."""
    return fill_outside(align(frame, mask)[0], mask["points"])
