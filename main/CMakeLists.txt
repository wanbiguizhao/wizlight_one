# =============================================================================
# WizLight main 组件
#
# 语音后端三选一（编译期宏，见 main/voice_model/vc_config.h / Kconfig.projbuild）：
#   VC_VOICE_BACKEND_ESPSR       默认：原 esp-sr WakeNet + MultiNet 命令词链路
#   VC_VOICE_BACKEND_WAKE_NCNN   混合：esp-sr WakeNet 唤醒门控 + 自训练 ncnn 识别（legacy）
#   VC_VOICE_BACKEND_ASR         局域网 ASR 主机：WakeNet 门控 + 一句 PCM 上传识别
#
# 历史：纯常开自训练 ncnn 后端（-DVC_VOICE_BACKEND=ncnn）已下架；识别侧源文件
# 仅由 wake_ncnn 混合链路复用。
#
# 被选中后端的源文件/模型资源才进固件，其余链路不编译。
# =============================================================================

# ---- 依据 Kconfig（sdkconfig.h）或命令行 -DVC_VOICE_BACKEND=... 判定后端 ----
# 命令行 -D 优先于已落盘的 sdkconfig（否则旧 sdkconfig 里的 choice 取值会盖过命令行）。
if(DEFINED VC_VOICE_BACKEND)
    set(VC_BACKEND "${VC_VOICE_BACKEND}")
elseif(CONFIG_VC_VOICE_BACKEND_WAKE_NCNN)
    set(VC_BACKEND "wake_ncnn")
elseif(CONFIG_VC_VOICE_BACKEND_ASR)
    set(VC_BACKEND "asr")
elseif(CONFIG_VC_VOICE_BACKEND_ESPSR)
    set(VC_BACKEND "espsr")
else()
    set(VC_BACKEND "espsr")
endif()

# ---- 公共源文件：各后端都用到 ----
set(MAIN_SRCS
    "main.c"
    "led.c"
    "wifi_app.c"
    "nvs_store.c"
    "wiz_udp.c"
    "light_mgr.c"
    "http_server.c"
    "console_app.c"
    "rec_capture.c"
    "rec_discovery.c"
    "rec_upload.c"
)

set(MAIN_REQUIRES
    esp_driver_i2s esp_driver_rmt esp_driver_gpio
    espressif__cjson
    esp_wifi esp_netif nvs_flash esp_http_server esp_http_client esp_event esp_system lwip
    console esp_timer esp_app_format
)

# ---- ncnn 识别侧源文件（仅 wake_ncnn 混合链路复用）----
set(NCNN_SRCS
    "voice_model/cmd_model.cpp"
    "voice_model/vc_frontend.c"
    "voice_model/vc_endpoint.c"
    "voice_model/vc_bridge.c"
)

# ---- 打包进 Flash 的自训练模型（当前 FP32 产物；裁剪 ncnn 未开 NCNN_INT8）----
set(NCNN_EMBED
    "voice_model/model.ncnn.param"
    "voice_model/model.ncnn.bin"
)

if(VC_BACKEND STREQUAL "wake_ncnn")
    # ---- 混合链路：esp-sr WakeNet 门控 + 自训练 ncnn 识别（legacy）----
    list(APPEND MAIN_SRCS ${NCNN_SRCS})
    list(APPEND MAIN_REQUIRES
        espressif__esp-sr
        ncnn
    )
    set(MAIN_EMBED_FILES
        "web/index.html"
        ${NCNN_EMBED}
    )
    message(STATUS "Voice backend: WakeNet wake-word + self-trained ncnn (legacy)")

elseif(VC_BACKEND STREQUAL "asr")
    # ---- 局域网 ASR 主机：WakeNet 门控 -> 切句 -> 上传主机识别 ----
    list(APPEND MAIN_SRCS
        "asr_discovery.c"
        "asr_client.c"
        "voice_model/vc_endpoint.c"
    )
    list(APPEND MAIN_REQUIRES
        espressif__esp-sr
    )
    set(MAIN_EMBED_FILES "web/index.html")
    message(STATUS "Voice backend: LAN ASR host (WakeNet gating + audio upload)")

else()
    # ---- 原 esp-sr 命令词链路（保留不动）----
    list(APPEND MAIN_SRCS
        "voice_commands.c"
        "ncnn_probe.cpp"
    )
    list(APPEND MAIN_REQUIRES
        espressif__esp-sr
        ncnn sherpa_ncnn
    )
    set(MAIN_EMBED_FILES "web/index.html")
    message(STATUS "Voice backend: esp-sr command words (WakeNet + MultiNet)")
endif()

idf_component_register(
    SRCS ${MAIN_SRCS}
    INCLUDE_DIRS "." "voice_model"
    REQUIRES ${MAIN_REQUIRES}
    EMBED_FILES ${MAIN_EMBED_FILES}
)

# 把后端选择传进 C（main.c / vc_config.h 用）。
# 传独立探测宏（C 预处理器不能对取值宏做 == 比较），vc_config.h 用 defined() 判定。
if(VC_BACKEND STREQUAL "wake_ncnn")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE VC_VOICE_BACKEND_wake_ncnn=1)
elseif(VC_BACKEND STREQUAL "asr")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE VC_VOICE_BACKEND_asr=1)
else()
    target_compile_definitions(${COMPONENT_LIB} PRIVATE VC_VOICE_BACKEND_espsr=1)
endif()
