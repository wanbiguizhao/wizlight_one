/*
 * wizlight_one — ESP32-S3 N16R8 语音控灯 + WiZ 灯局域网 UDP 控制
 *
 * 三种语音后端（编译期三选一，见 main/voice_model/vc_config.h）：
 *
 *  [espsr 默认] INMP441 -> AFE(esp-sr) -> WakeNet 命中 -> MultiNet(mn6_cn)
 *              -> 命令 id -> voice_commands 映射 (room, action, arg) -> light_mgr -> wiz_udp
 *
 *  [wake_ncnn] INMP441 -> AFE WakeNet 唤醒门控 -> 命中后 PCM 交自训练 ncnn 模型识别
 *              -> room/action/param -> vc_bridge 映射 -> light_mgr -> wiz_udp（legacy）
 *
 *  [asr]       INMP441 -> AFE WakeNet 唤醒门控 -> 能量 VAD 切句 -> 整句 WAV 上传
 *              局域网 ASR 主机 -> 结构化意图结果 -> light_mgr -> wiz_udp
 *
 * 历史：纯常开自训练 ncnn 后端（-DVC_VOICE_BACKEND=ncnn）已下架。
 * 网络/Web/NVS/LED 初始化三套后端共用。
 */
#include <string.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "sdkconfig.h"
#include "driver/i2s_std.h"
#include "driver/i2s_common.h"

#include "vc_config.h"

#include "pin_config.h"
#include "led.h"
#include "nvs_store.h"
#include "light_mgr.h"
#include "wifi_app.h"
#include "http_server.h"
#include "console_app.h"
#include "rec_capture.h"
#include "rec_upload.h"

/* 录音上传：后端短名（随 clip 元数据上传，标注/导出按后端区分预标注） */
#if VC_VOICE_BACKEND_WAKE_NCNN
#define REC_BACKEND_SHORT "wake_ncnn"
#elif VC_VOICE_BACKEND_ASR
#define REC_BACKEND_SHORT "asr"
#else
#define REC_BACKEND_SHORT "espsr"
#endif

/* 用到 esp-sr AFE / WakeNet 的后端：espsr、wake_ncnn 混合链路、asr 主机链路 */
#if VC_VOICE_BACKEND_ESPSR || VC_VOICE_BACKEND_WAKE_NCNN || VC_VOICE_BACKEND_ASR
#include "esp_afe_sr_models.h"
#include "esp_afe_config.h"
#include "esp_afe_sr_iface.h"
#include "esp_wn_models.h"
#include "model_path.h"
#endif

#if VC_VOICE_BACKEND_ESPSR
#include "esp_mn_iface.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"
#include "voice_commands.h"
#include "ncnn_probe.h"
#endif

#if VC_VOICE_BACKEND_NCNN
/* 纯 ncnn 与 wake_ncnn 混合链路共用识别侧（vc_config.h 已把混合链路并入 NCNN 标识） */
#include "cmd_model.h"
#include "vc_frontend.h"
#include "vc_endpoint.h"
#include "vc_bridge.h"
#endif

#if VC_VOICE_BACKEND_ASR
#include "vc_endpoint.h"
#include "asr_client.h"
#endif

static const char *TAG = "WIZLIGHT";

static i2s_chan_handle_t s_rx_chan = NULL;

/* ---------- I2S 初始化（INMP441，两套后端共用） ---------- */
static esp_err_t i2s_init(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, NULL, &s_rx_chan), TAG, "i2s new channel fail");

    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(16000),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = PIN_I2S_MCLK,
            .bclk = PIN_I2S_BCLK,
            .ws   = PIN_I2S_WS,
            .dout = I2S_GPIO_UNUSED,
            .din  = PIN_I2S_DIN,
        },
    };
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT; /* INMP441 L/R=GND -> 左声道 */

    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_rx_chan, &std_cfg), TAG, "i2s init std fail");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_rx_chan), TAG, "i2s enable fail");
    return ESP_OK;
}

/* ============================================================
 * 后端 A：esp-sr 命令词（原链路，保留不动）
 * 注意：与后端 B/C 各用独立 #if，不能写成 #elif 串链——混合链路会同时
 * 定义 WAKE_NCNN 与复用的 NCNN，串链时会被 NCNN 分支抢先选中。
 * ============================================================ */
#if VC_VOICE_BACKEND_ESPSR

static int16_t *s_mn_buf    = NULL;
static int      s_mn_filled = 0;
static bool     s_cmd_mode  = false;

