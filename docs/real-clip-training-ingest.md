# 真实录音训练接入契约（wizlight_one → wizlight_one_data/pipeline）

> 读者：训练侧代码/实现者。本文是数据接入的**唯一契约**：按本文实现的导入器，
> 产物可被现有 `s1d_merge_labels.py → s2_build_dataset.py → s3_train.py` 原样消费，
> 不需要改 s1d/s2/s3 的任何代码。
> 建立日期：2026-12-22。策略变更：`real_domain_solution.md` §7 原定"真实录音只作
> 评估/增广拟合，不进训练集"；本契约起改为**配额录音进混合训练 + 固定真实评测子集**。

## 0. 为什么现在要进训练（QA 触发）

2026-12-22 对已录 60 段做预标注 vs 配额真值核对（附录 A）：
当前固件模型 argmax 三头全对仅 **8/60（13.3%）**，拒识 **35/60（58.3%）**，
混淆集中在房间头（与 `real_domain_solution.md` 的域偏移结论一致）。
这批录音正是训练最缺的真实域难例，接入优先级高。

## 1. 数据盘点（源仓库 wizlight_one）

| 项 | 位置 / 说明 |
|---|---|
| 配额台账 | `data/recording_quota_v2.csv`（165 行，UTF-8-BOM）。**训练侧以本地 CSV 为准**；在线协作表（飞书 `真实录音配额表_v2_纯指令`）是录入副本，可能滞后 |
| 音频 | `data/clips/<YYYY-MM-DD>/<clip_id>.wav`：16 kHz / 16 bit / mono PCM，AFE(NS+VAD) 输出，服务器已做 CRC32 校验 |
| 元数据 | 同名 `.json`（schema_ver 1）：`audio.ms/truncated/crc32`、`trigger`(hiesp/cont/vad)、`device.backend`(wake_ncnn/espsr/ncnn)、`pre_label`（模型预标注）、`label`（人工标注）、`quality.false_wake` |
| clip_id | `<mac后6位hex>_<boot4位>_<seq4位>`，如 `60640c_0001_0008`。**台账单元格可能带尾随空格，读取必须 strip()**（已发现 Q001 实例） |

台账关键列语义：

- `conditions`：`ABC`=三条件配对组（50 句）；`AC`=扩展组（100 句）；`C`=童声观察（15 句）；
- `clip_id_b`：**TTS 经音箱播放、ESP32 录回**的段；`clip_id_c`：**真人照读**的段。
  两列都可能填；导入时按列打来源标签（见 §3）。⚠️ 2026-12-22 快照里 60 段全填在
  b 列，**待采集者确认实际是播放还是真人**；若为真人，应移填 c 列后再导入；
- `group`：主测试 / 童声观察；`distance/speaker/rhythm`：采集条件，透传为元数据列。

## 2. 标签派生（真值 = 台账，绝不是 pre_label）

`pre_label` 是固件模型的输出，本批错误率 86.7%，**只用于错误分析，禁止当标签**。
真值由台账行按 `slots.py` 顺序派生：

| 台账列 | 派生规则 |
|---|---|
| `room_desc` | 主卧→0 客厅→1 餐厅→2 走廊→3 次卧→4（`slots.ROOMS` 顺序） |
| `action=open` | action_id=0, param_id=0 |
| `action=close` | action_id=1, param_id=0 |
| `action=brighten` | action_id=2, param_id=1（调亮） |
| `action=darken` | action_id=2, param_id=2（调暗） |
| `action=switch_mode` | action_id=3, param_id 按 `mode_name`：夜灯→3 日灯→4 暖光→5 |
| `text` | 直接取台账 `text` 列（与 TTS 语料同文本，保证 s2 文本分组划分不泄漏） |

派生后必须过 `slots.is_binding_valid(action_id, param_id)`；不合法整行报错（不应出现）。

## 3. 导入器输出契约（建议实现为 `pipeline/s1f_import_wizlight_clips.py`）

输入：`--quota <台账csv> --clips <clips根目录> --out pipeline/build/real_quota/`。
可选：`--actions open,close`（pilot 过滤，见 §7）、`--real-repeat K`（训练行物理副本
过采样，见 §7.2）。输出三个标签表 + 报告，**列结构与 s1c/s1d 完全同构**：

```
labels.csv      # 进训练（AC 组 100 句中已录且过 QA 的段）
real_eval.csv   # 固定真实评测集（ABC 组 50 句中已录段），s1d 默认不并入，机制现成
child_obs.csv   # 童声观察 15 句，默认既不进训练也不进评测
import_report.json / skipped.csv
```

必需列（s1d 硬依赖）：

| 列 | 取值 |
|---|---|
| `audio_path` | wav **绝对路径**（s1d 会保留绝对路径，s2 读得到） |
| `text` | 台账 text |
| `room_id` / `action_id` / `param_id` | §2 派生 |
| `voice` | 台账 speaker（S1本人/S2爱人/S3其他成人/S4问问） |
| `rate` | 固定 `"1.0"`（真实语速未知，占位保持同构） |
| `variant_idx` | quota_id 序号（int） |
| `backend` | `esp32_replay`（clip_id_b）/ `esp32_human`（clip_id_c） |
| `duration_sec` | `.json` 的 `audio.ms / 1000` |

