/*
 * vc_frontend.h — 离线指令模型的音频前端（与 pipeline/features.py 严格同参）
 *
 * 链路：int16 PCM(16k/mono) -> 预加重 -> Hamming 加窗 -> 256 点实 FFT ->
 *       40 维 log-Mel -> frame CMVN（逐帧减跨带均值，整句 std 归一化）-> 按 32 帧桶补齐。
 *
 * 参数表来自 fbank_tables.h / model_info.h，禁止手抄。
 * 本模块为单任务设计：内部静态缓冲，不要在多个任务里并发调用。
 */
#ifndef VC_FRONTEND_H
#define VC_FRONTEND_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 输出缓冲容量：VC_INPUT_T 帧 × VC_INPUT_F 维（见 model_info.h）。 */
#define VC_FEAT_MAX_FRAMES  576
#define VC_FEAT_DIM         40

/*
 * 提取一句完整语音的 Fbank 特征。
 *
 * @param samples   16kHz 单声道 int16 PCM（一句，已去端点；可含句首句尾少量静音）
 * @param n_samples 采样点数；<=0 返回 -1
 * @param out       输出特征缓冲，至少 VC_FEAT_MAX_FRAMES × VC_FEAT_DIM 个 float，
 *                  行优先 [frames][40]，已完成 CMVN 与按桶补齐
 * @param out_frames 出参：补齐后的帧数（已按 VC_INPUT_BUCKET 对齐，封顶 VC_INPUT_T）
 * @return 0 成功；-1 参数/内存错误；-2 音频过短（不足一帧）；-4 PSRAM 分配失败
 */
int vc_frontend_extract(const int16_t *samples, size_t n_samples,
                        float *out, int *out_frames);

/* 上一句归一化前的电平诊断：RMS dBFS 与峰值（线性 0..1），供日志判断小声/直流。 */
float vc_frontend_last_rms_db(void);
float vc_frontend_last_peak(void);

#ifdef __cplusplus
}
#endif

#endif /* VC_FRONTEND_H */
