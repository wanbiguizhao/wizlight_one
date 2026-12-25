# 局域网 ASR 主机（tools/asr_server）

ESP32（`asr` 后端）把唤醒后切好的一句 WAV 上传到本机，主机做离线 ASR +
意图槽位解析，回传结构化结果。完整设计与协议规格见 **`docs/asr-server-design.md`**。

## 一、环境

- 解释器：conda `nlp` 环境，Python 3.12
  `D:\ProgramData\anaconda3\envs\nlp\python.exe`
- 推理引擎：`sherpa-onnx 2.5.1`（CPU，静态打包）；本机全局 `PYTHONNOUSERSITE=1`，
  运行前必须 `$env:PYTHONNOUSERSITE=0`，否则 `import sherpa_onnx` 报 ModuleNotFoundError。
- 模型：`model/sherpa-onnx-sense-voice-zh-en-ja-ko-yue-int8-2024-07-17/`
  （16k/中文 int8，int8.onnx + tokens.txt）。
- 引擎为**可选依赖**：未装依赖/模型缺失时服务照常启动，`/health` 报 `engine_ok=false`，
  识别请求返回 503，设备按离线降级处理。

## 二、启动

```powershell
$env:PYTHONNOUSERSITE=0
& D:\ProgramData\anaconda3\envs\nlp\python.exe `
  D:\projects\esp-projects\wizlight_one\tools\asr_server\server.py `
  --archive-dir D:\projects\esp-projects\wizlight_one_data\asr_clips
```

常用参数：

| 参数 | 默认 | 说明 |
|---|---|---|
| `--http-port` | 8391 | 识别 HTTP 端口（TCP） |
| `--udp-port` | 38902 | 发现应答 UDP 端口（广播） |
| `--model-dir` | 仓库内 SenseVoice 目录 | 离线模型目录 |
| `--archive-dir` | 不归档 | 识别录音 + 结果 JSON 按日期落盘 |
| `--threads` | 2 | CPU 推理线程数 |
| `--language` | zh | `auto/zh/en/ko/ja/yue` |
| `--no-discovery` | 关 | 关闭 UDP 发现应答 |
| `--no-engine` | 关 | 强制不加载引擎（联调 503 降级分支） |

首次运行先以管理员执行 `setup_firewall.ps1` 放行 UDP 38902 / TCP 8391；
网络需为“专用”网络，且路由器无 AP 隔离。

## 三、端点

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/api/v1/asr/health` | 存活/引擎健康探测（`proto=wizasr, ver=1`） |
| POST | `/api/v1/asr/recognize` | multipart：`meta` JSON + `audio` WAV（16k/16bit/mono） |

请求/响应字段、状态码语义、CRC32 校验见设计文档第 5 节。

## 四、测试

```powershell
# 单元测试（标准库 unittest，不需 sherpa-onnx / 硬件）
python -m unittest test_asr_server -v

# 冒烟：进程内拉起服务（--no-engine），health / UDP offer / 503 降级
python smoke_test.py
```

## 五、文件

| 文件 | 职责 |
|---|---|
| `server.py` | UDP 发现应答 + HTTP 路由 + multipart/校验 + 归档 |
| `asr_engine.py` | sherpa-onnx 懒加载、WAV 解码、线程安全转写 |
| `intent.py` | 转写文本 → 房间/动作/预设槽位（纯函数） |
| `test_asr_server.py` | 意图解析、协议校验、HTTP 路由单元测试（16 例） |
| `smoke_test.py` | 进程内冒烟脚本 |
| `setup_firewall.ps1` | 防火墙放行 |
