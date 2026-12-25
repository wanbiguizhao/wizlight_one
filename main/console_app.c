/*
 * console_app.c — 串口命令行（ESP-IDF console REPL）
 *
 * 解决“设备没连上 WiFi 时无法配置 WiFi”的问题：不需要网络、不需要重启，
 * 在串口里直接扫描 / 设置 / 连接 / 断开 WiFi。
 *
 *   wiz> wifi scan                 扫描周边 AP
 *   wiz> wifi set MyHome 12345678  保存到 NVS 并立即连接
 *   wiz> wifi status               查看 SSID / IP / RSSI
 *   wiz> wifi connect              用已保存的凭据重连
 *   wiz> wifi disconnect           断开并停止自动重连
 *   wiz> wifi forget               清除已保存的凭据
 *   wiz> restart                   重启
 *   wiz> help                      命令列表
 *
 * 注意：控制台占用 UART0（GPIO43/44，即板载 USB 转串口的 COM 口），
 * 与 idf.py monitor 使用的是同一个口；日志与命令提示符会混在一起，属正常现象。
 */
#include "console_app.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>

#include "sdkconfig.h"
#include "esp_check.h"
#include "esp_console.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "nvs_store.h"
#include "wifi_app.h"
#include "rec_capture.h"
#include "rec_discovery.h"
#include "rec_upload.h"
#include "lwip/inet.h"
#include "vc_config.h"

#if VC_VOICE_BACKEND_ASR
#include "asr_client.h"
#include "asr_discovery.h"
#endif

static const char *TAG = "CONSOLE";

#define CONSOLE_PROMPT      "wiz> "
#define CONSOLE_STACK_SIZE  5120
#define CONSOLE_MAX_LINE    256
#define SCAN_MAX_APS        20

/* ---------- wifi 子命令 ---------- */
static void wifi_usage(void)
{
    printf("用法:\n"
           "  wifi status                 显示已保存的凭据和当前连接状态\n"
           "  wifi scan                   扫描周边 AP（约 2 秒）\n"
           "  wifi set <ssid> [password]  保存到 NVS 并立即连接（密码留空 = 开放网络）\n"
           "  wifi connect                用已保存的配置重连\n"
           "  wifi disconnect             断开并停止自动重连\n"
           "  wifi forget                 清除已保存的 SSID/密码\n");
}

/* 从 NVS 读取已保存的凭据；为空则回退到 Kconfig 默认值（与开机逻辑一致） */
static bool load_saved_credentials(char *ssid, size_t ssid_size, char *pass, size_t pass_size)
{
    sys_cfg_t sys;
    nvs_sys_load(&sys);

    const char *s = sys.ssid[0] ? sys.ssid : CONFIG_WIFI_SSID;
    const char *p = sys.ssid[0] ? sys.pass : CONFIG_WIFI_PASSWORD;
    if (!s || s[0] == '\0') {
        return false;
    }
    snprintf(ssid, ssid_size, "%s", s);
    snprintf(pass, pass_size, "%s", p ? p : "");
    return true;
}

static int wifi_cmd_status(void)
{
    wifi_app_status_t st;
    wifi_app_get_status(&st);

    sys_cfg_t sys;
    nvs_sys_load(&sys);
    printf("已保存配置: ssid=%.31s  password=%s\n",
           sys.ssid[0] ? sys.ssid : "(未保存)",
           sys.pass[0] ? "***" : "(空)");

    if (!st.connected) {
        printf("连接状态  : 未连接\n");
        return 0;
    }
    printf("连接状态  : 已连接\n"
           "  SSID    : %s\n"
           "  IP      : %s\n"
           "  RSSI    : %d dBm\n"
           "  channel : %u\n",
           st.ssid[0] ? st.ssid : "?",
           st.ip[0] ? st.ip : "?",
           st.rssi,
           (unsigned)st.channel);
    return 0;
}

