# 深度学习控灯接入设计（基线 baseline-2026-11-23 之后）

目标：把「WakeNet 唤醒 → MultiNet 固定指令表」中的**固定指令表**这一段，换成
`wizlight_one_data/pipeline` 训出来的 **DS-CNN 三头分类模型**，其余链路（`light_mgr → wiz_udp`、
Web/REST、WiFi、串口命令行）完全不动。

## 一、只换这一段

```
旧：WakeNet 命中 → MultiNet(mn6_cn, ≤80 条动态拼音表) → vc_map(id) → light_mgr_apply_room()
新：WakeNet 命中 → 采集窗口 → fbank 40×T → ncnn 前向 → 三头解码 → 映射     → light_mgr_apply_room()
```

唤醒词检测、I2S、AFE 的 NS/VAD 前处理都保留；`voice_commands.c` 保留为 A/B 对照路径，
用 Kconfig 开关二选一，改动可随时回退。

## 二、模型契约（与训练侧一字不差，改一边就必须改另一边）

| 项 | 值 | 说明 |
|---|---|---|
| 架构 | `ds_cnn_v2`，39,570 参数 | 深度可分离卷积，无自定义算子 |
| 输入 blob | `in0`，`ncnn::Mat(w=40, h=frames, c=1)` | 内存布局 == 训练时 `[1,1,T,40]` |
| 帧数 | 有效帧向上取整到 **32 帧**的整数倍，上限 **390**（3.9 s） | 短句不补到 390；按桶对齐是硬约束，实测不按桶掉 9 个点 |
| 补位值 | `s = (log(1e-10) - mean) / (std + 1e-5)` | **不要补 0**，0 在 CMVN 域等于「本句平均能量帧」 |
| 特征 | 16 kHz 单声道、预加重 0.97、帧长 400（25 ms）、帧移 160、Hamming、FFT 512、功率谱 `/512`、40 Mel（20–7600 Hz）、`log(max(x,1e-10))`、整句 CMVN | 表由 `pipeline/features.py export_c_tables()` 生成，禁止手抄 |
| 输出 blob | `out0`=room(6)、`out1`=action(5)、`out2`=param(7) | 最后一类固定为 INVALID |
| 阈值 | room / action / param 各 0.55 | 三头里最小值低于阈值即丢弃 |
| 解码 | 结构化：动作定下后，param 只在 `VALID_BIND[action] ∪ {INVALID}` 内取 argmax；置信度仍用原始 softmax | 见 `slots.py decode_result()` |
| 权重 | int8 `model_int8.param/bin` 42.9 KB；fp32 `model.ncnn.param/bin` 156.9 KB | 都进 `model` 分区（SPIFFS） |
| 资源 | 峰值激活 365 KB、PSRAM arena 约 293 KB、建议任务栈 16 KB | 8 MB PSRAM 足够 |

当前训练结果（`s5_deploy/model_meta.json`）：test `joint_valid_acc = 0.9397`、
room 0.977 / action 0.974 / param 0.969。

## 三、标签 → 固件动作（映射表就是全部业务逻辑）

房间（`vc_room_labels`）直接就是中文名，与 NVS 里 `light_cfg_t.room` 的建议填法一致：

| room_id | 0 | 1 | 2 | 3 | 4 | 5 |
|---|---|---|---|---|---|---|
| 文本 | 主卧 | 客厅 | 餐厅 | 走廊 | 次卧 | 无效 |

| action_id | param_id | → `light_action_t` | arg |
|---|---|---|---|
| 0 开灯 | 0 无参数 | `LIGHT_ACT_ON` | 0 |
| 1 关灯 | 0 无参数 | `LIGHT_ACT_OFF` | 0 |
| 2 调亮度 | 1 调亮 | `LIGHT_ACT_DIM_UP` | 0 |
| 2 调亮度 | 2 调暗 | `LIGHT_ACT_DIM_DOWN` | 0 |
| 3 切模式 | 3 夜灯 | `LIGHT_ACT_PRESET` | 4（`s_presets` 里 night 的下标） |
| 3 切模式 | 4 日灯 | `LIGHT_ACT_PRESET` | 0（daylight 5500K/100%） |
| 3 切模式 | 5 暖光 | `LIGHT_ACT_PRESET` | 3（warm 2700K/100%） |

注意：`light_mgr.c` 的 `s_presets` 顺序是 日光0/白光1/冷光2/暖光3/夜灯4/阅读5/关闭6，
**不是**按模型 param 的编号排的，映射必须查上表，不能直接 `arg = param_id`。

`room` 传中文名给 `light_mgr_apply_room()`；若该房间当前没配灯，函数内部按「找不到」处理，
需要在 `voice_nn.c` 里先 `light_mgr_count()` 遍历确认，命中 0 盏时回一句日志并亮红灯。

