// FSR4 Bridge - AMD FSR4 for Single Player Tarkov
// Copyright (C) 2026 matsix
//
// This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
// License version 3 as published by the Free Software Foundation. It is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
// See LICENSE.txt for the full license, or <https://www.gnu.org/licenses/>.

// Offline test of the FSR4 model choice in FSR4Native.dll (no game): a Unity-like D3D11 device draws a moving scene, the
// bridge upscales it with every model the card offers, flat, for two headset eyes and at native resolution, switching while
// it runs. Every picture is compared with the scene drawn at full size.
#define NOMINMAX
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <DirectXPackedVector.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
using DirectX::PackedVector::HALF;
using DirectX::PackedVector::XMConvertFloatToHalf;
using DirectX::PackedVector::XMConvertHalfToFloat;

typedef int (*InitFunction)(const wchar_t*);
typedef int (*FindModelsFunction)(int, int, int*);
typedef void (*SetEyeFrameParamsFunction)(int, int, void*, void*, void*, void*, void*, void*, int, int, int, int,
                                          float, float, float, float, float, float, float, float, float, int);
typedef void* (*PointerFunction)();
typedef int (*IntFunction)();
typedef void (*SetIntFunction)(int);
typedef int (*TextFunction)(char*, int);
typedef void(__stdcall* RenderEventFunction)(int);

static InitFunction init;
static FindModelsFunction findModels;
static SetEyeFrameParamsFunction setEyeFrameParams;
static RenderEventFunction renderEvent;
static IntFunction status;
static TextFunction popLog, activeVersion;

// FSR4Native.cpp's Fsr4Flags and Fsr4Model
static const int FLAG_HDR = 1 << 0, FLAG_DEPTH_INVERTED = 1 << 1, FLAG_AUTO_EXPOSURE = 1 << 3, FLAG_DYNAMIC = 1 << 5,
                 FLAG_PREFER_FSR4 = 1 << 6, FLAG_MODEL_FIX = 1 << 10, MODEL_SHIFT = 14;
static const char* const kModelNames[] = {"Automatic", "FP8", "INT8", "INT8 Lite"};

static int failures = 0;
static void Check(bool condition, const std::string& what)
{
    printf("%s %s\n", condition ? "PASS" : "FAIL", what.c_str());
    if (!condition) failures++;
}

static std::string allLog;
static void DrainLog(bool print = true)
{
    char line[1024];
    while (popLog(line, sizeof(line)) > 0)
    {
        if (print) printf("  log: %s\n", line);
        allLog += std::string(line) + "\n";
    }
}

static std::string Active()
{
    char text[256] = "";
    activeVersion(text, sizeof(text));
    return text;
}

static double Milliseconds()
{
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    return now.QuadPart * 1000.0 / frequency.QuadPart;
}

static float Halton(int index, int base)
{
    float result = 0, fraction = 1;
    for (int i = index; i > 0; i /= base) { fraction /= base; result += fraction * (i % base); }
    return result;
}

// Panels, rings, stripes and thin wires over soft shading; the position is in pixels of a 1920 wide picture
static void Scene(float x, float y, float* color)
{
    float base = 0.25f + 0.2f * sinf(x * 0.004f) * cosf(y * 0.006f);
    color[0] = base; color[1] = base * 1.1f; color[2] = base * 1.25f;
    int panelX = (int)floorf(x / 160), panelY = (int)floorf(y / 135);
    if (((panelX + panelY) & 3) == 0)
    {
        float stripe = fmodf(fabsf(x + y * 0.3f), 12.0f) < 5.0f ? 0.9f : 0.1f;
        color[0] = stripe; color[1] = stripe * 0.8f; color[2] = stripe * 0.5f;
    }
    if (((panelX + panelY) & 3) == 1)
    {
        float dx = x - (panelX + 0.5f) * 160, dy = y - (panelY + 0.5f) * 135;
        float ring = fmodf(sqrtf(dx * dx + dy * dy), 9.0f) < 4.0f ? 0.7f : 0.05f;
        color[0] = ring * 0.5f; color[1] = ring; color[2] = ring * 0.7f;
    }
    if (fabsf(fmodf(fabsf(x * 0.5f + y), 97.0f) - 48.0f) < 0.8f) color[0] = color[1] = color[2] = 0.02f;
}

struct Game
{
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGIAdapter3> adapter;
};

