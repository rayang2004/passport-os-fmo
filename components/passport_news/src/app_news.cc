#include "passport_news.h"
#include "passport_plugin.h"

#include "bsp_audio.h"
#include "bsp_audio_workspace.h"
#include "bsp_button.h"
#include "bsp_display.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "nvs.h"
#include "decoder/esp_audio_dec_default.h"
#include "simple_dec/esp_audio_simple_dec.h"
#include "simple_dec/esp_audio_simple_dec_default.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

constexpr const char *TAG = "news_brief";
constexpr const char *kNvsNs = "news_brief";
constexpr const char *kNvsKeyUrl = "url";
constexpr const char *kDefaultMirrors[] = {
    "https://fastly.jsdelivr.net/gh/rayang2004/passport-os-fmo@gh-pages",
    "https://gcore.jsdelivr.net/gh/rayang2004/passport-os-fmo@gh-pages",
    "https://cdn.jsdelivr.net/gh/rayang2004/passport-os-fmo@gh-pages",
};
constexpr const char *kDefaultBaseUrl = kDefaultMirrors[0];
constexpr size_t kUrlCap = 192;
constexpr size_t kWorkerStackBytes = 7168;
constexpr size_t kInBytes = 1024;
constexpr size_t kOutBytes = 8192;
constexpr size_t kReaderStackBytes = 6144;
static_assert(kWorkerStackBytes + kInBytes + kOutBytes + kReaderStackBytes <= audio_workspace::kRealtimeBytes);
constexpr size_t kRingBytes = 24 * 1024;
constexpr size_t kPrefillBytes = 12 * 1024;
static_assert(kRingBytes <= audio_workspace::kAuxBytes);
constexpr int kMaxItems = 8;
constexpr int kVisibleRows = 3;

enum ThemeRole : uint8_t {
    TR_BG = 0, TR_SURFACE = 1, TR_SURFACE_ALT = 2, TR_BORDER = 3,
    TR_TEXT = 4, TR_TEXT_DIM = 5, TR_ACCENT = 6, TR_DANGER = 7,
    TR_ON_ACCENT = 8, TR_SUCCESS = 9, TR_WARNING = 10, TR_SECONDARY = 11, TR_TERTIARY = 12,
};

uint32_t th_col(const passport_plugin_host_t *host, ThemeRole role, uint32_t fallback) {
    return (host && host->theme_color) ? host->theme_color(static_cast<uint8_t>(role)) : fallback;
}

struct Headline {
    char cat[16];
    char title[96];
};

struct BriefState {
    char edition[64];
    char audio_url[256];
    char status_msg[96];
    uint32_t audio_bytes;
    uint32_t played_bytes;
    int item_count;
    Headline items[kMaxItems];
};

enum PlayState : uint8_t {
    ST_LOADING = 0,
    ST_PLAYING = 1,
    ST_PAUSED = 2,
    ST_DONE = 3,
    ST_ERROR = 4,
    ST_UNCONFIGURED = 5,
};

StaticTask_t s_task_tcb;
StaticTask_t s_reader_tcb;
TaskHandle_t s_worker = nullptr;
StaticSemaphore_t s_mu_buf;
SemaphoreHandle_t s_mu = nullptr;
BriefState s_brief{};

std::atomic<bool> s_running{false};
std::atomic<bool> s_stop_req{false};
std::atomic<bool> s_paused{false};
std::atomic<bool> s_replay_req{false};
std::atomic<uint8_t> s_state{ST_LOADING};
std::atomic<int> s_scroll{0};
std::atomic<int> s_vol_delta{0};
std::atomic<uint32_t> s_vol_toast_until{0};
std::atomic<uint8_t> s_vol_toast_pct{0};
std::atomic<bool> s_ui_dirty{false};
std::atomic<bool> s_progress_dirty{false};
std::atomic<uint32_t> s_played_bytes{0};
std::atomic<uint32_t> s_audio_bytes{0};
std::atomic<bool> s_http_busy{false};

lv_obj_t *s_screen = nullptr;
lv_obj_t *s_lbl_title = nullptr;
lv_obj_t *s_lbl_badge = nullptr;
lv_obj_t *s_lbl_edition = nullptr;
lv_obj_t *s_lbl_progress = nullptr;
lv_obj_t *s_lbl_rows[kVisibleRows] = {};
lv_obj_t *s_lbl_hint = nullptr;
lv_timer_t *s_ui_timer = nullptr;

uint32_t now_ms() {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000LL);
}

void ensure_mutex() {
    if (!s_mu) s_mu = xSemaphoreCreateMutexStatic(&s_mu_buf);
}

void nvs_load_url(char *out, size_t cap) {
    out[0] = '\0';
    nvs_handle_t h = 0;
    if (nvs_open(kNvsNs, NVS_READONLY, &h) == ESP_OK) {
        size_t len = cap;
        if (nvs_get_str(h, kNvsKeyUrl, out, &len) != ESP_OK) out[0] = '\0';
        nvs_close(h);
    }
    // Strip trailing slash for clean URL joining
    size_t n = std::strlen(out);
    while (n > 0 && (out[n - 1] == '/' || out[n - 1] == ' ' || out[n - 1] == '\r' || out[n - 1] == '\n')) {
        out[--n] = '\0';
    }
    if (out[0] == '\0') {
        std::strncpy(out, kDefaultBaseUrl, cap - 1);
        out[cap - 1] = '\0';
    }
}

