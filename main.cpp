#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <wincodec.h>
#include <shlwapi.h>
#include <cstdio>
#include <cstdarg>
#include <string>
#include <vector>
#include <algorithm>
#include <cwctype>
#include <cstring>

namespace {

struct VertexTL {
    float x, y, z, rhw;
    D3DCOLOR color;
    float u, v;
};
constexpr DWORD FVF_TL = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;

using EndScene_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*);
using Reset_t    = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);

HMODULE            g_selfModule   = nullptr;
EndScene_t         g_origEndScene = nullptr;
Reset_t            g_origReset    = nullptr;
void**             g_vtable       = nullptr;
IDirect3DDevice9*  g_liveDev      = nullptr;

bool               g_overlayEnabled = false;
bool               g_photoMode      = false;
bool               g_muted          = false;
bool               g_consoleReady   = false;
bool               g_loggedFirstEnd = false;
ULONGLONG          g_endSceneCalls  = 0;
ULONGLONG          g_lastLogTick    = 0;

std::wstring       g_rootDir;
std::wstring       g_reportPath;
CRITICAL_SECTION   g_logCs;
bool               g_logCsReady     = false;

std::vector<std::wstring> g_videos;
std::vector<std::wstring> g_photos;
int                g_videoIdx       = 0;
int                g_photoIdx       = 0;

IDirect3DTexture9* g_frameTex       = nullptr;
UINT               g_frameW         = 0;
UINT               g_frameH         = 0;
IDirect3DTexture9* g_bezelTex       = nullptr;

IMFSourceReader*   g_reader         = nullptr;
LONGLONG           g_startQpc       = 0;
double             g_qpcFreq        = 1.0;
bool               g_mfReady        = false;

IWICImagingFactory* g_wic           = nullptr;

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &out[0], n, nullptr, nullptr);
    return out;
}


void LogMsg(const char* fmt, ...) {
    if (g_logCsReady) EnterCriticalSection(&g_logCs);

    char buf[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    SYSTEMTIME st{};
    GetLocalTime(&st);
    char line[1200];
    std::snprintf(
        line, sizeof(line),
        "[%02u:%02u:%02u.%03u] %s\n",
        st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, buf
    );

    if (g_consoleReady) {
        DWORD written = 0;
        HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
        if (hOut && hOut != INVALID_HANDLE_VALUE) {
            WriteConsoleA(hOut, line, (DWORD)std::strlen(line), &written, nullptr);
        }
    }

    if (!g_reportPath.empty()) {
        FILE* fp = nullptr;
        _wfopen_s(&fp, g_reportPath.c_str(), L"a");
        if (fp) {
            std::fputs(line, fp);
            std::fclose(fp);
        }
    }

    if (g_logCsReady) LeaveCriticalSection(&g_logCs);
}

void InitCornerConsole() {
    if (PathFileExistsW((g_rootDir + L"\\cjtv_console.off").c_str())) {
        LogMsg("Console skipped (cjtv_console.off present)");
        return;
    }
    if (AllocConsole()) {
        g_consoleReady = true;
        SetConsoleTitleA("CJTV Debug");
        HWND con = GetConsoleWindow();
        if (con) {
            // Chhoti light/console window top-left corner mein
            MoveWindow(con, 8, 8, 520, 240, TRUE);
            SetWindowPos(con, HWND_TOPMOST, 8, 8, 520, 240, SWP_NOACTIVATE);
        }
        FILE* fp = nullptr;
        freopen_s(&fp, "CONOUT$", "w", stdout);
        freopen_s(&fp, "CONOUT$", "w", stderr);
        LogMsg("Corner console allocated");
    } else {
        LogMsg("AllocConsole failed (err=%lu)", GetLastError());
    }
}

std::wstring ToLower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

bool HasExt(const std::wstring& path, const std::vector<std::wstring>& exts) {
    const wchar_t* ext = PathFindExtensionW(path.c_str());
    if (!ext || !*ext) return false;
    std::wstring e = ToLower(ext);
    return std::find(exts.begin(), exts.end(), e) != exts.end();
}

void EnsureDir(const std::wstring& dir) {
    BOOL ok = CreateDirectoryW(dir.c_str(), nullptr);
    DWORD err = GetLastError();
    if (!ok && err != ERROR_ALREADY_EXISTS) {
        LogMsg("EnsureDir failed: %s (err=%lu)", WideToUtf8(dir).c_str(), err);
    }
}

void ScanFolder(const std::wstring& dir, const std::vector<std::wstring>& exts, std::vector<std::wstring>& out) {
    out.clear();
    WIN32_FIND_DATAW ffd{};
    std::wstring pattern = dir + L"\\*";
    HANDLE h = FindFirstFileW(pattern.c_str(), &ffd);
    if (h == INVALID_HANDLE_VALUE) {
        LogMsg("ScanFolder empty/missing: %s (err=%lu)", WideToUtf8(dir).c_str(), GetLastError());
        return;
    }
    do {
        if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring full = dir + L"\\" + ffd.cFileName;
        if (HasExt(full, exts)) out.push_back(full);
    } while (FindNextFileW(h, &ffd));
    FindClose(h);
    std::sort(out.begin(), out.end());
    LogMsg("ScanFolder %s -> %zu files", WideToUtf8(dir).c_str(), out.size());
}

void ReleaseFrameTex() {
    if (g_frameTex) { g_frameTex->Release(); g_frameTex = nullptr; }
    g_frameW = 0;
    g_frameH = 0;
}

void CloseVideo() {
    if (g_reader) { g_reader->Release(); g_reader = nullptr; }
}

bool EnsureWIC() {
    if (g_wic) return true;
    HRESULT hr = CoCreateInstance(
        CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g_wic)
    );
    if (FAILED(hr) || !g_wic) {
        LogMsg("EnsureWIC failed hr=0x%08X", (unsigned)hr);
        return false;
    }
    return true;
}

