# wizlight_one — ESP32-S3 语音 + Web 控制 WiZ 灯（局域网 UDP）

单颗 **INMP441** 麦克风 + **ESP-SR**（WakeNet 唤醒词 + MultiNet 指令识别），
识别到指令后通过 **WiZ UDP 本地协议（端口 38899）** 控制真实 WiZ 灯；
同时内置 **Web 控制台**（WiFi + HTTP + REST API），可发现/添加/编辑/删除灯、
开关/调光/色温/预设，全程局域网本地，无云端依赖。

- 唤醒词：**"Hi, ESP"**（wn9_hiesp，可在 sdkconfig 换）
- 指令表：**全局 7 条 + 每房间 9 条**，按已配置房间动态生成（mn6_cn 拼音）
- 语音/Web 两条通道汇到同一套 `light_mgr → wiz_udp` 控制逻辑

## 一、目录结构

```
wizlight_one/
├── CMakeLists.txt            # 工程入口
├── partitions.csv            # factory(app) + model(spiffs) + nvs
├── sdkconfig.defaults        # esp32s3 / 16MB / 8MB octal PSRAM / 关任务WDT
└── main/
    ├── CMakeLists.txt        # 源文件 + 依赖 + 内嵌 web/index.html
    ├── Kconfig.projbuild     # WiFi SSID/密码（首启兜底，菜单配置）
    ├── idf_component.yml     # esp-sr（registry 2.6.0，自动带 esp-dsp/dl/cjson）
    ├── pin_config.h          # ★所有引脚（I2S 麦克风 / LED）都在这里
    ├── led.c / led.h         # WS2812B 或普通绿 LED（语音状态指示）
    ├── nvs_store.c / .h      # 持久化：sys 配置 + 灯列表（NVS）
    ├── wifi_app.c / .h       # STA 联网：可运行时切换 SSID/密码、扫描、断线重连
    ├── console_app.c / .h    # 串口命令行（UART0）：wifi scan/set/status/connect…
    ├── wiz_udp.c / .h        # WiZ UDP 38899：setPilot/getPilot/registration 发现
    ├── light_mgr.c / .h      # 灯列表管理 + 控制调度（单灯/房间/全部）
    ├── http_server.c / .h    # Web 控制台 + REST API（8 组）
    ├── voice_commands.c / .h # 动态指令表：全局 7 + 每房间 9（中→拼音映射）
    ├── web/index.html        # 内嵌 Web 控制台
    └── main.c                # 集成：nvs→wifi→http→esp-sr→语音→控灯
```

> esp-sr 由组件管理器从 components.espressif.com 拉取 **2.6.0**；
> 指令识别用 **MultiNet mn6_cn**（+fst）。音频链路不变（参考下文数据链路）。

## 二、硬件接线

### INMP441 → ESP32-S3
| INMP441 引脚 | 接到 | 说明 |
|---|---|---|
| VDD | 3.3V | 供电 |
| GND | GND | 地 |
| SCK | GPIO **4** | I2S 位时钟 (BCLK) |
| WS | GPIO **5** | I2S 声道选择 (LRCK) |
| SD | GPIO **6** | I2S 数据 |
| L/R | **GND** | 接地 → 左声道输出（代码按左声道读取）|

引脚在 `main/pin_config.h` 改。

### LED（语音状态指示）
- WS2812B（默认，`LED_TYPE_WS2812=1`）：DIN→GPIO **48**，DIN 前串 100Ω–330Ω。
- 普通绿 LED（`=0`）：正极→GPIO **39**，串 220Ω–1kΩ 到 GND。
- 含义：**绿灯**=正在听指令；识别到指令并下发控灯=**红灯闪烁**。

### WiZ 灯
需与 ESP32 在**同一 2.4GHz 网段**；建议在路由器给灯设 DHCP 静态 IP，方便 Web 添加。

## 三、编译与烧录（IDF v6.0.2）

```powershell
& "C:\Espressif\tools\Microsoft.v6.0.2.PowerShell_profile.ps1"
cd D:\projects\esp-projects\wizlight_one
idf.py set-target esp32s3     # 首次
idf.py build                   # 首次自动拉取 esp-sr 2.6.0 + 配套依赖（需联网）
idf.py -p COMx flash monitor  # 烧录 app + model 分区，串口监视
```

