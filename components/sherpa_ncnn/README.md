# sherpa_ncnn（ESP32-S3 移植）

sherpa-ncnn 的 ESP-IDF 组件，依赖平级组件 [ncnn](../ncnn/README.md)。
依赖方向是单向的：`sherpa_ncnn -> ncnn`，ncnn 不知道 sherpa 的存在。

目前只包含 **zipformer 系列模型必需的 5 个自定义 ncnn 层**；模型加载器、
特征前端、解码器还没搬，后续按上游 `csrc/` 的结构继续放：

```
components/sherpa_ncnn/
  layers/          # 已完成：自定义 ncnn 层 + 注册
  model/           # 待移植：model.cc / zipformer-model.cc / lstm-model.cc
  frontend/        # 待移植：features.cc（kaldi fbank）
  decode/          # 待移植：greedy-search / modified-beam-search / endpoint
```

## 当前状态

| 项目 | 结果 |
| --- | --- |
| 编译 | `idf.py build` 通过（ESP-IDF 6.0.2 / esp32s3） |
| 内容 | 5 个自定义层 + 注册胶水 |
| 固件占用 | `libsherpa_ncnn.a` 链接后约 **6.8 KB 代码 + 0.2 KB 常量** |
| 自检 | 启动时打印 `sherpa: self-test 5/5 custom layers registered`，`load_param_mem(sherpa) -> 0` |

## 为什么是平级组件

自定义层本质是 ncnn 的 `Layer` 子类，但它们属于 sherpa-ncnn（Apache-2.0），
不属于 ncnn（BSD-3）。放在平级组件里带来三件事：

1. **ncnn 保持纯净**：`LayerType` 枚举、静态层表里不会出现 sherpa 的名字；
2. **可裁剪**：没人引用时整个 `libsherpa_ncnn.a` 会被链接器丢掉；如果塞进 ncnn
   的静态层表，注册表会持有 creator 指针，`--gc-sections` 就失效了；
3. **边界清晰**：将来 `model.cc`、`features.cc`、decoder 这些真正的“上层代码”
   天然属于这里，不会继续往 ncnn 里长。

代价是加载模型前要注册一次（上游也是这么做的）：

```cpp
ncnn::Net net;
sherpa_ncnn::RegisterSherpaCustomLayers(net);  // 必须在 load_param 之前
net.load_param("model/encoder.ncnn.param");
```

## 层清单与注册

清单在 `sherpa_layers.cmake`（唯一来源）：

| 注册名（param 里出现） | 源文件 | 用途 |
| --- | --- | --- |
| `SherpaMetaData` | `layers/meta-data.cc` | 模型元信息（`arg0` 区分 zipformer / LSTM / ConvEmformer） |
| `PoolingModuleNoProj` | `layers/poolingmodulenoproj.cc` | zipformer pooling 模块 |
| `SimpleUpsample` | `layers/simpleupsample.cc` | zipformer 上采样 |
| `Stack` | `layers/stack.cc` | zipformer 堆叠 |
| `TensorAsStrided` | `layers/tensorasstrided.cc` | zipformer stride 视图 |

注册名与上游 `sherpa-ncnn/sherpa-ncnn/csrc/model.cc` 里
`register_custom_layer()` 传的字符串逐字一致（注意 `RegisterTensorSimpleUpsampleLayer`
注册的字符串是 `SimpleUpsample`）。

加一个新自定义层：

1. 把 `.h/.cc` 放进 `layers/`，include 改成本地文件名；
2. 在 `sherpa_layers.cmake` 的 `NCNN_CUSTOM_LAYERS` / `NCNN_CUSTOM_SRCS` 各加一行；
3. 在 `layers/sherpa_layers.cc` 里加 `<Name>_layer_creator`，并在
   `RegisterSherpaCustomLayers()` 里 `register_custom_layer("<Name>", …)`。

## 移植时的两处适配

其余代码与上游逐行一致，只改了两处：

1. `#include "sherpa-ncnn/csrc/xxx.h"` → `#include "xxx.h"`（现在同目录）；
2. 虚函数签名的 `int32_t` 统一改成 `int`。xtensa-esp-elf 下 `int32_t` 实际是
   `long int`（实测 `__builtin_types_compatible_p(int32_t, int)` 为假），
   与基类 `ncnn::Layer` 的 `int` 不同，`override` 会报
   `conflicting return type specified`。

## 未移植

- TTS/VITS 的 `relative_embeddings_k/v_module`、`piecewise_rational_quadratic_transform_module`
  （定义在 `offline-tts-vits-model.cc` 里，ASR 用不到）；
- 模型加载、特征提取、解码器等上层逻辑（下一步）。
