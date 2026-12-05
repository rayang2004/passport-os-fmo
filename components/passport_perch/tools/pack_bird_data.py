#!/usr/bin/env python3
"""Pack esp32-perch bird_data.h + bird_names_zh.h into compact C rodata.

Usage:
    python3 pack_bird_data.py <esp32-perch/include dir> <output perch_bird_data.c>
"""

from __future__ import annotations

import re
import sys
from pathlib import Path


def clamp(v: int, lo: int, hi: int) -> int:
    return lo if v < lo else (hi if v > hi else v)


def c_escape(s: str) -> str:
    out = []
    for b in s.encode("utf-8"):
        if b == 0x5C:
            out.append("\\\\")
        elif b == 0x22:
            out.append('\\"')
        elif 0x20 <= b <= 0x7E:
            out.append(chr(b))
        else:
            out.append(f"\\x{b:02x}")
    return "".join(out)


def parse_bird_data(include_dir: Path):
    bd = (include_dir / "bird_data.h").read_text(encoding="utf-8")
    zh = (include_dir / "bird_names_zh.h").read_text(encoding="utf-8")

    zh_names = re.findall(r'^\s*"([^"]*)",\s*$', zh, re.M)

    # Parse contour arrays: static const ContourPoint cont_<id>[] = {{t, hz}, ...};
    contours_by_name: dict[str, list[tuple[float, float]]] = {}
    for name, body in re.findall(
        r"static const ContourPoint\s+(cont_\w+)\[\]\s*=\s*\{(.*?)\};", bd
    ):
        pts = [
            (float(t), float(hz))
            for t, hz in re.findall(r"\{([0-9.\-]+)f,\s*([0-9.\-]+)f\}", body)
        ]
        contours_by_name[name] = pts

    # Parse syllable arrays: static const SyllableData syl_<id>[] = { ... };
    syls_by_name: dict[str, list[tuple]] = {}
    for name, body in re.findall(
        r"static const SyllableData\s+(syl_\w+)\[\]\s*=\s*\{(.*?)\};", bd, re.S
    ):
        rows = re.findall(
            r"\{([0-9.]+)f,\s*([0-9.]+)f,\s*(\d+),\s*(\d+),\s*(\d+),\s*"
            r"([0-9.]+)f,\s*([0-9.]+)f,\s*([0-9.]+)f,\s*([0-9.]+)f,\s*"
            r"([0-9.]+)f,\s*([0-9.]+)f,\s*(\d+),\s*(cont_\w+)\}",
            body,
        )
        syls_by_name[name] = rows

    # Parse seq arrays and gaps arrays
    seqs_by_name: dict[str, list[int]] = {}
    for name, body in re.findall(
        r"static const uint8_t\s+(seq_\w+)\[\]\s*=\s*\{(.*?)\};", bd
    ):
        seqs_by_name[name] = [int(x.strip()) for x in body.split(",") if x.strip()]

    gaps_by_name: dict[str, list[float]] = {}
    for name, body in re.findall(
        r"static const float\s+(gaps_\w+)\[\]\s*=\s*\{(.*?)\};", bd
    ):
        gaps_by_name[name] = [float(x) for x in re.findall(r"([0-9.\-]+)f", body)]

    # Parse SongData arrays
    songs_by_name: dict[str, list[tuple[int, str, str]]] = {}
    for name, body in re.findall(
        r"static const SongData\s+(songs_\w+)\[\]\s*=\s*\{(.*?)\};", bd, re.S
    ):
        rows = re.findall(r"\{(\d+),\s*(seq_\w+),\s*(gaps_\w+|nullptr|0)\}", body)
        songs_by_name[name] = [(int(n), s, g) for n, s, g in rows]

    # Parse SPECIES[]
    species_m = re.search(
        r"static const SpeciesData\s+SPECIES\[\]\s*=\s*\{(.*?)\};", bd, re.S
    )
    if not species_m:
        raise RuntimeError("SPECIES[] not found in bird_data.h")
    species_rows = re.findall(
        r'\{"([^"]+)",\s*(\d+),\s*(syl_\w+),\s*(\d+),\s*(songs_\w+)\}',
        species_m.group(1),
    )

    if len(species_rows) != len(zh_names):
        raise RuntimeError(
            f"Species count mismatch: bird_data={len(species_rows)} vs zh={len(zh_names)}"
        )

    return contours_by_name, syls_by_name, seqs_by_name, gaps_by_name, songs_by_name, species_rows, zh_names


