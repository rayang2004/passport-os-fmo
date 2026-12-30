#!/usr/bin/env python3
import pathlib
import subprocess
import sys
import tempfile

root = pathlib.Path(__file__).resolve().parents[1]
packer = root / "tools" / "pack_perch_res.py"
assets = root / "assets"

with tempfile.TemporaryDirectory() as tmp:
    out = pathlib.Path(tmp) / "perch_res.bin"
    subprocess.run(
        [sys.executable, str(packer), "--assets-dir", str(assets), "--output", str(out)],
        check=True,
    )
    subprocess.run(
        [sys.executable, str(packer), "--assets-dir", str(assets), "--output", str(out), "--verify"],
        check=True,
    )
    size = out.stat().st_size
    assert size <= 0xE0000, f"perch_res.bin too large: {size}"
    print(f"test_perch_res: PASS ({size} / {0xE0000} bytes)")
