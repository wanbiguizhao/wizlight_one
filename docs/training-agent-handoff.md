# 训练 Agent 交接：真实录音融合训练（open/close pilot）

## 任务

把 60 段 ESP32 真实录音混入 TTS 合成语料做融合训练，验证真实补录能否提升
open/close 的真实域性能。**只用 open/close 的真实数据**；brighten/darken/
switch_mode 未录音，不参与真实数据训练，只监控回归。

## 数据与真实答案

- 音频：`D:\projects\esp-projects\wizlight_one\data\clips\2026-12-22\<clip_id>.wav`
  （16kHz/16bit/mono，AFE 输出，服务器已 CRC 校验）
- 台账（真值来源）：`D:\projects\esp-projects\wizlight_one\data\recording_quota_v2.csv`
  - `clip_id_b` 列关联音频；`text / action / room_desc` 即真实答案；
  - **同名 .json 的 pre_label 是模型输出（错误率 86.7%），禁止当标签**；
  - clip_id 可能带尾随空格，读取必须 strip。
- 标签映射（slots.py 顺序）：room 主卧0/客厅1/餐厅2/走廊3/次卧4；
  open→action_id 0, param_id 0；close→action_id 1, param_id 0。
- 划分：`conditions=AC` 且 action∈{open,close} 的 **40 段→训练**；
  `conditions=ABC` 同过滤的 **20 段→固定评测，永不进训练/校准**。
- 被模型拒识的段照常入训练（拒识是模型的失败，不是音频的失败）。

## 小数据对策（必须）

- 训练行 **10× 物理副本过采样**（不同路径的 wav 拷贝，占比 ≈4%，
  绕过 s1d 按路径去重；s1d/s2/s3 零改动）；
- **两次受控运行**：纯 TTS 基线 vs +真实行，同 seed 同参数、均从头训：
  s2 `--aug 2 --neg-ratio 0.12 --calib 300`；s3 `--precise-bn --eval-drop-truncated`；
- 链路：导入器产出与 s1c 同构的 labels.csv（绝对路径）→
  `s1d_merge_labels.py` 合并 → s2 → s3。导入器列契约与过滤规则见详细文档 §3。

## 验收

- 主指标：20 段评测 joint_valid_acc（三头全对）+ room 头准确率 + 拒识率@0.55；
  TTA1（部署口径）/TTA3 分别报告；
- 回归红线：合成 test 的 brighten/set_mode 准确率掉 >2 个点判负面；
- n=20 噪声 ±15–20 个点：只信"基线 <20% → 实验 >50%"量级的大信号。

## 参考（按需深读）

- 详细契约：`wizlight_one/docs/real-clip-training-ingest.md` §3/§4/§7
- 训练仓库：`D:\projects\esp-projects\wizlight_one_data\pipeline`（README 有全链路命令）
- 真实域背景：`wizlight_one_data/docs/real_domain_solution.md`

## 前置条件（由委托人准备）

1. GPU 服务器 + TTS 合成 wav/labels.csv（本地没有；缺则按 s1a→tts_gen→s1b
   重建，或从服务器取回）；
2. 确认 60 段是真人照读还是音箱播放 TTS（决定结论口径）；
3. 40 段训练段抽听确认台账对齐（每段 ~3s，共 ~2 分钟）；
4. clips 目录 + 台账 CSV 同步到训练机。