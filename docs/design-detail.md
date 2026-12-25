# 详细设计说明书（wizlight_one）

- 状态：v1，对应当前 `master`
- 日期：2026-12-25
- 读者：在本仓库做二次开发的工程师
- 上游：概要设计 `docs/design-overview.md`；需求 `docs/requirements.md`

> 本文给出固件各模块的内部结构、关键数据结构、状态机流程、常量与 NVS 布局，
> 以及二次开发切入点。协议报文字段以专题设计为准：`docs/asr-server-design.md`、
> `docs/voice-upload-usage.md`。

---

## 1. 约定

- 代码根：`main/`（固件）、`tools/<service>/`（主机）。
- 头文件即模块接口；跨模块只通过头文件暴露的类型与函数交互。
- 错误码统一用 `esp_err_t`；统计计数为 informational，可跨线程读，不要求强一致。
- 音频统一 16kHz / 16bit / 单声道 int16。

## 2. 启动初始化顺序（`main.c app_main`）

```
led_init → nvs_store_init → light_mgr_init → 读 sys_cfg
→ net_stack_init → wifi_app_init →（有凭据则 connect）
→ console_app_start → http_server_start
→ rec_capture_init + rec_upload_start（采集旁路，独立任务）
→ [asr 后端] asr_client_init
→ i2s_init → 打印后端标识/堆余量
→ 进入所选语音主循环（阻塞）：
    wake_ncnn → voice_wake_ncnn_loop
    asr       → voice_asr_loop
    其余       → voice_espsr_loop
```

切换后端由 `VC_VOICE_BACKEND_*` 宏决定（见 §7 配置宏），三套循环互不编译。

## 3. 固件模块详细设计

### 3.1 `light_mgr` — 灯表管理与控制调度

**职责**：持有内存灯表，提供单灯/按房间/全部三种调度；把动作翻译成对 `wiz_udp` 的下发。

**关键类型**（`light_mgr.h`）：

```c
typedef struct {
    uint32_t ip;            // IPv4 网络字节序
    uint8_t  mac[6];
    char     name[24];
    char     room[24];
} light_cfg_t;

typedef enum {
    LIGHT_ACT_ON, LIGHT_ACT_OFF, LIGHT_ACT_TOGGLE,
    LIGHT_ACT_DIM,          // 绝对亮度 arg=1..100
    LIGHT_ACT_DIM_UP,       // 相对 +10
    LIGHT_ACT_DIM_DOWN,     // 相对 -10
    LIGHT_ACT_TEMP,         // 色温 arg=2200..6500
    LIGHT_ACT_COLOR,        // RGB，rgb[3]
    LIGHT_ACT_PRESET,       // 预设 arg=预设索引
} light_action_t;
```

**调度入口**：

- `light_mgr_apply_room(room, act, arg, rgb)`：房间非空 → 遍历同房间灯；空串/NULL → 全部。
- `light_mgr_apply_all(...)`、`light_mgr_apply_one(ip, ...)`。
- 相对调光：先 `getPilot` 取当前亮度，再 ±10，钳位 1..100；取状态失败按 0 起算。
- 色温钳位 2200..6500；预设按索引取表，同时下发开关/色温/亮度。

**预设表**（`light_mgr.c s_presets`，索引即 `arg`）：

| 索引 | key | 显示 | 色温 K | 亮度% | 开关 |
|---|---|---|---|---|---|
| 0 | daylight | 日光 | 5500 | 100 | on |
| 1 | white | 白光 | 4000 | 80 | on |
| 2 | cool | 冷光 | 6500 | 100 | on |
| 3 | warm | 暖光 | 2700 | 100 | on |
| 4 | night | 夜灯 | 2700 | 5 | on |
| 5 | reading | 阅读 | 4500 | 70 | on |
| 6 | off | 关闭 | 0 | 0 | off |

**日志语义化**：`light_action_name()` / `light_action_desc()` 把枚举+参数翻成中文（如"预设:夜灯"），
日志不打数字码。

