/*
 * http_server.c — esp_http_server
 *   内嵌 Web 控制台（GET /）+ REST API（参考说明书 §4.8，8 组）
 *   GET  /api/lights /api/discover /api/config /api/status /api/voice
 *   POST /api/lights/<ip>/<action>  控制单灯
 *   POST /api/config/lights/<tail>  add | <ip> | <ip>/remove
 *   POST /api/config/sys            保存 WiFi / 语音开关
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_http_server.h"
#include "cJSON.h"
#include "lwip/inet.h"
#include "light_mgr.h"
#include "wiz_udp.h"
#include "nvs_store.h"
#include "wifi_app.h"
#include "http_server.h"
#include "rec_capture.h"
#include "rec_discovery.h"
#include "rec_upload.h"
#include "vc_config.h"
#if VC_VOICE_BACKEND_ASR
#include "asr_client.h"
#include "asr_discovery.h"
#endif

static const char *TAG = "HTTP";

/* 内嵌 index.html（CMake EMBED_FILES 生成 _binary_index_html_*） */
extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[]   asm("_binary_index_html_end");

static sys_cfg_t s_sys;

/* 从 NVS 重新读取系统配置：串口命令行（wifi set / wifi forget）可能在运行时
 * 改过 WiFi 凭据，若继续用 boot 时的副本，网页保存设置会把串口配置覆盖掉。 */
static void sys_reload(void)
{
    nvs_sys_load(&s_sys);
}

/* ---------- 小工具 ---------- */
static void send_json(httpd_req_t *req, int status, const char *body)
{
    httpd_resp_set_status(req, status == 200 ? "200 OK" : "400 Bad Request");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, body ? body : "{}");
}

static void send_err(httpd_req_t *req, const char *msg)
{
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, msg);
}

static void ip_to_str(uint32_t ip, char *out, int n)
{
    /* ip 来自 inet_addr()/sin_addr.s_addr，是 lwIP 网络字节序；
     * 在小端主机上整型为字节翻转值(如 192.168.1.243 -> 0xF301A8C0)。
     * 因此必须按小端(低字节在前)解码：先取低字节为第一个八位组。 */
    snprintf(out, n, "%u.%u.%u.%u",
             (unsigned int)(ip & 0xFF),
             (unsigned int)((ip >> 8) & 0xFF),
             (unsigned int)((ip >> 16) & 0xFF),
             (unsigned int)((ip >> 24) & 0xFF));
}

static char *read_body(httpd_req_t *req)
{
    int len = req->content_len;
    if (len <= 0 || len > 1024) return NULL;
    char *buf = malloc(len + 1);
    if (!buf) return NULL;
    int r = httpd_req_recv(req, buf, len);
    if (r <= 0) { free(buf); return NULL; }
    buf[r] = '\0';
    return buf;
}

/* 解析灯 IP 字符串为网络字节序；非法返回 false */
static bool parse_ip(const char *s, uint32_t *out)
{
    uint32_t ip = inet_addr(s);
    if (ip == (uint32_t)INADDR_NONE) return false;
    *out = ip;
    return true;
}

/* ---------- GET /（Web 控制台） ---------- */
static esp_err_t get_index(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, (const char *)index_html_start, index_html_end - index_html_start);
    return ESP_OK;
}

