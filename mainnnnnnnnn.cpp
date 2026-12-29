#include "plugin.h"
#include "CTxdStore.h"
#include <d3d9.h>
#include <opencv2/opencv.hpp>
#include <windows.h>

using namespace plugin;

namespace {
    constexpr int TEX_W = 256;
    constexpr int TEX_H = 256;
    constexpr int CJ_HOUSE_INT = 1;

    cv::VideoCapture g_cap;
    RwTexture* g_tvTex = nullptr;
    RwRaster* g_origRaster = nullptr;
    RwRaster* g_videoRaster = nullptr;
    IDirect3DTexture9* g_d3dTex = nullptr;

    bool g_isPlaying = false;
    bool g_prevZero = false;

    int GetCurrentInterior() {
        return *reinterpret_cast<int*>(0x00B72914); // GTA SA active interior ID
    }

    RwTexture* FindTVScreenTexture() {
        for (int slot = 0; slot < CTxdStore::ms_maxTxdSlots; ++slot) {
            auto* slotPtr = CTxdStore::GetSlot(slot);
            if (!slotPtr || !slotPtr->m_pTexDic) continue;

            RwTexture* tex = RwTexDictionaryFindNamedTexture(slotPtr->m_pTexDic, "CJ_TV_SCREEN");
            if (tex) return tex;
        }
        return nullptr;
    }

    bool CreateVideoTexture() {
        auto* dev = reinterpret_cast<IDirect3DDevice9*>(RwD3D9GetCurrentD3DDevice());
        if (!dev) return false;

        if (FAILED(dev->CreateTexture(
            TEX_W, TEX_H, 1,
            D3DUSAGE_DYNAMIC,
            D3DFMT_A8R8G8B8,
            D3DPOOL_DEFAULT,
            &g_d3dTex,
            nullptr))) {
            return false;
        }

        g_videoRaster = RwRasterCreate(TEX_W, TEX_H, 32, rwRASTERTYPECAMERATEXTURE | rwRASTERFORMAT8888);
        if (!g_videoRaster) {
            g_d3dTex->Release();
            g_d3dTex = nullptr;
            return false;
        }

        // Note: D3D9 device reset/alt-tab ke waqt D3DPOOL_DEFAULT texture recreate karna padta hai
        *reinterpret_cast<IDirect3DTexture9**>(reinterpret_cast<char*>(g_videoRaster) + 0x18) = g_d3dTex;
        return true;
    }

    void ReleaseVideoResources() {
        if (g_d3dTex) {
            g_d3dTex->Release();
            g_d3dTex = nullptr;
        }
        if (g_videoRaster) {
            RwRasterDestroy(g_videoRaster);
            g_videoRaster = nullptr;
        }
    }

    void StartPlayback() {
        g_tvTex = FindTVScreenTexture(); // Har baar fresh lookup taaki interior reload par stale pointer na rahe
        if (!g_tvTex || !g_tvTex->raster) return;

        if (!g_origRaster) g_origRaster = g_tvTex->raster;
        if (!g_d3dTex && !CreateVideoTexture()) return;

        if (!g_cap.isOpened()) {
            if (!g_cap.open("cjlife.mp4")) return;
        }

        g_tvTex->raster = g_videoRaster;
        g_isPlaying = true;
    }

    void StopPlayback() {
        g_isPlaying = false;
        if (g_tvTex && g_origRaster) {
            g_tvTex->raster = g_origRaster;
        }
        if (g_cap.isOpened()) {
            g_cap.release();
        }
    }

    void UpdateFrame() {
        if (!g_isPlaying || !g_d3dTex || !g_cap.isOpened()) return;

        cv::Mat frame;
        if (!g_cap.read(frame)) {
            g_cap.set(cv::CAP_PROP_POS_FRAMES, 0);
            if (!g_cap.read(frame)) return;
        }
        if (frame.empty()) return;

        cv::Mat resized, bgra;
        cv::resize(frame, resized, cv::Size(TEX_W, TEX_H));
        cv::cvtColor(resized, bgra, cv::COLOR_BGR2BGRA);

        D3DLOCKED_RECT rect{};
        if (SUCCEEDED(g_d3dTex->LockRect(0, &rect, nullptr, D3DLOCKED_DEFAULT))) {
            for (int y = 0; y < TEX_H; ++y) {
                memcpy(static_cast<uint8_t*>(rect.pBits) + y * rect.Pitch, bgra.ptr(y), TEX_W * 4);
            }
            g_d3dTex->UnlockRect(0);
        }
    }
}

class CJTVMod {
public:
    CJTVMod() {
        Events::drawingEvent += [] {
            bool zeroDown = (GetAsyncKeyState(0x30) & 0x8000) != 0;
            if (zeroDown && !g_prevZero && GetCurrentInterior() == CJ_HOUSE_INT) {
                if (!g_isPlaying) StartPlayback();
                else StopPlayback();
            }
            g_prevZero = zeroDown;

            if (g_isPlaying) {
                UpdateFrame();
            }
        };

        Events::d3dLostEvent += [] {
            StopPlayback();
            ReleaseVideoResources();
            g_origRaster = nullptr;
            g_tvTex = nullptr;
        };
    }
} g_cjtvMod;
