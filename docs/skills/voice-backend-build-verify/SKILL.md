---
name: voice-backend-build-verify
description: wizlight_one 语音后端编译选择陷阱与 bin 指纹校验。当固件行为与源码不符、怀疑唤醒/ncnn 链路没编进去、-DVC_VOICE_BACKEND 失效、或失败重新配置后后端静默退回默认时使用。说明后端选择优先级、CMake 缓存变量被失败 reconfigure 清空的陷阱，以及用 bin 特征串确认实际编译后端的方法。
---

# 语音后端编译选择与 bin 指纹校验

## 选择优先级

`main/CMakeLists.txt` 与 `vc_config.h` 的后端判定顺序：

1. CMake 命令行 `-DVC_VOICE_BACKEND=espsr|ncnn|wake_ncnn`（最高）
2. Kconfig `CONFIG_VC_VOICE_BACKEND_*`（默认 `ESPSR`）

本项目正常用 `-DVC_VOICE_BACKEND=wake_ncnn` 覆盖 Kconfig 默认。

## 陷阱：失败 reconfigure 清空 -D 缓存

`-DVC_VOICE_BACKEND` 以 `UNINITIALIZED` 存进 CMakeCache。**一次失败的 reconfigure 会把它清掉**；之后不带 `-D` 的 `build` 会静默按 Kconfig 默认选 `espsr`，编出的固件行为与预期（wake_ncnn）不符，且不报错。

症状：源码是 wake_ncnn B 方案，bin 里却找不到 wake_ncnn 特征串。

## bin 指纹校验（确认实际后端）

```powershell
$t=[Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes("build\wizlight_one.bin"))
foreach($s in @(
  "Mixed: waiting for wake word",   # wake_ncnn 独有
  "enter command state",            # wake_ncnn B 方案
  "Say next command",               # espsr 独有
  "Listening for wake word"         # espsr 独有
)){"{0}:{1}" -f $s,$t.Contains($s)}
```

wake_ncnn 应含前两条、不含后两条；反之则是退回了 espsr。

## 修复

失败的 reconfigure 之后，必须重新带 `-DVC_VOICE_BACKEND=wake_ncnn` 配置并编译：

```powershell
idf.py -DVC_VOICE_BACKEND=wake_ncnn build
```

烧录前再用上面的指纹确认一次，避免把错后端固件烧上板。环境激活见 `docs/esp-idf-environment.md`。