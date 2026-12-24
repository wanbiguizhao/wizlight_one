# -*- coding: utf-8 -*-
"""
quota_sample.py — 从 template.csv 生成真实录音配额抽样表（域差异体检 + 真实测试集）

设计口径（与 docs/recording-quota.md 一致）：
  主测试 150 句：action 5 类 × 30；每房间 30；switch_mode 三模式各 10；
    距离 近/远 = 75/75；节奏 连读/停顿 = 75/75；说话人 S1/S2/S3 = 50/50/50。
    前 50 句（每 action 10、每房间 2）为三条件配对组 ABC：
      A=TTS 干净音频过特征（PC，零成本，全部 150 句都可做）
      B=同一文本 TTS 经音箱播放、ESP32 录回（仅配对组 50 句）
      C=真人照读、ESP32 录回（全部 150 句）
    其余 100 句 conditions=AC。
  童声观察 15 句：5 action × 3 房间（客厅/主卧/次卧），取最短文本，
    近讲、连读、S4 问问；不计入主统计。

排除规则：
  - 双房间行（room_mask 两个 1）：模型只有 5 个单房间类，不入配额；
  - switch_mode 且 mode_mask 全 0：无目标模式的不完整句，不入配额；
  - template.csv 无全局句（room_mask 全 0），故配额不含全局句；
  - 前缀/后缀词过滤：只留裸指令，剔除以 呃/那个/请/帮我/麻烦 开头、
    以 哦/吧 结尾的文本（"一下"是动词补语、属句式本体，保留）。
    过滤后非 switch 单元只剩 5 种裸句式，第 6 句复用其中一句、
    由不同说话人朗读（同文本不同人，不算重复；复用位固定在 slot5，
    与源位说话人必然不同）。童声组文本可与主测试重复（说话人不同）。

用法：
  python quota_sample.py --template ../../template.csv --out ../../data/recording_quota_v1.csv
  （默认路径相对本脚本：仓库根 template.csv → data/recording_quota_v1.csv）
"""
import argparse
import csv
import random
import sys
from collections import Counter
from pathlib import Path

ROOMS = ["主卧", "客厅", "餐厅", "走廊", "次卧"]
MODES = ["夜灯", "日灯", "暖光"]
ACTIONS = ["open", "close", "brighten", "darken", "switch_mode"]
SPEAKERS = ["S1本人", "S2爱人", "S3其他成人"]
CHILD_ROOMS = ["客厅", "主卧", "次卧"]
PREFIX_WORDS = ("呃", "那个", "请", "帮我", "麻烦")
SUFFIX_WORDS = ("哦", "吧")

OUT_COLUMNS = [
    "quota_id", "group", "conditions", "text", "action", "room_desc", "mode_name",
    "distance", "speaker", "rhythm", "play_script",
    "room_mask", "mode_mask", "act_text", "required_words",
    "clip_id_b", "clip_id_c", "note",
]


def mask_rooms(mask_str):
    vals = [float(x) for x in mask_str.split(";")]
    return tuple(ROOMS[i] for i, v in enumerate(vals) if v > 0)


def mask_modes(mask_str):
    vals = [float(x) for x in mask_str.split(";")]
    return tuple(MODES[i] for i, v in enumerate(vals) if v > 0)


def load_cells(template_path):
    """按 (action, room, mode) 聚池；mode 为空串表示该 action 不带模式。"""
    cells = {}
    with open(template_path, encoding="utf-8-sig", newline="") as f:
        for r in csv.DictReader(f):
            t = r["text"]
            if t.startswith(PREFIX_WORDS) or t.endswith(SUFFIX_WORDS):
                continue                 # 只留裸指令，去前缀/后缀词
            rooms = mask_rooms(r["room_mask"])
            if len(rooms) != 1:          # 排除双房间/全局（模板实际无全局）
                continue
            modes = mask_modes(r["mode_mask"])
            if r["action"] == "switch_mode":
                if len(modes) != 1:      # 排除无目标模式的不完整句
                    continue
                key = (r["action"], rooms[0], modes[0])
            else:
                key = (r["action"], rooms[0], "")
            cells.setdefault(key, []).append(r)
    return cells


def pick(rng, pool, n, exclude=frozenset()):
    pool = [r for r in pool if r["text"] not in exclude]
    if len(pool) < n:
        raise SystemExit(f"池不足: 需 {n} 只有 {len(pool)}")
    return rng.sample(pool, n)


def build_main(cells, rng, exclude=frozenset()):
    """返回按 action→room 排序的 150 行（每房间 6 句，switch_mode 每模式 2 句）。"""
    rows = []
    for action in ACTIONS:
        for room in ROOMS:
            if action == "switch_mode":
                six = []
                for mode in MODES:
                    six.extend(pick(rng, cells[(action, room, mode)], 2, exclude))
                # 保持模式块序 [夜,夜,日,日,暖,暖]：配对组取 slot 0/3 = 夜+日 两种模式
            else:
                pool = cells[(action, room, "")]
                six = pick(rng, pool, min(6, len(pool)), exclude)
                if len(six) < 6:
                    # 裸句式只有 5 种：第 6 句复用 slot 0/1/3/4 之一，
                    # slot5 与这些位的说话人必然不同（(k+s)%3 推导见 assign）
                    six = six + [six[rng.choice([0, 1, 3, 4])]]
            rows.extend(six)
    return rows