bool LoadImageToTexture(
    IDirect3DDevice9* dev,
    const std::wstring& path,
    IDirect3DTexture9** outTex,
    UINT* outW = nullptr,
    UINT* outH = nullptr
) {
    if (!dev || !outTex || !EnsureWIC()) return false;
    if (!PathFileExistsW(path.c_str())) {
        LogMsg("Image missing: %s", WideToUtf8(path).c_str());
        return false;
    }

    IWICBitmapDecoder* decoder = nullptr;
    HRESULT hr = g_wic->CreateDecoderFromFilename(
        path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder
    );
    if (FAILED(hr)) {
        LogMsg("WIC decoder failed %s hr=0x%08X", WideToUtf8(path).c_str(), (unsigned)hr);
        return false;
    }

    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* converter = nullptr;
    UINT w = 0, h = 0;

    hr = decoder->GetFrame(0, &frame);
    if (SUCCEEDED(hr)) hr = frame->GetSize(&w, &h);
    if (SUCCEEDED(hr)) hr = g_wic->CreateFormatConverter(&converter);
    if (SUCCEEDED(hr)) {
        hr = converter->Initialize(
            frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom
        );
    }

    IDirect3DTexture9* tex = nullptr;
    if (SUCCEEDED(hr) && w > 0 && h > 0) {
        hr = dev->CreateTexture(w, h, 1, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex, nullptr);
    } else if (SUCCEEDED(hr)) {
        hr = E_FAIL;
    }

    if (SUCCEEDED(hr) && tex) {
        D3DLOCKED_RECT lr{};
        if (SUCCEEDED(tex->LockRect(0, &lr, nullptr, D3DLOCK_DISCARD))) {
            std::vector<BYTE> buf(static_cast<size_t>(w) * h * 4);
            hr = converter->CopyPixels(nullptr, w * 4, static_cast<UINT>(buf.size()), buf.data());
            if (SUCCEEDED(hr)) {
                for (UINT y = 0; y < h; ++y) {
                    std::memcpy(
                        static_cast<BYTE*>(lr.pBits) + static_cast<size_t>(y) * lr.Pitch,
                        buf.data() + static_cast<size_t>(y) * w * 4,
                        static_cast<size_t>(w) * 4
                    );
                }
            }
            tex->UnlockRect(0);
        } else {
            hr = E_FAIL;
        }
    }

    if (converter) converter->Release();
    if (frame) frame->Release();
    if (decoder) decoder->Release();

    if (FAILED(hr) || !tex) {
        if (tex) tex->Release();
        LogMsg("LoadImageToTexture failed %s hr=0x%08X", WideToUtf8(path).c_str(), (unsigned)hr);
        return false;
    }

    if (*outTex) (*outTex)->Release();
    *outTex = tex;
    if (outW) *outW = w;
    if (outH) *outH = h;
    LogMsg("Loaded image %s (%ux%u)", WideToUtf8(path).c_str(), w, h);
    return true;
}

