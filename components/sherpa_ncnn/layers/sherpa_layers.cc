#include "sherpa_layers.h"

#include "meta-data.h"
#include "poolingmodulenoproj.h"
#include "simpleupsample.h"
#include "stack.h"
#include "tensorasstrided.h"

namespace ncnn {

// 内置层表（layer_registry.h）里引用的就是这几个符号。
// 上游各 .cc 里的 creator 是 static 的，只能在 sherpa_ncnn 命名空间内用，
// 所以这里重新导出成 ncnn::<Name>_layer_creator。
Layer* SherpaMetaData_layer_creator(void* /*userdata*/) { return new sherpa_ncnn::MetaData(); }
Layer* PoolingModuleNoProj_layer_creator(void* /*userdata*/) { return new sherpa_ncnn::PoolingModuleNoProj(); }
Layer* SimpleUpsample_layer_creator(void* /*userdata*/) { return new sherpa_ncnn::SimpleUpsample(); }
Layer* Stack_layer_creator(void* /*userdata*/) { return new sherpa_ncnn::Stack(); }
Layer* TensorAsStrided_layer_creator(void* /*userdata*/) { return new sherpa_ncnn::TensorAsStrided(); }

}  // namespace ncnn

namespace sherpa_ncnn {

void RegisterSherpaCustomLayers(ncnn::Net& net) {
  // 顺序与 sherpa-ncnn/sherpa-ncnn/csrc/model.cc 一致
  net.register_custom_layer("SherpaMetaData", ncnn::SherpaMetaData_layer_creator);
  net.register_custom_layer("PoolingModuleNoProj", ncnn::PoolingModuleNoProj_layer_creator);
  net.register_custom_layer("TensorAsStrided", ncnn::TensorAsStrided_layer_creator);
  net.register_custom_layer("SimpleUpsample", ncnn::SimpleUpsample_layer_creator);
  net.register_custom_layer("Stack", ncnn::Stack_layer_creator);
}

}  // namespace sherpa_ncnn
