/*
 * ncnn_probe.cpp — 裁剪后的 ncnn + sherpa-ncnn 自定义层运行期自检
 *
 * 目的：证明“裁剪/移植正确”——
 *   1. 内置层表里确实有 ASR 需要的层（create_layer 能拿到对象）；
 *   2. sherpa-ncnn 的 5 个自定义层能通过 RegisterSherpaCustomLayers() 注册进 Net；
 *   3. 能真的从内存加载 param 并建立图（含 SherpaMetaData），不是只有符号编进来。
 *
 * 在任何 .param 模型到位之前，这一步就能在板子上确认组件是活的。
 * 日志关键字 "ncnn:" / "sherpa:"。
 */
#include <cstdio>

#include "layer.h"
#include "net.h"

#include "sherpa_layers.h"  // components/sherpa_ncnn

#include "ncnn_probe.h"

extern "C" void ncnn_probe(void)
{
    /* 挑的是 sherpa-ncnn（zipformer / paraformer / whisper）最常依赖的内置层，
     * 也是裁剪时最容易漏掉的那批。全都在，说明清单没把必要层裁掉。 */
    static const char* const kLayers[] = {
        "Input", "Convolution", "ConvolutionDepthWise", "Convolution1D",
        "ConvolutionDepthWise1D", "InnerProduct", "MatMul", "Gemm", "Embed",
        "BatchNorm", "LayerNorm", "GroupNorm", "RMSNorm", "Scale", "Bias",
        "MultiHeadAttention", "SDPA", "RotaryEmbed", "CumulativeSum",
        "Softmax", "GELU", "ReLU", "Sigmoid", "TanH", "Clip",
        "HardSigmoid", "HardSwish", "Swish", "ELU", "Mish", "Erf", "GLU",
        "BinaryOp", "Eltwise", "UnaryOp", "Reduction",
        "Concat", "Split", "Reshape", "Flatten", "Permute", "Squeeze",
        "ExpandDims", "Slice", "Crop", "Padding", "Tile", "MemoryData",
        "Pooling", "Pooling1D", "Interp", "Cast",
    };

    int ok = 0;
    int missing = 0;
    for (size_t i = 0; i < sizeof(kLayers) / sizeof(kLayers[0]); i++)
    {
        ncnn::Layer* layer = ncnn::create_layer(kLayers[i]);
        if (layer)
        {
            ok++;
            delete layer;
        }
        else
        {
            missing++;
            printf("ncnn: layer missing -> %s\n", kLayers[i]);
        }
    }

    printf("ncnn: self-test %d/%d layers ok, %d missing\n", ok, ok + missing, missing);

    /* sherpa-ncnn 自定义层：不在 ncnn 静态层表里，靠 Net 运行期注册。
     * 注册后用 custom_layer_to_index() 确认真的进了这个 Net 的自定义层表。 */
    static const char* const kSherpaLayers[] = {
        "SherpaMetaData", "PoolingModuleNoProj", "SimpleUpsample",
        "Stack", "TensorAsStrided",
    };

    ncnn::Net net;
    sherpa_ncnn::RegisterSherpaCustomLayers(net);

    int s_ok = 0;
    int s_missing = 0;
    for (size_t i = 0; i < sizeof(kSherpaLayers) / sizeof(kSherpaLayers[0]); i++)
    {
        if (net.custom_layer_to_index(kSherpaLayers[i]) >= 0)
        {
            s_ok++;
        }
        else
        {
            s_missing++;
            printf("sherpa: custom layer not registered -> %s\n", kSherpaLayers[i]);
        }
    }

    printf("sherpa: self-test %d/%d custom layers registered\n", s_ok, s_ok + s_missing);

    /* 端到端 1：最小图（Input + Split，无权重） */
    static const char kParamSplit[] =
        "7767517\n"
        "2 2\n"
        "Input    in0  0 1 data\n"
        "Split    s0   1 1 data out\n";

    /* 端到端 2：带 sherpa 自定义层的图（SherpaMetaData 是 0 进 0 出） */
    static const char kParamSherpa[] =
        "7767517\n"
        "2 1\n"
        "SherpaMetaData meta 0 0 0=1 1=12\n"
        "Input          in0  0 1 in0\n";

    printf("ncnn: load_param_mem(split)  -> %d\n", net.load_param_mem(kParamSplit));
    printf("ncnn: load_param_mem(sherpa) -> %d\n", net.load_param_mem(kParamSherpa));
}
