# wizlight_one — ESP32-S3 语音 + Web 控制 WiZ 灯（局域网 UDP）

单颗 **INMP441** 麦克风，语音后端**编译期三选一**：
**esp-sr 命令词**（WakeNet + MultiNet mn6_cn，默认）/ **WakeNet + ncnn 混合**（legacy，唤醒门控）/
**局域网 ASR 主机**（切句上传主机识别）。识别到指令后通过 **WiZ UDP 本地协议（端口 38899）**
控制真实 WiZ 灯；同时内置 **Web 控制台**（WiFi + HTTP + REST API），可发现/添加/编辑/删除灯、
开关/调光/色温/预设，全程局域网本地，无云端依赖。

另配套**录音采集 → 人工标注 → 训练集导出**的数据闭环（`rec_*` 固件模块 +
`tools/clip_server` 采集服务器），用于持续补录真实语音、迭代端侧模型。

- 唤醒词：**"Hi, ESP"**（wn9_hiesp，espsr / wake_ncnn 后端使用）
- 语音/Web 两条通道汇到同一套 `light_mgr → wiz_udp` 控制逻辑
- 录音仅存本地局域网，不上云、不进 git（`data/` 已忽略）

## 一、目录结构

```
wizlight_one/
├── CMakeLists.txt            # 工程入口
├── partitions.csv            # factory(app 8M) + model(spiffs 7920K) + nvs
├── sdkconfig.defaults        # esp32s3 / 16MB / 8MB octal PSRAM / 关任务WDT
├── components/ncnn/          # 本地裁剪版 ncnn（FP32，未开 INT8）
├── main/
│   ├── CMakeLists.txt        # 源文件 + 依赖 + 内嵌 web/index.html + 嵌入 ncnn 模型
│   ├── Kconfig.projbuild     # WiFi 兜底 / 语音后端选择 / Recorder 菜单
│   ├── idf_component.yml     # esp-sr（registry 2.6.0，自动带 esp-dsp/dl/cjson）
│   ├── pin_config.h          # ★所有引脚（I2S 麦克风 / LED）都在这里
│   ├── led.c / led.h         # WS2812B 或普通绿 LED（语音状态指示）
│   ├── nvs_store.c / .h      # 持久化：sys 配置 + 灯列表（NVS）
│   ├── wifi_app.c / .h       # STA 联网：运行时切换 SSID/密码、扫描、断线重连
│   ├── console_app.c / .h    # 串口命令行（UART0）：wifi … / rec …
│   ├── wiz_udp.c / .h        # WiZ UDP 38899：setPilot/getPilot/registration 发现
│   ├── light_mgr.c / .h      # 灯列表管理 + 控制调度（单灯/房间/全部）
│   ├── http_server.c / .h    # Web 控制台 + REST API（8 组）
│   ├── voice_commands.c / .h # espsr 动态指令表：全局 7 + 每房间 9（中→拼音）
│   ├── ncnn_probe.cpp / .h   # 启动时 ncnn 组件自检（串口搜 "ncnn:"）
│   ├── rec_capture.c / .h    # 录音截取：pre-roll 320ms + 静音判停 + WAV 封装
│   ├── rec_discovery.c / .h  # 采集服务器发现：UDP 38901 广播 + NVS 缓存 + 健康检查
│   ├── rec_upload.c / .h     # 上传任务：HTTP multipart + CRC32 + 幂等 + 8 段离线队列
│   ├── asr_discovery.c / .h  # ASR 主机发现：UDP 38902 广播 + NVS 缓存 + 健康检查
│   ├── asr_client.c / .h      # ASR 识别客户端：multipart 上传 + 响应解析 + 动作映射
│   ├── voice_model/          # 自训练 ncnn 后端（详见其 README.md）
│   │   ├── vc_config.h       # 后端开关宏
│   │   ├── cmd_model.cpp/.h  # ncnn 推理封装、softmax、阈值/结构化解码
│   │   ├── vc_frontend.c/.h  # Fbank 前端（预加重→窗→DFT→Mel→log→CMVN）
│   │   ├── vc_endpoint.c/.h  # 能量 VAD 状态机：起句/判停/预录/截断
│   │   ├── vc_bridge.c/.h    # 三头 id → light_mgr 动作/房间映射
│   │   ├── model.ncnn.param/.bin  # FP32 模型（EMBED_FILES 嵌入 Flash）
│   │   └── model_info.h / cmd_labels.h / fbank_tables.h  # 自动生成，勿手改
│   ├── web/index.html        # 内嵌 Web 控制台
│   └── main.c                # 集成：nvs→wifi→http→按后端条件编译三套语音循环
├── tools/
│   ├── clip_server/          # 采集服务器（Python 标准库，零依赖）+ 标注导出 + 配额抽样
│   ├── asr_server/           # 局域网 ASR 主机：UDP 发现 + HTTP 识别 + 意图槽位解析
│   └── asr_eval/             # sherpa-onnx SenseVoice 离线转写评测（PC CPU）
├── tests/
│   ├── run_all.ps1           # 一键测试入口（固件 host + 服务器契约）
│   └── host/                 # rec_capture host 单测（WSL gcc + stub，ASan/UBSan）
├── docs/                     # 需求/契约/交接/排障文档（见第九节索引）
└── data/                     # 采集录音与台账（已 gitignore，隐私不进 git）
```

