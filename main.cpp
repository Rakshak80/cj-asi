#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>
#include <wincodec.h>
#include <shlwapi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <vector>
#include <string>
#include <algorithm>
#include <cstring>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")

// GTA SA (1.0 US) addresses
constexpr DWORD ADDR_PLAYER_PED      = 0x00B6F5F0;
constexpr DWORD ADDR_ACTIVE_INTERIOR = 0x00A4AD2C;
constexpr DWORD ADDR_GAME_PAUSED     = 0x00BA6748;
constexpr int   CJ_HOUSE_INTERIOR_ID = 1;

struct Vertex {
    float x, y, z, rhw;
    D3DCOLOR color;
    float u, v;
};

static HMODULE g_module = nullptr;
static IDirect3DDevice9* g_boundDev = nullptr;
static volatile LONG g_comReady = 0;
static volatile LONG g_mfReady = 0;

static bool g_overlayEnabled = false;
static bool g_showingBlackScreen = true;
static int g_currentVideoIdx = 0;

static std::wstring g_exeDir;
static std::wstring g_videoDir;
static std::wstring g_blackScreenPath;

static IDirect3DTexture9* g_blackTex = nullptr;
static IDirect3DTexture9* g_videoTex = nullptr;
static UINT g_videoW = 0, g_videoH = 0;

static std::vector<std::wstring> g_videos;
static IMFSourceReader* g_reader = nullptr;
static ULONGLONG g_lastFrameTick = 0;

static void InitPaths() {
    wchar_t exePath[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0) return;
    PathRemoveFileSpecW(exePath);
    g_exeDir = exePath;

    g_videoDir = g_exeDir + L"\\CJTV_Videos\\";
    g_blackScreenPath = g_exeDir + L"\\black_screen.png";
}

