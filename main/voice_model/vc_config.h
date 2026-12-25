/*
 * vc_config.h — 语音后端编译开关（编译期选择，不占运行期判断）
 *
 * 三种后端三选一，通过编译命令 / Kconfig 宏控制：
 *
 *   VC_VOICE_BACKEND_ESPSR       原 esp-sr 链路：WakeNet + MultiNet(mn6_cn) 命令词（默认）
 *   VC_VOICE_BACKEND_WAKE_NCNN   混合：esp-sr WakeNet 唤醒门控，命中后交自训练 ncnn 识别（legacy）
 *   VC_VOICE_BACKEND_ASR         局域网 ASR 主机：WakeNet 门控 -> 一句 PCM 上传主机识别
 *
 * 历史说明：纯常开的自训练 ncnn 后端（`-DVC_VOICE_BACKEND=ncnn`，能量 VAD 常开监听）
 * 已下架，不再提供；其识别侧代码仅由 wake_ncnn 混合链路复用。
 *
 * 选择方式（二选一）：
 *   1) menuconfig：菜单 "WizLight Voice" -> Voice backend
 *   2) 命令行：idf.py -DVC_VOICE_BACKEND=espsr|wake_ncnn|asr
 *
 * 只编译被选中后端的源文件与资源，其余链路不进固件。
 */
#ifndef VC_CONFIG_H
#define VC_CONFIG_H

/* 后端选择优先级：命令行探测宏 > 已落盘 Kconfig（sdkconfig.h）> 默认 espsr。
 * C 预处理器不能用 == 比较未加引号的标识符（未定义符号被当作 0），也不能在
 * #if 里做字符串比较；因此 CMakeLists 把命令行后端值映射成下面三个独立探测宏之一：
 *   VC_VOICE_BACKEND_espsr / VC_VOICE_BACKEND_wake_ncnn / VC_VOICE_BACKEND_asr，
 * 这里只做 defined() 判定，最稳。 */
#if defined(VC_VOICE_BACKEND_wake_ncnn)
#  define VC_VOICE_BACKEND_WAKE_NCNN 1
#elif defined(VC_VOICE_BACKEND_asr)
#  define VC_VOICE_BACKEND_ASR 1
#elif defined(VC_VOICE_BACKEND_espsr)
#  define VC_VOICE_BACKEND_ESPSR 1
#elif defined(CONFIG_VC_VOICE_BACKEND_WAKE_NCNN)
#  define VC_VOICE_BACKEND_WAKE_NCNN 1
#elif defined(CONFIG_VC_VOICE_BACKEND_ASR)
#  define VC_VOICE_BACKEND_ASR 1
#elif defined(CONFIG_VC_VOICE_BACKEND_ESPSR)
#  define VC_VOICE_BACKEND_ESPSR 1
#else
#  define VC_VOICE_BACKEND_ESPSR 1   /* 默认保留原 esp-sr 命令词模式 */
#endif

/* 混合链路本质是「WakeNet 门控 + ncnn 识别」，识别侧复用 ncnn 后端代码 */
#if defined(VC_VOICE_BACKEND_WAKE_NCNN) && !defined(VC_VOICE_BACKEND_NCNN)
#  define VC_VOICE_BACKEND_NCNN 1
#endif

/* 互斥校验：只统计两个独立主后端 ESPSR / WAKE_NCNN / ASR；NCNN 是被混合链路复用的
 * 识别侧宏（见上方复用补定义），与 WAKE_NCNN 同时出现不算冲突。 */
#if defined(VC_VOICE_BACKEND_ESPSR) && defined(VC_VOICE_BACKEND_WAKE_NCNN)
#  error "only one voice backend may be selected"
#endif
#if defined(VC_VOICE_BACKEND_ESPSR) && defined(VC_VOICE_BACKEND_ASR)
#  error "only one voice backend may be selected"
#endif
#if defined(VC_VOICE_BACKEND_WAKE_NCNN) && defined(VC_VOICE_BACKEND_ASR)
#  error "only one voice backend may be selected"
#endif
#if defined(VC_VOICE_BACKEND_ESPSR) && defined(VC_VOICE_BACKEND_NCNN) && !defined(VC_VOICE_BACKEND_WAKE_NCNN)
#  error "only one voice backend may be selected"
#endif

/* 后端中文名（启动日志用，便于核对烧录的镜像） */
#if defined(VC_VOICE_BACKEND_WAKE_NCNN)
#  define VC_BACKEND_NAME "WakeNet(wake) + self-trained ncnn"
#elif defined(VC_VOICE_BACKEND_ASR)
#  define VC_BACKEND_NAME "LAN ASR host (WakeNet gating + upload)"
#elif defined(VC_VOICE_BACKEND_ESPSR)
#  define VC_BACKEND_NAME "esp-sr WakeNet + MultiNet"
#endif

/* ncnn 模型权重格式：裁剪后的本地 ncnn 未开 NCNN_INT8，int8.param 第 8 参
 * （int8_scale_term）会直接判 load_param 失败，因此当前固定用 FP32 产物
 * model.ncnn.param/.bin。后续若给组件打开 NCNN_INT8 并补齐 int8 前向，再切回 int8。 */
#if !defined(VC_MODEL_QUANT)
#  define VC_MODEL_QUANT fp32
#endif

#endif /* VC_CONFIG_H */
