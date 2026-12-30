# Third-Party Notices & Licensing for `passport_civ`

This optional component ports the ESP32 local-wireless (LDN) installer and
N-Hole SoftAP/DNS/HTTP responder from `SeanHeuc/Civ-Autoloader`
(`packages/installer/esp32`) into Passport OS as a mutually-exclusive plugin.

Because portions of the upstream LDN transport are derived from GPL-3.0 and
AGPL-3.0 projects, builds that enable `CONFIG_PASSPORT_PLUGIN_CIV_AUTOLOADER`
are subject to those copyleft licenses rather than Passport OS's MIT license
alone:

| Upstream Project | Used For | License |
|---|---|---|
| `SeanHeuc/Civ-Autoloader` | ESP32 LDN installer flow, N-Hole responder, UDP `:9027` protocol | GPL-3.0 / AGPL-3.0 / MIT (JS payloads) |
| `SeanHeuc/CivSwitchFS` | Persistent save template & bootstrap payload (`assets/*.civb`) | MIT |
| `Gezine/CivSwitch` | Userland loader (`src/civ_chat_payload.h`) and save installer design | MIT |
| `ItsNerisma/CivSwitchLDN` | Civ VII LDN/FireCONN/NetChat protocol flow and constants | GPL-3.0-only |
| `kinnay/LDN` | Key derivation, advertisement decryption, and authentication framing | GPL-3.0 |
| `Decryptu/pokeldn` | `wpa_funcs` patch for handshake-less CCMP association and radio tuning | AGPL-3.0 |

## Key Material Policy

No `prod.keys` or derived Switch keys are committed, embedded, or distributed
with this component or its firmware images. Users must upload their own
`prod.keys` at runtime through the device's `/civ` web setup page; only the
four required 16-byte keys plus a CRC32 header are stored in user NVS under
the `civ_keys` namespace.
