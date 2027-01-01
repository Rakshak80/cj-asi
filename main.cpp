#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>
#include <wincodec.h>
#include <shlwapi.h>
#include <vector>
#include <string>
#include <algorithm>
#include <cstring>
#include <cmath>
#include <cstdio>
#include <cstdarg>

// GTA SA (1.0 US) addresses
constexpr DWORD ADDR_PLAYER_PED      = 0x00B6F5F0;
constexpr DWORD ADDR_ACTIVE_INTERIOR = 0x00A4AD2C;
constexpr DWORD ADDR_GAME_PAUSED     = 0x00BA6748;
constexpr int   CJ_HOUSE_INTERIOR_ID = 1;

// D3D9 vtable indices
constexpr UINT VTABLE_RESET    = 16;
constexpr UINT VTABLE_ENDSCENE = 42;

constexpr float PI_F = 3.14159265358979323846f;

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

struct ColorVertex {
    float x, y, z, rhw;
    D3DCOLOR color;
};

static HMODULE g_module = nullptr;
static IDirect3DDevice9* g_boundDev = nullptr;
static volatile LONG g_comInitState = 0;

static void** g_d3dVtable = nullptr;
static Reset_t oReset = nullptr;
static EndScene_t oEndScene = nullptr;
static volatile LONG g_hookInstalled = 0;

static bool g_overlayEnabled = false;
static bool g_showingBlackScreen = true;
static int g_currentIndex = 0;
static bool g_galleryLoadedOnce = false;
static bool g_lastInsideHouse = false;

static std::wstring g_exeDir;
static std::wstring g_galleryDir;
static std::wstring g_blackScreenPath;
static std::wstring g_reportPath;

static IDirect3DTexture9* g_blackTex = nullptr;
static std::vector<GalleryItem> g_items;
static CRITICAL_SECTION g_logCs;
static bool g_logCsReady = false;

static void LogReport(const char* fmt, ...) {
    if (g_reportPath.empty()) return;
    if (g_logCsReady) EnterCriticalSection(&g_logCs);

    SYSTEMTIME st{};
    GetLocalTime(&st);

    char timeBuf[32]{};
    snprintf(timeBuf, sizeof(timeBuf), "[%02u:%02u:%02u.%03u] ",
             st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);

    char msgBuf[1024]{};
    va_list args;
    va_start(args, fmt);
    vsnprintf(msgBuf, sizeof(msgBuf), fmt, args);
    va_end(args);

    FILE* fp = nullptr;
    if (_wfopen_s(&fp, g_reportPath.c_str(), L"a") == 0 && fp) {
        fputs(timeBuf, fp);
        fputs(msgBuf, fp);
        fputs("\n", fp);
        fflush(fp);
        fclose(fp);
    }

    if (g_logCsReady) LeaveCriticalSection(&g_logCs);
}

static void InitPaths() {
    wchar_t exePath[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0) return;
    PathRemoveFileSpecW(exePath);
    g_exeDir = exePath;

    g_galleryDir = g_exeDir + L"\\CJTV_Gallery\\";
    g_blackScreenPath = g_exeDir + L"\\black_screen.png";
    g_reportPath = g_exeDir + L"\\CJTV_Gallery_report.txt";

    FILE* fp = nullptr;
    if (_wfopen_s(&fp, g_reportPath.c_str(), L"w") == 0 && fp) {
        fclose(fp);
    }
    LogReport("CJ TV Gallery Viewer init exeDir=%ls", g_exeDir.c_str());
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

static void EnsureWIC() {
    if (g_comInitState == 1) return;
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE) {
        InterlockedExchange(&g_comInitState, 1);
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
    g_galleryLoadedOnce = false;
}

static IDirect3DTexture9* LoadTextureFromFileWIC(IDirect3DDevice9* dev, const wchar_t* path) {
    if (!dev || !path) return nullptr;
    DWORD attr = GetFileAttributesW(path);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        LogReport("FILE MISSING: %ls", path);
        return nullptr;
    }
    EnsureWIC();

    IWICImagingFactory* factory = nullptr;
    HRESULT hr = CoCreateInstance(
        CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&factory)
    );
    if (FAILED(hr) || !factory) {
        LogReport("WIC factory failed hr=0x%08X", (unsigned)hr);
        return nullptr;
    }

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
    } else if (FAILED(hr)) {
        LogReport("CreateTexture failed for %ls hr=0x%08X", path, (unsigned)hr);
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

    g_galleryLoadedOnce = true;
    LogReport("Gallery loaded: blackTex=%s photos=%d",
              g_blackTex ? "OK" : "NULL", (int)g_items.size());
}

