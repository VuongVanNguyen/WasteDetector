"""
train_tube.py — Train tiếp YOLO26n-cls bằng ảnh trong ống đã che (chạy trên LAPTOP)
==================================================================================

    python train_tube.py D:\\Projects\\WasteDataset --cv     chấm điểm trung thực (4 lượt)
    python train_tube.py D:\\Projects\\WasteDataset          train bản dùng thật + xuất OpenVINO

Cần có trong THƯ_MỤC:
  dataset_masked/<LỚP>/*.jpg   do `mask_tool.py --export` tạo
  objects.csv                  cột `file,object`: ảnh nào chụp vật nào

Vì sao cần objects.csv: nhiều ảnh chụp cùng một chai. Trộn ngẫu nhiên thì chai đó
nằm ở cả train lẫn val, model chỉ cần nhớ mặt chai là đúng → điểm cao ảo. Ở đây
mỗi vật nằm TRỌN trong train hoặc val.

--mpec D:\\Projects\\test  trộn ảnh MPEC cũ vào train. Thiếu nó model QUÊN kiến thức cũ:
      model gốc nhận đúng 14/14 lon Coca đỏ, bản train chỉ bằng ảnh trong ống còn 2/14.

--cv  chia vật thành 4 nhóm; mỗi lượt giấu một nhóm, train phần còn lại, rồi chấm
      trên nhóm bị giấu. Gộp lại = độ chính xác với vật model CHƯA TỪNG thấy.
(không cờ)  train bằng TẤT CẢ ảnh. Không có điểm riêng — điểm tin được là của --cv.
"""

from __future__ import annotations

import argparse
import csv
import os
import random
import shutil
import sys
from collections import Counter, defaultdict

_HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_WEIGHTS = os.path.join(_HERE, "..", "VisualModel", "runsYOLO26n", "classify",
                               "material_yolo26s", "weights", "best.pt")
FOLDS = 4
# Tên lớp → ngăn; phải khớp CAMERA_CLASS_MAP trong pi_config.py
BIN = {"PET": "Nhua", "HDPE": "Nhua", "GLASS": "Thuy tinh", "CARTON": "Giay", "METAL": "Kim loai"}


def load_items(data: str) -> list[tuple[str, str, str]]:
    """[(lớp, tên file, vật)]"""
    with open(os.path.join(data, "objects.csv"), encoding="utf-8-sig", newline="") as f:
        obj = {r["file"].strip(): r["object"].strip() for r in csv.DictReader(f)}
    root, items, missing = os.path.join(data, "dataset_masked"), [], []
    for cls in sorted(os.listdir(root)):
        if cls not in BIN:
            raise SystemExit(f"Lớp lạ: {cls}. Chỉ nhận {sorted(BIN)}")
        for name in sorted(os.listdir(os.path.join(root, cls))):
            if name.lower().endswith((".jpg", ".jpeg", ".png")):
                items.append((cls, name, obj.get(name, "")))
                if not obj.get(name):
                    missing.append(name)
    if missing:
        raise SystemExit(f"{len(missing)} ảnh chưa có trong objects.csv, ví dụ: {missing[:5]}")
    return items


def assign_folds(items) -> dict[tuple[str, str], int]:
    """(lớp, vật) → nhóm. Vật nhiều ảnh xếp trước, vào nhóm đang ít ảnh nhất của lớp."""
    size = Counter((c, o) for c, _, o in items)
    load, fold = defaultdict(lambda: [0] * FOLDS), {}
    for (cls, o), n in sorted(size.items(), key=lambda kv: (-kv[1], kv[0])):
        k = min(range(FOLDS), key=lambda i: load[cls][i])
        fold[cls, o] = k
        load[cls][k] += n
    for cls, sizes in load.items():
        if 0 in sizes:
            raise SystemExit(f"{cls} có ít hơn {FOLDS} vật — không chia nhóm được")
    return fold


def pick_mpec(args) -> list[tuple[str, str]]:
    """[(lớp, đường dẫn)] — tối đa --mpec-n ảnh mỗi lớp, chọn cố định để các lần train so được."""
    if not args.mpec:
        return []
    rows = []
    for cls in sorted(BIN):
        folder = os.path.join(args.mpec, cls)
        names = sorted(n for n in os.listdir(folder) if n.lower().endswith((".jpg", ".jpeg", ".png")))
        names = random.Random(0).sample(names, min(args.mpec_n, len(names)))
        rows += [(cls, os.path.join(folder, n)) for n in names]
    return rows


def build(args, name: str, train, val) -> str:
    data = args.data
    root = os.path.join(data, "train_work", name)
    shutil.rmtree(root, ignore_errors=True)      # thư mục do chính script này sinh ra
    for split, rows in (("train", train), ("val", val)):
        for cls, fname, _ in rows:
            dst = os.path.join(root, split, cls)
            os.makedirs(dst, exist_ok=True)
            for i in range(args.repeat if split == "train" else 1):
                shutil.copy2(os.path.join(data, "dataset_masked", cls, fname), os.path.join(dst, f"{i}_{fname}"))
    for cls, path in pick_mpec(args):
        # Mỗi lớp thêm 1 ảnh vào val chỉ để val đủ lớp như train; điểm --cv không tính ảnh này
        for split in ("train", "val") if not os.path.isdir(os.path.join(root, "val", cls)) else ("train",):
            dst = os.path.join(root, split, cls)
            os.makedirs(dst, exist_ok=True)
            shutil.copy2(path, os.path.join(dst, "mpec_" + os.path.basename(path)))
    return root


