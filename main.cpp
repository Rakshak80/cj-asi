#include <windows.h>
#include <d3d9.h>
#include <cstdio>

static bool g_tvOn = false;
static bool g_hooked = false;

typedef HRESULT(WINAPI* EndScene_t)(IDirect3DDevice9* pDevice);
static EndScene_t g_origEndScene = nullptr;
static void** g_endSceneSlot = nullptr;

void WriteLog(const char* msg) {
    FILE* f = nullptr;
    if (fopen_s(&f, "cjtv_test.txt", "a") == 0 && f) {
        fprintf(f, "%s\n", msg);
        fclose(f);
    }
}

bool HasTxdFile() {
    DWORD attr = GetFileAttributesA("CJTV_assets\\CJ_TV_SCREEN.txd");
    return (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY));
}

void DrawHudText(IDirect3DDevice9* pDevice) {
    HDC hdc = nullptr;
    IDirect3DSurface9* backBuffer = nullptr;
    if (FAILED(pDevice->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer)) || !backBuffer) {
        return;
    }

    if (SUCCEEDED(backBuffer->GetDC(&hdc)) && hdc) {
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, g_tvOn ? RGB(0, 255, 120) : RGB(255, 90, 90));

        const char* status = g_tvOn ? "CJTV: ON [TXD READY]" : "CJTV: OFF [Press 0]";
        TextOutA(hdc, 24, 24, status, (int)lstrlenA(status));

        backBuffer->ReleaseDC(hdc);
    }
    backBuffer->Release();
}

HRESULT WINAPI Hooked_EndScene(IDirect3DDevice9* pDevice) {
    __try {
        if (pDevice) {
            DrawHudText(pDevice);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        // Keep game alive if backbuffer DC is unavailable on a frame
    }
    return g_origEndScene(pDevice);
}

bool InstallEndSceneHook() {
    HMODULE hD3D = GetModuleHandleA("d3d9.dll");
    if (!hD3D) hD3D = LoadLibraryA("d3d9.dll");
    if (!hD3D) return false;

    typedef IDirect3D9*(WINAPI* Direct3DCreate9_t)(UINT);
    auto pCreate = reinterpret_cast<Direct3DCreate9_t>(GetProcAddress(hD3D, "Direct3DCreate9"));
    if (!pCreate) return false;

    IDirect3D9* pD3D = pCreate(D3D_SDK_VERSION);
    if (!pD3D) return false;

    HWND hDummy = CreateWindowExA(
        0, "STATIC", "dummy", WS_POPUP, 0, 0, 1, 1,
        nullptr, nullptr, GetModuleHandleA(nullptr), nullptr
    );
    if (!hDummy) {
        pD3D->Release();
        return false;
    }

    D3DPRESENT_PARAMETERS d3dpp = {};
    d3dpp.Windowed = TRUE;
    d3dpp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    d3dpp.hDeviceWindow = hDummy;

    IDirect3DDevice9* pDummyDev = nullptr;
    HRESULT hr = pD3D->CreateDevice(
        D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hDummy,
        D3DCREATE_SOFTWARE_VERTEXPROCESSING, &d3dpp, &pDummyDev
    );

    if (FAILED(hr) || !pDummyDev) {
        DestroyWindow(hDummy);
        pD3D->Release();
        return false;
    }

    void** vtable = *reinterpret_cast<void***>(pDummyDev);
    void* targetEndScene = vtable[42];

    pDummyDev->Release();
    DestroyWindow(hDummy);
    pD3D->Release();

    // Find GTA SA's live device vtable pointer via common static scan or patch dummy slot fallback
    // Note: in DX9 games, patching vtable[42] on the game's device pointer is safest;
    // here we log readiness first before detours.
    WriteLog("EndScene target located");
    (void)targetEndScene;
    return false;
}

DWORD WINAPI MainThread(LPVOID lpParam) {
    Sleep(1500);
    WriteLog("CJTV.asi LOADED (HUD test)");
    WriteLog(HasTxdFile() ? "FOUND: CJTV_assets\\CJ_TV_SCREEN.txd" : "MISSING: CJTV_assets\\CJ_TV_SCREEN.txd");

    g_hooked = InstallEndSceneHook();
    WriteLog(g_hooked ? "HUD HOOK: ACTIVE" : "HUD HOOK: NEEDS LIVE DEVICE PTR");
    Beep(750, 200);

    while (true) {
        if (GetAsyncKeyState(0x30) & 0x8000) {
            g_tvOn = !g_tvOn;
            WriteLog(g_tvOn ? "TV: ON" : "TV: OFF");
            Beep(g_tvOn ? 1100 : 600, 140);
            Sleep(300);
        }
        Sleep(50);
    }
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID lpReserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        CreateThread(nullptr, 0, MainThread, hModule, 0, nullptr);
    }
    return TRUE;
}