## 四、要新增/改动的文件

| 文件 | 动作 | 职责 |
|---|---|---|
| `components/voice_cmd/`（从 `pipeline/build/s5_deploy/esp32/` 拷） | 新增 | `cmd_model.cpp/.h`（推理封装）、`cmd_labels.h`、`model_info.h`、`CMakeLists.txt` |
| 同上 `model_int8.param/bin` 或 `model.ncnn.param/bin` | 新增 | `EMBED_FILES` 嵌进 app，权重走 XIP，不占 PSRAM |
| `main/fbank.c/.h` | 新增 | 预加重 → 分帧加窗 → 512 点实数 FFT → 功率谱 → Mel 滤波 → log → 整句 CMVN → 桶对齐 |
| `main/voice_nn.c/.h` | 新增 | 采集窗口管理、调 fbank、调 `vc_model_infer`、按上表映射、调 `light_mgr_apply_room` |
| `main/main.c` | 改 | 唤醒后按 Kconfig 选择 MultiNet 或 `voice_nn`；模型初始化放在 `app_main` 早段 |
| `main/Kconfig.projbuild` | 改 | `VOICE_BACKEND_MULTINET` / `VOICE_BACKEND_NN` 二选一 |
| `main/CMakeLists.txt` | 改 | 加 `fbank.c`、`voice_nn.c`，`REQUIRES voice_cmd` |
| `components/ncnn/src/platform.h` | 改（M1） | `NCNN_INT8 0 → 1`，只在切 int8 时动 |

`voice_commands.c/.h` 不改，作为对照路径留着。

## 五、四个阻塞点（按顺序解决，否则后面全是白工）

1. **`opt.use_esp_nn` 在本工程不存在。**
   `cmd_model.cpp` 里写死了 `g_net.opt.use_esp_nn = 1`，而 `components/ncnn` 是 Tencent 上游裁剪版，
   `option.h` 里没有该字段。先把 `VC_ENABLE_ESP_NN` 改 0 并把这行包进 `#if`，否则编译直接失败。
2. **int8 加载不了：`NCNN_INT8 = 0`。**
   `model_int8.param` 的卷积层带 `8=<scale> 9=1`，`InnerProduct` 带 `8=2`，这些是 int8 量化的
   语义标记，`NCNN_INT8=0` 时读进来是错的值。两条路：
   - M0 走 fp32（156.9 KB），不动 ncnn 配置，先验证链路与精度；
   - M1 打开 `NCNN_INT8=1` 重编（`Quantize/Dequantize/Requantize` 已在裁剪清单里，
     int8 头文件 `convolution_*_int8.h` 也都在 `src/layer/`），再换 int8 权重。
3. **没有 fbank 前端。** 这是本次工作量最大的一块，且必须逐帧对齐
   `pipeline/build/s2_dataset/ref/` 里的 Python 参考特征。表文件用
   `features.export_c_tables()` 重新生成——目前 `pipeline/build/s2_dataset/fbank_tables.h` 是 **0 字节**，
   可用的完整版在 `pipeline/build/_v2_smoke/s2/fbank_tables.h`（7692 B）。
4. **房间只有 5 类。** `template.csv` 里有「客厅、餐厅」这种双房间组合（423 条），
   但 `slots.py` 的 `ROOMS` 只定义了 5 个单房间，模型学不到组合房间。
   本期先按「命中单房间」工作，双房间/自定义房间要么后续加类重训，
   要么在解码后做文本兜底（不进这条路）。

## 六、分阶段

| 阶段 | 内容 | 完成标志 |
|---|---|---|
| M0 | fp32 模型 + fbank 前端 + 三头映射，串口喂固定 wav 的特征 | 同一句话在 PC 与板子上输出同一个 `(room, action, param)` |
| M1 | 切 int8、`NCNN_INT8=1`、量测满窗/典型帧耗时 | int8 与 fp32 结论一致，满窗耗时有实测数字 |
| M2 | 接进唤醒流程：唤醒 → VAD 闭合（或 2.5 s 上限）→ 推理 → 控灯 | 10 条真人语音，正确率与主观体验可复述 |

## 七、验收（照抄 pipeline 的既有口径）

- fbank：与 `s2_dataset/ref` 逐帧比对，`max|Δ| < 1e-4`；
- 推理：`s4 --backend ncnn` 的变长推理与 torch 概率差 < 0.02（定长导出图在端侧按 h 重算，
  这条假设必须先验证）；
- 端到端：唤醒后 1.5 s 短句的整机时延（采集 + 特征 + 前向 + UDP 下发）可接受，目标 < 300 ms。