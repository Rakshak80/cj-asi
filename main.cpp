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
                    if (g_wantDumpTextures && (desc.Width >= 128 && desc.Height >= 128)) {
                        char line[160];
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

                    // Controlled candidate test: only swap 256x256 or 512x256 when both 0 and 8 are active
                    if (g_tvOn && g_swapArmed && g_testTex &&
                        ((desc.Width == 256 && desc.Height == 256) || (desc.Width == 512 && desc.Height == 256))) {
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
