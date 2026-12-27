// FSR4 Bridge - AMD FSR4 for Single Player Tarkov
// Copyright (C) 2026 matsix
//
// This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
// License version 3 as published by the Free Software Foundation. It is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
// See LICENSE.txt for the full license, or <https://www.gnu.org/licenses/>.

// Offline test of FSR4Native.dll's frame generation (no game): a Unity-like D3D11 window made through the hooks, FSR4
// upscales with the frame generation flag, the HUD-less event, the options, frames without an upscale (menus), a
// resize, async compute, switching frame generation on and off while the game runs, and releasing / remaking the swap chain. "Generated" is read off the window's real swap chain:
// with frame generation on, it presents about twice per game frame.
#include <windows.h>
#include <d3d11_4.h>
#include <d3d11sdklayers.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

typedef int (*FgInstallFunction)(const wchar_t*, int);
typedef int (*InitFunction)(const wchar_t*);
typedef int (*IntFunction)();
typedef void (*SetIntFunction)(int);
typedef void* (*PointerFunction)();
typedef void (*SetEyeFrameParamsFunction)(int, int, void*, void*, void*, void*, void*, void*, int, int, int, int,
                                          float, float, float, float, float, float, float, float, float, int);
typedef void (*SetOptionsFunction)(int, int, int, int);
typedef void (*SetCameraFunction)(int, const float*);
typedef int (*GetStatsFunction)(unsigned long long*, int);
typedef int (*PopLogFunction)(char*, int);
typedef int (*FindModelsFunction)(int, int, int*);
typedef void(__stdcall* RenderEventFunction)(int);

// FSR4Native.cpp's Fsr4Flags
static const int FLAG_DEPTH_INVERTED = 1 << 1, FLAG_AUTO_EXPOSURE = 1 << 3, FLAG_PREFER_FSR4 = 1 << 6,
                 FLAG_MODEL_FIX = 1 << 10, FLAG_FRAMEGEN = 1 << 13, MODEL_SHIFT = 14;
static int chosenModel = 0;   // Fsr4Model, 0 = automatic

static int failures = 0;
static void Check(bool condition, const char* what)
{
    printf("%s %s\n", condition ? "PASS" : "FAIL", what);
    if (!condition) failures++;
}

static PopLogFunction popLog;
static void DrainLog()
{
    char line[1024];
    while (popLog(line, sizeof(line)) > 0) printf("  log: %s\n", line);
}

static ComPtr<ID3D11InfoQueue> infoQueue;
static void DrainDebugLayer(const char* step)
{
    if (!infoQueue) return;
    UINT64 count = infoQueue->GetNumStoredMessages();
    for (UINT64 index = 0; index < count; index++)
    {
        SIZE_T length = 0;
        infoQueue->GetMessage(index, nullptr, &length);
        std::vector<char> storage(length);
        D3D11_MESSAGE* message = reinterpret_cast<D3D11_MESSAGE*>(storage.data());
        infoQueue->GetMessage(index, message, &length);
        // The bridge's shared-texture flag probing (CreateSharedPair) fails on purpose before the combo that opens
        bool probing = strstr(message->pDescription, "OpenSharedResource1: Returning E_INVALIDARG") != nullptr;
        if (message->Severity <= D3D11_MESSAGE_SEVERITY_WARNING && !probing)
        {
            printf("  d3d11 (%s): %.*s\n", step, (int)message->DescriptionByteLength, message->pDescription);
            if (message->Severity <= D3D11_MESSAGE_SEVERITY_ERROR) failures++;
        }
    }
    infoQueue->ClearStoredMessages();
}

