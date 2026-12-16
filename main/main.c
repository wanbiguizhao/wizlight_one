/*
 * wizlight_one — ESP32-S3 N16R8 唤醒词 + 指令识别 + WiZ 灯局域网 UDP 控制
 * 单颗 INMP441 麦克风 + ESP-SR：
 *   1) 听到唤醒词 "Hi, ESP" → 进入指令识别模式，绿灯=正在听指令
 *   2) 识别到指令（全局 7 条 + 每房间 9 条，动态生成）→ 通过 WiZ UDP(38899) 控制真实灯
 *   3) Web 控制台（WiFi + HTTP + REST API）可发现/添加/编辑/删除灯、开关/调光/色温/预设
 *
 * 数据链路：
 *   INMP441 (I2S, 16kHz) → AFE(esp-sr) → WakeNet 命中 → MultiNet(mn6_cn)
 *   → 命令 id → voice_commands 映射 (room, action, arg) → light_mgr → wiz_udp
 */
#include <string.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "sdkconfig.h"
#include "driver/i2s_std.h"
#include "driver/i2s_common.h"
#include "esp_afe_sr_models.h"
#include "esp_afe_config.h"
#include "esp_afe_sr_iface.h"
#include "esp_wn_models.h"
#include "esp_mn_iface.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"
#include "model_path.h"
#include "pin_config.h"
#include "led.h"
#include "nvs_store.h"
#include "light_mgr.h"
#include "wifi_app.h"
#include "http_server.h"
#include "voice_commands.h"
#include "console_app.h"
#include "ncnn_probe.h"

static const char *TAG = "WIZLIGHT";

static i2s_chan_handle_t s_rx_chan = NULL;

/* MultiNet 指令识别状态：唤醒命中后进入命令模式，喂 AFE 输出给 mn6_cn */
static int16_t *s_mn_buf    = NULL;
static int      s_mn_filled = 0;
static bool     s_cmd_mode  = false;

/* ---------- I2S 初始化（INMP441） ---------- */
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
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT; /* INMP441 L/R=GND → 左声道 */

    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_rx_chan, &std_cfg), TAG, "i2s init std fail");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_rx_chan), TAG, "i2s enable fail");
    return ESP_OK;
}

