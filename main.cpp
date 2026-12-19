// Better Screenshot: instant snips, GIFs and screen recordings, with a mini editor.
//   Win+Shift+S  snip: drag a box, click a window, or click the desktop for the whole screen
//   Win+Shift+G  record a GIF (press again to stop), then trim, draw, caption, crop and copy it
//   Win+Shift+R  record an MP4 video (press again to stop); it's copied as a file, ready for Discord
// Running the .exe from anywhere but its install folder offers to install it (starts with Windows).
#define WINVER 0x0A00
#define _WIN32_WINNT 0x0A00
#ifndef UNICODE
#define UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <timeapi.h>
#include <wincodec.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <gdiplus.h>
#include <algorithm>
#include <atomic>
#include <functional>
#include <string>
#include <vector>
using std::max;
using std::min;

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x11
#endif

// ---------- settings ----------

static const wchar_t* APP_NAME = L"Better Screenshot";
static const wchar_t* EXE_NAME = L"BetterScreenshot.exe";
static const wchar_t* VERSION = L"1.0.0";
static const int GIF_FPS = 15;                     // GIF recordings, and videos opened in the editor
static const int VIDEO_FPS = 30;
static const size_t FRAME_BUDGET = 1500ull << 20;  // RAM for GIF frames; the oldest frames drop first
static const LONGLONG DISCORD_LIMIT = 10ll << 20;  // Discord's free upload limit

enum Mode { M_SNIP, M_GIF, M_VIDEO };
enum { WM_SNIP = WM_APP + 1, WM_GIF, WM_VIDEO, WM_CANCEL, WM_TRAY, WM_REC_DONE, WM_HELLO, WM_EXPORT_PROGRESS, WM_EXPORT_DONE };

struct Frame {
    HBITMAP bmp;
    UINT32* bits;  // top-down BGRX
    LONGLONG t;    // capture time, 100 ns units
    bool del, sel;
};

static HINSTANCE g_inst;
static HWND g_main;
static HICON g_icon, g_iconSmall;
static std::atomic<bool> g_selecting{false};
static DWORD g_heldVk;  // hook thread only
static UINT g_taskbarCreated;
static NOTIFYICONDATAW g_nid;
static std::wstring g_lastVideo;

// ---------- small helpers ----------

template <class T> struct Com {
    T* p = nullptr;
    Com() = default;
    Com(const Com&) = delete;
    ~Com() { if (p) p->Release(); }
    T** operator&() { return &p; }
    T* operator->() const { return p; }
    operator T*() const { return p; }
};

static HBITMAP NewDib(int w, int h, UINT32** bits = nullptr) {
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
    void* p = nullptr;
    HBITMAP b = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &p, nullptr, 0);
    if (bits) *bits = (UINT32*)p;
    return b;
}

static void Blit(HBITMAP dst, int dx, int dy, int dw, int dh, HBITMAP src, int sx, int sy, int sw, int sh) {
    HDC d = CreateCompatibleDC(nullptr), s = CreateCompatibleDC(nullptr);
    HGDIOBJ od = SelectObject(d, dst), os = SelectObject(s, src);
    if (dw == sw && dh == sh) BitBlt(d, dx, dy, dw, dh, s, sx, sy, SRCCOPY);
    else {
        SetStretchBltMode(d, HALFTONE);
        SetBrushOrgEx(d, 0, 0, nullptr);
        StretchBlt(d, dx, dy, dw, dh, s, sx, sy, sw, sh, SRCCOPY);
    }
    SelectObject(d, od); SelectObject(s, os); DeleteDC(d); DeleteDC(s);
    GdiFlush();
}

static void GrabInto(HDC mem, HDC screen, const RECT& r, bool cursor) {
    BitBlt(mem, 0, 0, r.right - r.left, r.bottom - r.top, screen, r.left, r.top, SRCCOPY | CAPTUREBLT);
    CURSORINFO ci{sizeof ci};
    ICONINFO ii;
    if (cursor && GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) && GetIconInfo(ci.hCursor, &ii)) {
        DrawIconEx(mem, ci.ptScreenPos.x - (int)ii.xHotspot - r.left, ci.ptScreenPos.y - (int)ii.yHotspot - r.top,
                   ci.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
        DeleteObject(ii.hbmMask);
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
    }
    GdiFlush();
}

static HBITMAP Grab(HDC screen, const RECT& r, bool cursor, UINT32** bits) {
    HBITMAP b = NewDib(r.right - r.left, r.bottom - r.top, bits);
    if (!b) return nullptr;
    HDC m = CreateCompatibleDC(screen);
    HGDIOBJ o = SelectObject(m, b);
    GrabInto(m, screen, r, cursor);
    SelectObject(m, o);
    DeleteDC(m);
    return b;
}

static void CopyRows(UINT32* dst, int dstStride, const UINT32* src, int srcStride, int w, int h) {
    for (int y = 0; y < h; y++) memcpy(dst + (size_t)y * dstStride, src + (size_t)y * srcStride, (size_t)w * 4);
}

static HFONT UiFont(int dpi, int px = 14, int weight = FW_NORMAL) {
    return CreateFontW(-MulDiv(px, dpi, 96), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
}

static UINT MonitorDpi(HMONITOR m) {
    UINT x = 96, y = 96;
    GetDpiForMonitor(m, MDT_EFFECTIVE_DPI, &x, &y);
    return x;
}

static const CLSID CLSID_Png = {0x557cf406, 0x1a04, 0x11d3, {0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e}};
static const CLSID CLSID_Jpg = {0x557cf401, 0x1a04, 0x11d3, {0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e}};

static bool SaveImage(HBITMAP b, const std::wstring& path, bool jpg = false) {
    Gdiplus::Bitmap bm(b, nullptr);
    if (!jpg) return bm.Save(path.c_str(), &CLSID_Png, nullptr) == Gdiplus::Ok;
    Gdiplus::EncoderParameters ep;
    ULONG quality = 92;
    ep.Count = 1;
    ep.Parameter[0] = {Gdiplus::EncoderQuality, 1, Gdiplus::EncoderParameterValueTypeLong, &quality};
    return bm.Save(path.c_str(), &CLSID_Jpg, &ep) == Gdiplus::Ok;
}

// Image on the clipboard as 24-bit CF_DIB (a zero-alpha 32-bit DIB pastes invisible in some apps) plus PNG.
static void ClipboardImage(HBITMAP b) {
    BITMAP bm;
    GetObject(b, sizeof bm, &bm);
    int w = bm.bmWidth, h = bm.bmHeight, stride = (w * 3 + 3) & ~3;
    HGLOBAL dib = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + (SIZE_T)stride * h);
    if (dib) {
        auto* bi = (BITMAPINFO*)GlobalLock(dib);
        bi->bmiHeader = {sizeof(BITMAPINFOHEADER), w, h, 1, 24, BI_RGB};
        HDC dc = GetDC(nullptr);
        GetDIBits(dc, b, 0, h, (BYTE*)bi + sizeof(BITMAPINFOHEADER), bi, DIB_RGB_COLORS);
        ReleaseDC(nullptr, dc);
        GlobalUnlock(dib);
    }
    HGLOBAL png = nullptr;
    IStream* s = nullptr;
    if (SUCCEEDED(CreateStreamOnHGlobal(nullptr, FALSE, &s))) {
        Gdiplus::Bitmap gb(b, nullptr);
        bool ok = gb.Save(s, &CLSID_Png, nullptr) == Gdiplus::Ok;
        GetHGlobalFromStream(s, &png);
        s->Release();
        if (!ok && png) { GlobalFree(png); png = nullptr; }
    }
    if (!OpenClipboard(g_main)) { if (dib) GlobalFree(dib); if (png) GlobalFree(png); return; }
    EmptyClipboard();
    if (dib && !SetClipboardData(CF_DIB, dib)) GlobalFree(dib);
    if (png && !SetClipboardData(RegisterClipboardFormatW(L"PNG"), png)) GlobalFree(png);
    CloseClipboard();
}

// A file on the clipboard, like Explorer's Copy: Ctrl+V in Discord uploads it.
static void ClipboardFile(const std::wstring& path) {
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + (path.size() + 2) * sizeof(wchar_t));
    if (!g) return;
    auto* df = (DROPFILES*)GlobalLock(g);
    df->pFiles = sizeof(DROPFILES);
    df->fWide = TRUE;
    memcpy(df + 1, path.c_str(), path.size() * sizeof(wchar_t));
    GlobalUnlock(g);
    if (OpenClipboard(g_main)) {
        EmptyClipboard();
        if (!SetClipboardData(CF_HDROP, g)) GlobalFree(g);
        CloseClipboard();
    } else GlobalFree(g);
}

static std::wstring KnownDir(REFKNOWNFOLDERID id, const wchar_t* sub, bool create = true) {
    PWSTR p = nullptr;
    std::wstring d;
    if (SUCCEEDED(SHGetKnownFolderPath(id, create ? KF_FLAG_CREATE : 0, nullptr, &p))) d = p;
    CoTaskMemFree(p);
    if (sub) {
        d += L"\\";
        d += sub;
        if (create) SHCreateDirectoryExW(nullptr, d.c_str(), nullptr);
    }
    return d;
}
static std::wstring ShotDir() { return KnownDir(FOLDERID_Pictures, L"Screenshots"); }
static std::wstring VideoDir() { return KnownDir(FOLDERID_Videos, L"Screen Recordings"); }

static std::wstring Stamp() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t s[40];
    swprintf(s, 40, L"%04d-%02d-%02d %02d%02d%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return s;
}

// "Screenshot 2026-12-18 101500.png", or "... (2).png" if a snip landed in the same second
static std::wstring UniquePath(const std::wstring& dir, const std::wstring& name, const wchar_t* ext) {
    std::wstring p = dir + L"\\" + name + ext;
    for (int i = 2; GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; i++)
        p = dir + L"\\" + name + L" (" + std::to_wstring(i) + L")" + ext;
    return p;
}

static LONGLONG FileSize(const std::wstring& p) {
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &a)) return 0;
    return ((LONGLONG)a.nFileSizeHigh << 32) | a.nFileSizeLow;
}

static std::wstring Mb(LONGLONG bytes) {
    wchar_t s[32];
    swprintf(s, 32, L"%.1f MB", bytes / 1048576.0);
    return s;
}

static void Notify(const wchar_t* title, const std::wstring& text) {
    NOTIFYICONDATAW n = g_nid;
    n.uFlags = NIF_INFO;
    n.dwInfoFlags = NIIF_USER | NIIF_LARGE_ICON | NIIF_NOSOUND;
    n.hBalloonIcon = g_icon;
    lstrcpynW(n.szInfoTitle, title, ARRAYSIZE(n.szInfoTitle));
    lstrcpynW(n.szInfo, text.c_str(), ARRAYSIZE(n.szInfo));
    Shell_NotifyIconW(NIM_MODIFY, &n);
}

