# 录音上传使用说明（数据采集链路）

需求与决策记录见 `docs/voice-upload-requirements.md`（D1 已定稿：**广播仅用于发现服务器，音频数据 HTTP 单播上传**）。
本文是实现后的操作手册。

## 一、链路总览

```
唤醒("Hi, ESP") / 常开 VAD 切句
  → rec_capture 截取指令段（pre-roll 320ms + 静音 600ms 截尾，10s 上限）
  → rec_upload 队列（PSRAM，8 段，队满丢最旧，断电即失）
  → rec_discovery：NVS 缓存健康检查 → 失败才 UDP 广播 38901 探测
  → HTTP multipart POST /api/v1/clips（meta JSON + WAV，CRC32 校验，clip_id 幂等）
  → clip_server 落盘：clips/<日期>/<clip_id>.wav + .json（旁挂标注）
  → 人工标注 → export.py → template.csv 同构训练集
```

三个语音后端都支持：
| 后端 | 入段方式 | 预标注来源 |
|---|---|---|
| espsr | 唤醒触发实时截取，MultiNet 命中打标 | 拼音串 + 命令 id + 房间/动作映射 |
| wake_ncnn（legacy） | 唤醒触发实时截取，ncnn 出段打标 | 三头 id + 置信度 + 房间名 |
| asr | 唤醒触发实时截取，主机识别结果打标 | 转写文本 + 房间/动作/预设 |

> 已下架：纯常开 ncnn 后端（vc_endpoint 整句直接提交那条链路）。

## 二、服务器（开发机 Windows）

```powershell
# 1) 首次：管理员 PowerShell 放行防火墙（最常见“发现不到”的原因）
cd D:\projects\esp-projects\wizlight_one\tools\clip_server
.\setup_firewall.ps1            # UDP 38901 + TCP 8390，仅专用/域网络

# 2) 启动（Python 3.11+，零第三方依赖）
python server.py                # 数据默认存 D:\projects\esp-projects\wizlight_data
python server.py --data-dir D:\data\clips --http-port 8390 --udp-port 38901

# 3) 无硬件自检（另开终端；建议测试用临时数据目录）
python smoke_test.py --host 127.0.0.1
```

注意：
- 网络配置文件需为“专用网络”，否则防火墙规则不生效；
- 服务器与 ESP32 必须同网段（2.4G/5G 同路由一般没问题），路由器开 AP 隔离/访客网络会直接阻断；
- 数据目录在仓库外，音频不进 git；磁盘剩余 <1GB 拒收并在 health 告警。

## 三、设备端（串口 `wiz>` 或 Web）

```
wiz> rec status                 # 开关/策略/服务器/收段与上传统计
wiz> rec on | off               # 录音上传开关（NVS 持久化）
wiz> rec policy all             # 全部唤醒段（含拒识/误唤醒难例，采集期推荐）
wiz> rec policy recognized      # 仅识别成功段
wiz> rec discover               # 立即广播重新发现服务器
wiz> rec server 192.168.1.50    # 手动兜底指定服务器（端口默认 8390）
```

- 正常流程**零配置**：服务器先启动，设备唤醒说话后自动发现并上传；
- 服务器换 IP（DHCP）无需碰设备：健康检查失败自动重新广播发现；
- Web `GET /api/status` 的 `rec` 字段：queued/uploaded/failed/dropped/rejected/last_err/server；
- Kconfig `WizLight Recorder` 菜单：首次默认开关/策略/端口/队列深度；
- LED 语义不变（绿=听指令，红=控灯成功），上传结果只打串口日志与 Web 统计。

## 四、人工标注

每段两个文件（`clips/<日期>/`）：`<clip_id>.wav`（16k/16bit/mono，Audacity 直接开）
和同名 `.json`。`.json` 里 `pre_label` 是识别预标注，`label` 是人工真值：

1. 听 wav，把逐字文本填 `label.text`；
2. 校对预填的 `action/room_mask/mode_mask/act_text/room_desc/mode_name`
   （识别成功的段已按词表预填，改错即可；失败段从零填）；
