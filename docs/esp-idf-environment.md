# ESP-IDF 环境上下文（Windows / pwsh / Agent）

> 用途：把这份文件（或下面第 0 节那段）交给别的项目/别的 agent，让它能**正确加载 ESP-IDF 并编译**，
> 不会因为"环境没加载"或"沙箱/权限"浪费一轮。
> 适用机器：Windows + PowerShell 7（pwsh），ESP-IDF **v6.0.2**（Espressif 一体化安装器布局）。

---

## 0. 可直接粘贴的 context 块（TL;DR）

```text
环境：Windows + PowerShell 7，ESP-IDF v6.0.2（安装器布局）。
凡是需要 idf.py，必须在"同一条" pwsh 命令里先加载环境，再调用：

  & 'C:\Espressif\tools\Microsoft.v6.0.2.PowerShell_profile.ps1' | Out-Null
  idf.py build

规则：
1. DSH/pwsh 每次调用都是新进程，环境不会保留 → 每条要编译的命令都要自带这一行。
2. 不要用 cmd / Start-Process / 拆成两次命令；脚本执行完 $env:* 就在当前进程生效。
3. 工作目录 = 工程根（有顶层 CMakeLists.txt 的目录），或显式 idf.py -C <dir>。
4. 退出码用 $LASTEXITCODE 取；日志用 *>&1 | Tee-Object。

期望结果：
  idf.py --version            -> ESP-IDF v6.0.2
  Get-Command idf.py          -> Alias，Definition=Invoke-idfpy
  xtensa-esp32s3-elf-gcc      -> 在 PATH 里

失败签名：
- PermissionError: [WinError 5]（asyncio/windows_utils.py: pipe）
    = 文件沙箱禁止命名管道，idf.py 无法捕获 cmake/ninja 输出 → 必须用完全权限会话。
- SetNamedSecurityInfoW failed ... grantWrite(<工作区>)
    = 工作区 ACL 缺 WRITE_OWNER，沙箱无法授权 → 修权限或完全权限。
- build/log 或 build/CMakeCache.txt "拒绝访问"
    = 旧 build 目录的继承权限过期 → 删掉 build/ 重新 configure（纯可再生物）。
- internal compiler error: Segmentation fault（esp_lcd_panel_rgb.c 等）
    = GCC 15.2 xtensa 偶发 ICE（并行/ccache）→ 单文件串行重编或重跑 build。
- fatal: not a git repository / unknown kconfig symbol
    = 正常告警，忽略。
```

---

## 1. 环境事实（本机实测）

| 项 | 值 |
| --- | --- |
| ESP-IDF 版本 | **v6.0.2** |
| `IDF_PATH` | `D:\esp\v6.0.2\esp-idf` |
| `IDF_TOOLS_PATH` | `D:\Espressif\tools` |
| `IDF_PYTHON_ENV_PATH` | `D:\Espressif\tools\python\v6.0.2\venv` |
| Python | 3.11.15（venv） |
| 工具链 | `D:\Espressif\tools\xtensa-esp-elf\esp-15.2.0_20251204\xtensa-esp-elf\bin`（`xtensa-esp32s3-elf-gcc`） |
| CMake / Ninja / ccache | 4.0.3 / 1.12.1 / 4.12.1 |
| 加载脚本 | `C:\Espressif\tools\Microsoft.v6.0.2.PowerShell_profile.ps1` |

这个 profile 脚本干的事：设置上面 3 个环境变量、把 `venv\Scripts`、ccache、cmake、ninja、工具链加进 PATH、
并定义 `idf.py` 别名（`Invoke-idfpy`）以及 `esptool.py` / `espefuse.py` / `espsecure.py` / `otatool.py` / `parttool.py`。

> 换机器时只需替换这 3 个路径；Espressif 安装器会在 `<Espressif>\tools` 下生成同名 profile。
> 官方等价做法是 `& "<IDF_PATH>\export.ps1"`，但必须先有 `IDF_TOOLS_PATH`，所以优先用安装器给的 profile。

---

## 2. 正确加载方式

### 2.1 一次性命令（agent / 脚本里最常用）

```powershell
& 'C:\Espressif\tools\Microsoft.v6.0.2.PowerShell_profile.ps1' | Out-Null
idf.py build
```

- `| Out-Null` 只是屏蔽它打印的横幅（`IDF PowerShell Environment ...`）。
- 这一行和 `idf.py` **必须在同一个 pwsh 进程**里；分开两次调用（两个工具调用）环境就丢了。
- 想同时拿到输出和退出码：

