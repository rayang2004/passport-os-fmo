# Third-Party Notice — `passport_byd`

The pure C BYD BLE protocol modules in `src/` are adapted from
[Ling-G/byd-vehicle-control](https://github.com/Ling-G/byd-vehicle-control)
(`firmware/pppos-probe/main/`):

- `byd_legacy_crypto.h` / `byd_legacy_crypto.c`
- `byd_legacy_frames.h` / `byd_legacy_frames.c`
- `byd_ble_dk_codec.h` / `byd_ble_dk_codec.c`
- `ble_vehicle.h` / `ble_vehicle.c`

Original license: **MIT + NO CLAUDE License (MITNC-1.0)** — full text preserved
in `LICENSE.upstream` alongside this file. Redistribution must retain this
notice and the upstream license text.

No vehicle credentials, `uid11`, `pwd14`, or `dk_bytes` are committed to this
repository or embedded in firmware builds; all keys are provisioned at runtime
by the vehicle owner into device NVS (`byd_keys`).
