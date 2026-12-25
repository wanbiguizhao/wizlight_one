# 语音后端编译说明（esp-sr 命令词 / WakeNet+ncnn 混合 / 局域网 ASR 主机）

工程通过**编译期宏**三选一选择语音后端，三套链路互斥编译，互不影响。

> 已下架：纯常开自训练 ncnn 后端（`VC_VOICE_BACKEND_NCNN` 独立链路，
> `-DVC_VOICE_BACKEND=ncnn`，能量 VAD 常开监听）。其识别侧源文件仅由
> wake_ncnn 混合链路复用。局域网 ASR 主机方案见 `docs/asr-server-design.md`。

## 后端选择

| 后端 | 宏 / Kconfig | 链路 | 模型 |
| --- | --- | --- | --- |
| esp-sr 命令词（默认） | `VC_VOICE_BACKEND_ESPSR` | WakeNet + MultiNet(mn6_cn) 命令词 | Flash `model` 分区原模型 |
| WakeNet + ncnn 混合（legacy） | `VC_VOICE_BACKEND_WAKE_NCNN` | esp-sr WakeNet 唤醒门控 → 命中后 PCM 交自训练 ncnn 识别 | WakeNet 走 Flash `model` 分区；ncnn 模型嵌入 Flash |
| 局域网 ASR 主机 | `VC_VOICE_BACKEND_ASR` | WakeNet 门控 → 切句 → 整句 WAV 上传主机识别 | 端侧无识别模型；主机 sherpa-onnx SenseVoice |

## 编译命令

工作目录：工程根 `D:\projects\esp-projects\wizlight_one`，先 `idf.py set-target esp32s3`（首次）。

### 1. 默认 esp-sr 命令词模式（保留原链路，不改）

```powershell
idf.py build
```

等价于显式指定：

```powershell
idf.py -DVC_VOICE_BACKEND=espsr build
```

### 2. WakeNet 唤醒 + 自训练 ncnn 混合模式（legacy）

```powershell
idf.py -DVC_VOICE_BACKEND=wake_ncnn build
```

### 3. 局域网 ASR 主机模式

```powershell
idf.py -DVC_VOICE_BACKEND=asr build
```

或 menuconfig 图形选择：

```powershell
idf.py menuconfig
# 菜单 WizLight Voice -> Voice backend -> 三个选项之一
```

烧录 / 监视器（把后端参数换成上面对应取值）：

```powershell
idf.py -DVC_VOICE_BACKEND=wake_ncnn flash monitor
```

> 切换后端后建议先 `idf.py fullclean`，避免上一后端的目标文件残留。
> 注意：`idf.py -DVC_VOICE_BACKEND=...` 是命令行覆盖，**不会改写落盘的 `sdkconfig`**；
> 代码已按"命令行 -D 优先于 sdkconfig"解析。若中途用过 menuconfig 改过后端，先
> `idf.py fullclean` 再带 `-D` 重编，避免旧配置残留。启动日志的 `backend:` 行即所选后端。

## 混合链路（wake_ncnn）行为

- AFE **只创建 WakeNet + VAD**，不创建 MultiNet（mn6 3.68 MB 不进固件，省 Flash）。
- 待机只听唤醒词；`wakeup_state == WAKENET_DETECTED` 后进入 5 s 命令窗口（`VC_WAKE_CMD_WINDOW_MS`，
  在 `main.c` 可调），窗口内 AFE 输出的 PCM 交能量 VAD 切句 → Fbank → ncnn 三头分类 → 桥接下发。
- 每条指令识别完刷新窗口；超时回到待机，重新等待唤醒词。
- 识别侧代码（`cmd_model.cpp / vc_frontend.c / vc_endpoint.c / vc_bridge.c`）与纯 ncnn 后端共用。

## 启动镜像自检日志

上电串口会打印后端标识与堆余量，用于确认烧录了正确镜像：

```
=== WizLight boot | backend: WakeNet(wake) + self-trained ncnn ===
config: WakeNet wake-word gating + self-trained ncnn
heap: internal=... B, PSRAM=... B free
WakeNet model: wn9_hiesp, wake words: ...
ncnn model loaded (fp32), params=1650 weights=156852 bytes
```

- `backend:` / `config:` 两行即所选后端；
- WakeNet 模型名与唤醒词从 Flash `model` 分区加载；
- ncnn 权重字节数应与 `model.ncnn.bin` 一致（156852 B）；
- 若后端名不对，说明上一后端目标文件残留，`fullclean` 后重编。

## 工程结构（ncnn 后端新增部分）

```
main/voice_model/
├── vc_config.h          # 后端开关宏（被 main.c / CMake 引用）
├── cmd_model.cpp/.h     # ncnn 推理封装、softmax、阈值/结构化解码
├── vc_frontend.c/.h     # Fbank 前端：预加重→窗→DFT→Mel→log→frame CMVN→按桶补齐
├── vc_endpoint.c/.h     # 能量 VAD 状态机：起句/判停/预录/最长句截断
├── vc_bridge.c/.h       # room/action/param id → light_mgr 动作/房间 映射
├── model_info.h         # 类别数/阈值/输入/资源预算（自动生成，勿手改）
├── cmd_labels.h         # 中文名 + 动作-参数绑定矩阵
├── fbank_tables.h       # Hamming 窗 + Mel 边界表（自动生成，勿手改）
├── model.ncnn.param     # FP32 模型图（EMBED_FILES 进 Flash）
└── model.ncnn.bin       # FP32 权重
```

