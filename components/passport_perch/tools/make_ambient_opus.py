#!/usr/bin/env python3
"""Convert any nature/ambient audio file into a seamless 24 kHz mono Opus loop (.pamb)
optimized for AI-Passport's ESP32-C3 + ES8311 mono speaker.

.pamb binary format (little-endian):
  0..3  : magic "PAMB"
  4..5  : uint16 sample_rate (24000)
  6..7  : uint16 frame_samples (480 == 20 ms @ 24 kHz)
  8..11 : uint32 frame_count
  12..  : repeated [uint16 frame_len][uint8 frame_bytes[frame_len]]

Usage:
  python3 make_ambient_opus.py input.mp3 output.pamb --duration 22 --crossfade 3 --bitrate 24k
"""

from __future__ import annotations

import argparse
import math
import struct
import subprocess
import tempfile
import wave
from pathlib import Path


def read_ogg_opus_packets(ogg_bytes: bytes) -> list[bytes]:
    """Extract raw Opus audio packets from an Ogg Opus stream (skipping OpusHead/OpusTags)."""
    packets: list[bytes] = []
    cur = bytearray()
    pos = 0
    n = len(ogg_bytes)
    while pos + 27 <= n:
        if ogg_bytes[pos : pos + 4] != b"OggS":
            raise ValueError(f"Invalid OggS magic at offset {pos}")
        n_segs = ogg_bytes[pos + 26]
        seg_table = ogg_bytes[pos + 27 : pos + 27 + n_segs]
        data_pos = pos + 27 + n_segs
        for seg_len in seg_table:
            cur.extend(ogg_bytes[data_pos : data_pos + seg_len])
            data_pos += seg_len
            if seg_len < 255:
                pkt = bytes(cur)
                cur.clear()
                if pkt and not pkt.startswith(b"OpusHead") and not pkt.startswith(b"OpusTags"):
                    packets.append(pkt)
        pos = data_pos
    return packets


