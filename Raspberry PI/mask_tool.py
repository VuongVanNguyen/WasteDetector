"""
mask_tool.py — Vẽ vùng che bằng chuột, xem thử, rồi xuất dataset đã che
=======================================================================

Chạy trên LAPTOP (cần cửa sổ đồ họa):

    python mask_tool.py D:\\Projects\\WasteDataset            vẽ / sửa vùng che
    python mask_tool.py D:\\Projects\\WasteDataset --export   tạo dataset_masked/

THƯ_MỤC phải có dataset/, dataset_raw/ và camera_roi.json. Vùng che được lưu ở
THƯ_MỤC/camera_mask.json. dataset/ và dataset_raw/ không bao giờ bị sửa.
Chỉ dùng ảnh còn trong dataset/ — ảnh đã xóa ở đó coi như ảnh hỏng, bỏ qua.

CHUỘT   kéo một điểm        di chuyển điểm đó
        click chỗ trống     thêm điểm vào cạnh gần nhất
        click phải          xóa điểm gần nhất
PHÍM    n / b               ảnh kế / ảnh trước (nhảy 5 ảnh)
        p                   bật/tắt xem thử ảnh sau khi che
        + / -               nới rộng / thu hẹp cả vùng
        u                   hoàn tác        c   xóa hết, vẽ lại từ đầu
        s                   lưu             q   thoát (Esc cũng được)
"""

from __future__ import annotations

import argparse
import json
import os
import sys

import cv2
import numpy as np

import camera_mask as cm

WIN = "Ve vung che"
ZOOM = 1.5
GRAB_PX = 12          # bán kính bắt điểm, tính theo pixel màn hình
JUMP = 5
EXTS = (".jpg", ".jpeg", ".png")

# Khởi điểm cho lần chạy đầu — chỉ để có cái mà sửa. Tọa độ trên ảnh chuẩn bên dưới.
DEFAULT_REF = "CARTON/CARTON_20261223_191431_0019.jpg"
DEFAULT_ANCHOR = (423, 298, 85, 110)     # núm đen gắn bên trái ống
DEFAULT_POINTS = [[456, 145], [460, 330], [458, 500], [470, 550], [512, 588], [575, 605],
                  [635, 602], [692, 583], [726, 550], [735, 500], [735, 420], [750, 330], [764, 145]]


def list_images(data: str) -> list[str]:
    """Đường dẫn tương đối LỚP/tên — có ở cả dataset/ lẫn dataset_raw/."""
    raw, crop = os.path.join(data, "dataset_raw"), os.path.join(data, "dataset")
    return [f"{c}/{n}" for c in sorted(os.listdir(raw)) if os.path.isdir(os.path.join(raw, c))
            for n in sorted(os.listdir(os.path.join(raw, c)))
            if n.lower().endswith(EXTS) and os.path.isfile(os.path.join(crop, c, n))]


def read_raw(data: str, rel: str) -> np.ndarray:
    img = cv2.imread(os.path.join(data, "dataset_raw", *rel.split("/")))
    if img is None:
        raise OSError(f"không đọc được {rel}")
    return img


