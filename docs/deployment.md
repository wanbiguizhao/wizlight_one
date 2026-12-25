# 部署与运维手册（wizlight_one）

- 状态：v1，对应当前 `master`
- 日期：2026-12-25
- 读者：首次在本机/新机器部署固件与配套服务的工程师
- 配套：概要设计 `docs/design-overview.md`、详细设计 `docs/design-detail.md`

> 本文覆盖硬件接线、编译环境、固件烧录、两台 Python 服务启动、网络要求、
> 自检与常见问题。环境细节与失败签名另见 `docs/esp-idf-environment.md`。

---

## 1. 部署清单

### 1.1 硬件

| 项 | 规格 |
|---|---|
| 主控 | ESP32-S3，16MB Flash，8MB Octal PSRAM |
| 麦克风 | INMP441（I2S，左声道） |
| 状态灯 | WS2812B（默认，GPIO48）或普通 LED（GPIO39） |
| 被控 | WiZ 智能灯若干，与 ESP32 同一 2.4GHz 网段 |
| 开发机 | Windows，跑 Python 采集服务器 / ASR 主机（可选其一或同机） |

### 1.2 软件

| 组件 | 版本/要求 |
|---|---|
| ESP-IDF | v6.0.2（Espressif 一体化安装器布局） |
| 工具链 | xtensa-esp32s3-elf GCC 15.2，CMake/Ninja/ccache |
| 采集服务器 | Python 3.11+，标准库零依赖 |
| ASR 主机 | Python 3.12 + sherpa-onnx 2.5.1（可选依赖；缺失则 503 降级） |

## 2. 硬件接线

### 2.1 INMP441 → ESP32-S3

| INMP441 | ESP32-S3 | 说明 |
|---|---|---|
| VDD | 3.3V | 供电 |
| GND | GND | 地 |
| SCK | GPIO 4 | I2S BCLK |
| WS | GPIO 5 | I2S LRCK |
| SD | GPIO 6 | I2S 数据 |
| L/R | GND | 接地 → 左声道 |

引脚集中在 `main/pin_config.h`，改板位只动这里。

### 2.2 状态灯

- WS2812B：DIN → GPIO 48，DIN 前串 100Ω–330Ω。
- 普通 LED：正极 → GPIO 39，串 220Ω–1kΩ 到 GND。
- 灯态：绿=听指令；红=指令已下发；蓝=失败/主机异常；灭=待机。

### 2.3 网络

- ESP32、WiZ 灯、开发机必须在同一 2.4GHz 网段、同一广播域；
- 关闭路由器 AP 隔离 / 访客网络隔离；建议给 WiZ 灯分配 DHCP 静态 IP。

## 3. 编译环境（Windows / PowerShell 7）

> 完整环境事实、失败签名与自检见 `docs/esp-idf-environment.md`。要点：

每条编译命令都要在**同一 pwsh 进程**先加载 profile，再调 `idf.py`（进程间环境不保留）：

```powershell
& 'C:\Espressif\tools\Microsoft.v6.0.2.PowerShell_profile.ps1' | Out-Null
Set-Location D:\projects\esp-projects\wizlight_one
idf.py --version        # 期望 ESP-IDF v6.0.2
```

- 不要用 IDF 自带 `export.ps1`（本机安装布局错位）。
- 同一个 build 目录不要并行跑两个 `idf.py`。
- 工程根必须有顶层 `CMakeLists.txt`。

## 4. 固件编译与烧录

### 4.1 首次

```powershell
& 'C:\Espressif\tools\Microsoft.v6.0.2.PowerShell_profile.ps1' | Out-Null
Set-Location D:\projects\esp-projects\wizlight_one
idf.py set-target esp32s3
idf.py build
idf.py -p COMx flash monitor     # Ctrl+] 退出监视
```

### 4.2 三种后端（编译期选择）

