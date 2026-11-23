#ifndef SHERPA_NCNN_LAYERS_H_
#define SHERPA_NCNN_LAYERS_H_

#include "layer.h"
#include "net.h"

// sherpa-ncnn 的自定义 ncnn 层（来源：sherpa-ncnn/sherpa-ncnn/csrc，Apache-2.0）。
// zipformer 系列模型的 param 里会直接出现 SherpaMetaData / PoolingModuleNoProj /
// SimpleUpsample / Stack / TensorAsStrided 这些层名，缺一个就 load_param 失败。
//
// 上游是在每个 Net 上 register_custom_layer()；这里额外把它们挂进 ncnn 的内置层表，
// 于是 create_layer("Stack") 直接可用，应用侧不需要再手工注册。

namespace ncnn {

Layer* SherpaMetaData_layer_creator(void* userdata);
Layer* PoolingModuleNoProj_layer_creator(void* userdata);
Layer* SimpleUpsample_layer_creator(void* userdata);
Layer* Stack_layer_creator(void* userdata);
Layer* TensorAsStrided_layer_creator(void* userdata);

}  // namespace ncnn

namespace sherpa_ncnn {

// 与上游 model.cc 等价（5 个层全部注册）。内置层表已含这些层，
// 正常加载模型不需要调用；保留它是为了和 sherpa-ncnn 的行为保持一致。
void RegisterSherpaCustomLayers(ncnn::Net& net);

}  // namespace sherpa_ncnn

#endif  // SHERPA_NCNN_LAYERS_H_
