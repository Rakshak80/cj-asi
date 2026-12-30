#include <windows.h>
#include <cstdio>

void WriteLog(const char* msg) {
    FILE* f = fopen("cjtv_test.txt", "a");
    if (f) {
        fprintf(f, "%s\n", msg);
        fclose(f);
    }
}

DWORD WINAPI MainThread(LPVOID lpParam) {
    WriteLog("CJTV.asi LOADED!");
    Beep(750, 200); // Halka sa beep aayega load hone par

    while (true) {
        if (GetAsyncKeyState(0x30) & 0x8000) { // '0' key press
            WriteLog("Key 0 pressed!");
            Beep(1000, 150);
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
