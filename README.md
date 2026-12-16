# ScreenRecord

An ultra-fast, barebones native screen recorder for Windows: **Win+Shift+R**,
drag a box (or press Enter / click for the whole screen), and it records at the
screen's own refresh rate. **Win+Shift+R** again stops. The video is saved to
`D:\Screen Recordings` and put on the clipboard, so Ctrl+V pastes it straight
into a chat or a folder.

Written in native C++ directly on Win32, Direct3D 11, Windows Graphics Capture,
Media Foundation (GPU H.264 hardware encoder), and WASAPI loopback — single
~240 KB executable with zero runtime dependencies.

- **Instant start (~20 ms)**: Engine and GPU H.264 encoder pre-warm once in the
  background at startup; pressing **Win+Shift+R** opens a live DWM translucent
  selector (<2 ms) and speculatively starts capture + audio while you select.
  Frame #0 is captured immediately into a zero-copy GPU NV12 ring buffer while
  the hardware encoder initializes asynchronously — no amber wait delay.
- **Instant stop (~30–45 ms)**: Real-time GPU encoding flushes and finalizes in
  ~2 ms, closes the file in ~25 ms, and copies it to the clipboard in <1 ms.
- **Exact frame rate**: High-resolution timer paced to the monitor's exact
  refresh rate (e.g. 60.00 fps on a 60 Hz screen), timed to real time.
- **System audio**: Gapless WASAPI loopback (what you hear); no microphone.
- **Clean capture**: Red recording border and selector overlay are excluded
  from capture (`WDA_EXCLUDEFROMCAPTURE`) so they never appear in the video.
- **Fragmented MP4**: A crash mid-recording still leaves a playable file.
- **Tray icon** (grey idle, red recording): Record, Open recordings folder, Exit.

## Build

Run `build.cmd`. It locates Visual Studio / Build Tools (MSVC x64) via
`vswhere` and compiles `src\main.cpp` into a standalone `ScreenRecord.exe`
with `/O2 /GL /LTCG /MT`.

## Start with Windows

Put a shortcut to `ScreenRecord.exe` in `shell:startup`.

## Test mode

`ScreenRecord.exe --test SECONDS [X Y W H] [--anim] [--warm] [--vfr] [--dd] [--nofrag] [--noframe]`
records without any UI and exits (`--anim` shows a 60 fps animation window to
verify frame pacing; `--warm` simulates the warmed tray app state).