// Windows only lets the app that got the last input take focus, and a hotkey caught by our hook
// doesn't count. Holding Alt while switching is the standard way around it; the Alt release then
// lands on our window (which ignores it), so the other app's menu bar doesn't light up.
static void ForceForeground(HWND h) {
    if (GetForegroundWindow() == h) return;
    INPUT in[2] = {};
    in[0].type = in[1].type = INPUT_KEYBOARD;
    in[0].ki.wVk = in[1].ki.wVk = VK_MENU;
    in[1].ki.dwFlags = KEYEVENTF_KEYUP;
    bool altHeld = GetAsyncKeyState(VK_MENU) & 0x8000;
    if (!altHeld) SendInput(1, &in[0], sizeof(INPUT));
    DWORD fg = GetWindowThreadProcessId(GetForegroundWindow(), nullptr), me = GetCurrentThreadId();
    if (fg && fg != me) AttachThreadInput(me, fg, TRUE);
    SetWindowPos(h, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    SetForegroundWindow(h);
    SetFocus(h);
    if (fg && fg != me) AttachThreadInput(me, fg, FALSE);
    if (!altHeld) SendInput(1, &in[1], sizeof(INPUT));
}

static void OpenPath(const std::wstring& p) { ShellExecuteW(nullptr, L"open", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL); }

// ---------- GIF and MP4 ----------

using RenderFn = std::function<void(int i, UINT32* out)>;  // fill frame i, top-down BGRX
using ProgressFn = std::function<void(int done, int total)>;

static bool SaveGif(const std::wstring& path, int w, int h, int n, const RenderFn& render,
                    const std::vector<USHORT>& delayCs, const ProgressFn& progress) {
    Com<IWICImagingFactory> f;
    Com<IWICStream> s;
    Com<IWICBitmapEncoder> e;
    Com<IWICMetadataQueryWriter> gm;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f.p))) ||
        FAILED(f->CreateStream(&s)) || FAILED(s->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) ||
        FAILED(f->CreateEncoder(GUID_ContainerFormatGif, nullptr, &e)) || FAILED(e->Initialize(s, WICBitmapEncoderNoCache)))
        return false;
    if (SUCCEEDED(e->GetMetadataQueryWriter(&gm))) {
        PROPVARIANT v{};
        v.vt = VT_UI1 | VT_VECTOR;
        v.caub.cElems = 11;
        v.caub.pElems = (UCHAR*)"NETSCAPE2.0";
        gm->SetMetadataByName(L"/appext/Application", &v);
        UCHAR loop[] = {3, 1, 0, 0, 0};  // loop forever
        v.caub.cElems = 5;
        v.caub.pElems = loop;
        gm->SetMetadataByName(L"/appext/Data", &v);
        PROPVARIANT u{};
        u.vt = VT_UI2;
        u.uiVal = (USHORT)w;
        gm->SetMetadataByName(L"/logscrdesc/Width", &u);
        u.uiVal = (USHORT)h;
        gm->SetMetadataByName(L"/logscrdesc/Height", &u);
    }
    std::vector<UINT32> buf((size_t)w * h);
    for (int i = 0; i < n; i++) {
        render(i, buf.data());
        Com<IWICBitmapFrameEncode> fe;
        Com<IPropertyBag2> pb;
        Com<IWICBitmap> bmp;
        Com<IWICPalette> pal;
        Com<IWICFormatConverter> cv;
        Com<IWICMetadataQueryWriter> fm;
        WICPixelFormatGUID pf = GUID_WICPixelFormat8bppIndexed;
        if (FAILED(e->CreateNewFrame(&fe, &pb)) || FAILED(fe->Initialize(pb)) || FAILED(fe->SetSize(w, h)) ||
            FAILED(f->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppBGR, w * 4, w * h * 4, (BYTE*)buf.data(), &bmp)) ||
            FAILED(f->CreatePalette(&pal)) || FAILED(pal->InitializeFromBitmap(bmp, 256, FALSE)) ||
            FAILED(f->CreateFormatConverter(&cv)) ||
            FAILED(cv->Initialize(bmp, GUID_WICPixelFormat8bppIndexed, WICBitmapDitherTypeNone, pal, 0, WICBitmapPaletteTypeCustom)) ||
            FAILED(fe->SetPixelFormat(&pf)) || FAILED(fe->SetPalette(pal)))
            return false;
        if (SUCCEEDED(fe->GetMetadataQueryWriter(&fm))) {
            PROPVARIANT d{};
            d.vt = VT_UI2;
            d.uiVal = delayCs[i];
            fm->SetMetadataByName(L"/grctlext/Delay", &d);
        }
        if (FAILED(fe->WriteSource(cv, nullptr)) || FAILED(fe->Commit())) return false;
        if (progress) progress(i + 1, n);
    }
    return SUCCEEDED(e->Commit());
}

struct Mp4Writer {
    Com<IMFSinkWriter> w;
    DWORD stream = 0;
    int width = 0, height = 0, fps = 30;
    LONGLONG last = -1;

    bool Open(const std::wstring& path, int fw, int fh, int rate) {
        width = fw & ~1;  // H.264 wants even sizes
        height = fh & ~1;
        fps = rate;
        if (width < 16 || height < 16) return false;
        Com<IMFAttributes> a;
        Com<IMFMediaType> out, in;
        MFCreateAttributes(&a, 1);
        a->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        if (FAILED(MFCreateSinkWriterFromURL(path.c_str(), nullptr, a, &w))) return false;
        UINT64 size = ((UINT64)width << 32) | (UINT32)height, frameRate = ((UINT64)fps << 32) | 1, par = (1ull << 32) | 1;
        UINT32 bitrate = (UINT32)min<UINT64>(40000000, max<UINT64>(1500000, (UINT64)width * height * fps / 6));
        MFCreateMediaType(&out);
        out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        out->SetUINT32(MF_MT_AVG_BITRATE, bitrate);
        out->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        out->SetUINT64(MF_MT_FRAME_SIZE, size);
        out->SetUINT64(MF_MT_FRAME_RATE, frameRate);
        out->SetUINT64(MF_MT_PIXEL_ASPECT_RATIO, par);
        if (FAILED(w->AddStream(out, &stream))) return false;
        MFCreateMediaType(&in);
        in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        in->SetUINT64(MF_MT_FRAME_SIZE, size);
        in->SetUINT64(MF_MT_FRAME_RATE, frameRate);
        in->SetUINT64(MF_MT_PIXEL_ASPECT_RATIO, par);
        in->SetUINT32(MF_MT_DEFAULT_STRIDE, (UINT32)(width * 4));  // positive stride: top-down rows
        return SUCCEEDED(w->SetInputMediaType(stream, in, nullptr)) && SUCCEEDED(w->BeginWriting());
    }

    // src: top-down BGRX rows, srcStride in pixels; t: presentation time in 100 ns
    bool Add(const UINT32* src, int srcStride, LONGLONG t) {
        if (t <= last) t = last + 1;
        Com<IMFMediaBuffer> buf;
        Com<IMFSample> s;
        BYTE* dst = nullptr;
        DWORD bytes = (DWORD)width * 4 * height;
        if (FAILED(MFCreateMemoryBuffer(bytes, &buf)) || FAILED(buf->Lock(&dst, nullptr, nullptr))) return false;
        MFCopyImage(dst, width * 4, (const BYTE*)src, srcStride * 4, width * 4, height);
        buf->Unlock();
        buf->SetCurrentLength(bytes);
        if (FAILED(MFCreateSample(&s)) || FAILED(s->AddBuffer(buf))) return false;
        s->SetSampleTime(t);
        s->SetSampleDuration(10000000 / fps);
        last = t;
        return SUCCEEDED(w->WriteSample(stream, s));
    }

    bool Close() { return w && last >= 0 && SUCCEEDED(w->Finalize()); }
};

// Decode a video into frames (at most GIF_FPS, within FRAME_BUDGET) so it can be edited or made into a GIF.
static bool LoadVideo(const std::wstring& path, std::vector<Frame>& frames, int& w, int& h) {
    Com<IMFAttributes> a;
    Com<IMFSourceReader> r;
    Com<IMFMediaType> want, got;
    MFCreateAttributes(&a, 1);
    a->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), a, &r))) return false;
    MFCreateMediaType(&want);
    want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    want->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    if (FAILED(r->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, want)) ||
        FAILED(r->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &got)))
        return false;
    UINT64 size = 0;
    got->GetUINT64(MF_MT_FRAME_SIZE, &size);
    w = (int)(size >> 32);
    h = (int)(UINT32)size;
    if (w <= 0 || h <= 0) return false;
    UINT32 rawStride = 0;
    INT32 stride = SUCCEEDED(got->GetUINT32(MF_MT_DEFAULT_STRIDE, &rawStride)) ? (INT32)rawStride : w * 4;
    size_t maxFrames = max<size_t>(1, FRAME_BUDGET / ((size_t)w * h * 4));
    LONGLONG next = 0, period = 10000000 / GIF_FPS;
    while (frames.size() < maxFrames) {
        DWORD flags = 0;
        LONGLONG ts = 0;
        Com<IMFSample> s;
        if (FAILED(r->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts, &s)) ||
            (flags & MF_SOURCE_READERF_ENDOFSTREAM))
            break;
        if (!s || ts < next) continue;
        next = ts + period * 9 / 10;
        Com<IMFMediaBuffer> b;
        BYTE* p = nullptr;
        if (FAILED(s->ConvertToContiguousBuffer(&b)) || FAILED(b->Lock(&p, nullptr, nullptr))) break;
        UINT32* bits;
        HBITMAP bmp = NewDib(w, h, &bits);
        if (bmp) {
            const BYTE* row0 = stride < 0 ? p + (size_t)(h - 1) * (-stride) : p;
            MFCopyImage((BYTE*)bits, w * 4, row0, stride, w * 4, h);
            frames.push_back({bmp, bits, ts, false, false});
        }
        b->Unlock();
        if (!bmp) break;
    }
    return !frames.empty();
}

// ---------- theme: follows Windows light/dark mode and accent colour ----------

struct Theme {
    bool dark;
    COLORREF bg, bar, strip, btn, btnHover, text, sub, line, accent, onAccent, warn, danger;
};
static Theme g_t;

static DWORD RegDword(const wchar_t* key, const wchar_t* name, DWORD def) {
    DWORD v, n = sizeof v;
    return RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_DWORD, nullptr, &v, &n) == ERROR_SUCCESS ? v : def;
}

static void LoadTheme() {
    bool dark = !RegDword(L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme", 1);
    wchar_t force[8];  // BS_THEME=light|dark overrides Windows (for testing)
    if (GetEnvironmentVariableW(L"BS_THEME", force, 8)) dark = !lstrcmpiW(force, L"dark");
    // AccentColor is 0xAABBGGRR, which is a COLORREF once alpha is dropped
    COLORREF accent = RegDword(L"Software\\Microsoft\\Windows\\DWM", L"AccentColor", 0xFFD77800) & 0xFFFFFF;
    int lum = (GetRValue(accent) * 299 + GetGValue(accent) * 587 + GetBValue(accent) * 114) / 1000;
    if (dark)
        g_t = {true, RGB(24, 24, 24), RGB(40, 40, 40), RGB(32, 32, 32), RGB(55, 55, 55), RGB(70, 70, 70),
               RGB(255, 255, 255), RGB(170, 170, 170), RGB(90, 90, 90), accent, 0, RGB(251, 191, 36), RGB(248, 113, 113)};
    else
        g_t = {false, RGB(229, 229, 229), RGB(251, 251, 251), RGB(243, 243, 243), RGB(234, 234, 234), RGB(220, 220, 220),
               RGB(26, 26, 26), RGB(96, 96, 96), RGB(170, 170, 170), accent, 0, RGB(157, 93, 0), RGB(196, 43, 28)};
    g_t.onAccent = lum > 150 ? RGB(0, 0, 0) : RGB(255, 255, 255);
}

// Dark title bar on dark mode (DWMWA_USE_IMMERSIVE_DARK_MODE = 20).
static void ThemeTitleBar(HWND h) {
    BOOL dark = g_t.dark;
    DwmSetWindowAttribute(h, 20, &dark, sizeof dark);
}

// Lets the tray menu follow dark mode (uxtheme ordinals 135 SetPreferredAppMode, 136 FlushMenuThemes;
// undocumented but stable since Windows 10 1903; silently skipped if missing).
static void ThemeMenus() {
    static HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!ux) return;
    using SetMode = int(WINAPI*)(int);
    using Flush = void(WINAPI*)();
    if (auto f = (SetMode)(void*)GetProcAddress(ux, MAKEINTRESOURCEA(135))) f(1);  // 1 = AllowDark: follow the system
    if (auto f = (Flush)(void*)GetProcAddress(ux, MAKEINTRESOURCEA(136))) f();
}

static bool IsThemeChange(UINT m, LPARAM lp) {
    return m == WM_SETTINGCHANGE && lp && !lstrcmpW((const wchar_t*)lp, L"ImmersiveColorSet");
}

// ---------- region picker (frozen screen) ----------

static Mode g_mode;
static HWND g_overlay;
static HBITMAP g_shot, g_dim, g_back;
static UINT32* g_shotBits;
static RECT g_vs, g_hover;
static POINT g_a, g_b;
static bool g_drag;
static std::vector<RECT> g_targets;  // window rects in overlay coords, topmost first

static void OpenEditor(std::vector<Frame>&& frames, int w, int h, const RECT& around, const std::wstring& status);
static void StartRecording(RECT r, bool video);

static BOOL CALLBACK AddTarget(HWND h, LPARAM) {
    if (!IsWindowVisible(h) || IsIconic(h)) return TRUE;
    LONG ex = GetWindowLongW(h, GWL_EXSTYLE);
    int cloaked = 0;
    DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof cloaked);
    wchar_t cls[64];
    GetClassNameW(h, cls, 64);
    if (cloaked || (ex & WS_EX_TRANSPARENT) || !lstrcmpW(cls, L"Progman") || !lstrcmpW(cls, L"WorkerW") ||
        ((ex & WS_EX_TOOLWINDOW) && GetWindowTextLengthW(h) == 0))
        return TRUE;
    RECT r;
    if (FAILED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof r))) GetWindowRect(h, &r);
    if (!IntersectRect(&r, &r, &g_vs)) return TRUE;
    OffsetRect(&r, -g_vs.left, -g_vs.top);
    if (r.right - r.left > 20 && r.bottom - r.top > 20) g_targets.push_back(r);
    return TRUE;
}

static RECT TargetAt(POINT p) {
    for (auto& r : g_targets)
        if (PtInRect(&r, p)) return r;
    MONITORINFO mi{sizeof mi};  // the desktop: the whole monitor
    GetMonitorInfoW(MonitorFromPoint({p.x + g_vs.left, p.y + g_vs.top}, MONITOR_DEFAULTTONEAREST), &mi);
    RECT r = mi.rcMonitor;
    OffsetRect(&r, -g_vs.left, -g_vs.top);
    return r;
}

static RECT Norm(POINT a, POINT b) {
    return {min(a.x, b.x), min(a.y, b.y), max(a.x, b.x) + 1, max(a.y, b.y) + 1};
}

static RECT Highlight() { return g_drag ? Norm(g_a, g_b) : g_hover; }

static void CloseOverlay() {
    g_selecting = false;
    g_drag = false;
    if (g_overlay) DestroyWindow(g_overlay);
    g_overlay = nullptr;
    DeleteObject(g_shot); DeleteObject(g_dim); DeleteObject(g_back);
    g_shot = g_dim = g_back = nullptr;
}

