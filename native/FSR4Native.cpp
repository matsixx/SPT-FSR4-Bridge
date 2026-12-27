// FSR4 Bridge - AMD FSR4 for Single Player Tarkov
// Copyright (C) 2026 matsix
// The FSR4 model-selection fix follows OptiScaler (GPL-3.0, copyright its contributors,
// <https://github.com/optiscaler/OptiScaler>): see the createModel section below.
//
// This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
// License version 3 as published by the Free Software Foundation. It is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
// See LICENSE.txt for the full license, or <https://www.gnu.org/licenses/>.

// SPTVR_FSR4.dll — native FSR4 bridge for SPT-VR.
//
// Tarkov/Unity runs D3D11; AMD's FSR4 (and the FSR 3.1.x providers in the same DLL) run on
// D3D12 only. This plugin bridges the two: per eye, the mod's render-res color/depth/motion
// textures are copied into shared (D3D11<->D3D12) textures, ffxDispatch runs the upscale on a
// private D3D12 queue, and the result is copied back into the mod's output RT. Sync is a single
// shared timeline fence (all GPU-side waits — the CPU never blocks in the frame loop).
//
// Everything executes on Unity's render thread via the IssuePluginEvent callback (the same
// pattern BSG's own DLSSImporter plugin uses); the C# side writes per-frame params into a small
// per-eye slot ring beforehand, so a lagging render thread can never read torn params.
//
// FSR version selection: ffxQuery(GetVersions) enumerates the providers exposed by
// amd_fidelityfx_loader_dx12/amd_fidelityfx_upscaler_dx12 (FSR4 shows up on RDNA4, and on RDNA3 via the
// FSR 4.1+ INT8 model, when the driver ships amdxcffx64). We pick the highest major-4 version when
// preferred, else the default provider (latest 3.1.x). This bridge is architecture-agnostic: AMD's provider
// picks the FP8 / INT8 / INT8 Lite model for the card, unless the player wants a lower one (ModelChoice.inl).
//
// Built against the MIT-licensed FidelityFX SDK 2.3.0 ffx-api headers (vendored under ffx/).

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <DirectXPackedVector.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include "ffx/api/include/ffx_api.h"
#include "ffx/api/include/ffx_api_types.h"
#include "ffx/api/include/dx12/ffx_api_dx12.h"
#include "ffx/upscalers/include/ffx_upscale.h"
#include "ffx/framegeneration/include/ffx_framegeneration.h"
#include "ffx/framegeneration/include/dx12/ffx_api_framegeneration_dx12.h"

using Microsoft::WRL::ComPtr;

#define FSR4_EXPORT extern "C" __declspec(dllexport)

// ---------------------------------------------------------------- status codes (mirrored in C#)
enum Fsr4Status : int
{
    FSR4_OK                  = 0,
    FSR4_NOT_INITIALIZED     = 1,
    FSR4_LOADER_MISSING      = 2,
    FSR4_ENTRYPOINTS_MISSING = 3,
    FSR4_DEVICE_FAILED       = 4,
    FSR4_INTEROP_UNSUPPORTED = 5,
    FSR4_NO_VERSIONS         = 6,
    FSR4_CONTEXT_FAILED      = 7,
    FSR4_DISPATCH_FAILED     = 8,
    FSR4_DEVICE_LOST         = 9,   // D3D12 device removed (renderer refresh) — RECOVERABLE: rebuild + retry
};

// context-creation flag bits passed from C# (not the raw FFX flags so C# stays decoupled)
enum Fsr4Flags : int
{
    FSR4F_HDR             = 1 << 0,
    FSR4F_DEPTH_INVERTED  = 1 << 1,
    FSR4F_DEPTH_INFINITE  = 1 << 2,
    FSR4F_AUTO_EXPOSURE   = 1 << 3,
    FSR4F_DEBUG_CHECKING  = 1 << 4,
    FSR4F_DYNAMIC_RES     = 1 << 5,
    FSR4F_PREFER_FSR4     = 1 << 6,
    FSR4F_RESET           = 1 << 7,  // per-frame history reset request
    FSR4F_MV_JITTER_CANCEL = 1 << 8, // motion vectors have the jitter baked in (FSR removes it)
    FSR4F_REACTIVE        = 1 << 9,  // opaque-only color supplied → auto-generate + feed a reactive mask
    FSR4F_MODEL_FIX       = 1 << 10, // force the ratio-appropriate FSR4 ML model (createModel hook)
    FSR4F_OPTIC           = 1 << 11, // optic/collimator on screen → lower reactive threshold (vanilla FSR3 does this)
    FSR4F_OFXR_EYE        = 1 << 12, // a headset eye: its inputs go to OFXR-Bridge's frame generation too
    FSR4F_FRAMEGEN        = 1 << 13, // the flatscreen eye: its inputs also go to AMD's frame generation (FrameGeneration.inl)
    FSR4F_MODEL_SHIFT     = 14,      // two bits: the FSR4 model the player wants (Fsr4Model, ModelChoice.inl)
    FSR4F_MODEL_MASK      = 3 << FSR4F_MODEL_SHIFT,
};

// Flags that only affect a single dispatch, never the ffx context. The stored eye.ctxFlags and the
// needCtxRebuild comparison MUST both mask exactly this set — a bit masked in one place but not the other
// makes them never match while it's set = context rebuild every frame.
static const int kPerDispatchFlags = FSR4F_RESET | FSR4F_REACTIVE | FSR4F_OPTIC | FSR4F_OFXR_EYE | FSR4F_FRAMEGEN;

// ---------------------------------------------------------------- logging (drained by C# into BepInEx log)
static std::mutex             gLogMutex;
static std::deque<std::string> gLogLines;

static void Log(const char* fmt, ...)
{
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    {
        std::lock_guard<std::mutex> lock(gLogMutex);
        if (gLogLines.size() > 256)
            gLogLines.pop_front();
        gLogLines.emplace_back(buf);
    }
    OutputDebugStringA(buf);
    OutputDebugStringA("\n");
}

// Verbose (per-texture / per-resize) diagnostics — OFF by default, toggled on by the "Debug Log" config.
// Keeps the normal console to a couple of one-time lines instead of the shared-texture-churn spam.
static std::atomic<bool> gVerbose{false};
#define LogV(...) do { if (gVerbose.load()) Log(__VA_ARGS__); } while (0)

// ---- render-thread phase profiler (Debug Log only) --------------------------------------------
// The whole DoRenderEvent runs on Unity's render thread (via IssuePluginEvent), so its total CPU
// time is added per-eye per-frame to the render thread — and on this CPU-bound game that converts
// ~1:1 to lost fps. This buckets each completed event so we can see WHERE the cost is: render-thread
// CPU (flush/allocStall/record) vs GPU serialization (big total, small CPU buckets). Only active
// when Debug Log (gVerbose) is on; single-threaded (render thread) so no locking. Logged every N.
enum PhaseId { PH_SETUP, PH_COPIES, PH_FLUSH, PH_ALLOCSTALL, PH_RECORD, PH_SUBMIT, PH_TOTAL, PH_COUNT };
static double        gPhaseAccum[PH_COUNT] = {};
static int           gPhaseSamples = 0;
static const int     kPhaseLogEvery = 200;
static LARGE_INTEGER gQpcFreq = {};

static inline double NowMs()
{
    if (gQpcFreq.QuadPart == 0) QueryPerformanceFrequency(&gQpcFreq);
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)gQpcFreq.QuadPart;
}

static void LogW(const wchar_t* prefix, const wchar_t* msg)
{
    char narrow[900];
    int  n = WideCharToMultiByte(CP_UTF8, 0, msg, -1, narrow, sizeof(narrow) - 1, nullptr, nullptr);
    narrow[n > 0 ? n : 0] = 0;
    char pre[100];
    n = WideCharToMultiByte(CP_UTF8, 0, prefix, -1, pre, sizeof(pre) - 1, nullptr, nullptr);
    pre[n > 0 ? n : 0] = 0;
    Log("%s%s", pre, narrow);
}

static void FfxMessageCallback(uint32_t type, const wchar_t* message)
{
    LogW(type == FFX_API_MESSAGE_TYPE_ERROR ? L"[ffx ERROR] " : L"[ffx warn] ", message);
}

// ---------------------------------------------------------------- global state
static std::recursive_mutex gRenderMutex;   // guards device/context/eye state across render events, preflight, invalidate
static std::atomic<int>     gStatus{FSR4_NOT_INITIALIZED};

static HMODULE      gLoaderModule   = nullptr;
static HMODULE      gUpscalerModule = nullptr;   // preloaded so the loader's by-name resolution hits it
static HMODULE      gFrameGenModule = nullptr;   // the same for frame generation (loaded by Fsr4FgInstall only)
static HMODULE      gDxilModule     = nullptr;   // the Agility SDK's DXIL validator
static std::wstring gFfxDir;                      // the native/ folder the DLLs live in
static PfnFfxCreateContext  pfnCreateContext  = nullptr;
static PfnFfxDestroyContext pfnDestroyContext = nullptr;
static PfnFfxConfigure      pfnConfigure      = nullptr;
static PfnFfxQuery          pfnQuery          = nullptr;
static PfnFfxDispatch       pfnDispatch       = nullptr;

// The AMD FFX provider (amd_fidelityfx_upscaler_dx12 / the driver's amdxcffx64) can access-violate
// inside these calls on some GPU/driver combos (observed: a non-RDNA4 AMD card during the first
// dispatch). A native AV in a third-party DLL isn't a C++ exception, so it would take the whole game
// down. These SEH shims turn such a crash into a sentinel return code, which the callers treat as a
// normal failure → FSR4 disables and the game falls back to its own FSR3. The shims are object-free
// (no C++ unwinding) so __try/__except is legal here.
static const ffxReturnCode_t FFX_SEH_CRASH = 0x0BADC0DE;

static ffxReturnCode_t SafeFfxQuery(ffxContext* ctx, ffxQueryDescHeader* desc)
{
    __try { return pfnQuery(ctx, desc); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return FFX_SEH_CRASH; }
}
static ffxReturnCode_t SafeFfxCreateContext(ffxContext* ctx, ffxCreateContextDescHeader* desc)
{
    __try { return pfnCreateContext(ctx, desc, nullptr); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return FFX_SEH_CRASH; }
}
static ffxReturnCode_t SafeFfxDispatch(ffxContext* ctx, ffxDispatchDescHeader* desc)
{
    __try { return pfnDispatch(ctx, desc); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return FFX_SEH_CRASH; }
}
static void SafeFfxDestroyContext(ffxContext* ctx)
{
    __try { pfnDestroyContext(ctx, nullptr); }
    __except (EXCEPTION_EXECUTE_HANDLER) { }
}
static ffxReturnCode_t SafeFfxConfigure(ffxContext* ctx, ffxConfigureDescHeader* desc)
{
    __try { return pfnConfigure(ctx, desc); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return FFX_SEH_CRASH; }
}

// ---------------------------------------------------------------------------------------------------
// FSR4 model-selection fix.
// The FSR4 provider ships one ML model per quality "preset": 0 NativeAA, 1 Quality/Ultra Quality,
// 2 Balanced, 3 Performance, 4 DRS (dynamic resolution), 5 Ultra Performance (OptiScaler's mapping).
// Two selections are wrong for us: a context created with FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION always
// gets the generalist DRS model (logged as "preset 4" at a 1.5x ratio), and Quality-range ratios
// (>= ~1.29x) sometimes get the NativeAA model, which wobbles. The public ffx-api doesn't expose model
// selection, so we detour the provider's internal createModel(context, preset, model) — located by
// signature in amdxcffx64 2.3.0 / amd_fidelityfx_upscaler_dx12 4.1.1 (the versions we target) — and
// replace those presets with the one matching the actual upscale ratio. From OptiScaler's
// FSR4ModelSelection (GPL-3.0, https://github.com/optiscaler/OptiScaler): the createModel signature
// (kCreateModelPattern = their pattern411), its arguments, the preset numbering and the 1.29 rule.
// The scanner, the hook and the ratio-to-preset table are ours. All createModel calls originate on the render thread
// inside our SafeFfx* SEH scopes, and hooks install on that same thread before the context exists, so
// there's no concurrent-patch or unguarded-crash window.

