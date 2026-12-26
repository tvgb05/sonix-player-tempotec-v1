#!/usr/bin/env python3
"""Host integration harness for V1-NCT-FLOW-03 (reuses tls_fixtures.py)."""
import argparse
import json
import pathlib
import ssl
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, unquote, urlsplit

import tls_fixtures


class NCTTestServer(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, mp3_bytes, mp3_128_bytes, flac_bytes, cert=None, key=None, role="primary"):
        super().__init__(("127.0.0.1", 0), NCTHandler)
        self.mp3_bytes = mp3_bytes
        self.mp3_128_bytes = mp3_128_bytes
        self.flac_bytes = flac_bytes
        self.role = role
        self.lock = threading.Lock()
        self.bytes_sent = {}
        self.mark_ts = {}
        self.first_byte_ms = {}
        self.eof_ms = {}
        self.eof_events = {}
        self.req_counts = {}
        self.errors = []
        self.seen_headers = []
        self.cdn_b_headers = []
        self.auth_b_requests = []
        self.api_mode = "founder"
        self.verify_mode = "ok"
        self.cdn_b_base = ""
        self.auth_b_base = ""
        self.https_self_base = ""
        self.expire_once_used = False
        self.logout_calls = 0
        self.force_logout_calls = 0
        self.resolve_counts = {}
        self.cdn_auth_hits = 0
        if cert:
            ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            ctx.load_cert_chain(cert, key)
            self.socket = ctx.wrap_socket(self.socket, server_side=True)

    def get_eof_event(self, key):
        with self.lock:
            ev = self.eof_events.get(key)
            if ev is None:
                ev = threading.Event()
                self.eof_events[key] = ev
            return ev

    def handle_error(self, request, client_address):
        pass


class NCTHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_):
        pass

    def _record_headers(self, path):
        hdrs = {k.lower(): v for k, v in self.headers.items()}
        with self.server.lock:
            self.server.seen_headers.append((path, hdrs.get("user-agent", ""), hdrs.get("x-app-key", ""), hdrs.get("x-os", "")))
            if self.server.role == "cdn_b":
                self.server.cdn_b_headers.append(hdrs)
            if "authorization" in hdrs and path.startswith("/cdn/"):
                self.server.cdn_auth_hits += 1

    def _bump_req(self, key):
        with self.server.lock:
            self.server.req_counts[key] = self.server.req_counts.get(key, 0) + 1

    def _send_json(self, obj, status=200):
        raw = json.dumps(obj).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(raw)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(raw)
        self.wfile.flush()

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
        ev = self.server.get_eof_event(key) if key else None
        if key:
            with self.server.lock:
                ev.clear()
                self.server.bytes_sent[key] = 0
                self.server.first_byte_ms[key] = -1.0
                self.server.eof_ms[key] = -1.0
        try:
            while sent < limit:
                # Throttle BEFORE subsequent chunks; never sleep after flushing final chunk.
                if rate_bps > 0 and sent > 0:
                    target = sent / rate_bps
                    delay = target - (time.monotonic() - t0)
                    if delay > 0:
                        time.sleep(delay)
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
            if key and drop_at is None:
                with self.server.lock:
                    self.server.eof_ms[key] = (time.monotonic() - base_ts) * 1000.0
                ev.set()
        except (BrokenPipeError, ConnectionResetError, OSError):
            pass

    def _read_body(self):
        clen = int(self.headers.get("Content-Length", "0"))
        if clen <= 0:
            return b""
        return self.rfile.read(clen)

    def _base_url(self):
        return f"http://127.0.0.1:{self.server.server_port}"

    def _handle_song_detail(self, raw_key):
        key = unquote(raw_key)
        with self.server.lock:
            self.server.resolve_counts[key] = self.server.resolve_counts.get(key, 0) + 1
            rcount = self.server.resolve_counts[key]
            cdn_b = self.server.cdn_b_base
            https_self = self.server.https_self_base
            expire_used = self.server.expire_once_used
        auth = self.headers.get("Authorization", "")
        if not auth.startswith("Bearer "):
            self._send_json({"code": "SESSION_REVOKED"}, status=401)
            return
        # NOTE: "fullTrack" and other mock JSON fields below belong to the local
        # test mock contract only, not a confirmed production NCT Flow API schema.
        base = self._base_url()
        now_exp = int(time.time()) + 300
        expired_ts = int(time.time()) - 60
        if key == "KeyMixedA":
            self._send_json({"data": {"key": "KeyMixedA", "durationSec": 68, "isVip": True, "streamUrls": [
                {"format": "flac", "mime": "audio/flac", "sampleRate": 44100, "durationSec": 68, "expiresAt": now_exp, "fullTrack": True, "url": f"{base}/cdn/flac?id=on_flac"},
                {"format": "mp3", "mime": "audio/mpeg", "bitrateKbps": 320, "sampleRate": 44100, "durationSec": 68, "expiresAt": now_exp, "fullTrack": True, "url": f"{base}/cdn/mp3?id=on_mp3_320"},
                {"format": "mp3", "mime": "audio/mpeg", "bitrateKbps": 128, "sampleRate": 44100, "durationSec": 68, "expiresAt": now_exp, "fullTrack": True, "url": f"{base}/cdn/mp3_128?id=on_mp3_128"},
            ]}})
        elif key == "KeyMixeda":
            self._send_json({"data": {"key": "KeyMixeda", "durationSec": 68, "streamUrls": [
                {"format": "mp3", "mime": "audio/mpeg", "bitrateKbps": 320, "sampleRate": 44100, "durationSec": 68, "expiresAt": now_exp, "fullTrack": True, "url": f"{base}/cdn/mp3?id=on_lower_a"},
                {"format": "mp3", "mime": "audio/mpeg", "bitrateKbps": 128, "sampleRate": 44100, "durationSec": 68, "expiresAt": now_exp, "fullTrack": True, "url": f"{base}/cdn/mp3_128"},
            ]}})
        elif key == "KeyOnly128":
            self._send_json({"data": {"key": "KeyOnly128", "durationSec": 68, "streamUrls": [
                {"format": "mp3", "mime": "audio/mpeg", "bitrateKbps": 128, "sampleRate": 44100, "durationSec": 68, "expiresAt": now_exp, "fullTrack": True, "url": f"{base}/cdn/mp3_128"},
            ]}})
        elif key == "KeyDownloadOnly":
            self._send_json({"data": {"key": "KeyDownloadOnly", "durationSec": 68, "downloadUrls": [
                {"format": "flac", "mime": "audio/flac", "fullTrack": True, "url": f"{base}/cdn/flac"},
            ]}})
        elif key == "KeyDownloadOnlyFlag":
            self._send_json({"data": {"key": "KeyDownloadOnlyFlag", "durationSec": 68, "streamUrls": [
                {"format": "flac", "mime": "audio/flac", "sampleRate": 44100, "durationSec": 68, "fullTrack": True, "downloadOnly": True, "url": f"{base}/cdn/flac"},
            ]}})
        elif key == "KeyPreview30":
            self._send_json({"data": {"key": "KeyPreview30", "isVip": True, "label": "SQ", "durationSec": 210, "streamUrls": [
                {"format": "flac", "mime": "audio/flac", "sampleRate": 44100, "streamDurationSec": 30, "fullTrack": False, "url": f"{base}/cdn/flac"},
            ]}})
        elif key == "KeyPreviewFlag":
            self._send_json({"data": {"key": "KeyPreviewFlag", "isVip": True, "isPreview": True, "durationSec": 68, "streamUrls": [
                {"format": "mp3", "mime": "audio/mpeg", "bitrateKbps": 320, "fullTrack": True, "url": f"{base}/cdn/mp3"},
            ]}})
        elif key == "KeyMissingFullTrack":
            self._send_json({"data": {"key": "KeyMissingFullTrack", "durationSec": 68, "streamUrls": [
                {"format": "flac", "mime": "audio/flac", "sampleRate": 44100, "durationSec": 68, "expiresAt": now_exp, "url": f"{base}/cdn/flac"},
            ]}})
        elif key == "KeyWrongTypeFullTrack":
            self._send_json({"data": {"key": "KeyWrongTypeFullTrack", "durationSec": 68, "streamUrls": [
                {"format": "flac", "mime": "audio/flac", "sampleRate": 44100, "durationSec": 68, "expiresAt": now_exp, "fullTrack": "true", "url": f"{base}/cdn/flac"},
            ]}})
        elif key == "KeyContradictFullTrack":
            self._send_json({"data": {"key": "KeyContradictFullTrack", "durationSec": 68, "streamUrls": [
                {"format": "flac", "mime": "audio/flac", "sampleRate": 44100, "durationSec": 68, "expiresAt": now_exp, "fullTrack": True, "isPreview": True, "url": f"{base}/cdn/flac"},
            ]}})
        elif key == "KeyDurationMismatch":
            self._send_json({"data": {"key": "KeyDurationMismatch", "durationSec": 200, "streamUrls": [
                {"format": "flac", "mime": "audio/flac", "sampleRate": 44100, "streamDurationSec": 68, "expiresAt": now_exp, "fullTrack": True, "url": f"{base}/cdn/flac"},
            ]}})
        elif key == "KeyHLS":
            self._send_json({"data": {"key": "KeyHLS", "durationSec": 68, "streamUrls": [
                {"format": "hls", "mime": "application/vnd.apple.mpegurl", "fullTrack": True, "url": f"{base}/cdn/master.m3u8"},
            ]}})
        elif key == "KeyDRM":
            self._send_json({"data": {"key": "KeyDRM", "drm": True, "drmScheme": "widevine", "durationSec": 68, "streamUrls": [
                {"format": "flac", "mime": "audio/flac", "fullTrack": True, "url": f"{base}/cdn/flac"},
            ]}})
        elif key == "KeyFake320":
            self._send_json({"data": {"key": "KeyFake320", "durationSec": 68, "streamUrls": [
                {"format": "mp3", "mime": "audio/mpeg", "bitrateKbps": 320, "sampleRate": 44100, "durationSec": 68, "expiresAt": now_exp, "fullTrack": True, "url": f"{base}/cdn/mp3_128?id=fake320"},
            ]}})
        elif key == "KeyExpireOnce":
            if rcount == 1 and not expire_used:
                url = f"{base}/cdn/expire_once"
            else:
                url = f"{base}/cdn/flac?id=expire_recovered"
            self._send_json({"data": {"key": "KeyExpireOnce", "durationSec": 68, "streamUrls": [
                {"format": "flac", "mime": "audio/flac", "sampleRate": 44100, "durationSec": 68, "expiresAt": now_exp, "fullTrack": True, "url": url},
            ]}})
        elif key == "KeyExpireAlways":
            self._send_json({"data": {"key": "KeyExpireAlways", "durationSec": 68, "streamUrls": [
                {"format": "flac", "mime": "audio/flac", "sampleRate": 44100, "durationSec": 68, "expiresAt": now_exp, "fullTrack": True, "url": f"{base}/cdn/expire_always"},
            ]}})
        elif key == "KeyExpireTwice":
            self._send_json({"data": {"key": "KeyExpireTwice", "durationSec": 68, "streamUrls": [
                {"format": "flac", "mime": "audio/flac", "sampleRate": 44100, "durationSec": 68, "expiresAt": expired_ts, "fullTrack": True, "url": f"{base}/cdn/flac?id=exp_twice"},
            ]}})
        elif key == "KeyExpireThen403":
            if rcount == 1:
                self._send_json({"data": {"key": "KeyExpireThen403", "durationSec": 68, "streamUrls": [
                    {"format": "flac", "mime": "audio/flac", "sampleRate": 44100, "durationSec": 68, "expiresAt": expired_ts, "fullTrack": True, "url": f"{base}/cdn/flac?id=exp_then_403_first"},
                ]}})
            else:
                self._send_json({"data": {"key": "KeyExpireThen403", "durationSec": 68, "streamUrls": [
                    {"format": "flac", "mime": "audio/flac", "sampleRate": 44100, "durationSec": 68, "expiresAt": now_exp, "fullTrack": True, "url": f"{base}/cdn/expire_then_403"},
                ]}})
        elif key == "KeySlowResolve":
            time.sleep(0.55)
            self._send_json({"data": {"key": "KeySlowResolve", "durationSec": 68, "streamUrls": [
                {"format": "flac", "mime": "audio/flac", "sampleRate": 44100, "durationSec": 68, "expiresAt": now_exp, "fullTrack": True, "url": f"{base}/cdn/flac?id=slow_resolve_flac"},
            ]}})
        elif key == "KeyRedirectXOrigin":
            self._send_json({"data": {"key": "KeyRedirectXOrigin", "durationSec": 68, "streamUrls": [
                {"format": "flac", "mime": "audio/flac", "sampleRate": 44100, "durationSec": 68, "expiresAt": now_exp, "fullTrack": True, "url": f"{base}/cdn/redir_to_b"},
            ]}})
        elif key == "KeyOverlongUrl":
            pad = "a" * 1200
            self._send_json({"data": {"key": "KeyOverlongUrl", "durationSec": 68, "streamUrls": [
                {"format": "flac", "mime": "audio/flac", "fullTrack": True, "url": f"{base}/cdn/flac?p={pad}"},
            ]}})
        elif key == "KeyHttpsFlac":
            self._send_json({"data": {"key": "KeyHttpsFlac", "durationSec": 68, "streamUrls": [
                {"format": "flac", "mime": "audio/flac", "sampleRate": 44100, "durationSec": 68, "expiresAt": now_exp, "fullTrack": True, "url": f"{https_self}/cdn/flac"},
            ]}})
        elif key == "KeySlowMP3":
            self._send_json({"data": {"key": "KeySlowMP3", "durationSec": 68, "streamUrls": [
                {"format": "mp3", "mime": "audio/mpeg", "bitrateKbps": 320, "sampleRate": 44100, "durationSec": 68, "expiresAt": now_exp, "fullTrack": True, "url": f"{base}/slow/mp3?id=on_slow_mp3&rate_kbps=400"},
            ]}})
        else:
            self._send_json({"code": "NOT_FOUND"}, status=404)

    def do_POST(self):
        parsed = urlsplit(self.path)
        p = parsed.path
        self._record_headers(p)
        body = self._read_body()
        if self.server.role == "auth_b":
            with self.server.lock:
                self.server.auth_b_requests.append((p, dict(self.headers), body.decode("utf-8", "replace")))
            self._send_json({"code": "CAPTURED"}, status=200)
            return
        try:
            if p == "/v1/user/login/loginByAccount":
                with self.server.lock:
                    mode = self.server.api_mode
                    auth_b = self.server.auth_b_base
                if mode in ("redirect_307", "redirect_308"):
                    code = 307 if mode == "redirect_307" else 308
                    self.send_response(code)
                    self.send_header("Location", f"{auth_b}/steal-login")
                    self.send_header("Content-Length", "0")
                    self.send_header("Connection", "close")
                    self.end_headers()
                    return
                if mode == "login_slow":
                    time.sleep(0.45)
                    mode = "founder"
                if mode == "bad_creds":
                    self._send_json({"code": "INVALID_CREDENTIALS"}, status=401)
                elif mode == "otp":
                    self._send_json({"code": "OTP_REQUIRED"}, status=403)
                elif mode == "device_limit":
                    self._send_json({"code": "DEVICE_LIMIT"}, status=403)
                elif mode == "clock_skew":
                    self._send_json({"code": "CLOCK_SKEW"}, status=403)
                elif mode == "login_500":
                    self._send_json({"code": "SERVER_ERROR"}, status=500)
                else:
                    tok = {
                        "founder": "tok_founder_001",
                        "flow_vip": "tok_flow_002",
                        "generic_vip": "tok_gen_003",
                    }.get(mode, "tok_founder_001")
                    self._send_json({"code": 0, "data": {
                        "sessionToken": tok,
                        "displayName": f"User-{mode}",
                        "sessionExpiresAt": int(time.time()) + 86400,
                    }})
                return
            if p == "/v1/user/login/logOut":
                with self.server.lock:
                    self.server.logout_calls += 1
                self._send_json({"code": 0})
                return
            if "force" in p.lower() and "logout" in p.lower():
                with self.server.lock:
                    self.server.force_logout_calls += 1
                self._send_json({"code": "FORBIDDEN"}, status=403)
                return
            self._send_json({"code": "NOT_FOUND"}, status=404)
        except Exception as exc:
            with self.server.lock:
                self.server.errors.append(repr(exc))

    def do_GET(self):
        parsed = urlsplit(self.path)
        q = {k: v[0] for k, v in parse_qs(parsed.query).items()}
        p = parsed.path
        key = q.get("id")
        self._record_headers(p)
        try:
            if p == "/__set":
                with self.server.lock:
                    if "api_mode" in q:
                        self.server.api_mode = q["api_mode"]
                    if "verify_mode" in q:
                        self.server.verify_mode = q["verify_mode"]
                    if q.get("reset_counts") == "1":
                        self.server.resolve_counts.clear()
                        self.server.expire_once_used = False
                        self.server.logout_calls = 0
                self._send_bytes(b"ok\n", "application/octet-stream", 200)
                return
            if p == "/__api_stats":
                with self.server.lock:
                    info = {
                        "logout_calls": self.server.logout_calls,
                        "force_logout_calls": self.server.force_logout_calls,
                        "expire_once_hits": self.server.req_counts.get("expire_once", 0),
                        "expire_always_hits": self.server.req_counts.get("expire_always", 0),
                        "expire_then_403_hits": self.server.req_counts.get("expire_then_403", 0),
                        "resolve_expire_twice": self.server.resolve_counts.get("KeyExpireTwice", 0),
                        "resolve_expire_then_403": self.server.resolve_counts.get("KeyExpireThen403", 0),
                        "cdn_auth_hits": self.server.cdn_auth_hits,
                    }
                self._send_json(info)
                return
            if p == "/__mark":
                k = q.get("key", "")
                with self.server.lock:
                    self.server.mark_ts[k] = time.monotonic()
                    ev = self.server.eof_events.get(k)
                    if ev is not None:
                        ev.clear()
                self._send_bytes(b"ok\n", "application/octet-stream", 200)
                return
            if p == "/__stats":
                k = q.get("key", "")
                if q.get("wait_eof") == "1":
                    timeout_ms = min(max(int(q.get("timeout_ms", "2000")), 10), 5000)
                    ev = self.server.get_eof_event(k)
                    ev.wait(timeout_ms / 1000.0)
                with self.server.lock:
                    b = self.server.bytes_sent.get(k, 0)
                    fb = self.server.first_byte_ms.get(k, -1.0)
                    e = self.server.eof_ms.get(k, -1.0)
                body = f"{b} {fb:.1f} {e:.1f}\n".encode("ascii")
                self._send_bytes(body, "application/octet-stream", 200)
                return

            # Mock NCT Flow API endpoints
            if p == "/v1/user/account/info":
                with self.server.lock:
                    vmode = self.server.verify_mode
                auth = self.headers.get("Authorization", "")
                if vmode == "revoked_401" or not auth.startswith("Bearer "):
                    self._send_json({"code": "SESSION_REVOKED"}, status=401)
                elif vmode == "transient_503":
                    self._send_json({"code": "UNAVAILABLE"}, status=503)
                elif vmode == "logged_out_elsewhere":
                    self._send_json({"data": {"loggedOutElsewhere": True}})
                else:
                    is_gen = auth.endswith("tok_gen_003")
                    self._send_json({"data": {
                        "displayName": "VerifiedUser",
                        "isVip": is_gen,
                        "sessionExpiresAt": int(time.time()) + 86400,
                    }})
                return
            if p == "/v1/vip/early":
                with self.server.lock:
                    vmode = self.server.verify_mode
                auth = self.headers.get("Authorization", "")
                if vmode == "early_500":
                    self._send_json({"code": "SERVER_ERROR"}, status=500)
                elif vmode == "early_wrong_type":
                    self._send_json({"data": {"earlyUser": "yes", "founderNo": 1}})
                elif vmode in ("grant_missing", "grant_contradict"):
                    self._send_json({"data": {"earlyUser": False, "founderNo": 0}})
                elif auth.endswith("tok_founder_001"):
                    self._send_json({"data": {"earlyUser": True, "founderNo": 42}})
                else:
                    self._send_json({"data": {"earlyUser": False, "founderNo": 0}})
                return
            if p == "/v1/vip/grant":
                with self.server.lock:
                    vmode = self.server.verify_mode
                auth = self.headers.get("Authorization", "")
                if vmode == "grant_missing":
                    self._send_json({"data": {}})
                elif vmode == "grant_contradict":
                    self._send_json({"data": {"flowVip": True, "grantActive": False}})
                elif auth.endswith("tok_flow_002"):
                    self._send_json({"data": {"flowVip": True, "grantActive": True}})
                else:
                    self._send_json({"data": {"flowVip": False, "grantActive": False}})
                return
            if p.startswith("/v1/song/detail/"):
                self._handle_song_detail(p[len("/v1/song/detail/"):])
                return

            # CDN endpoints
            if p == "/cdn/expire_once":
                self._bump_req("expire_once")
                with self.server.lock:
                    self.server.expire_once_used = True
                self._send_bytes(b"expired", "text/plain", status=403)
                return
            if p == "/cdn/expire_always":
                self._bump_req("expire_always")
                self._send_bytes(b"expired", "text/plain", status=403)
                return
            if p == "/cdn/expire_then_403":
                self._bump_req("expire_then_403")
                self._send_bytes(b"expired", "text/plain", status=403)
                return
            if p == "/cdn/redir_to_b":
                self.send_response(302)
                self.send_header("Location", f"{self.server.cdn_b_base}/b/flac")
                self.send_header("Content-Length", "0")
                self.send_header("Connection", "close")
                self.end_headers()
                return
            if p == "/b/flac":
                self._send_bytes(self.server.flac_bytes, "audio/flac", key="cdn_b_flac")
                return
            if p == "/cdn/master.m3u8":
                self._send_bytes(b"#EXTM3U\n", "application/vnd.apple.mpegurl", status=200)
                return
            if p == "/mp3" or p == "/cdn/mp3":
                self._bump_req("mp3")
                self._send_bytes(self.server.mp3_bytes, "audio/mpeg", key=key)
            elif p == "/cdn/mp3_128":
                self._bump_req("mp3_128")
                self._send_bytes(self.server.mp3_128_bytes, "audio/mpeg", key=key)
            elif p == "/flac" or p == "/cdn/flac":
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


