#pragma once
#include <stdbool.h>
#include "esp_http_server.h"
namespace fmo { struct RelayList; }
esp_err_t fmo_http_settings(httpd_req_t *request);
esp_err_t fmo_http_ca(httpd_req_t *request);
esp_err_t fmo_http_stamp(httpd_req_t *request);
esp_err_t fmo_http_beep(httpd_req_t *request);
bool fmo_http_busy();
#ifdef ESP_PLATFORM
bool fmo_http_register(httpd_handle_t server);
bool fmo_http_start_lan(char *url_out, size_t url_cap, bool roll_only=false);
void fmo_http_roll_heard(unsigned uid,unsigned stream,unsigned utc,const char *call,
                         const char *frequency,const char *rig,const char *antenna);
void fmo_http_stop_lan();
bool fmo_http_lan_active();
bool fmo_http_refresh_guest_secret();
bool fmo_http_refresh_stations(fmo::RelayList *list, const char *own_callsign, bool force=false);
// The MQTT connection owns the mute list and confirms changes through broadcasts.
bool fmo_app_get_mutes(char (&calls)[32][13],unsigned *count,bool *known,unsigned *relay_session);
enum class FmoMuteResult { Submitted, Unchanged, Offline, RelayChanged, NoSnapshot, Pending, Full, Failed };
FmoMuteResult fmo_app_change_mute(const char *call,bool add,unsigned relay_session);
#endif
