# 基线（baseline）— 深度学习控灯改造前的固件快照

- 建立时间：2026-11-23
- 代码状态：ESP-SR 唤醒 + MultiNet 指令识别 + WiZ UDP 控灯 + Web 控制台，可编译、可烧录。
- 用途：后续把“固定指令表”的控灯逻辑换成深度学习模型（意图/槽位）时，用本快照做对照与回退点。

## 一、入库范围（人写的、能重建固件的部分）

| 路径 | 内容 |
|---|---|
| `main/` | 固件全部业务代码（24 个文件）：`main.c` 集成、I2S/AFE、`voice_commands` 指令表、`light_mgr` 调度、`wiz_udp` 协议、`http_server` + `web/index.html`、`wifi_app`、`console_app`、`nvs_store`、`led`、`pin_config.h`，以及 `ncnn_probe.cpp` |
| `components/ncnn/` | ESP32-S3 裁剪版 ncnn（`ncnn_layers.cmake` 是唯一裁剪清单；`src/` 保留完整上游源码，未参与编译的文件也在） |
| `components/sherpa_ncnn/` | sherpa-ncnn 的 5 个自定义层（`SherpaMetaData`、`Stack`、`TensorAsStrided` 等），运行期注册 |
| `main/idf_component.yml` + `dependencies.lock` | 依赖声明与锁定（esp-sr 2.6.0、esp-tflite-micro 等） |
| `sdkconfig` + `sdkconfig.defaults` | 实际构建配置（含 N16R8、Octal PSRAM、wn9_hiesp、mn6_cn、VAD/NS 模型选择） |
| `partitions.csv` | nvs / factory(8M) / model(7920K) |
| `CMakeLists.txt`、`.clangd`、`.vscode/`、`wizlight_one.code-workspace` | 工程与 IDE 配置 |
| `template.csv` | 意图数据集模板（`text,action,room_mask,mode_mask,act_text,room_desc,mode_name,required_words`），深度学习路线的输入格式 |
| `docs/` | 环境说明与本文件 |

## 二、不入库范围（都能重建，见 `.gitignore`）

| 路径 | 大小 | 为什么排除 / 怎么重建 |
|---|---|---|
| `build/` | ~395 MB | `idf.py build` 产物 |
| `managed_components/` | ~409 MB | 组件管理器按 `idf_component.yml` 自动拉取 |
| `ncnn/` | ~252 MB | 上游完整源码，仅对照用（`components/ncnn/README.md` 已说明不参与 IDF 编译） |
| `sherpa-ncnn/` | ~6.8 MB | 同上，上游完整源码 |
| `model/` | ~24 MB | `sherpa-ncnn-streaming-zipformer-zh-14M-2023-02-23`（k2-fsa release，apache-2.0），按需下载 |
| `components/ncnn/.git-upstream/` | ~136 MB | 原 `components/ncnn/.git`（Tencent/ncnn 全历史），与本基线无关，已改名保留在本机 |

## 三、基线自检与重建

```powershell
& "C:\Espressif\tools\Microsoft.v6.0.2.PowerShell_profile.ps1"
cd D:\projects\esp-projects\wizlight_one
idf.py set-target esp32s3
idf.py build
idf.py -p COM12 flash monitor
```

串口应能看到 `ncnn: self-test 52/52 layers ok`、`sherpa: self-test 5/5 …`，以及唤醒词/指令识别日志。

## 四、下一阶段的改动边界（基线之后）

- 只替换“听到语音 → 判定 (动作, 房间, 模式)”这一段：`voice_commands.c` 的固定指令表 → 模型推理输出；
- 控灯执行链路 `light_mgr → wiz_udp` 保持不动，保证新旧两条路线共用同一出口；
- 模型与特征前处理优先复用 `components/ncnn` + `components/sherpa_ncnn`（已在基线上验证层表可用）。