bool nvs_save_url(const char *url) {
    nvs_handle_t h = 0;
    if (nvs_open(kNvsNs, NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t err = nvs_set_str(h, kNvsKeyUrl, url);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK;
}

bool fetch_latest_json_once(const char *base_url) {
    char json_url[256];
    std::snprintf(json_url, sizeof(json_url), "%s/latest.json", base_url);
    ESP_LOGI(TAG, "Fetching %s", json_url);

    esp_http_client_config_t cfg{};
    cfg.url = json_url;
    cfg.timeout_ms = 10000;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.buffer_size = 2048;
    cfg.buffer_size_tx = 512;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        ESP_LOGW(TAG, "latest.json init failed");
        return false;
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "latest.json open failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return false;
    }
    int content_len = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status != 200 || content_len > 8192) {
        ESP_LOGW(TAG, "latest.json HTTP %d len=%d", status, content_len);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }

    char *buf = static_cast<char *>(std::malloc(8192));
    if (!buf) {
        ESP_LOGW(TAG, "latest.json oom");
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }
    int total = 0;
    while (total < 8191 && !s_stop_req.load()) {
        int r = esp_http_client_read(client, buf + total, 8191 - total);
        if (r <= 0) break;
        total += r;
    }
    buf[total] = '\0';
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    cJSON *root = cJSON_Parse(buf);
    std::free(buf);
    if (!root) {
        ESP_LOGW(TAG, "latest.json parse failed (%d bytes)", total);
        return false;
    }

    const cJSON *ed = cJSON_GetObjectItemCaseSensitive(root, "edition");
    const cJSON *au = cJSON_GetObjectItemCaseSensitive(root, "audio");
    const cJSON *ab = cJSON_GetObjectItemCaseSensitive(root, "audio_bytes");
    const cJSON *items = cJSON_GetObjectItemCaseSensitive(root, "items");

    xSemaphoreTake(s_mu, portMAX_DELAY);
    std::memset(&s_brief, 0, sizeof(s_brief));
    std::strncpy(s_brief.edition,
                 (cJSON_IsString(ed) && ed->valuestring[0]) ? ed->valuestring : "每日新闻简报",
                 sizeof(s_brief.edition) - 1);
    const char *audio_field = (cJSON_IsString(au) && au->valuestring[0]) ? au->valuestring : "latest.mp3";
    if (std::strncmp(audio_field, "http://", 7) == 0 || std::strncmp(audio_field, "https://", 8) == 0) {
        std::strncpy(s_brief.audio_url, audio_field, sizeof(s_brief.audio_url) - 1);
    } else {
        std::snprintf(s_brief.audio_url, sizeof(s_brief.audio_url), "%s/%s", base_url, audio_field);
    }
    s_brief.audio_bytes = cJSON_IsNumber(ab) ? static_cast<uint32_t>(ab->valuedouble) : 0u;
    if (cJSON_IsArray(items)) {
        const cJSON *it = nullptr;
        cJSON_ArrayForEach(it, items) {
            if (s_brief.item_count >= kMaxItems) break;
            const cJSON *c = cJSON_GetObjectItemCaseSensitive(it, "cat");
            const cJSON *t = cJSON_GetObjectItemCaseSensitive(it, "title");
            if (!cJSON_IsString(t) || !t->valuestring[0]) continue;
            Headline &h = s_brief.items[s_brief.item_count++];
            std::strncpy(h.cat, (cJSON_IsString(c) && c->valuestring[0]) ? c->valuestring : "快讯", sizeof(h.cat) - 1);
            std::strncpy(h.title, t->valuestring, sizeof(h.title) - 1);
        }
    }
    xSemaphoreGive(s_mu);

    cJSON_Delete(root);
    s_scroll.store(0);
    s_ui_dirty.store(true);
    return true;
}

bool fetch_latest_json(const char *base_url) {
    if (std::strcmp(base_url, kDefaultBaseUrl) == 0) {
        for (const char *mirror : kDefaultMirrors) {
            if (s_stop_req.load()) return false;
            if (fetch_latest_json_once(mirror)) return true;
        }
        return false;
    }
    return fetch_latest_json_once(base_url);
}

// Lock-free SPSC ring buffer backed by audio_workspace::aux() (zero heap).
struct StreamRing {
    uint8_t *buf;
    uint32_t cap;
    std::atomic<uint32_t> head{0};
    std::atomic<uint32_t> tail{0};

    uint32_t available() const {
        return head.load(std::memory_order_acquire) - tail.load(std::memory_order_relaxed);
    }
    uint32_t free_space() const {
        return cap - (head.load(std::memory_order_relaxed) - tail.load(std::memory_order_acquire));
    }
    uint8_t *write_ptr(uint32_t &contig) {
        uint32_t fs = free_space();
        if (!fs) { contig = 0; return nullptr; }
        uint32_t pos = head.load(std::memory_order_relaxed) % cap;
        uint32_t to_end = cap - pos;
        contig = fs < to_end ? fs : to_end;
        return buf + pos;
    }
    void commit(uint32_t n) {
        head.store(head.load(std::memory_order_relaxed) + n, std::memory_order_release);
    }
    uint32_t read(uint8_t *dst, uint32_t max_len) {
        uint32_t avail = available();
        uint32_t n = avail < max_len ? avail : max_len;
        if (!n) return 0;
        uint32_t t = tail.load(std::memory_order_relaxed);
        uint32_t pos = t % cap;
        uint32_t first = (cap - pos) < n ? (cap - pos) : n;
        std::memcpy(dst, buf + pos, first);
        if (first < n) {
            std::memcpy(dst + first, buf, n - first);
        }
        tail.store(t + n, std::memory_order_release);
        return n;
    }
};

