#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/rmt_tx.h"
#include "driver/rmt_encoder.h"
#include "esp_log.h"
#include "pin_config.h"
#include "led.h"

static const char *TAG = "LED";

#if LED_TYPE_WS2812
static rmt_channel_handle_t s_chan = NULL;
static rmt_encoder_handle_t s_enc = NULL;

/* WS2812 是单线协议：800kHz，每 bit 1.25us。
 * 编码（RMT 分辨率 10MHz = 100ns/tick）：
 *   逻辑 0：高 300ns + 低 900ns  → duration 3 + 9
 *   逻辑 1：高 900ns + 低 300ns  → duration 9 + 3
 * 帧末 40us 低电平作为复位码。                        */
static void ws2812_send_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    uint8_t grb[3] = { g, r, b }; /* WS2812 颜色字节序是 GRB */

    rmt_transmit_config_t tx = {
        .loop_count    = 0,
        .flags         = { .eot_level = 0 }, /* 传输结束拉低；两次传输间空闲低电平即 WS2812 复位 */
    };
    /* [diag] 临时：打印发送/等待返回值，定位 RMT 卡死行（确认后移除） */
    esp_err_t tx_err = rmt_transmit(s_chan, s_enc, grb, 3, &tx);
    ESP_LOGI(TAG, "[diag] ws2812 tx rgb(%u,%u,%u) err=%s",
             (unsigned)r, (unsigned)g, (unsigned)b, esp_err_to_name(tx_err));
    esp_err_t wait_err = rmt_tx_wait_all_done(s_chan, portMAX_DELAY);
    ESP_LOGI(TAG, "[diag] ws2812 wait done err=%s", esp_err_to_name(wait_err));
}
#endif /* LED_TYPE_WS2812 */

void led_init(void)
{
#if LED_TYPE_WS2812
    rmt_tx_channel_config_t chan = {
        .gpio_num        = PIN_LED_WS2812,
        .clk_src         = RMT_CLK_SRC_DEFAULT,
        .resolution_hz   = 10 * 1000 * 1000, /* 10MHz */
        .mem_block_symbols = 64,             /* 24bit × 2 symbol = 48，留余量 */
        .trans_queue_depth = 4,
    };
    ESP_ERROR_CHECK(rmt_new_tx_channel(&chan, &s_chan));

    /* rmt_symbol_word_t: 先 level0 持续 duration0，再 level1 持续 duration1。
     * WS2812 每 bit 先高后低：逻辑0 = 高300ns+低900ns；逻辑1 = 高900ns+低300ns。 */
    rmt_bytes_encoder_config_t enc = {
        .bit0 = { .level0 = 1, .duration0 = 3, .level1 = 0, .duration1 = 9 },
        .bit1 = { .level0 = 1, .duration0 = 9, .level1 = 0, .duration1 = 3 },
        .flags = { .msb_first = true },  /* v6.0.2: msb_first 在 flags 子结构里 */
    };
    ESP_ERROR_CHECK(rmt_new_bytes_encoder(&enc, &s_enc));

    ESP_ERROR_CHECK(rmt_enable(s_chan));
    ESP_LOGI(TAG, "WS2812B ready on GPIO %d", PIN_LED_WS2812);
#else
    gpio_config_t g = {
        .pin_bit_mask = 1ULL << PIN_LED_GREEN,
        .mode         = GPIO_MODE_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&g));
    gpio_set_level(PIN_LED_GREEN, 0);
    ESP_LOGI(TAG, "Green LED ready on GPIO %d", PIN_LED_GREEN);
#endif
}

void led_set_green(void)
{
#if LED_TYPE_WS2812
    ws2812_send_rgb(0, 255, 0);
#else
    gpio_set_level(PIN_LED_GREEN, 1);
#endif
}

void led_set_red(void)
{
#if LED_TYPE_WS2812
    ws2812_send_rgb(255, 0, 0);
#else
    /* 普通绿 LED 无法变红，退化为点亮（占位） */
    gpio_set_level(PIN_LED_GREEN, 1);
#endif
}

void led_set_blue(void)
{
#if LED_TYPE_WS2812
    ws2812_send_rgb(0, 0, 255);
#else
    /* 普通绿 LED 无法变蓝，退化为快闪两下（失败占位，与成功常亮区分） */
    for (int i = 0; i < 2; i++) {
        gpio_set_level(PIN_LED_GREEN, 1);
        vTaskDelay(120 / portTICK_PERIOD_MS);
        gpio_set_level(PIN_LED_GREEN, 0);
        vTaskDelay(120 / portTICK_PERIOD_MS);
    }
#endif
}

void led_off(void)
{
#if LED_TYPE_WS2812
    ws2812_send_rgb(0, 0, 0);
#else
    gpio_set_level(PIN_LED_GREEN, 0);
#endif
}
