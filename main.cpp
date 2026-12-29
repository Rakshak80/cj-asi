#include <windows.h>

DWORD WINAPI MainThread(LPVOID lpParam) {
    while (true) {
        if (GetAsyncKeyState(0x30) & 1) { // '0' key press
            MessageBoxA(nullptr, "CJTV.asi successfully loaded!", "CJTV Test", MB_OK);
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