static void StartSelect(Mode mode) {
    LoadTheme();
    g_mode = mode;
    g_vs.left = GetSystemMetrics(SM_XVIRTUALSCREEN);
    g_vs.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int w = GetSystemMetrics(SM_CXVIRTUALSCREEN), h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    g_vs.right = g_vs.left + w;
    g_vs.bottom = g_vs.top + h;

    HDC screen = GetDC(nullptr);
    g_shot = Grab(screen, g_vs, false, &g_shotBits);  // capture first, then show the overlay
    ReleaseDC(nullptr, screen);
    UINT32* dim;
    g_dim = NewDib(w, h, &dim);
    g_back = NewDib(w, h);
    if (!g_shot || !g_dim || !g_back) {
        CloseOverlay();
        MessageBeep(MB_ICONERROR);
        return;
    }
    size_t n = (size_t)w * h;
    for (size_t i = 0; i < n; i++) dim[i] = (g_shotBits[i] >> 1) & 0x7F7F7F7F;  // 50% darker

    g_targets.clear();
    EnumWindows(AddTarget, 0);
    POINT c;
    GetCursorPos(&c);
    g_hover = TargetAt({c.x - g_vs.left, c.y - g_vs.top});
    g_drag = false;
    g_overlay = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"bsOverlay", L"", WS_POPUP,
                                g_vs.left, g_vs.top, w, h, nullptr, nullptr, g_inst, nullptr);
    ShowWindow(g_overlay, SW_SHOW);
    UpdateWindow(g_overlay);
    ForceForeground(g_overlay);
    g_selecting = true;
}

static void OnSelected(RECT r) {  // r in overlay coords
    RECT all = {0, 0, g_vs.right - g_vs.left, g_vs.bottom - g_vs.top};
    IntersectRect(&r, &r, &all);
    int w = r.right - r.left, h = r.bottom - r.top;
    RECT screen = r;
    OffsetRect(&screen, g_vs.left, g_vs.top);
    if (w < 2 || h < 2) { CloseOverlay(); return; }
    if (g_mode != M_SNIP) {
        bool video = g_mode == M_VIDEO;
        CloseOverlay();
        StartRecording(screen, video);
        return;
    }
    UINT32* bits;
    HBITMAP b = NewDib(w, h, &bits);
    if (b) CopyRows(bits, w, g_shotBits + (size_t)r.top * all.right + r.left, all.right, w, h);
    CloseOverlay();
    if (!b) { MessageBeep(MB_ICONERROR); return; }
    ClipboardImage(b);  // like Snipping Tool: copied and saved before you touch anything
    bool saved = SaveImage(b, UniquePath(ShotDir(), L"Screenshot " + Stamp(), L".png"));
    std::vector<Frame> f{{b, bits, 0, false, false}};
    OpenEditor(std::move(f), w, h, screen,
               saved ? L"Copied to clipboard and saved to Pictures\\Screenshots. Draw on it, then Copy again."
                     : L"Copied to clipboard (could not save the file).");
}

static RECT DrawPill(HDC dc, int x, int y, const wchar_t* text, int dpi, bool center) {
    HFONT f = UiFont(dpi, 15, FW_SEMIBOLD);
    HGDIOBJ of = SelectObject(dc, f);
    SIZE sz;
    GetTextExtentPoint32W(dc, text, lstrlenW(text), &sz);
    int px = MulDiv(14, dpi, 96), py = MulDiv(7, dpi, 96);
    RECT r = {x, y, x + sz.cx + 2 * px, y + sz.cy + 2 * py};
    if (center) OffsetRect(&r, -(r.right - r.left) / 2, 0);
    HBRUSH bg = CreateSolidBrush(g_t.bar);
    HGDIOBJ ob = SelectObject(dc, bg), op = SelectObject(dc, GetStockObject(NULL_PEN));
    RoundRect(dc, r.left, r.top, r.right + 1, r.bottom + 1, py * 3, py * 3);
    SelectObject(dc, ob); SelectObject(dc, op); DeleteObject(bg);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, g_t.text);
    DrawTextW(dc, text, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(dc, of);
    DeleteObject(f);
    return r;
}

static void InvalidateAround(HWND h, RECT r) {
    InflateRect(&r, MulDiv(80, GetDpiForWindow(h), 96), MulDiv(60, GetDpiForWindow(h), 96));
    InvalidateRect(h, &r, FALSE);
}

static LRESULT CALLBACK OverlayProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_LBUTTONDOWN:
        g_a = g_b = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        InvalidateAround(h, g_hover);
        g_drag = true;
        SetCapture(h);
        return 0;
    case WM_MOUSEMOVE: {
        POINT p = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        RECT old = Highlight();
        if (g_drag) g_b = p;
        else {
            RECT t = TargetAt(p);
            if (EqualRect(&t, &g_hover)) return 0;
            g_hover = t;
        }
        InvalidateAround(h, old);
        InvalidateAround(h, Highlight());
        return 0;
    }
    case WM_LBUTTONUP: {
        if (!g_drag) return 0;
        g_b = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};  // the last WM_MOUSEMOVE can arrive after the button-up
        ReleaseCapture();
        RECT r = Norm(g_a, g_b);
        g_drag = false;
        if (r.right - r.left < 4 && r.bottom - r.top < 4) r = g_hover;  // a click: that window or monitor
        OnSelected(r);
        return 0;
    }
    case WM_RBUTTONUP: CloseOverlay(); return 0;
    case WM_KEYDOWN: if (wp == VK_ESCAPE) CloseOverlay(); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        const RECT& p = ps.rcPaint;
        int dpi = GetDpiForWindow(h);
        HDC back = CreateCompatibleDC(dc), src = CreateCompatibleDC(dc);
        HGDIOBJ ob = SelectObject(back, g_back), os = SelectObject(src, g_dim);
        BitBlt(back, p.left, p.top, p.right - p.left, p.bottom - p.top, src, p.left, p.top, SRCCOPY);
        RECT hl = Highlight(), x;
        if (IntersectRect(&x, &hl, &p)) {
            SelectObject(src, g_shot);
            BitBlt(back, x.left, x.top, x.right - x.left, x.bottom - x.top, src, x.left, x.top, SRCCOPY);
        }
        HBRUSH accent = CreateSolidBrush(g_mode == M_SNIP ? g_t.accent : RGB(230, 40, 40));
        RECT b = hl;
        for (int i = 0; i < MulDiv(2, dpi, 96); i++) { FrameRect(back, &b, accent); InflateRect(&b, -1, -1); }
        DeleteObject(accent);
        if (g_drag) {
            wchar_t s[40];
            swprintf(s, 40, L"%d \x00D7 %d", (int)(hl.right - hl.left), (int)(hl.bottom - hl.top));
            DrawPill(back, hl.left, hl.bottom + MulDiv(8, dpi, 96), s, dpi, false);
        }
        POINT c;
        GetCursorPos(&c);
        MONITORINFO mi{sizeof mi};
        GetMonitorInfoW(MonitorFromPoint(c, MONITOR_DEFAULTTONEAREST), &mi);
        const wchar_t* hint = g_mode == M_SNIP ? L"Snip: drag an area, click a window, or click the desktop for the whole screen  \x00B7  Esc cancels"
                            : g_mode == M_GIF  ? L"Record a GIF: drag an area or click a window  \x00B7  Esc cancels"
                                               : L"Record video: drag an area or click a window  \x00B7  Esc cancels";
        DrawPill(back, (mi.rcMonitor.left + mi.rcMonitor.right) / 2 - g_vs.left, mi.rcMonitor.top - g_vs.top + MulDiv(24, dpi, 96), hint, dpi, true);
        BitBlt(dc, p.left, p.top, p.right - p.left, p.bottom - p.top, back, p.left, p.top, SRCCOPY);
        SelectObject(back, ob); SelectObject(src, os); DeleteDC(back); DeleteDC(src);
        EndPaint(h, &ps);
        return 0;
    }
    }
    return DefWindowProcW(h, m, wp, lp);
}

// ---------- recording ----------

struct Recording {
    RECT r;
    bool video;
    HANDLE thread = nullptr;
    std::atomic<bool> stop{false};
    std::atomic<LONGLONG> elapsed{0};
    bool cancel = false, failed = false;
    int keepSec = 0;
    std::vector<Frame> frames;
    std::wstring path;
    HWND border = nullptr, bar = nullptr;
};
static Recording* g_rec;

static DWORD WINAPI RecordThread(void* arg) {
    auto* rec = (Recording*)arg;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    timeBeginPeriod(1);
    Sleep(150);  // let the selection overlay leave the screen
    {
        int w = rec->r.right - rec->r.left, h = rec->r.bottom - rec->r.top;
        LONGLONG period = 10000000 / (rec->video ? VIDEO_FPS : GIF_FPS), next = 0;
        size_t maxFrames = max<size_t>(10, FRAME_BUDGET / ((size_t)w * h * 4));
        Mp4Writer mp4;
        HDC screen = GetDC(nullptr), mem = nullptr;
        HBITMAP videoBmp = nullptr;
        UINT32* videoBits = nullptr;
        HGDIOBJ old = nullptr;
        if (rec->video) {
            videoBmp = NewDib(w, h, &videoBits);
            mem = CreateCompatibleDC(screen);
            if (videoBmp) old = SelectObject(mem, videoBmp);
            if (!videoBmp || !mp4.Open(rec->path, w, h, VIDEO_FPS)) rec->failed = true;
        }
        LARGE_INTEGER freq, t0, now;
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);
        while (!rec->failed && !rec->stop) {
            QueryPerformanceCounter(&now);
            LONGLONG t = (LONGLONG)((now.QuadPart - t0.QuadPart) * (10000000.0 / freq.QuadPart));
            if (t < next) { Sleep((DWORD)max<LONGLONG>(1, (next - t) / 10000)); continue; }
            next += period;
            if (next <= t) next = t + period;  // fell behind: skip frames instead of bursting
            if (rec->video) {
                GrabInto(mem, screen, rec->r, true);
                if (!mp4.Add(videoBits, w, t)) rec->failed = true;
            } else {
                UINT32* bits;
                HBITMAP b = Grab(screen, rec->r, true, &bits);
                if (!b) break;  // out of memory: keep what we have
                rec->frames.push_back({b, bits, t, false, false});
                if (rec->frames.size() > maxFrames) {  // ponytail: O(n) erase, a few hundred pointers at 15 fps
                    DeleteObject(rec->frames.front().bmp);
                    rec->frames.erase(rec->frames.begin());
                }
            }
            rec->elapsed = t;
        }
        if (rec->video && !mp4.Close()) rec->failed = true;
        if (mem) { SelectObject(mem, old); DeleteDC(mem); }
        if (videoBmp) DeleteObject(videoBmp);
        ReleaseDC(nullptr, screen);
    }
    timeEndPeriod(1);
    CoUninitialize();
    PostMessageW(g_main, WM_REC_DONE, 0, 0);
    return 0;
}

static void StopRecording(bool cancel) {
    if (!g_rec || g_rec->stop) return;
    g_rec->cancel = cancel;
    g_rec->stop = true;
    ShowWindow(g_rec->bar, SW_HIDE);
}