### 3.2 `wiz_udp` — WiZ 本地协议

**职责**：UDP 38899 报文组装与解析。

- `wiz_set_pilot(...)`：组合 `setState/setDimming/setTemp/setRgb` 字段，fire-and-forget，只判断是否发出。
- `wiz_get_pilot(ip, st)`：查询并解析在线/开关/亮度/色温/RGB/RSSI。
- `wiz_discover(out, max, timeout_ms)`：registration 广播发现，收集应答。
- 超时：控制/查询 800ms，状态查询 400ms。

### 3.3 `nvs_store` — 持久化

**职责**：系统配置与灯表 blob 读写，magic 校验；损坏/首次返回 NOT_FOUND 由调用方填默认。

```c
typedef struct {
    uint32_t magic;         // SYS_MAGIC = 0x57495A31 ("WIZ1")
    char     ssid[32];
    char     pass[64];
    bool     voice_enable;
    uint8_t  _pad[3];
} sys_cfg_t;
```

灯表为 `light_cfg_t` 数组整体存 NVS（上限 `MAX_LIGHTS=16`）。

### 3.4 `wifi_app` — STA 联网

运行时切换 SSID/密码、扫描、断线重连。重连策略：先快速重试若干次，之后周期退避；
路由器重启后可自恢复。凭据写入本工程 NVS，不进 sdkconfig 默认值。

### 3.5 `http_server` — Web 控制台与 REST API

内嵌静态页 `web/index.html`；`httpd` 注册路由（通配匹配）：

| 方法 | 路径 | 处理 |
|---|---|---|
| GET | `/` | 静态控制台页 |
| GET | `/api/lights` | 灯列表 + 实时状态 |
| GET | `/api/discover` | UDP 广播发现 |
| GET | `/api/config` | 灯配置 + 系统配置 |
| GET | `/api/status` | 服务状态 + `rec`/`asr` 统计块 |
| GET | `/api/voice` | 语音开关 + 预设表 |
| POST | `/api/lights/*` | 单灯控制（on/off/toggle/dimming/temp/preset/color） |
| POST | `/api/config/lights/*` | 添加 / 改名改房间 / 删除 |
| POST | `/api/config/sys` | 保存 WiFi / 语音开关 |

### 3.6 `console_app` — 串口命令行

esp-console REPL（UART0 115200）。命令表：

| 命令 | 子命令 |
|---|---|
| `wifi` | status / scan / set \<ssid\> [password] / connect / disconnect / forget |
| `rec` | status / on / off / policy all\|recognized / server [ip [port]] / discover |
| `asr`（仅 asr 后端） | status / server [ip [port]] / discover |
| `restart` | 重启（NVS 凭据保留） |

### 3.7 `voice_commands` — espsr 动态指令表

- 启动时按本机灯表重建：全局 7 条 + 每房间 9 条，命令词为 mn6_cn 拼音。
- `vc_entry_t { id, room, act, arg }`；`vc_map(id, out)` 命令 id → 动作映射；
  `vc_global_rooms()` 返回全局指令作用房间列表（NULL 结尾）。
- 只在启动期调用一次（MultiNet/AFE 主循环非线程安全）；改房间/灯表后需重启生效。

### 3.8 `rec_capture` — 录音截取与预标注

**职责**：旁路 tap PCM，pre-roll 回溯 + 能量 VAD 截尾，封装 WAV，挂识别预标注。

**关键类型**：

```c
typedef struct {
    bool  recognized;
    char  mn_text[64];
    int   cmd_id;
    char  room[24];
    int   action, arg, room_id, action_id, param_id;
    float conf;
} rec_label_t;

typedef struct {
    void       *wav;        // 44B RIFF 头 + PCM，同一块 PSRAM
    size_t      bytes;
    char        clip_id[32];
    char        backend[16], trigger[16];
    uint32_t    dev_ms, dur_ms;
    bool        truncated;
    rec_label_t label;
} rec_clip_t;
```

