#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <wincodec.h>
#include <shlwapi.h>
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

bool               g_overlayEnabled = false;
bool               g_photoMode      = false;
bool               g_muted          = false;

std::wstring       g_rootDir;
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
    CreateDirectoryW(dir.c_str(), nullptr);
}

void ScanFolder(const std::wstring& dir, const std::vector<std::wstring>& exts, std::vector<std::wstring>& out) {
    out.clear();
    WIN32_FIND_DATAW ffd{};
    std::wstring pattern = dir + L"\\*";
    HANDLE h = FindFirstFileW(pattern.c_str(), &ffd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring full = dir + L"\\" + ffd.cFileName;
        if (HasExt(full, exts)) out.push_back(full);
    } while (FindNextFileW(h, &ffd));
    FindClose(h);
    std::sort(out.begin(), out.end());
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
        CLSID_WICImagingFactory,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&g_wic)
    );
    return SUCCEEDED(hr) && g_wic != nullptr;
}

bool LoadImageToTexture(
    IDirect3DDevice9* dev,
    const std::wstring& path,
    IDirect3DTexture9** outTex,
    UINT* outW = nullptr,
    UINT* outH = nullptr
) {
    if (!dev || !outTex || !EnsureWIC()) return false;

    IWICBitmapDecoder* decoder = nullptr;
    if (FAILED(g_wic->CreateDecoderFromFilename(
            path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder))) {
        return false;
    }

    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* converter = nullptr;
    UINT w = 0, h = 0;

    HRESULT hr = decoder->GetFrame(0, &frame);
    if (SUCCEEDED(hr)) hr = frame->GetSize(&w, &h);
    if (SUCCEEDED(hr)) hr = g_wic->CreateFormatConverter(&converter);
    if (SUCCEEDED(hr)) {
        hr = converter->Initialize(
            frame,
            GUID_WICPixelFormat32bppBGRA,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0,
            WICBitmapPaletteTypeCustom
        );
    }

    IDirect3DTexture9* tex = nullptr;
    if (SUCCEEDED(hr) && w > 0 && h > 0) {
        hr = dev->CreateTexture(w, h, 1, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex, nullptr);
    } else {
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
        return false;
    }

    if (*outTex) (*outTex)->Release();
    *outTex = tex;
    if (outW) *outW = w;
    if (outH) *outH = h;
    return true;
}

bool OpenVideo(IDirect3DDevice9* dev, int index) {
    CloseVideo();
    if (!dev || g_videos.empty()) return false;

    const int n = static_cast<int>(g_videos.size());
    index = ((index % n) + n) % n;
    g_videoIdx = index;

    IMFAttributes* attrs = nullptr;
    MFCreateAttributes(&attrs, 2);
    if (attrs) attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);

    HRESULT hr = MFCreateSourceReaderFromURL(g_videos[g_videoIdx].c_str(), attrs, &g_reader);
    if (attrs) attrs->Release();
    if (FAILED(hr) || !g_reader) return false;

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
        if (FAILED(dev->CreateTexture(w, h, 1, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_frameTex, nullptr))) {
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
    if (!dev || g_photos.empty()) return;
    CloseVideo();
    const int n = static_cast<int>(g_photos.size());
    index = ((index % n) + n) % n;
    g_photoIdx = index;
    LoadImageToTexture(dev, g_photos[g_photoIdx], &g_frameTex, &g_frameW, &g_frameH);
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
        OpenVideo(dev, g_videoIdx + 1);
    }

    if (edge(prev8, '8', VK_NUMPAD8)) {
        g_photoMode = false;
        OpenVideo(dev, g_videoIdx - 1);
    }

    if (edge(prev7, '7', VK_NUMPAD7)) {
        if (!g_photoMode) {
            g_photoMode = true;
            ShowPhoto(dev, g_photoIdx);
        } else {
            ShowPhoto(dev, g_photoIdx + 1);
        }
    }

    if (edge(prev6, '6', VK_NUMPAD6)) {
        g_photoMode = false;
        OpenVideo(dev, g_videoIdx);
    }

    if (edge(prev5, '5', VK_NUMPAD5)) {
        g_muted = !g_muted;
        if (g_reader) {
            g_reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), g_muted ? FALSE : TRUE);
        }
    }
}