static LRESULT CALLBACK BorderProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_PAINT) {  // red border just outside the recorded area; magenta is see-through
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT r;
        GetClientRect(h, &r);
        HBRUSH key = CreateSolidBrush(RGB(255, 0, 255)), red = CreateSolidBrush(RGB(230, 40, 40));
        FillRect(dc, &r, key);
        for (int i = 0; i < 3; i++) { FrameRect(dc, &r, red); InflateRect(&r, -1, -1); }
        DeleteObject(key); DeleteObject(red);
        EndPaint(h, &ps);
        return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

static LRESULT CALLBACK BarProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_TIMER: InvalidateRect(h, nullptr, FALSE); return 0;
    case WM_SETCURSOR: SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE;
    case WM_LBUTTONUP: {
        RECT c;
        GetClientRect(h, &c);
        int x = GET_X_LPARAM(lp);
        if (x >= c.right * 55 / 100) StopRecording(x >= c.right * 78 / 100);
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT c;
        GetClientRect(h, &c);
        int dpi = GetDpiForWindow(h), pad = MulDiv(6, dpi, 96);
        HBRUSH bg = CreateSolidBrush(g_t.bar), stopBg = CreateSolidBrush(RGB(220, 38, 38)), cancelBg = CreateSolidBrush(g_t.btn);
        FillRect(dc, &c, bg);
        HFONT f = UiFont(dpi, 14, FW_SEMIBOLD);
        HGDIOBJ of = SelectObject(dc, f);
        SetBkMode(dc, TRANSPARENT);
        LONGLONG s = g_rec ? g_rec->elapsed.load() / 10000000 : 0;
        wchar_t text[64];
        if (g_rec && !g_rec->video && g_rec->keepSec < 600)
            swprintf(text, 64, L"%d:%02d  GIF \x00B7 keeps last %ds", (int)(s / 60), (int)(s % 60), g_rec->keepSec);
        else
            swprintf(text, 64, L"%d:%02d  %ls", (int)(s / 60), (int)(s % 60), g_rec && g_rec->video ? L"Video" : L"GIF");
        RECT dot = {pad * 2, 0, pad * 2 + MulDiv(14, dpi, 96), c.bottom};
        SetTextColor(dc, RGB(239, 68, 68));
        DrawTextW(dc, L"\x25CF", -1, &dot, DT_VCENTER | DT_SINGLELINE);
        RECT tr = {dot.right + pad, 0, c.right * 55 / 100, c.bottom};
        SetTextColor(dc, g_t.text);
        DrawTextW(dc, text, -1, &tr, DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        RECT stop = {c.right * 55 / 100, pad, c.right * 78 / 100 - pad / 2, c.bottom - pad};
        RECT cancel = {c.right * 78 / 100 + pad / 2, pad, c.right - pad, c.bottom - pad};
        FillRect(dc, &stop, stopBg);
        FillRect(dc, &cancel, cancelBg);
        SetTextColor(dc, RGB(255, 255, 255));
        DrawTextW(dc, L"Stop", -1, &stop, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SetTextColor(dc, g_t.text);
        DrawTextW(dc, L"Cancel", -1, &cancel, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, of);
        DeleteObject(f); DeleteObject(bg); DeleteObject(stopBg); DeleteObject(cancelBg);
        EndPaint(h, &ps);
        return 0;
    }
    }
    return DefWindowProcW(h, m, wp, lp);
}

static void StartRecording(RECT r, bool video) {
    LoadTheme();
    auto* rec = new Recording;
    rec->r = r;
    rec->video = video;
    int w = r.right - r.left, h = r.bottom - r.top;
    rec->keepSec = (int)(max<size_t>(10, FRAME_BUDGET / ((size_t)w * h * 4)) / GIF_FPS);
    if (video) {
        if (w < 16 || h < 16) { delete rec; MessageBeep(MB_ICONWARNING); return; }
        rec->path = UniquePath(VideoDir(), L"Recording " + Stamp(), L".mp4");
    }
    // Both helper windows are excluded from capture, so they never show up in the recording.
    RECT f = r;
    InflateRect(&f, 3, 3);
    rec->border = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                  L"bsBorder", L"", WS_POPUP, f.left, f.top, f.right - f.left, f.bottom - f.top,
                                  nullptr, nullptr, g_inst, nullptr);
    SetLayeredWindowAttributes(rec->border, RGB(255, 0, 255), 0, LWA_COLORKEY);
    SetWindowDisplayAffinity(rec->border, WDA_EXCLUDEFROMCAPTURE);
    ShowWindow(rec->border, SW_SHOWNOACTIVATE);

    MONITORINFO mi{sizeof mi};
    HMONITOR mon = MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST);
    GetMonitorInfoW(mon, &mi);
    UINT dpi = MonitorDpi(mon);
    int bw = MulDiv(330, dpi, 96), bh = MulDiv(44, dpi, 96), gap = MulDiv(10, dpi, 96);
    int x = max((int)mi.rcWork.left, min((int)r.right - bw, (int)mi.rcWork.right - bw)), y = r.bottom + gap;
    if (y + bh > mi.rcWork.bottom) y = r.top - gap - bh;  // no room below: above
    if (y < mi.rcWork.top) y = r.top + gap;               // no room at all: inside (invisible to capture)
    rec->bar = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"bsBar", L"", WS_POPUP,
                               x, y, bw, bh, nullptr, nullptr, g_inst, nullptr);
    SetWindowDisplayAffinity(rec->bar, WDA_EXCLUDEFROMCAPTURE);
    ShowWindow(rec->bar, SW_SHOWNOACTIVATE);
    SetTimer(rec->bar, 1, 250, nullptr);

    g_rec = rec;
    rec->thread = CreateThread(nullptr, 0, RecordThread, rec, 0, nullptr);
}

static void FinishRecording() {
    Recording* rec = g_rec;
    if (!rec) return;
    g_rec = nullptr;
    WaitForSingleObject(rec->thread, INFINITE);
    CloseHandle(rec->thread);
    DestroyWindow(rec->border);
    DestroyWindow(rec->bar);
    int w = rec->r.right - rec->r.left, h = rec->r.bottom - rec->r.top;
    if (rec->video) {
        if (rec->cancel || rec->failed) {
            DeleteFileW(rec->path.c_str());
            if (rec->failed) Notify(APP_NAME, L"The video recording failed.");
        } else {
            ClipboardFile(rec->path);
            g_lastVideo = rec->path;
            LONGLONG size = FileSize(rec->path);
            std::wstring text = Mb(size) + L", saved in Videos\\Screen Recordings. ";
            text += size > DISCORD_LIMIT ? L"Too big for free Discord (10 MB): click to trim it or make a GIF."
                                         : L"Click to edit it or make a GIF.";
            Notify(L"Video copied: paste it into Discord", text);
        }
    } else if (rec->cancel || rec->frames.empty()) {
        for (auto& f : rec->frames) DeleteObject(f.bmp);
    } else {
        wchar_t s[160];
        swprintf(s, 160, L"%d frames recorded. Click frames and press Delete to cut them, draw or add text, then Copy GIF (or Copy frame for one picture).",
                 (int)rec->frames.size());
        OpenEditor(std::move(rec->frames), w, h, rec->r, s);
    }
    delete rec;
}

// ---------- editor ----------

enum Tool { T_PEN, T_MARKER, T_ARROW, T_BOX, T_TEXT, T_CROP, T_COUNT };
static const wchar_t* TOOL_NAMES[] = {L"Pen", L"Marker", L"Arrow", L"Box", L"Text", L"Crop"};
static const char TOOL_KEYS[] = "PMABTC";
static const COLORREF COLORS[] = {RGB(239, 68, 68), RGB(250, 204, 21), RGB(34, 197, 94), RGB(59, 130, 246), RGB(255, 255, 255), RGB(0, 0, 0)};
static const int NCOLORS = 6;
static const wchar_t* SIZE_NAMES[] = {L"Thin", L"Medium", L"Thick"};
static const int SCALES[] = {100, 75, 50, 33};
static const double SPEEDS[] = {0.5, 1, 2};
static const wchar_t* SPEED_NAMES[] = {L"0.5x speed", L"1x speed", L"2x speed"};

enum { B_TOOL = 0, B_COLOR = 10, B_SIZE = 20, B_UNDO, B_PLAY, B_SPEED, B_SCALE, B_COPY, B_COPY_MP4, B_SAVE, B_COPY_FRAME };

struct Ann {
    Tool tool;
    COLORREF color;
    float width;  // stroke width, or text height
    std::vector<POINT> pts;
    std::wstring text;
};
struct Snap {
    size_t nAnn;
    RECT crop;
    std::vector<bool> del;
};
struct Btn {
    int id;
    RECT rc;
};

struct Editor {
    HWND hwnd = nullptr;
    int w = 0, h = 0, dpi = 96;
    bool multi = false, exported = false;
    bool busy = false, jobMp4 = false, jobCopy = false;  // a GIF/MP4 is being made on a worker thread
    std::wstring jobPath;
    HANDLE job = nullptr;
    std::vector<Frame> frames;
    std::vector<Ann> anns;
    std::vector<Snap> undo;
    RECT crop{};
    int tool = T_PEN, color = 0, size = 1, scale = 0, speed = 1;
    int cur = 0, anchor = 0, hover = -1, stripScroll = 0;
    bool playing = false, dragging = false, typing = false;
    POINT dragFrom{};
    RECT tempCrop{};
    std::wstring status;
    bool warn = false;
    HBITMAP comp = nullptr;
    UINT32* compBits = nullptr;
    HFONT font = nullptr;
    std::vector<Btn> btns;
    int toolbarW = 0;
    RECT canvas{}, strip{}, statusRc{};
    int S(int v) const { return MulDiv(v, dpi, 96); }
};

static std::wstring Label(const Editor& e, int id) {
    if (id >= B_TOOL && id < B_TOOL + T_COUNT) return TOOL_NAMES[id - B_TOOL];
    switch (id) {
    case B_SIZE: return SIZE_NAMES[e.size];
    case B_UNDO: return L"Undo";
    case B_PLAY: return e.playing ? L"Pause" : L"Play";
    case B_SPEED: return SPEED_NAMES[e.speed];
    case B_SCALE: return L"Size " + std::to_wstring(SCALES[e.scale]) + L"%";
    case B_COPY: return e.multi ? L"Copy GIF" : L"Copy";
    case B_COPY_MP4: return L"Copy MP4";
    case B_COPY_FRAME: return L"Copy frame";
    case B_SAVE: return L"Save";
    }
    return L"";
}

static void Layout(Editor& e) {
    RECT c;
    GetClientRect(e.hwnd, &c);
    HDC dc = GetDC(e.hwnd);
    HGDIOBJ of = SelectObject(dc, e.font);
    e.btns.clear();
    int x = e.S(8), top = e.S(7), bh = e.S(32);
    auto add = [&](int id) {
        std::wstring l = Label(e, id);
        SIZE sz;
        GetTextExtentPoint32W(dc, l.c_str(), (int)l.size(), &sz);
        e.btns.push_back({id, {x, top, x + sz.cx + e.S(22), top + bh}});
        x += sz.cx + e.S(24);
    };
    for (int t = 0; t < T_COUNT; t++) add(B_TOOL + t);
    x += e.S(10);
    for (int i = 0; i < NCOLORS; i++) {
        e.btns.push_back({B_COLOR + i, {x, top + e.S(5), x + e.S(22), top + e.S(27)}});
        x += e.S(27);
    }
    x += e.S(10);
    add(B_SIZE);
    add(B_UNDO);
    x += e.S(10);
    if (e.multi) { add(B_PLAY); add(B_SPEED); }
    add(B_SCALE);
    x += e.S(10);
    add(B_COPY);
    if (e.multi) { add(B_COPY_MP4); add(B_COPY_FRAME); }
    add(B_SAVE);
    e.toolbarW = x + e.S(4);
    SelectObject(dc, of);
    ReleaseDC(e.hwnd, dc);
    int tb = e.S(46), sb = e.S(30), st = e.multi ? e.S(112) : 0;
    e.statusRc = {0, c.bottom - sb, c.right, c.bottom};
    e.strip = {0, c.bottom - sb - st, c.right, c.bottom - sb};
    e.canvas = {e.S(12), tb + e.S(10), c.right - e.S(12), c.bottom - sb - st - e.S(10)};
}

static double ViewScale(const Editor& e) {
    double cw = max(1L, e.canvas.right - e.canvas.left), ch = max(1L, e.canvas.bottom - e.canvas.top);
    return min(1.0, min(cw / e.w, ch / e.h));
}

static RECT ViewRect(const Editor& e) {
    double s = ViewScale(e);
    int vw = max(1, (int)(e.w * s)), vh = max(1, (int)(e.h * s));
    int x = e.canvas.left + (e.canvas.right - e.canvas.left - vw) / 2, y = e.canvas.top + (e.canvas.bottom - e.canvas.top - vh) / 2;
    return {x, y, x + vw, y + vh};
}

static POINT ToImage(const Editor& e, POINT p) {
    RECT v = ViewRect(e);
    double s = ViewScale(e);
    return {max(0L, min((LONG)e.w - 1, (LONG)((p.x - v.left) / s))), max(0L, min((LONG)e.h - 1, (LONG)((p.y - v.top) / s)))};
}

static float StrokePx(const Editor& e) {
    static const float k[] = {2, 4, 8};
    return k[e.size] * max(1, max(e.w, e.h) / 700);
}
static float TextPx(const Editor& e) {
    static const float k[] = {0.06f, 0.1f, 0.15f};
    return max(18.f, k[e.size] * min(e.h, e.w * 3 / 4));
}

static void DrawAnns(Gdiplus::Graphics& g, const std::vector<Ann>& anns, const Ann* typing) {
    using namespace Gdiplus;
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    for (auto& a : anns) {
        Color c(255, GetRValue(a.color), GetGValue(a.color), GetBValue(a.color));
        std::vector<PointF> p;
        for (auto& q : a.pts) p.push_back(PointF((REAL)q.x, (REAL)q.y));
        switch (a.tool) {
        case T_PEN:
        case T_MARKER: {
            Color cc = a.tool == T_MARKER ? Color(110, c.GetR(), c.GetG(), c.GetB()) : c;
            REAL wd = a.tool == T_MARKER ? a.width * 4 : a.width;
            if (p.size() == 1) {
                SolidBrush b(cc);
                g.FillEllipse(&b, p[0].X - wd / 2, p[0].Y - wd / 2, wd, wd);
                break;
            }
            Pen pen(cc, wd);
            pen.SetLineJoin(LineJoinRound);
            pen.SetStartCap(LineCapRound);
            pen.SetEndCap(LineCapRound);
            g.DrawLines(&pen, p.data(), (INT)p.size());
            break;
        }
        case T_ARROW: {
            Pen pen(c, a.width);
            AdjustableArrowCap cap(3.5f, 3.5f, TRUE);
            pen.SetCustomEndCap(&cap);
            pen.SetStartCap(LineCapRound);
            g.DrawLine(&pen, p[0], p[1]);
            break;
        }
        case T_BOX: {
            Pen pen(c, a.width);
            pen.SetLineJoin(LineJoinRound);
            g.DrawRectangle(&pen, min(p[0].X, p[1].X), min(p[0].Y, p[1].Y), fabsf(p[1].X - p[0].X), fabsf(p[1].Y - p[0].Y));
            break;
        }
        case T_TEXT: {  // meme style: bold fill with a thick outline, centered on the click
            std::wstring t = a.text;
            if (&a == typing) t += L"|";
            if (t.empty()) break;
            FontFamily impact(L"Impact"), arial(L"Arial");
            bool hasImpact = impact.IsAvailable();
            GraphicsPath path;
            StringFormat sf;
            sf.SetAlignment(StringAlignmentCenter);
            path.AddString(t.c_str(), -1, hasImpact ? &impact : &arial, hasImpact ? FontStyleRegular : FontStyleBold, a.width, p[0], &sf);
            Pen outline(a.color == RGB(0, 0, 0) ? Color(255, 255, 255, 255) : Color(255, 0, 0, 0), max(2.f, a.width / 7));
            outline.SetLineJoin(LineJoinRound);
            g.DrawPath(&outline, &path);
            SolidBrush fill(c);
            g.FillPath(&fill, &path);
            break;
        }
        default: break;
        }
    }
}

