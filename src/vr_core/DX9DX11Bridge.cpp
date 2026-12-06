#include "vr_core/DX9DX11Bridge.h"
#include "vr_core/D3D9ExShim.h"
#include "vr_core/OpenXRManager.h"
#include "common/Config.h"
#include "common/Log.h"

#include <MinHook.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <intrin.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

namespace vr {
namespace {

template <typename T>
void SafeRelease(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

using PFN_D3D9_CreateDevice = HRESULT(STDMETHODCALLTYPE*)(
    IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*, IDirect3DDevice9**);
using PFN_D3D9_EndScene = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*);
using PFN_D3D9_BeginScene = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*);
using PFN_D3D9_Present  = HRESULT(STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
using PFN_D3D9_Reset    = HRESULT(STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
using PFN_D3D9_SetSamplerState = HRESULT(STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, DWORD, D3DSAMPLERSTATETYPE, DWORD);

PFN_D3D9_CreateDevice    g_origCreateDevice    = nullptr;
PFN_D3D9_EndScene        g_origEndScene        = nullptr;
PFN_D3D9_BeginScene      g_origBeginScene      = nullptr;
PFN_D3D9_SetSamplerState g_origSetSamplerState = nullptr;
void*                    g_targetBeginScene      = nullptr;
void*                    g_targetSetSamplerState = nullptr;
std::atomic<HWND>        g_gameWindow{nullptr};
std::atomic<HWND>        g_subclassedWindow{nullptr};
WNDPROC                  g_origGameWndProc     = nullptr;
std::atomic<bool>        g_vrLaserActive{false};
std::atomic<int>         g_vrLaserClientX{0};
std::atomic<int>         g_vrLaserClientY{0};
std::atomic<int>         g_lockedClientW{0};
std::atomic<int>         g_lockedClientH{0};
std::atomic<int>         g_d3d9BackBufferW{0};
std::atomic<int>         g_d3d9BackBufferH{0};
using PFN_GetClientRect = BOOL(WINAPI*)(HWND, LPRECT);
PFN_GetClientRect        g_origGetClientRect   = nullptr;
std::atomic<bool>        g_getClientRectHooked{false};
uintptr_t                g_exeBase             = 0;
uintptr_t                g_exeEnd              = 0;
PFN_D3D9_Present         g_origPresent         = nullptr;
PFN_D3D9_Reset           g_origReset           = nullptr;

void* g_targetCreateDevice = nullptr;
void* g_targetEndScene     = nullptr;
void* g_targetPresent      = nullptr;
void* g_targetReset        = nullptr;

std::atomic<bool>     g_d3d9CreateHooked{false};
std::atomic<bool>     g_d3d9DeviceHooked{false};
std::atomic<uint64_t> g_endSceneCalls{0};
std::atomic<uint64_t> g_presentCalls{0};
std::atomic<uint64_t> g_stereoCaptured{0};
std::atomic<bool>     g_processTerminating{false};
std::atomic<OpenXRManager*> g_boundXrManager{nullptr};
std::atomic<DX9DX11Bridge::FrameTagProvider> g_tagProvider{nullptr};
std::mutex            g_targetLuidMutex;
bool                  g_hasTargetLuid = false;
LUID                  g_targetLuid{};

// OpenXR 1:1 frame-pacing state (wakes UE3 right after OpenXR publishes a fresh predicted HMD pose).
std::mutex              g_xrPaceMutex;
std::condition_variable g_xrPaceCv;
uint64_t                g_latestXrSampleId = 0;
bool                    g_xrPacingActive   = false;

bool GetTargetAdapterLuid(LUID& outLuid) {
    std::lock_guard lock(g_targetLuidMutex);
    if (!g_hasTargetLuid) return false;
    outLuid = g_targetLuid;
    return true;
}

// Forces immediate presentation so the desktop monitor's refresh can't cap the game below the HMD rate.
void ApplyVSyncOverride(D3DPRESENT_PARAMETERS* pp, const char* where) {
    if (!pp || !samu::config::Get().disableVSync) return;
    if (pp->PresentationInterval != D3DPRESENT_INTERVAL_IMMEDIATE) {
        LOG_INFO("DX9DX11Bridge: %s PresentationInterval 0x%08lX -> IMMEDIATE (vsync off for VR)",
                 where, static_cast<unsigned long>(pp->PresentationInterval));
        pp->PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    }
}

// Unclamps Windows' default desktop-size WM_GETMINMAXINFO limit so windowed UE3 setres
// (e.g. 2064x2208w for full native HMD resolution) is never shrunk down to monitor work-area height.
LRESULT CALLBACK Detour_GameWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    WNDPROC orig = g_origGameWndProc;
    if (msg == WM_NCDESTROY) {
        if (orig && g_subclassedWindow.load(std::memory_order_relaxed) == hwnd) {
            SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig));
            g_subclassedWindow.store(nullptr, std::memory_order_relaxed);
            g_origGameWndProc = nullptr;
        }
        return orig ? CallWindowProcW(orig, hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    if (msg == WM_GETMINMAXINFO && lParam) {
        LRESULT res = orig ? CallWindowProcW(orig, hwnd, msg, wParam, lParam) : 0;
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        mmi->ptMaxTrackSize.x = 16384;
        mmi->ptMaxTrackSize.y = 16384;
        mmi->ptMaxSize.x      = 16384;
        mmi->ptMaxSize.y      = 16384;
        return res;
    }
    const int lockW = g_lockedClientW.load(std::memory_order_relaxed);
    const int lockH = g_lockedClientH.load(std::memory_order_relaxed);
    if (lockW > 0 && lockH > 0) {
        if (msg == WM_WINDOWPOSCHANGING && lParam) {
            auto* wp = reinterpret_cast<WINDOWPOS*>(lParam);
            if ((wp->flags & SWP_NOSIZE) == 0) {
                RECT adj{0, 0, lockW, lockH};
                const DWORD style   = static_cast<DWORD>(GetWindowLongW(hwnd, GWL_STYLE));
                const DWORD exStyle = static_cast<DWORD>(GetWindowLongW(hwnd, GWL_EXSTYLE));
                AdjustWindowRectEx(&adj, style, FALSE, exStyle);
                const int reqW = adj.right - adj.left;
                const int reqH = adj.bottom - adj.top;
                if (wp->cx > 0 && wp->cx < reqW) wp->cx = reqW;
                if (wp->cy > 0 && wp->cy < reqH) wp->cy = reqH;
            }
        } else if (msg == WM_SIZE && wParam != SIZE_MINIMIZED) {
            const int cw = static_cast<int>(LOWORD(lParam));
            const int ch = static_cast<int>(HIWORD(lParam));
            if (cw != lockW || ch != lockH) {
                static int s_lastBlockedW = 0, s_lastBlockedH = 0;
                if (cw != s_lastBlockedW || ch != s_lastBlockedH) {
                    s_lastBlockedW = cw;
                    s_lastBlockedH = ch;
                    LOG_INFO("DX9DX11Bridge: blocked OS WM_SIZE(%dx%d) shrink to preserve VR render resolution %dx%d.",
                             cw, ch, lockW, lockH);
                }
                return 0;
            }
        } else if (msg == WM_SIZING || msg == WM_EXITSIZEMOVE) {
            return 0;
        }
    }
    if (g_vrLaserActive.load(std::memory_order_relaxed)) {
        switch (msg) {
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP: {
            const int lx = g_vrLaserClientX.load(std::memory_order_relaxed);
            const int ly = g_vrLaserClientY.load(std::memory_order_relaxed);
            lParam = MAKELPARAM(static_cast<short>(lx), static_cast<short>(ly));
            break;
        }
        default:
            break;
        }
    }
    return orig ? CallWindowProcW(orig, hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

BOOL WINAPI Detour_GetClientRect(HWND hWnd, LPRECT lpRect) {
    const BOOL ok = g_origGetClientRect ? g_origGetClientRect(hWnd, lpRect) : FALSE;
    if (!ok || !lpRect) return ok;

    const HWND gameWnd = g_gameWindow.load(std::memory_order_relaxed);
    if (gameWnd && hWnd == gameWnd && !IsIconic(hWnd)) {
        const int lockW = g_lockedClientW.load(std::memory_order_relaxed);
        const int lockH = g_lockedClientH.load(std::memory_order_relaxed);
        const int bbW   = g_d3d9BackBufferW.load(std::memory_order_relaxed);
        const int bbH   = g_d3d9BackBufferH.load(std::memory_order_relaxed);
        if (lockW >= 640 && lockH >= 640 && bbW >= lockW && bbH >= lockH) {
            const uintptr_t ret = reinterpret_cast<uintptr_t>(_ReturnAddress());
            if (g_exeBase != 0 && ret >= g_exeBase && ret < g_exeEnd) {
                static int s_lastLogW = 0, s_lastLogH = 0;
                if (lpRect->right != lockW || lpRect->bottom != lockH) {
                    if (s_lastLogW != lockW || s_lastLogH != lockH) {
                        s_lastLogW = lockW;
                        s_lastLogH = lockH;
                        LOG_INFO("DX9DX11Bridge: GetClientRect(gameWnd) overridden for UE3 (%ldx%ld -> %dx%d) so WindowsViewport::Tick keeps full VR resolution.",
                                 lpRect->right - lpRect->left, lpRect->bottom - lpRect->top, lockW, lockH);
                    }
                    lpRect->left   = 0;
                    lpRect->top    = 0;
                    lpRect->right  = lockW;
                    lpRect->bottom = lockH;
                }
            }
        }
    }
    return ok;
}

void EnsureGetClientRectHooked() {
    if (g_getClientRectHooked.load(std::memory_order_relaxed)) return;
    HMODULE exeMod = GetModuleHandleW(nullptr);
    if (exeMod) {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(exeMod);
        if (dos->e_magic == IMAGE_DOS_SIGNATURE) {
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
                reinterpret_cast<const uint8_t*>(exeMod) + dos->e_lfanew);
            if (nt->Signature == IMAGE_NT_SIGNATURE) {
                g_exeBase = reinterpret_cast<uintptr_t>(exeMod);
                g_exeEnd  = g_exeBase + nt->OptionalHeader.SizeOfImage;
            }
        }
    }
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32) return;
    if (void* tgt = reinterpret_cast<void*>(GetProcAddress(user32, "GetClientRect"))) {
        MH_Initialize();
        if (MH_CreateHook(tgt, reinterpret_cast<void*>(&Detour_GetClientRect),
                          reinterpret_cast<void**>(&g_origGetClientRect)) == MH_OK) {
            MH_EnableHook(tgt);
            g_getClientRectHooked.store(true, std::memory_order_release);
            LOG_INFO("DX9DX11Bridge: hooked user32!GetClientRect for UE3 (exe=0x%08lX..0x%08lX).",
                     static_cast<unsigned long>(g_exeBase), static_cast<unsigned long>(g_exeEnd));
        }
    }
}

void InstallGameWindowSubclass(HWND hwnd) {
    EnsureGetClientRectHooked();
    if (!hwnd || !IsWindow(hwnd)) return;
    HWND prev = g_subclassedWindow.load(std::memory_order_relaxed);
    if (prev == hwnd) return;
    if (prev && IsWindow(prev) && g_origGameWndProc) {
        SetWindowLongPtrW(prev, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_origGameWndProc));
    }
    LONG_PTR oldProc = SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&Detour_GameWndProc));
    if (oldProc && oldProc != reinterpret_cast<LONG_PTR>(&Detour_GameWndProc)) {
        g_origGameWndProc = reinterpret_cast<WNDPROC>(oldProc);
        g_subclassedWindow.store(hwnd, std::memory_order_release);
        LOG_INFO("DX9DX11Bridge: subclassed game window %p (WM_GETMINMAXINFO unclamped for super-monitor VR resolutions).",
                 static_cast<void*>(hwnd));
    }
}

