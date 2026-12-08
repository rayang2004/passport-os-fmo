#pragma once
#include "fmo_crypto.h"
#include "fmo_relay_list.h"
#include <string>
namespace fmo {
// These operations never export private keys or overwrite the original fmo_cred namespace.
// An optional expired fingerprint is for display and CA diagnostics only.
// An expired certificate still returns false and leaves credential untouched.
bool public_identity(std::string *public_key, Credential *credential, std::string *error,
                     std::string *expired_fingerprint=nullptr);
bool cloud_backup_enabled();
bool set_cloud_backup_enabled(bool enabled);
bool link_qso_enabled();
bool set_link_qso_enabled(bool enabled);
bool create_identity(std::string *error);
bool reset_identity(std::string *error);
bool export_identity_backup(const char *passphrase, std::string *backup_json, std::string *error);
bool import_identity_backup(const char *backup_json, size_t size, const char *passphrase,
                            bool overwrite, std::string *error);
bool load_renewal_source(uint8_t old_secret[64], std::string *old_pk_b64,
                         std::string *bare_call, std::string *error);
bool commit_renewed_identity(const uint8_t new_seed[32], const uint8_t *cert_data,
                             size_t cert_size, std::string *error);
bool import_certificate(const uint8_t *data, size_t size, std::string *error);
bool load_identity(Credential *credential, uint8_t secret[64], std::string *error);
// Strictly read-only inspection and one-way import from an existing FMO Passport fmo_cred namespace.
bool legacy_identity_available(std::string *callsign, uint32_t *uid, bool *public_only=nullptr);
bool import_legacy_identity(std::string *error);
// CA-signed single-call authorization stored separately from the device certificate.
uint32_t load_direct_call_entitlement(const Credential &identity,uint32_t now);
bool store_direct_call_entitlement(const Credential &identity,const char *encoded,uint32_t now);
bool prepare_legacy_migration(MigrationProof *proof,std::string *error);
bool import_migrated_certificate(const uint8_t *data,size_t size,
                                 const MigrationProof &proof,std::string *error);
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
// Compat mode (FMO Passport v0.6.14): strip "P-" prefix from FMO/RAW TX voice headers
// for better QSO logging compatibility with legacy FMO hardware boxes and 3rd-party tools.
bool rx_loudness_enabled();
bool set_rx_loudness_enabled(bool enabled);
bool display_flip_enabled();
bool set_display_flip_enabled(bool enabled);
bool compat_tx_enabled();
bool set_compat_tx_enabled(bool enabled);
}
