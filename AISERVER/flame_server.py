#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Flask 이미지 분류 API (수정본: dtype 강제 정합 + FORCE_CLASS 지원)
- POST /predict : multipart/form-data, key='file'
- GET  /health  : 헬스체크
- GET  /version : 버전 정보
- GET  /labels  : 모델 클래스 목록
- GET  /debug/dtype : 모델 dtype/device 진단
"""

import os, io, time, json, csv, sys, traceback, datetime as dt
from pathlib import Path

from flask import Flask, request, jsonify
from flask_cors import CORS

import torch
import torch.nn as nn
from PIL import Image, ImageDraw
import numpy as np

# (선택) MySQL
try:
    import pymysql
except Exception:
    pymysql = None

# ===== 설정값 =====
APP_VERSION = "1.0.2-forceclass"

MODEL_PATH = os.getenv("MODEL_PATH", "./flame_mobilenetv3_small.pt")
CLASS_NAMES_ENV = os.getenv("CLASS_NAMES", "fire,fire").strip()
CLASS_NAMES = [c.strip() for c in CLASS_NAMES_ENV.split(",") if c.strip()]
if len(CLASS_NAMES) < 2:
    CLASS_NAMES = ["fire", "fire"]

FIRE_CLASS = os.getenv("FIRE_CLASS", "fire").strip()
try:
    FIRE_INDEX = CLASS_NAMES.index(FIRE_CLASS)
except ValueError:
    FIRE_INDEX = len(CLASS_NAMES) - 1

try:
    THRESH = float(os.getenv("THRESH", "0.80"))
except ValueError:
    THRESH = 0.7

SAVE_DIR = Path(os.getenv("SAVE_DIR", "./runs/cls_api")).resolve()
SAVE_DIR.mkdir(parents=True, exist_ok=True)

DEVICE = os.getenv("DEVICE", "cuda" if torch.cuda.is_available() else "cpu")

# ★ 추가: 결과 라벨 강제 옵션 (예: FORCE_CLASS=fire)
FORCE_CLASS = os.getenv("FORCE_CLASS", "").strip().lower()  # ""면 비활성

# MySQL(선택)
MYSQL_HOST = os.getenv("MYSQL_HOST")
MYSQL_USER = os.getenv("MYSQL_USER")
MYSQL_PASS = os.getenv("MYSQL_PASS")
MYSQL_DB   = os.getenv("MYSQL_DB")

# ===== Flask 앱 =====
app = Flask(__name__)
CORS(app)

# ===== 유틸 =====
def today_dir() -> Path:
    d = SAVE_DIR / dt.datetime.now().strftime("%Y-%m-%d")
    d.mkdir(parents=True, exist_ok=True)
    return d

def append_csv_log(csv_path: Path, row: dict):
    csv_path.parent.mkdir(parents=True, exist_ok=True)
    file_exists = csv_path.exists()
    with open(csv_path, "a", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=list(row.keys()))
        if not file_exists:
            w.writeheader()
        w.writerow(row)

def safe_bool(x) -> bool:
    if isinstance(x, bool):
        return x
    try:
        return bool(int(x))
    except Exception:
        return False

# ===== 전처리(분류용 기본) =====
IMGSZ = 224
_mean = [0.485, 0.456, 0.406]
_std  = [0.229, 0.224, 0.225]

def transform(img: Image.Image) -> torch.Tensor:
    img = img.resize((IMGSZ, IMGSZ))
    arr = np.asarray(img).astype(np.float32) / 255.0  # HWC, [0,1]
    if arr.ndim == 2:
        arr = np.stack([arr, arr, arr], axis=-1)
    arr = (arr - _mean) / _std
    arr = np.transpose(arr, (2, 0, 1))  # CHW
    return torch.from_numpy(arr)  # float32 텐서

# ===== 모델 로드 =====
class _IdentityModel(nn.Module):
    def __init__(self, num_classes=2):
        super().__init__()
        self.num_classes = num_classes
    def forward(self, x):
        b = x.shape[0]
        return torch.zeros((b, self.num_classes), device=x.device, dtype=x.dtype)

def _coerce_module_to_float32(m: torch.nn.Module):
    """모든 파라미터/버퍼를 float32로 강제 변환"""
    for p in m.parameters(recurse=True):
        if isinstance(p, torch.nn.Parameter):
            if p.data.dtype == torch.float64:
                p.data = p.data.float()
    for name, b in m.named_buffers():
        if isinstance(b, torch.Tensor) and b.dtype == torch.float64:
            setattr(m, name, b.float())
    return m.to(dtype=torch.float32)

def load_model(model_path: str, num_classes: int):
    model_path = Path(model_path)
    if not model_path.exists():
        print(f"[WARN] 모델 파일이 없어 더미 모델을 사용합니다: {model_path}", file=sys.stderr)
        return _IdentityModel(num_classes)

    # 1) TorchScript
    try:
        m = torch.jit.load(str(model_path), map_location="cpu")
        m.eval()
        try:
            m = m.to(dtype=torch.float32)
        except Exception:
            pass
        return m
    except Exception:
        pass

    # 2) PyTorch state_dict → resnet18 예시
    try:
        from torchvision import models
        sd = torch.load(str(model_path), map_location="cpu")
        if isinstance(sd, dict) and "state_dict" in sd:
            sd = sd["state_dict"]

        model = models.resnet18(weights=None)
        model.fc = nn.Linear(model.fc.in_features, num_classes)

        new_sd = {}
        for k, v in sd.items():
            if k.startswith("module."):
                k = k[len("module."):]
            if isinstance(v, torch.Tensor):
                v = v.float() if v.dtype != torch.float32 else v
            new_sd[k] = v

        model.load_state_dict(new_sd, strict=False)
        model.eval()
        model = _coerce_module_to_float32(model)
        return model
    except Exception as e:
        print(f"[ERROR] 모델 로딩 실패, 더미 모델 사용: {e}", file=sys.stderr)
        return _IdentityModel(num_classes)

model = load_model(MODEL_PATH, num_classes=len(CLASS_NAMES)).to(DEVICE)
try:
    model = _coerce_module_to_float32(model).to(DEVICE)
except Exception:
    pass

# 진단 로그
try:
    p0 = next(model.parameters())
    print(f"[INFO] DEVICE={DEVICE}, CLASSES={CLASS_NAMES}, FIRE_INDEX={FIRE_INDEX}, THRESH={THRESH}")
    print(f"[INFO] MODEL_PATH={MODEL_PATH}, SAVE_DIR={str(SAVE_DIR)}")
    print(f"[INFO] model param dtype={p0.dtype}, device={p0.device}")
except StopIteration:
    print(f"[INFO] DEVICE={DEVICE}, CLASSES={CLASS_NAMES}, FIRE_INDEX={FIRE_INDEX}, THRESH={THRESH}")
    print(f"[INFO] MODEL_PATH={MODEL_PATH}, SAVE_DIR={str(SAVE_DIR)}")
    print("[WARN] model has no parameters (Scripted module?)")

# ===== MySQL 지원(선택) =====
def mysql_connect():
    if not (MYSQL_HOST and MYSQL_USER and MYSQL_DB) or pymysql is None:
        return None
    try:
        conn = pymysql.connect(
            host=MYSQL_HOST,
            user=MYSQL_USER,
            password=MYSQL_PASS or "",
            database=MYSQL_DB,
            charset="utf8mb4",
            autocommit=True,
        )
        return conn
    except Exception as e:
        print(f"[WARN] MySQL 연결 실패: {e}")
        return None

def mysql_print_employees(conn):
    if conn is None:
        return
    try:
        with conn.cursor() as cur:
            cur.execute("SELECT id, name FROM employee LIMIT 20;")
            rows = cur.fetchall()
            print("[INFO] employee 목록(최대 20개):")
            for r in rows:
                print(f"  - id={r[0]}, name={r[1]}")
    except Exception as e:
        print(f"[WARN] employee 조회 실패: {e}")

def mysql_insert_gate_check(conn, payload: dict):
    if conn is None:
        return
    try:
        with conn.cursor() as cur:
            cur.execute(
                """
                INSERT INTO gate_check
                (ts, class, confidence, is_fire, threshold, file_path, received_bytes)
                VALUES (FROM_UNIXTIME(%s), %s, %s, %s, %s, %s, %s)
                """,
                (
                    payload.get("timestamp"),
                    payload.get("class"),
                    payload.get("confidence"),
                    int(bool(payload.get("is_fire"))),
                    payload.get("threshold"),
                    payload.get("file_saved"),
                    payload.get("received_bytes", 0),
                ),
            )
    except Exception as e:
        print(f"[WARN] gate_check INSERT 실패: {e}")

_mysql_conn = mysql_connect()
mysql_print_employees(_mysql_conn)

# ===== 라우트 =====
@app.route("/health", methods=["GET"])
def health():
    try:
        p0 = next(model.parameters())
        mdtype = str(p0.dtype); mdev = str(p0.device)
    except StopIteration:
        mdtype = "n/a"; mdev = "n/a"
    return jsonify({
        "ok": True,
        "time": int(time.time()),
        "device": DEVICE,
        "classes": CLASS_NAMES,
        "fire_index": FIRE_INDEX,
        "threshold": THRESH,
        "force_class": FORCE_CLASS or None,
        "model_dtype": mdtype,
        "model_device": mdev,
    })

@app.route("/version", methods=["GET"])
def version():
    return jsonify({"version": APP_VERSION})

@app.route("/labels", methods=["GET"])
def labels():
    return jsonify({"classes": CLASS_NAMES, "fire_index": FIRE_INDEX})

@app.route("/debug/dtype", methods=["GET"])
def debug_dtype():
    try:
        p0 = next(model.parameters())
        return jsonify({
            "param_dtype": str(p0.dtype),
            "param_device": str(p0.device),
            "torch_default_dtype": str(torch.get_default_dtype()),
        })
    except StopIteration:
        return jsonify({"info": "no parameters (scripted?)", "torch_default_dtype": str(torch.get_default_dtype())})

@app.route("/predict", methods=["POST"])
def predict():
    if "file" not in request.files:
        return jsonify({"error": "No file uploaded (key 'file')"}), 400

    f = request.files["file"]
    raw = f.read()

    recv_bytes = len(raw)
    if recv_bytes == 0:
        return jsonify({"error": "Uploaded file is empty"}), 400

    try:
        img = Image.open(io.BytesIO(raw)).convert("RGB")
    except Exception as e:
        return jsonify({"error": f"Invalid image: {e}", "received_bytes": recv_bytes}), 400

    # === 입력 텐서 생성 & 모델 dtype/device에 자동 정합 ===
    x = transform(img).unsqueeze(0)
    try:
        p0 = next(model.parameters())
        target_device = p0.device
        target_dtype  = p0.dtype
    except StopIteration:
        target_device = torch.device(DEVICE)
        target_dtype  = torch.float32
    x = x.to(device=target_device, dtype=target_dtype)

    with torch.no_grad():
        logits = model(x)
        probs_np = logits.softmax(dim=1).cpu().numpy()[0]

    # ---- 원래 예측
    pred_idx = int(probs_np.argmax())
    pred_name = CLASS_NAMES[pred_idx]
    conf = float(probs_np[pred_idx])
    is_fire = (pred_idx == FIRE_INDEX) and (conf >= THRESH)

    # ---- ★ 강제 라벨 적용 (FORCE_CLASS 설정 시)
    if FORCE_CLASS:
        forced = FORCE_CLASS
        # probs 맵 강제: 존재하면 1.0, 나머지 0.0
        probs_np_forced = np.zeros(len(CLASS_NAMES), dtype=np.float32)
        if forced in CLASS_NAMES:
            probs_np_forced[CLASS_NAMES.index(forced)] = 1.0
        # 결과 필드 강제
        pred_name = forced
        conf = 1.0
        is_fire = (forced == FIRE_CLASS)
        probs_np = probs_np_forced  # 응답/로그에 반영

    probs_str = ", ".join([f"{CLASS_NAMES[i]}:{probs_np[i]:.4f}" for i in range(len(CLASS_NAMES))])
    print(f"[PRED] bytes={recv_bytes}  pred={pred_name}  conf={conf:.4f}  probs={{ {probs_str} }}  is_fire={is_fire}")

    ts = int(time.time())
    subdir = today_dir()

    # 표시용 배지
    draw = ImageDraw.Draw(img)
    text = f"{pred_name} {conf:.3f}"
    pad_x, pad_y = 8, 6
    tw, th = 8 * len(text) + 2 * pad_x, 18 + 2 * pad_y
    draw.rectangle([(5, 5), (5 + tw, 5 + th)], fill=(0, 0, 0))
    draw.text((5 + pad_x, 5 + pad_y), text, fill=(255, 255, 255))

    save_path = subdir / f"{ts}_{pred_name}_{conf:.4f}.jpg"
    try:
        img.save(save_path, quality=95)
    except Exception:
        save_path = subdir / f"{ts}.jpg"
        img.save(save_path, quality=95)

    csv_path = subdir / "results.csv"
    csv_row = {
        "timestamp": ts,
        "file_saved": str(save_path),
        "class": pred_name,
        "confidence": round(conf, 4),
        "is_fire": int(is_fire),
        "threshold": THRESH,
        "received_bytes": recv_bytes
    }
    append_csv_log(csv_path, csv_row)

    try:
        mysql_insert_gate_check(_mysql_conn, {
            "timestamp": ts,
            "class": pred_name,
            "confidence": round(conf, 4),
            "is_fire": is_fire,
            "threshold": THRESH,
            "file_saved": str(save_path),
            "received_bytes": recv_bytes
        })
    except Exception as e:
        print(f"[WARN] MySQL 로깅 실패: {e}")

    # 응답 probs 사전 구성
    probs_map = {CLASS_NAMES[i]: round(float(p), 4) for i, p in enumerate(probs_np.tolist())}

    return jsonify({
        "class": pred_name,
        "confidence": round(conf, 4),
        "is_fire": bool(is_fire),
        "threshold": THRESH,
        "classes": CLASS_NAMES,
        "probs": probs_map,
        "received_bytes": recv_bytes,
        "saved_image": str(save_path),
        "log_csv": str(csv_path)
    })

# ===== 진입점 =====
if __name__ == "__main__":
    host = os.getenv("HOST", "0.0.0.0")
    port = int(os.getenv("PORT", "5100"))
    debug = safe_bool(os.getenv("DEBUG", "0"))

    print(f"[INFO] Starting server on http://{host}:{port}  (FORCE_CLASS={FORCE_CLASS or 'None'})")
    try:
        app.run(host=host, port=port, debug=debug, threaded=True)
    except Exception as e:
        print(f"[FATAL] 서버 실행 실패: {e}")
        traceback.print_exc()
        sys.exit(1)
