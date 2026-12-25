/*
 * asr_client.c — 局域网 ASR 主机识别客户端实现
 *
 * 传输：HTTP/1.1 multipart/form-data（meta=JSON，audio=WAV），单播 TCP。
 * 一句一请求，同步等待 JSON；不引入会话队列/回调，失败由主循环决定是否重试。
 */
#include "asr_client.h"

#include <string.h>
#include <stdio.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_mac.h"
#include "esp_app_desc.h"
#include "esp_http_client.h"
#include "esp_rom_crc.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "lwip/inet.h"
#include "cJSON.h"
#include "wifi_app.h"

static const char *TAG = "ASR_CLI";

#define BOUNDARY     "----WizAsrBoundary7MA4YWxk"
#define HTTP_TIMEOUT_MS 5000
#define WAV_HDR_LEN  44
#define WRITE_CHUNK  4096

static asr_client_stats_t s_stats;
static portMUX_TYPE       s_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t           s_seq  = 0;

/* ---------- 统计 ---------- */

static void stat_err(const char *msg)
{
    portENTER_CRITICAL(&s_lock);
    snprintf(s_stats.last_err, sizeof(s_stats.last_err), "%s", msg);
    portEXIT_CRITICAL(&s_lock);
}

void asr_client_get_stats(asr_client_stats_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_lock);
    *out = s_stats;
    portEXIT_CRITICAL(&s_lock);
}

void asr_client_get_host(asr_server_t *out) { asr_discovery_get(out); }

void asr_client_init(void) { asr_discovery_init(); }

/* ---------- 动作字符串 -> light_mgr 枚举（与主机协议 action 字段对齐） ---------- */

static bool map_action(const char *s, light_action_t *act, int *arg)
{
    if (!s) return false;
    if (strcmp(s, "on") == 0)        { *act = LIGHT_ACT_ON;       *arg = 0; return true; }
    if (strcmp(s, "off") == 0)       { *act = LIGHT_ACT_OFF;      *arg = 0; return true; }
    if (strcmp(s, "dim_up") == 0)    { *act = LIGHT_ACT_DIM_UP;   *arg = 0; return true; }
    if (strcmp(s, "dim_down") == 0)   { *act = LIGHT_ACT_DIM_DOWN; *arg = 0; return true; }
    if (strcmp(s, "preset") == 0)    { *act = LIGHT_ACT_PRESET;    return true; }
    return false;
}

/* ---------- meta JSON ---------- */