/* ---------- GET /api/lights ---------- */
static esp_err_t get_lights(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *arr  = cJSON_AddArrayToObject(root, "lights");
    bool wifi = wifi_app_is_connected();
    int n = light_mgr_count();

    for (int i = 0; i < n; i++) {
        const light_cfg_t *c = light_mgr_get(i);
        cJSON *o = cJSON_CreateObject();
        char ip[16];
        ip_to_str(c->ip, ip, sizeof(ip));
        cJSON_AddStringToObject(o, "ip", ip);
        cJSON_AddStringToObject(o, "name", c->name);
        cJSON_AddStringToObject(o, "room", c->room);

        wiz_status_t st;
        bool online = false;
        if (wifi && wiz_get_pilot(c->ip, &st) && st.online) online = true;
        cJSON_AddBoolToObject(o, "online", online);
        if (online) {
            cJSON_AddBoolToObject(o, "state", st.state);
            cJSON_AddNumberToObject(o, "dimming", st.dimming);
            cJSON_AddNumberToObject(o, "temp", st.temp);
            cJSON_AddNumberToObject(o, "rssi", st.rssi);
            cJSON *rgb = cJSON_CreateArray();
            cJSON_AddItemToArray(rgb, cJSON_CreateNumber(st.rgb[0]));
            cJSON_AddItemToArray(rgb, cJSON_CreateNumber(st.rgb[1]));
            cJSON_AddItemToArray(rgb, cJSON_CreateNumber(st.rgb[2]));
            cJSON_AddItemToObject(o, "rgb", rgb);
        } else {
            cJSON_AddBoolToObject(o, "state", false);
            cJSON_AddNumberToObject(o, "dimming", 0);
            cJSON_AddNumberToObject(o, "temp", 0);
        }
        cJSON_AddItemToArray(arr, o);
    }

    char *s = cJSON_PrintUnformatted(root);
    send_json(req, 200, s ? s : "{}");
    if (s) cJSON_free(s);
    cJSON_Delete(root);
    return ESP_OK;
}

/* ---------- GET /api/discover ---------- */
static esp_err_t get_discover(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *arr  = cJSON_AddArrayToObject(root, "lights");

    wiz_found_t f[MAX_LIGHTS];
    int n = wifi_app_is_connected() ? wiz_discover(f, MAX_LIGHTS, 3000) : 0;
    for (int i = 0; i < n; i++) {
        cJSON *o = cJSON_CreateObject();
        char ip[16];
        ip_to_str(f[i].ip, ip, sizeof(ip));
        cJSON_AddStringToObject(o, "ip", ip);
        cJSON_AddStringToObject(o, "mac", f[i].mac);
        cJSON_AddStringToObject(o, "name", f[i].name);
        cJSON_AddNumberToObject(o, "rssi", f[i].rssi);
        cJSON_AddBoolToObject(o, "added", light_mgr_find(f[i].ip) >= 0);
        cJSON_AddItemToArray(arr, o);
    }

    char *s = cJSON_PrintUnformatted(root);
    send_json(req, 200, s ? s : "{}");
    if (s) cJSON_free(s);
    cJSON_Delete(root);
    return ESP_OK;
}

/* ---------- GET /api/config ---------- */
static esp_err_t get_config(httpd_req_t *req)
{
    sys_reload();
    cJSON *root = cJSON_CreateObject();
    cJSON *arr  = cJSON_AddArrayToObject(root, "lights");
    int n = light_mgr_count();
    for (int i = 0; i < n; i++) {
        const light_cfg_t *c = light_mgr_get(i);
        cJSON *o = cJSON_CreateObject();
        char ip[16];
        ip_to_str(c->ip, ip, sizeof(ip));
        cJSON_AddStringToObject(o, "ip", ip);
        cJSON_AddStringToObject(o, "name", c->name);
        cJSON_AddStringToObject(o, "room", c->room);
        cJSON_AddItemToArray(arr, o);
    }
    cJSON *sys = cJSON_CreateObject();
    cJSON_AddStringToObject(sys, "ssid", s_sys.ssid);
    cJSON_AddBoolToObject(sys, "voice_enable", s_sys.voice_enable);
    cJSON_AddItemToObject(root, "sys", sys);

    char *s = cJSON_PrintUnformatted(root);
    send_json(req, 200, s ? s : "{}");
    if (s) cJSON_free(s);
    cJSON_Delete(root);
    return ESP_OK;
}

