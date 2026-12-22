#!/usr/bin/env bash
# =============================================================================
# rec_capture host 单元测试：编译 + 运行（WSL/Linux gcc，不需要 ESP-IDF/硬件）
#
# 用法（WSL 内）：
#   bash tests/host/run_host_tests.sh
# 或在 Windows PowerShell 里：
#   wsl -d Ubuntu -- bash /mnt/d/projects/esp-projects/wizlight_one/tests/host/run_host_tests.sh
#
# 产物：
#   tests/host/build/test_rec_capture   测试二进制
#   tests/host/out/fixture_*.wav        真实固件代码生成的 WAV，
#                                       供 tools/clip_server 的契约测试使用
# =============================================================================
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD="$ROOT/tests/host/build"
OUT="$ROOT/tests/host/out"
mkdir -p "$BUILD" "$OUT"

gcc -std=c11 -g -O1 -Wall -Wextra -Wno-unused-parameter \
    -fsanitize=address,undefined \
    -I "$ROOT/tests/host/stubs" -I "$ROOT/main" \
    "$ROOT/tests/host/test_rec_capture.c" \
    "$ROOT/tests/host/stubs.c" \
    "$ROOT/main/rec_capture.c" \
    -lm -o "$BUILD/test_rec_capture"

"$BUILD/test_rec_capture" --dump-dir "$OUT"