#include "civ_nhole.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include <errno.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#endif

#define CIV_NHOLE_NAME_MAX 128

static const char *const kServeNames[] = {
    "ctest.cdn.nintendo.net",
    "ctest.srv.nintendo.net",
    "conntest.nintendowifi.net",
    NULL,
};

static const char *const kNintendoSuffixes[] = {
    "nintendo.net", "nintendo.com", "nintendowifi.net",
    "nintendoswitch.cn", "nintendo.co.jp", "nintendo.co.uk",
    "nintendo-europe.com", "nintendo.com.au", "nintendo.co.kr",
    "nintendo.com.hk", "nintendo.com.tw", "nintendo.cn",
    NULL,
};

static bool name_matches(const char *name, const char *entry) {
    if (!name || !entry) return false;
    if (strcmp(name, entry) == 0) return true;
    size_t n = strlen(name), m = strlen(entry);
    if (n <= m) return false;
    const char *tail = name + (n - m);
    return tail[-1] == '.' && strcmp(tail, entry) == 0;
}

bool civ_nhole_is_served(const char *name) {
    for (int i = 0; kServeNames[i]; i++) {
        if (name_matches(name, kServeNames[i])) return true;
    }
    return false;
}

bool civ_nhole_is_nintendo(const char *name) {
    if (!name) return false;
    for (int i = 0; kNintendoSuffixes[i]; i++) {
        const char *suffix = kNintendoSuffixes[i];
        size_t n = strlen(name), m = strlen(suffix);
        if (n < m) continue;
        const char *tail = name + (n - m);
        if (strcmp(tail, suffix) != 0) continue;
        if (n == m || tail[-1] == '.') return true;
    }
    return false;
}

bool civ_nhole_host_is_ctest(const char *host) {
    return civ_nhole_is_served(host);
}

static int read_dns_name(const uint8_t *packet, int length, int offset,
                         char *out, int capacity, int *end) {
    int position = offset, end_position = -1, jumps = 0, used = 0;
    if (!end || capacity < 2) return -1;
    while (position < length && jumps < 16) {
        uint8_t c = packet[position];
        if ((c & 0xc0u) == 0xc0u) {
            if (position + 1 >= length) return -1;
            if (end_position < 0) end_position = position + 2;
            position = ((c & 0x3fu) << 8) | packet[position + 1];
            jumps++;
            continue;
        }
        if (c == 0) {
            if (end_position < 0) end_position = position + 1;
            break;
        }
        if ((c & 0xc0u) != 0 || position + 1 + c > length) return -1;
        if (used && used < capacity - 1) out[used++] = '.';
        for (int i = 0; i < c && used < capacity - 1; i++) {
            out[used++] = (char)tolower((unsigned char)packet[position + 1 + i]);
        }
        position += 1 + c;
    }
    if (end_position < 0) return -1;
    out[used] = '\0';
    *end = end_position;
    return 0;
}

static int put_question(uint8_t *out, int out_cap, int at, const char *name,
                        uint16_t qtype, uint16_t qclass) {
    const char *p = name;
    while (*p) {
        const char *dot = strchr(p, '.');
        int n = dot ? (int)(dot - p) : (int)strlen(p);
        if (n <= 0 || n > 63 || at + 1 + n >= out_cap) return -1;
        out[at++] = (uint8_t)n;
        memcpy(out + at, p, (size_t)n);
        at += n;
        p = dot ? dot + 1 : p + n;
    }
    if (at + 5 > out_cap) return -1;
    out[at++] = 0;
    out[at++] = (uint8_t)(qtype >> 8);  out[at++] = (uint8_t)qtype;
    out[at++] = (uint8_t)(qclass >> 8); out[at++] = (uint8_t)qclass;
    return at;
}

