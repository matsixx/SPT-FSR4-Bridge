// FSR4 Bridge - AMD FSR4 for Single Player Tarkov
// Copyright (C) 2026 matsix
//
// This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
// License version 3 as published by the Free Software Foundation. It is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
// See LICENSE.txt for the full license, or <https://www.gnu.org/licenses/>.

// Asks AMD's FSR loader, without creating an upscaler: which inputs each FSR version takes, and how much video memory
// a context needs for a given set of sizes and flags. No GPU work.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <cstdio>
#include <string>
#include <vector>

#include "ffx/api/include/ffx_api.h"
#include "ffx/api/include/ffx_api_types.h"
#include "ffx/api/include/dx12/ffx_api_dx12.h"
#include "ffx/upscalers/include/ffx_upscale.h"

using Microsoft::WRL::ComPtr;

typedef ffxReturnCode_t (*QueryFunction)(ffxContext*, ffxQueryDescHeader*);
static QueryFunction queryFunction;

static ffxReturnCode_t SafeQuery(ffxQueryDescHeader* description)
{
    __try { return queryFunction(nullptr, description); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0x0BADC0DE; }
}

static void PrintResources(const char* label, uint64_t bits)
{
    printf("    %s:", label);
    if (bits & FFX_API_QUERY_RESOURCE_INPUT_COLOR) printf(" color");
    if (bits & FFX_API_QUERY_RESOURCE_INPUT_DEPTH) printf(" depth");
    if (bits & FFX_API_QUERY_RESOURCE_INPUT_MV) printf(" motion");
    if (bits & FFX_API_QUERY_RESOURCE_INPUT_EXPOSURE) printf(" exposure");
    if (bits & FFX_API_QUERY_RESOURCE_INPUT_REACTIVEMASK) printf(" REACTIVE-MASK");
    if (bits & FFX_API_QUERY_RESOURCE_INPUT_TRANSPARENCYCOMPOSITION) printf(" transparency-composition");
    printf("  (0x%llx)\n", (unsigned long long)bits);
}

static void PrintMemory(ID3D12Device* device, uint64_t versionId, const char* label, uint32_t renderWidth, uint32_t renderHeight,
                        uint32_t outputWidth, uint32_t outputHeight, uint32_t flags)
{
    FfxApiEffectMemoryUsage usage = {};
    ffxQueryDescUpscaleGetGPUMemoryUsageV2 query = {};
    query.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GPU_MEMORY_USAGE_V2;
    query.device = device;
    query.maxRenderSize = {renderWidth, renderHeight};
    query.maxUpscaleSize = {outputWidth, outputHeight};
    query.flags = flags;
    query.gpuMemoryUsageUpscaler = &usage;
    ffxOverrideVersion version = {};
    version.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
    version.versionId = versionId;
    query.header.pNext = &version.header;
    ffxReturnCode_t result = SafeQuery(&query.header);
    if (result != FFX_API_RETURN_OK)
        printf("    %-58s query failed 0x%X\n", label, result);
    else
        printf("    %-58s %7.1f MB  (aliasable %.1f MB)\n", label, usage.totalUsageInBytes / 1048576.0,
               usage.aliasableUsageInBytes / 1048576.0);
}

