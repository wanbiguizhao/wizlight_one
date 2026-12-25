# -*- coding: utf-8 -*-
"""
asr_server 单元测试（标准库 unittest，无 sherpa-onnx / numpy 依赖）

覆盖：
  * 意图槽位解析（房间/动作/预设/全局/白名单/归一化）
  * 协议校验（proto/ver、WAV 格式、CRC32、字节数）
  * multipart 解析
  * HTTP 路由：health / recognize（mock 引擎注入，含 503 降级分支）
"""
import json
import struct
import threading
import unittest
import urllib.request
import zlib
from http.server import ThreadingHTTPServer
from pathlib import Path

import server as srv
from intent import parse_intent


def make_wav(samples: list[int] | None = None) -> bytes:
    """生成 16k/16bit/mono 静音 WAV（samples 为空则 0.2s 静音）。"""
    samples = samples or [0] * 3200
    pcm = struct.pack(f"<{len(samples)}h", *samples)
    riff = 36 + len(pcm)
    out = b"RIFF" + struct.pack("<I", riff) + b"WAVEfmt "
    out += struct.pack("<IHHIIHH", 16, 1, 1, 16000, 32000, 2, 16)
    out += b"data" + struct.pack("<I", len(pcm)) + pcm
    return out


def make_multipart(meta: dict, wav: bytes, boundary="----TestBoundary1234") -> bytes:
    parts = []
    parts.append(f"--{boundary}\r\nContent-Disposition: form-data; name=\"meta\"\r\n"
                 f"Content-Type: application/json\r\n\r\n".encode())
    parts.append(json.dumps(meta, ensure_ascii=False).encode())
    parts.append(f"\r\n--{boundary}\r\nContent-Disposition: form-data; name=\"audio\"; "
                 f"filename=\"a.wav\"\r\nContent-Type: audio/wav\r\n\r\n".encode())
    parts.append(wav)
    parts.append(f"\r\n--{boundary}--\r\n".encode())
    return b"".join(parts), boundary


class FakeEngine:
    """注入用假引擎：按脚本返回转写文本，可切换不可用。"""
    model_dir = "mock-model"

    def __init__(self, text: str = "", unavailable: bool = False):
        self._text = text
        self._unavailable = unavailable
        self.load_error = "" if not unavailable else "mock unavailable"

    @property
    def available(self):
        return not self._unavailable

    def transcribe(self, wav: bytes):
        if self._unavailable:
            raise srv.EngineUnavailable("mock unavailable")
        return self._text, 0.05


def post_json(url: str, body: bytes, boundary: str) -> tuple[int, dict]:
    req = urllib.request.Request(url, data=body, method="POST", headers={
        "Content-Type": f"multipart/form-data; boundary={boundary}"})
    try:
        with urllib.request.urlopen(req, timeout=5) as r:
            return r.status, json.loads(r.read().decode("utf-8"))
    except urllib.error.HTTPError as e:
        return e.code, json.loads(e.read().decode("utf-8"))


class TestIntent(unittest.TestCase):
    def test_open_room(self):
        r = parse_intent("打开客厅的灯", rooms=["客厅", "餐厅"])
        self.assertTrue(r.recognized)
        self.assertEqual(r.room, "客厅")
        self.assertEqual(r.action, "on")

    def test_close_global(self):
        r = parse_intent("关掉灯")
        self.assertTrue(r.recognized)
        self.assertEqual(r.room, "")
        self.assertEqual(r.action, "off")

    def test_dim(self):
        self.assertEqual(parse_intent("把餐厅灯调亮").action, "dim_up")
        self.assertEqual(parse_intent("卧室灯暗一点").action, "dim_down")

    def test_preset(self):
        r = parse_intent("客厅的灯变成夜灯", rooms=["客厅"])
        self.assertEqual(r.action, "preset")
        self.assertEqual(r.arg, 4)   # 夜灯索引
        r2 = parse_intent("打开暖光")
        self.assertEqual(r2.action, "preset")
        self.assertEqual(r2.arg, 3)

    def test_whitelist_restricts_room(self):
        # 文本含“次卧”，但灯表白名单只有客厅/餐厅 -> 不命中次卧
        r = parse_intent("打开次卧的灯", rooms=["客厅", "餐厅"])
        self.assertEqual(r.room, "")
        self.assertTrue(r.recognized)

    def test_pinyin_room_label(self):
        # 老链路灯表 room 存拼音：拼音标签解析成中文再匹配，回传原始拼音标签
        py = ["zhu wo", "ke ting", "can ting", "zou lang"]
        r = parse_intent("调亮餐厅的灯", rooms=py)
        self.assertEqual(r.room, "can ting")
        self.assertEqual(r.action, "dim_up")
        r2 = parse_intent("客厅灯变成日光", rooms=py)
        self.assertEqual(r2.room, "ke ting")
        self.assertEqual(r2.action, "preset")
        self.assertEqual(r2.arg, 0)

    def test_pinyin_whitelist_restricts(self):
        # 白名单只有客厅拼音，餐厅指令不命中
        r = parse_intent("调亮餐厅的灯", rooms=["ke ting"])
        self.assertEqual(r.room, "")
        self.assertTrue(r.recognized)

    def test_noise_not_recognized(self):
        r = parse_intent("今天天气怎么样")
        self.assertFalse(r.recognized)

    def test_normalize_strips_punct(self):
        r = parse_intent("打开，客厅 的灯！", rooms=["客厅"])
        self.assertEqual(r.room, "客厅")
        self.assertTrue(r.recognized)


