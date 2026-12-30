#include <windows.h>
#include <d3d9.h>
#include <cstdio>

static bool g_tvOn = false;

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

void CheckD3D9() {
    HMODULE hD3D = GetModuleHandleA("d3d9.dll");
    if (!hD3D) {
        hD3D = LoadLibraryA("d3d9.dll");
    }

    if (!hD3D) {
        WriteLog("D3D9: NOT FOUND");
        return;
    }

    typedef IDirect3D9* (WINAPI* Direct3DCreate9_t)(UINT);
    auto pCreate = reinterpret_cast<Direct3DCreate9_t>(GetProcAddress(hD3D, "Direct3DCreate9"));
    if (!pCreate) {
        WriteLog("D3D9: DLL loaded, Direct3DCreate9 missing");
        return;
    }

    IDirect3D9* d3d = pCreate(D3D_SDK_VERSION);
    if (d3d) {
        WriteLog("D3D9: READY (Direct3DCreate9 OK)");
        d3d->Release();
    } else {
        WriteLog("D3D9: Create failed");
    }
}

DWORD WINAPI MainThread(LPVOID lpParam) {
    Sleep(1500);
    WriteLog("CJTV.asi LOADED (D3D9 check)");
    WriteLog(HasTxdFile() ? "FOUND: CJTV_assets\\CJ_TV_SCREEN.txd" : "MISSING: CJTV_assets\\CJ_TV_SCREEN.txd");
    CheckD3D9();
    Beep(750, 200);

    while (true) {
        if (GetAsyncKeyState(0x30) & 0x8000) {
            g_tvOn = !g_tvOn;
            if (g_tvOn) {
                WriteLog(HasTxdFile() ? "TV: ON (D3D9 ready)" : "TV: ON (TXD missing!)");
                Beep(1100, 140);
            } else {
                WriteLog("TV: OFF");
                Beep(600, 140);
            }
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