static void Compose(const Editor& e, int i, UINT32* dst) {
    memcpy(dst, e.frames[i].bits, (size_t)e.w * e.h * 4);
    if (e.anns.empty()) return;
    Gdiplus::Bitmap bm(e.w, e.h, e.w * 4, PixelFormat32bppRGB, (BYTE*)dst);
    Gdiplus::Graphics g(&bm);
    DrawAnns(g, e.anns, e.typing ? &e.anns.back() : nullptr);
}

static void OutSize(const Editor& e, int& ow, int& oh) {
    ow = max(2, (int)(e.crop.right - e.crop.left) * SCALES[e.scale] / 100);
    oh = max(2, (int)(e.crop.bottom - e.crop.top) * SCALES[e.scale] / 100);
}

// Frame i with drawings, cropped and scaled: what gets copied or saved.
// fullSize: keep the cropped size instead of the GIF's Size setting (single-frame copies).
static HBITMAP RenderOut(const Editor& e, int i, UINT32** bits, bool fullSize = false) {
    int ow, oh;
    OutSize(e, ow, oh);
    if (fullSize) { ow = e.crop.right - e.crop.left; oh = e.crop.bottom - e.crop.top; }
    UINT32* fb;
    HBITMAP full = NewDib(e.w, e.h, &fb);
    if (!full) return nullptr;
    Compose(e, i, fb);
    HBITMAP out = NewDib(ow, oh, bits);
    if (out) Blit(out, 0, 0, ow, oh, full, e.crop.left, e.crop.top, e.crop.right - e.crop.left, e.crop.bottom - e.crop.top);
    DeleteObject(full);
    return out;
}

static std::vector<int> Kept(const Editor& e) {
    std::vector<int> k;
    for (int i = 0; i < (int)e.frames.size(); i++)
        if (!e.frames[i].del) k.push_back(i);
    return k;
}

// How long frame i shows, at the current speed (100 ns). Removed frames are cut, not merged.
static LONGLONG FrameDur(const Editor& e, int i) {
    int n = (int)e.frames.size();
    LONGLONG d = 10000000 / GIF_FPS;
    if (n >= 2) d = i + 1 < n ? e.frames[i + 1].t - e.frames[i].t : (e.frames[n - 1].t - e.frames[0].t) / (n - 1);
    return max<LONGLONG>(10000, (LONGLONG)(d / SPEEDS[e.speed]));
}

static void SetStatus(Editor& e, const std::wstring& s, bool warn = false) {
    e.status = s;
    e.warn = warn;
    InvalidateRect(e.hwnd, nullptr, FALSE);
    UpdateWindow(e.hwnd);
}

static void PushUndo(Editor& e) {
    Snap s{e.anns.size(), e.crop, {}};
    for (auto& f : e.frames) s.del.push_back(f.del);
    e.undo.push_back(std::move(s));
}

static void FinishTyping(Editor& e) {
    if (!e.typing) return;
    e.typing = false;
    if (e.anns.back().text.empty()) {
        e.anns.pop_back();
        e.undo.pop_back();
    }
    InvalidateRect(e.hwnd, nullptr, FALSE);
}

static void Undo(Editor& e) {
    FinishTyping(e);
    if (e.undo.empty()) { MessageBeep(MB_OK); return; }
    Snap s = std::move(e.undo.back());
    e.undo.pop_back();
    e.anns.resize(s.nAnn);
    e.crop = s.crop;
    for (size_t i = 0; i < e.frames.size(); i++) e.frames[i].del = s.del[i];
    InvalidateRect(e.hwnd, nullptr, FALSE);
}

// Runs on a worker thread; the editor ignores input until it's done (see Editor::busy).
static bool Export(const Editor& e, const std::wstring& path, bool mp4) {
    std::vector<int> k = Kept(e);
    int ow, oh;
    OutSize(e, ow, oh);
    RenderFn render = [&](int j, UINT32* dst) {
        UINT32* b;
        HBITMAP o = RenderOut(e, k[j], &b);
        if (o) { memcpy(dst, b, (size_t)ow * oh * 4); DeleteObject(o); }
    };
    ProgressFn progress = [&](int done, int total) { PostMessageW(e.hwnd, WM_EXPORT_PROGRESS, done * 100 / total, 0); };
    bool ok;
    if (mp4) {
        Mp4Writer m;
        ok = m.Open(path, ow, oh, GIF_FPS);
        std::vector<UINT32> buf((size_t)ow * oh);
        LONGLONG t = 0;
        for (size_t j = 0; ok && j < k.size(); j++) {
            render((int)j, buf.data());
            ok = m.Add(buf.data(), ow, t);
            t += FrameDur(e, k[j]);
            progress((int)j + 1, (int)k.size());
        }
        ok = m.Close() && ok;
    } else {
        std::vector<USHORT> delays;  // centiseconds, rounded on the running total so long GIFs don't drift
        LONGLONG t = 0;
        for (int i : k) {
            LONGLONG next = t + FrameDur(e, i);
            delays.push_back((USHORT)max<LONGLONG>(2, (next + 50000) / 100000 - (t + 50000) / 100000));
            t = next;
        }
        ok = SaveGif(path, ow, oh, (int)k.size(), render, delays, progress);
    }
    if (!ok) DeleteFileW(path.c_str());
    return ok;
}

static DWORD WINAPI ExportThread(void* arg) {
    auto* e = (Editor*)arg;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool ok = Export(*e, e->jobPath, e->jobMp4);
    CoUninitialize();
    PostMessageW(e->hwnd, WM_EXPORT_DONE, ok, 0);
    return 0;
}

static void StartExport(Editor& e, const std::wstring& path, bool mp4, bool copy) {
    e.busy = true;
    e.jobPath = path;
    e.jobMp4 = mp4;
    e.jobCopy = copy;
    SetStatus(e, mp4 ? L"Making MP4..." : L"Making GIF...");
    e.job = CreateThread(nullptr, 0, ExportThread, &e, 0, nullptr);
    if (!e.job) { e.busy = false; SetStatus(e, L"Could not start.", true); }
}

static void ExportDone(Editor& e, bool ok) {
    WaitForSingleObject(e.job, INFINITE);
    CloseHandle(e.job);
    e.job = nullptr;
    e.busy = false;
    std::wstring what = e.jobMp4 ? L"MP4" : L"GIF";
    if (!ok) { SetStatus(e, L"Could not make the " + what + L".", true); return; }
    e.exported = true;
    LONGLONG size = FileSize(e.jobPath);
    std::wstring s;
    if (e.jobCopy) {
        ClipboardFile(e.jobPath);
        s = what + L" copied (" + Mb(size) + L"). Paste it into Discord with Ctrl+V.";
    } else s = L"Saved " + e.jobPath + L" (" + Mb(size) + L").";
    bool big = size > DISCORD_LIMIT;
    if (big) s += e.jobMp4 ? L" Over Discord's 10 MB limit: lower Size, crop, or cut frames."
                           : L" Over Discord's 10 MB limit: lower Size, crop, cut frames, or use Copy MP4.";
    SetStatus(e, s, big);
}

static void DoCopy(Editor& e, bool mp4) {
    FinishTyping(e);
    if (!e.multi) {
        UINT32* bits;
        HBITMAP b = RenderOut(e, 0, &bits);
        if (!b) { SetStatus(e, L"Out of memory.", true); return; }
        ClipboardImage(b);
        DeleteObject(b);
        e.exported = true;
        SetStatus(e, L"Copied! Paste it anywhere with Ctrl+V.");
        return;
    }
    StartExport(e, mp4 ? UniquePath(VideoDir(), L"Clip " + Stamp(), L".mp4") : UniquePath(ShotDir(), L"GIF " + Stamp(), L".gif"), mp4, true);
}

// Copies the frame on screen (with drawings and crop, full size) as a picture.
static void DoCopyFrame(Editor& e) {
    FinishTyping(e);
    UINT32* bits;
    HBITMAP b = RenderOut(e, e.cur, &bits, true);
    if (!b) { SetStatus(e, L"Out of memory.", true); return; }
    ClipboardImage(b);
    DeleteObject(b);
    SetStatus(e, L"Frame " + std::to_wstring(e.cur + 1) + L" copied as a picture. Paste it anywhere with Ctrl+V.");
}

static bool EndsWith(const std::wstring& s, const wchar_t* ext) {
    size_t n = wcslen(ext);
    return s.size() >= n && !lstrcmpiW(s.c_str() + s.size() - n, ext);
}

static void DoSave(Editor& e) {
    FinishTyping(e);
    std::wstring dir = ShotDir(), name = (e.multi ? L"GIF " : L"Screenshot ") + Stamp();
    wchar_t file[MAX_PATH];
    lstrcpynW(file, name.c_str(), MAX_PATH);
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = e.hwnd;
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrInitialDir = dir.c_str();
    ofn.lpstrFilter = e.multi ? L"GIF\0*.gif\0MP4 video\0*.mp4\0PNG pictures of the selected frames (or all)\0*.png\0"
                              : L"PNG\0*.png\0JPEG\0*.jpg\0";
    ofn.lpstrDefExt = e.multi ? L"gif" : L"png";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_EXPLORER;
    if (!GetSaveFileNameW(&ofn)) return;
    std::wstring path = file;
    bool ok = false;
    if (!e.multi) {
        UINT32* bits;
        HBITMAP b = RenderOut(e, 0, &bits);
        ok = b && SaveImage(b, path, EndsWith(path, L".jpg") || EndsWith(path, L".jpeg"));
        DeleteObject(b);
    } else if (EndsWith(path, L".png")) {  // the old burst feature: chosen frames as separate pictures
        std::vector<int> pick;
        for (int i = 0; i < (int)e.frames.size(); i++)
            if (e.frames[i].sel && !e.frames[i].del) pick.push_back(i);
        if (pick.empty()) pick = Kept(e);
        std::wstring base = path.substr(0, path.size() - 4);
        ok = true;
        for (int i : pick) {
            UINT32* bits;
            HBITMAP b = RenderOut(e, i, &bits);
            wchar_t suffix[16];
            swprintf(suffix, 16, L" %03d.png", i + 1);
            ok = b && SaveImage(b, base + suffix) && ok;
            DeleteObject(b);
        }
        path = base + L" ###.png (" + std::to_wstring(pick.size()) + L" pictures)";
    } else {
        StartExport(e, path, EndsWith(path, L".mp4"), false);
        return;
    }
    if (ok) e.exported = true;
    SetStatus(e, ok ? L"Saved " + path : L"Could not save " + path, !ok);
}

// frame strip geometry
static int ThumbH(const Editor& e) { return max(e.S(20), (int)(e.strip.bottom - e.strip.top) - e.S(38)); }
static int ThumbW(const Editor& e) { return max(e.S(16), min(e.S(220), ThumbH(e) * e.w / max(1, e.h))); }
static RECT ThumbRect(const Editor& e, int i) {
    int tw = ThumbW(e), x = e.strip.left + e.S(10) + i * (tw + e.S(6)) - e.stripScroll, y = e.strip.top + e.S(28);
    return {x, y, x + tw, y + ThumbH(e)};
}
static void ClampStrip(Editor& e) {
    int total = e.S(20) + (int)e.frames.size() * (ThumbW(e) + e.S(6));
    e.stripScroll = max(0, min(e.stripScroll, total - (int)(e.strip.right - e.strip.left)));
}
static void ShowFrame(Editor& e, int i) {
    e.cur = i;
    RECT r = ThumbRect(e, i);
    if (r.left < e.strip.left + e.S(10)) e.stripScroll -= e.strip.left + e.S(10) - r.left;
    else if (r.right > e.strip.right - e.S(10)) e.stripScroll += r.right - e.strip.right + e.S(10);
    ClampStrip(e);
    InvalidateRect(e.hwnd, nullptr, FALSE);
}

static int NextKept(const Editor& e, int from, int dir) {
    int n = (int)e.frames.size();
    for (int s = 1; s <= n; s++) {
        int i = ((from + dir * s) % n + n) % n;
        if (!e.frames[i].del) return i;
    }
    return from;
}