HRESULT STDMETHODCALLTYPE Detour_SetSamplerState(IDirect3DDevice9* dev,
                                                 DWORD Sampler,
                                                 D3DSAMPLERSTATETYPE Type,
                                                 DWORD Value) {
    if (Sampler < 16) {
        if (Type == D3DSAMP_MIPFILTER && Value == D3DTEXF_POINT) {
            // ASAMUSystemSettings.ini leaves MipFilter=Point on all TEXTUREGROUP_*; promote to trilinear.
            Value = D3DTEXF_LINEAR;
        } else if (Type == D3DSAMP_MAXANISOTROPY && Value >= 1 && Value < 16) {
            Value = 16;
        } else if (Type == D3DSAMP_MIPMAPLODBIAS) {
            float bias = 0.0f;
            std::memcpy(&bias, &Value, sizeof(float));
            if (bias >= 0.0f && bias < 4.0f) {
                const float sharper = -0.25f;
                std::memcpy(&Value, &sharper, sizeof(DWORD));
            }
        }
    }
    return g_origSetSamplerState(dev, Sampler, Type, Value);
}

DX9DX11Bridge g_bridgeInstance;

HRESULT STDMETHODCALLTYPE Detour_BeginScene(IDirect3DDevice9* dev) {
    GetDX9DX11Bridge().ResolvePendingReadback(dev);
    return g_origBeginScene(dev);
}

HRESULT STDMETHODCALLTYPE Detour_EndScene(IDirect3DDevice9* dev) {
    uint64_t count = ++g_endSceneCalls;
    if (count == 1) {
        LOG_INFO("DX9DX11Bridge: intercepted first IDirect3DDevice9::EndScene (dev=%p)", static_cast<void*>(dev));
        GetDX9DX11Bridge().BindD3D9Device(dev);
    }
    return g_origEndScene(dev);
}

