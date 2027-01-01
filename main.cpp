#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>
#include <wincodec.h>
#include <shlwapi.h>
#include <vector>
#include <string>
#include <algorithm>
#include <cstring>

// GTA SA (1.0 US conventions) memory addresses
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
    float u, v;
};

static HMODULE g_module = nullptr;
static Reset_t oReset = nullptr;
static EndScene_t oEndScene = nullptr;
static void** g_vtable = nullptr;

static bool g_overlayEnabled = false;
static bool g_showingBlackScreen = true;
static int g_currentIndex = 0;
static bool g_comInitialized = false;

static std::wstring g_galleryDir;
static std::wstring g_blackScreenPath;
static IDirect3DTexture9* g_blackTex = nullptr;
static std::vector<GalleryItem> g_items;

static void InitPaths() {
    wchar_t modPath[MAX_PATH]{};
    GetModuleFileNameW(g_module, modPath, MAX_PATH);
    PathRemoveFileSpecW(modPath);

    g_galleryDir = std::wstring(modPath) + L"\\CJTV_Gallery\\";
    g_blackScreenPath = g_galleryDir + L"black_screen.png";
}

static bool IsPlayerInCJsHouse() {
    __try {
        DWORD ped = *(DWORD*)ADDR_PLAYER_PED;
        if (!ped) return false;
        int interior = *(int*)ADDR_ACTIVE_INTERIOR;
        return (interior == CJ_HOUSE_INTERIOR_ID);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool IsGamePaused() {
    __try {
        return (*(BYTE*)ADDR_GAME_PAUSED) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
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
}

static IDirect3DTexture9* LoadTextureFromFileWIC(IDirect3DDevice9* dev, const wchar_t* path) {
    if (!dev || !path) return nullptr;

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
        if (SUCCEEDED(tex->LockRect(0, &lr, nullptr, D3DLOCKED_DISCARD))) {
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
    g_items.clear();
    g_currentIndex = 0;
    g_showingBlackScreen = true;

    g_blackTex = LoadTextureFromFileWIC(dev, g_blackScreenPath.c_str());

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
                if (!g_blackTex && g_items.empty()) LoadGallery(dev);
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

static void RenderOverlay(IDirect3DDevice9* dev) {
    if (!IsPlayerInCJsHouse()) {
        g_overlayEnabled = false;
        g_showingBlackScreen = true;
        return;
    }

    if (IsGamePaused()) return;

    HandleHotkeys(dev);
    if (!g_overlayEnabled) return;

    IDirect3DTexture9* tex = g_showingBlackScreen || g_items.empty()
        ? g_blackTex
        : g_items[g_currentIndex].tex;
    if (!tex) return;

    D3DVIEWPORT9 vp{};
    dev->GetViewport(&vp);

    float w = vp.Width * 0.28f;
    float h = vp.Height * 0.28f;
    float x = vp.Width - w - 24.0f;
    float y = 24.0f;

    Vertex quad[4] = {
        { x,     y,     0.0f, 1.0f, 0.0f, 0.0f },
        { x + w, y,     0.0f, 1.0f, 1.0f, 0.0f },
        { x,     y + h, 0.0f, 1.0f, 0.0f, 1.0f },
        { x + w, y + h, 0.0f, 1.0f, 1.0f, 1.0f },
    };

    IDirect3DBaseTexture9* prevTex = nullptr;
    DWORD prevFVF = 0;
    dev->GetTexture(0, &prevTex);
    dev->GetFVF(&prevFVF);

    dev->SetTexture(0, tex);
    dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(Vertex));

    dev->SetTexture(0, prevTex);
    if (prevTex) prevTex->Release();
    dev->SetFVF(prevFVF);
}

static HRESULT APIENTRY HookedReset(IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* params) {
    g_overlayEnabled = false;
    g_showingBlackScreen = true;
    ReleaseGalleryTextures();
    return oReset(dev, params);
}

static HRESULT APIENTRY HookedEndScene(IDirect3DDevice9* dev) {
    if (dev) {
        RenderOverlay(dev);
    }
    return oEndScene(dev);
}

static bool PatchVtableEntry(void** vtable, UINT index, void* newFunc, void** oldFunc) {
    DWORD oldProtect = 0;
    if (!VirtualProtect(&vtable[index], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect)) {
        return false;
    }
    *oldFunc = vtable[index];
    vtable[index] = newFunc;
    VirtualProtect(&vtable[index], sizeof(void*), oldProtect, &oldProtect);
    return true;
}

static DWORD WINAPI HookThread(LPVOID) {
    InitPaths();

    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    g_comInitialized = SUCCEEDED(hrCo);

    IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!d3d) return 0;

    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"CJTVGalleryDummyWnd";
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
        g_vtable = *(void***)dummyDev;
        PatchVtableEntry(g_vtable, VTABLE_RESET, (void*)HookedReset, (void**)&oReset);
        PatchVtableEntry(g_vtable, VTABLE_ENDSCENE, (void*)HookedEndScene, (void**)&oEndScene);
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
        HANDLE hThread = CreateThread(nullptr, 0, HookThread, nullptr, 0, nullptr);
        if (hThread) CloseHandle(hThread);
    } else if (reason == DLL_PROCESS_DETACH) {
        if (g_vtable && oReset && oEndScene) {
            PatchVtableEntry(g_vtable, VTABLE_RESET, (void*)oReset, (void**)&oReset);
            PatchVtableEntry(g_vtable, VTABLE_ENDSCENE, (void*)oEndScene, (void**)&oEndScene);
        }
        ReleaseGalleryTextures();
        if (g_comInitialized) {
            CoUninitialize();
            g_comInitialized = false;
        }
    }
    return TRUE;
}