class Editor:
    """Trạng thái vùng che. Điểm lưu theo tọa độ khung đầy đủ của ảnh chuẩn."""

    def __init__(self, points, roi):
        self.points = [list(p) for p in points]
        self.roi = roi
        self.history: list[list] = []
        self.drag: int | None = None
        self.dirty = False

    def to_frame(self, mx, my) -> list[int]:
        x, y, w, h = self.roi
        return [int(min(max(x + mx / ZOOM, x), x + w - 1)), int(min(max(y + my / ZOOM, y), y + h - 1))]

    def _remember(self):
        self.history.append([list(p) for p in self.points])
        self.dirty = True

    def _nearest(self, mx, my):
        if not self.points:
            return None, float("inf")
        scr = (np.array(self.points, float) - self.roi[:2]) * ZOOM
        d = np.hypot(scr[:, 0] - mx, scr[:, 1] - my)
        return int(d.argmin()), float(d.min())

    def _insert_index(self, p) -> int:
        """Vị trí chèn để điểm mới nằm trên cạnh gần nó nhất."""
        n = len(self.points)
        if n < 3:
            return n
        q, best = np.array(p, float), (float("inf"), n)
        for i in range(n):
            a = np.array(self.points[i], float)
            ab = np.array(self.points[(i + 1) % n], float) - a
            t = np.clip(np.dot(q - a, ab) / max(float(ab @ ab), 1e-9), 0, 1)
            best = min(best, (float(np.hypot(*(q - a - t * ab))), i + 1))
        return best[1]

    def on_mouse(self, event, mx, my, flags=0, param=None):
        i, dist = self._nearest(mx, my)
        if event == cv2.EVENT_LBUTTONDOWN:
            self._remember()
            if dist <= GRAB_PX:
                self.drag = i
            else:
                p = self.to_frame(mx, my)
                self.drag = self._insert_index(p)
                self.points.insert(self.drag, p)
        elif event == cv2.EVENT_MOUSEMOVE and self.drag is not None:
            self.points[self.drag] = self.to_frame(mx, my)
        elif event == cv2.EVENT_LBUTTONUP:
            self.drag = None
        elif event == cv2.EVENT_RBUTTONDOWN and self.drag is None and i is not None and dist <= 3 * GRAB_PX:
            self._remember()
            self.points.pop(i)

    def undo(self):
        if self.history:
            self.points = self.history.pop()
            self.drag = None
            self.dirty = True

    def clear(self):
        self._remember()
        self.points = []
        self.drag = None

    def scale(self, px: int):
        """Dời mỗi điểm ra xa (px > 0) / lại gần tâm."""
        if len(self.points) < 3:
            return
        self._remember()
        x, y, w, h = self.roi
        p = np.array(self.points, float)
        v = p - (p.min(0) + p.max(0)) / 2
        p += px * v / np.maximum(np.hypot(v[:, 0], v[:, 1]), 1)[:, None]
        self.points = np.clip(p.round(), [x, y], [x + w - 1, y + h - 1]).astype(int).tolist()

    def render(self, frame, preview: bool, text: str, warn: bool) -> np.ndarray:
        x, y, w, h = self.roi
        if preview and len(self.points) >= 3:
            frame = cm.fill_outside(frame, self.points)
        view = cv2.resize(frame[y:y + h, x:x + w], None, fx=ZOOM, fy=ZOOM)
        if not preview and self.points:
            scr = ((np.array(self.points, float) - [x, y]) * ZOOM).astype(np.int32)
            cv2.polylines(view, [scr], True, (0, 255, 0), 1, cv2.LINE_AA)
            for px, py in scr.tolist():
                cv2.circle(view, (px, py), 5, (0, 0, 255), -1, cv2.LINE_AA)
        bar = np.full((52, view.shape[1], 3), 30, np.uint8)
        cv2.putText(bar, text, (8, 20), cv2.FONT_HERSHEY_SIMPLEX, 0.5,
                    (0, 140, 255) if warn else (255, 255, 255), 1, cv2.LINE_AA)
        cv2.putText(bar, "n/b: doi anh  p: xem thu  +/-: noi/thu  u: hoan tac  c: xoa het  s: LUU  q: thoat",
                    (8, 42), cv2.FONT_HERSHEY_SIMPLEX, 0.45, (170, 170, 170), 1, cv2.LINE_AA)
        return np.vstack([view, bar])


def load_or_default(data: str, path: str) -> dict:
    if os.path.isfile(path):
        return cm.load_mask(path)
    return cm.make_mask(DEFAULT_POINTS, read_raw(data, DEFAULT_REF), DEFAULT_ANCHOR)


