// FSR4 Bridge - AMD FSR4 for Single Player Tarkov
// Copyright (C) 2026 matsix
//
// This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
// License version 3 as published by the Free Software Foundation. It is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
// See LICENSE.txt for the full license, or <https://www.gnu.org/licenses/>.

// AMD FSR frame generation for the flatscreen game. Included into FSR4Native.cpp (one translation unit): it
// presents on that file's D3D12 device and queue and syncs through its shared fence.
//
// AMD's frame generation is D3D12-only and has to own the window's swap chain, which Unity creates before any
// plugin runs. So the BepInEx preloader calls Fsr4FgInstall first, which patches the DXGI factory's
// CreateSwapChain / CreateSwapChainForHwnd vtable slots (one vtable for every factory object). Unity's D3D11
// swap chain request then gets an FgSwapChain. Frame generation off: behind it is the swap chain the game asked for, and
// every call goes straight to that. Frame generation on:
// - its back buffer is a texture shared with our D3D12 device, Unity draws into it as usual;
// - behind it is AMD's frame generation swap chain on gQueue (AMD makes the window's real D3D12 swap chain);
// - Present: D3D11 hands the frame to D3D12 (fence), it is copied into AMD's back buffer, and AMD presents
//   the generated frame and then the real one, paced on its own threads.
// Switching between the two works only inside the game's ResizeBuffers, when it holds no back buffer: a window takes one
// such swap chain at a time. The C# side makes Unity resize to the size it already has (Fsr4FgResizeNeeded).
// A frame with an FSR upscale also records FG's prepare pass (FgPrepare: the upscale's depth, motion vectors,
// jitter and camera), and an event at the end of the main camera copies the frame before the UI is drawn
// (HUD-less: AMD keeps the UI out of generated frames). A frame without a prepare is presented as it is.

enum FgStateCode : int
{
    FG_NOT_INSTALLED = 0,
    FG_WAITING       = 1,    // hooks in, the game's swap chain not made yet (or released)
    FG_ACTIVE        = 2,    // the window presents through AMD's frame generation
    FG_OFF           = 3,    // the window presents through the game's own swap chain, frame generation can be switched on
    FG_FAILED        = -1,   // install or takeover failed: the game presents through its own swap chain
};
static std::atomic<int> gFgState{FG_NOT_INSTALLED};

typedef HRESULT (STDMETHODCALLTYPE* PfnCreateSwapChain)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
typedef HRESULT (STDMETHODCALLTYPE* PfnCreateSwapChainForHwnd)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                                               const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
static PfnCreateSwapChain        gRealCreateSwapChain        = nullptr;
static PfnCreateSwapChainForHwnd gRealCreateSwapChainForHwnd = nullptr;
static const int kSlotCreateSwapChain        = 10;   // IDXGIFactory
static const int kSlotCreateSwapChainForHwnd = 15;   // IDXGIFactory2
static thread_local int gFgInsideCreate = 0;         // AMD's own real swap chain goes straight through

// Options from C#
static std::atomic<bool> gFgWanted{true};            // off = no generated frames, and the game's own swap chain from its next resize on
static std::atomic<bool> gFgAsync{false};
static std::atomic<bool> gFgUiProtection{true};
static std::atomic<int>  gFgDebugFlags{0};

// World-space camera per param slot (AMD needs it from FG 3.1.4 on, and its ML provider is off without it)
struct FgCamera { float position[3], up[3], right[3], forward[3]; };
static FgCamera   gFgCameras[PARAM_SLOTS] = {};
static std::mutex gFgCameraMutex;

class FgSwapChain;
static FgSwapChain* gFgGame = nullptr;               // the game window's swap chain while it lives (one window)
static FgSwapChain* gFgSwap = nullptr;               // the same while AMD's is behind it, else null
static std::wstring gFgDir;                          // the folder with AMD's DLLs

static ffxContext gFgContext     = nullptr;
static UINT       gFgCtxWidth    = 0, gFgCtxHeight = 0;
static int        gFgCtxFlags    = 0;
static UINT       gFgFailedWidth = 0, gFgFailedHeight = 0;
static int        gFgFailedFlags = -1;               // a context that failed to create is not retried every frame
static uint64_t   gFgFrameId     = 1;                // the frame being built; Present moves it on
static bool       gFgPreparedNow = false;            // FgPrepare ran for gFgFrameId
static bool       gFgConfiguredNow = false;          // gFgFrameId is configured (once a frame, before its prepare)
static int        gFgPreparedRun = 0;                // presents in a row with a prepare
static bool       gFgGenerating  = false;            // what the last configure asked for
static std::atomic<bool> gFgBroken{false};           // AMD's code crashed: no generated frames this session
// Turning AMD's generation off and on waits for its queued presents and restarts its pacing thread, so a run of
// prepared frames comes first (one missed frame turns it off at once: AMD would interpolate stale inputs).
static const int  kFgStartAfter  = 3;

// HUD-less copies: two, a copy is read by its frame's generation while the next frame writes the other
static ComPtr<ID3D12Resource>  gFgHudless12[2];
static ComPtr<ID3D11Texture2D> gFgHudless11[2];
static int  gFgHudlessIndex = 0;
static bool gFgHudlessNow   = false;   // this frame's copy was taken
static bool gFgHudlessWorks = false;   // the last frame's was: this frame names its copy in the configure
static bool gFgHudlessConfigured = false;
static bool gFgLoggedHudlessSkip = false;

static uint64_t gFgPresents = 0, gFgGeneratedPresents = 0, gFgHudlessPresents = 0;
static UINT     gFgStatRealStart = 0;
static uint64_t gFgStatGameStart = 0;
static ULONGLONG gFgStatNextLog = 0;
static char     gFgVersionName[64] = "none";

static bool FgOwnsDevice() { return gFgSwap != nullptr; }

static int FgContextFlags(int bridgeFlags, DXGI_FORMAT backBufferFormat)
{
    int flags = 0;
    if (bridgeFlags & FSR4F_DEPTH_INVERTED)   flags |= FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED;
    if (bridgeFlags & FSR4F_DEPTH_INFINITE)   flags |= FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE;
    if (bridgeFlags & FSR4F_MV_JITTER_CANCEL) flags |= FFX_FRAMEGENERATION_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION;
    if (gFgAsync.load())                      flags |= FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT;
    if (backBufferFormat == DXGI_FORMAT_R16G16B16A16_FLOAT) flags |= FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE;
    return flags;
}

// Called by AMD's swap chain inside its Present (this thread) to record the generated frame
static ffxReturnCode_t FgDispatchCallback(ffxDispatchDescFrameGeneration* params, void* userContext)
{
    ffxReturnCode_t rc = SafeFfxDispatch(static_cast<ffxContext*>(userContext), &params->header);
    if (rc == FFX_SEH_CRASH && !gFgBroken.exchange(true))
        Log("[FSR4] frame generation crashed generating a frame - turned off for this session");
    return rc;
}

static HRESULT SafeAmdPresent(IDXGISwapChain4* swapChain, UINT syncInterval, UINT flags, bool* crashed)
{
    __try { return swapChain->Present(syncInterval, flags); }
    __except (EXCEPTION_EXECUTE_HANDLER) { *crashed = true; return E_FAIL; }
}

