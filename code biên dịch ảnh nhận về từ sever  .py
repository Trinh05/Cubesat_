#!/usr/bin/env python3
"""
1U CubeSat Ground Station — VNU-UET Mission Control Dashboard
Flask + paho-mqtt (EMQX Cloud TLS 8883) + 2-Way TT&C (Telemetry & Telecommand)

Chạy chương trình:
    python ground_station_26.py
    Sau đó mở trình duyệt tại: http://127.0.0.1:5000
"""

import base64
import json
import logging
import math
import os
import ssl
import threading
import time
from datetime import datetime
from typing import Any, Dict, List, Optional

from flask import Flask, jsonify, request, send_from_directory
import paho.mqtt.client as mqtt

# ==============================================================================
# CẤU HÌNH HỆ THỐNG & EMQX CLOUD MQTT (TLS PORT 8883)
# ==============================================================================
MQTT_BROKER = os.environ.get("MQTT_BROKER", "x71f888c.ala.eu-central-1.emqxsl.com")
MQTT_PORT = int(os.environ.get("MQTT_PORT", "8883"))
MQTT_USERNAME = os.environ.get("MQTT_USERNAME", "your-username")
MQTT_PASSWORD = os.environ.get("MQTT_PASSWORD", "your-password")
MQTT_CLIENT_ID = os.environ.get(
    "MQTT_CLIENT_ID", f"uet-ground-station-{int(time.time()) % 100000}"
)

TOPIC_TELEMETRY = os.environ.get("TOPIC_TELEMETRY", "cubesat/nhom-7f29/telemetry")
TOPIC_IMAGE = os.environ.get("TOPIC_IMAGE", "cubesat/nhom-7f29/image")
TOPIC_CMD = os.environ.get("TOPIC_CMD", "cubesat/nhom-7f29/cmd")

# Ngưỡng lọc nhiễu GPS khi cộng dồn quãng đường di chuyển (mét)
MIN_STEP_DISTANCE_M = 1.0     # Bỏ qua trôi GPS < 1m khi đứng yên
MAX_STEP_DISTANCE_M = 500.0   # Bỏ qua bước nhảy đột biến > 500m giữa 2 gói tin
MAX_TRACK_POINTS = 1000       # Giới hạn số điểm lưu trong quỹ đạo

BASE_DIR = os.path.dirname(os.path.abspath(__file__))
STATIC_DIR = os.path.join(BASE_DIR, "static")
LATEST_IMAGE_PATH = os.path.join(STATIC_DIR, "latest.jpg")
os.makedirs(STATIC_DIR, exist_ok=True)

logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s [%(levelname)s] %(message)s",
    datefmt="%H:%M:%S",
)
logger = logging.getLogger("CubeSatGS")

# ==============================================================================
# TRẠNG THÁI DỮ LIỆU CHIA SẺ (THREAD-SAFE)
# ==============================================================================
state_lock = threading.Lock()
mqtt_client: Optional[mqtt.Client] = None

telemetry_state: Dict[str, Any] = {
    "mqtt_connected": False,
    "mqtt_status": "CONNECTING",
    "gnss_fix": False,
    "gnss_status": "WAITING FOR GNSS FIX",
    "lat": None,
    "lng": None,
    "sats": 0,
    "hdop": None,
    "alt": None,
    "speed": None,
    "batt": None,
    "temp": None,
    "rssi": None,
    "imu": {},
    "total_distance_m": 0.0,
    "track": [],
    "packet_count": 0,
    "image_count": 0,
    "image_seq": 0,
    "image_exists": os.path.exists(LATEST_IMAGE_PATH),
    "last_telemetry_time": None,
    "last_image_time": None,
    "raw_last_payload": None,
    "logs": [],
}


def append_log(message: str, level: str = "INFO") -> None:
    """Ghi nhật ký hệ thống hiển thị trên giao diện Dashboard."""
    ts = datetime.now().strftime("%H:%M:%S")
    telemetry_state["logs"].append({"time": ts, "level": level, "msg": message})
    if len(telemetry_state["logs"]) > 40:
        telemetry_state["logs"] = telemetry_state["logs"][-40:]


def safe_float(value: Any) -> Optional[float]:
    if value is None or isinstance(value, bool):
        return None
    try:
        num = float(value)
        if math.isnan(num) or math.isinf(num):
            return None
        return num
    except (ValueError, TypeError):
        return None


def safe_int(value: Any, default: int = 0) -> int:
    if value is None or isinstance(value, bool):
        return default
    try:
        return int(float(value))
    except (ValueError, TypeError):
        return default