def equal_power_crossfade_loop(samples: list[int], sr: int, loop_sec: float, fade_sec: float) -> list[int]:
    """Produce a seamless loop of length loop_sec by equal-power crossfading tail into head."""
    loop_n = int(round(loop_sec * sr))
    fade_n = int(round(fade_sec * sr))
    if len(samples) < loop_n + fade_n:
        # If source is shorter than loop + fade, shrink loop_n to fit cleanly
        fade_n = min(fade_n, len(samples) // 5)
        loop_n = len(samples) - fade_n
    if loop_n < sr or fade_n < 1:
        raise ValueError(f"Input audio too short ({len(samples)/sr:.2f}s) for seamless loop")

    # Skip first 1.0s if plenty of audio available to avoid recording start clicks
    start = sr if len(samples) >= loop_n + fade_n + sr else 0
    out = list(samples[start : start + loop_n])
    tail = samples[start + loop_n : start + loop_n + fade_n]

    for i in range(fade_n):
        t = i / float(fade_n)
        w_head = math.sin(0.5 * math.pi * t)   # 0 -> 1
        w_tail = math.cos(0.5 * math.pi * t)   # 1 -> 0
        v = int(round(out[i] * w_head + tail[i] * w_tail))
        out[i] = max(-32768, min(32767, v))
    return out


def find_ffmpeg(explicit: str | None) -> str:
    if explicit:
        return explicit
    try:
        import imageio_ffmpeg  # type: ignore
        return imageio_ffmpeg.get_ffmpeg_exe()
    except Exception:
        return "ffmpeg"


def convert_to_pamb(
    in_path: Path,
    out_path: Path,
    sr: int = 24000,
    duration: float = 22.0,
    crossfade: float = 3.0,
    bitrate: str = "24k",
    hpf_hz: int = 180,
    lpf_hz: int = 8500,
    ffmpeg_bin: str | None = None,
) -> None:
    ff = find_ffmpeg(ffmpeg_bin)
    with tempfile.TemporaryDirectory(prefix="pamb_") as tmp:
        tmp_dir = Path(tmp)
        raw_wav = tmp_dir / "filtered.wav"
        loop_wav = tmp_dir / "loop.wav"
        opus_ogg = tmp_dir / "loop.ogg"

        # 1. Decode to 24 kHz mono PCM with small-speaker EQ & gentle loudness normalization
        af = (
            f"highpass=f={hpf_hz}:poles=2,"
            f"lowpass=f={lpf_hz}:poles=2,"
            f"loudnorm=I=-18:TP=-2.0:LRA=9"
        )
        subprocess.run(
            [
                ff, "-y", "-hide_banner", "-loglevel", "error",
                "-i", str(in_path),
                "-ac", "1", "-ar", str(sr),
                "-af", af,
                "-c:a", "pcm_s16le",
                str(raw_wav),
            ],
            check=True,
        )

        # 2. Equal-power crossfade seamless loop
        with wave.open(str(raw_wav), "rb") as wf:
            assert wf.getnchannels() == 1 and wf.getsampwidth() == 2 and wf.getframerate() == sr
            pcm_bytes = wf.readframes(wf.getnframes())
        samples = list(struct.unpack(f"<{len(pcm_bytes)//2}h", pcm_bytes))
        looped = equal_power_crossfade_loop(samples, sr, duration, crossfade)
        # Trim to exact multiple of 20 ms (480 samples @ 24 kHz)
        frame_samples = sr // 50
        n_frames = len(looped) // frame_samples
        looped = looped[: n_frames * frame_samples]

        # Encode TWO copies back-to-back and slice [K .. K + n_frames - 1] from the
        # warm middle so libopus pre-skip silence at frame 0 and trailing flush padding
        # at EOF are completely eliminated -> 0.0 ms seamless wraparound!
        warmup_frames = min(25, n_frames // 4)  # 0.5s encoder warmup
        doubled = looped + looped

        with wave.open(str(loop_wav), "wb") as wf:
            wf.setnchannels(1)
            wf.setsampwidth(2)
            wf.setframerate(sr)
            wf.writeframes(struct.pack(f"<{len(doubled)}h", *doubled))

        # 3. Encode to 20 ms Ogg Opus frames via libopus
        subprocess.run(
            [
                ff, "-y", "-hide_banner", "-loglevel", "error",
                "-i", str(loop_wav),
                "-c:a", "libopus",
                "-b:a", bitrate,
                "-vbr", "on",
                "-frame_duration", "20",
                "-application", "audio",
                str(opus_ogg),
            ],
            check=True,
        )

        # 4. Pack exact warm loop slice into .pamb
        all_packets = read_ogg_opus_packets(opus_ogg.read_bytes())
        if len(all_packets) < warmup_frames + n_frames:
            raise RuntimeError(f"Too few Opus packets: {len(all_packets)} < {warmup_frames + n_frames}")
        packets = all_packets[warmup_frames : warmup_frames + n_frames]

        out = bytearray()
        out.extend(b"PAMB")
        out.extend(struct.pack("<HHI", sr, frame_samples, len(packets)))
        for pkt in packets:
            if len(pkt) > 1024:
                raise ValueError(f"Opus frame too large: {len(pkt)} B")
            out.extend(struct.pack("<H", len(pkt)))
            out.extend(pkt)

        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_bytes(bytes(out))
        print(
            f"Built {out_path.name}: {len(packets)} frames ({len(packets)*0.02:.2f}s @ {sr} Hz), "
            f"{len(out)/1024:.1f} KB ({len(out)*8/(len(packets)*0.02)/1000:.1f} kbps)"
        )


def main() -> None:
    ap = argparse.ArgumentParser(description="Build seamless 24 kHz mono Opus ambient bed (.pamb)")
    ap.add_argument("input", type=Path)
    ap.add_argument("output", type=Path)
    ap.add_argument("--duration", type=float, default=22.0)
    ap.add_argument("--crossfade", type=float, default=3.0)
    ap.add_argument("--bitrate", default="24k")
    args = ap.parse_args()
    convert_to_pamb(args.input, args.output, duration=args.duration, crossfade=args.crossfade, bitrate=args.bitrate)


if __name__ == "__main__":
    main()
