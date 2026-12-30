#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef ESP_PLATFORM
#include "esp_err.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define CIV_NHOLE_SSID "N-Hole"
#define CIV_NHOLE_CHANNEL 6
#define CIV_NHOLE_DNS_MAX 512

typedef struct {
    uint32_t queries;
    uint32_t served;
    uint32_t blocked;
    uint32_t nxdomain;
    uint32_t http_ok;
    uint32_t http_404;
} civ_nhole_counters_t;

typedef enum {
    CIV_DNS_NXDOMAIN = 0,
    CIV_DNS_A = 1,
    CIV_DNS_AAAA = 2,
    CIV_DNS_NODATA = 3,
    CIV_DNS_A_ZERO = 4,
} civ_dns_mode_t;

bool civ_nhole_is_served(const char *name);
bool civ_nhole_is_nintendo(const char *name);
bool civ_nhole_host_is_ctest(const char *host);

/* Parse a DNS query and build the N-Hole sinkhole response.
 * Returns response length (>0) or -1 if malformed/dropped. */
int civ_nhole_handle_dns_packet(const uint8_t *query, int query_len,
                                uint32_t answer_ip_netorder,
                                uint8_t *out, int out_cap,
                                civ_dns_mode_t *out_mode);

#ifdef ESP_PLATFORM
esp_err_t civ_nhole_start(void);
void civ_nhole_stop(void);
bool civ_nhole_running(void);
void civ_nhole_get_counters(civ_nhole_counters_t *out);
#endif

#ifdef __cplusplus
}
#endif
