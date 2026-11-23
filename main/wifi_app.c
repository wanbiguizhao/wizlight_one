/*
 * wifi_app.c — WiFi STA 连接管理
 *   - 驱动 / 事件 / STA 常驻初始化：没有凭据也能用串口命令 scan / connect
 *   - wifi_app_connect() 运行时切换 SSID/密码，立即生效（凭据持久化由调用方负责）
 *   - 断线重连：先快速重试 WIFI_MAX_RETRY 次，之后每 15s 重试一次（不再永久放弃）
 *   - 连上/断开都会同步更新 WIFI_CONNECTED 位与本机 IP 缓存
 */
#include "wifi_app.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "esp_check.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

static const char *TAG = "WIFI";

#define WIFI_CONNECTED_BIT   BIT0
#define WIFI_MAX_RETRY       5
#define WIFI_RETRY_PERIOD_MS 15000

static EventGroupHandle_t s_events  = NULL;
static esp_netif_t       *s_sta     = NULL;
static esp_timer_handle_t s_retry_timer = NULL;
static int                s_retry   = 0;
static bool               s_started = false;
static bool               s_auto_reconnect = false;  /* 有凭据且希望保持连接 */
static bool               s_manual_stop    = false;  /* 用户执行了 wifi disconnect */
static char               s_ip_str[16] = "";

/* ---------- 重连定时器：快速重试失败后，周期性再试 ---------- */
static void retry_timer_cb(void *arg)
{
    if (s_auto_reconnect && !s_manual_stop) {
        ESP_LOGI(TAG, "periodic reconnect attempt");
        esp_wifi_connect();
    }
}

static void stop_retry_timer(void)
{
    if (s_retry_timer && esp_timer_is_active(s_retry_timer)) {
        esp_timer_stop(s_retry_timer);
    }
}

/* ---------- 事件处理 ---------- */
static void event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_auto_reconnect && !s_manual_stop) {
            esp_wifi_connect();
        } else {
            ESP_LOGI(TAG, "STA started; waiting for credentials "
                          "(serial console: wifi set <ssid> <password>)");
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *ev = (wifi_event_sta_disconnected_t *)data;

        /* 先把状态置为离线，避免上层继续把指令/查询发向不可达的灯 */
        if (s_events) {
            xEventGroupClearBits(s_events, WIFI_CONNECTED_BIT);
        }
        s_ip_str[0] = '\0';
        ESP_LOGW(TAG, "disconnected (reason=%d)", ev ? ev->reason : -1);

        if (!s_auto_reconnect || s_manual_stop) {
            return;
        }
        if (s_retry < WIFI_MAX_RETRY) {
            s_retry++;
            ESP_LOGW(TAG, "reconnect %d/%d...", s_retry, WIFI_MAX_RETRY);
            esp_wifi_connect();
        } else if (s_retry_timer && !esp_timer_is_active(s_retry_timer)) {
            ESP_LOGW(TAG, "reconnect failed %d times; retrying every %d s",
                     WIFI_MAX_RETRY, WIFI_RETRY_PERIOD_MS / 1000);
            esp_timer_start_once(s_retry_timer, (uint64_t)WIFI_RETRY_PERIOD_MS * 1000);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        esp_netif_ip_info_t ip;
        if (s_sta && esp_netif_get_ip_info(s_sta, &ip) == ESP_OK) {
            snprintf(s_ip_str, sizeof(s_ip_str), IPSTR, IP2STR(&ip.ip));
            ESP_LOGI(TAG, "connected, IP=%s", s_ip_str);
        }
        s_retry = 0;
        stop_retry_timer();
        if (s_events) {
            xEventGroupSetBits(s_events, WIFI_CONNECTED_BIT);
        }
    }
}

/* ---------- 网络协议栈 ---------- */
esp_err_t net_stack_init(void)
{
    ESP_ERROR_CHECK(esp_netif_init());             /* 启动 lwIP TCP/IP 任务 */
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_sta = esp_netif_create_default_wifi_sta();
    return ESP_OK;
}

esp_err_t wifi_app_init(void)
{
    if (s_started) {
        return ESP_OK;
    }
    if (!s_sta) {
        s_sta = esp_netif_create_default_wifi_sta();   /* 允许不调用 net_stack_init 直接初始化 */
        if (!s_sta) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (!s_events) {
        s_events = xEventGroupCreate();
        if (!s_events) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (!s_retry_timer) {
        const esp_timer_create_args_t targs = {
            .callback = retry_timer_cb,
            .arg      = NULL,
            .name     = "wifi_retry",
        };
        ESP_RETURN_ON_ERROR(esp_timer_create(&targs, &s_retry_timer), TAG, "timer create fail");
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&cfg), TAG, "esp_wifi_init fail");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL),
                        TAG, "register WIFI_EVENT fail");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, NULL),
                        TAG, "register IP_EVENT fail");
    /* 凭据由本工程自己的 NVS 命名空间保存，驱动侧不再重复落盘 */
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "set storage fail");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "set mode fail");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "esp_wifi_start fail");

    s_started = true;
    ESP_LOGI(TAG, "WiFi STA driver ready");
    return ESP_OK;
}

