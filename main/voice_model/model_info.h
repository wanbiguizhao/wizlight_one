/* 自动生成：pipeline/s5_quant_deploy.py
 * 模型/输入/阈值/资源信息。请勿手改，改配置后重新生成。
 */
#ifndef VC_MODEL_INFO_H
#define VC_MODEL_INFO_H

#include <stdint.h>

#define VC_INPUT_C   1
#define VC_INPUT_T   576   /* 窗口上限，推理按有效帧动态传入 */
#define VC_INPUT_F   40
#define VC_INPUT_BUCKET 32  /* 前端把帧数补到该粒度的整数倍 */

#define VC_DECODE_STRUCTURED 1  /* 参数头是否在合法子集内解码 */
#define VC_MODEL_ARCH "ds_cnn_v2"

#define VC_NUM_ROOMS      6
#define VC_NUM_ACTIONS    5
#define VC_NUM_PARAMS     7
#define VC_INVALID_ROOM   5
#define VC_INVALID_ACTION 4
#define VC_INVALID_PARAM  6

#define VC_THRESHOLD_ROOM   0.550000f
#define VC_THRESHOLD_ACTION 0.550000f
#define VC_THRESHOLD_PARAM  0.550000f

/* 本地裁剪 ncnn 为 float32 参考实现，无 use_esp_nn 字段；置 0。
 * 若后续接入带 ESP-NN 后端的 ncnn port，再改回 1。 */
#define VC_ENABLE_ESP_NN 0

#define VC_INPUT_BLOB "in0"
#define VC_BLOB_ROOM  "out0"
#define VC_BLOB_ACTION "out1"
#define VC_BLOB_PARAM "out2"

#define VC_MODEL_PARAMS          39570
#define VC_MODEL_INT8_BYTES      42912   /* 备用，当前组件未开 NCNN_INT8，未嵌入 */
#define VC_MODEL_FP32_BYTES      156852  /* 当前嵌入 Flash 的 FP32 权重实际字节数（理论预算 39570×4=158280） */
#define VC_ACTIVATION_PEAK_BYTES 552960
#define VC_PSRAM_ARENA_BYTES     442368
#define VC_TASK_STACK_BYTES      16384

#endif /* VC_MODEL_INFO_H */