## 资源预算复核（ESP32-S3 N16R8，16 MB Flash / 8 MB Octal PSRAM）

### Flash（分区：factory app 8 MB；model data spiffs 7920 KB）

| 占用 | espsr | ncnn（常开） | wake_ncnn 混合 |
| --- | --- | --- | --- |
| WakeNet wn9_hiesp（spiffs） | ≈ 284 KB | 不挂 | ≈ 284 KB |
| VAD vadnet1_medium（spiffs） | ≈ 281 KB | 不挂 | ≈ 281 KB |
| MultiNet mn6_cn（spiffs） | ≈ 3607 KB | 不挂 | **不挂**（混合链路不用命令词网络） |
| ncnn FP32 模型（app 嵌入） | — | 153.2 KB bin + 1.6 KB param | 153.2 KB bin + 1.6 KB param |
| NSN webrtc（spiffs） | 小 | 不挂 | 小 |

- spiffs 分区 7.92 MB：espsr 三项合计 ≈ 4.2 MB，余量充足；混合链路只放 WakeNet + VAD，余量更宽裕。
- app 分区 8 MB：纯 ncnn / 混合链路 app 代码 + ncnn 模型 ≈ 数十 KB 量级，远在 8 MB 内。
- 备注：当前 sdkconfig 仍勾选了 `mn6_cn`（spiffs 会被打包进 model 分区），但混合链路代码路径不加载它；
  若要进一步省 spiffs 空间，可在 menuconfig 把 MultiNet 选 `NONE`（仅 espsr 后端需要 mn6）。

### PSRAM（8 MB）

| 占用 | 估算 | 说明 |
| --- | --- | --- |
| ncnn arena（FP32） | ≈ 299.5 KB | 推理临时 arena，见 model_info.h |
| 输入 fbank 静态缓冲 | ≈ 61 KB（BSS） | 390 × 40 × 4 B，在 `g_input_buf`，不放任务栈 |
| AFE 工作缓冲 | 数百 KB 级 | WakeNet + VAD 单麦，由 AFE 内部在 PSRAM 分配 |
| 一句音频缓冲 utt（PSRAM） | ≈ 124 KB | 3.9 s × 16 kHz × int16 |
| feat / i2s32 / block（PSRAM） | 数十 KB | 特征与读块缓冲 |

- 混合链路 PSRAM 叠加 AFE 缓冲 + ncnn arena + 输入缓冲，合计在 1 MB 量级以内，8 MB 余量充足。
- 任务栈 ≥ 16 KB；静态模型与特征缓冲均在 PSRAM/BSS，不压任务栈。

## 结果 → 灯控映射

| 模型输出 | id | 灯控动作 |
| --- | --- | --- |
| 开灯 | action 0 | `LIGHT_ACT_ON` |
| 关灯 | action 1 | `LIGHT_ACT_OFF` |
| 调亮度 | action 2, param 1 调亮 | `LIGHT_ACT_DIM_UP` |
| 调亮度 | action 2, param 2 调暗 | `LIGHT_ACT_DIM_DOWN` |
| 切模式 | action 3, param 3 夜灯 | 预设索引 4（夜灯） |
| 切模式 | action 3, param 4 日灯 | 预设索引 0（日光） |
| 切模式 | action 3, param 5 暖光 | 预设索引 3（暖光） |

房间 id → 中文房间名（与灯表 `room` 字段 strcmp 对齐）：0 主卧 / 1 客厅 / 2 餐厅 / 3 走廊 / 4 次卧。

## 上板前核对清单

- [ ] 启动日志后端名与所选编译参数一致；ncnn 权重字节数 = 156852。
- [ ] 前端对齐：`ref.wav` 提特征与 `ref_feat.npy[:150]` 逐帧误差 ≤ 1e-3。
- [ ] `vc_model_init_mem` 返回 0；三个 blob `out0/out1/out2` 都 extract 成功。
- [ ] 结构化解码：调亮度不出夜灯/日灯/暖光；切模式不出调亮/调暗。
- [ ] 静音/噪声/无关人声至少一头落 INVALID 或低于 0.55 阈值，`valid=0`。
- [ ] 混合链路：唤醒词能命中；窗口内指令可被 ncnn 识别；超时回待机。

## 已知事项 / 风险

1. **当前固定 FP32**：本地裁剪后的 `components/ncnn` 未开 `NCNN_INT8`，int8.param 的
   `8=int8_scale_term` 会直接判 `load_param` 失败，因此工程嵌入 FP32 产物
   `model.ncnn.param/.bin`（156852 B），`VC_ENABLE_ESP_NN` 已置 0。FP32 权重比 int8 大
   约 114 KB，占 Flash 嵌入区、推理 arena 走 PSRAM；日后若要回 int8，需先在组件里补齐
   int8 量化层与前向路径，再把 CMakeLists 的 `NCNN_EMBED` 换成 int8 产物文件名。
2. **前端 DFT 为朴素实现**：`vc_frontend.c` 目前用直接 DFT 算 257 个 bin，典型句 ~237 帧；
   若实时性不达标，再换 radix-2 基 256 点 FFT，特征参数不变。
3. **阈值未最终定死**：真机采 30~50 条后按置信度分布复核 `model_info.h` 三个 0.55 阈值。
4. **单任务假设**：`g_net / g_input_buf` 静态单实例，不要在多任务并发调用推理。
5. **AFE 输出 PCM 口径**：混合链路用 AFE fetch 的 `res->data`（经 NS/VAD 后通道）；若实测特征
   电平/口音偏差大，可改为在唤醒后直接从 I2S 原始 PCM 切句。