**采集 VAD 常量**：pre-roll 320ms、最长 10s、有效语音 ≥250ms、判停静音 800ms、
5s 无语音丢弃。帧长 160 点（10ms）；阈值 = 噪声底 EMA +10dB，地板 -50dBFS。

**生命周期**：

- `begin(trigger)`：开段，memset 标签为默认（`recognized=false`，各 id=-1），清空上一段句柄。
- `tap(pcm, n)`：常更新 pre-roll 环形；在途段累积并分帧判停。
- 判停/硬上限/无语音 → `finalize_active()` 封盘 → `emit()` 组 clip 交 sink。
- `mark(label)`：**段已收段入队时回写已入队 clip；仍在截取时写内部标签**（见 §4.3）。
- `finish()`：强制收段；`submit(...)`：整段提交（ncnn 常开链路，标签已定型）。

**策略**：`ALL` 全收；`RECOGNIZED` 在 emit 时按封盘标签丢弃未识别段（过滤时点见 §4.3 备注）。

### 3.9 `rec_discovery` / `asr_discovery` — 服务发现

两者同构：NVS 缓存 → 健康检查复用 → 失败/无缓存/强制刷新 → UDP 广播 → 单播 offer。
- 以 offer **源地址**为准，不取报文字段 IP；端口缺省由配置给出。
- 成功写 NVS；串口命令可强制重探或手动指定。
- 缓存 key 相互独立（`recsrv` / `asrsrv`），不覆盖。

### 3.10 `rec_upload` — 离线队列与上传

- PSRAM 有界队列（深度 `WIZREC_QUEUE_MAX`，默认 8），队满丢最旧并计数。
- 上传：HTTP multipart（meta JSON + WAV），CRC32 校验，`clip_id` 幂等。
- 重试：失败按退避重排队首；4xx 拒收直接丢弃；成功/拒收后 `rec_clip_free`。
- 上传任务独立于音频主循环，断网时持段等待，不阻塞识别与控灯。

### 3.11 `asr_client` — ASR 识别客户端

**职责**：同步上传一句 PCM，解析主机 JSON 为结构化意图。

**关键类型**：

```c
typedef struct {
    bool           recognized;
    char           room[24];
    light_action_t act;
    int            arg;
    char           text[64];
    float          confidence;
} asr_result_t;
```

- `asr_client_recognize(pcm, n, lights, count, out)`：成功拿到响应（无论是否有效指令）
  返回 OK；网络/协议失败返回错误码。
- 动作字符串 → 枚举映射：`on/off/dim_up/dim_down/preset`；`preset` 时 `arg` 为预设索引。
- meta 带上本机已配置房间名（去重）作为主机匹配白名单。
- 统计：submitted/recognized/failed/rejected/last_ok_ms/last_err，临界区保护。

### 3.12 `voice_model/` — 自训练 ncnn 链路（wake_ncnn 复用）

| 组件 | 职责 |
|---|---|
| `vc_endpoint` | 能量 VAD 状态机：静音攒预录/校准 → 语音累计 → 判停出段；起句 3 帧超阈，判停连续静音 |
| `vc_frontend` | Fbank：预加重 → 窗 → DFT → Mel → log → CMVN |
| `cmd_model` | ncnn 推理封装、softmax、阈值/结构化解码 |
| `vc_bridge` | 三头 id → 房间/动作/参数映射 |
| `vc_config.h` | 后端开关宏与链路常量 |

端点 VAD 常量：16kHz、帧 160 点、pre-roll 200ms、最短语音 250ms、判停 700ms、
最长句 5760ms、裕量 10dB、地板 -55dBFS、开机校准 500ms。

### 3.13 三套语音主循环（`main.c`）

| 循环 | 后端 | 要点 |
|---|---|---|
| `voice_espsr_loop` | espsr | WakeNet 命中 → MultiNet 命令词 → `voice_commands` 映射；连续免唤醒窗口（legacy 行为） |
| `voice_wake_ncnn_loop` | wake_ncnn | WakeNet 门控 → 端点切句 → Fbank → 三头 ncnn → `vc_bridge`；单条即回待机 |
| `voice_asr_loop` | asr | WakeNet 门控 → 端点切句 → `asr_client_recognize` 同步等结果 → 下发；主机异常回待机 |