static bool SafeReadDword(DWORD addr, DWORD& out) {
    __try { out = *(volatile DWORD*)addr; return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static bool SafeReadInt(DWORD addr, int& out) {
    __try { out = *(volatile int*)addr; return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static bool SafeReadByte(DWORD addr, BYTE& out) {
    __try { out = *(volatile BYTE*)addr; return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static bool IsPlayerInCJsHouse() {
    DWORD ped = 0;
    int interior = -1;
    if (!SafeReadDword(ADDR_PLAYER_PED, ped) || ped == 0) return false;
    if (!SafeReadInt(ADDR_ACTIVE_INTERIOR, interior)) return false;
    return interior == CJ_HOUSE_INTERIOR_ID;
}

static bool IsGamePaused() {
    BYTE paused = 0;
    if (!SafeReadByte(ADDR_GAME_PAUSED, paused)) return false;
    return paused != 0;
}

static bool IsGameForeground() {
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

static void EnsureCOMAndMF() {
    if (!g_comReady) {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        if (SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE) {
            InterlockedExchange(&g_comReady, 1);
        }
    }
    if (!g_mfReady) {
        if (SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
            InterlockedExchange(&g_mfReady, 1);
        }
    }
}

static void CloseVideoReader() {
    if (g_reader) {
        g_reader->Release();
        g_reader = nullptr;
    }
    g_videoW = 0;
    g_videoH = 0;
}

static void ReleaseTextures() {
    CloseVideoReader();
    if (g_videoTex) { g_videoTex->Release(); g_videoTex = nullptr; }
    if (g_blackTex) { g_blackTex->Release(); g_blackTex = nullptr; }
}

static IDirect3DTexture9* LoadBlackScreenWIC(IDirect3DDevice9* dev, const wchar_t* path) {
    if (!dev || !path || GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return nullptr;
    EnsureCOMAndMF();

    IWICImagingFactory* factory = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))))
        return nullptr;

    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* conv = nullptr;
    IDirect3DTexture9* tex = nullptr;

    HRESULT hr = factory->CreateDecoderFromFilename(path, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder);
    if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, &frame);
    if (SUCCEEDED(hr)) hr = factory->CreateFormatConverter(&conv);
    if (SUCCEEDED(hr)) {
        hr = conv->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
    }

    UINT w = 0, h = 0;
    if (SUCCEEDED(hr)) hr = conv->GetSize(&w, &h);

    std::vector<BYTE> buf;
    if (SUCCEEDED(hr) && w && h) {
        buf.resize((size_t)w * h * 4);
        hr = conv->CopyPixels(nullptr, w * 4, (UINT)buf.size(), buf.data());
    }

    if (SUCCEEDED(hr)) {
        hr = dev->CreateTexture(w, h, 1, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex, nullptr);
    }
    if (SUCCEEDED(hr) && tex) {
        D3DLOCKED_RECT lr{};
        if (SUCCEEDED(tex->LockRect(0, &lr, nullptr, D3DLOCK_DISCARD))) {
            for (UINT y = 0; y < h; ++y) {
                memcpy((BYTE*)lr.pBits + y * lr.Pitch, buf.data() + y * w * 4, w * 4);
            }
            tex->UnlockRect(0);
        }
    }

    if (conv) conv->Release();
    if (frame) frame->Release();
    if (decoder) decoder->Release();
    factory->Release();
    return tex;
}

static void ScanVideos() {
    g_videos.clear();
    const wchar_t* exts[] = { L"*.mp4", L"*.avi", L"*.wmv", L"*.mkv" };
    for (const wchar_t* ext : exts) {
        std::wstring pattern = g_videoDir + ext;
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                g_videos.push_back(g_videoDir + fd.cFileName);
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    std::sort(g_videos.begin(), g_videos.end());
}

static bool OpenVideo(IDirect3DDevice9* dev, int index) {
    CloseVideoReader();
    if (g_videos.empty() || index < 0 || index >= (int)g_videos.size()) return false;
    EnsureCOMAndMF();

    IMFAttributes* attr = nullptr;
    MFCreateAttributes(&attr, 1);
    if (attr) attr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);

    HRESULT hr = MFCreateSourceReaderFromURL(g_videos[index].c_str(), attr, &g_reader);
    if (attr) attr->Release();
    if (FAILED(hr) || !g_reader) return false;

    IMFMediaType* outType = nullptr;
    MFCreateMediaType(&outType);
    outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    hr = g_reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, outType);
    outType->Release();
    if (FAILED(hr)) { CloseVideoReader(); return false; }

    IMFMediaType* curType = nullptr;
    if (SUCCEEDED(g_reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &curType))) {
        UINT32 w = 0, h = 0;
        MFGetAttributeSize(curType, MF_MT_FRAME_SIZE, &w, &h);
        curType->Release();
        g_videoW = w;
        g_videoH = h;
    }

    if (g_videoW && g_videoH) {
        if (g_videoTex) { g_videoTex->Release(); g_videoTex = nullptr; }
        dev->CreateTexture(g_videoW, g_videoH, 1, D3DUSAGE_DYNAMIC, D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT, &g_videoTex, nullptr);
    }
    g_lastFrameTick = GetTickCount64();
    return true;
}

static void StepVideoFrame(IDirect3DDevice9* dev) {
    if (!g_reader || !g_videoTex || !g_videoW || !g_videoH) return;

    ULONGLONG now = GetTickCount64();
    if (now - g_lastFrameTick < 33) return; // ~30 fps cap
    g_lastFrameTick = now;

    DWORD streamIdx = 0, flags = 0;
    LONGLONG ts = 0;
    IMFSample* sample = nullptr;
    HRESULT hr = g_reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &streamIdx, &flags, &ts, &sample);
    if (FAILED(hr)) return;

    if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
        // Loop current video
        PROPVARIANT var{};
        var.vt = VT_I8;
        var.hVal.QuadPart = 0;
        g_reader->SetCurrentPosition(GUID_NULL, var);
        if (sample) sample->Release();
        return;
    }

    if (!sample) return;

    IMFMediaBuffer* buf = nullptr;
    if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
        BYTE* src = nullptr;
        DWORD maxLen = 0, curLen = 0;
        if (SUCCEEDED(buf->Lock(&src, &maxLen, &curLen))) {
            D3DLOCKED_RECT lr{};
            if (SUCCEEDED(g_videoTex->LockRect(0, &lr, nullptr, D3DLOCK_DISCARD))) {
                UINT rowBytes = g_videoW * 4;
                for (UINT y = 0; y < g_videoH; ++y) {
                    memcpy((BYTE*)lr.pBits + y * lr.Pitch, src + y * rowBytes, rowBytes);
                }
                g_videoTex->UnlockRect(0);
            }
            buf->Unlock();
        }
        buf->Release();
    }
    sample->Release();
}

