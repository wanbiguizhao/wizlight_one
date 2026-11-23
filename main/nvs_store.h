#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "light_mgr.h"

#define SYS_MAGIC 0x57495A31   /* "WIZ1" */

/* 系统配置（NVS blob，magic 校验） */
typedef struct {
    uint32_t magic;
    char     ssid[32];
    char     pass[64];
    bool     voice_enable;
    uint8_t  _pad[3];
} sys_cfg_t;

esp_err_t nvs_store_init(void);
esp_err_t nvs_sys_load(sys_cfg_t *out);                 /* 首次/损坏 → 填默认并返回 NOT_FOUND */
esp_err_t nvs_sys_save(const sys_cfg_t *cfg);
esp_err_t nvs_lights_load(light_cfg_t *out, int *count);
esp_err_t nvs_lights_save(const light_cfg_t *lights, int count);