static void PumpMessages()
{
    MSG message;
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
    {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

// What Unity hands the bridge each frame: render-size color / depth / motion, the display-size FSR output
struct Inputs
{
    UINT width = 0, height = 0, renderWidth = 0, renderHeight = 0;
    ComPtr<ID3D11Texture2D> color, depth, motion, output;
    ComPtr<ID3D11RenderTargetView> colorView, depthView, motionView;
};

static ComPtr<ID3D11Texture2D> MakeTexture(ID3D11Device* device, UINT width, UINT height, DXGI_FORMAT format, UINT bind)
{
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.BindFlags = bind;
    ComPtr<ID3D11Texture2D> texture;
    device->CreateTexture2D(&desc, nullptr, &texture);
    return texture;
}

static void MakeInputs(ID3D11Device* device, Inputs& inputs, UINT width, UINT height)
{
    inputs = Inputs{};
    inputs.width = width;
    inputs.height = height;
    inputs.renderWidth = width * 2 / 3;    // FSR Quality
    inputs.renderHeight = height * 2 / 3;
    const UINT target = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    inputs.color  = MakeTexture(device, inputs.renderWidth, inputs.renderHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, target);
    inputs.depth  = MakeTexture(device, inputs.renderWidth, inputs.renderHeight, DXGI_FORMAT_R32_FLOAT, target);
    inputs.motion = MakeTexture(device, inputs.renderWidth, inputs.renderHeight, DXGI_FORMAT_R16G16_FLOAT, target);
    inputs.output = MakeTexture(device, width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, target);
    device->CreateRenderTargetView(inputs.color.Get(), nullptr, &inputs.colorView);
    device->CreateRenderTargetView(inputs.depth.Get(), nullptr, &inputs.depthView);
    device->CreateRenderTargetView(inputs.motion.Get(), nullptr, &inputs.motionView);
}

struct Bridge
{
    SetEyeFrameParamsFunction setEyeFrameParams;
    SetCameraFunction setCamera;
    RenderEventFunction renderEvent;
    RenderEventFunction hudlessEvent;
    IntFunction status;
    GetStatsFunction stats;
};

struct Game
{
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11DeviceContext1> context1;
    ComPtr<IDXGISwapChain1> swapChain;
    ComPtr<ID3D11RenderTargetView> backBufferView;
    ComPtr<ID3D11Texture2D> backBuffer;
    // Like Unity: asked for once, then waited on before every frame without a time limit (here: 2 s, then it counts as frozen)
    HANDLE frameLatency = nullptr;
    int frozen = 0;
    // Unity's own texture the camera ends in (copied onto the screen at the end of the frame); null = the camera ends on the screen
    ComPtr<ID3D11Texture2D> cameraTexture;
    ComPtr<ID3D11RenderTargetView> cameraView;
    Inputs inputs;
    int frame = 0;
};

// The camera ends in a texture of its own, typeless like Unity's, viewed as UNORM
static void UseCameraTexture(Game& game, UINT width, UINT height)
{
    game.cameraTexture = MakeTexture(game.device.Get(), width, height, DXGI_FORMAT_R8G8B8A8_TYPELESS,
                                     D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    D3D11_RENDER_TARGET_VIEW_DESC viewDesc = {};
    viewDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    viewDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    game.cameraView.Reset();
    game.device->CreateRenderTargetView(game.cameraTexture.Get(), &viewDesc, &game.cameraView);
}

static float Halton(int index, int base)
{
    float result = 0, fraction = 1;
    for (int i = index; i > 0; i /= base) { fraction /= base; result += fraction * (i % base); }
    return result;
}

// One game frame: scene into the FSR inputs, the upscale event (+ prepare), the scene on the screen, the HUD-less event
// at the end of the camera, a UI box on top, Present.
static void RenderFrame(Game& game, const Bridge& bridge, bool upscale, bool frameGeneration)
{
    if (game.frameLatency && WaitForSingleObject(game.frameLatency, 2000) != WAIT_OBJECT_0) game.frozen++;
    Inputs& in = game.inputs;
    int frame = game.frame++;
    int slot = frame & 3;
    float grey[4] = {0.2f, 0.2f, 0.25f, 1.0f};
    float bar[4] = {0.9f, 0.5f, 0.1f, 1.0f};
    float white[4] = {1, 1, 1, 1};

    if (upscale)
    {
        game.context->ClearRenderTargetView(in.colorView.Get(), grey);
        LONG x = (LONG)((frame * 6) % in.renderWidth);
        D3D11_RECT barRect = {x, (LONG)in.renderHeight / 3, x + 40, (LONG)in.renderHeight * 2 / 3};
        game.context1->ClearView(in.colorView.Get(), bar, &barRect, 1);
        float motion[4] = {-6.0f / in.renderWidth, 0, 0, 0};
        game.context->ClearRenderTargetView(in.motionView.Get(), motion);
        float depth[4] = {0.5f, 0, 0, 0};
        game.context->ClearRenderTargetView(in.depthView.Get(), depth);

        int flags = FLAG_DEPTH_INVERTED | FLAG_AUTO_EXPOSURE | FLAG_PREFER_FSR4 | FLAG_MODEL_FIX | (frameGeneration ? FLAG_FRAMEGEN : 0)
                  | (chosenModel << MODEL_SHIFT);
        float jitterX = Halton(frame % 16 + 1, 2) - 0.5f, jitterY = Halton(frame % 16 + 1, 3) - 0.5f;
        bridge.setEyeFrameParams(0, slot, in.color.Get(), in.depth.Get(), in.motion.Get(), in.output.Get(), nullptr, nullptr,
                                 (int)in.renderWidth, (int)in.renderHeight, (int)in.width, (int)in.height,
                                 jitterX, jitterY, -(float)in.renderWidth, -(float)in.renderHeight,
                                 0.1f, 1000.0f, 1.0f, 16.7f, 0.5f, flags);
        float camera[12] = {frame * 0.01f, 1.7f, 0, 0, 1, 0, 1, 0, 0, 0, 0, 1};
        bridge.setCamera(slot, camera);
        bridge.renderEvent((slot << 1) | 0);
    }

    // The camera's end: the screen, or Unity's own texture (same size: copied on after the UI; smaller = the game
    // resolution below the window's, Unity scales it on - here the frame is just drawn to the screen as well)
    bool ownTexture = game.cameraView != nullptr;
    D3D11_TEXTURE2D_DESC cameraDesc = {};
    if (ownTexture) game.cameraTexture->GetDesc(&cameraDesc);
    bool sameSize = ownTexture && cameraDesc.Width == in.width && cameraDesc.Height == in.height;
    ID3D11RenderTargetView* target = sameSize ? game.cameraView.Get() : game.backBufferView.Get();
    game.context->ClearRenderTargetView(target, grey);
    LONG x = (LONG)((frame * 9) % in.width);
    D3D11_RECT barRect = {x, (LONG)in.height / 3, x + 60, (LONG)in.height * 2 / 3};
    game.context1->ClearView(target, bar, &barRect, 1);
    ID3D11RenderTargetView* views[] = {ownTexture ? game.cameraView.Get() : game.backBufferView.Get()};
    game.context->OMSetRenderTargets(1, views, nullptr);
    bridge.hudlessEvent(0);
    D3D11_RECT uiRect = {20, 20, 220, 60};
    game.context1->ClearView(target, white, &uiRect, 1);
    if (sameSize)
        game.context->CopyResource(game.backBuffer.Get(), game.cameraTexture.Get());
    game.swapChain->Present(0, 0);
    PumpMessages();
}

static unsigned long long lastUiKept = 0;   // generated frames with the UI kept out, in the last Run

// Game frames for a while; returns screen presents per game frame over the last 'measured' of them
static double Run(Game& game, const Bridge& bridge, int frames, int measured, bool upscale, bool frameGeneration, const char* name)
{
    UINT realBefore = 0, realAfter = 0;
    LARGE_INTEGER start, end, frequency;
    QueryPerformanceFrequency(&frequency);
    for (int index = 0; index < frames; index++)
    {
        if (index == frames - measured)
        {
            Sleep(100);
            game.swapChain->GetLastPresentCount(&realBefore);
            QueryPerformanceCounter(&start);
        }
        RenderFrame(game, bridge, upscale, frameGeneration);
    }
    QueryPerformanceCounter(&end);
    Sleep(200);
    game.swapChain->GetLastPresentCount(&realAfter);
    double ratio = (double)(realAfter - realBefore) / measured;
    double seconds = (double)(end.QuadPart - start.QuadPart) / frequency.QuadPart;
    static unsigned long long uiKeptBefore = 0;
    unsigned long long stats[5] = {};
    bridge.stats(stats, 5);
    lastUiKept = stats[4] - uiKeptBefore;
    uiKeptBefore = stats[4];
    if (game.frozen) { printf("FAIL %d waits for the frame latency handle ran out in: %s\n", game.frozen, name); failures++; game.frozen = 0; }
    printf("  %s: %d game frames at %.0f fps -> %u screen presents (%.2f per frame); generating %llu, UI kept out in %llu, status %d\n",
           name, measured, measured / seconds, realAfter - realBefore, ratio, stats[2], lastUiKept, bridge.status());
    return ratio;
}

static const UINT SWAP_CHAIN_FLAGS = 0x842;   // Unity's: tearing allowed, frame latency handle, mode switch allowed

static bool ViewBackBuffer(Game& game)
{
    ComPtr<ID3D11Texture2D>& backBuffer = game.backBuffer;
    if (FAILED(game.swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer)))) return false;
    // Unity's view: an explicit format (also check the default view works)
    D3D11_RENDER_TARGET_VIEW_DESC viewDesc = {};
    viewDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    viewDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11RenderTargetView> defaultView;
    return SUCCEEDED(game.device->CreateRenderTargetView(backBuffer.Get(), &viewDesc, &game.backBufferView))
        && SUCCEEDED(game.device->CreateRenderTargetView(backBuffer.Get(), nullptr, &defaultView));
}

// Unity's resize: its views on the back buffer go first
static HRESULT Resize(Game& game, UINT width, UINT height)
{
    game.backBufferView.Reset();
    game.backBuffer.Reset();
    game.context->OMSetRenderTargets(0, nullptr, nullptr);
    HRESULT result = game.swapChain->ResizeBuffers(2, width, height, DXGI_FORMAT_R8G8B8A8_UNORM, SWAP_CHAIN_FLAGS);
    if (SUCCEEDED(result) && !ViewBackBuffer(game)) result = E_FAIL;
    ComPtr<IDXGISwapChain2> swapChain2;
    game.swapChain.As(&swapChain2);
    swapChain2->SetMaximumFrameLatency(2);
    return result;
}

static bool MakeSwapChain(Game& game, IDXGIFactory2* factory, HWND window, UINT width, UINT height)
{
    DXGI_SWAP_CHAIN_DESC1 desc = {};
    desc.Width = width;
    desc.Height = height;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.Flags = SWAP_CHAIN_FLAGS;
    HRESULT result = factory->CreateSwapChainForHwnd(game.device.Get(), window, &desc, nullptr, nullptr, &game.swapChain);
    if (FAILED(result)) return false;
    ComPtr<IDXGISwapChain2> swapChain2;
    if (FAILED(game.swapChain.As(&swapChain2))) return false;
    if (game.frameLatency) CloseHandle(game.frameLatency);
    game.frameLatency = swapChain2->GetFrameLatencyWaitableObject();
    swapChain2->SetMaximumFrameLatency(2);
    return game.frameLatency && ViewBackBuffer(game);
}

// Any swap chain on the desktop's picture: the window's middle must show the frame (not black, not the last one)
static bool OnScreen(Game& game, const Bridge& bridge, HWND window)
{
    SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    for (int index = 0; index < 12; index++) { RenderFrame(game, bridge, true, true); Sleep(8); }
    HDC screen = GetDC(nullptr);
    POINT corner = {120, 40};   // in the white UI box
    ClientToScreen(window, &corner);
    COLORREF color = GetPixel(screen, corner.x, corner.y);
    POINT grey = {600, 40};
    ClientToScreen(window, &grey);
    COLORREF background = GetPixel(screen, grey.x, grey.y);
    ReleaseDC(nullptr, screen);
    HWND front = WindowFromPoint(corner);
    if (front != window)
    {
        wchar_t title[64] = L"";
        GetWindowTextW(front, title, 64);
        printf("  another window covers the test's: %ls\n", title);
    }
    SetWindowPos(window, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    bool right = color != CLR_INVALID && GetRValue(color) > 200 && GetRValue(background) > 30 && GetRValue(background) < 90;
    if (!right) printf("  on the screen: UI box %06lX, background %06lX\n", color, background);
    return right;
}

int wmain(int argc, wchar_t** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) { printf("usage: FgTest <native folder>\n"); return 1; }
    std::wstring nativeDir = argv[1];
    HMODULE dll = LoadLibraryW((nativeDir + L"\\FSR4Native.dll").c_str());
    if (!dll) { printf("FAIL load FSR4Native.dll %lu\n", GetLastError()); return 1; }
    auto install = (FgInstallFunction)GetProcAddress(dll, "Fsr4FgInstall");
    auto fgState = (IntFunction)GetProcAddress(dll, "Fsr4FgGetState");
    auto setOptions = (SetOptionsFunction)GetProcAddress(dll, "Fsr4FgSetOptions");
    auto resizeNeeded = (IntFunction)GetProcAddress(dll, "Fsr4FgResizeNeeded");
    bool broken = argc > 2 && !wcscmp(argv[2], L"broken");        // the folder's frame generation DLL is not AMD's
    bool startOff = broken || argc > 2 && !wcscmp(argv[2], L"off");   // the game starts without frame generation
    auto init = (InitFunction)GetProcAddress(dll, "Fsr4Init");
    auto setVerbose = (SetIntFunction)GetProcAddress(dll, "Fsr4SetVerbose");
    Bridge bridge = {};
    bridge.setEyeFrameParams = (SetEyeFrameParamsFunction)GetProcAddress(dll, "Fsr4SetEyeFrameParams");
    bridge.setCamera = (SetCameraFunction)GetProcAddress(dll, "Fsr4FgSetCamera");
    auto renderEventFunc = (PointerFunction)GetProcAddress(dll, "Fsr4GetRenderEventFunc");
    auto hudlessEventFunc = (PointerFunction)GetProcAddress(dll, "Fsr4FgGetHudlessEventFunc");
    bridge.status = (IntFunction)GetProcAddress(dll, "Fsr4GetStatus");
    bridge.stats = (GetStatsFunction)GetProcAddress(dll, "Fsr4FgGetStats");
    popLog = (PopLogFunction)GetProcAddress(dll, "Fsr4PopLogLine");
    Check(install && fgState && setOptions && resizeNeeded && init && setVerbose && bridge.setEyeFrameParams && bridge.setCamera && renderEventFunc
          && hudlessEventFunc && bridge.status && bridge.stats && popLog, "exports found");
    bridge.renderEvent = (RenderEventFunction)renderEventFunc();
    bridge.hudlessEvent = (RenderEventFunction)hudlessEventFunc();
    setVerbose(1);

    // The preloader's call, before the game makes its window's swap chain
    Check(install(nativeDir.c_str(), startOff ? 0 : 1) == 1, "install: hooks in, waiting for the swap chain");
    Check(!startOff || !GetModuleHandleW(L"amd_fidelityfx_framegeneration_dx12.dll"), "AMD's frame generation is only loaded when it is on");
    DrainLog();

    WNDCLASSW windowClass = {};
    windowClass.lpfnWndProc = DefWindowProcW;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.lpszClassName = L"FgTestWindow";
    RegisterClassW(&windowClass);
    RECT rect = {0, 0, 1280, 720};
    AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
    HWND window = CreateWindowExW(0, windowClass.lpszClassName, L"FSR4 Bridge frame generation test", WS_OVERLAPPEDWINDOW,
                                  40, 40, rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr, windowClass.hInstance, nullptr);
    ShowWindow(window, SW_SHOWNOACTIVATE);
    PumpMessages();

    Game game;
    HRESULT result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_DEBUG | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                       nullptr, 0, D3D11_SDK_VERSION, &game.device, nullptr, &game.context);
    bool debugLayer = SUCCEEDED(result);
    if (!debugLayer)
        result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                   D3D11_SDK_VERSION, &game.device, nullptr, &game.context);
    printf("device: %s debug layer\n", debugLayer ? "with" : "without");
    if (debugLayer) game.device.As(&infoQueue);
    game.context.As(&game.context1);

    ComPtr<IDXGIFactory2> factory;
    CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    Check(MakeSwapChain(game, factory.Get(), window, 1280, 720), "the game's swap chain made through the hook, back buffer views made");
    DrainLog();
    Check(fgState() == (startOff ? 3 : 2), startOff ? "the window keeps the game's own swap chain" : "frame generation owns the window's swap chain");
    ComPtr<IDXGISwapChain4> asFour;
    Check(SUCCEEDED(game.swapChain.As(&asFour)), "swap chain answers IDXGISwapChain4");
    ComPtr<ID3D11Device> fromSwapChain;
    Check(SUCCEEDED(game.swapChain->GetDevice(IID_PPV_ARGS(&fromSwapChain))) && fromSwapChain.Get() == game.device.Get(),
          "GetDevice gives the game's D3D11 device");
    DXGI_SWAP_CHAIN_DESC1 described = {};
    game.swapChain->GetDesc1(&described);
    Check(described.Width == 1280 && described.Height == 720 && described.BufferCount == 2, "GetDesc1 reports the game's own description");

    Check(init(nativeDir.c_str()) == 0, "the plugin's init on the preloaded bridge");
    MakeInputs(game.device.Get(), game.inputs, 1280, 720);
    DrainDebugLayer("setup");

    double ratio;
    if (startOff)
    {
        ratio = Run(game, bridge, 160, 100, true, false, "started without frame generation");
        Check(ratio < 1.05 && resizeNeeded() == 0, "the game presents as without the mod");
        Check(OnScreen(game, bridge, window), "the frame is on the screen");
        Check(SUCCEEDED(Resize(game, 1280, 720)) && fgState() == 3, "a resize while it is off changes nothing");
        if (broken)   // AMD's frame generation does not work: the game must get its own swap chain back, each time
        {
            for (int round = 0; round < 2; round++)
            {
                setOptions(1, 0, 1, 0);
                Check(resizeNeeded() == 1, "switched on: waits for the game's resize");
                Check(SUCCEEDED(Resize(game, 1280, 720)) && fgState() == -1 && resizeNeeded() == 0, "AMD's part fails: the game has its own swap chain again");
                ratio = Run(game, bridge, 80, 40, true, true, "after the failure");
                Check(ratio < 1.05 && bridge.status() == 0 && OnScreen(game, bridge, window), "the game goes on, the frame is on the screen");
                DrainLog();
                DrainDebugLayer("failed switch");
                setOptions(0, 0, 1, 0);
                Check(fgState() == 3, "switched off again: ready for another try");
            }
            printf(failures == 0 ? "ALL PASSED\n" : "%d FAILURE(S)\n", failures);
            return failures;
        }
        // Something else (an overlay) holds the game's swap chain: no switch, and the game goes on
        ComPtr<IDXGISwapChainMedia> held;
        Check(SUCCEEDED(game.swapChain.As(&held)), "an interface only the game's own swap chain has");
        setOptions(1, 0, 1, 0);
        Check(SUCCEEDED(Resize(game, 1280, 720)) && fgState() == -1, "held by something else: not switched");
        ratio = Run(game, bridge, 40, 20, true, true, "held by something else");
        Check(ratio < 1.05 && bridge.status() == 0, "the game goes on");
        held.Reset();
        setOptions(0, 0, 1, 0);

        setOptions(1, 0, 1, 0);
        Check(resizeNeeded() == 1, "switched on: waits for the game's resize");
        ratio = Run(game, bridge, 20, 10, true, true, "until the resize");
        Check(ratio < 1.2 && bridge.status() == 0, "the game goes on until then");
        Check(SUCCEEDED(Resize(game, 1280, 720)) && fgState() == 2 && resizeNeeded() == 0, "switched on by the resize");
        DrainLog();
        DrainDebugLayer("switch on");
    }

    ratio = Run(game, bridge, 240, 120, true, true, "frame generation on");
    DrainLog();
    Check(bridge.status() == 0, "FSR4 upscale status OK");
    Check(ratio > 1.6, "about two screen presents per game frame with frame generation");
    Check(lastUiKept > 0, "UI kept out when the camera ends on the screen");
    DrainDebugLayer("frame generation on");

    setOptions(0, 0, 1, 0);
    ratio = Run(game, bridge, 120, 80, true, true, "switched off");
    DrainLog();
    Check(ratio < 1.25, "one screen present per game frame when switched off");

    setOptions(1, 0, 1, 0);
    ratio = Run(game, bridge, 160, 100, true, true, "switched on again");
    DrainLog();
    Check(ratio > 1.6, "generating again after switching on");

    ratio = Run(game, bridge, 120, 80, false, false, "frames without an upscale (menus)");
    DrainLog();
    Check(ratio < 1.25, "no generated frames without an upscale");
    ratio = Run(game, bridge, 160, 100, true, true, "back in a raid");
    DrainLog();
    Check(ratio > 1.6, "generating again after frames without an upscale");
    DrainDebugLayer("options");

    // Another FSR4 model while frame generation runs
    auto findModels = (FindModelsFunction)GetProcAddress(dll, "Fsr4FindModels");
    auto activeVersion = (PopLogFunction)GetProcAddress(dll, "Fsr4GetActiveVersion");
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC card = {};
    game.device.As(&dxgiDevice);
    dxgiDevice->GetAdapter(&adapter);
    adapter->GetDesc(&card);
    int models = findModels((int)card.VendorId, (int)card.DeviceId, nullptr);
    const char* const modelNames[] = {"", "(FP8)", "(INT8)", "(INT8 Lite)"};
    for (int model = 1; model <= 3; model++)
    {
        if (!(models & (1 << model))) continue;
        chosenModel = model;
        ratio = Run(game, bridge, 120, 80, true, true, modelNames[model]);
        DrainLog();
        char active[128] = "";
        activeVersion(active, sizeof(active));
        Check(ratio > 1.6 && bridge.status() == 0 && strstr(active, modelNames[model]), "generating with another FSR4 model");
    }
    chosenModel = 0;
    DrainDebugLayer("models");

    // Unity's way at the window's resolution: the camera ends in its own screen-size texture, copied on after the UI
    UseCameraTexture(game, 1280, 720);
    ratio = Run(game, bridge, 160, 100, true, true, "camera ends in its own screen-size texture");
    DrainLog();
    Check(ratio > 1.6 && lastUiKept > 0, "UI kept out when the camera ends in Unity's own screen-size texture");
    // The game resolution below the window's: a smaller texture Unity scales on - no copy of the screen's frame
    UseCameraTexture(game, 853, 480);
    ratio = Run(game, bridge, 160, 100, true, true, "camera ends in a smaller texture");
    DrainLog();
    Check(ratio > 1.6 && lastUiKept == 0, "generating, UI not kept out, when the camera's texture is smaller than the screen");
    game.cameraView.Reset();
    game.cameraTexture.Reset();
    DrainDebugLayer("camera textures");

    // Resize the way Unity does: its views on the back buffer go first
    game.backBufferView.Reset();
    game.backBuffer.Reset();
    game.context->OMSetRenderTargets(0, nullptr, nullptr);
    game.context->Flush();
    result = game.swapChain->ResizeBuffers(0, 1600, 900, DXGI_FORMAT_UNKNOWN, SWAP_CHAIN_FLAGS);
    DrainLog();
    Check(SUCCEEDED(result), "ResizeBuffers");
    ComPtr<ID3D11Texture2D> resized;
    game.swapChain->GetBuffer(0, IID_PPV_ARGS(&resized));
    D3D11_TEXTURE2D_DESC resizedDesc = {};
    if (resized) resized->GetDesc(&resizedDesc);
    Check(resizedDesc.Width == 1600 && resizedDesc.Height == 900, "the back buffer has the new size");
    game.device->CreateRenderTargetView(resized.Get(), nullptr, &game.backBufferView);
    game.backBuffer = resized;
    MakeInputs(game.device.Get(), game.inputs, 1600, 900);
    ratio = Run(game, bridge, 200, 100, true, true, "after the resize");
    DrainLog();
    Check(ratio > 1.6, "generating after the resize");
    DrainDebugLayer("resize");

    setOptions(1, 1, 1, 0);
    ratio = Run(game, bridge, 200, 100, true, true, "async compute");
    DrainLog();
    Check(ratio > 1.6, "generating with async compute");

    setOptions(1, 0, 0, 0);
    ratio = Run(game, bridge, 140, 80, true, true, "UI protection off");
    DrainLog();
    Check(ratio > 1.6, "generating without the HUD-less copy");
    setOptions(1, 0, 1, 0);
    DrainDebugLayer("async + UI");

    // Frame generation switched off and on while the game runs, at Unity's resize
    MakeInputs(game.device.Get(), game.inputs, 1600, 900);
    ComPtr<ID3D11Texture2D>().Swap(resized);
    for (int round = 0; round < 3; round++)
    {
        UINT width = round == 1 ? 1280 : 1600, height = round == 1 ? 720 : 900;   // once with a new size at the same time
        setOptions(0, 0, 1, 0);
        Check(resizeNeeded() == 1, "switched off: waits for the game's resize");
        LARGE_INTEGER start, end, frequency;
        QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&start);
        result = Resize(game, width, height);
        QueryPerformanceCounter(&end);
        Check(SUCCEEDED(result) && fgState() == 3 && resizeNeeded() == 0, "the game's own swap chain is back");
        printf("  switching off took %.0f ms\n", (end.QuadPart - start.QuadPart) * 1000.0 / frequency.QuadPart);
        MakeInputs(game.device.Get(), game.inputs, width, height);
        ratio = Run(game, bridge, 120, 80, true, false, "off again");
        DXGI_SWAP_CHAIN_DESC1 now = {};
        game.swapChain->GetDesc1(&now);
        Check(ratio < 1.05 && bridge.status() == 0 && now.Width == width && now.Height == height && now.BufferCount == 2,
              "one screen present per game frame, the game's own description");
        Check(OnScreen(game, bridge, window), "the frame is on the screen");
        DrainLog();
        DrainDebugLayer("switched off");

        setOptions(1, 0, 1, 0);
        QueryPerformanceCounter(&start);
        result = Resize(game, width, height);
        QueryPerformanceCounter(&end);
        Check(SUCCEEDED(result) && fgState() == 2, "AMD's swap chain is behind the game's again");
        printf("  switching on took %.0f ms\n", (end.QuadPart - start.QuadPart) * 1000.0 / frequency.QuadPart);
        ratio = Run(game, bridge, 160, 100, true, true, "on again");
        Check(ratio > 1.6 && bridge.status() == 0 && lastUiKept > 0, "generating again, UI kept out");
        Check(OnScreen(game, bridge, window), "the frame is on the screen");
        DrainLog();
        DrainDebugLayer("switched on");
    }

    setOptions(0, 0, 1, 0);
    Check(SUCCEEDED(Resize(game, 1600, 900)) && fgState() == 3, "off");
    for (int index = 0; index < 20; index++)
    {
        setOptions(1, 0, 1, 0);
        if (FAILED(Resize(game, 1600, 900)) || fgState() != 2) { failures++; printf("FAIL quick switching on, round %d\n", index); break; }
        RenderFrame(game, bridge, true, true);
        setOptions(0, 0, 1, 0);
        if (FAILED(Resize(game, 1600, 900)) || fgState() != 3) { failures++; printf("FAIL quick switching off, round %d\n", index); break; }
        RenderFrame(game, bridge, true, true);
    }
    Check(game.frozen == 0 && bridge.status() == 0, "20 quick switches on and off");
    setOptions(1, 0, 1, 0);
    Check(SUCCEEDED(Resize(game, 1600, 900)) && fgState() == 2, "on");
    ratio = Run(game, bridge, 160, 100, true, true, "after quick switching");
    Check(ratio > 1.6, "generating after quick switching");
    DrainLog();
    DrainDebugLayer("quick switching");

    // The game releases its swap chain (window remade) and makes a new one
    game.backBufferView.Reset();
    game.backBuffer.Reset();
    resized.Reset();
    asFour.Reset();
    game.context->OMSetRenderTargets(0, nullptr, nullptr);
    game.context->Flush();
    ULONG left = game.swapChain.Reset();
    DrainLog();
    Check(left == 0 && fgState() == 1, "released: frame generation waits for the next swap chain");
    Check(MakeSwapChain(game, factory.Get(), window, 1280, 720), "a second swap chain made through the hook");
    DrainLog();
    Check(fgState() == 2, "frame generation owns the new swap chain");
    MakeInputs(game.device.Get(), game.inputs, 1280, 720);
    ratio = Run(game, bridge, 200, 100, true, true, "second swap chain");
    DrainLog();
    Check(ratio > 1.6, "generating on the second swap chain");

    // HDRSix together with frame generation: its DLL set up as the game does it (after the bridge took the swap chain),
    // then Unity's resize switches the back buffer to float + scRGB through the bridge's swap chain.
    HMODULE hdr = LoadLibraryW(L"F:\\SPT-HDRSix\\native\\build\\HDRSixNative.dll");
    if (!hdr)
    {
        printf("  (HDRSixNative.dll not built - HDR part skipped)\n");
    }
    else
    {
        typedef int (*HdrInitFunction)(void*);
        typedef void (*HdrSettingsFunction)(const float*, int);
        typedef int (*HdrPopLogFunction)(char*, int);
        auto hdrInit = (HdrInitFunction)GetProcAddress(hdr, "HdrSix_Init");
        auto hdrEvent = (PointerFunction)GetProcAddress(hdr, "HdrSix_GetRenderEventFunc");
        auto hdrStatus = (IntFunction)GetProcAddress(hdr, "HdrSix_Status");
        auto hdrVerbose = (SetIntFunction)GetProcAddress(hdr, "HdrSix_SetVerbose");
        auto hdrWant = (SetIntFunction)GetProcAddress(hdr, "HdrSix_SetWantHdr");
        auto hdrSettings = (HdrSettingsFunction)GetProcAddress(hdr, "HdrSix_SetSettings");
        auto hdrOverrideDisplay = (SetIntFunction)GetProcAddress(hdr, "HdrSix_OverrideDisplayHdr");
        auto hdrResizeNeeded = (IntFunction)GetProcAddress(hdr, "HdrSix_ResizeNeeded");
        auto hdrPopLog = (HdrPopLogFunction)GetProcAddress(hdr, "HdrSix_PopLog");
        Check(hdrInit && hdrEvent && hdrStatus && hdrVerbose && hdrWant && hdrSettings && hdrOverrideDisplay && hdrResizeNeeded && hdrPopLog,
              "HDRSix exports found");
        auto drainHdr = [&]() { char line[1024]; while (hdrPopLog(line, sizeof(line)) > 0) printf("  hdr: %s\n", line); };
        hdrVerbose(1);
        ComPtr<ID3D11Texture2D> probe = MakeTexture(game.device.Get(), 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET);
        Check(hdrInit(probe.Get()) == 0, "HDRSix init on the game's device");
        ((RenderEventFunction)hdrEvent())(3);
        float settings[9] = {1000, 200, 0.5f, 1.4f, 0.3f, 2.0f, 0, 0, 0};
        hdrSettings(settings, 9);
        DrainLog();
        drainHdr();
        Check(hdrStatus() == 1, "HDRSix hooked in, waiting");
        Run(game, bridge, 20, 10, true, true, "HDRSix finding the swap chain");
        drainHdr();
        Check(hdrStatus() == 2, "HDRSix found the game's swap chain through the bridge (SDR)");
        hdrOverrideDisplay(1);
        hdrWant(1);
        Check(hdrResizeNeeded() == 1, "HDRSix wants the float buffers");

        // Unity's resize, as after HDRSix's Screen.SetResolution: its views go first, it asks for its own 8-bit format
        game.backBufferView.Reset();
        game.backBuffer.Reset();
        game.context->OMSetRenderTargets(0, nullptr, nullptr);
        game.context->Flush();
        result = game.swapChain->ResizeBuffers(0, 1280, 720, DXGI_FORMAT_R8G8B8A8_UNORM, SWAP_CHAIN_FLAGS);
        DrainLog();
        drainHdr();
        Check(SUCCEEDED(result), "ResizeBuffers through HDRSix and the bridge");
        DXGI_SWAP_CHAIN_DESC1 hdrDesc = {};
        game.swapChain->GetDesc1(&hdrDesc);
        Check(hdrDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT, "the window's swap chain is float now");
        Check(hdrStatus() == 3, "HDRSix status HDR");
        game.swapChain->GetBuffer(0, IID_PPV_ARGS(&game.backBuffer));
        D3D11_RENDER_TARGET_VIEW_DESC eightBitView = {};
        eightBitView.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        eightBitView.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        result = game.device->CreateRenderTargetView(game.backBuffer.Get(), &eightBitView, &game.backBufferView);
        Check(SUCCEEDED(result), "the game's 8-bit view on the float back buffer (fixed by HDRSix)");
        DrainDebugLayer("HDR switch");

        ratio = Run(game, bridge, 200, 100, true, true, "HDR through frame generation");
        DrainLog();
        drainHdr();
        Check(ratio > 1.6 && hdrStatus() == 3, "generating with HDRSix's HDR output");
        Check(lastUiKept == 0, "the UI copy stays off with an HDR back buffer");
        DrainDebugLayer("HDR frames");
    }

    game.backBufferView.Reset();
    game.backBuffer.Reset();
    game.context->OMSetRenderTargets(0, nullptr, nullptr);
    game.context->Flush();
    game.swapChain.Reset();
    DrainLog();
    DrainDebugLayer("release");
    Check(game.device->GetDeviceRemovedReason() == S_OK, "the game's D3D11 device is fine at the end");
    Check(bridge.status() == 0, "FSR4 status OK at the end");

    DestroyWindow(window);
    printf(failures == 0 ? "ALL PASSED\n" : "%d FAILURE(S)\n", failures);
    return failures;
}