static void FgReleaseHudless()
{
    for (int index = 0; index < 2; index++)
    {
        gFgHudless12[index].Reset();
        gFgHudless11[index].Reset();
    }
    gFgHudlessNow   = false;
    gFgHudlessWorks = false;
}

// ---------------------------------------------------------------- the frame latency handle
// Unity asks its swap chain for this handle once, keeps it, and waits on it every frame without a time limit. The one of a
// swap chain that is gone signals no more, so Unity gets a semaphore of ours that outlives them: a thread passes on
// every signal of the swap chain behind. One signal = one more frame may be started.
class FgFrameLatency
{
public:
    ~FgFrameLatency()
    {
        Stop();
        if (!ours)
            return;
        ReleaseSemaphore(ours, 8, nullptr);   // like DXGI's: nobody is left waiting
        CloseHandle(ours);
    }

    void Start(IDXGISwapChain4* swapChain, UINT maximumLatency, bool amdSwapChain)
    {
        behind = swapChain->GetFrameLatencyWaitableObject();
        if (!behind)
            return;
        if (!ours)
            ours = CreateSemaphoreW(nullptr, 0, 64, nullptr);
        latency  = (LONG)maximumLatency;
        limited  = amdSwapChain;
        passedOn = 0;
        presents = 0;
        stop     = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        thread   = CreateThread(nullptr, 0, &Relay, this, 0, nullptr);
        SetThreadPriority(thread, THREAD_PRIORITY_TIME_CRITICAL);   // asleep but for a few microseconds a frame
    }

    void Stop()
    {
        if (!thread)
            return;
        SetEvent(stop);
        WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
        CloseHandle(stop);
        CloseHandle(behind);
        thread = stop = behind = nullptr;
    }

    // Before another swap chain: it hands out its signals from the start, so the one the game took for the frame it is
    // drawing now must not come twice.
    void StopForSwitch()
    {
        if (!thread)
            return;
        Stop();
        LONG unused = 0;
        while (WaitForSingleObject(ours, 0) == WAIT_OBJECT_0)
            unused++;
        swallow = std::clamp<LONG>(taken + passedOn - unused - presents, 0, latency);
        taken   = swallow;
    }

    void Presented() { presents++; }

    HRESULT SetMaximum(IDXGISwapChain4* swapChain, UINT maximumLatency)
    {
        if (!thread || !limited || (LONG)maximumLatency >= latency)
        {
            HRESULT hr = swapChain->SetMaximumFrameLatency(maximumLatency);
            if (SUCCEEDED(hr))
                latency = (LONG)maximumLatency;
            return hr;
        }
        // AMD's takes the difference out of its own semaphore, and waits for signals that were passed on already
        for (LONG count = latency - (LONG)maximumLatency; count > 0; count--)
        {
            WaitForSingleObject(ours, 0);
            ReleaseSemaphore(behind, 1, nullptr);
        }
        latency = (LONG)maximumLatency;
        return swapChain->SetMaximumFrameLatency(maximumLatency);
    }

    HANDLE ForGame() const
    {
        HANDLE handle = nullptr;
        if (ours)
            DuplicateHandle(GetCurrentProcess(), ours, GetCurrentProcess(), &handle, 0, FALSE, DUPLICATE_SAME_ACCESS);
        return handle;   // the game closes it
    }

private:
    static DWORD WINAPI Relay(void* parameter)
    {
        FgFrameLatency* self = static_cast<FgFrameLatency*>(parameter);
        HANDLE handles[] = {self->stop, self->behind};
        while (WaitForMultipleObjects(2, handles, FALSE, INFINITE) == WAIT_OBJECT_0 + 1)
        {
            if (self->swallow > 0)
            {
                self->swallow--;
                continue;
            }
            // AMD's gives a few too many at its start: no more than the latency may lie unused
            LONG unused = 0;
            if (!ReleaseSemaphore(self->ours, 1, &unused))
                continue;
            if (!self->limited || unused < self->latency || WaitForSingleObject(self->ours, 0) != WAIT_OBJECT_0)
                self->passedOn++;
        }
        return 0;
    }

    HANDLE            ours = nullptr, behind = nullptr, stop = nullptr, thread = nullptr;
    std::atomic<LONG> latency{1}, passedOn{0}, presents{0}, swallow{0};
    LONG              taken = 0;         // signals the game had taken without a present, when this swap chain came
    bool              limited = false;
};

// ---------------------------------------------------------------- the game's swap chain
class FgSwapChain final : public IDXGISwapChain4
{
public:
    FgSwapChain(ID3D11Device* unityDevice, IDXGIFactory2* unityFactory, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc,
                const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen)
        : device11(unityDevice), factory(unityFactory), hwnd(window), requested(desc), hasFullscreenDesc(fullscreen != nullptr)
    {
        if (fullscreen)
            requestedFullscreen = *fullscreen;
    }

    ComPtr<ID3D11Device>    device11;
    ComPtr<IDXGIFactory2>   factory;
    HWND                    hwnd;
    DXGI_SWAP_CHAIN_DESC1   requested;               // what the game asked for, for making its own swap chain again
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC requestedFullscreen = {};
    bool                    hasFullscreenDesc;
    ComPtr<IDXGISwapChain4> game;                    // the game's own swap chain, null while AMD's is behind this
    FgFrameLatency          frameLatency;
    UINT                    maximumLatency = 0;      // 0 = the game never set it
    DXGI_COLOR_SPACE_TYPE   colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    bool                    colorSpaceSet = false;
    ffxContext              context = nullptr;       // AMD's swap chain context
    IDXGISwapChain4*        amd = nullptr;           // AMD's frame generation swap chain (one reference ours)
    ComPtr<ID3D12Resource>  backBuffer12;            // the texture Unity draws into
    ComPtr<ID3D11Texture2D> backBuffer11;
    UINT                    width = 0, height = 0;
    DXGI_FORMAT             format = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12CommandAllocator>    allocators[ALLOC_RING];
    UINT64                            allocatorFence[ALLOC_RING] = {};
    int                               allocatorIndex = 0;
    ComPtr<ID3D12GraphicsCommandList> list;
    std::atomic<ULONG>      references{1};
    bool                    loggedFirstPresent = false, loggedBufferFailure = false, loggedUnknownInterface = false;

    IDXGISwapChain4* Behind() const { return amd ? amd : game.Get(); }

    // A window swaps a flip model swap chain for another one only
    bool FlipModel() const
    {
        return requested.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD || requested.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    }

    void StartLatency()
    {
        if (maximumLatency)
            Behind()->SetMaximumFrameLatency(maximumLatency);
        if (colorSpaceSet)
            Behind()->SetColorSpace1(colorSpace);
        if (requested.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)
        {
            UINT latency = 1;
            Behind()->GetMaximumFrameLatency(&latency);
            frameLatency.Start(Behind(), latency, amd != nullptr);
        }
    }

