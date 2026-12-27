// FSR4 Bridge - AMD FSR4 for Single Player Tarkov
// Copyright (C) 2026 matsix
// AMD's extension interface, the chip families and the idea to answer AMD's questions about the card follow OptiScaler
// (GPL-3.0, copyright its contributors, <https://github.com/optiscaler/OptiScaler>).
//
// This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
// License version 3 as published by the Free Software Foundation. It is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
// See LICENSE.txt for the full license, or <https://www.gnu.org/licenses/>.

// Which of FSR4's models draws. Included into FSR4Native.cpp (one translation unit).
//
// FSR4 is several models, and AMD's code picks one for the card with no way to ask for another: FP8 when the card has the
// hardware for it, else by chip family INT8 (RX 7000, a version of its own for RX 6000), INT8 Lite (handhelds) or FSR 3.
// To run a lower one, AMD's code is told of another card while it creates the upscaler, and only then (ForcedModel):
// - the FP8 hardware question goes to the driver's extension factory, which answers that there is no such thing;
// - the chip family is asked once and remembered in AMD's DLL, so that record holds another family for the moment.
// What an upscaler really runs is read off the class name of AMD's provider object, never taken for granted.

enum Fsr4Model : int   // mirrored in C#; a higher number is a lower model
{
    MODEL_AUTOMATIC = 0,   // AMD's own choice; as an answer: not known
    MODEL_FP8       = 1,
    MODEL_INT8      = 2,
    MODEL_INT8_LITE = 3,
    MODEL_FSR3      = 4,   // only as an answer
};

static const char* ModelName(int model)
{
    switch (model)
    {
    case MODEL_FP8:       return "FP8";
    case MODEL_INT8:      return "INT8";
    case MODEL_INT8_LITE: return "INT8 Lite";
    case MODEL_FSR3:      return "FSR 3";
    default:              return "unknown";
    }
}

static DXGI_ADAPTER_DESC gModelCard      = {};                // the card Fsr4FindModels looked at
static int               gOwnModel       = MODEL_AUTOMATIC;   // what AMD's code picks for it
static int               gRefusedModels  = 0;                 // bits (1 << model): failed, not tried again this session
static int               gProvenModels   = 0;                 // bits: drew the test picture

// ---------------------------------------------------------------- what an upscaler runs
static bool Readable(const void* address, size_t size)
{
    MEMORY_BASIC_INFORMATION region;
    if (!address || !VirtualQuery(address, &region, sizeof(region)))
        return false;
    return region.State == MEM_COMMIT && !(region.Protect & (PAGE_NOACCESS | PAGE_GUARD))
        && (const uint8_t*)address + size <= (const uint8_t*)region.BaseAddress + region.RegionSize;
}

// The class name out of a C++ object's run-time type information, null when it is no such object
static const char* ClassName(const void* object)
{
    if (!Readable(object, sizeof(void*)))
        return nullptr;
    const uint32_t* const* methods = *(const uint32_t* const* const*)object;
    if (!Readable(methods - 1, sizeof(void*)))
        return nullptr;
    const uint32_t* locator = methods[-1];
    if (!Readable(locator, 6 * sizeof(uint32_t)) || locator[0] != 1)   // 1 = the 64-bit layout
        return nullptr;
    const char* name = (const char*)locator - locator[5] + locator[3] + 2 * sizeof(void*);
    return Readable(name, 64) && strncmp(name, ".?AV", 4) == 0 ? name : nullptr;
}

// A context leads to AMD's provider object. The driver's stands behind an "external" one of our upscaler DLL.
static int RunningModel(ffxContext context)
{
    const int kWords = 4;
    void** outer = (void**)context;
    if (!Readable(outer, kWords * sizeof(void*)))
        return MODEL_AUTOMATIC;
    for (int outerIndex = 0; outerIndex < kWords; outerIndex++)
    {
        void** inner = (void**)outer[outerIndex];
        if (!Readable(inner, kWords * sizeof(void*)))
            continue;
        for (int innerIndex = 0; innerIndex < kWords; innerIndex++)
        {
            const char* name = ClassName(inner[innerIndex]);
            if (!name || strncmp(name + 4, "ffxProvider", 11) != 0)
                continue;
            if (strstr(name, "FSR4Lite"))   return MODEL_INT8_LITE;
            if (strstr(name, "FSR4_Int8"))  return MODEL_INT8;
            if (strstr(name, "_FSR4@@"))    return MODEL_FP8;
            if (strstr(name, "FSR3"))       return MODEL_FSR3;
        }
    }
    return MODEL_AUTOMATIC;
}