asr 循环关键步骤：唤醒 `rec_capture_begin("hiesp")` → 端点出句 → 识别 →
`rec_capture_mark(预标注)` → 按结果 `light_mgr_apply_room`（空房间走全局列表）→
`rec_capture_finish()`；窗口超时兜底同样 `finish()` 回待机。

## 4. 关键状态机与流程

### 4.1 命令态状态机（asr / wake_ncnn）

```
待机(听唤醒) ──WakeNet 命中──▶ 命令态(绿灯)
  ▲                              │
  │                              ├─ 端点出句 → 识别 → 下发/反馈灯 → 回待机
  │                              ├─ 窗口超时无语音 ──────────────▶ 回待机
  │                              └─ 主机/网络异常 ───────────────▶ 回待机(蓝灯)
  └────────────── 下次唤醒 ◀──────────────────────────────────────┘
```

### 4.2 服务发现状态机

```
有缓存 ──health OK──▶ 复用缓存
   │
   └─ health 失败 / 无缓存 / 强制刷新
        ──▶ UDP 广播 discover ──▶ 收 offer(源地址) ──▶ 写 NVS ──▶ 使用
                                          │
                                          └─ 超时未收包 ──▶ 退避重试 / 用手动指定地址兜底
```

### 4.3 采集封盘与预标注回写（重点时序）

固件存在两套独立 VAD：识别端点 VAD（决定送哪句给主机）与采集 VAD（决定何时封盘入队）。
采集 VAD 不等识别结果：

```
begin(标签=默认拒识)
  → 识别阻塞等待（期间采集 VAD 尾静音 800ms 触发 finalize_active → clip 入队）
  → 识别返回 → mark(label)
        ├─ clip 仍在途(s_active)：写内部 s_label，封盘时拷贝
        └─ clip 已入队(s_last_clip)：回写 s_last_clip->label
  → finish() 收尾
```

- `s_last_clip` 仅存指针、不持所有权；`begin`/`finalize_active`/`rec_clip_free` 三处清空，避免悬空。
- **已知限制**：`RECOGNIZED` 策略在 emit 时按封盘标签过滤；若段被误丢，事后补不回。
  当前默认 `ALL` 策略不受影响。

### 4.4 上传队列状态机

```
clip 入队 ──▶ 等待 WiFi 连接 ──▶ 组 meta+CRC ──▶ POST
                                                  ├─ 200/409 成功 ──▶ 计数 + free
                                                  ├─ 4xx 拒收 ─────▶ 计数 + free
                                                  └─ 5xx/超时 ─────▶ 重排队首 + 退避等待
队满：丢最旧并计数；离线在队段断电即失。
```

## 5. NVS 存储布局

命名空间统一 `store`：

| Key | 类型 | 内容 | 写入方 |
|---|---|---|---|
| `sys` | blob `sys_cfg_t` | WiFi 凭据、语音开关（magic `WIZ1`） | `nvs_store` |
| `lights` | blob `light_cfg_t[]` | 灯表数组 | `light_mgr` |
| `rec` | blob `rec_cfg_t` | 采集开关/策略（magic `REC1`） | `rec_capture` |
| `recboot` | u32 | 开机计数（clip_id boot 段） | `rec_capture` |
| `recsrv` | blob 地址 | 采集服务器缓存 | `rec_discovery` |
| `asrsrv` | blob 地址 | ASR 主机缓存 | `asr_discovery` |

## 6. 关键常量与配置宏