    // The game's own swap chain, as it asked for it
    HRESULT CreateGameChain()
    {
        ComPtr<IDXGISwapChain1> created;
        HRESULT hr = E_FAIL;
        for (int attempt = 0; attempt < 50; attempt++)
        {
            hr = gRealCreateSwapChainForHwnd(factory.Get(), device11.Get(), hwnd, &requested,
                                             hasFullscreenDesc ? &requestedFullscreen : nullptr, nullptr, &created);
            if (hr != E_ACCESSDENIED)
                break;
            FlushGameDevice();   // the window's last swap chain is not quite gone
            Sleep(10);
        }
        if (SUCCEEDED(hr))
            hr = created.As(&game);
        if (SUCCEEDED(hr))
            StartLatency();
        return hr;
    }

    // D3D11 destroys what was released at its next flush
    void FlushGameDevice()
    {
        ComPtr<ID3D11DeviceContext> immediate;
        device11->GetImmediateContext(&immediate);
        immediate->Flush();
    }

    bool CreateAmdChain()
    {
        for (int attempt = 0; attempt < 3; attempt++)
        {
            if (attempt > 0)
            {
                FlushGameDevice();
                Sleep(20);
            }
            gFgInsideCreate++;
            bool created = TryCreateAmdChain();
            gFgInsideCreate--;
            if (created)
            {
                StartLatency();
                return true;
            }
            DestroyAmdChain();
        }
        return false;
    }

    bool TryCreateAmdChain()
    {
        DXGI_SWAP_CHAIN_DESC1 desc = requested;
        DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreenCopy = requestedFullscreen;

        ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 create = {};
        create.header.type    = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
        create.swapchain      = &amd;
        create.hwnd           = hwnd;
        create.desc           = &desc;
        create.fullscreenDesc = hasFullscreenDesc ? &fullscreenCopy : nullptr;
        create.dxgiFactory    = factory.Get();
        create.gameQueue      = gQueue.Get();
        ffxCreateContextDescFrameGenerationSwapChainVersionDX12 version = {};
        version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12;
        version.version     = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION;
        create.header.pNext = &version.header;

        ffxReturnCode_t rc = SafeFfxCreateContext(&context, &create.header);
        if (rc != FFX_API_RETURN_OK || !amd)
        {
            Log("[FSR4] frame generation: AMD's swap chain could not be created (rc=0x%X%s)", rc, rc == FFX_SEH_CRASH ? " CRASHED" : "");
            if (rc != FFX_API_RETURN_OK)
                context = nullptr;
            return false;
        }

        for (int index = 0; index < ALLOC_RING; index++)
            if (FAILED(g12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocators[index]))))
                return false;
        if (FAILED(g12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[0].Get(), nullptr, IID_PPV_ARGS(&list))))
            return false;
        list->Close();
        return AdoptBuffers();
    }

    // Our back buffer at AMD's (= the window's) current size and format
    bool AdoptBuffers()
    {
        DXGI_SWAP_CHAIN_DESC1 current = {};
        if (FAILED(amd->GetDesc1(&current)))
            return false;
        width = current.Width;
        height = current.Height;
        format = current.Format;
        backBuffer11.Reset();
        backBuffer12.Reset();
        if (!CreateSharedPair(width, height, format, false, "back buffer", backBuffer12, backBuffer11))
            return false;
        LogV("[FSR4] frame generation: back buffer %ux%u format %d", width, height, (int)format);
        return true;
    }

    bool SwitchNeeded() const;
    HRESULT Switch();
    bool TakeOver();
    void DestroyAmdChain();
    void Destroy();
    HRESULT PresentFrame(UINT syncInterval, UINT flags);
    HRESULT Resize(UINT bufferCount, UINT newWidth, UINT newHeight, DXGI_FORMAT newFormat, UINT flags);

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override
    {
        if (!object)
            return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIDeviceSubObject)
            || riid == __uuidof(IDXGISwapChain) || riid == __uuidof(IDXGISwapChain1) || riid == __uuidof(IDXGISwapChain2)
            || riid == __uuidof(IDXGISwapChain3) || riid == __uuidof(IDXGISwapChain4))
        {
            *object = static_cast<IDXGISwapChain4*>(this);
            AddRef();
            return S_OK;
        }
        if (!amd)
            return game->QueryInterface(riid, object);
        if (!loggedUnknownInterface)
        {
            loggedUnknownInterface = true;
            Log("[FSR4] frame generation: the game asked the swap chain for interface {%08lX-%04X-%04X-...} (not offered)",
                riid.Data1, riid.Data2, riid.Data3);
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG left = --references;
        if (left == 0)
        {
            Destroy();
            delete this;
        }
        return left;
    }

    // IDXGIObject / IDXGIDeviceSubObject
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID name, UINT size, const void* data) override { return Behind()->SetPrivateData(name, size, data); }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID name, const IUnknown* unknown) override { return Behind()->SetPrivateDataInterface(name, unknown); }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID name, UINT* size, void* data) override { return Behind()->GetPrivateData(name, size, data); }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** parent) override { return factory->QueryInterface(riid, parent); }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** device) override { return device11->QueryInterface(riid, device); }

    // IDXGISwapChain
    HRESULT STDMETHODCALLTYPE Present(UINT syncInterval, UINT flags) override
    {
        HRESULT hr = amd ? PresentFrame(syncInterval, flags) : game->Present(syncInterval, flags);
        if (!(flags & DXGI_PRESENT_TEST))
            frameLatency.Presented();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT index, REFIID riid, void** surface) override
    {
        if (!amd)
            return game->GetBuffer(index, riid, surface);
        if (!surface)
            return E_POINTER;
        if (!backBuffer11)
            return DXGI_ERROR_INVALID_CALL;
        return backBuffer11->QueryInterface(riid, surface);   // D3D11 flip model: buffer 0 is always the one to draw
    }
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL fullscreen, IDXGIOutput* target) override { return Behind()->SetFullscreenState(fullscreen, target); }
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* fullscreen, IDXGIOutput** target) override { return Behind()->GetFullscreenState(fullscreen, target); }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* desc) override { return Behind()->GetDesc(desc); }
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT count, UINT w, UINT h, DXGI_FORMAT f, UINT flags) override { return Resize(count, w, h, f, flags); }
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* parameters) override { return Behind()->ResizeTarget(parameters); }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** output) override { return Behind()->GetContainingOutput(output); }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* stats) override { return Behind()->GetFrameStatistics(stats); }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* count) override { return Behind()->GetLastPresentCount(count); }

    // IDXGISwapChain1
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* desc) override { return Behind()->GetDesc1(desc); }
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* desc) override { return Behind()->GetFullscreenDesc(desc); }
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND* window) override { return Behind()->GetHwnd(window); }
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID riid, void** unknown) override { return Behind()->GetCoreWindow(riid, unknown); }
    HRESULT STDMETHODCALLTYPE Present1(UINT syncInterval, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters) override
    {
        if (amd)
            return Present(syncInterval, flags);
        HRESULT hr = game->Present1(syncInterval, flags, parameters);
        if (!(flags & DXGI_PRESENT_TEST))
            frameLatency.Presented();
        return hr;
    }
    BOOL    STDMETHODCALLTYPE IsTemporaryMonoSupported() override { return Behind()->IsTemporaryMonoSupported(); }
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** output) override { return Behind()->GetRestrictToOutput(output); }
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* color) override { return Behind()->SetBackgroundColor(color); }
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* color) override { return Behind()->GetBackgroundColor(color); }
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION rotation) override { return Behind()->SetRotation(rotation); }
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* rotation) override { return Behind()->GetRotation(rotation); }

    // IDXGISwapChain2
    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT w, UINT h) override { return Behind()->SetSourceSize(w, h); }
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* w, UINT* h) override { return Behind()->GetSourceSize(w, h); }
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT latency) override
    {
        HRESULT hr = frameLatency.SetMaximum(Behind(), latency);
        if (SUCCEEDED(hr))
            maximumLatency = latency;
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* latency) override { return Behind()->GetMaximumFrameLatency(latency); }
    HANDLE  STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override { return frameLatency.ForGame(); }
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F* matrix) override { return Behind()->SetMatrixTransform(matrix); }
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F* matrix) override { return Behind()->GetMatrixTransform(matrix); }

    // IDXGISwapChain3 / 4
    UINT    STDMETHODCALLTYPE GetCurrentBackBufferIndex() override { return amd ? 0 : game->GetCurrentBackBufferIndex(); }
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE space, UINT* support) override { return Behind()->CheckColorSpaceSupport(space, support); }
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE space) override
    {
        HRESULT hr = Behind()->SetColorSpace1(space);
        if (SUCCEEDED(hr))
        {
            colorSpace = space;
            colorSpaceSet = true;
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT count, UINT w, UINT h, DXGI_FORMAT f, UINT flags, const UINT* nodeMasks, IUnknown* const* queues) override
    {
        return !amd && !SwitchNeeded() ? game->ResizeBuffers1(count, w, h, f, flags, nodeMasks, queues) : Resize(count, w, h, f, flags);
    }
    HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE type, UINT size, void* metadata) override { return Behind()->SetHDRMetaData(type, size, metadata); }
};