bool OpenVideo(IDirect3DDevice9* dev, int index) {
    CloseVideo();
    if (!dev || g_videos.empty()) {
        LogMsg("OpenVideo skipped (dev=%p videos=%zu)", dev, g_videos.size());
        return false;
    }

    const int n = static_cast<int>(g_videos.size());
    index = ((index % n) + n) % n;
    g_videoIdx = index;

    IMFAttributes* attrs = nullptr;
    MFCreateAttributes(&attrs, 2);
    if (attrs) attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);

    HRESULT hr = MFCreateSourceReaderFromURL(g_videos[g_videoIdx].c_str(), attrs, &g_reader);
    if (attrs) attrs->Release();
    if (FAILED(hr) || !g_reader) {
        LogMsg("MFCreateSourceReader failed [%d] %s hr=0x%08X", g_videoIdx, WideToUtf8(g_videos[g_videoIdx]).c_str(), (unsigned)hr);
        return false;
    }

    IMFMediaType* outType = nullptr;
    MFCreateMediaType(&outType);
    if (outType) {
        outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        hr = g_reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, outType);
        if (FAILED(hr)) {
            outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_ARGB32);
            hr = g_reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, outType);
        }
        outType->Release();
    }

    UINT32 w = 0, h = 0;
    IMFMediaType* curType = nullptr;
    if (SUCCEEDED(g_reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &curType))) {
        MFGetAttributeSize(curType, MF_MT_FRAME_SIZE, &w, &h);
        curType->Release();
    }

    if (w == 0 || h == 0) { w = 640; h = 360; }
    if (g_frameW != w || g_frameH != h || !g_frameTex) {
        ReleaseFrameTex();
        HRESULT thr = dev->CreateTexture(w, h, 1, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_frameTex, nullptr);
        if (FAILED(thr)) {
            LogMsg("CreateTexture for video failed (%ux%u) hr=0x%08X", w, h, (unsigned)thr);
            return false;
        }
        g_frameW = w;
        g_frameH = h;
    }

    g_reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), g_muted ? FALSE : TRUE);

    LARGE_INTEGER freq{}, now{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    g_qpcFreq = freq.QuadPart > 0 ? static_cast<double>(freq.QuadPart) : 1.0;
    g_startQpc = now.QuadPart;
    LogMsg("Opened video [%d/%d] %s (%ux%u)", g_videoIdx + 1, n, WideToUtf8(g_videos[g_videoIdx]).c_str(), w, h);
    return true;
}

void UpdateVideoFrame() {
    if (!g_reader || !g_frameTex) return;

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const double elapsedSec = static_cast<double>(now.QuadPart - g_startQpc) / g_qpcFreq;
    const LONGLONG targetPts = static_cast<LONGLONG>(elapsedSec * 10000000.0);

    for (int safety = 0; safety < 4; ++safety) {
        IMFSample* sample = nullptr;
        DWORD flags = 0;
        LONGLONG pts = 0;
        HRESULT hr = g_reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, nullptr, &flags, &pts, &sample);
        if (FAILED(hr)) break;

        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            PROPVARIANT var{};
            var.vt = VT_I8;
            var.hVal.QuadPart = 0;
            g_reader->SetCurrentPosition(GUID_NULL, var);
            g_startQpc = now.QuadPart;
            if (sample) sample->Release();
            break;
        }

        if (!sample) break;

        IMFMediaBuffer* buf = nullptr;
        if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf))) {
            BYTE* src = nullptr;
            DWORD len = 0;
            if (SUCCEEDED(buf->Lock(&src, nullptr, &len))) {
                D3DLOCKED_RECT lr{};
                if (SUCCEEDED(g_frameTex->LockRect(0, &lr, nullptr, D3DLOCK_DISCARD))) {
                    const UINT rowBytes = g_frameW * 4;
                    if (len >= rowBytes * g_frameH) {
                        for (UINT y = 0; y < g_frameH; ++y) {
                            std::memcpy(
                                static_cast<BYTE*>(lr.pBits) + static_cast<size_t>(y) * lr.Pitch,
                                src + static_cast<size_t>(y) * rowBytes,
                                rowBytes
                            );
                        }
                    }
                    g_frameTex->UnlockRect(0);
                }
                buf->Unlock();
            }
            buf->Release();
        }
        sample->Release();

        if (pts >= targetPts) break;
    }
}

