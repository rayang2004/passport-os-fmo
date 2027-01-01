#include "civ_http.h"

#include "bsp_audio_workspace.h"
#include "civ_blob_store.h"
#include "civ_keys.h"
#include "passport_plugin.h"

#include "cJSON.h"
#include "esp_log.h"
#include "esp_spiffs.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern const uint8_t _binary_civ_setup_html_gz_start[];
extern const uint8_t _binary_civ_setup_html_gz_end[];

#if defined(CIV_HAS_EMBEDDED_ASSETS) && CIV_HAS_EMBEDDED_ASSETS
extern const uint8_t _binary_civ_tpl_civb_start[];
extern const uint8_t _binary_civ_tpl_civb_end[];
extern const uint8_t _binary_civ_apply_civb_start[];
extern const uint8_t _binary_civ_apply_civb_end[];
#define CIV_BUILTIN_TPL_PTR _binary_civ_tpl_civb_start
#define CIV_BUILTIN_TPL_LEN ((size_t)(_binary_civ_tpl_civb_end - _binary_civ_tpl_civb_start))
#define CIV_BUILTIN_APPLY_PTR _binary_civ_apply_civb_start
#define CIV_BUILTIN_APPLY_LEN ((size_t)(_binary_civ_apply_civb_end - _binary_civ_apply_civb_start))
#define CIV_HAS_BUILTIN 1
#else
#define CIV_BUILTIN_TPL_PTR nullptr
#define CIV_BUILTIN_TPL_LEN ((size_t)0)
#define CIV_BUILTIN_APPLY_PTR nullptr
#define CIV_BUILTIN_APPLY_LEN ((size_t)0)
#define CIV_HAS_BUILTIN 0
#endif

namespace {

const char *TAG = "civ_http";
std::atomic<bool> s_busy{false};

struct BusyGuard {
    BusyGuard() { s_busy = true; }
    ~BusyGuard() { s_busy = false; }
};

struct BlobCacheBuf {
    uint8_t *ptr = nullptr;
    bool owns_ws = false;
    bool owns_heap = false;

    BlobCacheBuf() {
        static_assert(CIV_BLOB_CACHE_BYTES <= audio_workspace::kAuxBytes,
                      "CIVB cache exceeds audio_workspace::kAuxBytes");
        if (audio_workspace::acquire(audio_workspace::Owner::Plugin)) {
            ptr = audio_workspace::aux();
            owns_ws = true;
        } else {
            ptr = static_cast<uint8_t *>(std::malloc(CIV_BLOB_CACHE_BYTES));
            owns_heap = (ptr != nullptr);
        }
    }
    ~BlobCacheBuf() {
        if (owns_heap) std::free(ptr);
        if (owns_ws) audio_workspace::release(audio_workspace::Owner::Plugin);
    }
};

bool auth_ok(httpd_req_t *req) {
    const auto *h = passport_plugin_host();
    if (!h || !h->http_token_ok) return false;
    return h->http_token_ok(req);
}

esp_err_t send_json(httpd_req_t *req, const char *status, const char *body) {
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, body);
}

void add_blob_json(cJSON *root, const char *name, civ_blob_kind_t kind, const civ_blob_info_t &info) {
    auto *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "source", civ_blob_source_name(info.source));
    cJSON_AddNumberToObject(o, "raw_bytes", info.raw_size);
    cJSON_AddNumberToObject(o, "chunks", info.chunk_count);
    char crc_hex[12];
    snprintf(crc_hex, sizeof(crc_hex), "%08x", (unsigned)info.raw_crc32);
    cJSON_AddStringToObject(o, "crc32", crc_hex);

    civ_digest_t custom{};
    bool has_custom = civ_digest_load_nvs(kind, &custom);
    civ_digest_t expected = custom;
    if (!has_custom) civ_blob_default_digest(kind, &expected);
    char exp_hex[65];
    civ_sha256_to_hex(expected.sha256, exp_hex);
    cJSON_AddBoolToObject(o, "custom_digest", has_custom);
    cJSON_AddStringToObject(o, "expected_sha256", exp_hex);
    cJSON_AddItemToObject(root, name, o);
}

esp_err_t handler_page(httpd_req_t *req) {
    const size_t len = (size_t)(_binary_civ_setup_html_gz_end - _binary_civ_setup_html_gz_start);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, (const char *)_binary_civ_setup_html_gz_start, (ssize_t)len);
}

