#!/usr/bin/env python3
"""Generate and optionally serve reproducible controlled test audio for V1-NCT-PLAYBACK-01.

Generates three clearly distinguishable synthetic files (each >= 60s, moderate volume):
  - test-mp3-320.mp3:        MP3 CBR 320 kbps, 44100 Hz, stereo
  - test-mp3-128.mp3:        MP3 CBR 128 kbps, 44100 Hz, stereo (for fake-320 rejection tests)
  - test-flac-44100-16.flac: FLAC lossless, 44100 Hz, stereo, 16-bit

Serves ONLY --out-dir (never the repository directory). Defaults to 127.0.0.1.
"""
import argparse
import functools
import http.server
import json
import os
import pathlib
import shutil
import signal
import subprocess
import sys
import time

MP3_NAME = "test-mp3-320.mp3"
MP3_128_NAME = "test-mp3-128.mp3"
FLAC_NAME = "test-flac-44100-16.flac"


def find_tool(name, override=None):
    if override:
        if os.path.isfile(override):
            return override
        raise FileNotFoundError(f"Tool not found: {override}")
    found = shutil.which(name)
    if found:
        return found
    for candidate in (
        rf"C:\Users\Admin\AppData\Local\Programs\Stremio\{name}.exe",
        rf"C:\Program Files\Krita (x64)\bin\{name}.exe",
    ):
        if os.path.isfile(candidate):
            return candidate
    raise FileNotFoundError(f"Could not locate {name}; pass --{name} <path>")


def probe(ffprobe, path):
    r = subprocess.run(
        [
            ffprobe, "-v", "error", "-print_format", "json",
            "-show_format", "-show_streams", str(path),
        ],
        capture_output=True, text=True, check=True,
    )
    info = json.loads(r.stdout)
    stream = next(s for s in info["streams"] if s.get("codec_type") == "audio")
    fmt = info["format"]
    return {
        "file": path.name,
        "size_bytes": int(fmt["size"]),
        "duration_s": float(fmt["duration"]),
        "format_bit_rate": int(fmt.get("bit_rate", 0)),
        "codec": stream["codec_name"],
        "sample_rate": int(stream["sample_rate"]),
        "channels": int(stream["channels"]),
        "sample_fmt": stream.get("sample_fmt", ""),
        "bits_per_raw_sample": stream.get("bits_per_raw_sample", ""),
        "stream_bit_rate": int(stream.get("bit_rate", 0)),
    }


def generate_media(ffmpeg, ffprobe, out_dir, duration=68):
    out_dir = pathlib.Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    mp3_path = out_dir / MP3_NAME
    mp3_128_path = out_dir / MP3_128_NAME
    flac_path = out_dir / FLAC_NAME

    # Track 1 (MP3 320 CBR): warm A4/C#5 dual-tone chime pulsing gently at moderate volume (-14 dBFS peak ~0.2).
    mp3_expr = (
        "0.11*sin(2*PI*(440+4*sin(2*PI*0.5*t))*t)"
        "+0.09*sin(2*PI*(554.37+3*cos(2*PI*0.25*t))*t)"
        "*(0.65+0.35*sin(2*PI*1.0*t))"
    )
    mp3_expr_r = (
        "0.11*sin(2*PI*(440+4*sin(2*PI*0.5*t))*t)"
        "+0.09*sin(2*PI*(659.25+3*cos(2*PI*0.25*t))*t)"
        "*(0.65+0.35*cos(2*PI*1.0*t))"
    )
    subprocess.run(
        [
            ffmpeg, "-y", "-v", "error",
            "-f", "lavfi", "-i",
            f"aevalsrc='{mp3_expr}|{mp3_expr_r}':s=44100:d={duration}",
            "-c:a", "libmp3lame", "-b:a", "320k", "-minrate", "320k", "-maxrate", "320k", "-bufsize", "320k",
            "-compression_level", "0", "-id3v2_version", "3",
            "-metadata", "title=NCT Test MP3 320",
            "-metadata", "artist=Sonix Test Fixture",
            "-metadata", "album=Test Playback",
            "-metadata", "track=1/2",
            str(mp3_path),
        ],
        check=True,
    )

    # Synthetic MP3 128 CBR fixture for verifying decoder-measured fake-320 rejection.
    mp3_128_expr_l = "0.10*sin(2*PI*392.00*t)+0.08*sin(2*PI*493.88*t)"
    mp3_128_expr_r = "0.10*sin(2*PI*392.00*t)+0.08*sin(2*PI*587.33*t)"
    subprocess.run(
        [
            ffmpeg, "-y", "-v", "error",
            "-f", "lavfi", "-i",
            f"aevalsrc='{mp3_128_expr_l}|{mp3_128_expr_r}':s=44100:d={duration}",
            "-c:a", "libmp3lame", "-b:a", "128k", "-minrate", "128k", "-maxrate", "128k", "-bufsize", "128k",
            "-compression_level", "0", "-id3v2_version", "3",
            "-metadata", "title=NCT Test MP3 128",
            "-metadata", "artist=Sonix Test Fixture",
            "-metadata", "album=Test Fixture",
            str(mp3_128_path),
        ],
        check=True,
    )

    # Track 2 (FLAC 44.1 kHz / 16-bit): distinct lower D4/F#4 chord + subtle shaped pink-like noise texture
    # so FLAC compresses realistically (> 2 MiB for 68s, well above 1 MiB minimum).
    flac_expr_l = (
        "0.10*sin(2*PI*(293.66+2*sin(2*PI*0.3*t))*t)"
        "+0.07*sin(2*PI*(369.99+2*sin(2*PI*0.2*t))*t)"
        "+0.025*(random(0)*2-1)"
    )
    flac_expr_r = (
        "0.10*sin(2*PI*(293.66+2*sin(2*PI*0.3*t))*t)"
        "+0.07*sin(2*PI*(440.00+2*cos(2*PI*0.2*t))*t)"
        "+0.025*(random(1)*2-1)"
    )
    subprocess.run(
        [
            ffmpeg, "-y", "-v", "error",
            "-f", "lavfi", "-i",
            f"aevalsrc='{flac_expr_l}|{flac_expr_r}':s=44100:d={duration}",
            "-c:a", "flac", "-sample_fmt", "s16", "-ar", "44100", "-ac", "2",
            "-metadata", "title=NCT Test FLAC 44.1kHz/16-bit",
            "-metadata", "artist=Sonix Test Fixture",
            "-metadata", "album=Test Playback",
            "-metadata", "track=2/2",
            str(flac_path),
        ],
        check=True,
    )

    mp3_info = probe(ffprobe, mp3_path)
    mp3_128_info = probe(ffprobe, mp3_128_path)
    flac_info = probe(ffprobe, flac_path)

    assert mp3_info["codec"] == "mp3", mp3_info
    assert mp3_info["sample_rate"] == 44100 and mp3_info["channels"] == 2, mp3_info
    assert mp3_info["duration_s"] >= 60.0 and mp3_info["size_bytes"] > 1024 * 1024, mp3_info
    assert 315000 <= mp3_info["stream_bit_rate"] <= 325000, mp3_info

    assert mp3_128_info["codec"] == "mp3", mp3_128_info
    assert mp3_128_info["sample_rate"] == 44100 and mp3_128_info["channels"] == 2, mp3_128_info
    assert mp3_128_info["duration_s"] >= 60.0 and mp3_128_info["size_bytes"] > 900 * 1024, mp3_128_info
    assert 124000 <= mp3_128_info["stream_bit_rate"] <= 132000, mp3_128_info

    assert flac_info["codec"] == "flac", flac_info
    assert flac_info["sample_rate"] == 44100 and flac_info["channels"] == 2, flac_info
    assert flac_info["sample_fmt"] == "s16", flac_info
    assert flac_info["duration_s"] >= 60.0 and flac_info["size_bytes"] > 1024 * 1024, flac_info

    return mp3_info, mp3_128_info, flac_info


