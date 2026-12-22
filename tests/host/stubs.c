/*
 * stubs.c — 固件 host 单测的 ESP-IDF 替身实现（仅覆盖 rec_capture.c 的依赖面）。
 *
 * 原则：替身只替换"平台能力"（时钟/分配器/NVS/MAC/日志），
 *       被测逻辑 rec_capture.c 一行不改、原样编译。
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "nvs.h"

/* ---- 假时钟 ---- */
int64_t g_host_time_us = 1000000;    /* 从 1s 起，避免 0 时刻歧义 */
int64_t esp_timer_get_time(void) { return g_host_time_us; }

/* ---- 分配器（带存活计数，查泄漏）---- */
size_t g_host_heap_live = 0;
void *heap_caps_malloc(size_t size, uint32_t caps)
{
    (void)caps;
    void *p = malloc(size);
    if (p) g_host_heap_live++;
    return p;
}
void heap_caps_free(void *p)
{
    if (p) {
        g_host_heap_live--;
        free(p);
    }
}

/* ---- 固定 MAC ---- */
esp_err_t esp_read_mac(uint8_t *mac, int type)
{
    (void)type;
    const uint8_t fake[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    memcpy(mac, fake, 6);
    return ESP_OK;
}

/* ---- 日志（默认静音）---- */
void host_log(char level, const char *tag, const char *fmt, ...)
{
    if (!getenv("REC_TEST_VERBOSE")) return;
    fprintf(stderr, "%c %s: ", level, tag);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

/* ---- 内存 KV：8 槽足够（本模块只用 store/rec 与 store/recboot）---- */
typedef struct {
    int     used;
    char    ns[16];
    char    key[16];
    uint8_t data[64];
    size_t  len;
} kv_slot_t;
static kv_slot_t s_kv[8];

static kv_slot_t *kv_find(const char *ns, const char *key)
{
    for (int i = 0; i < 8; i++)
        if (s_kv[i].used && !strcmp(s_kv[i].ns, ns) && !strcmp(s_kv[i].key, key))
            return &s_kv[i];
    return NULL;
}

void host_nvs_reset(void) { memset(s_kv, 0, sizeof(s_kv)); }

const void *host_nvs_find(const char *ns, const char *key, size_t *len)
{
    kv_slot_t *e = kv_find(ns, key);
    if (e && len) *len = e->len;
    return e ? e->data : NULL;
}

esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *out)
{
    (void)ns; (void)mode;
    *out = 1;
    return ESP_OK;
}
void nvs_close(nvs_handle_t h) { (void)h; }
esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }

esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len)
{
    (void)h;
    kv_slot_t *e = kv_find("store", key);
    if (!e || *len < e->len) return ESP_ERR_NOT_FOUND;
    memcpy(out, e->data, e->len);
    *len = e->len;
    return ESP_OK;
}

esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *data, size_t len)
{
    (void)h;
    if (len > 64) return ESP_FAIL;
    kv_slot_t *e = kv_find("store", key);
    if (!e) {
        for (int i = 0; i < 8; i++)
            if (!s_kv[i].used) { e = &s_kv[i]; break; }
        if (!e) return ESP_FAIL;
        e->used = 1;
        snprintf(e->ns, sizeof(e->ns), "store");
        snprintf(e->key, sizeof(e->key), "%s", key);
    }
    memcpy(e->data, data, len);
    e->len = len;
    return ESP_OK;
}

esp_err_t nvs_get_u32(nvs_handle_t h, const char *key, uint32_t *out)
{
    size_t len = sizeof(*out);
    return nvs_get_blob(h, key, out, &len);
}

esp_err_t nvs_set_u32(nvs_handle_t h, const char *key, uint32_t v)
{
    return nvs_set_blob(h, key, &v, sizeof(v));
}