---
name: git-precommit-safety-review
description: wizlight_one 提交前安全审核与截留标准。准备 git add / commit / push 前，审查改动是否夹带凭据密钥、家庭录音等隐私数据、本机环境配置、构建产物或调试残留；把不应入库的文件和修改截留在工作区。适用于提交代码、打包版本、推送远端前的安全检查与秘密扫描。
---

# 提交前安全审核与截留

## 原则

- **只截留，不删除**：不应入库的文件/修改留在工作区、不加入暂存区，不擅自删除用户文件。
- **显式 add**：逐个写源码/文档路径 `git add <path>`；禁止 `git add .` / `git add -A` 整树加入。
- **一类一提交**：源码、文档、模型二进制分开成提交，不混在一个 commit 里。
- 截留项必须在回复中说明类别与原因；命中秘密关键词的，先和用户确认是否确属测试占位再决定。

## 拦截类别速查

| 类别 | 禁止入库内容 | 本项目实例 | 处置 |
|---|---|---|---|
| 凭据 / 密钥 | WiFi SSID/密码、token、API key、secret、私钥（.pem/.key/.p12/.pfx）、`.env` | `sdkconfig`（`CONFIG_WIFI_SSID` / `CONFIG_WIFI_PASSWORD`） | 截留，不入提交 |
| 隐私数据 | 录音 wav/json、标注台账、真人/童声、训练样本、导出 CSV | `data/`、仓库外 `wizlight_data/`、`wizlight_one_data/` | 截留，不入提交 |
| 本机环境配置 | IDE 个人配置、串口号、本机绝对路径、机器名/用户名目录 | `.vscode/settings.json`（COM 口号） | 截留，不入提交 |
| 构建产物 | `build/`、`build_*/`、`managed_components/`、`__pycache__/`、`*.pyc`、`tests/host/build|out/`、下载的模型目录 | 各编译输出目录 | 截留；权重产物 `main/voice_model/model.ncnn.bin` 按既定节奏单独提交，不混源码 |
| 调试残留 | `[diag]` 临时打点、注释掉的调试段、硬编码测试 IP/路径 | 链路定位期的临时日志 | 提交前确认是否移除，不该留的不入库 |

## 提交前流程

1. `git status --short` 列全量改动，按 **源码 / 配置 / 数据 / 产物** 分类。
2. `git diff -- <path>` 与 `git diff --cached` 逐文件复核，重点看新增行（`+`）。
3. 跑审计脚本（只读）：`pwsh scripts/precommit_audit.ps1`，核对 `INTERCEPT` / `TRACKED` / `SECRET` 告警。
4. 秘密扫描命中即截留；确认是测试占位后再放行。
5. 显式 `git add` 源码/文档路径；截留项保留工作区。
6. 提交信息沿用仓库约定：`type(scope): 中文描述`（既有 type：feat / tune / diag / docs / test / chore / log）。
7. 推送前 `git log origin/master..HEAD` 复核待推送提交，确认无夹带截留项。

## 秘密扫描关键词

在 diff 新增行中匹配：

- `CONFIG_WIFI_PASSWORD="..."`、`CONFIG_WIFI_SSID="..."`
- `password[:=] ...`、`token[:=] ...`、`secret[:=]`、`api_key / apikey[:=]`
- `Bearer ...`、`BEGIN ...PRIVATE KEY`

## 陷阱：gitignore 对已跟踪文件无效

- `.gitignore` 只防**未跟踪**文件；已入库文件的修改照样出现在 `git status`。
- 本项目 `sdkconfig`、`.vscode/settings.json` 虽在忽略清单内，但历史上已被跟踪（`git ls-files` 可查），它们的修改只能靠显式排除 add，不能靠 ignore 兜底。
- 新增应忽略目录后，用 `git ls-files | grep <pattern>` 复查是否有误跟踪；误跟踪的文件先 `git rm --cached` 再提交。

## 仓库外 / 本地数据位置（勿提交）

- `D:\projects\esp-projects\wizlight_data\` — 录音采集落盘目录
- `D:\projects\esp-projects\wizlight_one_data\` — 训练流水线与数据集
- `data/`（仓库内，gitignore）— 录音与标注台账

## 脚本

`scripts/precommit_audit.ps1`：只读检查改动清单、截留规则匹配、已跟踪敏感文件、diff 秘密扫描。在仓库根目录运行，不改动暂存区与工作区。