esp_err_t handler_status(httpd_req_t *req) {
    if (!auth_ok(req)) return send_json(req, "401 Unauthorized", "{\"error\":\"unauthorized\"}");

    civ_keys_t keys{};
    bool keys_ready = civ_keys_load_nvs(&keys);

    const auto *h = passport_plugin_host();
    bool held = (h && h->storage_acquire) ? (h->storage_acquire(false) == ESP_OK) : false;

    civ_blob_info_t tpl{}, apply{};
    civ_blob_inspect(CIV_BLOB_KIND_TPL, CIV_BUILTIN_TPL_PTR, CIV_BUILTIN_TPL_LEN,
                     held ? CIV_BLOB_TPL_PATH : nullptr, &tpl);
    civ_blob_inspect(CIV_BLOB_KIND_APPLY, CIV_BUILTIN_APPLY_PTR, CIV_BUILTIN_APPLY_LEN,
                     held ? CIV_BLOB_APPLY_PATH : nullptr, &apply);

    size_t sp_total = 0, sp_used = 0;
    if (held) {
        esp_spiffs_info("storage", &sp_total, &sp_used);
        if (h && h->storage_release) h->storage_release();
    }

    auto *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "has_builtin", CIV_HAS_BUILTIN != 0);
    cJSON_AddBoolToObject(root, "keys_ready", keys_ready);
    char kcrc[12];
    snprintf(kcrc, sizeof(kcrc), "%08x", (unsigned)(keys_ready ? keys.crc : 0));
    cJSON_AddStringToObject(root, "keys_crc", kcrc);
    add_blob_json(root, "tpl", CIV_BLOB_KIND_TPL, tpl);
    add_blob_json(root, "apply", CIV_BLOB_KIND_APPLY, apply);
    cJSON_AddNumberToObject(root, "storage_total", (double)sp_total);
    cJSON_AddNumberToObject(root, "storage_free", (double)(sp_total > sp_used ? sp_total - sp_used : 0));

    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    esp_err_t res = send_json(req, "200 OK", text ? text : "{\"error\":\"oom\"}");
    cJSON_free(text);
    return res;
}

esp_err_t handler_keys_post(httpd_req_t *req) {
    if (!auth_ok(req)) return send_json(req, "401 Unauthorized", "{\"error\":\"unauthorized\"}");
    BusyGuard bg;

    if (req->content_len <= 0 || req->content_len > 32768) {
        return send_json(req, "400 Bad Request", "{\"error\":\"size\"}");
    }
    const size_t total_len = static_cast<size_t>(req->content_len);
    char *buf = static_cast<char *>(std::malloc(total_len));
    if (!buf) {
        return send_json(req, "500 Internal Server Error", "{\"error\":\"oom\"}");
    }
    int received = 0;
    while (received < req->content_len) {
        int n = httpd_req_recv(req, buf + received, req->content_len - received);
        if (n <= 0) {
            memset(buf, 0, total_len);
            std::free(buf);
            return send_json(req, "400 Bad Request", "{\"error\":\"recv\"}");
        }
        received += n;
    }

    civ_keys_t keys{};
    char err[96]{};
    bool ok = civ_keys_parse_text(buf, static_cast<size_t>(received), &keys, err, sizeof(err));
    memset(buf, 0, total_len);
    std::free(buf);
    if (!ok) {
        auto *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "error", err[0] ? err : "invalid keys");
        char *text = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        esp_err_t res = send_json(req, "400 Bad Request", text ? text : "{\"error\":\"keys\"}");
        cJSON_free(text);
        return res;
    }
    if (!civ_keys_save_nvs(&keys)) {
        memset(&keys, 0, sizeof(keys));
        return send_json(req, "500 Internal Server Error", "{\"error\":\"nvs_write\"}");
    }
    uint32_t crc = keys.crc;
    memset(&keys, 0, sizeof(keys));

    char resp[64];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"keys_crc\":\"%08x\"}", (unsigned)crc);
    return send_json(req, "200 OK", resp);
}

esp_err_t handler_keys_clear(httpd_req_t *req) {
    if (!auth_ok(req)) return send_json(req, "401 Unauthorized", "{\"error\":\"unauthorized\"}");
    BusyGuard bg;
    bool ok = civ_keys_clear_nvs();
    return send_json(req, ok ? "200 OK" : "500 Internal Server Error",
                     ok ? "{\"ok\":true}" : "{\"error\":\"nvs_clear\"}");
}