// ---------------------------------------------------------------- the frame generation context
// AMD's order: disable on the swap chain (waits for its queued presents), then destroy.
static void FgDestroyContext(FgSwapChain* swap)
{
    if (!gFgContext)
        return;
    ffxConfigureDescFrameGeneration off = {};
    off.header.type            = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    off.swapChain              = swap ? swap->amd : nullptr;
    off.frameGenerationEnabled = false;
    off.generationRect         = {0, 0, swap ? (int32_t)swap->width : 0, swap ? (int32_t)swap->height : 0};
    off.frameID                = gFgFrameId;
    SafeFfxConfigure(&gFgContext, &off.header);
    SafeFfxDestroyContext(&gFgContext);
    gFgContext    = nullptr;
    gFgGenerating = false;
    gFgCtxWidth = gFgCtxHeight = 0;
}

static bool FgEnsureContext(FgSwapChain* swap, int bridgeFlags)
{
    int flags = FgContextFlags(bridgeFlags, swap->format);
    if (gFgContext && gFgCtxWidth == swap->width && gFgCtxHeight == swap->height && gFgCtxFlags == flags)
        return true;
    if (gFgFailedFlags == flags && gFgFailedWidth == swap->width && gFgFailedHeight == swap->height)
        return false;
    FgDestroyContext(swap);

    ffxCreateContextDescFrameGeneration create = {};
    create.header.type      = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    create.flags            = (uint32_t)flags;
    create.displaySize      = {swap->width, swap->height};
    create.maxRenderSize    = {swap->width, swap->height};
    create.backBufferFormat = ffxApiGetSurfaceFormatDX12(swap->format);
    ffxCreateBackendDX12Desc backend = {};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backend.device      = g12.Get();
    ffxCreateContextDescFrameGenerationVersion version = {};
    version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
    version.version     = FFX_FRAMEGENERATION_VERSION;
    create.header.pNext  = &backend.header;
    backend.header.pNext = &version.header;

    ffxReturnCode_t rc = SafeFfxCreateContext(&gFgContext, &create.header);
    if (rc != FFX_API_RETURN_OK)
    {
        gFgContext = nullptr;
        gFgFailedFlags  = flags;
        gFgFailedWidth  = swap->width;
        gFgFailedHeight = swap->height;
        Log("[FSR4] frame generation context failed (rc=0x%X%s, %ux%u, flags 0x%X) - frames are presented without generation",
            rc, rc == FFX_SEH_CRASH ? " CRASHED" : "", swap->width, swap->height, flags);
        if (rc == FFX_SEH_CRASH)
            gFgBroken = true;
        return false;
    }
    gFgFailedFlags = -1;
    gFgCtxWidth    = swap->width;
    gFgCtxHeight   = swap->height;
    gFgCtxFlags    = flags;
    gFgGenerating  = false;
    gFgPreparedRun = 0;

    ffxQueryGetProviderVersion provider = {};
    provider.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    if (SafeFfxQuery(&gFgContext, &provider.header) == FFX_API_RETURN_OK && provider.versionName)
        strncpy_s(gFgVersionName, provider.versionName, _TRUNCATE);
    Log("[FSR4] frame generation context: %s, %ux%u%s%s", gFgVersionName, swap->width, swap->height,
        (flags & FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE) ? ", HDR" : "",
        (flags & FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT) ? ", async compute" : "");
    return true;
}

// A float back buffer = HDRSix's HDR output: it turns the frame into HDR at Present, after the end of the camera, so a
// copy taken there would not match the frame AMD gets and the whole picture would read as UI.
static bool FgHdrBackBuffer(FgSwapChain* swap)
{
    return swap->format == DXGI_FORMAT_R16G16B16A16_FLOAT;
}

// A HUD-less copy for ring slot 'index', the back buffer's size and format (configure names it before the event fills it)
static bool FgEnsureHudless(FgSwapChain* swap, int index)
{
    D3D11_TEXTURE2D_DESC have = {};
    if (gFgHudless11[index])
        gFgHudless11[index]->GetDesc(&have);
    if (gFgHudless11[index] && have.Width == swap->width && have.Height == swap->height && have.Format == swap->format)
        return true;
    gFgHudless11[index].Reset();
    gFgHudless12[index].Reset();
    return CreateSharedPair(swap->width, swap->height, swap->format, false, "HUD-less", gFgHudless12[index], gFgHudless11[index]);
}