void ShowPhoto(IDirect3DDevice9* dev, int index) {
    if (!dev || g_photos.empty()) {
        LogMsg("ShowPhoto skipped (photos=%zu)", g_photos.size());
        return;
    }
    CloseVideo();
    const int n = static_cast<int>(g_photos.size());
    index = ((index % n) + n) % n;
    g_photoIdx = index;
    LoadImageToTexture(dev, g_photos[g_photoIdx], &g_frameTex, &g_frameW, &g_frameH);
    LogMsg("Photo mode [%d/%d]", g_photoIdx + 1, n);
}

void DrawQuad(IDirect3DDevice9* dev, IDirect3DTexture9* tex, float x, float y, float w, float h, D3DCOLOR color = 0xFFFFFFFF) {
    if (!dev || !tex) return;
    VertexTL q[4] = {
        { x,     y,     0.0f, 1.0f, color, 0.0f, 0.0f },
        { x + w, y,     0.0f, 1.0f, color, 1.0f, 0.0f },
        { x,     y + h, 0.0f, 1.0f, color, 0.0f, 1.0f },
        { x + w, y + h, 0.0f, 1.0f, color, 1.0f, 1.0f },
    };
    dev->SetTexture(0, tex);
    dev->SetFVF(FVF_TL);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(VertexTL));
}

void DrawCornerLed(IDirect3DDevice9* dev, float x, float y, float size, D3DCOLOR color) {
    VertexTL q[4] = {
        { x,        y,        0.0f, 1.0f, color, 0.0f, 0.0f },
        { x + size, y,        0.0f, 1.0f, color, 1.0f, 0.0f },
        { x,        y + size, 0.0f, 1.0f, color, 0.0f, 1.0f },
        { x + size, y + size, 0.0f, 1.0f, color, 1.0f, 1.0f },
    };
    dev->SetTexture(0, nullptr);
    dev->SetFVF(FVF_TL);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(VertexTL));
}

void HandleHotkeys(IDirect3DDevice9* dev) {
    static bool prev0 = false, prev9 = false, prev8 = false, prev7 = false, prev6 = false, prev5 = false;

    auto edge = [](bool& prev, int vk1, int vk2 = -1) -> bool {
        const bool down = ((GetAsyncKeyState(vk1) & 0x8000) != 0) ||
                          (vk2 != -1 && ((GetAsyncKeyState(vk2) & 0x8000) != 0));
        const bool hit = down && !prev;
        prev = down;
        return hit;
    };

    if (edge(prev0, '0', VK_NUMPAD0)) {
        g_overlayEnabled = !g_overlayEnabled;
        LogMsg("KEY 0 -> overlay=%d", g_overlayEnabled ? 1 : 0);
        if (g_overlayEnabled) {
            ScanFolder(g_rootDir + L"\\cjtv_media\\videos", { L".mp4", L".avi", L".wmv", L".mkv" }, g_videos);
            ScanFolder(g_rootDir + L"\\cjtv_media\\photos", { L".png", L".jpg", L".jpeg", L".bmp" }, g_photos);
            if (!g_bezelTex) LoadImageToTexture(dev, g_rootDir + L"\\tv.png", &g_bezelTex);
            if (g_photoMode) ShowPhoto(dev, g_photoIdx);
            else OpenVideo(dev, g_videoIdx);
        } else {
            CloseVideo();
        }
    }

    if (!g_overlayEnabled) return;

    if (edge(prev9, '9', VK_NUMPAD9)) {
        g_photoMode = false;
        LogMsg("KEY 9 -> next video");
        OpenVideo(dev, g_videoIdx + 1);
    }

    if (edge(prev8, '8', VK_NUMPAD8)) {
        g_photoMode = false;
        LogMsg("KEY 8 -> prev video");
        OpenVideo(dev, g_videoIdx - 1);
    }

    if (edge(prev7, '7', VK_NUMPAD7)) {
        if (!g_photoMode) {
            g_photoMode = true;
            LogMsg("KEY 7 -> photo mode");
            ShowPhoto(dev, g_photoIdx);
        } else {
            LogMsg("KEY 7 -> next photo");
            ShowPhoto(dev, g_photoIdx + 1);
        }
    }

    if (edge(prev6, '6', VK_NUMPAD6)) {
        g_photoMode = false;
        LogMsg("KEY 6 -> video mode");
        OpenVideo(dev, g_videoIdx);
    }

    if (edge(prev5, '5', VK_NUMPAD5)) {
        g_muted = !g_muted;
        LogMsg("KEY 5 -> muted=%d", g_muted ? 1 : 0);
        if (g_reader) {
            g_reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), g_muted ? FALSE : TRUE);
        }
    }
}

