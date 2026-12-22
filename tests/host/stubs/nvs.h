/* host 单测替身：进程内内存 KV（掉电=进程退出），接口签名与 ESP-IDF 一致。
 * 额外暴露 host_nvs_reset / host_nvs_find 供测试断言持久化行为。 */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

typedef uint32_t nvs_handle_t;
#define NVS_READONLY  0
#define NVS_READWRITE 1

esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *out);
void      nvs_close(nvs_handle_t h);
esp_err_t nvs_commit(nvs_handle_t h);
esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len);
esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *data, size_t len);
esp_err_t nvs_get_u32(nvs_handle_t h, const char *key, uint32_t *out);
esp_err_t nvs_set_u32(nvs_handle_t h, const char *key, uint32_t v);

/* ---- 测试辅助（非 IDF 接口）---- */
void host_nvs_reset(void);
const void *host_nvs_find(const char *ns, const char *key, size_t *len);