// AMD's per-frame configure for gFgFrameId. FG 4.0.1 requires configure -> prepare -> generate in that order every
// frame ("out of order may result in incorrect rendering results"), so a frame with an upscale configures in FgPrepare
// before its prepare, and a frame without one at Present.
static bool FgConfigureFrame(FgSwapChain* swap, bool generate, bool hudless)
{
    ffxConfigureDescFrameGeneration config = {};
    config.header.type                        = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    config.swapChain                          = swap->amd;
    config.frameGenerationCallback            = &FgDispatchCallback;
    config.frameGenerationCallbackUserContext = &gFgContext;
    config.frameGenerationEnabled             = generate;
    config.allowAsyncWorkloads                = (gFgCtxFlags & FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT) != 0;
    config.HUDLessColor                       = hudless ? ffxApiGetResourceDX12(gFgHudless12[gFgHudlessIndex].Get(), FFX_API_RESOURCE_STATE_COMMON)
                                                        : FfxApiResource{};
    config.flags                              = (uint32_t)gFgDebugFlags.load();
    config.onlyPresentGenerated               = false;
    config.generationRect                     = {0, 0, (int32_t)swap->width, (int32_t)swap->height};
    config.frameID                            = gFgFrameId;

    ffxReturnCode_t rc = SafeFfxConfigure(&gFgContext, &config.header);
    if (rc != FFX_API_RETURN_OK)
    {
        if (rc == FFX_SEH_CRASH && !gFgBroken.exchange(true))
            Log("[FSR4] frame generation configure CRASHED - turned off for this session");
        else if (rc != FFX_SEH_CRASH)
            LogV("[FSR4] frame generation configure failed (rc=0x%X)", rc);
        generate = false;
    }
    gFgHudlessConfigured = generate && hudless;
    if (generate != gFgGenerating)
    {
        gFgGenerating = generate;
        if (generate)
            Log("[FSR4] frame generation on (%s)%s", gFgVersionName, hudless ? "" : " - UI not kept out of generated frames");
        else
            Log("[FSR4] frame generation paused (%s)", !gFgWanted.load() ? "switched off" : gFgBroken ? "crashed" : "no FSR4 frame");
    }
    return rc == FFX_API_RETURN_OK;
}

// From the render event, recorded right after the upscale on its command list: configure this frame, then what AMD
// needs to generate its in-between frame. Render thread, gRenderMutex held.
static void FgPrepare(Eye& e, const FrameParams& p, int slot)
{
    FgSwapChain* swap = gFgSwap;
    if (!swap || gFgBroken || gFgPreparedNow || gFgConfiguredNow || !swap->width)
        return;
    if ((UINT)p.renderW > swap->width || (UINT)p.renderH > swap->height)
        return;
    if (!FgEnsureContext(swap, p.flags))
        return;

    // This frame counts towards the run of prepared frames generation starts after
    bool generate = gFgWanted.load() && !gFgBroken && (gFgGenerating || gFgPreparedRun + 1 >= kFgStartAfter);
    // The HUD-less copy of this frame is taken later (end of the camera): named now when the last frame's worked
    bool hudless  = generate && gFgUiProtection.load() && gFgHudlessWorks && !FgHdrBackBuffer(swap)
                 && FgEnsureHudless(swap, gFgHudlessIndex);
    gFgConfiguredNow = true;
    if (!FgConfigureFrame(swap, generate, hudless))
        return;

    FgCamera camera;
    {
        std::lock_guard<std::mutex> lock(gFgCameraMutex);
        camera = gFgCameras[slot & (PARAM_SLOTS - 1)];
    }

    ffxDispatchDescFrameGenerationPrepareV2 prepare = {};
    prepare.header.type             = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
    prepare.frameID                 = gFgFrameId;
    prepare.flags                   = (uint32_t)gFgDebugFlags.load();
    prepare.commandList             = e.cmdList.Get();
    prepare.renderSize              = {(uint32_t)p.renderW, (uint32_t)p.renderH};
    prepare.jitterOffset            = {p.jitterX, p.jitterY};
    prepare.motionVectorScale       = {p.mvScaleX, p.mvScaleY};
    prepare.frameTimeDelta          = p.dtMs;
    prepare.reset                   = (p.flags & FSR4F_RESET) != 0;
    prepare.cameraNear              = p.camNear;
    prepare.cameraFar               = p.camFar;
    prepare.cameraFovAngleVertical  = p.fovY;
    prepare.viewSpaceToMetersFactor = 1.0f;
    prepare.depth                   = ffxApiGetResourceDX12(e.depth.res12.Get(), FFX_API_RESOURCE_STATE_COMMON);
    prepare.motionVectors           = ffxApiGetResourceDX12(e.mvec.res12.Get(), FFX_API_RESOURCE_STATE_COMMON);
    memcpy(prepare.cameraPosition, camera.position, sizeof(camera.position));
    memcpy(prepare.cameraUp, camera.up, sizeof(camera.up));
    memcpy(prepare.cameraRight, camera.right, sizeof(camera.right));
    memcpy(prepare.cameraForward, camera.forward, sizeof(camera.forward));

    ffxReturnCode_t rc = SafeFfxDispatch(&gFgContext, &prepare.header);
    if (rc != FFX_API_RETURN_OK)
    {
        if (rc == FFX_SEH_CRASH && !gFgBroken.exchange(true))
            Log("[FSR4] frame generation prepare CRASHED - turned off for this session");
        else if (rc != FFX_SEH_CRASH)
            LogV("[FSR4] frame generation prepare failed (rc=0x%X)", rc);
        if (generate)
            FgConfigureFrame(swap, false, false);   // nothing to generate from: present this frame as it is
        return;
    }
    gFgPreparedNow = true;
}

// At Present, before AMD's: a frame without a prepare is configured here (no generated frame), and the run of
// prepared frames moves on.
static void FgFinishFrame(FgSwapChain* swap)
{
    gFgPreparedRun = gFgPreparedNow ? gFgPreparedRun + 1 : 0;
    if (gFgContext && !gFgConfiguredNow)
        FgConfigureFrame(swap, false, false);
    if (gFgHudlessConfigured && gFgHudlessNow)
        gFgHudlessPresents++;
}

static void FgLogStats(FgSwapChain* swap)
{
    ULONGLONG now = GetTickCount64();
    if (now < gFgStatNextLog)
        return;
    UINT realPresents = 0;
    swap->amd->GetLastPresentCount(&realPresents);
    if (gFgStatNextLog != 0 && gVerbose.load())
        Log("[FSR4] frame generation: %llu game frames -> %u on screen in the last 10 s (%s)",
            (unsigned long long)(gFgPresents - gFgStatGameStart), realPresents - gFgStatRealStart,
            gFgGenerating ? "generating" : "not generating");
    gFgStatGameStart = gFgPresents;
    gFgStatRealStart = realPresents;
    gFgStatNextLog = now + 10000;
}

