#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define LIGHT_NAME_MAX  24
#define LIGHT_ROOM_MAX  24
#define MAX_LIGHTS      16

/* 一盏 WiZ 灯的配置。ip 为 IPv4 网络字节序；room 是语音用房间名，
 * mn6_cn 是拼音 BPE 模型，建议存拼音（如 "can ting"），
 * 也可存中文（voice_commands 内部做中→拼音字典映射）。 */
typedef struct {
    uint32_t ip;              /* IPv4，network byte order */
    uint8_t  mac[6];
    char     name[LIGHT_NAME_MAX];
    char     room[LIGHT_ROOM_MAX];
} light_cfg_t;

/* 灯控制动作 */
typedef enum {
    LIGHT_ACT_ON,            /* 开 */
    LIGHT_ACT_OFF,           /* 关 */
    LIGHT_ACT_TOGGLE,        /* 切换 */
    LIGHT_ACT_DIM,           /* 绝对亮度 arg=1..100 */
    LIGHT_ACT_DIM_UP,        /* 相对调亮 +10 */
    LIGHT_ACT_DIM_DOWN,      /* 相对调暗 -10 */
    LIGHT_ACT_TEMP,          /* 色温 arg=2200..6500 */
    LIGHT_ACT_COLOR,         /* RGB，rgb[3] */
    LIGHT_ACT_PRESET,        /* 预设，arg=预设索引 */
} light_action_t;

/* 预设模式（与参考说明书 §5 一致） */
typedef struct {
    const char *key;         /* 预设键，REST API 用 */
    const char *name;        /* 显示名 */
    int  temp;               /* 色温 K */
    int  dim;                /* 亮度 % */
    bool on;                 /* 开关 */
} light_preset_t;

/* ---- 灯列表管理 ---- */
esp_err_t light_mgr_init(void);                 /* 从 NVS 载入 */
esp_err_t light_mgr_save(void);                 /* 写回 NVS */
int       light_mgr_count(void);
const light_cfg_t *light_mgr_get(int i);
int       light_mgr_find(uint32_t ip);          /* 返回下标，未找到 -1 */
esp_err_t light_mgr_add(const light_cfg_t *cfg);/* 已存在则按 ip 更新 */
esp_err_t light_mgr_update(uint32_t ip, const char *name, const char *room);
esp_err_t light_mgr_remove(uint32_t ip);
bool      light_mgr_is_full(void);

/* ---- 控制：room 传 NULL 或空串 → 全部灯 ----
 * act 用 LIGHT_ACT_DIM/TEMP/PRESET 时 arg 为数值/预设索引；
 * LIGHT_ACT_COLOR 时 rgb 非空。 */
esp_err_t light_mgr_apply_room(const char *room, light_action_t act, int arg, const uint8_t rgb[3]);
esp_err_t light_mgr_apply_all(light_action_t act, int arg, const uint8_t rgb[3]);
esp_err_t light_mgr_apply_one(uint32_t ip, light_action_t act, int arg, const uint8_t rgb[3]);

/* ---- 日志语义化：动作枚举/arg -> 中文描述（不打数字代码） ---- */
const char *light_action_name(light_action_t act);
/* 动作+arg 的可读描述，如 "开灯"/"调亮"/"预设:夜灯"/"亮度:80%"/"色温:4000K" */
void light_action_desc(light_action_t act, int arg, char *buf, size_t n);

/* ---- 预设 ---- */
int  light_preset_count(void);
const light_preset_t *light_preset_at(int index);
const light_preset_t *light_preset_by_key(const char *key);  /* 未找到 NULL */