esp_err_t handler_blob_post(httpd_req_t *req) {
    if (!auth_ok(req)) return send_json(req, "401 Unauthorized", "{\"error\":\"unauthorized\"}");
    BusyGuard bg;

    char query[160]{};
    char kind[16]{};
    char sha_param[72]{};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "kind", kind, sizeof(kind)) != ESP_OK) {
        return send_json(req, "400 Bad Request", "{\"error\":\"missing_kind\"}");
    }
    civ_digest_t expected{};
    bool has_sha_param = (httpd_query_key_value(query, "sha256", sha_param, sizeof(sha_param)) == ESP_OK &&
                          sha_param[0] != '\0');
    if (has_sha_param) {
        if (!civ_hex_to_sha256(sha_param, expected.sha256)) {
            return send_json(req, "400 Bad Request", "{\"error\":\"bad_sha256_param\"}");
        }
        expected.valid = true;
    }

    civ_blob_kind_t bkind = CIV_BLOB_KIND_TPL;
    const char *final_path = nullptr;
    const char *tmp_path = nullptr;
    if (strcmp(kind, "tpl") == 0) {
        bkind = CIV_BLOB_KIND_TPL;
        final_path = CIV_BLOB_TPL_PATH;
        tmp_path = "/storage/civ_tpl.tmp";
    } else if (strcmp(kind, "apply") == 0) {
        bkind = CIV_BLOB_KIND_APPLY;
        final_path = CIV_BLOB_APPLY_PATH;
        tmp_path = "/storage/civ_apply.tmp";
    } else {
        return send_json(req, "400 Bad Request", "{\"error\":\"bad_kind\"}");
    }

    if (req->content_len <= 0 || (size_t)req->content_len > CIV_BLOB_MAX_CUSTOM_BYTES) {
        return send_json(req, "400 Bad Request", "{\"error\":\"size\"}");
    }

    const auto *h = passport_plugin_host();
    if (!h || !h->storage_acquire || h->storage_acquire(true) != ESP_OK) {
        return send_json(req, "500 Internal Server Error", "{\"error\":\"storage_mount\"}");
    }

    FILE *f = std::fopen(tmp_path, "wb");
    if (!f) {
        h->storage_release();
        return send_json(req, "500 Internal Server Error", "{\"error\":\"open_tmp\"}");
    }

    uint8_t chunk[1024];
    int left = req->content_len;
    bool write_ok = true;
    while (left > 0) {
        int want = left > (int)sizeof(chunk) ? (int)sizeof(chunk) : left;
        int n = httpd_req_recv(req, (char *)chunk, want);
        if (n <= 0) { write_ok = false; break; }
        if (std::fwrite(chunk, 1, (size_t)n, f) != (size_t)n) { write_ok = false; break; }
        left -= n;
    }
    if (std::fflush(f) != 0) write_ok = false;
    std::fclose(f);

    if (!write_ok) {
        std::remove(tmp_path);
        h->storage_release();
        return send_json(req, "400 Bad Request", "{\"error\":\"upload_failed\"}");
    }

    civ_blob_info_t info{};
    if (!civ_blob_validate_file(tmp_path, &info)) {
        std::remove(tmp_path);
        h->storage_release();
        return send_json(req, "400 Bad Request", "{\"error\":\"bad_header\"}");
    }

    BlobCacheBuf cache_buf;
    uint8_t *cache = nullptr;
    size_t cache_cap = 0;
    if (info.source == CIV_BLOB_SRC_CUSTOM_CIVB) {
        if (!cache_buf.ptr) {
            std::remove(tmp_path);
            h->storage_release();
            return send_json(req, "500 Internal Server Error", "{\"error\":\"oom\"}");
        }
        cache = cache_buf.ptr;
        cache_cap = CIV_BLOB_CACHE_BYTES;
    }

    civ_verify_result_t vres{};
    expected.raw_size = info.raw_size;
    bool verified = civ_blob_verify_full(bkind, nullptr, 0, tmp_path, cache, cache_cap,
                                         has_sha_param ? &expected : nullptr, &vres);
    if (!verified) {
        std::remove(tmp_path);
        h->storage_release();
        char eresp[128];
        snprintf(eresp, sizeof(eresp), "{\"error\":\"%s\",\"detail\":\"%s\"}",
                 civ_verify_err_name(vres.err), vres.detail);
        return send_json(req, "400 Bad Request", eresp);
    }

    civ_digest_t new_dig{};
    new_dig.raw_size = vres.raw_size;
    new_dig.crc32 = vres.crc32;
    memcpy(new_dig.sha256, vres.sha256, 32);
    new_dig.valid = true;

    std::remove(final_path);
    if (std::rename(tmp_path, final_path) != 0) {
        std::remove(tmp_path);
        h->storage_release();
        return send_json(req, "500 Internal Server Error", "{\"error\":\"rename_failed\"}");
    }
    h->storage_release();

    if (!civ_digest_save_nvs(bkind, &new_dig)) {
        return send_json(req, "500 Internal Server Error", "{\"error\":\"nvs_save_failed\"}");
    }

    char sha_hex[65];
    civ_sha256_to_hex(new_dig.sha256, sha_hex);
    char resp[192];
    snprintf(resp, sizeof(resp),
             "{\"ok\":true,\"source\":\"%s\",\"raw_bytes\":%u,\"chunks\":%u,\"sha256\":\"%s\"}",
             civ_blob_source_name(info.source), (unsigned)info.raw_size,
             (unsigned)info.chunk_count, sha_hex);
    return send_json(req, "200 OK", resp);
}

