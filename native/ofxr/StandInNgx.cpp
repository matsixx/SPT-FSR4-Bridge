// FSR4 Bridge - AMD FSR4 for Single Player Tarkov
// Copyright (C) 2026 matsix
//
// This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
// License version 3 as published by the Free Software Foundation. It is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
// See LICENSE.txt for the full license, or <https://www.gnu.org/licenses/>.

// _nvngx.dll - NVIDIA NGX's three D3D11 feature entry points with nothing behind them.
//
// OFXR-Bridge (an OpenXR frame-generation layer) takes a game's motion vectors and depth from its DLSS calls: it hooks these
// exports in any loaded module named _nvngx.dll and reads the textures out of each Evaluate's parameter table. FSR4Native loads
// this file on a GPU without DLSS and calls Evaluate after each eye's upscale, so OFXR's frame generation gets FSR4's inputs.
// The calls do nothing here. Every body is different (identical ones could be folded to one address, and OFXR hooks each).

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

struct ID3D11DeviceContext;
struct NgxHandle { unsigned int Id; };

static const int kSuccess = 0x1;
static const int kFail    = (int)0xBAD00000;

static NgxHandle     gHandles[8];
static volatile LONG gNextHandle;
static volatile LONG gCreated, gEvaluated, gReleased;

extern "C" __declspec(dllexport) __declspec(noinline)
int __cdecl NVSDK_NGX_D3D11_CreateFeature(ID3D11DeviceContext* context, int feature, void* parameters, NgxHandle** handle)
{
    InterlockedIncrement(&gCreated);
    if (!context || !parameters || !handle)
        return kFail;
    LONG index = InterlockedIncrement(&gNextHandle);
    NgxHandle* made = &gHandles[(index - 1) & 7];
    made->Id = (unsigned int)index + (unsigned int)feature * 0x10000u;
    *handle = made;
    return kSuccess;
}

extern "C" __declspec(dllexport) __declspec(noinline)
int __cdecl NVSDK_NGX_D3D11_EvaluateFeature(ID3D11DeviceContext* context, const NgxHandle* handle, const void* parameters, void* callback)
{
    InterlockedIncrement(&gEvaluated);
    if (!context || !handle || !parameters)
        return kFail;
    (void)callback;
    return kSuccess;
}

extern "C" __declspec(dllexport) __declspec(noinline)
int __cdecl NVSDK_NGX_D3D11_ReleaseFeature(NgxHandle* handle)
{
    InterlockedIncrement(&gReleased);
    if (!handle)
        return kFail;
    handle->Id = 0;
    return kSuccess;
}

BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID)
{
    return TRUE;
}
