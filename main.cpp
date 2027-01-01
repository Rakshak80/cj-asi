#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>
#include <wincodec.h>
#include <shlwapi.h>
#include <vector>
#include <string>
#include <algorithm>
#include <cstring>

// GTA SA (1.0 US) addresses
constexpr DWORD ADDR_PLAYER_PED      = 0x00B6F5F0;
constexpr DWORD ADDR_ACTIVE_INTERIOR = 0x00A4AD2C;
constexpr DWORD ADDR_GAME_PAUSED     = 0x00BA6748;
constexpr int   CJ_HOUSE_INTERIOR_ID = 1;

// D3D9 vtable indices
constexpr UINT VTABLE_RESET    = 16;
constexpr UINT VTABLE_ENDSCENE = 42;

typedef HRESULT(APIENTRY* Reset_t)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
typedef HRESULT(APIENTRY* EndScene_t)(IDirect3DDevice9*);

struct GalleryItem {
    std::wstring path;
    IDirect3DTexture9* tex = nullptr;
};

struct Vertex {
    float x, y, z, rhw;
    D3DCOLOR color;
    float u, v;
};

struct TrampolineHook {
    BYTE* target = nullptr;
    BYTE original[5]{};
    BYTE* gateway = nullptr;
    bool installed = false;
};

static HMODULE g_module = nullptr;
static TrampolineHook g_resetHook;
static TrampolineHook g_endSceneHook;
static Reset_t oReset = nullptr;
static EndScene_t oEndScene = nullptr;

static IDirect3DDevice9* g_boundDev = nullptr;
static bool g_wicReady = false;

static bool g_overlayEnabled = false;
static bool g_showingBlackScreen = true;
static int g_currentIndex = 0;

static std::wstring g_exeDir;
static std::wstring g_galleryDir;
static std::wstring g_blackScreenPath;
static IDirect3DTexture9* g_blackTex = nullptr;
static std::vector<GalleryItem> g_items;

static void InitPaths() {
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH); // gta_sa.exe folder
    PathRemoveFileSpecW(exePath);
    g_exeDir = exePath;

    g_galleryDir = g_exeDir + L"\\CJTV_Gallery\\";
    g_blackScreenPath = g_exeDir + L"\\black_screen.png"; // exe ke paas
}