typedef uint64_t (*PfnCreateModel2)(void* context, uint32_t preset, void** model);

static std::atomic<bool>     gModelFixEnabled{false};
static std::atomic<float>    gModelFixRatio{1.0f};
static std::atomic<uint32_t> gModelPresetSeen{0xFFFFFFFF};
static std::atomic<uint32_t> gModelPresetUsed{0xFFFFFFFF};
static uint32_t gModelPresetLoggedSeen = 0xFFFFFFFF, gModelPresetLoggedUsed = 0xFFFFFFFF;

// createModel prologue, amdxcffx64 2.3.0 / amd_fidelityfx_upscaler_dx12 4.1.1.2740 (OptiScaler's pattern411).
static const char* kCreateModelPattern =
    "48 8B C4 48 89 58 ? 55 56 57 41 54 41 55 41 56 41 57 48 8D A8 ? ? ? ? 48 81 EC ? ? ? ? "
    "0F 29 70 ? 0F 29 78 ? 48 8B 05 ? ? ? ? 48 33 C4 48 89 85 ? ? ? ? 4D 8B E8 8B FA 48 8B";

struct ModelHook { uint8_t* target; PfnCreateModel2 trampoline; };
static ModelHook gModelHooks[2] = {};
static int       gModelHookCount = 0;

// IDA-style pattern scan over a module's executable sections.
static uint8_t* FindPattern(HMODULE mod, const char* pattern)
{
    if (!mod) return nullptr;
    uint8_t bytes[128]; uint8_t care[128]; int n = 0;
    for (const char* p = pattern; *p && n < 128;)
    {
        if (*p == ' ') { p++; continue; }
        if (*p == '?') { bytes[n] = 0; care[n] = 0; n++; p++; if (*p == '?') p++; continue; }
        auto hex = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            return -1;
        };
        int hi = hex(p[0]), lo = hex(p[1]);
        if (hi < 0 || lo < 0) return nullptr;
        bytes[n] = (uint8_t)((hi << 4) | lo); care[n] = 1; n++; p += 2;
    }
    if (n == 0) return nullptr;

    auto base = (uint8_t*)mod;
    auto dos  = (PIMAGE_DOS_HEADER)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    auto nt = (PIMAGE_NT_HEADERS)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (WORD s = 0; s < nt->FileHeader.NumberOfSections; s++, sec++)
    {
        if (!(sec->Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        uint8_t* start = base + sec->VirtualAddress;
        SIZE_T   size  = sec->Misc.VirtualSize;
        if (size < (SIZE_T)n) continue;
        for (SIZE_T i = 0; i + n <= size; i++)
        {
            SIZE_T j = 0;
            while (j < (SIZE_T)n && (!care[j] || start[i + j] == bytes[j])) j++;
            if (j == (SIZE_T)n) return start + i;
        }
    }
    return nullptr;
}

// Preset for a per-dimension upscale ratio; boundaries sit between the documented ratios
// (Quality 1.5, Balanced 1.7, Performance 2.0, Ultra Performance 3.0). 1.29 is OptiScaler's NativeAA cutoff.
static uint32_t PresetForRatio(float ratio)
{
    if (ratio < 1.29f) return 0;
    if (ratio < 1.6f)  return 1;
    if (ratio < 1.85f) return 2;
    if (ratio < 2.5f)  return 3;
    return 5;
}

static uint32_t CorrectModelPreset(uint32_t preset)
{
    uint32_t corrected = preset;
    float ratio = gModelFixRatio.load(std::memory_order_relaxed);
    if (gModelFixEnabled.load(std::memory_order_relaxed) && (preset == 4 || (preset == 0 && ratio >= 1.29f)))
        corrected = PresetForRatio(ratio);
    gModelPresetSeen.store(preset, std::memory_order_relaxed);
    gModelPresetUsed.store(corrected, std::memory_order_relaxed);
    return corrected;
}

// One hook fn per patched module (SDK dll + driver dll can both carry the function).
static uint64_t HookCreateModel0(void* c, uint32_t preset, void** m) { return gModelHooks[0].trampoline(c, CorrectModelPreset(preset), m); }
static uint64_t HookCreateModel1(void* c, uint32_t preset, void** m) { return gModelHooks[1].trampoline(c, CorrectModelPreset(preset), m); }

static int InstallModelHooksImpl()
{
    static const wchar_t* kMods[2] = { L"amdxcffx64.dll", L"amd_fidelityfx_upscaler_dx12.dll" };
    static bool scanned[2] = {};
    int installed = 0;
    for (int i = 0; i < 2 && gModelHookCount < 2; i++)
    {
        if (scanned[i]) continue;
        HMODULE mod = GetModuleHandleW(kMods[i]);
        if (!mod) continue;        // not loaded yet — a later call retries
        scanned[i] = true;         // a loaded module is scanned exactly once
        uint8_t* fn = FindPattern(mod, kCreateModelPattern);
        if (!fn)
        {
            Log("[FSR4] model-fix: createModel signature not found in %ws (unexpected provider version?)", kMods[i]);
            continue;
        }
        bool dup = false;
        for (int h = 0; h < gModelHookCount; h++)
            if (gModelHooks[h].target == fn) dup = true;
        if (dup) continue;

        uint8_t* tramp = (uint8_t*)VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        if (!tramp) continue;
        // The first 12 matched bytes (mov rax,rsp / mov [rax+d],rbx / push rbp,rsi,rdi / push r12) are
        // position-independent and end on an instruction boundary — safe to relocate verbatim.
        memcpy(tramp, fn, 12);
        tramp[12] = 0xFF; tramp[13] = 0x25;             // jmp [rip+0]
        *(uint32_t*)(tramp + 14) = 0;
        *(uint64_t*)(tramp + 18) = (uint64_t)(fn + 12);

        int slot = gModelHookCount;
        gModelHooks[slot].target     = fn;
        gModelHooks[slot].trampoline = (PfnCreateModel2)tramp;   // live before the entry patch
        void* hookFn = slot == 0 ? (void*)&HookCreateModel0 : (void*)&HookCreateModel1;

        DWORD old;
        if (!VirtualProtect(fn, 16, PAGE_EXECUTE_READWRITE, &old))
        {
            gModelHooks[slot] = {};
            VirtualFree(tramp, 0, MEM_RELEASE);
            continue;
        }
        uint8_t stub[12] = { 0x48, 0xB8, 0,0,0,0,0,0,0,0, 0xFF, 0xE0 };   // mov rax, imm64; jmp rax (rax is volatile at entry)
        memcpy(stub + 2, &hookFn, 8);
        memcpy(fn, stub, 12);
        VirtualProtect(fn, 16, old, &old);
        FlushInstructionCache(GetCurrentProcess(), fn, 16);

        gModelHookCount = slot + 1;
        installed++;
        Log("[FSR4] model-fix: hooked createModel in %ws at %p", kMods[i], fn);
    }
    return installed;
}

// Object-free SEH wrapper (same rule as the SafeFfx shims).
static int InstallModelHooksSafe()
{
    __try { return InstallModelHooksImpl(); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

static void LogModelPresetIfChanged()
{
    uint32_t seen = gModelPresetSeen.load(std::memory_order_relaxed);
    uint32_t used = gModelPresetUsed.load(std::memory_order_relaxed);
    if (seen == 0xFFFFFFFF || (seen == gModelPresetLoggedSeen && used == gModelPresetLoggedUsed))
        return;
    gModelPresetLoggedSeen = seen;
    gModelPresetLoggedUsed = used;
    Log("[FSR4] model preset %u -> %u (ratio %.2f%s)", seen, used,
        gModelFixRatio.load(std::memory_order_relaxed), seen != used ? ", corrected" : "");
}

static ComPtr<ID3D11Device>          g11;
static ComPtr<ID3D11Device1>         g11_1;
static ComPtr<ID3D11Device5>         g11_5;
static ComPtr<ID3D11DeviceContext>   gCtx11;
static ComPtr<ID3D11DeviceContext4>  gCtx11_4;
static ComPtr<ID3D12Device>          g12;
static ComPtr<ID3D12CommandQueue>    gQueue;
static ComPtr<ID3D12Fence>           gFence12;
static ComPtr<ID3D11Fence>           gFence11;
static UINT64                        gFenceValue = 0;
static HANDLE                        gFenceEvent = nullptr;

// enumerated upscaler versions (once per device)
static bool                  gVersionsQueried = false;
static std::vector<uint64_t> gVersionIds;
static std::vector<std::string> gVersionNames;
static uint64_t              gVersionIdFsr4 = 0;   // highest "4.x" version id (0 = none)
static uint64_t              gVersionId3x   = 0;   // highest "3.x" version id (0 = none)
static bool                  gForceProvider3x = false; // set after FSR4 crashed on this GPU (e.g. RDNA3)
static bool                  gChosenIsFsr4     = false;
static char                  gActiveVersionName[128] = "";   // what draws, for the log; under gLogMutex

// ---------------------------------------------------------------- per-eye state
struct SharedTex
{
    void*                   unityPtr = nullptr;   // last seen ID3D11Texture2D* (identity key)
    UINT                    width = 0, height = 0;
    DXGI_FORMAT             format = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12Resource>  res12;
    ComPtr<ID3D11Texture2D> tex11;
};

struct FrameParams
{
    void* colorTex;
    void* depthTex;
    void* mvecTex;
    void* outTex;
    void* opaqueTex;   // opaque-only color (pre-transparency) for reactive-mask generation; null = disabled
    void* afterAlphaTex; // color right after forward transparents (reactive-mask comparison); null = use colorTex
    int   renderW, renderH;
    int   outW, outH;
    float jitterX, jitterY;
    float mvScaleX, mvScaleY;
    float camNear, camFar, fovY;
    float dtMs;
    float sharpness;
    int   flags;
};

static const int PARAM_SLOTS   = 4;
static const int ALLOC_RING    = 3;

struct Eye
{
    FrameParams paramSlots[PARAM_SLOTS] = {};
    std::mutex  paramMutex;

    SharedTex color, depth, mvec, output, opaque, afterAlpha;
    ComPtr<ID3D12Resource> reactiveMask;   // D3D12-internal (not shared) UAV target for the reactive mask
    UINT reactiveW = 0, reactiveH = 0;

    ffxContext ctx = nullptr;
    UINT ctxOutW = 0, ctxOutH = 0;
    UINT ctxRenderW = 0, ctxRenderH = 0;
    int  ctxFlags = -1;
    int  forcedModel = 0;            // Fsr4Model, when the context runs another than AMD would pick
    bool firstDispatch = true;

    ComPtr<ID3D12CommandAllocator>    alloc[ALLOC_RING];
    UINT64                            allocFence[ALLOC_RING] = {};
    int                               allocIdx = 0;
    ComPtr<ID3D12GraphicsCommandList> cmdList;
};

static Eye gEyes[2];

// ---------------------------------------------------------------- helpers
static void DestroyEyeContext(Eye& eye)
{
    if (eye.ctx)
    {
        SafeFfxDestroyContext(&eye.ctx);
        eye.ctx = nullptr;
    }
    eye.forcedModel = 0;
    eye.firstDispatch = true;
}

static void ReleaseEyeResources(Eye& eye)
{
    DestroyEyeContext(eye);
    eye.color  = SharedTex{};
    eye.depth  = SharedTex{};
    eye.mvec   = SharedTex{};
    eye.output = SharedTex{};
    eye.opaque = SharedTex{};
    eye.afterAlpha = SharedTex{};
    eye.reactiveMask.Reset();
    eye.reactiveW = eye.reactiveH = 0;
}

// The reactive mask is a D3D12-INTERNAL target (not shared with D3D11): the generate-reactive dispatch
// writes it (UAV) and the upscale dispatch reads it, both on our private device — no cross-API handoff.
static bool EnsureReactiveMask(Eye& e, UINT w, UINT h)
{
    if (e.reactiveMask && e.reactiveW == w && e.reactiveH == h)
        return true;
    e.reactiveMask.Reset();

    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width            = w;
    rd.Height           = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels        = 1;
    rd.Format           = DXGI_FORMAT_R8_UNORM;   // FSR reactive mask format
    rd.SampleDesc       = {1, 0};
    rd.Layout           = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags            = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    HRESULT hr = g12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd,
                                              D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&e.reactiveMask));
    if (FAILED(hr))
    {
        Log("[FSR4] reactive mask create failed 0x%08lX", hr);
        return false;
    }
    e.reactiveW = w;
    e.reactiveH = h;
    return true;
}

static void WaitQueueIdle()
{
    if (!gQueue || !gFence12)
        return;
    UINT64 v = ++gFenceValue;
    gQueue->Signal(gFence12.Get(), v);
    if (gFence12->GetCompletedValue() < v)
    {
        gFence12->SetEventOnCompletion(v, gFenceEvent);
        WaitForSingleObject(gFenceEvent, 5000);
    }
}

static bool LoadFfxLibrary(const wchar_t* dir)
{
    if (pfnCreateContext)
        return true;

    gFfxDir = dir;

    wchar_t path[MAX_PATH];

    // Preload the DXIL validator so D3D12Core (Agility SDK) can validate the FSR4 shaders regardless
    // of the process DLL search path. Harmless if it isn't needed.
    swprintf_s(path, L"%s\\dxil.dll", dir);
    gDxilModule = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);

    // Preload the upscaler provider DLL first so the loader's internal by-name LoadLibrary
    // resolves to it regardless of the process's DLL search path (we live in a BepInEx plugin
    // folder, not next to the exe).
    swprintf_s(path, L"%s\\amd_fidelityfx_upscaler_dx12.dll", dir);
    gUpscalerModule = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!gUpscalerModule)
        Log("[FSR4] warning: amd_fidelityfx_upscaler_dx12.dll not preloaded (err %lu) — loader may still find it", GetLastError());

    swprintf_s(path, L"%s\\amd_fidelityfx_loader_dx12.dll", dir);
    gLoaderModule = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!gLoaderModule)
    {
        Log("[FSR4] FAILED to load amd_fidelityfx_loader_dx12.dll from plugin dir (err %lu)", GetLastError());
        gStatus = FSR4_LOADER_MISSING;
        return false;
    }

    pfnCreateContext  = (PfnFfxCreateContext)GetProcAddress(gLoaderModule, "ffxCreateContext");
    pfnDestroyContext = (PfnFfxDestroyContext)GetProcAddress(gLoaderModule, "ffxDestroyContext");
    pfnConfigure      = (PfnFfxConfigure)GetProcAddress(gLoaderModule, "ffxConfigure");
    pfnQuery          = (PfnFfxQuery)GetProcAddress(gLoaderModule, "ffxQuery");
    pfnDispatch       = (PfnFfxDispatch)GetProcAddress(gLoaderModule, "ffxDispatch");

    if (!pfnCreateContext || !pfnDestroyContext || !pfnQuery || !pfnDispatch)
    {
        // Some packagings export the api from the upscaler DLL instead — try it before giving up.
        if (gUpscalerModule)
        {
            pfnCreateContext  = (PfnFfxCreateContext)GetProcAddress(gUpscalerModule, "ffxCreateContext");
            pfnDestroyContext = (PfnFfxDestroyContext)GetProcAddress(gUpscalerModule, "ffxDestroyContext");
            pfnConfigure      = (PfnFfxConfigure)GetProcAddress(gUpscalerModule, "ffxConfigure");
            pfnQuery          = (PfnFfxQuery)GetProcAddress(gUpscalerModule, "ffxQuery");
            pfnDispatch       = (PfnFfxDispatch)GetProcAddress(gUpscalerModule, "ffxDispatch");
        }
        if (!pfnCreateContext || !pfnDestroyContext || !pfnQuery || !pfnDispatch)
        {
            Log("[FSR4] ffx-api entry points not found in loader/upscaler DLLs");
            gStatus = FSR4_ENTRYPOINTS_MISSING;
            return false;
        }
        Log("[FSR4] ffx-api entry points resolved from amd_fidelityfx_upscaler_dx12.dll");
    }
    else
    {
        Log("[FSR4] ffx-api entry points resolved from amd_fidelityfx_loader_dx12.dll");
    }
    return true;
}

