#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
clip_server 单元测试 + 进程内集成测试（标准库 unittest，零第三方依赖）。

与 smoke_test.py 的分工：
  * smoke_test  —— 对着"已启动的正式服务器"做端到端冒烟（联调用）；
  * 本文件      —— 自起临时服务器/临时数据目录，逐函数覆盖边界与失败分支，
                   可重复跑、不污染真实数据目录、不占正式端口。

覆盖（对应 docs/voice-upload-requirements.md）：
  validate        FR-3 完整性/协议校验的所有拒收分支
  parse_multipart FR-3 固件固定 multipart 格式解析（含二进制边界）
  prefill_label   FR-6 espsr / ncnn 预标注推导
  Store           FR-5/6 原子落盘、幂等去重、索引容错、列表过滤、标注保存
  HTTP 集成       FR-5 全部端点 + 错误码
  UDP 发现        FR-2 offer 应答 / 版本不符忽略 / 垃圾包容错
  export.py       FR-6 导出与 template.csv 列同构、状态准入、空集退出码
  固件契约        tests/host/out/*.wav（C host 测试产物）必须能通过 validate

运行：
  cd tools/clip_server
  python -m unittest test_clip_server -v          # 全部
  python -m unittest test_clip_server.TestValidate -v   # 单类
固件契约用例需要先跑 tests/host/run_host_tests.sh 生成 fixture，否则自动 skip。
"""
import http.client
import json
import math
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import zlib
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

import server
from smoke_test import BOUNDARY, make_meta, make_wav, multipart, req

REPO_ROOT = Path(__file__).resolve().parents[2]
FIXTURE_DIR = REPO_ROOT / "tests" / "host" / "out"

# 测试进程内静音服务器日志（Store/discovery 都会打日志，避免淹没 unittest 输出）
server.log = lambda msg: None


def multipart_raw(meta_bytes: bytes, wav: bytes) -> bytes:
    """meta 部分为原始字节（构造非法 JSON 等坏请求用），格式与固件一致。"""
    pre = (f"--{BOUNDARY}\r\nContent-Disposition: form-data; name=\"meta\"\r\n"
           f"Content-Type: application/json\r\n\r\n").encode()
    mid = (f"\r\n--{BOUNDARY}\r\nContent-Disposition: form-data; name=\"audio\"; "
           f"filename=\"x.wav\"\r\nContent-Type: audio/wav\r\n\r\n").encode()
    post = f"\r\n--{BOUNDARY}--\r\n".encode()
    return pre + meta_bytes + mid + wav + post


def pcm_of(ms=100, freq=440, amp=12000):
    n = 16 * ms
    return b"".join(struct.pack("<h", int(amp * math.sin(2 * math.pi * freq * i / 16000)))
                    for i in range(n))


def wav_of(pcm: bytes) -> bytes:
    hdr = b"RIFF" + struct.pack("<I", 36 + len(pcm)) + b"WAVEfmt " + \
        struct.pack("<IHHIIHH", 16, 1, 1, 16000, 32000, 2, 16) + \
        b"data" + struct.pack("<I", len(pcm))
    return hdr + pcm


def meta_of(cid, pcm, **over):
    m = make_meta(cid, pcm)
    m["audio"]["bytes"] = len(pcm)
    m["audio"]["crc32"] = zlib.crc32(pcm) & 0xFFFFFFFF
    m.update(over)
    return m


# ---------------------------------------------------------------------------
# 1. validate：FR-3 校验的每个拒收分支
# ---------------------------------------------------------------------------
class TestValidate(unittest.TestCase):
    def setUp(self):
        self.pcm = pcm_of(100)
        self.wav = wav_of(self.pcm)
        self.meta = meta_of("ddeeff_0001_0001", self.pcm)

    def test_valid_passes(self):
        self.assertIsNone(server.validate(self.meta, self.wav))

    def test_proto_mismatch(self):
        self.meta["proto"] = "other"
        self.assertIn("proto", server.validate(self.meta, self.wav))

    def test_ver_mismatch(self):
        self.meta["ver"] = 2
        self.assertIn("ver", server.validate(self.meta, self.wav))

    def test_bad_clip_id(self):
        for cid in ("abc", "", "../evil", "a" * 65, "bad id!", "带中文"):
            self.meta["clip_id"] = cid
            self.assertEqual("bad clip_id", server.validate(self.meta, self.wav),
                             f"clip_id={cid!r} 应被拒")

    def test_not_riff(self):
        self.assertIn("RIFF", server.validate(self.meta, b"NOTAWAVFILE" + self.wav[11:]))
        self.assertIn("RIFF", server.validate(self.meta, b"short"))

    def test_unsupported_format(self):
        bad = bytearray(self.wav)
        struct.pack_into("<I", bad, 24, 8000)          # 采样率 8k
        self.assertIn("unsupported", server.validate(self.meta, bytes(bad)))

    def test_pcm_bytes_mismatch(self):
        self.meta["audio"]["bytes"] = len(self.pcm) - 2
        self.assertEqual("pcm bytes mismatch", server.validate(self.meta, self.wav))

    def test_crc_mismatch(self):
        self.meta["audio"]["crc32"] ^= 0xFFFF
        self.assertEqual("crc32 mismatch", server.validate(self.meta, self.wav))

    def test_odd_pcm_length(self):
        pcm = b"\x01\x02\x03"                          # 奇数字节，非整样本
        m = meta_of("ddeeff_0001_0002", pcm)
        self.assertEqual("bad pcm length", server.validate(m, wav_of(pcm)))

    def test_empty_pcm(self):
        m = meta_of("ddeeff_0001_0003", b"")
        self.assertEqual("bad pcm length", server.validate(m, wav_of(b"")))


# ---------------------------------------------------------------------------
# 2. parse_multipart：固件固定格式（rec_upload.c post_clip）
# ---------------------------------------------------------------------------
class TestParseMultipart(unittest.TestCase):
    CT = f"multipart/form-data; boundary={BOUNDARY}"

    def test_firmware_format_roundtrip(self):
        pcm = pcm_of(50)
        meta = meta_of("ddeeff_0001_0001", pcm)
        fields = server.parse_multipart(self.CT, multipart(meta, wav_of(pcm)))
        self.assertIsNotNone(fields)
        self.assertEqual(json.loads(fields["meta"]), meta)
        self.assertEqual(fields["audio"], wav_of(pcm))

    def test_pcm_ending_with_crlf_not_stripped(self):
        # PCM 尾部恰好是 \r\n：分隔符 CRLF 与数据 CRLF 不能混淆（CRC 会兜底，
        # 但解析层就必须切对，否则固件合法数据被误拒）
        pcm = pcm_of(50) + b"\r\n"
        meta = meta_of("ddeeff_0001_0002", pcm)
        fields = server.parse_multipart(self.CT, multipart(meta, wav_of(pcm)))
        self.assertEqual(fields["audio"], wav_of(pcm))

    def test_quoted_boundary(self):
        pcm = pcm_of(20)
        meta = meta_of("ddeeff_0001_0003", pcm)
        ct = f'multipart/form-data; boundary="{BOUNDARY}"'
        self.assertIsNotNone(server.parse_multipart(ct, multipart(meta, wav_of(pcm))))

    def test_missing_boundary(self):
        self.assertIsNone(server.parse_multipart("multipart/form-data", b"whatever"))

    def test_missing_part(self):
        body = (f"--{BOUNDARY}\r\nContent-Disposition: form-data; name=\"meta\"\r\n"
                f"\r\n{{}}\r\n--{BOUNDARY}--\r\n").encode()
        self.assertIsNone(server.parse_multipart(self.CT, body))

    def test_garbage_body(self):
        self.assertIsNone(server.parse_multipart(self.CT, b"\x00\x01\x02"))


# ---------------------------------------------------------------------------
# 3. prefill_label：FR-6 预标注推导（espsr / ncnn 两条映射路径）
# ---------------------------------------------------------------------------
class TestPrefillLabel(unittest.TestCase):
    def test_one_hot(self):
        self.assertEqual(server.one_hot(5, 1), "0.0;1.0;0.0;0.0;0.0")
        self.assertEqual(server.one_hot(3, 0), "1.0;0.0;0.0")

    def test_unrecognized_stays_empty(self):
        lb = server.prefill_label({"recognized": False, "room": "ke ting", "action": 0}, "espsr")
        self.assertEqual(lb["status"], "unlabeled")
        for k in server.LABEL_FIELDS:
            self.assertEqual(lb[k], "", f"未识别段 {k} 应为空")

    def test_espsr_open(self):
        lb = server.prefill_label({"recognized": True, "room": "ke ting", "action": 0}, "espsr")
        self.assertEqual(lb["action"], "open")
        self.assertEqual(lb["act_text"], "打开")
        self.assertEqual(lb["room_desc"], "客厅")
        self.assertEqual(lb["room_mask"], "0.0;1.0;0.0;0.0;0.0")
        self.assertEqual(lb["mode_name"], "")

    def test_espsr_all_actions(self):
        for act, want in ((0, "open"), (1, "close"), (4, "brighten"), (5, "darken")):
            lb = server.prefill_label({"recognized": True, "action": act}, "espsr")
            self.assertEqual(lb["action"], want, f"action={act}")

    def test_espsr_preset_mode(self):
        lb = server.prefill_label({"recognized": True, "action": 8, "arg": 4}, "espsr")
        self.assertEqual(lb["action"], "switch_mode")
        self.assertEqual(lb["mode_name"], "夜灯")
        self.assertEqual(lb["mode_mask"], "1.0;0.0;0.0")

    def test_espsr_unknown_room(self):
        lb = server.prefill_label({"recognized": True, "room": "wai xing", "action": 0}, "espsr")
        self.assertEqual(lb["room_desc"], "")
        self.assertEqual(lb["room_mask"], "")
        self.assertEqual(lb["action"], "open")           # 动作不受房间影响

    def test_ncnn_open(self):
        lb = server.prefill_label({"recognized": True, "room_id": 1,
                                   "action_id": 0, "param_id": 0}, "ncnn")
        self.assertEqual(lb["room_desc"], "客厅")
        self.assertEqual(lb["action"], "open")

    def test_ncnn_dim_param(self):
        lb = server.prefill_label({"recognized": True, "room_id": 0,
                                   "action_id": 2, "param_id": 2}, "ncnn")
        self.assertEqual(lb["action"], "darken")
        self.assertEqual(lb["act_text"], "调暗")

    def test_ncnn_switch_mode(self):
        lb = server.prefill_label({"recognized": True, "room_id": 2,
                                   "action_id": 3, "param_id": 5}, "ncnn")
        self.assertEqual(lb["action"], "switch_mode")
        self.assertEqual(lb["mode_name"], "暖光")
        self.assertEqual(lb["mode_mask"], "0.0;0.0;1.0")

    def test_ncnn_out_of_range(self):
        lb = server.prefill_label({"recognized": True, "room_id": 99,
                                   "action_id": 9, "param_id": 9}, "ncnn")
        self.assertEqual(lb["room_desc"], "")
        self.assertEqual(lb["action"], "")


# ---------------------------------------------------------------------------
# 4. Store：落盘 / 幂等 / 索引容错 / 列表 / 标注
# ---------------------------------------------------------------------------
class TestStore(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="wizrec_test_")
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.store = server.Store(self.root)
        self.pcm = pcm_of(100)
        self.wav = wav_of(self.pcm)

    def save(self, cid, recognized=True):
        return self.store.save(meta_of(cid, self.pcm,
                                       pre_label={"recognized": recognized,
                                                  "room": "ke ting", "action": 0}),
                               self.wav)

    def test_save_atomic_and_schema(self):
        resp, code = self.save("ddeeff_0001_0001")
        self.assertEqual(code, 200)
        self.assertTrue(resp["ok"])
        w = self.root / resp["stored_path"]
        j = w.with_suffix(".json")
        self.assertEqual(w.read_bytes(), self.wav)
        doc = json.loads(j.read_text(encoding="utf-8"))
        self.assertEqual(doc["schema_ver"], 1)
        self.assertEqual(doc["clip_id"], "ddeeff_0001_0001")
        self.assertEqual(doc["label"]["room_desc"], "客厅")   # 预填生效
        self.assertIn("srv_iso", doc["time"])
        # 原子写不留 .tmp
        self.assertEqual(list(w.parent.glob("*.tmp")), [])
        # index.jsonl 恰好一行且字段齐全
        lines = self.store.index_path.read_text(encoding="utf-8").splitlines()
        self.assertEqual(len(lines), 1)
        e = json.loads(lines[0])
        self.assertEqual(e["clip_id"], "ddeeff_0001_0001")
        self.assertEqual(e["size"], len(self.wav))

    def test_duplicate_idempotent(self):
        self.save("ddeeff_0001_0001")
        resp, code = self.save("ddeeff_0001_0001")
        self.assertEqual(code, 200)
        self.assertTrue(resp["duplicate"])
        lines = self.store.index_path.read_text(encoding="utf-8").splitlines()
        self.assertEqual(len(lines), 1)                # 不重复记索引

    def test_reload_restores_ids(self):
        self.save("ddeeff_0001_0001")
        again = server.Store(self.root)
        self.assertIn("ddeeff_0001_0001", again.ids)
        resp, _ = again.save(meta_of("ddeeff_0001_0001", self.pcm), self.wav)
        self.assertTrue(resp["duplicate"])             # 重启后幂等仍生效

    def test_broken_index_line_tolerated(self):
        self.save("ddeeff_0001_0001")
        with self.store.index_path.open("a", encoding="utf-8") as f:
            f.write('{"clip_id": "half_line_no_close')   # 模拟进程被杀留半行
        again = server.Store(self.root)
        self.assertIn("ddeeff_0001_0001", again.ids)
        self.assertEqual(len(again.ids), 1)

    def test_disk_low_rejected(self):
        with mock.patch.object(server.Store, "free_gb", return_value=0.2):
            resp, code = self.save("ddeeff_0001_0009")
        self.assertEqual(code, 507)
        self.assertFalse(resp["ok"])

    def test_list_order_pagination_filter(self):
        for i in range(5):
            self.save(f"ddeeff_0001_{i:04d}")
        r = self.store.list(limit=2, offset=0)
        self.assertEqual(r["total"], 5)
        self.assertEqual([e["clip_id"] for e in r["clips"]],
                         ["ddeeff_0001_0004", "ddeeff_0001_0003"])  # 新段在前
        r = self.store.list(limit=2, offset=4)
        self.assertEqual([e["clip_id"] for e in r["clips"]], ["ddeeff_0001_0000"])
        today = time.strftime("%Y-%m-%d")
        self.assertEqual(self.store.list(date=today)["total"], 5)
        self.assertEqual(self.store.list(date="1999-01-01")["total"], 0)
        self.assertEqual(self.store.list(status="unlabeled")["total"], 5)
        self.assertEqual(self.store.list(status="labeled")["total"], 0)

    def test_patch_label_whitelist(self):
        self.save("ddeeff_0001_0001")
        resp, code = self.store.patch_label("ddeeff_0001_0001", {
            "text": "打开客厅的灯", "status": "labeled", "annotator": "lk",
            "clip_id": "hack",            # 非白名单字段：忽略
            "note": 123,                  # 非字符串：忽略
        })
        self.assertEqual(code, 200)
        self.assertEqual(resp["label"]["text"], "打开客厅的灯")
        self.assertEqual(resp["label"]["status"], "labeled")
        doc = json.loads(self.store.json_path("ddeeff_0001_0001").read_text(encoding="utf-8"))
        self.assertEqual(doc["clip_id"], "ddeeff_0001_0001")   # 未被篡改
        self.assertEqual(doc["label"]["note"], "")
        self.assertEqual(self.store.list(status="labeled")["total"], 1)

    def test_patch_unknown_404(self):
        resp, code = self.store.patch_label("nonexist_0001_0001", {"text": "x"})
        self.assertEqual(code, 404)
        self.assertFalse(resp["ok"])


# ---------------------------------------------------------------------------
# 5. HTTP 集成：进程内起 ThreadingHTTPServer（临时端口 + 临时数据目录）
# ---------------------------------------------------------------------------
class TestHttp(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="wizrec_http_")
        cls.store = server.Store(Path(cls.tmp.name))
        args = SimpleNamespace(http_port=0, udp_port=0)
        cls.httpd = server.ThreadingHTTPServer(("127.0.0.1", 0),
                                               server.make_handler(cls.store, args))
        cls.httpd.daemon_threads = True
        cls.port = cls.httpd.server_address[1]
        cls.thread = threading.Thread(target=cls.httpd.serve_forever, daemon=True)
        cls.thread.start()

    @classmethod
    def tearDownClass(cls):
        cls.httpd.shutdown()
        cls.httpd.server_close()
        cls.thread.join(timeout=5)
        cls.tmp.cleanup()

    def req(self, method, path, body=None, ctype=None):
        return req("127.0.0.1", self.port, method, path, body, ctype)

    def upload(self, cid, pcm=None, meta=None):
        pcm = pcm if pcm is not None else pcm_of(100)
        wav = wav_of(pcm)
        meta = meta or meta_of(cid, pcm)
        st, body = self.req("POST", "/api/v1/clips", multipart(meta, wav),
                            f"multipart/form-data; boundary={BOUNDARY}")
        return st, json.loads(body), wav

    def test_01_health(self):
        st, body = self.req("GET", "/api/v1/health")
        h = json.loads(body)
        self.assertEqual(st, 200)
        self.assertEqual(h["proto"], "wizrec")
        self.assertEqual(h["ver"], 1)
        self.assertTrue(h["ok"])

    def test_02_upload_and_duplicate(self):
        st, r, _ = self.upload("https_0001_0001")
        self.assertEqual(st, 200)
        self.assertTrue(r["ok"])
        self.assertFalse(r.get("duplicate"))
        st, r, _ = self.upload("https_0001_0001")
        self.assertEqual(st, 200)
        self.assertTrue(r["duplicate"])

    def test_03_crc_corruption_400(self):
        pcm = pcm_of(100)
        meta = meta_of("https_0001_0002", pcm)
        meta["audio"]["crc32"] ^= 0xFFFF
        st, r, _ = self.upload("https_0001_0002", pcm, meta)
        self.assertEqual(st, 400)
        self.assertIn("crc32", r["msg"])

    def test_04_bad_multipart_400(self):
        st, body = self.req("POST", "/api/v1/clips", b"garbage",
                            f"multipart/form-data; boundary={BOUNDARY}")
        self.assertEqual(st, 400)

    def test_05_bad_meta_json_400(self):
        st, body = self.req("POST", "/api/v1/clips",
                            multipart_raw(b"not-json", wav_of(pcm_of(20))),
                            f"multipart/form-data; boundary={BOUNDARY}")
        self.assertEqual(st, 400)
        self.assertIn("meta", json.loads(body)["msg"])

    def test_06_empty_body_413(self):
        st, body = self.req("POST", "/api/v1/clips")
        self.assertEqual(st, 413)

    def test_07_wav_roundtrip_and_meta(self):
        st, r, wav = self.upload("https_0001_0003")
        st, body = self.req("GET", "/api/v1/clips/https_0001_0003/wav")
        self.assertEqual(st, 200)
        self.assertEqual(body, wav)                    # 字节级一致
        st, body = self.req("GET", "/api/v1/clips/https_0001_0003")
        self.assertEqual(st, 200)
        doc = json.loads(body)
        self.assertEqual(doc["label"]["room_desc"], "客厅")

    def test_08_404_routes(self):
        for path in ("/api/v1/clips/nonexist_0001/wav",
                     "/api/v1/clips/nonexist_0001",
                     "/no/such/route"):
            st, _ = self.req("GET", path)
            self.assertEqual(st, 404, path)
        st, _ = self.req("POST", "/no/such/route", b"x")
        self.assertEqual(st, 404)

    def test_09_patch_and_status_filter(self):
        self.upload("https_0001_0004")
        st, body = self.req("PATCH", "/api/v1/clips/https_0001_0004",
                            json.dumps({"label": {"text": "关闭主卧的灯",
                                                  "status": "labeled"}}).encode(),
                            "application/json")
        self.assertEqual(st, 200)
        self.assertEqual(json.loads(body)["label"]["status"], "labeled")
        st, body = self.req("GET", "/api/v1/clips?status=labeled&limit=10")
        r = json.loads(body)
        self.assertEqual(st, 200)
        self.assertIn("https_0001_0004", [e["clip_id"] for e in r["clips"]])
        st, body = self.req("PATCH", "/api/v1/clips/https_0001_0004", b"{bad",
                            "application/json")
        self.assertEqual(st, 400)


# ---------------------------------------------------------------------------
# 6. UDP 发现：FR-2（临时端口起 responder 线程）
# ---------------------------------------------------------------------------
class TestDiscovery(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        # 先占一个临时端口号再释放给 responder（本机测试竞态可忽略）
        probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        probe.bind(("0.0.0.0", 0))
        cls.udp_port = probe.getsockname()[1]
        probe.close()
        cls.http_port = 18390                          # 仅出现在 offer 字段，不真监听
        args = SimpleNamespace(udp_port=cls.udp_port, http_port=cls.http_port)
        cls.thread = threading.Thread(target=server.discovery_responder,
                                      args=(args,), daemon=True)
        cls.thread.start()
        # 等 responder 完成 bind：重试探测直到收到 offer
        deadline = time.time() + 3
        while time.time() < deadline:
            try:
                cls.exchange(cls.probe_packet(), timeout=0.2)
                return
            except socket.timeout:
                time.sleep(0.05)
        raise RuntimeError("discovery responder 未就绪")

    @staticmethod
    def probe_packet(**over):
        p = {"proto": "wizrec", "ver": 1, "type": "discover",
             "mac": "aabbccddeeff", "fw": "unit"}
        p.update(over)
        return json.dumps(p).encode()

    @staticmethod
    def exchange(payload: bytes, timeout=0.5):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.settimeout(timeout)
        try:
            s.sendto(payload, ("127.0.0.1", TestDiscovery.udp_port))
            data, _ = s.recvfrom(2048)
            return json.loads(data)
        finally:
            s.close()

    def test_discover_offer(self):
        offer = self.exchange(self.probe_packet())
        self.assertEqual(offer["proto"], "wizrec")
        self.assertEqual(offer["ver"], 1)
        self.assertEqual(offer["type"], "offer")
        self.assertEqual(offer["http_port"], self.http_port)
        self.assertTrue(offer["ip"])

    def test_ver_mismatch_ignored(self):
        with self.assertRaises(socket.timeout):
            self.exchange(self.probe_packet(ver=2), timeout=0.4)

    def test_wrong_type_ignored(self):
        with self.assertRaises(socket.timeout):
            self.exchange(self.probe_packet(type="upload"), timeout=0.4)

    def test_wrong_proto_ignored(self):
        with self.assertRaises(socket.timeout):
            self.exchange(self.probe_packet(proto="wiz"), timeout=0.4)

    def test_garbage_tolerated_then_still_works(self):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.sendto(b"\xff\xfe\x00garbage", ("127.0.0.1", self.udp_port))
        s.close()
        offer = self.exchange(self.probe_packet())     # 垃圾包后仍正常应答
        self.assertEqual(offer["type"], "offer")


# ---------------------------------------------------------------------------
# 7. export.py：真实子进程执行，验证与 template.csv 同构
# ---------------------------------------------------------------------------
class TestExport(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="wizrec_export_")
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.store = server.Store(self.root)
        pcm = pcm_of(50)
        wav = wav_of(pcm)

        def clip(cid, label_patch=None, pre=None):
            meta = meta_of(cid, pcm, pre_label=pre or {"recognized": True,
                                                       "room": "ke ting", "action": 0})
            self.store.save(meta, wav)
            if label_patch:
                self.store.patch_label(cid, label_patch)

        clip("exp_0001_0001", {"text": "打开客厅的灯", "status": "labeled",
                               "required_words": "打开|客厅"})
        clip("exp_0001_0002", {"text": "关闭主卧的灯", "action": "close",
                               "status": "reviewed"})
        clip("exp_0001_0003", {"status": "labeled"})            # text 空 -> 跳过
        clip("exp_0001_0004")                                    # unlabeled -> 不导出
        clip("exp_0001_0005", {"text": "飞起来", "action": "fly",
                               "status": "labeled"})             # 词表外 -> 警告但导出
        # 半截 json（进程被杀场景）-> 跳过不崩
        bad_dir = self.root / "clips" / "2026-01-01"
        bad_dir.mkdir(parents=True, exist_ok=True)
        (bad_dir / "broken.json").write_text('{"label": ', encoding="utf-8")

    def run_export(self, *extra):
        out = self.root / "exports" / "out.csv"
        p = subprocess.run([sys.executable, str(REPO_ROOT / "tools" / "clip_server" / "export.py"),
                            "--data-dir", str(self.root), "--out", str(out), *extra],
                           capture_output=True, text=True, timeout=30)
        return p, out

    def test_columns_match_template(self):
        p, out = self.run_export()
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        header = out.read_text(encoding="utf-8").splitlines()[0]
        tpl_header = (REPO_ROOT / "template.csv").read_text(encoding="utf-8-sig").splitlines()[0]
        self.assertEqual(header, tpl_header)           # 与 template.csv 列完全同构

    def test_status_gate_and_content(self):
        import csv
        p, out = self.run_export()
        rows = list(csv.DictReader(out.open(encoding="utf-8", newline="")))
        texts = {r["text"] for r in rows}
        self.assertEqual(texts, {"打开客厅的灯", "关闭主卧的灯", "飞起来"})
        row = next(r for r in rows if r["text"] == "打开客厅的灯")
        self.assertEqual(row["action"], "open")
        self.assertEqual(row["room_mask"], "0.0;1.0;0.0;0.0;0.0")
        self.assertEqual(row["required_words"], "打开|客厅")
        self.assertIn("警告", p.stdout)                 # fly 词表外有警告
        self.assertIn("跳过", p.stdout)                 # text 空/坏 json 有跳过

    def test_status_reviewed_only(self):
        import csv
        p, out = self.run_export("--status", "reviewed")
        rows = list(csv.DictReader(out.open(encoding="utf-8", newline="")))
        self.assertEqual([r["text"] for r in rows], ["关闭主卧的灯"])

    def test_empty_exit_code_2(self):
        p, out = self.run_export("--status", "discarded")
        self.assertEqual(p.returncode, 2)


# ---------------------------------------------------------------------------
# 8. 固件契约：C host 测试产出的 WAV 必须被服务器接受（训练=推理=落盘一致）
# ---------------------------------------------------------------------------
class TestFirmwareContract(unittest.TestCase):
    def test_fixtures_pass_validate_and_save(self):
        wavs = sorted(FIXTURE_DIR.glob("*.wav")) if FIXTURE_DIR.exists() else []
        if not wavs:
            self.skipTest("无固件 fixture：先运行 tests/host/run_host_tests.sh 生成")
        tmp = tempfile.TemporaryDirectory(prefix="wizrec_contract_")
        self.addCleanup(tmp.cleanup)
        store = server.Store(Path(tmp.name))
        for w in wavs:
            wav = w.read_bytes()
            cid = "fw_" + w.stem                       # 满足 CLIP_ID_RE
            pcm = wav[44:]
            meta = meta_of(cid, pcm)
            err = server.validate(meta, wav)
            self.assertIsNone(err, f"{w.name}: {err}")
            resp, code = store.save(meta, wav)
            self.assertEqual(code, 200, f"{w.name} 落盘失败")
            self.assertEqual((store.root / resp["stored_path"]).read_bytes(), wav)


if __name__ == "__main__":
    unittest.main(verbosity=2)