static bool IsKeyDownAny(int vkMain, int vkNum) {
    return ((GetAsyncKeyState(vkMain) & 0x8000) != 0) ||
           ((GetAsyncKeyState(vkNum) & 0x8000) != 0);
}

static void HandleHotkeys(IDirect3DDevice9* dev) {
    if (!IsGameForeground()) return;

    static bool prev0 = false, prev9 = false, prev8 = false;
    static DWORD lastTick = 0;
    DWORD now = GetTickCount();

    bool cur0 = IsKeyDownAny('0', VK_NUMPAD0);
    bool cur9 = IsKeyDownAny('9', VK_NUMPAD9);
    bool cur8 = IsKeyDownAny('8', VK_NUMPAD8);

    if (now - lastTick > 180) {
        if (cur0 && !prev0) {
            lastTick = now;
            g_overlayEnabled = !g_overlayEnabled;
            if (g_overlayEnabled) {
                if (!g_galleryLoadedOnce) LoadGallery(dev);
                g_showingBlackScreen = true;
                g_currentIndex = 0;
            }
            LogReport("KEY 0 -> overlay=%d photos=%d", g_overlayEnabled ? 1 : 0, (int)g_items.size());
        }
        else if (cur9 && !prev9 && g_overlayEnabled && !g_items.empty()) {
            lastTick = now;
            if (g_showingBlackScreen) {
                g_showingBlackScreen = false;
                g_currentIndex = 0;
            } else {
                g_currentIndex = (g_currentIndex + 1) % (int)g_items.size();
            }
            LogReport("KEY 9 -> next index=%d", g_currentIndex);
        }
        else if (cur8 && !prev8 && g_overlayEnabled && !g_items.empty()) {
            lastTick = now;
            if (!g_showingBlackScreen) {
                g_currentIndex = (g_currentIndex - 1 + (int)g_items.size()) % (int)g_items.size();
                LogReport("KEY 8 -> prev index=%d", g_currentIndex);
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

static void DrawCircleLight(IDirect3DDevice9* dev, float cx, float cy, float radius, D3DCOLOR centerColor, D3DCOLOR edgeColor) {
    const int segments = 28;
    std::vector<ColorVertex> fan(segments + 2);

    fan[0] = { cx, cy, 0.0f, 1.0f, centerColor };
    for (int i = 0; i <= segments; ++i) {
        float angle = (2.0f * PI_F * i) / segments;
        fan[i + 1] = {
            cx + cosf(angle) * radius,
            cy + sinf(angle) * radius,
            0.0f,
            1.0f,
            edgeColor
        };
    }

    dev->SetTexture(0, nullptr);
    dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLEFAN, segments, fan.data(), sizeof(ColorVertex));
}

extern "C" __declspec(dllexport) void CJTV_OnDeviceReset() {
    LogReport("Device Reset -> releasing textures");
    g_overlayEnabled = false;
    g_showingBlackScreen = true;
    ReleaseGalleryTextures();
    g_boundDev = nullptr;
}

extern "C" __declspec(dllexport) void CJTV_RenderTVGalleryOverlay(IDirect3DDevice9* dev) {
    if (!dev) return;

    bool insideHouse = IsPlayerInCJsHouse();
    if (insideHouse != g_lastInsideHouse) {
        g_lastInsideHouse = insideHouse;
        LogReport("CJ House state changed -> inside=%d", insideHouse ? 1 : 0);
    }

    if (!insideHouse) {
        g_overlayEnabled = false;
        g_showingBlackScreen = true;
        return;
    }

    if (IsGamePaused()) return;

    if (g_boundDev != dev) {
        ReleaseGalleryTextures();
        g_boundDev = dev;
        LogReport("Bound D3D9 device dev=%p", dev);
    }

    HandleHotkeys(dev);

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

    // Corner me gol choti light (sirf CJ ke ghar ke andar)
    float lightRadius = 9.0f;
    float lightX = vp.Width - 28.0f;
    float lightY = 24.0f;

    DrawCircleLight(dev, lightX, lightY, lightRadius * 2.1f,
        g_overlayEnabled ? D3DCOLOR_ARGB(95, 80, 255, 140) : D3DCOLOR_ARGB(60, 255, 190, 70),
        D3DCOLOR_ARGB(0, 0, 0, 0));

    DrawCircleLight(dev, lightX, lightY, lightRadius,
        g_overlayEnabled ? D3DCOLOR_ARGB(255, 140, 255, 180) : D3DCOLOR_ARGB(220, 255, 200, 90),
        g_overlayEnabled ? D3DCOLOR_ARGB(210, 30, 210, 95)  : D3DCOLOR_ARGB(170, 210, 140, 30));

    if (g_overlayEnabled) {
        IDirect3DTexture9* activeTex = g_showingBlackScreen || g_items.empty()
            ? g_blackTex
            : g_items[g_currentIndex].tex;

        if (activeTex) {
            float w = vp.Width * 0.30f;
            float h = vp.Height * 0.30f;
            float x = vp.Width - w - 24.0f;
            float y = 46.0f;

            DrawQuad(dev, nullptr, x - 5.0f, y - 5.0f, w + 10.0f, h + 10.0f, D3DCOLOR_ARGB(220, 15, 15, 18));
            DrawQuad(dev, activeTex, x, y, w, h, D3DCOLOR_ARGB(255, 255, 255, 255));
        }
    }

    if (sb) { sb->Apply(); sb->Release(); }
}

static HRESULT APIENTRY HookedReset(IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* params) {
    CJTV_OnDeviceReset();
    return oReset ? oReset(dev, params) : D3D_OK;
}

static HRESULT APIENTRY HookedEndScene(IDirect3DDevice9* dev) {
    CJTV_RenderTVGalleryOverlay(dev);
    return oEndScene ? oEndScene(dev) : D3D_OK;
}

static DWORD WINAPI HookWorker(LPVOID) {
    // Wait until d3d9.dll is loaded by the game
    HMODULE hD3D9 = nullptr;
    for (int i = 0; i < 120; ++i) {
        hD3D9 = GetModuleHandleW(L"d3d9.dll");
        if (hD3D9) break;
        Sleep(250);
    }
    if (!hD3D9) {
        LogReport("ERROR: d3d9.dll not loaded");
        return 0;
    }

    typedef IDirect3D9*(WINAPI* Direct3DCreate9_t)(UINT);
    auto pDirect3DCreate9 = (Direct3DCreate9_t)GetProcAddress(hD3D9, "Direct3DCreate9");
    if (!pDirect3DCreate9) {
        LogReport("ERROR: Direct3DCreate9 not found");
        return 0;
    }

    IDirect3D9* d3d = pDirect3DCreate9(D3D_SDK_VERSION);
    if (!d3d) {
        LogReport("ERROR: Direct3DCreate9 returned NULL");
        return 0;
    }

    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"CJTVGallerySilentWnd";
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        d3d->Release();
        LogReport("ERROR: dummy HWND failed");
        return 0;
    }

    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.hDeviceWindow = hwnd;

    IDirect3DDevice9* dummyDev = nullptr;
    if (SUCCEEDED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &dummyDev)) && dummyDev) {
        void** vt = *(void***)dummyDev;
        g_d3dVtable = vt;

        DWORD oldProtect = 0;
        if (VirtualProtect(&vt[VTABLE_ENDSCENE], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect)) {
            if (!oEndScene) oEndScene = (EndScene_t)vt[VTABLE_ENDSCENE];
            vt[VTABLE_ENDSCENE] = (void*)HookedEndScene;
            VirtualProtect(&vt[VTABLE_ENDSCENE], sizeof(void*), oldProtect, &oldProtect);
            LogReport("Hooked EndScene vtable[%u]", VTABLE_ENDSCENE);
        } else {
            LogReport("ERROR: VirtualProtect EndScene failed err=%lu", GetLastError());
        }

        if (VirtualProtect(&vt[VTABLE_RESET], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect)) {
            if (!oReset) oReset = (Reset_t)vt[VTABLE_RESET];
            vt[VTABLE_RESET] = (void*)HookedReset;
            VirtualProtect(&vt[VTABLE_RESET], sizeof(void*), oldProtect, &oldProtect);
            LogReport("Hooked Reset vtable[%u]", VTABLE_RESET);
        } else {
            LogReport("ERROR: VirtualProtect Reset failed err=%lu", GetLastError());
        }

        InterlockedExchange(&g_hookInstalled, 1);
        dummyDev->Release();
    } else {
        LogReport("ERROR: dummy CreateDevice failed");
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
        InitializeCriticalSection(&g_logCs);
        g_logCsReady = true;
        InitPaths();

        HANDLE hThread = CreateThread(nullptr, 0, HookWorker, nullptr, 0, nullptr);
        if (hThread) CloseHandle(hThread);
    } else if (reason == DLL_PROCESS_DETACH) {
        LogReport("DLL_PROCESS_DETACH");
        if (g_logCsReady) {
            DeleteCriticalSection(&g_logCs);
            g_logCsReady = false;
        }
    }
    return TRUE;
}
