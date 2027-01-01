// CJTV.cpp - Clean 32-bit D3D9 + VFW AVI TV texture swapper for GTA San Andreas
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <vfw.h>
#include <d3d9.h>
#include <d3dx9.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#pragma comment(lib, "d3d9.lib")
#pragma comment(lib, "d3dx9.lib")
#pragma comment(lib, "vfw32.lib")

namespace {

// --- Config ---
constexpr DWORD kLiveDevicePtrAddr = 0x00C97C28; // Update if your SA build uses another ptr
constexpr float kNearTvDist = 12.0f;
constexpr ULONGLONG kVideoRetryCooldownMs = 4000;
constexpr ULONGLONG kScanCooldownMs = 5000;

enum class MediaMode { PHOTO, VIDEO };

struct AviPlayer {
    bool initialized = false;
    PAVIFILE pFile = nullptr;
    PAVISTREAM pStream = nullptr;
    PGETFRAME pGetFrame = nullptr;
    int width = 0;
    int height = 0;
    int firstFrame = 0;
    int frameCount = 0;
    int curFrame = 0;
    double fps = 24.0;
    ULONGLONG lastFrameTick = 0;
    ULONGLONG failCooldownUntil = 0;
    std::wstring path;

    void Close() {
        if (pGetFrame) { AVIStreamGetFrameClose(pGetFrame); pGetFrame = nullptr; }
        if (pStream)   { AVIStreamRelease(pStream); pStream = nullptr; }
        if (pFile)     { AVIFileRelease(pFile); pFile = nullptr; }
        width = height = firstFrame = frameCount = curFrame = 0;
    }

    bool Open(const std::wstring& filePath, ULONGLONG nowMs) {
        if (nowMs < failCooldownUntil) return false;
        Close();

        if (!initialized) {
            AVIFileInit();
            initialized = true;
        }

        HRESULT hr = AVIFileOpenW(&pFile, filePath.c_str(), OF_READ, nullptr);
        if (FAILED(hr) || !pFile) {
            failCooldownUntil = nowMs + kVideoRetryCooldownMs;
            return false;
        }

        hr = AVIFileGetStream(pFile, &pStream, streamtypeVIDEO, 0);
        if (FAILED(hr) || !pStream) {
            Close();
            failCooldownUntil = nowMs + kVideoRetryCooldownMs;
            return false;
        }

        AVISTREAMINFOW info{};
        AVIStreamInfoW(pStream, &info, sizeof(info));
        width = static_cast<int>(info.rcFrame.right - info.rcFrame.left);
        height = static_cast<int>(info.rcFrame.bottom - info.rcFrame.top);
        firstFrame = static_cast<int>(info.dwStart);
        frameCount = static_cast<int>(info.dwLength);
        fps = (info.dwScale > 0) ? (double)info.dwRate / (double)info.dwScale : 24.0;
        if (fps < 1.0 || fps > 120.0) fps = 24.0;

        BITMAPINFOHEADER bih{};
        bih.biSize = sizeof(BITMAPINFOHEADER);
        bih.biWidth = (width > 0) ? width : 640;
        bih.biHeight = (height > 0) ? height : 360;
        bih.biPlanes = 1;
        bih.biBitCount = 32;
        bih.biCompression = BI_RGB;

        pGetFrame = AVIStreamGetFrameOpen(pStream, &bih);
        if (!pGetFrame) {
            // Fallback: let VFW pick output format
            pGetFrame = AVIStreamGetFrameOpen(pStream, nullptr);
        }
        if (!pGetFrame || frameCount <= 0) {
            Close();
            failCooldownUntil = nowMs + kVideoRetryCooldownMs;
            return false;
        }

        path = filePath;
        curFrame = firstFrame;
        lastFrameTick = nowMs;
        return true;
    }
};

// --- Globals ---
HMODULE g_hModule = nullptr;
FILE* g_log = nullptr;
IDirect3DDevice9* g_dev = nullptr;

using EndScene_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*);
using Reset_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
using DrawIndexedPrimitive_t = HRESULT(STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);

