# 概要设计说明书（wizlight_one）

- 状态：v1，对应当前 `master`
- 日期：2026-12-25
- 读者：二次开发工程师、架构评审
- 上游：需求 `docs/requirements.md`；下游：详细设计 `docs/design-detail.md`；部署 `docs/deployment.md`

> 本文描述**整体架构、模块划分、任务模型与端到端数据流**。模块内部数据结构、状态机、
> 常量与接口细节见 `docs/design-detail.md`；协议报文字段见各专题设计文档。

---

## 1. 目的与范围

本文回答：系统由哪些部分组成、各自职责边界、彼此如何交互、在什么进程/任务里运行。
不展开单个模块的函数级实现，也不重复专题协议规格。

## 2. 总体架构

分层视图：

```
┌──────────────────────────── 开发机（局域网） ────────────────────────────┐
│  clip_server (TCP 8390 / UDP 38901)   asr_server (TCP 8391 / UDP 38902) │
│  录音落盘/标注/导出                      离线 ASR + 意图槽位解析            │
└─────────────── ▲─────────────────────────────── ▲───────────────────────┘
                 │ WAV+meta (HTTP multipart)        │ WAV → 结构化意图 (HTTP JSON)
┌─────────────── └─────────────────────────────── └───────────────────────┐
│                                   ESP32-S3 固件                            │
│  感知层   INMP441 I2S → AFE/能量 VAD（唤醒、切句、采集旁路）                │
│  端侧识别  espsr(MultiNet) / wake_ncnn(三头 ncnn) / asr(上传主机)          │
│  控制层   light_mgr（灯表调度：单灯/房间/全局）→ wiz_udp（WiZ 38899）       │
│  服务层   wifi_app · http_server(Web) · console_app(串口) · nvs_store       │
│  采集旁路 rec_capture → rec_upload(队列) → rec_discovery                    │
└─────────────────────────────────────── ▲──────────────────────────────────┘
                                          │ UDP setPilot/getPilot
                              ┌───────────┴───────────┐
                              │   WiZ 智能灯（同网段） │
                              └───────────────────────┘
```

## 3. 部署视图与端口表

| 角色 | 位置 | 协议/端口 | 说明 |
|---|---|---|---|
| WiZ 灯控 | 局域网设备 | UDP 38899 | `setPilot` 下发、`getPilot` 查询、registration 广播发现 |
| 采集服务器 | 开发机 | UDP 38901（发现）/ TCP 8390（上传） | proto=`wizrec`，录音 WAV + meta 落盘 |
| ASR 主机 | 开发机 | UDP 38902（发现）/ TCP 8391（识别） | proto=`wizasr`，转写 + 意图解析 |
| Web 控制台 | ESP32 | HTTP 80 | 内嵌静态页 + REST API |
| 串口运维 | ESP32 | UART0 115200 8N1 | WiFi/采集/ASR 命令行 |

两套服务 proto、端口、NVS key 独立，可同机部署、互不串扰；换 IP 无需改动端侧（健康检查失败自动重发现）。

## 4. 模块划分

### 4.1 固件模块（`main/`）

| 模块 | 职责 |
|---|---|
| `main.c` | 启动初始化顺序；按编译宏选择三套语音主循环之一 |
| `led` | WS2812B / 普通 LED 状态指示（听指令/成功/失败/待机） |
| `nvs_store` | 系统配置、灯表的 NVS 读写（magic 校验） |
| `light_mgr` | 灯表管理与控制调度：单灯/房间/全局；动作枚举与预设表 |
| `wiz_udp` | WiZ UDP 协议：setPilot/getPilot/registration 发现 |
| `wifi_app` | STA 联网：凭据切换、扫描、断线重连 |
| `http_server` | Web 静态页 + REST API（灯表/控制/设置/状态） |
| `console_app` | 串口命令行（wifi/rec/asr/restart） |
| `voice_commands` | espsr 动态指令表：全局 + 每房间命令词（中→拼音） |
| `rec_capture` | 录音截取：pre-roll、能量 VAD 截尾、WAV 封装、预标注 |
| `rec_discovery` | 采集服务器发现：UDP 广播 + NVS 缓存 + 健康检查 |
| `rec_upload` | 上传任务：HTTP multipart、CRC32、幂等、离线队列与重试 |
| `asr_discovery` | ASR 主机发现：UDP 广播 + NVS 缓存 + 健康检查 |
| `asr_client` | ASR 识别客户端：multipart 上传、响应解析、动作映射、统计 |
| `voice_model/` | 自训练 ncnn 链路：前端 Fbank、能量端点 VAD、三头模型、id→动作映射 |

### 4.2 主机工具（`tools/`）

| 目录 | 职责 |
|---|---|
| `clip_server/` | 录音接收落盘、标注台账、状态过滤导出、配额抽样、冒烟测试 |
| `asr_server/` | UDP 发现应答、HTTP 识别路由、sherpa-onnx 懒加载与线程安全转写、意图解析、冒烟测试 |
| `asr_eval/` | PC CPU 离线转写评测（sherpa-onnx SenseVoice），用于样本评估 |

### 4.3 资源与模型

- esp-sr：WakeNet `wn9_hiesp` + MultiNet `mn6_cn` + fst/vadnet/nsnet，打包进 `model`(SPIFFS) 分区。
- 自训练 ncnn：FP32 权重经 `EMBED_FILES` 嵌入固件；当前未开 INT8 量化。
- ASR 主机模型：仓库内 SenseVoice int8 ONNX（16k/中文），由主机加载。

