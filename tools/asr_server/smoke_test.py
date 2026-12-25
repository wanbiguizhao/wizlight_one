#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
asr_server 冒烟测试：拉起本机服务（--no-engine 降级路径），模拟 ESP32 全流程。

不需要硬件 / sherpa-onnx：
  1) 子进程启动 server.py（临时端口、不加载引擎）
  2) GET /api/v1/asr/health
  3) UDP 广播 discover -> 收 offer
  4) POST /api/v1/asr/recognize（静音 WAV），引擎不可用应返回 503

全部通过输出 PASS，退出码 0。
"""
import json
import socket
import struct
import subprocess
import sys
import time
import urllib.request
import zlib
from pathlib import Path

HTTP_PORT = 18391
UDP_PORT = 38912
ROOT = Path(__file__).resolve().parent


def make_wav():
    pcm = struct.pack("<3200h", *([0] * 3200))
    hdr = b"RIFF" + struct.pack("<I", 36 + len(pcm)) + b"WAVEfmt " + \
        struct.pack("<IHHIIHH", 16, 1, 1, 16000, 32000, 2, 16) + \
        b"data" + struct.pack("<I", len(pcm))
    return hdr + pcm


def main():
    proc = subprocess.Popen(
        [sys.executable, str(ROOT / "server.py"),
         "--http-port", str(HTTP_PORT), "--udp-port", str(UDP_PORT),
         "--no-engine"],
        cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    try:
        time.sleep(1.5)

        # 1) health
        with urllib.request.urlopen(
                f"http://127.0.0.1:{HTTP_PORT}/api/v1/asr/health", timeout=5) as r:
            health = json.loads(r.read().decode())
        assert health["proto"] == "wizasr" and health["ver"] == 1
        assert health["engine_ok"] is False
        print("[ok] health:", health["engine_ok"], health["model_dir"])

        # 2) UDP discover -> offer
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        s.settimeout(3)
        probe = json.dumps({"proto": "wizasr", "ver": 1, "type": "discover",
                             "mac": "aabbccddeeff"}).encode()
        s.sendto(probe, ("255.255.255.255", UDP_PORT))
        data, addr = s.recvfrom(2048)
        offer = json.loads(data.decode())
        assert offer["proto"] == "wizasr" and offer["type"] == "offer"
        assert offer["http_port"] == HTTP_PORT
        print("[ok] offer ->", addr[0], offer["http_port"])
        s.close()

        # 3) recognize（引擎不可用 -> 503）
        wav = make_wav()
        meta = {"proto": "wizasr", "ver": 1, "req_id": "smoke1",
                "rooms": ["客厅", "餐厅"],
                "audio": {"bytes": len(wav) - 44,
                          "crc32": zlib.crc32(wav[44:]) & 0xFFFFFFFF}}
        boundary = "----SmokeBoundary1234"
        body = b"".join([
            f"--{boundary}\r\nContent-Disposition: form-data; name=\"meta\"\r\n"
            f"Content-Type: application/json\r\n\r\n".encode(),
            json.dumps(meta, ensure_ascii=False).encode(),
            f"\r\n--{boundary}\r\nContent-Disposition: form-data; name=\"audio\"; "
            f"filename=\"a.wav\"\r\nContent-Type: audio/wav\r\n\r\n".encode(),
            wav, f"\r\n--{boundary}--\r\n".encode()])
        req = urllib.request.Request(
            f"http://127.0.0.1:{HTTP_PORT}/api/v1/asr/recognize", data=body,
            method="POST", headers={"Content-Type": f"multipart/form-data; boundary={boundary}"})
        try:
            urllib.request.urlopen(req, timeout=5)
            print("[warn] 引擎可用，未走 503 降级分支")
        except urllib.error.HTTPError as e:
            assert e.code == 503, f"expected 503, got {e.code}"
            print("[ok] recognize 503 降级:", json.loads(e.read().decode())["msg"])

        print("RESULT: PASS")
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    main()