追加透传列（s1d 原样保留，供分析）：`quota_id, clip_id, distance, rhythm, conditions, trigger, fw`。

**子集划分（决策点 D1，默认如下，可推翻）**：ABC 50 句留作固定评测尺子，
AC 100 句进训练。理由：全进训练就没有未污染的真实域裁判集，提升无法度量。
注意 s2 按文本分组划分，AC 文本与 TTS 文本全部撞车 → 真实样本跟随文本组进
train/val/test（约 8 成进 train），**无泄漏**；真实域评测一律用 `real_eval.csv`
固定集，不用 s2 的 test 划分。

**过滤与跳过规则**（逐条写 skipped.csv：quota_id, clip_id, reason）：

1. clip_id 为空 → 未录，跳过（不算错误）；
2. wav/json 缺失、wav 非 16k/16bit/mono（`audio_io.check_canonical_wav`）→ 跳过；
3. `audio.ms > 5760` 或 `truncated=true` → 跳过（与部署侧"截断句拒识"口径一致）；
4. `.json` 的 `label.status=discarded` 或 `quality.false_wake=true` → 跳过；
5. 同一 clip_id 出现在多行 → 报错停止（台账对齐错误，必须人工解决）；
6. `label.status` 为 unlabeled **不阻塞**（真值来自台账）；但 §5 抽听 gate 必须先过。

## 4. 接入流程（训练侧命令序列）

```powershell
# 0) 台账同步：本地 CSV 为准；若在线表更新，先读回核对（lark-cli sheets +csv-get）
# 1) 导入（按 §3 实现后）
python pipeline/s1f_import_wizlight_clips.py --quota <wizlight_one>/data/recording_quota_v2.csv --clips <wizlight_one>/data/clips --out pipeline/build/real_quota
# 2) 合并（先 dry-run 看撞车与跳过统计）
python pipeline/s1d_merge_labels.py --synth pipeline/build/s1_tts/labels.csv --real pipeline/build/real_quota/labels.csv --out pipeline/build/mixed_quota/labels.csv --dry-run
python pipeline/s1d_merge_labels.py --synth pipeline/build/s1_tts/labels.csv --real pipeline/build/real_quota/labels.csv --out pipeline/build/mixed_quota/labels.csv
# 3) 体检 → 特征 → 训练 → 量化 → 验证（与现有口径一致）
python pipeline/audit_duration.py --labels pipeline/build/mixed_quota/labels.csv
python pipeline/s2_build_dataset.py --labels pipeline/build/mixed_quota/labels.csv --aug 2 --neg-ratio 0.12 --calib 300 --out pipeline/build/s2_mixed_quota
python pipeline/s3_train.py --data-dir pipeline/build/s2_mixed_quota --precise-bn --eval-drop-truncated
python pipeline/s5_quant_deploy.py --model-dir pipeline/build/s3_train --data-dir pipeline/build/s2_mixed_quota
# 4) 真实域评测（固定尺子，训练前后各跑一次对比）
python pipeline/s6_infer.py --csv pipeline/build/real_quota/real_eval.csv --model-dir <新模型> --tta 3 --format json --out real_eval_after.json
```

跨机器：音频在开发机（Windows），训练在 GPU 服务器时，用 `s1d --rel` 出相对路径
表 + 同步 wav 目录（参考 `remote_server_context.md` 的既有做法）。

## 5. 训练前 QA gate（强制，先于 s1d）

1. **抽听 ≥10%**（本批 52/60 不一致，必须区分"模型错"与"台账错行/读错"）：
   不一致 ≠ 标签错——真值以台账为准，除非抽听证实读错句或填错行；
   填错行的段改台账 clip_id 归属，读错的段置 discarded 重录；
2. **确认 b/c 列语义**（§1 警告）：backend 标签随之确定；播放段与人声段
   在训练里是两种域，报告里分开统计；
3. **覆盖度**：全量训练需补齐 150 句（5 动作全覆盖）。**当前按 §7 pilot 执行：
   只用 open/close 60 段验证"真实补录能否提升"，其余三类不录不训、只监控回归**；
4. 童声组不进主统计；
5. 固件模型版本记录进 import_report（本批 fw=`baseline-2026-11-23-13-gf176db7`，
   早于服务器 v576/frame-CMVN 改进；QA 数字含"旧模型"因素，归因时注意）。

## 6. 混合比例与预期管理

- 真实 ~100 条 vs 合成 ~9000 条 ≈ 1%。s1d 按 audio_path 去重，**不支持复制过采样**；
  s2 `--aug` 的波形域增强对真实行同样生效；
