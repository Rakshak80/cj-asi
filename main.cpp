#include <windows.h>
#include <d3d9.h>
#include <cstdio>

static bool g_tvOn = false;
static bool g_hooked = false;
static IDirect3DDevice9* g_liveDev = nullptr;

typedef HRESULT(WINAPI* EndScene_t)(IDirect3DDevice9* pDevice);
static EndScene_t g_origEndScene = nullptr;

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
    }
    return g_origEndScene ? g_origEndScene(pDevice) : D3D_OK;
}

bool TryHookLiveDevice() {
    // Common GTA SA 1.0 US D3D9 device pointer
    IDirect3DDevice9** ppDev = reinterpret_cast<IDirect3DDevice9**>(0xC97C28);

    __try {
        if (!ppDev || !*ppDev) {
            WriteLog("LIVE PTR: NULL at 0xC97C28");
            return false;
        }

        IDirect3DDevice9* pDev = *ppDev;
        void** vtable = *reinterpret_cast<void***>(pDev);
        if (!vtable || !vtable[42]) {
            WriteLog("LIVE PTR: Invalid vtable");
            return false;
        }

        g_liveDev = pDev;
        g_origEndScene = reinterpret_cast<EndScene_t>(vtable[42]);

        DWORD oldProtect = 0;
        if (VirtualProtect(&vtable[42], sizeof(void*), PAGE_READWRITE, &oldProtect)) {
            vtable[42] = reinterpret_cast<void*>(&Hooked_EndScene);
            VirtualProtect(&vtable[42], sizeof(void*), oldProtect, &oldProtect);
            WriteLog("HUD HOOK: VTABLE[42] ATTACHED");
            return true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        WriteLog("LIVE PTR: Exception while reading 0xC97C28");
    }
    return false;
}

DWORD WINAPI MainThread(LPVOID lpParam) {
    Sleep(3000);
    WriteLog("CJTV.asi LOADED (Live PTR test)");
    WriteLog(HasTxdFile() ? "FOUND: CJTV_assets\\CJ_TV_SCREEN.txd" : "MISSING: CJTV_assets\\CJ_TV_SCREEN.txd");

    for (int i = 0; i < 10 && !g_hooked; ++i) {
        g_hooked = TryHookLiveDevice();
        if (!g_hooked) Sleep(1000);
    }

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
