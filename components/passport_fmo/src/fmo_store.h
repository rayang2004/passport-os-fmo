#pragma once
#include "fmo_crypto.h"
#include "fmo_relay_list.h"
#include <string>
namespace fmo {
// These operations never export private keys or overwrite the original fmo_cred namespace.
bool public_identity(std::string *public_key, Credential *credential, std::string *error);
// Native roll ticket: public key || big-endian uint64 UTC || Ed25519 signature.
// Only this fixed message is signed; the private key is never exported.
bool make_roll_ticket(uint32_t now,std::string *ticket,std::string *error);
bool create_identity(std::string *error);
// Bare callsign used by the certificate service and uncertified guest relay.
bool save_callsign(const char *callsign,std::string *error);
bool load_callsign(char callsign[13]);
bool guest_identity_available();
bool import_certificate(const uint8_t *data, size_t size, std::string *error);
bool load_identity(Credential *credential, uint8_t secret[64], std::string *error);
// Strictly read-only inspection and one-way import from an existing FMO Passport fmo_cred namespace.
bool legacy_identity_available(std::string *callsign, uint32_t *uid);
bool import_legacy_identity(std::string *error);
bool load_relay(Relay *relay);
bool save_relay(const Relay &relay, std::string *error);
bool clear_relay(std::string *error);
bool load_relay_cache(RelayList *list,uint32_t now);
bool save_relay_cache(const RelayList &list,uint32_t now);
// Background sentinel (FMO/RAW voice break-in while Radio/NetEase/Home is active).
// Boot auto-start defaults to false in NVS fmo_os/sentinel_boot; "转后台守听"
// arms a RAM-only session flag so background listening works even when boot auto-start is off.
bool sentinel_boot_enabled();
bool set_sentinel_boot_enabled(bool enabled);
void set_sentinel_session_armed(bool armed);
bool sentinel_enabled();
bool set_sentinel_enabled(bool enabled);
bool sentinel_wake_enabled();
bool set_sentinel_wake_enabled(bool enabled);
bool auto_sync_enabled();
bool set_auto_sync_enabled(bool enabled);
// Compat mode (FMO Passport v0.6.18): use P. instead of P- in TX headers.
bool compat_tx_enabled();
bool set_compat_tx_enabled(bool enabled);
}