static int wifi_cmd_scan(void)
{
    wifi_ap_info_t *aps = calloc(SCAN_MAX_APS, sizeof(wifi_ap_info_t));
    if (!aps) {
        printf("内存不足，扫描失败\n");
        return 1;
    }

    printf("扫描中（约 2 秒）...\n");
    int n = wifi_app_scan(aps, SCAN_MAX_APS);
    if (n < 0) {
        printf("扫描失败（可能正在连接，稍后再试）\n");
        free(aps);
        return 1;
    }
    if (n == 0) {
        printf("未发现 AP\n");
        free(aps);
        return 0;
    }

    printf("发现 %d 个 AP（按信号从强到弱）:\n", n);
    printf("  %-4s %-6s %-10s %s\n", "CH", "RSSI", "AUTH", "SSID");
    for (int i = 0; i < n; i++) {
        printf("  %-4u %-6d %-10s %s\n",
               (unsigned)aps[i].channel, aps[i].rssi, aps[i].auth, aps[i].ssid);
    }
    free(aps);
    return 0;
}

static int wifi_cmd_set(int argc, char **argv)
{
    if (argc < 3) {
        printf("用法: wifi set <ssid> [password]\n");
        return 1;
    }
    const char *ssid = argv[2];
    const char *pass = (argc >= 4) ? argv[3] : "";
    size_t slen = strlen(ssid);
    size_t plen = strlen(pass);

    if (slen == 0) {
        printf("SSID 不能为空\n");
        return 1;
    }
    if (slen >= 32) {
        printf("SSID 太长（最多 31 字节）\n");
        return 1;
    }
    if (plen >= 64) {
        printf("密码太长（最多 63 字节）\n");
        return 1;
    }
    if (plen > 0 && plen < 8) {
        printf("提示: WPA/WPA2 密码至少 8 位，当前 %u 位很可能连不上\n", (unsigned)plen);
    }

    /* 1) 持久化（重启后仍然生效） */
    sys_cfg_t sys;
    nvs_sys_load(&sys);
    snprintf(sys.ssid, sizeof(sys.ssid), "%s", ssid);
    snprintf(sys.pass, sizeof(sys.pass), "%s", pass);
    sys.magic = SYS_MAGIC;
    esp_err_t err = nvs_sys_save(&sys);
    if (err != ESP_OK) {
        printf("保存到 NVS 失败: %s\n", esp_err_to_name(err));
        return 1;
    }

    /* 2) 立即连接（不重启） */
    err = wifi_app_connect(ssid, pass);
    if (err != ESP_OK) {
        printf("启动连接失败: %s\n", esp_err_to_name(err));
        return 1;
    }
    printf("已保存并开始连接 '%s'，稍后用 'wifi status' 查看结果\n", ssid);
    return 0;
}

static int wifi_cmd_connect(void)
{
    char ssid[32] = { 0 };
    char pass[64] = { 0 };

    if (!load_saved_credentials(ssid, sizeof(ssid), pass, sizeof(pass))) {
        printf("没有已保存的 WiFi 配置，请先: wifi set <ssid> [password]\n");
        return 1;
    }
    esp_err_t err = wifi_app_connect(ssid, pass);
    if (err != ESP_OK) {
        printf("连接 '%s' 失败: %s\n", ssid, esp_err_to_name(err));
        return 1;
    }
    printf("正在连接 '%s' ...\n", ssid);
    return 0;
}

static int wifi_cmd_disconnect(void)
{
    esp_err_t err = wifi_app_disconnect();
    if (err != ESP_OK) {
        printf("断开失败: %s\n", esp_err_to_name(err));
        return 1;
    }
    printf("已断开，自动重连已停止（'wifi connect' 可重新连接）\n");
    return 0;
}