HRESULT FgSwapChain::PresentFrame(UINT syncInterval, UINT flags)
{
    if (flags & DXGI_PRESENT_TEST)
        return amd->Present(syncInterval, flags);

    std::lock_guard<std::recursive_mutex> lock(gRenderMutex);
    if (!backBuffer12 || !gQueue || !gCtx11_4)
        return DXGI_ERROR_DEVICE_REMOVED;

    // Unity's finished frame (scene + UI) -> our D3D12 queue
    UINT64 drawn = ++gFenceValue;
    gCtx11_4->Signal(gFence11.Get(), drawn);
    gCtx11->Flush();
    gQueue->Wait(gFence12.Get(), drawn);

    ComPtr<ID3D12Resource> target;
    HRESULT hr = amd->GetBuffer(amd->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&target));
    if (FAILED(hr))
    {
        if (!loggedBufferFailure)
        {
            loggedBufferFailure = true;
            Log("[FSR4] frame generation: AMD's back buffer unavailable (0x%08lX)", (unsigned long)hr);
        }
        return hr;
    }

    int index = allocatorIndex;
    allocatorIndex = (allocatorIndex + 1) % ALLOC_RING;
    if (allocatorFence[index] != 0 && gFence12->GetCompletedValue() < allocatorFence[index])
    {
        gFence12->SetEventOnCompletion(allocatorFence[index], gFenceEvent);
        WaitForSingleObject(gFenceEvent, 2000);
    }
    allocators[index]->Reset();
    list->Reset(allocators[index].Get(), nullptr);

    D3D12_RESOURCE_BARRIER barriers[2] = {};
    barriers[0].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[0].Transition.pResource   = target.Get();
    barriers[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barriers[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
    barriers[1].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[1].Transition.pResource   = backBuffer12.Get();
    barriers[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barriers[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(2, barriers);
    list->CopyResource(target.Get(), backBuffer12.Get());
    for (D3D12_RESOURCE_BARRIER& barrier : barriers)
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list->ResourceBarrier(2, barriers);
    list->Close();
    ID3D12CommandList* lists[] = {list.Get()};
    gQueue->ExecuteCommandLists(1, lists);

    // Unity's next frame may draw into the back buffer once the copy is done
    UINT64 copied = ++gFenceValue;
    gQueue->Signal(gFence12.Get(), copied);
    allocatorFence[index] = copied;
    gCtx11_4->Wait(gFence11.Get(), copied);

    FgFinishFrame(this);
    bool crashed = false;
    hr = SafeAmdPresent(amd, syncInterval, flags, &crashed);
    if (crashed && !gFgBroken.exchange(true))
        Log("[FSR4] AMD's swap chain CRASHED presenting - frame generation off for this session");
    if (!loggedFirstPresent)
    {
        loggedFirstPresent = true;
        Log("[FSR4] frame generation: first present (0x%08lX)", (unsigned long)hr);
    }

    gFgPresents++;
    if (gFgGenerating)
        gFgGeneratedPresents++;
    gFgFrameId++;
    gFgPreparedNow   = false;
    gFgConfiguredNow = false;
    gFgHudlessConfigured = false;
    gFgHudlessNow    = false;
    gFgHudlessIndex ^= 1;
    FgLogStats(this);
    return crashed ? S_OK : hr;
}

HRESULT FgSwapChain::Resize(UINT bufferCount, UINT newWidth, UINT newHeight, DXGI_FORMAT newFormat, UINT flags)
{
    std::lock_guard<std::recursive_mutex> lock(gRenderMutex);
    if (bufferCount != 0)
        requested.BufferCount = bufferCount;
    if (newFormat != DXGI_FORMAT_UNKNOWN)
        requested.Format = newFormat;
    requested.Width  = newWidth;
    requested.Height = newHeight;
    requested.Flags  = flags;

    if (game)
    {
        // It works only when the game holds no back buffer any more, and then the switch can follow
        HRESULT resized = game->ResizeBuffers(bufferCount, newWidth, newHeight, newFormat, flags);
        return SUCCEEDED(resized) && SwitchNeeded() ? Switch() : resized;
    }
    if (SwitchNeeded())
        return Switch();

    FgDestroyContext(this);   // sized to the old back buffer; the next prepare makes a new one
    WaitQueueIdle();
    backBuffer11.Reset();
    backBuffer12.Reset();
    FgReleaseHudless();
    HRESULT hr = amd->ResizeBuffers(bufferCount, newWidth, newHeight, newFormat, flags);
    if (FAILED(hr))
        Log("[FSR4] frame generation: resize to %ux%u failed (0x%08lX)", newWidth, newHeight, (unsigned long)hr);
    if (!AdoptBuffers())
    {
        Log("[FSR4] frame generation: no back buffer after the resize");
        return FAILED(hr) ? hr : E_OUTOFMEMORY;
    }
    LogV("[FSR4] frame generation: resized to %ux%u", width, height);
    return hr;
}

void FgSwapChain::DestroyAmdChain()
{
    FgDestroyContext(this);
    if (gQueue)
        WaitQueueIdle();
    FgReleaseHudless();
    if (context)
    {
        SafeFfxDestroyContext(&context);
        context = nullptr;
    }
    if (amd)
    {
        amd->Release();
        amd = nullptr;
    }
    backBuffer11.Reset();
    backBuffer12.Reset();
    list.Reset();
    for (ComPtr<ID3D12CommandAllocator>& allocator : allocators)
        allocator.Reset();
    memset(allocatorFence, 0, sizeof(allocatorFence));
}

void FgSwapChain::Destroy()
{
    std::lock_guard<std::recursive_mutex> lock(gRenderMutex);
    frameLatency.Stop();
    DestroyAmdChain();
    game.Reset();
    if (gFgSwap == this)
        gFgSwap = nullptr;
    if (gFgGame == this)
    {
        gFgGame  = nullptr;
        gFgState = FG_WAITING;
        LogV("[FSR4] frame generation: the game released its swap chain");
    }
}

// ---------------------------------------------------------------- switching while the game runs
static bool FgLoadLibraries()
{
    if (!LoadFfxLibrary(gFgDir.c_str()) || !pfnConfigure)
    {
        Log("[FSR4] frame generation: AMD's FidelityFX loader did not load");
        return false;
    }
    // Preloaded so the loader's by-name lookup finds it (only frame generation needs it)
    std::wstring frameGenPath = gFgDir + L"\\amd_fidelityfx_framegeneration_dx12.dll";
    if (!gFrameGenModule)
        gFrameGenModule = LoadLibraryExW(frameGenPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!gFrameGenModule)
        Log("[FSR4] frame generation: amd_fidelityfx_framegeneration_dx12.dll did not load (%lu)", GetLastError());
    return gFrameGenModule != nullptr;
}

// HDRSix hooks the swap chain it finds at its start, and would lose the game's by a switch
static bool FgHdrSixLoaded()
{
    return GetModuleHandleW(L"HDRSixNative.dll") != nullptr;
}

// Whether the other swap chain belongs behind this one now
bool FgSwapChain::SwitchNeeded() const
{
    bool wanted = gFgWanted.load() && !gFgBroken && gFgState.load() != FG_FAILED;
    if (wanted == (amd != nullptr) || !FlipModel())
        return false;
    return !FgHdrSixLoaded();
}

// AMD's swap chain behind this one, for the first time or in place of the game's
bool FgSwapChain::TakeOver()
{
    if (!FgLoadLibraries() || !EnsureDevicesFor(device11.Get()))
        return false;
    if (game)
    {
        game->AddRef();
        if (ULONG others = game->Release() - 1)
        {
            Log("[FSR4] frame generation: something else holds the game's swap chain (%lu)", others);
            return false;
        }
        frameLatency.StopForSwitch();
        game.Reset();
        FlushGameDevice();
    }
    gFgStatNextLog = 0;
    gFgSwap = this;   // FgOwnsDevice from here: nothing rebuilds the device under AMD's queue
    gFgFailedFlags = -1;
    if (CreateAmdChain())
        return true;
    gFgSwap = nullptr;
    return false;
}

// Inside the game's resize: it has let go of every back buffer
HRESULT FgSwapChain::Switch()
{
    HRESULT hr = S_OK;
    if (amd)
    {
        frameLatency.StopForSwitch();
        DestroyAmdChain();
        gFgSwap = nullptr;
        hr = CreateGameChain();
        gFgState = FG_OFF;
        Log("[FSR4] frame generation switched off: the game presents through its own swap chain again%s", SUCCEEDED(hr) ? "" : " - FAILED");
    }
    else if (TakeOver())
    {
        gFgState = FG_ACTIVE;
        Log("[FSR4] frame generation switched on: the game's swap chain (%ux%u, format %d) presents through AMD's", width, height, (int)format);
    }
    else
    {
        gFgState = FG_FAILED;
        if (!game)
            hr = CreateGameChain();
        Log("[FSR4] frame generation could not be switched on - the game presents as usual%s", SUCCEEDED(hr) ? "" : " - FAILED");
    }
    if (FAILED(hr))
        Log("[FSR4] the game's swap chain could not be made again (0x%08lX)", (unsigned long)hr);
    return hr;
}

// ---------------------------------------------------------------- taking the place of the game's swap chain
static IDXGISwapChain1* FgCreateFor(IDXGIFactory2* factory, IUnknown* device, HWND window,
                                    const DXGI_SWAP_CHAIN_DESC1& desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen)
{
    ComPtr<ID3D11Device> device11;
    if (!device || FAILED(device->QueryInterface(IID_PPV_ARGS(&device11))))
        return nullptr;   // a D3D12 queue: AMD's own real swap chain, or another D3D12 app part

    std::lock_guard<std::recursive_mutex> lock(gRenderMutex);
    if (gFgGame)
    {
        LogV("[FSR4] frame generation: a second swap chain (%ux%u) presents as usual", desc.Width, desc.Height);
        return nullptr;
    }
    if (gFgState.load() != FG_WAITING)
        return nullptr;
    if (desc.SampleDesc.Count > 1 || desc.Stereo)
    {
        Log("[FSR4] frame generation: the game asked for a multisampled or stereo swap chain - not taken over");
        return nullptr;
    }

    FgSwapChain* swap = new FgSwapChain(device11.Get(), factory, window, desc, fullscreen);
    bool wanted = gFgWanted.load() && !gFgBroken;
    if (!wanted && !swap->FlipModel())
    {
        delete swap;
        Log("[FSR4] frame generation: the game does not present with the flip model - it can only be switched on before the game starts");
        return nullptr;
    }
    bool generating = wanted && swap->TakeOver();
    if (!generating && FAILED(swap->CreateGameChain()))
    {
        swap->Release();
        ComPtr<ID3D11DeviceContext> immediate;
        device11->GetImmediateContext(&immediate);
        immediate->Flush();   // frees the window for the game's own call, which also says what is wrong
        gFgState = FG_FAILED;
        return nullptr;
    }
    gFgGame  = swap;
    gFgState = generating ? FG_ACTIVE : wanted ? FG_FAILED : FG_OFF;
    if (generating)
        Log("[FSR4] frame generation: the game's swap chain (%ux%u, format %d, %u buffers, flags 0x%X) presents through AMD's frame generation",
            swap->width, swap->height, (int)swap->format, desc.BufferCount, desc.Flags);
    else if (wanted)
        Log("[FSR4] frame generation: could not take over the game's swap chain - the game presents as usual");
    else
        LogV("[FSR4] frame generation: off, ready to be switched on");
    return swap;
}

static HRESULT STDMETHODCALLTYPE HookCreateSwapChainForHwnd(IDXGIFactory2* factory, IUnknown* device, HWND window,
    const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGIOutput* restrictToOutput,
    IDXGISwapChain1** swapChain)
{
    if (gFgInsideCreate == 0 && desc && swapChain && window && !restrictToOutput)
    {
        if (IDXGISwapChain1* ours = FgCreateFor(factory, device, window, *desc, fullscreen))
        {
            *swapChain = ours;
            return S_OK;
        }
    }
    return gRealCreateSwapChainForHwnd(factory, device, window, desc, fullscreen, restrictToOutput, swapChain);
}

static HRESULT STDMETHODCALLTYPE HookCreateSwapChain(IDXGIFactory* factory, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc,
                                                     IDXGISwapChain** swapChain)
{
    ComPtr<IDXGIFactory2> factory2;
    if (gFgInsideCreate == 0 && desc && swapChain && desc->OutputWindow && SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&factory2))))
    {
        DXGI_SWAP_CHAIN_DESC1 desc1 = {};
        desc1.Width       = desc->BufferDesc.Width;
        desc1.Height      = desc->BufferDesc.Height;
        desc1.Format      = desc->BufferDesc.Format;
        desc1.SampleDesc  = desc->SampleDesc;
        desc1.BufferUsage = desc->BufferUsage;
        desc1.BufferCount = desc->BufferCount;
        desc1.Scaling     = DXGI_SCALING_STRETCH;
        desc1.SwapEffect  = desc->SwapEffect;
        desc1.AlphaMode   = DXGI_ALPHA_MODE_UNSPECIFIED;
        desc1.Flags       = desc->Flags;
        DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen = {};
        fullscreen.RefreshRate      = desc->BufferDesc.RefreshRate;
        fullscreen.ScanlineOrdering = desc->BufferDesc.ScanlineOrdering;
        fullscreen.Scaling          = desc->BufferDesc.Scaling;
        fullscreen.Windowed         = desc->Windowed;
        if (IDXGISwapChain1* ours = FgCreateFor(factory2.Get(), device, desc->OutputWindow, desc1, &fullscreen))
        {
            *swapChain = ours;
            return S_OK;
        }
    }
    return gRealCreateSwapChain(factory, device, desc, swapChain);
}