HRESULT STDMETHODCALLTYPE Hooked_EndScene(IDirect3DDevice9* dev) {
    ++g_endSceneCalls;
    if (!g_loggedFirstEnd) {
        g_loggedFirstEnd = true;
        g_liveDev = dev;
        void** liveVt = dev ? *reinterpret_cast<void***>(dev) : nullptr;
        LogMsg("FIRST EndScene dev=%p liveVtable=%p dummyVtable=%p match=%d",
               dev, liveVt, g_vtable, (liveVt == g_vtable) ? 1 : 0);
    }

    ULONGLONG now = GetTickCount64();
    if (now - g_lastLogTick >= 5000) {
        g_lastLogTick = now;
        LogMsg("HEARTBEAT calls=%llu overlay=%d photoMode=%d muted=%d tex=%p bezel=%p",
               g_endSceneCalls, g_overlayEnabled ? 1 : 0, g_photoMode ? 1 : 0,
               g_muted ? 1 : 0, g_frameTex, g_bezelTex);
    }

    HandleHotkeys(dev);

    D3DVIEWPORT9 vp{};
    dev->GetViewport(&vp);
    const float sw = static_cast<float>(vp.Width);
    const float sh = static_cast<float>(vp.Height);

    DWORD oldFVF = 0;
    IDirect3DBaseTexture9* oldTex = nullptr;
    DWORD oldZEnable = TRUE, oldAlphaBlend = FALSE, oldSrc = D3DBLEND_ONE, oldDst = D3DBLEND_ZERO;
    dev->GetFVF(&oldFVF);
    dev->GetTexture(0, &oldTex);
    dev->GetRenderState(D3DRS_ZENABLE, &oldZEnable);
    dev->GetRenderState(D3DRS_ALPHABLENDENABLE, &oldAlphaBlend);
    dev->GetRenderState(D3DRS_SRCBLEND, &oldSrc);
    dev->GetRenderState(D3DRS_DESTBLEND, &oldDst);

    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);

    // Chhoti status light top-right corner mein: Green = overlay ON, Amber = hook alive (OFF)
    D3DCOLOR led = g_overlayEnabled ? 0xFF00FF66 : 0xFFFFAA00;
    DrawCornerLed(dev, sw - 22.0f, 10.0f, 12.0f, led);

    if (g_overlayEnabled) {
        if (!g_photoMode) UpdateVideoFrame();

        const float scale = 0.925f;
        const float boxW  = sw * scale;
        const float boxH  = sh * scale;
        const float boxX  = (sw - boxW) * 0.5f;
        const float boxY  = (sh - boxH) * 0.5f;

        DrawQuad(dev, g_frameTex, boxX, boxY, boxW, boxH);
        if (g_bezelTex) {
            DrawQuad(dev, g_bezelTex, 0.0f, 0.0f, sw, sh);
        }
    }

    dev->SetRenderState(D3DRS_ZENABLE, oldZEnable);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, oldAlphaBlend);
    dev->SetRenderState(D3DRS_SRCBLEND, oldSrc);
    dev->SetRenderState(D3DRS_DESTBLEND, oldDst);
    dev->SetTexture(0, oldTex);
    if (oldTex) oldTex->Release();
    dev->SetFVF(oldFVF);

    return g_origEndScene(dev);
}

