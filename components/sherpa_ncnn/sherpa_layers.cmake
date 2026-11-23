# =============================================================================
# sherpa-ncnn 自定义层清单（唯一来源）
#
# 这里的名字必须和上游 sherpa-ncnn/sherpa-ncnn/csrc/model.cc 里
# register_custom_layer() 传的字符串完全一致，因为模型的 param 里写的就是这些名字：
#   SherpaMetaData / PoolingModuleNoProj / SimpleUpsample / Stack / TensorAsStrided
# （上游的 RegisterTensorSimpleUpsampleLayer 注册的字符串是 "SimpleUpsample"）
#
# 每个名字对应 layers/sherpa_layers.cc 里的 <Name>_layer_creator。
# 这些层不是 ncnn 内置层，不会进 ncnn 的静态层表；加载模型前调一次
# sherpa_ncnn::RegisterSherpaCustomLayers(net) 即可（上游 model.cc 内部也是这么做的）。
# =============================================================================

set(NCNN_CUSTOM_LAYERS
    SherpaMetaData        # 模型元信息（arg0 区分 zipformer / LSTM / ConvEmformer）
    PoolingModuleNoProj   # zipformer
    SimpleUpsample        # zipformer
    Stack                 # zipformer
    TensorAsStrided       # zipformer
)

set(NCNN_CUSTOM_SRCS
    layers/meta-data.cc
    layers/poolingmodulenoproj.cc
    layers/simpleupsample.cc
    layers/stack.cc
    layers/tensorasstrided.cc
    layers/sherpa_layers.cc   # 把上面 5 个类导出成 ncnn::<Name>_layer_creator + 注册函数
)