static bool SafeReadDword(DWORD addr, DWORD& out) {
    __try {
        out = *(volatile DWORD*)addr;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool SafeReadInt(DWORD addr, int& out) {
    __try {
        out = *(volatile int*)addr;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool SafeReadByte(DWORD addr, BYTE& out) {
    __try {
        out = *(volatile BYTE*)addr;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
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

static void EnsureWIC() {
    if (g_wicReady) return;
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE) {
        g_wicReady = true;
    }
}

static void ReleaseGalleryTextures() {
    if (g_blackTex) {
        g_blackTex->Release();
        g_blackTex = nullptr;
    }
    for (auto& item : g_items) {
        if (item.tex) {
            item.tex->Release();
            item.tex = nullptr;
        }
    }
    g_items.clear();
}

static IDirect3DTexture9* LoadTextureFromFileWIC(IDirect3DDevice9* dev, const wchar_t* path) {
    if (!dev || !path) return nullptr;
    EnsureWIC();

    IWICImagingFactory* factory = nullptr;
    HRESULT hr = CoCreateInstance(
        CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&factory)
    );
    if (FAILED(hr) || !factory) return nullptr;

    IWICBitmapDecoder* decoder = nullptr;
    hr = factory->CreateDecoderFromFilename(
        path, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder
    );

    IWICBitmapFrameDecode* frame = nullptr;
    if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, &frame);

    IWICFormatConverter* converter = nullptr;
    if (SUCCEEDED(hr)) hr = factory->CreateFormatConverter(&converter);
    if (SUCCEEDED(hr)) {
        hr = converter->Initialize(
            frame, GUID_WICPixelFormat32bppBGRA,
            WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom
        );
    }

    UINT width = 0, height = 0;
    if (SUCCEEDED(hr)) hr = converter->GetSize(&width, &height);

    std::vector<BYTE> pixels;
    if (SUCCEEDED(hr) && width > 0 && height > 0) {
        pixels.resize((size_t)width * height * 4);
        hr = converter->CopyPixels(nullptr, width * 4, (UINT)pixels.size(), pixels.data());
    }

    IDirect3DTexture9* tex = nullptr;
    if (SUCCEEDED(hr)) {
        hr = dev->CreateTexture(
            width, height, 1, D3DUSAGE_DYNAMIC,
            D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex, nullptr
        );
    }

    if (SUCCEEDED(hr) && tex) {
        D3DLOCKED_RECT lr{};
        if (SUCCEEDED(tex->LockRect(0, &lr, nullptr, D3DLOCK_DISCARD))) {
            BYTE* dst = (BYTE*)lr.pBits;
            const BYTE* src = pixels.data();
            UINT rowBytes = width * 4;
            for (UINT y = 0; y < height; ++y) {
                memcpy(dst + y * lr.Pitch, src + y * rowBytes, rowBytes);
            }
            tex->UnlockRect(0);
        }
    }

    if (converter) converter->Release();
    if (frame) frame->Release();
    if (decoder) decoder->Release();
    factory->Release();
    return tex;
}

static void LoadGallery(IDirect3DDevice9* dev) {
    ReleaseGalleryTextures();
    g_currentIndex = 0;
    g_showingBlackScreen = true;

    // Pehle exe ke paas black_screen.png, fallback CJTV_Gallery\black_screen.png
    g_blackTex = LoadTextureFromFileWIC(dev, g_blackScreenPath.c_str());
    if (!g_blackTex) {
        std::wstring fallback = g_galleryDir + L"black_screen.png";
        g_blackTex = LoadTextureFromFileWIC(dev, fallback.c_str());
    }

    const wchar_t* patterns[] = { L"*.png", L"*.jpg", L"*.jpeg" };
    for (const wchar_t* pat : patterns) {
        std::wstring search = g_galleryDir + pat;
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileW(search.c_str(), &fd);
        if (hFind == INVALID_HANDLE_VALUE) continue;

        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (_wcsicmp(fd.cFileName, L"black_screen.png") == 0) continue;

            GalleryItem item;
            item.path = g_galleryDir + fd.cFileName;
            item.tex = LoadTextureFromFileWIC(dev, item.path.c_str());
            if (item.tex) {
                g_items.push_back(item);
            }
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }

    std::sort(g_items.begin(), g_items.end(), [](const GalleryItem& a, const GalleryItem& b) {
        return a.path < b.path;
    });
}

static void HandleHotkeys(IDirect3DDevice9* dev) {
    static bool prev0 = false, prev9 = false, prev8 = false;
    static DWORD lastTick = 0;
    DWORD now = GetTickCount();

    bool cur0 = (GetAsyncKeyState('0') & 0x8000) != 0;
    bool cur9 = (GetAsyncKeyState('9') & 0x8000) != 0;
    bool cur8 = (GetAsyncKeyState('8') & 0x8000) != 0;

    if (now - lastTick > 180) {
        if (cur0 && !prev0) {
            lastTick = now;
            g_overlayEnabled = !g_overlayEnabled;
            if (g_overlayEnabled) {
                if (!g_blackTex && g_items.empty()) {
                    LoadGallery(dev);
                }
                g_showingBlackScreen = true;
                g_currentIndex = 0;
            }
        }
        else if (cur9 && !prev9 && g_overlayEnabled && !g_items.empty()) {
            lastTick = now;
            if (g_showingBlackScreen) {
                g_showingBlackScreen = false;
                g_currentIndex = 0;
            } else {
                g_currentIndex = (g_currentIndex + 1) % (int)g_items.size();
            }
        }
        else if (cur8 && !prev8 && g_overlayEnabled && !g_items.empty()) {
            lastTick = now;
            if (!g_showingBlackScreen) {
                g_currentIndex = (g_currentIndex - 1 + (int)g_items.size()) % (int)g_items.size();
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

static void RenderTVGalleryOverlay(IDirect3DDevice9* dev) {
    if (!IsPlayerInCJsHouse()) {
        g_overlayEnabled = false;
        g_showingBlackScreen = true;
        return;
    }

    if (IsGamePaused()) return;

    if (g_boundDev != dev) {
        ReleaseGalleryTextures();
        g_boundDev = dev;
    }

    HandleHotkeys(dev);
    if (!g_overlayEnabled) return;

    IDirect3DTexture9* activeTex = g_showingBlackScreen || g_items.empty()
        ? g_blackTex
        : g_items[g_currentIndex].tex;
    if (!activeTex) return;

    D3DVIEWPORT9 vp{};
    if (FAILED(dev->GetViewport(&vp))) return;

    IDirect3DStateBlock9* stateBlock = nullptr;
    dev->CreateStateBlock(D3DSBT_ALL, &stateBlock);

    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);

    // 1) TV Frame / Border (dark bezel)
    float tvW = vp.Width * 0.34f;
    float tvH = vp.Height * 0.34f;
    float tvX = vp.Width - tvW - 24.0f;
    float tvY = 24.0f;

    dev->SetTexture(0, nullptr);
    DrawQuad(dev, nullptr, tvX - 6.0f, tvY - 6.0f, tvW + 12.0f, tvH + 12.0f, D3DCOLOR_ARGB(230, 15, 15, 18));

    // 2) Active TV Gallery Image (black_screen.png on 0, then 9/8)
    DrawQuad(dev, activeTex, tvX, tvY, tvW, tvH, D3DCOLOR_ARGB(255, 255, 255, 255));

    if (stateBlock) {
        stateBlock->Apply();
        stateBlock->Release();
    }
}

static bool InstallTrampoline(void* targetFn, void* hookFn, TrampolineHook& out) {
    BYTE* target = (BYTE*)targetFn;
    if (!target || out.installed) return false;

    BYTE* gateway = (BYTE*)VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!gateway) return false;

    memcpy(gateway, target, 5);
    gateway[5] = 0xE9;
    *(DWORD*)(gateway + 6) = (DWORD)((target + 5) - (gateway + 10));

    DWORD oldProtect = 0;
    if (!VirtualProtect(target, 5, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        VirtualFree(gateway, 0, MEM_RELEASE);
        return false;
    }

    memcpy(out.original, target, 5);
    target[0] = 0xE9;
    *(DWORD*)(target + 1) = (DWORD)((BYTE*)hookFn - (target + 5));
    VirtualProtect(target, 5, oldProtect, &oldProtect);

    FlushInstructionCache(GetCurrentProcess(), target, 5);
    FlushInstructionCache(GetCurrentProcess(), gateway, 32);

    out.target = target;
    out.gateway = gateway;
    out.installed = true;
    return true;
}

static void RemoveTrampoline(TrampolineHook& h) {
    if (!h.installed || !h.target) return;
    DWORD oldProtect = 0;
    if (VirtualProtect(h.target, 5, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        memcpy(h.target, h.original, 5);
        VirtualProtect(h.target, 5, oldProtect, &oldProtect);
    }
    if (h.gateway) {
        VirtualFree(h.gateway, 0, MEM_RELEASE);
        h.gateway = nullptr;
    }
    h.installed = false;
}

static HRESULT APIENTRY HookedReset(IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* params) {
    g_overlayEnabled = false;
    g_showingBlackScreen = true;
    ReleaseGalleryTextures();
    return oReset(dev, params);
}

static HRESULT APIENTRY HookedEndScene(IDirect3DDevice9* dev) {
    if (dev) {
        RenderTVGalleryOverlay(dev);
    }
    return oEndScene(dev);
}

static DWORD WINAPI InitThread(LPVOID) {
    InitPaths();

    IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!d3d) return 0;

    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"CJTVGalleryHookWnd";
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"", WS_POPUP,
        0, 0, 1, 1, nullptr, nullptr, wc.hInstance, nullptr
    );
    if (!hwnd) {
        d3d->Release();
        return 0;
    }

    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.hDeviceWindow = hwnd;

    IDirect3DDevice9* dummyDev = nullptr;
    if (SUCCEEDED(d3d->CreateDevice(
        D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd,
        D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &dummyDev
    ))) {
        void** vtable = *(void***)dummyDev;

        if (InstallTrampoline(vtable[VTABLE_RESET], (void*)HookedReset, g_resetHook)) {
            oReset = (Reset_t)g_resetHook.gateway;
        }
        if (InstallTrampoline(vtable[VTABLE_ENDSCENE], (void*)HookedEndScene, g_endSceneHook)) {
            oEndScene = (EndScene_t)g_endSceneHook.gateway;
        }
        dummyDev->Release();
    }

    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    d3d->Release();
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = hModule;
        DisableThreadLibraryCalls(hModule);
        HANDLE hThread = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
        if (hThread) CloseHandle(hThread);
    } else if (reason == DLL_PROCESS_DETACH) {
        RemoveTrampoline(g_endSceneHook);
        RemoveTrampoline(g_resetHook);
        ReleaseGalleryTextures();
        if (g_wicReady) {
            CoUninitialize();
            g_wicReady = false;
        }
    }
    return TRUE;
}
