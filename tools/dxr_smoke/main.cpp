// Isolated native Direct3D 12 / DXR smoke test for the NeoTS2 native DXR work (Milestone 1).
//
// What it proves, independent of NeoTS2 and SDL:
//   * a native D3D12 device on the high-performance adapter with the DXR interfaces,
//   * the runtime DXR tier (CheckFeatureSupport OPTIONS5),
//   * a minimal ray-tracing pipeline compiled to DXIL with lib_6_3,
//   * a triangle BLAS + TLAS, a shader table built with the documented alignment rules,
//   * DispatchRays to a UAV whose readback is verified against an analytic hit/miss expectation.
//
// Exit code 0 only when every check and every iteration passes.

#include <windows.h>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr UINT kDefaultSize = 128;
constexpr int kDefaultIterations = 5;
constexpr UINT kRecordAlignment = D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT;  // 32
constexpr UINT kTableAlignment = D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT;    // 64
// Shader table layout: ray generation record at 0, miss record at 64, hit group record at 128.
constexpr UINT kRayGenOffset = 0;
constexpr UINT kMissOffset = 64;
constexpr UINT kHitGroupOffset = 128;
constexpr UINT kTableBytes = 256;

constexpr uint8_t kHitR = 0, kHitG = 204, kHitB = 0, kHitA = 255;
constexpr uint8_t kMissR = 0, kMissG = 51, kMissB = 255, kMissA = 255;

// Triangle in world space on the plane z = 0; the host-side verifier uses the same numbers.
constexpr double kTriAx = -0.6, kTriAy = -0.6;
constexpr double kTriBx = 0.6, kTriBy = -0.6;
constexpr double kTriCx = 0.0, kTriCy = 0.6;

int g_failures = 0;
int g_warningsSeen = 0;
int g_errorsSeen = 0;

void fail(const char* what) {
    std::printf("[FAIL] %s\n", what);
    ++g_failures;
}

bool checkHr(HRESULT hr, const char* what) {
    if (SUCCEEDED(hr)) {
        return true;
    }
    std::printf("[FAIL] %s : HRESULT 0x%08lX\n", what, static_cast<unsigned long>(hr));
    ++g_failures;
    return false;
}

const char* tierName(D3D12_RAYTRACING_TIER tier) {
    switch (tier) {
    case D3D12_RAYTRACING_TIER_NOT_SUPPORTED: return "NOT_SUPPORTED (0)";
    case D3D12_RAYTRACING_TIER_1_0: return "TIER_1_0 (10)";
    case D3D12_RAYTRACING_TIER_1_1: return "TIER_1_1 (11)";
    default: return "NEWER_THAN_HEADER_ENUM";
    }
}

const char* removedReasonText(HRESULT reason) {
    switch (reason) {
    case S_OK: return "S_OK (no device removal)";
    case DXGI_ERROR_DEVICE_HUNG: return "DXGI_ERROR_DEVICE_HUNG";
    case DXGI_ERROR_DEVICE_REMOVED: return "DXGI_ERROR_DEVICE_REMOVED";
    case DXGI_ERROR_DEVICE_RESET: return "DXGI_ERROR_DEVICE_RESET";
    case DXGI_ERROR_DRIVER_INTERNAL_ERROR: return "DXGI_ERROR_DRIVER_INTERNAL_ERROR";
    case DXGI_ERROR_INVALID_CALL: return "DXGI_ERROR_INVALID_CALL";
    case E_OUTOFMEMORY: return "E_OUTOFMEMORY";
    default: return "OTHER";
    }
}

// Prints the device-removal reason and anything DRED recorded. Called on any failing HRESULT
// and after the run to record that the device is still healthy.
void reportDeviceRemoval(ID3D12Device* device, const char* context) {
    if (device == nullptr) {
        return;
    }
    const HRESULT reason = device->GetDeviceRemovedReason();
    std::printf("[device] %s: GetDeviceRemovedReason = 0x%08lX (%s)\n", context, static_cast<unsigned long>(reason),
                removedReasonText(reason));
    if (reason == S_OK) {
        return;
    }
    ComPtr<ID3D12DeviceRemovedExtendedData> dred;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dred)))) {
        D3D12_DRED_PAGE_FAULT_OUTPUT fault{};
        if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&fault))) {
            std::printf("[device] DRED page fault VA = 0x%llX\n", static_cast<unsigned long long>(fault.PageFaultVA));
        }
        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT crumbs{};
        if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput(&crumbs))) {
            int nodes = 0;
            const char* op = "none";
            for (const D3D12_AUTO_BREADCRUMB_NODE* node = crumbs.pHeadAutoBreadcrumbNode; node != nullptr; node = node->pNext) {
                if (node->pLastBreadcrumbValue != nullptr && node->pCommandHistory != nullptr) {
                    const UINT executed = *node->pLastBreadcrumbValue;
                    nodes += static_cast<int>(executed);
                    if (executed > 0) {
                        op = "see history";
                    }
                }
            }
            std::printf("[device] DRED auto-breadcrumb nodes = %d, completed operations = %d (%s)\n", nodes / (nodes == 0 ? 1 : 1),
                        nodes, op);
        }
    }
    ++g_failures;
}

