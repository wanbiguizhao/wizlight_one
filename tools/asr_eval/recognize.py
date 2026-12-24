#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
本地 CPU 部署 sherpa-onnx (SenseVoice) 对 ESP 录音做批量离线转写，并与目录名标签对照评估。

录音口径（见 docs/model-integration.md）：16 kHz / 16 bit / 单声道 wav。
标签口径：data/clips/<日期>/<指令文本>/<clip_id>.wav，目录名即 ground truth；
          data/clips/<日期>/<clip_id>.wav（日期根目录下、无中文子目录）视为未标注，默认跳过。

用法（nlp 环境，Python 3.12；本机 user site 被 PYTHONNOUSERSITE=1 禁用，需先置 0）：
  $env:PYTHONNOUSERSITE=0
  python recognize.py \
      --model-dir D:\\projects\\esp-projects\\wizlight_one\\model\\sherpa-onnx-sense-voice-zh-en-ja-ko-yue-int8-2024-07-17 \
      --data-dir  D:\\projects\\esp-projects\\wizlight_one\\data\\clips \
      --out       D:\\projects\\esp-projects\\wizlight_one\\data\\exports\\asr_eval.csv
"""
import argparse
import csv
import re
import sys
import time
import wave
from difflib import SequenceMatcher
from pathlib import Path

import numpy as np
import sherpa_onnx

# ---- 业务词表（与 docs/model-integration.md 对齐，仅用于槽位命中统计）----
ROOMS = ["主卧", "客厅", "餐厅", "走廊", "次卧"]
MODES = ["夜灯", "日光", "暖光"]

# 动作同义词：标准动作 -> 口语同义说法（覆盖关闭/打开的各种口语表达）
ACTION_SYNONYMS = {
    "打开": ["打开", "开一下", "开灯", "点亮", "开"],
    "关闭": ["关闭", "关掉", "关了", "关上", "关一下", "熄灭"],
    "调亮": ["调亮", "亮一点", "亮些", "亮"],
    "调暗": ["调暗", "暗一点", "暗些", "暗"],
}

# 标点 / 空白 / SenseVoice 特殊标记，归一化时剔除
_PUNCT = re.compile(r"[\s，。！？、,.!?;:：~·\"'“”‘’()（）\[\]<>]+")
_TAG = re.compile(r"<\|[^|]*\|>")
_LATIN = re.compile(r"[a-zA-Z]+")


def load_wav_float(path: Path):
    """读取 16k/16bit/单声道 wav，返回 (float32 ndarray [-1,1], sample_rate)。"""
    with wave.open(str(path), "rb") as w:
        sr = w.getframerate()
        ch = w.getnchannels()
        sw = w.getsampwidth()
        n = w.getnframes()
        raw = w.readframes(n)
    if sw != 2:
        raise ValueError(f"非 16bit PCM（sampwidth={sw}）：{path.name}")
    samples = np.frombuffer(raw, dtype=np.int16).astype(np.float32) / 32768.0
    if ch == 2:
        samples = samples.reshape(-1, 2).mean(axis=1)
    return samples, sr


def normalize(text: str) -> str:
    """归一化转写/标签文本：去特殊标记、标点、拉丁噪声、空白，转小写。"""
    text = _TAG.sub("", text or "")
    text = _LATIN.sub("", text)
    text = _PUNCT.sub("", text)
    return text.lower().strip()


def _hit_action(text: str):
    """返回文本命中的标准动作名（无命中返回 ""）。"""
    for std, syns in ACTION_SYNONYMS.items():
        if any(s in text for s in syns):
            return std
    return ""


def slot_hits(label: str, pred: str):
    """粗粒度槽位命中：房间 / 动作 / 模式 关键词是否出现在预测文本里。"""
    lp, pp = normalize(label), normalize(pred)
    room = next((r for r in ROOMS if r in lp), "")
    action = _hit_action(lp)
    mode = next((m for m in MODES if m in lp), "")
    pred_action = _hit_action(pp)
    return {
        "room_ok": (room == "") or (room in pp),
        "action_ok": (action == "") or (pred_action == action),
        "mode_ok": (mode == "") or (mode in pp),
        "room": room,
        "action": action,
        "mode": mode,
    }


def collect_wavs(clips_root: Path):
    """收集 (wav_path, label)；无标签子目录的 wav 标签为 None。"""
    rows = []
    for date_dir in sorted(p for p in clips_root.iterdir() if p.is_dir()):
        for child in sorted(date_dir.iterdir()):
            if child.is_dir():
                # 中文指令子目录：目录名即标签
                for wav in sorted(child.glob("*.wav")):
                    rows.append((wav, child.name))
            elif child.suffix == ".wav":
                rows.append((child, None))
    return rows


def main():
    ap = argparse.ArgumentParser(description="sherpa-onnx CPU 离线转写 ESP 录音并评估")
    ap.add_argument("--model-dir", required=True, help="SenseVoice onnx 模型目录（含 model.int8.onnx、tokens.txt）")
    ap.add_argument("--data-dir", required=True, help="clips 根目录")
    ap.add_argument("--out", default=None, help="结果 CSV 输出路径")
    ap.add_argument("--limit", type=int, default=0, help="只跑前 N 条（0=全部）")
    ap.add_argument("--threads", type=int, default=1, help="CPU 推理线程数")
    ap.add_argument("--language", default="zh", choices=["auto", "zh", "en", "ko", "ja", "yue"])
    ap.add_argument("--use-itn", action="store_true", help="启用逆文本归一化（输出带标点）")
    ap.add_argument("--include-unlabeled", action="store_true", help="未标注 wav 也转写（不参与评估）")
    ap.add_argument("--debug", action="store_true")
    args = ap.parse_args()

    model_dir = Path(args.model_dir)
    onnx = next(model_dir.glob("model*.onnx"), None)
    tokens = model_dir / "tokens.txt"
    if onnx is None or not tokens.exists():
        sys.exit(f"模型文件缺失：{model_dir}（需要 model*.onnx 与 tokens.txt）")

    print(f"加载 ASR 模型：{onnx.name}（threads={args.threads}, lang={args.language}）")
    t0 = time.time()
    recognizer = sherpa_onnx.OfflineRecognizer.from_sense_voice(
        model=str(onnx),
        tokens=str(tokens),
        num_threads=args.threads,
        decoding_method="greedy_search",
        debug=args.debug,
        provider="cpu",
        language=args.language,
        use_itn=args.use_itn,
    )
    print(f"模型加载用时 {time.time() - t0:.2f} s")

    clips_root = Path(args.data_dir)
    all_rows = collect_wavs(clips_root)
    eval_rows = [(w, lb) for w, lb in all_rows if lb is not None]
    unlabeled = [(w, lb) for w, lb in all_rows if lb is None]
    print(f"发现 wav {len(all_rows)} 条：可评估 {len(eval_rows)}，未标注 {len(unlabeled)}")

    if args.limit > 0:
        eval_rows = eval_rows[: args.limit]

    results = []
    total_infer = 0.0
    for wav, label in eval_rows:
        samples, sr = load_wav_float(wav)
        if sr != 16000:
            print(f"  [warn] 采样率 {sr} != 16000：{wav.name}")
        t = time.time()
        stream = recognizer.create_stream()
        stream.accept_waveform(sr, samples)
        recognizer.decode_stream(stream)
        pred = stream.result.text.strip()
        infer_sec = time.time() - t
        total_infer += infer_sec

        n_label, n_pred = normalize(label), normalize(pred)
        exact = n_label == n_pred
        ratio = SequenceMatcher(None, n_label, n_pred).ratio()
        slot = slot_hits(label, pred)
        results.append({
            "wav": str(wav.relative_to(clips_root)),
            "label": label,
            "pred": pred,
            "exact": int(exact),
            "char_ratio": f"{ratio:.3f}",
            "room_ok": int(slot["room_ok"]),
            "action_ok": int(slot["action_ok"]),
            "mode_ok": int(slot["mode_ok"]),
            "infer_sec": f"{infer_sec:.3f}",
        })

    # 未标注样本仅转写，不评估
    if args.include_unlabeled:
        for wav, _ in unlabeled:
            samples, sr = load_wav_float(wav)
            stream = recognizer.create_stream()
            stream.accept_waveform(sr, samples)
            recognizer.decode_stream(stream)
            results.append({
                "wav": str(wav.relative_to(clips_root)),
                "label": "",
                "pred": stream.result.text.strip(),
                "exact": "", "char_ratio": "",
                "room_ok": "", "action_ok": "", "mode_ok": "", "infer_sec": "",
            })

    # ---- 汇总 ----
    n = len(results)
    if n == 0:
        sys.exit("没有可评估样本。")
    exact_n = sum(r["exact"] for r in results if r["exact"] != "")
    avg_ratio = np.mean([float(r["char_ratio"]) for r in results if r["char_ratio"] != ""])
    room_ok = sum(r["room_ok"] for r in results if r["room_ok"] != "")
    action_ok = sum(r["action_ok"] for r in results if r["action_ok"] != "")
    mode_ok = sum(r["mode_ok"] for r in results if r["mode_ok"] != "")
    joint_ok = sum(
        1 for r in results
        if r["exact"] != "" and int(r["room_ok"]) == 1 and int(r["action_ok"]) == 1 and int(r["mode_ok"]) == 1
    )
    eval_n = len([r for r in results if r["exact"] != ""])

    print("\n===== 汇总 =====")
    print(f"可评估样本：{eval_n}")
    print(f"命令级完全匹配：{exact_n}/{eval_n} = {exact_n / eval_n:.2%}")
    print(f"平均字符相似度：{avg_ratio:.3f}")
    print(f"槽位命中：房间 {room_ok}/{eval_n} = {room_ok / eval_n:.2%}，"
          f"动作 {action_ok}/{eval_n} = {action_ok / eval_n:.2%}，"
          f"模式 {mode_ok}/{eval_n} = {mode_ok / eval_n:.2%}")
    print(f"三槽位联合命中（房间+动作+模式全对）：{joint_ok}/{eval_n} = {joint_ok / eval_n:.2%}")
    print(f"总推理耗时 {total_infer:.2f} s，平均 {total_infer / eval_n:.3f} s/条")

    # 按标签分组
    by_label = {}
    for r in results:
        if r["exact"] == "":
            continue
        by_label.setdefault(r["label"], []).append(r)
    print("\n===== 按指令分组 =====")
    for label, rs in sorted(by_label.items()):
        ok = sum(x["exact"] for x in rs)
        avg = np.mean([float(x["char_ratio"]) for x in rs])
        print(f"  {label:<12} {ok}/{len(rs)} = {ok / len(rs):.2%}，平均相似度 {avg:.3f}")

    if args.out:
        out = Path(args.out)
        out.parent.mkdir(parents=True, exist_ok=True)
        with out.open("w", encoding="utf-8-sig", newline="") as f:
            w = csv.DictWriter(f, fieldnames=list(results[0].keys()))
            w.writeheader()
            w.writerows(results)
        print(f"\n逐条结果已写出：{out}")


if __name__ == "__main__":
    main()
