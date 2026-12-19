<img src="assets/icon.png" width="64" height="64" alt="">

# Better Screenshot

Instant snips, GIFs and screen recordings for Windows, with a mini editor. Made for pasting into Discord. Follows your Windows light/dark mode and accent colour.

**[Download](https://github.com/KashTheKing/better-screenshot/releases/latest/download/BetterScreenshot-Setup.exe)** (1.5 MB) · **[Docs](https://kashtheking.github.io/better-screenshot/)**

| Keys | What it does |
|------|--------------|
| **Win+Shift+S** | Snip. Drag an area, click a window, or click the desktop for the whole screen. It's copied and saved to `Pictures\Screenshots` right away, and the editor opens. |
| **Win+Shift+G** | Record a GIF (press again, or click Stop, to finish). The editor opens: cut frames, add text, draw, crop, then **Copy GIF**. |
| **Win+Shift+R** | Record an MP4 video (press again to stop). It's copied as a file, ready to paste; click the notification to edit it or make a GIF. |

In the editor: Pen, Marker, Arrow, Box, meme-style Text and Crop (right-click resets the crop); `Ctrl+C` copies, `Ctrl+S` saves (PNG/JPEG, GIF, MP4, or the picked frames as PNGs), `Ctrl+Z` undoes, Esc closes. For GIFs: click frames (Ctrl/Shift for more), Delete cuts them, Space plays, `F` (or the Copy frame button) copies just the frame on screen as a picture, and Size/speed shrink or speed up the result. It warns when a file is over Discord's 10 MB limit.

GIFs and MP4s are copied as files, so Ctrl+V in Discord uploads them.

## Install / share

Download `BetterScreenshot-Setup.exe` from [Releases](https://github.com/KashTheKing/better-screenshot/releases/latest) (or build it: it lands in `dist\`). Double-clicking it installs for that user (no admin needed): it starts with Windows, gets a Start menu entry, and can be removed from Settings > Apps. Choosing "No" just runs it once. The tray icon has the rest (folders, start with Windows, exit).

The exe isn't code-signed, so Windows SmartScreen will say "Windows protected your PC" the first time: click *More info*, then *Run anyway*.

## Build

`build.bat` (MinGW-w64 g++ with windres). One C++ file, Win32 + GDI+, WIC for GIFs and Media Foundation for MP4. No other dependencies.

- `BetterScreenshot.exe --portable` runs without installing.
- `BetterScreenshot.exe --selftest <folder>` checks capture and the GIF/MP4 encoders and writes timings to `bench.txt`.
- `--install --quiet` / `--uninstall --quiet` install or remove without prompts.

Not done yet: sound in recordings, freeform snips.