esp_err_t wifi_app_connect(const char *ssid, const char *pass)
{
    if (!s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!ssid || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    wifi_config_t wc = { 0 };
    size_t slen = strlen(ssid);
    size_t plen = pass ? strlen(pass) : 0;
    if (slen >= sizeof(wc.sta.ssid) || plen >= sizeof(wc.sta.password)) {
        return ESP_ERR_INVALID_ARG;
    }
    memcpy(wc.sta.ssid, ssid, slen);
    if (plen) {
        memcpy(wc.sta.password, pass, plen);
    }
    /* 不额外限制加密方式：由 AP 决定，开放 / WPA / WPA2 / WPA3 都能连 */
    wc.sta.threshold.authmode = WIFI_AUTH_OPEN;

    /* 切换配置期间先关掉自动重连，避免旧 SSID 的断线事件触发一次多余重连 */
    s_auto_reconnect = false;
    s_manual_stop    = false;
    stop_retry_timer();
    esp_wifi_disconnect();          /* 未连接时返回错误，忽略即可 */
    s_retry = 0;
    xEventGroupClearBits(s_events, WIFI_CONNECTED_BIT);
    s_ip_str[0] = '\0';

    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &wc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set config fail: %s", esp_err_to_name(err));
        return err;
    }

    s_auto_reconnect = true;
    err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "connect to '%s' fail: %s", ssid, esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "connecting to '%s'...", ssid);
    return ESP_OK;
}

esp_err_t wifi_app_disconnect(void)
{
    if (!s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    s_manual_stop    = true;
    s_auto_reconnect = false;
    stop_retry_timer();

    esp_err_t err = esp_wifi_disconnect();
    if (err == ESP_ERR_WIFI_NOT_CONNECT) {
        err = ESP_OK;
    }
    if (s_events) {
        xEventGroupClearBits(s_events, WIFI_CONNECTED_BIT);
    }
    s_ip_str[0] = '\0';
    ESP_LOGI(TAG, "disconnected by user (auto-reconnect off)");
    return err;
}

bool wifi_app_is_connected(void)
{
    return s_events && (xEventGroupGetBits(s_events) & WIFI_CONNECTED_BIT) != 0;
}

const char *wifi_app_ip_str(void)
{
    return s_ip_str;
}

/* ---------- 状态 / 扫描 ---------- */
static const char *auth_mode_str(wifi_auth_mode_t mode)
{
    switch (mode) {
    case WIFI_AUTH_OPEN:            return "OPEN";
    case WIFI_AUTH_WEP:             return "WEP";
    case WIFI_AUTH_WPA_PSK:         return "WPA";
    case WIFI_AUTH_WPA2_PSK:        return "WPA2";
    case WIFI_AUTH_WPA_WPA2_PSK:    return "WPA/WPA2";
    case WIFI_AUTH_WPA3_PSK:        return "WPA3";
    case WIFI_AUTH_WPA2_WPA3_PSK:   return "WPA2/WPA3";
    case WIFI_AUTH_WAPI_PSK:        return "WAPI";
    case WIFI_AUTH_OWE:             return "OWE";
    default:                        return "?";
    }
}

void wifi_app_get_status(wifi_app_status_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->connected = wifi_app_is_connected();
    snprintf(out->ip, sizeof(out->ip), "%s", s_ip_str);

    wifi_ap_record_t ap;
    if (out->connected && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        memcpy(out->ssid, ap.ssid, sizeof(out->ssid) - 1);
        out->ssid[sizeof(out->ssid) - 1] = '\0';
        out->rssi    = ap.rssi;
        out->channel = ap.primary;
    }
}

int wifi_app_scan(wifi_ap_info_t *out, int max)
{
    if (!s_started || !out || max <= 0) {
        return -1;
    }

    wifi_scan_config_t sc = { 0 };   /* 全信道、全 SSID */
    ESP_LOGI(TAG, "scanning...");
    esp_err_t err = esp_wifi_scan_start(&sc, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "scan start fail: %s", esp_err_to_name(err));
        return -1;
    }

    uint16_t num = 0;
    if (esp_wifi_scan_get_ap_num(&num) != ESP_OK || num == 0) {
        return 0;
    }
    if (num > (uint16_t)max) {
        num = (uint16_t)max;
    }

    wifi_ap_record_t *recs = calloc(num, sizeof(wifi_ap_record_t));
    if (!recs) {
        return -1;
    }
    uint16_t got = num;
    err = esp_wifi_scan_get_ap_records(&got, recs);   /* 该 API 会释放驱动内的整张表 */
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "scan get records fail: %s", esp_err_to_name(err));
        free(recs);
        return -1;
    }
    for (uint16_t i = 0; i < got; i++) {
        memset(&out[i], 0, sizeof(out[i]));
        memcpy(out[i].ssid, recs[i].ssid, sizeof(out[i].ssid) - 1);
        out[i].ssid[sizeof(out[i].ssid) - 1] = '\0';
        out[i].rssi    = recs[i].rssi;
        out[i].channel = recs[i].primary;
        snprintf(out[i].auth, sizeof(out[i].auth), "%s", auth_mode_str(recs[i].authmode));
    }
    free(recs);
    ESP_LOGI(TAG, "scan found %u AP(s)", (unsigned)got);
    return got;
}