> 首次 `build` 会用 `movemodel.py` 把 wn9_hiesp + mn6_cn + fst + vadnet + nsnet
> 打包成 `srmodels.bin` 烧进 `model`(spiffs) 分区。

### 首次联网（三种方式）
1. **串口命令行（推荐，不需要已有网络）**：烧录后打开串口（`idf.py -p COMx monitor`，
   或任意 115200 8N1 串口工具），在 `wiz>` 提示符下：
   ```
   wiz> wifi scan
   wiz> wifi set MyHome 12345678
   wiz> wifi status
   ```
   立即生效、无需重启，凭据写入 NVS。详见第五节。
2. 直接改 `main/Kconfig.projbuild` 里的 `WIFI_SSID`/`WIFI_PASSWORD`，重编译烧录；
3. 已联网时也可以从 Web 控制台 → **设置** → 填 SSID/密码 → 保存（自动重启生效）。
   > 网页设置框不回填密码，**密码留空表示不修改**；要改密码或切到开放网络，用串口
   > `wifi set` 更可靠（Web 改错密码会导致设备失联，只能靠串口救回）。

## 四、使用（Web 控制台）

设备联网后，浏览器打开 `http://<esp-ip>/`（IP 可从串口日志或路由器后台查到）：

| 区块 | 功能 |
|---|---|
| 顶栏 | 统计（共 N 盏 / 在线 M / 本机 IP / 语音开关）、发现设备、设置、刷新 |
| 灯卡片 | 在线状态点、名称 + IP + 房间、开关拨杆 |
| 亮度滑块 | 1–100%，即时下发 |
| 色温滑块 | 2200–6500K，步进 100，即时下发 |
| 预设按钮 | 日光 / 白光 / 冷光 / 暖光 / 夜灯 / 阅读 / 关闭 |
| 名称/房间编辑 | 弹窗改「名称」与「房间」（语音按房间识别） |
| 删除 | 二次确认后移除该灯配置 |
| 发现弹窗 | 广播扫描约 3 秒，列出发现的灯（IP/MAC/RSSI），一键添加 |
| 设置弹窗 | WiFi SSID/密码（密码留空=不修改；改后重启生效）、启用语音开关 |
| 自动刷新 | 每 20 秒拉取灯状态 |

> **房间名与语音**：mn6_cn 是拼音 BPE 模型，指令必须用拼音。房间名可填中文
> （内置常用房间中→拼音字典，如"餐厅"→"can ting"），也可直接填拼音如 `can ting`。
> 改房间后**重启**即重建语音指令表。

## 五、串口命令行（WiFi 配置 / 救急）

设备启动时会无条件初始化 WiFi 驱动，并在 UART0（GPIO43/44，即板载 USB 转串口的
COM 口，115200 8N1）拉起一个命令行（提示符 `wiz>`）。**不需要先联网，也不需要
重启**即可完成 WiFi 配置，因此也是配错 SSID/密码后的唯一远程救回手段。

| 命令 | 说明 |
|---|---|
| `wifi status` | 已保存的 SSID、密码是否为空，以及当前 SSID / IP / RSSI / 信道 |
| `wifi scan` | 扫描周边 AP（约 2 秒），按信号从强到弱列出 CH / RSSI / 加密 / SSID |
| `wifi set <ssid> [password]` | 保存到 NVS **并立即连接**（密码留空 = 开放网络） |
| `wifi connect` | 用已保存的配置重连（含 Kconfig 兜底配置） |
| `wifi disconnect` | 断开并停止自动重连（凭据仍保留） |
| `wifi forget` | 清除已保存的 SSID / 密码 |
| `restart` | 重启设备 |
| `help` | 列出命令 |

示例：

```
wiz> wifi scan
发现 6 个 AP（按信号从强到弱）:
  CH   RSSI   AUTH       SSID
  6    -41    WPA2       MyHome
  11   -67    WPA2/WPA3  Neighbor
wiz> wifi set MyHome 12345678
已保存并开始连接 'MyHome'，稍后用 'wifi status' 查看结果
wiz> wifi status
已保存配置: ssid=MyHome  password=***
连接状态  : 已连接
  SSID    : MyHome
  IP      : 192.168.1.123
  RSSI    : -41 dBm
  channel : 6
```

说明：

