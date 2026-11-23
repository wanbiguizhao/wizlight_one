# =============================================================================
# ncnn（裁剪版）—— ESP-IDF 组件
#
# 目标：在 ESP32-S3 上跑 sherpa-ncnn 系列 ASR 模型（先 float32 参考实现）。
# 裁剪清单见同目录 ncnn_layers.cmake：那里的 NCNN_CORE_SRCS / NCNN_LAYERS
# 既决定编译哪些源文件，也决定生成什么样的层注册表。
# =============================================================================

include(${CMAKE_CURRENT_LIST_DIR}/ncnn_layers.cmake)

# 改清单后必须重新 configure 才能重生成层表，这里显式登记依赖
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_LIST_DIR}/ncnn_layers.cmake")

set(_ncnn_src_dir ${CMAKE_CURRENT_LIST_DIR})
set(_ncnn_gen_dir ${CMAKE_CURRENT_BINARY_DIR})

# -----------------------------------------------------------------------------
# 1. 校验清单并拼出“层注册表 / 层声明 / 层类型枚举”三份头文件的内容
# -----------------------------------------------------------------------------
set(_ncnn_layer_srcs "")
set(_ncnn_registry "")
set(_ncnn_registry_arch "")
set(_ncnn_declaration "")
set(_ncnn_type_enum "")
set(_ncnn_index 0)

foreach(_cls ${NCNN_LAYERS})
    string(TOLOWER "${_cls}" _name)
    set(_cpp "${_ncnn_src_dir}/src/layer/${_name}.cpp")
    set(_hdr "${_ncnn_src_dir}/src/layer/${_name}.h")

    if(NOT EXISTS "${_cpp}")
        message(FATAL_ERROR "ncnn 裁剪清单错误：NCNN_LAYERS 里的 ${_cls} 找不到源文件 src/layer/${_name}.cpp")
    endif()
    if(NOT EXISTS "${_hdr}")
        message(FATAL_ERROR "ncnn 裁剪清单错误：NCNN_LAYERS 里的 ${_cls} 找不到头文件 src/layer/${_name}.h")
    endif()

    list(APPEND _ncnn_layer_srcs "${_cpp}")

    # layer_declaration.h：在全局作用域包含层头文件，并注册层创建函数
    string(APPEND _ncnn_declaration
        "#include \"layer/${_name}.h\"\nnamespace ncnn { DEFINE_LAYER_CREATOR(${_cls}) }\n")

    # layer_registry.h：按类型名（NCNN_STRING=1）或下标查表
    string(APPEND _ncnn_registry
        "#if NCNN_STRING\n{\"${_cls}\", ${_cls}_layer_creator},\n#else\n{${_cls}_layer_creator},\n#endif\n")

    # layer_registry_arch：xtensa 没有 ISA 专用实现，creator 一律置 0，
    # create_layer_cpu 会回退到 layer_registry。长度必须与 layer_registry 一致。
    string(APPEND _ncnn_registry_arch
        "#if NCNN_STRING\n{\"${_cls}\", 0},\n#else\n{0},\n#endif\n")

    # layer_type_enum.h：层类型下标，必须与 layer_registry 的顺序严格一致
    string(APPEND _ncnn_type_enum "${_cls} = ${_ncnn_index},\n")
    math(EXPR _ncnn_index "${_ncnn_index} + 1")
endforeach()

list(LENGTH NCNN_LAYERS _ncnn_layer_count)

file(WRITE "${_ncnn_gen_dir}/layer_registry.h"
"// 自动生成，请勿手改。层清单见 components/ncnn/ncnn_layers.cmake\n"
"// 共 ${_ncnn_layer_count} 个内置层（sherpa-ncnn 的自定义层在平级组件 sherpa_ncnn 里，运行期注册）\n"
"#ifndef NCNN_LAYER_REGISTRY_GENERATED_H\n"
"#define NCNN_LAYER_REGISTRY_GENERATED_H\n"
"static const layer_registry_entry layer_registry[] = {\n"
"${_ncnn_registry}"
"};\n"
"static const layer_registry_entry layer_registry_arch[] = {\n"
"${_ncnn_registry_arch}"
"};\n"
"#endif // NCNN_LAYER_REGISTRY_GENERATED_H\n")

file(WRITE "${_ncnn_gen_dir}/layer_declaration.h"
"// 自动生成，请勿手改。层清单见 components/ncnn/ncnn_layers.cmake\n"
"${_ncnn_declaration}")

file(WRITE "${_ncnn_gen_dir}/layer_type_enum.h"
"// 自动生成，请勿手改。层清单见 components/ncnn/ncnn_layers.cmake\n"
"${_ncnn_type_enum}")

# -----------------------------------------------------------------------------
# 2. 注册组件：核心源文件 + 裁剪后的层
# -----------------------------------------------------------------------------
set(_ncnn_srcs "")
foreach(_s ${NCNN_CORE_SRCS})
    list(APPEND _ncnn_srcs "${_ncnn_src_dir}/${_s}")
endforeach()

idf_component_register(
    SRCS ${_ncnn_srcs} ${_ncnn_layer_srcs}
    INCLUDE_DIRS "src" "${_ncnn_gen_dir}"
    # 说明：当前为 float32 参考实现，没有用到 esp-nn；
    # 后续给 Convolution 接 ESP32-S3 AI 指令加速时再在这里加 REQUIRES esp-nn。
)

# -----------------------------------------------------------------------------
# 3. 编译选项
# -----------------------------------------------------------------------------
target_compile_options(${COMPONENT_LIB} PRIVATE
    -O2
    -ffunction-sections
    -fdata-sections
    -fno-rtti
    -mlongcalls
    -fno-strict-aliasing
)

# ncnn 上游代码没有按 IDF 的 -Werror 习惯整理过，这里对已知的告警类别降级，
# 避免“裁剪后编译不过”变成和裁剪无关的告警问题。
target_compile_options(${COMPONENT_LIB} PRIVATE
    -Wno-error=unused-variable
    -Wno-error=unused-but-set-variable
    -Wno-error=sign-compare
    -Wno-error=unused-parameter
    -Wno-error=missing-field-initializers
    -Wno-error=format
    -Wno-error=format-extra-args
    -Wno-error=cast-function-type
    # 层代码里到处是 "#pragma omp parallel for"，NCNN_OPENMP=0 时它们是空操作，
    # 但 GCC 会报 -Wunknown-pragmas，配合 IDF 的 -Werror 直接变成编译错误。
    -Wno-unknown-pragmas
)

list(LENGTH NCNN_CORE_SRCS _ncnn_core_count)
message(STATUS "ncnn(ESP32-S3 裁剪版)：核心 ${_ncnn_core_count} 个源文件 + ${_ncnn_layer_count} 个内置层")
message(STATUS "ncnn(ESP32-S3 裁剪版)：生成层表 -> ${_ncnn_gen_dir}/layer_registry.h")