def start_tls(mp3_bytes, mp3_128_bytes, flac_bytes, tmpdir):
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
        srv = NCTTestServer(mp3_bytes, mp3_128_bytes, flac_bytes, str(cp), str(kp), role=name)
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
        "nctflow_source_missing",
        "nctflow_source_expired",
        "nctflow_stream_failed",
        "nctflow_stream_timeout",
        "nctflow_codec_mismatch",
        "nctflow_mode",
        "nctflow_mode_online",
        "nctflow_mode_test",
        "nctflow_quality",
        "nctflow_q_mp3_320",
        "nctflow_q_flac_only",
        "nctflow_q_prefer_flac",
        "nctflow_account",
        "nctflow_phone",
        "nctflow_not_set",
        "nctflow_sign_in",
        "nctflow_verify_session",
        "nctflow_sign_out",
        "nctflow_service_unavailable",
        "nctflow_state_signed_out",
        "nctflow_state_unverified",
        "nctflow_state_founder",
        "nctflow_state_flow_vip",
        "nctflow_no_entitlement",
        "nctflow_login_required",
        "nctflow_store_internal",
        "nctflow_store_ram",
        "nctflow_err_bad_phone",
        "nctflow_err_bad_credentials",
        "nctflow_err_otp_required",
        "nctflow_err_device_limit",
        "nctflow_err_clock_skew",
        "nctflow_err_session_revoked",
        "nctflow_err_network",
        "nctflow_manifest_unsupported",
        "nctflow_drm_unsupported",
        "nctflow_preview_only",
        "nctflow_quality_unavailable",
        "nctflow_quality_mismatch",
        "nctflow_short_unavailable",
        "nctflow_short_signed_out",
        "nctflow_short_unverified",
        "nctflow_short_founder",
        "nctflow_short_flow_vip",
        "nctflow_short_no_vip",
        "nctflow_short_error",
        "nctflow_state_expired",
        "nctflow_entitlement_unverified",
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
    mp3_128_bytes = (media_dir / "test-mp3-128.mp3").read_bytes()
    flac_bytes = (media_dir / "test-flac-44100-16.flac").read_bytes()

    http_srv = NCTTestServer(mp3_bytes, mp3_128_bytes, flac_bytes, role="primary")
    cdn_b_srv = NCTTestServer(mp3_bytes, mp3_128_bytes, flac_bytes, role="cdn_b")
    auth_b_srv = NCTTestServer(mp3_bytes, mp3_128_bytes, flac_bytes, role="auth_b")
    http_srv.cdn_b_base = f"http://127.0.0.1:{cdn_b_srv.server_port}"
    http_srv.auth_b_base = f"http://127.0.0.1:{auth_b_srv.server_port}"
    t_http = threading.Thread(target=http_srv.serve_forever, daemon=True)
    t_b = threading.Thread(target=cdn_b_srv.serve_forever, daemon=True)
    t_auth_b = threading.Thread(target=auth_b_srv.serve_forever, daemon=True)
    t_http.start()
    t_b.start()
    t_auth_b.start()
    try:
        with tempfile.TemporaryDirectory(prefix="sonix-ncttest-") as tmpdir:
            tls_srvs = start_tls(mp3_bytes, mp3_128_bytes, flac_bytes, tmpdir)
            http_srv.https_self_base = f"https://127.0.0.1:{tls_srvs[0].server_port}"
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
                res = subprocess.run(cmd, text=True, capture_output=True, timeout=180)
            finally:
                for s in tls_srvs:
                    s.shutdown()
                    s.server_close()

        sys.stdout.write(res.stdout)
        sys.stderr.write(res.stderr)
        assert not http_srv.errors, http_srv.errors
        assert not cdn_b_srv.errors, cdn_b_srv.errors
        assert not auth_b_srv.errors, auth_b_srv.errors
        for s in tls_srvs:
            assert not s.errors, s.errors
        if res.returncode != 0:
            raise SystemExit(res.returncode)

        # Verify zero Android impersonation headers and zero force-logout calls.
        for path, ua, xapp, xos in http_srv.seen_headers:
            assert "okhttp" not in ua.lower(), f"Android UA leak on {path}: {ua}"
            assert "flow-android" not in xapp.lower(), f"Android app key leak on {path}: {xapp}"
            assert "android" not in xos.lower(), f"Android X-OS leak on {path}: {xos}"
        assert http_srv.force_logout_calls == 0, f"Unexpected force logout calls: {http_srv.force_logout_calls}"

        # Finding 1: Verify auth cross-origin 307/308 redirects NEVER sent a request/POST body to server #2.
        assert len(auth_b_srv.auth_b_requests) == 0, f"Auth redirect leaked to auth_b: {auth_b_srv.auth_b_requests}"

        # Verify cross-origin CDN redirect stripped sensitive headers on CDN B.
        assert cdn_b_srv.cdn_b_headers, "Expected cross-origin redirect hit on CDN B"
        for hdrs in cdn_b_srv.cdn_b_headers:
            for secret_h in ("authorization", "cookie", "proxy-authorization", "x-auth-token", "x-session-token", "x-access-token", "x-token"):
                assert secret_h not in hdrs, f"Cross-origin redirect leaked header {secret_h} to CDN B"

        # Verify no retry storm on error endpoints or expired URLs (shared single refresh budget).
        for k in ("e404", "ehtml", "egarb", "edrop", "estop"):
            assert http_srv.req_counts.get(k, 0) == 1, f"{k} req_count={http_srv.req_counts.get(k, 0)}"
        assert http_srv.req_counts.get("expire_once", 0) == 1, f"expire_once={http_srv.req_counts.get('expire_once', 0)}"
        assert http_srv.req_counts.get("expire_always", 0) == 2, f"expire_always={http_srv.req_counts.get('expire_always', 0)} (expected 1 initial + 1 retry)"
        assert http_srv.resolve_counts.get("KeyExpireTwice", 0) == 2, f"KeyExpireTwice resolves={http_srv.resolve_counts.get('KeyExpireTwice', 0)} (expected 2)"
        assert http_srv.resolve_counts.get("KeyExpireThen403", 0) == 2, f"KeyExpireThen403 resolves={http_srv.resolve_counts.get('KeyExpireThen403', 0)} (expected 2: shared budget!)"
        assert http_srv.req_counts.get("expire_then_403", 0) == 1, f"expire_then_403 hits={http_srv.req_counts.get('expire_then_403', 0)}"

        print(f"REQ_COUNTS: {http_srv.req_counts}")
        print(f"RESOLVE_COUNTS: {http_srv.resolve_counts}")
        print(f"AUTH_B_LEAKS: {len(auth_b_srv.auth_b_requests)}, CDN_AUTH_HITS: {http_srv.cdn_auth_hits}, CDN_B_HITS: {len(cdn_b_srv.cdn_b_headers)}")
        print(f"SERVER_BYTES_SENT: {http_srv.bytes_sent}")
        print(f"SERVER_FIRST_BYTE_MS: {http_srv.first_byte_ms}")
        print(f"SERVER_EOF_MS: {http_srv.eof_ms}")
        assert http_srv.bytes_sent.get("estop", 0) < len(mp3_bytes), "Stop while buffering did not abort transfer"
        check_language_files()
        print("PASS server-side checks: no Android spoofing, zero auth 307/308 leaks, no cross-origin CDN header leak, shared URL refresh budget, no force-logout, no retry storms, stop aborted early, zero errors")
    finally:
        http_srv.shutdown()
        http_srv.server_close()
        cdn_b_srv.shutdown()
        cdn_b_srv.server_close()
        auth_b_srv.shutdown()
        auth_b_srv.server_close()
        t_http.join(timeout=2)
        t_b.join(timeout=2)
        t_auth_b.join(timeout=2)


if __name__ == "__main__":
    main()
