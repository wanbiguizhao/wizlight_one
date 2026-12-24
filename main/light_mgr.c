/*
 * light_mgr.c — 灯列表管理 + 控制调度
 *   - 列表增删改查，线程安全（互斥锁），变更即写 NVS
 *   - 控制：单灯 / 按房间 / 全部，动作 on/off/toggle/亮度/色温/RGB/预设
 *   - 房间批量先锁内快照 IP，锁外逐灯下发，避免 UDP 慢操作长时间持锁
 */
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "light_mgr.h"
#include "nvs_store.h"
#include "wiz_udp.h"

static const char *TAG = "LIGHT_MGR";

static light_cfg_t s_lights[MAX_LIGHTS];
static int         s_count = 0;
static SemaphoreHandle_t s_mutex = NULL;

/* 预设模式（参考说明书 §5）：索引固定，voice_commands 用 0/1/4 */
static const light_preset_t s_presets[] = {
    { "daylight", "日光", 5500, 100, true },
    { "white",    "白光", 4000,  80, true },
    { "cool",     "冷光", 6500, 100, true },
    { "warm",     "暖光", 2700, 100, true },
    { "night",    "夜灯", 2700,   5, true },
    { "reading",  "阅读", 4500,  70, true },
    { "off",      "关闭", 0,      0, false },
};

int light_preset_count(void) { return (int)(sizeof(s_presets) / sizeof(s_presets[0])); }
const light_preset_t *light_preset_at(int index)
{
    return (index >= 0 && index < light_preset_count()) ? &s_presets[index] : NULL;
}
const light_preset_t *light_preset_by_key(const char *key)
{
    for (int i = 0; i < light_preset_count(); i++)
        if (strcmp(s_presets[i].key, key) == 0) return &s_presets[i];
    return NULL;
}

/* ---- 日志语义化：动作枚举/arg -> 中文描述 ---- */
const char *light_action_name(light_action_t act)
{
    switch (act) {
    case LIGHT_ACT_ON:       return "开灯";
    case LIGHT_ACT_OFF:      return "关灯";
    case LIGHT_ACT_TOGGLE:   return "切换开关";
    case LIGHT_ACT_DIM:      return "设亮度";
    case LIGHT_ACT_DIM_UP:   return "调亮";
    case LIGHT_ACT_DIM_DOWN: return "调暗";
    case LIGHT_ACT_TEMP:     return "设色温";
    case LIGHT_ACT_COLOR:    return "设颜色";
    case LIGHT_ACT_PRESET:   return "预设";
    default:                 return "未知动作";
    }
}

void light_action_desc(light_action_t act, int arg, char *buf, size_t n)
{
    if (!buf || n == 0) return;
    if (act == LIGHT_ACT_PRESET) {
        const light_preset_t *p = light_preset_at(arg);
        snprintf(buf, n, "预设:%s", p ? p->name : "未知预设");
    } else if (act == LIGHT_ACT_DIM) {
        snprintf(buf, n, "亮度:%d%%", arg);
    } else if (act == LIGHT_ACT_TEMP) {
        snprintf(buf, n, "色温:%dK", arg);
    } else {
        snprintf(buf, n, "%s", light_action_name(act));
    }
}

esp_err_t light_mgr_init(void)
{
    if (!s_mutex) {
        s_mutex = xSemaphoreCreateMutex();
        if (!s_mutex) return ESP_ERR_NO_MEM;
    }
    int n = 0;
    esp_err_t e = nvs_lights_load(s_lights, &n);
    /* 首次上电无灯属正常，NOT_FOUND 不视为错误 */
    s_count = (n < 0 || n > MAX_LIGHTS) ? 0 : n;
    ESP_LOGI(TAG, "loaded %d light(s) from NVS (rc=%d)", s_count, (int)e);
    return ESP_OK;
}

esp_err_t light_mgr_save(void)
{
    light_cfg_t tmp[MAX_LIGHTS];
    int n = 0;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (int i = 0; i < s_count; i++) tmp[n++] = s_lights[i];
    xSemaphoreGive(s_mutex);
    return nvs_lights_save(tmp, n);
}

int light_mgr_count(void)
{
    int n;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    n = s_count;
    xSemaphoreGive(s_mutex);
    return n;
}

const light_cfg_t *light_mgr_get(int i)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    const light_cfg_t *r = (i >= 0 && i < s_count) ? &s_lights[i] : NULL;
    xSemaphoreGive(s_mutex);
    return r;
}

int light_mgr_find(uint32_t ip)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (int i = 0; i < s_count; i++)
        if (s_lights[i].ip == ip) { xSemaphoreGive(s_mutex); return i; }
    xSemaphoreGive(s_mutex);
    return -1;
}

bool light_mgr_is_full(void)
{
    bool full;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    full = (s_count >= MAX_LIGHTS);
    xSemaphoreGive(s_mutex);
    return full;
}

esp_err_t light_mgr_add(const light_cfg_t *cfg)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int idx = -1;
    for (int i = 0; i < s_count; i++)
        if (s_lights[i].ip == cfg->ip) { idx = i; break; }
    if (idx < 0) {
        if (s_count >= MAX_LIGHTS) { xSemaphoreGive(s_mutex); return ESP_ERR_NO_MEM; }
        idx = s_count++;
    }
    memcpy(&s_lights[idx], cfg, sizeof(light_cfg_t));
    s_lights[idx].name[LIGHT_NAME_MAX - 1] = 0;
    s_lights[idx].room[LIGHT_ROOM_MAX - 1] = 0;
    xSemaphoreGive(s_mutex);
    ESP_LOGI(TAG, "add/update light %u.%u.%u.%u name=%s room=%s",
             (unsigned int)(s_lights[idx].ip & 0xFF),
             (unsigned int)((s_lights[idx].ip >> 8) & 0xFF),
             (unsigned int)((s_lights[idx].ip >> 16) & 0xFF),
             (unsigned int)((s_lights[idx].ip >> 24) & 0xFF),
             s_lights[idx].name, s_lights[idx].room);
    return light_mgr_save();
}