// ---------------------------------------------------------------- another card for AMD's code
struct __declspec(uuid("014937EC-9288-446F-A9AC-D75A8E3A984F")) AmdExtFactory : IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE CreateInterface(IUnknown* outer, REFIID wanted, void** object) = 0;
};
// The extension device with the matrix instructions FP8 needs
static const GUID kAmdExtDevice8 = {0xF714E11A, 0xB54E, 0x4E0F, {0xAB, 0xC5, 0xDF, 0x58, 0xB1, 0x81, 0x33, 0xD1}};

typedef HRESULT (__cdecl* PfnAmdCreateInterface)(IUnknown*, REFIID, void**);
static PfnAmdCreateInterface gRealAmdCreateInterface = nullptr;
static std::atomic<bool>     gHideFp8{false};
static std::atomic<int>      gFp8Refusals{0};   // how often AMD's code was told there is no FP8 hardware

// The driver's factory, without the extension device FP8 needs
class FactoryWithoutFp8 final : public AmdExtFactory
{
    ComPtr<AmdExtFactory> real;
    std::atomic<ULONG>    references{1};

public:
    explicit FactoryWithoutFp8(AmdExtFactory* factory) { real.Attach(factory); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID wanted, void** object) override { return real->QueryInterface(wanted, object); }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG left = --references;
        if (left == 0)
            delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE CreateInterface(IUnknown* outer, REFIID wanted, void** object) override
    {
        if (gHideFp8.load() && wanted == kAmdExtDevice8)
        {
            if (object)
                *object = nullptr;
            gFp8Refusals++;
            return E_NOINTERFACE;
        }
        return real->CreateInterface(outer, wanted, object);
    }
};

static HRESULT __cdecl AmdCreateInterfaceWithoutFp8(IUnknown* outer, REFIID wanted, void** object)
{
    HRESULT result = gRealAmdCreateInterface(outer, wanted, object);
    if (SUCCEEDED(result) && gHideFp8.load() && wanted == __uuidof(AmdExtFactory) && object && *object)
        *object = static_cast<AmdExtFactory*>(new FactoryWithoutFp8(static_cast<AmdExtFactory*>(*object)));
    return result;
}

static FARPROC WINAPI GetProcAddressForAmd(HMODULE module, LPCSTR name)
{
    FARPROC real = GetProcAddress(module, name);
    if (!real || IS_INTRESOURCE(name) || strcmp(name, "AmdExtD3DCreateInterface") != 0)
        return real;
    gRealAmdCreateInterface = (PfnAmdCreateInterface)real;
    return (FARPROC)&AmdCreateInterfaceWithoutFp8;
}

// Where a loaded DLL keeps the address of a function it imports by name
static FARPROC* ImportSlot(HMODULE module, const char* function)
{
    uint8_t* base = (uint8_t*)module;
    auto headers = (PIMAGE_NT_HEADERS)(base + ((PIMAGE_DOS_HEADER)base)->e_lfanew);
    const IMAGE_DATA_DIRECTORY& directory = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!directory.VirtualAddress)
        return nullptr;
    for (auto library = (PIMAGE_IMPORT_DESCRIPTOR)(base + directory.VirtualAddress); library->Name; library++)
    {
        if (!library->OriginalFirstThunk)
            continue;
        auto name = (PIMAGE_THUNK_DATA)(base + library->OriginalFirstThunk);
        auto slot = (PIMAGE_THUNK_DATA)(base + library->FirstThunk);
        for (; name->u1.AddressOfData; name++, slot++)
        {
            if (!IMAGE_SNAP_BY_ORDINAL(name->u1.Ordinal)
                && strcmp(((PIMAGE_IMPORT_BY_NAME)(base + name->u1.AddressOfData))->Name, function) == 0)
                return (FARPROC*)&slot->u1.Function;
        }
    }
    return nullptr;
}

static bool SetImport(FARPROC* slot, FARPROC function)
{
    DWORD protection;
    if (!VirtualProtect(slot, sizeof(FARPROC), PAGE_READWRITE, &protection))
        return false;
    *slot = function;
    VirtualProtect(slot, sizeof(FARPROC), protection, &protection);
    return true;
}