int civ_nhole_handle_dns_packet(const uint8_t *query, int query_len,
                                uint32_t answer_ip_netorder,
                                uint8_t *out, int out_cap,
                                civ_dns_mode_t *out_mode) {
    if (!query || query_len < 12 || !out || out_cap < 32) return -1;

    char name[CIV_NHOLE_NAME_MAX * 2];
    int question_end = 0;
    if (read_dns_name(query, query_len, 12, name, (int)sizeof(name), &question_end) != 0) {
        return -1;
    }
    if (question_end + 4 > query_len) return -1;

    uint16_t qtype = (uint16_t)(((uint16_t)query[question_end] << 8) | query[question_end + 1]);
    uint16_t qclass = (uint16_t)(((uint16_t)query[question_end + 2] << 8) | query[question_end + 3]);

    civ_dns_mode_t mode;
    if (civ_nhole_is_served(name)) {
        mode = (qtype == 1) ? CIV_DNS_A : CIV_DNS_NODATA;
    } else if (civ_nhole_is_nintendo(name)) {
        if (qtype == 1) mode = CIV_DNS_A_ZERO;
        else if (qtype == 28) mode = CIV_DNS_AAAA;
        else mode = CIV_DNS_NODATA;
    } else {
        mode = CIV_DNS_NXDOMAIN;
    }
    if (out_mode) *out_mode = mode;

    int at = put_question(out, out_cap, 12, name, qtype, qclass);
    if (at < 0) return -1;

    out[0] = query[0]; out[1] = query[1];
    out[2] = 0x81;
    out[3] = (mode == CIV_DNS_NXDOMAIN) ? 0x83 : 0x80;
    out[4] = 0x00; out[5] = 0x01;
    out[6] = 0x00; out[7] = 0x00;
    out[8] = 0x00; out[9] = 0x00;
    out[10] = 0x00; out[11] = 0x00;

    if (mode == CIV_DNS_NXDOMAIN || mode == CIV_DNS_NODATA) return at;
    if (at + 12 + 16 > out_cap) return -1;

    out[6] = 0x00; out[7] = 0x01;
    out[at++] = 0xc0; out[at++] = 0x0c;
    out[at++] = (uint8_t)(qtype >> 8);  out[at++] = (uint8_t)qtype;
    out[at++] = (uint8_t)(qclass >> 8); out[at++] = (uint8_t)qclass;
    out[at++] = 0; out[at++] = 0; out[at++] = 0; out[at++] = 60;
    if (mode == CIV_DNS_A || mode == CIV_DNS_A_ZERO) {
        out[at++] = 0x00; out[at++] = 0x04;
        uint32_t ip = (mode == CIV_DNS_A) ? answer_ip_netorder : 0u;
        memcpy(out + at, &ip, 4);
        at += 4;
    } else {
        out[at++] = 0x00; out[at++] = 0x10;
        memset(out + at, 0, 16);
        at += 16;
    }
    return at;
}

#ifdef ESP_PLATFORM

static const char *TAG = "civ_nhole";
#define DNS_PORT 53
#define HTTP_PORT 80
#define DNS_POLL_MS 250

static civ_nhole_counters_t s_counters;
static uint32_t s_answer_ip;
static esp_netif_t *s_ap_netif;
static httpd_handle_t s_http;
static volatile bool s_running;
static SemaphoreHandle_t s_dns_ready;
static volatile bool s_dns_ok;

static void dns_task(void *arg) {
    (void)arg;
    uint8_t query[CIV_NHOLE_DNS_MAX];
    uint8_t response[CIV_NHOLE_DNS_MAX];

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        ESP_LOGE(TAG, "dns socket failed");
        s_dns_ok = false;
        if (s_dns_ready) xSemaphoreGive(s_dns_ready);
        vTaskDelete(NULL);
        return;
    }
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    struct timeval tv = {.tv_sec = 0, .tv_usec = DNS_POLL_MS * 1000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(DNS_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "dns bind :53 failed errno=%d", errno);
        close(fd);
        s_dns_ok = false;
        if (s_dns_ready) xSemaphoreGive(s_dns_ready);
        vTaskDelete(NULL);
        return;
    }
    s_dns_ok = true;
    if (s_dns_ready) xSemaphoreGive(s_dns_ready);
    ESP_LOGI(TAG, "DNS listening on :53");

    while (s_running) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int n = recvfrom(fd, query, sizeof(query), 0, (struct sockaddr *)&from, &from_len);
        if (n < 12) continue;
        civ_dns_mode_t mode = CIV_DNS_NXDOMAIN;
        int rlen = civ_nhole_handle_dns_packet(query, n, s_answer_ip,
                                               response, (int)sizeof(response), &mode);
        if (rlen > 0) {
            s_counters.queries++;
            if (mode == CIV_DNS_A || mode == CIV_DNS_NODATA) {
                /* Differentiate served vs blocked */
                char name[CIV_NHOLE_NAME_MAX * 2];
                int qend = 0;
                if (read_dns_name(query, n, 12, name, (int)sizeof(name), &qend) == 0 &&
                    civ_nhole_is_served(name)) {
                    s_counters.served++;
                } else {
                    s_counters.blocked++;
                }
            } else if (mode == CIV_DNS_A_ZERO || mode == CIV_DNS_AAAA) {
                s_counters.blocked++;
            } else {
                s_counters.nxdomain++;
            }
            sendto(fd, response, (size_t)rlen, 0, (struct sockaddr *)&from, from_len);
        }
    }
    close(fd);
    vTaskDelete(NULL);
}

static esp_err_t http_handler(httpd_req_t *req) {
    char host[CIV_NHOLE_NAME_MAX] = "";
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) == ESP_OK) {
        char *colon = strchr(host, ':');
        if (colon) *colon = '\0';
        for (char *p = host; *p; p++) *p = (char)tolower((unsigned char)*p);
    }
    if (!civ_nhole_host_is_ctest(host)) {
        s_counters.http_404++;
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "not found");
    }
    if (req->content_len > 0) {
        char drain[64];
        int left = req->content_len;
        while (left > 0) {
            int n = httpd_req_recv(req, drain,
                                   left > (int)sizeof(drain) ? (int)sizeof(drain) : left);
            if (n <= 0) break;
            left -= n;
        }
    }
    s_counters.http_ok++;
    httpd_resp_set_status(req, "200 OK");
    httpd_resp_set_hdr(req, "X-Organization", "Nintendo");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_type(req, "text/plain");
    if (req->method == HTTP_HEAD) return httpd_resp_send(req, NULL, 0);
    return httpd_resp_send(req, "ok", 2);
}

