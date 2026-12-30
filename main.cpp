#include <windows.h>
#include <d3d9.h>
#include <cstdio>

static bool g_tvOn = false;
static bool g_hudHooked = false;
static bool g_texHooked = false;
static bool g_loggedEndSceneHit = false;
static bool g_loggedGetDcFail = false;

static unsigned long long g_endSceneCalls = 0;
static unsigned long long g_setTextureAllCalls = 0;
static unsigned long long g_setTextureNonNullCalls = 0;
static unsigned long long g_stage0NonNullCalls = 0;

static IDirect3DDevice9* g_liveDev = nullptr;

typedef HRESULT(WINAPI* EndScene_t)(IDirect3DDevice9* pDevice);
typedef HRESULT(WINAPI* SetTexture_t)(IDirect3DDevice9* pDevice, DWORD Stage, IDirect3DBaseTexture9* pTexture);

static EndScene_t g_origEndScene = nullptr;
static SetTexture_t g_origSetTexture = nullptr;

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

        char buf[200];
        snprintf(
            buf,
            sizeof(buf),
            "CJTV: %s | TexAll: %llu | S0: %llu",
            g_tvOn ? "ON" : "OFF",
            g_setTextureNonNullCalls,
            g_stage0NonNullCalls
        );
        TextOutA(hdc, 24, 24, buf, (int)lstrlenA(buf));

        backBuffer->ReleaseDC(hdc);
    } else if (!g_loggedGetDcFail) {
        g_loggedGetDcFail = true;
        WriteLog("HUD WARN: GetDC failed on backBuffer (fullscreen/flip mode)");
    }
    backBuffer->Release();
}

HRESULT WINAPI Hooked_EndScene(IDirect3DDevice9* pDevice) {
    __try {
        g_endSceneCalls++;
        if (!g_loggedEndSceneHit) {
            g_loggedEndSceneHit = true;
            WriteLog("ENDSCENE HIT: Frame hook active");
        }
        if (pDevice) {
            DrawHudText(pDevice);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return g_origEndScene ? g_origEndScene(pDevice) : D3D_OK;
}

HRESULT WINAPI Hooked_SetTexture(IDirect3DDevice9* pDevice, DWORD Stage, IDirect3DBaseTexture9* pTexture) {
    __try {
        g_setTextureAllCalls++;
        if (pTexture) {
            g_setTextureNonNullCalls++;
            if (Stage == 0) {
                g_stage0NonNullCalls++;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return g_origSetTexture ? g_origSetTexture(pDevice, Stage, pTexture) : D3D_OK;
}

bool HookVtableSlot(void** vtable, int index, void* hookFunc, void** origOut) {
    if (!vtable || !vtable[index]) return false;
    *origOut = vtable[index];

    DWORD oldProtect = 0;
    if (!VirtualProtect(&vtable[index], sizeof(void*), PAGE_READWRITE, &oldProtect)) {
        return false;
    }
    vtable[index] = hookFunc;
    VirtualProtect(&vtable[index], sizeof(void*), oldProtect, &oldProtect);
    return true;
}

bool TryHookLiveDevice() {
    IDirect3DDevice9** ppDev = reinterpret_cast<IDirect3DDevice9**>(0xC97C28);

    __try {
        if (!ppDev || !*ppDev) {
            WriteLog("LIVE PTR: NULL at 0xC97C28");
            return false;
        }

        IDirect3DDevice9* pDev = *ppDev;
        void** vtable = *reinterpret_cast<void***>(pDev);
        if (!vtable) {
            WriteLog("LIVE PTR: Invalid vtable");
            return false;
        }

        g_liveDev = pDev;

        void* origES = nullptr;
        void* origST = nullptr;

        g_hudHooked = HookVtableSlot(vtable, 42, &Hooked_EndScene, &origES);
        g_texHooked = HookVtableSlot(vtable, 65, &Hooked_SetTexture, &origST);

        g_origEndScene = reinterpret_cast<EndScene_t>(origES);
        g_origSetTexture = reinterpret_cast<SetTexture_t>(origST);

        if (g_hudHooked) WriteLog("HUD HOOK: VTABLE[42] ATTACHED");
        if (g_texHooked) WriteLog("TEX HOOK: VTABLE[65] ATTACHED");

        return g_hudHooked;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        WriteLog("LIVE PTR: Exception while hooking device");
    }
    return false;
}

DWORD WINAPI MainThread(LPVOID lpParam) {
    Sleep(3000);
    WriteLog("CJTV.asi LOADED (Texture diagnostics)");
    WriteLog(HasTxdFile() ? "FOUND: CJTV_assets\\CJ_TV_SCREEN.txd" : "MISSING: CJTV_assets\\CJ_TV_SCREEN.txd");

    bool hooked = false;
    for (int i = 0; i < 10 && !hooked; ++i) {
        hooked = TryHookLiveDevice();
        if (!hooked) Sleep(1000);
    }

    Beep(750, 200);

    while (true) {
        if (GetAsyncKeyState(0x30) & 0x8000) {
            g_tvOn = !g_tvOn;
            char logBuf[256];
            snprintf(
                logBuf,
                sizeof(logBuf),
                "TV: %s (Frames=%llu, TexAll=%llu, NonNull=%llu, Stage0=%llu)",
                g_tvOn ? "ON" : "OFF",
                g_endSceneCalls,
                g_setTextureAllCalls,
                g_setTextureNonNullCalls,
                g_stage0NonNullCalls
            );
            WriteLog(logBuf);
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
