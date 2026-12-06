#pragma once
// src/vr_core/DX9DX11Bridge.h
// DirectX 9 to DirectX 11 shared-texture stereo bridge + IDirect3DDevice9 hooks
// (EndScene, Present, Reset) for OpenXR (XR_KHR_D3D11_enable) stereo frame submission.
// Strictly decoupled from src/ue3_bridge/.

#include "vr_core/XrMath.h"

#include <windows.h>
#include <d3d9.h>
#include <d3d11.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace vr {

class OpenXRManager;

class DX9DX11Bridge {
public:
    // Supplies, at Present time, which HMD pose sample (and eye: -1 mono, 0 left, 1 right) the frame being
    // presented was rendered with. Installed by the proxy layer (keeps vr_core decoupled from ue3_bridge).
    using FrameTagProvider = bool (*)(uint64_t& sampleId, int& eye);
    static void SetFrameTagProvider(FrameTagProvider provider);

    // What a captured image slot currently holds.
    struct SlotInfo {
        uint64_t sampleId = 0;     // pose sample the image was rendered with (valid if tagged)
        uint64_t serial   = 0;     // global capture counter value when written (0 = never)
        int      eye      = -1;    // -1 mono, 0 left, 1 right
        bool     tagged   = false;
    };
    static constexpr int kBridgeSlots = 3;

    SlotInfo GetSlotInfo(int slot) const {
        std::lock_guard lock(m_mutex);
        if (slot == 0 && m_usingZeroCopyHandles && m_monoReadySlot >= 0 && m_monoReadySlot < kBridgeSlots) {
            return m_slotInfo[m_monoReadySlot];
        }
        return (slot >= 0 && slot < kBridgeSlots) ? m_slotInfo[slot] : SlotInfo{};
    }
    DX9DX11Bridge() = default;
    ~DX9DX11Bridge();
    DX9DX11Bridge(const DX9DX11Bridge&) = delete;
    DX9DX11Bridge& operator=(const DX9DX11Bridge&) = delete;

    // Hooks IDirect3D9::CreateDevice on a newly created IDirect3D9 instance so we
    // automatically intercept IDirect3DDevice9::EndScene, Present, and Reset.
    static void OnDirect3DCreate9(IDirect3D9* d3d9);

    // Records the DXGI adapter LUID selected by OpenXR so D3D9Ex CreateDeviceEx binds the exact same GPU.
    static void SetTargetAdapterLuid(LUID luid);

    // Binds the active OpenXRManager instance that receives stereo eye textures.
    static void BindOpenXRManager(OpenXRManager* xrMgr);

    // Initializes the D3D11 shared textures (and WDDM shared HANDLEs) on the OpenXR D3D11 device.
    // Can be called even before a D3D9 device exists (creates the D3D11 shared textures + handles immediately).
    bool InitializeD3D11Resources(ID3D11Device* d3d11Dev, ID3D11DeviceContext* d3d11Ctx,
                                  uint32_t eyeWidth, uint32_t eyeHeight);

    // Ensures a hardware D3D11 device + shared stereo textures exist even before OpenXR connects,
    // so IDirect3DDevice9::EndScene / Present can immediately bind and capture stereo frames.
    bool EnsureD3D11Resources(uint32_t eyeWidth = 1440, uint32_t eyeHeight = 1600);

    // Records the newly created IDirect3DDevice9* without allocating render-thread surfaces yet.
    void RecordD3D9Device(IDirect3DDevice9* d3d9Dev);

    // Binds or re-binds the D3D9 side of the shared textures on the render thread.
    bool BindD3D9Device(IDirect3DDevice9* d3d9Dev);

    // Thread-safe copy from the shared eye texture to an acquired OpenXR D3D11 swapchain texture.
    // outInfo (optional) receives the slot's info captured atomically with the copy.
    bool CopySharedEyeToD3D11Texture(int eye, ID3D11Texture2D* dstTex, SlotInfo* outInfo = nullptr);

    // Releases D3D9-side resources on Device::Reset.
    void ReleaseD3D9Resources();
    void Shutdown();
    // Prevents static destructor from acquiring locks / releasing COM into unloading DLLs during ExitProcess.
    static void NotifyProcessTerminating();