## 二、硬件接线

### INMP441 → ESP32-S3
| INMP441 引脚 | 接到 | 说明 |
|---|---|---|
| VDD | 3.3V | 供电 |
| GND | GND | 地 |
| SCK | GPIO **4** | I2S 位时钟 (BCLK) |
| WS | GPIO **5** | I2S 声道选择 (LRCK) |
| SD | GPIO **6** | I2S 数据 |
| L/R | **GND** | 接地 → 左声道输出（代码按左声道读取）|

引脚在 `main/pin_config.h` 改。

### LED（语音状态指示）
- WS2812B（默认，`LED_TYPE_WS2812=1`）：DIN→GPIO **48**，DIN 前串 100Ω–330Ω。
- 普通绿 LED（`=0`）：正极→GPIO **39**，串 220Ω–1kΩ 到 GND。
- 含义：**绿灯**=正在听指令；识别到指令并下发控灯=**红灯闪烁**。
  wake_ncnn 后端为**单条即回待机**：识别完一条立即熄灯，下一条须重新唤醒。

### WiZ 灯
需与 ESP32 在**同一 2.4GHz 网段**；建议在路由器给灯设 DHCP 静态 IP，方便 Web 添加。

## 三、语音后端（编译期三选一）

| 后端 | 编译参数 | 链路 | 模型 |
|---|---|---|---|
| esp-sr 命令词（默认） | `-DVC_VOICE_BACKEND=espsr` | WakeNet 唤醒 + MultiNet(mn6_cn) 命令词 | Flash `model` 分区 |
| WakeNet + ncnn 混合（legacy） | `-DVC_VOICE_BACKEND=wake_ncnn` | 唤醒门控 → 命中后 PCM 交 ncnn 识别 | WakeNet 走 `model` 分区 + ncnn 嵌入 |
| 局域网 ASR 主机 | `-DVC_VOICE_BACKEND=asr` | WakeNet 门控 → 切句 → 整句 WAV 上传主机识别 | 端侧无识别模型；主机 sherpa-onnx SenseVoice |

> 已下架：纯常开自训练 ncnn 后端（`-DVC_VOICE_BACKEND=ncnn`，能量 VAD 常开监听）。
> ASR 主机方案（同步/异步选型、新旧设备兼容、发现协议、协议规格）见
> **`docs/asr-server-design.md`**；主机服务在 `tools/asr_server/`。

- 也可 `idf.py menuconfig` → **WizLight Voice → Voice backend** 图形选择。
- 命令行 `-D` 优先于落盘 `sdkconfig`；**切换后端先 `idf.py fullclean`**，避免旧目标文件残留。
- 启动日志 `backend:` / `config:` 行即所选后端；wake_ncnn 的 ncnn 权重字节数应为 **156852 B**。
- **wake_ncnn 行为（B 方案）**：待机只听唤醒词；命中后绿灯进入命令态，
  **识别完一条立即熄灯收段回待机**，不留免唤醒宽限；`VC_WAKE_CMD_WINDOW_MS`（5s，`main.c`）
  只兜底"唤醒后一直不说命令"的空闲超时。混合链路不加载 mn6（省 ~3.6MB spiffs）。
