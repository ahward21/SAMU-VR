#include "vr_core/D3D9ExShim.h"
#include "common/Log.h"

#include <MinHook.h>
#include <atomic>
#include <mutex>
#include <unordered_map>

namespace vr::d3d9ex {
namespace {

// Private-data GUIDs attached to real D3DPOOL_DEFAULT resources via D3DSPD_IUNKNOWN.
// {8A2E5C31-7F10-4D62-9A2B-1C09E4F5B001}
constexpr GUID kGuidManagedTex  = {0x8a2e5c31, 0x7f10, 0x4d62, {0x9a, 0x2b, 0x1c, 0x09, 0xe4, 0xf5, 0xb0, 0x01}};
// {8A2E5C31-7F10-4D62-9A2B-1C09E4F5B002}
constexpr GUID kGuidManagedCube = {0x8a2e5c31, 0x7f10, 0x4d62, {0x9a, 0x2b, 0x1c, 0x09, 0xe4, 0xf5, 0xb0, 0x02}};
// {8A2E5C31-7F10-4D62-9A2B-1C09E4F5B003}
constexpr GUID kGuidManagedVol  = {0x8a2e5c31, 0x7f10, 0x4d62, {0x9a, 0x2b, 0x1c, 0x09, 0xe4, 0xf5, 0xb0, 0x03}};
// {8A2E5C31-7F10-4D62-9A2B-1C09E4F5B004}
constexpr GUID kGuidManagedSurf = {0x8a2e5c31, 0x7f10, 0x4d62, {0x9a, 0x2b, 0x1c, 0x09, 0xe4, 0xf5, 0xb0, 0x04}};
// {8A2E5C31-7F10-4D62-9A2B-1C09E4F5B005}
constexpr GUID kGuidManagedVLev = {0x8a2e5c31, 0x7f10, 0x4d62, {0x9a, 0x2b, 0x1c, 0x09, 0xe4, 0xf5, 0xb0, 0x05}};

std::atomic<uint64_t> g_statTex{0};
std::atomic<uint64_t> g_statCube{0};
std::atomic<uint64_t> g_statVol{0};
std::atomic<uint64_t> g_statVB{0};
std::atomic<uint64_t> g_statIB{0};
std::atomic<uint64_t> g_statUploads{0};
std::atomic<uint64_t> g_statUploadFails{0};

// ---------------------------------------------------------------------------
// Refcounted state objects + D3DSPD_IUNKNOWN lifetime sentinels
// ---------------------------------------------------------------------------
template <typename T>
class RefPtr {
public:
    RefPtr() = default;
    explicit RefPtr(T* p, bool addRef = false) : m_ptr(p) {
        if (m_ptr && addRef) m_ptr->AddRef();
    }
    RefPtr(const RefPtr& o) : m_ptr(o.m_ptr) {
        if (m_ptr) m_ptr->AddRef();
    }
    RefPtr(RefPtr&& o) noexcept : m_ptr(o.m_ptr) { o.m_ptr = nullptr; }
    ~RefPtr() { Reset(); }
    RefPtr& operator=(const RefPtr& o) {
        if (this != &o) {
            Reset();
            m_ptr = o.m_ptr;
            if (m_ptr) m_ptr->AddRef();
        }
        return *this;
    }
    RefPtr& operator=(RefPtr&& o) noexcept {
        if (this != &o) {
            Reset();
            m_ptr = o.m_ptr;
            o.m_ptr = nullptr;
        }
        return *this;
    }
    void Reset() {
        if (m_ptr) {
            m_ptr->Release();
            m_ptr = nullptr;
        }
    }
    T* Get() const { return m_ptr; }
    T* operator->() const { return m_ptr; }
    explicit operator bool() const { return m_ptr != nullptr; }
private:
    T* m_ptr = nullptr;
};

struct ManagedTexState {
    std::atomic<long>     refCount{1};
    std::mutex            lockMutex;
    IDirect3DDevice9*     dev             = nullptr; // non-owning (lives longer than resources)
    IDirect3DTexture9*    gpuTex          = nullptr; // non-owning key
    IDirect3DTexture9*    sysTex          = nullptr; // owned shadow
    int                   activeLocks     = 0;
    bool                  dirty           = false;
    bool                  dirtyNonZeroMip = false;

    void AddRef() { refCount.fetch_add(1, std::memory_order_relaxed); }
    void Release() {
        if (refCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            if (sysTex) {
                sysTex->Release();
                sysTex = nullptr;
            }
            delete this;
        }
    }
};

struct ManagedCubeState {
    std::atomic<long>      refCount{1};
    std::mutex             lockMutex;
    IDirect3DDevice9*      dev                 = nullptr;
    IDirect3DCubeTexture9* gpuCube             = nullptr;
    IDirect3DCubeTexture9* sysCube             = nullptr;
    int                    activeLocks         = 0;
    bool                   dirty               = false;
    uint8_t                dirtyNonZeroFaceMask = 0; // bit (1 << face)

    void AddRef() { refCount.fetch_add(1, std::memory_order_relaxed); }
    void Release() {
        if (refCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            if (sysCube) {
                sysCube->Release();
                sysCube = nullptr;
            }
            delete this;
        }
    }
};

struct ManagedVolState {
    std::atomic<long>        refCount{1};
    std::mutex               lockMutex;
    IDirect3DDevice9*        dev             = nullptr;
    IDirect3DVolumeTexture9* gpuVol          = nullptr;
    IDirect3DVolumeTexture9* sysVol          = nullptr;
    int                      activeLocks     = 0;
    bool                     dirty           = false;
    bool                     dirtyNonZeroMip = false;

    void AddRef() { refCount.fetch_add(1, std::memory_order_relaxed); }
    void Release() {
        if (refCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            if (sysVol) {
                sysVol->Release();
                sysVol = nullptr;
            }
            delete this;
        }
    }
};

struct ManagedSurfState {
    std::atomic<long>         refCount{1};
    std::mutex                surfMutex;
    RefPtr<ManagedTexState>   texParent;
    RefPtr<ManagedCubeState>  cubeParent;
    D3DCUBEMAP_FACES          face          = D3DCUBEMAP_FACE_POSITIVE_X;
    UINT                      level         = 0;
    IDirect3DSurface9*        lockedSysSurf = nullptr; // held only between LockRect and UnlockRect

    void AddRef() { refCount.fetch_add(1, std::memory_order_relaxed); }
    void Release() {
        if (refCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            if (lockedSysSurf) {
                lockedSysSurf->Release();
                lockedSysSurf = nullptr;
            }
            delete this;
        }
    }
};

struct ManagedVolLevelState {
    std::atomic<long>       refCount{1};
    std::mutex              volMutex;
    RefPtr<ManagedVolState> volParent;
    UINT                    level        = 0;
    IDirect3DVolume9*       lockedSysVol = nullptr; // held only between LockBox and UnlockBox

