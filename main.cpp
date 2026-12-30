#include <windows.h>
#include <d3d9.h>
#include <cstdio>

static bool g_tvOn = false;
static bool g_hudHooked = false;
static bool g_dipHooked = false;
static bool g_loggedEndSceneHit = false;
static bool g_wantDumpTextures = false;
static bool g_captureNextTex = false;

static unsigned long long g_endSceneCalls = 0;
static unsigned long long g_dipCalls = 0;
static unsigned long long g_swappedDraws = 0;

static IDirect3DDevice9* g_liveDev = nullptr;
static IDirect3DTexture9* g_testTex = nullptr;
static IDirect3DTexture9* g_lastSeenTex = nullptr;
static IDirect3DTexture9* g_targetTex = nullptr;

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

void WriteLog(const char* file, const char* msg) {
    FILE* f = nullptr;
    if (fopen_s(&f, file, "a") == 0 && f) {
        fprintf(f, "%s\n", msg);
        fclose(f);
    }
}

bool HasTxdFile() {
    DWORD attr = GetFileAttributesA("CJTV_assets\\CJ_TV_SCREEN.txd");
    return (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY));
}

void EnsureTestTexture(IDirect3DDevice9* pDevice) {
    if (g_testTex || !pDevice) return;

    const UINT W = 256;
    const UINT H = 256;
    if (FAILED(pDevice->CreateTexture(W, H, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &g_testTex, nullptr)) || !g_testTex) {
        return;
    }

    D3DLOCKED_RECT lr = {};
    if (SUCCEEDED(g_testTex->LockRect(0, &lr, nullptr, 0)) && lr.pBits) {
        const DWORD bars[8] = {
            0xFFFFFFFF, 0xFFFFFF00, 0xFF00FFFF, 0xFF00FF00,
            0xFFFF00FF, 0xFFFF0000, 0xFF0000FF, 0xFF101010
        };
        for (UINT y = 0; y < H; ++y) {
            DWORD* row = reinterpret_cast<DWORD*>(static_cast<BYTE*>(lr.pBits) + y * lr.Pitch);
            for (UINT x = 0; x < W; ++x) {
                UINT barIdx = (x * 8) / W;
                row[x] = bars[barIdx];
            }
        }
        g_testTex->UnlockRect(0);
        WriteLog("cjtv_test.txt", "TEST TEX: 256x256 color bars created");
    }
}