// Same bit layout = CopyResource between the two is legal (a typeless family)
static DXGI_FORMAT CopyFamily(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM:
        return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    default:
        return format;
    }
}

// CameraEvent.AfterEverything on the main camera (C# binds the camera target first): the frame before the UI.
// Unity draws the camera into its own texture and copies it onto the screen at the end of the frame (the UI goes on
// after this event), so that texture is the frame before the UI when it has the screen's size and texel layout. With
// the game resolution below the window's it is smaller and Unity scales it on: no copy of the screen's frame then.
static void __stdcall OnFgHudlessEvent(int)
{
    std::lock_guard<std::recursive_mutex> lock(gRenderMutex);
    FgSwapChain* swap = gFgSwap;
    if (!swap || !gFgPreparedNow || gFgHudlessNow || !gCtx11 || !swap->backBuffer11)
        return;
    if (!gFgUiProtection.load() || FgHdrBackBuffer(swap))
    {
        gFgHudlessWorks = false;   // switched back on: the first frame takes a copy before one is named
        return;
    }

    ComPtr<ID3D11RenderTargetView> view;
    gCtx11->OMGetRenderTargets(1, &view, nullptr);
    if (!view)
        return;
    ComPtr<ID3D11Resource> bound, ours;
    view->GetResource(&bound);
    swap->backBuffer11.As(&ours);
    ComPtr<ID3D11Texture2D> boundTexture;
    D3D11_TEXTURE2D_DESC boundDesc = {};
    if (bound && SUCCEEDED(bound.As(&boundTexture)))
        boundTexture->GetDesc(&boundDesc);
    bool screenFrame = boundTexture && (bound.Get() == ours.Get()
        || (boundDesc.Width == swap->width && boundDesc.Height == swap->height && boundDesc.SampleDesc.Count == 1
            && boundDesc.ArraySize == 1 && CopyFamily(boundDesc.Format) == CopyFamily(swap->format)));
    if (!screenFrame)
    {
        gFgHudlessWorks = false;
        if (!gFgLoggedHudlessSkip)
        {
            gFgLoggedHudlessSkip = true;
            Log("[FSR4] frame generation: the main camera ends in a %ux%u texture (format %d, %u samples), the screen is %ux%u "
                "(format %d) - the UI is not kept out of generated frames%s", boundDesc.Width, boundDesc.Height,
                (int)boundDesc.Format, boundDesc.SampleDesc.Count, swap->width, swap->height, (int)swap->format,
                boundDesc.Width < swap->width ? " (game resolution below the window's)" : "");
        }
        return;
    }

    if (!FgEnsureHudless(swap, gFgHudlessIndex))
    {
        gFgHudlessWorks = false;
        return;
    }
    gCtx11->CopyResource(gFgHudless11[gFgHudlessIndex].Get(), boundTexture.Get());
    gFgHudlessNow   = true;
    gFgHudlessWorks = true;
}

