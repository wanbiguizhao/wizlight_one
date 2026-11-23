#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define WIFI_SSID_MAX 33   /* 32 字节 SSID + NUL */
#define WIFI_PASS_MAX 64

/* 当前连接状态（供串口命令 / Web 查询） */
typedef struct {
    bool    connected;
    char    ssid[WIFI_SSID_MAX];
    char    ip[16];
    int8_t  rssi;
    uint8_t channel;
} wifi_app_status_t;

/* 扫描到的一个 AP */
typedef struct {
    char    ssid[WIFI_SSID_MAX];
    int8_t  rssi;
    uint8_t channel;
    char    auth[16];      /* "WPA2" / "WPA2/WPA3" / "OPEN" ... */
} wifi_ap_info_t;

/* 初始化网络协议栈（esp_netif + lwIP tcpip 任务 + 默认 STA netif）。
 * 必须无条件调用一次（即使不配 WiFi），否则 HTTP/UDP 建 socket 会断言
 * "Invalid mbox"。与 WiFi 连接解耦。 */
esp_err_t net_stack_init(void);

/* 初始化 WiFi 驱动 / 事件 / STA 并启动。不携带凭据，可无条件调用：
 * 即使没有 SSID，也要让串口命令能 scan/connect。 */
esp_err_t wifi_app_init(void);

/* 运行时设置并连接 WiFi（立即生效，不重启）。
 * 凭据的持久化由调用方负责（见 nvs_sys_save）。 */
esp_err_t wifi_app_connect(const char *ssid, const char *pass);

/* 断开并停止自动重连（凭据仍保留在 NVS，可用 wifi_app_connect 重连）。 */
esp_err_t wifi_app_disconnect(void);

/* 是否已拿到 IP（可进行 UDP 控灯），断开后立即变 false */
bool wifi_app_is_connected(void);

/* 本机 IP 字符串（"192.168.1.100"），未连接返回空串 */
const char *wifi_app_ip_str(void);

/* 查询连接状态（SSID/IP/RSSI/信道） */
void wifi_app_get_status(wifi_app_status_t *out);

/* 阻塞扫描周边 AP，按信号强度排序。
 * 返回 AP 数量；0 = 没扫到；-1 = 失败。结果写入 out（最多 max 个）。 */
int wifi_app_scan(wifi_ap_info_t *out, int max);
