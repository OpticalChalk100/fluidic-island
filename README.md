<div align="center">

<img src="assets/hero-preview.png" alt="FluidicIsland Hero Preview" width="100%" />

# FluidicIsland

**Ultra-lightweight pure-native C++20 Dynamic Island for Windows 10 / 11**

Direct2D + DirectWrite + Win32 with zero Chromium, zero WebView2, and zero .NET overhead (`~1.74 MB` single `.exe`).

[![Windows CI](https://github.com/OpticalChalk100/fluidic-island/actions/workflows/build.yml/badge.svg)](https://github.com/OpticalChalk100/fluidic-island/actions/workflows/build.yml)
[![Latest Release](https://img.shields.io/github/v/release/OpticalChalk100/fluidic-island?label=Release&color=E6B441)](https://github.com/OpticalChalk100/fluidic-island/releases/latest)
[![Downloads](https://img.shields.io/github/downloads/OpticalChalk100/fluidic-island/total?color=38ADEB)](https://github.com/OpticalChalk100/fluidic-island/releases)
![Platform](https://img.shields.io/badge/Platform-Windows%2010%20%2F%2011%20x64-0078D4)
![C++20](https://img.shields.io/badge/Built%20with-C%2B%2B20%20%2F%20Direct2D%20%2F%20UIA-659BD3)
[![License: MIT](https://img.shields.io/badge/License-MIT-green.svg)](LICENSE)

[**Download Installer (.exe)**](https://github.com/OpticalChalk100/fluidic-island/releases/latest/download/FluidicIsland-Setup-1.0.0.exe) ·
[**Download Portable (.zip)**](https://github.com/OpticalChalk100/fluidic-island/releases/latest/download/FluidicIsland-v1.0.0-win64-portable.zip) ·
[**Download Full Suite Bundle**](https://github.com/OpticalChalk100/fluidic-island/releases/latest/download/FluidicSuite-v1.0.0-win64.zip)

</div>

---

## Live Interactive Pages

<div align="center">
  <img src="assets/preview-media.png" alt="FluidicIsland Media Player Preview" width="49%" />
  <img src="assets/preview-system.png" alt="FluidicIsland System Telemetry Preview" width="49%" />
</div>

- **Collapsed Notch / Pill:** Live clock, playing track with album art thumbnail + 6-band beat equalizer, active timer readout, CPU/Battery indicator, and scroll wheel volume adjustment with OSD toast.
- **8 Built-in Interactive Pages** (`Ctrl+Alt+Space`, `Alt+\``, or click pill):
  1. **Now:** Clock, weather, quick actions, and live controls.
  2. **Media:** Windows SMTC integration (Spotify, Brave/Chrome/Edge, VLC, Apple Music, etc.) with album art, scrubbable seek bar, transport controls, lyrics lookup, and audio output device switcher.
  3. **System:** Live CPU & Network sparklines, RAM gauge, laptop & Bluetooth device batteries, local dev port monitor, and network ping.
  4. **Shelf:** Drag-and-drop file tray & clipboard image stash, PNG/JPG converter, PDF export, Explorer context menu integration, and token-authenticated QR local phone file drop.
  5. **Clip:** Automatic 20-entry clipboard history with one-click copy, URL launch, and quick translate.
  6. **Timers:** Countdown presets, stopwatch mode, and `+1/-1 min` live controls.
  7. **Notes & Settings:** Persistent to-dos, quick scratchpad, themes (`Liquid Glass` through `Nature`), docked notch vs floating pill, fullscreen rules, and multi-monitor positioning.
  8. **AI (Voice + Basic PC Control + Screen Q&A):**
     - **Offline Push-to-Talk & Dictation:** Built-in WASAPI capture + local `whisper.cpp` (`b4938`) voice recognition (`Ctrl+Alt` hold for commands, `Ctrl+Win` or `Alt+X` to dictate into text fields). Automatically prioritizes your laptop's built-in mic array when Bluetooth earbuds are active so music stays in crisp stereo.
     - **Zero-Key Basic PC Tasks:** Instant local reflexes (< 5 ms, no API key needed) for opening/closing/focusing any installed or Store app, Windows Settings pages (`Installed Apps`, `Bluetooth`, `Wi-Fi`, `Display`, `Battery`, `Updates`, etc.), Explorer folders (`Downloads`, `Documents`, `Screenshots`, etc.), browser tab shortcuts (`close/new/reopen/next/prev tab`, `refresh`, `back/forward`), volume/brightness/media controls, YouTube search/open & Spotify search (`in Brave`, `in Spotify`), and subtle success/error sound chimes instead of spoken TTS.
     - **BYO Cloud AI & Screen Helpers:** DPAPI-encrypted API key support for **Groq** (`qwen/qwen3.8-27b` / `openai/gpt-oss-20b`), **Google Gemini** (`gemini-2.5-flash-lite`), **OpenAI**, **Anthropic**, or local **Ollama** for screen-aware Q&A, **Point Lasso** (`Alt+Q`), **Red Pen** (`Ctrl+Alt+K`), local document **Vault**, and daily prompt diary.

---

## Smart Integration & Accessibility

- **Synced With FluidicWall:** Pair with [**FluidicWall**](https://github.com/OpticalChalk100/fluidic-wall) (`FluidicSuite-v1.0.0-win64.zip`) so FluidicIsland and FluidicDock share identical wallpaper colors at rest and pulse in unison with album cover colors when music plays.
- **Accurate Fullscreen Hiding:** Automatically hides or switches to a slim telemetry strip during fullscreen games, VLC playback, and browser YouTube/F11 fullscreen (Brave, Chrome, Edge).
- **Native Windows UI Automation:** Exposes live controls, tab strip items, and `InvokePattern` actions through `WM_GETOBJECT` for screen readers and desktop automation tools.
- **Security Hardened:** Token-protected QR LAN transfer server with strict path sanitization, bounded socket/HTTP timeouts, and no plaintext credential files.

---

## Installation

> **Windows SmartScreen Note:** Because open-source builds are not yet signed with a paid commercial certificate, Microsoft Defender SmartScreen may show *"Windows protected your PC"* on first run. Click **More info → Run anyway**, or verify your file hash against [`SHA256SUMS.txt`](https://github.com/OpticalChalk100/fluidic-island/releases/latest/download/SHA256SUMS.txt).

### Option 1: Installer (Recommended)
1. Download [`FluidicIsland-Setup-1.0.0.exe`](https://github.com/OpticalChalk100/fluidic-island/releases/latest/download/FluidicIsland-Setup-1.0.0.exe).
2. Run it (installs per-user into `%LOCALAPPDATA%\FluidicIslandApp`, no Administrator rights required).
3. Press **`Ctrl+Alt+Space`** or click the top notch pill to open.

### Option 2: Portable ZIP
1. Download [`FluidicIsland-v1.0.0-win64-portable.zip`](https://github.com/OpticalChalk100/fluidic-island/releases/latest/download/FluidicIsland-v1.0.0-win64-portable.zip) (or [`FluidicSuite-v1.0.0-win64.zip`](https://github.com/OpticalChalk100/fluidic-island/releases/latest/download/FluidicSuite-v1.0.0-win64.zip)).
2. Extract anywhere and double-click `FluidicIsland.exe`.

---

## Shortcuts & Controls

| Action | Control |
|---|---|
| Expand / Collapse Island | `Ctrl+Alt+Space`, `Alt+\``, or click pill |
| Push-to-Talk Voice Command | Hold `Ctrl+Alt` (release to run) |
| Dictate into Active Text Box | Hold `Ctrl+Win` (or `Alt+X`) |
| Point & Ask Screen Lasso | `Alt+Q` (`Ctrl+Alt+P`) |
| Red Pen Screen Check | `Ctrl+Alt+K` |
| Emergency Stop | `Ctrl+Shift+Space` |
| Toggle Microphone Mute | `Ctrl+Alt+M` |
| Toggle Desktop Icons | `Ctrl+Alt+I` |
| Adjust System Volume | Scroll wheel over collapsed pill |
| Next / Previous Track | `Ctrl+Scroll` or Media keys |

---

## Build from Source

Requires **LLVM-MinGW UCRT (`x86_64`)**:

```powershell
winget install MartinStorsjo.LLVM-MinGW.UCRT
.\build.ps1
```

Outputs `build\FluidicIsland.exe`.

## License

MIT License — see [LICENSE](LICENSE).