    // Captures the active D3D9 backbuffer region (or pSourceRect when smaller than the backbuffer) into
    // image slot `slot` (0 = mono/left, 1 = right in AFR) and records which pose sample / eye rendered it.
    bool CaptureFrameFromD3D9(IDirect3DDevice9* d3d9Dev, int slot, bool tagged, uint64_t sampleId, int eye,
                              const RECT* pSourceRect = nullptr);

    // Sysmem fallback: the GPU->CPU readback of the frame captured at Present is deferred until the next
    // BeginScene (or Present), when the GPU has normally finished it, instead of stalling Present on it.
    // Zero-copy D3D9Ex: polls per-slot EventQueries so completed GPU frames promote immediately.
    void ResolvePendingReadback(IDirect3DDevice9* d3d9Dev);

    // Called immediately after D3D9 Present returns: promotes the just-submitted zero-copy GPU surface
    // once its EventQuery returns S_OK (guaranteeing zero D3D9Ex<->D3D11 race/tearing), and optionally
    // paces UE3 1:1 to OpenXR's xrWaitFrame pose ticks (eliminating 120Hz-vs-90Hz head-turn beat judder).
    void CompleteFrameAndPaceToOpenXR(IDirect3DDevice9* d3d9Dev, uint64_t presentedSampleId, int eye);

    // Called on the OpenXR thread right after publishing a fresh predicted HMD pose to UE3Bridge.
    static void NotifyOpenXRPosePublished(uint64_t sampleId, bool pacingActive);

    // Game window (from IDirect3D9::CreateDevice) for the VR menu pointer.
    static HWND GameWindow();
    // Publishes exact virtual-screen client coordinates for super-monitor VR resolutions so
    // WM_MOUSE* lParam and ScreenToClient cover 100% of a backbuffer taller than the desktop.
    static void SetVrLaserClientPos(bool active, int clientX, int clientY);
    // Locks the subclassed game window against OS/DWM WM_SIZE shrinking back down to desktop work-area
    // height (e.g. 1363px on a 1440p monitor) after UE3 setres has resized the backbuffer to 2160x2160+.
    static void SetLockedClientResolution(int width, int height);

    // 2D-composited analytical vector crosshair drawn directly onto the Mono eye swapchain at full native
    // headset resolution (eliminates binocular double-vision and 256x256 quad blur completely).
    struct ReticleOverlay {
        bool  visible = false;
        bool  lit     = false;
        float u       = 0.5f;
        float v       = 0.5f;
        float radU    = 0.02f;
        float radV    = 0.02f;
    };
    void SetMonoReticleOverlay(const ReticleOverlay& ov);

    // Optional OpenXR eye-gaze UV (XR_EXT_eye_gaze_interaction) for gaze-adaptive sharpening & peripheral anti-shimmer.
    struct EyeGazeOverlay {
        bool  active = false;
        float u      = 0.5f;
        float v      = 0.5f;
    };
    void SetEyeGazeOverlay(const EyeGazeOverlay& gz);

    ID3D11Texture2D* GetEyeTextureD3D11(int eye) const {
        return (eye >= 0 && eye < kBridgeSlots) ? m_d3d11SharedTex[eye] : nullptr;
    }
    HANDLE GetEyeSharedHandle(int eye) const {
        return (eye >= 0 && eye < kBridgeSlots) ? m_sharedHandles[eye] : nullptr;
    }
    uint32_t EyeWidth() const { return m_eyeWidth; }
    uint32_t EyeHeight() const { return m_eyeHeight; }
    bool IsD3D11Ready() const { return m_d3d11SharedTex[0] != nullptr; }
    bool HasD3D9Device() const {
        std::lock_guard lock(m_mutex);
        return m_d3d9Dev != nullptr;
    }
    bool IsZeroCopyWddmShared() const { return m_usingZeroCopyHandles; }

    uint32_t LastBackBufferWidth() const { return m_lastBackBufferW.load(std::memory_order_relaxed); }
    uint32_t LastBackBufferHeight() const { return m_lastBackBufferH.load(std::memory_order_relaxed); }

    // Aspect ratio (height / width) of the most recently captured game backbuffer (default 9:16).
    float LastBackBufferAspectHOverW() const {
        const uint32_t w = m_lastBackBufferW.load(std::memory_order_relaxed);
        const uint32_t h = m_lastBackBufferH.load(std::memory_order_relaxed);
        return (w > 0 && h > 0) ? static_cast<float>(h) / static_cast<float>(w) : 9.0f / 16.0f;
    }