EndScene_t g_origEndScene = nullptr;
Reset_t g_origReset = nullptr;
DrawIndexedPrimitive_t g_origDIP = nullptr;
void** g_vtable = nullptr;

IDirect3DTexture9* g_videoTex = nullptr;
int g_videoTexW = 0, g_videoTexH = 0;

IDirect3DTexture9* g_colorBarsTex = nullptr;
IDirect3DTexture9* g_targetTvTex = nullptr; // Pinned TV texture (never cleared per-frame)
bool g_armCaptureNextTvTex = false;
bool g_forceColorBars = false;

bool g_overlayOn = false;
bool g_allowAnywhere = false;
MediaMode g_mode = MediaMode::VIDEO;
ULONGLONG g_lastScanMs = 0;
ULONGLONG g_lastHeartbeatMs = 0;
DWORD g_endSceneCalls = 0;
DWORD g_swappedDraws = 0;

std::wstring g_gameRoot;
std::vector<std::wstring> g_videos;
std::vector<std::wstring> g_photos;
int g_videoIdx = 0;
int g_photoIdx = 0;
AviPlayer g_avi;

void LogLine(const char* fmt, ...) {
    if (!g_log) return;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    fprintf(g_log, "[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_list args;
    va_start(args, fmt);
    vfprintf(g_log, fmt, args);
    va_end(args);
    fprintf(g_log, "\n");
    fflush(g_log);
}

std::wstring GetModuleDir() {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(g_hModule, buf, MAX_PATH);
    std::wstring s(buf);
    size_t pos = s.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? L"." : s.substr(0, pos);
}

void ScanFolder(const std::wstring& dir, const wchar_t* extFilter, std::vector<std::wstring>& out) {
    out.clear();
    WIN32_FIND_DATAW fd{};
    std::wstring pattern = dir + L"\\*.*";
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring name(fd.cFileName);
        size_t dot = name.find_last_of(L'.');
        if (dot == std::wstring::npos) continue;
        std::wstring ext = name.substr(dot);
        for (auto& c : ext) c = towlower(c);
        if (wcsstr(extFilter, ext.c_str()) != nullptr) {
            out.push_back(dir + L"\\" + name);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

void RescanMedia(ULONGLONG nowMs, bool force) {
    if (!force && (nowMs - g_lastScanMs) < kScanCooldownMs) return;
    g_lastScanMs = nowMs;
    ScanFolder(g_gameRoot + L"\\cjtv_media\\videos", L".avi", g_videos);
    ScanFolder(g_gameRoot + L"\\cjtv_media\\photos", L".jpg.jpeg.png", g_photos);
    LogLine("ScanFolder videos=%zu photos=%zu", g_videos.size(), g_photos.size());
}

void ReleaseDynamicResources() {
    if (g_videoTex)     { g_videoTex->Release(); g_videoTex = nullptr; }
    if (g_colorBarsTex) { g_colorBarsTex->Release(); g_colorBarsTex = nullptr; }
    g_videoTexW = g_videoTexH = 0;
}

void EnsureColorBarsTexture(IDirect3DDevice9* dev) {
    if (g_colorBarsTex) return;
    if (FAILED(dev->CreateTexture(256, 256, 1, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_colorBarsTex, nullptr))) {
        return;
    }
    D3DLOCKED_RECT lr{};
    if (SUCCEEDED(g_colorBarsTex->LockRect(0, &lr, nullptr, D3DLOCK_DISCARD))) {
        static const DWORD bars[8] = {
            0xFFFFFFFF, 0xFFFFFF00, 0xFF00FFFF, 0xFF00FF00,
            0xFFFF00FF, 0xFFFF0000, 0xFF0000FF, 0xFF101010
        };
        for (int y = 0; y < 256; ++y) {
            auto* row = reinterpret_cast<DWORD*>(static_cast<BYTE*>(lr.pBits) + y * lr.Pitch);
            for (int x = 0; x < 256; ++x) {
                row[x] = bars[(x * 8) / 256];
            }
        }
        g_colorBarsTex->UnlockRect(0);
    }
}

bool EnsureVideoTexture(IDirect3DDevice9* dev, int w, int h) {
    if (w <= 0 || h <= 0) return false;
    if (g_videoTex && g_videoTexW == w && g_videoTexH == h) return true;
    if (g_videoTex) { g_videoTex->Release(); g_videoTex = nullptr; }
    HRESULT hr = dev->CreateTexture(w, h, 1, D3DUSAGE_DYNAMIC, D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT, &g_videoTex, nullptr);
    if (FAILED(hr)) {
        LogLine("CreateTexture video failed hr=0x%08X (%dx%d)", hr, w, h);
        return false;
    }
    g_videoTexW = w;
    g_videoTexH = h;
    return true;
}

bool UploadAviFrameToTexture(IDirect3DDevice9* dev, AviPlayer& avi, ULONGLONG nowMs) {
    if (!avi.pGetFrame) return false;
    const ULONGLONG frameIntervalMs = static_cast<ULONGLONG>(1000.0 / avi.fps);
    if ((nowMs - avi.lastFrameTick) < frameIntervalMs && g_videoTex != nullptr) {
        return true; // Keep current frame until next tick
    }

    LPBITMAPINFOHEADER bih = reinterpret_cast<LPBITMAPINFOHEADER>(AVIStreamGetFrame(avi.pGetFrame, avi.curFrame));
    if (!bih) {
        // Loop once cleanly, else fallback to PHOTO
        avi.curFrame = avi.firstFrame;
        bih = reinterpret_cast<LPBITMAPINFOHEADER>(AVIStreamGetFrame(avi.pGetFrame, avi.curFrame));
        if (!bih) {
            avi.failCooldownUntil = nowMs + kVideoRetryCooldownMs;
            g_mode = MediaMode::PHOTO;
            LogLine("AVI frame decode failed -> fallback PHOTO");
            return false;
        }
    }

    int w = bih->biWidth;
    int h = (bih->biHeight < 0) ? -bih->biHeight : bih->biHeight;
    bool topDown = (bih->biHeight < 0);
    if (!EnsureVideoTexture(dev, w, h)) return false;

    const BYTE* src = reinterpret_cast<const BYTE*>(bih) + bih->biSize + bih->biClrUsed * sizeof(RGBQUAD);
    D3DLOCKED_RECT lr{};
    if (FAILED(g_videoTex->LockRect(0, &lr, nullptr, D3DLOCK_DISCARD))) return false;

    if (bih->biBitCount == 24) {
        int srcPitch = ((w * 3 + 3) & ~3);
        for (int y = 0; y < h; ++y) {
            int sy = topDown ? y : (h - 1 - y);
            const BYTE* sRow = src + sy * srcPitch;
            DWORD* dRow = reinterpret_cast<DWORD*>(reinterpret_cast<BYTE*>(lr.pBits) + y * lr.Pitch);
            for (int x = 0; x < w; ++x) {
                dRow[x] = 0xFF000000u | (sRow[x * 3 + 2] << 16) | (sRow[x * 3 + 1] << 8) | sRow[x * 3 + 0];
            }
        }
    } else if (bih->biBitCount == 32) {
        int srcPitch = w * 4;
        for (int y = 0; y < h; ++y) {
            int sy = topDown ? y : (h - 1 - y);
            const DWORD* sRow = reinterpret_cast<const DWORD*>(src + sy * srcPitch);
            DWORD* dRow = reinterpret_cast<DWORD*>(reinterpret_cast<BYTE*>(lr.pBits) + y * lr.Pitch);
            for (int x = 0; x < w; ++x) dRow[x] = 0xFF000000u | (sRow[x] & 0x00FFFFFFu);
        }
    }

    g_videoTex->UnlockRect(0);
    avi.lastFrameTick = nowMs;
    avi.curFrame++;
    if (avi.curFrame >= avi.firstFrame + avi.frameCount) {
        avi.curFrame = avi.firstFrame;
    }
    return true;
}

void HandleHotkeys(ULONGLONG nowMs) {
    static bool prev0 = false, prevF9 = false, prevM = false, prevF5 = false;
    bool k0 = (GetAsyncKeyState('0') & 0x8000) != 0;
    bool kF9 = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
    bool kM = (GetAsyncKeyState('M') & 0x8000) != 0;
    bool kF5 = (GetAsyncKeyState(VK_F5) & 0x8000) != 0;

    if (k0 && !prev0) {
        g_overlayOn = !g_overlayOn;
        LogLine("KEY 0 -> overlay=%d", g_overlayOn ? 1 : 0);
        if (g_overlayOn) {
            RescanMedia(nowMs, false);
            if (!g_videos.empty() && g_avi.path != g_videos[g_videoIdx % g_videos.size()]) {
                g_videoIdx %= static_cast<int>(g_videos.size());
                if (g_avi.Open(g_videos[g_videoIdx], nowMs)) {
                    g_mode = MediaMode::VIDEO;
                    LogLine("Opened AVI [%d/%zu]", g_videoIdx + 1, g_videos.size());
                } else {
                    g_mode = MediaMode::PHOTO;
                }
            }
        }
    }
    if (kF9 && !prevF9) {
        g_armCaptureNextTvTex = true;
        g_forceColorBars = !g_forceColorBars;
        LogLine("KEY F9 -> armCapture=1 forceColorBars=%d", g_forceColorBars ? 1 : 0);
    }
    if (kM && !prevM) {
        g_mode = (g_mode == MediaMode::VIDEO) ? MediaMode::PHOTO : MediaMode::VIDEO;
        LogLine("KEY M -> mode=%s", (g_mode == MediaMode::VIDEO) ? "VIDEO" : "PHOTO");
    }
    if (kF5 && !prevF5) {
        RescanMedia(nowMs, true);
    }

    prev0 = k0; prevF9 = kF9; prevM = kM; prevF5 = kF5;
}

HRESULT STDMETHODCALLTYPE Hooked_DIP(
    IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, INT baseVertexIndex,
    UINT minVertexIndex, UINT numVertices, UINT startIndex, UINT primCount) {

    IDirect3DBaseTexture9* curTex = nullptr;
    dev->GetTexture(0, &curTex);

    if (g_armCaptureNextTvTex && curTex != nullptr) {
        g_targetTvTex = reinterpret_cast<IDirect3DTexture9*>(curTex);
        g_armCaptureNextTvTex = false;
        LogLine("PINNED TV TEX=%p", g_targetTvTex);
    }

    if (g_overlayOn && g_targetTvTex != nullptr && curTex == g_targetTvTex) {
        if (g_forceColorBars) {
            EnsureColorBarsTexture(dev);
            if (g_colorBarsTex) {
                dev->SetTexture(0, g_colorBarsTex);
                g_swappedDraws++;
            }
        } else if (g_mode == MediaMode::VIDEO && g_videoTex != nullptr) {
            dev->SetTexture(0, g_videoTex);
            g_swappedDraws++;
        }
    }

    if (curTex) curTex->Release();
    return g_origDIP(dev, type, baseVertexIndex, minVertexIndex, numVertices, startIndex, primCount);
}

HRESULT STDMETHODCALLTYPE Hooked_Reset(IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* pParams) {
    LogLine("Reset -> releasing dynamic resources");
    ReleaseDynamicResources();
    HRESULT hr = g_origReset(dev, pParams);
    if (SUCCEEDED(hr)) {
        EnsureColorBarsTexture(dev);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hooked_EndScene(IDirect3DDevice9* dev) {
    ULONGLONG nowMs = GetTickCount64();
    if (g_endSceneCalls == 0) {
        LogLine("FIRST EndScene dev=%p", dev);
    }
    g_endSceneCalls++;
    g_dev = dev;

    HandleHotkeys(nowMs);
    EnsureColorBarsTexture(dev);

    if (g_overlayOn && g_mode == MediaMode::VIDEO && !g_videos.empty()) {
        if (!g_avi.pGetFrame) {
            g_avi.Open(g_videos[g_videoIdx % g_videos.size()], nowMs);
        }
        if (g_avi.pGetFrame) {
            UploadAviFrameToTexture(dev, g_avi, nowMs);
        }
    }

    if ((nowMs - g_lastHeartbeatMs) >= 5000) {
        g_lastHeartbeatMs = nowMs;
        LogLine("HEARTBEAT calls=%lu swaps=%lu overlay=%d mode=%s pinned=%p",
                g_endSceneCalls, g_swappedDraws, g_overlayOn ? 1 : 0,
                (g_mode == MediaMode::VIDEO) ? "VIDEO" : "PHOTO", g_targetTvTex);
    }

    return g_origEndScene(dev);
}

bool InstallVtableHooks(IDirect3DDevice9* dev) {
    if (!dev) return false;
    g_vtable = *reinterpret_cast<void***>(dev);

    DWORD oldProt = 0;
    if (!VirtualProtect(&g_vtable[16], sizeof(void*) * 70, PAGE_EXECUTE_READWRITE, &oldProt)) {
        return false;
    }

    g_origReset = reinterpret_cast<Reset_t>(g_vtable[16]);
    g_origEndScene = reinterpret_cast<EndScene_t>(g_vtable[42]);
    g_origDIP = reinterpret_cast<DrawIndexedPrimitive_t>(g_vtable[82]);

    g_vtable[16] = &Hooked_Reset;
    g_vtable[42] = &Hooked_EndScene;
    g_vtable[82] = &Hooked_DIP;

    VirtualProtect(&g_vtable[16], sizeof(void*) * 70, oldProt, &oldProt);
    LogLine("Hooked Reset[16] EndScene[42] DIP[82]");
    return true;
}

DWORD WINAPI InitThread(LPVOID) {
    g_gameRoot = GetModuleDir();
    std::wstring logPath = g_gameRoot + L"\\CJTV_report_new.txt";
    _wfopen_s(&g_log, logPath.c_str(), L"w");

    LogLine("CJTV new start");
    RescanMedia(GetTickCount64(), true);

    IDirect3DDevice9* dev = nullptr;
    for (int i = 0; i < 600; ++i) { // Wait up to ~60s for SA D3D9 device
        dev = *reinterpret_cast<IDirect3DDevice9**>(kLiveDevicePtrAddr);
        if (dev) break;
        Sleep(100);
    }

    if (!dev) {
        LogLine("ERROR: Live D3D9 device ptr NULL at 0x%08X", kLiveDevicePtrAddr);
        return 0;
    }

    InstallVtableHooks(dev);
    return 0;
}

} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_hModule = hModule;
        DisableThreadLibraryCalls(hModule);
        CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
    } else if (reason == DLL_PROCESS_DETACH) {
        if (g_vtable && g_origEndScene) {
            DWORD oldProt = 0;
            if (VirtualProtect(&g_vtable[16], sizeof(void*) * 70, PAGE_EXECUTE_READWRITE, &oldProt)) {
                g_vtable[16] = g_origReset;
                g_vtable[42] = g_origEndScene;
                g_vtable[82] = g_origDIP;
                VirtualProtect(&g_vtable[16], sizeof(void*) * 70, oldProt, &oldProt);
            }
        }
        g_avi.Close();
        ReleaseDynamicResources();
        if (g_log) {
            LogLine("DETACH calls=%lu swaps=%lu", g_endSceneCalls, g_swappedDraws);
            fclose(g_log);
            g_log = nullptr;
        }
    }
    return TRUE;
}
