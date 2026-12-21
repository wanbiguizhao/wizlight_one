/*
 * vc_endpoint.c — 能量 VAD 状态机（对齐 s7_mic_infer.py::Endpointer）
 */
#include "vc_endpoint.h"

#include <math.h>
#include <string.h>
#include "esp_heap_caps.h"

#define EP_STATE_SILENCE 0
#define EP_STATE_SPEECH  1

#define DB(x) (20.0f * log10f((x) > 1e-12f ? (x) : 1e-12f))

static float ep_frame_db(const int16_t *f, int len)
{
    double s = 0.0;
    for (int i = 0; i < len; i++) {
        double v = (double)f[i] / 32768.0;
        s += v * v;
    }
    float rms = (float)sqrt(s / (double)len);
    return DB(rms);
}

static float ep_threshold(const vc_endpoint_t *ep)
{
    if (ep->noise_db < -1e30f) return VC_EP_FLOOR_DB;
    float thr = ep->noise_db + VC_EP_MARGIN_DB;
    return thr < VC_EP_FLOOR_DB ? VC_EP_FLOOR_DB : thr;
}

static void ep_update_noise(vc_endpoint_t *ep, float db)
{
    if (ep->noise_db < -1e30f) { ep->noise_db = db; return; }
    /* 下降快、上升慢，避免被一句话带跑 */
    float alpha = (db < ep->noise_db) ? 0.05f : 0.005f;
    ep->noise_db = (1.0f - alpha) * ep->noise_db + alpha * db;
}

void vc_endpoint_init(vc_endpoint_t *ep, int16_t *out, int out_cap)
{
    memset(ep, 0, sizeof(*ep));
    ep->noise_db = -1e31f;
    ep->calib_left = VC_EP_CALIB_MS / 10;
    ep->out = out;
    ep->out_cap = out_cap;

    /* 预录环形缓冲（20 帧 × 160 点 int）与整句段缓冲（5.76 s int16）放 PSRAM。 */
    int pre_frames = VC_EP_PRE_ROLL_MS / 10;
    ep->pre_roll = (int (*)[VC_EP_FRAME_LEN])heap_caps_malloc(
        pre_frames * VC_EP_FRAME_LEN * sizeof(int),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ep->seg = (int16_t *)heap_caps_malloc(
        VC_EP_MAX_UTT_MS * VC_EP_SAMPLE_RATE / 1000 * sizeof(int16_t),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

void vc_endpoint_reset(vc_endpoint_t *ep)
{
    ep->state = EP_STATE_SILENCE;
    ep->hot = 0;
    ep->sil = 0;
    ep->seg_n = 0;
}

void vc_endpoint_deinit(vc_endpoint_t *ep)
{
    if (!ep) return;
    if (ep->pre_roll) { heap_caps_free(ep->pre_roll); ep->pre_roll = NULL; }
    if (ep->seg)      { heap_caps_free(ep->seg);      ep->seg = NULL; }
}

static int ep_finish(vc_endpoint_t *ep, int trim_frames)
{
    int frames = ep->seg_n - trim_frames * VC_EP_FRAME_LEN;
    if (frames < 0) frames = 0;

    /* 最短句长过滤 */
    int min_samples = VC_EP_MIN_SPEECH_MS * VC_EP_SAMPLE_RATE / 1000;
    if (frames < min_samples) {
        vc_endpoint_reset(ep);
        return 0;
    }

    int copy = frames;
    if (copy > ep->out_cap) copy = ep->out_cap;
    memcpy(ep->out, ep->seg, (size_t)copy * sizeof(int16_t));

    /* 段尾留 100ms 进预录，防紧跟的后半句丢字头 */
    int tail_frames = 100 / 10;
    if (tail_frames > ep->seg_n / VC_EP_FRAME_LEN)
        tail_frames = ep->seg_n / VC_EP_FRAME_LEN;
    ep->pre_head = 0;
    ep->pre_count = tail_frames;
    for (int i = 0; i < tail_frames; i++)
        memcpy(ep->pre_roll[i],
               ep->seg + ep->seg_n - tail_frames * VC_EP_FRAME_LEN + i * VC_EP_FRAME_LEN,
               VC_EP_FRAME_LEN * sizeof(int16_t));

    vc_endpoint_reset(ep);
    return copy;
}

int vc_endpoint_feed(vc_endpoint_t *ep, const int16_t *data, int n)
{
    int consumed = 0;
    int out_samples = 0;

    while (consumed + VC_EP_FRAME_LEN <= n) {
        const int16_t *frame = data + consumed;
        consumed += VC_EP_FRAME_LEN;
        float db = ep_frame_db(frame, VC_EP_FRAME_LEN);

        /* 预录环形缓冲写入（覆盖最老的帧） */
        int cap = VC_EP_PRE_ROLL_MS / 10;
        memcpy(ep->pre_roll[ep->pre_head], frame, VC_EP_FRAME_LEN * sizeof(int16_t));
        ep->pre_head = (ep->pre_head + 1) % cap;
        if (ep->pre_count < cap) ep->pre_count++;

        /* 校准期：只统计电平，不做检测 */
        if (ep->calib_left > 0) {
            ep->calib_left--;
            ep_update_noise(ep, db);
            continue;
        }

        float thr = ep_threshold(ep);

        if (ep->state == EP_STATE_SILENCE) {
            if (db > thr) ep->hot++; else { ep->hot = 0; ep_update_noise(ep, db); }

            if (ep->hot >= 3) {
                /* 触发帧已在预录里，把缓冲里的帧按时间顺序整体作为段头 */
                ep->state = EP_STATE_SPEECH;
                ep->seg_n = 0;
                int start = (ep->pre_head - ep->pre_count + cap) % cap;
                for (int i = 0; i < ep->pre_count; i++) {
                    int idx = (start + i) % cap;
                    memcpy(ep->seg + ep->seg_n, ep->pre_roll[idx], VC_EP_FRAME_LEN * sizeof(int16_t));
                    ep->seg_n += VC_EP_FRAME_LEN;
                }
                ep->hot = 0;
                ep->sil = 0;
            }
            continue;
        }

        /* SPEECH：追加帧 */
        int seg_cap = VC_EP_MAX_UTT_MS * VC_EP_SAMPLE_RATE / 1000;
        if (ep->seg_n + VC_EP_FRAME_LEN <= seg_cap) {
            memcpy(ep->seg + ep->seg_n, frame, VC_EP_FRAME_LEN * sizeof(int16_t));
            ep->seg_n += VC_EP_FRAME_LEN;
        }
        if (db < thr) ep->sil++; else ep->sil = 0;

        int end_frames = VC_EP_END_SIL_MS / 10;
        int max_samples = VC_EP_MAX_UTT_MS * VC_EP_SAMPLE_RATE / 1000;

        if (ep->sil >= end_frames) {
            out_samples = ep_finish(ep, ep->sil);
            if (out_samples > 0) return out_samples;
        } else if (ep->seg_n >= max_samples) {
            out_samples = ep_finish(ep, 0);
            if (out_samples > 0) return out_samples;
        }
    }
    return 0;
}
