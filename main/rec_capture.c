/*
 * rec_capture.c — 语音指令录音截取实现
 *
 * 内存预算（全部 PSRAM，内部 RAM 只放状态结构）：
 *   pre-roll 环形缓冲 320ms ≈ 10KB（常驻）
 *   截取缓冲 44 + 10s×32KB/s ≈ 313KB（仅截取/排队期间存在，收段移交上传队列）
 *
 * 静音判停：160 点（10ms）一帧增量能量，阈值 = max(噪声底 EMA + 10dB, -50dBFS)。
 * pre-roll 拷贝不参与判停（里面可能带唤醒词尾音，避免误判提前收段）。
 */
#include "rec_capture.h"

#include <stdio.h>
#include <string.h>
#include <math.h>
#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_mac.h"
#include "nvs.h"

static const char *TAG = "REC_CAP";

#define NS           "store"
#define KEY_CFG      "rec"
#define KEY_BOOT     "recboot"

#define FRAME_LEN    160                       /* 10 ms */
#define PRE_SAMPLES  (REC_PRE_ROLL_MS * REC_SAMPLE_RATE / 1000)
#define MAX_SAMPLES  (REC_MAX_MS * REC_SAMPLE_RATE / 1000)
#define WAV_HDR_LEN  44

static bool        s_inited   = false;
static rec_cfg_t   s_cfg;
static char        s_backend[16];
static char        s_mac6[8];                  /* mac 后 3 字节 hex */
static uint32_t    s_boot     = 0;
static uint32_t    s_seq      = 0;
static rec_sink_fn s_sink     = NULL;

static int16_t    *s_pre      = NULL;          /* pre-roll 环形（样本级） */
static int         s_pre_pos  = 0;             /* 下一写入位置 */
static int         s_pre_fill = 0;             /* 已存样本数 <= PRE_SAMPLES */

/* 当前截取段 */
static uint8_t    *s_buf      = NULL;          /* WAV_HDR_LEN + PCM */
static int         s_cap_n    = 0;             /* 已录样本数（含 pre-roll 拷贝） */
static bool        s_active   = false;
static bool        s_trunc    = false;
static uint32_t    s_dev_ms   = 0;
static char        s_trigger[16];
static rec_label_t s_label;

/* 最近一段实时链路已入队 clip 的句柄：主机识别结果回来可能晚于采集 VAD
 * 收段，mark() 需要回写这个已入队段的标签。仅记录指针，不持有所有权；
 * clip 在任意路径释放都会经 rec_clip_free() 清掉本句柄。 */
static rec_clip_t *s_last_clip = NULL;

/* 静音判停状态（只对 live 样本计数） */
static int64_t     s_f_acc    = 0;             /* 帧内平方和（跨 tap 累积） */
static int         s_f_n      = 0;
static float       s_noise_db = -60.0f;
static int         s_speech_ms = 0;
static int         s_sil_ms   = 0;
static int         s_live_ms  = 0;

static rec_capture_stats_t s_stats;

/* ---------- 工具 ---------- */

static void cfg_load(void)
{
    memset(&s_cfg, 0, sizeof(s_cfg));
    s_cfg.magic  = REC_CFG_MAGIC;
#ifdef CONFIG_WIZREC_ENABLE
    s_cfg.enable = true;                       /* Kconfig 首次默认；NVS 有值则覆盖 */
#else
    s_cfg.enable = false;
#endif
    s_cfg.policy =
#ifdef CONFIG_WIZREC_POLICY_RECOGNIZED
        REC_POLICY_RECOGNIZED;
#else
        REC_POLICY_ALL;
#endif

    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        rec_cfg_t tmp;
        size_t len = sizeof(tmp);
        if (nvs_get_blob(h, KEY_CFG, &tmp, &len) == ESP_OK &&
            len == sizeof(tmp) && tmp.magic == REC_CFG_MAGIC) {
            s_cfg = tmp;
        }
        nvs_close(h);
    }
}

static void cfg_save(void)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_blob(h, KEY_CFG, &s_cfg, sizeof(s_cfg)) == ESP_OK) nvs_commit(h);
    nvs_close(h);
}

static uint32_t boot_bump(void)
{
    uint32_t v = 0;
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_get_u32(h, KEY_BOOT, &v);
        v++;
        if (nvs_set_u32(h, KEY_BOOT, v) == ESP_OK) nvs_commit(h);
        nvs_close(h);
    }
    return v;
}

