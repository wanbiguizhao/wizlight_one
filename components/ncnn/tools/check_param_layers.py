#!/usr/bin/env python3
"""校验 ncnn 裁剪清单（内置层 + sherpa-ncnn 自定义层）能否覆盖某个 .param 模型。

用法:
    python check_param_layers.py <model.param>

做的事:
    1. 从 components/ncnn/ncnn_layers.cmake 读出 NCNN_LAYERS（ncnn 内置层）；
    2. 从 components/sherpa_ncnn/sherpa_layers.cmake 读出 NCNN_CUSTOM_LAYERS
       （运行期注册的自定义层）；
    3. 从 .param 里读出模型实际用到的层类型（第一列）；
    4. 列出缺失的层（会导致 create_layer 返回 0、加载失败）和多余的层（可再裁）。

退出码: 0 = 覆盖完整；1 = 有缺失层或者文件读不了。

不需要编译 ncnn，也不需要板子，在 PC 上直接跑。
"""

import argparse
import os
import re
import sys

# Windows 控制台默认是 GBK，中文输出会乱码；能改就改成 UTF-8。
try:
    sys.stdout.reconfigure(encoding="utf-8")
except Exception:
    pass


def parse_var(cmake_path, var):
    """从 cmake 文件里读出 set(<var> ...) 的列表项（去掉 # 注释和空行）。"""
    with open(cmake_path, "r", encoding="utf-8") as f:
        text = f.read()

    match = re.search(r"set\(\s*%s\b(.*?)\n\s*\)" % var, text, re.S)
    if not match:
        raise RuntimeError("在 %s 里找不到 set(%s ...)" % (cmake_path, var))

    items = []
    for raw in match.group(1).splitlines():
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        items.extend(line.split())
    return items


def parse_param(param_path):
    """读出 .param 里出现过的层类型（保持首次出现顺序）。"""
    used = []
    with open(param_path, "r", encoding="utf-8", errors="replace") as f:
        lines = f.read().splitlines()

    if not lines or not lines[0].startswith("7767517"):
        raise RuntimeError("%s 看起来不是 ncnn 的文本 param（首行应为 7767517）" % param_path)

    for line in lines[2:]:
        line = line.strip()
        if not line:
            continue
        layer_type = line.split()[0]
        if layer_type not in used:
            used.append(layer_type)
    return used


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    default_ncnn = os.path.normpath(os.path.join(here, "..", "ncnn_layers.cmake"))
    default_sherpa = os.path.normpath(
        os.path.join(here, "..", "..", "sherpa_ncnn", "sherpa_layers.cmake")
    )

    ap = argparse.ArgumentParser(description="校验 ncnn/sherpa-ncnn 裁剪清单对某个 .param 的覆盖情况")
    ap.add_argument("param", help="ncnn 文本 param 文件")
    ap.add_argument("--ncnn-layers", default=default_ncnn, help="ncnn 层清单 ncnn_layers.cmake")
    ap.add_argument("--sherpa-layers", default=default_sherpa, help="sherpa 自定义层清单 sherpa_layers.cmake")
    args = ap.parse_args()

    builtin = parse_var(args.ncnn_layers, "NCNN_LAYERS")
    custom = parse_var(args.sherpa_layers, "NCNN_CUSTOM_LAYERS")

    keep = list(builtin)
    for name in custom:
        if name not in keep:
            keep.append(name)

    used = parse_param(args.param)

    missing = [t for t in used if t not in keep]
    unused = [t for t in keep if t not in used]

    print("ncnn 清单   : %s （%d 个内置层）" % (args.ncnn_layers, len(builtin)))
    print("sherpa 清单 : %s （%d 个自定义层）" % (args.sherpa_layers, len(custom)))
    print("模型 param  : %s" % args.param)
    print("可用层总数  : %d" % len(keep))
    print("模型层数    : %d" % len(used))
    print()

    if missing:
        print("[缺失] 模型需要但清单里没有，必须补进去：")
        for t in missing:
            where = "NCNN_CUSTOM_LAYERS（sherpa_layers.cmake）+ 对应 creator" \
                if t in custom else "NCNN_LAYERS（ncnn_layers.cmake）"
            print("  + %-28s -> %s" % (t, where))
    else:
        print("[通过] 模型用到的层全部在裁剪清单内。")

    if unused:
        print()
        print("[可再裁] 清单里有、模型没用到（可留待其他模型）：")
        for t in unused:
            print("  - %s" % t)

    return 1 if missing else 0


if __name__ == "__main__":
    sys.exit(main())