esp_err_t handler_verify(httpd_req_t *req) {
    if (!auth_ok(req)) return send_json(req, "401 Unauthorized", "{\"error\":\"unauthorized\"}");
    BusyGuard bg;

    const auto *h = passport_plugin_host();
    bool held = (h && h->storage_acquire) ? (h->storage_acquire(false) == ESP_OK) : false;

    BlobCacheBuf cache_buf;
    if (!cache_buf.ptr) {
        if (held && h && h->storage_release) h->storage_release();
        return send_json(req, "500 Internal Server Error", "{\"error\":\"oom\"}");
    }
    uint8_t *cache = cache_buf.ptr;

    auto *root = cJSON_CreateObject();
    bool all_ok = true;
    struct { civ_blob_kind_t kind; const char *name; const uint8_t *bp; size_t bl; const char *path; } items[2] = {
        {CIV_BLOB_KIND_TPL, "tpl", CIV_BUILTIN_TPL_PTR, CIV_BUILTIN_TPL_LEN, held ? CIV_BLOB_TPL_PATH : nullptr},
        {CIV_BLOB_KIND_APPLY, "apply", CIV_BUILTIN_APPLY_PTR, CIV_BUILTIN_APPLY_LEN, held ? CIV_BLOB_APPLY_PATH : nullptr},
    };
    for (const auto &it : items) {
        civ_digest_t expected{};
        if (!civ_digest_load_nvs(it.kind, &expected)) {
            civ_blob_default_digest(it.kind, &expected);
        }
        civ_verify_result_t res{};
        bool ok = civ_blob_verify_full(it.kind, it.bp, it.bl, it.path,
                                       cache, CIV_BLOB_CACHE_BYTES, &expected, &res);
        if (!ok) all_ok = false;
        auto *o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", ok);
        cJSON_AddStringToObject(o, "error", civ_verify_err_name(res.err));
        cJSON_AddStringToObject(o, "detail", res.detail);
        cJSON_AddStringToObject(o, "source", civ_blob_source_name(res.source));
        cJSON_AddNumberToObject(o, "raw_bytes", res.raw_size);
        char sha_hex[65];
        civ_sha256_to_hex(res.sha256, sha_hex);
        cJSON_AddStringToObject(o, "sha256", sha_hex);
        cJSON_AddItemToObject(root, it.name, o);
    }

    if (held && h && h->storage_release) h->storage_release();

    cJSON_AddBoolToObject(root, "ok", all_ok);
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    esp_err_t er = send_json(req, "200 OK", text ? text : "{\"error\":\"oom\"}");
    cJSON_free(text);
    return er;
}

esp_err_t handler_reset(httpd_req_t *req) {
    if (!auth_ok(req)) return send_json(req, "401 Unauthorized", "{\"error\":\"unauthorized\"}");
    BusyGuard bg;

#if CIV_HAS_BUILTIN
    const auto *h = passport_plugin_host();
    if (!h || !h->storage_acquire || h->storage_acquire(false) != ESP_OK) {
        return send_json(req, "500 Internal Server Error", "{\"error\":\"storage_mount\"}");
    }
    std::remove(CIV_BLOB_TPL_PATH);
    std::remove(CIV_BLOB_APPLY_PATH);
    h->storage_release();
#endif
    civ_digest_clear_nvs(CIV_BLOB_KIND_TPL);
    civ_digest_clear_nvs(CIV_BLOB_KIND_APPLY);
    return send_json(req, "200 OK", "{\"ok\":true}");
}

} // namespace

bool civ_http_register(httpd_handle_t server) {
    if (!server) return false;
    const httpd_uri_t uris[] = {
        {"/civ", HTTP_GET, handler_page, nullptr},
        {"/api/civ/status", HTTP_GET, handler_status, nullptr},
        {"/api/civ/keys", HTTP_POST, handler_keys_post, nullptr},
        {"/api/civ/keys/clear", HTTP_POST, handler_keys_clear, nullptr},
        {"/api/civ/blob", HTTP_POST, handler_blob_post, nullptr},
        {"/api/civ/verify", HTTP_POST, handler_verify, nullptr},
        {"/api/civ/reset", HTTP_POST, handler_reset, nullptr},
    };
    for (const auto &u : uris) {
        if (httpd_register_uri_handler(server, &u) != ESP_OK) {
            ESP_LOGE(TAG, "failed to register %s", u.uri);
            return false;
        }
    }
    return true;
}

bool civ_http_busy(void) {
    return s_busy.load();
}