| 常量/宏 | 值 | 位置 | 说明 |
|---|---|---|---|
| `WIZ_UDP_PORT` | 38899 | `wiz_udp.h` | WiZ 控制/发现 |
| `WIZREC_UDP_PORT` / `HTTP_PORT` | 38901 / 8390 | Kconfig | 采集服务 |
| `WIZASR_UDP_PORT` / `HTTP_PORT` | 38902 / 8391 | Kconfig | ASR 主机 |
| `WIZREC_QUEUE_MAX` | 8（2..16） | Kconfig | 离线队列深度 |
| `REC_PRE_ROLL_MS` / `REC_MAX_MS` | 320 / 10000 | `rec_capture.h` | 采集回溯/上限 |
| `REC_END_SIL_MS` / `REC_MIN_SPEECH_MS` | 800 / 250 | `rec_capture.h` | 采集判停/最短语音 |
| `VC_EP_END_SIL_MS` / `VC_EP_MAX_UTT_MS` | 700 / 5760 | `vc_endpoint.h` | 识别端点判停/最长句 |
| `ASR_WAKE_CMD_WINDOW_MS` | 5000 | `main.c` | asr 命令窗口兜底 |
| `MAX_LIGHTS` | 16 | `light_mgr.h` | 灯表上限 |

> 注意：采集判停 `REC_END_SIL_MS`(800) 必须 ≥ 识别判停 `VC_EP_END_SIL_MS`(700)，
> 否则一句话被拆两段、第二段为尾噪。

## 7. 主机侧结构

### 7.1 `tools/clip_server`

| 文件 | 职责 |
|---|---|
| `server.py` | UDP 发现应答 + HTTP 接收落盘（WAV + 旁挂 JSON）、校验、状态过滤 |
| `export.py` | 按标注状态导出与 `template.csv` 同构训练集 |
| `quota_sample.py` | 真实录音配额抽样（固定 seed 可复现） |
| `smoke_test.py` / `test_clip_server.py` | 进程内冒烟 / 单测 + 契约测试 |

### 7.2 `tools/asr_server`

| 文件 | 职责 |
|---|---|
| `server.py` | UDP 应答 + HTTP 路由 + multipart/CRC 校验 + 归档 |
| `asr_engine.py` | sherpa-onnx 懒加载、WAV 解码、线程安全转写 |
| `intent.py` | 文本 → 房间/动作/预设槽位（纯函数，可单测） |
| `smoke_test.py` / `test_asr_server.py` | 降级冒烟 / 意图与协议单测 |

意图解析要点：房间表 + 拼音别名别名；动作同义词归并 `on/off/dim_up/dim_down`；
预设走模式词表并映射预设索引；房间匹配受上送白名单收窄。

## 8. 二次开发切入点

| 需求 | 改哪里 |
|---|---|
| 加一条 espsr 命令词 | `voice_commands.c` 指令表；注意命令总数上限与重启生效 |
| 加口语说法/同义词（主机后端） | `tools/asr_server/intent.py` 同义词表与槽位表 |
| 加一个灯控动作 | `light_action_t` 枚举 → `light_mgr` 调度 → `asr_client`/`intent` 映射 → Web 控制按钮 |
| 加一个预设 | `light_mgr.c s_presets` 表；同步主机 `PRESETS` 与 Web 预设表 |
| 加一个房间 | 灯表房间名；espsr 拼音映射；主机房间白名单随灯表上送 |
| 新增识别后端 | `main.c` 新增 `VC_VOICE_BACKEND_*` 条件编译循环，复用 `light_mgr/wiz_udp/rec_*` |
| 替换 ASR 引擎 | `asr_engine.py` 保持"解码→文本"接口，`intent.py` 不动 |
| 调整采集策略/队列 | Kconfig 与 `rec_capture`/`rec_upload` 常量；注意策略过滤时点 |

## 9. 测试与可验证性

- 固件纯逻辑：`tests/host/test_rec_capture.c`（WSL gcc + ASan/UBSan，固件源码原样编译）。
- 服务器：`tools/clip_server/test_clip_server.py`、`tools/asr_server/test_asr_server.py`（标准库 unittest）。
- 跨语言契约：固件真实代码产出的 WAV fixture 必须通过服务器 `validate()`。
- 一键入口：`tests/run_all.ps1`（详见 `docs/deployment.md` §8）。
