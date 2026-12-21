/*
 * vc_frontend.c — 离线指令模型前端（对齐 pipeline/features.py::fbank / cmvn_normalize）
 *
 * 与 Python 侧逐项对应：
 *   预加重  y[0]=x[0]; y[t]=x[t]-preemph*x[t-1]
 *   加窗    frames * hamming_window(400)
 *   FFT     rfft 512（实序列，下面用 256 点 DFT 直接取 257 个单边 bin）
 *   功率    (Re²+Im²) / n_fft
 *   Mel     40 个三角滤波器，边界表见 fbank_tables.h
 *   取对数 ln(max(mel, log_eps))
 *   CMVN    frame 模式：centered = feat - feat.mean(axis=1)；scale = centered.std()+eps；
 *           normed = centered/scale（与 features.py::cmvn_normalize 的 frame 分支一致）
 *   补桶    有效帧数向上取整到 32 帧；frame 模式下静音归一化值为 0（见文档 §5.2）
 */
#include "vc_frontend.h"

#include <math.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "fbank_tables.h"
#include "model_info.h"

/* 单边谱 bin 数 = n_fft/2 + 1 */
#define N_BINS    VC_FBANK_NUM_BINS
#define WIN       VC_FBANK_WIN_LENGTH
#define HOP       VC_FBANK_HOP_LENGTH
#define N_FFT     VC_FBANK_FFT_SIZE
#define N_MELS    VC_FBANK_NUM_MELS

/* 加窗后工作缓冲（400 点）。 */
static float g_win[WIN];

/* 512 点复数 FFT 的工作缓冲（静态复用，避免每帧在栈/PSRAM 重复分配）。 */
static float g_fft_re[N_FFT];
static float g_fft_im[N_FFT];

/* 上一句的电平诊断（dBFS / 峰值归一前），供上层日志判断是否小声/直流过大。 */
static float g_last_rms_db = -1e30f;
static float g_last_peak = 0.0f;

float vc_frontend_last_rms_db(void) { return g_last_rms_db; }
float vc_frontend_last_peak(void) { return g_last_peak; }