static void wav_header(uint8_t *p, uint32_t pcm_bytes)
{
    uint32_t sr = REC_SAMPLE_RATE, byte_rate = sr * 2, riff = 36 + pcm_bytes;
    uint16_t fmt = 1, ch = 1, bits = 16, align = 2;
    memcpy(p, "RIFF", 4);            memcpy(p + 4,  &riff, 4);
    memcpy(p + 8, "WAVEfmt ", 8);
    uint32_t fmt_len = 16;           memcpy(p + 16, &fmt_len, 4);
    memcpy(p + 20, &fmt, 2);         memcpy(p + 22, &ch, 2);
    memcpy(p + 24, &sr, 4);          memcpy(p + 28, &byte_rate, 4);
    memcpy(p + 32, &align, 2);       memcpy(p + 34, &bits, 2);
    memcpy(p + 36, "data", 4);       memcpy(p + 40, &pcm_bytes, 4);
}

void rec_clip_free(rec_clip_t *clip)
{
    if (!clip) return;
    if (s_last_clip == clip) s_last_clip = NULL;   /* 释放即失效，避免悬空 */
    if (clip->wav) heap_caps_free(clip->wav);
    free(clip);
}

/* 收段公共出口：政策过滤 -> 组 clip -> sink（所有权转移）。buf 为 PSRAM。
 * track=true（实时链路）时记录 clip 句柄，供事后 mark() 回写标签；
 * submit() 整段提交标签已定型，传 false。 */
static void emit(uint8_t *buf, int n_samples, bool truncated,
                 const char *trigger, const rec_label_t *label, uint32_t dev_ms,
                 bool track)
{
    if (s_cfg.policy == REC_POLICY_RECOGNIZED && !label->recognized) {
        s_stats.dropped_policy++;
        heap_caps_free(buf);
        return;
    }
    uint32_t pcm_bytes = (uint32_t)n_samples * 2;
    wav_header(buf, pcm_bytes);

    rec_clip_t *clip = calloc(1, sizeof(rec_clip_t));
    if (!clip) {
        s_stats.alloc_fail++;
        heap_caps_free(buf);
        return;
    }
    clip->wav       = buf;
    clip->bytes     = WAV_HDR_LEN + pcm_bytes;
    clip->dev_ms    = dev_ms;
    clip->dur_ms    = (uint32_t)(n_samples / (REC_SAMPLE_RATE / 1000));
    clip->truncated = truncated;
    clip->label     = *label;
    snprintf(clip->clip_id, sizeof(clip->clip_id), "%s_%04u_%04u",
             s_mac6, (unsigned)(s_boot % 10000), (unsigned)(s_seq % 10000));
    s_seq++;
    strncpy(clip->backend, s_backend, sizeof(clip->backend) - 1);
    strncpy(clip->trigger, trigger ? trigger : "?", sizeof(clip->trigger) - 1);

    if (track) s_last_clip = clip;

    ESP_LOGI(TAG, "clip %s: %u ms%s 识别=%s -> upload queue",
             clip->clip_id, (unsigned)clip->dur_ms,
             truncated ? " (truncated)" : "",
             label->recognized ? "已识别" : "拒识");

    if (s_sink) {
        s_sink(clip);                          /* 所有权移交，sink 负责释放 */
    } else {
        rec_clip_free(clip);
    }
}

/* 实时段收尾：按丢弃规则过滤后 emit。调用后 s_active=false。 */
static void finalize_active(void)
{
    s_active = false;
    s_last_clip = NULL;                          /* 本段结束，句柄随 emit 重新登记 */
    if (!s_buf) return;

    if (s_speech_ms < REC_MIN_SPEECH_MS) {
        s_stats.dropped_short++;
        ESP_LOGD(TAG, "drop short clip: speech=%d ms live=%d ms",
                 s_speech_ms, s_live_ms);
        heap_caps_free(s_buf);
        s_buf = NULL;
        return;
    }
    s_stats.captured++;
    uint8_t *buf = s_buf;
    s_buf = NULL;
    emit(buf, s_cap_n, s_trunc, s_trigger, &s_label, s_dev_ms, true);
}

/* ---------- 生命周期 ---------- */