static void SetPlaying(Editor& e, bool on) {
    e.playing = on && e.multi;
    KillTimer(e.hwnd, 1);
    if (e.playing) {
        if (e.frames[e.cur].del) ShowFrame(e, NextKept(e, e.cur, 1));
        SetTimer(e.hwnd, 1, (UINT)max<LONGLONG>(10, FrameDur(e, e.cur) / 10000), nullptr);
    }
    InvalidateRect(e.hwnd, nullptr, FALSE);
}

static void DeleteFrames(Editor& e) {
    std::vector<int> sel;
    for (int i = 0; i < (int)e.frames.size(); i++)
        if (e.frames[i].sel) sel.push_back(i);
    if (sel.empty()) sel.push_back(e.cur);
    bool restore = true;
    for (int i : sel) restore &= e.frames[i].del;
    int left = 0;
    for (auto& f : e.frames) left += !f.del;
    for (int i : sel) left -= restore ? 0 : !e.frames[i].del;
    if (left < 1) { SetStatus(e, L"A GIF needs at least one frame.", true); return; }
    PushUndo(e);
    for (int i : sel) e.frames[i].del = !restore;
    InvalidateRect(e.hwnd, nullptr, FALSE);
}

static void Command(Editor& e, int id) {
    if (id >= B_TOOL && id < B_TOOL + T_COUNT) {
        FinishTyping(e);
        e.tool = id - B_TOOL;
    } else if (id >= B_COLOR && id < B_COLOR + NCOLORS) {
        e.color = id - B_COLOR;
        if (e.typing) e.anns.back().color = COLORS[e.color];
    } else switch (id) {
        case B_SIZE:
            e.size = (e.size + 1) % 3;
            if (e.typing) e.anns.back().width = TextPx(e);
            break;
        case B_UNDO: Undo(e); break;
        case B_PLAY: SetPlaying(e, !e.playing); break;
        case B_SPEED: e.speed = (e.speed + 1) % 3; break;
        case B_SCALE: e.scale = (e.scale + 1) % 4; break;
        case B_COPY: DoCopy(e, false); break;
        case B_COPY_MP4: DoCopy(e, true); break;
        case B_COPY_FRAME: DoCopyFrame(e); break;
        case B_SAVE: DoSave(e); break;
        }
    InvalidateRect(e.hwnd, nullptr, FALSE);
}