// One picture that is upscaled from frame to frame: the flat game's or one eye's
struct Picture
{
    int eye = 0, renderWidth = 0, renderHeight = 0, outWidth = 0, outHeight = 0, flags = 0;
    int frame = 0;
    float shift = 0;
    ComPtr<ID3D11Texture2D> color, depth, motion, output, readback;
};

static ComPtr<ID3D11Texture2D> MakeTexture(ID3D11Device* device, int width, int height, DXGI_FORMAT format, bool readback)
{
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = format;
    desc.Usage = readback ? D3D11_USAGE_STAGING : D3D11_USAGE_DEFAULT;
    desc.BindFlags = readback ? 0 : D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = readback ? D3D11_CPU_ACCESS_READ : 0;
    ComPtr<ID3D11Texture2D> texture;
    device->CreateTexture2D(&desc, nullptr, &texture);
    return texture;
}

static Picture MakePicture(Game& game, int eye, int renderWidth, int renderHeight, int outWidth, int outHeight, int flags)
{
    Picture picture;
    picture.eye = eye;
    picture.renderWidth = renderWidth; picture.renderHeight = renderHeight;
    picture.outWidth = outWidth; picture.outHeight = outHeight;
    picture.flags = flags | FLAG_HDR | FLAG_DEPTH_INVERTED | FLAG_AUTO_EXPOSURE | FLAG_PREFER_FSR4 | FLAG_MODEL_FIX;
    ID3D11Device* device = game.device.Get();
    picture.color    = MakeTexture(device, renderWidth, renderHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, false);
    picture.depth    = MakeTexture(device, renderWidth, renderHeight, DXGI_FORMAT_R32_FLOAT, false);
    picture.motion   = MakeTexture(device, renderWidth, renderHeight, DXGI_FORMAT_R16G16_FLOAT, false);
    picture.output   = MakeTexture(device, outWidth, outHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, false);
    picture.readback = MakeTexture(device, outWidth, outHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, true);
    return picture;
}

// One frame, the scene panning to the right; returns the ms the render event took
static double RenderFrame(Game& game, Picture& picture, int model, bool moving)
{
    const int width = picture.renderWidth, height = picture.renderHeight;
    const float scale = 1920.0f / picture.outWidth, pan = moving ? 2.4f : 0.0f;
    if (picture.frame > 0) picture.shift += pan;
    float jitterX = Halton(picture.frame % 18 + 1, 2) - 0.5f, jitterY = Halton(picture.frame % 18 + 1, 3) - 0.5f;

    static std::vector<HALF> color, motion;
    static std::vector<float> depth;
    color.resize((size_t)width * height * 4);
    motion.resize((size_t)width * height * 2);
    depth.assign((size_t)width * height, 0.02f);
    #pragma omp parallel for schedule(static)
    for (int y = 0; y < height; y++)
    {
        for (int x = 0; x < width; x++)
        {
            float shade[3];
            Scene(((x + 0.5f - jitterX) * picture.outWidth / width - picture.shift) * scale,
                  (y + 0.5f - jitterY) * picture.outHeight / height * scale, shade);
            HALF* pixel = &color[((size_t)y * width + x) * 4];
            for (int channel = 0; channel < 3; channel++) pixel[channel] = XMConvertFloatToHalf(shade[channel]);
            pixel[3] = XMConvertFloatToHalf(1.0f);
            motion[((size_t)y * width + x) * 2] = XMConvertFloatToHalf(pan / picture.outWidth);   // Unity's: this minus last, 0..1
            motion[((size_t)y * width + x) * 2 + 1] = 0;
        }
    }
    game.context->UpdateSubresource(picture.color.Get(), 0, nullptr, color.data(), width * 8, 0);
    game.context->UpdateSubresource(picture.motion.Get(), 0, nullptr, motion.data(), width * 4, 0);
    game.context->UpdateSubresource(picture.depth.Get(), 0, nullptr, depth.data(), width * 4, 0);

    int slot = picture.frame++ & 3;
    setEyeFrameParams(picture.eye, slot, picture.color.Get(), picture.depth.Get(), picture.motion.Get(), picture.output.Get(), nullptr, nullptr,
                      width, height, picture.outWidth, picture.outHeight, jitterX, jitterY, -(float)width, -(float)height,
                      0.05f, 1000.0f, 1.0f, 16.7f, 0.0f, picture.flags | (model << MODEL_SHIFT));
    double start = Milliseconds();
    renderEvent((slot << 1) | picture.eye);
    return Milliseconds() - start;
}

struct Likeness { double decibels; double blackShare; };

