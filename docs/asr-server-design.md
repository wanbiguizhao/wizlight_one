# 局域网 ASR 主机方案设计（后端 `asr`）

## 1. 背景与目标

旧链路里自训练 ncnn 常开后端（`-DVC_VOICE_BACKEND=ncnn`，能量 VAD → Fbank →
DS-CNN 三头分类，模型嵌入 Flash）已下架。新方案把语音识别/意图识别从端侧挪到
同局域网的主机：

- ESP32 只负责拾音、唤醒门控、切句、把一句 PCM 打包上传；
- 主机跑离线 ASR（sherpa-onnx SenseVoice）+ 意图槽位解析，回传结构化结果；
- ESP32 拿到结果后照旧走 `light_mgr` → WiZ UDP 下发灯控。

```
INMP441 → AFE WakeNet 唤醒 → 能量 VAD 切句 → WAV 上传 ──LAN/TCP──▶ ASR 主机
   ▲                                                                    │
   └──────────────────── 结构化意图结果 (room/action/arg) ◀──JSON───────┘
```

## 2. 交互形态：选同步（一句一请求，请求/响应）

### 2.1 结论

**同步请求/响应**，不引入异步会话队列或回调。设备切好一句 → POST WAV →
阻塞等 JSON 结果 → 下发灯控/LED 反馈 → 回待机，再等下一次唤醒。

### 2.2 选型理由

| 维度 | 同步（采用） | 异步（未采用） |
|---|---|---|
| 场景 | 单机家庭局域网、同一时刻只一句命令 | 多设备争用、长模型推理 |
| 延迟 | 句长 ≤6s；PC CPU 推理约 0.1–0.3s，上传 313KB WAV 走 Wi-Fi 数十 ms，HTTP 超时 5s 内 | 需会话 id、状态回查/推送 |
| 设备状态机 | 无 pending 任务、无回调队列，超时/重试语义本地直白 | 要维护会话表、超时回收、重复投递 |
| 实现成本 | 复用现有 `esp_http_client` + multipart 模式（与 `rec_upload` 同构） | 需新增长轮询/WebSocket 或结果推送通道 |

### 2.3 预留的演进口

协议信封预留 `req_id`；若将来需要多设备并发或流式识别，可在同一路由上叠加
异步会话（`POST /recognize` 返回 `req_id`，`GET /result/{req_id}` 回查），
不改 v1 既有字段。

## 3. 新旧设备升级兼容

### 3.1 版本化协议

- 信封固定 `proto="wizasr"` + `ver=1`；发现应答、健康检查、识别响应三处都校验。
- 设备请求里带 `device.mac / device.fw`，主机日志可追溯；主机响应带 `proto/ver/req_id`。
- **字段只做加法**：v1 内不删除、不改名、不改语义；新字段追加到末尾；
  设备对未知字段忽略，主机对缺字段给默认值。v2 走独立路由 `/api/v2/...`。

### 3.2 共存与回退

- 旧固件（espsr / wake_ncnn）继续走端侧识别，不连 ASR 主机，互不影响。
- 录音采集服务器（proto=`wizrec`，UDP 38901 / TCP 8390）与 ASR 主机
  （proto=`wizasr`，UDP 38902 / TCP 8391）**proto、端口、NVS key 全独立**，
  两套服务可同机部署、互不串扰。
- ASR 主机不可达 / 引擎 503 / 网络异常：设备回待机（蓝灯），不阻塞音频循环，
  下一次唤醒前重新健康检查；需要纯离线能力时仍可刷 espsr 固件。
- 主机缓存地址独立 NVS key（`asrsrv`），不覆盖采集服务器缓存（`recsrv`）。

## 4. 局域网发现协议

### 4.1 为什么用 UDP 广播而不是 mDNS

- 仓库已验证 UDP 广播模式（`rec_discovery`），Windows 主机无需装 mDNS/avahi；
- 家用路由器普遍不做 mDNS 转发，广播能直接到本网段；
- mDNS（`_wizasr._tcp.local`）作为备选方案保留，后续需要时可在设备侧加
  `mdns` 组件解析。

### 4.2 报文（UDP 38902，广播）

**设备 → 广播** `discover`：

```json
{"proto":"wizasr","ver":1,"type":"discover",
 "mac":"aabbccddeeff","fw":"1.0.0","cap":{"http":true}}
```

**主机 → 单播回源地址** `offer`：

```json
{"proto":"wizasr","ver":1,"type":"offer",
 "ip":"192.168.1.20","http_port":8391,"engine_ok":true}
```

### 4.3 解析与容错（设备侧 `asr_discovery`）

1. NVS 缓存存在 → GET `/api/v1/asr/health`，body 含 `wizasr` 即复用；
2. 校验失败/无缓存/强制刷新 → UDP 广播探测，3 次退避收包窗口 0.5/1/2s；
3. offer 源地址为准（不取报文字段 IP）；端口缺省 8391；
4. 成功写 NVS；`asr discover` 串口命令强制重探；`asr server <ip> [port]` 手动兜底。

### 4.4 健康检查

`GET /api/v1/asr/health`：

```json
{"proto":"wizasr","ver":1,"ok":true,"engine":"sherpa-onnx-sense-voice",
 "engine_ok":true,"model_dir":"...","load_error":""}
```