def haversine_meters(lat1: float, lng1: float, lat2: float, lng2: float) -> float:
    r_earth = 6371000.0
    phi1 = math.radians(lat1)
    phi2 = math.radians(lat2)
    dphi = math.radians(lat2 - lat1)
    dlambda = math.radians(lng2 - lng1)

    a = (
        math.sin(dphi / 2.0) ** 2
        + math.cos(phi1) * math.cos(phi2) * math.sin(dlambda / 2.0) ** 2
    )
    c = 2.0 * math.atan2(math.sqrt(a), math.sqrt(1.0 - a))
    return r_earth * c


def is_valid_gnss(lat: Optional[float], lng: Optional[float], sats: int) -> bool:
    if sats <= 0:
        return False
    if lat is None or lng is None:
        return False
    if abs(lat) < 1e-5 and abs(lng) < 1e-5:
        return False
    if not (-90.0 <= lat <= 90.0 and -180.0 <= lng <= 180.0):
        return False
    return True


def save_base64_image(payload_bytes: bytes) -> bool:
    try:
        text = payload_bytes.decode("utf-8", errors="ignore").strip()
        if not text:
            return False

        if text.startswith("{"):
            try:
                obj = json.loads(text)
                text = (
                    obj.get("image")
                    or obj.get("img")
                    or obj.get("data")
                    or obj.get("base64")
                    or ""
                )
            except json.JSONDecodeError:
                pass

        if "," in text and text.lower().startswith("data:image"):
            text = text.split(",", 1)[1]

        b64_clean = "".join(text.split())
        pad_len = (-len(b64_clean)) % 4
        if pad_len:
            b64_clean += "=" * pad_len

        img_bytes = base64.b64decode(b64_clean, validate=False)
        if len(img_bytes) < 100:
            logger.warning("Gói ảnh Base64 quá nhỏ (%d bytes), bỏ qua.", len(img_bytes))
            return False

        tmp_path = LATEST_IMAGE_PATH + ".tmp"
        with open(tmp_path, "wb") as f:
            f.write(img_bytes)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp_path, LATEST_IMAGE_PATH)

        with state_lock:
            telemetry_state["image_count"] += 1
            telemetry_state["image_seq"] += 1
            telemetry_state["image_exists"] = True
            telemetry_state["last_image_time"] = datetime.now().strftime("%H:%M:%S")
            append_log(
                f"OV2640 Frame #{telemetry_state['image_count']} ({len(img_bytes) / 1024:.1f} KB)",
                "IMG",
            )
        return True
    except Exception as exc:
        logger.error("Lỗi giải mã ảnh Base64: %s", exc)
        with state_lock:
            append_log(f"Lỗi giải mã ảnh OV2640: {exc}", "ERR")
        return False


