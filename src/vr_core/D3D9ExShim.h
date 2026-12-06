#pragma once
// src/vr_core/D3D9ExShim.h
// Transparent D3DPOOL_MANAGED emulation on IDirect3DDevice9Ex so legacy D3D9 engines (UE3)
// run natively on D3D9Ex and unlock zero-copy WDDM shared textures with D3D11 / OpenXR.
//
// Design:
//   Every resource returned to the game is a genuine d3d9.dll D3DPOOL_DEFAULT COM object
//   (never a foreign wrapper pointer), paired internally with a D3DPOOL_SYSTEMMEM shadow
//   for Lock/Unlock + dirty-region UpdateTexture synchronization. Lifetime cleanup is driven
//   automatically by d3d9.dll via SetPrivateData(..., D3DSPD_IUNKNOWN) when the real resource
//   is destroyed.

#include <windows.h>
#include <d3d9.h>
#include <cstdint>

namespace vr::d3d9ex {

// Installs D3DPOOL_MANAGED emulation detours on an IDirect3DDevice9Ex instance.
// Safe to call multiple times; hooks are installed once per vtable function address.
void InstallManagedPoolShim(IDirect3DDevice9Ex* devEx);

// Populates D3DDISPLAYMODEEX when Windowed == FALSE and returns &storage; returns nullptr when Windowed == TRUE.
D3DDISPLAYMODEEX* BuildFullscreenDisplayMode(const D3DPRESENT_PARAMETERS* pp, D3DDISPLAYMODEEX& storage);

struct ShimStats {
    uint64_t managedTexturesCreated       = 0;
    uint64_t managedCubeTexturesCreated   = 0;
    uint64_t managedVolumeTexturesCreated = 0;
    uint64_t managedVertexBuffersCreated  = 0;
    uint64_t managedIndexBuffersCreated   = 0;
    uint64_t textureUploads               = 0;
    uint64_t textureUploadFailures        = 0;
};

ShimStats GetStats();

} // namespace vr::d3d9ex