HRESULT STDMETHODCALLTYPE Detour_Present(IDirect3DDevice9* dev,
                                         const RECT* pSourceRect,
                                         const RECT* pDestRect,
                                         HWND hDestWindowOverride,
                                         const RGNDATA* pDirtyRegion) {
    uint64_t count = ++g_presentCalls;
    if (count == 1) {
        LOG_INFO("DX9DX11Bridge: intercepted first IDirect3DDevice9::Present (dev=%p)", static_cast<void*>(dev));
    }

    const auto& cfg = samu::config::Get();
    uint64_t capturedSampleId = 0;
    int      capturedEye      = -1;
    bool     capturedTagged   = false;
    if (cfg.enableStereo) {
        if (!GetDX9DX11Bridge().IsD3D11Ready()) {
            GetDX9DX11Bridge().EnsureD3D11Resources(1440, 1440);
        }
        if (auto provider = g_tagProvider.load(std::memory_order_acquire)) {
            capturedTagged = provider(capturedSampleId, capturedEye);
        }
        if (!capturedTagged) capturedEye = -1;
        const int slot = (capturedEye == 1) ? 1 : 0;
        GetDX9DX11Bridge().CaptureFrameFromD3D9(dev, slot, capturedTagged, capturedSampleId, capturedEye, pSourceRect);
    }

    HRESULT hr = g_origPresent(dev, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion);

    if (cfg.enableStereo) {
        GetDX9DX11Bridge().CompleteFrameAndPaceToOpenXR(dev, capturedTagged ? capturedSampleId : 0, capturedEye);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Detour_Reset(IDirect3DDevice9* dev,
                                       D3DPRESENT_PARAMETERS* pPresentationParameters) {
    LOG_INFO("DX9DX11Bridge: IDirect3DDevice9::Reset called (dev=%p, %ux%u); releasing D3D9 stereo surfaces.",
             static_cast<void*>(dev),
             pPresentationParameters ? pPresentationParameters->BackBufferWidth : 0,
             pPresentationParameters ? pPresentationParameters->BackBufferHeight : 0);
    ApplyVSyncOverride(pPresentationParameters, "Reset");
    GetDX9DX11Bridge().ReleaseD3D9Resources();

    HRESULT hr = E_FAIL;
    IDirect3DDevice9Ex* devEx = nullptr;
    if (dev && SUCCEEDED(dev->QueryInterface(__uuidof(IDirect3DDevice9Ex), reinterpret_cast<void**>(&devEx))) && devEx) {
        D3DDISPLAYMODEEX fsMode{};
        D3DDISPLAYMODEEX* pFsMode = d3d9ex::BuildFullscreenDisplayMode(pPresentationParameters, fsMode);
        hr = devEx->ResetEx(pPresentationParameters, pFsMode);
        devEx->Release();
        if (FAILED(hr)) {
            LOG_WARN("DX9DX11Bridge: IDirect3DDevice9Ex::ResetEx failed hr=0x%08lX", static_cast<unsigned long>(hr));
        }
    } else {
        hr = g_origReset(dev, pPresentationParameters);
    }

    if (SUCCEEDED(hr)) {
        if (pPresentationParameters && pPresentationParameters->BackBufferWidth > 0 && pPresentationParameters->BackBufferHeight > 0) {
            g_d3d9BackBufferW.store(static_cast<int>(pPresentationParameters->BackBufferWidth), std::memory_order_relaxed);
            g_d3d9BackBufferH.store(static_cast<int>(pPresentationParameters->BackBufferHeight), std::memory_order_relaxed);
        }
        GetDX9DX11Bridge().BindD3D9Device(dev);
    }
    return hr;
}

void InstallDeviceHooks(IDirect3DDevice9* dev) {
    if (!dev || g_d3d9DeviceHooked.load(std::memory_order_relaxed)) return;

    void** vtbl = *reinterpret_cast<void***>(dev);
    if (!vtbl) return;

    MH_Initialize();

    // IDirect3DDevice9 vtable indices:
    //   16 = Reset
    //   17 = Present
    //   41 = BeginScene
    //   42 = EndScene
    //   69 = SetSamplerState
    g_targetBeginScene      = vtbl[41];
    g_targetReset           = vtbl[16];
    g_targetPresent         = vtbl[17];
    g_targetEndScene        = vtbl[42];
    g_targetSetSamplerState = vtbl[69];

    MH_STATUS s1 = MH_CreateHook(g_targetEndScene, reinterpret_cast<LPVOID>(&Detour_EndScene),
                                 reinterpret_cast<LPVOID*>(&g_origEndScene));
    MH_STATUS s2 = MH_CreateHook(g_targetPresent, reinterpret_cast<LPVOID>(&Detour_Present),
                                 reinterpret_cast<LPVOID*>(&g_origPresent));
    MH_STATUS s3 = MH_CreateHook(g_targetReset, reinterpret_cast<LPVOID>(&Detour_Reset),
                                 reinterpret_cast<LPVOID*>(&g_origReset));
    MH_STATUS s0 = MH_CreateHook(g_targetBeginScene, reinterpret_cast<LPVOID>(&Detour_BeginScene),
                                 reinterpret_cast<LPVOID*>(&g_origBeginScene));
    MH_STATUS s4 = MH_CreateHook(g_targetSetSamplerState, reinterpret_cast<LPVOID>(&Detour_SetSamplerState),
                                 reinterpret_cast<LPVOID*>(&g_origSetSamplerState));
    if (s0 == MH_OK) MH_EnableHook(g_targetBeginScene);
    if (s1 == MH_OK) MH_EnableHook(g_targetEndScene);
    if (s2 == MH_OK) MH_EnableHook(g_targetPresent);
    if (s3 == MH_OK) MH_EnableHook(g_targetReset);
    if (s4 == MH_OK) MH_EnableHook(g_targetSetSamplerState);

    g_d3d9DeviceHooked.store(true, std::memory_order_release);
    LOG_INFO("DX9DX11Bridge: hooked IDirect3DDevice9 (%p): EndScene=%p (st=%d), Present=%p (st=%d), Reset=%p (st=%d), SetSamplerState=%p (st=%d)",
             static_cast<void*>(dev), g_targetEndScene, static_cast<int>(s1),
             g_targetPresent, static_cast<int>(s2), g_targetReset, static_cast<int>(s3),
             g_targetSetSamplerState, static_cast<int>(s4));
}

HRESULT STDMETHODCALLTYPE Detour_CreateDevice(IDirect3D9* d3d9,
                                              UINT Adapter,
                                              D3DDEVTYPE DeviceType,
                                              HWND hFocusWindow,
                                              DWORD BehaviorFlags,
                                              D3DPRESENT_PARAMETERS* pPresentationParameters,
                                              IDirect3DDevice9** ppReturnedDeviceInterface) {
    BehaviorFlags |= D3DCREATE_MULTITHREADED;
    ApplyVSyncOverride(pPresentationParameters, "CreateDevice");

    // Upgrade to IDirect3D9Ex::CreateDeviceEx + D3D9ExShim (D3DPOOL_MANAGED emulation) for zero-copy WDDM sharing.
    HRESULT hr = E_FAIL;
    bool usedEx = false;
    IDirect3D9Ex* d3d9Ex = nullptr;
    if (d3d9 && SUCCEEDED(d3d9->QueryInterface(__uuidof(IDirect3D9Ex), reinterpret_cast<void**>(&d3d9Ex))) && d3d9Ex) {
        LUID targetLuid{};
        if (GetTargetAdapterLuid(targetLuid)) {
            LUID curLuid{};
            if (SUCCEEDED(d3d9Ex->GetAdapterLUID(Adapter, &curLuid)) &&
                std::memcmp(&curLuid, &targetLuid, sizeof(LUID)) != 0) {
                const UINT count = d3d9Ex->GetAdapterCount();
                for (UINT a = 0; a < count; ++a) {
                    LUID cand{};
                    if (SUCCEEDED(d3d9Ex->GetAdapterLUID(a, &cand)) &&
                        std::memcmp(&cand, &targetLuid, sizeof(LUID)) == 0) {
                        LOG_INFO("DX9DX11Bridge: switching D3D9Ex Adapter %u -> %u to match OpenXR GPU LUID.", Adapter, a);
                        Adapter = a;
                        break;
                    }
                }
            }
        }
        D3DDISPLAYMODEEX fsMode{};
        D3DDISPLAYMODEEX* pFsMode = d3d9ex::BuildFullscreenDisplayMode(pPresentationParameters, fsMode);
        IDirect3DDevice9Ex* devEx = nullptr;
        hr = d3d9Ex->CreateDeviceEx(Adapter, DeviceType, hFocusWindow, BehaviorFlags,
                                    pPresentationParameters, pFsMode, &devEx);
        d3d9Ex->Release();
        if (SUCCEEDED(hr) && devEx) {
            d3d9ex::InstallManagedPoolShim(devEx);
            if (ppReturnedDeviceInterface) *ppReturnedDeviceInterface = devEx;
            usedEx = true;
        } else {
            LOG_WARN("DX9DX11Bridge: IDirect3D9Ex::CreateDeviceEx failed hr=0x%08lX; falling back to CreateDevice.",
                     static_cast<unsigned long>(hr));
        }
    }

    if (!usedEx) {
        hr = g_origCreateDevice(d3d9, Adapter, DeviceType, hFocusWindow,
                                BehaviorFlags, pPresentationParameters, ppReturnedDeviceInterface);
        if (SUCCEEDED(hr) && ppReturnedDeviceInterface && *ppReturnedDeviceInterface) {
            IDirect3DDevice9Ex* devEx = nullptr;
            if (SUCCEEDED((*ppReturnedDeviceInterface)->QueryInterface(__uuidof(IDirect3DDevice9Ex),
                                                                       reinterpret_cast<void**>(&devEx))) && devEx) {
                d3d9ex::InstallManagedPoolShim(devEx);
                devEx->Release();
            }
        }
    }

    LOG_INFO("DX9DX11Bridge: %s(Adapter=%u, Type=%d, HWND=%p, Flags=0x%08lX, %ux%u) -> hr=0x%08lX dev=%p",
             usedEx ? "IDirect3D9Ex::CreateDeviceEx" : "IDirect3D9::CreateDevice",
             Adapter, static_cast<int>(DeviceType), static_cast<void*>(hFocusWindow), BehaviorFlags,
             pPresentationParameters ? pPresentationParameters->BackBufferWidth : 0,
             pPresentationParameters ? pPresentationParameters->BackBufferHeight : 0,
             static_cast<unsigned long>(hr),
             (SUCCEEDED(hr) && ppReturnedDeviceInterface) ? static_cast<void*>(*ppReturnedDeviceInterface) : nullptr);

    if (SUCCEEDED(hr) && ppReturnedDeviceInterface && *ppReturnedDeviceInterface) {
        if (pPresentationParameters && pPresentationParameters->BackBufferWidth > 0 && pPresentationParameters->BackBufferHeight > 0) {
            g_d3d9BackBufferW.store(static_cast<int>(pPresentationParameters->BackBufferWidth), std::memory_order_relaxed);
            g_d3d9BackBufferH.store(static_cast<int>(pPresentationParameters->BackBufferHeight), std::memory_order_relaxed);
        }
        HWND wnd = (pPresentationParameters && pPresentationParameters->hDeviceWindow)
                       ? pPresentationParameters->hDeviceWindow : hFocusWindow;
        g_gameWindow.store(wnd, std::memory_order_relaxed);
        InstallGameWindowSubclass(wnd);
        InstallDeviceHooks(*ppReturnedDeviceInterface);
        GetDX9DX11Bridge().RecordD3D9Device(*ppReturnedDeviceInterface);
    }
    return hr;
}

} // namespace

DX9DX11Bridge& GetDX9DX11Bridge() {
    return g_bridgeInstance;
}

DX9DX11Bridge::~DX9DX11Bridge() {
    if (!g_processTerminating.load(std::memory_order_acquire)) {
        Shutdown();
    }
}

void DX9DX11Bridge::NotifyProcessTerminating() {
    g_processTerminating.store(true, std::memory_order_release);
    g_xrPaceCv.notify_all();
}

void DX9DX11Bridge::OnDirect3DCreate9(IDirect3D9* d3d9) {
    if (!d3d9 || g_d3d9CreateHooked.load(std::memory_order_relaxed)) return;

    void** vtbl = *reinterpret_cast<void***>(d3d9);
    if (!vtbl) return;

    MH_Initialize();

    // IDirect3D9::CreateDevice is at vtable index 16.
    g_targetCreateDevice = vtbl[16];
    MH_STATUS st = MH_CreateHook(g_targetCreateDevice,
                                 reinterpret_cast<LPVOID>(&Detour_CreateDevice),
                                 reinterpret_cast<LPVOID*>(&g_origCreateDevice));
    if (st == MH_OK) {
        st = MH_EnableHook(g_targetCreateDevice);
    }
    if (st == MH_OK) {
        g_d3d9CreateHooked.store(true, std::memory_order_release);
        LOG_INFO("DX9DX11Bridge: hooked IDirect3D9::CreateDevice @ %p (trampoline=%p)",
                 g_targetCreateDevice, reinterpret_cast<void*>(g_origCreateDevice));
    } else {
        LOG_WARN("DX9DX11Bridge: MH_CreateHook/EnableHook(IDirect3D9::CreateDevice @ %p) returned %d",
                 g_targetCreateDevice, static_cast<int>(st));
    }
}

void DX9DX11Bridge::SetTargetAdapterLuid(LUID luid) {
    std::lock_guard lock(g_targetLuidMutex);
    g_targetLuid    = luid;
    g_hasTargetLuid = true;
}

HWND DX9DX11Bridge::GameWindow() {
    return g_gameWindow.load(std::memory_order_relaxed);
}

void DX9DX11Bridge::SetVrLaserClientPos(bool active, int clientX, int clientY) {
    g_vrLaserClientX.store(clientX, std::memory_order_relaxed);
    g_vrLaserClientY.store(clientY, std::memory_order_relaxed);
    g_vrLaserActive.store(active, std::memory_order_release);
}

void DX9DX11Bridge::SetLockedClientResolution(int width, int height) {
    g_lockedClientW.store(width, std::memory_order_relaxed);
    g_lockedClientH.store(height, std::memory_order_relaxed);
}

void DX9DX11Bridge::SetMonoReticleOverlay(const ReticleOverlay& ov) {
    std::lock_guard lock(m_mutex);
    m_reticleOverlay = ov;
}

void DX9DX11Bridge::SetEyeGazeOverlay(const EyeGazeOverlay& gz) {
    std::lock_guard lock(m_mutex);
    m_eyeGazeOverlay = gz;
}

void DX9DX11Bridge::NotifyOpenXRPosePublished(uint64_t sampleId, bool pacingActive) {
    {
        std::lock_guard lock(g_xrPaceMutex);
        g_latestXrSampleId = sampleId;
        g_xrPacingActive   = pacingActive;
    }
    g_xrPaceCv.notify_all();
}

void DX9DX11Bridge::PollCompletedZeroCopySlotsLocked() {
    if (!m_usingZeroCopyHandles) return;
    for (int i = 0; i < kBridgeSlots; ++i) {
        if (!m_slotInFlight[i]) continue;
        bool done = true;
        if (m_d3d9EventQuery[i]) {
            HRESULT qhr = m_d3d9EventQuery[i]->GetData(nullptr, 0, 0);
            done = (qhr != S_FALSE);
        }
        if (done) {
            m_slotInFlight[i] = false;
            m_slotInfo[i]     = m_inFlightInfo[i];
            if (m_slotInfo[i].eye < 0 &&
                m_slotInfo[i].serial >= m_slotInfo[m_monoReadySlot].serial) {
                m_monoReadySlot = i;
            }
        }
    }
}

void DX9DX11Bridge::CompleteFrameAndPaceToOpenXR(IDirect3DDevice9* /*d3d9Dev*/, uint64_t presentedSampleId, int eye) {
    // 1. In zero-copy D3D9Ex mode, promote the just-submitted StretchRect as soon as the GPU finishes it
    //    (typically ~1-2.5 ms) so D3D11/OpenXR ONLY ever reads a 100% GPU-completed surface whose pixels
    //    match its tagged pose (eliminates cross-API GPU race & head-turn reprojection stutter).
    const auto waitStart = std::chrono::steady_clock::now();
    for (;;) {
        bool anyInFlight = false;
        {
            std::lock_guard lock(m_mutex);
            if (!m_usingZeroCopyHandles) break;
            PollCompletedZeroCopySlotsLocked();
            for (int i = 0; i < kBridgeSlots; ++i) {
                if (m_slotInFlight[i]) { anyInFlight = true; break; }
            }
        }
        if (!anyInFlight) break;
        if (std::chrono::steady_clock::now() - waitStart >= std::chrono::milliseconds(8)) break;
        SwitchToThread();
    }

    // 2. Pace UE3 1:1 to OpenXR's HMD refresh rate (90 Hz) in Mono VR mode: if UE3 finished this frame
    //    before OpenXR's next xrWaitFrame pose arrived, wait until the fresh pose arrives (<= 11 ms cap).
    //    Prevents 120 Hz-vs-90 Hz beat judder, duplicate stale-pose frames, and GPU contention with SteamVR.
    if (eye < 0 && presentedSampleId != 0 && samu::config::Get().syncToOpenXR && samu::config::GetStereoMode() == 0) {
        std::unique_lock lock(g_xrPaceMutex);
        if (g_xrPacingActive && g_latestXrSampleId <= presentedSampleId) {
            g_xrPaceCv.wait_for(lock, std::chrono::milliseconds(11), [&] {
                return !g_xrPacingActive || g_latestXrSampleId > presentedSampleId ||
                       g_processTerminating.load(std::memory_order_relaxed);
            });
        }
    }
}

void DX9DX11Bridge::ResolvePendingReadback(IDirect3DDevice9* d3d9Dev) {
    std::lock_guard lock(m_mutex);
    PollCompletedZeroCopySlotsLocked();
    ResolvePendingReadbackLocked(d3d9Dev);
}

void DX9DX11Bridge::ResolvePendingReadbackLocked(IDirect3DDevice9* d3d9Dev) {
    const int slot = m_pendingSlot;
    if (slot < 0 || slot > 1) return;
    m_pendingSlot = -1;
    if (!d3d9Dev || !m_d3d9SharedSurf[slot] || !m_d3d9SysMemSurf[slot] || !m_d3d11Ctx || !m_d3d11SharedTex[slot]) return;
    if (SUCCEEDED(d3d9Dev->GetRenderTargetData(m_d3d9SharedSurf[slot], m_d3d9SysMemSurf[slot]))) {
        D3DLOCKED_RECT locked{};
        if (SUCCEEDED(m_d3d9SysMemSurf[slot]->LockRect(&locked, nullptr, D3DLOCK_READONLY))) {
            m_d3d11Ctx->UpdateSubresource(m_d3d11SharedTex[slot], 0, nullptr,
                                          locked.pBits, static_cast<UINT>(locked.Pitch), 0);
            m_d3d9SysMemSurf[slot]->UnlockRect();
            m_slotInfo[slot] = m_pendingInfo;   // publish only once the pixels are in the D3D11 texture
        }
    }
}

void DX9DX11Bridge::SetFrameTagProvider(FrameTagProvider provider) {
    g_tagProvider.store(provider, std::memory_order_release);
}

void DX9DX11Bridge::BindOpenXRManager(OpenXRManager* xrMgr) {
    g_boundXrManager.store(xrMgr, std::memory_order_release);
}

bool DX9DX11Bridge::CreateSharedTexturesLocked(uint32_t width, uint32_t height) {
    if (!m_d3d11Dev || !m_d3d11Ctx || width == 0 || height == 0) return false;

    for (int eye = 0; eye < kBridgeSlots; ++eye) {
        SafeRelease(m_sharedSrv[eye]);
        SafeRelease(m_d3d11SharedTex[eye]);
        m_sharedHandles[eye] = nullptr;
        SafeRelease(m_d3d9SharedSurf[eye]);
        SafeRelease(m_d3d9SharedTex[eye]);
        SafeRelease(m_d3d9SysMemSurf[eye]);
        SafeRelease(m_d3d9EventQuery[eye]);
        m_slotInFlight[eye] = false;
        m_slotInfo[eye]     = SlotInfo{};
        m_inFlightInfo[eye] = SlotInfo{};
    }
    m_monoReadySlot     = 0;
    m_monoLastReadSlot  = -1;
    m_monoLastWriteSlot = 0;
    m_pendingSlot       = -1;
    m_lastBindFailMs    = 0;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width              = width;
    desc.Height             = height;
    desc.MipLevels          = 1;
    desc.ArraySize          = 1;
    desc.Format             = DXGI_FORMAT_B8G8R8A8_UNORM; // Matches D3DFMT_A8R8G8B8
    desc.SampleDesc.Count   = 1;
    desc.SampleDesc.Quality = 0;
    desc.Usage              = D3D11_USAGE_DEFAULT;
    desc.BindFlags          = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags     = 0;
    desc.MiscFlags          = D3D11_RESOURCE_MISC_SHARED;

    D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format              = DXGI_FORMAT_B8G8R8A8_UNORM;
    srvd.ViewDimension       = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvd.Texture2D.MipLevels = 1;

    for (int eye = 0; eye < kBridgeSlots; ++eye) {
        HRESULT hr = m_d3d11Dev->CreateTexture2D(&desc, nullptr, &m_d3d11SharedTex[eye]);
        if (FAILED(hr) || !m_d3d11SharedTex[eye]) {
            LOG_ERROR("DX9DX11Bridge: CreateTexture2D(shared slot=%d, %ux%u) failed hr=0x%08lX",
                      eye, width, height, static_cast<unsigned long>(hr));
            return false;
        }

        IDXGIResource* dxgiRes = nullptr;
        hr = m_d3d11SharedTex[eye]->QueryInterface(__uuidof(IDXGIResource), reinterpret_cast<void**>(&dxgiRes));
        if (SUCCEEDED(hr) && dxgiRes) {
            hr = dxgiRes->GetSharedHandle(&m_sharedHandles[eye]);
            SafeRelease(dxgiRes);
        }
        if (FAILED(hr) || !m_sharedHandles[eye]) {
            LOG_WARN("DX9DX11Bridge: GetSharedHandle(slot=%d) failed hr=0x%08lX", eye, static_cast<unsigned long>(hr));
        }

        m_d3d11Dev->CreateShaderResourceView(m_d3d11SharedTex[eye], &srvd, &m_sharedSrv[eye]);

        ID3D11RenderTargetView* rtv = nullptr;
        if (SUCCEEDED(m_d3d11Dev->CreateRenderTargetView(m_d3d11SharedTex[eye], nullptr, &rtv)) && rtv) {
            const float clearColor[4] = {0.04f, 0.06f, 0.10f, 1.0f};
            m_d3d11Ctx->ClearRenderTargetView(rtv, clearColor);
            SafeRelease(rtv);
        }
    }

    m_sharedWidth  = width;
    m_sharedHeight = height;
    LOG_INFO("DX9DX11Bridge: D3D11 triple-buffered shared capture textures ready (%ux%u BGRA8, handles=%p/%p/%p)",
             width, height, m_sharedHandles[0], m_sharedHandles[1], m_sharedHandles[2]);
    return true;
}

bool DX9DX11Bridge::InitializeD3D11Resources(ID3D11Device* d3d11Dev,
                                             ID3D11DeviceContext* d3d11Ctx,
                                             uint32_t eyeWidth,
                                             uint32_t eyeHeight) {
    std::lock_guard lock(m_mutex);
    if (!d3d11Dev || !d3d11Ctx || eyeWidth == 0 || eyeHeight == 0) return false;

    ReleaseSharpenPipelineLocked();
    m_d3d11Dev  = d3d11Dev;
    m_d3d11Ctx  = d3d11Ctx;
    m_eyeWidth  = eyeWidth;
    m_eyeHeight = eyeHeight;

    if (!CreateSharedTexturesLocked(eyeWidth, eyeHeight)) {
        return false;
    }
    InitSharpenPipelineLocked();
    return true;
}

bool DX9DX11Bridge::EnsureD3D11Resources(uint32_t eyeWidth, uint32_t eyeHeight) {
    if (IsD3D11Ready()) return true;

    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL got{};
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                   levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
                                   &dev, &got, &ctx);
    if (FAILED(hr) || !dev || !ctx) {
        LOG_ERROR("DX9DX11Bridge: EnsureD3D11Resources D3D11CreateDevice failed hr=0x%08lX",
                  static_cast<unsigned long>(hr));
        SafeRelease(ctx);
        SafeRelease(dev);
        return false;
    }

    SafeRelease(m_ownedD3d11Ctx);
    SafeRelease(m_ownedD3d11Dev);
    m_ownedD3d11Dev = dev;
    m_ownedD3d11Ctx = ctx;

    return InitializeD3D11Resources(m_ownedD3d11Dev, m_ownedD3d11Ctx, eyeWidth, eyeHeight);
}

