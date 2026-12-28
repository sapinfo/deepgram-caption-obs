# CLAUDE.md - Deepgram Captions OBS Plugin

## Project Overview
OBS Studio plugin providing real-time speech-to-text captions using Deepgram Nova-3 API.
Single-file C++ plugin (`src/plugin-main.cpp`) with WebSocket streaming.

## Tech Stack
- **Language**: C++17
- **Build**: CMake 3.28+ / Xcode (macOS) / VS 2022 (Windows) / Ninja (Linux)
- **OBS SDK**: 31.1.1 (via buildspec.json auto-download)
- **Dependencies**: IXWebSocket v11.4.5 (WebSocket), nlohmann/json v3.11.3, TLS: mbedTLS from obs-deps (macOS `@rpath` dylibs shipped inside OBS.app / Windows static) or distro OpenSSL (Linux)
- **Platforms**: macOS (arm64 + x86_64), Windows (x64), Ubuntu (x86_64)

## Build Commands
```bash
# macOS local build
cmake --preset macos
cmake --build --preset macos

# Install to OBS (testing only, remove afterwards: see Important Conventions)
cp -R build_macos/RelWithDebInfo/deepgram-caption-obs.plugin \
  ~/Library/Application\ Support/obs-studio/plugins/

# Clean rebuild (after adding/removing source files)
rm -rf build_macos && cmake --preset macos

# Release (manual, GitHub Actions is disabled for this repository)
# 1. bump version in buildspec.json, commit, push
# 2. per arch (arm64, x86_64), in a build directory of its own:
cmake --preset macos -B <build> -DCMAKE_OSX_ARCHITECTURES=<arch>
cmake --build <build> --config Release
cmake --install <build> --config Release --prefix <stage>   # writes <stage>/deepgram-caption-obs.pkg
# 3. rename to deepgram-caption-obs-x.x.x-macos-<arch>.pkg
# 4. git tag x.x.x && git push origin x.x.x && gh release create x.x.x <pkg files>
```

## CI/CD
- **GitHub Actions is turned off** in the repository settings (owner's decision, 2026-12-27). Don't re-enable without asking. The workflow files are kept but do not run, so releases are built locally.
- **Codesigning**: Not configured. Builds are unsigned.

## Key Architecture Decisions
- Single source file (`plugin-main.cpp`) - all plugin logic in one file
- Uses OBS built-in text source (`text_ft2_source_v2` / `text_gdiplus`) for rendering
- Audio: OBS float32 48kHz -> int16 16kHz downsampled -> WebSocket binary to Deepgram
- Deepgram auth via HTTP Authorization header (not JSON body like Soniox)
- Deepgram config via URL query parameters (not initial JSON message)
- Threading: `control_mutex` serializes start/stop/test/update/destroy (UI vs hotkey thread). WS callbacks read only the `session` snapshot taken at start, never `settings`; text style is behind `style_mutex`, caption state behind `text_mutex`. Stop order: remove audio callback → join tick thread → stop websocket
- Test Connection uses its own `test_websocket` and is ignored while captioning. Never call `ix::WebSocket::stop()` from its own callback (self-join → abort) or from a detached thread (races with destroy); use the non-blocking `close()`
- Tick thread (250ms): KeepAlive after 4s without sending, one `Finalize` per audio gap over 1s while an utterance is open, and clears the caption itself during a gap (Deepgram derives UtteranceEnd from audio, so a muted source never gets one)
- `interim_results=true` is always requested because `utterance_end_ms` requires it. "Show Interim Results" is applied on display only
- HTTP 4xx at connect (except 408/429) disables auto-reconnect: same key and parameters give the same answer. Never show `errorInfo.reason` on screen, it contains the whole request URL
- A 5s WebSocket ping detects silently dropped connections
- Button text toggle uses `obs_property_set_description()` in callback (not `get_properties` re-invocation). See `docs/OBS-Plugin-Button-Toggle-Fix.md`
- Never link Homebrew OpenSSL on macOS: releases up to 0.3.1 did, and stop loading on Macs where `openssl@3` is missing or was upgraded. IXWebSocket's mbedTLS cannot read the macOS trust store, so `configure_tls` passes the keychain root certificates as an in-memory CA
- Windows `text_gdiplus` uses extents as the exact source size, so `extents_cy=0` renders nothing. The plugin reserves a three-line box
- Text style properties (font/color/outline/shadow/width/wrap) use `obs_properties_add_font` + platform-specific text source settings (`text_gdiplus` on Windows, `text_ft2_source_v2` on macOS/Linux) — same pattern as Soniox plugin

## Deepgram API Notes
- WebSocket URL: `wss://api.deepgram.com/v1/listen` with query parameters
- Auth: `Authorization: Token <key>` HTTP header
- Response types: `Metadata`, `Results`, `UtteranceEnd`, `SpeechStarted`, `Error`
- `is_final` = finalized transcript, `speech_final` = speaker finished utterance
- Send KeepAlive every 3-5s while no audio flows, or the connection closes after about 12s (NET-0001)
- `Error` messages carry the text in `description`
- `speech_final` can arrive with an empty transcript
- `keyterm` is Nova-3 only
- Send `{"type":"CloseStream"}` for graceful disconnect
- No built-in translation (STT only, unlike Soniox)

## Important Conventions
- **Remove the plugin from OBS once all tests are finished.** The owner does not use it in their own OBS (2026-12-27), so an install is for testing only. Delete `~/Library/Application Support/obs-studio/plugins/deepgram-caption-obs.plugin` and confirm it is gone before reporting the work as done
- Version in `buildspec.json` (single source of truth)
- Commit messages: imperative mood, explain "why" not "what"
- GitHub repo: `sapinfo/deepgram-caption-obs`
- README style: language switch links at top, Buy Me A Coffee section at bottom (for-the-badge style)