- **asr 行为**：待机只听唤醒词；命中后绿灯切句上传，主机返回结构化意图后下发；
  主机不可达/引擎 503 时蓝灯回待机，不阻塞音频循环。
- ncnn 模型细节、资源预算、上板核对清单见 **`main/voice_model/README.md`**。

## 四、编译与烧录（IDF v6.0.2）

```powershell
& "C:\Espressif\tools\Microsoft.v6.0.2.PowerShell_profile.ps1"
cd D:\projects\esp-projects\wizlight_one
idf.py set-target esp32s3     # 首次
idf.py build                   # 默认 espsr；首次自动拉取 esp-sr 2.6.0（需联网）
idf.py -p COMx flash monitor  # 烧录 app + model 分区，串口监视

# 换后端（先 fullclean）：
idf.py fullclean
idf.py -DVC_VOICE_BACKEND=wake_ncnn build flash monitor   # legacy 混合
idf.py -DVC_VOICE_BACKEND=asr      build flash monitor   # 局域网 ASR 主机
```

> espsr 后端首次 `build` 会用 `movemodel.py` 把 wn9_hiesp + mn6_cn + fst + vadnet + nsnet
> 打包成 `srmodels.bin` 烧进 `model`(spiffs) 分区。环境初始化走官方 PowerShell profile，
> 不要用 IDF 自带 export.ps1（详见 `docs/esp-idf-environment.md`）。

### 首次联网（三种方式）
1. **串口命令行（推荐，不需要已有网络）**：烧录后打开串口（`idf.py -p COMx monitor`，
   或任意 115200 8N1 串口工具），在 `wiz>` 提示符下：
   ```
   wiz> wifi scan
   wiz> wifi set MyHome 12345678
   wiz> wifi status
   ```
   立即生效、无需重启，凭据写入 NVS。详见第六节。
2. 直接改 `main/Kconfig.projbuild` 里的 `WIFI_SSID`/`WIFI_PASSWORD`，重编译烧录；
3. 已联网时也可以从 Web 控制台 → **设置** → 填 SSID/密码 → 保存（自动重启生效）。
   > 网页设置框不回填密码，**密码留空表示不修改**；要改密码或切到开放网络，用串口
   > `wifi set` 更可靠（Web 改错密码会导致设备失联，只能靠串口救回）。

## 五、使用（Web 控制台）

设备联网后，浏览器打开 `http://<esp-ip>/`（IP 可从串口日志或路由器后台查到）：

| 区块 | 功能 |
|---|---|
| 顶栏 | 统计（共 N 盏 / 在线 M / 本机 IP / 语音开关）、发现设备、设置、刷新 |
| 灯卡片 | 在线状态点、名称 + IP + 房间、开关拨杆 |
| 亮度滑块 | 1–100%，即时下发 |
| 色温滑块 | 2200–6500K，步进 100，即时下发 |
| 预设按钮 | 日光 / 白光 / 冷光 / 暖光 / 夜灯 / 阅读 / 关闭 |
| 名称/房间编辑 | 弹窗改「名称」与「房间」（语音按房间识别） |
| 删除 | 二次确认后移除该灯配置 |
| 发现弹窗 | 广播扫描约 3 秒，列出发现的灯（IP/MAC/RSSI），一键添加 |
| 设置弹窗 | WiFi SSID/密码（密码留空=不修改；改后重启生效）、启用语音开关 |
| 自动刷新 | 每 20 秒拉取灯状态 |

> **房间名与语音（espsr 后端）**：mn6_cn 是拼音 BPE 模型，指令必须用拼音。房间名可填中文
> （内置常用房间中→拼音字典，如"餐厅"→"can ting"），也可直接填拼音如 `can ting`。
> 改房间后**重启**即重建语音指令表。ncnn 后端房间为固定五房（见第七节）。

