/* host 单测替身：仅 rec_capture.c 用到的错误码子集，取值与 ESP-IDF 一致。 */
#pragma once
typedef int esp_err_t;
#define ESP_OK            0
#define ESP_FAIL          (-1)
#define ESP_ERR_NO_MEM    0x101
#define ESP_ERR_NOT_FOUND 0x105