esp_err_t rec_capture_init(const char *backend)
{
    if (s_inited) return ESP_OK;
    cfg_load();
    strncpy(s_backend, backend ? backend : "?", sizeof(s_backend) - 1);

    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_mac6, sizeof(s_mac6), "%02x%02x%02x", mac[3], mac[4], mac[5]);
    s_boot = boot_bump();

    s_pre = heap_caps_malloc(PRE_SAMPLES * sizeof(int16_t),
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_pre) {
        ESP_LOGE(TAG, "no PSRAM for pre-roll; recorder disabled");
        return ESP_ERR_NO_MEM;
    }
    s_inited = true;
    ESP_LOGI(TAG, "recorder ready: backend=%s 开关=%s 策略=%s pre=%dms max=%dms",
             s_backend, s_cfg.enable ? "开" : "关",
             s_cfg.policy == REC_POLICY_ALL ? "全部段" : "仅识别成功",
             REC_PRE_ROLL_MS, REC_MAX_MS);
    return ESP_OK;
}

void rec_capture_set_sink(rec_sink_fn fn) { s_sink = fn; }

/* ---------- 实时截取 ---------- */

void rec_capture_begin(const char *trigger)
{
    if (!s_inited || !s_cfg.enable) return;
    s_last_clip = NULL;                          /* 新段开始，上一段句柄不再回写 */
    if (s_active) finalize_active();           /* 连续唤醒：先收上一段 */

    s_buf = heap_caps_malloc(WAV_HDR_LEN + MAX_SAMPLES * sizeof(int16_t),
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_buf) {
        s_stats.alloc_fail++;
        ESP_LOGW(TAG, "no PSRAM for capture buffer; skip this clip");
        return;
    }
    /* pre-roll 按时间序拷贝（环形最旧 -> 最新） */
    int16_t *pcm = (int16_t *)(s_buf + WAV_HDR_LEN);
    int first = (s_pre_fill < PRE_SAMPLES) ? 0 : s_pre_pos;
    int head  = PRE_SAMPLES - first;
    if (head > s_pre_fill) head = s_pre_fill;
    memcpy(pcm, s_pre + first, head * sizeof(int16_t));
    if (s_pre_fill > head)
        memcpy(pcm + head, s_pre, (s_pre_fill - head) * sizeof(int16_t));
    s_cap_n = s_pre_fill;

    s_active    = true;
    s_trunc     = false;
    s_dev_ms    = (uint32_t)(esp_timer_get_time() / 1000);
    strncpy(s_trigger, trigger ? trigger : "?", sizeof(s_trigger) - 1);
    s_trigger[sizeof(s_trigger) - 1] = 0;
    memset(&s_label, 0, sizeof(s_label));
    s_label.cmd_id = -1;
    s_label.action = -1;
    s_label.room_id = s_label.action_id = s_label.param_id = -1;

    s_f_acc = 0; s_f_n = 0;
    s_noise_db = -60.0f;
    s_speech_ms = s_sil_ms = s_live_ms = 0;
}

bool rec_capture_active(void) { return s_active; }

void rec_capture_mark(const rec_label_t *label)
{
    if (!label) return;
    if (s_last_clip) {
        /* 段已被采集 VAD 收段并入队：结果回来晚于封盘，直接回写已入队 clip。 */
        s_last_clip->label = *label;
    } else if (s_active) {
        /* 仍在截取：写内部标签，收段时随 emit 拷贝进 clip。 */
        s_label = *label;
    }
}

void rec_capture_finish(void)
{
    if (s_active) finalize_active();
}

/* 静音判停：一帧（160 点）能量评估，仅 live 样本 */
static void fsm_frame(void)
{
    double mean_sq = (double)s_f_acc / FRAME_LEN;
    s_f_acc = 0; s_f_n = 0;
    float rms = sqrtf((float)mean_sq);
    float db  = 20.0f * log10f(rms / 32768.0f + 1e-9f);
    float thr = s_noise_db + 10.0f;
    if (thr < -50.0f) thr = -50.0f;

    s_live_ms += 10;
    if (db > thr) {
        s_speech_ms += 10;
        s_sil_ms = 0;
    } else {
        s_sil_ms += 10;
        s_noise_db = 0.95f * s_noise_db + 0.05f * db;   /* 静音期缓慢跟踪噪声底 */
    }

    if (s_cap_n >= MAX_SAMPLES) {              /* 硬上限：截断收段 */
        s_trunc = true;
        finalize_active();
    } else if (s_speech_ms >= REC_MIN_SPEECH_MS && s_sil_ms >= REC_END_SIL_MS) {
        finalize_active();                     /* 说完 + 尾静音：正常收段 */
    } else if (s_live_ms >= REC_NO_SPEECH_MS && s_speech_ms < REC_MIN_SPEECH_MS) {
        finalize_active();                     /* 窗口内没说话：丢弃 */
    }
}