/* ---------- 主程序 ---------- */
void app_main(void)
{
    led_init();
    ncnn_probe();                            /* 自检裁剪后的 ncnn（串口搜 "ncnn:"） */
    ESP_ERROR_CHECK(nvs_store_init());       /* NVS 必须先于 wifi/nvs_store 使用 */

    ESP_ERROR_CHECK(light_mgr_init());       /* 从 NVS 载入灯列表 */

    sys_cfg_t sys;
    nvs_sys_load(&sys);                      /* 默认 ssid/pass 空、voice_enable=true */

    /* 网络协议栈（esp_netif + lwIP）无条件先起：即使不配 WiFi，HTTP/UDP 也能建 socket */
    net_stack_init();

    /* WiFi 驱动/事件无条件初始化：没有凭据时也能用串口命令 scan/connect */
    ESP_ERROR_CHECK(wifi_app_init());

    /* 有凭据就先连（NVS 一对，或 Kconfig 兜底一对）；都没有则等串口配置。
     * 注意 ssid/pass 必须来自同一来源：NVS 里存了 SSID 而密码为空，
     * 表示这是开放网络，不能再拿 CONFIG_WIFI_PASSWORD 去配。 */
    const char *ssid = sys.ssid[0] ? sys.ssid : CONFIG_WIFI_SSID;
    const char *pass = sys.ssid[0] ? sys.pass : CONFIG_WIFI_PASSWORD;
    if (ssid && ssid[0]) {
        wifi_app_connect(ssid, pass);
    } else {
        ESP_LOGW(TAG, "no WiFi credentials; use serial console: wifi set <ssid> <password>");
    }

    console_app_start();                     /* 串口命令行（UART0 115200） */
    http_server_start();                     /* Web 控制台 + REST API */

    ESP_ERROR_CHECK(i2s_init());
    ESP_LOGI(TAG, "I2S + LED + Web ready. Loading ESP-SR models...");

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
    if (!afe_cfg) {
        ESP_LOGE(TAG, "afe_config_init fail");
        return;
    }
    afe_cfg->aec_init        = false;
    afe_cfg->se_init         = false;
    afe_cfg->pcm_config.sample_rate = 16000;
    afe_cfg->wakenet_init    = true;
    afe_cfg->wakenet_model_name = wn_name;

    const esp_afe_sr_iface_t *afe = esp_afe_handle_from_config(afe_cfg);
    esp_afe_sr_data_t *afe_data = afe->create_from_config(afe_cfg);
    if (!afe_data) {
        ESP_LOGE(TAG, "AFE create fail.");
        return;
    }
    int feed_ch      = afe->get_feed_channel_num(afe_data);
    int feed_samples = afe->get_feed_chunksize(afe_data);
    ESP_LOGI(TAG, "AFE feed: %d samples x %d ch, %d Hz",
             feed_samples, feed_ch, afe->get_samp_rate(afe_data));

    /* 3) 缓冲放 PSRAM */
    int16_t  *feed_buf = heap_caps_malloc(feed_samples * sizeof(int16_t) * feed_ch,
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint32_t *i2s32    = heap_caps_malloc(feed_samples * sizeof(uint32_t),
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!feed_buf || !i2s32) {
        ESP_LOGE(TAG, "No memory for buffers");
        return;
    }

    /* 3.5) MultiNet 指令识别（语音开关开启时才启用） */
    esp_mn_iface_t     *multinet = NULL;
    model_iface_data_t *mn_data  = NULL;
    int                 mn_chunk = 0;
    if (sys.voice_enable) {
        char *mn_name = esp_srmodel_filter(models, ESP_MN_PREFIX, NULL);
        if (mn_name) {
            multinet = esp_mn_handle_from_name(mn_name);
            mn_data = multinet->create(mn_name, 5000);
            mn_chunk = multinet->get_samp_chunksize(mn_data);
            s_mn_buf = heap_caps_malloc(mn_chunk * sizeof(int16_t),
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (s_mn_buf) {
                /* 按已配置房间动态生成指令表（全局7 + 每房间9，拼音） */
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
        /* 4) I2S 读满 feed_samples 个 32bit 帧，取高 16bit 转 int16 */
        int got = 0;
        while (got < feed_samples) {
            size_t bytes = 0;
            if (i2s_channel_read(s_rx_chan, i2s32,
                                 (feed_samples - got) * sizeof(uint32_t),
                                 &bytes, portMAX_DELAY) != ESP_OK) {
                continue;
            }
            int n = bytes / sizeof(uint32_t);
            for (int i = 0; i < n; i++)
                feed_buf[got + i] = (int16_t)((i2s32[i] >> 16) & 0xFFFF);
            got += n;
        }

        /* 5) 喂 AFE，取回一帧 */
        afe->feed(afe_data, feed_buf);
        afe_fetch_result_t *res = afe->fetch_with_delay(afe_data, 20 / portTICK_PERIOD_MS);
        if (!res || res->ret_value != ESP_OK) continue;

        /* 6) 唤醒词命中 → 进入指令识别模式（绿灯=正在听指令） */
        if (res->wakeup_state == WAKENET_DETECTED) {
            ESP_LOGI(TAG, ">>> Wake word detected (index=%d)", res->wake_word_index);
            if (multinet && mn_data) {
                s_cmd_mode = true;
                s_mn_filled = 0;
                led_set_green();
                multinet->clean(mn_data);
            } else {
                ESP_LOGI(TAG, "Command recognition unavailable -> ignoring wake");
            }
        }

        /* 7) 指令识别：喂 MultiNet，累积到 mn_chunk 后 detect */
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
                                    if (!ok)
                                        ESP_LOGW(TAG, "apply failed: %s", esp_err_to_name(aerr));
                                } else {
                                    ESP_LOGW(TAG, "WiFi not connected; cannot control lights");
                                }
                            } else {
                                ESP_LOGW(TAG, "unknown command id %d", r->command_id[0]);
                            }
                        }
                        if (ok) led_set_red(); else led_set_blue();   /* 成功红 / 失败蓝 */
                        vTaskDelay(600 / portTICK_PERIOD_MS);
                        /* 保持命令模式：无需二次唤醒，直接说下一条指令；
                         * 直到命令窗口超时（TIMEOUT）才回到唤醒监听 */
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
                    }
                }
            }
        }
    }
}
