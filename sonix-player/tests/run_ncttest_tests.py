#!/usr/bin/env python3
"""Host integration harness for V1-NCT-PLAYBACK-01 (reuses tls_fixtures.py)."""
import argparse
import pathlib
import ssl
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlsplit

import tls_fixtures


class NCTTestServer(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, mp3_bytes, flac_bytes, cert=None, key=None):
        super().__init__(("127.0.0.1", 0), NCTHandler)
        self.mp3_bytes = mp3_bytes
        self.flac_bytes = flac_bytes
        self.lock = threading.Lock()
        self.bytes_sent = {}
        self.mark_ts = {}
        self.first_byte_ms = {}
        self.eof_ms = {}
        self.req_counts = {}
        self.errors = []
        if cert:
            ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            ctx.load_cert_chain(cert, key)
            self.socket = ctx.wrap_socket(self.socket, server_side=True)

    def handle_error(self, request, client_address):
        pass


class NCTHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_):
        pass

    def _bump_req(self, key):
        with self.server.lock:
            self.server.req_counts[key] = self.server.req_counts.get(key, 0) + 1

    def _send_bytes(self, data, mime, status=200, key=None, rate_kbps=0, declared_len=None, drop_at=None):
        self.send_response(status)
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(data) if declared_len is None else declared_len))
        self.send_header("Connection", "close")
        self.end_headers()
        t0 = time.monotonic()
        base_ts = self.server.mark_ts.get(key, t0) if key else t0
        sent = 0
        chunk = 16384
        limit = len(data) if drop_at is None else min(len(data), drop_at)
        rate_bps = rate_kbps * 1024 if rate_kbps > 0 else 0
        if key:
            with self.server.lock:
                self.server.bytes_sent[key] = 0
                self.server.first_byte_ms[key] = -1.0
                self.server.eof_ms[key] = -1.0
        try:
            while sent < limit:
                n = min(chunk, limit - sent)
                self.wfile.write(data[sent:sent + n])
                self.wfile.flush()
                if key and sent == 0:
                    with self.server.lock:
                        self.server.first_byte_ms[key] = (time.monotonic() - base_ts) * 1000.0
                sent += n
                if key:
                    with self.server.lock:
                        self.server.bytes_sent[key] = sent
                if rate_bps > 0:
                    target = sent / rate_bps
                    delay = target - (time.monotonic() - t0)
                    if delay > 0:
                        time.sleep(delay)
            if key and drop_at is None:
                with self.server.lock:
                    self.server.eof_ms[key] = (time.monotonic() - base_ts) * 1000.0
        except (BrokenPipeError, ConnectionResetError, OSError):
            pass

    def do_GET(self):
        parsed = urlsplit(self.path)
        q = {k: v[0] for k, v in parse_qs(parsed.query).items()}
        p = parsed.path
        key = q.get("id")
        try:
            if p == "/__mark":
                k = q.get("key", "")
                with self.server.lock:
                    self.server.mark_ts[k] = time.monotonic()
                self._send_bytes(b"ok\n", "application/octet-stream", 200)
                return
            if p == "/__stats":
                k = q.get("key", "")
                with self.server.lock:
                    b = self.server.bytes_sent.get(k, 0)
                    fb = self.server.first_byte_ms.get(k, -1.0)
                    e = self.server.eof_ms.get(k, -1.0)
                body = f"{b} {fb:.1f} {e:.1f}\n".encode("ascii")
                self._send_bytes(body, "application/octet-stream", 200)
                return
            if p == "/mp3":
                self._bump_req("mp3")
                self._send_bytes(self.server.mp3_bytes, "audio/mpeg", key=key)
            elif p == "/flac":
                self._bump_req("flac")
                self._send_bytes(self.server.flac_bytes, "audio/flac", key=key)
            elif p == "/slow/mp3":
                self._bump_req(key or "slow_mp3")
                rate = int(q.get("rate_kbps", "350"))
                self._send_bytes(self.server.mp3_bytes, "audio/mpeg", key=key, rate_kbps=rate)
            elif p == "/slow/flac":
                self._bump_req(key or "slow_flac")
                rate = int(q.get("rate_kbps", "550"))
                self._send_bytes(self.server.flac_bytes, "audio/flac", key=key, rate_kbps=rate)
            elif p == "/err404":
                self._bump_req(key or "err404")
                self._send_bytes(b"not found", "text/plain", status=404)
            elif p == "/err200html":
                self._bump_req(key or "err200html")
                self._send_bytes(b"<html><body>error page</body></html>", "text/html", status=200)
            elif p == "/err200garbage":
                self._bump_req(key or "err200garbage")
                self._send_bytes(bytes((i * 37) % 256 for i in range(600 * 1024)), "audio/flac", status=200)
            elif p == "/drop-mid":
                self._bump_req(key or "drop-mid")
                self._send_bytes(
                    self.server.flac_bytes,
                    "audio/flac",
                    status=200,
                    key=key,
                    declared_len=len(self.server.flac_bytes),
                    drop_at=1024 * 1024,
                )
            else:
                self._send_bytes(b"missing", "text/plain", status=404)
        except Exception as exc:
            with self.server.lock:
                self.server.errors.append(repr(exc))