/* 位反转重排。 */
static void vc_bit_reverse(float *re, float *im, int n)
{
    for (int i = 0, j = 0; i < n; i++) {
        if (j > i) {
            float tr = re[i]; re[i] = re[j]; re[j] = tr;
            float ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
        int bit = n >> 1;
        while (bit && (j & bit)) { j ^= bit; bit >>= 1; }
        j ^= bit;
    }
}

/*
 * 512 点 radix-2 迭代 FFT（逆变换方向约定与 ncnn/参考一致：旋转因子取负角度，
 * 与 Python rfft(windowed, 512) 对齐）。输入窗长 400，补零到 N_FFT=512。
 * 结果写到 re_out / im_out 的前 N_BINS 个单边 bin。
 */
static void vc_dft_half(const float *win, int n, float *re_out, float *im_out)
{
    for (int i = 0; i < N_FFT; i++) {
        g_fft_re[i] = (i < n) ? win[i] : 0.0f;
        g_fft_im[i] = 0.0f;
    }
    vc_bit_reverse(g_fft_re, g_fft_im, N_FFT);

    for (int len = 2; len <= N_FFT; len <<= 1) {
        float ang = -2.0f * (float)M_PI / (float)len;
        float wr = cosf(ang), wi = sinf(ang);
        int half = len >> 1;
        for (int i = 0; i < N_FFT; i += len) {
            float cur_wr = 1.0f, cur_wi = 0.0f;
            for (int j = 0; j < half; j++) {
                float u_re = g_fft_re[i + j];
                float u_im = g_fft_im[i + j];
                float v_re = g_fft_re[i + j + half] * cur_wr
                           - g_fft_im[i + j + half] * cur_wi;
                float v_im = g_fft_re[i + j + half] * cur_wi
                           + g_fft_im[i + j + half] * cur_wr;
                g_fft_re[i + j] = u_re + v_re;
                g_fft_im[i + j] = u_im + v_im;
                g_fft_re[i + j + half] = u_re - v_re;
                g_fft_im[i + j + half] = u_im - v_im;
                float nwr = cur_wr * wr - cur_wi * wi;
                cur_wi = cur_wr * wi + cur_wi * wr;
                cur_wr = nwr;
            }
        }
    }

    for (int k = 0; k < N_BINS; k++) {
        re_out[k] = g_fft_re[k];
        im_out[k] = g_fft_im[k];
    }
}

int vc_frontend_extract(const int16_t *samples, size_t n_samples,
                        float *out, int *out_frames)
{
    if (!samples || n_samples == 0 || !out || !out_frames) return -1;

    /* 样本数不足以起一帧 */
    if (n_samples < WIN) return -2;

    /* 大缓冲放 PSRAM：x/y 各约 362 KB，feat 约 90 KB，内部 DRAM 放不下。
     * 单任务调用，惰性分配；容量 = VC_FEAT_MAX_FRAMES 帧 × hop + win。 */
    static float *x = NULL;
    static float *y = NULL;
    static float *feat = NULL;
    size_t raw_cap = VC_FEAT_MAX_FRAMES * HOP + WIN;
    if (!x) x = (float *)heap_caps_malloc(raw_cap * sizeof(float),
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!y) y = (float *)heap_caps_malloc(raw_cap * sizeof(float),
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!feat) feat = (float *)heap_caps_malloc(VC_FEAT_MAX_FRAMES * N_MELS * sizeof(float),
                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!x || !y || !feat) return -4;

    /* 转 float32，归一化到 [-1, 1]（与 PC 侧 clip 口径一致） */
    size_t n = n_samples;
    if (n > raw_cap) n = raw_cap;
    if (n == 0) return -2;
    for (size_t i = 0; i < n; i++) {
        float v = (float)samples[i] / 32768.0f;
        if (v > 1.0f) v = 1.0f;
        if (v < -1.0f) v = -1.0f;
        x[i] = v;
    }

    /* 去直流（对齐 s7_mic_infer.py::Endpointer._finish 的 remove_dc：整句减均值）。
     * INMP441 I2S 直采常带直流偏置，不去会留在预加重低频段并抬高 Mel 谱底。 */
    float dc = 0.0f;
    for (size_t i = 0; i < n; i++) dc += x[i];
    dc /= (float)n;
    for (size_t i = 0; i < n; i++) x[i] -= dc;

    /* 整句峰值归一到 0.5（-6 dBFS），对齐 s7::normalize_utterance：纯缩放不削波；
     * 近静音（峰值 <1e-6 或 RMS < -60 dBFS）不放大，免得把噪声抬成信号。
     * frame-CMVN 虽去掉整体电平，但小声样本 log-Mel 会压到 1e-10 平底，
     * 房间头最容易先掉置信度，这里先把电平救回 s7 同一刻度。 */
    float peak = 0.0f, rms_sq = 0.0f;
    for (size_t i = 0; i < n; i++) {
        float a = fabsf(x[i]);
        if (a > peak) peak = a;
        rms_sq += x[i] * x[i];
    }
    float rms_db = 20.0f * log10f(sqrtf(rms_sq / (float)n) + 1e-12f);
    if (peak > 1e-6f && rms_db >= -60.0f) {
        float g = 0.5f / peak;
        for (size_t i = 0; i < n; i++) x[i] *= g;
    }
    g_last_rms_db = rms_db;
    g_last_peak = peak;

    /* 预加重（在 float 域做，避免 int16 截断） */
    y[0] = x[0];
    for (size_t i = 1; i < n; i++)
        y[i] = x[i] - VC_FBANK_PREEMPH * x[i - 1];

    /* 帧数：1 + (n - win) / hop，封顶 VC_INPUT_T */
    int n_frames = 1 + (int)((n - WIN) / HOP);
    if (n_frames < 1) n_frames = 1;
    if (n_frames > VC_INPUT_T) n_frames = VC_INPUT_T;

    float re[N_BINS], im[N_BINS];

    for (int f = 0; f < n_frames; f++) {
        const float *frame = &y[(size_t)f * HOP];
        /* 加 Hamming 窗（窗表 400 点） */
        for (int t = 0; t < WIN; t++) g_win[t] = frame[t] * vc_fbank_window[t];
        vc_dft_half(g_win, WIN, re, im);

        /* 功率谱 = (Re²+Im²)/n_fft */
        float power[N_BINS];
        for (int b = 0; b < N_BINS; b++)
            power[b] = (re[b] * re[b] + im[b] * im[b]) / (float)N_FFT;

        /* Mel 三角滤波（左闭右闭），边界表来自 features.py 导出 */
        for (int m = 0; m < N_MELS; m++) {
            int l = vc_mel_left[m];
            int c = vc_mel_center[m];
            int r = vc_mel_right[m];
            float acc = 0.0f;
            for (int b = l; b <= c; b++) {
                float w = (c > l) ? (float)(b - l) / (float)(c - l) : 1.0f;
                acc += power[b] * w;
            }
            for (int b = c + 1; b <= r; b++) {
                float w = (r > c) ? (float)(r - b) / (float)(r - c) : 1.0f;
                acc += power[b] * w;
            }
            feat[(size_t)f * N_MELS + m] = acc;
        }
        /* ln(max(mel, log_eps)) */
        for (int m = 0; m < N_MELS; m++) {
            if (feat[(size_t)f * N_MELS + m] < VC_FBANK_LOG_EPS)
                feat[(size_t)f * N_MELS + m] = VC_FBANK_LOG_EPS;
            feat[(size_t)f * N_MELS + m] = logf(feat[(size_t)f * N_MELS + m]);
        }
    }

    /* ---- frame CMVN（对齐 features.py::cmvn_normalize 的 frame 分支）----
     * centered = feat - 每帧跨带均值；scale = centered 整句 std + eps；
     * normed = centered / scale。frame 模式下静音帧归一化后为全 0，补 0 即补静音。
     * centered ≈ 90 KB，同样放 PSRAM（静态惰性分配）。 */
    static float *centered = NULL;
    if (!centered) centered = (float *)heap_caps_malloc(
        VC_FEAT_MAX_FRAMES * N_MELS * sizeof(float),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!centered) return -4;
    double sum_all = 0.0;
    double sum_sq = 0.0;
    int total = 0;

    for (int f = 0; f < n_frames; f++) {
        double row_mean = 0.0;
        for (int m = 0; m < N_MELS; m++) row_mean += feat[(size_t)f * N_MELS + m];
        row_mean /= (double)N_MELS;
        for (int m = 0; m < N_MELS; m++) {
            centered[(size_t)f * N_MELS + m] = feat[(size_t)f * N_MELS + m] - (float)row_mean;
            sum_all += centered[(size_t)f * N_MELS + m];
            sum_sq += (double)centered[(size_t)f * N_MELS + m] * centered[(size_t)f * N_MELS + m];
            total++;
        }
    }
    double mean = sum_all / (double)total;
    double var = sum_sq / (double)total - mean * mean;
    if (var < 0.0) var = 0.0;
    float scale = (float)sqrt(var) + VC_FBANK_CMVN_EPS;

    /* 按 32 帧桶补齐（frame 模式补 0 = 归一化静音值） */
    int bucket = VC_INPUT_BUCKET;
    int t = n_frames;
    if (bucket > 1) {
        t = ((n_frames + bucket - 1) / bucket) * bucket;
        if (t > VC_INPUT_T) t = VC_INPUT_T;
    }
    if (t < 1) t = 1;

    for (int f = 0; f < t; f++) {
        if (f < n_frames) {
            for (int m = 0; m < N_MELS; m++)
                out[(size_t)f * N_MELS + m] = centered[(size_t)f * N_MELS + m] / scale;
        } else {
            /* frame CMVN：静音归一化值 = 0 */
            memset(&out[(size_t)f * N_MELS], 0, N_MELS * sizeof(float));
        }
    }
    *out_frames = t;
    return 0;
}