// What AMD's code remembers of the card (more follows)
struct CardRecord { uint32_t vendor, device, pciRevision, chipRevision, chipFamily; };

// Found by its first three numbers in the DLL's own data. Null unless there is exactly one and its chip numbers make sense.
static CardRecord* FindCardRecord(HMODULE module)
{
    uint8_t* base = (uint8_t*)module;
    auto headers = (PIMAGE_NT_HEADERS)(base + ((PIMAGE_DOS_HEADER)base)->e_lfanew);
    auto section = IMAGE_FIRST_SECTION(headers);
    CardRecord* found = nullptr;
    for (WORD index = 0; index < headers->FileHeader.NumberOfSections; index++, section++)
    {
        if (!(section->Characteristics & IMAGE_SCN_MEM_WRITE) || section->Misc.VirtualSize < sizeof(CardRecord))
            continue;
        uint8_t* start = base + section->VirtualAddress;
        for (SIZE_T offset = 0; offset + sizeof(CardRecord) <= section->Misc.VirtualSize; offset += sizeof(uint32_t))
        {
            auto record = (CardRecord*)(start + offset);
            if (record->vendor != gModelCard.VendorId || record->device != gModelCard.DeviceId || record->pciRevision != gModelCard.Revision)
                continue;
            if (found)
                return nullptr;
            found = record;
        }
    }
    bool plausible = found && found->chipFamily >= 128 && found->chipFamily < 256 && found->chipRevision < 256;
    return plausible ? found : nullptr;
}

// While one of these lives, AMD's DLLs see a card that gets this model. gRenderMutex held; around one creation only.
class ForcedModel
{
    struct Change
    {
        FARPROC*    slot = nullptr;
        FARPROC     slotBefore = nullptr;
        CardRecord* record = nullptr;
        CardRecord  recordBefore = {};
    };
    Change changes[2];
    int    changeCount = 0;

public:
    explicit ForcedModel(int model)
    {
        // Chips that get these models: RX 7000 (Navi 31), Strix Point
        uint32_t chipFamily = model == MODEL_INT8 ? 145 : 150, chipRevision = 1;
        for (const wchar_t* name : {L"amdxcffx64.dll", L"amd_fidelityfx_upscaler_dx12.dll"})
        {
            HMODULE module = GetModuleHandleW(name);
            Change change;
            change.record = module ? FindCardRecord(module) : nullptr;
            change.slot = change.record ? ImportSlot(module, "GetProcAddress") : nullptr;
            if (!change.slot)
                continue;
            change.recordBefore = *change.record;
            change.slotBefore = *change.slot;
            if (!SetImport(change.slot, (FARPROC)&GetProcAddressForAmd))
                continue;
            change.record->chipRevision = chipRevision;
            change.record->chipFamily = chipFamily;
            changes[changeCount++] = change;
        }
        gHideFp8 = true;
    }
    ~ForcedModel()
    {
        gHideFp8 = false;
        for (int index = 0; index < changeCount; index++)
        {
            *changes[index].record = changes[index].recordBefore;
            SetImport(changes[index].slot, changes[index].slotBefore);
        }
    }
    ForcedModel(const ForcedModel&) = delete;
    ForcedModel& operator=(const ForcedModel&) = delete;

    int ChangedDlls() const { return changeCount; }
};

// ---------------------------------------------------------------- creating upscalers
// AMD's code unloads the driver's DLL with its last upscaler, and with it what it remembers and the createModel hook
static void KeepDriverDllLoaded()
{
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN, L"amdxcffx64.dll", &module);
}

struct UpscalerRequest
{
    ID3D12Device* device;
    UINT          maxRenderWidth, maxRenderHeight, outWidth, outHeight;
    uint32_t      ffxFlags;
};

