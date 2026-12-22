/*
 * rec_upload.h — 录音上传（HTTP 单播 + PSRAM 有界离线队列）
 *
 * 独立任务消费 rec_capture 移交的 clip：
 *   等 WiFi -> rec_discovery_resolve（缓存健康检查/广播重发现）
 *   -> multipart POST /api/v1/clips（meta JSON + WAV）
 *   -> 失败重试 3 次退避（1/2/4s）；仍失败回队首，30s 后再试。
 *
 * 队列上限 REC_QUEUE_MAX（默认 8）：队满丢最旧并计数；断电即失（D5）。
 * 语音识别/控灯永不因上传阻塞：入队只是指针移交（音频任务内 O(1)）。
 */
#pragma once
#include <stdint.h>
#include "sdkconfig.h"
#include "esp_err.h"
#include "rec_capture.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifdef CONFIG_WIZREC_QUEUE_MAX
#define REC_QUEUE_MAX CONFIG_WIZREC_QUEUE_MAX
#else
#define REC_QUEUE_MAX 8
#endif

typedef struct {
    uint32_t uploaded;            /* 成功段数（含服务器判重） */
    uint32_t failed;              /* 重试耗尽回队次数 */
    uint32_t dropped;             /* 队满丢最旧次数 */
    uint32_t rejected;            /* 服务器 4xx 拒收（数据问题，不再重试） */
    uint32_t last_ok_ms;          /* 最近成功上传的设备时钟（ms） */
    char     last_err[48];        /* 最近一次错误摘要 */
} rec_upload_stats_t;

/* 启动上传任务并把 rec_capture 的 sink 接到入队口。 */
esp_err_t rec_upload_start(void);

/* 收段入队（所有权转移；队满丢最旧）。由 rec_capture 在音频任务调用。 */
void rec_upload_sink(rec_clip_t *clip);

/* 统计（queued 为当前队列深度，实时读取）。 */
void rec_upload_get_stats(rec_upload_stats_t *out);
uint32_t rec_upload_queued(void);

#ifdef __cplusplus
}
#endif