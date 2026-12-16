<p align="center">
  <img src="assets/icon.png" alt="Peek" width="128" height="128" />
</p>

<h1 align="center">Peek</h1>

<p align="center">
  An instant, barebones native screen recorder for <b>Windows</b> and <b>macOS</b>.
</p>

---

Press **Win+Shift+R** (Windows) or **Cmd+Shift+R** (macOS), drag a box (or press
Enter / click for the whole screen), and it records at the display's own refresh
rate with system audio and microphone (individually toggleable from the tray /
menu bar). Press the shortcut again to stop — the MP4 is saved and copied
straight to your clipboard, ready for **Ctrl+V** / **Cmd+V** into any chat,
email, or folder.

### Why it's fast

- **Instant overlay (< 2 ms)**: Live hardware-composited translucent dim layer
  with a real-time cutout — zero screenshot freeze delay.
- **Instant start (~20 ms)**: Engine and GPU hardware encoder pre-warm once at
  launch; pressing the hotkey speculatively warms capture & audio while you
  select; zero-copy GPU NV12 pipeline captures Frame #0 immediately with no
  amber wait delay.
- **Instant stop (~25–45 ms)**: Real-time hardware H.264 encoding flushes and
  finalizes fragmented MP4 in a few milliseconds and puts the file right on the
  clipboard.
- **Exact refresh rate, system audio & mic**: 60 fps on 60 Hz, 120 fps on 120 Hz
  ProMotion, with independent **System audio** and **Microphone** toggles in the
  tray / menu bar (mixed cleanly into a single 48 kHz AAC track, persisted
  across restarts; no virtual audio driver required).
- **Clean & crash-safe**: The red recording frame and selector overlay are
  excluded from capture; fragmented MP4 keeps recordings playable even after a
  crash.
- **Zero bloat**: Single tiny native binary on each platform — no Electron, no
  runtime dependencies.

---

## Windows

Native C++ directly on Win32, Direct3D 11, Windows Graphics Capture, Media
Foundation (GPU H.264), and WASAPI loopback.

- **Hotkey**: `Win+Shift+R`
- **Recordings folder**: `D:\Screen Recordings` (falls back to `Videos\Screen Recordings` if `D:\` does not exist)
- **Build**: Run `build.cmd` (auto-locates Visual Studio / Build Tools via `vswhere` and builds a standalone `Peek.exe`).
- **Start with Windows**: Put a shortcut to `Peek.exe` in `shell:startup`.
- **Test mode**:
  ```cmd
  Peek.exe --test SECONDS [X Y W H] [--anim] [--warm] [--nosys] [--nomic] [--vfr] [--dd] [--nofrag] [--noframe]
  ```

## macOS (13 Ventura+)

Native Swift directly on AppKit, Carbon global hotkeys, ScreenCaptureKit (GPU
NV12 + native system audio), and AVAssetWriter / VideoToolbox hardware H.264.

- **Hotkey**: `Cmd+Shift+R`
- **Recordings folder**: `~/Movies/Peek`
- **Build**:
  ```bash
  chmod +x mac/build.sh
  ./mac/build.sh
  open mac/Peek.app
  ```
  Requires only Apple Command Line Tools (`xcode-select --install`). On first
  recording, grant **Screen & System Audio Recording** permission in System
  Settings.
- **Start at Login**: Add `mac/Peek.app` in *System Settings → General → Login Items*.
- **Test mode**:
  ```bash
  mac/Peek.app/Contents/MacOS/Peek --test SECONDS [X Y W H] [--nosys] [--nomic]
  ```

---

## Layout

- `windows/` — Native C++ Windows engine (`main.cpp`, `peek.rc`)
- `mac/` — Native Swift macOS app (`main.swift`, `Info.plist`, `build.sh`)
- `assets/` — App icons (`icon.png`, `peek.ico`, `peek.icns`)
- `build.cmd` — Windows one-click build script