def start_tls(mp3_bytes, flac_bytes, tmpdir):
    certs = {
        "self_signed": (tls_fixtures.GOOD_CERT, tls_fixtures.GOOD_KEY),
        "wrong_host": (tls_fixtures.WRONG_NAME_CERT, tls_fixtures.WRONG_NAME_KEY),
        "expired": (tls_fixtures.EXPIRED_CERT, tls_fixtures.EXPIRED_KEY),
    }
    servers = []
    for name, (cert, key) in certs.items():
        cp = pathlib.Path(tmpdir) / f"{name}.pem"
        kp = pathlib.Path(tmpdir) / f"{name}.key"
        cp.write_text(cert, encoding="utf-8")
        kp.write_text(key, encoding="utf-8")
        srv = NCTTestServer(mp3_bytes, flac_bytes, str(cp), str(kp))
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        servers.append(srv)
    return servers


def check_language_files():
    repo_root = pathlib.Path(__file__).resolve().parents[2]
    lang_dir = repo_root / "sonix-packer" / "assets" / "V1" / "usr" / "resource" / "sonix" / "language"
    required = [
        "nctflow",
        "addon_nctflow_note",
        "nctflow_test_playback",
        "nctflow_test_note",
        "nctflow_track_mp3",
        "nctflow_track_flac",
        "nctflow_config_missing",
        "nctflow_config_invalid",
        "nctflow_config_hint",
        "nctflow_stream_failed",
        "nctflow_stream_timeout",
        "nctflow_codec_mismatch",
    ]
    files = sorted(lang_dir.glob("*.ini"))
    assert len(files) == 11, f"expected 11 language ini files, got {len(files)}"
    for fp in files:
        seen = {}
        dups = []
        for raw in fp.read_text(encoding="utf-8-sig").splitlines():
            line = raw.strip()
            if not line or line.startswith("#") or line.startswith(";") or line.startswith("["):
                continue
            if "=" not in line:
                continue
            k, v = line.split("=", 1)
            k = k.strip()
            v = v.strip()
            if k in seen:
                dups.append(k)
            seen[k] = v
        assert not dups, f"{fp.name}: duplicate keys {dups}"
        assert len(seen) < 2304, f"{fp.name}: entry count {len(seen)} >= MAX_ENTRIES (2304)"
        for req in required:
            assert req in seen and seen[req], f"{fp.name}: missing or empty key {req}"
    print(f"PASS language check: {len(files)} ini files contain all {len(required)} nctflow keys, zero duplicates, all < 2304 entries")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("binary")
    ap.add_argument("media_dir")
    ap.add_argument("--mp3-frames", type=int, default=3000960)
    ap.add_argument("--flac-frames", type=int, default=2998800)
    args = ap.parse_args()

    media_dir = pathlib.Path(args.media_dir).resolve()
    mp3_bytes = (media_dir / "test-mp3-320.mp3").read_bytes()
    flac_bytes = (media_dir / "test-flac-44100-16.flac").read_bytes()

    http_srv = NCTTestServer(mp3_bytes, flac_bytes)
    t_http = threading.Thread(target=http_srv.serve_forever, daemon=True)
    t_http.start()
    try:
        with tempfile.TemporaryDirectory(prefix="sonix-ncttest-") as tmpdir:
            tls_srvs = start_tls(mp3_bytes, flac_bytes, tmpdir)
            try:
                tls_urls = [f"https://127.0.0.1:{s.server_port}" for s in tls_srvs]
                cmd = [
                    str(pathlib.Path(args.binary).resolve()),
                    f"http://127.0.0.1:{http_srv.server_port}",
                    tmpdir,
                    *tls_urls,
                    str(media_dir),
                    str(args.mp3_frames),
                    str(args.flac_frames),
                ]
                res = subprocess.run(cmd, text=True, capture_output=True, timeout=120)
            finally:
                for s in tls_srvs:
                    s.shutdown()
                    s.server_close()

        sys.stdout.write(res.stdout)
        sys.stderr.write(res.stderr)
        assert not http_srv.errors, http_srv.errors
        for s in tls_srvs:
            assert not s.errors, s.errors
        if res.returncode != 0:
            raise SystemExit(res.returncode)

        # Verify no retry storm on error endpoints (each error fetched exactly once).
        for k in ("e404", "ehtml", "egarb", "edrop", "estop"):
            assert http_srv.req_counts.get(k, 0) == 1, f"{k} req_count={http_srv.req_counts.get(k, 0)}"
        # Verify canceled rapid-switch transfer stopped before sending the whole file.
        print(f"REQ_COUNTS: {http_srv.req_counts}")
        print(f"SERVER_BYTES_SENT: {http_srv.bytes_sent}")
        print(f"SERVER_FIRST_BYTE_MS: {http_srv.first_byte_ms}")
        print(f"SERVER_EOF_MS: {http_srv.eof_ms}")
        assert http_srv.bytes_sent.get("estop", 0) < len(mp3_bytes), "Stop while buffering did not abort transfer"
        check_language_files()
        print("PASS server-side checks: no retry storms, stop aborted transfer early, zero errors")
    finally:
        http_srv.shutdown()
        http_srv.server_close()
        t_http.join(timeout=2)


if __name__ == "__main__":
    main()
