#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
wizlight 录音采集服务器（本地运行，Python 3.11+ 标准库，零第三方依赖）

功能（对应 docs/voice-upload-requirements.md FR-5/FR-6）：
  * UDP 38901 发现应答：ESP32 广播 discover -> 单播 offer{http_port}
  * POST /api/v1/clips      multipart(meta JSON + WAV)，校验/去重/原子落盘
  * GET  /api/v1/health     存活探测（含磁盘余量）
  * GET  /api/v1/clips      列表（?status=&date=&limit=&offset=）
  * GET  /api/v1/clips/<id> 读元数据+标注
  * GET  /api/v1/clips/<id>/wav  回放音频
  * PATCH /api/v1/clips/<id> 保存标注（等价手改 .json）

存储：数据目录在仓库外（默认 D:\\projects\\esp-projects\\wizlight_data）
  clips/<日期>/<clip_id>.wav + 同名 .json（旁挂标注，纯文本可手改）
  index.jsonl 每段一行摘要；label 字段与 template.csv 列一一对应。

用法：
  python server.py                       # 默认端口/目录
  python server.py --data-dir D:\\data --http-port 8390 --udp-port 38901
首次运行请先以管理员执行 setup_firewall.ps1 放行入站端口。
"""

import argparse
import json
import re
import shutil
import socket
import struct
import sys
import threading
import time
import zlib
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlparse, parse_qs

PROTO = "wizrec"
VER = 1
MAX_BODY = 4 * 1024 * 1024          # 单请求上限 4MB（10s 段 ≈ 313KB，余量充足）
MIN_FREE_GB = 1.0                   # 磁盘水位：低于拒收并在 health 告警
CLIP_ID_RE = re.compile(r"^[A-Za-z0-9_-]{4,64}$")

# 标注词表（与 template.csv 对齐）
ROOMS = ["主卧", "客厅", "餐厅", "走廊", "次卧"]
MODES = ["夜灯", "日灯", "暖光"]
LABEL_FIELDS = ["text", "action", "room_mask", "mode_mask",
                "act_text", "room_desc", "mode_name", "required_words"]
# espsr 房间拼音 -> 中文（voice_commands 常用字典子集）
ROOM_PINYIN = {"zhu wo": "主卧", "ke ting": "客厅", "can ting": "餐厅",
               "zou lang": "走廊", "ci wo": "次卧"}
# light_action_t -> (action, act_text)
ESPSR_ACT = {0: ("open", "打开"), 1: ("close", "关闭"),
             4: ("brighten", "调亮"), 5: ("darken", "调暗")}
# espsr 预设索引（日光/白光/冷光/暖光/夜灯/阅读/关闭）中可映射到模式词表的
ESPSR_PRESET_MODE = {3: "暖光", 4: "夜灯"}


def log(msg: str):
    print(f"[{datetime.now().strftime('%H:%M:%S')}] {msg}", flush=True)


def one_hot(n: int, idx: int) -> str:
    return ";".join("1.0" if i == idx else "0.0" for i in range(n))


def prefill_label(pre: dict, backend: str) -> dict:
    """由识别预标注推导可确定的 label 字段（人工仍需校对/补 text）。"""
    label = {k: "" for k in LABEL_FIELDS}
    label.update(status="unlabeled", annotator="", note="")
    if not pre.get("recognized"):
        return label

    room, action, act_text, mode = "", "", "", ""
    if backend == "ncnn":
        rid, aid, pid = pre.get("room_id", -1), pre.get("action_id", -1), pre.get("param_id", -1)
        if 0 <= rid < len(ROOMS):
            room = ROOMS[rid]
        if aid == 0:
            action, act_text = "open", "打开"
        elif aid == 1:
            action, act_text = "close", "关闭"
        elif aid == 2 and pid in (1, 2):
            action, act_text = ("brighten", "调亮") if pid == 1 else ("darken", "调暗")
        elif aid == 3 and pid in (3, 4, 5):
            action, act_text, mode = "switch_mode", "调成", MODES[pid - 3]
    else:  # espsr / wake_ncnn（wake_ncnn 识别侧也是 ncnn 三头，但 room/action 已映射）
        r = pre.get("room", "")
        room = ROOM_PINYIN.get(r, r if r in ROOMS else "")
        a = pre.get("action", -1)
        if a in ESPSR_ACT:
            action, act_text = ESPSR_ACT[a]
        elif a == 8:  # LIGHT_ACT_PRESET
            m = ESPSR_PRESET_MODE.get(pre.get("arg", -1))
            if m:
                action, act_text, mode = "switch_mode", "调成", m

    if room:
        label["room_desc"] = room
        label["room_mask"] = one_hot(len(ROOMS), ROOMS.index(room))
    if action:
        label["action"], label["act_text"] = action, act_text
    if mode:
        label["mode_name"] = mode
        label["mode_mask"] = one_hot(len(MODES), MODES.index(mode))
    return label


class Store:
    """落盘 + 索引 + 去重（线程安全）。"""

    def __init__(self, root: Path):
        self.root = root
        self.clips = root / "clips"
        self.clips.mkdir(parents=True, exist_ok=True)
        self.index_path = root / "index.jsonl"
        self.lock = threading.Lock()
        self.ids = {}                     # clip_id -> 相对 wav 路径
        if self.index_path.exists():
            for line in self.index_path.read_text(encoding="utf-8").splitlines():
                try:
                    e = json.loads(line)
                    self.ids[e["clip_id"]] = e["wav"]
                except (json.JSONDecodeError, KeyError):
                    continue              # 容忍进程被杀留下的半行
        log(f"storage: {self.root} ({len(self.ids)} clips indexed)")

    def free_gb(self) -> float:
        return shutil.disk_usage(self.root).free / (1024 ** 3)

    def wav_path(self, clip_id: str):
        rel = self.ids.get(clip_id)
        return self.root / rel if rel else None

    def json_path(self, clip_id: str):
        w = self.wav_path(clip_id)
        return w.with_suffix(".json") if w else None

    def save(self, meta: dict, wav: bytes):
        """校验通过后的原子落盘。返回 (response_dict, http_status)。"""
        cid = meta["clip_id"]
        with self.lock:
            if cid in self.ids:
                return {"ok": True, "clip_id": cid, "duplicate": True}, 200
            if self.free_gb() < MIN_FREE_GB:
                return {"ok": False, "msg": "disk low"}, 507

            now = datetime.now().astimezone()
            day = now.strftime("%Y-%m-%d")
            d = self.clips / day
            d.mkdir(parents=True, exist_ok=True)
            wav_rel = f"clips/{day}/{cid}.wav"

            doc = {
                "schema_ver": 1,
                "clip_id": cid,
                "device": {**meta.get("device", {}), "backend": meta.get("backend", "?")},
                "audio": meta.get("audio", {}),
                "time": {"dev_ms": meta.get("time", {}).get("dev_ms", 0),
                         "srv_iso": now.isoformat(timespec="seconds")},
                "trigger": meta.get("trigger", "?"),
                "pre_label": meta.get("pre_label", {}),
                "label": prefill_label(meta.get("pre_label", {}), meta.get("backend", "")),
                "quality": {"clipped": False, "snr_hint": None, "false_wake": None},
            }
            # 原子写：先 .tmp 再 rename，杜绝半截文件
            wt = d / f"{cid}.wav.tmp"
            jt = d / f"{cid}.json.tmp"
            wt.write_bytes(wav)
            jt.write_text(json.dumps(doc, ensure_ascii=False, indent=2), encoding="utf-8")
            wt.replace(d / f"{cid}.wav")
            jt.replace(d / f"{cid}.json")

            entry = {"clip_id": cid, "wav": wav_rel, "date": day,
                     "ms": doc["audio"].get("ms", 0),
                     "backend": doc["device"]["backend"],
                     "trigger": doc["trigger"],
                     "recognized": bool(doc["pre_label"].get("recognized")),
                     "srv_iso": doc["time"]["srv_iso"], "size": len(wav)}
            with self.index_path.open("a", encoding="utf-8") as f:
                f.write(json.dumps(entry, ensure_ascii=False) + "\n")
            self.ids[cid] = wav_rel
            return {"ok": True, "clip_id": cid, "stored_path": wav_rel, "size": len(wav)}, 200

    def list(self, status=None, date=None, limit=100, offset=0):
        with self.lock:
            entries = []
            if self.index_path.exists():
                for line in self.index_path.read_text(encoding="utf-8").splitlines():
                    try:
                        entries.append(json.loads(line))
                    except json.JSONDecodeError:
                        continue
        if date:
            entries = [e for e in entries if e.get("date") == date]
        if status:
            kept = []
            for e in entries:
                jp = self.json_path(e["clip_id"])
                try:
                    st = json.loads(jp.read_text(encoding="utf-8"))["label"]["status"]
                except (OSError, KeyError, json.JSONDecodeError):
                    st = "?"
                if st == status:
                    e["status"] = st
                    kept.append(e)
            entries = kept
        total = len(entries)
        entries = entries[::-1][offset:offset + limit]   # 新段在前
        return {"ok": True, "total": total, "clips": entries}

    def patch_label(self, cid: str, patch: dict):
        jp = self.json_path(cid)
        if not jp:
            return {"ok": False, "msg": "not found"}, 404
        with self.lock:
            doc = json.loads(jp.read_text(encoding="utf-8"))
            allowed = LABEL_FIELDS + ["status", "annotator", "note"]
            for k, v in patch.items():
                if k in allowed and isinstance(v, str):
                    doc["label"][k] = v
            tmp = jp.with_suffix(".json.tmp")
            tmp.write_text(json.dumps(doc, ensure_ascii=False, indent=2), encoding="utf-8")
            tmp.replace(jp)
        return {"ok": True, "clip_id": cid, "label": doc["label"]}, 200


def validate(meta: dict, wav: bytes):
    """协议/格式/完整性校验。返回错误消息或 None。"""
    if meta.get("proto") != PROTO or meta.get("ver") != VER:
        return "proto/ver mismatch"
    cid = meta.get("clip_id", "")
    if not CLIP_ID_RE.match(cid):
        return "bad clip_id"
    if len(wav) < 44 or wav[:4] != b"RIFF" or wav[8:12] != b"WAVE":
        return "not a RIFF/WAVE"
    ch, sr, bits = struct.unpack_from("<H", wav, 22)[0], \
        struct.unpack_from("<I", wav, 24)[0], struct.unpack_from("<H", wav, 34)[0]
    if (ch, sr, bits) != (1, 16000, 16):
        return f"unsupported wav format ch={ch} sr={sr} bits={bits}"
    pcm = wav[44:]
    au = meta.get("audio", {})
    if int(au.get("bytes", -1)) != len(pcm):
        return "pcm bytes mismatch"
    if int(au.get("crc32", -1)) != (zlib.crc32(pcm) & 0xFFFFFFFF):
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


def make_handler(store: Store, args):
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"
        server_version = "WizRec/1.0"

        def log_message(self, fmt, *a):   # 精简默认访问日志
            pass

        def _send(self, code: int, payload: bytes, ctype="application/json; charset=utf-8"):
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)

        def _json(self, code: int, obj):
            self._send(code, json.dumps(obj, ensure_ascii=False).encode("utf-8"))

        # ---- GET ----
        def do_GET(self):
            u = urlparse(self.path)
            q = parse_qs(u.query)
            if u.path == "/api/v1/health":
                free = store.free_gb()
                self._json(200, {"proto": PROTO, "ver": VER, "ok": free >= MIN_FREE_GB,
                                 "clips": len(store.ids), "free_gb": round(free, 2),
                                 "data_dir": str(store.root)})
                return
            if u.path == "/api/v1/clips":
                self._json(200, store.list(
                    status=q.get("status", [None])[0], date=q.get("date", [None])[0],
                    limit=min(int(q.get("limit", ["100"])[0]), 1000),
                    offset=int(q.get("offset", ["0"])[0])))
                return
            m = re.match(r"^/api/v1/clips/([A-Za-z0-9_-]+)(/wav)?$", u.path)
            if m:
                cid, is_wav = m.group(1), m.group(2)
                if is_wav:
                    p = store.wav_path(cid)
                    if p and p.exists():
                        self._send(200, p.read_bytes(), "audio/wav")
                    else:
                        self._json(404, {"ok": False, "msg": "not found"})
                else:
                    p = store.json_path(cid)
                    if p and p.exists():
                        self._send(200, p.read_bytes())
                    else:
                        self._json(404, {"ok": False, "msg": "not found"})
                return
            self._json(404, {"ok": False, "msg": "no route"})

        # ---- POST ----
        def do_POST(self):
            if urlparse(self.path).path != "/api/v1/clips":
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
            err = validate(meta, fields["audio"])
            if err:
                log(f"REJECT {meta.get('clip_id', '?')}: {err}")
                self._json(400, {"ok": False, "msg": err})
                return
            resp, code = store.save(meta, fields["audio"])
            tag = "DUP " if resp.get("duplicate") else "SAVE"
            log(f"{tag} {meta['clip_id']} {meta.get('audio', {}).get('ms', '?')}ms "
                f"backend={meta.get('backend')} recognized={meta.get('pre_label', {}).get('recognized')}")
            self._json(code, resp)

        # ---- PATCH（标注保存） ----
        def do_PATCH(self):
            m = re.match(r"^/api/v1/clips/([A-Za-z0-9_-]+)$", urlparse(self.path).path)
            if not m:
                self._json(404, {"ok": False, "msg": "no route"})
                return
            try:
                n = int(self.headers.get("Content-Length", "0"))
                patch = json.loads(self.rfile.read(n).decode("utf-8"))
                assert isinstance(patch, dict)
            except (ValueError, json.JSONDecodeError, UnicodeDecodeError, AssertionError):
                self._json(400, {"ok": False, "msg": "bad json"})
                return
            resp, code = store.patch_label(m.group(1), patch.get("label", patch))
            self._json(code, resp)

    return Handler


def discovery_responder(args):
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
                                "ip": local_ip, "http_port": args.http_port}).encode()
            s.sendto(offer, addr)
            log(f"offer -> {addr[0]}:{addr[1]} (mac={req.get('mac', '?')})")
        except (json.JSONDecodeError, UnicodeDecodeError):
            continue
        except OSError as e:
            log(f"discovery socket error: {e}")
            time.sleep(1)


def main():
    ap = argparse.ArgumentParser(description="wizlight clip server")
    ap.add_argument("--http-port", type=int, default=8390)
    ap.add_argument("--udp-port", type=int, default=38901)
    ap.add_argument("--data-dir", default=r"D:\projects\esp-projects\wizlight_data")
    ap.add_argument("--no-discovery", action="store_true", help="关闭 UDP 发现应答")
    args = ap.parse_args()

    store = Store(Path(args.data_dir))
    if not args.no_discovery:
        threading.Thread(target=discovery_responder, args=(args,), daemon=True).start()

    httpd = ThreadingHTTPServer(("0.0.0.0", args.http_port), make_handler(store, args))
    httpd.daemon_threads = True
    log(f"HTTP on :{args.http_port}  (health: http://127.0.0.1:{args.http_port}/api/v1/health)")
    log("首次使用请确认防火墙已放行（setup_firewall.ps1），且与 ESP32 同网段无 AP 隔离")
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        log("bye")


if __name__ == "__main__":
    main()