```powershell
& 'C:\Espressif\tools\Microsoft.v6.0.2.PowerShell_profile.ps1' | Out-Null
idf.py build *>&1 | Tee-Object -FilePath "$env:TEMP\build.log"
Write-Output ("exit=" + $LASTEXITCODE)
```

### 2.2 交互式终端

```powershell
& 'C:\Espressif\tools\Microsoft.v6.0.2.PowerShell_profile.ps1'
cd D:\projects\esp-projects\wizlight_one
idf.py build
```

### 2.3 指定工程目录 / 构建目录

```powershell
idf.py -C D:\path\to\other_project build
idf.py -B build_alt build          # 换一个 build 目录
```

### 2.4 常见错误做法（会失败）

| 做法 | 结果 |
| --- | --- |
| 先 `cmd /c "..."` | 环境变量在 cmd 子进程里，父进程看不到 |
| `Start-Process pwsh -ArgumentList ...` | 新进程，环境丢失 |
| 两次独立的工具调用：先加载、再 idf.py | 第二次是新进程，`idf.py` 找不到 |
| `. .\profile.ps1`（dot-source 到别的脚本块）后跨进程使用 | 同上，跨进程无效 |

---

## 3. 命令速查

| 目的 | 命令 |
| --- | --- |
| 编译 | `idf.py build` |
| 重新配置（改过 CMakeLists/组件后强制） | `idf.py reconfigure` |
| 全清（含 sdkconfig 保留） | `idf.py fullclean` |
| 设目标芯片 | `idf.py set-target esp32s3`（会重置 sdkconfig） |
| 图形配置 | `idf.py menuconfig` |
| 体积总览 / 分组件 | `idf.py size` / `idf.py size-components` |
| 烧录 + 串口 | `idf.py -p COMx flash monitor`（Ctrl+] 退出） |
| 擦 flash | `idf.py -p COMx erase-flash` |
| 只看版本 | `idf.py --version` |

注意：**同一个 build 目录不要并行跑两个 idf.py**（cmake 会撞锁）；并行只发生在 ninja 内部。

---

## 4. 失败签名 → 原因 → 处理

### 4.1 `PermissionError: [WinError 5]`（发生在 `asyncio\windows_utils.py` 的 `pipe()`）

```
File "...\asyncio\windows_utils.py", line 63, in pipe
    h2 = _winapi.CreateFile(
PermissionError: [WinError 5] 拒绝访问。
```

原因：文件沙箱（受限模式）禁止创建命名管道，而 `idf.py` 用 `asyncio.create_subprocess_exec(..., pipe)` 捕获
cmake/ninja 的输出。**这不是项目问题，换什么写法都绕不过去。**

处理：让会话使用**完全权限**（danger-full-access）再跑；或由人在普通终端里执行编译，agent 只读日志。

### 4.2 `SetNamedSecurityInfoW failed (Win32 5): grantWrite(<workspace>)`

原因：工作区目录缺少 `WRITE_OWNER` 权限，沙箱无法给自己的令牌授权，连 `Get-ChildItem` 都会失败。

处理：修一次该目录的权限（补齐当前用户完全控制），或切完全权限。修好后新命令即可正常执行。
典型表现：根目录能读能写，但 `build/` 这种旧目录写入被拒 —— 因为它的继承 ACL 是早先快照，没带上新授权。

### 4.3 `build/log`、`build/CMakeCache.txt` 拒绝访问

```
os.mkdir(os.path.join(self.build_dir, log_dir_name))  -> PermissionError
os.remove(cache_path)                                 -> PermissionError
```

原因：旧的 build 目录不可写（历史权限/换机残留）。

处理：直接删掉整个 `build/` 重新配置——它 100% 可再生产，不含源码。删除后新目录会继承当前权限。

### 4.4 `internal compiler error: Segmentation fault`

```
esp_lcd_panel_rgb.c:745:1: internal compiler error: Segmentation fault
```

原因：xtensa GCC 15.2 的偶发内部错误，通常在并行编译/内存压力下触发；ccache 可能把它固化成"稳定失败"。

处理：

```powershell
& 'C:\Espressif\tools\Microsoft.v6.0.2.PowerShell_profile.ps1' | Out-Null
Push-Location build
$env:CCACHE_DISABLE='1'
ninja -j1 'esp-idf/esp_lcd/CMakeFiles/__idf_esp_lcd.dir/rgb/esp_lcd_panel_rgb.c.obj'
Pop-Location
idf.py build
```

