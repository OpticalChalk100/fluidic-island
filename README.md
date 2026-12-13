# PulseIsland

A lightweight pure-native **Win32 + Direct2D + DirectWrite** Dynamic Island for Windows 10/11 (x64) with zero browser/WebView2 or .NET runtime dependencies.

## Features
- **Tiny Standalone Binary:** ~1.27 MB `PulseIsland.exe`, ~15 MB RAM, built cleanly with only standard Windows system DLLs.
- **Collapsed Notch / Pill:** Live clock, playing track + cover art thumbnail + 6-band beat equalizer, active timer badge, CPU/Battery indicator, scroll wheel for System Volume with HUD toast.
- **7 Built-in Interactive Pages** (`Ctrl+Alt+Space`, hover, or scroll wheel when open):
  1. **Now:** Live clock, weather, quick shortcuts, active telemetry & live controls.
  2. **Media:** Windows GSMTC integration (Spotify, Brave/Chrome/Edge, VLC, Apple Music, etc.) with album art, scrubbable timeline, Play/Pause/Prev/Next, volume slider & audio output switcher.
  3. **System:** Live CPU & Network sparklines, RAM gauge, battery/AC status, Bluetooth device batteries, active ports & ping monitor.
  4. **Shelf:** Drag-and-drop files or paste images from Clipboard; filter (`All` / `IMG` / `FILE`), PNG/JPG convert, PDF export, drag-out, phone Wi-Fi QR drop, or Explorer `"Add to PulseIsland Shelf"` right-click menu.
  5. **Clip:** Automatic clipboard history (last 20 items) with one-click copy, URL open, and quick translate.
  6. **Timers:** Focus/countdown presets, Stopwatch, `+1/-1 min` adjust, live pill countdown.
  7. **Notes & Settings:** Persistent To-Dos, scratchpad, 11 themes (`Liquid Glass`..`Nature`), Docked Notch vs Floating Pill, Fullscreen behavior, display selection, and quick toggles.
- **Smart Fullscreen Auto-Hide:** Matches **PulseWall**'s detection cleanly to hide during VLC, fullscreen games, and YouTube/F11 playback in Chromium browsers (Brave/Chrome/Edge).
- **Live Theme Sync:** Automatically mirrors **PulseWall**'s wallpaper palette when paused/idle and blends to the playing song's cover art colors when music plays.

## Installation (Any Windows 10/11 x64 Laptop)
No external runtimes, VC++ redistributables, or MinGW DLLs required.

### Option 1: Installer (Recommended)
1. Download `PulseIsland-Setup-1.0.0.exe` from the `releases` folder.
2. Run the installer (no Administrator rights required).
3. PulseIsland appears cleanly at the top center of your screen—click or press `Ctrl+Alt+Space` to expand.

### Option 2: Portable ZIP
1. Download `PulseIsland-v1.0.0-win64-portable.zip` (or `PulseSuite-v1.0.0-win64.zip` with PulseWall included).
2. Extract anywhere and double-click `PulseIsland.exe`.

## Controls

| Action | Shortcut |
|--------|----------|
| Toggle Island | `Ctrl+Alt+Space` or click pill |
| Mic Mute | `Ctrl+Alt+M` |
| Desktop Icons Toggle | `Ctrl+Alt+I` |
| System Volume (over pill) | Scroll wheel |
| Next/Prev Track | `Ctrl+Scroll` or Media keys |

## Build from Source
Requires LLVM-MinGW UCRT (`MartinStorsjo.LLVM-MinGW.UCRT`):
```powershell
.\build.ps1
```
Output: `build\PulseIsland.exe`

## License
MIT License — see [LICENSE](LICENSE).