static int wifi_cmd_forget(void)
{
    sys_cfg_t sys;
    nvs_sys_load(&sys);
    memset(sys.ssid, 0, sizeof(sys.ssid));
    memset(sys.pass, 0, sizeof(sys.pass));
    sys.magic = SYS_MAGIC;

    esp_err_t err = nvs_sys_save(&sys);
    if (err != ESP_OK) {
        printf("清除失败: %s\n", esp_err_to_name(err));
        return 1;
    }
    wifi_app_disconnect();
    printf("已清除保存的 WiFi 凭据\n");
    if (CONFIG_WIFI_SSID[0] != '\0') {
        printf("注意: 重启后会回退到 Kconfig 默认 SSID \"%s\"\n", CONFIG_WIFI_SSID);
    }
    return 0;
}

static int wifi_cmd(int argc, char **argv)
{
    if (argc < 2) {
        wifi_usage();
        return 1;
    }
    const char *sub = argv[1];

    if (strcmp(sub, "status") == 0)     return wifi_cmd_status();
    if (strcmp(sub, "scan") == 0)       return wifi_cmd_scan();
    if (strcmp(sub, "set") == 0)        return wifi_cmd_set(argc, argv);
    if (strcmp(sub, "connect") == 0)    return wifi_cmd_connect();
    if (strcmp(sub, "disconnect") == 0) return wifi_cmd_disconnect();
    if (strcmp(sub, "forget") == 0)     return wifi_cmd_forget();

    printf("未知子命令 '%s'\n", sub);
    wifi_usage();
    return 1;
}

/* ---------- rec 子命令（录音上传数据采集链路） ---------- */
static void rec_usage(void)
{
    printf("用法:\n"
           "  rec status                  录音开关/策略/服务器/上传统计\n"
           "  rec on | off                开/关录音上传（写 NVS，立即生效）\n"
           "  rec policy all|recognized   采集策略：全部唤醒段 / 仅识别成功段\n"
           "  rec server [ip [port]]      查看/手动设置采集服务器（省略 port=8390）\n"
           "  rec discover                立即广播重新发现服务器（阻塞数秒）\n");
}

static int rec_cmd_status(void)
{
    rec_cfg_t rc;           rec_capture_get_cfg(&rc);
    rec_capture_stats_t cs; rec_capture_get_stats(&cs);
    rec_upload_stats_t us;  rec_upload_get_stats(&us);
    rec_server_t srv;       rec_discovery_get(&srv);

    printf("录音上传: %s  策略: %s\n", rc.enable ? "开" : "关",
           rc.policy == REC_POLICY_ALL ? "all（含失败/误唤醒段）" : "recognized（仅识别成功）");
    if (srv.valid) {
        struct in_addr a = { .s_addr = srv.ip };
        printf("服务器  : %s:%u  %s\n", inet_ntoa(a), (unsigned)srv.port,
               srv.online ? "在线" : "离线/未校验");
    } else {
        printf("服务器  : 未发现（rec discover 或 rec server <ip> 设置）\n");
    }
    printf("收段    : captured=%u submitted=%u dropped_short=%u dropped_policy=%u alloc_fail=%u\n",
           (unsigned)cs.captured, (unsigned)cs.submitted,
           (unsigned)cs.dropped_short, (unsigned)cs.dropped_policy, (unsigned)cs.alloc_fail);
    printf("上传    : queued=%u uploaded=%u failed=%u dropped=%u rejected=%u\n",
           (unsigned)rec_upload_queued(), (unsigned)us.uploaded,
           (unsigned)us.failed, (unsigned)us.dropped, (unsigned)us.rejected);
    if (us.last_err[0]) printf("最近错误: %s\n", us.last_err);
    return 0;
}