### 4.5 其它可忽略的告警

| 输出 | 说明 |
| --- | --- |
| `fatal: not a git repository ... Could not use 'git describe'` | 工程不是 git 仓库，只是版本号取不到 |
| `NOTE: unknown kconfig symbol 'XXX' assigned to ...` | `sdkconfig.defaults` 里有当前 IDF 不认识的符号 |
| `'default 0' is not a valid bool value` | IDF 自带 Kconfig 的告警 |
| `CMake Deprecation Warning ... cmake_minimum_required` | 第三方组件（esp-nn / tflite-micro）的老式 CMake 声明 |
| `Component directory .../mqtt does not contain a CMakeLists.txt` | 正常提示 |

### 4.6 找不到串口

`[System.IO.Ports.SerialPort]::GetPortNames()` 只返回 `COM3..COM6` 且都是"蓝牙链接上的标准串行" →
说明没插 ESP32-S3 的 USB 串口，`flash/monitor` 会失败。插板后应出现 `USB-SERIAL CH340` / `USB JTAG/serial debug unit` 之类。

### 4.7 `flash` 时 ldgen 解析静态库失败（bin 其实已生成）

```
pyparsing.exceptions.ParseException: Unable to parse section info file
  .../libesp_driver_i2c.a. Expected end of text (at char 0)
ninja: build stopped: subcommand failed.
```

原因：`flash` 目标依赖 `all`，会重跑 ninja；ldgen 偶发解析失败（多由先前失败/中断的 configure 留下不一致缓存触发），**静态库本身往往没坏**（检查 `.a` 大小正常、`.obj` 齐全）。若 `build` 已成功生成并校验过 bin，不必纠结 ninja。

处理：绕过 ninja，直接用 esptool 烧现成 bin（在 `build/` 目录下）：

```powershell
& 'C:\Espressif\tools\Microsoft.v6.0.2.PowerShell_profile.ps1' | Out-Null
Push-Location build
python -m esptool --chip esp32s3 -p COM7 -b 460800 --before default-reset --after hard-reset write-flash "@flash_args"
Pop-Location
```

`flash_args` 由 build 生成，含各分区地址与文件。烧完同样有 `Hash of data verified`。彻底修复缓存则 `idf.py fullclean` 后重新带 `-DVC_VOICE_BACKEND=wake_ncnn` 配置编译。

---

## 5. 编译前自检（5 秒）

```powershell
& 'C:\Espressif\tools\Microsoft.v6.0.2.PowerShell_profile.ps1' | Out-Null
idf.py --version                                   # 期望：ESP-IDF v6.0.2
Get-Command idf.py | Select-Object Name,Definition  # 期望：Alias / Invoke-idfpy
xtensa-esp32s3-elf-gcc -dumpversion                 # 期望：15.2.0
Test-Path "$env:IDF_PATH\tools\cmake\project.cmake" # 期望：True
Test-Path .\CMakeLists.txt                          # True 才是在工程根
```

全部满足再谈编译，否则先解决环境。

---

## 6. 具体项目参考（wizlight_one，换项目时替换本节）

| 项 | 值 |
| --- | --- |
| 工程根 | `D:\projects\esp-projects\wizlight_one` |
| 芯片 / Flash | esp32s3 / 16 MB |
| PSRAM | 8 MB Octal @80 MHz（`CONFIG_SPIRAM_MODE_OCT`） |
| 分区 | `nvs` 24K / `factory` app 8M / `model` SPIFFS 7920K（`partitions.csv`） |
| 组件 | esp-sr 2.6.0（WakeNet/MultiNet）、esp-tflite-micro、esp-dl、esp-nn、cJSON、本地 `components/ncnn`（裁剪版 60 个内置层）、本地 `components/sherpa_ncnn`（5 个自定义层） |
| 当前体积 | app ≈ 1.77 MB；`libncnn.a` ≈ 184 KB 代码 + 4 KB 常量，`libsherpa_ncnn.a` ≈ 6.8 KB |
| 编译 | `idf.py build` → `Project build complete` |

模型分区由 esp-sr 的 `esp_srmodel_init("model")` 挂载使用；ncnn 的模型将来也放 `model` 分区，
用 `ncnn::Net::load_param/load_model` 读路径（`NCNN_STDIO=1` 已为此保留）。
