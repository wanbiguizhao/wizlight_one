idf_component_register(
    SRCS "main.c" "led.c" "wifi_app.c" "nvs_store.c" "wiz_udp.c" "light_mgr.c" "http_server.c"
         "voice_commands.c" "console_app.c" "ncnn_probe.cpp"
    INCLUDE_DIRS "."
    # esp-sr 来自组件管理器，组件名带命名空间前缀 espressif__esp-sr；
    # cJSON 由其自动带出，这里显式 require espressif__cjson。
    # IDF6.0.2 拆分了驱动：GPIO 需单独 require esp_driver_gpio（led.c 用到）。
    # console 提供串口命令行（esp_console / linenoise / argtable3）。
    REQUIRES esp_driver_i2s esp_driver_rmt esp_driver_gpio espressif__esp-sr espressif__cjson
             esp_wifi esp_netif nvs_flash esp_http_server esp_event esp_system lwip
             console esp_timer ncnn sherpa_ncnn
    EMBED_FILES "web/index.html"
)