## 5. 任务与线程模型

### 5.1 固件（FreeRTOS）

| 执行体 | 职责 | 说明 |
|---|---|---|
| 语音主循环任务 | 喂 I2S/AFE、唤醒切句、调用识别、下发灯控、采集旁路喂帧 | 三套后端之一，编译期选定 |
| 上传任务（`rec_upload`） | 从离线队列取 clip 上传，失败重试/重排队 | core 0，低优先级，不占音频主循环时间 |
| HTTP 服务 | Web 请求处理 | esp-idf httpd 内置任务 |
| 串口 REPL | 命令行输入处理 | esp-console 任务 |

约束：`rec_capture` 的 begin/tap/mark/finish/submit 只在语音主循环单线程调用；
统计与配置标志可跨线程读。

### 5.2 主机进程

- `clip_server` / `asr_server` 各为一个 Python 进程；HTTP 用 `ThreadingHTTPServer` 并发处理。
- ASR 识别器共享同一模型实例，加锁串行推理；单设备场景下一请求一处理，预留多设备扩展。

## 6. 端到端数据流

### 6.1 音频 → 灯控

```
I2S PCM → AFE/能量 VAD
  ├─ espsr：WakeNet 命中 → MultiNet → voice_commands 映射 (room, act, arg)
  ├─ wake_ncnn：WakeNet 命中 → 端点切句 → Fbank → 三头 ncnn → vc_bridge 映射
  └─ asr：WakeNet 命中 → 端点切句 → asr_client 上传主机 → 结构化结果
        → light_mgr_apply_room(room, act, arg)
        → wiz_udp setPilot → WiZ 灯
```

### 6.2 录音采集 → 服务器

```
语音主循环旁路 tap → rec_capture(pre-roll + VAD 截尾 + WAV)
  → rec_upload 队列(PSRAM, 队满丢最旧) → rec_discovery 取地址
  → HTTP POST /api/v1/clips（meta JSON + WAV，CRC32，clip_id 幂等）
  → clip_server 落盘 clips/<日期>/<clip_id>.wav + .json
```

### 6.3 服务发现（两台服务同构）

```
NVS 缓存地址 → GET /health 校验复用
  失败/无缓存/强制刷新 → UDP 广播 discover（带 proto/ver/mac/fw）
  → 主机单播回源 offer（ip/http_port/engine_ok）
  → 以 offer 源地址为准，成功写 NVS；串口命令可强制重探/手动指定
```

## 7. 关键接口边界

| 边界 | 交互形式 | 契约要点 |
|---|---|---|
| 固件内部 | C 函数调用 | 头文件即接口；`light_mgr` 为灯控汇聚点，识别后端只产出 `(room, act, arg)` |
| 固件 ↔ ASR 主机 | HTTP multipart + JSON | `proto=wizasr, ver=1`；请求带灯表房间白名单；响应带 recognized/槽位/耗时 |
| 固件 ↔ 采集服务器 | HTTP multipart + JSON | `proto=wizrec`；meta 含预标注；clip_id 幂等；CRC32 双校验 |
| 固件 ↔ WiZ 灯 | UDP 报文 | setPilot 组合下发；getPilot 解析在线状态；registration 广播发现 |

## 8. 关键技术选型（摘要）

| 决策点 | 结论 | 理由 / 备选 | 详见 |
|---|---|---|---|
| ASR 交互形态 | 同步请求/响应，一句一往返 | 单机家庭局域网、单句命令；无会话队列/回调，复用 http_client | `asr-server-design.md` §2 |
| 发现协议 | UDP 广播 + NVS 缓存 + 手动兜底 | Windows 无需 mDNS/avahi；家用路由普遍不转发 mDNS | `asr-server-design.md` §4 |
| 协议兼容 | 版本化信封 + 字段只加 | 固件与主机独立升级；未知字段忽略、缺字段给默认值 | `asr-server-design.md` §3 |
| 语音后端 | 编译期三选一 | 端侧离线/混合/主机识别按场景取舍；切换需 fullclean | README §3 |
| 采集策略 | 有界离线队列，队满丢最旧 | 断电即失，优先保障在队样本；PSRAM 占用可控 | `voice-upload-requirements.md` |

## 9. 扩展点

- **新增指令/说法**：espsr 改 `voice_commands` 指令表；主机后端在 `intent.py` 同义词/槽位表追加；ncnn 链路补训练样本。
- **新增动作/预设**：扩展 `light_action_t` 枚举与 `light_mgr` 调度，同步主机动作映射与 Web 预设表。
- **新增识别后端**：在 `main.c` 按 `VC_VOICE_BACKEND_*` 条件编译新增一个语音循环，复用 `light_mgr/wiz_udp` 与采集旁路。
- **替换 ASR 引擎**：`asr_server/asr_engine.py` 封装懒加载/解码/转写，`intent.py` 保持纯函数可单测。
- **多设备并发**：协议信封已预留 `req_id`；主机线程模型已预留，可叠加异步会话。

## 10. 文档索引

| 文档 | 内容 |
|---|---|
| `docs/requirements.md` | 项目级需求规格与追踪 |
| `docs/design-detail.md` | 模块内部结构、状态机、常量、NVS 布局、二次开发切入点 |
| `docs/deployment.md` | 硬件、编译烧录、服务部署、网络与自检 |
| `docs/asr-server-design.md` | ASR 主机方案选型与协议规格 |
| `docs/voice-upload-usage.md` | 采集链路操作手册与标注规则 |