static int rec_cmd(int argc, char **argv)
{
    if (argc < 2) { rec_usage(); return 1; }
    const char *sub = argv[1];

    if (strcmp(sub, "status") == 0) return rec_cmd_status();
    if (strcmp(sub, "on") == 0)  { rec_capture_set_enable(true);  printf("录音上传已开启\n"); return 0; }
    if (strcmp(sub, "off") == 0) { rec_capture_set_enable(false); printf("录音上传已关闭\n"); return 0; }
    if (strcmp(sub, "policy") == 0) {
        if (argc < 3) { rec_usage(); return 1; }
        if (strcmp(argv[2], "all") == 0)             rec_capture_set_policy(REC_POLICY_ALL);
        else if (strcmp(argv[2], "recognized") == 0) rec_capture_set_policy(REC_POLICY_RECOGNIZED);
        else { printf("未知策略 '%s'（all|recognized）\n", argv[2]); return 1; }
        printf("策略已设为 %s\n", argv[2]);
        return 0;
    }
    if (strcmp(sub, "server") == 0) {
        if (argc < 3) {
            rec_server_t srv; rec_discovery_get(&srv);
            if (srv.valid) {
                struct in_addr a = { .s_addr = srv.ip };
                printf("当前服务器: %s:%u（%s）\n", inet_ntoa(a), (unsigned)srv.port,
                       srv.online ? "在线" : "离线/未校验");
            } else {
                printf("尚未配置服务器；rec server <ip> [port] 或 rec discover\n");
            }
            return 0;
        }
        uint32_t ip = 0;
        if (inet_aton(argv[2], (struct in_addr *)&ip) == 0 || ip == 0) {
            printf("非法 IP '%s'\n", argv[2]);
            return 1;
        }
        int port = (argc >= 4) ? atoi(argv[3]) : REC_HTTP_PORT_DEFAULT;
        if (port <= 0 || port > 65535) { printf("非法端口 '%s'\n", argv[3]); return 1; }
        rec_discovery_set(ip, (uint16_t)port);
        printf("已设置服务器 %s:%d（下次上传前自动健康检查）\n", argv[2], port);
        return 0;
    }
    if (strcmp(sub, "discover") == 0) {
        if (!wifi_app_is_connected()) { printf("WiFi 未连接，先 wifi connect\n"); return 1; }
        printf("广播发现中（最多约 4 秒）...\n");
        rec_server_t srv;
        if (rec_discovery_resolve(&srv, true)) {
            struct in_addr a = { .s_addr = srv.ip };
            printf("发现服务器: %s:%u\n", inet_ntoa(a), (unsigned)srv.port);
            return 0;
        }
        printf("未发现服务器：确认 server.py 已运行、防火墙已放行、无 AP 隔离\n");
        return 1;
    }
    printf("未知子命令 '%s'\n", sub);
    rec_usage();
    return 1;
}

#if VC_VOICE_BACKEND_ASR
/* ---------- asr 子命令（局域网 ASR 主机链路） ---------- */
static void asr_usage(void)
{
    printf("用法:\n"
           "  asr status                  ASR 主机地址/在线状态/识别统计\n"
           "  asr server [ip [port]]      查看/手动设置 ASR 主机（省略 port=8391）\n"
           "  asr discover                立即广播重新发现 ASR 主机（阻塞数秒）\n");
}

static int asr_cmd_status(void)
{
    asr_client_stats_t st; asr_client_get_stats(&st);
    asr_server_t srv;      asr_client_get_host(&srv);

    if (srv.valid) {
        struct in_addr a = { .s_addr = srv.ip };
        printf("ASR 主机: %s:%u  %s\n", inet_ntoa(a), (unsigned)srv.port,
               srv.online ? "在线" : "离线/未校验");
    } else {
        printf("ASR 主机: 未发现（asr discover 或 asr server <ip> 设置）\n");
    }
    printf("识别: submitted=%u recognized=%u failed=%u rejected=%u\n",
           (unsigned)st.submitted, (unsigned)st.recognized,
           (unsigned)st.failed, (unsigned)st.rejected);
    if (st.last_err[0]) printf("最近错误: %s\n", st.last_err);
    return 0;
}