def edit(data: str, path: str, roi) -> int:
    images = list_images(data)
    mask = load_or_default(data, path)
    ed = Editor(mask["points"], roi)
    pos, preview, note = images.index(DEFAULT_REF) if DEFAULT_REF in images else 0, False, ""
    loaded = None
    cv2.namedWindow(WIN)
    cv2.setMouseCallback(WIN, ed.on_mouse)
    asked_quit = False
    while True:
        if loaded != pos:
            frame, _, _, score = cm.align(read_raw(data, images[pos]), mask)
            loaded = pos
        warn = score < cm.MIN_ALIGN_SCORE
        text = f"[{pos + 1}/{len(images)}] {images[pos].split('/')[-1]}  {len(ed.points)} diem"
        text += "  KHONG CAN DUOC ONG" if warn else ""
        cv2.imshow(WIN, ed.render(frame, preview, f"{text}  {note}", warn))
        key = cv2.waitKey(20) & 0xFF
        closed = cv2.getWindowProperty(WIN, cv2.WND_PROP_VISIBLE) < 1
        if closed or key in (ord("q"), 27):
            if ed.dirty and not asked_quit and not closed:
                asked_quit, note = True, "CHUA LUU! s = luu, q lan nua = bo"
                continue
            break
        if key == 255:
            continue
        asked_quit, note = False, ""
        if key == ord("n"):
            pos = (pos + JUMP) % len(images)
        elif key == ord("b"):
            pos = (pos - JUMP) % len(images)
        elif key == ord("p"):
            preview = not preview
        elif key in (ord("+"), ord("=")):
            ed.scale(3)
        elif key == ord("-"):
            ed.scale(-3)
        elif key == ord("u"):
            ed.undo()
        elif key == ord("c"):
            ed.clear()
        elif key == ord("s"):
            if len(ed.points) < 3:
                note = "can it nhat 3 diem"
            else:
                mask["points"] = [list(p) for p in ed.points]
                cm.save_mask(mask, path)
                ed.dirty, note = False, "DA LUU"
    cv2.destroyAllWindows()
    if os.path.isfile(path):
        print(f"Vùng che: {path}\nTạo ảnh đã che: python mask_tool.py \"{data}\" --export")
    else:
        print("Chưa lưu gì (phím s để lưu).")
    return 0


def export(data: str, path: str, roi) -> int:
    if not os.path.isfile(path):
        print(f"Chưa có {path} — vẽ và lưu vùng che trước.")
        return 1
    mask = cm.load_mask(path)
    out = os.path.join(data, "dataset_masked")
    if os.path.exists(out):
        print(f"Đã có {out}. Đổi tên hoặc xóa nó rồi chạy lại (script không ghi đè).")
        return 1
    x, y, w, h = roi
    counts: dict[str, int] = {}
    skipped = []
    for rel in list_images(data):
        frame, _, _, score = cm.align(read_raw(data, rel), mask)
        if score < cm.MIN_ALIGN_SCORE:
            skipped.append((rel, score))
            continue
        cls, name = rel.split("/")
        os.makedirs(os.path.join(out, cls), exist_ok=True)
        img = cm.fill_outside(frame, mask["points"])[y:y + h, x:x + w]
        if not cv2.imwrite(os.path.join(out, cls, name), img, [cv2.IMWRITE_JPEG_QUALITY, 95]):
            raise OSError(f"không ghi được {rel} vào {out}")
        counts[cls] = counts.get(cls, 0) + 1
    print(f"Đã tạo {out}")
    for cls, n in counts.items():
        print(f"  {cls}: {n} ảnh")
    if skipped:
        print(f"Bỏ qua {len(skipped)} ảnh không căn được ống:")
        for rel, score in skipped:
            print(f"  {rel} (điểm {score:.2f})")
    return 0


def main() -> int:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")   # console Windows mặc định không in được tiếng Việt
    ap = argparse.ArgumentParser(description="Vẽ vùng che và xuất dataset đã che")
    ap.add_argument("data", help="thư mục chứa dataset/, dataset_raw/, camera_roi.json")
    ap.add_argument("--export", action="store_true", help="tạo dataset_masked/ từ vùng che đã lưu")
    args = ap.parse_args()
    with open(os.path.join(args.data, "camera_roi.json"), "r", encoding="utf-8") as f:
        r = json.load(f)
    roi = tuple(int(r[k]) for k in ("x", "y", "w", "h"))
    path = os.path.join(args.data, "camera_mask.json")
    return (export if args.export else edit)(args.data, path, roi)


if __name__ == "__main__":
    sys.exit(main())
