#pragma once

#include <stdbool.h>
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

bool civ_http_register(httpd_handle_t server);
bool civ_http_busy(void);

#ifdef __cplusplus
}
#endif