// Drains the D3D12 info queue, printing each message with its severity and counting errors.
class InfoQueue {
public:
    void attach(ID3D12Device* device) {
        if (device != nullptr) {
            device->QueryInterface(IID_PPV_ARGS(&queue_));
        }
    }
    void drain(const char* phase) {
        if (!queue_) {
            return;
        }
        const UINT64 count = queue_->GetNumStoredMessages();
        for (UINT64 i = 0; i < count; ++i) {
            SIZE_T length = 0;
            if (FAILED(queue_->GetMessage(i, nullptr, &length)) || length == 0) {
                continue;
            }
            buffer_.resize(length);
            D3D12_MESSAGE* message = reinterpret_cast<D3D12_MESSAGE*>(buffer_.data());
            if (FAILED(queue_->GetMessage(i, message, &length))) {
                continue;
            }
            const bool isError = message->Severity == D3D12_MESSAGE_SEVERITY_ERROR ||
                                 message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION;
            if (isError) {
                ++g_errorsSeen;
            } else if (message->Severity == D3D12_MESSAGE_SEVERITY_WARNING) {
                ++g_warningsSeen;
            }
            std::printf("[info-queue] %s | severity=%d id=%d : %s\n", phase, static_cast<int>(message->Severity),
                        static_cast<int>(message->ID), message->pDescription);
        }
        queue_->ClearStoredMessages();
    }

private:
    ComPtr<ID3D12InfoQueue> queue_;
    std::vector<uint8_t> buffer_;
};

std::vector<uint8_t> readFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {};
    }
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void writeBmp24(const std::filesystem::path& path, UINT width, UINT height, const std::vector<uint8_t>& rgba) {
    const UINT rowBytes = ((width * 3 + 3) / 4) * 4;
    std::vector<uint8_t> pixels(rowBytes * height, 0);
    for (UINT y = 0; y < height; ++y) {
        const UINT dstRow = height - 1 - y;  // BMP rows run bottom-up
        for (UINT x = 0; x < width; ++x) {
            const size_t src = (static_cast<size_t>(y) * width + x) * 4;
            const size_t dst = static_cast<size_t>(dstRow) * rowBytes + x * 3;
            pixels[dst + 0] = rgba[src + 2];
            pixels[dst + 1] = rgba[src + 1];
            pixels[dst + 2] = rgba[src + 0];
        }
    }
    const uint32_t pixelBytes = static_cast<uint32_t>(pixels.size());
    uint8_t header[54] = {};
    header[0] = 'B';
    header[1] = 'M';
    const uint32_t fileSize = 54 + pixelBytes;
    std::memcpy(header + 2, &fileSize, 4);
    const uint32_t dataOffset = 54;
    std::memcpy(header + 10, &dataOffset, 4);
    const uint32_t infoSize = 40;
    std::memcpy(header + 14, &infoSize, 4);
    std::memcpy(header + 18, &width, 4);
    const int32_t signedHeight = static_cast<int32_t>(height);
    std::memcpy(header + 22, &signedHeight, 4);
    const uint16_t planes = 1, bpp = 24;
    std::memcpy(header + 26, &planes, 2);
    std::memcpy(header + 28, &bpp, 2);
    std::memcpy(header + 34, &pixelBytes, 4);
    std::ofstream out(path, std::ios::binary);
    if (!out) {
        fail("could not open BMP output path");
        return;
    }
    out.write(reinterpret_cast<const char*>(header), sizeof(header));
    out.write(reinterpret_cast<const char*>(pixels.data()), static_cast<std::streamsize>(pixels.size()));
}

bool insideTriangle(double x, double y) {
    const double d1 = (kTriBx - kTriAx) * (y - kTriAy) - (kTriBy - kTriAy) * (x - kTriAx);
    const double d2 = (kTriCx - kTriBx) * (y - kTriBy) - (kTriCy - kTriBy) * (x - kTriBx);
    const double d3 = (kTriAx - kTriCx) * (y - kTriCy) - (kTriAy - kTriCy) * (x - kTriCx);
    const bool hasNeg = (d1 < 0) || (d2 < 0) || (d3 < 0);
    const bool hasPos = (d1 > 0) || (d2 > 0) || (d3 > 0);
    return !(hasNeg && hasPos);
}

struct Options {
    UINT size = kDefaultSize;
    int iterations = kDefaultIterations;
    std::filesystem::path shader;
    std::filesystem::path output;
    bool gpuValidation = true;
};

struct Gpu {
    ComPtr<IDXGIFactory6> factory;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<ID3D12Device5> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList4> list;
    ComPtr<ID3D12Fence> fence;
    HANDLE fenceEvent = nullptr;
    UINT64 fenceValue = 0;
    ComPtr<ID3D12RootSignature> rootSignature;
    ComPtr<ID3D12StateObject> stateObject;
    ComPtr<ID3D12StateObjectProperties> stateProps;
    ComPtr<ID3D12DescriptorHeap> uavHeap;
    UINT uavDescriptorSize = 0;
    InfoQueue info;
    D3D12_RAYTRACING_TIER tier = D3D12_RAYTRACING_TIER_NOT_SUPPORTED;
    std::vector<uint8_t> dxil;
};