static Likeness Compare(Game& game, Picture& picture)
{
    game.context->CopyResource(picture.readback.Get(), picture.output.Get());
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    game.context->Map(picture.readback.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    const int width = picture.outWidth, height = picture.outHeight;
    const float scale = 1920.0f / width;
    double sum = 0;
    int black = 0;
    #pragma omp parallel for schedule(static) reduction(+:sum,black)
    for (int y = 0; y < height; y++)
    {
        const HALF* row = (const HALF*)((const uint8_t*)mapped.pData + (size_t)y * mapped.RowPitch);
        for (int x = 0; x < width; x++)
        {
            float wanted[3] = {}, total = 0;
            for (int sample = 0; sample < 9; sample++)
            {
                float shade[3];
                Scene((x + (sample % 3 + 0.5f) / 3 - picture.shift) * scale, (y + (sample / 3 + 0.5f) / 3) * scale, shade);
                for (int channel = 0; channel < 3; channel++) wanted[channel] += shade[channel] / 9;
            }
            bool inside = x > 60 && y > 20 && x < width - 60 && y < height - 20;
            for (int channel = 0; channel < 3; channel++)
            {
                float value = XMConvertHalfToFloat(row[x * 4 + channel]);
                total += value;
                if (inside) sum += (value - wanted[channel]) * (value - wanted[channel]);
            }
            if (!(total > 0.003f)) black++;
        }
    }
    game.context->Unmap(picture.readback.Get(), 0);
    return {-10 * log10(sum / (3.0 * (width - 120) * (height - 40))), black * 100.0 / ((double)width * height)};
}

static bool RunsModel(int model, int ownModel)
{
    std::string text = Active();
    return text.rfind("FSR4 ", 0) == 0 && text.find(std::string("(") + kModelNames[model == 0 ? ownModel : model] + ")") != std::string::npos;
}

static UINT64 VideoMemory(Game& game)
{
    DXGI_QUERY_VIDEO_MEMORY_INFO info = {};
    game.adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info);
    return info.CurrentUsage >> 20;
}

