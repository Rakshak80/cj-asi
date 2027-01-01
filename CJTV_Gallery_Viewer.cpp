#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>
#include <d3dx9.h>
#include <vector>
#include <string>
#include <algorithm>

// GTA SA memory addresses (1.0 US conventions; verify before release)
constexpr DWORD ADDR_PLAYER_PED      = 0x00B6F5F0;
constexpr DWORD ADDR_ACTIVE_INTERIOR = 0x00A4AD2C;
constexpr DWORD ADDR_GAME_PAUSED     = 0x00BA6748;

// CJ's House (Johnson House) interior ID is typically 1
constexpr int CJ_HOUSE_INTERIOR_ID = 1;

struct GalleryItem {
    std::wstring path;
    IDirect3DTexture9* tex = nullptr;
};

static bool g_overlayEnabled = false;
static bool g_showingBlackScreen = true;
static int g_currentIndex = 0;

static std::wstring g_galleryDir = L"CJTV_Gallery\\";
static std::wstring g_blackScreenPath = L"CJTV_Gallery\\black_screen.png";
static IDirect3DTexture9* g_blackTex = nullptr;
static std::vector<GalleryItem> g_items;

static bool IsPlayerInCJsHouse() {
    DWORD ped = *(DWORD*)ADDR_PLAYER_PED;
    if (!ped) return false;
    int interior = *(int*)ADDR_ACTIVE_INTERIOR;
    return (interior == CJ_HOUSE_INTERIOR_ID);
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
}

static void LoadGallery(IDirect3DDevice9* dev) {
    ReleaseGalleryTextures();
    g_items.clear();
    g_currentIndex = 0;
    g_showingBlackScreen = true;

    D3DXCreateTextureFromFileW(dev, g_blackScreenPath.c_str(), &g_blackTex);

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
            if (SUCCEEDED(D3DXCreateTextureFromFileW(dev, item.path.c_str(), &item.tex))) {
                g_items.push_back(item);
            }
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }

    std::sort(g_items.begin(), g_items.end(), [](const GalleryItem& a, const GalleryItem& b) {
        return a.path < b.path;
    });
}

static void HandleHotkeys(IDirect3DDevice9* dev) {
    static bool prev0 = false, prev9 = false, prev8 = false;
    static DWORD lastTick = 0;
    DWORD now = GetTickCount();

    bool cur0 = (GetAsyncKeyState('0') & 0x8000) != 0;
    bool cur9 = (GetAsyncKeyState('9') & 0x8000) != 0;
    bool cur8 = (GetAsyncKeyState('8') & 0x8000) != 0;

    if (now - lastTick > 180) {
        if (cur0 && !prev0) {
            lastTick = now;
            g_overlayEnabled = !g_overlayEnabled;
            if (g_overlayEnabled) {
                if (!g_blackTex && g_items.empty()) LoadGallery(dev);
                g_showingBlackScreen = true;
                g_currentIndex = 0;
            }
        }
        else if (cur9 && !prev9 && g_overlayEnabled && !g_items.empty()) {
            lastTick = now;
            if (g_showingBlackScreen) {
                g_showingBlackScreen = false;
                g_currentIndex = 0;
            } else {
                g_currentIndex = (g_currentIndex + 1) % (int)g_items.size();
            }
        }
        else if (cur8 && !prev8 && g_overlayEnabled && !g_items.empty()) {
            lastTick = now;
            if (!g_showingBlackScreen) {
                g_currentIndex = (g_currentIndex - 1 + (int)g_items.size()) % (int)g_items.size();
            }
        }
    }

    prev0 = cur0;
    prev9 = cur9;
    prev8 = cur8;
}

static void RenderGalleryOverlay(IDirect3DDevice9* dev) {
    if (!IsPlayerInCJsHouse()) {
        g_overlayEnabled = false; // bahar nikalte hi band
        return;
    }

    if (*(BYTE*)ADDR_GAME_PAUSED) return;

    HandleHotkeys(dev);
    if (!g_overlayEnabled) return;

    IDirect3DTexture9* activeTex = nullptr;
    if (g_showingBlackScreen || g_items.empty()) {
        activeTex = g_blackTex;
    } else {
        activeTex = g_items[g_currentIndex].tex;
    }
    if (!activeTex) return;

    D3DVIEWPORT9 vp{};
    dev->GetViewport(&vp);

    // Corner placement (ya full-TV quad me apne UV/rect ke hisaab se adjust karo)
    float w = vp.Width * 0.28f;
    float h = vp.Height * 0.28f;
    float x = vp.Width - w - 24.0f;
    float y = 24.0f;

    struct Vertex { float x, y, z, rhw; float u, v; };
    Vertex quad[4] = {
        { x,     y,     0.0f, 1.0f, 0.0f, 0.0f },
        { x + w, y,     0.0f, 1.0f, 1.0f, 0.0f },
        { x,     y + h, 0.0f, 1.0f, 0.0f, 1.0f },
        { x + w, y + h, 0.0f, 1.0f, 1.0f, 1.0f },
    };

    IDirect3DBaseTexture9* prevTex = nullptr;
    DWORD prevFVF = 0;
    dev->GetTexture(0, &prevTex);
    dev->GetFVF(&prevFVF);

    dev->SetTexture(0, activeTex);
    dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(Vertex));

    dev->SetTexture(0, prevTex);
    if (prevTex) prevTex->Release();
    dev->SetFVF(prevFVF);
}