- 第一实验：1:1 直接合并，看 real_eval 房间头与拒识率变化；
- 若 1% 占比拉不动：下一步给 s1d/s3 加真实样本过采样或微调模式
  （从现有 best_model 出发、真实批占比 ≥30%），属另一任务，不在本契约内；
- 评测口径：`joint_valid_acc`（argmax 全对）+ 阈值后端到端 + 房间头单列 +
  拒识率；训练前后同一 real_eval.csv、同一 TTA 设置对比。

## 7. Pilot 实验：只做 open/close（2026-12-22 用户决策）

**问题**：真实录音混入训练，能否真正提升 open/close 的真实域性能。
本轮不追求全动作覆盖；brighten/darken/switch_mode 不录不训，只作回归监控。

### 7.1 数据划分（用现有 60 段即可，无需补录）

- **训练**：`conditions=AC` 且 `action∈{open,close}` 的 **40 段** → labels.csv；
- **评测**：`conditions=ABC` 且 `action∈{open,close}` 的 **20 段** → real_eval.csv，
  永不进训练/校准（s1d 隔离机制现成）；
- 拒识段（pre_label.recognized=false）**照常入训练**——拒识是模型的失败，
  不是音频的失败，抽听确认内容正确即可；
- 已知局限①：说话人仅 3 人且训练/评测重叠，提升可能部分来自说话人记忆。
  pilot 若阳性，追加**留一说话人**严格验证（训 S1+S2、测 S3）再下结论；
- 已知局限②：文本与 TTS 撞车**不算泄漏**——真实域差距在信道/说话人，
  文本是部署场景的已知词表；s2 文本分组保证同文本真实版不跨 train/test。

### 7.2 训练配方（两次受控运行，唯一差异 = 是否含真实行）

1. **基线 run**：s1_tts labels → s2（`--aug 2 --neg-ratio 0.12 --calib 300`，
   固定 seed）→ s3（`--precise-bn --eval-drop-truncated`）；
2. **实验 run**：s1d 合并 40 真实行，**`--real-repeat 10` 物理副本过采样**
   （400 行 ≈ 4.3%；副本是不同路径的真实 wav 拷贝，绕过 s1d 按路径去重，
   s1d/s2/s3 零改动）→ 完全相同的 s2/s3 参数与 seed；
3. 可选第三 run：1:1 直接合并（40 行 ≈ 0.4%），判断过采样是否必要；
4. 均从头训（s3 无微调入口）；39K 参数 + 9k 样本，GPU 上分钟级，成本可忽略。

### 7.3 评测协议（训练前后同一把尺子）

- **主指标**：real_eval 20 段 `joint_valid_acc`（argmax 三头全对，含房间头）；
- 分解：room 头 / action 头各自准确率、阈值 0.55 拒识率、阈值后端到端；
- TTA1（部署口径）与 TTA3（上限）分别报告；
- **回归红线**：合成 test joint 与 brighten/set_mode 两类准确率，
  实验 run 相对基线掉 >2 个点即判负面（灾难性遗忘）；
- **噪声警告**：n=20 的置信区间约 ±15–20 个点。只信"基线 <20% → 实验 >50%"
  这种量级的方向性结论；几个点的提升不构成证据，需扩录评测集再确认。

### 7.4 训练前 gate（pilot 版）

1. **40 段训练段全听一遍**（每段 ~3s，共 ~2 分钟）：确认每段说的就是台账文本；
   读错/填错行先修正——40 段的盘子容不下几条错标签；20 段评测段同样建议听；
2. **确认 b/c 列语义**（§1 警告）：若这 60 段实为音箱播放的 TTS，pilot 回答的是
   "信道适配有没有用"，不是"真人数据有没有用"，结论必须按此口径标注；
3. 固件旧模型因素（§5-5）不影响本 pilot——pilot 比较的是训练配方，
  评测统一走 PC 侧 s6_infer，与固件版本无关。

## 附录 A：2026-12-22 QA 快照（60 段，固件 wake_ncnn 在线模型）

- 覆盖：Q001–Q060（open 30 / close 30），全部填在 clip_id_b 列（语义待确认）；
- 时长：min 2.59s / P50 3.14s / max 4.19s（显著长于 TTS 的 1.5–2s，
  含唤醒尾前缀、停顿与静音；能量池化被稀释是置信度普跌的嫌疑之一）；
- 无 >5.76s / truncated；无缺失文件；
- argmax 三头全对 **8/60**（Q021/022/023/052/053/054/055/056，其中 3 段置信度低于阈值被拒）；
- 阈值后接受且正确 **5/60**；拒识 **35/60**；
- 混淆模式：主卧→次卧/走廊、客厅→走廊/次卧、餐厅→走廊/次卧，与
  `real_domain_solution.md` 记录的真实域房间头混淆词对一致；
- 高置信错例：Q001「主卧的灯打开一下」→ 次卧/开灯 conf 0.927；
- 台账卫生：Q001 clip_id 带尾随空格（导入器必须 strip）。