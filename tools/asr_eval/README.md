# sherpa-onnx 本地 CPU 离线转写与评估（ESP 录音）

在 PC CPU 上用 [sherpa-onnx](https://github.com/k2-fsa/sherpa-onnx) 加载 SenseVoice 中文
int8 ONNX 模型，对 `data/clips` 下 ESP 采集的录音批量离线转写，并以目录名作为标注做对照评估。

## 一、环境

- 解释器：conda `nlp` 环境，Python 3.12.4
  `D:\ProgramData\anaconda3\envs\nlp\python.exe`
- 推理引擎：`sherpa-onnx 2.0.4`（CPU，`provider="cpu"`；核心推理库随 wheel 静态打包，
  不依赖独立 onnxruntime）。
- 依赖：`numpy`（nlp 环境已装）。

> 本机全局 `PYTHONNOUSERSITE=1` 禁用了 user site-packages，而 sherpa-onnx 因
> `ProgramData` 目录无写权限以 `--user` 安装。运行前必须先置 `$env:PYTHONNOUSERSITE=0`，
> 否则 `import sherpa_onnx` 会报 ModuleNotFoundError。

### 安装（已完成，留作复现）

```powershell
# 注意用 nlp 环境的解释器，不要用默认 python（指向沙箱运行时 3.13）
& "D:\ProgramData\anaconda3\envs\nlp\python.exe" -m pip install --user sherpa-onnx
```

## 二、模型

- 目录：`model/sherpa-onnx-sense-voice-zh-en-ja-ko-yue-int8-2024-07-17/`
  - `model.int8.onnx`（228.2 MB，int8）
  - `tokens.txt`（0.30 MB）
  - `silero_vad.onnx`（VAD，本脚本未使用）
- 来源：k2-fsa 官方 SenseVoice-small（zh-en-ja-ko-yue，2024-07-17，Apache-2.0），
  经 ModelScope 镜像下载（GitHub release 在本机链路过慢）。
- 输入口径：16 kHz / 16 bit / 单声道，与 ESP 采集录音一致。

## 三、运行

```powershell
$env:PYTHONNOUSERSITE=0
& "D:\ProgramData\anaconda3\envs\nlp\python.exe" `
  "D:\projects\esp-projects\wizlight_one\tools\asr_eval\recognize.py" `
  --model-dir "D:\projects\esp-projects\wizlight_one\model\sherpa-onnx-sense-voice-zh-en-ja-ko-yue-int8-2024-07-17" `
  --data-dir  "D:\projects\esp-projects\wizlight_one\data\clips" `
  --threads 4 `
  --out       "D:\projects\esp-projects\wizlight_one\data\exports\asr_eval.csv"
```

常用参数：

| 参数 | 说明 |
|---|---|
| `--limit N` | 只跑前 N 条（0=全部），调试用 |
| `--threads` | CPU 推理线程数（1~4） |
| `--language` | `auto/zh/en/ko/ja/yue`，默认 `zh` |
| `--use-itn` | 启用逆文本归一化（输出带标点） |
| `--include-unlabeled` | 日期根目录下未标注 wav 也转写（不参与评估） |

## 四、评估口径

- **标注来源**：`clips/<日期>/<指令文本>/<clip_id>.wav`，中文子目录名即 ground truth；
  日期根目录下直接存放的 wav 视为未标注，默认跳过。
- **命令级完全匹配**：去标点/空白/拉丁噪声后，标签与转写逐字相等（口径最严）。
- **槽位命中**：按 `主卧/客厅/餐厅/走廊/次卧`、动作同义词（打开/关闭/调亮/调暗及其口语
  说法）、模式（夜灯/日光/暖光）分别判定关键词是否命中。
- **三槽位联合命中**：房间 + 动作 + 模式同时命中（最贴近端侧控灯的真实可用口径）。
- 逐条结果（含 `label/pred/char_ratio/room_ok/action_ok/mode_ok/infer_sec`）写入 CSV。

## 五、本次基线结果（262 条可评估，threads=4）

| 指标 | 结果 |
|---|---|
| 命令级完全匹配（逐字） | 14/262 = 5.34% |
| 平均字符相似度 | 0.649 |
| 房间命中 | 236/262 = 90.08% |
| 动作命中 | 250/262 = 95.42% |
| 模式命中 | 257/262 = 98.09% |
| 三槽位联合命中 | 224/262 = 85.50% |
| 平均推理耗时 | 0.075 s/条（CPU 批量） |

### 误差分布（联合未命中 38 条）

- **房间近音误识为主**：次卧/客厅/餐厅/主卧在近场底噪、句尾截断下被听成近音
  （如「吃卧/厕卧/自卧/客铃/主播/主子」），次卧类最集中。
- **动作**：少量语序（「关灯客厅灯」）与真误识。
- **模式**：日光/暖光/夜灯 被说成「日灯/暖宫/夜凳」等近音。
- 逐字完全匹配偏低，主要来自口语同义（关掉/关闭）、语序（打开客厅灯/客厅灯打开）、
  「的灯」增减与前缀噪声单字，不代表槽位识别失败；评估以槽位/联合命中率为准。

## 六、文件

| 文件 | 职责 |
|---|---|
| `recognize.py` | 加载模型、遍历 wav、转写、槽位对照、汇总与 CSV 导出 |
| `README.md` | 本说明 |
