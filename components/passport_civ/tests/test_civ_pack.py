#!/usr/bin/env python3
"""Verify packed CIVB assets, setup HTML JS syntax, and absence of real prod.keys."""
from __future__ import annotations

import importlib.util
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

CIV_ROOT = Path(__file__).resolve().parents[1]
REPO_ROOT = CIV_ROOT.parents[1]

spec = importlib.util.spec_from_file_location(
    "pack_civ_assets", CIV_ROOT / "tools" / "pack_civ_assets.py"
)
packer = importlib.util.module_from_spec(spec)
spec.loader.exec_module(packer)


def test_assets() -> None:
    for name in ("civ_tpl.civb", "civ_apply.civb"):
        path = CIV_ROOT / "assets" / name
        assert path.is_file(), f"missing asset {path}"
        data = path.read_bytes()
        raw_size, packed_size, block_size = packer.verify_container(data)
        assert raw_size > 0 and packed_size > 0
        assert block_size == packer.DEFAULT_BLOCK_RAW_SIZE
        assert block_size <= 26624, "CIVB block must fit audio_workspace::kAuxBytes"
    manifest_path = CIV_ROOT / "src" / "civ_assets_manifest.h"
    expected_manifest = packer.render_manifest_header(
        CIV_ROOT / "assets" / "civ_tpl.civb",
        CIV_ROOT / "assets" / "civ_apply.civb",
    )
    assert manifest_path.read_text(encoding="utf-8") == expected_manifest, "manifest out of sync"
    print("pack_civ_assets verify + manifest (civ_tpl.civb, civ_apply.civb): PASS")


def test_chat_payload_header() -> None:
    hdr = (CIV_ROOT / "src" / "civ_chat_payload.h").read_text(encoding="utf-8")
    m = re.search(r"#define\s+CHAT_LINE_COUNT\s+(\d+)", hdr)
    assert m, "CHAT_LINE_COUNT missing"
    count = int(m.group(1))
    assert count >= 10, f"unexpectedly small CHAT_LINE_COUNT={count}"
    print(f"civ_chat_payload.h ({count} lines): PASS")


def test_setup_html_js_syntax() -> None:
    html = (CIV_ROOT / "civ_setup.html").read_text(encoding="utf-8")
    m = re.search(r"<script>([\s\S]*?)</script>", html)
    assert m, "inline script missing in civ_setup.html"
    node = shutil.which("node")
    if node:
        with tempfile.NamedTemporaryFile("w", suffix=".js", encoding="utf-8", delete=False) as tf:
            tf.write(m.group(1))
            js_path = Path(tf.name)
        try:
            subprocess.run([node, "--check", str(js_path)], check=True)
        finally:
            js_path.unlink(missing_ok=True)
    print("civ_setup.html JS syntax: PASS")


def test_no_prod_keys_committed() -> None:
    for p in CIV_ROOT.rglob("*"):
        assert "prod.keys" not in p.name.lower(), f"prod.keys must not exist: {p}"
        assert p.name != "keys.bin", f"keys.bin must not exist: {p}"
    # Check font glyphs for plugin display name in ui_font_20.c
    app_cc = (CIV_ROOT / "src" / "app_civ.cc").read_text(encoding="utf-8")
    nm = re.search(r'\.name\s*=\s*"([^"]+)"', app_cc)
    assert nm, "plugin .name missing"
    glyphs20 = {
        chr(int(c, 16))
        for c in re.findall(r"/\* U\+([0-9A-Fa-f]{4,6})", (REPO_ROOT / "main/fonts/ui_font_20.c").read_text(encoding="utf-8"))
    }
    missing = set(nm.group(1)) - glyphs20
    assert not missing, f"plugin name {nm.group(1)!r} missing 20px glyphs: {sorted(missing)}"
    print(f"No prod.keys + 20px plugin title ({nm.group(1)}): PASS")


def test_unique_icon() -> None:
    app_cc = (CIV_ROOT / "src" / "app_civ.cc").read_text(encoding="utf-8")
    block = app_cc.split("kCivIconRows[PASSPORT_PLUGIN_ICON_ROWS] = {", 1)[1].split("};", 1)[0]
    civ_rows = tuple(re.findall(r'"([^"]*)"', block))
    assert len(civ_rows) == 17
    assert all(len(r) == 17 and set(r) <= {".", "#"} for r in civ_rows)
    assert any("#" in r for r in civ_rows)
    launcher = (REPO_ROOT / "main/launcher/launcher.cc").read_text(encoding="utf-8")
    gblock = launcher.split("kIconGlyphs[] = {", 1)[1].split("};", 1)[0]
    for m in re.finditer(r"\{(APP_ID_\w+)\s*,\s*\{([\s\S]*?)\}\}", gblock):
        other = tuple(re.findall(r'"([^"]*)"', m.group(2)))
        assert other != civ_rows, f"icon collides with {m.group(1)}"
    print("Unique 17x17 plugin icon: PASS")


def test_mutual_exclusion_config() -> None:
    kconfig = (CIV_ROOT / "Kconfig").read_text(encoding="utf-8")
    assert "depends on !PASSPORT_PLUGIN_FMO" in kconfig
    assert "config PASSPORT_CIV_EMBED_ASSETS" in kconfig
    civ_cfg = (REPO_ROOT / "sdkconfig.civ").read_text(encoding="utf-8")
    assert "CONFIG_PASSPORT_PLUGIN_FMO=n" in civ_cfg
    assert "CONFIG_PASSPORT_PLUGIN_PERCH=y" in civ_cfg
    assert "CONFIG_PASSPORT_PLUGIN_CIV_AUTOLOADER=y" in civ_cfg
    assert "CONFIG_PASSPORT_CIV_EMBED_ASSETS=n" in civ_cfg
    assert "CONFIG_ESP_WIFI_ENABLE_WPA3_SAE=n" in civ_cfg
    assert "CONFIG_ESP_WIFI_AMPDU_TX_ENABLED=n" in civ_cfg
    assert "CONFIG_ESP_WIFI_AMPDU_RX_ENABLED=n" in civ_cfg
    cm = (REPO_ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    assert "CONFIG_PASSPORT_PLUGIN_FMO AND CONFIG_PASSPORT_PLUGIN_CIV_AUTOLOADER" in cm
    civ_cm = (CIV_ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    assert "spiffs_create_partition_image(storage" in civ_cm
    print("FMO mutual exclusion + Perch coexist + SPIFFS staging + pokeldn config: PASS")


if __name__ == "__main__":
    test_assets()
    test_chat_payload_header()
    test_setup_html_js_syntax()
    test_no_prod_keys_committed()
    test_unique_icon()
    test_mutual_exclusion_config()
    print("test_civ_pack: PASS")