// Create the D3D12 device, opting into the bundled DirectX 12 Agility SDK runtime (D3D12Core.dll)
// FIRST. FSR4 4.1.1 requires Shader Model 6.6, which per AMD requires the DX12 Agility SDK 1.4.9+ —
// the OS's built-in D3D12 runtime is too old, so without this the FSR4 shaders (especially the RDNA3
// INT8 path) access-violate on dispatch. We opt in at runtime via CreateDeviceFactory (works from a
// plugin DLL — the usual exe-export method isn't available to us). Falls back to the OS runtime if the
// Agility core is missing or the opt-in is refused.
static HRESULT CreateD3D12DeviceWithAgility(IDXGIAdapter* adapter, ComPtr<ID3D12Device>& device)
{
    std::wstring coreDirW = gFfxDir + L"\\D3D12\\";     // folder holding D3D12Core.dll
    char coreDir[MAX_PATH] = {};
    WideCharToMultiByte(CP_UTF8, 0, coreDirW.c_str(), -1, coreDir, sizeof(coreDir) - 1, nullptr, nullptr);

    ComPtr<ID3D12SDKConfiguration1> sdkConfig;
    if (SUCCEEDED(D3D12GetInterface(CLSID_D3D12SDKConfiguration, IID_PPV_ARGS(&sdkConfig))))
    {
        ComPtr<ID3D12DeviceFactory> factory;
        // 616 = the Agility SDK version the FSR SDK 2.3 sample ships (well past the required 1.4.9).
        HRESULT hrf = sdkConfig->CreateDeviceFactory(616, coreDir, IID_PPV_ARGS(&factory));
        if (SUCCEEDED(hrf) && factory)
        {
            HRESULT hrd = factory->CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device));
            if (SUCCEEDED(hrd) && device)
            {
                LogV("[FSR4] D3D12 device via Agility SDK v616 (SM 6.6 available for FSR4) — %s", coreDir);
                return S_OK;
            }
            Log("[FSR4] Agility CreateDevice failed (0x%08lX) — falling back to OS D3D12", hrd);
        }
        else
        {
            Log("[FSR4] Agility CreateDeviceFactory failed (0x%08lX, path=%s) — falling back to OS D3D12 "
                "(FSR4 may be unavailable / RDNA3 will crash → 3.1.x). Enable Windows Developer Mode if this persists.", hrf, coreDir);
        }
    }
    else
    {
        Log("[FSR4] D3D12GetInterface(SDKConfiguration) unavailable — OS D3D12 too old for the Agility opt-in");
    }

    return D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device));
}

static bool FgOwnsDevice();   // FrameGeneration.inl: AMD's swap chain presents on gQueue
static void RefuseForcedModels(const char* reason);   // ModelChoice.inl

// Bring up the D3D11 views + the private D3D12 device/queue/fence for Unity's D3D11 device.
static bool EnsureDevicesFor(ID3D11Device* unityDevice)
{
    // Re-validate against Unity's CURRENT D3D11 device every call. On a renderer refresh (EFT does one
    // when the SteamVR dashboard opens) the game can recreate its D3D11 device; our cached device,
    // context, shared textures and interop fence are then stranded on the OLD device, and the very next
    // CopyResource runs cross-device → driver crash. If the device changed, fully tear down and rebuild
    // from the new one. Costs the FSR4 model-reload hitch, but ONLY on an actual device change — and a
    // one-time hitch beats a crash. (No-op on the common case where the device is unchanged.)
    ComPtr<ID3D11Device> curDev = unityDevice;

    // Two ways the interop can go stale across a renderer refresh (SteamVR dashboard lowers the game's
    // res in the background): (a) Unity recreates its D3D11 device, or (b) — the one actually observed —
    // OUR private D3D12 device gets DEVICE_REMOVED. Either way, keep going with the dead device = every
    // op fails (0x887A0005) → we'd drop FSR4 for the whole session. Detect both and fully rebuild.
    HRESULT devReason  = g12 ? g12->GetDeviceRemovedReason() : S_OK;
    bool deviceLost    = FAILED(devReason);
    bool d3d11Changed  = g12 && curDev.Get() != g11.Get();

    if (g12 && !deviceLost && !d3d11Changed)
        return true;

    if (g12)
    {
        // The frame generation swap chain holds this device and queue for the window's whole life.
        if (FgOwnsDevice())
        {
            Log("[FSR4] %s while frame generation presents on our D3D12 device — FSR4 off for this session",
                deviceLost ? "D3D12 device removed" : "Unity's D3D11 device changed");
            gStatus = FSR4_DEVICE_FAILED;
            return false;
        }
        if (deviceLost)
            Log("[FSR4] D3D12 device REMOVED (reason 0x%08lX) — full rebuild", (unsigned long)devReason);
        else
            Log("[FSR4] Unity D3D11 device changed (renderer refresh) — full rebuild");
        if (devReason == DXGI_ERROR_DEVICE_HUNG)
            RefuseForcedModels("hung the graphics card");
        if (!deviceLost)
            WaitQueueIdle();   // only touch the queue/fence while the device is still alive
        for (int e = 0; e < 2; e++)
        {
            ReleaseEyeResources(gEyes[e]);
            for (int i = 0; i < ALLOC_RING; i++) gEyes[e].alloc[i].Reset();
            gEyes[e].cmdList.Reset();
        }
        gFence11.Reset(); gFence12.Reset(); gQueue.Reset(); g12.Reset();
        gCtx11_4.Reset(); gCtx11.Reset(); g11_5.Reset(); g11_1.Reset(); g11.Reset();
        if (gFenceEvent) { CloseHandle(gFenceEvent); gFenceEvent = nullptr; }
        gVersionsQueried = false;
    }

    g11 = curDev;
    g11->GetImmediateContext(&gCtx11);

    if (FAILED(g11.As(&g11_1)) || FAILED(g11.As(&g11_5)) || FAILED(gCtx11.As(&gCtx11_4)))
    {
        Log("[FSR4] D3D11.4 interfaces unavailable (fence interop unsupported on this system)");
        gStatus = FSR4_INTEROP_UNSUPPORTED;
        return false;
    }

    // D3D12 device on the SAME adapter as Unity's D3D11 device.
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(g11.As(&dxgiDevice)) || FAILED(dxgiDevice->GetAdapter(&adapter)))
    {
        Log("[FSR4] failed to resolve DXGI adapter from Unity's device");
        gStatus = FSR4_DEVICE_FAILED;
        return false;
    }

    HRESULT hr = CreateD3D12DeviceWithAgility(adapter.Get(), g12);
    if (FAILED(hr))
    {
        Log("[FSR4] D3D12CreateDevice failed (0x%08lX)", hr);
        gStatus = FSR4_DEVICE_FAILED;
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(g12->CreateCommandQueue(&qd, IID_PPV_ARGS(&gQueue))))
    {
        Log("[FSR4] failed to create D3D12 command queue");
        gStatus = FSR4_DEVICE_FAILED;
        return false;
    }

    // One shared timeline fence drives all cross-API sync.
    if (FAILED(g12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&gFence12))))
    {
        Log("[FSR4] failed to create shared D3D12 fence");
        gStatus = FSR4_DEVICE_FAILED;
        return false;
    }
    HANDLE fenceHandle = nullptr;
    if (FAILED(g12->CreateSharedHandle(gFence12.Get(), nullptr, GENERIC_ALL, nullptr, &fenceHandle)) ||
        FAILED(g11_5->OpenSharedFence(fenceHandle, IID_PPV_ARGS(&gFence11))))
    {
        if (fenceHandle) CloseHandle(fenceHandle);
        Log("[FSR4] failed to share fence into D3D11 — interop unsupported");
        gStatus = FSR4_INTEROP_UNSUPPORTED;
        return false;
    }
    CloseHandle(fenceHandle);
    gFenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    for (int e = 0; e < 2; e++)
    {
        for (int i = 0; i < ALLOC_RING; i++)
            g12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&gEyes[e].alloc[i]));
        g12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, gEyes[e].alloc[0].Get(), nullptr, IID_PPV_ARGS(&gEyes[e].cmdList));
        gEyes[e].cmdList->Close();
    }

    DXGI_ADAPTER_DESC ad = {};
    adapter->GetDesc(&ad);
    LogW(L"[FSR4] D3D12 device created on adapter: ", ad.Description);
    return true;
}

