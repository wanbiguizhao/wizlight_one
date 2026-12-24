---
name: ws2812-rmt-robustness
description: ESP32 WS2812（RMT 驱动）灯态残留与发送卡死的防护。当 WS2812 灯不灭/颜色停在上一帧、rmt_tx_wait_all_done 挂起、LED 调用把整个任务冻死、或需要判断黑帧是否正常锁存时使用。给出黑帧锁存判据、portMAX_DELAY 无限等待的风险与有限超时+返回值检查+补发黑帧的加固写法。
---

# WS2812 RMT 发送健壮性

## 黑帧锁存判据

`led_off()` 发 `rgb(0,0,0)`，只要 `rmt_transmit` 与 `rmt_tx_wait_all_done` 都返回 `ESP_OK`，黑帧即正常锁存，灯应熄灭。`eot_level=0` + 帧间空闲低电平已构成 WS2812 复位码，**无需额外补复位码**。诊断时打印这两个返回值即可判断发送链路是否健康。

## 核心风险：无限等待

```c
rmt_transmit(s_chan, s_enc, grb, 3, &tx);   // 返回值常被忽略
rmt_tx_wait_all_done(s_chan, portMAX_DELAY); // 无限等
```

`rmt_tx_wait_all_done(..., portMAX_DELAY)` 一旦某次发送完成中断在 WiFi 射频中断抢占下偶发漏服务，就**永久挂起调用任务**：灯停在上一帧颜色、后续逻辑全停、串口失声。这是偶发"绿灯常亮+任务卡死"的典型机理。

## 加固写法

有限超时 + 检查返回值 + 失败补发黑帧，避免单点 RMT 异常冻死任务：

```c
static void ws2812_send_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    uint8_t grb[3] = { g, r, b };
    rmt_transmit_config_t tx = { .loop_count = 0, .flags = { .eot_level = 0 } };
    esp_err_t err = rmt_transmit(s_chan, s_enc, grb, 3, &tx);
    if (err != ESP_OK) { ESP_LOGW(TAG, "ws2812 tx fail: %s", esp_err_to_name(err)); return; }
    err = rmt_tx_wait_all_done(s_chan, pdMS_TO_TICKS(100));   /* 有限超时 */
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ws2812 wait timeout: %s; retry black", esp_err_to_name(err));
        uint8_t black[3] = {0,0,0};
        rmt_transmit(s_chan, s_enc, black, 3, &tx);
        rmt_tx_wait_all_done(s_chan, pdMS_TO_TICKS(100));
    }
}
```

## 诊断

临时打印每次 `tx rgb(...) err=...` 与 `wait done err=...`。复现时最后停在 `tx` 之后没有 `wait done` → 坐实等待挂起。定位与复现流程见 esp32-led-stuck-diagnosis。