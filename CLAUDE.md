# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Build System

Meson with strict flags (`c_std=c11`, `warning_level=2`, `werror=true`).

```bash
meson setup build
meson compile -C build
./build/lyrics              # binary is renamed to wshowlyrics on install
```

The installed binary is `wshowlyrics`; locally it is `build/lyrics`. Always rebuild with `werror=true` in mind — any new warning breaks the build.

On NixOS, `nix-shell` (root `shell.nix`) provides all build/fuzz deps — enter it first, then run the meson commands above. It sets `hardeningDisable = [ "fortify" ]` because nixpkgs injects `-D_FORTIFY_SOURCE=2`, which warns under the default debug (`-O0`) build and `werror=true` promotes that to an error.

### Fuzz Targets

Parsers (LRC/LRCX/SRT), the MPRIS-URI percent-decoder (`url_decode`) and the reading of lrclib/iTunes response bodies (`lrclib`) have libFuzzer + ASan targets. Build separately with clang:

```bash
# ASan build (default — runtime memory error detection)
CC=clang meson setup build-fuzz -Dfuzzing=true
meson compile -C build-fuzz
./build-fuzz/fuzz_lrc fuzz/corpus/lrc/ -max_total_time=60

# Valgrind-compatible build (ASan disabled — they conflict)
CC=clang meson setup build-valgrind -Dfuzzing=true -Dfuzz_sanitizer=none
valgrind --leak-check=full ./build-valgrind/fuzz_lrc fuzz/corpus/lrc/
```

