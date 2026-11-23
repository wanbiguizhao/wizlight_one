# =============================================================================
# ncnn 裁剪清单（唯一来源）
#
# 这份清单同时决定两件事，二者由 CMakeLists.txt 保证严格一致：
#   1. 编译哪些源文件（NCNN_CORE_SRCS + NCNN_LAYERS 对应的 layer/*.cpp）；
#   2. 生成什么样的层注册表（layer_registry.h / layer_declaration.h /
#      layer_type_enum.h）。
# 所以“库里编了哪些层”和“注册表里能创建哪些层”不会出现不一致。
#
# 裁剪依据：ESP32-S3 + ESP-IDF，跑 sherpa-ncnn（zipformer / paraformer /
# whisper 这类流式 transducer、CTC、AED 结构的 ASR 模型），先用 float32
# 参考实现跑通。
#
# 注意：sherpa-ncnn 的自定义层（SherpaMetaData / Stack / …）不在本清单里，
# 它们在平级组件 components/sherpa_ncnn/ 中，运行期注册，不进 ncnn 静态层表。
#
# 不参与编译的部分（源文件保留在 src/ 下，需要时把类名加回 NCNN_LAYERS 即可）：
#   * 视觉/检测：PriorBox、DetectionOutput、Yolo*、ROI*、Proposal、Reorg、
#     DeformableConv2D、PixelShuffle、ShuffleChannel、Normalize、GridSample、
#     Fold、Unfold、SPP、StatisticsPooling …
#   * 3D 卷积：Convolution3D、Deconvolution3D、Pooling3D …
#   * int8 量化：Quantize、Dequantize、Requantize（当前 float32 路线）
#   * 不常用数值层：BNLL、CELU、Shrink、Diag、Flip、Threshold、Log、Power、
#     MVN、ArgMax、LRN …
#   * 核心层：gpu/vulkan（gpu.cpp、command.cpp、pipeline*.cpp、simplevk.cpp）、
#     图像处理（mat_pixel*.cpp、simpleocv.cpp）、c_api.cpp、benchmark.cpp、
#     精简实现（simplestl/simpleomp/simplemath.cpp）
# =============================================================================

# ---------------------------------------------------------------------------
# 核心源文件：ncnn 运行时（Mat/Net/Layer/Option/ParamDict/ModelBin/DataReader）
# ---------------------------------------------------------------------------
set(NCNN_CORE_SRCS
    src/allocator.cpp     # fastMalloc / PoolAllocator
    src/blob.cpp          # Blob
    src/cpu.cpp           # 线程数、CPU 特性查询（xtensa 恒为通用实现）
    src/datareader.cpp    # DataReaderFromMemory / DataReaderFromStdio
    src/expression.cpp    # param 里的列表表达式（多输出 blob 简写）
    src/layer.cpp         # 层注册表 / create_layer
    src/mat.cpp           # Mat 内存布局与基础算子
    src/modelbin.cpp      # 权重读取（fp32 / fp16 存储）
    src/net.cpp           # 图加载与前向
    src/option.cpp        # Option
    src/paramdict.cpp     # ParamDict
)

# ---------------------------------------------------------------------------
# 参与编译的层：类名必须与 src/layer/<小写类名>.h 中的类名完全一致
# ---------------------------------------------------------------------------
set(NCNN_LAYERS
    # --- 图结构 / 张量搬运 ---
    Input                 # 模型输入
    MemoryData            # 常量张量（位置编码、mask 等）
    Split                 # 多输出复制
    Concat                # 拼接（沿 w/h/c 轴）
    Reshape
    Flatten
    Permute               # 维度置换（ASR 里转置 B/T/C 常用）
    Squeeze
    ExpandDims
    Slice                 # 切块（chunk 划分）
    Crop
    Padding
    Tile                  # 广播/复制（位置编码扩展）
    Noop                  # pnnx 导出的恒等节点

    # --- 卷积 / 仿射 / 词嵌入 ---
    Convolution
    ConvolutionDepthWise
    Convolution1D         # 1D 卷积（音频特征下采样）
    ConvolutionDepthWise1D
    InnerProduct          # 全连接（projection / 分类头）
    MatMul                # 注意力里的 Q·K^T、加权求和
    Gemm
    Embed                 # token / prompt 嵌入查表

    # --- 归一化与逐通道仿射 ---
    BatchNorm
    LayerNorm             # transformer 主干
    GroupNorm
    RMSNorm               # 部分 LLM/ASR 主干用
    Scale
    Bias

    # --- 激活函数 ---
    ReLU
    Clip                  # ReLU6 / 截断
    Sigmoid
    TanH
    HardSigmoid
    HardSwish
    Swish
    GELU                  # conformer / transformer FFN
    ELU
    Softplus
    PReLU
    Erf                   # GELU 的精确形式
    Mish                  # fused_activation.h 里 conv/innerproduct 的融合激活分支
    GLU                   # 门控线性单元（sherpa-ncnn zipformer encoder 里出现 24 次）

    # --- 逐元素与规约 ---
    BinaryOp              # add/mul/sub/div/pow/rdiv …
    Eltwise
    UnaryOp               # abs/neg/floor/ceil/sin/cos …（pnnx 常导出）
    Reduction             # mean/sum/max（mask 归一化）
    Softmax               # 注意力权重、CTC 后处理

    # --- 注意力 / 序列 ---
    MultiHeadAttention    # 多头注意力
    SDPA                  # scaled dot-product attention
    RotaryEmbed           # RoPE 位置编码
    CumulativeSum         # 流式分块 offset
    Dropout               # 推理期恒等，仅为兼容 pnnx 导出

    # --- 池化 / 上采样 / 类型转换 ---
    Pooling
    Pooling1D
    Interp                # 上采样（whisper 等前端）
    Cast                  # dtype 转换节点

    # --- 核心工具层（不是模型里的层，但 mat.cpp 内部会 create_layer）---
    # mat.cpp 的 convert_packing() / quantize_to_int8() / dequantize_from_int32() /
    # requantize_from_int32_to_int8() 里硬编码了这几个 LayerType，
    # 少了会在编译期报 “'Packing' is not a member of 'ncnn::LayerType'”。
    Packing               # convert_packing（use_packing_layout 打开时）
    Quantize              # quantize_to_int8 工具函数
    Dequantize            # dequantize_from_int32 工具函数
    Requantize            # requantize_from_int32_to_int8 工具函数
)