static int asr_cmd(int argc, char **argv)
{
    if (argc < 2) { asr_usage(); return 1; }
    const char *sub = argv[1];

    if (strcmp(sub, "status") == 0) return asr_cmd_status();
    if (strcmp(sub, "server") == 0) {
        if (argc < 3) {
            asr_server_t srv; asr_client_get_host(&srv);
            if (srv.valid) {
                struct in_addr a = { .s_addr = srv.ip };
                printf("当前 ASR 主机: %s:%u（%s）\n", inet_ntoa(a), (unsigned)srv.port,
                       srv.online ? "在线" : "离线/未校验");
            } else {
                printf("尚未配置主机；asr server <ip> [port] 或 asr discover\n");
            }
            return 0;
        }
        uint32_t ip = 0;
        if (inet_aton(argv[2], (struct in_addr *)&ip) == 0 || ip == 0) {
            printf("非法 IP '%s'\n", argv[2]); return 1;
        }
        int port = (argc >= 4) ? atoi(argv[3]) : ASR_HTTP_PORT_DEFAULT;
        if (port <= 0 || port > 65535) { printf("非法端口 '%s'\n", argv[3]); return 1; }
        asr_discovery_set(ip, (uint16_t)port);
        printf("已设置 ASR 主机 %s:%d（下次识别前自动健康检查）\n", argv[2], port);
        return 0;
    }
    if (strcmp(sub, "discover") == 0) {
        if (!wifi_app_is_connected()) { printf("WiFi 未连接，先 wifi connect\n"); return 1; }
        printf("广播发现中（最多约 4 秒）...\n");
        asr_server_t srv;
        if (asr_discovery_resolve(&srv, true)) {
            struct in_addr a = { .s_addr = srv.ip };
            printf("发现 ASR 主机: %s:%u\n", inet_ntoa(a), (unsigned)srv.port);
            return 0;
        }
        printf("未发现主机：确认 asr_server 已运行、防火墙已放行、无 AP 隔离\n");
        return 1;
    }
    printf("未知子命令 '%s'\n", sub);
    asr_usage();
    return 1;
}
#endif

/* ---------- restart ---------- */
static int restart_cmd(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    printf("设备重启中...\n");
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
    return 0;   /* 不会走到这里 */
}

/* ---------- 启动 ---------- */
esp_err_t console_app_start(void)
{
    static const esp_console_cmd_t cmds[] = {
        {
            .command = "wifi",
            .help    = "WiFi 配置与诊断：status / scan / set / connect / disconnect / forget",
            .hint    = "status | scan | set <ssid> [password] | connect | disconnect | forget",
            .func    = &wifi_cmd,
        },
        {
            .command = "rec",
            .help    = "录音上传：status / on / off / policy / server / discover",
            .hint    = "status | on | off | policy all|recognized | server [ip [port]] | discover",
            .func    = &rec_cmd,
        },
#if VC_VOICE_BACKEND_ASR
        {
            .command = "asr",
            .help    = "局域网 ASR 主机：status / server / discover",
            .hint    = "status | server [ip [port]] | discover",
            .func    = &asr_cmd,
        },
#endif
        {
            .command = "restart",
            .help    = "重启设备（WiFi 凭据已保存在 NVS，不会丢失）",
            .hint    = NULL,
            .func    = &restart_cmd,
        },
    };

    esp_console_repl_t *repl = NULL;
    esp_console_repl_config_t repl_cfg = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    repl_cfg.prompt          = CONSOLE_PROMPT;
    repl_cfg.task_stack_size = CONSOLE_STACK_SIZE;
    repl_cfg.max_cmdline_length = CONSOLE_MAX_LINE;

    esp_console_dev_uart_config_t uart_cfg = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_console_new_repl_uart(&uart_cfg, &repl_cfg, &repl),
                        TAG, "console repl init fail");

    ESP_RETURN_ON_ERROR(esp_console_register_help_command(), TAG, "register help fail");

    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        ESP_RETURN_ON_ERROR(esp_console_cmd_register(&cmds[i]), TAG,
                            "register '%s' fail", cmds[i].command);
    }

    ESP_RETURN_ON_ERROR(esp_console_start_repl(repl), TAG, "console start fail");
    ESP_LOGI(TAG, "serial console ready (UART0 115200): type 'help'");
    return ESP_OK;
}