bool waitForGpu(Gpu& gpu) {
    ++gpu.fenceValue;
    if (!checkHr(gpu.queue->Signal(gpu.fence.Get(), gpu.fenceValue), "queue->Signal")) {
        return false;
    }
    if (gpu.fence->GetCompletedValue() < gpu.fenceValue) {
        if (!checkHr(gpu.fence->SetEventOnCompletion(gpu.fenceValue, gpu.fenceEvent), "fence->SetEventOnCompletion")) {
            return false;
        }
        if (WaitForSingleObject(gpu.fenceEvent, 20000) != WAIT_OBJECT_0) {
            fail("timed out waiting for the GPU fence");
            reportDeviceRemoval(gpu.device.Get(), "fence timeout");
            return false;
        }
    }
    return true;
}

bool initDevice(Gpu& gpu, const Options& options) {
    checkHr(CreateDXGIFactory2(0, IID_PPV_ARGS(&gpu.factory)), "CreateDXGIFactory2");

    // Debug layer before device creation, plus GPU-based validation where the runtime offers it.
    ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) {
        debug->EnableDebugLayer();
        std::printf("[debug] D3D12 debug layer enabled\n");
        if (options.gpuValidation) {
            ComPtr<ID3D12Debug1> debug1;
            if (SUCCEEDED(debug.As(&debug1))) {
                debug1->SetEnableGPUBasedValidation(TRUE);
                std::printf("[debug] GPU-based validation requested\n");
            } else {
                std::printf("[debug] ID3D12Debug1 not available; GPU-based validation not requested\n");
            }
        }
        ComPtr<ID3D12DeviceRemovedExtendedDataSettings> dredSettings;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dredSettings)))) {
            dredSettings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            dredSettings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            std::printf("[debug] DRED auto-breadcrumbs and page-fault reporting forced on\n");
        }
    } else {
        std::printf("[debug] D3D12 debug layer NOT available (Graphics Tools not installed?)\n");
    }

    std::printf("== DXGI adapters (high-performance order) ==\n");
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        if (gpu.factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)) ==
            DXGI_ERROR_NOT_FOUND) {
            break;
        }
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        std::printf("[%u] %ls | Vendor 0x%04X Device 0x%04X | dedicated VRAM %llu MB | flags 0x%X%hs\n", i, desc.Description,
                    desc.VendorId, desc.DeviceId, static_cast<unsigned long long>(desc.DedicatedVideoMemory) / (1024ull * 1024ull),
                    desc.Flags, (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ? " (SOFTWARE)" : "");
    }
    if (FAILED(gpu.factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&gpu.adapter)))) {
        fail("no high-performance adapter");
        return false;
    }
    if (!checkHr(D3D12CreateDevice(gpu.adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&gpu.device)),
                 "D3D12CreateDevice(FL 12_0, ID3D12Device5)")) {
        return false;
    }
    gpu.info.attach(gpu.device.Get());

    // Capabilities and required interfaces.
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5{};
    checkHr(gpu.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof(options5)),
            "CheckFeatureSupport(OPTIONS5)");
    gpu.tier = options5.RaytracingTier;
    std::printf("[device] D3D12_FEATURE_D3D12_OPTIONS5.RaytracingTier = %d (%s)\n", static_cast<int>(gpu.tier), tierName(gpu.tier));
    if (gpu.tier < D3D12_RAYTRACING_TIER_1_0) {
        fail("ray tracing tier below 1.0; cannot run the DXR smoke test");
        return false;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS featureOptions{};
    checkHr(gpu.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &featureOptions, sizeof(featureOptions)),
            "CheckFeatureSupport(OPTIONS)");
    std::printf("[device] ResourceBindingTier = %d\n", static_cast<int>(featureOptions.ResourceBindingTier));
    D3D12_FEATURE_DATA_SHADER_MODEL shaderModel{D3D_SHADER_MODEL_6_8};
    if (SUCCEEDED(gpu.device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &shaderModel, sizeof(shaderModel)))) {
        std::printf("[device] HighestShaderModel = %d.%d\n", static_cast<int>(shaderModel.HighestShaderModel) >> 4,
                    static_cast<int>(shaderModel.HighestShaderModel) & 0xF);
    }
    ComPtr<ID3D12Device> deviceBase;
    if (checkHr(gpu.device->QueryInterface(IID_PPV_ARGS(&deviceBase)), "QI ID3D12Device")) {
        std::printf("[device] ID3D12Device5: OK\n");
    }
    reportDeviceRemoval(deviceBase.Get(), "after device creation");

    // Queue, allocator, list, fence.
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (!checkHr(gpu.device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&gpu.queue)), "CreateCommandQueue")) {
        return false;
    }
    if (!checkHr(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&gpu.allocator)),
                 "CreateCommandAllocator")) {
        return false;
    }
    if (!checkHr(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, gpu.allocator.Get(), nullptr,
                                               IID_PPV_ARGS(&gpu.list)),
                 "CreateCommandList(ID3D12GraphicsCommandList4)")) {
        return false;
    }
    if (!checkHr(gpu.list->Close(), "list->Close (initial)")) {
        return false;
    }
    std::printf("[device] ID3D12GraphicsCommandList4: OK\n");
    if (!checkHr(gpu.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gpu.fence)), "CreateFence")) {
        return false;
    }
    gpu.fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (gpu.fenceEvent == nullptr) {
        fail("CreateEventW");
        return false;
    }
    gpu.uavDescriptorSize = gpu.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return true;
}

