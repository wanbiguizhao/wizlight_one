---
name: esp32-led-stuck-diagnosis
description: ESP32 语音固件"绿灯常亮/灯态残留/识别后任务卡死/串口失声"的分层定位法。当用户报告说话指令后 LED 不灭、灯态停在某个颜色、识别完成后固件失声或行为与代码不符时使用。按"代码逻辑→镜像指纹→烧录校验→运行时日志→定点打点"逐层收敛，区分旧镜像、确定性逻辑错与偶发运行时卡死，避免凭灯态直接改判停或降噪参数。
---

# ESP32 固件灯态/任务卡死分层定位

灯态残留是表象，根因可能在代码逻辑、镜像未生效、或偶发运行时卡死。按下面顺序逐层排除，不要跳层直接改参数。

## 1. 先核代码逻辑（退出块是否成组）

命令态退出必须是一组动作一起落地，缺一项就会留灯态：

```
cmd_mode = false; led_off(); rec_capture_finish(); vc_endpoint_reset(&ep);
```

注意识别函数末尾常会"回绿灯"表示听指令态，退出块的 `led_off()` 用于覆盖它。用编译开关禁用某状态机分支前，先查该分支是否承载 LED 指示/资源释放等副作用。

## 2. 确认板上镜像 == 本地 bin（排除旧镜像）

灯态符不符，先确认板子真在跑这份代码：

- **bin 字符串指纹**：在 `build/*.bin` 里搜后端/版本特征串，确认编进去的是哪个后端、哪版逻辑（详见 voice-backend-build-verify）。
- **烧录校验**：flash 日志须有 `Hash of data verified`。
- **复位陷阱**：`Hard resetting via RTS pin` 在部分 S3 板不生效，板子可能仍跑旧 app → 断电重上电再测。

```powershell
$t=[Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes("build\wizlight_one.bin"))
foreach($s in @("enter command state","Mixed: waiting for wake word")){"{0}:{1}" -f $s,$t.Contains($s)}
```

## 3. 抓运行时日志，按操作顺序定位卡死行

关键推理（以 B 方案退出块为例，`led_off` 在 `rec_capture_finish` 之前）：

- **绿灯不灭 + 收段日志缺失** → 任务卡在 `led_off()` 或更早（没走到 finish）。
- **收段日志缺失可排除上传队列阻塞**：`emit()` 先打 `clip ... -> upload queue` 日志、再调 sink；若 sink 阻塞，日志照样会出现。日志没出现 = 根本没走到 emit。
- 识别后长时间失声 + 紧随 `wifi:bcn_timeout` → 偶发运行时卡死，多与 WiFi 射频中断抢占有关（见 ws2812-rmt-robustness）。

## 4. 定点打点复现

在 LED 发送函数打印 `rmt_transmit`/`rmt_tx_wait_all_done` 返回值，并在关键步骤前后加 `[diag]` 标记。复现一次，**最后停在哪条日志，卡死行就在其后**。

用 `scripts/capture_serial.py` 后台抓串口（已实测）：

```powershell
& "<venv>\Scripts\python.exe" scripts\capture_serial.py COM7 180 capture.log
```

让用户在窗口内喊唤醒词+命令复现，再读 `capture.log`。若最后停在 `ws2812 tx ...` 之后没有 `wait done`，即 RMT 等待挂起。

## 5. 区分偶发 vs 确定性

happy path 跑通 ≠ 修好。只加了诊断日志而逻辑没改却"正常了"，说明原故障是偶发或镜像未生效，不是确定性逻辑错。多复现几轮（尤其长空闲后、WiFi 繁忙时）再下结论；偶发 RMT 挂起按 ws2812-rmt-robustness 加固。

## 6. 环境先读文档

搭 ESP-IDF 环境前先读项目 `docs/esp-idf-environment.md`，用安装器 profile 一行激活，别手动反推工具路径浪费时间。