## 六、串口命令行（WiFi 配置 / 录音采集 / 救急）

设备启动时在 UART0（GPIO43/44，即板载 USB 转串口的 COM 口，115200 8N1）拉起命令行
（提示符 `wiz>`）。**不需要先联网，也不需要重启**即可完成 WiFi 配置，也是配错
SSID/密码后的唯一远程救回手段。

| 命令 | 说明 |
|---|---|
| `wifi status` | 已保存的 SSID、密码是否为空，以及当前 SSID / IP / RSSI / 信道 |
| `wifi scan` | 扫描周边 AP（约 2 秒），按信号从强到弱列出 CH / RSSI / 加密 / SSID |
| `wifi set <ssid> [password]` | 保存到 NVS **并立即连接**（密码留空 = 开放网络） |
| `wifi connect` | 用已保存的配置重连（含 Kconfig 兜底配置） |
| `wifi disconnect` | 断开并停止自动重连（凭据仍保留） |
| `wifi forget` | 清除已保存的 SSID / 密码 |
| `rec status` | 录音开关/策略/服务器/收段与上传统计 |
| `rec on \| off` | 录音上传开关（NVS 持久化，立即生效） |
| `rec policy all\|recognized` | 采集策略：全部唤醒段（含难例）/ 仅识别成功段 |
| `rec server [ip [port]]` | 查看/手动指定采集服务器（省略 port=8390） |
| `rec discover` | 立即 UDP 广播重新发现服务器 |
| `restart` | 重启设备 |
| `help` | 列出命令 |

说明：

- 命令输入与日志共用 UART0，启动阶段模型加载的日志会和提示符混在一起，属正常现象；
  敲 `help` 回车即可看到提示符。若用**原生 USB 口**（USB-Serial-JTAG）连接，只能看到
  日志、无法输入命令——请用板载 USB 转串口的 COM 口。
- `wifi set` 写本工程自己的 NVS 命名空间（`store/sys`），重启后依然生效；网页
  「设置」里的 SSID 也会同步更新（密码始终不回显）。
- SSID 最长 31 字节，密码最长 63 字节。断线自动重连：先快速重试 5 次，之后每 15 秒
  再试一次，路由器重启后能自己恢复。
- 串口命令行等价于物理接触设备，未做口令保护；不需要时可注释掉 `main.c` 里的
  `console_app_start()` 并从 `main/CMakeLists.txt` 移除 `console_app.c`。

## 七、语音指令

### espsr 后端（动态指令表，mn6_cn 拼音）

- **全局（无房间）7 条**：打开灯 / 关闭灯 / 关掉灯 / 全部开灯 / 全部关灯 / 把灯调亮 / 把灯调暗。
  **全局指令只作用于客厅、餐厅**（`voice_commands.c` 的 `s_global_rooms`）。
- **每房间 9 条**（以"客厅"=ke ting 为例）：
  `打开客厅的灯` / `关闭客厅的灯` / `关掉客厅的灯` /
  `客厅的灯变成日光灯` / `客厅的灯变成夜灯` / `客厅的灯调成白光` /
  `调整客厅夜灯模式` / `把客厅的灯调亮` / `把客厅的灯调暗`。
- 识别到指令 → `light_mgr_apply_room(room, action, arg)`，按房间批量执行。
- 预设：日光 5500K/100%、白光 4000K/80%、冷光 6500K/100%、暖光 2700K/100%、
  夜灯 2700K/5%、阅读 4500K/70%、关闭。

### ncnn / wake_ncnn 后端（自训练三头分类）

- 三个输出头：**房间**（主卧/客厅/餐厅/走廊/次卧）× **动作**（开灯/关灯/调亮度/切模式）
  × **参数**（调亮/调暗/夜灯/日灯/暖光），结构化解码 + 0.55 置信度阈值拒识。
- 说法不受固定指令表限制（训练语料覆盖的口语说法均可），映射见
  `main/voice_model/README.md` 的"结果 → 灯控映射"。

## 八、录音采集与训练数据闭环