bool createPipeline(Gpu& gpu) {
    // Root signature: [0] descriptor table with one UAV (u0, space0); [1] root SRV (t0, space0) = TLAS.
    D3D12_DESCRIPTOR_RANGE uavRange{};
    uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uavRange.NumDescriptors = 1;
    uavRange.BaseShaderRegister = 0;
    uavRange.RegisterSpace = 0;
    uavRange.OffsetInDescriptorsFromTableStart = 0;

    D3D12_ROOT_PARAMETER params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable.NumDescriptorRanges = 1;
    params[0].DescriptorTable.pDescriptorRanges = &uavRange;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[1].Descriptor.ShaderRegister = 0;
    params[1].Descriptor.RegisterSpace = 0;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = 2;
    rsDesc.pParameters = params;
    rsDesc.NumStaticSamplers = 0;
    rsDesc.pStaticSamplers = nullptr;
    rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ComPtr<ID3DBlob> blob, errorBlob;
    HRESULT hr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errorBlob);
    if (FAILED(hr)) {
        if (errorBlob) {
            std::printf("[FAIL] D3D12SerializeRootSignature: %s\n", static_cast<const char*>(errorBlob->GetBufferPointer()));
        }
        checkHr(hr, "D3D12SerializeRootSignature");
        return false;
    }
    if (!checkHr(gpu.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                 IID_PPV_ARGS(&gpu.rootSignature)),
                 "CreateRootSignature")) {
        return false;
    }

    if (gpu.dxil.empty()) {
        fail("ray tracing shader library is empty");
        return false;
    }

    D3D12_EXPORT_DESC exports[3] = {};
    exports[0].Name = L"RayGen";
    exports[0].ExportToRename = nullptr;
    exports[0].Flags = D3D12_EXPORT_FLAG_NONE;
    exports[1].Name = L"Miss";
    exports[1].ExportToRename = nullptr;
    exports[1].Flags = D3D12_EXPORT_FLAG_NONE;
    exports[2].Name = L"ClosestHit";
    exports[2].ExportToRename = nullptr;
    exports[2].Flags = D3D12_EXPORT_FLAG_NONE;

    D3D12_DXIL_LIBRARY_DESC library{};
    library.DXILLibrary.pShaderBytecode = gpu.dxil.data();
    library.DXILLibrary.BytecodeLength = gpu.dxil.size();
    library.NumExports = 3;
    library.pExports = exports;

    D3D12_HIT_GROUP_DESC hitGroup{};
    hitGroup.HitGroupExport = L"HitGroup";
    hitGroup.Type = D3D12_HIT_GROUP_TYPE_TRIANGLES;
    hitGroup.AnyHitShaderImport = nullptr;
    hitGroup.ClosestHitShaderImport = L"ClosestHit";
    hitGroup.IntersectionShaderImport = nullptr;

    // Payload is a float4 (16 bytes); barycentrics are requested as attributes (8 bytes).
    D3D12_RAYTRACING_SHADER_CONFIG shaderConfig{};
    shaderConfig.MaxPayloadSizeInBytes = sizeof(float) * 4;
    shaderConfig.MaxAttributeSizeInBytes = sizeof(float) * 2;

    D3D12_RAYTRACING_PIPELINE_CONFIG pipelineConfig{};
    pipelineConfig.MaxTraceRecursionDepth = 1;

    D3D12_GLOBAL_ROOT_SIGNATURE globalRootSignature{};
    globalRootSignature.pGlobalRootSignature = gpu.rootSignature.Get();

    D3D12_STATE_SUBOBJECT subobjects[5] = {};
    subobjects[0].Type = D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY;
    subobjects[0].pDesc = &library;
    subobjects[1].Type = D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP;
    subobjects[1].pDesc = &hitGroup;
    subobjects[2].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG;
    subobjects[2].pDesc = &shaderConfig;
    subobjects[3].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG;
    subobjects[3].pDesc = &pipelineConfig;
    subobjects[4].Type = D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE;
    subobjects[4].pDesc = &globalRootSignature;

    D3D12_STATE_OBJECT_DESC stateDesc{};
    stateDesc.Type = D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE;
    stateDesc.NumSubobjects = 5;
    stateDesc.pSubobjects = subobjects;
    if (!checkHr(gpu.device->CreateStateObject(&stateDesc, IID_PPV_ARGS(&gpu.stateObject)), "CreateStateObject(RT PSO)")) {
        return false;
    }
    if (!checkHr(gpu.stateObject.As(&gpu.stateProps), "QI ID3D12StateObjectProperties")) {
        return false;
    }
    for (const wchar_t* name : {L"RayGen", L"Miss", L"HitGroup"}) {
        if (gpu.stateProps->GetShaderIdentifier(name) == nullptr) {
            std::printf("[FAIL] GetShaderIdentifier(%ls) returned null\n", name);
            ++g_failures;
            return false;
        }
    }

    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heapDesc.NumDescriptors = 1;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (!checkHr(gpu.device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&gpu.uavHeap)), "CreateDescriptorHeap(UAV)")) {
        return false;
    }
    std::printf("[pipeline] ray-tracing state object created: raygen + miss + closest-hit (triangles)\n");
    return true;
}

