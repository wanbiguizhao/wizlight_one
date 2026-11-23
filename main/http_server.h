#pragma once
#include "esp_err.h"

/* 启动 HTTP 服务器：服务内嵌 Web 控制台 + 全部 REST API。 */
esp_err_t http_server_start(void);