```
唤醒 / 常开 VAD 切句
  → rec_capture 截取指令段（pre-roll 320ms + 静音判停截尾，10s 上限）
  → rec_upload 队列（PSRAM 8 段，队满丢最旧，断电即失）
  → rec_discovery：NVS 缓存健康检查 → 失败才 UDP 广播 38901 探测
  → HTTP multipart POST /api/v1/clips（meta JSON + WAV，CRC32 校验，clip_id 幂等）
  → clip_server 落盘：clips/<日期>/<clip_id>.wav + .json（旁挂标注）
  → 人工标注 → export.py → template.csv 同构训练集
```

- **服务器**（开发机 Windows，Python 3.11+ 零依赖）：
  ```powershell
  cd tools\clip_server
  .\setup_firewall.ps1     # 首次，管理员：放行 UDP 38901 + TCP 8390
  python server.py         # 数据默认存仓库外 D:\projects\esp-projects\wizlight_data
  python smoke_test.py --host 127.0.0.1   # 无硬件端到端自检
  python export.py --data-dir <数据目录>  # 导出训练集（与 template.csv 同构）
  ```
- **设备端零配置**：服务器先启动，设备唤醒说话后自动发现并上传；服务器换 IP
  无需碰设备（健康检查失败自动重新广播）。三个语音后端均支持录音旁路。
- Web `GET /api/status` 的 `rec` 字段：queued/uploaded/failed/dropped/rejected/last_err/server。
- **隐私**：录音含家人（含儿童）声音，仅存本地局域网，不上云、不进 git；
  仓库内 `data/` 已 gitignore。
- 完整操作手册 / 标注规则 / 故障排查：**`docs/voice-upload-usage.md`**；
  需求与决策记录：`docs/voice-upload-requirements.md`；
  补录配额口径：`docs/recording-quota.md`（`quota_sample.py` 固定 seed 可复现）。

## 九、测试与工具

### 一键测试（无需硬件）

```powershell
.\tests\run_all.ps1              # 固件 host 测试 + 服务器测试，任一失败退出码 1
.\tests\run_all.ps1 -SkipHost    # 只跑服务器侧（无 WSL 自动降级，契约用例 skip）
```

| 层 | 位置 | 覆盖 |
|---|---|---|
| 服务器单测 + 集成 | `tools/clip_server/test_clip_server.py` | 拒收分支/multipart/预标注/原子落盘/幂等/HTTP 全端点/UDP 发现/导出同构（53 用例，标准库） |
| 固件纯逻辑 host 测试 | `tests/host/test_rec_capture.c` | WAV 头/clip_id/pre-roll 回绕/VAD 截尾/截断/policy/统计 + ASan/UBSan（WSL gcc，固件源码原样编译） |
| 跨语言契约 | `TestFirmwareContract` | 固件真实代码产出的 WAV fixture 必须通过服务器 validate() 并落盘 |

### 离线评测与抽样

- `tools/asr_eval/`：sherpa-onnx SenseVoice（int8 ONNX，PC CPU）对采集录音批量
  离线转写 + 槽位对照评估，用法与基线结果见其 README.md。
- `tools/clip_server/quota_sample.py`：真实录音补录配额抽样（域差异体检 A/B/C 三条件）。

### 文档索引（docs/）

| 文档 | 内容 |
|---|---|
| `requirements.md` | 项目级需求规格、用户场景、非功能需求与需求追踪 |
| `design-overview.md` | 概要设计：总体架构、模块划分、任务模型、端到端数据流与选型 |
| `design-detail.md` | 详细设计：模块结构、状态机、常量、NVS 布局、二次开发切入点 |
| `deployment.md` | 部署运维：硬件、编译烧录、服务部署、网络防火墙、自检与排障 |
| `esp-idf-environment.md` | Windows 编译环境初始化要点 |
| `voice-upload-requirements.md` / `voice-upload-usage.md` | 录音采集需求定稿 / 操作手册 |
| `recording-quota.md` | 补录配额表口径（A/B/C 三条件设计） |
| `real-clip-training-ingest.md` | 真实录音导入训练集的列契约与过滤规则 |
| `training-agent-handoff.md` | 融合训练交接（open/close pilot） |
| `baseline.md` / `model-integration.md` | 模型基线 / 集成记录 |
| `asr-requirements.md` / `asr-server-design.md` | 局域网 ASR 主机需求定稿 / 方案选型与协议规格 |
| `main/voice_model/README.md` | ncnn 后端编译、资源预算、上板核对清单 |