    void AddRef() { refCount.fetch_add(1, std::memory_order_relaxed); }
    void Release() {
        if (refCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            if (lockedSysVol) {
                lockedSysVol->Release();
                lockedSysVol = nullptr;
            }
            delete this;
        }
    }
};

// Lightweight SRWLOCK-protected maps from real D3D9 COM pointer -> RefPtr<State>.
SRWLOCK g_mapLock = SRWLOCK_INIT;
std::unordered_map<IDirect3DTexture9*,       ManagedTexState*>      g_texMap;
std::unordered_map<IDirect3DCubeTexture9*,   ManagedCubeState*>     g_cubeMap;
std::unordered_map<IDirect3DVolumeTexture9*, ManagedVolState*>      g_volMap;
std::unordered_map<IDirect3DSurface9*,       ManagedSurfState*>     g_surfMap;
std::unordered_map<IDirect3DVolume9*,        ManagedVolLevelState*> g_volLevelMap;

// Generic COM IUnknown sentinel attached via SetPrivateData(guid, sentinel, sizeof(IUnknown*), D3DSPD_IUNKNOWN).
// When d3d9.dll destroys the owning D3DPOOL_DEFAULT resource, it calls sentinel->Release(),
// atomically erasing the map entry BEFORE the memory address can be reused and dropping our ref on State.
template <typename KeyT, typename StateT, std::unordered_map<KeyT*, StateT*>& MapRef>
class ResourceSentinel final : public IUnknown {
public:
    ResourceSentinel(KeyT* key, StateT* state) : m_key(key), m_state(state) {
        if (m_state) m_state->AddRef();
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown) {
            *ppv = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(m_refCount.fetch_add(1, std::memory_order_relaxed) + 1);
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const long r = m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) {
            StateT* toRelease = nullptr;
            AcquireSRWLockExclusive(&g_mapLock);
            auto it = MapRef.find(m_key);
            if (it != MapRef.end() && it->second == m_state) {
                toRelease = it->second;
                MapRef.erase(it);
            }
            ReleaseSRWLockExclusive(&g_mapLock);
            if (toRelease) toRelease->Release();
            if (m_state) m_state->Release();
            delete this;
            return 0;
        }
        return static_cast<ULONG>(r);
    }
private:
    std::atomic<long> m_refCount{1};
    KeyT*             m_key;
    StateT*           m_state;
};

template <typename KeyT, typename StateT>
RefPtr<StateT> FindState(std::unordered_map<KeyT*, StateT*>& map, KeyT* key) {
    RefPtr<StateT> out;
    AcquireSRWLockShared(&g_mapLock);
    auto it = map.find(key);
    if (it != map.end() && it->second) {
        out = RefPtr<StateT>(it->second, true);
    }
    ReleaseSRWLockShared(&g_mapLock);
    return out;
}

// ---------------------------------------------------------------------------
// Function pointer types & MinHook trampolines
// ---------------------------------------------------------------------------
using PFN_CreateTexture = HRESULT(STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*);
using PFN_CreateVolumeTexture = HRESULT(STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, UINT, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DVolumeTexture9**, HANDLE*);
using PFN_CreateCubeTexture = HRESULT(STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DCubeTexture9**, HANDLE*);
using PFN_CreateVertexBuffer = HRESULT(STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, UINT, DWORD, DWORD, D3DPOOL, IDirect3DVertexBuffer9**, HANDLE*);
using PFN_CreateIndexBuffer = HRESULT(STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DIndexBuffer9**, HANDLE*);

using PFN_Tex_GetLevelDesc    = HRESULT(STDMETHODCALLTYPE*)(IDirect3DTexture9*, UINT, D3DSURFACE_DESC*);
using PFN_Tex_GetSurfaceLevel = HRESULT(STDMETHODCALLTYPE*)(IDirect3DTexture9*, UINT, IDirect3DSurface9**);
using PFN_Tex_LockRect        = HRESULT(STDMETHODCALLTYPE*)(IDirect3DTexture9*, UINT, D3DLOCKED_RECT*, const RECT*, DWORD);
using PFN_Tex_UnlockRect      = HRESULT(STDMETHODCALLTYPE*)(IDirect3DTexture9*, UINT);
using PFN_Tex_AddDirtyRect    = HRESULT(STDMETHODCALLTYPE*)(IDirect3DTexture9*, const RECT*);

using PFN_Cube_GetLevelDesc      = HRESULT(STDMETHODCALLTYPE*)(IDirect3DCubeTexture9*, UINT, D3DSURFACE_DESC*);
using PFN_Cube_GetCubeMapSurface = HRESULT(STDMETHODCALLTYPE*)(IDirect3DCubeTexture9*, D3DCUBEMAP_FACES, UINT, IDirect3DSurface9**);
using PFN_Cube_LockRect          = HRESULT(STDMETHODCALLTYPE*)(IDirect3DCubeTexture9*, D3DCUBEMAP_FACES, UINT, D3DLOCKED_RECT*, const RECT*, DWORD);
using PFN_Cube_UnlockRect        = HRESULT(STDMETHODCALLTYPE*)(IDirect3DCubeTexture9*, D3DCUBEMAP_FACES, UINT);
using PFN_Cube_AddDirtyRect      = HRESULT(STDMETHODCALLTYPE*)(IDirect3DCubeTexture9*, D3DCUBEMAP_FACES, const RECT*);

using PFN_Vol_GetLevelDesc   = HRESULT(STDMETHODCALLTYPE*)(IDirect3DVolumeTexture9*, UINT, D3DVOLUME_DESC*);
using PFN_Vol_GetVolumeLevel = HRESULT(STDMETHODCALLTYPE*)(IDirect3DVolumeTexture9*, UINT, IDirect3DVolume9**);
using PFN_Vol_LockBox        = HRESULT(STDMETHODCALLTYPE*)(IDirect3DVolumeTexture9*, UINT, D3DLOCKED_BOX*, const D3DBOX*, DWORD);
using PFN_Vol_UnlockBox      = HRESULT(STDMETHODCALLTYPE*)(IDirect3DVolumeTexture9*, UINT);
using PFN_Vol_AddDirtyBox    = HRESULT(STDMETHODCALLTYPE*)(IDirect3DVolumeTexture9*, const D3DBOX*);

using PFN_Surf_GetDesc    = HRESULT(STDMETHODCALLTYPE*)(IDirect3DSurface9*, D3DSURFACE_DESC*);
using PFN_Surf_LockRect   = HRESULT(STDMETHODCALLTYPE*)(IDirect3DSurface9*, D3DLOCKED_RECT*, const RECT*, DWORD);
using PFN_Surf_UnlockRect = HRESULT(STDMETHODCALLTYPE*)(IDirect3DSurface9*);

using PFN_VLev_GetDesc   = HRESULT(STDMETHODCALLTYPE*)(IDirect3DVolume9*, D3DVOLUME_DESC*);
using PFN_VLev_LockBox   = HRESULT(STDMETHODCALLTYPE*)(IDirect3DVolume9*, D3DLOCKED_BOX*, const D3DBOX*, DWORD);
using PFN_VLev_UnlockBox = HRESULT(STDMETHODCALLTYPE*)(IDirect3DVolume9*);

PFN_CreateTexture       g_origCreateTexture       = nullptr;
PFN_CreateVolumeTexture g_origCreateVolumeTexture = nullptr;
PFN_CreateCubeTexture   g_origCreateCubeTexture   = nullptr;
PFN_CreateVertexBuffer  g_origCreateVertexBuffer  = nullptr;
PFN_CreateIndexBuffer   g_origCreateIndexBuffer   = nullptr;

PFN_Tex_GetLevelDesc    g_origTexGetLevelDesc     = nullptr;
PFN_Tex_GetSurfaceLevel g_origTexGetSurfaceLevel  = nullptr;
PFN_Tex_LockRect        g_origTexLockRect         = nullptr;
PFN_Tex_UnlockRect      g_origTexUnlockRect       = nullptr;
PFN_Tex_AddDirtyRect    g_origTexAddDirtyRect     = nullptr;

PFN_Cube_GetLevelDesc      g_origCubeGetLevelDesc      = nullptr;
PFN_Cube_GetCubeMapSurface g_origCubeGetCubeMapSurface = nullptr;
PFN_Cube_LockRect          g_origCubeLockRect          = nullptr;
PFN_Cube_UnlockRect        g_origCubeUnlockRect        = nullptr;
PFN_Cube_AddDirtyRect      g_origCubeAddDirtyRect      = nullptr;

PFN_Vol_GetLevelDesc   g_origVolGetLevelDesc   = nullptr;
PFN_Vol_GetVolumeLevel g_origVolGetVolumeLevel = nullptr;
PFN_Vol_LockBox        g_origVolLockBox        = nullptr;
PFN_Vol_UnlockBox      g_origVolUnlockBox      = nullptr;
PFN_Vol_AddDirtyBox    g_origVolAddDirtyBox    = nullptr;

PFN_Surf_GetDesc    g_origSurfGetDesc    = nullptr;
PFN_Surf_LockRect   g_origSurfLockRect   = nullptr;
PFN_Surf_UnlockRect g_origSurfUnlockRect = nullptr;

PFN_VLev_GetDesc   g_origVLevGetDesc   = nullptr;
PFN_VLev_LockBox   g_origVLevLockBox   = nullptr;
PFN_VLev_UnlockBox g_origVLevUnlockBox = nullptr;

std::mutex g_hookInitMutex;
bool g_deviceShimHooked = false;
bool g_texHooked        = false;
bool g_cubeHooked       = false;
bool g_volHooked        = false;
bool g_surfHooked       = false;
bool g_vlevHooked       = false;

template <typename Fn>
bool HookSlot(void* target, Fn detour, Fn* origOut) {
    if (!target) return false;
    MH_STATUS st = MH_CreateHook(target, reinterpret_cast<LPVOID>(detour), reinterpret_cast<LPVOID*>(origOut));
    if (st == MH_OK) {
        st = MH_EnableHook(target);
    }
    return st == MH_OK || st == MH_ERROR_ALREADY_CREATED;
}

void UploadTextureLocked(ManagedTexState* st) {
    if (!st || !st->dev || !st->sysTex || !st->gpuTex) return;
    if (st->dirtyNonZeroMip) {
        st->sysTex->AddDirtyRect(nullptr);
        st->dirtyNonZeroMip = false;
    }
    st->dirty = false;
    HRESULT hr = st->dev->UpdateTexture(st->sysTex, st->gpuTex);
    if (SUCCEEDED(hr)) {
        g_statUploads.fetch_add(1, std::memory_order_relaxed);
    } else {
        const uint64_t f = g_statUploadFails.fetch_add(1, std::memory_order_relaxed) + 1;
        if (f <= 10) {
            LOG_WARN("D3D9ExShim: UpdateTexture(2D) failed hr=0x%08lX (failure #%llu)",
                     static_cast<unsigned long>(hr), static_cast<unsigned long long>(f));
        }
    }
}

void UploadCubeLocked(ManagedCubeState* st) {
    if (!st || !st->dev || !st->sysCube || !st->gpuCube) return;
    if (st->dirtyNonZeroFaceMask != 0) {
        for (int f = 0; f < 6; ++f) {
            if (st->dirtyNonZeroFaceMask & (1u << f)) {
                st->sysCube->AddDirtyRect(static_cast<D3DCUBEMAP_FACES>(f), nullptr);
            }
        }
        st->dirtyNonZeroFaceMask = 0;
    }
    st->dirty = false;
    HRESULT hr = st->dev->UpdateTexture(st->sysCube, st->gpuCube);
    if (SUCCEEDED(hr)) {
        g_statUploads.fetch_add(1, std::memory_order_relaxed);
    } else {
        const uint64_t f = g_statUploadFails.fetch_add(1, std::memory_order_relaxed) + 1;
        if (f <= 10) {
            LOG_WARN("D3D9ExShim: UpdateTexture(Cube) failed hr=0x%08lX (failure #%llu)",
                     static_cast<unsigned long>(hr), static_cast<unsigned long long>(f));
        }
    }
}

void UploadVolLocked(ManagedVolState* st) {
    if (!st || !st->dev || !st->sysVol || !st->gpuVol) return;
    if (st->dirtyNonZeroMip) {
        st->sysVol->AddDirtyBox(nullptr);
        st->dirtyNonZeroMip = false;
    }
    st->dirty = false;
    HRESULT hr = st->dev->UpdateTexture(st->sysVol, st->gpuVol);
    if (SUCCEEDED(hr)) {
        g_statUploads.fetch_add(1, std::memory_order_relaxed);
    } else {
        const uint64_t f = g_statUploadFails.fetch_add(1, std::memory_order_relaxed) + 1;
        if (f <= 10) {
            LOG_WARN("D3D9ExShim: UpdateTexture(Volume) failed hr=0x%08lX (failure #%llu)",
                     static_cast<unsigned long>(hr), static_cast<unsigned long long>(f));
        }
    }
}

// ---------------------------------------------------------------------------
// IDirect3DSurface9 hooks (for LockRect/UnlockRect on GetSurfaceLevel / GetCubeMapSurface)
// ---------------------------------------------------------------------------
HRESULT STDMETHODCALLTYPE Detour_Surf_GetDesc(IDirect3DSurface9* self, D3DSURFACE_DESC* pDesc) {
    HRESULT hr = g_origSurfGetDesc(self, pDesc);
    if (SUCCEEDED(hr) && pDesc && FindState(g_surfMap, self)) {
        pDesc->Pool = D3DPOOL_MANAGED;
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Detour_Surf_LockRect(IDirect3DSurface9* self, D3DLOCKED_RECT* pLockedRect,
                                               const RECT* pRect, DWORD Flags) {
    if (auto surfSt = FindState(g_surfMap, self)) {
        std::lock_guard sl(surfSt->surfMutex);
        IDirect3DSurface9* sysSurf = nullptr;
        HRESULT hr = E_FAIL;
        if (surfSt->texParent && surfSt->texParent->sysTex) {
            hr = surfSt->texParent->sysTex->GetSurfaceLevel(surfSt->level, &sysSurf);
        } else if (surfSt->cubeParent && surfSt->cubeParent->sysCube) {
            hr = surfSt->cubeParent->sysCube->GetCubeMapSurface(surfSt->face, surfSt->level, &sysSurf);
        }
        if (FAILED(hr) || !sysSurf) return hr;

        hr = sysSurf->LockRect(pLockedRect, pRect, Flags);
        if (FAILED(hr)) {
            sysSurf->Release();
            return hr;
        }
        if (surfSt->lockedSysSurf) surfSt->lockedSysSurf->Release();
        surfSt->lockedSysSurf = sysSurf;

        const bool isWrite = (Flags & D3DLOCK_READONLY) == 0;
        const bool autoDirty = (Flags & D3DLOCK_NO_DIRTY_UPDATE) == 0;
        if (surfSt->texParent) {
            std::lock_guard pl(surfSt->texParent->lockMutex);
            ++surfSt->texParent->activeLocks;
            if (isWrite && autoDirty) {
                surfSt->texParent->dirty = true;
                if (surfSt->level > 0) surfSt->texParent->dirtyNonZeroMip = true;
            }
        } else if (surfSt->cubeParent) {
            std::lock_guard pl(surfSt->cubeParent->lockMutex);
            ++surfSt->cubeParent->activeLocks;
            if (isWrite && autoDirty) {
                surfSt->cubeParent->dirty = true;
                if (surfSt->level > 0 && static_cast<int>(surfSt->face) >= 0 && static_cast<int>(surfSt->face) < 6) {
                    surfSt->cubeParent->dirtyNonZeroFaceMask |= static_cast<uint8_t>(1u << static_cast<int>(surfSt->face));
                }
            }
        }
        return S_OK;
    }
    return g_origSurfLockRect(self, pLockedRect, pRect, Flags);
}

HRESULT STDMETHODCALLTYPE Detour_Surf_UnlockRect(IDirect3DSurface9* self) {
    if (auto surfSt = FindState(g_surfMap, self)) {
        HRESULT hr = S_OK;
        {
            std::lock_guard sl(surfSt->surfMutex);
            if (surfSt->lockedSysSurf) {
                hr = surfSt->lockedSysSurf->UnlockRect();
                surfSt->lockedSysSurf->Release();
                surfSt->lockedSysSurf = nullptr;
            }
        }
        if (surfSt->texParent) {
            std::lock_guard pl(surfSt->texParent->lockMutex);
            if (surfSt->texParent->activeLocks > 0) --surfSt->texParent->activeLocks;
            if (surfSt->texParent->activeLocks == 0 && surfSt->texParent->dirty) {
                UploadTextureLocked(surfSt->texParent.Get());
            }
        } else if (surfSt->cubeParent) {
            std::lock_guard pl(surfSt->cubeParent->lockMutex);
            if (surfSt->cubeParent->activeLocks > 0) --surfSt->cubeParent->activeLocks;
            if (surfSt->cubeParent->activeLocks == 0 && surfSt->cubeParent->dirty) {
                UploadCubeLocked(surfSt->cubeParent.Get());
            }
        }
        return hr;
    }
    return g_origSurfUnlockRect(self);
}

void EnsureSurfaceHooks(IDirect3DSurface9* surf) {
    if (!surf) return;
    std::lock_guard g(g_hookInitMutex);
    if (g_surfHooked) return;
    void** vtbl = *reinterpret_cast<void***>(surf);
    if (!vtbl) return;
    HookSlot(vtbl[12], &Detour_Surf_GetDesc,    &g_origSurfGetDesc);
    HookSlot(vtbl[13], &Detour_Surf_LockRect,   &g_origSurfLockRect);
    HookSlot(vtbl[14], &Detour_Surf_UnlockRect, &g_origSurfUnlockRect);
    g_surfHooked = true;
}

// ---------------------------------------------------------------------------
// IDirect3DVolume9 hooks
// ---------------------------------------------------------------------------
HRESULT STDMETHODCALLTYPE Detour_VLev_GetDesc(IDirect3DVolume9* self, D3DVOLUME_DESC* pDesc) {
    HRESULT hr = g_origVLevGetDesc(self, pDesc);
    if (SUCCEEDED(hr) && pDesc && FindState(g_volLevelMap, self)) {
        pDesc->Pool = D3DPOOL_MANAGED;
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Detour_VLev_LockBox(IDirect3DVolume9* self, D3DLOCKED_BOX* pLockedVolume,
                                              const D3DBOX* pBox, DWORD Flags) {
    if (auto vSt = FindState(g_volLevelMap, self)) {
        std::lock_guard vl(vSt->volMutex);
        if (!vSt->volParent || !vSt->volParent->sysVol) return E_FAIL;
        IDirect3DVolume9* sysVol = nullptr;
        HRESULT hr = vSt->volParent->sysVol->GetVolumeLevel(vSt->level, &sysVol);
        if (FAILED(hr) || !sysVol) return hr;
        hr = sysVol->LockBox(pLockedVolume, pBox, Flags);
        if (FAILED(hr)) {
            sysVol->Release();
            return hr;
        }
        if (vSt->lockedSysVol) vSt->lockedSysVol->Release();
        vSt->lockedSysVol = sysVol;

        std::lock_guard pl(vSt->volParent->lockMutex);
        ++vSt->volParent->activeLocks;
        if ((Flags & D3DLOCK_READONLY) == 0 && (Flags & D3DLOCK_NO_DIRTY_UPDATE) == 0) {
            vSt->volParent->dirty = true;
            if (vSt->level > 0) vSt->volParent->dirtyNonZeroMip = true;
        }
        return S_OK;
    }
    return g_origVLevLockBox(self, pLockedVolume, pBox, Flags);
}

HRESULT STDMETHODCALLTYPE Detour_VLev_UnlockBox(IDirect3DVolume9* self) {
    if (auto vSt = FindState(g_volLevelMap, self)) {
        HRESULT hr = S_OK;
        {
            std::lock_guard vl(vSt->volMutex);
            if (vSt->lockedSysVol) {
                hr = vSt->lockedSysVol->UnlockBox();
                vSt->lockedSysVol->Release();
                vSt->lockedSysVol = nullptr;
            }
        }
        if (vSt->volParent) {
            std::lock_guard pl(vSt->volParent->lockMutex);
            if (vSt->volParent->activeLocks > 0) --vSt->volParent->activeLocks;
            if (vSt->volParent->activeLocks == 0 && vSt->volParent->dirty) {
                UploadVolLocked(vSt->volParent.Get());
            }
        }
        return hr;
    }
    return g_origVLevUnlockBox(self);
}

void EnsureVolumeLevelHooks(IDirect3DVolume9* vol) {
    if (!vol) return;
    std::lock_guard g(g_hookInitMutex);
    if (g_vlevHooked) return;
    void** vtbl = *reinterpret_cast<void***>(vol);
    if (!vtbl) return;
    HookSlot(vtbl[8],  &Detour_VLev_GetDesc,   &g_origVLevGetDesc);
    HookSlot(vtbl[9],  &Detour_VLev_LockBox,   &g_origVLevLockBox);
    HookSlot(vtbl[10], &Detour_VLev_UnlockBox, &g_origVLevUnlockBox);
    g_vlevHooked = true;
}

// ---------------------------------------------------------------------------
// IDirect3DTexture9 hooks
// ---------------------------------------------------------------------------
HRESULT STDMETHODCALLTYPE Detour_Tex_GetLevelDesc(IDirect3DTexture9* self, UINT Level, D3DSURFACE_DESC* pDesc) {
    HRESULT hr = g_origTexGetLevelDesc(self, Level, pDesc);
    if (SUCCEEDED(hr) && pDesc && FindState(g_texMap, self)) {
        pDesc->Pool = D3DPOOL_MANAGED;
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Detour_Tex_GetSurfaceLevel(IDirect3DTexture9* self, UINT Level,
                                                     IDirect3DSurface9** ppSurfaceLevel) {
    HRESULT hr = g_origTexGetSurfaceLevel(self, Level, ppSurfaceLevel);
    if (SUCCEEDED(hr) && ppSurfaceLevel && *ppSurfaceLevel) {
        if (auto texSt = FindState(g_texMap, self)) {
            IDirect3DSurface9* gpuSurf = *ppSurfaceLevel;
            EnsureSurfaceHooks(gpuSurf);
            if (!FindState(g_surfMap, gpuSurf)) {
                auto* surfSt = new ManagedSurfState();
                surfSt->texParent = texSt;
                surfSt->level     = Level;
                auto* sentinel = new ResourceSentinel<IDirect3DSurface9, ManagedSurfState, g_surfMap>(gpuSurf, surfSt);
                AcquireSRWLockExclusive(&g_mapLock);
                auto [it, inserted] = g_surfMap.emplace(gpuSurf, surfSt);
                ReleaseSRWLockExclusive(&g_mapLock);
                if (inserted) {
                    gpuSurf->SetPrivateData(kGuidManagedSurf, sentinel, sizeof(IUnknown*), D3DSPD_IUNKNOWN);
                    sentinel->Release();
                } else {
                    sentinel->Release();
                    surfSt->Release();
                }
            }
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Detour_Tex_LockRect(IDirect3DTexture9* self, UINT Level, D3DLOCKED_RECT* pLockedRect,
                                              const RECT* pRect, DWORD Flags) {
    if (auto st = FindState(g_texMap, self)) {
        std::lock_guard l(st->lockMutex);
        HRESULT hr = st->sysTex->LockRect(Level, pLockedRect, pRect, Flags);
        if (SUCCEEDED(hr)) {
            ++st->activeLocks;
            if ((Flags & D3DLOCK_READONLY) == 0 && (Flags & D3DLOCK_NO_DIRTY_UPDATE) == 0) {
                st->dirty = true;
                if (Level > 0) st->dirtyNonZeroMip = true;
            }
        }
        return hr;
    }
    return g_origTexLockRect(self, Level, pLockedRect, pRect, Flags);
}

HRESULT STDMETHODCALLTYPE Detour_Tex_UnlockRect(IDirect3DTexture9* self, UINT Level) {
    if (auto st = FindState(g_texMap, self)) {
        std::lock_guard l(st->lockMutex);
        HRESULT hr = st->sysTex->UnlockRect(Level);
        if (st->activeLocks > 0) --st->activeLocks;
        if (st->activeLocks == 0 && st->dirty) {
            UploadTextureLocked(st.Get());
        }
        return hr;
    }
    return g_origTexUnlockRect(self, Level);
}

HRESULT STDMETHODCALLTYPE Detour_Tex_AddDirtyRect(IDirect3DTexture9* self, const RECT* pDirtyRect) {
    if (auto st = FindState(g_texMap, self)) {
        std::lock_guard l(st->lockMutex);
        HRESULT hr = st->sysTex->AddDirtyRect(pDirtyRect);
        if (SUCCEEDED(hr)) {
            st->dirty = true;
            if (st->activeLocks == 0) {
                UploadTextureLocked(st.Get());
            }
        }
        return hr;
    }
    return g_origTexAddDirtyRect(self, pDirtyRect);
}

void EnsureTextureHooks(IDirect3DTexture9* tex) {
    if (!tex) return;
    std::lock_guard g(g_hookInitMutex);
    if (g_texHooked) return;
    void** vtbl = *reinterpret_cast<void***>(tex);
    if (!vtbl) return;
    HookSlot(vtbl[17], &Detour_Tex_GetLevelDesc,    &g_origTexGetLevelDesc);
    HookSlot(vtbl[18], &Detour_Tex_GetSurfaceLevel, &g_origTexGetSurfaceLevel);
    HookSlot(vtbl[19], &Detour_Tex_LockRect,        &g_origTexLockRect);
    HookSlot(vtbl[20], &Detour_Tex_UnlockRect,      &g_origTexUnlockRect);
    HookSlot(vtbl[21], &Detour_Tex_AddDirtyRect,    &g_origTexAddDirtyRect);
    g_texHooked = true;
}

// ---------------------------------------------------------------------------
// IDirect3DCubeTexture9 hooks
// ---------------------------------------------------------------------------
HRESULT STDMETHODCALLTYPE Detour_Cube_GetLevelDesc(IDirect3DCubeTexture9* self, UINT Level, D3DSURFACE_DESC* pDesc) {
    HRESULT hr = g_origCubeGetLevelDesc(self, Level, pDesc);
    if (SUCCEEDED(hr) && pDesc && FindState(g_cubeMap, self)) {
        pDesc->Pool = D3DPOOL_MANAGED;
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Detour_Cube_GetCubeMapSurface(IDirect3DCubeTexture9* self, D3DCUBEMAP_FACES FaceType,
                                                        UINT Level, IDirect3DSurface9** ppCubeMapSurface) {
    HRESULT hr = g_origCubeGetCubeMapSurface(self, FaceType, Level, ppCubeMapSurface);
    if (SUCCEEDED(hr) && ppCubeMapSurface && *ppCubeMapSurface) {
        if (auto cubeSt = FindState(g_cubeMap, self)) {
            IDirect3DSurface9* gpuSurf = *ppCubeMapSurface;
            EnsureSurfaceHooks(gpuSurf);
            if (!FindState(g_surfMap, gpuSurf)) {
                auto* surfSt = new ManagedSurfState();
                surfSt->cubeParent = cubeSt;
                surfSt->face       = FaceType;
                surfSt->level      = Level;
                auto* sentinel = new ResourceSentinel<IDirect3DSurface9, ManagedSurfState, g_surfMap>(gpuSurf, surfSt);
                AcquireSRWLockExclusive(&g_mapLock);
                auto [it, inserted] = g_surfMap.emplace(gpuSurf, surfSt);
                ReleaseSRWLockExclusive(&g_mapLock);
                if (inserted) {
                    gpuSurf->SetPrivateData(kGuidManagedSurf, sentinel, sizeof(IUnknown*), D3DSPD_IUNKNOWN);
                    sentinel->Release();
                } else {
                    sentinel->Release();
                    surfSt->Release();
                }
            }
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Detour_Cube_LockRect(IDirect3DCubeTexture9* self, D3DCUBEMAP_FACES FaceType, UINT Level,
                                               D3DLOCKED_RECT* pLockedRect, const RECT* pRect, DWORD Flags) {
    if (auto st = FindState(g_cubeMap, self)) {
        std::lock_guard l(st->lockMutex);
        HRESULT hr = st->sysCube->LockRect(FaceType, Level, pLockedRect, pRect, Flags);
        if (SUCCEEDED(hr)) {
            ++st->activeLocks;
            if ((Flags & D3DLOCK_READONLY) == 0 && (Flags & D3DLOCK_NO_DIRTY_UPDATE) == 0) {
                st->dirty = true;
                if (Level > 0 && static_cast<int>(FaceType) >= 0 && static_cast<int>(FaceType) < 6) {
                    st->dirtyNonZeroFaceMask |= static_cast<uint8_t>(1u << static_cast<int>(FaceType));
                }
            }
        }
        return hr;
    }
    return g_origCubeLockRect(self, FaceType, Level, pLockedRect, pRect, Flags);
}

HRESULT STDMETHODCALLTYPE Detour_Cube_UnlockRect(IDirect3DCubeTexture9* self, D3DCUBEMAP_FACES FaceType, UINT Level) {
    if (auto st = FindState(g_cubeMap, self)) {
        std::lock_guard l(st->lockMutex);
        HRESULT hr = st->sysCube->UnlockRect(FaceType, Level);
        if (st->activeLocks > 0) --st->activeLocks;
        if (st->activeLocks == 0 && st->dirty) {
            UploadCubeLocked(st.Get());
        }
        return hr;
    }
    return g_origCubeUnlockRect(self, FaceType, Level);
}

HRESULT STDMETHODCALLTYPE Detour_Cube_AddDirtyRect(IDirect3DCubeTexture9* self, D3DCUBEMAP_FACES FaceType,
                                                   const RECT* pDirtyRect) {
    if (auto st = FindState(g_cubeMap, self)) {
        std::lock_guard l(st->lockMutex);
        HRESULT hr = st->sysCube->AddDirtyRect(FaceType, pDirtyRect);
        if (SUCCEEDED(hr)) {
            st->dirty = true;
            if (st->activeLocks == 0) {
                UploadCubeLocked(st.Get());
            }
        }
        return hr;
    }
    return g_origCubeAddDirtyRect(self, FaceType, pDirtyRect);
}

void EnsureCubeHooks(IDirect3DCubeTexture9* cube) {
    if (!cube) return;
    std::lock_guard g(g_hookInitMutex);
    if (g_cubeHooked) return;
    void** vtbl = *reinterpret_cast<void***>(cube);
    if (!vtbl) return;
    HookSlot(vtbl[17], &Detour_Cube_GetLevelDesc,      &g_origCubeGetLevelDesc);
    HookSlot(vtbl[18], &Detour_Cube_GetCubeMapSurface, &g_origCubeGetCubeMapSurface);
    HookSlot(vtbl[19], &Detour_Cube_LockRect,          &g_origCubeLockRect);
    HookSlot(vtbl[20], &Detour_Cube_UnlockRect,        &g_origCubeUnlockRect);
    HookSlot(vtbl[21], &Detour_Cube_AddDirtyRect,      &g_origCubeAddDirtyRect);
    g_cubeHooked = true;
}

// ---------------------------------------------------------------------------
// IDirect3DVolumeTexture9 hooks
// ---------------------------------------------------------------------------
HRESULT STDMETHODCALLTYPE Detour_Vol_GetLevelDesc(IDirect3DVolumeTexture9* self, UINT Level, D3DVOLUME_DESC* pDesc) {
    HRESULT hr = g_origVolGetLevelDesc(self, Level, pDesc);
    if (SUCCEEDED(hr) && pDesc && FindState(g_volMap, self)) {
        pDesc->Pool = D3DPOOL_MANAGED;
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Detour_Vol_GetVolumeLevel(IDirect3DVolumeTexture9* self, UINT Level,
                                                    IDirect3DVolume9** ppVolumeLevel) {
    HRESULT hr = g_origVolGetVolumeLevel(self, Level, ppVolumeLevel);
    if (SUCCEEDED(hr) && ppVolumeLevel && *ppVolumeLevel) {
        if (auto volSt = FindState(g_volMap, self)) {
            IDirect3DVolume9* gpuVol = *ppVolumeLevel;
            EnsureVolumeLevelHooks(gpuVol);
            if (!FindState(g_volLevelMap, gpuVol)) {
                auto* vlSt = new ManagedVolLevelState();
                vlSt->volParent = volSt;
                vlSt->level     = Level;
                auto* sentinel = new ResourceSentinel<IDirect3DVolume9, ManagedVolLevelState, g_volLevelMap>(gpuVol, vlSt);
                AcquireSRWLockExclusive(&g_mapLock);
                auto [it, inserted] = g_volLevelMap.emplace(gpuVol, vlSt);
                ReleaseSRWLockExclusive(&g_mapLock);
                if (inserted) {
                    gpuVol->SetPrivateData(kGuidManagedVLev, sentinel, sizeof(IUnknown*), D3DSPD_IUNKNOWN);
                    sentinel->Release();
                } else {
                    sentinel->Release();
                    vlSt->Release();
                }
            }
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Detour_Vol_LockBox(IDirect3DVolumeTexture9* self, UINT Level, D3DLOCKED_BOX* pLockedVolume,
                                             const D3DBOX* pBox, DWORD Flags) {
    if (auto st = FindState(g_volMap, self)) {
        std::lock_guard l(st->lockMutex);
        HRESULT hr = st->sysVol->LockBox(Level, pLockedVolume, pBox, Flags);
        if (SUCCEEDED(hr)) {
            ++st->activeLocks;
            if ((Flags & D3DLOCK_READONLY) == 0 && (Flags & D3DLOCK_NO_DIRTY_UPDATE) == 0) {
                st->dirty = true;
                if (Level > 0) st->dirtyNonZeroMip = true;
            }
        }
        return hr;
    }
    return g_origVolLockBox(self, Level, pLockedVolume, pBox, Flags);
}

HRESULT STDMETHODCALLTYPE Detour_Vol_UnlockBox(IDirect3DVolumeTexture9* self, UINT Level) {
    if (auto st = FindState(g_volMap, self)) {
        std::lock_guard l(st->lockMutex);
        HRESULT hr = st->sysVol->UnlockBox(Level);
        if (st->activeLocks > 0) --st->activeLocks;
        if (st->activeLocks == 0 && st->dirty) {
            UploadVolLocked(st.Get());
        }
        return hr;
    }
    return g_origVolUnlockBox(self, Level);
}

HRESULT STDMETHODCALLTYPE Detour_Vol_AddDirtyBox(IDirect3DVolumeTexture9* self, const D3DBOX* pDirtyBox) {
    if (auto st = FindState(g_volMap, self)) {
        std::lock_guard l(st->lockMutex);
        HRESULT hr = st->sysVol->AddDirtyBox(pDirtyBox);
        if (SUCCEEDED(hr)) {
            st->dirty = true;
            if (st->activeLocks == 0) {
                UploadVolLocked(st.Get());
            }
        }
        return hr;
    }
    return g_origVolAddDirtyBox(self, pDirtyBox);
}

void EnsureVolumeHooks(IDirect3DVolumeTexture9* vol) {
    if (!vol) return;
    std::lock_guard g(g_hookInitMutex);
    if (g_volHooked) return;
    void** vtbl = *reinterpret_cast<void***>(vol);
    if (!vtbl) return;
    HookSlot(vtbl[17], &Detour_Vol_GetLevelDesc,   &g_origVolGetLevelDesc);
    HookSlot(vtbl[18], &Detour_Vol_GetVolumeLevel, &g_origVolGetVolumeLevel);
    HookSlot(vtbl[19], &Detour_Vol_LockBox,        &g_origVolLockBox);
    HookSlot(vtbl[20], &Detour_Vol_UnlockBox,      &g_origVolUnlockBox);
    HookSlot(vtbl[21], &Detour_Vol_AddDirtyBox,    &g_origVolAddDirtyBox);
    g_volHooked = true;
}

// ---------------------------------------------------------------------------
// IDirect3DDevice9Ex resource creation detours (fast pass-through for non-MANAGED)
// ---------------------------------------------------------------------------
HRESULT STDMETHODCALLTYPE Detour_CreateTexture(IDirect3DDevice9* dev, UINT Width, UINT Height, UINT Levels,
                                               DWORD Usage, D3DFORMAT Format, D3DPOOL Pool,
                                               IDirect3DTexture9** ppTexture, HANDLE* pSharedHandle) {
    if (Pool != D3DPOOL_MANAGED) {
        return g_origCreateTexture(dev, Width, Height, Levels, Usage, Format, Pool, ppTexture, pSharedHandle);
    }
    if (!ppTexture) return D3DERR_INVALIDCALL;
    *ppTexture = nullptr;

    IDirect3DTexture9* gpuTex = nullptr;
    HRESULT hr = g_origCreateTexture(dev, Width, Height, Levels, Usage, Format, D3DPOOL_DEFAULT, &gpuTex, nullptr);
    if (FAILED(hr) || !gpuTex) {
        LOG_ERROR("D3D9ExShim: CreateTexture(MANAGED->DEFAULT %ux%u lv=%u usage=0x%lX fmt=%d) failed hr=0x%08lX",
                  Width, Height, Levels, static_cast<unsigned long>(Usage), static_cast<int>(Format),
                  static_cast<unsigned long>(hr));
        return hr;
    }

    const UINT sysLevels = (Usage & D3DUSAGE_AUTOGENMIPMAP) ? 1u : Levels;
    const DWORD sysUsage = Usage & ~(D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL | D3DUSAGE_DYNAMIC | D3DUSAGE_AUTOGENMIPMAP);
    IDirect3DTexture9* sysTex = nullptr;
    hr = g_origCreateTexture(dev, Width, Height, sysLevels, sysUsage, Format, D3DPOOL_SYSTEMMEM, &sysTex, nullptr);
    if (FAILED(hr) || !sysTex) {
        LOG_ERROR("D3D9ExShim: CreateTexture(MANAGED->SYSMEM shadow %ux%u lv=%u fmt=%d) failed hr=0x%08lX",
                  Width, Height, sysLevels, static_cast<int>(Format), static_cast<unsigned long>(hr));
        gpuTex->Release();
        return hr;
    }

    EnsureTextureHooks(gpuTex);

    auto* st = new ManagedTexState();
    st->dev    = dev;
    st->gpuTex = gpuTex;
    st->sysTex = sysTex;

    auto* sentinel = new ResourceSentinel<IDirect3DTexture9, ManagedTexState, g_texMap>(gpuTex, st);
    AcquireSRWLockExclusive(&g_mapLock);
    g_texMap[gpuTex] = st;
    ReleaseSRWLockExclusive(&g_mapLock);

    gpuTex->SetPrivateData(kGuidManagedTex, sentinel, sizeof(IUnknown*), D3DSPD_IUNKNOWN);
    sentinel->Release();

    const uint64_t n = g_statTex.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1) {
        LOG_INFO("D3D9ExShim: first D3DPOOL_MANAGED 2D texture emulated (%ux%u lv=%u fmt=%d -> DEFAULT+SYSMEM shadow).",
                 Width, Height, Levels, static_cast<int>(Format));
    }

    *ppTexture = gpuTex;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE Detour_CreateCubeTexture(IDirect3DDevice9* dev, UINT EdgeLength, UINT Levels,
                                                   DWORD Usage, D3DFORMAT Format, D3DPOOL Pool,
                                                   IDirect3DCubeTexture9** ppCubeTexture, HANDLE* pSharedHandle) {
    if (Pool != D3DPOOL_MANAGED) {
        return g_origCreateCubeTexture(dev, EdgeLength, Levels, Usage, Format, Pool, ppCubeTexture, pSharedHandle);
    }
    if (!ppCubeTexture) return D3DERR_INVALIDCALL;
    *ppCubeTexture = nullptr;

    IDirect3DCubeTexture9* gpuCube = nullptr;
    HRESULT hr = g_origCreateCubeTexture(dev, EdgeLength, Levels, Usage, Format, D3DPOOL_DEFAULT, &gpuCube, nullptr);
    if (FAILED(hr) || !gpuCube) {
        LOG_ERROR("D3D9ExShim: CreateCubeTexture(MANAGED->DEFAULT %u lv=%u fmt=%d) failed hr=0x%08lX",
                  EdgeLength, Levels, static_cast<int>(Format), static_cast<unsigned long>(hr));
        return hr;
    }

    const UINT sysLevels = (Usage & D3DUSAGE_AUTOGENMIPMAP) ? 1u : Levels;
    const DWORD sysUsage = Usage & ~(D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL | D3DUSAGE_DYNAMIC | D3DUSAGE_AUTOGENMIPMAP);
    IDirect3DCubeTexture9* sysCube = nullptr;
    hr = g_origCreateCubeTexture(dev, EdgeLength, sysLevels, sysUsage, Format, D3DPOOL_SYSTEMMEM, &sysCube, nullptr);
    if (FAILED(hr) || !sysCube) {
        LOG_ERROR("D3D9ExShim: CreateCubeTexture(MANAGED->SYSMEM shadow %u lv=%u fmt=%d) failed hr=0x%08lX",
                  EdgeLength, sysLevels, static_cast<int>(Format), static_cast<unsigned long>(hr));
        gpuCube->Release();
        return hr;
    }

    EnsureCubeHooks(gpuCube);

    auto* st = new ManagedCubeState();
    st->dev     = dev;
    st->gpuCube = gpuCube;
    st->sysCube = sysCube;

    auto* sentinel = new ResourceSentinel<IDirect3DCubeTexture9, ManagedCubeState, g_cubeMap>(gpuCube, st);
    AcquireSRWLockExclusive(&g_mapLock);
    g_cubeMap[gpuCube] = st;
    ReleaseSRWLockExclusive(&g_mapLock);

    gpuCube->SetPrivateData(kGuidManagedCube, sentinel, sizeof(IUnknown*), D3DSPD_IUNKNOWN);
    sentinel->Release();

    const uint64_t n = g_statCube.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1) {
        LOG_INFO("D3D9ExShim: first D3DPOOL_MANAGED Cube texture emulated (%u lv=%u fmt=%d).",
                 EdgeLength, Levels, static_cast<int>(Format));
    }

    *ppCubeTexture = gpuCube;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE Detour_CreateVolumeTexture(IDirect3DDevice9* dev, UINT Width, UINT Height, UINT Depth,
                                                     UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool,
                                                     IDirect3DVolumeTexture9** ppVolumeTexture, HANDLE* pSharedHandle) {
    if (Pool != D3DPOOL_MANAGED) {
        return g_origCreateVolumeTexture(dev, Width, Height, Depth, Levels, Usage, Format, Pool, ppVolumeTexture, pSharedHandle);
    }
    if (!ppVolumeTexture) return D3DERR_INVALIDCALL;
    *ppVolumeTexture = nullptr;

    IDirect3DVolumeTexture9* gpuVol = nullptr;
    HRESULT hr = g_origCreateVolumeTexture(dev, Width, Height, Depth, Levels, Usage, Format, D3DPOOL_DEFAULT, &gpuVol, nullptr);
    if (FAILED(hr) || !gpuVol) {
        LOG_ERROR("D3D9ExShim: CreateVolumeTexture(MANAGED->DEFAULT %ux%ux%u lv=%u fmt=%d) failed hr=0x%08lX",
                  Width, Height, Depth, Levels, static_cast<int>(Format), static_cast<unsigned long>(hr));
        return hr;
    }

    const DWORD sysUsage = Usage & ~(D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL | D3DUSAGE_DYNAMIC | D3DUSAGE_AUTOGENMIPMAP);
    IDirect3DVolumeTexture9* sysVol = nullptr;
    hr = g_origCreateVolumeTexture(dev, Width, Height, Depth, Levels, sysUsage, Format, D3DPOOL_SYSTEMMEM, &sysVol, nullptr);
    if (FAILED(hr) || !sysVol) {
        LOG_ERROR("D3D9ExShim: CreateVolumeTexture(MANAGED->SYSMEM shadow %ux%ux%u lv=%u fmt=%d) failed hr=0x%08lX",
                  Width, Height, Depth, Levels, static_cast<int>(Format), static_cast<unsigned long>(hr));
        gpuVol->Release();
        return hr;
    }

    EnsureVolumeHooks(gpuVol);

    auto* st = new ManagedVolState();
    st->dev    = dev;
    st->gpuVol = gpuVol;
    st->sysVol = sysVol;

    auto* sentinel = new ResourceSentinel<IDirect3DVolumeTexture9, ManagedVolState, g_volMap>(gpuVol, st);
    AcquireSRWLockExclusive(&g_mapLock);
    g_volMap[gpuVol] = st;
    ReleaseSRWLockExclusive(&g_mapLock);

    gpuVol->SetPrivateData(kGuidManagedVol, sentinel, sizeof(IUnknown*), D3DSPD_IUNKNOWN);
    sentinel->Release();

    const uint64_t n = g_statVol.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1) {
        LOG_INFO("D3D9ExShim: first D3DPOOL_MANAGED Volume texture emulated (%ux%ux%u lv=%u fmt=%d).",
                 Width, Height, Depth, Levels, static_cast<int>(Format));
    }

    *ppVolumeTexture = gpuVol;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE Detour_CreateVertexBuffer(IDirect3DDevice9* dev, UINT Length, DWORD Usage, DWORD FVF,
                                                    D3DPOOL Pool, IDirect3DVertexBuffer9** ppVertexBuffer,
                                                    HANDLE* pSharedHandle) {
    if (Pool == D3DPOOL_MANAGED) {
        // D3DPOOL_DEFAULT vertex buffers are directly lockable on D3D9Ex and survive Reset/ResetEx.
        HRESULT hr = g_origCreateVertexBuffer(dev, Length, Usage, FVF, D3DPOOL_DEFAULT, ppVertexBuffer, nullptr);
        if (FAILED(hr) && (Usage & D3DUSAGE_WRITEONLY)) {
            hr = g_origCreateVertexBuffer(dev, Length, Usage & ~D3DUSAGE_WRITEONLY, FVF, D3DPOOL_DEFAULT, ppVertexBuffer, nullptr);
        }
        if (SUCCEEDED(hr)) {
            const uint64_t n = g_statVB.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n == 1) {
                LOG_INFO("D3D9ExShim: first D3DPOOL_MANAGED VertexBuffer emulated (%u bytes -> D3DPOOL_DEFAULT).", Length);
            }
        }
        return hr;
    }
    return g_origCreateVertexBuffer(dev, Length, Usage, FVF, Pool, ppVertexBuffer, pSharedHandle);
}

HRESULT STDMETHODCALLTYPE Detour_CreateIndexBuffer(IDirect3DDevice9* dev, UINT Length, DWORD Usage, D3DFORMAT Format,
                                                   D3DPOOL Pool, IDirect3DIndexBuffer9** ppIndexBuffer,
                                                   HANDLE* pSharedHandle) {
    if (Pool == D3DPOOL_MANAGED) {
        HRESULT hr = g_origCreateIndexBuffer(dev, Length, Usage, Format, D3DPOOL_DEFAULT, ppIndexBuffer, nullptr);
        if (FAILED(hr) && (Usage & D3DUSAGE_WRITEONLY)) {
            hr = g_origCreateIndexBuffer(dev, Length, Usage & ~D3DUSAGE_WRITEONLY, Format, D3DPOOL_DEFAULT, ppIndexBuffer, nullptr);
        }
        if (SUCCEEDED(hr)) {
            const uint64_t n = g_statIB.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n == 1) {
                LOG_INFO("D3D9ExShim: first D3DPOOL_MANAGED IndexBuffer emulated (%u bytes -> D3DPOOL_DEFAULT).", Length);
            }
        }
        return hr;
    }
    return g_origCreateIndexBuffer(dev, Length, Usage, Format, Pool, ppIndexBuffer, pSharedHandle);
}

} // namespace

void InstallManagedPoolShim(IDirect3DDevice9Ex* devEx) {
    if (!devEx) return;
    std::lock_guard g(g_hookInitMutex);
    if (g_deviceShimHooked) return;

    void** vtbl = *reinterpret_cast<void***>(devEx);
    if (!vtbl) return;

    MH_Initialize();

    // IDirect3DDevice9 / IDirect3DDevice9Ex vtable indices (verified against Windows SDK d3d9.h):
    //   23 = CreateTexture
    //   24 = CreateVolumeTexture
    //   25 = CreateCubeTexture
    //   26 = CreateVertexBuffer
    //   27 = CreateIndexBuffer
    const bool okTex  = HookSlot(vtbl[23], &Detour_CreateTexture,       &g_origCreateTexture);
    const bool okVol  = HookSlot(vtbl[24], &Detour_CreateVolumeTexture, &g_origCreateVolumeTexture);
    const bool okCube = HookSlot(vtbl[25], &Detour_CreateCubeTexture,   &g_origCreateCubeTexture);
    const bool okVB   = HookSlot(vtbl[26], &Detour_CreateVertexBuffer,  &g_origCreateVertexBuffer);
    const bool okIB   = HookSlot(vtbl[27], &Detour_CreateIndexBuffer,   &g_origCreateIndexBuffer);

    g_deviceShimHooked = true;
    LOG_INFO("D3D9ExShim: installed D3DPOOL_MANAGED emulation on IDirect3DDevice9Ex (%p) [Tex=%d Vol=%d Cube=%d VB=%d IB=%d]",
             static_cast<void*>(devEx), okTex ? 1 : 0, okVol ? 1 : 0, okCube ? 1 : 0, okVB ? 1 : 0, okIB ? 1 : 0);
}

D3DDISPLAYMODEEX* BuildFullscreenDisplayMode(const D3DPRESENT_PARAMETERS* pp, D3DDISPLAYMODEEX& storage) {
    if (!pp || pp->Windowed) return nullptr;
    storage = D3DDISPLAYMODEEX{};
    storage.Size             = sizeof(D3DDISPLAYMODEEX);
    storage.Width            = pp->BackBufferWidth;
    storage.Height           = pp->BackBufferHeight;
    storage.RefreshRate      = pp->FullScreen_RefreshRateInHz;
    storage.Format           = pp->BackBufferFormat;
    storage.ScanLineOrdering = D3DSCANLINEORDERING_PROGRESSIVE;
    return &storage;
}

ShimStats GetStats() {
    ShimStats s{};
    s.managedTexturesCreated       = g_statTex.load(std::memory_order_relaxed);
    s.managedCubeTexturesCreated   = g_statCube.load(std::memory_order_relaxed);
    s.managedVolumeTexturesCreated = g_statVol.load(std::memory_order_relaxed);
    s.managedVertexBuffersCreated  = g_statVB.load(std::memory_order_relaxed);
    s.managedIndexBuffersCreated   = g_statIB.load(std::memory_order_relaxed);
    s.textureUploads               = g_statUploads.load(std::memory_order_relaxed);
    s.textureUploadFailures        = g_statUploadFails.load(std::memory_order_relaxed);
    return s;
}

} // namespace vr::d3d9ex