/* ---------- GET /api/status ---------- */
static esp_err_t get_status(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "ip", wifi_app_ip_str());
    cJSON_AddNumberToObject(root, "light_num", light_mgr_count());
    cJSON_AddBoolToObject(root, "voice_enable", s_sys.voice_enable);

    /* 录音上传链路状态（数据采集，见 docs/voice-upload-requirements.md FR-7） */
    rec_cfg_t rc;           rec_capture_get_cfg(&rc);
    rec_capture_stats_t cs; rec_capture_get_stats(&cs);
    rec_upload_stats_t us;  rec_upload_get_stats(&us);
    rec_server_t srv;       rec_discovery_get(&srv);
    cJSON *rec = cJSON_AddObjectToObject(root, "rec");
    cJSON_AddBoolToObject(rec, "enable", rc.enable);
    cJSON_AddStringToObject(rec, "policy",
                            rc.policy == REC_POLICY_ALL ? "all" : "recognized");
    cJSON_AddNumberToObject(rec, "captured", cs.captured);
    cJSON_AddNumberToObject(rec, "submitted", cs.submitted);
    cJSON_AddNumberToObject(rec, "dropped_short", cs.dropped_short);
    cJSON_AddNumberToObject(rec, "dropped_policy", cs.dropped_policy);
    cJSON_AddNumberToObject(rec, "queued", rec_upload_queued());
    cJSON_AddNumberToObject(rec, "uploaded", us.uploaded);
    cJSON_AddNumberToObject(rec, "failed", us.failed);
    cJSON_AddNumberToObject(rec, "dropped", us.dropped);
    cJSON_AddNumberToObject(rec, "rejected", us.rejected);
    cJSON_AddStringToObject(rec, "last_err", us.last_err);
    cJSON *rs = cJSON_AddObjectToObject(rec, "server");
    struct in_addr ra = { .s_addr = srv.ip };
    cJSON_AddStringToObject(rs, "ip", srv.valid ? inet_ntoa(ra) : "");
    cJSON_AddNumberToObject(rs, "port", srv.port);
    cJSON_AddBoolToObject(rs, "valid", srv.valid);
    cJSON_AddBoolToObject(rs, "online", srv.online);

#if VC_VOICE_BACKEND_ASR
    /* 局域网 ASR 主机链路状态 */
    asr_client_stats_t ast; asr_client_get_stats(&ast);
    asr_server_t       asrv; asr_client_get_host(&asrv);
    cJSON *asr = cJSON_AddObjectToObject(root, "asr");
    cJSON_AddNumberToObject(asr, "submitted", ast.submitted);
    cJSON_AddNumberToObject(asr, "recognized", ast.recognized);
    cJSON_AddNumberToObject(asr, "failed", ast.failed);
    cJSON_AddNumberToObject(asr, "rejected", ast.rejected);
    cJSON_AddStringToObject(asr, "last_err", ast.last_err);
    cJSON *asrh = cJSON_AddObjectToObject(asr, "server");
    struct in_addr aa = { .s_addr = asrv.ip };
    cJSON_AddStringToObject(asrh, "ip", asrv.valid ? inet_ntoa(aa) : "");
    cJSON_AddNumberToObject(asrh, "port", asrv.port);
    cJSON_AddBoolToObject(asrh, "valid", asrv.valid);
    cJSON_AddBoolToObject(asrh, "online", asrv.online);
#endif

    char *s = cJSON_PrintUnformatted(root);
    send_json(req, 200, s ? s : "{}");
    if (s) cJSON_free(s);
    cJSON_Delete(root);
    return ESP_OK;
}

/* ---------- GET /api/voice ---------- */
static esp_err_t get_voice(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "voice_enable", s_sys.voice_enable);
    cJSON *presets = cJSON_AddArrayToObject(root, "presets");
    for (int i = 0; i < light_preset_count(); i++) {
        const light_preset_t *p = light_preset_at(i);
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "key", p->key);
        cJSON_AddStringToObject(o, "name", p->name);
        cJSON_AddNumberToObject(o, "temp", p->temp);
        cJSON_AddNumberToObject(o, "dim", p->dim);
        cJSON_AddItemToArray(presets, o);
    }

    char *s = cJSON_PrintUnformatted(root);
    send_json(req, 200, s ? s : "{}");
    if (s) cJSON_free(s);
    cJSON_Delete(root);
    return ESP_OK;
}

