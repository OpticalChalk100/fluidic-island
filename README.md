# PulseIsland

A lightweight pure-native **Win32 + Direct2D + DirectWrite** Dynamic Island for Windows 11, combining the best ideas from **Crest**, **BrimDeck**, and **fly-island** with zero browser/WebView2 or .NET runtime overhead.

## Features

- **Tiny footprint:** ~0.94 MB standalone `PulseIsland.exe`, ~11 MB private RAM, <1% CPU (drops to 1 Hz when idle)
- **Collapsed Pill:** Live clock, active media track + animated equalizer, running timer countdown, CPU/Battery indicator, scroll wheel for System Volume with HUD toast, fullscreen auto-hide
- **7 Built-in Pages** (`Ctrl+Alt+Space`, hover, or mouse wheel when open):
  1. **Now:** Clock, date, Antigravity IDE/CLI active status & local conversation count, glance tiles, quick shortcuts
  2. **Media:** Windows GSMTC integration (Spotify, YouTube, Chrome, VLC, etc.) with album art, progress bar, Play/Pause/Prev/Next, master volume slider + mute
  3. **System:** Live CPU & Network sparklines, RAM usage ring, Laptop battery + AC status, Bluetooth device battery levels
  4. **Shelf:** Drag-and-drop files onto the island or paste images from Clipboard; one-click Open or Copy Path
  5. **Clip:** Automatic clipboard text history (last 20 items) with one-click Copy and Google Translate / URL Open
  6. **Timers:** Countdown presets (`5m`, `15m`, `25m Focus`), Stopwatch, `+1/-1 min` adjust, live pill badge while running
  7. **Notes & Settings:** Persistent To-Dos & Scratchpad, theme accent switcher, Fullscreen Auto-Hide, Hover Open, Windows Sign-in Autostart
- **Fullscreen Auto-Hide:** Automatically hides during true fullscreen apps (YouTube F11, VLC, games) and reappears when you exit
- **Theme Sync:** Matches your wallpaper and song cover colors with smooth transitions
- **Tray Icon:** Quick access to all settings from the system tray
- **Shell Integration:** "Add to PulseIsland Shelf" context menu for files

## Installation

1. Download `PulseIsland-Setup-v1.0.0.exe` from the Releases page
2. Run the installer
3. PulseIsland will start automatically and appear at the top center of your screen
4. Press `Ctrl+Alt+Space` to open/collapse the island

## Uninstallation

Use "Add or Remove Programs" in Windows Settings, or run the uninstaller from the Start Menu.

## Build from Source

Requires LLVM-MinGW (from WinGet: `MartinStorsjo.LLVM-MinGW`):

```powershell
.\build.ps1
```

Output: `build\PulseIsland.exe`

## Controls

| Action | Key |
|--------|-----|
| Toggle Island | `Ctrl+Alt+Space` |
| Mic Mute | `Ctrl+Alt+M` |
| Desktop Icons | `Ctrl+Alt+I` |
| Volume (collapsed) | Scroll wheel |
| Next/Prev Track | `Ctrl+Scroll` or Media keys |
| Open/Close Island | Click pill or `Ctrl+Alt+Space` |

## License

MIT License

## System Requirements

- Windows 10 or Windows 11
- DirectX 9.0c or later (built into Windows)
- ~1 MB disk space