#include <windows.h>
#include <cstdio>

static bool g_tvOn = false;

void WriteLog(const char* msg) {
    FILE* f = fopen("cjtv_test.txt", "a");
    if (f) {
        fprintf(f, "%s\n", msg);
        fclose(f);
    }
}

bool HasTxdFile() {
    DWORD attr = GetFileAttributesA("CJTV_assets\\CJ_TV_SCREEN.txd");
    return (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY));
}

DWORD WINAPI MainThread(LPVOID lpParam) {
    WriteLog("CJTV.asi LOADED");
    if (HasTxdFile()) {
        WriteLog("FOUND: CJTV_assets\\CJ_TV_SCREEN.txd");
    } else {
        WriteLog("MISSING: CJTV_assets\\CJ_TV_SCREEN.txd");
    }
    Beep(750, 200);

    while (true) {
        if (GetAsyncKeyState(0x30) & 0x8000) {
            g_tvOn = !g_tvOn;
            if (g_tvOn) {
                WriteLog(HasTxdFile() ? "TV: ON (TXD ready for swap)" : "TV: ON (TXD missing!)");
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