    static uint64_t TotalEndSceneCalls();
    static uint64_t TotalPresentCalls();
    static uint64_t TotalStereoFramesCaptured();

private:
    ID3D11Device*        m_ownedD3d11Dev        = nullptr;
    ID3D11DeviceContext* m_ownedD3d11Ctx        = nullptr;
    ID3D11Device*        m_d3d11Dev             = nullptr;
    ID3D11DeviceContext* m_d3d11Ctx             = nullptr;
    ID3D11Texture2D*     m_d3d11SharedTex[kBridgeSlots] = {nullptr, nullptr, nullptr};
    ID3D11ShaderResourceView* m_sharedSrv[kBridgeSlots] = {nullptr, nullptr, nullptr};
    ID3D11Texture2D*     m_sharpTex             = nullptr;
    ID3D11RenderTargetView* m_sharpRtv          = nullptr;
    uint32_t             m_sharpTexW            = 0;
    uint32_t             m_sharpTexH            = 0;
    DXGI_FORMAT          m_sharpTexFmt          = DXGI_FORMAT_UNKNOWN;
    ID3D11VertexShader*  m_sharpVs              = nullptr;
    ID3D11PixelShader*   m_sharpPs              = nullptr;
    ID3D11SamplerState*  m_sharpSampler         = nullptr;
    ID3D11Buffer*        m_sharpCbuf            = nullptr;
    bool                 m_sharpReady           = false;
    bool                 CreateSharedTexturesLocked(uint32_t width, uint32_t height);
    bool                 BindD3D9DeviceLocked(IDirect3DDevice9* d3d9Dev);
    bool                 EnsureSharpTargetLocked(uint32_t width, uint32_t height, DXGI_FORMAT baseFmt);
    void                 InitSharpenPipelineLocked();
    void                 ReleaseSharpenPipelineLocked();
    HANDLE               m_sharedHandles[kBridgeSlots]  = {nullptr, nullptr, nullptr};

    IDirect3DDevice9*    m_d3d9Dev                      = nullptr;
    IDirect3DTexture9*   m_d3d9SharedTex[kBridgeSlots]  = {nullptr, nullptr, nullptr};
    IDirect3DSurface9*   m_d3d9SharedSurf[kBridgeSlots] = {nullptr, nullptr, nullptr};
    IDirect3DSurface9*   m_d3d9SysMemSurf[kBridgeSlots] = {nullptr, nullptr, nullptr};
    IDirect3DQuery9*     m_d3d9EventQuery[kBridgeSlots] = {nullptr, nullptr, nullptr};

    SlotInfo             m_slotInfo[kBridgeSlots]{};
    SlotInfo             m_inFlightInfo[kBridgeSlots]{};
    bool                 m_slotInFlight[kBridgeSlots]   = {false, false, false};
    int                  m_monoReadySlot                = 0;
    int                  m_monoLastReadSlot             = -1;
    int                  m_monoLastWriteSlot            = 0;
    SlotInfo             m_pendingInfo{};
    int                  m_pendingSlot                  = -1;
    void                 ResolvePendingReadbackLocked(IDirect3DDevice9* d3d9Dev);
    void                 PollCompletedZeroCopySlotsLocked();
    uint64_t             m_captureSerial        = 0;
    uint64_t             m_lastBindFailMs       = 0;
    uint32_t             m_eyeWidth             = 0;
    uint32_t             m_eyeHeight            = 0;
    uint32_t             m_sharedWidth          = 0;
    uint32_t             m_sharedHeight         = 0;
    bool                 m_usingZeroCopyHandles = false;
    std::atomic<uint32_t> m_lastBackBufferW{0};
    std::atomic<uint32_t> m_lastBackBufferH{0};
    ReticleOverlay       m_reticleOverlay{};
    EyeGazeOverlay       m_eyeGazeOverlay{};
    mutable std::mutex   m_mutex;
};

// Global singleton accessor used by D3D9 hooks and OpenXRManager.
DX9DX11Bridge& GetDX9DX11Bridge();

} // namespace vr