int wmain(int argc, wchar_t** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) { printf("usage: ModelTest <native folder> [adapter 0] [no = without the check at the start]\n"); return 1; }
    std::wstring nativeFolder = argv[1];
    int adapterIndex = argc > 2 ? _wtoi(argv[2]) : 0;
    bool look = argc < 4;
    HMODULE dll = LoadLibraryW((nativeFolder + L"\\FSR4Native.dll").c_str());
    if (!dll) { printf("FAIL load FSR4Native.dll %lu\n", GetLastError()); return 1; }
    init = (InitFunction)GetProcAddress(dll, "Fsr4Init");
    findModels = (FindModelsFunction)GetProcAddress(dll, "Fsr4FindModels");
    setEyeFrameParams = (SetEyeFrameParamsFunction)GetProcAddress(dll, "Fsr4SetEyeFrameParams");
    renderEvent = (RenderEventFunction)((PointerFunction)GetProcAddress(dll, "Fsr4GetRenderEventFunc"))();
    status = (IntFunction)GetProcAddress(dll, "Fsr4GetStatus");
    popLog = (TextFunction)GetProcAddress(dll, "Fsr4PopLogLine");
    activeVersion = (TextFunction)GetProcAddress(dll, "Fsr4GetActiveVersion");
    ((SetIntFunction)GetProcAddress(dll, "Fsr4SetVerbose"))(getenv("VERBOSE") ? 1 : 0);

    Game game;
    ComPtr<IDXGIFactory6> factory;
    CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    factory->EnumAdapterByGpuPreference(adapterIndex, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&game.adapter));
    DXGI_ADAPTER_DESC card = {};
    game.adapter->GetDesc(&card);
    D3D11CreateDevice(game.adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &game.device, nullptr, &game.context);
    printf("%ls\n", card.Description);

    // The plugin's start
    Check(init(nativeFolder.c_str()) == 0, "init");
    int ownModel = 0, models = 0;
    if (look)
    {
        double start = Milliseconds();
        models = findModels((int)card.VendorId, (int)card.DeviceId, &ownModel);
        printf("looking at the card took %.0f ms: own model %s, can run", Milliseconds() - start, kModelNames[ownModel]);
        for (int model = 1; model <= 3; model++) if (models & (1 << model)) printf(" %s", kModelNames[model]);
        printf("\n");
        Check(status() < 2, "looking leaves no error behind");
        Check(findModels(0x10DE, 0x1234, nullptr) == -1 && findModels((int)card.VendorId, (int)card.DeviceId, &ownModel) == models,
              "a card that is not there is reported, asking again gives the same");
    }
    DrainLog();

    std::vector<int> order = {0};
    for (int model = 1; model <= 3; model++) if (models & (1 << model)) order.push_back(model);
    order.push_back(0);
    const int frames = 24;

    if (!(models & 0xE))
    {
        // No FSR4 or not looked at: whatever is asked for, the card's own upscaler draws
        Picture flat = MakePicture(game, 0, 640, 360, 960, 540, 0);
        for (int model = 0; model <= 3; model++)
            for (int frame = 0; frame < frames; frame++) RenderFrame(game, flat, model, true);
        DrainLog();
        Likeness likeness = Compare(game, flat);
        printf("  active: %s, likeness %.1f dB, black %.2f %%\n", Active().c_str(), likeness.decibels, likeness.blackShare);
        Check(status() == 0 && likeness.decibels > 20 && likeness.blackShare < 1, "a model this card has not got changes nothing");
        printf("%d failure(s)\n", failures);
        return failures;
    }

    struct Shape { const char* name; int eyes, renderWidth, renderHeight, outWidth, outHeight, flags; };
    const Shape shapes[] = {
        {"flat, 1440p Quality", 1, 1707, 960, 2560, 1440, 0},
        {"two eyes, dynamic resolution", 2, 1066, 1184, 1600, 1776, FLAG_DYNAMIC},
        {"two eyes, 5.0's fixed size", 2, 1066, 1184, 1600, 1776, 0},
        {"Native AA, 1080p", 1, 1920, 1080, 1920, 1080, 0},
    };
    for (const Shape& shape : shapes)
    {
        printf("--- %s\n", shape.name);
        std::vector<Picture> pictures;
        for (int eye = 0; eye < shape.eyes; eye++)
        {
            pictures.push_back(MakePicture(game, eye, shape.renderWidth, shape.renderHeight, shape.outWidth, shape.outHeight, shape.flags));
            pictures.back().shift = eye * 37.0f;   // the eyes see different pictures
        }
        double lowest = 1000;
        for (int model : order)
        {
            double switching = 0;
            for (int frame = 0; frame < frames; frame++)
                for (Picture& picture : pictures)
                {
                    double took = RenderFrame(game, picture, model, true);
                    if (frame == 0) switching = std::max(switching, took);
                }
            bool good = status() == 0 && RunsModel(model, ownModel);
            for (Picture& picture : pictures)
            {
                Likeness likeness = Compare(game, picture);
                printf("  %-9s eye %d: %s, likeness %.1f dB, black %.2f %%, switch %.0f ms\n", kModelNames[model], picture.eye, Active().c_str(),
                       likeness.decibels, likeness.blackShare, switching);
                good = good && likeness.decibels > 20 && likeness.blackShare < 1;
                lowest = std::min(lowest, likeness.decibels);
            }
            DrainLog();
            Check(good, std::string(shape.name) + ": " + kModelNames[model]);
        }
    }

    printf("--- one eye on another model for a while\n");
    Picture left = MakePicture(game, 0, 1066, 1184, 1600, 1776, 0), right = MakePicture(game, 1, 1066, 1184, 1600, 1776, 0);
    for (int frame = 0; frame < frames; frame++) { RenderFrame(game, left, order[1], true); RenderFrame(game, right, order[order.size() - 2], true); }
    Check(status() == 0 && Compare(game, left).decibels > 20 && Compare(game, right).decibels > 20, "the eyes can differ");
    DrainLog();

    printf("--- switching fast\n");
    Picture flat = MakePicture(game, 0, 853, 480, 1280, 720, 0);
    UINT64 before = 0;
    const int switches = 60;
    for (int index = 0; index < switches; index++)
    {
        if (index == 12) before = VideoMemory(game);
        for (int frame = 0; frame < 3; frame++) RenderFrame(game, flat, order[index % order.size()], true);
    }
    UINT64 after = VideoMemory(game);
    DrainLog(false);
    for (int frame = 0; frame < frames; frame++) RenderFrame(game, flat, order[0], true);
    printf("  video memory %llu MB -> %llu MB, likeness %.1f dB\n", before, after, Compare(game, flat).decibels);
    Check(status() == 0 && Compare(game, flat).decibels > 20 && after < before + 60, "60 switches: still drawing, no memory lost");
    Check(allLog.find("using this card's own model") == std::string::npos, "no model was refused");
    Check(SUCCEEDED(game.device->GetDeviceRemovedReason()), "the game's device is fine");
    printf("%d failure(s)\n", failures);
    return failures;
}
