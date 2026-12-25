# -*- coding: utf-8 -*-
"""
asr_engine.py — sherpa-onnx SenseVoice 离线转写封装（懒加载 + 线程安全）

引擎为可选依赖：未装 sherpa-onnx / 模型缺失时，服务器仍可启动，
/health 报 engine_ok=false，识别请求返回 503，设备侧按失败降级回待机。

音频口径：16 kHz / 16 bit / 单声道 PCM WAV（与 ESP32 采集一致）。
"""
from __future__ import annotations

import array
import threading
import time
import wave
from pathlib import Path


class EngineUnavailable(RuntimeError):
    """引擎不可用：未装依赖、模型缺失或加载失败。"""


class AsrEngine:
    def __init__(self, model_dir: str | Path, threads: int = 2, language: str = "zh"):
        self.model_dir = Path(model_dir)
        self.threads = threads
        self.language = language
        self._lock = threading.Lock()
        self._recognizer = None
        self._load_error = ""

    @property
    def available(self) -> bool:
        return self._recognizer is not None

    @property
    def load_error(self) -> str:
        return self._load_error

    def _ensure_loaded(self):
        if self._recognizer is not None:
            return
        try:
            import sherpa_onnx  # type: ignore
        except ImportError as e:
            raise EngineUnavailable(f"sherpa-onnx 未安装: {e}") from e

        onnx = next(self.model_dir.glob("model*.onnx"), None)
        tokens = self.model_dir / "tokens.txt"
        if onnx is None or not tokens.exists():
            raise EngineUnavailable(f"模型文件缺失: {self.model_dir}")

        self._recognizer = sherpa_onnx.OfflineRecognizer.from_sense_voice(
            model=str(onnx),
            tokens=str(tokens),
            num_threads=self.threads,
            decoding_method="greedy_search",
            debug=False,
            provider="cpu",
            language=self.language,
            use_itn=False,
        )

    def load(self) -> bool:
        """启动时预加载；失败记录原因，返回是否成功。"""
        try:
            self._ensure_loaded()
            return True
        except EngineUnavailable as e:
            self._load_error = str(e)
            return False

    @staticmethod
    def _decode_wav(wav: bytes) -> tuple[list[float], int]:
        """解析 16k/16bit/mono WAV，返回 (float32 采样 [-1,1], 采样率)。"""
        import io
        with wave.open(io.BytesIO(wav), "rb") as w:
            sr = w.getframerate()
            ch = w.getnchannels()
            sw = w.getsampwidth()
            n = w.getnframes()
            raw = w.readframes(n)
        if sw != 2:
            raise ValueError(f"非 16bit PCM（sampwidth={sw}）")
        if ch != 1:
            raise ValueError(f"非单声道（ch={ch}）")
        samples = array.array("h")
        samples.frombytes(raw)
        return [s / 32768.0 for s in samples], sr

    def transcribe(self, wav: bytes) -> tuple[str, float]:
        """转写一段 WAV。返回 (文本, 耗时秒)。引擎不可用抛 EngineUnavailable。"""
        self._ensure_loaded()
        samples, sr = self._decode_wav(wav)
        if not samples:
            return "", 0.0

        t0 = time.time()
        with self._lock:
            stream = self._recognizer.create_stream()
            stream.accept_waveform(sr, samples)
            self._recognizer.decode_stream(stream)
            text = stream.result.text.strip()
        return text, time.time() - t0