static bool EnsureDevices(ID3D11Texture2D* anyUnityTex)
{
    ComPtr<ID3D11Device> device;
    anyUnityTex->GetDevice(&device);
    return EnsureDevicesFor(device.Get());
}

static bool QueryVersions(ID3D12Device* device)
{
    ffxQueryDescGetVersions q = {};
    q.header.type    = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    q.device         = device;
    uint64_t count   = 0;
    q.outputCount    = &count;

    ffxReturnCode_t rc = SafeFfxQuery(nullptr, &q.header);
    if (rc != FFX_API_RETURN_OK || count == 0)
    {
        Log("[FSR4] version query failed (rc=0x%X%s, count=%llu)", rc,
            rc == FFX_SEH_CRASH ? " CRASHED" : "", (unsigned long long)count);
        return false;
    }

    std::vector<uint64_t>    ids(count);
    std::vector<const char*> names(count);
    q.versionIds   = ids.data();
    q.versionNames = names.data();
    rc = SafeFfxQuery(nullptr, &q.header);
    if (rc != FFX_API_RETURN_OK)
    {
        Log("[FSR4] version id/name query failed (rc=0x%X)", rc);
        return false;
    }

    gVersionIds.clear();
    gVersionNames.clear();
    int bestFsr4 = -1, best3x = -1;
    for (uint64_t i = 0; i < count; i++)
    {
        const char* name = names[i] ? names[i] : "?";
        gVersionIds.push_back(ids[i]);
        gVersionNames.emplace_back(name);
        LogV("[FSR4] available upscaler version: %s (id 0x%016llX)", name, (unsigned long long)ids[i]);

        // Providers report names beginning with the major version, e.g. "4.1.1" / "3.1.5" (maybe with
        // an "FSR " prefix). Track the highest 4.x (FSR4) and the highest 3.x (FSR 3.1.x) separately.
        const char* p = name;
        while (*p && (*p < '0' || *p > '9')) p++;   // skip any "FSR " style prefix
        if (*p == '4' && p[1] == '.')
        {
            if (bestFsr4 < 0 || strcmp(name, gVersionNames[bestFsr4].c_str()) > 0) bestFsr4 = (int)i;
        }
        else if (*p == '3' && p[1] == '.')
        {
            if (best3x < 0 || strcmp(name, gVersionNames[best3x].c_str()) > 0) best3x = (int)i;
        }
    }
    gVersionIdFsr4 = bestFsr4 >= 0 ? gVersionIds[bestFsr4] : 0;
    gVersionId3x   = best3x   >= 0 ? gVersionIds[best3x]   : 0;
    return true;
}

static const char* VersionName(uint64_t versionId)
{
    for (size_t i = 0; i < gVersionIds.size(); i++)
        if (gVersionIds[i] == versionId)
            return gVersionNames[i].c_str();
    return "(none)";
}

static void QueryVersionsOnce()
{
    if (gVersionsQueried)
        return;
    gVersionsQueried = true;
    if (!QueryVersions(g12.Get()))
    {
        gStatus = FSR4_NO_VERSIONS;
        return;
    }
    Log("[FSR4] providers: FSR4=%s, 3.1.x=%s", VersionName(gVersionIdFsr4), VersionName(gVersionId3x));
}

// The choice of FSR4's model, and creating upscalers
#include "ModelChoice.inl"

// Picks the version override for a new context: FSR4 when preferred + available + not disabled after a
// crash; otherwise the 3.1.x provider. Returns 0 only if neither is enumerable (falls to ffx default).
static uint64_t ResolveProviderVersionId(bool preferFsr4)
{
    if (preferFsr4 && !gForceProvider3x && gVersionIdFsr4 != 0)
    {
        gChosenIsFsr4 = true;
        return gVersionIdFsr4;
    }
    gChosenIsFsr4 = false;
    return gVersionId3x;   // force the 3.1.x provider (0 → ffx default only if no 3.x enumerated)
}

// The log names what draws whenever that changes: AMD's version number alone does not say it
static void ReportActive(ffxContext* context)
{
    ffxQueryGetProviderVersion provider = {};
    provider.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    bool named = SafeFfxQuery(context, &provider.header) == FFX_API_RETURN_OK && provider.versionName;
    const char* version = named ? provider.versionName : "?";

    char active[128];
    int model = RunningModel(*context);
    if (model == MODEL_FSR3 && *version == '4')
        snprintf(active, sizeof(active), "FSR 3 (AMD's %s has no FSR4 model for this card)", version);
    else if (model == MODEL_FP8 || model == MODEL_INT8 || model == MODEL_INT8_LITE)
        snprintf(active, sizeof(active), "FSR4 %s (%s)", version, ModelName(model));
    else
        snprintf(active, sizeof(active), "%s %s", gChosenIsFsr4 ? "FSR4" : "FSR", version);

    bool changed;
    {
        std::lock_guard<std::mutex> lock(gLogMutex);
        changed = strcmp(active, gActiveVersionName) != 0;
        strncpy_s(gActiveVersionName, active, _TRUNCATE);
    }
    if (changed)
        Log("[FSR4] active — %s", active);
}

static bool CreateEyeContext(Eye& eye, UINT renderW, UINT renderH, UINT outW, UINT outH, int flags)
{
    DestroyEyeContext(eye);

    if (flags & FSR4F_MODEL_FIX)
        InstallModelHooksSafe();   // providers are loaded by the version enumeration, so usually a no-op

    uint32_t ffxFlags = 0;
    if (flags & FSR4F_HDR)            ffxFlags |= FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE;
    if (flags & FSR4F_DEPTH_INVERTED) ffxFlags |= FFX_UPSCALE_ENABLE_DEPTH_INVERTED;
    if (flags & FSR4F_DEPTH_INFINITE) ffxFlags |= FFX_UPSCALE_ENABLE_DEPTH_INFINITE;
    if (flags & FSR4F_AUTO_EXPOSURE)  ffxFlags |= FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
    if (flags & FSR4F_DEBUG_CHECKING) ffxFlags |= FFX_UPSCALE_ENABLE_DEBUG_CHECKING;
    if (flags & FSR4F_DYNAMIC_RES)    ffxFlags |= FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION;
    if (flags & FSR4F_MV_JITTER_CANCEL) ffxFlags |= FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION;

    // Dynamic resolution (VR): maxRenderSize = output, so any render res up to the output works without
    // recreating the context — transient renderer refreshes (SteamVR dashboard!) never pay the FSR4
    // model-reload hitch. Without it (flatscreen) the context is sized to the real render res and rebuilt
    // when that changes, which only happens on a quality change.
    bool dynamicRes = (flags & FSR4F_DYNAMIC_RES) != 0;
    UpscalerRequest request = {g12.Get(), dynamicRes ? outW : renderW, dynamicRes ? outH : renderH, outW, outH, ffxFlags};

    bool preferFsr4 = (flags & FSR4F_PREFER_FSR4) != 0;
    uint64_t versionId = ResolveProviderVersionId(preferFsr4);

    int model = gChosenIsFsr4 ? ModelToForce(flags) : MODEL_AUTOMATIC;
    if (model != MODEL_AUTOMATIC && !ProveModel(versionId, model))
        model = MODEL_AUTOMATIC;
    auto create = [&]() -> ffxReturnCode_t
    {
        if (model == MODEL_AUTOMATIC)
            return CreateUpscaler(request, versionId, &eye.ctx);
        return CreateForcedUpscaler(request, versionId, model, &eye.ctx) ? FFX_API_RETURN_OK : FFX_API_RETURN_ERROR;
    };
    ffxReturnCode_t rc = create();
    if (rc != FFX_API_RETURN_OK && model != MODEL_AUTOMATIC)
    {
        RefuseModel(model, "could not be created");
        model = MODEL_AUTOMATIC;
        rc = create();
    }

    // If creating the FSR4 context itself crashed, permanently drop to the 3.1.x provider and retry.
    if (rc == FFX_SEH_CRASH && gChosenIsFsr4 && !gForceProvider3x)
    {
        Log("[FSR4] FSR4 context creation crashed on this GPU — switching to the FSR 3.1.x provider");
        gForceProvider3x = true;
        versionId = ResolveProviderVersionId(preferFsr4);
        rc = create();
    }
    // A non-crash refusal of the override — retry with the ffx default provider.
    else if (rc != FFX_API_RETURN_OK && rc != FFX_SEH_CRASH && versionId != 0)
    {
        Log("[FSR4] context creation with version override failed (rc=0x%X) — retrying default provider", rc);
        versionId = 0;
        gChosenIsFsr4 = false;
        rc = create();
    }

    // If this create lazily loaded a provider dll, the pre-create install missed it and THIS context's
    // model was chosen unhooked — hook now and recreate once so the correction actually applies.
    if (rc == FFX_API_RETURN_OK && (flags & FSR4F_MODEL_FIX) && InstallModelHooksSafe() > 0)
    {
        Log("[FSR4] model-fix: provider dll loaded during context create — recreating with hooks live");
        WaitQueueIdle();
        SafeFfxDestroyContext(&eye.ctx);
        eye.ctx = nullptr;
        rc = create();
    }
    if (rc != FFX_API_RETURN_OK)
    {
        Log("[FSR4] ffxCreateContext failed (rc=0x%X%s, out %ux%u, flags 0x%X)", rc,
            rc == FFX_SEH_CRASH ? " CRASHED — disabling FSR4, game will fall back to FSR3" : "", outW, outH, ffxFlags);
        gStatus = FAILED(g12->GetDeviceRemovedReason()) ? FSR4_DEVICE_LOST : FSR4_CONTEXT_FAILED;
        return false;
    }
    LogV("[FSR4] upscale context created (out %ux%u, flags 0x%X)", outW, outH, ffxFlags);
    ReportActive(&eye.ctx);

    eye.ctxOutW = outW;
    eye.ctxOutH = outH;
    eye.ctxRenderW = renderW;
    eye.ctxRenderH = renderH;
    eye.ctxFlags = flags & ~kPerDispatchFlags;   // same mask as the needCtxRebuild comparison
    eye.forcedModel = model;
    eye.firstDispatch = true;
    return true;
}

// D3D11 OpenSharedResource1 rejects TYPELESS formats (E_INVALIDARG), and Unity's HDR render
// targets are frequently created typeless. Map the typeless families to a concrete typed format
// that's copy-compatible (same bit layout) with whatever Unity actually views them as.
static DXGI_FORMAT CoerceTypedFormat(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:     return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:     return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R32G32_TYPELESS:       return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16_TYPELESS:       return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32_TYPELESS:          return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:          return DXGI_FORMAT_R16_FLOAT;
    case DXGI_FORMAT_R8_TYPELESS:           return DXGI_FORMAT_R8_UNORM;
    default:                                return f;
    }
}