def assign_attributes(rows):
    """距离/节奏/说话人/配对标记。rows 已按 action→room→slot(0..5) 排列。"""
    out = []
    for i, r in enumerate(rows):
        slot = i % 6
        room_idx = (i // 6) % len(ROOMS)
        action_idx = i // 30
        distance = "近0.5m" if (slot + room_idx) % 2 == 0 else "远2-3m"
        # 节奏槽位模式 [0,0,1,1,1,0]：每块 3/3，配对 slot 0/3 必相反，
        # 且与距离模式 [0,1,0,1,0,1] 不完全相关
        rhythm = "连读" if ([0, 0, 1, 1, 1, 0][slot] + room_idx) % 2 == 0 else "停顿0.5s"
        # (i + i//6) % 3：每 6 行块内三说话人各 2，全局 50/50/50，
        # 且避免配对组（slot 0/3）因 i%3 恒 0 而全落到同一说话人
        speaker = SPEAKERS[(i + i // 6) % 3]
        # 配对组：每房间取 slot 0 与 3（switch_mode 交错后为 夜灯/日灯 各一）
        paired = slot in (0, 3)
        conditions = "ABC" if paired else "AC"
        if rhythm == "连读":
            play = "Hi ESP，" + r["text"]
        else:
            play = "Hi ESP。【停0.5秒】" + r["text"]
        out.append({
            "group": "主测试", "conditions": conditions,
            "text": r["text"], "action": r["action"],
            "room_desc": r["room_desc"], "mode_name": r["mode_name"],
            "distance": distance, "speaker": speaker, "rhythm": rhythm,
            "play_script": play,
            "room_mask": r["room_mask"], "mode_mask": r["mode_mask"],
            "act_text": r["act_text"], "required_words": r["required_words"],
            "clip_id_b": "", "clip_id_c": "", "note": "",
        })
    return out


def build_child(cells):
    """童声观察 15 句：每 action × 3 房间取最短文本。"""
    out = []
    for action in ACTIONS:
        for room in CHILD_ROOMS:
            if action == "switch_mode":
                pool = []
                for mode in MODES:
                    pool.extend(cells[(action, room, mode)])
            else:
                pool = cells[(action, room, "")]
            r = min(pool, key=lambda x: len(x["text"]))
            out.append({
                "group": "童声观察", "conditions": "C",
                "text": r["text"], "action": r["action"],
                "room_desc": r["room_desc"], "mode_name": r["mode_name"],
                "distance": "近0.5m", "speaker": "S4问问(童声)", "rhythm": "连读",
                "play_script": "Hi ESP，" + r["text"],
                "room_mask": r["room_mask"], "mode_mask": r["mode_mask"],
                "act_text": r["act_text"], "required_words": r["required_words"],
                "clip_id_b": "", "clip_id_c": "", "note": "不计入主统计",
            })
    return out


def verify(rows):
    main = [r for r in rows if r["group"] == "主测试"]
    paired = [r for r in main if r["conditions"] == "ABC"]
    checks = {
        "主测试总数=150": len(main) == 150,
        "童声观察=15": len(rows) - len(main) == 15,
        "action各30": all(v == 30 for v in Counter(r["action"] for r in main).values()),
        "房间各30": all(v == 30 for v in Counter(r["room_desc"] for r in main).values()),
        "模式各10": all(v == 10 for v in Counter(r["mode_name"] for r in main if r["mode_name"]).values()),
        "距离75/75": Counter(r["distance"] for r in main) == {"近0.5m": 75, "远2-3m": 75},
        "节奏75/75": Counter(r["rhythm"] for r in main) == {"连读": 75, "停顿0.5s": 75},
        "说话人50/50/50": all(v == 50 for v in Counter(r["speaker"] for r in main).values()),
        "配对组=50": len(paired) == 50,
        "配对组action各10": all(v == 10 for v in Counter(r["action"] for r in paired).values()),
        "配对组房间各10": all(v == 10 for v in Counter(r["room_desc"] for r in paired).values()),
        "配对组距离25/25": Counter(r["distance"] for r in paired) == {"近0.5m": 25, "远2-3m": 25},
        "配对组节奏25/25": Counter(r["rhythm"] for r in paired) == {"连读": 25, "停顿0.5s": 25},
        "同说话人内text无重复": len({(r["text"], r["speaker"]) for r in rows}) == len(rows),
    }
    print("配额校验:")
    ok = True
    for name, passed in checks.items():
        print(f"  [{'OK' if passed else 'FAIL'}] {name}")
        ok = ok and passed
    print("不同文本数:", len({r["text"] for r in rows}), "/ 总行数:", len(rows))
    print("配对组模式分布:", dict(Counter(r["mode_name"] for r in paired if r["mode_name"])))
    print("配对组说话人分布:", dict(Counter(r["speaker"] for r in paired)))
    if not ok:
        raise SystemExit("配额校验未通过")


def main():
    here = Path(__file__).resolve().parent
    ap = argparse.ArgumentParser(description="生成真实录音配额抽样表")
    ap.add_argument("--template", default=str(here.parent.parent / "template.csv"))
    ap.add_argument("--out", default=str(here.parent.parent / "data" / "recording_quota_v2.csv"))
    ap.add_argument("--seed", type=int, default=20261222)
    args = ap.parse_args()

    rng = random.Random(args.seed)
    cells = load_cells(args.template)
    rows = assign_attributes(build_main(cells, rng)) + build_child(cells)
    for i, r in enumerate(rows, 1):
        r["quota_id"] = f"Q{i:03d}"

    verify(rows)

    out = Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    with open(out, "w", encoding="utf-8-sig", newline="") as f:
        w = csv.DictWriter(f, fieldnames=OUT_COLUMNS)
        w.writeheader()
        w.writerows(rows)
    print(f"已写出 {len(rows)} 行 → {out}")


if __name__ == "__main__":
    main()