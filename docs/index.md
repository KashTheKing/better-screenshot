---
title: Better Screenshot
---

<img src="icon.png" width="96" height="96" alt="">

Instant snips, GIFs and screen recordings for Windows, with a mini editor. Made for pasting into Discord. Follows your Windows light/dark mode and accent colour.

## [Download BetterScreenshot-Setup.exe](https://github.com/KashTheKing/better-screenshot/releases/latest/download/BetterScreenshot-Setup.exe)

1.5 MB, Windows 10 and 11. Double-click it and choose **Yes** to install (no admin needed), or **No** to just run it once.
It starts with Windows and lives in the tray.

Windows may say "Windows protected your PC" because the app isn't code-signed. Click **More info**, then **Run anyway**.

## Keys

| Keys | What it does |
|------|--------------|
| **Win+Shift+S** | Snip. Drag an area, click a window, or click the desktop for the whole screen. It's copied and saved to `Pictures\Screenshots`, and the editor opens. |
| **Win+Shift+G** | Record a GIF. Press it again, or click Stop, to finish. The editor opens. |
| **Win+Shift+R** | Record an MP4 video. Press it again to stop. It's copied, ready to paste. Click the notification to edit it or make a GIF. |

Clicking the tray icon also starts a snip.

## Editor

- **Draw:** Pen (P), Marker (M), Arrow (A), Box (B), meme Text (T), Crop (C). Right-click resets the crop.
- **Ctrl+C** copies, **Ctrl+S** saves, **Ctrl+Z** undoes, **Esc** closes.
- **GIFs:** click frames (Ctrl or Shift for more) and press Delete to cut them. Space plays. Size and speed change the result.
- **Copy GIF** or **Copy MP4** copies the file, so **Ctrl+V in Discord uploads it**. It warns you when a file is over Discord's 10 MB limit.
- **Copy frame** (or F) copies just the frame on screen as a picture.

## Files

- Screenshots and GIFs: `Pictures\Screenshots`
- Videos: `Videos\Screen Recordings`

## Uninstall

Settings > Apps > Better Screenshot > Uninstall. To stop it starting with Windows, untick **Start with Windows** in the tray menu.

## Source

[github.com/KashTheKing/better-screenshot](https://github.com/KashTheKing/better-screenshot). One C++ file; build it with `build.bat` (MinGW-w64).
