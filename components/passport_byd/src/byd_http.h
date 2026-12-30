#pragma once

#include <stdbool.h>
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

bool byd_http_register(httpd_handle_t server);
bool byd_http_busy(void);

#ifdef __cplusplus
}
#endif