## 十、REST API（8 组，供 Web 使用）

| 方法 | 路径 | 功能 |
|---|---|---|
| GET | `/api/lights` | 灯列表 + 实时状态（online/state/dimming/temp/rgb） |
| GET | `/api/discover` | UDP 广播发现 |
| GET | `/api/config` | 灯配置 + 系统配置 |
| GET | `/api/status` | 服务状态（IP/灯数/语音开关）+ `rec` 采集统计 |
| GET | `/api/voice` | 语音开关 + 预设表 |
| POST | `/api/lights/<ip>/on\|off\|toggle\|dimming\|temp\|preset\|color` | 控制单灯 |
| POST | `/api/config/lights/add` | 添加灯 `{ip,name,room,mac}` |
| POST | `/api/config/lights/<ip>` | 更新名称/房间 `{name,room}` |
| POST | `/api/config/lights/<ip>/remove` | 移除灯 |
| POST | `/api/config/sys` | 保存 WiFi / 语音开关 `{ssid,password,voice_enable}` |

## 十一、数据链路（音频 → 控制）

```
INMP441 (I2S, 16kHz)
  ├─ espsr：AFE(ns+vad+wakenet) → WakeNet 命中 → 绿灯 → MultiNet(mn6_cn)
  │         → voice_commands 映射 (room, action, arg)
  ├─ ncnn（常开）：vc_endpoint 能量 VAD 切句 → Fbank → ncnn 三头 → vc_bridge
  └─ wake_ncnn：AFE(wakenet only) → 唤醒命中 → 绿灯 → VAD 切句 → Fbank
            → ncnn 三头 → vc_bridge（单条即回待机）
  → light_mgr（快照 IP）→ wiz_udp（UDP 38899 setPilot）
  → 局域网 WiZ 灯（红灯反馈）
  （旁路：rec_capture 收段 → rec_upload → clip_server，见第八节）
```

## 十二、已知注意事项 / 风险

1. **esp-sr 2.6.0**（registry）适配 IDF 6.0.2，规避老库 ABI 问题。
2. **分区表**已补 `nvs`（0x9000, 24K）。工厂 app 8M + model 7920K。
3. **WiFi 未配置**时灯控制不可用，但串口命令行仍可用：`wifi set <ssid> <password>`
   即可联网，无需重编译或重启。**真实 WiFi 凭据只留在本地 sdkconfig，勿提交进 git。**
4. **首次上电无灯**属正常（NVS 空），Web 里"发现设备→添加"即可。
5. **mn6_cn 动态指令表（espsr）**：指令必须拼音；陌生房间无拼音映射会跳过其语音指令；
   指令总数上限 80 条（`VC_MAX_CMDS`）；指令表启动时构建，改房间/灯列表后需重启生效。
6. **ncnn 当前固定 FP32**：裁剪版 `components/ncnn` 未开 `NCNN_INT8`，int8 产物会
   `load_param` 失败；回 int8 需先补齐组件量化层（见 `main/voice_model/README.md`）。
7. **ncnn 阈值未最终定死**：三个 0.55 阈值待真机批量采集后按置信度分布复核；
   推理为单任务单实例，勿多任务并发调用。
8. **两套静音判停定时器**：录音截尾 `REC_END_SIL_MS`（800ms）必须 ≥ 识别判停
   `VC_EP_END_SIL_MS`（700ms），否则一句话会被拆成两段、第二段为尾噪。
9. **临时诊断日志**：wake_ncnn 退出链路 / RMT 发送路径留有 `[diag]` 打点
   （定位灯态残留/任务卡死用），问题定位后应移除。
10. **单麦无回放**：说话时扬声器若出声会干扰识别（无 AEC）。
11. WiZ 灯收到 `setPilot` 只发不等待回包（快速下发）；在线状态由 `getPilot`
    状态查询给出（离线灯优雅置灰，不阻塞）。