bool createCommittedBuffer(ID3D12Device* device, D3D12_HEAP_TYPE heapType, UINT64 size, D3D12_RESOURCE_STATES state,
                           D3D12_RESOURCE_FLAGS flags, ComPtr<ID3D12Resource>& out, const char* what) {
    D3D12_HEAP_PROPERTIES props{};
    props.Type = heapType;
    props.CreationNodeMask = 1;
    props.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Alignment = 0;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc = {1, 0};
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    return checkHr(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&out)), what);
}

void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    list->ResourceBarrier(1, &barrier);
}

void uavBarrier(ID3D12GraphicsCommandList* list, ID3D12Resource* resource) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.UAV.pResource = resource;
    list->ResourceBarrier(1, &barrier);
}

// Uploads `data` into a default-heap buffer whose final state is `finalState`.
bool uploadBuffer(Gpu& gpu, const void* data, size_t bytes, D3D12_RESOURCE_STATES finalState, ComPtr<ID3D12Resource>& out,
                  const char* what) {
    if (!createCommittedBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COMMON,
                               D3D12_RESOURCE_FLAG_NONE, out, what)) {
        return false;
    }
    ComPtr<ID3D12Resource> staging;
    if (!createCommittedBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ,
                               D3D12_RESOURCE_FLAG_NONE, staging, "staging buffer")) {
        return false;
    }
    void* mapped = nullptr;
    D3D12_RANGE readRange{0, 0};
    if (!checkHr(staging->Map(0, &readRange, &mapped), "staging->Map")) {
        return false;
    }
    std::memcpy(mapped, data, bytes);
    staging->Unmap(0, nullptr);

    if (!checkHr(gpu.allocator->Reset(), "allocator->Reset (upload)")) {
        return false;
    }
    if (!checkHr(gpu.list->Reset(gpu.allocator.Get(), nullptr), "list->Reset (upload)")) {
        return false;
    }
    transition(gpu.list.Get(), out.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    gpu.list->CopyBufferRegion(out.Get(), 0, staging.Get(), 0, bytes);
    transition(gpu.list.Get(), out.Get(), D3D12_RESOURCE_STATE_COPY_DEST, finalState);
    if (!checkHr(gpu.list->Close(), "list->Close (upload)")) {
        return false;
    }
    ID3D12CommandList* lists[] = {gpu.list.Get()};
    gpu.queue->ExecuteCommandLists(1, lists);
    return waitForGpu(gpu);
}

struct IterationResult {
    bool verified = false;
    uint64_t hitPixels = 0;
    uint64_t missPixels = 0;
    uint64_t mismatches = 0;
    double milliseconds = 0.0;
};

