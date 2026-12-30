#include <windows.h>
#include <d3d9.h>
#include <cstdio>

static bool g_tvOn = false;
static bool g_hudHooked = false;
static bool g_dipHooked = false;
static bool g_loggedEndSceneHit = false;

static unsigned long long g_endSceneCalls = 0;
static unsigned long long g_dipCalls = 0;

static IDirect3DDevice9* g_liveDev = nullptr;

typedef HRESULT(WINAPI* EndScene_t)(IDirect3DDevice9* pDevice);
typedef HRESULT(WINAPI* DrawIndexedPrimitive_t)(
    IDirect3DDevice9* pDevice,
    D3DPRIMITIVETYPE Type,
    INT BaseVertexIndex,
    UINT MinVertexIndex,
    UINT NumVertices,
    UINT startIndex,
    UINT primCount
);

static EndScene_t g_origEndScene = nullptr;
static DrawIndexedPrimitive_t g_origDIP = nullptr;

struct HudVertex {
    float x, y, z, rhw;
    DWORD color;
};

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

void DrawStatusIndicator(IDirect3DDevice9* pDevice) {
    // Top-left corner indicator bar (works even when GetDC fails in fullscreen/flip)
    DWORD col = g_tvOn ? D3DCOLOR_ARGB(230, 0, 220, 110) : D3DCOLOR_ARGB(230, 220, 60, 60);

    HudVertex quad[4] = {
        { 20.0f, 20.0f, 0.0f, 1.0f, col },
        { 140.0f, 20.0f, 0.0f, 1.0f, col },
        { 20.0f, 42.0f, 0.0f, 1.0f, col },
        { 140.0f, 42.0f, 0.0f, 1.0f, col },
    };

    DWORD oldFVF = 0;
    IDirect3DVertexDeclaration9* oldDecl = nullptr;
    IDirect3DBaseTexture9* oldTex0 = nullptr;

    pDevice->GetVertexDeclaration(&oldDecl);
    pDevice->GetFVF(&oldFVF);
    pDevice->GetTexture(0, &oldTex0);

    pDevice->SetVertexDeclaration(nullptr);
    pDevice->SetTexture(0, nullptr);
    pDevice->SetRenderState(D3DRS_LIGHTING, FALSE);
    pDevice->SetRenderState(D3DRS_ZENABLE, FALSE);
    pDevice->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    pDevice->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    pDevice->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    pDevice->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);

    pDevice->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(HudVertex));

    pDevice->SetTexture(0, oldTex0);
    if (oldTex0) oldTex0->Release();

    if (oldDecl) {
        pDevice->SetVertexDeclaration(oldDecl);
        oldDecl->Release();
    } else {
        pDevice->SetFVF(oldFVF);
    }
}

HRESULT WINAPI Hooked_EndScene(IDirect3DDevice9* pDevice) {
    __try {
        g_endSceneCalls++;
        if (!g_loggedEndSceneHit) {
            g_loggedEndSceneHit = true;
            WriteLog("ENDSCENE HIT: Frame hook active");
        }
        if (pDevice) {
            DrawStatusIndicator(pDevice);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return g_origEndScene ? g_origEndScene(pDevice) : D3D_OK;
}

HRESULT WINAPI Hooked_DIP(
    IDirect3DDevice9* pDevice,
    D3DPRIMITIVETYPE Type,
    INT BaseVertexIndex,
    UINT MinVertexIndex,
    UINT NumVertices,
    UINT startIndex,
    UINT primCount
) {
    __try {
        g_dipCalls++;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return g_origDIP
        ? g_origDIP(pDevice, Type, BaseVertexIndex, MinVertexIndex, NumVertices, startIndex, primCount)
        : D3D_OK;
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
        void* origDIP = nullptr;

        g_hudHooked = HookVtableSlot(vtable, 42, &Hooked_EndScene, &origES);
        g_dipHooked = HookVtableSlot(vtable, 82, &Hooked_DIP, &origDIP);

        g_origEndScene = reinterpret_cast<EndScene_t>(origES);
        g_origDIP = reinterpret_cast<DrawIndexedPrimitive_t>(origDIP);

        if (g_hudHooked) WriteLog("HUD HOOK: VTABLE[42] ATTACHED");
        if (g_dipHooked) WriteLog("DIP HOOK: VTABLE[82] ATTACHED");

        return g_hudHooked;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        WriteLog("LIVE PTR: Exception while hooking device");
    }
    return false;
}

DWORD WINAPI MainThread(LPVOID lpParam) {
    Sleep(3000);
    WriteLog("CJTV.asi LOADED (Quad HUD + DIP probe)");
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
            char logBuf[220];
            snprintf(
                logBuf,
                sizeof(logBuf),
                "TV: %s (Frames=%llu, DIP=%llu)",
                g_tvOn ? "ON" : "OFF",
                g_endSceneCalls,
                g_dipCalls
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
