/* host 单测替身：可控假时钟（微秒），测试可任意推进，不依赖真实时间。 */
#pragma once
#include <stdint.h>
extern int64_t g_host_time_us;
int64_t esp_timer_get_time(void);