static void HandleHotkeys(IDirect3DDevice9* dev) {
    if (!IsGameForeground()) return;

    static bool prev0 = false, prev9 = false, prev8 = false;
    static DWORD lastTick = 0;
    DWORD now = GetTickCount();

    bool cur0 = ((GetAsyncKeyState('0') & 0x8000) || (GetAsyncKeyState(VK_NUMPAD0) & 0x8000));
    bool cur9 = ((GetAsyncKeyState('9') & 0x8000) || (GetAsyncKeyState(VK_NUMPAD9) & 0x8000));
    bool cur8 = ((GetAsyncKeyState('8') & 0x8000) || (GetAsyncKeyState(VK_NUMPAD8) & 0x8000));

    if (now - lastTick > 200) {
        if (cur0 && !prev0) {
            lastTick = now;
            g_overlayEnabled = !g_overlayEnabled;
            if (g_overlayEnabled) {
                if (!g_blackTex) {
                    g_blackTex = LoadBlackScreenWIC(dev, g_blackScreenPath.c_str());
                }
                ScanVideos();
                g_showingBlackScreen = true; // 0 dabane par pehle black_screen.png
                g_currentVideoIdx = 0;
                CloseVideoReader();
            } else {
                CloseVideoReader();
            }
        }
        else if (cur9 && !prev9 && g_overlayEnabled && !g_videos.empty()) {
            lastTick = now;
            if (g_showingBlackScreen) {
                g_showingBlackScreen = false;
                g_currentVideoIdx = 0;
            } else {
                g_currentVideoIdx = (g_currentVideoIdx + 1) % (int)g_videos.size();
            }
            OpenVideo(dev, g_currentVideoIdx);
        }
        else if (cur8 && !prev8 && g_overlayEnabled && !g_videos.empty()) {
            lastTick = now;
            if (!g_showingBlackScreen) {
                g_currentVideoIdx = (g_currentVideoIdx - 1 + (int)g_videos.size()) % (int)g_videos.size();
                OpenVideo(dev, g_currentVideoIdx);
            }
        }
    }

    prev0 = cur0;
    prev9 = cur9;
    prev8 = cur8;
}

static void DrawQuad(IDirect3DDevice9* dev, IDirect3DTexture9* tex, float x, float y, float w, float h, D3DCOLOR tint) {
    Vertex quad[4] = {
        { x,     y,     0.0f, 1.0f, tint, 0.0f, 0.0f },
        { x + w, y,     0.0f, 1.0f, tint, 1.0f, 0.0f },
        { x,     y + h, 0.0f, 1.0f, tint, 0.0f, 1.0f },
        { x + w, y + h, 0.0f, 1.0f, tint, 1.0f, 1.0f },
    };
    dev->SetTexture(0, tex);
    dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(Vertex));
}

extern "C" __declspec(dllexport) void CJTV_OnDeviceReset() {
    g_overlayEnabled = false;
    g_showingBlackScreen = true;
    ReleaseTextures();
    g_boundDev = nullptr;
}

extern "C" __declspec(dllexport) void CJTV_RenderTVGalleryOverlay(IDirect3DDevice9* dev) {
    if (!dev) return;

    if (!IsPlayerInCJsHouse()) {
        g_overlayEnabled = false;
        g_showingBlackScreen = true;
        CloseVideoReader();
        return;
    }

    if (IsGamePaused()) return;

    if (g_boundDev != dev) {
        ReleaseTextures();
        g_boundDev = dev;
    }

    HandleHotkeys(dev);
    if (!g_overlayEnabled) return;

    IDirect3DTexture9* activeTex = g_blackTex;
    if (!g_showingBlackScreen && g_reader) {
        StepVideoFrame(dev);
        if (g_videoTex) activeTex = g_videoTex;
    }
    if (!activeTex) return;

    D3DVIEWPORT9 vp{};
    if (FAILED(dev->GetViewport(&vp))) return;

    IDirect3DStateBlock9* sb = nullptr;
    dev->CreateStateBlock(D3DSBT_ALL, &sb);

    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);

    float tvW = vp.Width * 0.34f;
    float tvH = vp.Height * 0.34f;
    float tvX = vp.Width - tvW - 24.0f;
    float tvY = 24.0f;

    DrawQuad(dev, nullptr, tvX - 6.0f, tvY - 6.0f, tvW + 12.0f, tvH + 12.0f, D3DCOLOR_ARGB(230, 15, 15, 18));
    DrawQuad(dev, activeTex, tvX, tvY, tvW, tvH, D3DCOLOR_ARGB(255, 255, 255, 255));

    if (sb) { sb->Apply(); sb->Release(); }
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = hModule;
        DisableThreadLibraryCalls(hModule);
        InitPaths();
    }
    return TRUE;
}