/* ---------- POST /api/lights/<ip>/<action> ---------- */
static esp_err_t control_light(httpd_req_t *req)
{
    const char *base  = "/api/lights/";
    const char *tail  = req->uri + strlen(base);
    const char *slash = strchr(tail, '/');
    if (!slash) return send_err(req, "{\"ok\":false,\"msg\":\"bad path\"}"), ESP_OK;

    int iplen = (int)(slash - tail);
    if (iplen <= 0 || iplen >= 16) return send_err(req, "{\"ok\":false,\"msg\":\"bad ip\"}"), ESP_OK;
    char ipstr[16];
    memcpy(ipstr, tail, iplen);
    ipstr[iplen] = '\0';
    const char *action = slash + 1;

    uint32_t ip;
    if (!parse_ip(ipstr, &ip)) return send_err(req, "{\"ok\":false,\"msg\":\"bad ip\"}"), ESP_OK;

    light_action_t act;
    int arg = 0;
    uint8_t rgb[3] = { 0, 0, 0 };

    if      (strcmp(action, "on") == 0)       act = LIGHT_ACT_ON;
    else if (strcmp(action, "off") == 0)      act = LIGHT_ACT_OFF;
    else if (strcmp(action, "toggle") == 0)   act = LIGHT_ACT_TOGGLE;
    else if (strcmp(action, "dim_up") == 0)   act = LIGHT_ACT_DIM_UP;
    else if (strcmp(action, "dim_down") == 0) act = LIGHT_ACT_DIM_DOWN;
    else if (strcmp(action, "dimming") == 0 || strcmp(action, "temp") == 0 ||
             strcmp(action, "preset") == 0 || strcmp(action, "color") == 0) {
        char *body = read_body(req);
        if (!body) return send_err(req, "{\"ok\":false,\"msg\":\"no body\"}"), ESP_OK;
        cJSON *b = cJSON_Parse(body);
        free(body);
        if (!b) return send_err(req, "{\"ok\":false,\"msg\":\"bad json\"}"), ESP_OK;

        if (strcmp(action, "dimming") == 0) {
            cJSON *v = cJSON_GetObjectItemCaseSensitive(b, "value");
            act = LIGHT_ACT_DIM;
            arg = (v && cJSON_IsNumber(v)) ? v->valueint : 50;
        } else if (strcmp(action, "temp") == 0) {
            cJSON *v = cJSON_GetObjectItemCaseSensitive(b, "value");
            act = LIGHT_ACT_TEMP;
            arg = (v && cJSON_IsNumber(v)) ? v->valueint : 4000;
        } else if (strcmp(action, "preset") == 0) {
            cJSON *v = cJSON_GetObjectItemCaseSensitive(b, "key");
            const light_preset_t *p = (v && cJSON_IsString(v)) ? light_preset_by_key(v->valuestring) : NULL;
            if (!p) { cJSON_Delete(b); return send_err(req, "{\"ok\":false,\"msg\":\"bad preset\"}"), ESP_OK; }
            act = LIGHT_ACT_PRESET;
            arg = (int)(p - light_preset_at(0));   /* 指针差即预设索引 */
        } else { /* color */
            cJSON *r = cJSON_GetObjectItemCaseSensitive(b, "r");
            cJSON *g = cJSON_GetObjectItemCaseSensitive(b, "g");
            cJSON *bl = cJSON_GetObjectItemCaseSensitive(b, "b");
            rgb[0] = (r && cJSON_IsNumber(r)) ? (uint8_t)r->valueint : 255;
            rgb[1] = (g && cJSON_IsNumber(g)) ? (uint8_t)g->valueint : 255;
            rgb[2] = (bl && cJSON_IsNumber(bl)) ? (uint8_t)bl->valueint : 255;
            act = LIGHT_ACT_COLOR;
        }
        cJSON_Delete(b);
    } else {
        return send_err(req, "{\"ok\":false,\"msg\":\"unknown action\"}"), ESP_OK;
    }

    esp_err_t e = light_mgr_apply_one(ip, act, arg, rgb);
    if (e == ESP_ERR_NOT_FOUND) return send_err(req, "{\"ok\":false,\"msg\":\"no such light\"}"), ESP_OK;
    send_json(req, 200, "{\"ok\":true}");
    return ESP_OK;
}