bool DX9DX11Bridge::BindD3D9Device(IDirect3DDevice9* d3d9Dev) {
    std::lock_guard lock(m_mutex);
    return BindD3D9DeviceLocked(d3d9Dev);
}

bool DX9DX11Bridge::BindD3D9DeviceLocked(IDirect3DDevice9* d3d9Dev) {
    if (!d3d9Dev) return false;
    m_d3d9Dev = d3d9Dev;

    if (!IsD3D11Ready() || m_sharedWidth == 0 || m_sharedHeight == 0) {
        LOG_INFO("DX9DX11Bridge: recorded D3D9 device %p (will bind stereo surfaces once OpenXR swapchain is ready).",
                 static_cast<void*>(d3d9Dev));
        return true;
    }

    const int neededSlots = (samu::config::GetStereoMode() == 1) ? 2 : 1;
    if (m_d3d9SharedSurf[0] && (neededSlots < 2 || m_d3d9SharedSurf[1])) {
        return true;
    }

    // Rate-limit bind retries on error so legacy 32-bit E_OUTOFMEMORY never stalls Present every frame.
    const uint64_t nowMs = GetTickCount64();
    if (m_lastBindFailMs != 0 && (nowMs - m_lastBindFailMs) < 3000) {
        return false;
    }

    for (int eye = 0; eye < kBridgeSlots; ++eye) {
        SafeRelease(m_d3d9SharedSurf[eye]);
        SafeRelease(m_d3d9SharedTex[eye]);
        SafeRelease(m_d3d9SysMemSurf[eye]);
        SafeRelease(m_d3d9EventQuery[eye]);
        m_slotInFlight[eye] = false;
    }

    // 1. Try zero-copy WDDM shared HANDLE binding on D3D9Ex first (triple-buffered ring for tear-free Mono + AFR).
    bool sharedOk = true;
    HRESULT lastSharedHr = S_OK;
    for (int eye = 0; eye < kBridgeSlots; ++eye) {
        HANDLE hShared = m_sharedHandles[eye];
        if (!hShared) {
            sharedOk = false;
            break;
        }
        HRESULT hr = d3d9Dev->CreateTexture(m_sharedWidth, m_sharedHeight, 1,
                                            D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8,
                                            D3DPOOL_DEFAULT, &m_d3d9SharedTex[eye], &hShared);
        if (FAILED(hr) || !m_d3d9SharedTex[eye]) {
            lastSharedHr = hr;
            sharedOk = false;
            break;
        }
        m_d3d9SharedTex[eye]->GetSurfaceLevel(0, &m_d3d9SharedSurf[eye]);
        d3d9Dev->CreateQuery(D3DQUERYTYPE_EVENT, &m_d3d9EventQuery[eye]);
    }

    if (sharedOk && m_d3d9SharedSurf[0] && m_d3d9SharedSurf[1] && m_d3d9SharedSurf[2]) {
        m_usingZeroCopyHandles = true;
        m_lastBindFailMs       = 0;
        m_monoReadySlot        = 0;
        m_monoLastReadSlot     = -1;
        m_monoLastWriteSlot    = 0;
        LOG_INFO("DX9DX11Bridge: bound TRIPLE-BUFFERED ZERO-COPY WDDM D3D9Ex<->D3D11 textures (%ux%u, handles=%p/%p/%p)",
                 m_sharedWidth, m_sharedHeight, m_sharedHandles[0], m_sharedHandles[1], m_sharedHandles[2]);
        return true;
    }

    // 2. Fallback for legacy non-Ex IDirect3DDevice9: allocate only the slots needed (1 in Mono, 2 in AFR)
    //    to conserve 32-bit process virtual address space.
    LOG_WARN("DX9DX11Bridge: zero-copy WDDM shared bind unavailable (hr=0x%08lX); using system-memory fallback.",
             static_cast<unsigned long>(lastSharedHr));
    for (int eye = 0; eye < kBridgeSlots; ++eye) {
        SafeRelease(m_d3d9SharedSurf[eye]);
        SafeRelease(m_d3d9SharedTex[eye]);
        SafeRelease(m_d3d9SysMemSurf[eye]);
        SafeRelease(m_d3d9EventQuery[eye]);
        m_slotInFlight[eye] = false;
    }
    for (int eye = 0; eye < neededSlots; ++eye) {
        HRESULT hr = d3d9Dev->CreateTexture(m_sharedWidth, m_sharedHeight, 1,
                                            D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8,
                                            D3DPOOL_DEFAULT, &m_d3d9SharedTex[eye], nullptr);
        if (FAILED(hr) || !m_d3d9SharedTex[eye]) {
            m_lastBindFailMs = nowMs;
            LOG_ERROR("DX9DX11Bridge: fallback CreateTexture(eye=%d, %ux%u) failed hr=0x%08lX (retrying in 3s)",
                      eye, m_sharedWidth, m_sharedHeight, static_cast<unsigned long>(hr));
            return false;
        }
        m_d3d9SharedTex[eye]->GetSurfaceLevel(0, &m_d3d9SharedSurf[eye]);

        hr = d3d9Dev->CreateOffscreenPlainSurface(m_sharedWidth, m_sharedHeight,
                                                  D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM,
                                                  &m_d3d9SysMemSurf[eye], nullptr);
        if (FAILED(hr) || !m_d3d9SysMemSurf[eye]) {
            m_lastBindFailMs = nowMs;
            LOG_ERROR("DX9DX11Bridge: CreateOffscreenPlainSurface(eye=%d, %ux%u) failed hr=0x%08lX (retrying in 3s)",
                      eye, m_sharedWidth, m_sharedHeight, static_cast<unsigned long>(hr));
            return false;
        }
    }

    m_usingZeroCopyHandles = false;
    m_lastBindFailMs       = 0;
    LOG_INFO("DX9DX11Bridge: bound D3D9 capture surfaces (%ux%u, slots=%d) with system-memory bridge into D3D11.",
             m_sharedWidth, m_sharedHeight, neededSlots);
    return true;
}

