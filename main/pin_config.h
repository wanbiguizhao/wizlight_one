#pragma once

/* ================= INMP441 I2S 麦克风 ================= */
/* INMP441 是 I2S 输出、24bit、16kHz 的 MEMS 麦克风。
 * L/R 脚接地 → 输出到左声道（WS 低电平期间有效）。      */
#define PIN_I2S_MCLK    (-1)   /* 不需要 MCLK */
#define PIN_I2S_BCLK    4      /* 接到 INMP441 SCK */
#define PIN_I2S_WS      5      /* 接到 INMP441 WS  */
#define PIN_I2S_DIN     6      /* 接到 INMP441 SD  */

/* ================= LED 灯珠 ================= */
/* 灯珠类型二选一：
 *   LED_TYPE_WS2812 = 1 → WS2812B 可编程灯珠（RMT 驱动，可任意颜色，用 PIN_LED_WS2812）
 *   LED_TYPE_WS2812 = 0 → 普通绿色 LED（GPIO 高电平点亮，用 PIN_LED_GREEN）         */
#define LED_TYPE_WS2812 1
#define PIN_LED_WS2812  48     /* WS2812B DIN 数据脚（多数 S3 开发板板载灯珠默认 48）*/
#define PIN_LED_GREEN   39     /* 普通绿 LED（LED_TYPE_WS2812=0 时使用）             */
