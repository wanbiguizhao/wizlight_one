/* host 单测替身：固定 MAC aa:bb:cc:dd:ee:ff -> clip_id 前缀 "ddeeff"。 */
#pragma once
#include <stdint.h>
#include "esp_err.h"
enum { ESP_MAC_WIFI_STA = 0 };
esp_err_t esp_read_mac(uint8_t *mac, int type);