## 5. 识别协议（TCP 8391）

### 5.1 请求

`POST /api/v1/asr/recognize`，`multipart/form-data`：

- 字段 `meta`：JSON，见下；
- 字段 `audio`：16 kHz / 16 bit / 单声道 WAV。

```json
{
  "proto":"wizasr","ver":1,"req_id":"aabbccddeeff",
  "device":{"mac":"aabbccddeeff","fw":"1.0.0"},
  "audio":{"sr":16000,"bits":16,"ch":1,"ms":3200,"bytes":10240,"crc32":123456},
  "rooms":["客厅","餐厅","主卧"],
  "trigger":"hiesp"
}
```

`rooms` 为本机灯表已配置房间名（去重上送），主机只在白名单里匹配房间，避免
误命中未配置房间。

### 5.2 响应（200）

```json
{
  "proto":"wizasr","ver":1,"ok":true,
  "recognized":true,
  "text":"打开客厅的灯",
  "room":"客厅",
  "action":"on",
  "arg":0,
  "confidence":0.0,
  "engine_ms":237.0,
  "req_id":"aabbccddeeff"
}
```

- `action`：`on | off | dim_up | dim_down | preset`；
- `arg`：`preset` 时为预设索引（0 日光 / 1 白光 / 2 冷光 / 3 暖光 / 4 夜灯 / 5 阅读），其余为 0；
- `room` 空串 = 全局指令（设备作用于全局房间列表）。

### 5.3 错误语义

| 状态码 | 含义 | 设备动作 |
|---|---|---|
| 200 | 拿到响应（`recognized` 可能为 false） | 按结果下发/蓝灯 |
| 400 | multipart/meta/WAV/CRC 校验失败 | 拒收，记 rejected，不重试 |
| 413 | 请求超限 | 拒收 |
| 503 | 引擎未加载/不可用 | 记 failed，标记主机离线，下次唤醒重探 |
| 500 | 主机内部错误 | 记 failed，下次重试 |

## 6. 其他必须考虑的事项

- **超时与重试**：HTTP 5s 超时；单句不重试，失败由主循环在下次唤醒重新发现；
  不做句内阻塞堆积，避免音频循环被网络拖住。
- **音频口径**：16k/16bit/mono，与端侧采集一致；WAV 长度上限 4MB（≈64s），
  实际端点切句 ≤6s。
- **完整性**：`meta.audio.crc32`（PCM 段，不含 WAV 头）+ `bytes` 双校验，
  传输损坏直接 400。
- **并发**：主机 `ThreadingHTTPServer`；识别器加锁（sherpa-onnx 共享模型），
  单设备场景下一请求一处理；预留多设备扩展。
- **安全**：仅局域网，不暴露公网；设备校验 `proto`，不向陌生 HTTP 服务发音频；
  不做云端传输。
- **降级**：引擎缺失/模型加载失败时主机照常启动并提供健康检查，识别返回 503，
  设备按离线处理；`--no-engine` 可强制走降级分支联调。
- **观测**：设备串口 `asr status`、Web `/api/status` 的 `asr` 块（提交/命中/
  失败/拒收/主机在线状态/最近错误）；主机逐条日志输出文本、槽位、耗时。
- **归档**：`--archive-dir` 可选，把收到的 WAV + 结果 JSON 按日期落盘（retraining
  用），原子写；与 `wizlight_one_data` 目录惯例一致。
- **防火墙**：`setup_firewall.ps1` 放行 UDP 38902 / TCP 8391（专用/域网络）；
  网络必须为“专用”，否则规则不生效；确认路由器无 AP 隔离。
- **模型**：复用 `model/sherpa-onnx-sense-voice-zh-en-ja-ko-yue-int8-2024-07-17`，
  16k/中文，int8，CPU 推理。

## 7. 文件清单

### 固件（`main/`）

| 文件 | 职责 |
|---|---|
| `asr_discovery.h/.c` | UDP 发现、NVS 缓存、健康检查、手动设置 |
| `asr_client.h/.c` | multipart 上传、响应解析、动作映射、统计 |
| `voice_model/vc_endpoint.c` | 能量 VAD 切句（复用，与 ncnn 识别侧共用同一组件） |
| `main.c` `voice_asr_loop()` | WakeNet 门控 → 切句 → 上传 → 下发 → 回待机 |
| `console_app.c` | `asr status / server / discover` 命令 |
| `http_server.c` | `/api/status` 的 `asr` 状态块 |
| `Kconfig.projbuild` | `VC_VOICE_BACKEND_ASR`、端口配置 |

### 主机（`tools/asr_server/`）

| 文件 | 职责 |
|---|---|
| `server.py` | UDP 应答 + HTTP 路由 + multipart/校验 + 归档 |
| `asr_engine.py` | sherpa-onnx 懒加载、WAV 解码、线程安全转写 |
| `intent.py` | 转写文本 → 房间/动作/预设槽位（纯函数，可单测） |
| `test_asr_server.py` | 意图解析、协议校验、HTTP 路由单元测试（16 例） |
| `smoke_test.py` | 进程内冒烟：health / UDP offer / 503 降级 |
| `setup_firewall.ps1` | 防火墙放行 |
