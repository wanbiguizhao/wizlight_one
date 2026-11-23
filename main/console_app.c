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
