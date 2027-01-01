#include "byd_http.h"

#include "byd_ble_transport.h"
#include "byd_key_store.h"

#include <atomic>
#include <cstdlib>
#include <cstring>

#include "cJSON.h"
#include "esp_log.h"
#include "mbedtls/platform_util.h"

extern const uint8_t _binary_byd_setup_html_gz_start[] asm("_binary_byd_setup_html_gz_start");
extern const uint8_t _binary_byd_setup_html_gz_end[] asm("_binary_byd_setup_html_gz_end");

static const char *TAG = "byd_http";

namespace {

std::atomic<bool> s_http_busy{false};

esp_err_t send_json(httpd_req_t *req, int code, const char *json) {
    httpd_resp_set_status(req, code == 200 ? "200 OK"
                             : code == 400 ? "400 Bad Request"
                                           : "500 Internal Server Error");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

char *recv_body(httpd_req_t *req, size_t max_bytes) {
    if (req->content_len <= 0 || static_cast<size_t>(req->content_len) > max_bytes) return nullptr;
    size_t len = static_cast<size_t>(req->content_len);
    char *buf = static_cast<char *>(std::malloc(len + 1));
    if (!buf) return nullptr;
    size_t got = 0;
    while (got < len) {
        int r = httpd_req_recv(req, buf + got, len - got);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            mbedtls_platform_zeroize(buf, len + 1);
            std::free(buf);
            return nullptr;
        }
        got += static_cast<size_t>(r);
    }
    buf[len] = '\0';
    return buf;
}

esp_err_t handle_page(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const size_t n = static_cast<size_t>(_binary_byd_setup_html_gz_end - _binary_byd_setup_html_gz_start);
    return httpd_resp_send(req, reinterpret_cast<const char *>(_binary_byd_setup_html_gz_start),
                           static_cast<ssize_t>(n));
}

esp_err_t handle_status(httpd_req_t *req) {
    byd_store_blob_t st{};
    byd_store_load(&st);
    byd_family_t active = byd_resolve_family(&st);
    byd_snapshot_t snap{};
    byd_ble_get_snapshot(&snap);

    char leg_mac[18] = "";
    char dk_mac[18] = "";
    if (st.legacy.configured) byd_format_mac_masked(st.legacy.car_mac, leg_mac);
    if (st.dk.configured) byd_format_mac_masked(st.dk.car_mac, dk_mac);

    cJSON *root = cJSON_CreateObject();
    const char *sel = st.family == BYD_FAM_DK ? "dk"
                    : st.family == BYD_FAM_LEGACY ? "legacy" : "auto";
    const char *act = active == BYD_FAM_DK ? "dk"
                    : active == BYD_FAM_LEGACY ? "legacy" : "none";
    cJSON_AddStringToObject(root, "selection", sel);
    cJSON_AddStringToObject(root, "active", act);
    cJSON_AddBoolToObject(root, "legacyConfigured", st.legacy.configured != 0);
    cJSON_AddStringToObject(root, "legacyMac", leg_mac);
    cJSON_AddNumberToObject(root, "legacyAddrType", st.legacy.car_addr_type);
    cJSON_AddBoolToObject(root, "dkConfigured", st.dk.configured != 0 && st.dk.dk_len > 0);
    cJSON_AddStringToObject(root, "dkMac", dk_mac);
    cJSON_AddNumberToObject(root, "dkAddrType", st.dk.car_addr_type);
    cJSON_AddNumberToObject(root, "dkSlot", st.dk.key_slot);
    cJSON_AddNumberToObject(root, "dkVer", st.dk.protocol_ver);
    cJSON_AddNumberToObject(root, "dkLen", st.dk.dk_len);
    cJSON_AddNumberToObject(root, "lockState", snap.lock_state);
    cJSON_AddStringToObject(root, "lastStatus", snap.status_text);

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    mbedtls_platform_zeroize(&st, sizeof(st));
    if (!out) return send_json(req, 500, "{\"ok\":false}");
    esp_err_t err = send_json(req, 200, out);
    cJSON_free(out);
    return err;
}

esp_err_t handle_legacy(httpd_req_t *req) {
    s_http_busy = true;
    char *body = recv_body(req, 1024);
    if (!body) {
        s_http_busy = false;
        return send_json(req, 400, "{\"ok\":false,\"error\":\"请求体无效\"}");
    }
    cJSON *root = cJSON_Parse(body);
    mbedtls_platform_zeroize(body, std::strlen(body));
    std::free(body);
    if (!root) {
        s_http_busy = false;
        return send_json(req, 400, "{\"ok\":false,\"error\":\"JSON 无效\"}");
    }

    const cJSON *j_mac = cJSON_GetObjectItemCaseSensitive(root, "carMac");
    const cJSON *j_at  = cJSON_GetObjectItemCaseSensitive(root, "carAddrType");
    const cJSON *j_uid = cJSON_GetObjectItemCaseSensitive(root, "uid11");
    const cJSON *j_pwd = cJSON_GetObjectItemCaseSensitive(root, "pwd14");
    const cJSON *j_act = cJSON_GetObjectItemCaseSensitive(root, "activate");

    byd_store_blob_t st{};
    byd_store_load(&st);
    byd_legacy_cred_t next{};
    size_t pwd_len = 0;
    bool ok = cJSON_IsString(j_mac) && byd_parse_mac_le(j_mac->valuestring, next.car_mac) &&
              cJSON_IsString(j_uid) && byd_parse_uid11(j_uid->valuestring, next.uid11) &&
              cJSON_IsString(j_pwd) && byd_parse_hex(j_pwd->valuestring, next.pwd14, 14, &pwd_len) &&
              pwd_len == 14;
    if (ok) {
        next.configured = 1;
        next.car_addr_type = (cJSON_IsNumber(j_at) && j_at->valueint == 1) ? 1 : 0;
        st.legacy = next;
        if (!j_act || cJSON_IsTrue(j_act)) st.family = BYD_FAM_LEGACY;
        ok = byd_store_save(&st);
    }
    mbedtls_platform_zeroize(&next, sizeof(next));
    mbedtls_platform_zeroize(&st, sizeof(st));
    cJSON_Delete(root);
    if (ok) byd_ble_refresh_store();
    s_http_busy = false;
    return send_json(req, ok ? 200 : 400,
                     ok ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"请检查 MAC/11位手机号/28位十六进制密码\"}");
}

esp_err_t handle_dk(httpd_req_t *req) {
    s_http_busy = true;
    char *body = recv_body(req, 1024);
    if (!body) {
        s_http_busy = false;
        return send_json(req, 400, "{\"ok\":false,\"error\":\"请求体无效\"}");
    }
    cJSON *root = cJSON_Parse(body);
    mbedtls_platform_zeroize(body, std::strlen(body));
    std::free(body);
    if (!root) {
        s_http_busy = false;
        return send_json(req, 400, "{\"ok\":false,\"error\":\"JSON 无效\"}");
    }

    const cJSON *j_mac  = cJSON_GetObjectItemCaseSensitive(root, "carMac");
    const cJSON *j_at   = cJSON_GetObjectItemCaseSensitive(root, "carAddrType");
    const cJSON *j_slot = cJSON_GetObjectItemCaseSensitive(root, "keySlot");
    const cJSON *j_ver  = cJSON_GetObjectItemCaseSensitive(root, "protocol");
    const cJSON *j_dk   = cJSON_GetObjectItemCaseSensitive(root, "dk");
    const cJSON *j_act  = cJSON_GetObjectItemCaseSensitive(root, "activate");

    byd_store_blob_t st{};
    byd_store_load(&st);
    byd_dk_cred_t next{};
    size_t dk_len = 0;
    bool ok = cJSON_IsString(j_mac) && byd_parse_mac_le(j_mac->valuestring, next.car_mac) &&
              cJSON_IsNumber(j_slot) && j_slot->valueint >= 0 && j_slot->valueint <= 255 &&
              cJSON_IsString(j_dk) && byd_parse_hex(j_dk->valuestring, next.dk_bytes, 32, &dk_len) &&
              dk_len >= 1 && dk_len <= 32;
    if (ok) {
        next.configured = 1;
        next.car_addr_type = (cJSON_IsNumber(j_at) && j_at->valueint == 1) ? 1 : 0;
        next.key_slot = static_cast<uint8_t>(j_slot->valueint);
        next.protocol_ver = (cJSON_IsNumber(j_ver) && j_ver->valueint >= 0 && j_ver->valueint <= 255)
                            ? static_cast<uint8_t>(j_ver->valueint) : 1;
        next.dk_len = static_cast<uint8_t>(dk_len);
        st.dk = next;
        if (!j_act || cJSON_IsTrue(j_act)) st.family = BYD_FAM_DK;
        ok = byd_store_save(&st);
    }
    mbedtls_platform_zeroize(&next, sizeof(next));
    mbedtls_platform_zeroize(&st, sizeof(st));
    cJSON_Delete(root);
    if (ok) byd_ble_refresh_store();
    s_http_busy = false;
    return send_json(req, ok ? 200 : 400,
                     ok ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"请检查 MAC/keySlot/dk 十六进制密钥\"}");
}

esp_err_t handle_select(httpd_req_t *req) {
    char *body = recv_body(req, 256);
    if (!body) return send_json(req, 400, "{\"ok\":false}");
    cJSON *root = cJSON_Parse(body);
    std::free(body);
    if (!root) return send_json(req, 400, "{\"ok\":false}");
    const cJSON *j_fam = cJSON_GetObjectItemCaseSensitive(root, "family");
    byd_store_blob_t st{};
    byd_store_load(&st);
    bool ok = false;
    if (cJSON_IsString(j_fam)) {
        if (std::strcmp(j_fam->valuestring, "auto") == 0) {
            st.family = BYD_FAM_AUTO; ok = true;
        } else if (std::strcmp(j_fam->valuestring, "legacy") == 0) {
            st.family = BYD_FAM_LEGACY; ok = true;
        } else if (std::strcmp(j_fam->valuestring, "dk") == 0) {
            st.family = BYD_FAM_DK; ok = true;
        }
    }
    if (ok) ok = byd_store_save(&st);
    mbedtls_platform_zeroize(&st, sizeof(st));
    cJSON_Delete(root);
    if (ok) byd_ble_refresh_store();
    return send_json(req, ok ? 200 : 400, ok ? "{\"ok\":true}" : "{\"ok\":false}");
}

esp_err_t handle_clear(httpd_req_t *req) {
    char *body = recv_body(req, 256);
    byd_family_t target = BYD_FAM_AUTO;
    if (body) {
        cJSON *root = cJSON_Parse(body);
        std::free(body);
        if (root) {
            const cJSON *j_fam = cJSON_GetObjectItemCaseSensitive(root, "family");
            if (cJSON_IsString(j_fam)) {
                if (std::strcmp(j_fam->valuestring, "legacy") == 0) target = BYD_FAM_LEGACY;
                else if (std::strcmp(j_fam->valuestring, "dk") == 0) target = BYD_FAM_DK;
            }
            cJSON_Delete(root);
        }
    }
    bool ok = byd_store_clear_family(target);
    byd_ble_refresh_store();
    return send_json(req, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false}");
}

}  // namespace

bool byd_http_register(httpd_handle_t server) {
    if (!server) return false;
    const httpd_uri_t uris[] = {
        {"/byd",            HTTP_GET,  handle_page,   nullptr},
        {"/api/byd/status", HTTP_GET,  handle_status, nullptr},
        {"/api/byd/legacy", HTTP_POST, handle_legacy, nullptr},
        {"/api/byd/dk",     HTTP_POST, handle_dk,     nullptr},
        {"/api/byd/select", HTTP_POST, handle_select, nullptr},
        {"/api/byd/clear",  HTTP_POST, handle_clear,  nullptr},
    };
    for (const auto &u : uris) {
        esp_err_t err = httpd_register_uri_handler(server, &u);
        if (err != ESP_OK && err != ESP_ERR_HTTPD_HANDLER_EXISTS) {
            ESP_LOGE(TAG, "register %s failed: %s", u.uri, esp_err_to_name(err));
            return false;
        }
    }
    return true;
}

bool byd_http_busy(void) {
    return s_http_busy.load();
}