bool DX9DX11Bridge::CaptureFrameFromD3D9(IDirect3DDevice9* d3d9Dev, int slot, bool tagged, uint64_t sampleId,
                                         int eye, const RECT* pSourceRect) {
    if (!d3d9Dev || !IsD3D11Ready() || slot < 0 || slot > 1) return false;

    std::lock_guard lock(m_mutex);
    // A frame captured earlier but never resolved (no BeginScene in between): finish/poll it first.
    PollCompletedZeroCopySlotsLocked();
    ResolvePendingReadbackLocked(d3d9Dev);
    IDirect3DSurface9* backBuffer = nullptr;
    if (FAILED(d3d9Dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer)) || !backBuffer) {
        return false;
    }

    D3DSURFACE_DESC bbDesc{};
    backBuffer->GetDesc(&bbDesc);
    const int bbW = static_cast<int>(bbDesc.Width);
    const int bbH = static_cast<int>(bbDesc.Height);

    // UE3 shrinks Viewport/Present pSourceRect without calling Device::Reset whenever the new size fits inside
    // its existing high-water backbuffer. Capture and measure only the presented pSourceRect so we don't copy
    // unrendered pixels or report a mismatched aspect ratio.
    RECT srcRect{0, 0, bbW, bbH};
    bool cropped = false;
    if (pSourceRect &&
        pSourceRect->left >= 0 && pSourceRect->top >= 0 &&
        pSourceRect->right > pSourceRect->left && pSourceRect->bottom > pSourceRect->top &&
        pSourceRect->right <= bbW && pSourceRect->bottom <= bbH &&
        (pSourceRect->right - pSourceRect->left) >= 64 &&
        (pSourceRect->bottom - pSourceRect->top) >= 64) {
        srcRect = *pSourceRect;
        cropped = (srcRect.left != 0 || srcRect.top != 0 || srcRect.right != bbW || srcRect.bottom != bbH);
    }
    const int capW = srcRect.right - srcRect.left;
    const int capH = srcRect.bottom - srcRect.top;

    static int s_lastLogBbW = 0, s_lastLogBbH = 0, s_lastLogCapW = 0, s_lastLogCapH = 0;
    if (bbW != s_lastLogBbW || bbH != s_lastLogBbH || capW != s_lastLogCapW || capH != s_lastLogCapH) {
        s_lastLogBbW = bbW;
        s_lastLogBbH = bbH;
        s_lastLogCapW = capW;
        s_lastLogCapH = capH;
        LOG_INFO("DX9DX11Bridge: capture geometry %dx%d%s (backbuffer %dx%d, pSourceRect=%s)",
                 capW, capH, cropped ? " [cropped]" : "", bbW, bbH,
                 pSourceRect ? "set" : "null");
    }

    m_lastBackBufferW.store(static_cast<uint32_t>(capW), std::memory_order_relaxed);
    m_lastBackBufferH.store(static_cast<uint32_t>(capH), std::memory_order_relaxed);

    // Match the shared capture texture size 1:1 to the game's presented capW x capH so D3D9 StretchRect
    // ALWAYS runs with D3DTEXF_NONE (zero bilinear pre-blurring before D3D11 CAS / resampling).
    if (capW >= 64 && capH >= 64 && capW <= 4096 && capH <= 4096 &&
        (static_cast<uint32_t>(capW) != m_sharedWidth || static_cast<uint32_t>(capH) != m_sharedHeight)) {
        if (!CreateSharedTexturesLocked(static_cast<uint32_t>(capW), static_cast<uint32_t>(capH))) {
            SafeRelease(backBuffer);
            return false;
        }
    }

    if (!m_d3d9SharedSurf[slot]) {
        if (!BindD3D9DeviceLocked(d3d9Dev) || !m_d3d9SharedSurf[slot]) {
            SafeRelease(backBuffer);
            return false;
        }
    }

    // In zero-copy Mono mode, pick a ring slot that is NEITHER the latest GPU-completed ready slot
    // NOR the slot D3D11 most recently submitted a draw from (guarantees zero read/write GPU overlap).
    int writeSlot = slot;
    if (m_usingZeroCopyHandles && eye < 0 && m_d3d9SharedSurf[0] && m_d3d9SharedSurf[1] && m_d3d9SharedSurf[2]) {
        for (int step = 1; step <= kBridgeSlots; ++step) {
            const int cand = (m_monoLastWriteSlot + step) % kBridgeSlots;
            if (cand != m_monoReadySlot && cand != m_monoLastReadSlot) {
                writeSlot = cand;
                break;
            }
        }
        // If our chosen write slot somehow still has an older GPU StretchRect in flight, wait briefly for it.
        if (m_slotInFlight[writeSlot] && m_d3d9EventQuery[writeSlot]) {
            const auto t0 = std::chrono::steady_clock::now();
            while (m_d3d9EventQuery[writeSlot]->GetData(nullptr, 0, D3DGETDATA_FLUSH) == S_FALSE) {
                if (std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(5)) break;
                SwitchToThread();
            }
            m_slotInFlight[writeSlot] = false;
        }
    }

    const D3DTEXTUREFILTERTYPE filter =
        (capW == static_cast<int>(m_sharedWidth) && capH == static_cast<int>(m_sharedHeight))
            ? D3DTEXF_NONE
            : D3DTEXF_LINEAR;
    HRESULT hrSr = d3d9Dev->StretchRect(backBuffer, cropped ? &srcRect : nullptr, m_d3d9SharedSurf[writeSlot], nullptr, filter);
    if (FAILED(hrSr)) {
        static bool s_loggedSrFail = false;
        if (!s_loggedSrFail) {
            s_loggedSrFail = true;
            LOG_WARN("DX9DX11Bridge: StretchRect(cropped=%d, %dx%d -> %ux%u) failed hr=0x%08lX; retrying full backbuffer.",
                     cropped ? 1 : 0, capW, capH, m_sharedWidth, m_sharedHeight, static_cast<unsigned long>(hrSr));
        }
        if (cropped) {
            d3d9Dev->StretchRect(backBuffer, nullptr, m_d3d9SharedSurf[writeSlot], nullptr, D3DTEXF_LINEAR);
        }
    }

    SlotInfo info;
    info.sampleId = sampleId;
    info.serial   = ++m_captureSerial;
    info.eye      = eye;
    info.tagged   = tagged;

    if (m_usingZeroCopyHandles) {
        if (m_d3d9EventQuery[writeSlot]) {
            m_d3d9EventQuery[writeSlot]->Issue(D3DISSUE_END);
            HRESULT qhr = m_d3d9EventQuery[writeSlot]->GetData(nullptr, 0, D3DGETDATA_FLUSH);
            if (qhr != S_FALSE) {
                // Already GPU-complete! Publish immediately.
                m_slotInFlight[writeSlot] = false;
                m_slotInfo[writeSlot]     = info;
                if (eye < 0) m_monoReadySlot = writeSlot;
            } else {
                // Wait for GPU completion in CompleteFrameAndPaceToOpenXR / BeginScene before exposing to D3D11.
                m_inFlightInfo[writeSlot] = info;
                m_slotInFlight[writeSlot] = true;
            }
        } else {
            m_slotInfo[writeSlot] = info;
            if (eye < 0) m_monoReadySlot = writeSlot;
        }
        if (eye < 0) m_monoLastWriteSlot = writeSlot;
    } else {
        // Defer the GPU->CPU copy to the next BeginScene so Present doesn't wait for the GPU to finish.
        m_pendingSlot = writeSlot;
        m_pendingInfo = info;
    }

    // Optional Side-by-Side desktop preview (left slot | right slot) when configured in samu_vr.ini
    if (samu::config::Get().sbsCompanionWindow && bbW >= 2 && bbH >= 2) {
        RECT leftDst{0, 0, bbW / 2, bbH};
        RECT rightDst{bbW / 2, 0, bbW, bbH};
        IDirect3DSurface9* rightSrc = m_slotInfo[1].serial ? m_d3d9SharedSurf[1] : m_d3d9SharedSurf[0];
        d3d9Dev->StretchRect(m_d3d9SharedSurf[0], nullptr, backBuffer, &leftDst, D3DTEXF_LINEAR);
        d3d9Dev->StretchRect(rightSrc, nullptr, backBuffer, &rightDst, D3DTEXF_LINEAR);
    }

    SafeRelease(backBuffer);
    ++g_stereoCaptured;
    return true;
}

