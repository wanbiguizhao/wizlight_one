/*
 * vc_bridge.h — 自定义 ncnn 模型三头结果 -> light_mgr 动作/房间 映射
 *
 * 房间 id（见 cmd_labels.h）：0 主卧 1 客厅 2 餐厅 3 走廊 4 次卧 5 无效
 * 动作 id：0 开灯 1 关灯 2 调亮度 3 切模式 4 无效
 * 参数 id：0 无参数 1 调亮 2 调暗 3 夜灯 4 日灯 5 暖光 6 无效
 *
 * 本层只做「id -> 现有灯控接口」的翻译，不碰音频/推理。
 */
#ifndef VC_BRIDGE_H
#define VC_BRIDGE_H

#include <stdbool.h>
#include "light_mgr.h"
#include "cmd_model.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 把推理结果翻译成灯控动作并下发。
 * @return true 已成功下发（WiFi 在线且命中灯）；false 无效指令 / WiFi 未连 / 无命中灯。
 */
bool vc_bridge_apply(const vc_result_t *r);

/* 房间 id -> 灯表使用的中文房间名（找不到返回 NULL）。 */
const char *vc_bridge_room_name(int room_id);

/* 动作/参数 id -> 中文语义（日志用，越界或负值返回 "无效"）。 */
const char *vc_bridge_action_name(int action_id);
const char *vc_bridge_param_name(int param_id);

/* 动作 + 参数 id -> light_mgr 动作枚举与 arg（预设索引/相对亮度）。 */
bool vc_bridge_map_action(int action_id, int param_id,
                         light_action_t *out_act, int *out_arg);

#ifdef __cplusplus
}
#endif

#endif /* VC_BRIDGE_H */