// versionId 0 = AMD's default
static ffxReturnCode_t CreateUpscaler(const UpscalerRequest& request, uint64_t versionId, ffxContext* context)
{
    ffxOverrideVersion version = {};
    version.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
    version.versionId   = versionId;

    ffxCreateContextDescUpscaleVersion apiVersion = {};
    apiVersion.header.type  = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    apiVersion.version      = FFX_UPSCALER_VERSION;
    apiVersion.header.pNext = versionId ? &version.header : nullptr;

    ffxCreateBackendDX12Desc backend = {};
    backend.header.type  = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backend.device       = request.device;
    backend.header.pNext = &apiVersion.header;

    ffxCreateContextDescUpscale create = {};
    create.header.type    = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    create.flags          = request.ffxFlags;
    create.maxRenderSize  = {request.maxRenderWidth, request.maxRenderHeight};
    create.maxUpscaleSize = {request.outWidth, request.outHeight};
    create.fpMessage      = &FfxMessageCallback;
    create.header.pNext   = &backend.header;

    ffxReturnCode_t result = SafeFfxCreateContext(context, &create.header);
    if (result != FFX_API_RETURN_OK)
        *context = nullptr;
    return result;
}

// False = this model can't be had here, and nothing was created
static bool CreateForcedUpscaler(const UpscalerRequest& request, uint64_t versionId, int model, ffxContext* context)
{
    gFp8Refusals = 0;
    ffxReturnCode_t result = FFX_API_RETURN_ERROR;
    int changedDlls;
    {
        ForcedModel forced(model);
        changedDlls = forced.ChangedDlls();
        if (changedDlls > 0)
            result = CreateUpscaler(request, versionId, context);
    }
    int running = result == FFX_API_RETURN_OK ? RunningModel(*context) : MODEL_AUTOMATIC;
    if (running == model)
        return true;
    LogV("[FSR4] no %s model here: card changed in %d of AMD's DLLs, FP8 refused %d times, result 0x%X, runs %s", ModelName(model),
         changedDlls, gFp8Refusals.load(), result, ModelName(running));
    if (result != FFX_API_RETURN_OK)
        return false;
    SafeFfxDestroyContext(context);
    *context = nullptr;
    return false;
}

// ---------------------------------------------------------------- the test picture
static const UINT kTestRender = 128, kTestOut = 192;
static const uint32_t kTestFlags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;

static ComPtr<ID3D12Resource> MakeTestResource(D3D12_HEAP_TYPE heapType, D3D12_RESOURCE_DIMENSION dimension, UINT64 width, UINT height,
                                               DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state)
{
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = heapType;
    D3D12_RESOURCE_DESC description = {};
    description.Dimension        = dimension;
    description.Width            = width;
    description.Height           = height;
    description.DepthOrArraySize = 1;
    description.MipLevels        = 1;
    description.Format           = format;
    description.SampleDesc       = {1, 0};
    description.Layout           = dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR : D3D12_TEXTURE_LAYOUT_UNKNOWN;
    description.Flags            = flags;
    ComPtr<ID3D12Resource> resource;
    g12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &description, state, nullptr, IID_PPV_ARGS(&resource));
    return resource;
}

static void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    list->ResourceBarrier(1, &barrier);
}

// Average brightness of a part of the picture (16-bit floats)
static float AverageBrightness(const uint8_t* pixels, UINT rowBytes, UINT left, UINT right)
{
    float sum = 0;
    int count = 0;
    for (UINT y = kTestOut / 4; y < kTestOut * 3 / 4; y++)
    {
        auto row = (const DirectX::PackedVector::HALF*)(pixels + (SIZE_T)y * rowBytes);
        for (UINT x = left; x < right; x++)
        {
            for (int channel = 0; channel < 3; channel++)
                sum += DirectX::PackedVector::XMConvertHalfToFloat(row[x * 4 + channel]);
            count += 3;
        }
    }
    return sum / count;
}