HRESULT STDMETHODCALLTYPE Hooked_Reset(IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* pp) {
    LogMsg("Device Reset");
    CloseVideo();
    ReleaseFrameTex();
    if (g_bezelTex) { g_bezelTex->Release(); g_bezelTex = nullptr; }
    return g_origReset(dev, pp);
}

bool PatchVTable(void** vtable, size_t idx, void* newFunc, void** oldFunc, const char* name) {
    DWORD oldProt = 0;
    if (!VirtualProtect(&vtable[idx], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt)) {
        LogMsg("VirtualProtect failed for %s (err=%lu)", name, GetLastError());
        return false;
    }
    *oldFunc = vtable[idx];
    vtable[idx] = newFunc;
    VirtualProtect(&vtable[idx], sizeof(void*), oldProt, &oldProt);
    LogMsg("Hooked %s [%zu] orig=%p -> hook=%p", name, idx, *oldFunc, newFunc);
    return true;
}

DWORD WINAPI InitThread(LPVOID) {
    InitializeCriticalSection(&g_logCs);
    g_logCsReady = true;

    wchar_t modPath[MAX_PATH]{};
    HMODULE targetMod = g_selfModule ? g_selfModule : GetModuleHandleW(nullptr);
    GetModuleFileNameW(targetMod, modPath, MAX_PATH);
    PathRemoveFileSpecW(modPath);
    g_rootDir = modPath;
    g_reportPath = g_rootDir + L"\\CJTV_report.txt";

    // Start fresh report
    FILE* fp = nullptr;
    _wfopen_s(&fp, g_reportPath.c_str(), L"w");
    if (fp) std::fclose(fp);

    InitCornerConsole();
    LogMsg("CJTV InitThread start root=%s", WideToUtf8(g_rootDir).c_str());

    HRESULT chr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HRESULT mhr = MFStartup(MF_VERSION);
    g_mfReady = SUCCEEDED(mhr);
    LogMsg("COM hr=0x%08X MFStartup hr=0x%08X", (unsigned)chr, (unsigned)mhr);

    EnsureDir(g_rootDir + L"\\cjtv_media");
    EnsureDir(g_rootDir + L"\\cjtv_media\\videos");
    EnsureDir(g_rootDir + L"\\cjtv_media\\photos");

    ScanFolder(g_rootDir + L"\\cjtv_media\\videos", { L".mp4", L".avi", L".wmv", L".mkv" }, g_videos);
    ScanFolder(g_rootDir + L"\\cjtv_media\\photos", { L".png", L".jpg", L".jpeg", L".bmp" }, g_photos);

    IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!d3d) {
        LogMsg("Direct3DCreate9 failed");
        return 0;
    }

    HWND hwnd = CreateWindowExW(
        0, L"STATIC", L"d3d_dummy", WS_POPUP,
        0, 0, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr
    );

    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;

    IDirect3DDevice9* dev = nullptr;
    HRESULT dhr = d3d->CreateDevice(
        D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &dev
    );
    LogMsg("Dummy CreateDevice hr=0x%08X dev=%p", (unsigned)dhr, dev);

    if (SUCCEEDED(dhr) && dev) {
        g_vtable = *reinterpret_cast<void***>(dev);
        PatchVTable(g_vtable, 42, &Hooked_EndScene, reinterpret_cast<void**>(&g_origEndScene), "EndScene");
        PatchVTable(g_vtable, 16, &Hooked_Reset,    reinterpret_cast<void**>(&g_origReset),    "Reset");
        dev->Release();
    }

    if (hwnd) DestroyWindow(hwnd);
    d3d->Release();
    return 0;
}

} // namespace

BOOL WINAPI DllMain(HMODULE hMod, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_selfModule = hMod;
        DisableThreadLibraryCalls(hMod);
        CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
    } else if (reason == DLL_PROCESS_DETACH) {
        LogMsg("DllMain DETACH calls=%llu", g_endSceneCalls);
        CloseVideo();
        ReleaseFrameTex();
        if (g_bezelTex) { g_bezelTex->Release(); g_bezelTex = nullptr; }
        if (g_wic) { g_wic->Release(); g_wic = nullptr; }
        if (g_mfReady) { MFShutdown(); g_mfReady = false; }
        if (g_logCsReady) {
            DeleteCriticalSection(&g_logCs);
            g_logCsReady = false;
        }
    }
    return TRUE;
}