def fit(args, root: str, name: str):
    from ultralytics import YOLO
    model = YOLO(args.weights)
    # patience=0 + dùng last.pt: không để tập val chọn hộ epoch đẹp nhất
    extra = {}
    if args.color:
        # Ultralytics tắt hẳn đổi màu khi auto_augment bật, nên phải tắt auto_augment
        extra.update(auto_augment=None, hsv_h=args.color, hsv_s=0.7, hsv_v=0.4)
    if args.lr:
        extra.update(optimizer="AdamW", lr0=args.lr, momentum=0.9)
    if args.freeze:
        extra["freeze"] = args.freeze
    model.train(data=root, **extra, epochs=args.epochs, imgsz=224, batch=32, patience=0, workers=args.workers,
                project=os.path.abspath(os.path.join(args.data, "train_runs")), name=name,
                exist_ok=True, seed=0, plots=False, verbose=False)
    return YOLO(os.path.join(str(model.trainer.save_dir), "weights", "last.pt"))


def cross_validate(args, items) -> None:
    fold, rows = assign_folds(items), []
    for k in range(FOLDS) if args.fold is None else [args.fold]:
        val = [it for it in items if fold[it[0], it[2]] == k]
        train = [it for it in items if fold[it[0], it[2]] != k]
        root = build(args, f"{args.tag}fold{k}", train, val)
        model = fit(args, root, f"{args.tag}fold{k}")
        for cls, fname, o in val:
            r = model.predict(os.path.join(args.data, "dataset_masked", cls, fname), imgsz=224, verbose=False)[0]
            p: dict[str, float] = defaultdict(float)
            for i, v in enumerate(r.probs.data.tolist()):
                p[BIN[r.names[i]]] += v
            best = max(p, key=p.get)
            rows.append((k, cls, o, fname, BIN[cls], best, round(p[best], 3)))
    out = os.path.join(args.data, f"{args.tag}cv_result.csv" if args.fold is None else f"{args.tag}cv_result_fold{args.fold}.csv")
    with open(out, "w", encoding="utf-8-sig", newline="") as f:
        w = csv.writer(f)
        w.writerow(["fold", "class", "object", "file", "true_bin", "pred_bin", "conf"])
        w.writerows(rows)
    report(rows)
    print(f"Chi tiết từng ảnh: {out}")


def report(rows) -> None:
    print("\n=== Trên vật model CHƯA TỪNG thấy ===")
    ok = sum(r[4] == r[5] for r in rows)
    print(f"Đúng ngăn: {ok}/{len(rows)} = {ok / len(rows):.1%}")
    by = defaultdict(list)
    for r in rows:
        by[r[1], r[2]].append(r)
    for (cls, o), rs in sorted(by.items()):
        wrong = Counter(r[5] for r in rs if r[4] != r[5])
        note = "  nhầm sang: " + ", ".join(f"{b} x{n}" for b, n in wrong.most_common()) if wrong else ""
        print(f"  {cls:7s}{o:20s}{sum(r[4] == r[5] for r in rs):3d}/{len(rs):<3d}{note}")


def train_final(args, items) -> None:
    root = build(args, f"{args.tag}final", items, items)   # val chỉ để Ultralytics chạy được
    model = fit(args, root, f"{args.tag}final")
    exported = model.export(format="openvino", imgsz=224)
    out = os.path.join(args.data, "model_for_pi")
    shutil.rmtree(out, ignore_errors=True)
    os.makedirs(out)
    for n in os.listdir(exported):
        ext = os.path.splitext(n)[1]
        if ext in (".xml", ".bin"):
            shutil.copy2(os.path.join(exported, n), os.path.join(out, "best" + ext))
        elif n == "metadata.yaml":
            shutil.copy2(os.path.join(exported, n), out)
    print(f"\nModel cho Pi: {out}\nCác lớp: {list(model.names.values())}")


def main() -> int:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    ap = argparse.ArgumentParser(description="Train YOLO26n-cls bằng ảnh trong ống")
    ap.add_argument("data")
    ap.add_argument("--cv", action="store_true", help="chấm điểm theo vật thay vì train bản dùng thật")
    ap.add_argument("--fold", type=int, choices=range(FOLDS), help="chỉ chạy một lượt của --cv")
    ap.add_argument("--epochs", type=int, default=30)
    ap.add_argument("--workers", type=int, default=2)
    ap.add_argument("--color", type=float, default=0.0, metavar="H",
                    help="đổi màu ngẫu nhiên lúc train, để model bớt dựa vào màu (0.1 = nhẹ, 0.5 = mọi màu)")
    ap.add_argument("--freeze", type=int, default=0, metavar="N", help="khóa N tầng đầu của model (tối đa 10)")
    ap.add_argument("--mpec", metavar="THƯ_MỤC", help="trộn thêm ảnh MPEC (<LỚP>/*.jpg) để model không quên kiến thức cũ")
    ap.add_argument("--mpec-n", type=int, default=150, help="số ảnh MPEC tối đa mỗi lớp")
    ap.add_argument("--repeat", type=int, default=1, help="lặp ảnh trong ống bấy nhiêu lần, để không bị MPEC lấn át")
    ap.add_argument("--lr", type=float, default=0.0, help="tốc độ học (mặc định: Ultralytics tự chọn)")
    ap.add_argument("--tag", default="", help="tiền tố tên kết quả, để so nhiều cách train")
    ap.add_argument("--weights", default=DEFAULT_WEIGHTS)
    args = ap.parse_args()
    items = load_items(args.data)
    print(f"{len(items)} ảnh, số vật mỗi lớp: "
          f"{dict(Counter(c for c, _ in {(c, o) for c, _, o in items}))}")
    (cross_validate if args.cv else train_final)(args, items)
    return 0


if __name__ == "__main__":
    sys.exit(main())
