#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
标注导出：clips/*/<id>.json 的 label -> 与 template.csv 同构的训练集 CSV。

只导出 label.status 命中 --status（默认 labeled,reviewed）且 text/action 非空的段；
列顺序与 template.csv 完全一致：
  text,action,room_mask,mode_mask,act_text,room_desc,mode_name,required_words

用法：
  python export.py --data-dir D:\\projects\\esp-projects\\wizlight_data
  python export.py --out D:\\datasets\\train_20261221.csv --status reviewed
"""
import argparse
import csv
import json
import sys
from datetime import datetime
from pathlib import Path

COLUMNS = ["text", "action", "room_mask", "mode_mask",
           "act_text", "room_desc", "mode_name", "required_words"]
ACTIONS = {"open", "close", "brighten", "darken", "switch_mode"}


def main():
    ap = argparse.ArgumentParser(description="export labeled clips to template.csv format")
    ap.add_argument("--data-dir", default=r"D:\projects\esp-projects\wizlight_data")
    ap.add_argument("--out", default=None, help="默认 <data-dir>/exports/train_<日期>.csv")
    ap.add_argument("--status", default="labeled,reviewed", help="逗号分隔的准入状态")
    args = ap.parse_args()

    root = Path(args.data_dir)
    want = {s.strip() for s in args.status.split(",") if s.strip()}
    out = Path(args.out) if args.out else root / "exports" / f"train_{datetime.now():%Y%m%d}.csv"
    out.parent.mkdir(parents=True, exist_ok=True)

    rows, skipped, warned = [], 0, 0
    for jp in sorted((root / "clips").glob("*/*.json")):
        try:
            doc = json.loads(jp.read_text(encoding="utf-8"))
        except (json.JSONDecodeError, OSError) as e:
            print(f"  [skip] {jp.name}: 读取失败 {e}")
            skipped += 1
            continue
        lb = doc.get("label", {})
        if lb.get("status") not in want:
            continue
        if not lb.get("text") or not lb.get("action"):
            print(f"  [skip] {jp.stem}: text/action 为空（status={lb.get('status')}）")
            skipped += 1
            continue
        if lb["action"] not in ACTIONS:
            print(f"  [warn] {jp.stem}: action='{lb['action']}' 不在词表 {sorted(ACTIONS)}")
            warned += 1
        rows.append({c: lb.get(c, "") for c in COLUMNS})

    with out.open("w", encoding="utf-8", newline="") as f:
        w = csv.DictWriter(f, fieldnames=COLUMNS)
        w.writeheader()
        w.writerows(rows)

    print(f"\n导出 {len(rows)} 条 -> {out}")
    if skipped:
        print(f"跳过 {skipped} 条（未标注完成/字段缺失）")
    if warned:
        print(f"警告 {warned} 条（action 词表外，请人工复核）")
    if not rows:
        print("没有可导出的段：先把 .json 里 label.text/action 填好并置 status=labeled")
        sys.exit(2)


if __name__ == "__main__":
    main()