static char *build_meta(const light_cfg_t *lights, int count, uint32_t pcm_bytes,
                        uint32_t crc, int ms)
{
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char macstr[13];
    snprintf(macstr, sizeof(macstr), "%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    const esp_app_desc_t *app = esp_app_get_description();

    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;
    cJSON_AddStringToObject(root, "proto", "wizasr");
    cJSON_AddNumberToObject(root, "ver", ASR_PROTO_VER);
    cJSON_AddStringToObject(root, "req_id", macstr);   /* seq 由调用方无会话要求，暂用 mac 占位 */
    cJSON *dev = cJSON_AddObjectToObject(root, "device");
    cJSON_AddStringToObject(dev, "mac", macstr);
    cJSON_AddStringToObject(dev, "fw", app ? app->version : "?");

    cJSON *au = cJSON_AddObjectToObject(root, "audio");
    cJSON_AddNumberToObject(au, "sr", 16000);
    cJSON_AddNumberToObject(au, "bits", 16);
    cJSON_AddNumberToObject(au, "ch", 1);
    cJSON_AddNumberToObject(au, "ms", ms);
    cJSON_AddNumberToObject(au, "bytes", (double)pcm_bytes);
    cJSON_AddNumberToObject(au, "crc32", (double)crc);

    /* 本机已配置房间名去重上送：主机按此匹配槽位，未配置的房间不会误命中 */
    cJSON *rooms = cJSON_AddArrayToObject(root, "rooms");
    for (int i = 0; i < count; i++) {
        const char *r = lights[i].room;
        if (!r || !r[0]) continue;
        bool dup = false;
        cJSON *it = NULL;
        cJSON_ArrayForEach(it, rooms) {
            if (cJSON_IsString(it) && strcmp(it->valuestring, r) == 0) { dup = true; break; }
        }
        if (!dup) cJSON_AddItemToArray(rooms, cJSON_CreateString(r));
    }

    return cJSON_PrintUnformatted(root);
}

/* ---------- WAV 封装 ---------- */

static void wav_header(uint8_t *p, uint32_t pcm_bytes)
{
    uint32_t sr = 16000, byte_rate = sr * 2, riff = 36 + pcm_bytes;
    uint16_t fmt = 1, ch = 1, bits = 16, align = 2;
    memcpy(p, "RIFF", 4);            memcpy(p + 4,  &riff, 4);
    memcpy(p + 8, "WAVEfmt ", 8);
    uint32_t fmt_len = 16;           memcpy(p + 16, &fmt_len, 4);
    memcpy(p + 20, &fmt, 2);         memcpy(p + 22, &ch, 2);
    memcpy(p + 24, &sr, 4);          memcpy(p + 28, &byte_rate, 4);
    memcpy(p + 32, &align, 2);       memcpy(p + 34, &bits, 2);
    memcpy(p + 36, "data", 4);        memcpy(p + 40, &pcm_bytes, 4);
}

/* ---------- 响应解析 ---------- */

static esp_err_t parse_response(const char *body, asr_result_t *out)
{
    cJSON *r = cJSON_Parse(body);
    if (!r) { stat_err("bad resp json"); return ESP_ERR_INVALID_RESPONSE; }

    cJSON *ok = cJSON_GetObjectItemCaseSensitive(r, "ok");
    if (cJSON_IsBool(ok) && !cJSON_IsTrue(ok)) {
        cJSON *m = cJSON_GetObjectItemCaseSensitive(r, "msg");
        stat_err(cJSON_IsString(m) ? m->valuestring : "server rejected");
        cJSON_Delete(r);
        return ESP_ERR_INVALID_STATE;
    }

    memset(out, 0, sizeof(*out));
    cJSON *rec = cJSON_GetObjectItemCaseSensitive(r, "recognized");
    out->recognized = cJSON_IsBool(rec) && cJSON_IsTrue(rec);

    cJSON *txt = cJSON_GetObjectItemCaseSensitive(r, "text");
    if (cJSON_IsString(txt)) snprintf(out->text, sizeof(out->text), "%.63s", txt->valuestring);

    cJSON *room = cJSON_GetObjectItemCaseSensitive(r, "room");
    if (cJSON_IsString(room)) snprintf(out->room, sizeof(out->room), "%.23s", room->valuestring);

    cJSON *act = cJSON_GetObjectItemCaseSensitive(r, "action");
    cJSON *arg = cJSON_GetObjectItemCaseSensitive(r, "arg");
    int arg_v = cJSON_IsNumber(arg) ? arg->valueint : 0;
    if (!map_action(cJSON_IsString(act) ? act->valuestring : "", &out->act, &arg_v)) {
        /* 主机返回未知动作：按无效指令处理，不当作下发失败 */
        out->recognized = false;
        snprintf(out->text, sizeof(out->text), "bad action");
        cJSON_Delete(r);
        return ESP_ERR_INVALID_STATE;
    }
    out->arg = arg_v;

    cJSON *conf = cJSON_GetObjectItemCaseSensitive(r, "confidence");
    out->confidence = cJSON_IsNumber(conf) ? (float)conf->valuedouble : 0.0f;

    cJSON_Delete(r);
    return ESP_OK;
}

/* ---------- 一次 POST ---------- */

esp_err_t asr_client_recognize(const int16_t *pcm, int n_samples,
                               const light_cfg_t *lights, int count,
                               asr_result_t *out)
{
    if (!pcm || n_samples <= 0 || !out) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    if (!wifi_app_is_connected()) { stat_err("wifi down"); return ESP_ERR_INVALID_STATE; }

    asr_server_t srv;
    if (!asr_discovery_resolve(&srv, false)) {
        stat_err("no ASR host");
        ESP_LOGW(TAG, "ASR host unreachable");
        return ESP_ERR_NOT_FOUND;
    }

    uint32_t pcm_bytes = (uint32_t)n_samples * sizeof(int16_t);
    uint32_t crc = esp_rom_crc32_le(0, (const uint8_t *)pcm, pcm_bytes);
    int ms = n_samples / (16000 / 1000);

    char *meta = build_meta(lights, count, pcm_bytes, crc, ms);
    if (!meta) { stat_err("meta alloc fail"); return ESP_ERR_NO_MEM; }

    /* WAV 头 + PCM 整句放 PSRAM（最长 5.76s ≈ 184KB） */
    uint8_t *wav = heap_caps_malloc(WAV_HDR_LEN + pcm_bytes,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!wav) { cJSON_free(meta); stat_err("no PSRAM wav buf"); return ESP_ERR_NO_MEM; }
    wav_header(wav, pcm_bytes);
    memcpy(wav + WAV_HDR_LEN, pcm, pcm_bytes);

    struct in_addr a = { .s_addr = srv.ip };
    char url[64];
    snprintf(url, sizeof(url), "http://%s:%u/api/v1/asr/recognize",
             inet_ntoa(a), (unsigned)srv.port);

    char pre[1280];
    int pre_len = snprintf(pre, sizeof(pre),
        "--" BOUNDARY "\r\n"
        "Content-Disposition: form-data; name=\"meta\"\r\n"
        "Content-Type: application/json\r\n\r\n"
        "%s\r\n"
        "--" BOUNDARY "\r\n"
        "Content-Disposition: form-data; name=\"audio\"; filename=\"asr.wav\"\r\n"
        "Content-Type: audio/wav\r\n\r\n",
        meta);
    const char *post = "\r\n--" BOUNDARY "--\r\n";
    size_t total = (size_t)pre_len + WAV_HDR_LEN + pcm_bytes + strlen(post);

    esp_http_client_config_t cfg = {
        .url            = url,
        .method         = HTTP_METHOD_POST,
        .timeout_ms     = HTTP_TIMEOUT_MS,
        .buffer_size    = 1024,
        .buffer_size_tx = 1024,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) { heap_caps_free(wav); cJSON_free(meta); stat_err("http init fail"); return ESP_ERR_NO_MEM; }
    esp_http_client_set_header(c, "Content-Type", "multipart/form-data; boundary=" BOUNDARY);

    esp_err_t rc = ESP_FAIL;
    esp_http_client_open(c, (int)total);
    if (esp_http_client_write(c, pre, pre_len) < 0) { stat_err("write meta fail"); goto out; }
    {
        const uint8_t *p = wav;
        size_t left = WAV_HDR_LEN + pcm_bytes;
        while (left > 0) {
            int n = left > WRITE_CHUNK ? WRITE_CHUNK : (int)left;
            if (esp_http_client_write(c, (const char *)p, n) < 0) {
                stat_err("write wav fail"); goto out;
            }
            p += n; left -= n;
        }
    }
    if (esp_http_client_write(c, post, (int)strlen(post)) < 0) { stat_err("write tail fail"); goto out; }

    esp_http_client_fetch_headers(c);
    int st = esp_http_client_get_status_code(c);
    {
        char body[384];
        int n = esp_http_client_read(c, body, sizeof(body) - 1);
        if (n < 0) n = 0;
        body[n] = 0;

        if (st == 200) {
            rc = parse_response(body, out);
            if (rc == ESP_OK) {
                asr_discovery_mark_online(true);
                portENTER_CRITICAL(&s_lock);
                s_stats.submitted++;
                if (out->recognized) {
                    s_stats.recognized++;
                    s_stats.last_ok_ms = (uint32_t)(esp_timer_get_time() / 1000);
                    s_stats.last_err[0] = 0;
                } else {
                    s_stats.rejected++;
                }
                portEXIT_CRITICAL(&s_lock);
            } else {
                portENTER_CRITICAL(&s_lock);
                s_stats.submitted++; s_stats.rejected++;
                portEXIT_CRITICAL(&s_lock);
            }
        } else if (st >= 400 && st < 500) {
            char msg[48]; snprintf(msg, sizeof(msg), "server %d", st);
            stat_err(msg);
            portENTER_CRITICAL(&s_lock);
            s_stats.submitted++; s_stats.rejected++;
            portEXIT_CRITICAL(&s_lock);
            rc = ESP_ERR_INVALID_STATE;
        } else {
            char msg[48]; snprintf(msg, sizeof(msg), "server %d", st);
            stat_err(msg);
            asr_discovery_mark_online(false);
            portENTER_CRITICAL(&s_lock);
            s_stats.submitted++; s_stats.failed++;
            portEXIT_CRITICAL(&s_lock);
            rc = ESP_FAIL;
        }
    }
out:
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    heap_caps_free(wav);
    cJSON_free(meta);
    s_seq++;
    return rc;
}