static void PaintEditor(Editor& e) {
    Layout(e);
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(e.hwnd, &ps);
    RECT c;
    GetClientRect(e.hwnd, &c);
    HDC back = CreateCompatibleDC(dc), src = CreateCompatibleDC(dc);
    HBITMAP bb = CreateCompatibleBitmap(dc, max(1L, c.right), max(1L, c.bottom));
    HGDIOBJ ob = SelectObject(back, bb), os = SelectObject(src, e.comp), of = SelectObject(back, e.font);
    SetBkMode(back, TRANSPARENT);
    auto fill = [&](RECT r, COLORREF col) { HBRUSH b = CreateSolidBrush(col); FillRect(back, &r, b); DeleteObject(b); };
    auto frame = [&](RECT r, COLORREF col, int n) {
        HBRUSH b = CreateSolidBrush(col);
        for (int i = 0; i < n; i++) { FrameRect(back, &r, b); InflateRect(&r, -1, -1); }
        DeleteObject(b);
    };
    auto round = [&](RECT r, COLORREF col) {
        HBRUSH b = CreateSolidBrush(col);
        HGDIOBJ o1 = SelectObject(back, b), o2 = SelectObject(back, GetStockObject(NULL_PEN));
        RoundRect(back, r.left, r.top, r.right + 1, r.bottom + 1, e.S(8), e.S(8));
        SelectObject(back, o1); SelectObject(back, o2); DeleteObject(b);
    };
    fill(c, g_t.bg);
    fill({0, 0, c.right, e.S(46)}, g_t.bar);

    // toolbar
    for (auto& b : e.btns) {
        if (b.id >= B_COLOR && b.id < B_COLOR + NCOLORS) {
            int i = b.id - B_COLOR;
            RECT r = b.rc;
            if (i == e.color) { InflateRect(&r, e.S(3), e.S(3)); round(r, g_t.text); InflateRect(&r, -e.S(2), -e.S(2)); round(r, g_t.bar); }
            fill(b.rc, COLORS[i]);
            frame(b.rc, g_t.line, 1);
            continue;
        }
        bool active = b.id == B_TOOL + e.tool, primary = b.id == B_COPY || b.id == B_COPY_MP4;
        COLORREF bg = active ? g_t.accent : primary ? (e.hover == b.id ? RGB(16, 185, 129) : RGB(5, 150, 105))
                             : e.hover == b.id ? g_t.btnHover : g_t.btn;
        round(b.rc, bg);
        SetTextColor(back, active ? g_t.onAccent : primary ? RGB(255, 255, 255) : g_t.text);
        std::wstring l = Label(e, b.id);
        DrawTextW(back, l.c_str(), -1, &b.rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }

    // canvas: current frame with drawings, area outside the crop darkened
    Compose(e, e.cur, e.compBits);
    RECT cr = e.dragging && e.tool == T_CROP ? e.tempCrop : e.crop;
    bool cropped = cr.left > 0 || cr.top > 0 || cr.right < e.w || cr.bottom < e.h;
    if (cropped)
        for (int y = 0; y < e.h; y++) {
            UINT32* row = e.compBits + (size_t)y * e.w;
            bool inside = y >= cr.top && y < cr.bottom;
            for (int x = 0; x < e.w; x++)
                if (!inside || x < cr.left || x >= cr.right) row[x] = (row[x] >> 1) & 0x7F7F7F7F;
        }
    RECT v = ViewRect(e);
    SetStretchBltMode(back, ViewScale(e) < 1 ? HALFTONE : COLORONCOLOR);
    SetBrushOrgEx(back, 0, 0, nullptr);
    StretchBlt(back, v.left, v.top, v.right - v.left, v.bottom - v.top, src, 0, 0, e.w, e.h, SRCCOPY);
    if (cropped) {
        double s = ViewScale(e);
        RECT r = {v.left + (LONG)(cr.left * s), v.top + (LONG)(cr.top * s), v.left + (LONG)(cr.right * s), v.top + (LONG)(cr.bottom * s)};
        frame(r, RGB(255, 255, 255), 1);
    }
    if (e.multi && e.frames[e.cur].del) {
        RECT r = v;
        r.bottom = r.top + e.S(30);
        SetTextColor(back, g_t.danger);
        DrawTextW(back, L"This frame is removed (Delete brings it back)", -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }

    // frame strip
    if (e.multi) {
        fill(e.strip, g_t.strip);
        std::vector<int> k = Kept(e);
        LONGLONG total = 0;
        for (int i : k) total += FrameDur(e, i);
        wchar_t head[200];
        swprintf(head, 200, L"Frame %d of %d  \x00B7  keeping %d (%.1f s)      Click to select, Ctrl or Shift+click for more  \x00B7  Delete cuts or restores  \x00B7  Space plays  \x00B7  \x2190 \x2192 step",
                 e.cur + 1, (int)e.frames.size(), (int)k.size(), total / 1e7);
        RECT hr = {e.strip.left + e.S(10), e.strip.top + e.S(4), e.strip.right - e.S(10), e.strip.top + e.S(26)};
        SetTextColor(back, g_t.sub);
        DrawTextW(back, head, -1, &hr, DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        int saved = SaveDC(back);
        IntersectClipRect(back, e.strip.left, e.strip.top, e.strip.right, e.strip.bottom);
        SetStretchBltMode(back, HALFTONE);
        HBRUSH hatch = CreateHatchBrush(HS_BDIAGONAL, RGB(239, 68, 68));
        for (int i = 0; i < (int)e.frames.size(); i++) {
            RECT r = ThumbRect(e, i);
            if (r.right < e.strip.left || r.left > e.strip.right) continue;
            SelectObject(src, e.frames[i].bmp);
            StretchBlt(back, r.left, r.top, r.right - r.left, r.bottom - r.top, src, 0, 0, e.w, e.h, SRCCOPY);
            if (e.frames[i].del) {
                fill(r, RGB(0, 0, 0));
                FillRect(back, &r, hatch);
            }
            if (e.frames[i].sel) { RECT s = r; InflateRect(&s, e.S(3), e.S(3)); frame(s, g_t.accent, e.S(3)); }
            if (i == e.cur) fill({r.left, r.bottom + e.S(3), r.right, r.bottom + e.S(6)}, g_t.text);
        }
        DeleteObject(hatch);
        RestoreDC(back, saved);
    }

    // status bar
    fill(e.statusRc, g_t.bar);
    RECT sr = e.statusRc;
    sr.left += e.S(12);
    sr.right -= e.S(12);
    int ow, oh;
    OutSize(e, ow, oh);
    wchar_t info[64];
    swprintf(info, 64, L"%d \x00D7 %d", ow, oh);
    SetTextColor(back, g_t.sub);
    DrawTextW(back, info, -1, &sr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    sr.right -= e.S(110);
    SetTextColor(back, e.warn ? g_t.warn : g_t.text);
    std::wstring st = e.status.empty() ? L"Ctrl+C copy  \x00B7  Ctrl+S save  \x00B7  Ctrl+Z undo  \x00B7  Esc close  \x00B7  P M A B T C pick a tool" : e.status;
    DrawTextW(back, st.c_str(), -1, &sr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    BitBlt(dc, 0, 0, c.right, c.bottom, back, 0, 0, SRCCOPY);
    SelectObject(back, of); SelectObject(back, ob); SelectObject(src, os);
    DeleteObject(bb); DeleteDC(back); DeleteDC(src);
    EndPaint(e.hwnd, &ps);
}

static int HitButton(const Editor& e, POINT p) {
    for (auto& b : e.btns)
        if (PtInRect(&b.rc, p)) return b.id;
    return -1;
}

static void ClickStrip(Editor& e, POINT p, WPARAM keys) {
    for (int i = 0; i < (int)e.frames.size(); i++) {
        RECT r = ThumbRect(e, i);
        if (!PtInRect(&r, p)) continue;
        SetPlaying(e, false);
        if (keys & MK_CONTROL) e.frames[i].sel = !e.frames[i].sel;
        else {
            for (auto& f : e.frames) f.sel = false;
            if (keys & MK_SHIFT)
                for (int j = min(i, e.anchor); j <= max(i, e.anchor); j++) e.frames[j].sel = true;
            else e.frames[i].sel = true;
        }
        if (!(keys & MK_SHIFT)) e.anchor = i;
        ShowFrame(e, i);
        return;
    }
}

static LRESULT CALLBACK EditorProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    auto* e = (Editor*)GetWindowLongPtrW(h, GWLP_USERDATA);
    if (m == WM_NCCREATE) {
        e = (Editor*)((CREATESTRUCTW*)lp)->lpCreateParams;
        e->hwnd = h;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)e);
    }
    if (!e) return DefWindowProcW(h, m, wp, lp);
    if (e->busy && (m == WM_LBUTTONDOWN || m == WM_RBUTTONUP || m == WM_KEYDOWN || m == WM_CHAR || m == WM_MOUSEWHEEL || m == WM_CLOSE))
        return 0;  // a GIF/MP4 is being made from this editor's frames
    if (IsThemeChange(m, lp)) {
        LoadTheme();
        ThemeTitleBar(h);
        InvalidateRect(h, nullptr, FALSE);
    }
    switch (m) {
    case WM_EXPORT_PROGRESS: {
        wchar_t st[64];
        swprintf(st, 64, L"Making %ls... %d%%", e->jobMp4 ? L"MP4" : L"GIF", (int)wp);
        SetStatus(*e, st);
        return 0;
    }
    case WM_EXPORT_DONE: ExportDone(*e, wp != 0); return 0;
    case WM_CREATE:
        e->dpi = GetDpiForWindow(h);
        e->font = UiFont(e->dpi);
        return 0;
    case WM_DPICHANGED: {
        e->dpi = HIWORD(wp);
        DeleteObject(e->font);
        e->font = UiFont(e->dpi);
        auto* r = (RECT*)lp;
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_GETMINMAXINFO: {
        auto* mm = (MINMAXINFO*)lp;
        mm->ptMinTrackSize = {e->S(600), e->S(360)};
        return 0;
    }
    case WM_SIZE: Layout(*e); ClampStrip(*e); InvalidateRect(h, nullptr, FALSE); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: PaintEditor(*e); return 0;
    case WM_SETCURSOR: {
        if (LOWORD(lp) != HTCLIENT) break;
        POINT p;
        GetCursorPos(&p);
        ScreenToClient(h, &p);
        RECT v = ViewRect(*e);
        if (HitButton(*e, p) >= 0 || (e->multi && PtInRect(&e->strip, p))) SetCursor(LoadCursorW(nullptr, IDC_HAND));
        else if (PtInRect(&v, p)) SetCursor(LoadCursorW(nullptr, e->tool == T_TEXT ? IDC_IBEAM : IDC_CROSS));
        else SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        return TRUE;
    }
    case WM_MOUSELEAVE:
        e->hover = -1;
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_MOUSEMOVE: {
        POINT p = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        int hv = HitButton(*e, p);
        if (hv != e->hover) {
            e->hover = hv;
            TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, h, 0};
            TrackMouseEvent(&t);
            InvalidateRect(h, nullptr, FALSE);
        }
        if (!e->dragging) return 0;
        POINT q = ToImage(*e, p);
        if (e->tool == T_CROP) e->tempCrop = Norm(e->dragFrom, q);
        else if (e->tool == T_PEN || e->tool == T_MARKER) {
            POINT l = e->anns.back().pts.back();
            if (l.x != q.x || l.y != q.y) e->anns.back().pts.push_back(q);
        } else e->anns.back().pts[1] = q;
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_LBUTTONDOWN: {
        SetFocus(h);
        POINT p = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        int b = HitButton(*e, p);
        if (b >= 0) { Command(*e, b); return 0; }
        if (e->multi && PtInRect(&e->strip, p)) { ClickStrip(*e, p, wp); return 0; }
        RECT v = ViewRect(*e);
        if (!PtInRect(&v, p)) { FinishTyping(*e); return 0; }
        FinishTyping(*e);
        POINT q = ToImage(*e, p);
        if (e->tool == T_CROP) {
            e->dragFrom = q;
            e->tempCrop = {q.x, q.y, q.x, q.y};
        } else {
            PushUndo(*e);
            bool text = e->tool == T_TEXT, line = e->tool == T_ARROW || e->tool == T_BOX;
            Ann a{(Tool)e->tool, COLORS[e->color], text ? TextPx(*e) : StrokePx(*e), {q}, L""};
            if (line) a.pts.push_back(q);
            e->anns.push_back(a);
            if (text) {
                e->typing = true;
                InvalidateRect(h, nullptr, FALSE);
                return 0;
            }
        }
        e->dragging = true;
        SetCapture(h);
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_LBUTTONUP: {
        if (!e->dragging) return 0;
        EditorProc(h, WM_MOUSEMOVE, wp, lp);  // include the release point
        e->dragging = false;
        ReleaseCapture();
        if (e->tool == T_CROP) {
            RECT r = e->tempCrop;
            if (r.right - r.left >= 4 && r.bottom - r.top >= 4) {
                PushUndo(*e);
                e->crop = r;
            }
        } else if (e->tool == T_ARROW || e->tool == T_BOX) {
            auto& pts = e->anns.back().pts;
            if (abs(pts[1].x - pts[0].x) < 3 && abs(pts[1].y - pts[0].y) < 3) {  // a click, not a drag
                e->anns.pop_back();
                e->undo.pop_back();
            }
        }
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_RBUTTONUP:
        if (e->tool == T_CROP && (e->crop.left || e->crop.top || e->crop.right != e->w || e->crop.bottom != e->h)) {
            PushUndo(*e);
            e->crop = {0, 0, e->w, e->h};
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    case WM_MOUSEWHEEL: {
        POINT p = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        ScreenToClient(h, &p);
        if (!e->multi) return 0;
        e->stripScroll -= GET_WHEEL_DELTA_WPARAM(wp) * (ThumbW(*e) + e->S(6)) / WHEEL_DELTA;
        ClampStrip(*e);
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_TIMER:
        if (e->playing) {
            ShowFrame(*e, NextKept(*e, e->cur, 1));
            SetTimer(h, 1, (UINT)max<LONGLONG>(10, FrameDur(*e, e->cur) / 10000), nullptr);
        }
        return 0;
    case WM_CHAR: {
        if (!e->typing) return 0;
        std::wstring& t = e->anns.back().text;
        wchar_t ch = (wchar_t)wp;
        if (ch == 8) { if (!t.empty()) t.pop_back(); }
        else if (ch == 13) { if (GetKeyState(VK_SHIFT) < 0) t += L'\n'; else FinishTyping(*e); }
        else if (ch == 27) FinishTyping(*e);
        else if (ch >= 32) t += ch;
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_KEYDOWN: {
        bool ctrl = GetKeyState(VK_CONTROL) < 0;
        if (e->typing && !ctrl) return 0;  // letters go to WM_CHAR
        if (ctrl) {
            if (wp == 'C' && e->multi && GetKeyState(VK_MENU) < 0) DoCopyFrame(*e);
            else if (wp == 'C') DoCopy(*e, GetKeyState(VK_SHIFT) < 0 && e->multi);
            else if (wp == 'S') DoSave(*e);
            else if (wp == 'Z') Undo(*e);
            else if (wp == 'A' && e->multi) {
                for (auto& f : e->frames) f.sel = true;
                InvalidateRect(h, nullptr, FALSE);
            }
            return 0;
        }
        if (wp == VK_ESCAPE) PostMessageW(h, WM_CLOSE, 0, 0);
        else if (e->multi && (wp == VK_DELETE || wp == VK_BACK)) DeleteFrames(*e);
        else if (e->multi && wp == 'F') DoCopyFrame(*e);
        else if (e->multi && wp == VK_SPACE) SetPlaying(*e, !e->playing);
        else if (e->multi && (wp == VK_LEFT || wp == VK_RIGHT)) {
            SetPlaying(*e, false);
            int i = max(0, min((int)e->frames.size() - 1, e->cur + (wp == VK_RIGHT ? 1 : -1)));
            for (auto& f : e->frames) f.sel = false;
            e->frames[i].sel = true;
            e->anchor = i;
            ShowFrame(*e, i);
        } else if (const char* k = strchr(TOOL_KEYS, (int)wp); k && wp) Command(*e, B_TOOL + (int)(k - TOOL_KEYS));
        return 0;
    }
    case WM_SYSCOMMAND:
        if ((wp & 0xFFF0) == SC_KEYMENU && lp == 0) return 0;  // a bare Alt tap (see ForceForeground)
        break;
    case WM_CLOSE:
        if (e->multi && !e->exported &&
            MessageBoxW(h, L"Close without copying or saving this recording?", APP_NAME, MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
            return 0;
        DestroyWindow(h);
        return 0;
    case WM_NCDESTROY:
        for (auto& f : e->frames) DeleteObject(f.bmp);
        DeleteObject(e->comp);
        DeleteObject(e->font);
        delete e;
        SetWindowLongPtrW(h, GWLP_USERDATA, 0);
        return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

static void OpenEditor(std::vector<Frame>&& frames, int w, int h, const RECT& around, const std::wstring& status) {
    auto* e = new Editor;
    e->frames = std::move(frames);
    e->w = w;
    e->h = h;
    e->multi = e->frames.size() > 1;
    e->crop = {0, 0, w, h};
    e->status = status;
    e->comp = NewDib(w, h, &e->compBits);
    if (!e->comp) {
        for (auto& f : e->frames) DeleteObject(f.bmp);
        delete e;
        MessageBeep(MB_ICONERROR);
        return;
    }
    if (e->multi) {
        e->frames[0].sel = true;
        while (e->scale < 3 && w * SCALES[e->scale] / 100 > 960) e->scale++;  // big GIFs blow past Discord's limit
    }
    HMONITOR mon = MonitorFromRect(&around, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(mon, &mi);
    const RECT& wa = mi.rcWork;
    DWORD style = WS_OVERLAPPEDWINDOW;
    wchar_t title[64];
    swprintf(title, 64, L"%ls - %ls", APP_NAME, e->multi ? L"GIF" : L"Snip");
    LoadTheme();
    HWND hw = CreateWindowExW(0, L"bsEditor", title, style, wa.left, wa.top, 100, 100, nullptr, nullptr, g_inst, e);
    if (!hw) return;
    ThemeTitleBar(hw);
    // size the window to the picture (never past 90% of the screen), wide enough for the toolbar
    Layout(*e);
    int extra = e->S(46 + 20 + 30) + (e->multi ? e->S(112) : 0);
    int cw = max(e->toolbarW, w + e->S(24)), ch = max(e->S(300), h + extra);
    RECT r = {0, 0, cw, ch};
    AdjustWindowRectExForDpi(&r, style, FALSE, 0, e->dpi);
    int ww = min((int)(r.right - r.left), (int)(wa.right - wa.left) * 9 / 10), wh = min((int)(r.bottom - r.top), (int)(wa.bottom - wa.top) * 9 / 10);
    SetWindowPos(hw, nullptr, wa.left + (wa.right - wa.left - ww) / 2, wa.top + (wa.bottom - wa.top - wh) / 2, ww, wh, SWP_NOZORDER);
    ShowWindow(hw, SW_SHOW);
    ForceForeground(hw);
}

static void OpenVideoInEditor(const std::wstring& path) {
    std::vector<Frame> f;
    int w = 0, h = 0;
    HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    bool ok = LoadVideo(path, f, w, h);
    SetCursor(old);
    if (!ok) { Notify(APP_NAME, L"Could not open that video."); return; }
    POINT p;
    GetCursorPos(&p);
    RECT around = {p.x, p.y, p.x + 1, p.y + 1};
    OpenEditor(std::move(f), w, h, around, L"Video opened. Cut frames, draw or crop, then Copy GIF or Copy MP4.");
}

// ---------- install, uninstall, start with Windows ----------

static const wchar_t* RUN_KEY = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t* UNINSTALL_KEY = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\BetterScreenshot";

static std::wstring SelfPath() {
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    return p;
}
static std::wstring InstallDir() { return KnownDir(FOLDERID_UserProgramFiles, L"Better Screenshot", false); }
static std::wstring InstalledExe() { return InstallDir() + L"\\" + EXE_NAME; }
static std::wstring ShortcutPath() { return KnownDir(FOLDERID_Programs, nullptr, false) + L"\\Better Screenshot.lnk"; }

static bool AutostartOn() {
    return RegGetValueW(HKEY_CURRENT_USER, RUN_KEY, APP_NAME, RRF_RT_REG_SZ, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
}

static void SetAutostart(const std::wstring& exe) {  // empty: turn off
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS) return;
    if (exe.empty()) RegDeleteValueW(k, APP_NAME);
    else {
        std::wstring v = L"\"" + exe + L"\"";
        RegSetValueExW(k, APP_NAME, 0, REG_SZ, (const BYTE*)v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
    }
    RegCloseKey(k);
}

static void CloseRunningInstance() {
    HWND h = FindWindowW(L"bsMain", nullptr);
    DWORD pid = 0;
    if (!h || (GetWindowThreadProcessId(h, &pid), pid == GetCurrentProcessId())) return;
    HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
    PostMessageW(h, WM_CLOSE, 0, 0);
    if (p) { WaitForSingleObject(p, 5000); CloseHandle(p); }
}

static bool Install(bool quiet) {
    std::wstring self = SelfPath(), dir = InstallDir(), exe = InstalledExe();
    CloseRunningInstance();
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    if (lstrcmpiW(self.c_str(), exe.c_str())) {
        bool copied = false;
        for (int i = 0; i < 20 && !(copied = CopyFileW(self.c_str(), exe.c_str(), FALSE)); i++) Sleep(250);
        if (!copied) {
            if (!quiet) MessageBoxW(nullptr, L"Could not copy Better Screenshot into place. Is it still running?", APP_NAME, MB_ICONERROR);
            return false;
        }
    }
    SetAutostart(exe);
    Com<IShellLinkW> sl;
    Com<IPersistFile> pf;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl.p)))) {
        sl->SetPath(exe.c_str());
        sl->SetDescription(L"Screenshots, GIFs and screen recordings");
        if (SUCCEEDED(sl->QueryInterface(IID_PPV_ARGS(&pf.p)))) pf->Save(ShortcutPath().c_str(), TRUE);
    }
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, UNINSTALL_KEY, 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr) == ERROR_SUCCESS) {
        auto str = [&](const wchar_t* n, const std::wstring& v) {
            RegSetValueExW(k, n, 0, REG_SZ, (const BYTE*)v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
        };
        auto num = [&](const wchar_t* n, DWORD v) { RegSetValueExW(k, n, 0, REG_DWORD, (const BYTE*)&v, sizeof v); };
        str(L"DisplayName", APP_NAME);
        str(L"DisplayVersion", VERSION);
        str(L"DisplayIcon", exe);
        str(L"InstallLocation", dir);
        str(L"UninstallString", L"\"" + exe + L"\" --uninstall");
        num(L"NoModify", 1);
        num(L"NoRepair", 1);
        num(L"EstimatedSize", (DWORD)(FileSize(exe) / 1024));
        RegCloseKey(k);
    }
    std::wstring cmd = L"\"" + exe + L"\" --welcome";
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi;
    if (CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    return true;
}

static void Uninstall(bool quiet) {
    CloseRunningInstance();
    SetAutostart(L"");
    DeleteFileW(ShortcutPath().c_str());
    RegDeleteTreeW(HKEY_CURRENT_USER, UNINSTALL_KEY);
    if (!quiet) MessageBoxW(nullptr, L"Better Screenshot was removed. Your screenshots and recordings were kept.", APP_NAME, MB_ICONINFORMATION);
    // The running .exe can't delete itself: a hidden cmd removes the folder once this process has exited.
    std::wstring cmd = L"cmd.exe /c ping 127.0.0.1 -n 3 > nul & rmdir /s /q \"" + InstallDir() + L"\"";
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi;
    if (CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

// ---------- hotkeys, tray, main ----------

// A low-level hook rather than RegisterHotKey: Windows already owns Win+Shift+S and Win+Shift+R.
// It runs on its own thread so slow work on the UI thread (making a GIF) never lags typing.
static LRESULT CALLBACK KeyboardProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION) {
        auto* k = (KBDLLHOOKSTRUCT*)lp;
        DWORD vk = k->vkCode;
        bool down = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN;
        if (!down) {
            if (vk == g_heldVk) { g_heldVk = 0; return 1; }
        } else if (vk == 'S' || vk == 'G' || vk == 'R') {
            bool win = (GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000;
            if (win && (GetAsyncKeyState(VK_SHIFT) & 0x8000)) {
                if (vk != g_heldVk) {  // ignore auto-repeat
                    g_heldVk = vk;
                    INPUT in[2] = {};  // tap an unused key so letting go of Win doesn't open Start
                    in[0].type = in[1].type = INPUT_KEYBOARD;
                    in[0].ki.wVk = in[1].ki.wVk = 0xE8;
                    in[1].ki.dwFlags = KEYEVENTF_KEYUP;
                    SendInput(2, in, sizeof(INPUT));
                    PostMessageW(g_main, vk == 'S' ? WM_SNIP : vk == 'G' ? WM_GIF : WM_VIDEO, 0, 0);
                }
                return 1;
            }
        } else if (vk == VK_ESCAPE && g_selecting) {
            PostMessageW(g_main, WM_CANCEL, 0, 0);
            return 1;
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

static DWORD WINAPI HookThread(void*) {
    SetWindowsHookExW(WH_KEYBOARD_LL, KeyboardProc, g_inst, 0);
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {}
    return 0;
}

static void Hotkey(Mode mode) {
    if (g_selecting) return;
    if (g_rec) { if (mode != M_SNIP) StopRecording(false); return; }
    StartSelect(mode);
}

static void Welcome() {
    Notify(L"Better Screenshot is ready", L"Win+Shift+S snip  \x00B7  Win+Shift+G GIF  \x00B7  Win+Shift+R video. It starts with Windows; right-click the tray icon for more.");
}

enum { CMD_SNIP = 1, CMD_GIF, CMD_VIDEO, CMD_OPEN_VIDEO, CMD_SHOTS, CMD_VIDEOS, CMD_AUTOSTART, CMD_EXIT };

static LRESULT CALLBACK MainProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (IsThemeChange(m, lp)) { LoadTheme(); ThemeMenus(); }
    switch (m) {
    case WM_SNIP: Hotkey(M_SNIP); return 0;
    case WM_GIF: Hotkey(M_GIF); return 0;
    case WM_VIDEO: Hotkey(M_VIDEO); return 0;
    case WM_CANCEL: CloseOverlay(); return 0;
    case WM_REC_DONE: FinishRecording(); return 0;
    case WM_HELLO: Welcome(); return 0;
    case WM_TRAY:
        if (lp == WM_LBUTTONUP) Hotkey(M_SNIP);
        else if (lp == NIN_BALLOONUSERCLICK && !g_lastVideo.empty()) OpenVideoInEditor(g_lastVideo);
        else if (lp == WM_RBUTTONUP) {
            HMENU menu = CreatePopupMenu();
            AppendMenuW(menu, MF_STRING, CMD_SNIP, L"Snip\tWin+Shift+S");
            AppendMenuW(menu, MF_STRING, CMD_GIF, g_rec ? L"Stop recording\tWin+Shift+G" : L"Record a GIF\tWin+Shift+G");
            AppendMenuW(menu, MF_STRING, CMD_VIDEO, g_rec ? L"Stop recording\tWin+Shift+R" : L"Record video\tWin+Shift+R");
            AppendMenuW(menu, MF_STRING, CMD_OPEN_VIDEO, L"Make a GIF from a video...");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING, CMD_SHOTS, L"Open screenshots folder");
            AppendMenuW(menu, MF_STRING, CMD_VIDEOS, L"Open recordings folder");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING | (AutostartOn() ? MF_CHECKED : 0), CMD_AUTOSTART, L"Start with Windows");
            AppendMenuW(menu, MF_STRING, CMD_EXIT, L"Exit");
            POINT p;
            GetCursorPos(&p);
            SetForegroundWindow(h);
            int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, h, nullptr);
            DestroyMenu(menu);
            if (cmd == CMD_SNIP || cmd == CMD_GIF || cmd == CMD_VIDEO) {
                Sleep(250);  // let the menu fade before the screen is frozen
                Hotkey(cmd == CMD_SNIP ? M_SNIP : cmd == CMD_GIF ? M_GIF : M_VIDEO);
            } else if (cmd == CMD_OPEN_VIDEO) {
                wchar_t file[MAX_PATH] = L"";
                std::wstring dir = VideoDir();
                OPENFILENAMEW ofn{};
                ofn.lStructSize = sizeof ofn;
                ofn.lpstrFile = file;
                ofn.nMaxFile = MAX_PATH;
                ofn.lpstrInitialDir = dir.c_str();
                ofn.lpstrFilter = L"Videos\0*.mp4;*.mov;*.wmv;*.avi;*.mkv\0";
                ofn.Flags = OFN_FILEMUSTEXIST | OFN_EXPLORER;
                if (GetOpenFileNameW(&ofn)) OpenVideoInEditor(file);
            } else if (cmd == CMD_SHOTS) OpenPath(ShotDir());
            else if (cmd == CMD_VIDEOS) OpenPath(VideoDir());
            else if (cmd == CMD_AUTOSTART) SetAutostart(AutostartOn() ? L"" : SelfPath());
            else if (cmd == CMD_EXIT) DestroyWindow(h);
        }
        return 0;
    case WM_DESTROY:
        if (g_rec) { StopRecording(true); WaitForSingleObject(g_rec->thread, 5000); }
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        PostQuitMessage(0);
        return 0;
    }
    if (m == g_taskbarCreated) Shell_NotifyIconW(NIM_ADD, &g_nid);  // Explorer restarted
    return DefWindowProcW(h, m, wp, lp);
}

static void AddClass(const wchar_t* name, WNDPROC proc, LPCWSTR cursor) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = proc;
    wc.hInstance = g_inst;
    wc.hCursor = LoadCursorW(nullptr, cursor);
    wc.hIcon = g_icon;
    wc.lpszClassName = name;
    RegisterClassW(&wc);
}

// Headless checks of capture and the encoders: BetterScreenshot.exe --selftest <folder>
static int SelfTest(const std::wstring& dir) {
    int fail = 0;
    HDC screen = GetDC(nullptr);
    UINT32* bits;
    RECT r = {0, 0, 200, 120};
    HBITMAP shot = Grab(screen, r, true, &bits);
    ReleaseDC(nullptr, screen);
    if (!shot || !SaveImage(shot, dir + L"\\capture.png")) fail |= 1;
    DeleteObject(shot);

    const int w = 320, h = 240, n = 30;  // red band on top, a white square moving right
    auto render = [&](int i, UINT32* out) {
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                out[y * w + x] = y < 40 ? 0xFF0000 : (x >= i * 8 && x < i * 8 + 40 && y >= 100 && y < 140) ? 0xFFFFFF : 0x202060;
    };
    std::vector<USHORT> delays(n, 7);
    if (!SaveGif(dir + L"\\test.gif", w, h, n, render, delays, nullptr)) fail |= 2;
    Mp4Writer mp4;
    std::vector<UINT32> buf(w * h);
    bool ok = mp4.Open(dir + L"\\test.mp4", w, h, 30);
    for (int i = 0; ok && i < n; i++) {
        render(i, buf.data());
        ok = mp4.Add(buf.data(), w, i * 333333LL);
    }
    if (!(mp4.Close() && ok)) fail |= 4;
    std::vector<Frame> frames;
    int vw, vh;
    if (!LoadVideo(dir + L"\\test.mp4", frames, vw, vh) || vw != w || vh != h || frames.size() < 10) fail |= 8;
    else {
        UINT32 top = frames[0].bits[10 * w + 10] & 0xFFFFFF, bottom = frames[0].bits[(h - 10) * w + 10] & 0xFFFFFF;
        if ((top >> 16) < 200 || (bottom >> 16) > 100) fail |= 16;  // upside-down video
        SaveImage(frames[0].bmp, dir + L"\\decoded.png");
    }
    for (auto& f : frames) DeleteObject(f.bmp);

    // timings at full-screen size
    RECT vs = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    int fw = vs.right, fh = vs.bottom;
    LARGE_INTEGER q, a, b;
    QueryPerformanceFrequency(&q);
    auto ms = [&] { return (b.QuadPart - a.QuadPart) * 1000.0 / q.QuadPart; };
    FILE* log = _wfopen((dir + L"\\bench.txt").c_str(), L"w");
    screen = GetDC(nullptr);
    UINT32* fb;
    HBITMAP big = NewDib(fw, fh, &fb);
    HDC mem = CreateCompatibleDC(screen);
    HGDIOBJ o = SelectObject(mem, big);
    for (DWORD rop : {(DWORD)SRCCOPY, (DWORD)(SRCCOPY | CAPTUREBLT)}) {
        QueryPerformanceCounter(&a);
        for (int i = 0; i < 10; i++) { BitBlt(mem, 0, 0, fw, fh, screen, 0, 0, rop); GdiFlush(); }
        QueryPerformanceCounter(&b);
        fprintf(log, "BitBlt %dx%d %s: %.1f ms\n", fw, fh, rop == SRCCOPY ? "SRCCOPY" : "CAPTUREBLT", ms() / 10);
    }
    SelectObject(mem, o); DeleteDC(mem); ReleaseDC(nullptr, screen);
    QueryPerformanceCounter(&a);
    SaveGif(dir + L"\\big.gif", fw, fh, 5, [&](int, UINT32* out) { memcpy(out, fb, (size_t)fw * fh * 4); }, std::vector<USHORT>(5, 7), nullptr);
    QueryPerformanceCounter(&b);
    fprintf(log, "GIF frame %dx%d: %.1f ms\n", fw, fh, ms() / 5);
    fclose(log);
    DeleteObject(big);
    return fail;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    g_inst = inst;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    Gdiplus::GdiplusStartupInput gsi;
    ULONG_PTR gdipToken;
    Gdiplus::GdiplusStartup(&gdipToken, &gsi, nullptr);
    MFStartup(MF_VERSION);

    int argc;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    auto flag = [&](const wchar_t* f) {
        for (int i = 1; i < argc; i++)
            if (!lstrcmpiW(argv[i], f)) return true;
        return false;
    };
    if (argc >= 3 && !lstrcmpW(argv[1], L"--selftest")) return SelfTest(argv[2]);
    if (flag(L"--uninstall")) { Uninstall(flag(L"--quiet")); return 0; }
    bool install = flag(L"--install");
    if (install || (!flag(L"--portable") && lstrcmpiW(SelfPath().c_str(), InstalledExe().c_str()))) {
        if (!install) {
            int r = MessageBoxW(nullptr,
                L"Install Better Screenshot?\n\n"
                L"Win+Shift+S  snip (with a mini editor)\nWin+Shift+G  record a GIF\nWin+Shift+R  record a video\n\n"
                L"It installs just for you (no admin needed), starts with Windows, and can be removed from Settings > Apps.\n\n"
                L"Yes: install     No: just run it this time",
                APP_NAME, MB_YESNOCANCEL | MB_ICONQUESTION);
            if (r == IDCANCEL) return 0;
            install = r == IDYES;
        }
        if (install) return Install(flag(L"--quiet")) ? 0 : 1;
    }

    CreateMutexW(nullptr, TRUE, L"BetterScreenshot-single-instance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {  // already running: say hello from the running copy
        if (HWND h = FindWindowW(L"bsMain", nullptr)) PostMessageW(h, WM_HELLO, 0, 0);
        return 0;
    }

    LoadTheme();
    ThemeMenus();
    g_icon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE);
    LoadIconMetric(inst, MAKEINTRESOURCEW(1), LIM_SMALL, &g_iconSmall);
    AddClass(L"bsMain", MainProc, IDC_ARROW);
    AddClass(L"bsOverlay", OverlayProc, IDC_CROSS);
    AddClass(L"bsBorder", BorderProc, IDC_ARROW);
    AddClass(L"bsBar", BarProc, IDC_HAND);
    AddClass(L"bsEditor", EditorProc, IDC_ARROW);

    g_main = CreateWindowExW(WS_EX_TOOLWINDOW, L"bsMain", APP_NAME, WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    g_nid.cbSize = sizeof g_nid;
    g_nid.hWnd = g_main;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAY;
    g_nid.hIcon = g_iconSmall ? g_iconSmall : g_icon;
    lstrcpynW(g_nid.szTip, L"Better Screenshot: Win+Shift+S snip, G GIF, R video", ARRAYSIZE(g_nid.szTip));
    Shell_NotifyIconW(NIM_ADD, &g_nid);
    if (flag(L"--welcome")) Welcome();

    CloseHandle(CreateThread(nullptr, 0, HookThread, nullptr, 0, nullptr));

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    MFShutdown();
    Gdiplus::GdiplusShutdown(gdipToken);
    return 0;
}
