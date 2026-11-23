# ncnn（ESP32-S3 裁剪版）

给 ESP32-S3 + ESP-IDF 6.0.2 用的 ncnn 组件，服务于 sherpa-ncnn 系列 ASR 模型。
目前目标是 **先跑通 float32 参考实现**，量化与 esp-nn 加速放到后续。

本组件是**纯 ncnn**：不包含、也不感知 sherpa-ncnn。sherpa-ncnn 的自定义层
（`SherpaMetaData`、`Stack` 等）在平级组件 [components/sherpa_ncnn](../sherpa_ncnn/README.md) 里，
依赖方向是 `sherpa_ncnn -> ncnn` 单向。

## 当前状态（已实测）

| 项目 | 结果 |
| --- | --- |
| 编译 | `idf.py build` 通过（ESP-IDF 6.0.2 / esp32s3） |
| 组成 | 11 个核心源文件 + 60 个内置层 |
| 固件占用 | `libncnn.a` 链接后约 **186 KB 代码 + 4 KB 常量**（未用到的层被 `--gc-sections` 掉） |
| 整个 app | 约 1.77 MB，`factory` 分区 8 MB |
| 自检 | 启动时 `ncnn_probe()` 打印 `ncnn: self-test 52/52 layers ok`、`sherpa: self-test 5/5 …`、`load_param_mem -> 0` |

启动自检在 `main/ncnn_probe.cpp`，只在串口打印几行日志；不想要就删掉
`main/main.c` 里那一行 `ncnn_probe();`（组件本身不受影响）。


## 目录

| 路径 | 说明 |
| --- | --- |
| `CMakeLists.txt` | IDF 组件入口：按清单编译源码，并生成三份层表头文件 |
| `ncnn_layers.cmake` | **唯一的裁剪清单**：核心源文件 + 参与编译的层 |
| `src/` | ncnn 上游源码（保留完整，未参与编译的文件也在这里） |
| `src/platform.h` | ESP32-S3 的裁剪开关（等价于官方 platform.h.in 展开结果） |
| `src/ncnn_export.h` | 静态库用的空导出宏（官方由 CMake 生成） |
| `tools/check_param_layers.py` | 在 PC 上校验某个 `.param` 需要的层是否都在清单里（同时读 ncnn 和 sherpa_ncnn 两份清单） |

## 裁剪是怎么保证正确的

`ncnn_layers.cmake` 里的 `NCNN_LAYERS` 同时驱动两件事：

1. 编译哪些 `src/layer/<层>.cpp`；
2. 生成 `layer_registry.h` / `layer_declaration.h` / `layer_type_enum.h` 的内容。

层注册表、类型枚举、编译进库的层三者由同一份清单生成，顺序和数量天然一致，
不会出现"注册表里有、库里没有 → 运行期 create_layer 返回 0"这种问题。
清单里写了不存在的层文件时，CMake 直接 `FATAL_ERROR`，不会静默通过。

## 改裁剪清单

只改 `ncnn_layers.cmake`：

```cmake
set(NCNN_LAYERS
    Convolution
    ...
)
```

- 加层：把类名（与 `src/layer/<小写名>.h` 中的类名一致）加进去，重新编译即可。
- 删层：从列表里去掉，源文件仍保留，随时可以加回来。
- 注意：`mat.cpp` 内部会直接 `create_layer()` 几个工具层（`Packing`、`Quantize`、
  `Dequantize`、`Requantize`），这些不能删，否则编译期就会报错。

sherpa-ncnn 的自定义层不在这个清单里，见 `components/sherpa_ncnn/sherpa_layers.cmake`。

## 验证某个模型是否需要补层

```powershell
python components\ncnn\tools\check_param_layers.py path\to\model.param
```

两份清单合起来算（当前 59 + 5 = 64 个）。输出会列出：

- `[缺失]`：模型用到但清单里没有的层 → 内置层补进 `NCNN_LAYERS`，
  自定义层补进 `components/sherpa_ncnn/sherpa_layers.cmake` 的 `NCNN_CUSTOM_LAYERS`；
- `[可再裁]`：清单里有、该模型没用到的层 → 可作为后续收紧依据。

正常覆盖时退出码为 0。不需要编译、不需要板子。

## 当前编译开关（`src/platform.h`）

| 开关 | 值 | 原因 |
| --- | --- | --- |
| `NCNN_STRING` | 1 | 文本 param 按层名查找 |
| `NCNN_STDIO` | 1 | 从 SPIFFS/内存读取 param 与 model |
| `NCNN_VALIDATION` | 0 | 省代码体积 |
| `NCNN_PIXEL*` | 0 | ASR 不做图像处理 |
| `NCNN_VULKAN` | 0 | ESP32-S3 无 Vulkan |
| `NCNN_THREADS` / `NCNN_OPENMP` | 0 | 单线程；层里的 `#pragma omp` 是空操作 |
| `NCNN_RUNTIME_CPU` | 0 | xtensa 只有通用实现，不做运行时分发 |
| `NCNN_INT8` / `NCNN_BF16` | 0 | 先 float32 跑通 |
| `NCNN_BATCH` | 0 | 不做 batch 维推理 |
| `NCNN_C_API` | 0 | 不需要 C API |

不编译的核心文件：`gpu.cpp`、`command.cpp`、`pipeline*.cpp`、`simplevk.cpp`、
`mat_pixel*.cpp`、`simpleocv.cpp`、`c_api.cpp`、`benchmark.cpp`、
`simplestl/simpleomp/simplemath.cpp`。

## 模型放哪

模型最终放 `model` 分区（SPIFFS，见 `partitions.csv`），运行时用
`ncnn::Net::load_param(path)` / `load_model(path)` 从挂载点读取。
`NCNN_STDIO=1` 就是为此保留的。

## 与顶层 `ncnn/` 的关系

仓库根目录的 `ncnn/` 是完整上游源码（含 `cmake/`、`tools/`、`tests/`、各平台
toolchain），**仅作参考与同步来源，不参与 IDF 编译**。本组件只取了其中的 `src/`。

## 已知限制

- 没有 esp-nn 加速：`Convolution` 走通用 C 实现，速度会明显慢于 ESP32-S3 的 AI 指令。
  后续接 esp-nn 时，在 `CMakeLists.txt` 里加 `REQUIRES esp-nn` 并改 `convolution.cpp`。
- 单线程、float32，大模型的内存占用要靠 PSRAM（工程已开 `CONFIG_SPIRAM`）。
- 自定义层（如 sherpa-ncnn 自己的 `SherpaMetaData` 之类）目前没有接入点；
  真正跑模型前若 `check_param_layers.py` 报出非 ncnn 内置层名，需要在这里补
  自定义层目录并注册。