- 命令输入与日志共用 UART0，启动阶段模型加载的日志会和提示符混在一起，属正常现象；
  敲 `help` 回车即可看到提示符。若用**原生 USB 口**（USB-Serial-JTAG）连接，只能看到
  日志、无法输入命令——请用板载 USB 转串口的 COM 口。
- `wifi set` 写本工程自己的 NVS 命名空间（`store/sys`），重启后依然生效；网页
  「设置」里的 SSID 也会同步更新（密码始终不回显）。
- SSID 最长 31 字节（NVS 里 `ssid[32]` 留了结束符），密码最长 63 字节。
- 断线自动重连：先快速重试 5 次，之后每 15 秒再试一次，路由器重启后能自己恢复。
- 串口命令行等价于物理接触设备，未做口令保护；不需要时可注释掉 `main.c` 里的
  `console_app_start()` 并从 `main/CMakeLists.txt` 移除 `console_app.c`。

## 六、REST API（8 组，供 Web 使用）

| 方法 | 路径 | 功能 |
|---|---|---|
| GET | `/api/lights` | 灯列表 + 实时状态（online/state/dimming/temp/rgb） |
| GET | `/api/discover` | UDP 广播发现 |
| GET | `/api/config` | 灯配置 + 系统配置 |
| GET | `/api/status` | 服务状态（IP/灯数/语音开关） |
| GET | `/api/voice` | 语音开关 + 预设表 |
| POST | `/api/lights/<ip>/on\|off\|toggle\|dimming\|temp\|preset\|color` | 控制单灯 |
| POST | `/api/config/lights/add` | 添加灯 `{ip,name,room,mac}` |
| POST | `/api/config/lights/<ip>` | 更新名称/房间 `{name,room}` |
| POST | `/api/config/lights/<ip>/remove` | 移除灯 |
| POST | `/api/config/sys` | 保存 WiFi / 语音开关 `{ssid,password,voice_enable}` |

## 七、语音指令表（动态生成）

- **全局（无房间）7 条**：打开灯 / 关闭灯 / 关掉灯 / 全部开灯 / 全部关灯 / 把灯调亮 / 把灯调暗。
- **每房间 9 条**（以"客厅"=ke ting 为例）：
  `打开客厅的灯` / `关闭客厅的灯` / `关掉客厅的灯` /
  `客厅的灯变成日光灯` / `客厅的灯变成夜灯` / `客厅的灯调成白光` /
  `调整客厅夜灯模式` / `把客厅的灯调亮` / `把客厅的灯调暗`。
- 识别到指令 → `light_mgr_apply_room(room, action, arg)`，按房间批量执行。
- 预设：日光 5500K/100%、白光 4000K/80%、冷光 6500K/100%、暖光 2700K/100%、
  夜灯 2700K/5%、阅读 4500K/70%、关闭。

## 八、数据链路（音频 → 控制）

```
INMP441 (I2S, 16kHz) → AFE(esp-sr, 单麦"M", ns+vad+wakenet)
  → WakeNet 命中 → 绿灯（进入指令识别，5s 窗口）
  → MultiNet(mn6_cn) detect → 命令 id
  → voice_commands 映射 (room, action, arg)
  → light_mgr（快照 IP）→ wiz_udp（UDP 38899 setPilot）
  → 局域网 WiZ 灯   （红灯反馈）
```

## 九、已知注意事项 / 风险

1. **esp-sr 2.6.0**（registry）适配 IDF 6.0.2，规避老库 ABI 问题。
2. **分区表**已补 `nvs`（0x9000, 24K）。工厂 app 8M + model 7920K。
3. **WiFi 未配置**时灯控制不可用，但串口命令行仍可用：`wifi set <ssid> <password>`
   即可联网，无需重编译或重启。
4. **首次上电无灯**属正常（NVS 空），Web 里"发现设备→添加"即可。
5. **mn6_cn 动态指令表**：指令必须拼音；陌生房间无拼音映射会跳过其语音指令；
   指令总数上限 80 条（`VC_MAX_CMDS`），房间多到上限时截断并日志提示。
6. **语音指令表在启动时构建**：改房间/灯列表后需重启才生效（multinet 与 AFE
   主循环非线程安全，未做热重建）。
7. **单麦无回放**：说话时扬声器若出声会干扰识别（无 AEC）。
8. WiZ 灯收到 `setPilot` 只发不等待回包（快速下发）；在线状态由 `getPilot`
   状态查询给出（离线灯优雅置灰，不阻塞）。
