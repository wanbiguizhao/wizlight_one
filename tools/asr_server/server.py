#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
wizlight 局域网 ASR 主机（本地运行，Python 3.11+；引擎 sherpa-onnx 可选）

功能（对应 docs/asr-server-design.md）：
  * UDP 38902 发现应答：ESP32 广播 discover -> 单播 offer{http_port}
  * GET  /api/v1/asr/health      存活/引擎健康探测（含模型/加载错误）
  * POST /api/v1/asr/recognize   multipart(meta JSON + WAV) -> 结构化意图结果

协议：proto=wizasr，ver=1；请求/响应字段只做加法，不删改 v1 字段。
交互形态：同步一句一请求；主机做 ASR + 意图槽位解析，设备拿结果下发灯控。

用法：
  # 用带 sherpa-onnx 的解释器运行（本机为 conda nlp 环境）：
  $env:PYTHONNOUSERSITE=0
  & D:/ProgramData/anaconda3/envs/nlp/python.exe server.py
  # 可选参数：--http-port 8391 --udp-port 38902 --model-dir <SenseVoice 目录>
  #           --archive-dir <录音归档目录> --threads 2 --no-discovery
  首次运行请先以管理员执行 setup_firewall.ps1 放行入站端口。
"""

import argparse
import json
import re
import socket
import struct
import sys
import threading
import time
import zlib
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlparse

from asr_engine import AsrEngine, EngineUnavailable
from intent import parse_intent

PROTO = "wizasr"
VER = 1
MAX_BODY = 4 * 1024 * 1024          # 单请求上限 4MB（10s 段 ≈ 313KB，余量充足）


def log(msg: str):
    print(f"[{datetime.now().strftime('%H:%M:%S')}] {msg}", flush=True)


class Archive:
    """识别录音归档（可选，retraining 用）：WAV + 结果 JSON 原子落盘。"""

    def __init__(self, root: Path):
        self.root = root
        self.root.mkdir(parents=True, exist_ok=True)
        self.lock = threading.Lock()

    def save(self, req_id: str, wav: bytes, meta: dict, result: dict):
        now = datetime.now().astimezone()
        day = now.strftime("%Y-%m-%d")
        d = self.root / day
        d.mkdir(parents=True, exist_ok=True)
        safe = re.sub(r"[^A-Za-z0-9_-]", "_", req_id) or "clip"
        with self.lock:
            wt = d / f"{safe}.wav.tmp"
            jt = d / f"{safe}.json.tmp"
            wt.write_bytes(wav)
            jt.write_text(json.dumps(
                {"schema_ver": 1, "time": now.isoformat(timespec="seconds"),
                 "meta": meta, "result": result},
                ensure_ascii=False, indent=2), encoding="utf-8")
            wt.replace(d / f"{safe}.wav")
            jt.replace(d / f"{safe}.json")


def validate(meta: dict, wav: bytes) -> str | None:
    """协议/格式/完整性校验。返回错误消息或 None。"""
    if meta.get("proto") != PROTO or meta.get("ver") != VER:
        return "proto/ver mismatch"
    if len(wav) < 44 or wav[:4] != b"RIFF" or wav[8:12] != b"WAVE":
        return "not a RIFF/WAVE"
    ch, sr, bits = struct.unpack_from("<H", wav, 22)[0], \
        struct.unpack_from("<I", wav, 24)[0], struct.unpack_from("<H", wav, 34)[0]
    if (ch, sr, bits) != (1, 16000, 16):
        return f"unsupported wav format ch={ch} sr={sr} bits={bits}"
    pcm = wav[44:]
    au = meta.get("audio", {})
    if "bytes" in au and int(au["bytes"]) != len(pcm):
        return "pcm bytes mismatch"
    if "crc32" in au and int(au["crc32"]) != (zlib.crc32(pcm) & 0xFFFFFFFF):
        return "crc32 mismatch"
    if len(pcm) % 2 or len(pcm) == 0:
        return "bad pcm length"
    return None


def parse_multipart(content_type: str, body: bytes):
    """解析本客户端固定格式的 multipart（meta + audio 两部分）。"""
    m = re.search(r'boundary="?([^";]+)"?', content_type)
    if not m:
        return None
    sep = ("--" + m.group(1)).encode()
    fields = {}
    for part in body.split(sep):
        if part in (b"", b"--", b"--\r\n", b"\r\n"):
            continue
        if part.startswith(b"\r\n"):
            part = part[2:]
        head, _, content = part.partition(b"\r\n\r\n")
        if not _:
            continue
        if content.endswith(b"\r\n"):
            content = content[:-2]
        nm = re.search(rb'name="([^"]+)"', head)
        if nm:
            fields[nm.group(1).decode()] = content
    return fields if {"meta", "audio"} <= fields.keys() else None


def make_handler(engine: AsrEngine, archive: Archive | None):
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"
        server_version = "WizAsr/1.0"

        def log_message(self, fmt, *a):
            pass

        def _send(self, code: int, payload: bytes, ctype="application/json; charset=utf-8"):
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)

        def _json(self, code: int, obj):
            self._send(code, json.dumps(obj, ensure_ascii=False).encode("utf-8"))

        def do_GET(self):
            u = urlparse(self.path)
            if u.path == "/api/v1/asr/health":
                self._json(200, {
                    "proto": PROTO, "ver": VER, "ok": engine.available,
                    "engine": "sherpa-onnx-sense-voice",
                    "engine_ok": engine.available,
                    "model_dir": str(engine.model_dir),
                    "load_error": engine.load_error,
                })
                return
            self._json(404, {"ok": False, "msg": "no route"})

        def do_POST(self):
            if urlparse(self.path).path != "/api/v1/asr/recognize":
                self._json(404, {"ok": False, "msg": "no route"})
                return
            try:
                n = int(self.headers.get("Content-Length", "0"))
            except ValueError:
                n = 0
            if n <= 0 or n > MAX_BODY:
                self._json(413, {"ok": False, "msg": "bad length"})
                return
            body = self.rfile.read(n)
            fields = parse_multipart(self.headers.get("Content-Type", ""), body)
            if not fields:
                self._json(400, {"ok": False, "msg": "bad multipart"})
                return
            try:
                meta = json.loads(fields["meta"].decode("utf-8"))
            except (json.JSONDecodeError, UnicodeDecodeError):
                self._json(400, {"ok": False, "msg": "bad meta json"})
                return
            wav = fields["audio"]
            err = validate(meta, wav)
            if err:
                log(f"REJECT {meta.get('req_id', '?')}: {err}")
                self._json(400, {"ok": False, "msg": err})
                return

            rooms = meta.get("rooms") or []
            req_id = meta.get("req_id", "")
            t0 = time.time()
            try:
                text, infer_sec = engine.transcribe(wav)
            except EngineUnavailable as e:
                log(f"engine unavailable: {e}")
                self._json(503, {"proto": PROTO, "ver": VER, "ok": False,
                                  "msg": "engine unavailable", "req_id": req_id})
                return
            except ValueError as e:
                self._json(400, {"ok": False, "msg": f"bad audio: {e}"})
                return
            except Exception as e:  # 推理异常不拖垮服务
                log(f"transcribe error: {e}")
                self._json(500, {"ok": False, "msg": "internal error"})
                return

            intent = parse_intent(text, rooms=rooms)
            result = {
                "proto": PROTO, "ver": VER, "ok": True,
                "recognized": intent.recognized,
                "text": intent.text,
                "room": intent.room,
                "action": intent.action,
                "arg": intent.arg,
                "confidence": round(intent.confidence, 3),
                "engine_ms": round(infer_sec * 1000, 1),
                "req_id": req_id,
            }
            if archive:
                archive.save(req_id, wav, meta, result)
            log(f"ASR {req_id}: text='{text}' room='{intent.room}' "
                f"action={intent.action} arg={intent.arg} "
                f"recognized={intent.recognized} {infer_sec * 1000:.0f}ms")
            self._json(200, result)

    return Handler


def discovery_responder(args, engine: AsrEngine):
    """UDP 发现应答线程：discover -> offer（单播回源地址）。"""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("0.0.0.0", args.udp_port))
    log(f"discovery responder on UDP :{args.udp_port}")
    while True:
        try:
            data, addr = s.recvfrom(2048)
            req = json.loads(data.decode("utf-8"))
            if req.get("proto") != PROTO or req.get("type") != "discover":
                continue
            if req.get("ver") != VER:
                log(f"discover ver mismatch from {addr[0]}, ignored")
                continue
            # 回包源地址取“面向客户端的本机 IP”（多网卡时不会给错网段）
            probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            probe.connect((addr[0], args.udp_port))
            local_ip = probe.getsockname()[0]
            probe.close()
            offer = json.dumps({"proto": PROTO, "ver": VER, "type": "offer",
                                "ip": local_ip, "http_port": args.http_port,
                                "engine_ok": engine.available}).encode()
            s.sendto(offer, addr)
            log(f"offer -> {addr[0]}:{addr[1]} (mac={req.get('mac', '?')})")
        except (json.JSONDecodeError, UnicodeDecodeError):
            continue
        except OSError as e:
            log(f"discovery socket error: {e}")
            time.sleep(1)


def main():
    ap = argparse.ArgumentParser(description="wizlight LAN ASR host")
    ap.add_argument("--http-port", type=int, default=8391)
    ap.add_argument("--udp-port", type=int, default=38902)
    ap.add_argument("--model-dir",
                    default=r"D:\projects\esp-projects\wizlight_one\model"
                             r"\sherpa-onnx-sense-voice-zh-en-ja-ko-yue-int8-2024-07-17")
    ap.add_argument("--archive-dir", default=None, help="识别录音归档目录（可选）")
    ap.add_argument("--threads", type=int, default=2)
    ap.add_argument("--language", default="zh",
                    choices=["auto", "zh", "en", "ko", "ja", "yue"])
    ap.add_argument("--no-discovery", action="store_true", help="关闭 UDP 发现应答")
    ap.add_argument("--no-engine", action="store_true",
                    help="强制不加载引擎（健康检查 engine_ok=false，用于联调降级路径）")
    args = ap.parse_args()

    engine = AsrEngine(args.model_dir, threads=args.threads, language=args.language)
    if args.no_engine:
        log("--no-engine: 引擎未加载，识别请求将返回 503")
    elif not engine.load():
        log(f"引擎加载失败（降级可用）: {engine.load_error}")

    archive = Archive(Path(args.archive_dir)) if args.archive_dir else None

    if not args.no_discovery:
        threading.Thread(target=discovery_responder, args=(args, engine),
                         daemon=True).start()

    httpd = ThreadingHTTPServer(("0.0.0.0", args.http_port), make_handler(engine, archive))
    httpd.daemon_threads = True
    log(f"HTTP on :{args.http_port}  (health: http://127.0.0.1:{args.http_port}/api/v1/asr/health)")
    log("首次使用请确认防火墙已放行（setup_firewall.ps1），且与 ESP32 同网段无 AP 隔离")
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        log("bye")


if __name__ == "__main__":
    main()