esp_err_t light_mgr_update(uint32_t ip, const char *name, const char *room)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int idx = -1;
    for (int i = 0; i < s_count; i++)
        if (s_lights[i].ip == ip) { idx = i; break; }
    if (idx < 0) { xSemaphoreGive(s_mutex); return ESP_ERR_NOT_FOUND; }
    if (name)  { strncpy(s_lights[idx].name, name, LIGHT_NAME_MAX - 1); s_lights[idx].name[LIGHT_NAME_MAX - 1] = 0; }
    if (room)  { strncpy(s_lights[idx].room, room, LIGHT_ROOM_MAX - 1); s_lights[idx].room[LIGHT_ROOM_MAX - 1] = 0; }
    xSemaphoreGive(s_mutex);
    return light_mgr_save();
}

esp_err_t light_mgr_remove(uint32_t ip)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int idx = -1;
    for (int i = 0; i < s_count; i++)
        if (s_lights[i].ip == ip) { idx = i; break; }
    if (idx < 0) { xSemaphoreGive(s_mutex); return ESP_ERR_NOT_FOUND; }
    for (int i = idx; i < s_count - 1; i++) s_lights[i] = s_lights[i + 1];
    s_count--;
    xSemaphoreGive(s_mutex);
    return light_mgr_save();
}

/* ---- 控制：单灯 ---- */
esp_err_t light_mgr_apply_one(uint32_t ip, light_action_t act, int arg, const uint8_t rgb[3])
{
    bool set_state = false, state = false;
    bool set_dim   = false, set_temp = false, set_rgb = false;
    int  dim = 0, temp = 0;
    uint8_t cr = 0, cg = 0, cb = 0;

    switch (act) {
    case LIGHT_ACT_ON:   set_state = true; state = true;  break;
    case LIGHT_ACT_OFF:  set_state = true; state = false; break;
    case LIGHT_ACT_TOGGLE: {
        wiz_status_t st;
        bool cur = false;
        if (wiz_get_pilot(ip, &st) && st.online) cur = st.state;
        set_state = true; state = !cur;
        break;
    }
    case LIGHT_ACT_DIM:
        set_dim = true;
        dim = arg < 1 ? 1 : (arg > 100 ? 100 : arg);
        break;
    case LIGHT_ACT_DIM_UP:
    case LIGHT_ACT_DIM_DOWN: {
        wiz_status_t st;
        int cur = 50;
        if (wiz_get_pilot(ip, &st) && st.online && st.dimming > 0) cur = st.dimming;
        dim = (act == LIGHT_ACT_DIM_UP) ? cur + 10 : cur - 10;
        if (dim > 100) dim = 100;
        if (dim < 1)   dim = 1;
        set_dim = true;
        break;
    }
    case LIGHT_ACT_TEMP:
        set_temp = true;
        temp = arg < 2200 ? 2200 : (arg > 6500 ? 6500 : arg);
        break;
    case LIGHT_ACT_COLOR:
        if (rgb) {
            set_rgb = true;
            cr = rgb[0]; cg = rgb[1]; cb = rgb[2];
            set_state = true; state = true;   /* 设颜色默认开灯 */
        }
        break;
    case LIGHT_ACT_PRESET: {
        const light_preset_t *p = light_preset_at(arg);
        if (!p) return ESP_ERR_INVALID_ARG;
        set_state = true; state = p->on;
        if (p->on) {
            if (p->temp) { set_temp = true; temp = p->temp; }
            set_dim = true; dim = p->dim;
        }
        break;
    }
    }

    bool ok = wiz_set_pilot(ip, set_state, state, set_dim, dim, set_temp, temp,
                            set_rgb, cr, cg, cb);
    return ok ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t light_mgr_apply_all(light_action_t act, int arg, const uint8_t rgb[3])
{
    uint32_t ips[MAX_LIGHTS];
    int n = 0;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (int i = 0; i < s_count && n < MAX_LIGHTS; i++) ips[n++] = s_lights[i].ip;
    xSemaphoreGive(s_mutex);
    if (n == 0) return ESP_ERR_NOT_FOUND;
    for (int i = 0; i < n; i++) light_mgr_apply_one(ips[i], act, arg, rgb);
    return ESP_OK;
}

esp_err_t light_mgr_apply_room(const char *room, light_action_t act, int arg, const uint8_t rgb[3])
{
    if (!room || room[0] == '\0') return light_mgr_apply_all(act, arg, rgb);

    uint32_t ips[MAX_LIGHTS];
    int n = 0;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (int i = 0; i < s_count && n < MAX_LIGHTS; i++)
        if (strcmp(s_lights[i].room, room) == 0) ips[n++] = s_lights[i].ip;
    xSemaphoreGive(s_mutex);

    if (n == 0) { ESP_LOGW(TAG, "room '%s': no light configured", room); return ESP_ERR_NOT_FOUND; }
    for (int i = 0; i < n; i++) light_mgr_apply_one(ips[i], act, arg, rgb);
    return ESP_OK;
}
