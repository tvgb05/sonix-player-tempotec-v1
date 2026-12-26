# Plugins (optional modules)

The player has a list of optional modules. Each one has a switch on
**Settings → Plugins**. A module that is switched off is not built at start-up:
its pages are never created, its rows leave the menus, and the memory those
pages would have held stays free for the music.

The change takes effect after a restart. The Plugins page says so, because a
page that has already been built cannot give its memory back until the next
start.

## The list

The source of truth is `sonix-player/src/system/addons/addons.c`. Each entry has
four fields: the id (also the config key), the row label, the one-line note and
the section heading on the Plugins page.

| Section | Module (id) | What switching it off removes |
| --- | --- | --- |
| Streaming services | `tidal`, `qobuz`, `podcasts`, `podcastcatcher`, `radio`, `soundcloud`, `subsonic`, `jellyfin`, `nctflow` | The service's pages and its Streaming tile or list row. (`tidal` and `qobuz` also require API keys, which can be extracted on-device via **Set up from stock firmware**; see [qobuz-stock-firmware.md](qobuz-stock-firmware.md). See [soundcloud.md](soundcloud.md) for SoundCloud setup and [jellyfin.md](jellyfin.md) for Jellyfin setup. `nctflow` is an opt-in [Flow playback prototype](#flow-playback-v2).) |
| Earbuds | `airpods` | The AirPods worker and its page. |
| Library | `ebook` | The Books shelf and the EPUB reader (home Books tile). |
| Player | `coverflow` | The album carousel and its larger cover cache. |
| Music features | `lyrics` | Synced lyrics on the player and the LRCLIB search. |
| Music features | `eq`, `peq`, `mseb`, `autoeq` | The equaliser, parametric EQ, MSEB tuning and AutoEq pages and their quick-panel buttons. |
| Music features | `mono`, `soundfield`, `crossfeed`, `channel_balance`, `volume_limit` | The filter in the audio chain and its row in Music settings. |
| Music features | `lastfm`, `listenbrainz` | Scrobbling to that service. |
| Tools | `calculator`, `notes`, `vault`, `tagmanager`, `tapedeck` | The tile on the More page. See the [Tape Deck guide](tape-deck.md) for input requirements and the [vault guide](vault.md) for its format and limits. |
| Games | `gearboy`, `flappy`, `game2048`, `snake`, `dino`, `pet` | The tile on the More page. `gearboy` is only listed in builds with the Game Boy core. |

Not every feature is a module. Cover Flow's own layout switch, Audiobooks, the
sleep timer and artwork are not gated. Modules that the fork does not ship are
not listed.

## Flow Playback v2

Enable **NCT Flow** under Add-ons and open it from Streaming. The player
matches a Flow share key and codec to an audio source you supply. A share
link alone cannot grant playback. This build does not log in, use a phone
session, obtain VIP URLs, or call the classic NCT service.

Copy both sample files from [nct-flow](nct-flow/) to the root of the microSD.
The examples use synthetic tones. Replace the example IP in the sources file
with the address of your test host. From the repository root run the existing
fixture server on that host, using its LAN address in place of 192.0.2.1.

```sh
python3 tools/nct-test-media/generate_and_serve.py --out-dir ../nct-media --host 192.0.2.1 --port 8080
```

Use UTF-8, one row per line, four fields separated by **tabs**, and less
than 8192 bytes per file. Lines starting with `#` are comments.

| File | First field | Second | Third | Fourth |
| --- | --- | --- | --- | --- |
| [nct-flow.tsv](nct-flow/nct-flow.tsv) | Flow song link or key | Title | Artist | `mp3` or `flac` |
| [nct-flow-sources.tsv](nct-flow/nct-flow-sources.tsv) | Key only | `mp3` or `flac` | Unix expiry in seconds | Direct audio URL |

- Use up to 16 entries. Keys are case-sensitive and allow 1–40 ASCII letters,
  digits, underscores or hyphens. A key and codec pair must be unique. Titles
  can use up to 127 bytes and artists up to 95 bytes.
- The player keeps the key from `https://flow-share.nct.vn/s/song/KEY` and
  ignores the query and fragment. The original file stays unchanged on the card.
  Prefer bare keys for privacy.
- Use audio you are authorized to play. Prefer HTTPS. HTTP is useful for test
  tones on a trusted LAN. URLs must fit in 1023 bytes. Keep credentials, session
  tokens and private links off the card and out of version control.
- Use 0 for test sources without expiry. A positive expiry needs a correct device
  clock. The player checks the mapping when selected and again before opening
  each stream. Replace expired mappings on the card, then play again. Reopen
  the page to reload a changed playlist.
- If the playlist is absent, the original [test INI](nct-test-urls.example.ini)
  still works. An invalid playlist or missing mapping never selects a legacy
  track in its place.

Run `make -C sonix-player/tests ncttest NCT_MEDIA_DIR=/path/to/nct-media`
with the generated fixtures to exercise both formats on a supported host.

## NCT Flow Online Client (v3)

Version 3 (`V1-NCT-FLOW-03`) keeps **Flow Playback v2** intact under the
**Test (TSV/INI)** mode and adds a strictly separated **Online** mode with:

- **Account** screen: Vietnam phone normalization (`0...`, `+84...`, `84...`),
  masked password entry (never saved, never pre-filled, scrubbed immediately on
  submit/cancel/unload), async worker (non-blocking LVGL), and explicit state
  reporting (signed out, checking, session unverified, Founder VIP, Flow VIP,
  no entitlement, OTP required, device limit, clock skew, session revoked,
  transient network error, and service unavailable).