| 后端 | 编译参数 | 说明 |
|---|---|---|
| espsr（默认） | `-DVC_VOICE_BACKEND=espsr` | WakeNet + MultiNet mn6_cn，模型进 `model` 分区 |
| wake_ncnn | `-DVC_VOICE_BACKEND=wake_ncnn` | WakeNet 门控 + 自训练三头 ncnn |
| asr | `-DVC_VOICE_BACKEND=asr` | WakeNet 门控 + 上传主机识别 |

**切换后端先 `idf.py fullclean`**，避免旧目标文件残留：

```powershell
idf.py fullclean
idf.py -DVC_VOICE_BACKEND=asr build flash monitor
```

也可 `idf.py menuconfig` → **WizLight Voice → Voice backend** 图形选择。

### 4.3 分区与体积

- `partitions.csv`：`nvs` 24K（0x9000）/ `factory` app 8M（0x10000）/ `model` SPIFFS 7920K。
- espsr 首次 build 会把 wn9_hiesp + mn6_cn + fst/vadnet/nsnet 打包成 `srmodels.bin` 烧入 model 分区。
- 启动日志 `backend:` / `config:` 行即所选后端；wake_ncnn 的 ncnn 权重字节数应与基线一致。

### 4.4 首次联网（三选一）

1. **串口（推荐，无需已有网络）**：monitor 中 `wiz>` 提示符下：
   ```
   wifi scan
   wifi set <SSID> [密码]
   wifi status
   ```
2. Kconfig 兜底：改 `main/Kconfig.projbuild` 的 `WIFI_SSID/PASSWORD` 后重编译（**勿提交真实凭据**）。
3. Web 设置：已联网后控制台 → 设置 → 填 SSID/密码（密码留空=不修改），保存后重启生效。

> Web 改错密码会导致失联，只能靠串口 `wifi set` 救回。

## 5. 配套服务部署（开发机）

### 5.1 采集服务器 `tools/clip_server`

```powershell
cd tools\clip_server
python server.py --data-dir D:\projects\esp-projects\wizlight_data
```

| 参数 | 默认 | 说明 |
|---|---|---|
| `--http-port` | 8390 | 录音上传 TCP 端口 |
| `--udp-port` | 38901 | 发现广播 UDP 端口 |
| `--data-dir` | `D:\projects\esp-projects\wizlight_data` | 录音 + 标注落盘目录（仓库外） |
| `--no-discovery` | 关 | 关闭 UDP 发现应答 |

- 首次以管理员运行 `setup_firewall.ps1` 放行 UDP 38901 / TCP 8390。
- 自检：`python smoke_test.py --host 127.0.0.1`。

### 5.2 ASR 主机 `tools/asr_server`

```powershell
$env:PYTHONNOUSERSITE=0
& D:\ProgramData\anaconda3\envs\nlp\python.exe `
  D:\projects\esp-projects\wizlight_one\tools\asr_server\server.py `
  --archive-dir D:\projects\esp-projects\wizlight_one_data\asr_clips
```

| 参数 | 默认 | 说明 |
|---|---|---|
| `--http-port` | 8391 | 识别 HTTP 端口 |
| `--udp-port` | 38902 | 发现应答 UDP 端口 |
| `--model-dir` | 仓库内 SenseVoice 目录 | int8 ONNX + tokens.txt |
| `--archive-dir` | 不归档 | 识别录音 + 结果 JSON 按日期落盘 |
| `--threads` | 2 | 推理线程数 |
| `--language` | zh | auto/zh/en/ko/ja/yue |
| `--no-discovery` / `--no-engine` | 关 | 关发现应答 / 强制 503 降级联调 |

- 首次管理员运行 `setup_firewall.ps1` 放行 UDP 38902 / TCP 8391。
- 未装 sherpa-onnx 或缺模型：服务照常启动，`/health` 报 `engine_ok=false`，识别返回 503，端侧按离线处理。
- 自检：`python smoke_test.py`（`--no-engine` 走降级路径）。

### 5.3 端口与 proto 对照