bool runIteration(Gpu& gpu, UINT size, int iteration, IterationResult& out, bool writeOutput, const std::filesystem::path& outputPath) {
    const auto started = std::chrono::steady_clock::now();
    const HRESULT devOk = gpu.device->GetDeviceRemovedReason();
    if (devOk != S_OK) {
        reportDeviceRemoval(gpu.device.Get(), "at start of iteration");
        return false;
    }

    // --- Geometry: one triangle, with a real index buffer. ---
    const float vertices[9] = {
        static_cast<float>(kTriAx), static_cast<float>(kTriAy), 0.0f,
        static_cast<float>(kTriBx), static_cast<float>(kTriBy), 0.0f,
        static_cast<float>(kTriCx), static_cast<float>(kTriCy), 0.0f,
    };
    const uint32_t indices[3] = {0, 1, 2};
    ComPtr<ID3D12Resource> vertexBuffer, indexBuffer;
    if (!uploadBuffer(gpu, vertices, sizeof(vertices), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, vertexBuffer, "vertex buffer") ||
        !uploadBuffer(gpu, indices, sizeof(indices), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, indexBuffer, "index buffer")) {
        return false;
    }

    // --- BLAS size requirements. ---
    D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
    geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
    geometry.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
    geometry.Triangles.Transform3x4 = 0;
    geometry.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
    geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
    geometry.Triangles.IndexCount = 3;
    geometry.Triangles.VertexCount = 3;
    geometry.Triangles.IndexBuffer = indexBuffer->GetGPUVirtualAddress();
    geometry.Triangles.VertexBuffer.StartAddress = vertexBuffer->GetGPUVirtualAddress();
    geometry.Triangles.VertexBuffer.StrideInBytes = sizeof(float) * 3;

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS blasInputs{};
    blasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    blasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
    blasInputs.NumDescs = 1;
    blasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    blasInputs.pGeometryDescs = &geometry;
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO blasInfo{};
    gpu.device->GetRaytracingAccelerationStructurePrebuildInfo(&blasInputs, &blasInfo);
    if (blasInfo.ResultDataMaxSizeInBytes == 0 || blasInfo.ScratchDataSizeInBytes == 0) {
        fail("BLAS prebuild info is zero");
        return false;
    }

    // --- TLAS instance description. ---
    D3D12_RAYTRACING_INSTANCE_DESC instance{};
    instance.Transform[0][0] = 1.0f;
    instance.Transform[1][1] = 1.0f;
    instance.Transform[2][2] = 1.0f;
    instance.InstanceID = 0;
    instance.InstanceMask = 0xFF;
    instance.InstanceContributionToHitGroupIndex = 0;
    instance.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;  // wind either way
    // AccelerationStructure filled in after the BLAS is built (its GPU VA is already known).
    ComPtr<ID3D12Resource> blas;
    // This machine's OS D3D12 runtime (10.0.19041.x) predates D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE:
    // AS buffers are ALLOW_UNORDERED_ACCESS buffers, the result created directly in the AS state.
    if (!createCommittedBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_DEFAULT, blasInfo.ResultDataMaxSizeInBytes,
                               D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, blas,
                               "BLAS result")) {
        return false;
    }
    ComPtr<ID3D12Resource> blasScratch;
    if (!createCommittedBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_DEFAULT, blasInfo.ScratchDataSizeInBytes, D3D12_RESOURCE_STATE_COMMON,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, blasScratch, "BLAS scratch")) {
        return false;
    }
    instance.AccelerationStructure = blas->GetGPUVirtualAddress();
    ComPtr<ID3D12Resource> instanceBuffer;
    if (!uploadBuffer(gpu, &instance, sizeof(instance), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, instanceBuffer, "instance buffer")) {
        return false;
    }

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tlasInputs{};
    tlasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    tlasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
    tlasInputs.NumDescs = 1;
    tlasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    tlasInputs.InstanceDescs = instanceBuffer->GetGPUVirtualAddress();
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO tlasInfo{};
    gpu.device->GetRaytracingAccelerationStructurePrebuildInfo(&tlasInputs, &tlasInfo);
    if (tlasInfo.ResultDataMaxSizeInBytes == 0 || tlasInfo.ScratchDataSizeInBytes == 0) {
        fail("TLAS prebuild info is zero");
        return false;
    }
    ComPtr<ID3D12Resource> tlas, tlasScratch;
    if (!createCommittedBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_DEFAULT, tlasInfo.ResultDataMaxSizeInBytes,
                               D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, tlas,
                               "TLAS result") ||
        !createCommittedBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_DEFAULT, tlasInfo.ScratchDataSizeInBytes, D3D12_RESOURCE_STATE_COMMON,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, tlasScratch, "TLAS scratch")) {
        return false;
    }

    // --- Shader table: 64-byte aligned base, 32-byte records. ---
    ComPtr<ID3D12Resource> shaderTable;
    if (!createCommittedBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_UPLOAD, kTableBytes, D3D12_RESOURCE_STATE_GENERIC_READ,
                               D3D12_RESOURCE_FLAG_NONE, shaderTable, "shader table")) {
        return false;
    }
    void* tableMapped = nullptr;
    D3D12_RANGE tableRead{0, 0};
    if (!checkHr(shaderTable->Map(0, &tableRead, &tableMapped), "shaderTable->Map")) {
        return false;
    }
    std::memset(tableMapped, 0, kTableBytes);
    auto putRecord = [&](UINT offset, const wchar_t* exportName) {
        const void* id = gpu.stateProps->GetShaderIdentifier(exportName);
        if (id == nullptr || (offset % kRecordAlignment) != 0) {
            fail("shader table record alignment or identifier");
            return;
        }
        std::memcpy(static_cast<uint8_t*>(tableMapped) + offset, id, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
    };
    putRecord(kRayGenOffset, L"RayGen");
    putRecord(kMissOffset, L"Miss");
    putRecord(kHitGroupOffset, L"HitGroup");
    shaderTable->Unmap(0, nullptr);
    const D3D12_GPU_VIRTUAL_ADDRESS tableVa = shaderTable->GetGPUVirtualAddress();
    if ((tableVa % kTableAlignment) != 0 || (kMissOffset % kRecordAlignment) != 0 || (kHitGroupOffset % kRecordAlignment) != 0) {
        fail("shader table base address alignment");
        return false;
    }

    // --- Output UAV texture and readback buffer. ---
    D3D12_HEAP_PROPERTIES defaultHeap{};
    defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC texDesc{};
    texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texDesc.Alignment = 0;
    texDesc.Width = size;
    texDesc.Height = size;
    texDesc.DepthOrArraySize = 1;
    texDesc.MipLevels = 1;
    texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texDesc.SampleDesc = {1, 0};
    texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    texDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> outputTexture;
    if (!checkHr(gpu.device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                     IID_PPV_ARGS(&outputTexture)),
                 "CreateCommittedResource(output UAV)")) {
        return false;
    }
    D3D12_RESOURCE_DESC readbackDesc = texDesc;
    readbackDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 totalBytes = 0;
    gpu.device->GetCopyableFootprints(&readbackDesc, 0, 1, 0, &footprint, nullptr, nullptr, &totalBytes);
    D3D12_HEAP_PROPERTIES readbackHeap{};
    readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rbDesc{};
    rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rbDesc.Width = totalBytes;
    rbDesc.Height = 1;
    rbDesc.DepthOrArraySize = 1;
    rbDesc.MipLevels = 1;
    rbDesc.Format = DXGI_FORMAT_UNKNOWN;
    rbDesc.SampleDesc = {1, 0};
    rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> readback;
    if (!checkHr(gpu.device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                     IID_PPV_ARGS(&readback)),
                 "CreateCommittedResource(readback)")) {
        return false;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
    uavDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    gpu.device->CreateUnorderedAccessView(outputTexture.Get(), nullptr, &uavDesc, gpu.uavHeap->GetCPUDescriptorHandleForHeapStart());

    // --- Record the frame. ---
    if (!checkHr(gpu.allocator->Reset(), "allocator->Reset")) {
        return false;
    }
    if (!checkHr(gpu.list->Reset(gpu.allocator.Get(), nullptr), "list->Reset")) {
        return false;
    }
    ID3D12GraphicsCommandList4* list = gpu.list.Get();

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC blasBuild{};
    blasBuild.DestAccelerationStructureData = blas->GetGPUVirtualAddress();
    blasBuild.Inputs = blasInputs;
    blasBuild.SourceAccelerationStructureData = 0;
    blasBuild.ScratchAccelerationStructureData = blasScratch->GetGPUVirtualAddress();
    list->BuildRaytracingAccelerationStructure(&blasBuild, 0, nullptr);
    uavBarrier(list, blas.Get());

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC tlasBuild{};
    tlasBuild.DestAccelerationStructureData = tlas->GetGPUVirtualAddress();
    tlasBuild.Inputs = tlasInputs;
    tlasBuild.SourceAccelerationStructureData = 0;
    tlasBuild.ScratchAccelerationStructureData = tlasScratch->GetGPUVirtualAddress();
    list->BuildRaytracingAccelerationStructure(&tlasBuild, 0, nullptr);
    uavBarrier(list, tlas.Get());

    transition(list, outputTexture.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    ID3D12DescriptorHeap* heaps[] = {gpu.uavHeap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(gpu.rootSignature.Get());
    list->SetComputeRootDescriptorTable(0, gpu.uavHeap->GetGPUDescriptorHandleForHeapStart());
    list->SetComputeRootShaderResourceView(1, tlas->GetGPUVirtualAddress());
    list->SetPipelineState1(gpu.stateObject.Get());

    D3D12_DISPATCH_RAYS_DESC rays{};
    rays.RayGenerationShaderRecord.StartAddress = tableVa + kRayGenOffset;
    rays.RayGenerationShaderRecord.SizeInBytes = D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES;
    rays.MissShaderTable.StartAddress = tableVa + kMissOffset;
    rays.MissShaderTable.SizeInBytes = D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES;
    rays.MissShaderTable.StrideInBytes = D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES;
    rays.HitGroupTable.StartAddress = tableVa + kHitGroupOffset;
    rays.HitGroupTable.SizeInBytes = D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES;
    rays.HitGroupTable.StrideInBytes = D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES;
    rays.Width = size;
    rays.Height = size;
    rays.Depth = 1;
    list->DispatchRays(&rays);

    transition(list, outputTexture.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = outputTexture.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = readback.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = footprint;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

    if (!checkHr(list->Close(), "list->Close")) {
        return false;
    }
    ID3D12CommandList* lists[] = {gpu.list.Get()};
    gpu.queue->ExecuteCommandLists(1, lists);
    if (!waitForGpu(gpu)) {
        return false;
    }
    if (gpu.device->GetDeviceRemovedReason() != S_OK) {
        reportDeviceRemoval(gpu.device.Get(), "after GPU execution");
        return false;
    }

    // --- Readback and verification against the analytic expectation. ---
    uint8_t* data = nullptr;
    D3D12_RANGE readRange{0, static_cast<SIZE_T>(totalBytes)};
    if (!checkHr(readback->Map(0, &readRange, reinterpret_cast<void**>(&data)), "readback->Map")) {
        return false;
    }
    std::vector<uint8_t> pixels(static_cast<size_t>(size) * size * 4, 0);
    for (UINT y = 0; y < size; ++y) {
        std::memcpy(pixels.data() + static_cast<size_t>(y) * size * 4, data + static_cast<size_t>(y) * footprint.Footprint.RowPitch,
                    static_cast<size_t>(size) * 4);
    }
    D3D12_RANGE written{0, 0};
    readback->Unmap(0, &written);

    uint64_t hits = 0, misses = 0, mismatches = 0;
    for (UINT y = 0; y < size; ++y) {
        for (UINT x = 0; x < size; ++x) {
            const double u = (static_cast<double>(x) + 0.5) / static_cast<double>(size) * 2.0 - 1.0;
            const double v = (static_cast<double>(y) + 0.5) / static_cast<double>(size) * 2.0 - 1.0;
            const bool expectHit = insideTriangle(u, v);
            const uint8_t* p = &pixels[(static_cast<size_t>(y) * size + x) * 4];
            if (expectHit) {
                ++hits;
                if (!(p[0] == kHitR && p[1] == kHitG && p[2] == kHitB && p[3] == kHitA)) {
                    if (mismatches < 8) {
                        std::printf("[verify] hit pixel (%u,%u) wrong: got (%u,%u,%u,%u)\n", x, y, p[0], p[1], p[2], p[3]);
                    }
                    ++mismatches;
                }
            } else {
                ++misses;
                if (!(p[0] == kMissR && p[1] == kMissG && p[2] == kMissB && p[3] == kMissA)) {
                    if (mismatches < 8) {
                        std::printf("[verify] miss pixel (%u,%u) wrong: got (%u,%u,%u,%u)\n", x, y, p[0], p[1], p[2], p[3]);
                    }
                    ++mismatches;
                }
            }
        }
    }
    const uint8_t center[4] = {pixels[((static_cast<size_t>(size) / 2) * size + size / 2) * 4 + 0],
                               pixels[((static_cast<size_t>(size) / 2) * size + size / 2) * 4 + 1],
                               pixels[((static_cast<size_t>(size) / 2) * size + size / 2) * 4 + 2],
                               pixels[((static_cast<size_t>(size) / 2) * size + size / 2) * 4 + 3]};
    std::printf("[iter %d] %ux%u  BLAS %llu B (scratch %llu B)  TLAS %llu B (scratch %llu B)  hit=%llu miss=%llu mismatches=%llu "
                "center=(%u,%u,%u,%u)\n",
                iteration, size, size, static_cast<unsigned long long>(blasInfo.ResultDataMaxSizeInBytes),
                static_cast<unsigned long long>(blasInfo.ScratchDataSizeInBytes),
                static_cast<unsigned long long>(tlasInfo.ResultDataMaxSizeInBytes),
                static_cast<unsigned long long>(tlasInfo.ScratchDataSizeInBytes),
                static_cast<unsigned long long>(hits), static_cast<unsigned long long>(misses),
                static_cast<unsigned long long>(mismatches), center[0], center[1], center[2], center[3]);

    out.hitPixels = hits;
    out.missPixels = misses;
    out.mismatches = mismatches;
    out.verified = (mismatches == 0 && hits > 0 && misses > 0);
    if (!out.verified) {
        fail("readback did not match the analytic hit/miss expectation");
    }
    if (iteration == 1 && writeOutput) {
        writeBmp24(outputPath, size, size, pixels);
        if (std::filesystem::exists(outputPath)) {
            std::printf("[output] wrote %s\n", outputPath.string().c_str());
        }
    }
    out.milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    return true;
}

Options parseOptions(int argc, wchar_t** argv) {
    Options options;
    options.shader = std::filesystem::path(argv[0]).parent_path() / "raytracing.dxil";
    options.output = std::filesystem::path(argv[0]).parent_path() / "raytrace_output.bmp";
    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if (arg == L"--shader" && i + 1 < argc) {
            options.shader = argv[++i];
        } else if (arg == L"--out" && i + 1 < argc) {
            options.output = argv[++i];
        } else if (arg == L"--size" && i + 1 < argc) {
            options.size = static_cast<UINT>(std::wcstoul(argv[++i], nullptr, 10));
        } else if (arg == L"--iterations" && i + 1 < argc) {
            options.iterations = static_cast<int>(std::wcstol(argv[++i], nullptr, 10));
        } else if (arg == L"--no-gpu-validation") {
            options.gpuValidation = false;
        }
    }
    if (options.size < 8 || options.size > 4096) {
        options.size = kDefaultSize;
    }
    if (options.iterations < 1) {
        options.iterations = 1;
    }
    return options;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    const Options options = parseOptions(argc, argv);
    std::printf("== NeoTS2 native DXR smoke test (isolated) ==\n");
    std::printf("shader library: %s\n", options.shader.string().c_str());
    std::printf("dispatch: %ux%u, iterations: %d\n", options.size, options.size, options.iterations);

    Gpu gpu;
    if (!initDevice(gpu, options)) {
        return 1;
    }
    gpu.dxil = readFile(options.shader);
    if (gpu.dxil.empty()) {
        std::printf("[FAIL] could not read %s\n", options.shader.string().c_str());
        return 1;
    }
    std::printf("[shader] read %zu bytes of DXIL (lib_6_3)\n", gpu.dxil.size());
    if (!createPipeline(gpu)) {
        return 1;
    }
    gpu.info.drain("after init");

    int verifiedIterations = 0;
    for (int i = 1; i <= options.iterations; ++i) {
        IterationResult result;
        if (!runIteration(gpu, options.size, i, result, i == 1, options.output)) {
            gpu.info.drain("iteration failed");
            break;
        }
        if (result.verified) {
            ++verifiedIterations;
        }
        std::printf("[iter %d] verified=%s in %.2f ms (CPU wall, includes fence wait)\n", i, result.verified ? "yes" : "no",
                    result.milliseconds);
        gpu.info.drain("after iteration");
    }

    ComPtr<ID3D12Device> deviceBase;
    gpu.device.As(&deviceBase);
    reportDeviceRemoval(deviceBase.Get(), "end of run");

    // Release in reverse order of creation; the GPU is idle (every waitForGpu returned).
    gpu.stateProps.Reset();
    gpu.stateObject.Reset();
    gpu.rootSignature.Reset();
    gpu.uavHeap.Reset();
    if (gpu.fenceEvent != nullptr) {
        CloseHandle(gpu.fenceEvent);
        gpu.fenceEvent = nullptr;
    }
    gpu.fence.Reset();
    gpu.list.Reset();
    gpu.allocator.Reset();
    gpu.queue.Reset();
    gpu.device.Reset();
    gpu.adapter.Reset();
    gpu.factory.Reset();
    gpu.info.drain("after release");

    std::printf("\n== summary ==\n");
    std::printf("iterations verified: %d / %d\n", verifiedIterations, options.iterations);
    std::printf("info-queue warnings: %d, errors: %d\n", g_warningsSeen, g_errorsSeen);
    const bool pass = g_failures == 0 && g_errorsSeen == 0 && verifiedIterations == options.iterations;
    std::printf("RESULT: %s\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}
