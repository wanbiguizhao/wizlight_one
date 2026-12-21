/*
 * vc_endpoint.h — 自定义模型链路的端点检测（能量 VAD 状态机）
 *
 * 对齐 pipeline/s7_mic_infer.py::Endpointer：
 *   SILENCE（攒前置预录 + 校准噪声底）-> SPEECH（累计语音）-> 判停出段 -> SILENCE。
 * 起句：连续 3 帧超过阈值；判停：连续 end_silence_ms 帧低于阈值；
 * 最长句到 max_frames 强制出段；过短（< min_speech_ms）丢弃。
 *
 * 输入是 16kHz int16 PCM，内部按 10ms（160 点）一帧分帧。
 */
#ifndef VC_ENDPOINT_H
#define VC_ENDPOINT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VC_EP_SAMPLE_RATE   16000
#define VC_EP_FRAME_LEN     160          /* 10 ms */
#define VC_EP_PRE_ROLL_MS   200           /* 前置预录，防吞字头 */
#define VC_EP_MIN_SPEECH_MS 250           /* 短于此长度丢弃 */
#define VC_EP_END_SIL_MS    300           /* 判停静音时长 */
#define VC_EP_MAX_UTT_MS    5760          /* 最长句 5.76 s（对齐 576 帧上限） */
#define VC_EP_MARGIN_DB     10.0f         /* 噪声底之上的裕量 */
#define VC_EP_FLOOR_DB      -55.0f        /* 阈值地板 dBFS */
#define VC_EP_CALIB_MS      500           /* 开机校准时长 */

typedef struct {
    /* 内部状态，调用方不要直接读写 */
    int      state;
    int      hot;
    int      sil;
    int      calib_left;
    float    noise_db;
    int      pre_head;                       /* 预录环形缓冲写指针 */
    int      pre_count;                      /* 预录已存帧数（<= 预录容量） */
    /* 大缓冲放 PSRAM（seg ≈ 122 KB，pre_roll ≈ 6.4 KB），不占内部 DRAM。 */
    int      (*pre_roll)[VC_EP_FRAME_LEN];
    int16_t *seg;
    int      seg_n;
    int16_t *out;
    int      out_cap;
} vc_endpoint_t;

/* 初始化状态机。out 为出段拷贝缓冲（调用方持有），out_cap 为其 int16 容量。 */
void vc_endpoint_init(vc_endpoint_t *ep, int16_t *out, int out_cap);

/*
 * 喂一段任意长度 int16 PCM。
 * 出段时把整句 int16 拷贝到 ep->out，返回出段采样点数；0 = 本段无出段。
 * 可在循环里反复调用；一次 feed 可能出 0..n 段。
 */
int vc_endpoint_feed(vc_endpoint_t *ep, const int16_t *data, int n);

/* 复位到静音态（换句/超时后调用）。 */
void vc_endpoint_reset(vc_endpoint_t *ep);

/* 释放 PSRAM 大缓冲（仅在端点检测生命周期结束时调用；重复初始化前先 deinit）。 */
void vc_endpoint_deinit(vc_endpoint_t *ep);

#ifdef __cplusplus
}
#endif

#endif /* VC_ENDPOINT_H */