class TestValidate(unittest.TestCase):
    def test_proto_ver(self):
        wav = make_wav()
        self.assertIsNone(srv.validate({"proto": "wizasr", "ver": 1}, wav))
        self.assertEqual(srv.validate({"proto": "other", "ver": 1}, wav), "proto/ver mismatch")
        self.assertEqual(srv.validate({"proto": "wizasr", "ver": 9}, wav), "proto/ver mismatch")

    def test_bad_wav(self):
        self.assertEqual(srv.validate({"proto": "wizasr", "ver": 1}, b"not wav"),
                         "not a RIFF/WAVE")

    def test_crc_and_bytes(self):
        wav = make_wav([1, 2, 3, 4])
        pcm = wav[44:]
        crc = zlib.crc32(pcm) & 0xFFFFFFFF
        meta = {"proto": "wizasr", "ver": 1,
                "audio": {"bytes": len(pcm), "crc32": crc}}
        self.assertIsNone(srv.validate(meta, wav))
        bad = dict(meta, audio={"bytes": len(pcm), "crc32": crc ^ 1})
        self.assertEqual(srv.validate(bad, wav), "crc32 mismatch")

    def test_multipart(self):
        wav = make_wav()
        body, boundary = make_multipart({"proto": "wizasr", "ver": 1}, wav)
        fields = srv.parse_multipart(f"multipart/form-data; boundary={boundary}", body)
        self.assertIn("meta", fields)
        self.assertIn("audio", fields)
        self.assertEqual(fields["audio"], wav)


class TestHttp(unittest.TestCase):
    def setUp(self):
        self.engine = FakeEngine(text="打开客厅的灯")
        self.httpd = ThreadingHTTPServer(("127.0.0.1", 0), srv.make_handler(self.engine, None))
        self.port = self.httpd.server_address[1]
        threading.Thread(target=self.httpd.serve_forever, daemon=True).start()

    def tearDown(self):
        self.httpd.shutdown()
        self.httpd.server_close()

    def url(self, path):
        return f"http://127.0.0.1:{self.port}{path}"

    def test_health(self):
        with urllib.request.urlopen(self.url("/api/v1/asr/health"), timeout=5) as r:
            body = json.loads(r.read().decode())
        self.assertEqual(body["proto"], "wizasr")
        self.assertTrue(body["engine_ok"])

    def test_recognize_ok(self):
        wav = make_wav()
        meta = {"proto": "wizasr", "ver": 1, "req_id": "t1", "rooms": ["客厅", "餐厅"]}
        body, boundary = make_multipart(meta, wav)
        code, resp = post_json(self.url("/api/v1/asr/recognize"), body, boundary)
        self.assertEqual(code, 200)
        self.assertTrue(resp["recognized"])
        self.assertEqual(resp["room"], "客厅")
        self.assertEqual(resp["action"], "on")
        self.assertEqual(resp["proto"], "wizasr")
        self.assertEqual(resp["req_id"], "t1")

    def test_recognize_engine_unavailable(self):
        self.engine._unavailable = True
        wav = make_wav()
        meta = {"proto": "wizasr", "ver": 1, "req_id": "t2"}
        body, boundary = make_multipart(meta, wav)
        code, resp = post_json(self.url("/api/v1/asr/recognize"), body, boundary)
        self.assertEqual(code, 503)
        self.assertFalse(resp["ok"])

    def test_recognize_bad_meta(self):
        wav = make_wav()
        body, boundary = make_multipart({"proto": "other", "ver": 1}, wav)
        code, _ = post_json(self.url("/api/v1/asr/recognize"), body, boundary)
        self.assertEqual(code, 400)

    def test_no_route(self):
        req = urllib.request.Request(self.url("/api/v1/asr/nope"), data=b"{}", method="POST")
        try:
            urllib.request.urlopen(req, timeout=5)
        except urllib.error.HTTPError as e:
            self.assertEqual(e.code, 404)
        else:
            self.fail("expected 404")


if __name__ == "__main__":
    unittest.main()