- **Quality** selector: **MP3 320**, **FLAC**, and **Auto FLAC/320** (never
  downgrades to 128 kbps). Online tracks queue as `.auto` and finalize to
  `.mp3` or `.flac` before `decoder_open()` runs; buffered MP3 bitrate is
  measured directly from frame headers so fake-320 streams are caught.
- **Session security**: session tokens (never passwords, phone numbers, or
  media URLs) are persisted only to internal storage next to `device_config.ini`
  (`/usr/data/nctflow-session.json`, mode `0600`, `O_NOFOLLOW | O_CLOEXEC`,
  atomic rename) — never to the microSD card — and start as *unverified* on
  restart until re-checked with the server. RAM-only fallback is used when
  internal storage is unavailable. Sensitive headers are stripped on
  cross-origin HTTP redirects, and expired CDN URLs retry at most once without
  logging out.
- **Current production status**: this firmware ships **without** an officially
  authorized V1 client contract and does **not** embed extracted APK secrets or
  impersonate Android (`flow-android`, `X-OS: android`, `okhttp/4.12.0`). On a
  real device, Online mode therefore reports *unavailable* honestly and never
  fakes login success or falls back to TSV/INI test playback. See
  [docs/nct-flow/README.md](nct-flow/README.md) for usage, rollback to v2, and
  host mock testing instructions.

## The podcast catcher (opt-in)

`podcastcatcher` and `nctflow` are opt-in modules that are never switched on by
an update, even for a device that is seeded as an existing install. `podcastcatcher`
fetches from the network and writes to the card on its own, and `nctflow` is an
experimental local Test Playback prototype, so both wait to be asked for.

It reads `feeds.txt` on the card -- one feed address a line, `#` for comments --
whenever Wi-Fi joins a network, and once at start-up if the radio is already
up. Each feed's new episodes are downloaded into the same `Podcast` folder the
Podcasts page downloads into, so they appear under **Saved podcasts** and play
with the podcast controls. As an episode plays its position is bookmarked
per file, so opening it again carries on where it was left; hearing it to the
end clears the bookmark and marks it heard like any other episode.

```text
# feeds.txt, in the root of the card
# One feed per line. Blank lines and lines starting with # are ignored.
https://feeds.example.com/show.rss
https://example.org/other.xml
```

The first check of a feed takes its newest `max_episodes` (default 3) and
records the rest as seen, so adding a feed with years of back catalogue does
not fill the card. Later checks take only what is new and retry a failed
download on the next connection, up to three times. A feed removed from
`feeds.txt` is forgotten with its episode records.

The settings live in `[podcast_catcher]` of `device_config.ini`:

```ini
[podcast_catcher]
feeds_file = feeds.txt      ; on the card, relative to its root
max_episodes = 3            ; newest episodes taken per feed, per check
auto_bookmark = true        ; remember where each episode was left
min_free_mb = 200           ; stop rather than fill the card
```

The module needs the **Podcasts** module as well: that is the page the
downloaded episodes are shown on. With either module off, nothing runs.

## Fresh installs and existing devices

Seeding happens once, at start-up, in `addons_seed()`:

- **Fresh install** (no language chosen yet): the lean set applies. The DSP
  modules the player has always run (`eq`, `peq`, `mseb`, `mono`, `soundfield`,
  `crossfeed`, `channel_balance`, `volume_limit`) and `subsonic` start on.
  Everything else starts off. The first-run hint is shown once.
- **Existing device** (updated firmware): every module stays on, so nothing
  disappears after an update. No hint is shown.

After seeding, the stored choice is only changed from the Plugins page.

## The first-run hint

On a fresh install, a notice card titled **Plugins** appears about a second
after the main menu opens. It explains the lean defaults and where to switch
modules on. The flag `[system] plugins_notice_shown` is written before the card
is shown, so it never returns.

## Configuration

Switches live in the `[addons]` section of `device_config.ini`:

```ini
[addons]
seeded = true
tidal = false
calculator = true
```

A missing key means off, except for the defaults above. An unknown id is always
treated as on, so a misspelt name cannot quietly remove a feature.

## Adding a module

1. Add a row to `ADDONS[]` in `addons.c`. Pick the section and give it a note key.
2. Add the default in `addon_is_default_on()` only if it should start on for a
   fresh install.
3. Add the note and label keys to every `sonix-packer/assets/V1/usr/resource/sonix/language/*.ini`
   file. The Plugins page will show the raw key until they exist.
4. At each place that builds the module, ask `addons_enabled("<id>")` first.
   The page that hosts a row or tile does the check, so the module's own code
   never needs to know about the list.
5. Test with the main menu and Plugins test binaries (see below).

## Files

- `sonix-player/src/system/addons/addons.h`, `addons.c`: the list, the switches and seeding.
- `sonix-player/src/gui/settings/plugins.c`, `plugins.h`: the Settings → Plugins page.
- `sonix-player/src/gui/shell/gui.c`: seeding at the start of `gui_init`, and the first-run hint.
- `sonix-player/tests/ui/test_main_menu.c`, `test_tools_pages.c`: seed as an existing device before checking gated pages.

## Limits

- Switching a module off does not free memory already in use until the restart.
- If every streaming service is off, the Streaming tile still opens an empty page.
  The main menu keeps its six tiles, so the tile is not hidden.
- Layouts (the `layout_*` switches of upstream) are not part of this system.