void DX9DX11Bridge::RecordD3D9Device(IDirect3DDevice9* d3d9Dev) {
    std::lock_guard lock(m_mutex);
    if (!d3d9Dev) return;
    m_d3d9Dev = d3d9Dev;
    LOG_INFO("DX9DX11Bridge: recorded D3D9 device %p (deferring stereo surface binding to render thread).",
             static_cast<void*>(d3d9Dev));
}

void DX9DX11Bridge::ReleaseSharpenPipelineLocked() {
    m_sharpReady  = false;
    m_sharpTexW   = 0;
    m_sharpTexH   = 0;
    m_sharpTexFmt = DXGI_FORMAT_UNKNOWN;
    SafeRelease(m_sharpCbuf);
    SafeRelease(m_sharpSampler);
    SafeRelease(m_sharpPs);
    SafeRelease(m_sharpVs);
    SafeRelease(m_sharpRtv);
    SafeRelease(m_sharpTex);
    for (int i = 0; i < kBridgeSlots; ++i) {
        SafeRelease(m_sharedSrv[i]);
    }
}

bool DX9DX11Bridge::EnsureSharpTargetLocked(uint32_t width, uint32_t height, DXGI_FORMAT baseFmt) {
    if (!m_d3d11Dev || width == 0 || height == 0) return false;
    if (m_sharpTex && m_sharpRtv && m_sharpTexW == width && m_sharpTexH == height && m_sharpTexFmt == baseFmt) {
        return true;
    }
    SafeRelease(m_sharpRtv);
    SafeRelease(m_sharpTex);
    m_sharpTexW   = 0;
    m_sharpTexH   = 0;
    m_sharpTexFmt = DXGI_FORMAT_UNKNOWN;

    D3D11_TEXTURE2D_DESC td{};
    td.Width            = width;
    td.Height           = height;
    td.MipLevels        = 1;
    td.ArraySize        = 1;
    td.Format           = baseFmt;
    td.SampleDesc.Count = 1;
    td.Usage            = D3D11_USAGE_DEFAULT;
    td.BindFlags        = D3D11_BIND_RENDER_TARGET;
    if (FAILED(m_d3d11Dev->CreateTexture2D(&td, nullptr, &m_sharpTex)) ||
        FAILED(m_d3d11Dev->CreateRenderTargetView(m_sharpTex, nullptr, &m_sharpRtv))) {
        SafeRelease(m_sharpRtv);
        SafeRelease(m_sharpTex);
        return false;
    }
    m_sharpTexW   = width;
    m_sharpTexH   = height;
    m_sharpTexFmt = baseFmt;
    return true;
}