3. `required_words` 填关键触发词（如 `打开|客厅`）；
4. `label.status` 置 `labeled`（复核过置 `reviewed`；废段置 `discarded`），署名 `annotator`；
5. 保存。三种方式等价：VSCode 直接改文件 / `PATCH /api/v1/clips/<id>` / 后续标注网页（P1）。

规则：
- **非破坏性编辑**：剪音频另存 `<clip_id>_trim.wav` 并在 note 注明，原始 wav 永不覆盖；
- 词表：action ∈ open/close/brighten/darken/switch_mode；房间序 主卧;客厅;餐厅;走廊;次卧；模式序 夜灯;日灯;暖光；
- 误唤醒段（电视声等）：`quality.false_wake` 置 true，status 置 `discarded` 或留作负样本。

## 五、导出训练集

```powershell
python export.py --data-dir D:\projects\esp-projects\wizlight_data
# -> exports/train_<日期>.csv，列与 template.csv 完全一致
python export.py --status reviewed --out D:\datasets\train_v2.csv
```

## 六、隐私与保留策略

录音含家人（含儿童）声音：仅存本地局域网，不上云、不进 git；采集期告知家人；
不再需要的原始音频按日期目录整目录删除（index.jsonl 对应行可留可删，导出只认 .json）。

## 七、故障排查速查

| 现象 | 排查顺序 |
|---|---|
| rec discover 无应答 | server.py 在跑？→ 防火墙/专用网络？→ 同网段无 AP 隔离？→ UDP 端口一致？ |
| 发现成功但上传 failed | `rec status` 看 last_err；服务器日志看 REJECT 原因（CRC/格式） |
| queued 一直涨 | WiFi 掉线（wifi status）或服务器拒收；队满 8 段丢最旧属预期 |
| 段头缺字 | pre-roll 320ms 不够时改 rec_capture.h REC_PRE_ROLL_MS（需重编译） |
| 空段/误唤醒段多 | 正常：policy=all 故意收难例；不想要可 rec policy recognized |
| 识别变慢 | 上传在独立任务（core0 prio2），先查 WiFi 信号与服务器响应耗时日志 |

## 八、自动化单元测试（无需硬件）

一键全跑（Windows PowerShell，固件侧需 WSL + gcc）：

```powershell
.\tests\run_all.ps1              # 固件 host 测试 + 服务器测试，任一失败退出码 1
.\tests\run_all.ps1 -SkipHost    # 只跑服务器侧（无 WSL 自动降级，契约用例 skip）
```

三层结构：

| 层 | 位置 | 覆盖 | 运行方式 |
|---|---|---|---|
| 服务器单测 + 集成 | `tools/clip_server/test_clip_server.py` | validate 全部拒收分支、multipart 解析、预标注推导、Store 原子落盘/幂等/索引容错、HTTP 全端点、UDP 发现、export 与 template.csv 同构 | `python -m unittest test_clip_server -v`（标准库，零依赖；自起临时端口/临时目录） |
| 固件纯逻辑 host 测试 | `tests/host/test_rec_capture.c` + `stubs/` | WAV 头逐字段、clip_id 序号、pre-roll 环形回绕、能量 VAD 截尾、10s 截断、空段丢弃、policy 过滤、开关/统计、内存泄漏（ASan） | `bash tests/host/run_host_tests.sh`（WSL gcc；stub 只替换时钟/NVS/分配器/MAC/日志，`rec_capture.c` 原样编译） |
| 跨语言契约 | `TestFirmwareContract` | 固件真实代码产出的 WAV fixture 必须通过服务器 `validate()` 并落盘成功 | 先跑 host 测试生成 `tests/host/out/fixture_*.wav`，再跑 Python 套件 |

与 `smoke_test.py` 的分工：smoke 对着**已启动的正式服务器**做端到端联调；
单测自起临时环境验证边界与失败分支，可重复跑、不污染真实数据目录。

已知修复记录：host 测试上线当天即抓到 `rec_capture_tap` pre-roll 环形缓冲
回绕分支的源指针偏移 bug（跨环尾的 tap 块会把错误音频拷进 pre-roll，
污染指令段头部；espsr 512 点整帧恰不触发，ncnn 变长块会触发），已修复。