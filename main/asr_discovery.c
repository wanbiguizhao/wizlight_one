/*
 * asr_discovery.c — 局域网 ASR 主机发现实现（UDP 广播探测 + NVS 缓存 + 健康检查）
 *
 * socket 模式与 rec_discovery.c / wiz_udp.c 一致：每次操作独立建 socket，
 * 避免多任务并发互踩。状态读写用 portMUX 短临界区；网络阻塞操作一律在临界区外。
 */
#include "asr_discovery.h"

#include <string.h>
#include <stdio.h>
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_app_desc.h"
#include "esp_http_client.h"
#include "freertos/FreeRTOS.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "nvs.h"
#include "cJSON.h"

static const char *TAG = "ASR_DISC";

#define NS        "store"
#define KEY_SRV   "asrsrv"
#define SRV_MAGIC 0x41535256   /* "ASRV" */

typedef struct {
    uint32_t magic;
    uint32_t ip;
    uint16_t port;
    uint8_t  _pad[2];
} srv_blob_t;

static asr_server_t   s_srv;
static portMUX_TYPE   s_lock = portMUX_INITIALIZER_UNLOCKED;

/* ---------- 状态存取 ---------- */

static void srv_snapshot(asr_server_t *out)
{
    portENTER_CRITICAL(&s_lock);
    *out = s_srv;
    portEXIT_CRITICAL(&s_lock);
}

static void srv_store(uint32_t ip, uint16_t port, bool online, bool persist)
{
    portENTER_CRITICAL(&s_lock);
    s_srv.ip     = ip;
    s_srv.port   = port;
    s_srv.valid  = (ip != 0);
    s_srv.online = online;
    portEXIT_CRITICAL(&s_lock);

    if (persist) {
        srv_blob_t b = { .magic = SRV_MAGIC, .ip = ip, .port = port };
        nvs_handle_t h;
        if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
            if (nvs_set_blob(h, KEY_SRV, &b, sizeof(b)) == ESP_OK) nvs_commit(h);
            nvs_close(h);
        }
    }
}

void asr_discovery_init(void)
{
    memset(&s_srv, 0, sizeof(s_srv));
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        srv_blob_t b;
        size_t len = sizeof(b);
        if (nvs_get_blob(h, KEY_SRV, &b, &len) == ESP_OK &&
            len == sizeof(b) && b.magic == SRV_MAGIC && b.ip != 0) {
            s_srv.ip    = b.ip;
            s_srv.port  = b.port ? b.port : ASR_HTTP_PORT_DEFAULT;
            s_srv.valid = true;
        }
        nvs_close(h);
    }
    if (s_srv.valid) {
        struct in_addr a = { .s_addr = s_srv.ip };
        ESP_LOGI(TAG, "cached ASR host %s:%u (will health-check before use)",
                 inet_ntoa(a), (unsigned)s_srv.port);
    }
}

void asr_discovery_set(uint32_t ip, uint16_t port)
{
    srv_store(ip, port ? port : ASR_HTTP_PORT_DEFAULT, false, true);
    struct in_addr a = { .s_addr = ip };
    ESP_LOGI(TAG, "ASR host set manually: %s:%u", inet_ntoa(a), (unsigned)port);
}

void asr_discovery_get(asr_server_t *out) { if (out) srv_snapshot(out); }

void asr_discovery_mark_online(bool ok)
{
    portENTER_CRITICAL(&s_lock);
    s_srv.online = ok;
    portEXIT_CRITICAL(&s_lock);
}

/* ---------- 健康检查 ---------- */

