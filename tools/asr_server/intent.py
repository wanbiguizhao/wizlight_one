# -*- coding: utf-8 -*-
"""
intent.py — ASR 转写文本 -> 灯控意图槽位解析（纯函数，无网络/模型依赖，可单测）

槽位口径与固件 light_mgr 对齐：
  * room   : 房间名（与灯表 room 字段一致）；空串 = 全局指令
  * action : on | off | dim_up | dim_down | preset
  * arg    : action=preset 时为预设索引，其余为 0

预设索引（firmware main/light_mgr.c s_presets 顺序，不可乱序）：
  0 日光 / 1 白光 / 2 冷光 / 3 暖光 / 4 夜灯 / 5 阅读
"""
from __future__ import annotations

import re
from dataclasses import dataclass, field

# 房间词表（与自训练模型时期的五房一致；可按灯表 whitelist 收窄）
ROOMS = ["主卧", "客厅", "餐厅", "走廊", "次卧"]

# 老链路灯表 room 字段存拼音（mn6_cn BPE 口径），ASR 转写是中文；
# 拼音别名 -> 规范中文房间名（与固件 voice_commands.c s_room_py 反向对齐）。
# 命中后回传灯表原始标签（拼音），固件 light_mgr 按 NVS 原值 strcmp 匹配。
ROOM_PINYIN = {
    "ke ting": "客厅", "can ting": "餐厅", "wo shi": "卧室",
    "zhu wo": "主卧", "ci wo": "次卧", "zou lang": "走廊", "quan wu": "全屋",
}

# 预设模式词 -> 预设索引（顺序必须与固件 s_presets 一致）
PRESETS = {
    "日光": 0, "日灯": 0, "日光灯": 0,
    "白光": 1, "白灯": 1,
    "冷光": 2, "冷灯": 2,
    "暖光": 3, "暖灯": 3,
    "夜灯": 4, "夜灯模式": 4,
    "阅读": 5, "阅读灯": 5,
}

# 动作同义词（按判定顺序排列，preset 单独走模式词表）
ACTION_SYNONYMS = {
    "on": ["打开", "开灯", "点亮", "开一下", "开一下灯", "开", "把灯打开", "开开"],
    "off": ["关闭", "关掉", "关了", "关上", "关一下", "关灯", "熄灭", "灭灯", "关"],
    "dim_up": ["调亮", "亮一点", "亮些", "亮一些", "亮", "调亮一点", "提亮"],
    "dim_down": ["调暗", "暗一点", "暗些", "暗一些", "暗", "调暗一点", "压暗"],
}

_PUNCT = re.compile(r"[\s，。！？、,.!?;:：~·\"'“”‘’()（）\[\]<>]+")
_TAG = re.compile(r"<\|[^|]*\|>")


def normalize(text: str) -> str:
    """去特殊标记 / 标点 / 空白，保留汉字与字母数字。"""
    text = _TAG.sub("", text or "")
    text = _PUNCT.sub("", text)
    return text.strip()


@dataclass
class Intent:
    recognized: bool = False
    room: str = ""
    action: str = ""          # on|off|dim_up|dim_down|preset
    arg: int = 0
    text: str = ""
    confidence: float = 0.0
    room_hit: str = ""
    preset_hit: str = ""


def _canon_room(label: str) -> str:
    """灯表标签 -> 规范中文；拼音别名查表，非拼音（自定义中文/英文）原样返回。"""
    key = " ".join((label or "").lower().split())
    return ROOM_PINYIN.get(key, label)


def _match_room(text: str, whitelist: list[str] | None) -> str:
    """返回命中的灯表原始标签；whitelist 非空时只在已配置房间里找。

    灯表标签可能是老链路拼音（如 "can ting"），先解析成规范中文再与转写文本匹配；
    命中后回传原始标签，保证固件按 NVS 原值 strcmp 能对上。
    """
    candidates = whitelist if whitelist else ROOMS
    for label in candidates:
        if label and _canon_room(label) in text:
            return label
    return ""


def _match_preset(text: str) -> tuple[str, int] | None:
    """命中预设模式词 -> (词, 预设索引)；最长词优先，避免“夜灯”被“灯”截断。"""
    hits = sorted(PRESETS.items(), key=lambda kv: len(kv[0]), reverse=True)
    for word, idx in hits:
        if word in text:
            return word, idx
    return None


def _match_action(text: str) -> str:
    for act, syns in ACTION_SYNONYMS.items():
        for w in sorted(syns, key=len, reverse=True):
            if w in text:
                return act
    return ""


def parse_intent(text: str, rooms: list[str] | None = None,
                 confidence: float = 0.0) -> Intent:
    """解析一句转写文本。rooms 为本机灯表房间名（上送 whitelist），可为空。"""
    raw = (text or "").strip()
    norm = normalize(raw)
    intent = Intent(text=raw, confidence=confidence)
    if not norm:
        return intent

    intent.room = _match_room(norm, rooms)

    preset = _match_preset(norm)
    if preset:
        intent.preset_hit, intent.arg = preset
        intent.action = "preset"
    else:
        intent.action = _match_action(norm)

    intent.recognized = bool(intent.action)
    if intent.room:
        intent.room_hit = intent.room
    return intent