// The context upscales a small picture, dark on the left and bright on the right, a few times: does it come out like that?
// Waits for the card (a few ms).
static bool DrawsTestPicture(ffxContext* context)
{
    const float kDark = 0.2f, kBright = 0.6f;
    const UINT rowBytes = kTestOut * 4 * sizeof(uint16_t);
    static_assert(kTestOut * 8 % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT == 0, "read back without row padding");

    const D3D12_RESOURCE_DIMENSION texture = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    struct Input { DXGI_FORMAT format; ComPtr<ID3D12Resource> resource; };
    Input inputs[3] = {{DXGI_FORMAT_R16G16B16A16_FLOAT}, {DXGI_FORMAT_R32_FLOAT}, {DXGI_FORMAT_R16G16_FLOAT}};   // colour, depth, motion
    for (Input& input : inputs)
    {
        input.resource = MakeTestResource(D3D12_HEAP_TYPE_DEFAULT, texture, kTestRender, kTestRender, input.format,
                                          D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (!input.resource)
            return false;
    }
    ComPtr<ID3D12Resource> output = MakeTestResource(D3D12_HEAP_TYPE_DEFAULT, texture, kTestOut, kTestOut, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    ComPtr<ID3D12Resource> readback = MakeTestResource(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_DIMENSION_BUFFER, (UINT64)rowBytes * kTestOut, 1,
                                                       DXGI_FORMAT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_DESCRIPTOR_HEAP_DESC heapDescription = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ComPtr<ID3D12DescriptorHeap> views;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (!output || !readback || FAILED(g12->CreateDescriptorHeap(&heapDescription, IID_PPV_ARGS(&views)))
        || FAILED(g12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)))
        || FAILED(g12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))))
        return false;

    const int kFrames = 3;
    for (int frame = 0; frame < kFrames; frame++)
    {
        if (frame == 0)
        {
            const D3D12_RECT brightHalf = {kTestRender / 2, 0, kTestRender, kTestRender};
            const float dark[4] = {kDark, kDark, kDark, 1}, bright[4] = {kBright, kBright, kBright, 1};
            const float depth[4] = {0.1f, 0, 0, 0}, still[4] = {};
            const float* values[3] = {dark, depth, still};
            for (int index = 0; index < 3; index++)
            {
                D3D12_CPU_DESCRIPTOR_HANDLE view = views->GetCPUDescriptorHandleForHeapStart();
                view.ptr += (SIZE_T)index * g12->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
                g12->CreateRenderTargetView(inputs[index].resource.Get(), nullptr, view);
                list->ClearRenderTargetView(view, values[index], 0, nullptr);
                if (index == 0)
                    list->ClearRenderTargetView(view, bright, 1, &brightHalf);
                Transition(list.Get(), inputs[index].resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
            }
        }

        ffxDispatchDescUpscale draw = {};
        draw.header.type       = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
        draw.commandList       = list.Get();
        draw.color             = ffxApiGetResourceDX12(inputs[0].resource.Get(), FFX_API_RESOURCE_STATE_COMMON);
        draw.depth             = ffxApiGetResourceDX12(inputs[1].resource.Get(), FFX_API_RESOURCE_STATE_COMMON);
        draw.motionVectors     = ffxApiGetResourceDX12(inputs[2].resource.Get(), FFX_API_RESOURCE_STATE_COMMON);
        draw.output            = ffxApiGetResourceDX12(output.Get(), FFX_API_RESOURCE_STATE_COMMON);
        draw.motionVectorScale = {1, 1};
        draw.renderSize        = {kTestRender, kTestRender};
        draw.upscaleSize       = {kTestOut, kTestOut};
        draw.frameTimeDelta    = 16.7f;
        draw.preExposure       = 1;
        draw.reset             = frame == 0;
        draw.cameraNear        = 0.05f;
        draw.cameraFar         = 1000;
        draw.cameraFovAngleVertical  = 1;
        draw.viewSpaceToMetersFactor = 1;
        bool recorded = SafeFfxDispatch(context, &draw.header) == FFX_API_RETURN_OK;

        if (recorded && frame == kFrames - 1)
        {
            Transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION from = {}, to = {};
            from.pResource = output.Get();
            to.pResource   = readback.Get();
            to.Type        = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            to.PlacedFootprint.Footprint = {DXGI_FORMAT_R16G16B16A16_FLOAT, kTestOut, kTestOut, 1, rowBytes};
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        }
        if (FAILED(list->Close()) || !recorded)
            return false;
        ID3D12CommandList* lists[] = {list.Get()};
        gQueue->ExecuteCommandLists(1, lists);
        WaitQueueIdle();
        if (FAILED(g12->GetDeviceRemovedReason()))
            return false;
        allocator->Reset();
        list->Reset(allocator.Get(), nullptr);
    }

    uint8_t* pixels = nullptr;
    if (FAILED(readback->Map(0, nullptr, (void**)&pixels)))
        return false;
    float dark   = AverageBrightness(pixels, rowBytes, kTestOut / 8, kTestOut * 3 / 8);
    float bright = AverageBrightness(pixels, rowBytes, kTestOut * 5 / 8, kTestOut * 7 / 8);
    readback->Unmap(0, nullptr);
    LogV("[FSR4] test picture: %.3f (drawn as %.3f), %.3f (%.3f)", kDark, dark, kBright, bright);
    return dark > kDark * 0.7f && dark < kDark * 1.4f && bright > kBright * 0.7f && bright < kBright * 1.4f;
}