// ---------------------------------------------------------------- exports
// From the BepInEx preloader, before Unity makes its window's swap chain. startNow 0 = the game keeps its own swap chain
// until frame generation is switched on. Returns an FgStateCode.
FSR4_EXPORT int Fsr4FgInstall(const wchar_t* ffxDllDir, int startNow)
{
    std::lock_guard<std::recursive_mutex> lock(gRenderMutex);
    if (gFgState.load() != FG_NOT_INSTALLED)
        return gFgState.load();
    gFgState  = FG_FAILED;
    gFgDir    = ffxDllDir;
    gFgWanted = startNow != 0;
    if (startNow && !FgLoadLibraries())
        return FG_FAILED;

    ComPtr<IDXGIFactory2> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
    {
        Log("[FSR4] frame generation: no DXGI 1.2 factory - not installed");
        return FG_FAILED;
    }
    void** vtable = *reinterpret_cast<void***>(factory.Get());
    void** first  = &vtable[kSlotCreateSwapChain];
    SIZE_T span   = sizeof(void*) * (kSlotCreateSwapChainForHwnd - kSlotCreateSwapChain + 1);
    DWORD oldProtect = 0;
    if (!VirtualProtect(first, span, PAGE_READWRITE, &oldProtect))
    {
        Log("[FSR4] frame generation: the DXGI factory could not be hooked (%lu) - not installed", GetLastError());
        return FG_FAILED;
    }
    gRealCreateSwapChain        = reinterpret_cast<PfnCreateSwapChain>(vtable[kSlotCreateSwapChain]);
    gRealCreateSwapChainForHwnd = reinterpret_cast<PfnCreateSwapChainForHwnd>(vtable[kSlotCreateSwapChainForHwnd]);
    vtable[kSlotCreateSwapChain]        = reinterpret_cast<void*>(&HookCreateSwapChain);
    vtable[kSlotCreateSwapChainForHwnd] = reinterpret_cast<void*>(&HookCreateSwapChainForHwnd);
    VirtualProtect(first, span, oldProtect, &oldProtect);

    gFgState = FG_WAITING;
    LogV("[FSR4] frame generation: installed, waiting for the game's swap chain");
    return FG_WAITING;
}

FSR4_EXPORT int Fsr4FgGetState()
{
    return gFgState.load();
}

// 1 = frame generation was switched on or off, and the next resize of the game's swap chain carries it out
FSR4_EXPORT int Fsr4FgResizeNeeded()
{
    std::lock_guard<std::recursive_mutex> lock(gRenderMutex);
    return gFgGame && gFgGame->SwitchNeeded() ? 1 : 0;
}

// The game's swap chain while frame generation owns it (one reference for the caller), else null. For HDRSix: the
// game presents through this object, so its Present / ResizeBuffers are the ones to hook (IDXGISwapChain4 layout).
FSR4_EXPORT IDXGISwapChain* Fsr4FgGetSwapChain()
{
    std::lock_guard<std::recursive_mutex> lock(gRenderMutex);
    if (!gFgSwap)
        return nullptr;
    gFgSwap->AddRef();
    return gFgSwap;
}

// enabled 0 = no generated frames (see Fsr4FgResizeNeeded); debugFlags = FfxApiDispatchFramegenerationFlags
FSR4_EXPORT void Fsr4FgSetOptions(int enabled, int asyncCompute, int uiProtection, int debugFlags)
{
    bool wasWanted = gFgWanted.exchange(enabled != 0);
    if (enabled && !wasWanted && gFgState.load() == FG_OFF && FgHdrSixLoaded())
        Log("[FSR4] frame generation: with HDRSix it can only be switched on before the game starts");
    int failed = FG_FAILED;
    if (!enabled && gFgGame)
        gFgState.compare_exchange_strong(failed, FG_OFF);   // switched on again, it is tried again
    gFgAsync.store(asyncCompute != 0);
    gFgUiProtection.store(uiProtection != 0);
    gFgDebugFlags.store(debugFlags);
}

// camera: world-space position, up, right, forward (12 floats) for the frame in this param slot
FSR4_EXPORT void Fsr4FgSetCamera(int slot, const float* camera)
{
    if (!camera)
        return;
    FgCamera value;
    memcpy(value.position, camera, sizeof(float) * 3);
    memcpy(value.up, camera + 3, sizeof(float) * 3);
    memcpy(value.right, camera + 6, sizeof(float) * 3);
    memcpy(value.forward, camera + 9, sizeof(float) * 3);
    std::lock_guard<std::mutex> lock(gFgCameraMutex);
    gFgCameras[slot & (PARAM_SLOTS - 1)] = value;
}

FSR4_EXPORT void* Fsr4FgGetHudlessEventFunc()
{
    return (void*)&OnFgHudlessEvent;
}

// stats: [0] game frames presented, [1] of them with a generated frame, [2] generating now, [3] crashed this session,
// [4] generated frames with the UI kept out (HUD-less copy)
FSR4_EXPORT int Fsr4FgGetStats(unsigned long long* stats, int count)
{
    if (!stats || count < 4)
        return 0;
    stats[0] = gFgPresents;
    stats[1] = gFgGeneratedPresents;
    stats[2] = gFgGenerating ? 1 : 0;
    stats[3] = gFgBroken.load() ? 1 : 0;
    if (count < 5)
        return 4;
    stats[4] = gFgHudlessPresents;
    return 5;
}

FSR4_EXPORT int Fsr4FgGetVersion(char* buffer, int capacity)
{
    if (!buffer || capacity <= 0)
        return 0;
    strncpy_s(buffer, capacity, gFgVersionName, _TRUNCATE);
    return (int)strlen(buffer);
}
