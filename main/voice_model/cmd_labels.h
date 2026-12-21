/* 自动生成：pipeline/s5_quant_deploy.py
 * 类别中文名 + 动作-参数绑定矩阵。请勿手改。
 */
#ifndef VC_CMD_LABELS_H
#define VC_CMD_LABELS_H

#include <stdint.h>

#include "model_info.h"

static const char *const vc_room_labels[6] = {
    "主卧",
    "客厅",
    "餐厅",
    "走廊",
    "次卧",
    "无效指令"
};
static const char *const vc_action_labels[5] = {
    "开灯",
    "关灯",
    "调亮度",
    "切模式",
    "无效指令"
};
static const char *const vc_param_labels[7] = {
    "无参数",
    "调亮",
    "调暗",
    "夜灯",
    "日灯",
    "暖光",
    "无效指令"
};

/* [action][param]，1 表示该组合合法；最后一行/列对应 INVALID */
static const uint8_t vc_bind_allowed[VC_NUM_ACTIONS][VC_NUM_PARAMS] = {
    { 1, 0, 0, 0, 0, 0, 0 },
    { 1, 0, 0, 0, 0, 0, 0 },
    { 0, 1, 1, 0, 0, 0, 0 },
    { 0, 0, 0, 1, 1, 1, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
};

#endif /* VC_CMD_LABELS_H */