static const httpd_uri_t s_catch_all = {
    .uri = "/*", .method = HTTP_ANY, .handler = http_handler, .user_ctx = NULL,
};

static esp_err_t http_start(void) {
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = HTTP_PORT;
    cfg.lru_purge_enable = true;
    cfg.max_open_sockets = 3;
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    esp_err_t err = httpd_start(&s_http, &cfg);
    if (err != ESP_OK) {
        s_http = NULL;
        return err;
    }
    err = httpd_register_uri_handler(s_http, &s_catch_all);
    if (err != ESP_OK) {
        httpd_stop(s_http);
        s_http = NULL;
        return err;
    }
    ESP_LOGI(TAG, "HTTP listening on :80");
    return ESP_OK;
}

static void http_stop(void) {
    if (s_http) {
        httpd_stop(s_http);
        s_http = NULL;
    }
}

static uint32_t wait_for_ap_address(void) {
    for (int i = 0; i < 40; i++) {
        esp_netif_ip_info_t info;
        if (esp_netif_get_ip_info(s_ap_netif, &info) == ESP_OK && info.ip.addr) {
            s_answer_ip = info.ip.addr;
            return info.ip.addr;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return 0;
}

void civ_nhole_get_counters(civ_nhole_counters_t *out) {
    if (out) *out = s_counters;
}

esp_err_t civ_nhole_start(void) {
    if (s_running) return ESP_OK;
    memset(&s_counters, 0, sizeof(s_counters));

    esp_wifi_set_promiscuous(false);
    esp_wifi_disconnect();
    esp_wifi_stop();

    s_ap_netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (!s_ap_netif) {
        s_ap_netif = esp_netif_create_default_wifi_ap();
    }
    if (!s_ap_netif) {
        ESP_LOGE(TAG, "AP netif unavailable");
        return ESP_FAIL;
    }

    wifi_config_t cfg = {0};
    snprintf((char *)cfg.ap.ssid, sizeof(cfg.ap.ssid), "%s", CIV_NHOLE_SSID);
    cfg.ap.ssid_len = (uint8_t)strlen(CIV_NHOLE_SSID);
    cfg.ap.channel = CIV_NHOLE_CHANNEL;
    cfg.ap.max_connection = 4;
    cfg.ap.authmode = WIFI_AUTH_OPEN;
    cfg.ap.pmf_cfg.required = false;

    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_AP);
    if (err == ESP_OK) err = esp_wifi_set_config(WIFI_IF_AP, &cfg);
    if (err == ESP_OK) err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "AP start failed: %s", esp_err_to_name(err));
        return err;
    }
    if (!wait_for_ap_address()) {
        ESP_LOGE(TAG, "AP has no address");
        civ_nhole_stop();
        return ESP_FAIL;
    }

    s_running = true;
    if (!s_dns_ready) s_dns_ready = xSemaphoreCreateBinary();
    if (!s_dns_ready) {
        civ_nhole_stop();
        return ESP_FAIL;
    }
    while (xSemaphoreTake(s_dns_ready, 0) == pdTRUE) {}
    s_dns_ok = false;
    if (xTaskCreate(dns_task, "civ-dns", 3584, NULL, 3, NULL) != pdPASS) {
        civ_nhole_stop();
        return ESP_FAIL;
    }
    if (xSemaphoreTake(s_dns_ready, pdMS_TO_TICKS(2000)) != pdTRUE || !s_dns_ok) {
        civ_nhole_stop();
        return ESP_FAIL;
    }
    esp_err_t herr = http_start();
    if (herr != ESP_OK) {
        civ_nhole_stop();
        return herr;
    }
    struct in_addr ans = {.s_addr = s_answer_ip};
    ESP_LOGI(TAG, "N-Hole up: ssid=%s ip=%s", CIV_NHOLE_SSID, inet_ntoa(ans));
    return ESP_OK;
}

void civ_nhole_stop(void) {
    if (!s_running && !s_http) return;
    s_running = false;
    http_stop();
    vTaskDelay(pdMS_TO_TICKS(DNS_POLL_MS + 100));
    esp_wifi_stop();
    ESP_LOGI(TAG, "N-Hole down: q=%u served=%u blocked=%u nx=%u http=%u/%u",
             (unsigned)s_counters.queries, (unsigned)s_counters.served,
             (unsigned)s_counters.blocked, (unsigned)s_counters.nxdomain,
             (unsigned)s_counters.http_ok, (unsigned)s_counters.http_404);
}

bool civ_nhole_running(void) {
    return s_running;
}

#endif /* ESP_PLATFORM */