// ---------------------------------------------------------------- choosing
static void RefuseModel(int model, const char* reason)
{
    gRefusedModels |= 1 << model;
    Log("[FSR4] the %s model %s: using this card's own model (%s) for this session", ModelName(model), reason, ModelName(gOwnModel));
}

// Stops forcing the models the eyes draw with
static void RefuseForcedModels(const char* reason)
{
    for (Eye& eye : gEyes)
        if (eye.ctx && eye.forcedModel != MODEL_AUTOMATIC && !(gRefusedModels & (1 << eye.forcedModel)))
            RefuseModel(eye.forcedModel, reason);
}

// The model to force for these context flags, MODEL_AUTOMATIC = leave the choice to AMD. The card's own model needs no
// forcing, and nothing above it is tried.
static int ModelToForce(int flags)
{
    int wanted = (flags & FSR4F_MODEL_MASK) >> FSR4F_MODEL_SHIFT;
    bool lower = gOwnModel != MODEL_AUTOMATIC && wanted > gOwnModel;
    return lower && !(gRefusedModels & (1 << wanted)) ? wanted : MODEL_AUTOMATIC;
}

// The first time a session uses a model it has to get the test picture right
static bool ProveModel(uint64_t versionId, int model)
{
    if (gProvenModels & (1 << model))
        return true;
    ffxContext context = nullptr;
    UpscalerRequest request = {g12.Get(), kTestRender, kTestRender, kTestOut, kTestOut, kTestFlags};
    if (!CreateForcedUpscaler(request, versionId, model, &context))
    {
        RefuseModel(model, "could not be created");
        return false;
    }
    bool drawn = DrawsTestPicture(&context);
    WaitQueueIdle();
    SafeFfxDestroyContext(&context);
    if (!drawn)
    {
        RefuseModel(model, "does not draw on this card");
        return false;
    }
    gProvenModels |= 1 << model;
    return true;
}

// The models the player can choose from on this card, as bits (1 << Fsr4Model): AMD's own choice for it and every lower one it
// can run. Creates a small upscaler with each on a D3D12 device of its own, and draws nothing. 0 = no FSR4 on this card,
// -1 = could not find out.
FSR4_EXPORT int Fsr4FindModels(int vendorId, int deviceId, int* ownModel)
{
    std::lock_guard<std::recursive_mutex> lock(gRenderMutex);
    if (ownModel)
        *ownModel = MODEL_AUTOMATIC;
    if (!pfnCreateContext)
        return -1;

    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
        return -1;
    ComPtr<IDXGIAdapter> adapter;
    bool found = false;
    for (UINT index = 0; !found && factory->EnumAdapters(index, adapter.ReleaseAndGetAddressOf()) == S_OK; index++)
        found = SUCCEEDED(adapter->GetDesc(&gModelCard)) && gModelCard.VendorId == (UINT)vendorId && gModelCard.DeviceId == (UINT)deviceId;
    if (!found)
        return -1;

    ComPtr<ID3D12Device> device;
    if (FAILED(CreateD3D12DeviceWithAgility(adapter.Get(), device)))
        return -1;
    if (!QueryVersions(device.Get()) || gVersionIdFsr4 == 0)
        return 0;

    UpscalerRequest request = {device.Get(), kTestRender, kTestRender, kTestOut, kTestOut, kTestFlags};
    ffxContext context = nullptr;
    if (CreateUpscaler(request, gVersionIdFsr4, &context) != FFX_API_RETURN_OK)
        return 0;
    gOwnModel = RunningModel(context);
    KeepDriverDllLoaded();
    SafeFfxDestroyContext(&context);
    if (gOwnModel == MODEL_AUTOMATIC)
        return -1;
    if (gOwnModel == MODEL_FSR3)
    {
        gOwnModel = MODEL_AUTOMATIC;
        return 0;
    }

    int models = 1 << gOwnModel;
    for (int model = gOwnModel + 1; model <= MODEL_INT8_LITE; model++)
    {
        if (!CreateForcedUpscaler(request, gVersionIdFsr4, model, &context))
            continue;
        SafeFfxDestroyContext(&context);
        models |= 1 << model;
    }
    if (ownModel)
        *ownModel = gOwnModel;
    return models;
}
