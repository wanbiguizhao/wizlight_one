#include "nvs_store.h"
#include <string.h>
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "NVS";
#define NS          "store"
#define KEY_SYS     "sys"
#define KEY_LIGHTS  "lights"

esp_err_t nvs_store_init(void)
{
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        e = nvs_flash_init();
    }
    return e;
}

esp_err_t nvs_sys_load(sys_cfg_t *out)
{
    memset(out, 0, sizeof(*out));
    out->magic = SYS_MAGIC;
    out->voice_enable = true;   /* 默认开语音 */

    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return ESP_ERR_NOT_FOUND;
    size_t len = sizeof(*out);
    esp_err_t e = nvs_get_blob(h, KEY_SYS, out, &len);
    nvs_close(h);

    if (e == ESP_OK && len == sizeof(*out) && out->magic == SYS_MAGIC) return ESP_OK;
    memset(out, 0, sizeof(*out));
    out->magic = SYS_MAGIC;
    out->voice_enable = true;
    return ESP_ERR_NOT_FOUND;
}

esp_err_t nvs_sys_save(const sys_cfg_t *cfg)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return ESP_FAIL;
    esp_err_t e = nvs_set_blob(h, KEY_SYS, cfg, sizeof(*cfg));
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e;
}

esp_err_t nvs_lights_load(light_cfg_t *out, int *count)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return ESP_ERR_NOT_FOUND;
    size_t len = MAX_LIGHTS * sizeof(light_cfg_t);
    esp_err_t e = nvs_get_blob(h, KEY_LIGHTS, out, &len);
    nvs_close(h);
    if (e == ESP_OK) {
        *count = len / sizeof(light_cfg_t);
        if (*count > MAX_LIGHTS) *count = MAX_LIGHTS;
        return ESP_OK;
    }
    *count = 0;
    return ESP_ERR_NOT_FOUND;
}

esp_err_t nvs_lights_save(const light_cfg_t *lights, int count)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return ESP_FAIL;
    esp_err_t e;
    if (count <= 0) {
        e = nvs_erase_key(h, KEY_LIGHTS);
        if (e == ESP_ERR_NVS_NOT_FOUND) e = ESP_OK;
    } else {
        e = nvs_set_blob(h, KEY_LIGHTS, lights, count * sizeof(light_cfg_t));
    }
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e;
}