/* ---------- POST /api/config/lights/<tail> ---------- */
static esp_err_t config_light(httpd_req_t *req)
{
    const char *base = "/api/config/lights/";
    const char *tail = req->uri + strlen(base);

    if (strcmp(tail, "add") == 0) {
        char *body = read_body(req);
        if (!body) return send_err(req, "{\"ok\":false,\"msg\":\"no body\"}"), ESP_OK;
        cJSON *b = cJSON_Parse(body);
        free(body);
        if (!b) return send_err(req, "{\"ok\":false,\"msg\":\"bad json\"}"), ESP_OK;
        cJSON *ipj = cJSON_GetObjectItemCaseSensitive(b, "ip");
        if (!ipj || !cJSON_IsString(ipj)) { cJSON_Delete(b); return send_err(req, "{\"ok\":false,\"msg\":\"need ip\"}"), ESP_OK; }

        light_cfg_t cfg;
        memset(&cfg, 0, sizeof(cfg));
        if (!parse_ip(ipj->valuestring, &cfg.ip)) { cJSON_Delete(b); return send_err(req, "{\"ok\":false,\"msg\":\"bad ip\"}"), ESP_OK; }

        cJSON *nm = cJSON_GetObjectItemCaseSensitive(b, "name");
        cJSON *rm = cJSON_GetObjectItemCaseSensitive(b, "room");
        if (nm && cJSON_IsString(nm)) strncpy(cfg.name, nm->valuestring, LIGHT_NAME_MAX - 1);
        if (rm && cJSON_IsString(rm)) strncpy(cfg.room, rm->valuestring, LIGHT_ROOM_MAX - 1);
        cJSON *mc = cJSON_GetObjectItemCaseSensitive(b, "mac");
        if (mc && cJSON_IsString(mc)) {
            int mlen = strlen(mc->valuestring);
            for (int i = 0; i < 6 && i * 2 < mlen; i++) {
                unsigned int byte;
                if (sscanf(mc->valuestring + i * 2, "%2x", &byte) == 1) cfg.mac[i] = (uint8_t)byte;
            }
        }
        cJSON_Delete(b);

        esp_err_t e = light_mgr_add(&cfg);
        if (e == ESP_ERR_NO_MEM) return send_err(req, "{\"ok\":false,\"msg\":\"list full\"}"), ESP_OK;
        send_json(req, 200, "{\"ok\":true}");
        return ESP_OK;
    }

    /* tail: "<ip>" 或 "<ip>/remove" */
    char ipstr[16];
    const char *slash = strchr(tail, '/');
    int iplen = slash ? (int)(slash - tail) : (int)strlen(tail);
    if (iplen <= 0 || iplen >= 16) return send_err(req, "{\"ok\":false,\"msg\":\"bad ip\"}"), ESP_OK;
    memcpy(ipstr, tail, iplen);
    ipstr[iplen] = '\0';
    uint32_t ip;
    if (!parse_ip(ipstr, &ip)) return send_err(req, "{\"ok\":false,\"msg\":\"bad ip\"}"), ESP_OK;

    if (slash && strcmp(slash, "/remove") == 0) {
        light_mgr_remove(ip);
        send_json(req, 200, "{\"ok\":true}");
        return ESP_OK;
    }

    char *body = read_body(req);
    if (!body) return send_err(req, "{\"ok\":false,\"msg\":\"no body\"}"), ESP_OK;
    cJSON *b = cJSON_Parse(body);
    free(body);
    if (!b) return send_err(req, "{\"ok\":false,\"msg\":\"bad json\"}"), ESP_OK;
    cJSON *nm = cJSON_GetObjectItemCaseSensitive(b, "name");
    cJSON *rm = cJSON_GetObjectItemCaseSensitive(b, "room");
    esp_err_t e = light_mgr_update(ip,
                                   (nm && cJSON_IsString(nm)) ? nm->valuestring : NULL,
                                   (rm && cJSON_IsString(rm)) ? rm->valuestring : NULL);
    cJSON_Delete(b);
    if (e == ESP_ERR_NOT_FOUND) return send_err(req, "{\"ok\":false,\"msg\":\"no such light\"}"), ESP_OK;
    send_json(req, 200, "{\"ok\":true}");
    return ESP_OK;
}

