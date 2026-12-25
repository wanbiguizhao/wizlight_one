/*
 * rec_capture.h — 语音指令录音截取（数据采集链路，见 docs/voice-upload-requirements.md）
 *
 * 从语音主循环旁路 tap PCM（不额外开 I2S 通道）：
 *   - 常备 pre-roll 环形缓冲（320ms），唤醒命中时回溯拷贝，防指令首字被截；
 *   - 能量 VAD 截尾：语音 >=250ms 后连续静音 800ms 自动收段；
 *     10s 硬上限截断（truncated）；5s 内无有效语音则丢弃（误唤醒空段）；
 *   - 收段封装 WAV（PCM 16k/16bit/mono，44 字节头与 PCM 同一块 PSRAM），
 *     经 sink 回调移交上传队列（所有权转移，sink 负责 rec_clip_free）。
 *
 * 两种入段方式：
 *   1) 实时截取：begin() -> tap()... -> 自动收段 / finish()（espsr / wake_ncnn / asr 后端）
 *   2) 整段提交：submit()（legacy ncnn 链路，vc_endpoint 已切好句）
 *
 * 线程约定：tap/begin/mark/finish/submit 只允许语音主循环单线程调用；
 * 配置开关与统计读取可跨线程（标志位/计数为 informational）。
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define REC_SAMPLE_RATE   16000
#define REC_PRE_ROLL_MS   320     /* 回溯预录，防吞指令字头（D4：唤醒词本体不入 clip） */
#define REC_MAX_MS        10000   /* 单段硬上限，超出截断并打 truncated */
#define REC_END_SIL_MS    800     /* 判停静音；必须 ≥ VC_EP_END_SIL_MS，让识别先出段、退出分支统一收尾 */
#define REC_MIN_SPEECH_MS 250     /* 有效语音下限，低于丢弃 */
#define REC_NO_SPEECH_MS  5000    /* 开始后这么久仍无有效语音 -> 丢弃（对齐命令窗口） */

#define REC_POLICY_ALL        0   /* 每次唤醒都收（含拒识/误唤醒难例，D2 默认） */
#define REC_POLICY_RECOGNIZED 1   /* 仅识别成功的段 */

/* 识别侧预标注（随 clip 上传，服务器填入 pre_label，人工只做校对） */
typedef struct {
    bool  recognized;             /* 识别侧是否命中有效指令 */
    char  mn_text[64];            /* espsr：MultiNet 拼音串；ncnn 留空 */
    int   cmd_id;                 /* espsr：命令 id；ncnn 填 -1 */
    char  room[24];               /* 映射出的房间名（中文/拼音，可为空） */
    int   action;                 /* espsr：light_action_t；ncnn 填 -1 */
    int   arg;                    /* espsr：动作参数 */
    int   room_id;                /* ncnn 三头原始 id（espsr 填 -1） */
    int   action_id;
    int   param_id;
    float conf;                   /* ncnn：三头最小置信度 */
} rec_label_t;

/* 一段待上传 clip：wav 为 44 字节 RIFF 头 + PCM，同一块 PSRAM。
 * sink 收到后持有所有权，处理完必须 rec_clip_free()。 */
typedef struct {
    void       *wav;
    size_t      bytes;            /* 44 + PCM 字节数 */
    char        clip_id[32];      /* <mac后6位hex>_<boot4位>_<seq4位> */
    char        backend[16];      /* espsr / wake_ncnn / asr（legacy: ncnn） */
    char        trigger[16];      /* hiesp=唤醒触发 cont=窗口内续句 vad=常开切句 */
    uint32_t    dev_ms;           /* 设备单调时钟（段起点，无 RTC，仅相对参考） */
    uint32_t    dur_ms;
    bool        truncated;        /* 命中 10s 硬上限被截断 */
    rec_label_t label;
} rec_clip_t;

typedef void (*rec_sink_fn)(rec_clip_t *clip);

/* 运行时配置（NVS 独立 key，不动 sys_cfg_t 布局） */
#define REC_CFG_MAGIC 0x52454331  /* "REC1" */
typedef struct {
    uint32_t magic;
    bool     enable;
    uint8_t  policy;              /* REC_POLICY_* */
    uint8_t  _pad[3];
} rec_cfg_t;

typedef struct {
    uint32_t captured;            /* 实时截取收段数（含被策略丢弃前） */
    uint32_t submitted;           /* 整段提交数 */
    uint32_t dropped_short;       /* 语音不足丢弃 */
    uint32_t dropped_policy;      /* recognized 策略丢弃 */
    uint32_t alloc_fail;          /* PSRAM 分配失败放弃 */
} rec_capture_stats_t;

/* 初始化：读 NVS 配置/.boot 计数、分配 pre-roll 环形缓冲。backend 为短名。 */
esp_err_t rec_capture_init(const char *backend);

/* 注册收段出口（上传队列）。未注册时收段直接丢弃释放。 */
void rec_capture_set_sink(rec_sink_fn fn);

/* 旁路喂 PCM（AFE 输出或 I2S 块）。常更新 pre-roll；截取中累积并做静音判停。 */
void rec_capture_tap(const int16_t *pcm, int n);

/* 开始实时截取（唤醒命中/窗口续句）。已在截取则先收上一段。 */
void rec_capture_begin(const char *trigger);

/* 当前是否在截取（主循环据此在命令窗口内续段）。 */
bool rec_capture_active(void);

/* 给当前段打识别预标注（MultiNet 命中 / ncnn 出段后调用）。
 * 若段已被采集 VAD 收段入队（识别结果回来晚于封盘），标签回写该已入队 clip；
 * 否则写入在途段，收段时随封盘拷贝。 */
void rec_capture_mark(const rec_label_t *label);

/* 强制收段（命令窗口超时等）。 */
void rec_capture_finish(void);

/* 整段提交（ncnn 常开后端：vc_endpoint 出段拷贝，自带 pre-roll/尾音）。 */
void rec_capture_submit(const int16_t *pcm, int n, const char *trigger,
                        const rec_label_t *label);

void rec_capture_get_cfg(rec_cfg_t *out);
void rec_capture_set_enable(bool en);      /* 立即生效并写 NVS */
void rec_capture_set_policy(uint8_t policy);
void rec_capture_get_stats(rec_capture_stats_t *out);

/* 释放 clip（wav 在 PSRAM）。上传任务处理完调用。 */
void rec_clip_free(rec_clip_t *clip);

#ifdef __cplusplus
}
#endif