int wmain(int argumentCount, wchar_t** arguments)
{
    if (argumentCount < 2) { printf("usage: FfxProbe <folder with the AMD DLLs>\n"); return 2; }
    std::wstring folder = arguments[1];
    setvbuf(stdout, nullptr, _IONBF, 0);

    ComPtr<IDXGIFactory6> factory;
    CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter))))
    { printf("no adapter\n"); return 1; }
    DXGI_ADAPTER_DESC1 adapterDescription = {};
    adapter->GetDesc1(&adapterDescription);
    wprintf(L"adapter: %s\n", adapterDescription.Description);

    ComPtr<ID3D12Device> device;
    if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device))))
    { printf("D3D12CreateDevice failed\n"); return 1; }

    LoadLibraryExW((folder + L"\\amd_fidelityfx_upscaler_dx12.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    HMODULE loader = LoadLibraryExW((folder + L"\\amd_fidelityfx_loader_dx12.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!loader) { printf("loader DLL not loaded (%lu)\n", GetLastError()); return 1; }
    queryFunction = (QueryFunction)GetProcAddress(loader, "ffxQuery");
    if (!queryFunction) { printf("ffxQuery not found\n"); return 1; }

    ffxQueryDescGetVersions versions = {};
    versions.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    versions.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    versions.device = device.Get();
    uint64_t count = 0;
    versions.outputCount = &count;
    if (SafeQuery(&versions.header) != FFX_API_RETURN_OK || count == 0) { printf("version query failed\n"); return 1; }
    std::vector<uint64_t> ids(count);
    std::vector<const char*> names(count);
    versions.versionIds = ids.data();
    versions.versionNames = names.data();
    if (SafeQuery(&versions.header) != FFX_API_RETURN_OK) { printf("version names failed\n"); return 1; }

    const uint32_t baseFlags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_DEPTH_INVERTED
                             | FFX_UPSCALE_ENABLE_DEPTH_INFINITE | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
    for (uint64_t index = 0; index < count; index++)
    {
        printf("\nFSR %s (id 0x%016llx)\n", names[index] ? names[index] : "?", (unsigned long long)ids[index]);

        ffxQueryDescUpscaleGetResourceRequirements requirements = {};
        requirements.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GET_RESOURCE_REQUIREMENTS;
        ffxOverrideVersion version = {};
        version.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
        version.versionId = ids[index];
        requirements.header.pNext = &version.header;
        ffxReturnCode_t result = SafeQuery(&requirements.header);
        if (result != FFX_API_RETURN_OK)
            printf("    inputs query failed 0x%X\n", result);
        else
        {
            PrintResources("required inputs", requirements.required_resources);
            PrintResources("optional inputs (used if given)", requirements.optional_resources);
        }

        printf("  video memory per eye, VR 1238x1374 -> 2104x2336:\n");
        PrintMemory(device.Get(), ids[index], "now: max render = output size, dynamic resolution", 2104, 2336, 2104, 2336,
                    baseFlags | FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION);
        PrintMemory(device.Get(), ids[index], "max render = the real render size, dynamic resolution", 1238, 1374, 2104, 2336,
                    baseFlags | FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION);
        PrintMemory(device.Get(), ids[index], "max render = the real render size, fixed", 1238, 1374, 2104, 2336, baseFlags);
        printf("  video memory, flat screen 2259x1271 -> 3840x2160:\n");
        PrintMemory(device.Get(), ids[index], "now: max render = the real render size, fixed", 2259, 1271, 3840, 2160, baseFlags);

        if (index > 0 && !(names[index] && names[index][0] == '3'))
            continue;
        printf("  video memory by output size (render = output / 1.7, fixed):\n");
        const uint32_t sizes[][2] = {{1920, 1080}, {2560, 1440}, {3840, 2160}, {2160, 3840}, {1832, 1920}, {2016, 2240}, {2048, 2048},
                                     {2104, 2104}, {2104, 2160}, {2104, 2336}, {2336, 2104}, {2336, 2336}, {2468, 2740}, {3024, 3360}};
        for (const auto& size : sizes)
        {
            char label[96];
            double megapixels = size[0] * (double)size[1] / 1e6;
            sprintf_s(label, "%ux%u (%.2f MP)", size[0], size[1], megapixels);
            PrintMemory(device.Get(), ids[index], label, (uint32_t)(size[0] / 1.7), (uint32_t)(size[1] / 1.7), size[0], size[1], baseFlags);
        }
    }

    // Where FSR4's memory steps up: the output height, the render height, or the pixel count
    printf("\nFSR %s, where the memory steps up (render size -> output size):\n", names[0]);
    const uint32_t cases[][4] = {
        {1238, 1270, 2104, 2160}, {1238, 1271, 2104, 2161}, {1238, 1280, 2104, 2176}, {1238, 1294, 2104, 2200}, {1238, 1318, 2104, 2240},
        {1238, 1374, 2104, 2336},   // his eye
        {1238, 1270, 2104, 2336},   // same output, lower render height
        {1238, 1374, 2104, 2160},   // same render, lower output height
        {1052, 1168, 2104, 2336},   // his eye at 2.0x
        {1403, 1557, 2104, 2336},   // his eye at 1.5x
        {2104, 2336, 2104, 2336},   // native
        {2259, 1271, 3840, 2160}, {2259, 1280, 3840, 2176}, {2400, 1350, 4080, 2295}, {1280, 720, 3840, 2160}, {3840, 2160, 3840, 2160},
        {1146, 1271, 1946, 2160},   // his eye's shape, height 2160
    };
    for (const auto& one : cases)
    {
        char label[96];
        sprintf_s(label, "%ux%u -> %ux%u", one[0], one[1], one[2], one[3]);
        PrintMemory(device.Get(), ids[0], label, one[0], one[1], one[2], one[3], baseFlags);
    }

    // What FSR4 says it takes, asked of a real (tiny) context: the driver's provider doesn't answer without one.
    typedef ffxReturnCode_t (*CreateFunction)(ffxContext*, ffxCreateContextDescHeader*, const ffxAllocationCallbacks*);
    typedef ffxReturnCode_t (*DestroyFunction)(ffxContext*, const ffxAllocationCallbacks*);
    typedef ffxReturnCode_t (*ContextQueryFunction)(ffxContext*, ffxQueryDescHeader*);
    CreateFunction createFunction = (CreateFunction)GetProcAddress(loader, "ffxCreateContext");
    DestroyFunction destroyFunction = (DestroyFunction)GetProcAddress(loader, "ffxDestroyContext");
    for (uint64_t index = 0; index < count && createFunction && destroyFunction; index++)
    {
        if (!names[index] || names[index][0] != '4')
            continue;
        ffxCreateContextDescUpscale description = {};
        description.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        description.flags = baseFlags;
        description.maxRenderSize = {150, 150};
        description.maxUpscaleSize = {256, 256};
        ffxCreateBackendDX12Desc backend = {};
        backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
        backend.device = device.Get();
        description.header.pNext = &backend.header;
        ffxCreateContextDescUpscaleVersion apiVersion = {};
        apiVersion.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
        apiVersion.version = FFX_UPSCALER_VERSION;
        backend.header.pNext = &apiVersion.header;
        ffxOverrideVersion version = {};
        version.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
        version.versionId = ids[index];
        apiVersion.header.pNext = &version.header;

        ffxContext context = nullptr;
        ffxReturnCode_t result = createFunction(&context, &description.header, nullptr);
        printf("\nFSR %s, a 150x150 -> 256x256 context: create 0x%X\n", names[index], result);
        if (result != FFX_API_RETURN_OK)
            continue;
        ffxQueryDescUpscaleGetResourceRequirements requirements = {};
        requirements.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GET_RESOURCE_REQUIREMENTS;
        result = ((ContextQueryFunction)queryFunction)(&context, &requirements.header);
        if (result != FFX_API_RETURN_OK)
            printf("    inputs query failed 0x%X\n", result);
        else
        {
            PrintResources("required inputs", requirements.required_resources);
            PrintResources("optional inputs (used if given)", requirements.optional_resources);
        }
        destroyFunction(&context, nullptr);
        break;
    }
    return 0;
}