// One texture both devices see: created on our D3D12 device (HEAP_FLAG_SHARED), opened into Unity's D3D11
// device via OpenSharedResource1 so we can CopyResource against Unity's textures. Sync is fence-based; the
// FSR backend restores every external resource to its declared initial state (COMMON) at the end of
// each dispatch (UnregisterResourcesDX12), so the cross-API handoff stays COMMON-consistent.
//
// OpenSharedResource1 is picky about the D3D12 resource flags (observed: E_INVALIDARG for a plain
// R16G16B16A16_FLOAT on RX 9070 XT). We try a few flag combos, most-compatible first, and use the
// first that actually opens — logging each attempt so a total failure is diagnosable.
static bool CreateSharedPair(UINT width, UINT height, DXGI_FORMAT format, bool needUav, const char* label,
                             ComPtr<ID3D12Resource>& outRes12, ComPtr<ID3D11Texture2D>& outTex11)
{
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    const D3D12_RESOURCE_FLAGS uavFlag = needUav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
                                                 : D3D12_RESOURCE_FLAG_NONE;
    struct Combo { D3D12_RESOURCE_FLAGS flags; const char* name; };
    const Combo combos[] = {
        { D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | uavFlag,                                             "RT" },
        { uavFlag,                                                                                       "plain" },
        { D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | uavFlag | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS, "RT+SA" },
    };

    for (const Combo& c : combos)
    {
        ComPtr<ID3D12Resource> res12;
        D3D12_RESOURCE_DESC rd = {};
        rd.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width            = width;
        rd.Height           = height;
        rd.DepthOrArraySize = 1;
        rd.MipLevels        = 1;
        rd.Format           = format;
        rd.SampleDesc       = {1, 0};
        rd.Layout           = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rd.Flags            = c.flags;

        HRESULT hr = g12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &rd,
                                                  D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&res12));
        if (FAILED(hr))
        {
            LogV("[FSR4] %s create[%s] failed 0x%08lX", label, c.name, hr);
            continue;
        }

        HANDLE handle = nullptr;
        hr = g12->CreateSharedHandle(res12.Get(), nullptr, GENERIC_ALL, nullptr, &handle);
        if (FAILED(hr))
        {
            Log("[FSR4] %s CreateSharedHandle[%s] failed 0x%08lX", label, c.name, hr);
            continue;
        }

        ComPtr<ID3D11Texture2D> tex11;
        hr = g11_1->OpenSharedResource1(handle, IID_PPV_ARGS(&tex11));
        CloseHandle(handle);
        if (FAILED(hr))
        {
            LogV("[FSR4] %s OpenSharedResource1[%s] failed 0x%08lX", label, c.name, hr);
            continue;
        }

        outRes12 = res12;
        outTex11 = tex11;
        LogV("[FSR4] shared %s texture created via '%s': %ux%u fmt %d%s", label, c.name, width, height, format, needUav ? " +UAV" : "");
        return true;
    }

    Log("[FSR4] ALL sharing combos failed for %s (%ux%u fmt %d) — cross-API texture sharing unsupported here",
        label, width, height, format);
    return false;
}

// (Re)build one shared D3D12<->D3D11 texture mirroring the given Unity texture.
static bool EnsureSharedTex(SharedTex& st, ID3D11Texture2D* unityTex, bool needUav, const char* label)
{
    D3D11_TEXTURE2D_DESC ud = {};
    unityTex->GetDesc(&ud);

    if (st.tex11 && st.unityPtr == unityTex && st.width == ud.Width && st.height == ud.Height && st.format == ud.Format)
        return true;

    if (ud.SampleDesc.Count > 1)
    {
        Log("[FSR4] %s texture is MSAA — unsupported", label);
        return false;
    }

    st = SharedTex{};

    DXGI_FORMAT sharedFmt = CoerceTypedFormat(ud.Format);
    LogV("[FSR4] %s: unity desc %ux%u fmt %d (->%d) arraySize %u mips %u miscFlags 0x%X",
        label, ud.Width, ud.Height, ud.Format, sharedFmt, ud.ArraySize, ud.MipLevels, ud.MiscFlags);

    if (!CreateSharedPair(ud.Width, ud.Height, sharedFmt, needUav, label, st.res12, st.tex11))
        return false;
    st.unityPtr = unityTex;
    st.width    = ud.Width;
    st.height   = ud.Height;
    st.format   = ud.Format;
    return true;
}

// ---------------------------------------------------------------- OFXR frame-generation guides
// OFXR-Bridge (an OpenXR layer) makes its frame generation from a game's motion vectors and depth, taken from the game's DLSS
// calls: it hooks NVSDK_NGX_D3D11_CreateFeature / EvaluateFeature / ReleaseFeature in any loaded _nvngx.dll, copies the textures
// of each Evaluate onto its own D3D12 device and tags the Output texture. The tag follows whole-texture copies, and OFXR uses the
// guides for the headset image that carries it. On a GPU without DLSS nothing makes those calls, so ofxr/_nvngx.dll (the three
// entry points, nothing behind them) is loaded and called per eye with what the upscale used. Output = the eye's final image:
// Unity draws its last pass into the headset image (a draw, not a copy the tag could follow), so OFXR_HEADSET reads it off the
// render target bound at the end of the eye's camera; OFXR_UPSCALED tags the upscaled image instead.
enum OfxrMode : int { OFXR_OFF = 0, OFXR_HEADSET = 1, OFXR_UPSCALED = 2 };

// NGX's parameter table: its vtable is the ABI (the same declaration order as NVIDIA's header, MSVC lays out both)
struct NgxParameter
{
    virtual void Set(const char* name, unsigned long long value) = 0;
    virtual void Set(const char* name, float value) = 0;
    virtual void Set(const char* name, double value) = 0;
    virtual void Set(const char* name, unsigned int value) = 0;
    virtual void Set(const char* name, int value) = 0;
    virtual void Set(const char* name, ID3D11Resource* value) = 0;
    virtual void Set(const char* name, ID3D12Resource* value) = 0;
    virtual void Set(const char* name, void* value) = 0;
    virtual int Get(const char* name, unsigned long long* value) const = 0;
    virtual int Get(const char* name, float* value) const = 0;
    virtual int Get(const char* name, double* value) const = 0;
    virtual int Get(const char* name, unsigned int* value) const = 0;
    virtual int Get(const char* name, int* value) const = 0;
    virtual int Get(const char* name, ID3D11Resource** value) const = 0;
    virtual int Get(const char* name, ID3D12Resource** value) const = 0;
    virtual int Get(const char* name, void** value) const = 0;
    virtual void Reset() = 0;
};
struct NgxHandle { unsigned int Id; };

static const int kNgxSuccess       = 0x1;
static const int kNgxFail          = (int)0xBAD00000;
static const int kNgxSuperSampling = 1;
// DLSS feature create flags
static const int kNgxIsHdr = 1 << 0, kNgxMvLowRes = 1 << 1, kNgxMvJittered = 1 << 2, kNgxDepthInverted = 1 << 3;

// Named numbers and textures. A number reads back as any number type, as NGX's own table does.
class NgxTable final : public NgxParameter
{
    struct Entry { const char* name; double number; void* pointer; bool isPointer; bool isD3D12; };
    Entry entries[32] = {};
    int   entryCount = 0;

    const Entry* Find(const char* name) const
    {
        for (int index = 0; index < entryCount; index++)
            if (strcmp(entries[index].name, name) == 0)
                return &entries[index];
        return nullptr;
    }
    Entry* Slot(const char* name)
    {
        if (const Entry* found = Find(name))
            return const_cast<Entry*>(found);
        if (entryCount >= 32)
            return nullptr;
        Entry* added = &entries[entryCount++];
        added->name = name;
        return added;
    }
    void Number(const char* name, double value)
    {
        if (Entry* entry = Slot(name)) { entry->number = value; entry->isPointer = false; }
    }
    void Pointer(const char* name, void* value, bool isD3D12)
    {
        if (Entry* entry = Slot(name)) { entry->pointer = value; entry->isPointer = true; entry->isD3D12 = isD3D12; }
    }
    template <class T> int ReadNumber(const char* name, T* value) const
    {
        const Entry* entry = Find(name);
        if (!entry || entry->isPointer || !value) return kNgxFail;
        *value = (T)entry->number;
        return kNgxSuccess;
    }
    int ReadPointer(const char* name, void** value, bool wantD3D12) const
    {
        const Entry* entry = Find(name);
        if (!entry || !entry->isPointer || !value || entry->isD3D12 != wantD3D12) return kNgxFail;
        *value = entry->pointer;
        return kNgxSuccess;
    }

public:
    void Set(const char* name, unsigned long long value) override { Number(name, (double)value); }
    void Set(const char* name, float value) override              { Number(name, value); }
    void Set(const char* name, double value) override             { Number(name, value); }
    void Set(const char* name, unsigned int value) override       { Number(name, value); }
    void Set(const char* name, int value) override                { Number(name, value); }
    void Set(const char* name, ID3D11Resource* value) override    { Pointer(name, value, false); }
    void Set(const char* name, ID3D12Resource* value) override    { Pointer(name, value, true); }
    void Set(const char* name, void* value) override              { Pointer(name, value, false); }
    int Get(const char* name, unsigned long long* value) const override { return ReadNumber(name, value); }
    int Get(const char* name, float* value) const override              { return ReadNumber(name, value); }
    int Get(const char* name, double* value) const override             { return ReadNumber(name, value); }
    int Get(const char* name, unsigned int* value) const override       { return ReadNumber(name, value); }
    int Get(const char* name, int* value) const override                { return ReadNumber(name, value); }
    int Get(const char* name, ID3D11Resource** value) const override    { return ReadPointer(name, (void**)value, false); }
    int Get(const char* name, ID3D12Resource** value) const override    { return ReadPointer(name, (void**)value, true); }
    int Get(const char* name, void** value) const override
    {
        const Entry* entry = Find(name);
        if (!entry || !entry->isPointer || !value) return kNgxFail;
        *value = entry->pointer;
        return kNgxSuccess;
    }
    void Reset() override { entryCount = 0; }
};

typedef int (__cdecl *PfnNgxCreate)(ID3D11DeviceContext*, int, NgxParameter*, NgxHandle**);
typedef int (__cdecl *PfnNgxEvaluate)(ID3D11DeviceContext*, const NgxHandle*, const NgxParameter*, void*);
typedef int (__cdecl *PfnNgxRelease)(NgxHandle*);

static std::atomic<int> gOfxrMode{OFXR_OFF};
// OFXR reads the vectors as DLSS does. Tarkov hands DLSS (-width, +height) for the same motion it hands FSR as (-1, -1): the
// FSR scale with Y turned round (Fsr4SetOfxrMotionFlip bit 1, on from C# by default; bit 0 turns X round for an A/B).
static std::atomic<int> gOfxrMotionFlip{2};
static HMODULE        gStandIn        = nullptr;
static PfnNgxCreate   pfnNgxCreate    = nullptr;
static PfnNgxEvaluate pfnNgxEvaluate  = nullptr;
static PfnNgxRelease  pfnNgxRelease   = nullptr;
static uint8_t        gCreateEntryByte = 0, gEvaluateEntryByte = 0;   // as built; OFXR's inline hooks rewrite them
static bool           gStandInRefused = false;   // not this run (NVIDIA, a real _nvngx.dll, the file missing)
static bool           gOfxrSeen       = false;
static ULONGLONG      gOfxrNextLook   = 0;
static bool           gLoggedWaitingForHook = false, gLoggedHooked = false;

struct OfxrEye
{
    NgxHandle*  handle = nullptr;
    UINT        imageWidth = 0, imageHeight = 0;
    int         createFlags = 0;
    ComPtr<ID3D11Texture2D> typedOutput;   // the image's typed, writable copy OFXR gets as Output (see OfxrFeed)
    bool        loggedFormat = false;
    bool        fresh = false;          // upscaled since the last feed (OFXR_HEADSET)
    FrameParams frame = {};
    void*       imagesSeen[6] = {};     // for the log: a few that take turns = the headset's swapchain, one = Unity's own texture
    int         imagesSeenCount = 0;
    uint64_t    feeds = 0;
    bool        loggedArray = false, loggedNoTarget = false, loggedMsaa = false;
};
static OfxrEye gOfxrEyes[2];
static int     gOfxrLastEye = -1;

// OFXR's layer exports its provider API, whatever its DLL is called in a release. Looked for every 2 s until found.
static bool OfxrLayerLoaded()
{
    if (gOfxrSeen)
        return true;
    ULONGLONG now = GetTickCount64();
    if (now < gOfxrNextLook)
        return false;
    gOfxrNextLook = now + 2000;
    HMODULE modules[1024];
    DWORD bytes = 0;
    if (!EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &bytes))
        return false;
    DWORD moduleCount = bytes / sizeof(HMODULE);
    if (moduleCount > 1024)
        moduleCount = 1024;
    for (DWORD index = 0; index < moduleCount; index++)
    {
        if (GetProcAddress(modules[index], "OFXR_GetProviderApiVersionV1"))
        {
            gOfxrSeen = true;
            Log("[FSR4] OFXR-Bridge is loaded: its frame generation gets FSR4's motion vectors and depth");
            return true;
        }
    }
    return false;
}