Fuzz sources are in `fuzz/`, seed corpora in `fuzz/corpus/{lrc,lrcx,srt,url_decode,lrclib}/`. The parser targets share `parser_sources` with the main binary; `fuzz_url_decode` links only the self-contained `src/utils/url/url_utils.c` (no parser deps); `fuzz_lrclib` links `src/utils/json/json_utils.c` and `src/provider/lrclib/lrclib_response.c` - what reads a response body is kept in that file, apart from the libcurl code in `lrclib_provider.c`, so that it can be fuzzed (#71). A new fuzz target also goes into the `for name in ...` loop of `build:fuzz` in `.gitlab/actions/build.yml`. See `meson.build`.

**`-Dfuzzing=true` builds only the fuzz targets.** `meson.build` defines them before any `dependency()` lookup and ends with `subdir_done()`, so a fuzzing build needs nothing but the compiler and never builds `lyrics`. CI's `build:fuzz` relies on this to install only the clang toolchain on `debian:stable-slim` (#29). Keep the parsers (and `constants.h`, which they include) free of external headers — `cairo_set_source_u32` lives in `render_common.h` for that reason. Alpine is not an option for that job: its LeakSanitizer reports a libFuzzer-internal allocation as a leak at exit even for an empty target, so every run fails.

## CI/CD: GitLab Primary, GitHub Mirror

**Source of truth is the self-hosted GitLab** (`origin` → `gitlab.gggames.synology.me/wshowlyrics/wshowlyrics`); `downstream` (`github.com/wshowlyrics/wshowlyrics`) is an auto push mirror — never push it manually. Use `glab` instead of `gh` for MRs.

**Public artifact URLs point at the GitHub mirror**, not at `origin`. Packaging metadata (`URL`, `Homepage`, `Vcs-Git`, `Source`) and every source-tarball fetch in `.gitlab/actions/publish.yml` use `github.com/wshowlyrics/wshowlyrics`, so end users (AUR/COPR/PPA/NUR) never depend on the self-hosted instance being reachable. Keep it that way when adding publish steps.

- **GitLab CI** (`.gitlab-ci.yml` + `.gitlab/actions/*.yml`) handles build, security (gitleaks, semgrep), package (AUR/PPA/COPR), publish (NUR, releases).
- **GitHub Actions** (`.github/workflows/coverity-scan.yml`) runs Coverity Scan only — Coverity is GitHub-only.
- Pipeline rules trigger on: `RUN_ALL=true`, version tags `v*.*.*`, MRs, or master pushes.

### Runners: the Synology Host Runs an Old Kernel

Jobs land on one of three runners, and the split is not cosmetic.

| Runner | Executor | Jobs |
|---|---|---|
| Synology instance runner | docker | everything untagged |
| `nix-build` (HM-iMac, NixOS) | **shell** | `publish:nur-unstable`, `publish:nur-stable` |
| `docker-modern` (HM-iMac, rootless docker) | docker | `package:deb`, `package:rpm`, `package:appimage`, `publish:ppa:jammy`, `publish:ppa:noble`, `publish:ppa:resolute` |

Both HM-iMac runners are project runners with `run_untagged: false`, so only jobs
carrying their tag go there. The `docker-modern` runner is a user service without
linger: while nobody is logged in on HM-iMac its jobs sit **pending, not failed**,
and a tag release waits at those jobs. Only jobs that actually hit the Synology
host's limits are routed to it (#13, peter/desktop/nix-configurations#100);
everything else keeps the always-on Synology runner.

The Synology host runs **kernel 4.4.302+**. Containers share the host kernel, so
anything that installs its **own seccomp filter inside the container fails there**
with `EINVAL`, no matter what image or `security_opt` is used — `seccomp=unconfined`
does not help, because the failure is nix/pacman's own `seccomp()` call being
rejected, not Docker's profile. The old kernel and the host's speed are baked into
the CI files:

- **pacman jobs must disable its sandbox before the first `pacman` call.** Every
  such job does `sed -i '/^\[options\]/a DisableSandbox' /etc/pacman.conf` first
  (`build:makepkg`, `publish:aur-git`, `publish:aur-stable`). Omit it and the job
  dies on `pacman -Syu` with `error restricting syscalls via seccomp: 22!`.
- **nix jobs cannot run there at all.** They are tagged `nix-build` and run on the
  NixOS host instead, where nix is native. `filter-syscalls = false` would also
  work around it, but routing to a modern kernel is preferred.
- **Syscalls newer than 4.4 return `ENOSYS`, and not every tool falls back.**
  Fedora 44's tar extracts with `openat2(RESOLVE_BENEATH)` (kernel 5.6), so
  `rpmbuild` `%prep` fails there with `Cannot mkdir: Function not implemented`;
  `package:rpm` therefore runs on `docker-modern` with `fedora:latest`. Before
  moving an image-bumped job back to Synology, run it locally under a seccomp
  profile that returns errno 38 for post-4.4 syscalls (`openat2`, `clone3`,
  `fchmodat2`, `faccessat2`, ...) — `statx` and the `fs*` mount calls cannot be
  blocked because runc itself needs them.
- **Fedora 45 cannot install packages there at all.** Its systemd sysusers
  scriptlets fail with `Failed to chase '/usr/lib/sysusers.d': Protocol driver
  not attached`, and even `copr-cli` alone pulls in a package that runs one
  (`unbound-libs`). A container-wide profile does not reproduce it, since that
  needs `statx` blocked; a filter on the process inside the container does.
  `libseccomp-python` on Fedora can load one before `exec`ing `dnf` (#48). The
  COPR jobs avoid Fedora entirely: they run on `alpine:latest` and upload only
  the `.spec`, and COPR fetches `Source0` from the GitHub mirror itself.
- **Heavy apt installs nearly exhaust the Synology runner's 1h limit** (its
  `maximum_timeout` is 3600, so a job-level `timeout:` cannot raise it): deb,
  AppImage and the jammy and noble PPA jobs took 3454–3520 s there (#13), which
  is why they run on `docker-modern`.

Jobs that run `git` against the checkout also need
`git config --global --add safe.directory "$CI_PROJECT_DIR"` — the build directory
is owned by a different uid than the job user (`fatal: detected dubious ownership`,
exit 128).

**The `nix-build` runner is a shell executor**, so for those two jobs:
`image:` is ignored (don't add one), the script runs on the real host with the
runner service's PATH (git, nix, coreutils, gnused, gnugrep, tar, gzip, xz, openssh
— but **no `findutils`**), and the build directory is reused between runs, so a
clone target is `rm -rf`'d before `git clone`. Never install packages there
(`nix-env -i` would mutate the actual machine's profile on every nightly).

**GitHub release binaries are x86_64 only.** The arm64 deb/rpm/AppImage jobs were
removed (wshowlyrics#11): across 65 releases the arm64 and x86_64 download counts
matched exactly for 65 of 76 asset pairs — whole-release scrapers, not people — and
the human-attributable aarch64 residue was 2 downloads. Rebuilding them would also
need a runner nobody has: the Synology host cannot register binfmt emulation (the
`binfmt_misc` `F` flag needs kernel 4.8).

aarch64 users are still served, because every other channel builds on its own
side from source: AUR (`arch=('x86_64' 'aarch64')`), COPR (`fedora-*-aarch64`
chroots), the Launchpad PPA (arm64 enabled) and NUR (`platforms.linux`). Those
architecture lists live outside this repo — in the AUR PKGBUILDs, the COPR project
settings, the PPA settings and `nur-packages` — so nothing here needs to change
to keep them.

## Issue Labels

**The judging rules live in the label descriptions** — read `glab label list` before
labelling. This section only records the axis structure that does not fit in one
description. The scheme mirrors `peter/desktop/nix-configurations` (its CLAUDE.md
"라벨 체계"), but the two sets do not sync — that one lives in the `peter` group.

**Two layers since the move to the `wshowlyrics` group (#37, #39).** Every label in
the table below is a **group label** of `wshowlyrics`, shared with any other repo
there (e.g. the planned QEMU bridge), except `component:*` and `packaging:*`: those
stay **project labels**, because they name this repo's code and channels; another
repo in the group adds its own. `glab label list` shows both layers, so lookup is
unchanged. Because group label descriptions render in every repo, example issue
references in them use the full path (`wshowlyrics/wshowlyrics#9`), not `#9`.

| Axis | Labels | Nature |
|---|---|---|
| Type | `bug` · `enhancement` · `refactor` · `documentation` · `discussion` | |
| Triage | `need-triage` | Remove once any `priority::*`, `hold::*`, `blocked:*` or `wontfix` is set |
| Priority | `priority::urgent`/`high`/`medium`/`low` | **Decision** — when to do it. Not set while `blocked:*`/`hold::*` |
| Severity | `severity::critical`/`major`/`minor`/`trivial` | **Fact** — how bad it is. `bug` only; does not remove `need-triage` |
| Why stopped | `blocked:upstream`/`prereq` · `hold::decision`/`evidence` | Outside reason / our own reason |
| Diagnosis | `confirmed::repro` → `confirmed::cause` | Never both |
| Area | `ci` · `security` · `packaging:<channel>` · `component:<area>:<name>` | Multiple allowed |
| Follow-up | `need-verify` · `stale` · `pinned` | Landed, effect unchecked · body no longer matches reality · keep for reference |

- **`::` vs `:` is deliberate.** The instance is EE, so `key::value` is mutually
  exclusive. Use `::` only where one value per issue is the rule; anything that can
  hit two values at once uses `:` (`blocked:*`, `packaging:*`, `component:*`).
  `component:provider:lyrics:lrclib` and `component:provider:album_art:itunes` are a
  real example — 12 of 33 commits touching either touched both (shared curl/json
  helpers).
- **Provider components say what they fetch** (#27): `component:provider:lyrics:*`
  (`lrclib`, `local`) and `component:provider:album_art:*` (`itunes`).
- **Translator components name the affected providers, not the shared code.** A bug
  in `src/translator/common/` gets `component:translator:claude`/`gemini`/`openai`
  (and `deepl` only if its path is hit). `component:translator:llm` is reserved for
  the not-yet-introduced provider abstraction and future LLM providers (#2).
- **`tools/` gets `component:tools:*`, one per feature** (#27): `furigana`
  (`add_furigana.py`, `add_furigana_ai.py`, `restore_ruby.py` — all handle ruby markup),
  `youtube` (`tag_youtube_media.py`, `link_spotify_lyrics.py`) and `subtitle`
  (`retime_srt.py`, `convert_vtt_to_srt.py` — subtitle timing and format). Scripts of
  one feature share code, so a change hits both; a change across features (e.g. a
  shared ruby helper also used by `retime_srt.py`, #42) carries both labels.
  Not `component:translator:*`, even when a script calls the same LLM APIs (#26):
  those labels mean the app's `src/translator/`.
- **`packaging:*` makes it ours.** A channel-specific failure (e.g. NixOS not enabling
  the user unit, #4) is a `bug` even when the root cause is the distro's design,
  because the channel is one we publish.
- **Leave the reason in a comment** when setting `severity::*`/`confirmed::*`
  (evidence) or `hold::*`/`blocked:*` (release condition). `blocked:prereq` also gets
  an `is_blocked_by` link.
- **`need-verify` is for "done, not yet confirmed"**, so an issue whose fix has landed
  does not sit open with nothing to say what is left (#16 and #17 did, until 6b48afd
  had long since removed their cause). Its comment names the commit, *when* to check
  (a date, or a trigger such as the next tag release when the jobs involved only run
  there, as in #30) and *what* closes it. Unlike `hold::*` it keeps `priority::*`.
- **Weight is a field, not a label, so its scale lives in #40** (group-wide, pinned):
  1·2·3·5, nothing at 8 or above (split into Tasks first). It measures **size only** —
  verification cost and uncertainty, not line count; a CI change that only a tag
  pipeline can confirm is bigger than the same edit checked by a local build. Leave it
  blank on parents (epics, #28, #37 — summing both counts the work twice),
  `blocked:*`/`hold::*`, `discussion` and `stale` issues. A `need-verify` issue
  carries the size of the check (usually 1), not of the landed fix. No iterations yet.
- **Rename via REST, not `glab label edit --new-name`** (it reports success but does
  nothing): `glab api projects/29/labels/<id> -X PUT -f new_name='...'` for a project
  label, `glab api groups/76/labels/<id> -X PUT -f new_name='...'` for a group label.
  Issues keep the label across a rename.

## Release Process

Version strings live in two places and **must be synced before tagging**:

1. `meson.build` line 4: `version: 'X.Y.Z'`
2. `src/constants.h`: `#define USER_AGENT_STRING "wshowlyrics/X.Y.Z (https://github.com/wshowlyrics/wshowlyrics)"`

```bash
sed -i "0,/^\tversion: '[^']*'/s//\tversion: 'X.Y.Z'/" meson.build   # anchored: must not touch meson_version
sed -i 's|"wshowlyrics/[0-9][0-9.]*|"wshowlyrics/X.Y.Z|' src/constants.h   # version only: the home page URL after it stays
git commit -am "chore: Bump version to X.Y.Z"
git tag -s vX.Y.Z -m "Release vX.Y.Z"
git push origin master --tags
```

Tagging triggers downstream package workflows (AUR `wshowlyrics`, PPA, COPR stable, NUR `default.nix`). Non-tag master pushes trigger nightly publishes (COPR nightly, NUR `unstable.nix`).

Pushing master and the tag together is safe. The master and tag pipelines then run at the same time, and two things are handled in CI:

- **`resource_group: nur-packages`** serialises `publish:nur-unstable` and `publish:nur-stable`. Both push to the same repo; each clones only after taking the lock and edits a different file, so order does not matter.
- **Tag jobs that use the GitHub mirror wait until it has the tag *at this pipeline's commit*** (`nur-stable`, `copr-stable`, `aur-stable`, `github-release`), via the shared `.wait-github-tag` snippet in `.gitlab-ci.yml` (`git ls-remote` incl. `^{}`, up to 10 minutes). Existence alone is not enough — a stray same-name tag would pass and the job would package the wrong commit. `github-release` must never run early: `gh release create` would itself create the tag on GitHub from the default branch. `nur-unstable` fetches by commit SHA, so it only retries the fetch.

## Code Architecture

### Two-Tier Lyrics Provider Chain

`src/provider/lyrics/lyrics_provider.c` searches local files first (same dir as music file → `$XDG_MUSIC_DIR` → `~/.lyrics/` → `$HOME`), then `src/provider/lrclib/lrclib_provider.c` falls back to lrclib.net. **URL decoding is mandatory** for MPRIS file URIs (Korean/Japanese/Unicode paths). Online provider only accepts synced lyrics — plain text is dropped to keep sync intact.

If `[lyrics] extensions` in settings.ini is empty, local search is skipped entirely.

**lrclib requests are classified, and only failures that may pass are retried** (#22). `lrclib_fetch` in `lrclib_provider.c` is the one place a request is made: 200 is `LRCLIB_OK`, 404 `LRCLIB_NOT_FOUND`, another 4xx `LRCLIB_REJECTED` (no retry, but the search API is still asked), and 5xx/429/timeouts/connection errors are retried - three failed attempts per lookup, shared by the exact match (`/api/get`) and the search (`/api/search`), waiting 1 s then 3 s or the server's `Retry-After` if longer (and not at all if it asks for more than 5 s). When the exact match ends without an answer the search is skipped: it is the same server. The waits use `thread_cancel_sleep_ms`, so a track change ends them. `lrclib_lookup` returns the outcome rather than a bool so that a future negative cache (#10) can remember "not found" and never "could not ask". A search result or a cached file is used only within `LRCLIB_MAX_DURATION_DIFF_MS` (5 s) of the track's length (#71); the cache file records that length as `[length:mm:ss]`.

To test the failure paths, build with `meson setup build-mock -Dlrclib_mock_port=8071`: that binary sends lrclib requests to `http://127.0.0.1:8071` (and says so at startup). It is a build-time switch only - there is deliberately no run-time way to redirect the provider. `tests/lrclib-mock/run.sh` plays silent tracks against `tests/lrclib-mock/mock.py`, a server that answers 503, 429, 400, 404 or an oversized body depending on the track title, and prints for each case what to expect; it is read by eye, not asserted, and is not part of CI (it needs a Wayland session, mpv and playerctl). It expects the log wording and the waits of `lrclib_fetch`, so change the two together. `tests/` is for development only - `tools/` holds what users run on their lyrics.

### Parsers — All Live Under `src/parser/lrc/`

Despite the directory name, **`src/parser/lrc/` holds LRC, LRCX, and the shared `lrc_common.c`**. Only SRT lives elsewhere (`src/parser/srt/`). General parser helpers (ruby/timestamp parsing) are in `src/parser/utils/parser_utils.c`.

| Format | File | Segment type | Timing |
|--------|------|--------------|--------|
| LRC    | `parser/lrc/lrc_parser.c`   | `ruby_segment` | line-level |
| LRCX   | `parser/lrc/lrcx_parser.c`  | `word_segment` | word-level + unfill |
| SRT    | `parser/srt/srt_parser.c`   | `ruby_segment` | line + end time |

**Format detection is by extension, not content** (`is_lyrics_format(state, ".lrcx")` in `main.c`). A `.lrc` containing word timestamps will not get karaoke rendering.

Ruby/furigana syntax `主{ふり}` is parsed by `parse_ruby_segments` / `parse_word_segments_with_ruby` in `parser_utils.c` and works in all formats. SRT/VTT also support inline `{translation}` lines (no API needed).

### Core Data Structures (`src/lyrics_types.h`)

- `struct lyrics_line` holds **either** `segments` (LRCX `word_segment*`) **or** `ruby_segments` (LRC/SRT `ruby_segment*`) — never both. Free both branches when cleaning up.
- `struct lyrics_data` owns translation thread state via atomics (`translation_in_progress`, `translation_should_cancel`, `translation_thread_active`) plus `pthread_t translation_thread`.
- `ruby_segment` and `word_segment` both carry a `translation` slot (per-segment, used by inline SRT/VTT translation).

### Rendering Pipeline — Files Are NOT Under `core/rendering/`

Only the orchestrator lives there:
- `src/core/rendering/rendering_manager.c` — coordinator, format detection, frame composition
- `src/utils/render/word_render.c` — LRCX karaoke progressive fill
- `src/utils/render/ruby_render.c` — LRC/SRT with furigana positioning
- `src/utils/render/render_common.c` — shared utilities (background, plain text)
- `src/utils/render/render_params.h` — shared render parameter struct

Wayland surface lifecycle is split:
- `src/utils/wayland/wayland_manager.c` — connection lifecycle, reconnection (`wayland_manager_reconnect_full`), event dispatch
- `src/utils/wayland/wayland_init.c` — surface init wrapper called from `main.c`

To hide the overlay (e.g. during an instrumental break), `rendering_manager_render_transparent` attaches a **fully-transparent cleared buffer** rather than `wl_surface_attach(NULL)`. Attaching NULL unmaps the layer surface, and compositors (KWin, and wlroots' layer-shell on Hyprland/Sway) do not reliably re-map or restore position when a buffer is re-attached afterwards — the overlay would stay gone. Keeping the surface mapped with a cleared buffer works uniformly across compositors (no per-compositor detection).

### Translation System (Async)

`src/translator/{openai,deepl,gemini,claude}/` — all share `src/translator/common/translator_common.c` for caching, language detection, ruby stripping, and last-line extraction (handles AI over-explanation where the model wraps the translation in commentary).

- **LRC only** for API-based translation. LRCX (word-level timing) and SRT/VTT (own subtitle format) are excluded.
- Translation runs in a pthread; check `translation_in_progress` before reading per-line `translation` fields, and set `translation_should_cancel = true` then `pthread_join` when loading new lyrics.
- **Cache lives at `~/.cache/wshowlyrics/` (or `$XDG_CACHE_HOME/wshowlyrics/`)** — JSON keyed by `{md5}_{lang}` for partial resume across runs. Cleared via `--purge=translations`.
- `is_already_in_language()` (`src/utils/lang_detect/lang_detect.c`) skips API calls when text is already in target language. Uses libexttextcat if available (optional dep, gracefully degrades).
- Rate limit format is intuitive: `200` (ms), `5s`, `10m` (10 req/min).

### MPRIS, Monitoring, D-Bus Control

- `src/utils/mpris/mpris.c` — uses `playerctl` to extract metadata and playback position, tracks file changes to trigger re-search. `parse_metadata_from_dict` is also the **one place a title loses its media file extension** (`strip_title_extension`): a title that is exactly the file name of a `file://` `xesam:url` (mpv reports that for a file with no title tag) loses whatever extension it has; any other title loses only an extension on the list in `strip_media_extension` (`src/utils/string/string_utils.c`), because a real title may contain a dot (`Mr.Children`, `Ver.2`). Every consumer — lyrics search, LRCLIB/iTunes queries, the notification, the art cache key — gets that title, so do not strip extensions again downstream; a title from a lyrics file's `[ti:]` tag is used as written.
- `src/monitor/file_monitor.c` — MD5-based hot-reload. The config file is read on the main thread (`file_monitor_check_and_reload`). **The lyrics file is never touched from the main thread**: it can sit next to the music on a network mount, and a mount that stops answering blocks `stat()`/`read()` uninterruptibly, which froze the overlay (#62, #69). `src/monitor/lyrics_file_watch.c` is a detached thread that stats and checksums the on-screen lyrics file every 2 s; the main loop only tells it the path (`lyrics_file_watch_set`, every tick) and reads the last status (`lyrics_file_watch_get`) for the change check (`file_monitor_reload_if_changed`) and for the "file is gone" check in an instrumental break. No status (just loaded, or the file system is not answering) means "assume nothing changed". Do not add file calls on `lyrics.source_file_path` or the track URL to the main thread.
- `src/utils/dbus_control/dbus_control.c` — exposes `org.wshowlyrics.Control` D-Bus service used by the `wshowlyrics-offset` shell helper. Methods: `AdjustTimingOffset(int16)`, `SetTimingOffset(int16)`, `ResetTimingOffset()`, `ToggleOverlay()`, `SetOverlay(bool)`. Range −10000..+10000 ms; session offset auto-resets on track change, global offset comes from `[lyrics] global_offset_ms`.
- `src/utils/lock/lock_file.c` — single-instance lock at `$XDG_RUNTIME_DIR/wshowlyrics/wshowlyrics.lock` (path provided by `src/utils/runtime/runtime_dir.c`).

### System Tray

`src/user_experience/system_tray/system_tray.c` uses libappindicator-gtk3 to publish an SNI tray icon. Album art fallback chain: per-track cache (`~/.cache/wshowlyrics/album_art/{md5}.png`) → MPRIS `mpris:artUrl` → local file embedded cover (`extract_embedded_cover`) → local video thumbnail (`extract_video_thumbnail`) → iTunes Search API (`src/provider/itunes/itunes_artwork.c`) → default theme icon. The two `ffmpeg`-based local steps extract from `xesam:url` and run before iTunes so a local track whose player omits `mpris:artUrl` (e.g. mpv) still resolves offline: the embedded step maps only the `attached_pic` stream (`-map 0:v -map -0:V`, so it never grabs a real video frame), and the thumbnail step centre-crops the frame at 20% of the track length (`mpris:length`; 3 s in if unknown) (`-map 0:V:0` + `crop,scale`) for video files with no embedded cover. `ffmpeg` is an optional runtime dep — both steps degrade to iTunes when it is absent. **Only the cache lookup runs on the main thread** (`system_tray_art_prepare`, which also copies the previous track's cache file when `mpris:artUrl` is unchanged, so an album's shared art is downloaded once); everything from `mpris:artUrl` on can block, so `prepare` returns a `struct tray_art_job` for the artwork worker to run (`system_tray_art_run`, started by `begin_art_fetch` in `lyrics_manager.c`), which only writes `{md5}.png` — `lyrics_manager_poll_art` applies it on the main thread (`system_tray_art_apply`) and then sends the track notification (#61). A track change drops the worker without waiting for it (#66). The job is opaque outside `system_tray.c`: the cache key, the cache path, the iTunes switch and which source the image came from never leave it (#63), so a new request field is added in `struct tray_art_request` and `art_job_new` only. Shared helpers: `resolve_local_media_path` (decode + `realpath` + regular-file check), `try_local_media_art` (runs the two ffmpeg steps on one resolved path; the thumbnail is tried only when the file has no cover, not when ffmpeg was stopped), `run_ffmpeg_extract` (spawn + exit/output verify + validated decode into the cache; kills ffmpeg when its lookup is dropped or after 10 s). Tray menu has track info, overlay toggle, timing offset submenu, and "Edit Settings" (needs `$EDITOR` and `$TERMINAL`).

### Configuration

Loaded from `~/.config/wshowlyrics/settings.ini`. If absent, copies from `/etc/wshowlyrics/settings.ini` (installed by meson); if that also fails, built-in defaults apply. CLI args override file. Config is hot-reloaded via MD5 checksum (`state->config_md5_checksum`).

Sections: `[display]`, `[lyrics]`, `[translation]`, `[monitor]`. See `settings.ini.example`.

### Help Text Is Fetched at Runtime

`--help` fetches `docs/help.txt` from GitHub raw at runtime (`display_detailed_help` in `main.c`) with a 5s timeout, falling back to a stub if offline. **Update `docs/help.txt` on master to change help output for installed users without rebuild.**

## Critical Code Patterns

### Free Both Segment Types

```c
if (line->segments) { /* word_segment list — LRCX */ }
if (line->ruby_segments) { /* ruby_segment list — LRC/SRT */ }
```

Both can have non-NULL `ruby` and `translation` strings.

### Cancel Translation Before Reload

```c
data->translation_should_cancel = true;
if (data->translation_thread_active) {
    pthread_join(data->translation_thread, NULL);
    data->translation_thread_active = false;
}
```

### Worker Threads Bind Their Cancel Flag

The three workers (lyrics fetch and artwork in `lyrics_manager.c`, translation in `translator_common.c`) call `thread_cancel_bind(&should_cancel)` once on entry (`src/utils/thread/thread_cancel.h`). The flag is thread-local, so there is nothing to clear and no setter to pair up on the main thread, which only sets the flag and joins (translation) or drops the worker (lyrics fetch and artwork - see below; `worker_handoff_enter` does the bind for those two). Anything that can block on a worker must watch it:

- a curl transfer: `curl_install_thread_cancel(curl)` in its `curl_easy_setopt` chain;
- a wait or poll loop: `thread_cancel_requested()` (the ffmpeg wait), or `thread_cancel_sleep_ms()` for a plain delay (the translation rate limit, a backoff before a retry).

A new worker thread that skips the bind is simply never cancelled - no error.

### The Lyrics Fetch and Artwork Workers Are Dropped, Not Joined

The lyrics search reads the music file's directory and the artwork lookup resolves the file and runs ffmpeg on it. That file can sit on a network mount; when the mount stops answering, the worker blocks in `stat()`/`open()`/`realpath()` and no flag reaches it. Joining it on a track change froze the overlay (#62, #68, #66). So both run as **detached** threads on a heap job that embeds a `struct worker_handoff` (`src/utils/thread/worker_handoff.h`): `struct lyrics_fetch_job` and `struct art_fetch_job` in `lyrics_manager.c`. The job is settled exactly once, by compare-and-swap: the worker's `worker_handoff_finish` hands the result to the main thread (which takes it in `lyrics_manager_poll_load` / `_poll_art` and frees the job), or the main thread's `worker_handoff_abandon` leaves the worker behind (`lyrics_manager_cancel_fetch` / `_cancel_art_fetch`; the worker frees the job when it returns). Whoever is told to free the job owns it alone from then on. Consequences to keep in mind:

- Everything the worker reads or writes lives in its job — never in `state`. Two workers of one kind can be alive at once (a dropped one and the current one), so their code paths must stay free of shared mutable state.
- Files they write appear complete or not at all, under names of their own until then: the lrclib cache file and every PNG (`save_png_private`) go through `fopen_private_tmp` / `fclose_into_place` (`file_utils.h`: a per-thread temporary name, renamed when complete); ffmpeg's scratch output is `extracted-art.<tid>.png`.
- A dropped lyrics search stops at its next file probe or provider boundary (`thread_cancel_requested()` in `try_load_lyrics_file` and `try_providers`); a dropped artwork lookup stops before reading a local art file or starting ffmpeg, and a running ffmpeg is killed.
- There is no search on the main thread, not even as a fallback: if the worker cannot be started the track simply has no lyrics (or the default icon).
- `lyrics_manager_cancel_track_work` blocks only on the translation thread, which does no file I/O on the track.
- Shutdown calls `lyrics_manager_shutdown` **before** `system_tray_cleanup`: it waits up to 2 s (`worker_handoff_wait_all`, one wait for all workers) for them to return before libcurl is torn down, then exits without a stuck one.

A new worker that can touch the track's file system should use `worker_handoff` rather than a joined thread.

### Plain Downloads Go Through `curl_setup_get`

Every GET into memory - lrclib, iTunes, the artwork download, the `--help` text - makes its handle with `curl_handle_new()` (never bare `curl_easy_init`: the TLS 1.2 floor is set there, once, for every handle including the translators') and sets it up with `curl_setup_get(curl, url, &buffer)` (`src/utils/curl/curl_utils.h`): TLS 1.2 or newer, our User-Agent, 10 s in all and 5 s to connect, redirects followed, the thread cancel flag watched, and **the body limited to the buffer's `max_size`**. `curl_memory_buffer_init` sets that to `CURL_RESPONSE_MAX_BYTES` (2 MiB); the artwork download raises it to 8 MiB. The limit is set as `CURLOPT_MAXFILESIZE` and also enforced in the write callback as the body arrives: libcurl before 8.4 (Ubuntu 22.04 has 7.81) applies the option to an announced length only. So an oversized body ends as `CURLE_FILESIZE_EXCEEDED` or `CURLE_WRITE_ERROR` depending on the libcurl - do not branch on which. Do not write another `curl_easy_setopt` chain for a GET - set what differs after the shared call (the help fetch shortens the timeout). The translators POST with their own buffer and callback (`translator_common.c`), which applies the same limit.

### Worker Threads Do Not Read the Config

Saving `settings.ini` makes the main thread `config_free()` and reload `g_config`, strings included. A worker that reads `g_config` while that happens reads freed memory, so each worker gets its settings **copied when it is started, on the main thread**: the lyrics search takes a `struct lyrics_search_options` (`lyrics_search_options_capture` in `start_fetch`, passed to `lyrics_find_for_track`; #67), the artwork job copies `enable_itunes` (`art_job_new`), the translation thread gets its strings in its thread arguments. Inside `lyrics_provider.c` the search's options are reached through the thread-local `t_options`, set for the length of `lyrics_find_for_track`. Known gap: the translation thread still reads three scalars (`max_retries`, `rate_limit_ms`, `cache_policy`) from the config.

### Unicode Paths from MPRIS

MPRIS gives `file:///` URIs with percent-encoding. Always URL-decode before opening (`extract_directory_from_url` and friends).

## Code Quality (SAST)

| Tool | Where | Trigger | Focus |
|------|-------|---------|-------|
| Gitleaks | GitLab CI | After build | Secrets in history |
| Semgrep | GitLab CI | After build | OWASP, C patterns (`p/security-audit`, `p/c`, `p/ci`) |
| SonarCloud | external | Every commit/MR | General quality, PR decoration |
| Coverity | GitHub Actions | Sundays 00:00 UTC | Race/deadlock, deep dataflow |

Dashboards:
- SonarCloud: https://sonarcloud.io/project/overview?id=wshowlyrics_wshowlyrics
- Coverity: https://scan.coverity.com/projects/wshowlyrics

### Querying SonarCloud Issues via API (no auth for public project)

```bash
# Top 10 by severity
curl "https://sonarcloud.io/api/issues/search?componentKeys=wshowlyrics_wshowlyrics&resolved=false&ps=10&s=SEVERITY&asc=false"

# Filter by type
curl "https://sonarcloud.io/api/issues/search?componentKeys=wshowlyrics_wshowlyrics&types=BUG&resolved=false"
curl "https://sonarcloud.io/api/issues/search?componentKeys=wshowlyrics_wshowlyrics&types=VULNERABILITY&resolved=false"
```

Quality Gate uses **"Previous version"** as new-code definition — release tagging is the cadence, not days.

### Marking Issues / Hotspots (Write API)

Token at `~/.config/sonarcloud/token` (chmod 600). Pass with `-u "${TOKEN}:"`. Required when bulk-marking false positives or Safe hotspots.

```bash
TOKEN="$(cat ~/.config/sonarcloud/token)"

# Issue: transition = wontfix | falsepositive | resolve | reopen
curl -u "${TOKEN}:" -X POST "https://sonarcloud.io/api/issues/do_transition" \
  --data-urlencode "issue=<key>" --data-urlencode "transition=falsepositive"
curl -u "${TOKEN}:" -X POST "https://sonarcloud.io/api/issues/add_comment" \
  --data-urlencode "issue=<key>" --data-urlencode "text=<reason>"

# Hotspot: resolution = FIXED | SAFE only (ACKNOWLEDGED is web-UI only — API rejects it)
curl -u "${TOKEN}:" -X POST "https://sonarcloud.io/api/hotspots/change_status" \
  --data-urlencode "hotspot=<key>" --data-urlencode "status=REVIEWED" \
  --data-urlencode "resolution=SAFE" --data-urlencode "comment=<reason>"
```

**Standing marking policy** (apply when issues recur, e.g. project-key reanalysis):

| Rule | Disposition | Reason |
|---|---|---|
| `c:S107`, `c:S995` in events/wayland_events, system_tray, dbus_control, shm, wayland_manager | wontfix | External callback signatures (Wayland/GTK/GDBus) — parameter list fixed by framework |
| `c:S995` on a function that edits the string in place through a pointer derived from the parameter (`strip_media_extension`, `strip_file_extension` in string_utils.c: `*dot = 0` via `strrchr`) | falsepositive | The parameter is written through; pointer-to-const would be wrong |
| `c:S4423` (weak TLS) on any `curl_easy_setopt` site | falsepositive | Code explicitly enforces `CURL_SSLVERSION_TLSv1_2` |
| `c:S3519` parser_utils.c UTF-8 backwards iter | falsepositive | `NOSONAR` + defensive bounds check already in place |
| `c:S5813` `strlen` hotspot | SAFE | Inputs are NULL-terminated by call sites (Phase H verified) |
| `c:S5849` permission/capability hotspot | SAFE | Verified in Phase S (uses `g_spawn_async`, no shell injection) |
| `c:S4790` MD5 hotspot in file_utils | SAFE | Cache key / change detector only, no cryptographic use |
| `c:S5332` HTTP hotspot in system_tray.c | SAFE + acknowledgement comment | URL is external (MPRIS / iTunes CDN); cannot enforce HTTPS without breaking compatibility. API does not accept ACKNOWLEDGED resolution, so use SAFE with explicit note |
| `c:S1820` `lyrics_state` 42-field struct | **do not mark — fix in code** | Real refactor (split into sub-structs) |

### Commit Format for SAST Fixes

```
fix: <brief description>

<explanation>

Changes:
- <change 1>
- <change 2>

Benefits:
- <benefit 1>
- <benefit 2>

Fixes: SonarCloud issues <key1>, <key2>      (or: Coverity defect CID-12345)
```

Always include the issue keys for traceability.

## Testing

```bash
# Same-name lyrics file beats everything else
cp song.mp3 ~/test-lyrics/
cp song.lrc ~/test-lyrics/
mpv --force-window=yes ~/test-lyrics/song.mp3
./build/lyrics
playerctl metadata                    # verify MPRIS data
playerctl metadata -f '{{position}}'  # microseconds
```

See `docs/TESTING.md` for the Unicode-path scenarios.

## Dependencies

**Build**: cairo, pango, pangocairo, fontconfig, wayland-client, wayland-protocols, libcurl, openssl, json-c, libappindicator-gtk3 (`appindicator3-0.1`), gdk-pixbuf-2.0, gio-2.0, librt, meson, ninja. Optional: libexttextcat (language detection).

**Runtime**: playerctl, a `wlr-layer-shell` compositor (Sway, Hyprland, KDE Plasma 5.27+). Optional: `ffmpeg` (extracts embedded cover art from local files for the tray icon; without it that fallback step is skipped).

## Helper Scripts

- `wshowlyrics-offset` — D-Bus client for timing offset and overlay toggle (installed to `bindir`).
- `tools/add_furigana.py` — offline furigana (pyopenjtalk readings over pykakasi structure; `--regenerate` rebuilds existing files). `tools/add_furigana_ai.py` — optional cloud-LLM overlay. `tools/restore_ruby.py` — puts braces back on readings left inline by a copy-paste (`僕ぼく達たち` → `僕{ぼく}達{たち}`), keeping the source's readings; run it **before** the two above, which would keep the inline kana as text (`僕{ぼく}ぼく`). `--ref <plain lyrics>` aligns against the reading-free text and is exact; without it a split must read back in both pyopenjtalk and pykakasi (pyopenjtalk alone fills in missing okurigana: `求て` → もとめて), and jukujikun like `身体からだ` are reported for a hand fix. `tools/retime_srt.py` — copies cue timings from a reference SRT (a YouTube subtitle, via `yt-dlp --write-subs`) onto a draft SRT by character alignment of one text line per block (default: the translation), so the two may split lines differently; only timestamps change. `--romaji` matches a romaji-only subtitle by romanising the draft line with pykakasi (`tools/furigana-shell.nix`). For a cover timed from the original MV, `--audio` measures the offset between the two uploads (per 30 s window, so a re-arranged cover shows as drift) to pass as `--offset`. `tools/convert_vtt_to_srt.py` — VTT→SRT. All content-prep helpers (not built/installed); NixOS deps via `tools/furigana-shell.nix`.
- `tools/tag_youtube_media.py` — tags `Title [VideoID].mkv` with title/artist/album so the LRCLIB search is not title-only (wshowlyrics#17 on GitHub). Searches iTunes (JP names written) with YouTube Music's track/artist from `yt-dlp`, else with the video title, accepting a song only when its names verify against that source (never guessed from the channel alone); Spotify is an opt-in second catalogue (`SPOTIFY_CLIENT_ID`/`SPOTIFY_CLIENT_SECRET`). Written with `mkvpropedit`. It writes the TITLE tag and **deletes the segment title**: mpv joins the two as `A / B` in `xesam:title`. Deps via `tools/youtube-tag-shell.nix`; use `--dry-run` first.
- `tools/link_spotify_lyrics.py` — links those files' lyrics into `~/.lyrics` as `<artist> - <title>.<ext>` under the names **Spotify reports over MPRIS**, so they are found while playing on Spotify (its URL is not a local file, so only title patterns apply). Those names belong to the release the account's market plays (`--market`, default KR), which can be an international one with different names from the Japanese release (`RESPAWN!!` vs `リスポーン!!`) — the same name in another language is *not* the same track ID, so the tool finds the JP release from the mkv tags and follows its **ISRC** to the market's release. Link names use the first artist and `_` for `/\:*?"<>|`, as `lyrics_provider.c` does. Drafts (`~/.lyrics/drafts/`, or `.lrc` without real timestamps) are never linked. `--rename` renames non-Japanese file names to the Japanese title. Needs Spotify credentials.