struct Mp3ReaderCtx {
    StreamRing ring;
    esp_http_client_handle_t client;
    std::atomic<bool> stop{false};
    std::atomic<bool> finished{false};
    std::atomic<bool> complete{false};
    std::atomic<uint32_t> network_bytes{0};
};

void mp3_reader_task(void *arg) {
    auto &ctx = *static_cast<Mp3ReaderCtx *>(arg);
    int zero_reads = 0;
    while (!ctx.stop.load(std::memory_order_acquire) && !s_stop_req.load()) {
        uint32_t room = 0;
        uint8_t *dst = ctx.ring.write_ptr(room);
        if (!room) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        uint32_t want = room < kInBytes ? room : static_cast<uint32_t>(kInBytes);
        int r = esp_http_client_read(ctx.client, reinterpret_cast<char *>(dst), static_cast<int>(want));
        if (r == -ESP_ERR_HTTP_EAGAIN) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (r < 0) {
            ESP_LOGW(TAG, "MP3 http_read err=%d after %u bytes", r, (unsigned)ctx.network_bytes.load());
            break;
        }
        if (r == 0) {
            if (esp_http_client_is_complete_data_received(ctx.client) || ++zero_reads >= 5) {
                ctx.complete.store(esp_http_client_is_complete_data_received(ctx.client), std::memory_order_release);
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        zero_reads = 0;
        ctx.ring.commit(static_cast<uint32_t>(r));
        ctx.network_bytes.fetch_add(static_cast<uint32_t>(r), std::memory_order_relaxed);
    }
    ctx.finished.store(true, std::memory_order_release);
    vTaskSuspend(nullptr);
}

bool stream_mp3_once(const char *audio_url) {
    esp_audio_dec_register_default();
    esp_audio_simple_dec_register_default();

    esp_http_client_config_t cfg{};
    cfg.url = audio_url;
    cfg.timeout_ms = 10000;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.buffer_size = 1024;
    cfg.buffer_size_tx = 512;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        std::printf("[news] mp3 init fail heap=%u\n", (unsigned)esp_get_free_heap_size());
        esp_audio_simple_dec_unregister_default();
        esp_audio_dec_unregister_default();
        return false;
    }
    esp_err_t herr = esp_http_client_open(client, 0);
    if (herr != ESP_OK) {
        std::printf("[news] mp3 open fail %s heap=%u url=%s\n", esp_err_to_name(herr),
                    (unsigned)esp_get_free_heap_size(), audio_url);
        esp_http_client_cleanup(client);
        esp_audio_simple_dec_unregister_default();
        esp_audio_dec_unregister_default();
        return false;
    }
    int clen = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        std::printf("[news] mp3 HTTP %d len=%d url=%s\n", status, clen, audio_url);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        esp_audio_simple_dec_unregister_default();
        esp_audio_dec_unregister_default();
        return false;
    }
    esp_http_client_set_timeout_ms(client, 6000);
    s_played_bytes.store(0, std::memory_order_relaxed);
    if (clen > 0) {
        s_audio_bytes.store(static_cast<uint32_t>(clen), std::memory_order_relaxed);
    }

    esp_audio_simple_dec_cfg_t dcfg = {
        .dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3,
        .dec_cfg = nullptr,
        .cfg_size = 0,
        .use_frame_dec = false,
    };
    esp_audio_simple_dec_handle_t dec = nullptr;
    esp_audio_err_t oerr = esp_audio_simple_dec_open(&dcfg, &dec);
    if (oerr != ESP_AUDIO_ERR_OK || !dec) {
        std::printf("[news] mp3 dec_open fail %d heap=%u\n", int(oerr), (unsigned)esp_get_free_heap_size());
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        esp_audio_simple_dec_unregister_default();
        esp_audio_dec_unregister_default();
        return false;
    }

    // Zero-heap layout inside audio_workspace (matches radio_player.cc):
    //   storage: [worker stack 7K | in_buf 1K | out_buf 8K | reader stack 6K]
    //   aux:     [24 KB compressed MP3 ring buffer (~4s @ 48 kbps)]
    uint8_t *in_buf = audio_workspace::storage + kWorkerStackBytes;
    uint8_t *out_buf = in_buf + kInBytes;
    StackType_t *reader_stack = reinterpret_cast<StackType_t *>(out_buf + kOutBytes);

    Mp3ReaderCtx reader{
        .ring = {audio_workspace::aux(), static_cast<uint32_t>(kRingBytes)},
        .client = client,
    };
    // Reader runs at priority 4 (< decode/I2S worker at priority 6) so TLS/TCP
    // never preempts I2S DMA feeding on single-core ESP32-C3.
    TaskHandle_t reader_task = xTaskCreateStatic(
        mp3_reader_task, "news_http", kReaderStackBytes / sizeof(StackType_t),
        &reader, 4, reader_stack, &s_reader_tcb);

    bool codec_open = false;
    bool format_set = false;
    bool buffering = true;
    uint32_t bytes_consumed = 0;
    uint32_t refills = 0;
    uint32_t last_pct = 999;
    s_state.store(ST_LOADING);
    s_ui_dirty.store(true);
    std::printf("[news] mp3 start clen=%d ring=%u prefill=%u heap=%u\n",
                clen, (unsigned)kRingBytes, (unsigned)kPrefillBytes, (unsigned)esp_get_free_heap_size());

    const passport_plugin_host_t *host = passport_plugin_host();
    while (reader_task && !s_stop_req.load()) {
        // Apply pending volume changes
        int vd = s_vol_delta.exchange(0);
        if (vd != 0 && host && host->get_volume && host->save_volume) {
            int cur = static_cast<int>(host->get_volume());
            int nv = cur + vd;
            if (nv < 10) nv = 10;
            if (nv > 100) nv = 100;
            host->save_volume(static_cast<uint8_t>(nv));
            bsp_audio_set_master_volume(static_cast<uint8_t>(nv));
            s_vol_toast_pct.store(static_cast<uint8_t>(nv));
            s_vol_toast_until.store(now_ms() + 1800u);
            s_ui_dirty.store(true);
        }

        if (s_paused.load()) {
            if (s_state.load() != ST_PAUSED) {
                s_state.store(ST_PAUSED);
                s_ui_dirty.store(true);
            }
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        const bool finished = reader.finished.load(std::memory_order_acquire);
        const uint32_t avail = reader.ring.available();
        if (finished && avail == 0) {
            std::printf("[news] mp3 eof bytes=%u refills=%u fmt=%d\n",
                        (unsigned)bytes_consumed, (unsigned)refills, format_set ? 1 : 0);
            break;
        }
        if (buffering && avail < kPrefillBytes && !finished) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        buffering = false;
        if (s_state.load() != ST_PLAYING) {
            s_state.store(ST_PLAYING);
            s_ui_dirty.store(true);
        }

        uint32_t r = reader.ring.read(in_buf, static_cast<uint32_t>(kInBytes));
        if (r == 0) {
            buffering = true;
            ++refills;
            continue;
        }
        bytes_consumed += r;

        esp_audio_simple_dec_raw_t raw = {
            .buffer = in_buf,
            .len = r,
            .eos = false,
            .consumed = 0,
            .frame_recover = ESP_AUDIO_SIMPLE_DEC_RECOVERY_NONE,
        };
        while (raw.len > 0 && !s_stop_req.load()) {
            esp_audio_simple_dec_out_t frame = {
                .buffer = out_buf,
                .len = kOutBytes,
                .needed_size = 0,
                .decoded_size = 0,
            };
            esp_audio_err_t derr = esp_audio_simple_dec_process(dec, &raw, &frame);
            if (derr == ESP_AUDIO_ERR_DATA_LACK) {
                break;
            }
            if (derr != ESP_AUDIO_ERR_OK) {
                ESP_LOGW(TAG, "MP3 dec_process err=%d consumed=%u need=%u",
                         int(derr), (unsigned)raw.consumed, (unsigned)frame.needed_size);
                break;
            }
            if (raw.consumed > raw.len) raw.consumed = raw.len;
            raw.buffer += raw.consumed;
            raw.len -= raw.consumed;

            if (frame.decoded_size > 0) {
                if (!format_set) {
                    esp_audio_simple_dec_info_t info{};
                    if (esp_audio_simple_dec_get_info(dec, &info) == ESP_AUDIO_ERR_OK &&
                        info.sample_rate >= 8000 && info.sample_rate <= 48000) {
                        if (!codec_open) {
                            esp_err_t aerr = bsp_audio_init_playback();
                            codec_open = (aerr == ESP_OK);
                            if (!codec_open) ESP_LOGW(TAG, "bsp_audio_init_playback err=%s", esp_err_to_name(aerr));
                        }
                        if (codec_open) {
                            bsp_audio_set_format(info.sample_rate, info.bits_per_sample, info.channel);
                            bsp_audio_set_volume(100);
                            format_set = true;
                            ESP_LOGI(TAG, "MP3 playing: %lu Hz %u-bit ch=%u",
                                     (unsigned long)info.sample_rate,
                                     (unsigned)info.bits_per_sample,
                                     (unsigned)info.channel);
                        }
                    }
                }
                if (format_set) {
                    bsp_audio_write(out_buf, frame.decoded_size);
                }
            } else if (raw.consumed == 0) {
                break;
            }
        }
        s_played_bytes.store(bytes_consumed, std::memory_order_relaxed);
        const uint32_t ab = s_audio_bytes.load(std::memory_order_relaxed);
        const uint32_t pct = ab > 0 ? static_cast<uint32_t>((static_cast<uint64_t>(bytes_consumed) * 100u) / ab) : 0u;
        if (pct != last_pct) {
            last_pct = pct;
            s_progress_dirty.store(true, std::memory_order_relaxed);
        }
    }

    // Stop HTTP reader task before closing client or releasing workspace.
    if (reader_task) {
        reader.stop.store(true, std::memory_order_release);
        while (!reader.finished.load(std::memory_order_acquire)) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        vTaskDelete(reader_task);
    }

    if (codec_open) bsp_audio_deinit();
    esp_audio_simple_dec_close(dec);
    esp_audio_simple_dec_unregister_default();
    esp_audio_dec_unregister_default();
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return format_set;
}

bool stream_mp3_with_failover(const char *audio_url) {
    if (stream_mp3_once(audio_url)) return true;
    if (s_stop_req.load()) return false;

    // If audio_url came from one of the default jsDelivr mirrors, fail over
    // across the remaining mirrors before giving up.
    const char *suffix = nullptr;
    for (const char *m : kDefaultMirrors) {
        size_t mlen = std::strlen(m);
        if (std::strncmp(audio_url, m, mlen) == 0) {
            suffix = audio_url + mlen;
            break;
        }
    }
    if (!suffix) return false;

    for (const char *m : kDefaultMirrors) {
        if (s_stop_req.load()) return false;
        char alt[256];
        std::snprintf(alt, sizeof(alt), "%s%s", m, suffix);
        if (std::strcmp(alt, audio_url) == 0) continue;
        vTaskDelay(pdMS_TO_TICKS(120));
        if (stream_mp3_once(alt)) return true;
    }
    return false;
}

void news_worker_task(void *) {
    char base_url[kUrlCap];
    nvs_load_url(base_url, sizeof(base_url));
    if (!base_url[0]) {
        xSemaphoreTake(s_mu, portMAX_DELAY);
        std::memset(&s_brief, 0, sizeof(s_brief));
        std::strncpy(s_brief.edition, "未配置简报地址", sizeof(s_brief.edition) - 1);
        std::strncpy(s_brief.status_msg, "请打开手机配网页 /news 填写订阅 URL", sizeof(s_brief.status_msg) - 1);
        xSemaphoreGive(s_mu);
        s_state.store(ST_UNCONFIGURED);
        s_ui_dirty.store(true);
    } else {
        while (!s_stop_req.load()) {
            s_state.store(ST_LOADING);
            s_ui_dirty.store(true);
            if (!fetch_latest_json(base_url)) {
                xSemaphoreTake(s_mu, portMAX_DELAY);
                std::strncpy(s_brief.status_msg, "拉取失败 · 按确定键重试", sizeof(s_brief.status_msg) - 1);
                xSemaphoreGive(s_mu);
                s_state.store(ST_ERROR);
                s_ui_dirty.store(true);
            } else {
                char audio_url[256];
                xSemaphoreTake(s_mu, portMAX_DELAY);
                std::strncpy(audio_url, s_brief.audio_url, sizeof(audio_url) - 1);
                audio_url[sizeof(audio_url) - 1] = '\0';
                xSemaphoreGive(s_mu);

                vTaskDelay(pdMS_TO_TICKS(100));
                bool ok = stream_mp3_with_failover(audio_url);
                if (!s_stop_req.load()) {
                    s_state.store(ok ? ST_DONE : ST_ERROR);
                    xSemaphoreTake(s_mu, portMAX_DELAY);
                    std::strncpy(s_brief.status_msg,
                                 ok ? "本期播报结束 · 按确定重播" : "音频流失败 · 按确定重试",
                                 sizeof(s_brief.status_msg) - 1);
                    xSemaphoreGive(s_mu);
                    s_ui_dirty.store(true);
                }
            }
            // Wait for replay request or exit
            s_replay_req.store(false);
            while (!s_stop_req.load() && !s_replay_req.load()) {
                vTaskDelay(pdMS_TO_TICKS(60));
            }
            s_paused.store(false);
        }
    }

    s_running.store(false);
    s_worker = nullptr;
    vTaskDelete(nullptr);
}

void update_progress_locked(uint8_t st, const char *status_msg) {
    const passport_plugin_host_t *host = passport_plugin_host();
    if (!host || !s_lbl_progress) return;
    char pbuf[104];
    uint32_t vu = s_vol_toast_until.load();
    uint32_t t = now_ms();
    if (vu != 0 && static_cast<int32_t>(vu - t) > 0) {
        std::snprintf(pbuf, sizeof(pbuf), "音量 %u%%", static_cast<unsigned>(s_vol_toast_pct.load()));
    } else if (st == ST_PLAYING || st == ST_PAUSED) {
        uint32_t ab = s_audio_bytes.load(std::memory_order_relaxed);
        uint32_t pb = s_played_bytes.load(std::memory_order_relaxed);
        if (ab > 0) {
            unsigned pct = static_cast<unsigned>((static_cast<uint64_t>(pb) * 100u) / ab);
            if (pct > 100u) pct = 100u;
            std::snprintf(pbuf, sizeof(pbuf), "科技 · 国际 · 金融 (%u%%)", pct);
        } else {
            std::snprintf(pbuf, sizeof(pbuf), "科技 · 国际 · 金融 播报中");
        }
    } else {
        std::snprintf(pbuf, sizeof(pbuf), "%s", (status_msg && status_msg[0]) ? status_msg : "连接订阅源中...");
    }
    host->pixel_label_set_text(s_lbl_progress, pbuf);
}

void update_ui_locked() {
    const passport_plugin_host_t *host = passport_plugin_host();
    if (!host || !s_screen) return;

    const uint8_t st = s_state.load();
    const char *badge = "加载中";
    uint32_t bcol = th_col(host, TR_WARNING, 0xFBBF24);
    if (st == ST_PLAYING) { badge = "播报中"; bcol = th_col(host, TR_SUCCESS, 0x34D399); }
    else if (st == ST_PAUSED) { badge = "已暂停"; bcol = th_col(host, TR_TEXT_DIM, 0x94A3B8); }
    else if (st == ST_DONE) { badge = "已播完"; bcol = th_col(host, TR_SECONDARY, 0x38BDF8); }
    else if (st == ST_ERROR) { badge = "异常"; bcol = th_col(host, TR_DANGER, 0xFB7185); }
    else if (st == ST_UNCONFIGURED) { badge = "未配置"; bcol = th_col(host, TR_WARNING, 0xFBBF24); }
    host->pixel_label_set_text(s_lbl_badge, badge);
    lv_obj_set_style_text_color(s_lbl_badge, lv_color_hex(bcol), 0);

    BriefState snap{};
    xSemaphoreTake(s_mu, portMAX_DELAY);
    snap = s_brief;
    xSemaphoreGive(s_mu);

    host->pixel_label_set_text(s_lbl_edition, snap.edition[0] ? snap.edition : "正在同步最新简报...");
    update_progress_locked(st, snap.status_msg);

    int scroll = s_scroll.load();
    int max_scroll = snap.item_count > kVisibleRows ? (snap.item_count - kVisibleRows) : 0;
    if (scroll > max_scroll) { scroll = max_scroll; s_scroll.store(scroll); }
    if (scroll < 0) { scroll = 0; s_scroll.store(0); }

    for (int i = 0; i < kVisibleRows; ++i) {
        int idx = scroll + i;
        if (idx < snap.item_count) {
            char line[120];
            std::snprintf(line, sizeof(line), "[%s] %s", snap.items[idx].cat, snap.items[idx].title);
            host->pixel_label_set_text(s_lbl_rows[i], line);
        } else if (i == 0 && snap.item_count == 0) {
            host->pixel_label_set_text(s_lbl_rows[i],
                st == ST_UNCONFIGURED ? "手机连设备打开 /news 配置" : "等待加载最新头条...");
        } else {
            host->pixel_label_set_text(s_lbl_rows[i], "");
        }
    }
}

void ui_timer_cb(lv_timer_t *) {
    const passport_plugin_host_t *host = passport_plugin_host();
    if (!s_screen || !host) return;
    if (host->screen_is_on && !host->screen_is_on()) return;
    uint32_t vu = s_vol_toast_until.load();
    bool expired = (vu != 0 && static_cast<int32_t>(now_ms() - vu) >= 0);
    if (expired) s_vol_toast_until.store(0);
    if (s_ui_dirty.exchange(false)) {
        s_progress_dirty.store(false, std::memory_order_relaxed);
        update_ui_locked();
    } else if (expired || s_progress_dirty.exchange(false, std::memory_order_relaxed)) {
        update_progress_locked(s_state.load(), nullptr);
    }
}

void build_ui_locked() {
    const passport_plugin_host_t *host = passport_plugin_host();
    if (!host) return;

    const uint32_t c_bg = th_col(host, TR_BG, 0x0A0F29);
    const uint32_t c_grad = host->theme_bg_grad ? host->theme_bg_grad() : c_bg;
    const uint32_t c_surf = th_col(host, TR_SURFACE, 0x152542);
    const uint32_t c_bdr = th_col(host, TR_BORDER, 0x2E5382);
    const uint32_t c_txt = th_col(host, TR_TEXT, 0xF1F7FF);
    const uint32_t c_dim = th_col(host, TR_TEXT_DIM, 0x8FA9C9);
    const uint32_t c_acc = th_col(host, TR_ACCENT, 0x34D399);
    const uint32_t c_sec = th_col(host, TR_SECONDARY, 0x38BDF8);

    s_screen = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(s_screen, lv_color_hex(c_bg), 0);
    if (c_grad != c_bg) {
        lv_obj_set_style_bg_grad_color(s_screen, lv_color_hex(c_grad), 0);
        lv_obj_set_style_bg_grad_dir(s_screen, LV_GRAD_DIR_VER, 0);
    }
    lv_obj_set_style_bg_opa(s_screen, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_screen, LV_OBJ_FLAG_SCROLLABLE);

    s_lbl_title = host->pixel_label(s_screen, "新闻简报", host->font_16, c_acc);
    lv_obj_set_pos(s_lbl_title, 12, 10);

    s_lbl_badge = host->pixel_label(s_screen, "加载中", host->font_16, c_sec);
    lv_obj_align(s_lbl_badge, LV_ALIGN_TOP_RIGHT, -12, 10);

    lv_obj_t *top_card = lv_obj_create(s_screen);
    lv_obj_set_size(top_card, 216, 74);
    lv_obj_set_pos(top_card, 12, 36);
    lv_obj_set_style_bg_color(top_card, lv_color_hex(c_surf), 0);
    lv_obj_set_style_bg_opa(top_card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(top_card, lv_color_hex(c_acc), 0);
    lv_obj_set_style_border_width(top_card, 1, 0);
    lv_obj_set_style_radius(top_card, 8, 0);
    lv_obj_set_style_pad_all(top_card, 10, 0);
    lv_obj_remove_flag(top_card, LV_OBJ_FLAG_SCROLLABLE);

    s_lbl_edition = host->pixel_label(top_card, "每日新闻简报", host->font_16, c_txt);
    lv_obj_set_width(s_lbl_edition, 194);
    lv_label_set_long_mode(s_lbl_edition, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(s_lbl_edition, 0, 2);

    s_lbl_progress = host->pixel_label(top_card, "正在同步...", host->font_16, c_sec);
    lv_obj_set_width(s_lbl_progress, 194);
    lv_label_set_long_mode(s_lbl_progress, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(s_lbl_progress, 0, 32);

    lv_obj_t *list_card = lv_obj_create(s_screen);
    lv_obj_set_size(list_card, 216, 162);
    lv_obj_set_pos(list_card, 12, 118);
    lv_obj_set_style_bg_color(list_card, lv_color_hex(c_surf), 0);
    lv_obj_set_style_bg_opa(list_card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(list_card, lv_color_hex(c_sec), 0);
    lv_obj_set_style_border_width(list_card, 1, 0);
    lv_obj_set_style_radius(list_card, 8, 0);
    lv_obj_set_style_pad_all(list_card, 8, 0);
    lv_obj_remove_flag(list_card, LV_OBJ_FLAG_SCROLLABLE);

    for (int i = 0; i < kVisibleRows; ++i) {
        s_lbl_rows[i] = host->pixel_label(list_card, "", host->font_16, i == 0 ? c_txt : c_dim);
        lv_obj_set_size(s_lbl_rows[i], 198, 42);
        lv_label_set_long_mode(s_lbl_rows[i], LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_pos(s_lbl_rows[i], 0, i * 50);
        if (i < kVisibleRows - 1) {
            lv_obj_t *sep = lv_obj_create(list_card);
            lv_obj_set_size(sep, 198, 1);
            lv_obj_set_pos(sep, 0, i * 50 + 45);
            lv_obj_set_style_bg_color(sep, lv_color_hex(c_bdr), 0);
            lv_obj_set_style_bg_opa(sep, LV_OPA_60, 0);
            lv_obj_set_style_border_width(sep, 0, 0);
            lv_obj_set_style_pad_all(sep, 0, 0);
        }
    }

    s_lbl_hint = host->pixel_label(s_screen, "上下翻 · 长按音量 · 确定播", host->font_16, c_dim);
    lv_obj_set_width(s_lbl_hint, 216);
    lv_obj_set_style_text_align(s_lbl_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_lbl_hint, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_pos(s_lbl_hint, 12, 290);

    update_ui_locked();
    lv_screen_load(s_screen);
    s_ui_timer = lv_timer_create(ui_timer_cb, 120, nullptr);
}

void news_start(void) {
    ensure_mutex();
    if (s_running.load()) return;
    if (!audio_workspace::acquire(audio_workspace::Owner::Plugin)) {
        ESP_LOGW(TAG, "audio_workspace busy");
        return;
    }

    s_stop_req.store(false);
    s_paused.store(false);
    s_replay_req.store(false);
    s_scroll.store(0);
    s_vol_delta.store(0);
    s_vol_toast_until.store(0);
    s_state.store(ST_LOADING);
    s_ui_dirty.store(true);

    if (bsp_lvgl_lock(200)) {
        build_ui_locked();
        bsp_lvgl_unlock();
    }

    s_running.store(true);
    // Priority 6 matches radio_player.cc so MP3 decode + I2S DMA feeding always
    // preempts HTTP/TLS reader (priority 4) and LVGL display flushes.
    s_worker = xTaskCreateStatic(
        news_worker_task,
        "news_brief",
        kWorkerStackBytes / sizeof(StackType_t),
        nullptr,
        6,
        reinterpret_cast<StackType_t *>(audio_workspace::storage),
        &s_task_tcb);
    if (!s_worker) {
        s_running.store(false);
        audio_workspace::release(audio_workspace::Owner::Plugin);
    }
}

bool news_prepare_stop(void) {
    s_stop_req.store(true);
    return true;
}

void news_stop(void) {
    s_stop_req.store(true);
    for (int i = 0; i < 280 && s_running.load(); ++i) {
        vTaskDelay(pdMS_TO_TICKS(25));
    }
    if (bsp_lvgl_lock(200)) {
        if (s_ui_timer) {
            lv_timer_delete(s_ui_timer);
            s_ui_timer = nullptr;
        }
        s_screen = nullptr;
        s_lbl_title = s_lbl_badge = s_lbl_edition = s_lbl_progress = s_lbl_hint = nullptr;
        for (int i = 0; i < kVisibleRows; ++i) s_lbl_rows[i] = nullptr;
        bsp_lvgl_unlock();
    }
    audio_workspace::release(audio_workspace::Owner::Plugin);
}

void news_on_key(uint8_t btn, uint8_t event, uint16_t) {
    constexpr uint8_t kEvtClick = 0;  // BTN_EVT_CLICK
    constexpr uint8_t kEvtLong = 3;   // BTN_EVT_LONG
    if (btn == BSP_BTN_UP) {
        if (event == kEvtClick) { s_scroll.fetch_sub(1); s_ui_dirty.store(true); }
        else if (event == kEvtLong) s_vol_delta.fetch_add(10);
    } else if (btn == BSP_BTN_DOWN) {
        if (event == kEvtClick) { s_scroll.fetch_add(1); s_ui_dirty.store(true); }
        else if (event == kEvtLong) s_vol_delta.fetch_sub(10);
    } else if (btn == BSP_BTN_OK && event == kEvtClick) {
        uint8_t st = s_state.load();
        if (st == ST_DONE || st == ST_ERROR) {
            s_replay_req.store(true);
        } else if (st == ST_PLAYING || st == ST_PAUSED) {
            s_paused.store(!s_paused.load());
        }
        s_ui_dirty.store(true);
    }
}

// ---- Phone Web Portal /news configuration page ----
esp_err_t http_news_get(httpd_req_t *req) {
    s_http_busy.store(true);
    char cur[kUrlCap];
    nvs_load_url(cur, sizeof(cur));
    char html[1536];
    std::snprintf(
        html, sizeof(html),
        "<!doctype html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>新闻简报设置</title><style>body{background:#0b1020;color:#eef;font-family:sans-serif;padding:20px;max-width:520px;margin:auto}"
        "input{width:100%%;padding:10px;border-radius:8px;border:1px solid #356;background:#141d36;color:#fff;box-sizing:border-box}"
        "button{margin-top:12px;padding:10px 18px;border-radius:8px;border:0;background:#00d4ff;color:#07101f;font-weight:700;cursor:pointer}"
        "</style></head><body><h2>每日新闻简报订阅</h2>"
        "<p>填入 GitHub Actions 发布的基址（包含 latest.json 与 latest.mp3）：</p>"
        "<input id='u' value='%s' placeholder='https://fastly.jsdelivr.net/gh/user/repo@gh-pages'>"
        "<button onclick='save()'>保存</button><p id='m'></p>"
        "<script>async function save(){const r=await fetch('/api/news_url',{method:'POST',headers:{'Content-Type':'application/json'},"
        "body:JSON.stringify({url:document.getElementById('u').value.trim()})});"
        "document.getElementById('m').innerText=r.ok?'已保存，在设备上打开「新闻简报」即可播报':'保存失败';}</script></body></html>",
        cur);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    esp_err_t res = httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
    s_http_busy.store(false);
    return res;
}

esp_err_t http_news_post(httpd_req_t *req) {
    const passport_plugin_host_t *host = passport_plugin_host();
    if (host && host->http_token_ok && !host->http_token_ok(req)) {
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "forbidden");
    }
    s_http_busy.store(true);
    char body[256] = {};
    int len = httpd_req_recv(req, body, sizeof(body) - 1);
    bool ok = false;
    if (len > 0) {
        cJSON *root = cJSON_Parse(body);
        if (root) {
            const cJSON *u = cJSON_GetObjectItemCaseSensitive(root, "url");
            if (cJSON_IsString(u) && std::strlen(u->valuestring) < kUrlCap) {
                ok = nvs_save_url(u->valuestring);
            }
            cJSON_Delete(root);
        }
    }
    s_http_busy.store(false);
    if (!ok) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid url");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

bool news_register_http(httpd_handle_t server) {
    static const httpd_uri_t kGet = {
        .uri = "/news", .method = HTTP_GET, .handler = http_news_get, .user_ctx = nullptr,
    };
    static const httpd_uri_t kPost = {
        .uri = "/api/news_url", .method = HTTP_POST, .handler = http_news_post, .user_ctx = nullptr,
    };
    httpd_register_uri_handler(server, &kGet);
    httpd_register_uri_handler(server, &kPost);
    return true;
}

bool news_http_busy(void) { return s_http_busy.load(); }

constexpr const char *kNewsIconRows[PASSPORT_PLUGIN_ICON_ROWS] = {
    ".................",
    "..#############..",
    "..#...........#..",
    "..#.#####.###.#..",
    "..#.#####.###.#..",
    "..#...........#..",
    "..#.#########.#..",
    "..#...........#..",
    "..#.#####.###.#..",
    "..#...........#..",
    "..#.#########.#..",
    "..#...........#..",
    "..#.#######...#..",
    "..#...........#..",
    "..#############..",
    ".................",
    ".................",
};

const passport_plugin_t kNewsPlugin = {
    .id = "news",
    .name = "新闻简报",
    .en_name = "NEWS",
    .desc = "科技·国际·金融语音",
    .tag = "Wi-Fi",
    .theme_color = 0x38BDF8,
    .icon_rows = kNewsIconRows,
    .caps = PASSPORT_PLUGIN_CAP_HEAVY_HEAP | PASSPORT_PLUGIN_CAP_BALANCED_WIFI,
    .heap_largest = 24 * 1024,
    .heap_free = 48 * 1024,
    .mcp_alias = "news",
    .web_path = "/news",
    .web_title = "每日新闻简报",
    .web_subtitle = "配置科技·国际·金融语音简报地址",
    .init = nullptr,
    .start = news_start,
    .stop = news_stop,
    .on_key = news_on_key,
    .prepare_stop = news_prepare_stop,
    .on_back = nullptr,
    .register_http = news_register_http,
    .http_busy = news_http_busy,
    .on_system_state = nullptr,
};

}  // namespace

extern "C" int passport_news_plugin_register(int base_app_id) {
    return passport_plugin_register(&kNewsPlugin, base_app_id);
}
