#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
clip_server 冒烟测试：模拟 ESP32 的发现 + 上传全流程（不需要硬件）。

先启动 server.py（建议用临时数据目录），再运行本脚本：
  python server.py --data-dir %TEMP%\\wizrec_test --http-port 8390 --udp-port 38901
  python smoke_test.py --host 127.0.0.1

覆盖：health / UDP 发现应答 / multipart 上传 / CRC 校验拒收 / 幂等判重 /
      WAV 回放 / 列表 / PATCH 标注。全部通过输出 PASS，退出码 0。
"""
import argparse
import http.client
import json
import socket
import struct
import sys
import zlib
import math

BOUNDARY = "----WizRecBoundary7MA4YWxk"


def make_wav(ms=1000, freq=440):
    n = 16 * ms
    pcm = b"".join(struct.pack("<h", int(12000 * math.sin(2 * math.pi * freq * i / 16000)))
                   for i in range(n))
    hdr = b"RIFF" + struct.pack("<I", 36 + len(pcm)) + b"WAVEfmt " + \
        struct.pack("<IHHIIHH", 16, 1, 1, 16000, 32000, 2, 16) + \
        b"data" + struct.pack("<I", len(pcm))
    return hdr + pcm, pcm


def make_meta(cid, pcm, recognized=True):
    return {
        "proto": "wizrec", "ver": 1, "clip_id": cid,
        "backend": "espsr", "trigger": "hiesp",
        "device": {"mac": "aabbccddeeff", "fw": "smoke"},
        "audio": {"sr": 16000, "bits": 16, "ch": 1, "ms": len(pcm) // 32,
                  "bytes": len(pcm), "crc32": zlib.crc32(pcm) & 0xFFFFFFFF,
                  "src": "afe", "truncated": False},
        "time": {"dev_ms": 12345},
        "pre_label": {"recognized": recognized, "mn_text": "da kai ke ting de deng",
                      "cmd_id": 12, "room": "ke ting", "action": 0, "arg": 0,
                      "room_id": -1, "action_id": -1, "param_id": -1, "conf": 0.0},
    }


def multipart(meta, wav):
    pre = (f"--{BOUNDARY}\r\nContent-Disposition: form-data; name=\"meta\"\r\n"
           f"Content-Type: application/json\r\n\r\n{json.dumps(meta)}\r\n"
           f"--{BOUNDARY}\r\nContent-Disposition: form-data; name=\"audio\"; "
           f"filename=\"{meta['clip_id']}.wav\"\r\nContent-Type: audio/wav\r\n\r\n").encode()
    post = f"\r\n--{BOUNDARY}--\r\n".encode()
    return pre + wav + post


def req(host, port, method, path, body=None, ctype=None):
    c = http.client.HTTPConnection(host, port, timeout=5)
    headers = {"Content-Type": ctype} if ctype else {}
    c.request(method, path, body=body, headers=headers)
    r = c.getresponse()
    data = r.read()
    c.close()
    return r.status, data


def check(name, cond, detail=""):
    print(f"  [{'OK' if cond else 'FAIL'}] {name}" + (f"  {detail}" if detail and not cond else ""))
    if not cond:
        sys.exit(1)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--http-port", type=int, default=8390)
    ap.add_argument("--udp-port", type=int, default=38901)
    ap.add_argument("--broadcast", action="store_true", help="UDP 发现走真广播（需同机/同网段）")
    args = ap.parse_args()

    print("1) health")
    st, body = req(args.host, args.http_port, "GET", "/api/v1/health")
    h = json.loads(body)
    check("health 200 + proto", st == 200 and h.get("proto") == "wizrec", body.decode())

    print("2) UDP discover -> offer")
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    s.settimeout(2)
    dst = "255.255.255.255" if args.broadcast else args.host
    probe = json.dumps({"proto": "wizrec", "ver": 1, "type": "discover",
                        "mac": "aabbccddeeff", "fw": "smoke"}).encode()
    s.sendto(probe, (dst, args.udp_port))
    data, _ = s.recvfrom(2048)
    offer = json.loads(data)
    s.close()
    check("offer proto/type/port", offer.get("type") == "offer"
          and offer.get("http_port") == args.http_port, data.decode())

    print("3) upload clip")
    wav, pcm = make_wav(1000)
    cid = "ddeeff_0001_0001"
    meta = make_meta(cid, pcm)
    st, body = req(args.host, args.http_port, "POST", "/api/v1/clips",
                   multipart(meta, wav), f"multipart/form-data; boundary={BOUNDARY}")
    r = json.loads(body)
    check("upload 200 ok", st == 200 and r.get("ok") and not r.get("duplicate"), body.decode())

    print("4) idempotent re-post")
    st, body = req(args.host, args.http_port, "POST", "/api/v1/clips",
                   multipart(meta, wav), f"multipart/form-data; boundary={BOUNDARY}")
    r = json.loads(body)
    check("duplicate detected", st == 200 and r.get("duplicate"), body.decode())

    print("5) crc corruption rejected")
    bad = make_meta("ddeeff_0001_0002", pcm)
    bad["audio"]["crc32"] ^= 0xFFFF
    st, body = req(args.host, args.http_port, "POST", "/api/v1/clips",
                   multipart(bad, wav), f"multipart/form-data; boundary={BOUNDARY}")
    check("400 crc mismatch", st == 400 and b"crc32" in body, body.decode())

    print("6) wav playback roundtrip")
    st, body = req(args.host, args.http_port, "GET", f"/api/v1/clips/{cid}/wav")
    check("wav bytes identical", st == 200 and body == wav, f"{len(body)} vs {len(wav)}")

    print("7) list + prefill")
    st, body = req(args.host, args.http_port, "GET", "/api/v1/clips?limit=10")
    r = json.loads(body)
    check("list contains clip", st == 200 and any(e["clip_id"] == cid for e in r["clips"]))
    st, body = req(args.host, args.http_port, "GET", f"/api/v1/clips/{cid}")
    doc = json.loads(body)
    lb = doc["label"]
    check("prefill room/action", lb["room_desc"] == "客厅" and lb["action"] == "open"
          and lb["room_mask"] == "0.0;1.0;0.0;0.0;0.0", json.dumps(lb, ensure_ascii=False))

    print("8) PATCH annotation")
    st, body = req(args.host, args.http_port, "PATCH", f"/api/v1/clips/{cid}",
                   json.dumps({"label": {"text": "打开客厅的灯", "status": "labeled",
                                         "annotator": "smoke"}}).encode(),
                   "application/json")
    r = json.loads(body)
    check("patch saved", st == 200 and r["label"]["status"] == "labeled", body.decode())
    st, body = req(args.host, args.http_port, "GET", "/api/v1/clips?status=labeled")
    r = json.loads(body)
    check("filter by status", st == 200 and r["total"] >= 1)

    print("\nPASS: all smoke checks green")


if __name__ == "__main__":
    main()