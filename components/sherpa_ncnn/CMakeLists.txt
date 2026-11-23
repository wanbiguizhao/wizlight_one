# =============================================================================
# sherpa-ncnn —— ESP-IDF 组件
#
# 目前只包含 zipformer 系列模型必需的自定义 ncnn 层（layers/）。
# 后续把 model.cc / features.cc / decoder 等搬过来时，按上游 csrc 的结构继续放：
#   components/sherpa_ncnn/model/      模型加载与元信息
#   components/sherpa_ncnn/frontend/   特征提取
#   components/sherpa_ncnn/decode/     解码器
#
# 依赖方向：sherpa_ncnn -> ncnn（单向）。ncnn 组件完全不知道 sherpa 的存在。
# =============================================================================

include(${CMAKE_CURRENT_LIST_DIR}/sherpa_layers.cmake)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_LIST_DIR}/sherpa_layers.cmake")

set(_sherpa_srcs "")
foreach(_s ${NCNN_CUSTOM_SRCS})
    list(APPEND _sherpa_srcs "${CMAKE_CURRENT_LIST_DIR}/${_s}")
endforeach()

idf_component_register(
    SRCS ${_sherpa_srcs}
    INCLUDE_DIRS "layers"
    REQUIRES ncnn
)

# 与 ncnn 组件保持一致的编译约定（ncnn 是 -fno-rtti 编的，这里也关掉避免行为差异）
target_compile_options(${COMPONENT_LIB} PRIVATE
    -O2
    -ffunction-sections
    -fdata-sections
    -fno-rtti
    -mlongcalls
    -fno-strict-aliasing
    -Wno-error=unused-parameter
    -Wno-error=unused-variable
    -Wno-error=sign-compare
    # 上游层代码里有 "#pragma omp parallel for"，NCNN_OPENMP=0 时是空操作；
    # GCC 报 -Wunknown-pragmas，配合 IDF 的 -Werror 会变成编译错误。
    -Wno-unknown-pragmas
)

list(LENGTH NCNN_CUSTOM_LAYERS _sherpa_layer_count)
message(STATUS "sherpa_ncnn：${_sherpa_layer_count} 个自定义层（运行期注册，不进 ncnn 静态层表）")