void DX9DX11Bridge::InitSharpenPipelineLocked() {
    m_sharpReady = false;
    SafeRelease(m_sharpCbuf);
    SafeRelease(m_sharpSampler);
    SafeRelease(m_sharpPs);
    SafeRelease(m_sharpVs);
    SafeRelease(m_sharpRtv);
    SafeRelease(m_sharpTex);
    m_sharpTexW   = 0;
    m_sharpTexH   = 0;
    m_sharpTexFmt = DXGI_FORMAT_UNKNOWN;

    if (!m_d3d11Dev || m_eyeWidth == 0 || m_eyeHeight == 0) return;

    HMODULE compMod = GetModuleHandleA("d3dcompiler_47.dll");
    if (!compMod) compMod = LoadLibraryA("d3dcompiler_47.dll");
    if (!compMod) {
        LOG_WARN("DX9DX11Bridge: d3dcompiler_47.dll not found; D3D11 CAS sharpening disabled.");
        return;
    }
    auto fnCompile = reinterpret_cast<pD3DCompile>(GetProcAddress(compMod, "D3DCompile"));
    if (!fnCompile) return;

    static const char* kVsSrc = R"(
        struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
        VSOut VS_Main(uint id : SV_VertexID) {
            VSOut o;
            o.uv = float2((id << 1) & 2, id & 2);
            o.pos = float4(o.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
            return o;
        }
    )";

    // FXAA 3.11 edge anti-aliasing + edge-aware 9-tap FidelityFX CAS + single-pass linear resampling
    // + optional full-native-res 2D analytical SDF hand crosshair (zero stereo separation in Mono mode).
    static const char* kPsSrc = R"(
        Texture2D texSrc : register(t0);
        SamplerState sampLin : register(s0);
        cbuffer SharpenCB : register(b0) {
            float4 Params;       // x=invSrcW, y=invSrcH, z=sharpness, w=reticleVisible
            float4 ReticlePos;   // x=u, y=v, z=invRadU, w=invRadV
            float4 ReticleStyle; // x=lit, y=eyeGazeActive, z=gazeU, w=gazeV
        };

        float luma(float3 c) {
            return dot(c, float3(0.299, 0.587, 0.114));
        }

        float segDist(float2 p, float2 a, float2 b, float ra, float rb) {
            float2 ab = b - a;
            float t = saturate(dot(p - a, ab) / max(dot(ab, ab), 1e-6));
            float2 q = a + ab * t;
            return length(p - q) - lerp(ra, rb, t);
        }

        float4 PS_Main(float4 pos : SV_POSITION, float2 uv : TEXCOORD0) : SV_TARGET {
            float2 rcp = Params.xy;
            float2 dx = float2(rcp.x, 0.0);
            float2 dy = float2(0.0, rcp.y);

            float4 e = texSrc.SampleLevel(sampLin, uv, 0);
            float3 a = texSrc.SampleLevel(sampLin, uv - dx - dy, 0).rgb; // NW
            float3 b = texSrc.SampleLevel(sampLin, uv - dy,      0).rgb; // N
            float3 c = texSrc.SampleLevel(sampLin, uv + dx - dy, 0).rgb; // NE
            float3 d = texSrc.SampleLevel(sampLin, uv - dx,      0).rgb; // W
            float3 f = texSrc.SampleLevel(sampLin, uv + dx,      0).rgb; // E
            float3 g = texSrc.SampleLevel(sampLin, uv - dx + dy, 0).rgb; // SW
            float3 h = texSrc.SampleLevel(sampLin, uv + dy,      0).rgb; // S
            float3 i = texSrc.SampleLevel(sampLin, uv + dx + dy, 0).rgb; // SE

            // Gaze-adaptive foveal weight (when XR_EXT_eye_gaze_interaction is active):
            // 1.0 inside the user's ~28 deg foveal sweet spot -> maximum detail; smoothly tapers to 0.0 in
            // outer periphery -> stronger sub-pixel anti-shimmer and calmer sharpening without any visible ring.
            float gazeActive = ReticleStyle.y;
            float fovea = 1.0;
            if (gazeActive > 0.5) {
                float r = length(uv - ReticleStyle.zw);
                fovea = 1.0 - smoothstep(0.14, 0.36, r);
            }

            // --- Stage 1: FXAA 3.11 quality edge smoothing (eliminates jagged silhouettes & foliage stair-steps) ---
            float lM  = luma(e.rgb);
            float lN  = luma(b); float lS  = luma(h);
            float lW  = luma(d); float lE  = luma(f);
            float lNW = luma(a); float lNE = luma(c);
            float lSW = luma(g); float lSE = luma(i);

            float lMin = min(lM, min(min(lN, lS), min(lW, lE)));
            float lMax = max(lM, max(max(lN, lS), max(lW, lE)));
            float lRange = lMax - lMin;

            float3 aaRgb = e.rgb;
            float edgeBlend = 0.0;
            if (lRange >= max(0.042, lMax * 0.115)) {
                float lNS = lN + lS;
                float lWE = lW + lE;
                float lCornersN = lNW + lNE;
                float lCornersS = lSW + lSE;
                float lCornersW = lNW + lSW;
                float lCornersE = lNE + lSE;

                float edgeH = abs(-2.0 * lW + lCornersW) + abs(-2.0 * lM + lNS) * 2.0 + abs(-2.0 * lE + lCornersE);
                float edgeV = abs(-2.0 * lN + lCornersN) + abs(-2.0 * lM + lWE) * 2.0 + abs(-2.0 * lS + lCornersS);
                bool isHorz = (edgeH >= edgeV);

                float stepLen = isHorz ? rcp.y : rcp.x;
                float lPos = isHorz ? lS : lE;
                float lNeg = isHorz ? lN : lW;
                float gradPos = abs(lPos - lM);
                float gradNeg = abs(lNeg - lM);
                bool isNegSteeper = (gradNeg >= gradPos);
                float gradScaled = 0.25 * max(gradPos, gradNeg);
                float lLocalAvg = 0.5 * ((isNegSteeper ? lNeg : lPos) + lM);
                if (isNegSteeper) stepLen = -stepLen;

                float2 curUv = uv;
                if (isHorz) curUv.y += stepLen * 0.5;
                else        curUv.x += stepLen * 0.5;

                float2 off = isHorz ? float2(rcp.x, 0.0) : float2(0.0, rcp.y);
                float2 uv1 = curUv - off;
                float2 uv2 = curUv + off;
                float lEnd1 = luma(texSrc.SampleLevel(sampLin, uv1, 0).rgb) - lLocalAvg;
                float lEnd2 = luma(texSrc.SampleLevel(sampLin, uv2, 0).rgb) - lLocalAvg;
                bool done1 = abs(lEnd1) >= gradScaled;
                bool done2 = abs(lEnd2) >= gradScaled;

                [unroll]
                for (int s = 0; s < 5; ++s) {
                    if (!done1) {
                        uv1 -= off * (s >= 2 ? 2.0 : 1.0);
                        lEnd1 = luma(texSrc.SampleLevel(sampLin, uv1, 0).rgb) - lLocalAvg;
                        done1 = abs(lEnd1) >= gradScaled;
                    }
                    if (!done2) {
                        uv2 += off * (s >= 2 ? 2.0 : 1.0);
                        lEnd2 = luma(texSrc.SampleLevel(sampLin, uv2, 0).rgb) - lLocalAvg;
                        done2 = abs(lEnd2) >= gradScaled;
                    }
                }

                float dist1 = isHorz ? (uv.x - uv1.x) : (uv.y - uv1.y);
                float dist2 = isHorz ? (uv2.x - uv.x) : (uv2.y - uv.y);
                bool isDir1 = (dist1 < dist2);
                float distMin = min(dist1, dist2);
                float span = max(dist1 + dist2, 1e-5);
                bool goodSpan = ((isDir1 ? lEnd1 : lEnd2) < 0.0) != ((lM - lLocalAvg) < 0.0);
                float edgeOff = goodSpan ? (0.5 - distMin / span) : 0.0;

                // Sub-pixel aliasing filter (tames thin distant foliage/grass/wire shimmer cleanly;
                // subtly stronger in outer periphery when eye tracking is active to eliminate peripheral crawl)
                float lAvg9 = (2.0 * (lNS + lWE) + lCornersN + lCornersS) / 12.0;
                float subA = saturate(abs(lAvg9 - lM) / max(lRange, 1e-4));
                float subB = (-2.0 * subA + 3.0) * subA * subA;
                float subStrength = (gazeActive > 0.5) ? lerp(0.85, 0.50, fovea) : 0.65;
                float subOff = subB * subB * subStrength;

                float finalOff = max(edgeOff, subOff);
                edgeBlend = saturate(finalOff * 1.4);

                float2 aaUv = uv;
                if (isHorz) aaUv.y += finalOff * stepLen;
                else        aaUv.x += finalOff * stepLen;
                aaRgb = texSrc.SampleLevel(sampLin, aaUv, 0).rgb;
            }

            // --- Stage 2: Edge-aware FidelityFX CAS (sharpens textures without re-jaggeding AA'd silhouettes) ---
            float3 outRgb = aaRgb;
            float gazeSharpScale = (gazeActive > 0.5) ? lerp(0.35, 1.12, fovea) : 1.0;
            float effSharp = saturate(Params.z * gazeSharpScale) * (1.0 - edgeBlend * 0.85);
            if (effSharp > 0.005) {
                float3 mn5 = min(min(min(d, aaRgb), min(f, b)), h);
                float3 mn9 = min(mn5, min(min(a, c), min(g, i)));
                float3 mn  = 0.5 * (mn5 + mn9);

                float3 mx5 = max(max(max(d, aaRgb), max(f, b)), h);
                float3 mx9 = max(mx5, max(max(a, c), max(g, i)));
                float3 mx  = 0.5 * (mx5 + mx9);

                float3 amp = saturate(min(mn, 1.0 - mx) / max(mx, float3(1e-4, 1e-4, 1e-4)));
                amp = sqrt(amp);

                float peak = -lerp(0.0, 0.175, effSharp);
                float3 w   = amp * peak;

                float3 crossSum = b + d + f + h;
                float3 diagSum  = a + c + g + i;
                float3 ring     = crossSum * 0.8 + diagSum * 0.2;
                outRgb          = saturate((ring * w + aaRgb) / (1.0 + 4.0 * w));
            }

            // --- Stage 3: Full-native-res 2D analytical vector crosshair (0.00 px L/R disparity in Mono mode) ---
            if (Params.w > 0.5) {
                float2 p = (uv - ReticlePos.xy) * ReticlePos.zw;
                if (abs(p.x) < 1.35 && abs(p.y) < 1.35) {
                    float lit = ReticleStyle.x;
                    float wMain = lerp(0.056, 0.072, lit);
                    float sd = length(p) - lerp(0.105, 0.135, lit);
                    sd = min(sd, segDist(p, float2(-0.60,  0.00), float2( 0.00, -0.56), wMain, wMain));
                    sd = min(sd, segDist(p, float2(-0.60,  0.00), float2( 0.00,  0.56), wMain, wMain));
                    sd = min(sd, segDist(p, float2( 0.00, -0.56), float2( 0.46, -0.14), wMain, wMain * 0.92));
                    sd = min(sd, segDist(p, float2( 0.00,  0.56), float2( 0.46,  0.14), wMain, wMain * 0.92));
                    sd = min(sd, segDist(p, float2( 0.00, -0.56), float2( 0.00, -0.94), wMain * 0.95, 0.014));
                    sd = min(sd, segDist(p, float2( 0.00,  0.56), float2( 0.00,  0.94), wMain * 0.95, 0.014));
                    sd = min(sd, segDist(p, float2( 0.46, -0.14), float2( 0.72, -0.34), wMain * 0.88, 0.014));
                    sd = min(sd, segDist(p, float2( 0.46,  0.14), float2( 0.72,  0.34), wMain * 0.88, 0.014));

                    float aa = max(0.018, length(fwidth(p)) * 0.85);
                    float core = saturate(0.5 - sd / aa);
                    float outline = (sd > 0.0) ? saturate(1.0 - sd / 0.095) * lerp(0.75, 0.88, lit) : 0.0;
                    float glow = (sd > 0.0) ? exp(-sd * lerp(14.0, 9.5, lit)) * lerp(0.22, 0.55, lit) : 0.0;

                    float3 idleCol = lerp(float3(0.32, 0.58, 0.82), float3(0.68, 0.86, 0.98), core);
                    float3 litCol  = lerp(float3(0.18, 0.88, 1.00), float3(0.95, 1.00, 1.00), core);
                    float3 fgCol   = lerp(idleCol, litCol, lit);
                    float3 bgCol   = float3(0.02, 0.06, 0.12);

                    float alpha = saturate(max(core * lerp(0.88, 1.0, lit), max(outline, glow)));
                    float fgMix = saturate(core + glow * 0.65);
                    float3 retCol = lerp(bgCol, fgCol, fgMix);
                    outRgb = lerp(outRgb, retCol, alpha);
                }
            }
            return float4(outRgb, e.a);
        }
    )";

    ID3DBlob* vsBlob = nullptr;
    ID3DBlob* psBlob = nullptr;
    ID3DBlob* errBlob = nullptr;
    HRESULT hr = fnCompile(kVsSrc, std::strlen(kVsSrc), nullptr, nullptr, nullptr, "VS_Main", "vs_4_0", 0, 0, &vsBlob, &errBlob);
    if (FAILED(hr) || !vsBlob) {
        SafeRelease(errBlob);
        SafeRelease(vsBlob);
        return;
    }
    SafeRelease(errBlob);
    hr = fnCompile(kPsSrc, std::strlen(kPsSrc), nullptr, nullptr, nullptr, "PS_Main", "ps_4_0", 0, 0, &psBlob, &errBlob);
    if (FAILED(hr) || !psBlob) {
        SafeRelease(errBlob);
        SafeRelease(vsBlob);
        SafeRelease(psBlob);
        return;
    }
    SafeRelease(errBlob);

    hr = m_d3d11Dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &m_sharpVs);
    if (SUCCEEDED(hr)) {
        hr = m_d3d11Dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &m_sharpPs);
    }
    SafeRelease(vsBlob);
    SafeRelease(psBlob);
    if (FAILED(hr) || !m_sharpVs || !m_sharpPs) { ReleaseSharpenPipelineLocked(); return; }

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    if (FAILED(m_d3d11Dev->CreateSamplerState(&sd, &m_sharpSampler))) {
        ReleaseSharpenPipelineLocked();
        return;
    }

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = 48;
    cbd.Usage = D3D11_USAGE_DEFAULT;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(m_d3d11Dev->CreateBuffer(&cbd, nullptr, &m_sharpCbuf))) {
        ReleaseSharpenPipelineLocked();
        return;
    }

    EnsureSharpTargetLocked(m_eyeWidth, m_eyeHeight, DXGI_FORMAT_B8G8R8A8_UNORM);
    m_sharpReady = true;
    LOG_INFO("DX9DX11Bridge: D3D11 FXAA 3.11 + edge-aware 9-tap FidelityFX CAS + 2D reticle shader ready (%ux%u).",
             m_eyeWidth, m_eyeHeight);
}