static bool health_check(uint32_t ip, uint16_t port)
{
    struct in_addr a = { .s_addr = ip };
    char url[64];
    snprintf(url, sizeof(url), "http://%s:%u/api/v1/asr/health", inet_ntoa(a), (unsigned)port);

    esp_http_client_config_t cfg = {
        .url               = url,
        .method            = HTTP_METHOD_GET,
        .timeout_ms        = 1500,
        .buffer_size       = 512,
        .buffer_size_tx    = 512,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return false;

    bool ok = false;
    if (esp_http_client_open(c, 0) == ESP_OK) {
        int len = esp_http_client_fetch_headers(c);
        int st  = esp_http_client_get_status_code(c);
        if (st == 200) {
            char body[256];
            int n = esp_http_client_read(c, body, sizeof(body) - 1);
            if (n < 0) n = 0;
            body[n] = 0;
            (void)len;
            /* 必须是我们协议的服务器，防缓存地址被别的 HTTP 服务占用 */
            ok = (strstr(body, "wizasr") != NULL);
        }
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return ok;
}

/* ---------- UDP 广播探测 ---------- */

static bool broadcast_probe(asr_server_t *out)
{
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char macstr[13];
    snprintf(macstr, sizeof(macstr), "%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    const esp_app_desc_t *app = esp_app_get_description();

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "proto", "wizasr");
    cJSON_AddNumberToObject(root, "ver", ASR_PROTO_VER);
    cJSON_AddStringToObject(root, "type", "discover");
    cJSON_AddStringToObject(root, "mac", macstr);
    cJSON_AddStringToObject(root, "fw", app ? app->version : "?");
    char *probe = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!probe) return false;

    const int waits_ms[3] = { 500, 1000, 2000 };   /* 收包窗口逐次放宽 */
    bool found = false;

    for (int attempt = 0; attempt < 3 && !found; attempt++) {
        int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (fd < 0) break;
        int on = 1;
        setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
        struct timeval tv = { waits_ms[attempt] / 1000,
                              (waits_ms[attempt] % 1000) * 1000 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        struct sockaddr_in dst;
        memset(&dst, 0, sizeof(dst));
        dst.sin_family      = AF_INET;
        dst.sin_port        = htons(ASR_DISC_UDP_PORT);
        dst.sin_addr.s_addr = INADDR_BROADCAST;
        sendto(fd, probe, strlen(probe), 0, (struct sockaddr *)&dst, sizeof(dst));

        char buf[512];
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        int n = recvfrom(fd, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from, &flen);
        close(fd);
        if (n <= 0) {
            ESP_LOGW(TAG, "discover attempt %d/3: no offer", attempt + 1);
            continue;
        }
        buf[n] = 0;

        cJSON *r = cJSON_Parse(buf);
        if (!r) continue;
        cJSON *proto = cJSON_GetObjectItemCaseSensitive(r, "proto");
        cJSON *ver   = cJSON_GetObjectItemCaseSensitive(r, "ver");
        cJSON *type  = cJSON_GetObjectItemCaseSensitive(r, "type");
        if (cJSON_IsString(proto) && strcmp(proto->valuestring, "wizasr") == 0 &&
            cJSON_IsNumber(ver) && ver->valueint == ASR_PROTO_VER &&
            cJSON_IsString(type) && strcmp(type->valuestring, "offer") == 0) {
            int port = ASR_HTTP_PORT_DEFAULT;
            cJSON *p = cJSON_GetObjectItemCaseSensitive(r, "http_port");
            if (cJSON_IsNumber(p) && p->valueint > 0 && p->valueint <= 65535)
                port = p->valueint;
            out->ip    = from.sin_addr.s_addr;   /* 以回包源地址为准 */
            out->port  = (uint16_t)port;
            out->valid = true;
            found = true;
        }
        cJSON_Delete(r);
    }
    cJSON_free(probe);

    if (found) {
        struct in_addr a = { .s_addr = out->ip };
        ESP_LOGI(TAG, "ASR host discovered: %s:%u", inet_ntoa(a), (unsigned)out->port);
    }
    return found;
}

/* ---------- 对外解析入口 ---------- */

bool asr_discovery_resolve(asr_server_t *out, bool force)
{
    if (!out) return false;
    asr_server_t cur;
    srv_snapshot(&cur);

    if (!force && cur.valid && health_check(cur.ip, cur.port)) {
        asr_discovery_mark_online(true);
        *out = cur;
        out->online = true;
        return true;
    }

    asr_server_t found = { 0 };
    if (broadcast_probe(&found)) {
        srv_store(found.ip, found.port, true, true);
        *out = found;
        out->online = true;
        return true;
    }
    asr_discovery_mark_online(false);
    return false;
}