def main() -> None:
    if len(sys.argv) != 3:
        print(f"Usage: {sys.argv[0]} <esp32-perch/include> <output.c>", file=sys.stderr)
        sys.exit(2)

    include_dir = Path(sys.argv[1])
    out_path = Path(sys.argv[2])

    (
        contours_by_name,
        syls_by_name,
        seqs_by_name,
        gaps_by_name,
        songs_by_name,
        species_rows,
        zh_names,
    ) = parse_bird_data(include_dir)

    flat_contours: list[tuple[int, int]] = []
    flat_syllables: list[tuple[int, ...]] = []
    flat_notes: list[tuple[int, int]] = []
    flat_songs: list[tuple[int, int]] = []
    flat_species: list[tuple[int, int, int, int, int, int]] = []

    zh_pool = bytearray()
    en_pool = bytearray()

    for idx, (en_name, n_syl_s, syl_arr, n_song_s, song_arr) in enumerate(species_rows):
        zh_name = zh_names[idx]
        zh_off = len(zh_pool)
        zh_pool.extend(zh_name.encode("utf-8"))
        zh_pool.append(0)

        en_off = len(en_pool)
        en_pool.extend(en_name.encode("utf-8"))
        en_pool.append(0)

        syl_off = len(flat_syllables)
        syl_list = syls_by_name[syl_arr]
        assert len(syl_list) == int(n_syl_s)
        for row in syl_list:
            (
                dur_s,
                level_s,
                timbre_s,
                hold_s,
                two_s,
                attack_s,
                harm_s,
                am_s,
                am_dep_s,
                vib_r_s,
                vib_d_s,
                n_cont_s,
                cont_name,
            ) = row
            pts = contours_by_name[cont_name]
            assert len(pts) == int(n_cont_s)
            assert 1 <= len(pts) <= 15
            cont_off = len(flat_contours)
            for t, hz in pts:
                t_q8 = clamp(round(t * 255.0), 0, 255)
                hz_i = clamp(round(hz), 0, 65535)
                flat_contours.append((hz_i, t_q8))

            dur_ms = clamp(round(float(dur_s) * 1000.0), 20, 65535)
            level_q7 = clamp(round(float(level_s) * 128.0), 0, 255)
            flags = (
                (int(timbre_s) & 0x03)
                | ((1 if int(hold_s) else 0) << 2)
                | ((1 if int(two_s) else 0) << 3)
                | ((len(pts) & 0x0F) << 4)
            )
            attack_ms = clamp(round(float(attack_s) * 1000.0), 0, 255)
            harm_q8 = clamp(round(float(harm_s) * 255.0), 0, 255)
            am_hz = clamp(round(float(am_s)), 0, 255)
            am_dep_q8 = clamp(round(float(am_dep_s) * 255.0), 0, 255)
            vib_r_q2 = clamp(round(float(vib_r_s) * 4.0), 0, 255)
            vib_d_q8 = clamp(round(float(vib_d_s) * 255.0), 0, 255)
            flat_syllables.append(
                (
                    cont_off,
                    dur_ms,
                    level_q7,
                    flags,
                    attack_ms,
                    harm_q8,
                    am_hz,
                    am_dep_q8,
                    vib_r_q2,
                    vib_d_q8,
                )
            )

        song_off = len(flat_songs)
        song_list = songs_by_name[song_arr]
        assert len(song_list) == int(n_song_s)
        for n_notes, seq_name, gaps_name in song_list:
            seq = seqs_by_name[seq_name]
            gaps = gaps_by_name.get(gaps_name, []) if gaps_name not in ("nullptr", "0") else []
            assert len(seq) == n_notes
            note_off = len(flat_notes)
            for ni, s_idx in enumerate(seq):
                g_sec = gaps[ni] if ni < len(gaps) else 0.0
                gap_4ms = clamp(round(g_sec * 250.0), 0, 255)
                flat_notes.append((s_idx, gap_4ms))
            flat_songs.append((note_off, n_notes))

        flat_species.append((syl_off, song_off, zh_off, en_off, len(syl_list), len(song_list)))

    # Validate 16-bit index bounds
    assert len(flat_contours) < 65536, f"contours overflow: {len(flat_contours)}"
    assert len(flat_syllables) < 65536, f"syllables overflow: {len(flat_syllables)}"
    assert len(flat_notes) < 65536, f"notes overflow: {len(flat_notes)}"
    assert len(flat_songs) < 65536, f"songs overflow: {len(flat_songs)}"
    assert len(zh_pool) < 65536, f"zh_pool overflow: {len(zh_pool)}"
    assert len(en_pool) < 65536, f"en_pool overflow: {len(en_pool)}"

    lines: list[str] = []
    lines.append("// Auto-generated by components/passport_perch/tools/pack_bird_data.py — do not edit.")
    lines.append("// Source: emwstudio/esp32-perch (Lyrebird inventory, CC BY-NC-SA 4.0;")
    lines.append("// IOC World Bird List multilingual names, CC BY 3.0 / CC BY 4.0).")
    lines.append('#include "perch_bird_data.h"')
    lines.append("")

    # Contours
    lines.append(f"const uint32_t g_perch_contour_count = {len(flat_contours)}u;")
    lines.append("const perch_contour_pt_t g_perch_contours[] = {")
    for i in range(0, len(flat_contours), 8):
        chunk = ", ".join(f"{{{hz},{t}}}" for hz, t in flat_contours[i : i + 8])
        lines.append(f"    {chunk},")
    lines.append("};")
    lines.append("")

    # Syllables
    lines.append(f"const uint32_t g_perch_syllable_count = {len(flat_syllables)}u;")
    lines.append("const perch_syllable_t g_perch_syllables[] = {")
    for s in flat_syllables:
        lines.append(
            f"    {{{s[0]},{s[1]},{s[2]},{s[3]},{s[4]},{s[5]},{s[6]},{s[7]},{s[8]},{s[9]}}},"
        )
    lines.append("};")
    lines.append("")

    # Song notes
    lines.append(f"const uint32_t g_perch_song_note_count = {len(flat_notes)}u;")
    lines.append("const perch_song_note_t g_perch_song_notes[] = {")
    for i in range(0, len(flat_notes), 12):
        chunk = ", ".join(f"{{{s},{g}}}" for s, g in flat_notes[i : i + 12])
        lines.append(f"    {chunk},")
    lines.append("};")
    lines.append("")

    # Songs
    lines.append(f"const uint32_t g_perch_song_count = {len(flat_songs)}u;")
    lines.append("const perch_song_t g_perch_songs[] = {")
    for i in range(0, len(flat_songs), 8):
        chunk = ", ".join(f"{{{o},{n},0}}" for o, n in flat_songs[i : i + 8])
        lines.append(f"    {chunk},")
    lines.append("};")
    lines.append("")

    # Species
    lines.append("const perch_species_t g_perch_species[PERCH_SPECIES_COUNT] = {")
    for sp in flat_species:
        lines.append(f"    {{{sp[0]},{sp[1]},{sp[2]},{sp[3]},{sp[4]},{sp[5]},0}},")
    lines.append("};")
    lines.append("")

    # String pools as byte arrays (clean, compiler-independent UTF-8 with embedded NULs)
    def emit_char_pool(sym: str, data: bytearray) -> None:
        lines.append(f"const char {sym}[{len(data)}] = {{")
        for i in range(0, len(data), 16):
            chunk = ",".join(f"0x{b:02x}" for b in data[i : i + 16])
            lines.append(f"    {chunk},")
        lines.append("};")
        lines.append("")

    emit_char_pool("g_perch_names_zh", zh_pool)
    emit_char_pool("g_perch_names_en", en_pool)

    out_path.write_text("\n".join(lines) + "\n", encoding="utf-8")

    total_bytes = (
        len(flat_contours) * 3
        + len(flat_syllables) * 12
        + len(flat_notes) * 2
        + len(flat_songs) * 4
        + len(flat_species) * 12
        + len(zh_pool)
        + len(en_pool)
    )
    print(
        f"Packed {len(flat_species)} species: "
        f"contours={len(flat_contours)} ({len(flat_contours)*3/1024:.1f} KB), "
        f"syllables={len(flat_syllables)} ({len(flat_syllables)*12/1024:.1f} KB), "
        f"notes={len(flat_notes)} ({len(flat_notes)*2/1024:.1f} KB), "
        f"songs={len(flat_songs)} ({len(flat_songs)*4/1024:.1f} KB), "
        f"species={len(flat_species)*12/1024:.1f} KB, "
        f"zh={len(zh_pool)/1024:.1f} KB, en={len(en_pool)/1024:.1f} KB "
        f"-> TOTAL {total_bytes/1024:.1f} KB"
    )


if __name__ == "__main__":
    main()
