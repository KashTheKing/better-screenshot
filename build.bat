@echo off
cd /d "%~dp0"
windres app.rc -O coff -o app.res || exit /b 1
g++ -O2 -std=c++17 -municode -mwindows -static -o BetterScreenshot.exe main.cpp app.res -lgdiplus -lwindowscodecs -lmfplat -lmfreadwrite -lmfuuid -lole32 -loleaut32 -lshell32 -lshlwapi -lshcore -luuid -lgdi32 -lcomdlg32 -lcomctl32 -ldwmapi -lwinmm || exit /b 1
if not exist dist mkdir dist
copy /y BetterScreenshot.exe dist\BetterScreenshot-Setup.exe >nul
echo Built BetterScreenshot.exe and dist\BetterScreenshot-Setup.exe
