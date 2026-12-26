# NCT Flow on Sonix Player (`V1-NCT-FLOW-03`)

This directory documents **Flow Playback v2** (user-supplied TSV/INI test
sources) and **v3** (online client architecture isolated behind an honest
unavailable boundary until an officially authorized V1 API contract is issued).

## Files

- `nct-flow.tsv`: sample Flow track list (UTF-8, 4 tab-separated columns, max 16 tracks).
- `nct-flow-sources.tsv`: sample direct-audio mapping for v2 Test mode.

## Enabling or Disabling

1. Go to **Settings → Plugins → NCT Flow** (default: **OFF**).
2. Restart the player when prompted.
3. Open **Streaming → NCT Flow**.
4. Switch **Mode** between:
   - **Online**: account sign-in, session verification, quality selector
     (`MP3 320`, `FLAC`, `Auto FLAC/320`), and server-resolved full-track
     playback. Never falls back to TSV/INI test sources.
   - **Test (TSV/INI)**: unchanged v2 playback from `nct-flow.tsv` /
     `nct-flow-sources.tsv` (or legacy `nct-test-urls.ini`) on the microSD root.
5. To disable completely, switch **NCT Flow** OFF in **Settings → Plugins** and
   restart. No pages, buffers, or network activity are created while OFF.

## Security & Current Real-Service Status

- **No extracted secrets or spoofing**: This build contains **no** APK secret
  and does **not** send `X-App-Key: flow-android`, `X-OS: android`,
  `User-Agent: okhttp/4.12.0`, or `source=flow_android`.
- **Honest unavailable state**: Because no official V1 client contract exists
  yet, real-device Online mode reports `nctflow_service_unavailable` instead of
  faking login or redirecting to demo/TSV sources.
- **Session storage**: When a compatible authorized endpoint is bound (e.g., in
  host mock tests), only an opaque session token and safe display label are
  written to internal storage (`/usr/data/nctflow-session.json`, mode `0600`).
  Passwords, phone numbers, and private media URLs are **never** written to disk
  or to the microSD card.
- **No downgrade / no preview bypass**: Quality modes never select 128 kbps MP3,
  and preview/30-second clips, download-only URLs, HLS/DASH manifests, and DRM
  streams are rejected explicitly.

## Rolling Back to Flow v2

1. In a clean v2 tree (or the commit/patch state before applying
   `V1-NCT-FLOW-03.patch`), reverse the patch with:
   ```sh
   git apply -R V1-NCT-FLOW-03.patch
   ```
2. Rebuild and deploy using your normal firmware build workflow.
3. On-device settings remain compatible (`[addons] nctflow` stays opt-in). If
   needed, delete `/usr/data/nctflow-session.json` over ADB (no passwords are
   ever stored in it).

## Host Mock Testing

The full online C stack (`nctflow_online.c`, `nctteststream.c`, `streambridge.c`,
`http.c`, `tls.c`, `json.c`, and real `decode.c` with `dr_mp3` / `dr_flac`) is
exercised against local loopback HTTP/HTTPS mock API and CDN servers:

```sh
python3 sonix-player/tests/run_ncttest_tests.py <test_nctteststream_bin> <nct_media_dir>
```

`<nct_media_dir>` requires `test-mp3-320.mp3`, `test-mp3-128.mp3`, and
`test-flac-44100-16.flac` (synthetic fixtures kept outside git).

## Manual V1 Device Verification (Future, After Authorized API Exists)

1. Flash a verified MIPS build separately (do not test directly on production
   cards without backups).
2. Confirm **Settings → Plugins → NCT Flow** defaults to **OFF** and has no tile
   or background activity until enabled and restarted.
3. Enable **NCT Flow**, restart, open **Streaming → NCT Flow**, verify both
   **Online** and **Test (TSV/INI)** modes render cleanly on 240×320 (list and
   grid layouts) without raw translation keys.
4. Verify **Online** mode reports unavailable honestly while unconfigured; never
   falls back to TSV/INI.
5. Verify **Test (TSV/INI)** playback, Stop, Pause/Resume, Next/Previous, screen
   off Wi-Fi hold across track transition, headphone audio, and local playback
   after Stop.