def process_telemetry_payload(payload_bytes: bytes) -> None:
    try:
        raw_text = payload_bytes.decode("utf-8", errors="ignore").strip()
        data = json.loads(raw_text)
        if not isinstance(data, dict):
            return
    except json.JSONDecodeError as exc:
        logger.warning("Gói Telemetry không phải JSON hợp lệ: %s", exc)
        return

    gps_sub = data.get("gps") if isinstance(data.get("gps"), dict) else {}

    lat = safe_float(
        data.get("lat", data.get("latitude", gps_sub.get("lat", gps_sub.get("latitude"))))
    )
    lng = safe_float(
        data.get(
            "lng",
            data.get(
                "lon",
                data.get(
                    "longitude",
                    gps_sub.get("lng", gps_sub.get("lon", gps_sub.get("longitude"))),
                ),
            ),
        )
    )
    sats = safe_int(
        data.get("sats", data.get("satellites", gps_sub.get("sats", gps_sub.get("satellites")))),
        default=0,
    )
    hdop = safe_float(data.get("hdop", gps_sub.get("hdop")))
    alt = safe_float(data.get("alt", data.get("altitude", gps_sub.get("alt"))))
    speed = safe_float(data.get("speed", data.get("spd", gps_sub.get("speed"))))
    batt = safe_float(data.get("batt", data.get("voltage", data.get("vbat"))))
    temp = safe_float(data.get("temp", data.get("temperature")))
    rssi = safe_float(data.get("rssi", data.get("csq")))

    imu_data = {}
    for key in ("ax", "ay", "az", "gx", "gy", "gz", "pitch", "roll", "yaw"):
        if key in data and safe_float(data[key]) is not None:
            imu_data[key] = safe_float(data[key])

    gnss_ok = is_valid_gnss(lat, lng, sats)
    now_str = datetime.now().strftime("%H:%M:%S")

    with state_lock:
        telemetry_state["packet_count"] += 1
        telemetry_state["last_telemetry_time"] = now_str
        telemetry_state["sats"] = sats
        telemetry_state["hdop"] = hdop
        telemetry_state["alt"] = alt
        telemetry_state["speed"] = speed
        telemetry_state["batt"] = batt
        telemetry_state["temp"] = temp
        telemetry_state["rssi"] = rssi
        if imu_data:
            telemetry_state["imu"] = imu_data
        telemetry_state["raw_last_payload"] = data

        if gnss_ok and lat is not None and lng is not None:
            telemetry_state["gnss_fix"] = True
            telemetry_state["gnss_status"] = "GNSS 3D FIX LOCKED"
            telemetry_state["lat"] = round(lat, 6)
            telemetry_state["lng"] = round(lng, 6)

            track: List[List[float]] = telemetry_state["track"]
            if not track:
                track.append([lat, lng])
                append_log(f"GNSS Lock tại ({lat:.6f}, {lng:.6f}) | {sats} sats", "GNSS")
            else:
                prev_lat, prev_lng = track[-1]
                step_m = haversine_meters(prev_lat, prev_lng, lat, lng)
                if MIN_STEP_DISTANCE_M <= step_m <= MAX_STEP_DISTANCE_M:
                    track.append([lat, lng])
                    telemetry_state["total_distance_m"] = round(
                        telemetry_state["total_distance_m"] + step_m, 2
                    )
                    if len(track) > MAX_TRACK_POINTS:
                        del track[0]
                    append_log(
                        f"Telemetry #{telemetry_state['packet_count']}: +{step_m:.1f}m | Sats={sats} HDOP={hdop}",
                        "INFO",
                    )
                elif step_m > MAX_STEP_DISTANCE_M:
                    append_log(
                        f"Bỏ qua bước nhảy GPS bất thường ({step_m:.0f}m)", "WARN"
                    )
        else:
            telemetry_state["gnss_fix"] = False
            telemetry_state["gnss_status"] = "WAITING FOR GNSS FIX"
            append_log(
                f"Telemetry #{telemetry_state['packet_count']}: WAITING FOR GNSS FIX (sats={sats})",
                "WARN",
            )


# ==============================================================================
# KẾT NỐI EMQX CLOUD MQTT (TLS PORT 8883)
# ==============================================================================
def on_connect(client, userdata, flags, rc):
    if rc == 0:
        logger.info("Đã kết nối EMQX Cloud MQTT (%s:%d)", MQTT_BROKER, MQTT_PORT)
        client.subscribe([(TOPIC_TELEMETRY, 0), (TOPIC_IMAGE, 0)])
        with state_lock:
            telemetry_state["mqtt_connected"] = True
            telemetry_state["mqtt_status"] = "ONLINE (TLS 8883)"
            append_log(f"MQTT Connected: {TOPIC_TELEMETRY}, {TOPIC_IMAGE}", "OK")
    else:
        logger.error("Kết nối MQTT thất bại (rc=%s)", rc)
        with state_lock:
            telemetry_state["mqtt_connected"] = False
            telemetry_state["mqtt_status"] = f"ERROR (RC={rc})"
            append_log(f"MQTT Connect Failed (rc={rc})", "ERR")


def on_disconnect(client, userdata, rc):
    logger.warning("Mất kết nối MQTT (rc=%s). Đang tự động kết nối lại...", rc)
    with state_lock:
        telemetry_state["mqtt_connected"] = False
        telemetry_state["mqtt_status"] = "RECONNECTING..."
        append_log(f"MQTT Disconnected (rc={rc})", "WARN")


def on_message(client, userdata, msg):
    topic = msg.topic
    if topic == TOPIC_TELEMETRY:
        process_telemetry_payload(msg.payload)
    elif topic == TOPIC_IMAGE:
        save_base64_image(msg.payload)


def start_mqtt_client() -> mqtt.Client:
    global mqtt_client
    if hasattr(mqtt, "CallbackAPIVersion"):
        client = mqtt.Client(
            callback_api_version=mqtt.CallbackAPIVersion.VERSION1,
            client_id=MQTT_CLIENT_ID,
            protocol=mqtt.MQTTv311,
        )
    else:
        client = mqtt.Client(client_id=MQTT_CLIENT_ID, protocol=mqtt.MQTTv311)

    if MQTT_USERNAME:
        client.username_pw_set(MQTT_USERNAME, MQTT_PASSWORD)

    client.tls_set(tls_version=ssl.PROTOCOL_TLS_CLIENT)
    client.on_connect = on_connect
    client.on_disconnect = on_disconnect
    client.on_message = on_message
    client.reconnect_delay_set(min_delay=2, max_delay=30)

    mqtt_client = client

    def _connect_loop():
        try:
            client.connect(MQTT_BROKER, MQTT_PORT, keepalive=60)
            client.loop_forever()
        except Exception as exc:
            logger.error("Không thể kết nối EMQX Cloud (%s:%d): %s", MQTT_BROKER, MQTT_PORT, exc)
            with state_lock:
                telemetry_state["mqtt_connected"] = False
                telemetry_state["mqtt_status"] = "OFFLINE"
                append_log(f"MQTT Error: {exc}", "ERR")

    thread = threading.Thread(target=_connect_loop, daemon=True)
    thread.start()
    return client


