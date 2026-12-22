/* host 单测专用 sdkconfig 替身：对齐 Kconfig.projbuild 的出厂默认。
 * WIZREC_ENABLE 默认 y；POLICY 默认 ALL（故不定义 POLICY_RECOGNIZED）。 */
#pragma once
#define CONFIG_WIZREC_ENABLE 1