void DrawStatusIndicator(IDirect3DDevice9* pDevice) {
    DWORD col = !g_tvOn
        ? D3DCOLOR_ARGB(240, 220, 60, 60)                               // Red: TV OFF
        : (g_targetTex ? D3DCOLOR_ARGB(240, 0, 220, 110)                 // Green: TV ON + Target Locked
                       : D3DCOLOR_ARGB(240, 255, 165, 0));               // Orange: TV ON + Unlocked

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
            WriteLog("cjtv_test.txt", "ENDSCENE HIT: Frame hook active");
        }
        if (pDevice) {
            EnsureTestTexture(pDevice);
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

        IDirect3DBaseTexture9* curBase = nullptr;
        if (pDevice && SUCCEEDED(pDevice->GetTexture(0, &curBase)) && curBase) {
            if (curBase->GetType() == D3DRTYPE_TEXTURE) {
                IDirect3DTexture9* curTex = static_cast<IDirect3DTexture9*>(curBase);
                D3DSURFACE_DESC desc = {};
                if (SUCCEEDED(curTex->GetLevelDesc(0, &desc))) {
                    if (desc.Width >= 64 && desc.Height >= 64 && curTex != g_testTex) {
                        g_lastSeenTex = curTex;
                    }

                    if (g_wantDumpTextures && desc.Width >= 64 && desc.Height >= 64) {
                        char line[180];
                        snprintf(
                            line,
                            sizeof(line),
                            "TEX ptr=%p %ux%u fmt=%d prim=%u",
                            curTex,
                            desc.Width,
                            desc.Height,
                            (int)desc.Format,
                            primCount
                        );
                        WriteLog("cjtv_textures.txt", line);
                    }

                    if (g_captureNextTex && desc.Width >= 64 && desc.Height >= 64 && curTex != g_testTex) {
                        g_targetTex = curTex;
                        g_captureNextTex = false;
                        char logBuf[180];
                        snprintf(logBuf, sizeof(logBuf), "LOCKED TARGET TEX=%p (%ux%u)", g_targetTex, desc.Width, desc.Height);
                        WriteLog("cjtv_test.txt", logBuf);
                    }

                    if (g_tvOn && g_targetTex && g_testTex && curTex == g_targetTex) {
                        pDevice->SetTexture(0, g_testTex);
                        g_swappedDraws++;
                    }
                }
            }
            curBase->Release();
        }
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
            WriteLog("cjtv_test.txt", "LIVE PTR: NULL at 0xC97C28");
            return false;
        }

        IDirect3DDevice9* pDev = *ppDev;
        void** vtable = *reinterpret_cast<void***>(pDev);
        if (!vtable) {
            WriteLog("cjtv_test.txt", "LIVE PTR: Invalid vtable");
            return false;
        }

        g_liveDev = pDev;

        void* origES = nullptr;
        void* origDIP = nullptr;

        g_hudHooked = HookVtableSlot(vtable, 42, &Hooked_EndScene, &origES);
        g_dipHooked = HookVtableSlot(vtable, 82, &Hooked_DIP, &origDIP);

        g_origEndScene = reinterpret_cast<EndScene_t>(origES);
        g_origDIP = reinterpret_cast<DrawIndexedPrimitive_t>(origDIP);

        if (g_hudHooked) WriteLog("cjtv_test.txt", "HUD HOOK: VTABLE[42] ATTACHED");
        if (g_dipHooked) WriteLog("cjtv_test.txt", "DIP HOOK: VTABLE[82] ATTACHED");

        return g_hudHooked;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        WriteLog("cjtv_test.txt", "LIVE PTR: Exception while hooking device");
    }
    return false;
}

DWORD WINAPI MainThread(LPVOID lpParam) {
    Sleep(3000);
    WriteLog("cjtv_test.txt", "CJTV.asi LOADED (Single-texture lock swap)");
    WriteLog("cjtv_test.txt", HasTxdFile() ? "FOUND: CJTV_assets\\CJ_TV_SCREEN.txd" : "MISSING: CJTV_assets\\CJ_TV_SCREEN.txd");

    bool hooked = false;
    for (int i = 0; i < 10 && !hooked; ++i) {
        hooked = TryHookLiveDevice();
        if (!hooked) Sleep(1000);
    }

    Beep(750, 200);

    while (true) {
        if (GetAsyncKeyState(0x30) & 0x8000) { // 0
            g_tvOn = !g_tvOn;
            char buf[180];
            snprintf(buf, sizeof(buf), "TV: %s | Target=%p | SwappedDraws=%llu",
                g_tvOn ? "ON" : "OFF", g_targetTex, g_swappedDraws);
            WriteLog("cjtv_test.txt", buf);
            Beep(g_tvOn ? 1100 : 600, 140);
            Sleep(300);
        }
        if (GetAsyncKeyState(0x37) & 0x8000) { // 7
            if (g_targetTex) {
                g_targetTex = nullptr;
                WriteLog("cjtv_test.txt", "TARGET UNLOCKED");
                Beep(700, 120);
            } else {
                g_captureNextTex = true;
                WriteLog("cjtv_test.txt", "CAPTURING next texture...");
                Beep(1200, 120);
            }
            Sleep(300);
        }
        if (GetAsyncKeyState(0x36) & 0x8000) { // 6
            g_targetTex = nullptr;
            g_captureNextTex = false;
            WriteLog("cjtv_test.txt", "TARGET CLEARED");
            Beep(500, 120);
            Sleep(300);
        }
        if (GetAsyncKeyState(0x39) & 0x8000) { // 9
            g_wantDumpTextures = true;
            WriteLog("cjtv_test.txt", "DUMPING textures for 1 frame...");
            Beep(1300, 120);
            Sleep(120);
            g_wantDumpTextures = false;
            Sleep(250);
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
