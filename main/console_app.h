#pragma once
#include "esp_err.h"

/* 启动串口命令行（UART0，115200 8N1，提示符 "wiz>"）。
 * 命令：wifi status | scan | set | connect | disconnect | forget、restart、help
 * 必须在 nvs_store_init() / wifi_app_init() 之后调用。 */
esp_err_t console_app_start(void);