/* ---------- POST /api/config/sys ---------- */
static esp_err_t config_sys(httpd_req_t *req)
{
    char *body = read_body(req);
    if (!body) return send_err(req, "{\"ok\":false,\"msg\":\"no body\"}"), ESP_OK;
    cJSON *b = cJSON_Parse(body);
    free(body);
    if (!b) return send_err(req, "{\"ok\":false,\"msg\":\"bad json\"}"), ESP_OK;

    sys_reload();   /* 以 NVS 最新值为基准，避免覆盖串口刚设置的凭据 */

    bool changed = false;
    cJSON *ssid = cJSON_GetObjectItemCaseSensitive(b, "ssid");
    if (ssid && cJSON_IsString(ssid) && strcmp(ssid->valuestring, s_sys.ssid) != 0) {
        strncpy(s_sys.ssid, ssid->valuestring, sizeof(s_sys.ssid) - 1);
        s_sys.ssid[sizeof(s_sys.ssid) - 1] = '\0';
        changed = true;
    }
    cJSON *pass = cJSON_GetObjectItemCaseSensitive(b, "password");
    /* 空密码 = “不修改”：网页设置框不回填密码，若把空串当真会把已保存的密码清空，
     * 设备重启后连不上路由器且没有网络入口。改密码/切开放网络请用串口 wifi set。 */
    if (pass && cJSON_IsString(pass) && pass->valuestring[0] != '\0' &&
        strcmp(pass->valuestring, s_sys.pass) != 0) {
        strncpy(s_sys.pass, pass->valuestring, sizeof(s_sys.pass) - 1);
        s_sys.pass[sizeof(s_sys.pass) - 1] = '\0';
        changed = true;
    }
    cJSON *voice = cJSON_GetObjectItemCaseSensitive(b, "voice_enable");
    if (voice && cJSON_IsBool(voice) && cJSON_IsTrue(voice) != s_sys.voice_enable) {
        s_sys.voice_enable = cJSON_IsTrue(voice);
        changed = true;
    }
    cJSON_Delete(b);

    s_sys.magic = SYS_MAGIC;
    esp_err_t e = nvs_sys_save(&s_sys);
    if (e != ESP_OK) return send_err(req, "{\"ok\":false,\"msg\":\"save fail\"}"), ESP_OK;

    send_json(req, 200, "{\"ok\":true,\"reboot\":true}");
    if (changed) {
        ESP_LOGI(TAG, "config changed, rebooting in 500ms...");
        vTaskDelay(500 / portTICK_PERIOD_MS);
        esp_restart();
    }
    return ESP_OK;
}

/* ---------- 启动 ---------- */
esp_err_t http_server_start(void)
{
    /* 加载系统配置供 /api/voice、/api/config 使用 */
    nvs_sys_load(&s_sys);

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size       = 8192;
    cfg.max_uri_handlers = 16;
    cfg.uri_match_fn     = httpd_uri_match_wildcard;  /* 启用 `*` 通配，否则 /api/  * 只做精确匹配 */

    static const httpd_uri_t uris[] = {
        { .uri = "/",                     .method = HTTP_GET,  .handler = get_index,     .user_ctx = NULL },
        { .uri = "/api/lights",           .method = HTTP_GET,  .handler = get_lights,    .user_ctx = NULL },
        { .uri = "/api/discover",         .method = HTTP_GET,  .handler = get_discover,  .user_ctx = NULL },
        { .uri = "/api/config",           .method = HTTP_GET,  .handler = get_config,    .user_ctx = NULL },
        { .uri = "/api/status",           .method = HTTP_GET,  .handler = get_status,    .user_ctx = NULL },
        { .uri = "/api/voice",            .method = HTTP_GET,  .handler = get_voice,     .user_ctx = NULL },
        { .uri = "/api/lights/*",         .method = HTTP_POST, .handler = control_light, .user_ctx = NULL },
        { .uri = "/api/config/lights/*",  .method = HTTP_POST, .handler = config_light,  .user_ctx = NULL },
        { .uri = "/api/config/sys",       .method = HTTP_POST, .handler = config_sys,    .user_ctx = NULL },
    };

    httpd_handle_t server = NULL;
    if (httpd_start(&server, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed");
        return ESP_FAIL;
    }
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        if (httpd_register_uri_handler(server, &uris[i]) != ESP_OK) {
            ESP_LOGE(TAG, "register uri %s failed", uris[i].uri);
        }
    }
    ESP_LOGI(TAG, "HTTP server started");
    return ESP_OK;
}