static void voice_espsr_loop(void)
{
    ncnn_probe();                            /* 自检裁剪后的 ncnn（串口搜 "ncnn:"） */

    /* 1) 加载 flash 里 "model" 分区的模型 */
    srmodel_list_t *models = esp_srmodel_init("model");
    if (!models) {
        ESP_LOGE(TAG, "Failed to init model partition 'model'.");
        return;
    }
    char *wn_name = esp_srmodel_filter(models, ESP_WN_PREFIX, NULL);
    if (!wn_name) {
        ESP_LOGE(TAG, "No wake word model found.");
        return;
    }
    char *wake_words = esp_srmodel_get_wake_words(models, wn_name);
    ESP_LOGI(TAG, "WakeNet model: %s, wake words: %s", wn_name, wake_words ? wake_words : "?");

    /* 2) AFE：单麦 "M"，关 aec/se，开 ns/vad/wakenet */
    afe_config_t *afe_cfg = afe_config_init("M", models, AFE_TYPE_SR, AFE_MODE_LOW_COST);
    if (!afe_cfg) { ESP_LOGE(TAG, "afe_config_init fail"); return; }
    afe_cfg->aec_init        = false;
    afe_cfg->se_init         = false;
    afe_cfg->pcm_config.sample_rate = 16000;
    afe_cfg->wakenet_init    = true;
    afe_cfg->wakenet_model_name = wn_name;

    const esp_afe_sr_iface_t *afe = esp_afe_handle_from_config(afe_cfg);
    esp_afe_sr_data_t *afe_data = afe->create_from_config(afe_cfg);
    if (!afe_data) { ESP_LOGE(TAG, "AFE create fail."); return; }
    int feed_ch      = afe->get_feed_channel_num(afe_data);
    int feed_samples = afe->get_feed_chunksize(afe_data);
    ESP_LOGI(TAG, "AFE feed: %d samples x %d ch, %d Hz",
             feed_samples, feed_ch, afe->get_samp_rate(afe_data));

    int16_t  *feed_buf = heap_caps_malloc(feed_samples * sizeof(int16_t) * feed_ch,
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint32_t *i2s32    = heap_caps_malloc(feed_samples * sizeof(uint32_t),
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!feed_buf || !i2s32) { ESP_LOGE(TAG, "No memory for buffers"); return; }

    /* 3.5) MultiNet 指令识别（语音开关开启时才启用） */
    esp_mn_iface_t     *multinet = NULL;
    model_iface_data_t *mn_data  = NULL;
    int                 mn_chunk = 0;

    sys_cfg_t sys;
    nvs_sys_load(&sys);
    if (sys.voice_enable) {
        char *mn_name = esp_srmodel_filter(models, ESP_MN_PREFIX, NULL);
        if (mn_name) {
            multinet = esp_mn_handle_from_name(mn_name);
            mn_data = multinet->create(mn_name, 5000);
            mn_chunk = multinet->get_samp_chunksize(mn_data);
            s_mn_buf = heap_caps_malloc(mn_chunk * sizeof(int16_t),
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (s_mn_buf) {
                light_cfg_t lc[MAX_LIGHTS];
                int lcn = light_mgr_count();
                for (int i = 0; i < lcn && i < MAX_LIGHTS; i++) lc[i] = *light_mgr_get(i);
                if (!vc_rebuild(multinet, mn_data, lc, lcn)) {
                    ESP_LOGE(TAG, "voice command table rejected; recognition disabled");
                    mn_data = NULL;
                } else {
                    ESP_LOGI(TAG, "MultiNet model: %s, chunk=%d", mn_name, mn_chunk);
                }
            } else {
                ESP_LOGE(TAG, "No PSRAM for MN buffer; command recognition disabled.");
                mn_data = NULL;
            }
        } else {
            ESP_LOGW(TAG, "No MultiNet model; command recognition disabled.");
        }
    } else {
        ESP_LOGW(TAG, "voice disabled in config; skipping command recognition.");
    }

    ESP_LOGI(TAG, "Listening for wake word...");
    for (;;) {
        int got = 0;
        while (got < feed_samples) {
            size_t bytes = 0;
            if (i2s_channel_read(s_rx_chan, i2s32,
                                 (feed_samples - got) * sizeof(uint32_t),
                                 &bytes, portMAX_DELAY) != ESP_OK) continue;
            int n = bytes / sizeof(uint32_t);
            for (int i = 0; i < n; i++)
                feed_buf[got + i] = (int16_t)((i2s32[i] >> 16) & 0xFFFF);
            got += n;
        }

        afe->feed(afe_data, feed_buf);
        afe_fetch_result_t *res = afe->fetch_with_delay(afe_data, 20 / portTICK_PERIOD_MS);
        if (!res || res->ret_value != ESP_OK) continue;

        /* 录音旁路：常喂 pre-roll；命令窗口内上一段已收则续段 */
        if (res->data && res->data_size > 0)
            rec_capture_tap(res->data, res->data_size / sizeof(int16_t));
        if (s_cmd_mode && multinet && mn_data && !rec_capture_active())
            rec_capture_begin("cont");

        if (res->wakeup_state == WAKENET_DETECTED) {
            ESP_LOGI(TAG, ">>> Wake word detected (index=%d)", res->wake_word_index);
            if (multinet && mn_data) {
                s_cmd_mode = true;
                s_mn_filled = 0;
                led_set_green();
                multinet->clean(mn_data);
                rec_capture_begin("hiesp");
            } else {
                ESP_LOGI(TAG, "Command recognition unavailable -> ignoring wake");
            }
        }

        if (s_cmd_mode && multinet && mn_data && res->data && res->data_size > 0) {
            int n = res->data_size / sizeof(int16_t);
            int idx = 0;
            while (idx < n) {
                int take = mn_chunk - s_mn_filled;
                if (take > (n - idx)) take = n - idx;
                memcpy(s_mn_buf + s_mn_filled, res->data + idx, take * sizeof(int16_t));
                s_mn_filled += take;
                idx += take;

                if (s_mn_filled >= mn_chunk) {
                    esp_mn_state_t st = multinet->detect(mn_data, s_mn_buf);
                    int leftover = s_mn_filled - mn_chunk;
                    if (leftover > 0) memmove(s_mn_buf, s_mn_buf + mn_chunk, leftover * sizeof(int16_t));
                    s_mn_filled = leftover;

                    if (st == ESP_MN_STATE_DETECTED) {
                        esp_mn_results_t *r = multinet->get_results(mn_data);
                        ESP_LOGI(TAG, ">>> Command: '%s' (id=%d)", r->string, r->command_id[0]);
                        /* 录音预标注：识别串 + 命令映射（收段由静音判停自动完成） */
                        {
                            rec_label_t rl;
                            memset(&rl, 0, sizeof(rl));
                            rl.recognized = true;
                            snprintf(rl.mn_text, sizeof(rl.mn_text), "%.63s", r->string);
                            rl.cmd_id = r->command_id[0];
                            rl.action = rl.room_id = rl.action_id = rl.param_id = -1;
                            vc_entry_t pe;
                            if (r->num > 0 && vc_map(r->command_id[0], &pe)) {
                                strncpy(rl.room, pe.room, sizeof(rl.room) - 1);
                                rl.action = pe.act;
                                rl.arg = pe.arg;
                            }
                            rec_capture_mark(&rl);
                        }
                        bool ok = false;
                        if (r->num > 0) {
                            vc_entry_t e;
                            if (vc_map(r->command_id[0], &e)) {
                                if (wifi_app_is_connected()) {
                                    ESP_LOGI(TAG, "apply room='%s' act=%d arg=%d",
                                             e.room, e.act, e.arg);
                                    esp_err_t aerr = ESP_OK;
                                    if (e.room[0]) {
                                        aerr = light_mgr_apply_room(e.room, e.act, e.arg, NULL);
                                    } else {
                                        for (const char *const *gr = vc_global_rooms(); *gr; gr++) {
                                            esp_err_t r2 = light_mgr_apply_room(*gr, e.act, e.arg, NULL);
                                            if (r2 != ESP_OK) aerr = r2;
                                        }
                                    }
                                    ok = (aerr == ESP_OK);
                                    if (!ok) ESP_LOGW(TAG, "apply failed: %s", esp_err_to_name(aerr));
                                } else {
                                    ESP_LOGW(TAG, "WiFi not connected; cannot control lights");
                                }
                            } else {
                                ESP_LOGW(TAG, "unknown command id %d", r->command_id[0]);
                            }
                        }
                        if (ok) led_set_red(); else led_set_blue();
                        vTaskDelay(600 / portTICK_PERIOD_MS);
                        led_set_green();
                        multinet->clean(mn_data);
                        s_mn_filled = 0;
                        ESP_LOGI(TAG, "Say next command (no wake word needed)...");
                    } else if (st == ESP_MN_STATE_TIMEOUT) {
                        ESP_LOGI(TAG, "No command. Back to wake word.");
                        led_off();
                        s_cmd_mode = false;
                        multinet->clean(mn_data);
                        s_mn_filled = 0;
                        rec_capture_finish();
                    }
                }
            }
        }
    }
}

#endif /* VC_VOICE_BACKEND_ESPSR */

/* ============================================================
 * 后端 B：自训练 ncnn 模型（能量 VAD -> Fbank -> 三头分类）
 * 纯 ncnn 与混合链路共用的识别侧函数（模型加载/切句/推理）也在本块内。
 * ============================================================ */
#if VC_VOICE_BACKEND_NCNN

/* 一句音频缓冲：最长 5.76 s × 16 kHz（int16），放 PSRAM */
#define VC_UTT_SAMPLES  (5760 * VC_EP_SAMPLE_RATE / 1000)
/* I2S 每次读取块（32bit 帧），10 ms 对齐 */
#define VC_BLOCK_SAMPLES 160

/* 从嵌入 Flash 的模型资源初始化 ncnn 推理（纯 ncnn / 混合链路共用）。 */
static int vc_ncnn_model_load(void)
{
    extern const uint8_t model_param_start[] asm("_binary_model_ncnn_param_start");
    extern const uint8_t model_param_end[]   asm("_binary_model_ncnn_param_end");
    extern const uint8_t model_bin_start[]   asm("_binary_model_ncnn_bin_start");
    extern const uint8_t model_bin_end[]     asm("_binary_model_ncnn_bin_end");

    int rc = vc_model_init_mem(model_param_start, model_param_end - model_param_start,
                               model_bin_start,  model_bin_end   - model_bin_start);
    if (rc != 0) {
        ESP_LOGE(TAG, "ncnn model init failed (rc=%d)", rc);
    } else {
        ESP_LOGI(TAG, "ncnn model loaded (fp32), params=%d weights=%d bytes",
                 (int)(model_param_end - model_param_start),
                 (int)(model_bin_end   - model_bin_start));
    }
    return rc;
}

/* 对一段已切好的语音做特征 -> 推理 -> 下发（纯 ncnn / 混合链路共用）。
 * 返回推理结果，供录音预标注使用。 */
static vc_result_t vc_ncnn_recognize(const int16_t *utt, int utt_n, float *feat)
{
    int frames = 0;
    int64_t t0 = esp_timer_get_time();
    vc_result_t invalid;
    memset(&invalid, 0, sizeof(invalid));
    invalid.room_id = invalid.action_id = invalid.param_id = -1;
    if (vc_frontend_extract(utt, utt_n, feat, &frames) != 0) {
        ESP_LOGW(TAG, "frontend: feature extract failed");
        return invalid;
    }
    int64_t t1 = esp_timer_get_time();

    vc_result_t r = vc_model_infer(feat, frames);
    int64_t t2 = esp_timer_get_time();
    const char *room_name = vc_bridge_room_name(r.room_id);
    if (!room_name) room_name = "无效";
    ESP_LOGI(TAG, ">>> infer: 房间=%s 动作=%s 参数=%s conf=%.3f frames=%d "
             "infer_us=%u frontend_us=%llu",
             room_name, vc_bridge_action_name(r.action_id),
             vc_bridge_param_name(r.param_id), r.confidence, r.frames,
             r.infer_us, (unsigned long long)(t1 - t0));
    /* 诊断：被阈值/无效类过滤时，把三头置信度打出来（语义名），便于判断是模型没识别到
     * 还是阈值过严；下方 bridge 只在 valid=1 时才执行。 */
    ESP_LOGI(TAG, "    scores: 房间=%s(%.3f) 动作=%s(%.3f) 参数=%s(%.3f) %s",
             room_name, r.room_conf,
             vc_bridge_action_name(r.action_id), r.action_conf,
             vc_bridge_param_name(r.param_id), r.param_conf,
             r.valid ? "有效" : "拒识");
    ESP_LOGI(TAG, "    level: rms=%.1f dBFS peak=%.3f",
             vc_frontend_last_rms_db(), vc_frontend_last_peak());
    ESP_LOGI(TAG, "    frontend=%.1f ms infer=%.1f ms total=%.1f ms",
             (t1 - t0) / 1000.0, (t2 - t1) / 1000.0, (t2 - t0) / 1000.0);

    bool ok = vc_bridge_apply(&r);
    if (ok) led_set_red(); else led_set_blue();
    /* 结果灯短闪后即回到绿色听指令态；原 400ms 保持会拖慢连续指令的下一条接入。
     * 临时调短到 150ms（仅反馈可见性，不影响识别/控灯）。 */
    vTaskDelay(150 / portTICK_PERIOD_MS);
    ESP_LOGI(TAG, "[diag] recognize: before led_set_green");
    led_set_green();
    ESP_LOGI(TAG, "[diag] recognize: after led_set_green, returning");
    return r;
}

/* ncnn 三头结果 -> 录音预标注（纯 ncnn / 混合链路共用） */
static void rec_label_from_vc(const vc_result_t *r, rec_label_t *l)
{
    memset(l, 0, sizeof(*l));
    l->recognized = r->valid;
    l->cmd_id = l->action = l->arg = -1;
    l->room_id = r->room_id;
    l->action_id = r->action_id;
    l->param_id = r->param_id;
    l->conf = r->confidence;
    if (r->valid) {
        const char *rn = vc_bridge_room_name(r->room_id);
        if (rn) strncpy(l->room, rn, sizeof(l->room) - 1);
    }
}

#endif /* VC_VOICE_BACKEND_NCNN */

/* ============================================================
 * 后端 C：WakeNet 唤醒门控 + 自训练 ncnn 识别（混合链路）
 *
 *  AFE 只跑 WakeNet（关 MultiNet / AEC / SE），唤醒命中后把后续 PCM
 *  交给能量 VAD 切句 -> Fbank -> ncnn 三头分类；命令窗口超时后回到只听唤醒词。
 * ============================================================ */
#if VC_VOICE_BACKEND_WAKE_NCNN

/* 命令态空闲兜底（ms）：B 方案——单条即回待机。
 * 唤醒后绿灯亮；识别完一条命令立即退出命令态、熄灯收段，不留免唤醒宽限，下一条必须重新唤醒。
 * 本常量只兜底"唤醒后一直不说命令"的情况：超过此时长仍无有效指令则熄灯回待机，防绿灯挂死。
 * 置 0 = 关闭该兜底（不推荐：误唤醒后绿灯会一直亮）。 */
#define VC_WAKE_CMD_WINDOW_MS 5000

static void voice_wake_ncnn_loop(void)
{
    if (vc_ncnn_model_load() != 0) return;

    /* 1) 加载 flash "model" 分区里的 WakeNet */
    srmodel_list_t *models = esp_srmodel_init("model");
    if (!models) {
        ESP_LOGE(TAG, "Failed to init model partition 'model'.");
        return;
    }
    char *wn_name = esp_srmodel_filter(models, ESP_WN_PREFIX, NULL);
    if (!wn_name) {
        ESP_LOGE(TAG, "No wake word model found.");
        return;
    }
    char *wake_words = esp_srmodel_get_wake_words(models, wn_name);
    ESP_LOGI(TAG, "WakeNet model: %s, wake words: %s", wn_name, wake_words ? wake_words : "?");

    /* 2) AFE：单麦，关 aec/se，开 ns/vad/wakenet；不创建 MultiNet */
    afe_config_t *afe_cfg = afe_config_init("M", models, AFE_TYPE_SR, AFE_MODE_LOW_COST);
    if (!afe_cfg) { ESP_LOGE(TAG, "afe_config_init fail"); return; }
    afe_cfg->aec_init        = false;
    afe_cfg->se_init         = false;
    afe_cfg->pcm_config.sample_rate = 16000;
    afe_cfg->wakenet_init    = true;
    afe_cfg->wakenet_model_name = wn_name;

    const esp_afe_sr_iface_t *afe = esp_afe_handle_from_config(afe_cfg);
    esp_afe_sr_data_t *afe_data = afe->create_from_config(afe_cfg);
    if (!afe_data) { ESP_LOGE(TAG, "AFE create fail."); return; }
    int feed_ch      = afe->get_feed_channel_num(afe_data);
    int feed_samples = afe->get_feed_chunksize(afe_data);
    ESP_LOGI(TAG, "AFE feed: %d samples x %d ch, %d Hz",
             feed_samples, feed_ch, afe->get_samp_rate(afe_data));

    int16_t  *feed_buf = heap_caps_malloc(feed_samples * sizeof(int16_t) * feed_ch,
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint32_t *i2s32    = heap_caps_malloc(feed_samples * sizeof(uint32_t),
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t  *utt      = heap_caps_malloc(VC_UTT_SAMPLES * sizeof(int16_t),
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    float    *feat     = heap_caps_malloc(VC_FEAT_MAX_FRAMES * VC_FEAT_DIM * sizeof(float),
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!feed_buf || !i2s32 || !utt || !feat) {
        ESP_LOGE(TAG, "No memory for wake+ncnn buffers");
        return;
    }

    vc_endpoint_t ep;
    vc_endpoint_init(&ep, utt, VC_UTT_SAMPLES);
    bool cmd_mode = false;
#if VC_WAKE_CMD_WINDOW_MS > 0
    int64_t cmd_window_end_ms = 0;
#endif

    ESP_LOGI(TAG, "Mixed: waiting for wake word, then self-trained model...");
    for (;;) {
        int got = 0;
        while (got < feed_samples) {
            size_t bytes = 0;
            if (i2s_channel_read(s_rx_chan, i2s32,
                                (feed_samples - got) * sizeof(uint32_t),
                                &bytes, portMAX_DELAY) != ESP_OK) continue;
            int n = bytes / sizeof(uint32_t);
            for (int i = 0; i < n; i++)
                feed_buf[got + i] = (int16_t)((i2s32[i] >> 16) & 0xFFFF);
            got += n;
        }

        afe->feed(afe_data, feed_buf);
        afe_fetch_result_t *res = afe->fetch_with_delay(afe_data, 20 / portTICK_PERIOD_MS);
        if (!res || res->ret_value != ESP_OK) continue;

        /* 录音旁路：常喂 pre-roll。B 方案单条即回待机，命令态内不再重启 cont 续段
         * （cont 是旧连续免唤醒窗口的遗留耦合）；收段由退出分支 finish() 统一收尾。 */
        if (res->data && res->data_size > 0)
            rec_capture_tap(res->data, res->data_size / sizeof(int16_t));

        if (res->wakeup_state == WAKENET_DETECTED) {
            ESP_LOGI(TAG, ">>> Wake word detected ('%s'); enter command state",
                     wake_words ? wake_words : "?");
            cmd_mode = true;
            vc_endpoint_reset(&ep);
#if VC_WAKE_CMD_WINDOW_MS > 0
            cmd_window_end_ms = esp_timer_get_time() / 1000 + VC_WAKE_CMD_WINDOW_MS;
#endif
            led_set_green();
            rec_capture_begin("hiesp");
            continue;
        }

        if (!cmd_mode || !res->data || res->data_size <= 0) continue;

        /* 命令窗口内：AFE 输出的 PCM 交能量 VAD 切句 -> ncnn 识别 */
        int n = res->data_size / sizeof(int16_t);
        int utt_n = vc_endpoint_feed(&ep, res->data, n);
        // ESP_LOGI(TAG, "    [ep] cmd=1 data=%d samples ep_state=%d seg_n=%d -> utt_n=%d",
        //          n, ep.state, ep.seg_n, utt_n);
        if (utt_n > 0) {
            vc_result_t r = vc_ncnn_recognize(utt, utt_n, feat);
            rec_label_t rl;
            rec_label_from_vc(&r, &rl);
            rec_capture_mark(&rl);             /* 收段由静音判停自动完成 */
            vc_endpoint_reset(&ep);
            /* B 方案：单条即回待机。识别完立即退出命令态、熄灯收段，不留免唤醒宽限，
             * 下一条必须重新说唤醒词。注意 vc_ncnn_recognize 末尾会回绿灯，此处 led_off 覆盖。 */
            cmd_mode = false;
            ESP_LOGI(TAG, "[diag] B-exit: before led_off");
            led_off();
            ESP_LOGI(TAG, "[diag] B-exit: after led_off, before finish");
            rec_capture_finish();
            ESP_LOGI(TAG, "[diag] B-exit: after finish");
        }

#if VC_WAKE_CMD_WINDOW_MS > 0
        int64_t now_ms = esp_timer_get_time() / 1000;
        if (now_ms > cmd_window_end_ms) {
            ESP_LOGI(TAG, "No command within fallback; back to wake word.");
            cmd_mode = false;
            vc_endpoint_reset(&ep);
            led_off();
            rec_capture_finish();
        }
#endif
    }
}

#endif /* VC_VOICE_BACKEND_WAKE_NCNN */

/* ============================================================
 * 后端 D：局域网 ASR 主机（WakeNet 门控 + 一句 PCM 上传识别）
 *
 *  AFE 只跑 WakeNet；唤醒命中后把后续 PCM 交能量 VAD 切句，整句 WAV 同步
 *  发给局域网 ASR 主机做意图识别，回传结构化结果后下发 light_mgr；
 *  单条即回待机（与 wake_ncnn B 方案一致），下一条必须重新唤醒。
 * ============================================================ */
#if VC_VOICE_BACKEND_ASR

/* 命令态空闲兜底（ms）：唤醒后一直不说命令，超过此时长熄灯回待机，防绿灯挂死。 */
#define ASR_WAKE_CMD_WINDOW_MS 5000
#define ASR_UTT_SAMPLES  (5760 * VC_EP_SAMPLE_RATE / 1000)

/* 全局指令（房间为空）作用的房间，与 espsr 链路保持一致 */
static const char *const s_asr_global_rooms[] = { "客厅", "餐厅", NULL };

static void voice_asr_loop(void)
{
    /* 1) 加载 flash "model" 分区里的 WakeNet */
    srmodel_list_t *models = esp_srmodel_init("model");
    if (!models) {
        ESP_LOGE(TAG, "Failed to init model partition 'model'.");
        return;
    }
    char *wn_name = esp_srmodel_filter(models, ESP_WN_PREFIX, NULL);
    if (!wn_name) {
        ESP_LOGE(TAG, "No wake word model found.");
        return;
    }
    char *wake_words = esp_srmodel_get_wake_words(models, wn_name);
    ESP_LOGI(TAG, "WakeNet model: %s, wake words: %s", wn_name, wake_words ? wake_words : "?");

    /* 2) AFE：单麦，关 aec/se，开 ns/vad/wakenet；不创建 MultiNet */
    afe_config_t *afe_cfg = afe_config_init("M", models, AFE_TYPE_SR, AFE_MODE_LOW_COST);
    if (!afe_cfg) { ESP_LOGE(TAG, "afe_config_init fail"); return; }
    afe_cfg->aec_init        = false;
    afe_cfg->se_init         = false;
    afe_cfg->pcm_config.sample_rate = 16000;
    afe_cfg->wakenet_init    = true;
    afe_cfg->wakenet_model_name = wn_name;

    const esp_afe_sr_iface_t *afe = esp_afe_handle_from_config(afe_cfg);
    esp_afe_sr_data_t *afe_data = afe->create_from_config(afe_cfg);
    if (!afe_data) { ESP_LOGE(TAG, "AFE create fail."); return; }
    int feed_ch      = afe->get_feed_channel_num(afe_data);
    int feed_samples = afe->get_feed_chunksize(afe_data);
    ESP_LOGI(TAG, "AFE feed: %d samples x %d ch, %d Hz",
             feed_samples, feed_ch, afe->get_samp_rate(afe_data));

    int16_t  *feed_buf = heap_caps_malloc(feed_samples * sizeof(int16_t) * feed_ch,
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint32_t *i2s32    = heap_caps_malloc(feed_samples * sizeof(uint32_t),
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t  *utt      = heap_caps_malloc(ASR_UTT_SAMPLES * sizeof(int16_t),
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!feed_buf || !i2s32 || !utt) {
        ESP_LOGE(TAG, "No memory for ASR buffers");
        return;
    }

    /* 本机灯表快照（房间名随识别请求上送主机） */
    light_cfg_t lc[MAX_LIGHTS];
    int lcn = light_mgr_count();
    for (int i = 0; i < lcn && i < MAX_LIGHTS; i++) lc[i] = *light_mgr_get(i);

    vc_endpoint_t ep;
    vc_endpoint_init(&ep, utt, ASR_UTT_SAMPLES);
    bool cmd_mode = false;
    int64_t cmd_window_end_ms = 0;

    ESP_LOGI(TAG, "ASR host: waiting for wake word, then upload utterance...");
    for (;;) {
        int got = 0;
        while (got < feed_samples) {
            size_t bytes = 0;
            if (i2s_channel_read(s_rx_chan, i2s32,
                                (feed_samples - got) * sizeof(uint32_t),
                                &bytes, portMAX_DELAY) != ESP_OK) continue;
            int n = bytes / sizeof(uint32_t);
            for (int i = 0; i < n; i++)
                feed_buf[got + i] = (int16_t)((i2s32[i] >> 16) & 0xFFFF);
            got += n;
        }

        afe->feed(afe_data, feed_buf);
        afe_fetch_result_t *res = afe->fetch_with_delay(afe_data, 20 / portTICK_PERIOD_MS);
        if (!res || res->ret_value != ESP_OK) continue;

        /* 录音旁路：常喂 pre-roll；收段由退出分支 finish() 统一收尾。 */
        if (res->data && res->data_size > 0)
            rec_capture_tap(res->data, res->data_size / sizeof(int16_t));

        if (res->wakeup_state == WAKENET_DETECTED) {
            ESP_LOGI(TAG, ">>> Wake word detected ('%s'); enter command state",
                     wake_words ? wake_words : "?");
            cmd_mode = true;
            vc_endpoint_reset(&ep);
            cmd_window_end_ms = esp_timer_get_time() / 1000 + ASR_WAKE_CMD_WINDOW_MS;
            led_set_green();
            rec_capture_begin("hiesp");
            continue;
        }

        if (!cmd_mode || !res->data || res->data_size <= 0) continue;

        /* 命令窗口内：AFE PCM 交能量 VAD 切句 -> 整句上传主机识别 */
        int n = res->data_size / sizeof(int16_t);
        int utt_n = vc_endpoint_feed(&ep, res->data, n);
        if (utt_n > 0) {
            asr_result_t ar;
            esp_err_t ae = asr_client_recognize(utt, utt_n, lc, lcn, &ar);

            /* 录音预标注：主机转写 + 命中房间/动作 */
            rec_label_t rl;
            memset(&rl, 0, sizeof(rl));
            rl.cmd_id = rl.action = rl.arg = -1;
            rl.room_id = rl.action_id = rl.param_id = -1;
            rl.recognized = ar.recognized;
            snprintf(rl.mn_text, sizeof(rl.mn_text), "%.63s", ar.text);
            if (ar.room[0]) strncpy(rl.room, ar.room, sizeof(rl.room) - 1);
            rl.action = (int)ar.act;
            rl.arg    = ar.arg;
            rec_capture_mark(&rl);

            bool ok = false;
            if (ae == ESP_OK && ar.recognized) {
                if (wifi_app_is_connected()) {
                    if (ar.room[0]) {
                        ok = (light_mgr_apply_room(ar.room, ar.act, ar.arg, NULL) == ESP_OK);
                    } else {
                        for (const char *const *gr = s_asr_global_rooms; *gr; gr++) {
                            if (light_mgr_apply_room(*gr, ar.act, ar.arg, NULL) != ESP_OK) continue;
                            ok = true;
                        }
                    }
                } else {
                    ESP_LOGW(TAG, "WiFi not connected; cannot control lights");
                }
            } else if (ae != ESP_OK) {
                ESP_LOGW(TAG, "ASR host unreachable: %s", esp_err_to_name(ae));
            }
            ESP_LOGI(TAG, ">>> ASR: text='%s' room='%s' act=%d arg=%d conf=%.3f apply=%s",
                     ar.text, ar.room, (int)ar.act, ar.arg, ar.confidence,
                     ok ? "ok" : "no");

            if (ok) led_set_red(); else led_set_blue();
            /* B 方案：单条即回待机，下一条必须重新唤醒 */
            cmd_mode = false;
            led_off();
            vc_endpoint_reset(&ep);
            rec_capture_finish();
        }

        int64_t now_ms = esp_timer_get_time() / 1000;
        if (now_ms > cmd_window_end_ms) {
            ESP_LOGI(TAG, "No command within fallback; back to wake word.");
            cmd_mode = false;
            vc_endpoint_reset(&ep);
            led_off();
            rec_capture_finish();
        }
    }
}

#endif /* VC_VOICE_BACKEND_ASR */

/* ---------- 主程序 ---------- */
void app_main(void)
{
    led_init();
    ESP_ERROR_CHECK(nvs_store_init());
    ESP_ERROR_CHECK(light_mgr_init());

    sys_cfg_t sys;
    nvs_sys_load(&sys);

    net_stack_init();
    ESP_ERROR_CHECK(wifi_app_init());

    const char *ssid = sys.ssid[0] ? sys.ssid : CONFIG_WIFI_SSID;
    const char *pass = sys.ssid[0] ? sys.pass : CONFIG_WIFI_PASSWORD;
    if (ssid && ssid[0]) {
        wifi_app_connect(ssid, pass);
    } else {
        ESP_LOGW(TAG, "no WiFi credentials; use serial console: wifi set <ssid> <password>");
    }

    console_app_start();
    http_server_start();

    /* 录音上传数据采集链路（独立任务，识别/控灯不受上传影响） */
    if (rec_capture_init(REC_BACKEND_SHORT) == ESP_OK) {
        esp_err_t re = rec_upload_start();
        if (re != ESP_OK) ESP_LOGW(TAG, "rec upload start fail: %s", esp_err_to_name(re));
    } else {
        ESP_LOGW(TAG, "rec capture init fail; recording disabled");
    }

#if VC_VOICE_BACKEND_ASR
    asr_client_init();
#endif

    ESP_ERROR_CHECK(i2s_init());

    /* 启动镜像自检：打印后端标识与堆余量，便于串口核对烧录了正确的固件 */
    ESP_LOGI(TAG, "=== WizLight boot | backend: %s ===", VC_BACKEND_NAME);
#if VC_VOICE_BACKEND_ESPSR
    ESP_LOGI(TAG, "config: ESP-SR WakeNet + MultiNet command words");
#elif VC_VOICE_BACKEND_WAKE_NCNN
    ESP_LOGI(TAG, "config: WakeNet wake-word gating + self-trained ncnn (legacy)");
#elif VC_VOICE_BACKEND_ASR
    ESP_LOGI(TAG, "config: LAN ASR host (WakeNet gating + audio upload)");
#endif
    ESP_LOGI(TAG, "heap: internal=%u B, PSRAM=%u B free",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    ESP_LOGI(TAG, "I2S + LED + Web ready.");

/* 调度入口：WAKE_NCNN / ASR 各自独立主循环；最后默认 ESPSR。 */
#if VC_VOICE_BACKEND_WAKE_NCNN
    voice_wake_ncnn_loop();
#elif VC_VOICE_BACKEND_ASR
    voice_asr_loop();
#else
    voice_espsr_loop();
#endif
}