HRESULT STDMETHODCALLTYPE Hooked_EndScene(IDirect3DDevice9* dev) {
    HandleHotkeys(dev);

    if (g_overlayEnabled) {
        if (!g_photoMode) UpdateVideoFrame();

        D3DVIEWPORT9 vp{};
        dev->GetViewport(&vp);
        const float sw = static_cast<float>(vp.Width);
        const float sh = static_cast<float>(vp.Height);

        const float scale = 0.925f;
        const float boxW  = sw * scale;
        const float boxH  = sh * scale;
        const float boxX  = (sw - boxW) * 0.5f;
        const float boxY  = (sh - boxH) * 0.5f;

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

        DrawQuad(dev, g_frameTex, boxX, boxY, boxW, boxH);
        if (g_bezelTex) {
            DrawQuad(dev, g_bezelTex, 0.0f, 0.0f, sw, sh);
        }

        dev->SetRenderState(D3DRS_ZENABLE, oldZEnable);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, oldAlphaBlend);
        dev->SetRenderState(D3DRS_SRCBLEND, oldSrc);
        dev->SetRenderState(D3DRS_DESTBLEND, oldDst);
        dev->SetTexture(0, oldTex);
        if (oldTex) oldTex->Release();
        dev->SetFVF(oldFVF);
    }

    return g_origEndScene(dev);
}

HRESULT STDMETHODCALLTYPE Hooked_Reset(IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* pp) {
    CloseVideo();
    ReleaseFrameTex();
    if (g_bezelTex) { g_bezelTex->Release(); g_bezelTex = nullptr; }
    return g_origReset(dev, pp);
}

bool PatchVTable(void** vtable, size_t idx, void* newFunc, void** oldFunc) {
    DWORD oldProt = 0;
    if (!VirtualProtect(&vtable[idx], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt)) return false;
    *oldFunc = vtable[idx];
    vtable[idx] = newFunc;
    VirtualProtect(&vtable[idx], sizeof(void*), oldProt, &oldProt);
    return true;
}

DWORD WINAPI InitThread(LPVOID) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(MFStartup(MF_VERSION))) g_mfReady = true;

    wchar_t modPath[MAX_PATH]{};
    HMODULE targetMod = g_selfModule ? g_selfModule : GetModuleHandleW(nullptr);
    GetModuleFileNameW(targetMod, modPath, MAX_PATH);
    PathRemoveFileSpecW(modPath);
    g_rootDir = modPath;

    EnsureDir(g_rootDir + L"\\cjtv_media");
    EnsureDir(g_rootDir + L"\\cjtv_media\\videos");
    EnsureDir(g_rootDir + L"\\cjtv_media\\photos");

    ScanFolder(g_rootDir + L"\\cjtv_media\\videos", { L".mp4", L".avi", L".wmv", L".mkv" }, g_videos);
    ScanFolder(g_rootDir + L"\\cjtv_media\\photos", { L".png", L".jpg", L".jpeg", L".bmp" }, g_photos);

    IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!d3d) return 0;

    HWND hwnd = CreateWindowExW(
        0, L"STATIC", L"d3d_dummy", WS_POPUP,
        0, 0, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr
    );

    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;

    IDirect3DDevice9* dev = nullptr;
    if (SUCCEEDED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &dev)) && dev) {
        g_vtable = *reinterpret_cast<void***>(dev);
        PatchVTable(g_vtable, 42, &Hooked_EndScene, reinterpret_cast<void**>(&g_origEndScene));
        PatchVTable(g_vtable, 16, &Hooked_Reset,    reinterpret_cast<void**>(&g_origReset));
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
        CloseVideo();
        ReleaseFrameTex();
        if (g_bezelTex) { g_bezelTex->Release(); g_bezelTex = nullptr; }
        if (g_wic) { g_wic->Release(); g_wic = nullptr; }
        if (g_mfReady) { MFShutdown(); g_mfReady = false; }
    }
    return TRUE;
}