bool DX9DX11Bridge::CopySharedEyeToD3D11Texture(int eye, ID3D11Texture2D* dstTex, SlotInfo* outInfo) {
    std::lock_guard lock(m_mutex);
    if (eye < 0 || eye >= 2 || !dstTex || !m_d3d11Ctx) {
        return false;
    }
    // In zero-copy Mono mode, always read from the most recently GPU-completed ring slot (m_monoReadySlot)
    // and pin it as m_monoLastReadSlot so D3D9Ex never overwrites it while D3D11 is sampling it.
    int srcSlot = eye;
    if (eye == 0 && m_usingZeroCopyHandles && samu::config::GetStereoMode() == 0 &&
        m_monoReadySlot >= 0 && m_monoReadySlot < kBridgeSlots) {
        srcSlot = m_monoReadySlot;
        m_monoLastReadSlot = srcSlot;
    }
    if (!m_d3d11SharedTex[srcSlot]) {
        return false;
    }
    D3D11_TEXTURE2D_DESC dstDesc{};
    dstTex->GetDesc(&dstDesc);
    const uint32_t dstW = dstDesc.Width;
    const uint32_t dstH = dstDesc.Height;
    const DXGI_FORMAT baseFmt =
        (dstDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || dstDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
            ? DXGI_FORMAT_R8G8B8A8_UNORM
            : DXGI_FORMAT_B8G8R8A8_UNORM;

    const float sharp = samu::config::GetImageSharpness();
    const bool drawReticle = m_reticleOverlay.visible && (eye == 0);
    // Always run the D3D11 FXAA 3.11 + edge-aware CAS + reticle pass so jagged silhouettes are smoothed every frame.
    if (m_sharpReady && m_sharedSrv[srcSlot] && EnsureSharpTargetLocked(dstW, dstH, baseFmt)) {
        const float invRadU = (m_reticleOverlay.radU > 1e-5f) ? (1.0f / m_reticleOverlay.radU) : 50.0f;
        const float invRadV = (m_reticleOverlay.radV > 1e-5f) ? (1.0f / m_reticleOverlay.radV) : 50.0f;
        const float params[12] = {
            1.0f / static_cast<float>(std::max(1u, m_sharedWidth)),
            1.0f / static_cast<float>(std::max(1u, m_sharedHeight)),
            sharp,
            drawReticle ? 1.0f : 0.0f,
            m_reticleOverlay.u,
            m_reticleOverlay.v,
            invRadU,
            invRadV,
            m_reticleOverlay.lit ? 1.0f : 0.0f,
            m_eyeGazeOverlay.active ? 1.0f : 0.0f,
            m_eyeGazeOverlay.u,
            m_eyeGazeOverlay.v
        };
        m_d3d11Ctx->UpdateSubresource(m_sharpCbuf, 0, nullptr, params, 0, 0);

        D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(dstW), static_cast<float>(dstH), 0.0f, 1.0f};
        m_d3d11Ctx->RSSetViewports(1, &vp);
        m_d3d11Ctx->OMSetRenderTargets(1, &m_sharpRtv, nullptr);
        m_d3d11Ctx->IASetInputLayout(nullptr);
        m_d3d11Ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_d3d11Ctx->VSSetShader(m_sharpVs, nullptr, 0);
        m_d3d11Ctx->PSSetShader(m_sharpPs, nullptr, 0);
        m_d3d11Ctx->PSSetConstantBuffers(0, 1, &m_sharpCbuf);
        m_d3d11Ctx->PSSetShaderResources(0, 1, &m_sharedSrv[srcSlot]);
        m_d3d11Ctx->PSSetSamplers(0, 1, &m_sharpSampler);
        m_d3d11Ctx->Draw(3, 0);

        ID3D11ShaderResourceView* nullSrv = nullptr;
        ID3D11RenderTargetView*   nullRtv = nullptr;
        m_d3d11Ctx->PSSetShaderResources(0, 1, &nullSrv);
        m_d3d11Ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
        m_d3d11Ctx->CopyResource(dstTex, m_sharpTex);
    } else if (m_sharedWidth == dstW && m_sharedHeight == dstH && baseFmt == DXGI_FORMAT_B8G8R8A8_UNORM) {
        m_d3d11Ctx->CopyResource(dstTex, m_d3d11SharedTex[srcSlot]);
    }
    if (outInfo) *outInfo = m_slotInfo[srcSlot];
    return true;
}

void DX9DX11Bridge::ReleaseD3D9Resources() {
    std::lock_guard lock(m_mutex);
    m_pendingSlot       = -1;
    m_monoReadySlot     = 0;
    m_monoLastReadSlot  = -1;
    m_monoLastWriteSlot = 0;
    for (int eye = 0; eye < kBridgeSlots; ++eye) {
        SafeRelease(m_d3d9SharedSurf[eye]);
        SafeRelease(m_d3d9SharedTex[eye]);
        SafeRelease(m_d3d9SysMemSurf[eye]);
        SafeRelease(m_d3d9EventQuery[eye]);
        m_slotInFlight[eye] = false;
    }
}

void DX9DX11Bridge::Shutdown() {
    ReleaseD3D9Resources();
    std::lock_guard lock(m_mutex);
    ReleaseSharpenPipelineLocked();
    for (int eye = 0; eye < kBridgeSlots; ++eye) {
        SafeRelease(m_d3d11SharedTex[eye]);
        m_sharedHandles[eye] = nullptr;
    }
    m_d3d11Dev = nullptr;
    m_d3d11Ctx = nullptr;
    m_d3d9Dev  = nullptr;
    SafeRelease(m_ownedD3d11Ctx);
    SafeRelease(m_ownedD3d11Dev);
}

uint64_t DX9DX11Bridge::TotalEndSceneCalls() {
    return g_endSceneCalls.load(std::memory_order_relaxed);
}

uint64_t DX9DX11Bridge::TotalPresentCalls() {
    return g_presentCalls.load(std::memory_order_relaxed);
}

uint64_t DX9DX11Bridge::TotalStereoFramesCaptured() {
    return g_stereoCaptured.load(std::memory_order_relaxed);
}

} // namespace vr