static bool NvidiaAdapter()
{
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC description = {};
    return g11 && SUCCEEDED(g11.As(&dxgiDevice)) && SUCCEEDED(dxgiDevice->GetAdapter(&adapter))
        && SUCCEEDED(adapter->GetDesc(&description)) && description.VendorId == 0x10DE;
}

static bool EnsureStandIn()
{
    if (gStandIn)
        return true;
    if (gStandInRefused || !g11 || !OfxrLayerLoaded())
        return false;
    gStandInRefused = true;
    // (NVIDIA: the game's own DLSS calls are OFXR's; two modules of one name would leave OFXR hooking either)
    if (NvidiaAdapter())
    {
        Log("[FSR4] OFXR: an NVIDIA GPU - OFXR takes its guides from DLSS itself, no stand-in");
        return false;
    }
    if (GetModuleHandleW(L"_nvngx.dll"))
    {
        Log("[FSR4] OFXR: an _nvngx.dll is already loaded - no stand-in");
        return false;
    }
    std::wstring path = gFfxDir + L"\\ofxr\\_nvngx.dll";
    HMODULE module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!module)
    {
        Log("[FSR4] OFXR: couldn't load ofxr\\_nvngx.dll (error %lu) - no frame-generation guides", GetLastError());
        return false;
    }
    pfnNgxCreate   = (PfnNgxCreate)GetProcAddress(module, "NVSDK_NGX_D3D11_CreateFeature");
    pfnNgxEvaluate = (PfnNgxEvaluate)GetProcAddress(module, "NVSDK_NGX_D3D11_EvaluateFeature");
    pfnNgxRelease  = (PfnNgxRelease)GetProcAddress(module, "NVSDK_NGX_D3D11_ReleaseFeature");
    if (!pfnNgxCreate || !pfnNgxEvaluate || !pfnNgxRelease)
    {
        FreeLibrary(module);
        Log("[FSR4] OFXR: ofxr\\_nvngx.dll is missing its entry points - no frame-generation guides");
        return false;
    }
    gCreateEntryByte   = *(const uint8_t*)pfnNgxCreate;
    gEvaluateEntryByte = *(const uint8_t*)pfnNgxEvaluate;
    gStandIn = module;
    gStandInRefused = false;
    Log("[FSR4] OFXR: stand-in _nvngx.dll loaded, waiting for OFXR to hook it");
    return true;
}

// A feature created before OFXR hooks Create is one it never sees (every Evaluate of it then passes it by)
static bool StandInHooked()
{
    bool hooked = *(const volatile uint8_t*)pfnNgxCreate != gCreateEntryByte
               && *(const volatile uint8_t*)pfnNgxEvaluate != gEvaluateEntryByte;
    if (hooked && !gLoggedHooked)
    {
        gLoggedHooked = true;
        Log("[FSR4] OFXR hooked the stand-in: sending it the guides");
    }
    else if (!hooked && !gLoggedWaitingForHook)
    {
        gLoggedWaitingForHook = true;
        Log("[FSR4] OFXR: waiting for OFXR to hook the stand-in (it looks every 50 ms)");
    }
    return hooked;
}

static void OfxrRelease(OfxrEye& ofxrEye)
{
    if (ofxrEye.handle && pfnNgxRelease)
        pfnNgxRelease(ofxrEye.handle);
    ofxrEye.handle = nullptr;
    ofxrEye.imageWidth = ofxrEye.imageHeight = 0;
    ofxrEye.createFlags = 0;
    ofxrEye.fresh = false;
    ofxrEye.typedOutput.Reset();
}

// A format of the same bits that D3D12 can write through a typed UAV (UNKNOWN = none we handle)
static DXGI_FORMAT TypedWritableFormat(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:    return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:      return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:     return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R11G11B10_FLOAT:        return DXGI_FORMAT_R11G11B10_FLOAT;
    default:                                 return DXGI_FORMAT_UNKNOWN;
    }
}

// The NGX create parameters, also repeated in every evaluate (OFXR reads some of them there)
static void SetStreamShape(NgxTable& table, const FrameParams& frame, UINT imageWidth, UINT imageHeight, int createFlags)
{
    table.Set("Width", (unsigned int)frame.renderW);
    table.Set("Height", (unsigned int)frame.renderH);
    table.Set("OutWidth", imageWidth);
    table.Set("OutHeight", imageHeight);
    table.Set("DLSS.Feature.Create.Flags", createFlags);
}

// OFXR's D3D11 path records a write-access (UAV) barrier on its D3D12 copy of Output but gives that copy write access only
// when Output's format allows it: the headset image is TYPELESS, the barrier is invalid, OFXR's command list fails to close
// and every later Evaluate fails (one publication per eye, then none). So OFXR gets a typed copy of the image as Output, and
// copying it back into the image moves OFXR's tag over (its CopyResource hook carries the tag on a whole-texture copy).
static void OfxrFeed(int eye, ID3D11Texture2D* image, const FrameParams& frame)
{
    OfxrEye& ofxrEye = gOfxrEyes[eye];
    D3D11_TEXTURE2D_DESC imageDesc = {};
    image->GetDesc(&imageDesc);

    DXGI_FORMAT typedFormat = TypedWritableFormat(imageDesc.Format);
    if (typedFormat == DXGI_FORMAT_UNKNOWN)
    {
        if (!ofxrEye.loggedFormat)
        {
            ofxrEye.loggedFormat = true;
            Log("[FSR4] OFXR: eye %d's image format %d isn't handled - no guides", eye, (int)imageDesc.Format);
        }
        return;
    }
    D3D11_TEXTURE2D_DESC typedDesc = {};
    if (ofxrEye.typedOutput)
        ofxrEye.typedOutput->GetDesc(&typedDesc);
    if (!ofxrEye.typedOutput || typedDesc.Width != imageDesc.Width || typedDesc.Height != imageDesc.Height
        || typedDesc.Format != typedFormat)
    {
        ofxrEye.typedOutput.Reset();
        D3D11_TEXTURE2D_DESC create = {};
        create.Width = imageDesc.Width;
        create.Height = imageDesc.Height;
        create.MipLevels = 1;
        create.ArraySize = 1;
        create.Format = typedFormat;
        create.SampleDesc.Count = 1;
        create.Usage = D3D11_USAGE_DEFAULT;
        create.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        HRESULT result = g11->CreateTexture2D(&create, nullptr, &ofxrEye.typedOutput);
        if (FAILED(result))
        {
            Log("[FSR4] OFXR: couldn't make eye %d's typed image copy (0x%08lx) - no guides", eye, (unsigned long)result);
            return;
        }
    }
    gCtx11->CopyResource(ofxrEye.typedOutput.Get(), image);

    // Motion vectors at the render size, as Unity makes them: not jittered (unless the jitter-cancel experiment says so)
    int createFlags = kNgxMvLowRes;
    if (frame.flags & FSR4F_DEPTH_INVERTED)   createFlags |= kNgxDepthInverted;
    if (frame.flags & FSR4F_HDR)              createFlags |= kNgxIsHdr;
    if (frame.flags & FSR4F_MV_JITTER_CANCEL) createFlags |= kNgxMvJittered;

    if (!ofxrEye.handle || ofxrEye.imageWidth != imageDesc.Width || ofxrEye.imageHeight != imageDesc.Height
        || ofxrEye.createFlags != createFlags)
    {
        OfxrRelease(ofxrEye);
        NgxTable create;
        SetStreamShape(create, frame, imageDesc.Width, imageDesc.Height, createFlags);
        NgxHandle* handle = nullptr;
        int result = pfnNgxCreate(gCtx11.Get(), kNgxSuperSampling, &create, &handle);
        if (result != kNgxSuccess || !handle)
        {
            Log("[FSR4] OFXR: the stand-in's create failed (0x%x)", result);
            return;
        }
        ofxrEye.handle = handle;
        ofxrEye.imageWidth = imageDesc.Width;
        ofxrEye.imageHeight = imageDesc.Height;
        ofxrEye.createFlags = createFlags;
        Log("[FSR4] OFXR guides, eye %d: render %dx%d, headset image %ux%u (format %d), flags 0x%x",
            eye, frame.renderW, frame.renderH, imageDesc.Width, imageDesc.Height, (int)imageDesc.Format, createFlags);
    }

    NgxTable table;
    SetStreamShape(table, frame, imageDesc.Width, imageDesc.Height, createFlags);
    table.Set("Output", static_cast<ID3D11Resource*>(ofxrEye.typedOutput.Get()));
    table.Set("MotionVectors", static_cast<ID3D11Resource*>(static_cast<ID3D11Texture2D*>(frame.mvecTex)));
    table.Set("Depth", static_cast<ID3D11Resource*>(static_cast<ID3D11Texture2D*>(frame.depthTex)));
    table.Set("DLSS.Render.Subrect.Dimensions.Width", (unsigned int)frame.renderW);
    table.Set("DLSS.Render.Subrect.Dimensions.Height", (unsigned int)frame.renderH);
    table.Set("DLSS.Output.Subrect.Base.X", 0u);
    table.Set("DLSS.Output.Subrect.Base.Y", 0u);
    table.Set("DLSS.Input.MV.Subrect.Base.X", 0u);
    table.Set("DLSS.Input.MV.Subrect.Base.Y", 0u);
    table.Set("DLSS.Input.Depth.Subrect.Base.X", 0u);
    table.Set("DLSS.Input.Depth.Subrect.Base.Y", 0u);
    int motionFlip = gOfxrMotionFlip.load();
    table.Set("MV.Scale.X", (motionFlip & 1) ? -frame.mvScaleX : frame.mvScaleX);
    table.Set("MV.Scale.Y", (motionFlip & 2) ? -frame.mvScaleY : frame.mvScaleY);
    table.Set("Jitter.Offset.X", frame.jitterX);
    table.Set("Jitter.Offset.Y", frame.jitterY);
    table.Set("Reset", (frame.flags & FSR4F_RESET) ? 1 : 0);
    table.Set("FrameTimeDeltaInMsec", frame.dtMs);
    pfnNgxEvaluate(gCtx11.Get(), ofxrEye.handle, &table, nullptr);
    gCtx11->CopyResource(image, ofxrEye.typedOutput.Get());
    if (ofxrEye.feeds++ == 0)
        Log("[FSR4] OFXR: first guides sent for eye %d", eye);
}

// From the render event, once the upscale is in Unity's output
static void OfxrAfterUpscale(int eye, ID3D11Texture2D* upscaled, const FrameParams& frame)
{
    int mode = gOfxrMode.load();
    if (mode == OFXR_OFF)
    {
        OfxrRelease(gOfxrEyes[0]);
        OfxrRelease(gOfxrEyes[1]);
        return;
    }
    if (!(frame.flags & FSR4F_OFXR_EYE) || !EnsureStandIn() || !StandInHooked())
        return;
    if (mode == OFXR_UPSCALED)
    {
        OfxrFeed(eye, upscaled, frame);
        return;
    }
    gOfxrEyes[eye].frame = frame;
    gOfxrEyes[eye].fresh = true;
    gOfxrLastEye = eye;
}

