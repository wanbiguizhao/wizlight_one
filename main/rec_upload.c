/*
 * rec_upload.c — 录音上传实现
 *
 * 传输：HTTP/1.1 multipart/form-data（meta=JSON，audio=WAV），单播 TCP。
 * 幂等：clip_id 由设备生成，服务器按 id 去重；409（重复）按成功处理。
 * 完整性：meta.audio.crc32 = PCM 数据的 IEEE CRC32（不含 WAV 头），
 *         用 ROM 函数 esp_rom_crc32_le，服务器 zlib.crc32 可直接核对。
 * 任务：core 0 / prio 2 / 6KB 栈；CRC 与 JSON 组装都在本任务做，
 *       不占音频主循环时间。
 */
#include "rec_upload.h"
#include "rec_discovery.h"

#include <string.h>
#include <stdio.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_mac.h"
#include "esp_app_desc.h"
#include "esp_http_client.h"
#include "esp_rom_crc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "lwip/inet.h"
#include "cJSON.h"
#include "wifi_app.h"

static const char *TAG = "REC_UP";

#define BOUNDARY "----WizRecBoundary7MA4YWxk"
#define UPLOAD_TASK_STACK 6144
#define UPLOAD_TASK_PRIO  2
#define HTTP_TIMEOUT_MS   5000
#define RETRY_BACKOFF_MS  { 1000, 2000, 4000 }
#define OFFLINE_WAIT_MS   30000
#define WRITE_CHUNK       4096

static QueueHandle_t      s_queue = NULL;
static rec_upload_stats_t s_stats;
static portMUX_TYPE       s_lock = portMUX_INITIALIZER_UNLOCKED;

/* ---------- 统计 ---------- */

static void stat_err(const char *msg)
{
    portENTER_CRITICAL(&s_lock);
    snprintf(s_stats.last_err, sizeof(s_stats.last_err), "%s", msg);
    portEXIT_CRITICAL(&s_lock);
}

void rec_upload_get_stats(rec_upload_stats_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_lock);
    *out = s_stats;
    portEXIT_CRITICAL(&s_lock);
}

uint32_t rec_upload_queued(void)
{
    return s_queue ? (uint32_t)uxQueueMessagesWaiting(s_queue) : 0;
}

/* ---------- 入队（音频任务调用，O(1)） ---------- */

void rec_upload_sink(rec_clip_t *clip)
{
    if (!clip) return;
    if (!s_queue) {                            /* 上传未启动：直接丢弃释放 */
        rec_clip_free(clip);
        return;
    }
    if (uxQueueSpacesAvailable(s_queue) == 0) {
        rec_clip_t *old = NULL;
        if (xQueueReceive(s_queue, &old, 0) == pdTRUE && old) {
            ESP_LOGW(TAG, "queue full, drop oldest %s", old->clip_id);
            rec_clip_free(old);
            portENTER_CRITICAL(&s_lock);
            s_stats.dropped++;
            portEXIT_CRITICAL(&s_lock);
        }
    }
    if (xQueueSend(s_queue, &clip, 0) != pdTRUE) {
        rec_clip_free(clip);                   /* 理论不可达：刚腾过位 */
    }
}

/* ---------- meta JSON ---------- */

