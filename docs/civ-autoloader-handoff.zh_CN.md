# Civ-Autoloader 插件实现背景与异机接续指南

分支：`feature/civ-autoloader`（基于 `feature/perch-synth` 提交 `cb8aff1` 切出）  
日期：2026-12-30  
当前状态：插件代码、资产打包、完整性校验与主机单元测试已完成；**ESP-IDF v5.5.3 固件编译、实机刷机与 Switch 2 联调尚未执行**（本机临时克隆的 ESP-IDF 未完成且已清理）。

---

## 1. 项目背景与目标

将 [SeanHeuc/Civ-Autoloader](https://github.com/SeanHeuc/civ-autoloader) 中的 ESP32 端 Switch 2《文明 7》LDN 安装器 + N-Hole SoftAP/DNS/HTTP 响应器移植到 **FoloToy AI Passport**（ESP32-C3、8 MiB XMC Flash、无 PSRAM、240×320 ST7789、GPIO0 三键 ADC）。

### 已敲定的架构决策

1. **路线 B：Passport OS 可选插件**（`components/passport_civ/`，抽屉名称 `Civ7载入`）
   - 与 `FMO` 插件互斥（`CMakeLists.txt` 强制 `FATAL_ERROR` 校验，`Kconfig` 中 `depends on !PASSPORT_PLUGIN_FMO`）。
   - 与 `Perch` 自然声景插件共存（`CONFIG_PASSPORT_PLUGIN_PERCH=y`）。
   - 关闭 `Muse` 与蓝牙（`CONFIG_PASSPORT_APP_MUSE=n`、`CONFIG_BT_ENABLED=n`），尽量贴合上游 `civ-autoloader` 原始需求。
   - 不移除小智源码，对 `main/` 保持最小侵入。
2. **模板资产放 `/storage` SPIFFS，而非塞进 `factory` 应用分区**
   - `CONFIG_PASSPORT_CIV_EMBED_ASSETS=n`（默认关闭内嵌）。
   - `components/passport_civ/CMakeLists.txt` 在构建时将 `assets/civ_tpl.civb`、`assets/civ_apply.civb` 拷为 `spiffs_image/civ_tpl.bin`、`spiffs_image/civ_apply.bin`，并调用 `spiffs_create_partition_image(storage ... FLASH_IN_PROJECT)` 生成 2 MiB `storage.bin`（分区偏移 `0x420000`）。
   - 也支持通过设备端 `/civ` 网页上传替换资产或重置为内置 manifest 期望值。
   - `CIVB` v1 为按块随机访问的 raw-deflate 容器：每块解压后固定 `25,200 B`（`24 × 1050 B` 原始字节 = `24` 个 `1400` 字符 base64 UDP 分片），可直接放入复用缓冲区 `audio_workspace::kAuxBytes`（26 KiB）。
   - 当前资产摘要（见 [civ_assets_manifest.h](../components/passport_civ/src/civ_assets_manifest.h)）：
     - `civ_tpl.civb`：`975,091 B`，解压后 `1,159,730 B`，CRC32 `0x7be055dd`，SHA-256 `32fa8a0d6dd0a480d8e541e63ea44c4619bc6f7be4282cfc3cb6a4f6d305dfae`
     - `civ_apply.civb`：`134,712 B`，解压后 `191,739 B`，CRC32 `0x7b5af428`，SHA-256 `cf16dd98d565bb3c23708ac04fce72c97a0f253531f97605f830454c86349aa3`
3. **严格的资产完整性校验（上传时 + 每次使用前）**
   - `civ_blob_verify_full()` 执行流式全量校验：完整 SHA-256 + IEEE CRC32 + `TPL` 的 `CIV7\x01\x00\x00\x00` magic 与尺寸边界 / `APPLY` 的无 NUL ASCII 及 `__cfsPersistInstaller`、`__cfsCreateInstaller` 标记检查 + 与期望摘要比对，防止错误或损坏的模板被发往 Switch 2。
   - 摘要记录以 52 字节 `CIVD` 结构保存在 NVS `civ_meta` 命名空间。
4. **密钥安全策略**
   - 仓库与固件中**绝不提交或内嵌 `prod.keys`**。
   - 用户运行时通过设备 `/civ` 网页上传 `prod.keys`，设备仅提取所需的 4 组 16 字节密钥，打包为 76 字节带 IEEE CRC32 的 `CIVK` v1 blob 存入用户 NVS `civ_keys` 命名空间。
5. **RAM 与 Wi-Fi 隔离**
   - 复用 Passport OS 48 KiB `audio_workspace::storage`：`kRealtimeBytes` 用于 10 KiB 工作任务栈与收发缓冲，`kAuxBytes` 用于 `25,200 B` `CIVB` 解压块缓存。
   - 进入插件时停止 `WifiManager`，备份原厂 `*wpa_cb` 与出厂 MAC；运行期间按 ESP-IDF v5.5.3 `struct wpa_funcs` ABI（[civ_private_wifi.h](../components/passport_civ/src/civ_private_wifi.h)）在 N-Hole SoftAP 与 LDN 间切换；退出时恢复原厂 `*wpa_cb` 副本与出厂 MAC，并重启 `WifiManager`。

> 许可证提示：`passport_civ` 包含源自 GPL-3.0 / AGPL-3.0 上游项目的 LDN 传输与 `wpa_funcs` 适配代码，启用该插件的构建产物需遵守对应开源许可，详见 [NOTICE.md](../components/passport_civ/NOTICE.md)。

---

## 2. 代码清单

### 核心仓库接线（5 处最小修改 + 1 个构建覆盖配置）

| 文件 | 变更说明 |
|---|---|
| [CMakeLists.txt](../CMakeLists.txt) | 若同时开启 `CONFIG_PASSPORT_PLUGIN_FMO` 与 `CONFIG_PASSPORT_PLUGIN_CIV_AUTOLOADER` 则触发 `FATAL_ERROR` |
| [build.sh](../build.sh) | 新增 `bash build.sh civ`：合并 `sdkconfig.defaults` + `sdkconfig.civ` 至 `build-civ/sdkconfig`，编译并执行 `merge-bin` 与 `tools/verify_firmware.py build-civ` |
| [sdkconfig.civ](../sdkconfig.civ) | `FMO=n`、`PERCH=y`、`CIV_AUTOLOADER=y`、`CIV_EMBED_ASSETS=n`、`MUSE=n`、`BT_ENABLED=n`、`MBEDTLS_SSL_IN_CONTENT_LEN=8192` 及 pokeldn Wi-Fi 参数 |
| [main/CMakeLists.txt](../main/CMakeLists.txt) | `CONFIG_PASSPORT_PLUGIN_CIV_AUTOLOADER` 时将 `passport_civ` 加入 `PASSPORT_OPTIONAL_REQUIRES` |
| [main/launcher/plugin_host.cc](../main/launcher/plugin_host.cc) | 在 `passport_plugin_host_init()` 中注册 `passport_civ_plugin_register(APP_ID_PLUGIN_BASE)` |
| [tools/test-host.sh](../tools/test-host.sh) | 接入 `passport_civ` 全部 6 项主机测试 |

### 插件目录（`components/passport_civ/`）

- 入口与构建：`include/passport_civ.h`、`Kconfig`、`CMakeLists.txt`、`NOTICE.md`
- 资产与工具：`assets/civ_tpl.civb`、`assets/civ_apply.civb`、`tools/pack_civ_assets.py`、`src/civ_assets_manifest.h`、`src/civ_chat_payload.h`
- 协议与存储：
  - `src/civ_private_wifi.h`：按官方 `espressif/esp-idf@v5.5.3` `esp_wifi_driver.h` 核对的 `struct wpa_funcs` ABI（含 v6.1 分支）
  - `src/civ_crypto.h/.c`：mbedTLS SHA-256、AES-128-ECB/CTR、HMAC-SHA256、Kinnay 密钥派生、LDN 广播解析/解密/验签及 AuthFrame 编解码
  - `src/civ_keys.h/.c`：`prod.keys` 解析、76 B `CIVK` v1 + CRC32、`civ_keys` NVS 读写/清除
  - `src/civ_blob_store.h/.c`：`CIVB`（设备端 ROM `miniz` / 主机端 `zlib`）与 raw 读取、`1050 -> 1400` base64 分片流式读取、全量完整性校验、`civ_meta` NVS `CIVD` 摘要
  - `src/civ_nhole.h/.c`：N-Hole SoftAP（`192.168.4.1` 开放热点，最多 4 客户端）、DNS `:53` sinkhole、HTTP `:80` 任天堂连通性响应
  - `src/civ_protocol.h/.c`：Ethernet/IPv4/UDP/ARP 封包、Civ7 `FireCONN`/`FireRPLY`/`NetWelcome`/`NetChat`、UDP `:9027` NAK 与日志解析
- 运行时、网页与界面：
  - `src/civ_ldn_radio.h/.cc`：射频切换、使用前强制 `civ_blob_verify_full()`（`storage_acquire(false)`）、N-Hole ↔ LDN 安装流程与退出恢复
  - `src/civ_http.h/.cc`、`civ_setup.html`：`/civ` 配置页（`GET /civ`、`GET /api/civ/status`、`POST /api/civ/keys`、`POST /api/civ/keys/clear`、`POST /api/civ/blob?kind=tpl|apply[&sha256=...]`、`POST /api/civ/verify`、`POST /api/civ/reset`），支持浏览器端自动解码上游 `blob_tpl.bin`/`blob_apply.bin`
  - `src/app_civ.cc`：240×320 LVGL 界面、唯一 17×17 像素图标、状态徽章（`VERIFY`/`N-HOLE`/`SCAN`/`ASSOC`/`AUTH`/`CHAT`/`SEND`/`ACK`/`DONE`/`ERROR`/`NO KEY`）、进度条与可滚动日志，三键交互（`CLICK=0`、`LONG=3`）
- 主机测试：`tests/test_civ_pack.py`、`tests/test_civ_keys.c`、`tests/test_civ_nhole.c`、`tests/test_civ_protocol.c`、`tests/test_civ_blob_store.c`、`tests/test_civ_crypto.c`、`tests/civ_mbedtls_config.h`

---

## 3. 已完成的验证

- `passport_civ` 全部 6 项主机测试在 `-Wall -Wextra -Werror -fsanitize=address,undefined` 下通过（使用 `mbedtls` 主机构建）。
- `test_app_registry.cc`、`check_title_glyphs.py`、`check_digit_font.py`、`test_build_scripts.py`、`test_verify_firmware.py`、`bash -n build.sh` 通过。
- `python3 tools/check_repo.py --firmware-fork` 与 `python3 components/passport_civ/tests/test_civ_pack.py`（推送前再次复核）。
- 已知基线问题：`tests/check_launcher_apps.py` 在 `feature/perch-synth` 基线上已存在失败（`ui_portrait.c` 中 `Studio theme name missing`），与本次改动无关。
- **尚未验证**：ESP-IDF v5.5.3 编译/链接、`factory` 分区容量与静态 SRAM 预算、实机刷机、`/storage` 挂载、`/civ` 网页实测与 Switch 2 联机流程。

---

## 4. 在有 ESP-IDF 环境的机器上构建与安全刷机

### 4.1 拉取分支并构建

```bash
git fetch origin
git checkout feature/civ-autoloader
# 需已安装 ESP-IDF v5.5.3（或通过 IDF_DIR=/path/to/esp-idf 指定）
bash build.sh civ
```

检查构建输出：
- `tools/verify_firmware.py build-civ` 打印 `Protected firmware layout: PASS`、`SRAM budget: PASS`、`Merged firmware: PASS`。
- 确认以下 4 个分区镜像存在：`build-civ/bootloader/bootloader.bin`、`build-civ/partition_table/partition-table.bin`、`build-civ/passport-os.bin`、`build-civ/storage.bin`（必须为 `2,097,152` B = `0x200000`）。
- 确认 `build-civ/sdkconfig` 中 `CONFIG_PASSPORT_PLUGIN_CIV_AUTOLOADER=y`、`CONFIG_PASSPORT_PLUGIN_PERCH=y`，且 `FMO`、`MUSE`、`CIV_EMBED_ASSETS` 均未启用。

### 4.2 强制备份与安全刷机（切勿整片擦除或直接写合并镜像！）

> **严重警告**：因为 `storage.bin` 位于 `0x420000`，`merge-bin` 生成的 `FoloToy-AI-Passport-full.bin` 会在 `0x410000..0x414000` 填入 `0xFF`。**直接将完整镜像写入 `0x0` 会抹掉受保护的出厂 `cardid`！** 请务必按独立偏移分区域写入，且刷机前先整片备份 8 MiB Flash。

```bash
PORT=/dev/cu.usbmodem101   # Windows 改为 COMx，Linux 改为 /dev/ttyACM0
mkdir -p output/civ-flash-backup

# 1. 确认芯片与 8 MiB Flash
esptool --chip esp32c3 -p "$PORT" flash-id

# 2. 强制全片备份 8 MiB（保存好，不提交到 Git）
esptool --chip esp32c3 -p "$PORT" -b 460800 read-flash 0x0 0x800000 output/civ-flash-backup/before-civ-8mb.bin

# 3. 仅写入 4 个分区（保留 nvs 0x9000、phy_init 0xF000、cardid 0x410000、recovery 0x700000）
#    使用 --after no-reset 以便在首次启动改写 NVS 前先回读核对
esptool --chip esp32c3 -p "$PORT" -b 460800 --before default-reset --after no-reset \
  write-flash --flash-mode dio --flash-freq 80m --flash-size 8MB \
  0x0      build-civ/bootloader/bootloader.bin \
  0x8000   build-civ/partition_table/partition-table.bin \
  0x10000  build-civ/passport-os.bin \
  0x420000 build-civ/storage.bin

# 4. 启动前核对受保护分区未变（逐字节对比 before-civ-8mb.bin）
esptool --chip esp32c3 -p "$PORT" -b 460800 --before no-reset --after no-reset read-flash 0x9000   0x7000   output/civ-flash-backup/check-nvs-phy.bin
esptool --chip esp32c3 -p "$PORT" -b 460800 --before no-reset --after no-reset read-flash 0x410000 0x4000   output/civ-flash-backup/check-cardid.bin
esptool --chip esp32c3 -p "$PORT" -b 460800 --before no-reset --after no-reset read-flash 0x700000 0x100000 output/civ-flash-backup/check-recovery.bin
# 用 python 对比三段与 before-civ-8mb.bin 对应偏移逐字节一致后，再重启启动：
esptool --chip esp32c3 -p "$PORT" --after hard-reset chip-id
```

（若想彻底清空旧 Wi-Fi/设置再重配网，只需额外对 `0x9000` 长度 `0x7000` 执行 `erase-region`，仍绝对不要触碰 `0x410000` 与 `0x700000`。）

### 4.3 实机验证清单

1. **冷启动日志**：确认 `Loaded app from partition at offset 0x10000`、系统启动完成，且 `/storage` SPIFFS 挂载成功、**未出现** `SPIFFS mount failed ... formatting`。
2. **基线诊断**：串口发送 `v`，确认 `heap_ok=1`、`failures=0`，记录 `free_heap`、`largest`、`minimum`、`input_free`、`serial_free`。
3. **`/civ` 网页与资产校验**：连接设备同一局域网（或长按下键进上传模式），访问：
   - `GET http://<device-ip>/civ` -> HTTP 200 HTML
   - `GET http://<device-ip>/api/civ/status` -> 确认 `tpl` 与 `apply` 来源及期望值
   - `POST http://<device-ip>/api/civ/verify` -> 确认预刷入的 `/storage/civ_tpl.bin` 与 `/storage/civ_apply.bin` 均通过全量 SHA-256 + CRC32 + magic/标记校验
4. **插件交互**：
   - 从抽屉进入 `Civ7载入`，确认 `WifiManager` 停止、`wpa_cb` 与出厂 MAC 备份、`N-Hole` 热点拉起（`192.168.4.1`，DNS `:53`，HTTP `:80`）。
   - 未上传 `prod.keys` 时按确认触发，确认提示 `NO KEY` 且不崩溃。
   - 长按确认退出，确认 `N-Hole` 关闭、`wpa_cb`/出厂 MAC 恢复、`WifiManager` 重启，串口 `v` 仍为 `heap_ok=1`、`failures=0` 且无明显堆泄漏。
   - 切换进入 `Perch`（自然声景）再回首页，复核 `v`。
5. **Switch 2 联机**：通过 `/civ` 上传本人 `prod.keys` 后再进行真实 LDN 联机与安装测试。

---

## 5. 后续编译/调优时重点关注的 4 个点

1. **`CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM=16` 运行时堆开销**：`esp_wifi_init()` 静态 RX 缓冲约占 ~25.6 KiB 运行时堆；若实机 `v` 显示运行堆偏紧（例如 `< 40 KiB`），优先评估将 `sdkconfig.civ` 中 `STATIC_RX_BUFFER_NUM` 下调（如 `16 -> 8/10`）及微调 `DYNAMIC_RX/TX_BUFFER_NUM`。
2. **`rom/miniz.h` 编译/链接**：核对 `src/civ_blob_store.c` 调用的 `tinfl_decompress_mem_to_mem` 在 ESP-IDF v5.5.3 ESP32-C3 ROM 头文件下可正常编译与链接。
3. **`struct wpa_funcs` ABI 复核**：虽然已对照官方 `espressif/esp-idf@v5.5.3` `esp_wifi_driver.h` 填写，仍建议在目标机上用本机 IDF 头文件再比对一次槽位与函数签名。
4. **`factory` 容量与 `Perch` 共存**：若启用 `Perch` + `Civ7载入` 后 `passport-os.bin` 逼近或超过 `4,194,304 B`，先检查 map 文件中的大符号，必要时再决定是否进一步裁剪非必须资源。