// CameraEvent.AfterEverything on the VR camera: the eye that was just upscaled has drawn its final image into the bound target
// (MultiPass renders one eye to the end before the next)
static void __stdcall OnOfxrEvent(int)
{
    std::lock_guard<std::recursive_mutex> renderLock(gRenderMutex);
    if (gOfxrMode.load() != OFXR_HEADSET || !gCtx11 || gOfxrLastEye < 0)
        return;
    int eye = gOfxrLastEye;
    OfxrEye& ofxrEye = gOfxrEyes[eye];
    if (!ofxrEye.fresh)
        return;
    ofxrEye.fresh = false;

    ComPtr<ID3D11RenderTargetView> view;
    gCtx11->OMGetRenderTargets(1, &view, nullptr);
    if (!view)
    {
        if (!ofxrEye.loggedNoTarget)
        {
            ofxrEye.loggedNoTarget = true;
            Log("[FSR4] OFXR: no render target bound at the end of eye %d - no guides", eye);
        }
        return;
    }
    D3D11_RENDER_TARGET_VIEW_DESC viewDesc = {};
    view->GetDesc(&viewDesc);
    ComPtr<ID3D11Resource> resource;
    view->GetResource(&resource);
    ComPtr<ID3D11Texture2D> image;
    if (!resource || FAILED(resource.As(&image)))
        return;
    D3D11_TEXTURE2D_DESC imageDesc = {};
    image->GetDesc(&imageDesc);

    bool seen = false;
    for (int index = 0; index < ofxrEye.imagesSeenCount; index++)
        seen = seen || ofxrEye.imagesSeen[index] == image.Get();
    if (!seen && ofxrEye.imagesSeenCount < 6)
    {
        ofxrEye.imagesSeen[ofxrEye.imagesSeenCount++] = image.Get();
        Log("[FSR4] OFXR: eye %d's final image #%d: %p %ux%u format %d, %u slice(s), MSAA %u",
            eye, ofxrEye.imagesSeenCount, image.Get(), imageDesc.Width, imageDesc.Height, (int)imageDesc.Format,
            imageDesc.ArraySize, imageDesc.SampleDesc.Count);
    }
    if (imageDesc.ArraySize != 1 || viewDesc.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY)
    {
        if (!ofxrEye.loggedArray)
        {
            ofxrEye.loggedArray = true;
            Log("[FSR4] OFXR: eye %d draws into slice %u of a %u-slice texture - not handled, no guides",
                eye, viewDesc.Texture2DArray.FirstArraySlice, imageDesc.ArraySize);
        }
        return;
    }
    if (imageDesc.SampleDesc.Count > 1)
    {
        if (!ofxrEye.loggedMsaa)
        {
            ofxrEye.loggedMsaa = true;
            Log("[FSR4] OFXR: eye %d's final image is multisampled - not handled, no guides", eye);
        }
        return;
    }
    OfxrFeed(eye, image.Get(), ofxrEye.frame);
}

// AMD FSR frame generation (shares this file's device, queue, fence, logging and SEH shims)
#include "FrameGeneration.inl"

// ---------------------------------------------------------------- the per-eye render event
static void DoRenderEvent(int eventId)
{
    int eye  = eventId & 1;
    int slot = (eventId >> 1) & (PARAM_SLOTS - 1);

    std::lock_guard<std::recursive_mutex> renderLock(gRenderMutex);

    Eye& e = gEyes[eye];
    FrameParams p;
    {
        std::lock_guard<std::mutex> lock(e.paramMutex);
        p = e.paramSlots[slot];
    }

    if (!p.colorTex || !p.depthTex || !p.mvecTex || !p.outTex)
        return;

    // Phase profiler (Debug Log only): capture per-boundary deltas, accumulated at the end for
    // COMPLETED frames only — an early return just discards these locals (no half-frame skew).
    bool prof = gVerbose.load();
    double tStart = prof ? NowMs() : 0.0, tPrev = tStart;
    double tSetup = 0, tCopies = 0, tFlush = 0, tAllocStall = 0, tRecord = 0, tSubmit = 0;

    ComPtr<ID3D11Texture2D> colorTex, depthTex, mvecTex, outTex;
    ((IUnknown*)p.colorTex)->QueryInterface(IID_PPV_ARGS(&colorTex));
    ((IUnknown*)p.depthTex)->QueryInterface(IID_PPV_ARGS(&depthTex));
    ((IUnknown*)p.mvecTex)->QueryInterface(IID_PPV_ARGS(&mvecTex));
    ((IUnknown*)p.outTex)->QueryInterface(IID_PPV_ARGS(&outTex));
    if (!colorTex || !depthTex || !mvecTex || !outTex)
    {
        Log("[FSR4] a frame texture is not an ID3D11Texture2D — skipping");
        return;
    }

    // Optional opaque-only + after-transparency color for reactive-mask generation. Failure here just
    // disables reactive for the frame — never fails the upscale.
    ComPtr<ID3D11Texture2D> opaqueTex, afterAlphaTex;
    bool wantReactive = (p.flags & FSR4F_REACTIVE) && p.opaqueTex != nullptr;
    if (wantReactive)
    {
        ((IUnknown*)p.opaqueTex)->QueryInterface(IID_PPV_ARGS(&opaqueTex));
        if (p.afterAlphaTex)
            ((IUnknown*)p.afterAlphaTex)->QueryInterface(IID_PPV_ARGS(&afterAlphaTex));
    }

    if (!EnsureDevices(colorTex.Get()))
        return;
    QueryVersionsOnce();
    if (gStatus == FSR4_NO_VERSIONS)
        return;

    // Live inputs for the createModel hook: whether the fix applies + the current upscale ratio.
    // (FSR4F_MODEL_FIX stays IN ctxFlags below, so toggling it rebuilds the context = re-runs model
    // selection with the new setting.)
    gModelFixEnabled.store((p.flags & FSR4F_MODEL_FIX) != 0, std::memory_order_relaxed);
    gModelFixRatio.store(p.renderW > 0 ? (float)p.outW / (float)p.renderW : 1.0f, std::memory_order_relaxed);
    LogModelPresetIfChanged();

    // Per-dispatch flags (reactive, optic, reset) never rebuild the context — a needless rebuild destroyed
    // the context mid-flight, which is an AMD TDR (DEVICE_HUNG 0x887A0006).
    int ctxFlags = p.flags & ~kPerDispatchFlags;
    bool renderSizeChanged = e.ctx && ((UINT)p.renderW != e.ctxRenderW || (UINT)p.renderH != e.ctxRenderH);
    bool needCtxRebuild = !e.ctx || e.ctxOutW != (UINT)p.outW || e.ctxOutH != (UINT)p.outH || e.ctxFlags != ctxFlags
                       || (renderSizeChanged && !(ctxFlags & FSR4F_DYNAMIC_RES));   // fixed-size context
    if (e.ctx && needCtxRebuild)
        Log("[FSR4] eye %d context rebuild: render %dx%d -> out %dx%d", eye, p.renderW, p.renderH, p.outW, p.outH);

    // Idle the GPU before tearing down / recreating any shared texture OR the context — freeing a resource
    // the GPU is still using is a TDR. Fires on a resolution change AND on any context rebuild, but only
    // when something actually changes, so it's free on normal frames.
    bool sizeChanged = e.ctx && ((UINT)p.outW != e.ctxOutW || (UINT)p.outH != e.ctxOutH || renderSizeChanged
                                 || (e.color.tex11 && ((UINT)p.renderW != e.color.width || (UINT)p.renderH != e.color.height)));
    if (e.ctx && (sizeChanged || needCtxRebuild))
        WaitQueueIdle();

    if (!EnsureSharedTex(e.color, colorTex.Get(), false, "color") ||
        !EnsureSharedTex(e.depth, depthTex.Get(), false, "depth") ||
        !EnsureSharedTex(e.mvec, mvecTex.Get(), false, "mvec") ||
        !EnsureSharedTex(e.output, outTex.Get(), true, "output"))
    {
        // If the share failed because OUR D3D12 device was removed (dashboard renderer refresh), flag it
        // RECOVERABLE so C# keeps calling us — next frame EnsureDevices rebuilds the device. Otherwise it's
        // a genuine hard failure (fall back to shader FSR3 for the session).
        gStatus = (g12 && FAILED(g12->GetDeviceRemovedReason())) ? FSR4_DEVICE_LOST : FSR4_DEVICE_FAILED;
        return;
    }

    if (needCtxRebuild)
    {
        if (!CreateEyeContext(e, p.renderW, p.renderH, p.outW, p.outH, p.flags))
            return;
    }

    // Reactive-mask inputs (opaque-only color + the internal mask target). Any failure just disables
    // reactive for this frame — the upscale below still runs. The after-transparency capture is optional:
    // without it the mask compares against the final input color instead.
    bool useAfterAlpha = false;
    if (wantReactive)
    {
        if (!opaqueTex ||
            !EnsureSharedTex(e.opaque, opaqueTex.Get(), false, "opaque") ||
            !EnsureReactiveMask(e, (UINT)p.renderW, (UINT)p.renderH))
            wantReactive = false;
        else
            useAfterAlpha = afterAlphaTex && EnsureSharedTex(e.afterAlpha, afterAlphaTex.Get(), false, "afterAlpha");
    }

    if (prof) { double n = NowMs(); tSetup = n - tPrev; tPrev = n; }

    // --- D3D11: copy this frame's inputs into the shared textures, then hand off to D3D12.
    gCtx11->CopyResource(e.color.tex11.Get(), colorTex.Get());
    gCtx11->CopyResource(e.depth.tex11.Get(), depthTex.Get());
    gCtx11->CopyResource(e.mvec.tex11.Get(), mvecTex.Get());
    if (wantReactive)
        gCtx11->CopyResource(e.opaque.tex11.Get(), opaqueTex.Get());
    if (useAfterAlpha)
        gCtx11->CopyResource(e.afterAlpha.tex11.Get(), afterAlphaTex.Get());

    if (prof) { double n = NowMs(); tCopies = n - tPrev; tPrev = n; }

    UINT64 handoff = ++gFenceValue;
    gCtx11_4->Signal(gFence11.Get(), handoff);
    gCtx11->Flush();
    gQueue->Wait(gFence12.Get(), handoff);

    if (prof) { double n = NowMs(); tFlush = n - tPrev; tPrev = n; }

    // --- D3D12: record + dispatch the upscale.
    int  ai = e.allocIdx;
    e.allocIdx = (e.allocIdx + 1) % ALLOC_RING;
    if (e.allocFence[ai] != 0 && gFence12->GetCompletedValue() < e.allocFence[ai])
    {
        gFence12->SetEventOnCompletion(e.allocFence[ai], gFenceEvent);
        WaitForSingleObject(gFenceEvent, 2000);
    }
    if (prof) { double n = NowMs(); tAllocStall = n - tPrev; tPrev = n; }

    e.alloc[ai]->Reset();
    e.cmdList->Reset(e.alloc[ai].Get(), nullptr);

    // Generate the reactive mask FIRST (opaque-only vs after-transparency color → where translucency/particles
    // changed), recorded onto the same command list so it runs right before the upscale reads it. FFX barriers
    // the mask back to COMMON at the end of this dispatch, so the upscale below reads it consistently.
    // Parameters mirror the game's FSR3Wrapper: tonemap before comparing (HDR differences otherwise saturate
    // the mask), and a lower threshold while a scope/collimator is up.
    bool reactiveReady = false;
    if (wantReactive)
    {
        ffxDispatchDescUpscaleGenerateReactiveMask gr = {};
        gr.header.type     = FFX_API_DISPATCH_DESC_TYPE_UPSCALE_GENERATEREACTIVEMASK;
        gr.commandList     = e.cmdList.Get();
        gr.colorOpaqueOnly = ffxApiGetResourceDX12(e.opaque.res12.Get(),      FFX_API_RESOURCE_STATE_COMMON);
        gr.colorPreUpscale = ffxApiGetResourceDX12((useAfterAlpha ? e.afterAlpha : e.color).res12.Get(), FFX_API_RESOURCE_STATE_COMMON);
        gr.outReactive     = ffxApiGetResourceDX12(e.reactiveMask.Get(),      FFX_API_RESOURCE_STATE_COMMON);
        gr.renderSize      = {(uint32_t)p.renderW, (uint32_t)p.renderH};
        gr.scale           = 1.0f;
        gr.cutoffThreshold = (p.flags & FSR4F_OPTIC) ? 0.05f : 0.2f;
        gr.binaryValue     = 0.9f;
        gr.flags           = FFX_UPSCALE_AUTOREACTIVEFLAGS_APPLY_TONEMAP | FFX_UPSCALE_AUTOREACTIVEFLAGS_APPLY_THRESHOLD
                           | FFX_UPSCALE_AUTOREACTIVEFLAGS_USE_COMPONENTS_MAX;
        ffxReturnCode_t grc = SafeFfxDispatch(&e.ctx, &gr.header);
        reactiveReady = (grc == FFX_API_RETURN_OK);
        if (!reactiveReady)
            Log("[FSR4] generate-reactive dispatch failed (rc=0x%X) — upscaling without it this frame", grc);
    }

    ffxDispatchDescUpscale d = {};
    d.header.type   = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    d.commandList   = e.cmdList.Get();
    d.color         = ffxApiGetResourceDX12(e.color.res12.Get(), FFX_API_RESOURCE_STATE_COMMON);
    d.depth         = ffxApiGetResourceDX12(e.depth.res12.Get(), FFX_API_RESOURCE_STATE_COMMON);
    d.motionVectors = ffxApiGetResourceDX12(e.mvec.res12.Get(), FFX_API_RESOURCE_STATE_COMMON);
    d.output        = ffxApiGetResourceDX12(e.output.res12.Get(), FFX_API_RESOURCE_STATE_COMMON);
    if (reactiveReady)
        d.reactive  = ffxApiGetResourceDX12(e.reactiveMask.Get(), FFX_API_RESOURCE_STATE_COMMON);
    d.jitterOffset      = {p.jitterX, p.jitterY};
    d.motionVectorScale = {p.mvScaleX, p.mvScaleY};
    d.renderSize        = {(uint32_t)p.renderW, (uint32_t)p.renderH};
    d.upscaleSize       = {(uint32_t)p.outW, (uint32_t)p.outH};
    d.enableSharpening  = p.sharpness > 0.0f;
    d.sharpness         = p.sharpness;
    d.frameTimeDelta    = p.dtMs;
    d.preExposure       = 1.0f;
    d.reset             = e.firstDispatch || (p.flags & FSR4F_RESET) != 0;
    d.cameraNear        = p.camNear;
    d.cameraFar         = p.camFar;
    d.cameraFovAngleVertical = p.fovY;
    d.viewSpaceToMetersFactor = 1.0f;

    ffxReturnCode_t rc = SafeFfxDispatch(&e.ctx, &d.header);
    if (rc != FFX_API_RETURN_OK)
    {
        // close/submit nothing; leave output untouched (C# falls back once it polls status)
        e.cmdList->Close();

        // A forced model that fails makes way for the card's own (next frame)
        if (e.forcedModel != MODEL_AUTOMATIC && SUCCEEDED(g12->GetDeviceRemovedReason()))
        {
            RefuseForcedModels("failed while drawing");
            WaitQueueIdle();
            for (int i = 0; i < 2; i++)
                DestroyEyeContext(gEyes[i]);
            return;
        }

        // FSR4 dispatch crashed on this GPU (e.g. RDNA3's INT8 path) — switch to the native FSR 3.1.x
        // provider and rebuild the contexts. Next frame retries with 3.1.x instead of dropping all the
        // way to the game's shader FSR3. (If 3.1.x ALSO crashes, gForceProvider3x is set so we won't
        // loop — it falls through to the hard-fail below.)
        if (rc == FFX_SEH_CRASH && gChosenIsFsr4 && !gForceProvider3x)
        {
            Log("[FSR4] FSR4 dispatch crashed on this GPU — switching to the FSR 3.1.x provider (retry next frame)");
            gForceProvider3x = true;
            for (int i = 0; i < 2; i++)
                DestroyEyeContext(gEyes[i]);
            gStatus = FSR4_OK;   // not a hard failure — let it retry next frame with 3.1.x
            return;
        }

        Log("[FSR4] ffxDispatch failed (rc=0x%X%s)", rc,
            rc == FFX_SEH_CRASH ? " CRASHED — disabling FSR4, game will fall back to FSR3" : "");
        gStatus = FSR4_DISPATCH_FAILED;
        return;
    }
    e.firstDispatch = false;
    if (p.flags & FSR4F_FRAMEGEN)
        FgPrepare(e, p, slot);
    if (prof) { double n = NowMs(); tRecord = n - tPrev; tPrev = n; }

    e.cmdList->Close();
    ID3D12CommandList* lists[] = {e.cmdList.Get()};
    gQueue->ExecuteCommandLists(1, lists);

    UINT64 done = ++gFenceValue;
    gQueue->Signal(gFence12.Get(), done);
    e.allocFence[ai] = done;

    // --- D3D11: wait for the upscale on the GPU timeline, then copy into Unity's output RT.
    gCtx11_4->Wait(gFence11.Get(), done);
    gCtx11->CopyResource(outTex.Get(), e.output.tex11.Get());

    OfxrAfterUpscale(eye, outTex.Get(), p);

    if (prof)
    {
        double n = NowMs();
        tSubmit = n - tPrev;
        gPhaseAccum[PH_SETUP]      += tSetup;
        gPhaseAccum[PH_COPIES]     += tCopies;
        gPhaseAccum[PH_FLUSH]      += tFlush;
        gPhaseAccum[PH_ALLOCSTALL] += tAllocStall;
        gPhaseAccum[PH_RECORD]     += tRecord;
        gPhaseAccum[PH_SUBMIT]     += tSubmit;
        gPhaseAccum[PH_TOTAL]      += (n - tStart);
        if (++gPhaseSamples >= kPhaseLogEvery)
        {
            double d = (double)gPhaseSamples;
            Log("[FSR4] render-thread avg/event over %d (ms): total=%.3f | setup=%.3f copies=%.3f flush=%.3f allocStall=%.3f record=%.3f submit=%.3f",
                gPhaseSamples, gPhaseAccum[PH_TOTAL]/d, gPhaseAccum[PH_SETUP]/d, gPhaseAccum[PH_COPIES]/d,
                gPhaseAccum[PH_FLUSH]/d, gPhaseAccum[PH_ALLOCSTALL]/d, gPhaseAccum[PH_RECORD]/d, gPhaseAccum[PH_SUBMIT]/d);
            for (int i = 0; i < PH_COUNT; i++) gPhaseAccum[i] = 0.0;
            gPhaseSamples = 0;
        }
    }

    if (gStatus == FSR4_DISPATCH_FAILED || gStatus == FSR4_NOT_INITIALIZED)
        gStatus = FSR4_OK;
}

