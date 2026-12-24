/*
 * vc_bridge.c — 三头结果 -> light_mgr 翻译（对齐现有 light_mgr.c 动作语义）
 */
#include "vc_bridge.h"

#include <string.h>
#include "esp_log.h"
#include "wifi_app.h"
#include "model_info.h"
#include "cmd_labels.h"

static const char *TAG = "VC_BRIDGE";

/* 模型房间 id -> 灯表 room 字段（中文，与 light_mgr_apply_room 的 strcmp 口径一致） */
static const char *const s_room_name[VC_NUM_ROOMS] = {
    "主卧", "客厅", "餐厅", "走廊", "次卧", NULL,
};

const char *vc_bridge_room_name(int room_id)
{
    if (room_id < 0 || room_id >= VC_NUM_ROOMS) return NULL;
    return s_room_name[room_id];
}

const char *vc_bridge_action_name(int action_id)
{
    if (action_id < 0 || action_id >= VC_NUM_ACTIONS) return "无效";
    return vc_action_labels[action_id];
}

const char *vc_bridge_param_name(int param_id)
{
    if (param_id < 0 || param_id >= VC_NUM_PARAMS) return "无效";
    return vc_param_labels[param_id];
}

/* 预设索引：须与 light_mgr.c 里 s_presets 顺序一致
 * 0 daylight 日光 / 1 white 白光 / 2 cool 冷光 / 3 warm 暖光 / 4 night 夜灯 … */
static int param_to_preset(int param_id)
{
    switch (param_id) {
    case 3: return 4;   /* 夜灯 */
    case 4: return 0;   /* 日灯/日光 */
    case 5: return 3;   /* 暖光 */
    default: return -1;
    }
}

bool vc_bridge_map_action(int action_id, int param_id,
                          light_action_t *out_act, int *out_arg)
{
    if (!out_act || !out_arg) return false;
    *out_arg = 0;

    switch (action_id) {
    case 0: /* 开灯 */
        *out_act = LIGHT_ACT_ON;
        return true;
    case 1: /* 关灯 */
        *out_act = LIGHT_ACT_OFF;
        return true;
    case 2: /* 调亮度：参数 1 调亮 / 2 调暗 */
        *out_act = (param_id == 1) ? LIGHT_ACT_DIM_UP : LIGHT_ACT_DIM_DOWN;
        return true;
    case 3: { /* 切模式：参数 3/4/5 映射预设 */
        int p = param_to_preset(param_id);
        if (p < 0) return false;
        *out_act = LIGHT_ACT_PRESET;
        *out_arg = p;
        return true;
    }
    default:
        return false;
    }
}

bool vc_bridge_apply(const vc_result_t *r)
{
    if (!r || !r->valid) {
        ESP_LOGD(TAG, "reject: invalid / below threshold");
        return false;
    }

    const char *room = vc_bridge_room_name(r->room_id);
    light_action_t act;
    int arg;
    if (!vc_bridge_map_action(r->action_id, r->param_id, &act, &arg)) {
        ESP_LOGW(TAG, "reject: 动作/参数无法映射 (动作=%s 参数=%s)",
                 vc_bridge_action_name(r->action_id),
                 vc_bridge_param_name(r->param_id));
        return false;
    }

    if (!wifi_app_is_connected()) {
        ESP_LOGW(TAG, "WiFi not connected; cannot control lights");
        return false;
    }

    char desc[48];
    light_action_desc(act, arg, desc, sizeof(desc));
    ESP_LOGI(TAG, "apply 房间='%s' 动作=%s (conf=%.3f frames=%d)",
             room ? room : "全部", desc, r->confidence, r->frames);

    esp_err_t err;
    if (room) {
        err = light_mgr_apply_room(room, act, arg, NULL);
    } else {
        err = light_mgr_apply_all(act, arg, NULL);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "apply failed: %s", esp_err_to_name(err));
        return false;
    }
    return true;
}