| 服务 | proto | UDP 发现 | HTTP | NVS 缓存 key |
|---|---|---|---|---|
| 采集 | `wizrec` | 38901 | 8390 | `recsrv` |
| ASR | `wizasr` | 38902 | 8391 | `asrsrv` |
| WiZ 灯 | — | 38899 | — | — |

## 6. 网络与防火墙

- Windows 网络配置为**专用**网络，否则防火墙规则不生效。
- 确认路由器无 AP 隔离、访客网络不隔离广播。
- 服务先启动，设备再上电；设备换 IP 无需碰端侧（健康检查失败自动重发现）。
- 两台服务可同机部署，proto/端口/NVS key 独立，互不串扰。

## 7. 数据目录与隐私边界

| 位置 | 内容 | 是否进 git |
|---|---|---|
| `data/`（仓库内） | 采集录音与台账（gitignore） | 否 |
| `D:\projects\esp-projects\wizlight_data\` | clip_server 落盘与导出 | 否（仓库外） |
| `D:\projects\esp-projects\wizlight_one_data\` | 训练流水线/数据集/ASR 归档 | 否（仓库外） |
| `model/`（仓库内） | 随仓库管理的离线模型 | 视既定节奏 |

录音含家人声音，仅存本地局域网，不上云、不进 git。

## 8. 测试与自检

### 8.1 一键测试（无需硬件）

```powershell
.\tests\run_all.ps1              # 固件 host 测试 + 两台服务器测试
.\tests\run_all.ps1 -SkipHost    # 只跑服务器侧（无 WSL 自动降级）
```

| 层 | 位置 | 覆盖 |
|---|---|---|
| 固件纯逻辑 | `tests/host/test_rec_capture.c` | WAV 头/clip_id/pre-roll/VAD/截断/策略/统计，ASan/UBSan |
| 采集服务 | `tools/clip_server/test_clip_server.py` | 拒收/multipart/预标注/原子落盘/幂等/HTTP/发现/导出 |
| ASR 服务 | `tools/asr_server/test_asr_server.py` | 意图解析/协议校验/HTTP 路由 |
| 跨语言契约 | `TestFirmwareContract` | 固件产出 WAV fixture 通过服务器 validate |

### 8.2 上板核对清单

1. 启动日志后端标识与预期一致，堆余量正常；
2. 串口 `wifi status` 已联网拿到 IP/RSSI；
3. `rec status` / `asr status` 显示服务器在线；
4. 说唤醒词 + 指令，主机返回正确房间/动作，灯控生效；
5. 关掉主机再说指令，设备回待机不卡死；重启主机后下次唤醒自动连上。

## 9. 常见问题排查

| 现象 | 先查 | 参考 |
|---|---|---|
| 设备发现不到服务器 | 网络是否专用、防火墙规则、AP 隔离、UDP 端口 | 本文 §6；`voice-upload-usage.md` |
| 识别不到房间 | 灯表房间名与白名单、拼音/中文映射 | `design-detail.md` §7.2 |
| 录音被标成拒识 | 采集封盘与识别返回时序；采集策略 | `design-detail.md` §4.3 |
| 编译 PermissionError/管道失败 | 会话权限、工作区 ACL、旧 build 目录 | `esp-idf-environment.md` §4 |
| 切后端后行为错乱 | 是否 fullclean、旧目标残留 | 本文 §4.2 |
| 灯态残留/任务卡死 | 退出链路 diag 打点、RMT 发送 | `docs/skills/` 对应排障卡 |

## 10. 二次开发环境搭建

1. 克隆仓库，确认 ESP-IDF v6.0.2 环境可用（§3）；
2. 首次 `idf.py set-target esp32s3` 后 `idf.py build` 拉取 esp-sr 依赖（需联网）；
3. 服务器侧：采集服务用系统 Python；ASR 主机按 `tools/asr_server/README.md` 准备 conda `nlp` 环境；
4. 跑 `tests/run_all.ps1` 确认基线全绿再改动；
5. 提交前按 `docs/skills/git-precommit-safety-review/SKILL.md` 显式 add，截留 `sdkconfig`、`.vscode/settings.json`、录音数据与构建产物。