void rec_capture_tap(const int16_t *pcm, int n)
{
    if (!s_inited || !s_cfg.enable || !pcm || n <= 0) return;

    /* 1) pre-roll 环形常更新（两段 memcpy 处理回绕；不改调用方 pcm 指针） */
    const int16_t *src = pcm;
    int head = PRE_SAMPLES - s_pre_pos;
    if (n <= head) {
        memcpy(s_pre + s_pre_pos, src, n * sizeof(int16_t));
        s_pre_pos = (s_pre_pos + n) % PRE_SAMPLES;
    } else {
        memcpy(s_pre + s_pre_pos, src, head * sizeof(int16_t));
        const int16_t *tail = src + head;      /* 回绕段源指针必须越过 head */
        int rest = n - head;
        if (rest > PRE_SAMPLES) {              /* 极端大块：整环只留尾部样本 */
            tail += rest - PRE_SAMPLES;
            rest = PRE_SAMPLES;
            memcpy(s_pre, tail, rest * sizeof(int16_t));
            s_pre_pos = 0;                     /* 整环被尾部样本线性覆盖，环形起点重置 */
        } else {
            memcpy(s_pre, tail, rest * sizeof(int16_t));
            s_pre_pos = (s_pre_pos + n) % PRE_SAMPLES;
        }
    }
    s_pre_fill += n;
    if (s_pre_fill > PRE_SAMPLES) s_pre_fill = PRE_SAMPLES;

    if (!s_active || !s_buf) return;

    /* 2) 累积进截取缓冲（硬上限在 fsm_frame 收段，这里先钳位防越界） */
    int room = MAX_SAMPLES - s_cap_n;
    int take = n < room ? n : room;
    if (take > 0) {
        memcpy((int16_t *)(s_buf + WAV_HDR_LEN) + s_cap_n, pcm, take * sizeof(int16_t));
        s_cap_n += take;
    }

    /* 3) 增量分帧能量（跨 tap 调用累积） */
    for (int i = 0; i < n && s_active; i++) {
        int32_t v = pcm[i];
        s_f_acc += (int64_t)v * v;
        if (++s_f_n >= FRAME_LEN) fsm_frame();
    }
}

/* ---------- 整段提交（ncnn 常开后端） ---------- */

void rec_capture_submit(const int16_t *pcm, int n, const char *trigger,
                        const rec_label_t *label)
{
    if (!s_inited || !s_cfg.enable || !pcm || n <= 0) return;
    if (n > MAX_SAMPLES) n = MAX_SAMPLES;

    uint8_t *buf = heap_caps_malloc(WAV_HDR_LEN + n * sizeof(int16_t),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        s_stats.alloc_fail++;
        ESP_LOGW(TAG, "no PSRAM for submit; skip clip");
        return;
    }
    memcpy(buf + WAV_HDR_LEN, pcm, n * sizeof(int16_t));

    rec_label_t lb;
    if (label) lb = *label;
    else {
        memset(&lb, 0, sizeof(lb));
        lb.cmd_id = lb.action = lb.room_id = lb.action_id = lb.param_id = -1;
    }
    s_stats.submitted++;
    emit(buf, n, false, trigger, &lb, (uint32_t)(esp_timer_get_time() / 1000), false);
}

/* ---------- 配置与统计 ---------- */

void rec_capture_get_cfg(rec_cfg_t *out) { if (out) *out = s_cfg; }

void rec_capture_set_enable(bool en)
{
    if (s_cfg.enable == en) return;
    s_cfg.enable = en;
    if (!en && s_active) finalize_active();
    cfg_save();
    ESP_LOGI(TAG, "recorder %s", en ? "enabled" : "disabled");
}

void rec_capture_set_policy(uint8_t policy)
{
    if (policy != REC_POLICY_ALL && policy != REC_POLICY_RECOGNIZED) return;
    s_cfg.policy = policy;
    cfg_save();
    ESP_LOGI(TAG, "recorder policy=%s", policy == REC_POLICY_ALL ? "all" : "recognized");
}

void rec_capture_get_stats(rec_capture_stats_t *out)
{
    if (out) *out = s_stats;
}