/*
 * asr_client.h — 局域网 ASR 主机识别客户端（同步请求/响应）
 *
 * 后端 `asr` 专用：唤醒命中并切好一句 PCM 后，把 WAV 经 HTTP multipart
 * 单播发给 ASR 主机，同步等待结构化意图结果，再交 light_mgr 下发。
 *
 * 交互形态（见 docs/asr-server-design.md）：
 *   * 同步：一句一请求，POST -> 读 JSON -> 下发 -> 回待机；无会话队列/回调。
 *   * 协议：proto=wizasr，ver=1；请求/响应字段只做加法，不删改 v1 字段。
 *   * 降级：主机不可达 / 引擎 503 -> 返回失败，设备回待机，不阻塞音频循环。
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "light_mgr.h"
#include "asr_discovery.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ASR_TEXT_MAX   64
#define ASR_ROOM_MAX   LIGHT_ROOM_MAX

/* 主机返回的结构化意图结果（room 为空串 = 全局指令） */
typedef struct {
    bool           recognized;             /* 主机判定为有效指令 */
    char           room[ASR_ROOM_MAX];    /* 命中房间名（与灯表 room 字段对齐） */
    light_action_t act;
    int            arg;                    /* preset 时为预设索引，其余为 0 */
    char           text[ASR_TEXT_MAX];     /* 主机转写原文（日志/录音预标注） */
    float          confidence;
} asr_result_t;

typedef struct {
    uint32_t recognized;            /* 主机判定有效并下发的段数 */
    uint32_t submitted;             /* 已提交识别的段数 */
    uint32_t failed;                /* 网络/5xx 失败次数 */
    uint32_t rejected;              /* 4xx 拒收 / 主机判无效 */
    uint32_t last_ok_ms;            /* 最近一次成功识别的设备时钟（ms） */
    char     last_err[48];          /* 最近一次错误摘要 */
} asr_client_stats_t;

/* 初始化：读 NVS 里的 ASR 主机缓存（开机调用一次）。 */
void asr_client_init(void);

/* 同步识别一句 PCM（16kHz/16bit/mono，n_samples 采样点）。
 * lights/count 为本机已配置灯表（房间名随请求上送，供主机槽位匹配）。
 * 成功拿到响应（无论是否有效指令）返回 ESP_OK；网络/协议失败返回错误码。 */
esp_err_t asr_client_recognize(const int16_t *pcm, int n_samples,
                              const light_cfg_t *lights, int count,
                              asr_result_t *out);

/* 统计（线程可读）。 */
void asr_client_get_stats(asr_client_stats_t *out);

/* 当前缓存主机状态（不发起网络操作），供串口/Web 状态展示。 */
void asr_client_get_host(asr_server_t *out);

#ifdef __cplusplus
}
#endif