# ==============================================================================
# FLASK WEB SERVER & API
# ==============================================================================
app = Flask(__name__, static_folder=STATIC_DIR)


@app.route("/")
def index():
    return send_from_directory(BASE_DIR, "dashboard2.html")


@app.route("/api/telemetry")
@app.route("/api/data")
def api_telemetry():
    with state_lock:
        payload = {
            "mqtt_connected": telemetry_state["mqtt_connected"],
            "mqtt_status": telemetry_state["mqtt_status"],
            "gnss_fix": telemetry_state["gnss_fix"],
            "gnss_status": telemetry_state["gnss_status"],
            "lat": telemetry_state["lat"],
            "lng": telemetry_state["lng"],
            "sats": telemetry_state["sats"],
            "hdop": telemetry_state["hdop"],
            "alt": telemetry_state["alt"],
            "speed": telemetry_state["speed"],
            "batt": telemetry_state["batt"],
            "temp": telemetry_state["temp"],
            "rssi": telemetry_state["rssi"],
            "imu": telemetry_state["imu"],
            "total_distance_m": telemetry_state["total_distance_m"],
            "track": telemetry_state["track"],
            "packet_count": telemetry_state["packet_count"],
            "image_count": telemetry_state["image_count"],
            "image_seq": telemetry_state["image_seq"],
            "image_exists": os.path.exists(LATEST_IMAGE_PATH),
            "last_telemetry_time": telemetry_state["last_telemetry_time"],
            "last_image_time": telemetry_state["last_image_time"],
            "logs": telemetry_state["logs"][-12:],
        }
    return jsonify(payload)


@app.route("/api/cmd", methods=["POST"])
def api_cmd():
    """Nhận lệnh Telecommand từ Web (CAPTURE, AUTO_ON, AUTO_OFF) và đẩy lên MQTT."""
    data = request.get_json(silent=True) or {}
    cmd = str(data.get("cmd", "")).strip().upper()

    if not cmd:
        return jsonify({"status": "error", "message": "Thiếu tham số cmd"}), 400

    with state_lock:
        connected = telemetry_state["mqtt_connected"]

    if not connected or mqtt_client is None:
        with state_lock:
            append_log(f"[TC UPLINK] Lỗi gửi {cmd}: MQTT đang Offline", "ERR")
        return jsonify({"status": "error", "message": "MQTT chưa kết nối"}), 503

    try:
        info = mqtt_client.publish(TOPIC_CMD, cmd, qos=1)
        if info.rc != mqtt.MQTT_ERR_SUCCESS:
            raise RuntimeError(f"MQTT publish rc={info.rc}")

        logger.info("[TC UPLINK] Published '%s' -> %s", cmd, TOPIC_CMD)
        with state_lock:
            append_log(f"[TC UPLINK] Đã gửi lệnh {cmd} tới vệ tinh", "TC")
        return jsonify({"status": "ok", "cmd": cmd, "topic": TOPIC_CMD})
    except Exception as exc:
        logger.error("Lỗi gửi lệnh Telecommand: %s", exc)
        with state_lock:
            append_log(f"[TC UPLINK] Lỗi gửi {cmd}: {exc}", "ERR")
        return jsonify({"status": "error", "message": str(exc)}), 500


@app.route("/api/track/clear", methods=["POST"])
def api_clear_track():
    with state_lock:
        telemetry_state["track"] = []
        telemetry_state["total_distance_m"] = 0.0
        append_log("Đã xóa quỹ đạo GPS và đặt lại quãng đường về 0.0 m", "INFO")
    return jsonify({"status": "ok", "total_distance_m": 0.0, "track": []})


@app.route("/static/<path:filename>")
def serve_static(filename):
    response = send_from_directory(STATIC_DIR, filename)
    response.headers["Cache-Control"] = "no-store, no-cache, must-revalidate, max-age=0"
    return response


if __name__ == "__main__":
    start_mqtt_client()
    logger.info("Khởi động 1U CubeSat Ground Station tại http://0.0.0.0:5000")
    app.run(host="0.0.0.0", port=5000, debug=False, threaded=True)