static void __stdcall OnRenderEvent(int eventId)
{
    DoRenderEvent(eventId);
}

// ---------------------------------------------------------------- exports
FSR4_EXPORT int Fsr4Init(const wchar_t* ffxDllDir)
{
    std::lock_guard<std::recursive_mutex> lock(gRenderMutex);
    if (!LoadFfxLibrary(ffxDllDir))
        return gStatus;
    if (gStatus == FSR4_LOADER_MISSING || gStatus == FSR4_ENTRYPOINTS_MISSING)
        gStatus = FSR4_NOT_INITIALIZED;
    LogV("[FSR4] bridge initialized (ffx-api loaded)");
    return FSR4_OK;
}

// Optional early validation from the main thread: brings up devices, enumerates versions and
// creates+destroys a small context so the FSR4 model load happens at raid load, not mid-frame.
FSR4_EXPORT int Fsr4Preflight(void* anyUnityTexture, int flags)
{
    std::lock_guard<std::recursive_mutex> lock(gRenderMutex);
    if (!pfnCreateContext)
        return gStatus = FSR4_NOT_INITIALIZED;

    ComPtr<ID3D11Texture2D> tex;
    if (!anyUnityTexture || FAILED(((IUnknown*)anyUnityTexture)->QueryInterface(IID_PPV_ARGS(&tex))))
        return gStatus = FSR4_DEVICE_FAILED;

    if (!EnsureDevices(tex.Get()))
        return gStatus.load();
    QueryVersionsOnce();
    if (gStatus == FSR4_NO_VERSIONS)
        return gStatus.load();

    Eye probe;
    if (!CreateEyeContext(probe, 128, 128, 128, 128, flags))
        return gStatus.load();
    DestroyEyeContext(probe);
    gStatus = FSR4_OK;
    LogV("[FSR4] preflight OK");
    return FSR4_OK;
}

FSR4_EXPORT void Fsr4SetEyeFrameParams(
    int eye, int slot,
    void* colorTex, void* depthTex, void* mvecTex, void* outTex, void* opaqueTex, void* afterAlphaTex,
    int renderW, int renderH, int outW, int outH,
    float jitterX, float jitterY, float mvScaleX, float mvScaleY,
    float camNear, float camFar, float fovY,
    float dtMs, float sharpness, int flags)
{
    if (eye < 0 || eye > 1)
        return;
    Eye& e = gEyes[eye];
    FrameParams p;
    p.colorTex = colorTex; p.depthTex = depthTex; p.mvecTex = mvecTex; p.outTex = outTex;
    p.opaqueTex = opaqueTex; p.afterAlphaTex = afterAlphaTex;
    p.renderW = renderW; p.renderH = renderH; p.outW = outW; p.outH = outH;
    p.jitterX = jitterX; p.jitterY = jitterY; p.mvScaleX = mvScaleX; p.mvScaleY = mvScaleY;
    p.camNear = camNear; p.camFar = camFar; p.fovY = fovY;
    p.dtMs = dtMs; p.sharpness = sharpness; p.flags = flags;
    {
        std::lock_guard<std::mutex> lock(e.paramMutex);
        e.paramSlots[slot & (PARAM_SLOTS - 1)] = p;
    }
}

FSR4_EXPORT void* Fsr4GetRenderEventFunc()
{
    return (void*)&OnRenderEvent;
}

// 0 off, 1 the headset image (Fsr4GetOfxrEventFunc's event at the end of each eye), 2 the upscaled image
FSR4_EXPORT void Fsr4SetOfxrGuides(int mode)
{
    gOfxrMode.store(mode);
}

// bit 0 turns the X scale round, bit 1 the Y scale (the FSR4 dispatch's), for OFXR's copy only
FSR4_EXPORT void Fsr4SetOfxrMotionFlip(int flags)
{
    gOfxrMotionFlip.store(flags);
}

FSR4_EXPORT void* Fsr4GetOfxrEventFunc()
{
    return (void*)&OnOfxrEvent;
}

FSR4_EXPORT int Fsr4GetStatus()
{
    return gStatus.load();
}

// What draws, for the log ("FSR4 4.1.2 (FP8)"); empty until the first upscaler exists
FSR4_EXPORT int Fsr4GetActiveVersion(char* buf, int cap)
{
    if (!buf || cap <= 0)
        return 0;
    std::lock_guard<std::mutex> lock(gLogMutex);
    strncpy_s(buf, cap, gActiveVersionName, _TRUNCATE);
    return (int)strlen(buf);
}

FSR4_EXPORT int Fsr4PopLogLine(char* buf, int cap)
{
    std::lock_guard<std::mutex> lock(gLogMutex);
    if (gLogLines.empty() || !buf || cap <= 0)
        return 0;
    const std::string& line = gLogLines.front();
    int n = (int)line.size();
    if (n > cap - 1)
        n = cap - 1;
    memcpy(buf, line.c_str(), n);
    buf[n] = 0;
    gLogLines.pop_front();
    return n;
}

// Drops the FFX contexts + shared textures (devices stay). Call when the game tears the SSAA
// pipeline down or the user turns the feature off; everything lazily rebuilds on next use.
FSR4_EXPORT void Fsr4SetVerbose(int on)
{
    gVerbose.store(on != 0);
}

FSR4_EXPORT void Fsr4InvalidateContexts()
{
    std::lock_guard<std::recursive_mutex> lock(gRenderMutex);
    WaitQueueIdle();
    for (int e = 0; e < 2; e++)
        ReleaseEyeResources(gEyes[e]);
    if (gStatus == FSR4_OK)
        Log("[FSR4] contexts invalidated");
}

FSR4_EXPORT void Fsr4Shutdown()
{
    std::lock_guard<std::recursive_mutex> lock(gRenderMutex);
    WaitQueueIdle();
    OfxrRelease(gOfxrEyes[0]);
    OfxrRelease(gOfxrEyes[1]);
    for (int e = 0; e < 2; e++)
    {
        ReleaseEyeResources(gEyes[e]);
        for (int i = 0; i < ALLOC_RING; i++)
            gEyes[e].alloc[i].Reset();
        gEyes[e].cmdList.Reset();
    }
    gFence11.Reset();
    gFence12.Reset();
    gQueue.Reset();
    g12.Reset();
    gCtx11_4.Reset();
    gCtx11.Reset();
    g11_5.Reset();
    g11_1.Reset();
    g11.Reset();
    if (gFenceEvent)
    {
        CloseHandle(gFenceEvent);
        gFenceEvent = nullptr;
    }
    gVersionsQueried = false;
    gStatus = FSR4_NOT_INITIALIZED;
}

BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID)
{
    return TRUE;
}