class ThrottledHandler(http.server.SimpleHTTPRequestHandler):
    rate_kbps = 0

    def do_GET(self):
        path = self.path.split("?", 1)[0]
        if path not in (f"/{MP3_NAME}", f"/{FLAC_NAME}"):
            self.send_error(404, "Not found")
            return
        full = pathlib.Path(self.directory) / path.lstrip("/")
        if not full.is_file():
            self.send_error(404, "Missing test file")
            return
        size = full.stat().st_size
        mime = "audio/mpeg" if path.endswith(".mp3") else "audio/flac"
        self.send_response(200)
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(size))
        self.end_headers()
        chunk_size = 16384
        rate_bps = self.rate_kbps * 1024 if self.rate_kbps > 0 else 0
        start = time.monotonic()
        sent = 0
        try:
            with open(full, "rb") as fp:
                while True:
                    data = fp.read(chunk_size)
                    if not data:
                        break
                    # Throttle BEFORE subsequent chunks; never sleep after flushing final chunk.
                    if rate_bps > 0 and sent > 0:
                        target_t = sent / rate_bps
                        delay = target_t - (time.monotonic() - start)
                        if delay > 0:
                            time.sleep(delay)
                    self.wfile.write(data)
                    self.wfile.flush()
                    sent += len(data)
        except (BrokenPipeError, ConnectionResetError):
            pass


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out-dir", required=True, help="Directory outside repo to store and serve the two files")
    ap.add_argument("--duration", type=int, default=68, help="Duration in seconds (default: 68)")
    ap.add_argument("--host", default="127.0.0.1", help="Bind address (default: 127.0.0.1; use PC LAN IP for V1)")
    ap.add_argument("--port", type=int, default=8080, help="Port (default: 8080)")
    ap.add_argument("--rate-kbps", type=int, default=0, help="Optional throttle in KiB/s (0 = unthrottled)")
    ap.add_argument("--ffmpeg", default=None)
    ap.add_argument("--ffprobe", default=None)
    ap.add_argument("--generate-only", action="store_true")
    ap.add_argument("--serve-only", action="store_true")
    args = ap.parse_args()

    out_dir = pathlib.Path(args.out_dir).resolve()
    if not args.serve_only:
        ffmpeg = find_tool("ffmpeg", args.ffmpeg)
        ffprobe = find_tool("ffprobe", args.ffprobe)
        mp3_info, mp3_128_info, flac_info = generate_media(ffmpeg, ffprobe, out_dir, args.duration)
        print(json.dumps({"mp3": mp3_info, "mp3_128": mp3_128_info, "flac": flac_info}, indent=2))
    if args.generate_only:
        return

    handler = functools.partial(ThrottledHandler, directory=str(out_dir))
    ThrottledHandler.rate_kbps = args.rate_kbps
    httpd = http.server.ThreadingHTTPServer((args.host, args.port), handler)
    httpd.daemon_threads = True

    def stop_handler(_sig, _frame):
        raise KeyboardInterrupt

    signal.signal(signal.SIGINT, stop_handler)
    signal.signal(signal.SIGTERM, stop_handler)
    print(f"Serving ONLY {out_dir} on http://{args.host}:{args.port}/")
    print(f"  mp3_url  = http://{args.host}:{args.port}/{MP3_NAME}")
    print(f"  flac_url = http://{args.host}:{args.port}/{FLAC_NAME}")
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        httpd.server_close()


if __name__ == "__main__":
    main()
