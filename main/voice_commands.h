#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_mn_iface.h"
#include "esp_mn_speech_commands.h"
#include "light_mgr.h"

/* 一条语音指令 → 动作映射 */
typedef struct {
    int  id;
    char room[LIGHT_ROOM_MAX];   /* 空串 = 全局（仅作用 vc_global_rooms() 列出的房间） */
    light_action_t act;
    int  arg;                    /* 亮度/色温/预设索引 */
} vc_entry_t;

/* 按已配置房间动态重建指令表：全局 7 条 + 每房间 9 条（mn6_cn 拼音）。
 * 只在启动时调用一次（multinet 与 AFE 主循环非线程安全）。
 * 成功注册返回 true；被 esp_mn_commands_update 拒绝则返回 false（调用方应禁用识别）。 */
bool vc_rebuild(esp_mn_iface_t *multinet, model_iface_data_t *mn_data,
                const light_cfg_t *lights, int count);

/* 命令 id → 动作 */
bool vc_map(int id, vc_entry_t *out);

/* 全局指令（room 为空）作用的房间列表，NULL 结尾 */
const char *const *vc_global_rooms(void);