static char *build_meta(const rec_clip_t *clip, uint32_t crc)
{
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char macstr[13];
    snprintf(macstr, sizeof(macstr), "%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    const esp_app_desc_t *app = esp_app_get_description();
    const rec_label_t *l = &clip->label;

    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;
    cJSON_AddStringToObject(root, "proto", "wizrec");
    cJSON_AddNumberToObject(root, "ver", REC_PROTO_VER);
    cJSON_AddStringToObject(root, "clip_id", clip->clip_id);
    cJSON_AddStringToObject(root, "backend", clip->backend);
    cJSON_AddStringToObject(root, "trigger", clip->trigger);

    cJSON *dev = cJSON_AddObjectToObject(root, "device");
    cJSON_AddStringToObject(dev, "mac", macstr);
    cJSON_AddStringToObject(dev, "fw", app ? app->version : "?");

    cJSON *au = cJSON_AddObjectToObject(root, "audio");
    cJSON_AddNumberToObject(au, "sr", REC_SAMPLE_RATE);
    cJSON_AddNumberToObject(au, "bits", 16);
    cJSON_AddNumberToObject(au, "ch", 1);
    cJSON_AddNumberToObject(au, "ms", clip->dur_ms);
    cJSON_AddNumberToObject(au, "bytes", (double)(clip->bytes - 44));
    cJSON_AddNumberToObject(au, "crc32", (double)crc);
    cJSON_AddStringToObject(au, "src",
                            strcmp(clip->backend, "ncnn") == 0 ? "i2s" : "afe");
    cJSON_AddBoolToObject(au, "truncated", clip->truncated);

    cJSON *tm = cJSON_AddObjectToObject(root, "time");
    cJSON_AddNumberToObject(tm, "dev_ms", clip->dev_ms);

    cJSON *pl = cJSON_AddObjectToObject(root, "pre_label");
    cJSON_AddBoolToObject(pl, "recognized", l->recognized);
    if (l->mn_text[0]) cJSON_AddStringToObject(pl, "mn_text", l->mn_text);
    cJSON_AddNumberToObject(pl, "cmd_id", l->cmd_id);
    if (l->room[0]) cJSON_AddStringToObject(pl, "room", l->room);
    cJSON_AddNumberToObject(pl, "action", l->action);
    cJSON_AddNumberToObject(pl, "arg", l->arg);
    cJSON_AddNumberToObject(pl, "room_id", l->room_id);
    cJSON_AddNumberToObject(pl, "action_id", l->action_id);
    cJSON_AddNumberToObject(pl, "param_id", l->param_id);
    cJSON_AddNumberToObject(pl, "conf", l->conf);

    char *s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return s;
}

/* ---------- 一次 POST ---------- */

typedef enum { UP_OK, UP_RETRY, UP_REJECT } up_result_t;

static up_result_t post_clip(const rec_server_t *srv, const rec_clip_t *clip,
                             const char *meta_json, uint32_t crc)
{
    (void)crc;
    struct in_addr a = { .s_addr = srv->ip };
    char url[64];
    snprintf(url, sizeof(url), "http://%s:%u/api/v1/clips", inet_ntoa(a), (unsigned)srv->port);

    /* meta JSON 最长约 510B + 固定分段头约 235B，预算 1280B 留足余量 */
    char pre[1280];
    int pre_len = snprintf(pre, sizeof(pre),
        "--" BOUNDARY "\r\n"
        "Content-Disposition: form-data; name=\"meta\"\r\n"
        "Content-Type: application/json\r\n\r\n"
        "%s\r\n"
        "--" BOUNDARY "\r\n"
        "Content-Disposition: form-data; name=\"audio\"; filename=\"%s.wav\"\r\n"
        "Content-Type: audio/wav\r\n\r\n",
        meta_json, clip->clip_id);
    const char *post = "\r\n--" BOUNDARY "--\r\n";
    if (pre_len <= 0 || pre_len >= (int)sizeof(pre)) {
        stat_err("meta too large");
        return UP_REJECT;                      /* meta 超预算：数据问题 */
    }
    size_t total = (size_t)pre_len + clip->bytes + strlen(post);

    esp_http_client_config_t cfg = {
        .url            = url,
        .method         = HTTP_METHOD_POST,
        .timeout_ms     = HTTP_TIMEOUT_MS,
        .buffer_size    = 1024,
        .buffer_size_tx = 1024,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) { stat_err("http init fail"); return UP_RETRY; }
    esp_http_client_set_header(c, "Content-Type",
                               "multipart/form-data; boundary=" BOUNDARY);

    up_result_t r = UP_RETRY;
    esp_err_t e = esp_http_client_open(c, (int)total);
    if (e != ESP_OK) {
        stat_err("http open fail");
        goto out;
    }
    /* 头段 -> WAV 分块 -> 尾段 */
    if (esp_http_client_write(c, pre, pre_len) < 0) { stat_err("write meta fail"); goto out; }
    const uint8_t *p = (const uint8_t *)clip->wav;
    size_t left = clip->bytes;
    while (left > 0) {
        int n = left > WRITE_CHUNK ? WRITE_CHUNK : (int)left;
        if (esp_http_client_write(c, (const char *)p, n) < 0) {
            stat_err("write wav fail");
            goto out;
        }
        p += n; left -= n;
    }
    if (esp_http_client_write(c, post, (int)strlen(post)) < 0) {
        stat_err("write tail fail");
        goto out;
    }

    esp_http_client_fetch_headers(c);
    int st = esp_http_client_get_status_code(c);
    char body[192];
    int n = esp_http_client_read(c, body, sizeof(body) - 1);
    if (n < 0) n = 0;
    body[n] = 0;

    if (st == 200 || st == 409) {              /* 409 = 服务器判重，幂等成功 */
        r = UP_OK;
    } else if (st >= 400 && st < 500) {
        char msg[48];
        snprintf(msg, sizeof(msg), "server %d: %.30s", st, body);
        stat_err(msg);
        r = UP_REJECT;
    } else {
        char msg[48];
        snprintf(msg, sizeof(msg), "server %d", st);
        stat_err(msg);
    }
out:
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return r;
}

/* ---------- 上传任务 ---------- */

static void upload_task(void *arg)
{
    (void)arg;
    const int backoff[3] = RETRY_BACKOFF_MS;
    rec_clip_t *clip = NULL;

    for (;;) {
        if (xQueueReceive(s_queue, &clip, portMAX_DELAY) != pdTRUE || !clip) continue;

        /* WiFi 未连：持段等待（期间新段照常入队，队满丢最旧） */
        while (!wifi_app_is_connected()) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }

        uint32_t crc = esp_rom_crc32_le(0, (const uint8_t *)clip->wav + 44,
                                        (uint32_t)(clip->bytes - 44));
        char *meta = build_meta(clip, crc);
        if (!meta) {
            stat_err("meta alloc fail");
            rec_clip_free(clip);
            continue;
        }

        up_result_t r = UP_RETRY;
        for (int attempt = 0; attempt < 3; attempt++) {
            rec_server_t srv;
            if (!rec_discovery_resolve(&srv, attempt > 0)) {
                stat_err("no server");
                vTaskDelay(pdMS_TO_TICKS(backoff[attempt]));
                continue;
            }
            int64_t t0 = esp_timer_get_time();
            r = post_clip(&srv, clip, meta, crc);
            if (r == UP_OK) {
                ESP_LOGI(TAG, "uploaded %s (%u B, %u ms) -> %s:%u",
                         clip->clip_id, (unsigned)clip->bytes,
                         (unsigned)((esp_timer_get_time() - t0) / 1000),
                         inet_ntoa((struct in_addr){ .s_addr = srv.ip }),
                         (unsigned)srv.port);
                break;
            }
            rec_discovery_mark_online(false);
            if (r == UP_REJECT) break;         /* 4xx：重试无意义 */
            vTaskDelay(pdMS_TO_TICKS(backoff[attempt]));
        }
        cJSON_free(meta);

        if (r == UP_OK) {
            portENTER_CRITICAL(&s_lock);
            s_stats.uploaded++;
            s_stats.last_ok_ms = (uint32_t)(esp_timer_get_time() / 1000);
            s_stats.last_err[0] = 0;
            portEXIT_CRITICAL(&s_lock);
            rec_discovery_mark_online(true);
            rec_clip_free(clip);
        } else if (r == UP_REJECT) {
            portENTER_CRITICAL(&s_lock);
            s_stats.rejected++;
            portEXIT_CRITICAL(&s_lock);
            ESP_LOGW(TAG, "clip %s rejected by server; dropped", clip->clip_id);
            rec_clip_free(clip);
        } else {
            portENTER_CRITICAL(&s_lock);
            s_stats.failed++;
            portEXIT_CRITICAL(&s_lock);
            ESP_LOGW(TAG, "clip %s upload failed; requeue, retry in %d s",
                     clip->clip_id, OFFLINE_WAIT_MS / 1000);
            if (xQueueSendToFront(s_queue, &clip, 0) != pdTRUE) {
                /* 处理期间队列被新段塞满：按“队满丢最旧”腾位，失败段回队首 */
                rec_clip_t *old = NULL;
                if (xQueueReceive(s_queue, &old, 0) == pdTRUE && old) {
                    rec_clip_free(old);
                    portENTER_CRITICAL(&s_lock);
                    s_stats.dropped++;
                    portEXIT_CRITICAL(&s_lock);
                }
                if (xQueueSendToFront(s_queue, &clip, 0) != pdTRUE) {
                    rec_clip_free(clip);
                }
            }
            vTaskDelay(pdMS_TO_TICKS(OFFLINE_WAIT_MS));
        }
    }
}

esp_err_t rec_upload_start(void)
{
    if (s_queue) return ESP_OK;
    rec_discovery_init();
    s_queue = xQueueCreate(REC_QUEUE_MAX, sizeof(rec_clip_t *));
    if (!s_queue) return ESP_ERR_NO_MEM;
    rec_capture_set_sink(rec_upload_sink);
    BaseType_t ok = xTaskCreatePinnedToCore(upload_task, "rec_upload",
                                            UPLOAD_TASK_STACK, NULL,
                                            UPLOAD_TASK_PRIO, NULL, 0);
    if (ok != pdPASS) return ESP_ERR_NO_MEM;
    ESP_LOGI(TAG, "upload task ready (queue=%d, multipart POST /api/v1/clips)",
             REC_QUEUE_MAX);
    return ESP_OK;
}