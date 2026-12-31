// Milestone 4: static BLAS/TLAS + diagnostic ray queries over real NeoTS2 MeshPack geometry.
//
// Reads the .ts2m3 dump written by tools/mesh_ingest (fridgeCheap: 6 primitives, 1464 vertices,
// 2892 indices). Builds one BLAS per mesh identity (all primitives as geometry descs), caches it by
// the FNV-1a content hash, builds a TLAS with two instances (identity + rotated/translated), and
// traces one primary camera ray per pixel with lib_6_3 closest-hit/miss shaders. Every pixel's
// GPU record (t, geometric normal, geometry index, primitive index, instance index, hit flag) is
// compared against a CPU double-precision Möller–Trumbore reference over the same data.
//
// Phases: A camera 1 (2 instances) / B camera 2 (same TLAS, TLAS unchanged) / C instance 1 moved
// (TLAS rebuilt, BLAS cache hit) / D mesh replaced (new hash -> new BLAS, mixed identities, old
// BLAS retired after the fence).

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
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

constexpr int kW = 256, kH = 256;
constexpr double kTMin = 0.001, kTMax = 1000.0;
constexpr int kInstanceCount = 2;
constexpr std::uint64_t kExpectedHash = 0x5D953A723B4ADD0Dull;  // fridgeCheap @ 1b67a931 (mesh_ingest)

std::filesystem::path g_exeDir;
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
            if (message->Severity == D3D12_MESSAGE_SEVERITY_ERROR || message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION) {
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

std::uint64_t fnv1a(std::uint64_t hash, const void* data, std::size_t bytes) {
    const auto* p = static_cast<const std::uint8_t*>(data);
    for (std::size_t i = 0; i < bytes; ++i) {
        hash ^= p[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

struct Prim {
    std::uint32_t firstVertex = 0, vertices = 0, firstIndex = 0, count = 0;
    std::int32_t material = -1;
    float low[3] = {0, 0, 0}, high[3] = {0, 0, 0};
    std::uint32_t flags = 0;
};

struct Dump {
    std::uint32_t vertexFloats = 0, vertexCount = 0, indexCount = 0, primCount = 0, width = 0, height = 0;
    float vp[16] = {};
    float low[3] = {}, high[3] = {}, eye[3] = {}, target[3] = {};
    std::vector<Prim> prims;
    std::vector<float> vertices;
    std::vector<std::uint32_t> indices;
};

bool loadDump(const std::filesystem::path& path, Dump& d) {
    const std::vector<uint8_t> bytes = readFile(path);
    if (bytes.size() < 64) {
        fail("dump file missing or too small");
        return false;
    }
    std::size_t off = 0;
    auto take = [&](void* dst, std::size_t n) {
        std::memcpy(dst, bytes.data() + off, n);
        off += n;
    };
    char magic[4];
    take(magic, 4);
    std::uint32_t version = 0;
    take(&version, 4);
    if (std::memcmp(magic, "NTS2", 4) != 0 || version < 3 || version > 4) {
        fail("dump magic/version mismatch");
        return false;
    }
    take(&d.vertexFloats, 4);
    take(&d.vertexCount, 4);
    take(&d.indexCount, 4);
    take(&d.primCount, 4);
    take(&d.width, 4);
    take(&d.height, 4);
    take(d.vp, 64);
    take(d.low, 12);
    take(d.high, 12);
    take(d.eye, 12);
    take(d.target, 12);
    if (d.vertexFloats != 17) {
        fail("unexpected vertex floats (expected 17)");
        return false;
    }
    d.prims.resize(d.primCount);
    take(d.prims.data(), d.prims.size() * sizeof(Prim));
    d.vertices.resize(static_cast<std::size_t>(d.vertexCount) * d.vertexFloats);
    take(d.vertices.data(), d.vertices.size() * sizeof(float));
    d.indices.resize(d.indexCount);
    take(d.indices.data(), d.indices.size() * sizeof(std::uint32_t));
    return true;
}

// ---------- double-precision reference math ----------

struct V3 {
    double x = 0, y = 0, z = 0;
};
V3 operator-(const V3& a, const V3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator+(const V3& a, const V3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator*(const V3& a, double s) { return {a.x * s, a.y * s, a.z * s}; }
double dot(const V3& a, const V3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 cross(const V3& a, const V3& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
V3 normalize(const V3& a) {
    const double l = std::sqrt(dot(a, a));
    return l > 0 ? V3{a.x / l, a.y / l, a.z / l} : V3{};
}

struct CameraSpec {
    const char* label;
    float eye[3], target[3];
};

struct CameraParams {
    double eye[3], rightScaled[3], upScaled[3], forward[3];
    float gpu[16];  // eye, rightScaled, upScaled, forward as float4 rows
};

CameraParams makeCamera(const CameraSpec& c, float fovY, float aspect) {
    CameraParams p{};
    const V3 eye{c.eye[0], c.eye[1], c.eye[2]};
    const V3 target{c.target[0], c.target[1], c.target[2]};
    const V3 f = normalize(target - eye);
    const V3 s = normalize(cross(f, V3{0, 0, 1}));
    const V3 u = cross(s, f);
    const double tanY = std::tan(fovY * 0.5), tanX = tanY * aspect;
    const V3 rs = s * tanX, us = u * tanY;
    p.eye[0] = eye.x; p.eye[1] = eye.y; p.eye[2] = eye.z;
    p.rightScaled[0] = rs.x; p.rightScaled[1] = rs.y; p.rightScaled[2] = rs.z;
    p.upScaled[0] = us.x; p.upScaled[1] = us.y; p.upScaled[2] = us.z;
    p.forward[0] = f.x; p.forward[1] = f.y; p.forward[2] = f.z;
    const double* src[4] = {p.eye, p.rightScaled, p.upScaled, p.forward};
    for (int r = 0; r < 4; ++r) {
        p.gpu[r * 4 + 0] = static_cast<float>(src[r][0]);
        p.gpu[r * 4 + 1] = static_cast<float>(src[r][1]);
        p.gpu[r * 4 + 2] = static_cast<float>(src[r][2]);
        p.gpu[r * 4 + 3] = 0.0f;
    }
    return p;
}

struct PhaseSetup {
    const char* label;
    CameraSpec camera;
    int variant[kInstanceCount];       // which mesh variant (0 original, 1 z+0.25) per instance
    float rows[kInstanceCount][3][4];  // affine rows: world = (r0.p, r1.p, r2.p)
    int blasSlot[kInstanceCount];      // which cached BLAS each instance uses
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
    ComPtr<ID3D12Resource> vertexBuffer, indexBuffer, geomsBuffer, instDescBuffer, instRowsBuffer, shaderTable;
    std::uint64_t vertexBytes = 0, indexBytes = 0, geomsBytes = 0, instBytes = 0;
    std::uint64_t nonAsPeakBytes = 0;
    std::uint64_t tlasBytes = 0, tlasScratchBytes = 0, asScratchPeak = 0;
    ComPtr<ID3D12Resource> tlas;
    InfoQueue info;
    std::uint32_t vertexCount = 0, indexCount = 0, primCount = 0;
    std::vector<float> verticesAll;
    std::vector<std::uint32_t> indicesAll;
    std::vector<Prim> prims;
};

struct MeshBlas {
    std::uint64_t hash = 0;
    int variant = 0;
    std::uint64_t bytes = 0, scratchBytes = 0;
    std::vector<ComPtr<ID3D12Resource>> primBlas;  // one BLAS per MeshPack primitive (lib_6_3 has no GeometryIndex)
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
            fail("timed out waiting for GPU fence");
            return false;
        }
    }
    if (gpu.device->GetDeviceRemovedReason() != S_OK) {
        fail("device removed");
        return false;
    }
    return true;
}

void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = resource;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    list->ResourceBarrier(1, &b);
}

void uavBarrier(ID3D12GraphicsCommandList* list, ID3D12Resource* resource) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = resource;
    list->ResourceBarrier(1, &b);
}

bool makeBuffer(ID3D12Device* device, D3D12_HEAP_TYPE heap, std::uint64_t bytes, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags,
                ComPtr<ID3D12Resource>& out, const char* what) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = (bytes + 15) & ~std::uint64_t(15);
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc = {1, 0};
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    return checkHr(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&out)), what);
}

bool uploadBuffer(Gpu& gpu, const void* data, std::size_t bytes, ComPtr<ID3D12Resource>& out, const char* what) {
    if (!makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_NONE, out, what)) {
        return false;
    }
    ComPtr<ID3D12Resource> staging;
    if (!makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE, staging,
                    "staging")) {
        return false;
    }
    void* mapped = nullptr;
    D3D12_RANGE noRead{0, 0};
    if (!checkHr(staging->Map(0, &noRead, &mapped), "staging->Map")) {
        return false;
    }
    std::memcpy(mapped, data, bytes);
    staging->Unmap(0, nullptr);
    if (!checkHr(gpu.allocator->Reset(), "allocator->Reset(upload)") || !checkHr(gpu.list->Reset(gpu.allocator.Get(), nullptr), "list->Reset(upload)")) {
        return false;
    }
    transition(gpu.list.Get(), out.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    gpu.list->CopyBufferRegion(out.Get(), 0, staging.Get(), 0, bytes);
    transition(gpu.list.Get(), out.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (!checkHr(gpu.list->Close(), "list->Close(upload)")) {
        return false;
    }
    ID3D12CommandList* lists[] = {gpu.list.Get()};
    gpu.queue->ExecuteCommandLists(1, lists);
    return waitForGpu(gpu);
}

bool initGpu(Gpu& gpu, const Dump& d) {
    ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) {
        debug->EnableDebugLayer();
        std::printf("[debug] D3D12 debug layer enabled\n");
        ComPtr<ID3D12Debug1> debug1;
        if (SUCCEEDED(debug.As(&debug1))) {
            debug1->SetEnableGPUBasedValidation(TRUE);
            std::printf("[debug] GPU-based validation requested\n");
        }
        ComPtr<ID3D12DeviceRemovedExtendedDataSettings> dredSettings;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dredSettings)))) {
            dredSettings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            dredSettings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        }
    }
    checkHr(CreateDXGIFactory2(0, IID_PPV_ARGS(&gpu.factory)), "CreateDXGIFactory2");
    if (!checkHr(gpu.factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&gpu.adapter)),
                 "EnumAdapterByGpuPreference") ||
        !checkHr(D3D12CreateDevice(gpu.adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&gpu.device)), "D3D12CreateDevice")) {
        return false;
    }
    DXGI_ADAPTER_DESC1 ad{};
    gpu.adapter->GetDesc1(&ad);
    std::printf("[adapter] %ls | Vendor 0x%04X Device 0x%04X | VRAM %llu MB\n", ad.Description, ad.VendorId, ad.DeviceId,
                static_cast<unsigned long long>(ad.DedicatedVideoMemory) / (1024ull * 1024ull));
    gpu.info.attach(gpu.device.Get());
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5{};
    gpu.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof(o5));
    std::printf("[device] RaytracingTier = %d, ID3D12Device5/ID3D12GraphicsCommandList4 OK\n", static_cast<int>(o5.RaytracingTier));

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (!checkHr(gpu.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&gpu.queue)), "CreateCommandQueue") ||
        !checkHr(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&gpu.allocator)), "CreateCommandAllocator") ||
        !checkHr(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, gpu.allocator.Get(), nullptr, IID_PPV_ARGS(&gpu.list)),
                 "CreateCommandList") ||
        !checkHr(gpu.list->Close(), "list->Close(init)") ||
        !checkHr(gpu.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gpu.fence)), "CreateFence")) {
        return false;
    }
    gpu.fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (gpu.fenceEvent == nullptr) {
        fail("CreateEventW");
        return false;
    }

    // Root signature: 16 constants + 5 root SRVs (t0..t4) + 2 root UAVs (u0, u1).
    D3D12_ROOT_PARAMETER params[8] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, 16};
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    for (int i = 1; i <= 5; ++i) {
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[i].Descriptor = {static_cast<UINT>(i - 1), 0};
        params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    for (int i = 6; i <= 7; ++i) {
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[i].Descriptor = {static_cast<UINT>(i - 6), 0};
        params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    D3D12_ROOT_SIGNATURE_DESC rs{};
    rs.NumParameters = 8;
    rs.pParameters = params;
    rs.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    ComPtr<ID3DBlob> blob, err;
    HRESULT hr = D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err);
    if (FAILED(hr)) {
        if (err) {
            std::printf("[FAIL] root signature: %s\n", static_cast<const char*>(err->GetBufferPointer()));
        }
        checkHr(hr, "D3D12SerializeRootSignature");
        return false;
    }
    if (!checkHr(gpu.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&gpu.rootSignature)),
                 "CreateRootSignature")) {
        return false;
    }

    gpu.vertexCount = d.vertexCount;
    gpu.indexCount = d.indexCount;
    gpu.primCount = d.primCount;
    gpu.prims = d.prims;
    // Geometry storage: original mesh (variant 0) followed by the modified copy (variant 1, z + 0.25).
    gpu.verticesAll = d.vertices;
    gpu.verticesAll.resize(static_cast<std::size_t>(d.vertexCount) * 2 * 17);
    for (std::uint32_t i = 0; i < d.vertexCount; ++i) {
        for (int f = 0; f < 17; ++f) {
            gpu.verticesAll[(static_cast<std::size_t>(d.vertexCount) + i) * 17 + f] = d.vertices[static_cast<std::size_t>(i) * 17 + f];
        }
        gpu.verticesAll[(static_cast<std::size_t>(d.vertexCount) + i) * 17 + 2] += 0.25f;
    }
    gpu.indicesAll = d.indices;
    gpu.indicesAll.insert(gpu.indicesAll.end(), d.indices.begin(), d.indices.end());

    std::vector<std::uint32_t> geoms;
    for (std::uint32_t variant = 0; variant < 2; ++variant) {
        for (const Prim& p : d.prims) {
            geoms.push_back(p.firstVertex + variant * d.vertexCount);
            geoms.push_back(p.vertices);
            geoms.push_back(p.firstIndex + variant * d.indexCount);
            geoms.push_back(p.count);
        }
    }
    if (!uploadBuffer(gpu, gpu.verticesAll.data(), gpu.verticesAll.size() * sizeof(float), gpu.vertexBuffer, "vertex buffer") ||
        !uploadBuffer(gpu, gpu.indicesAll.data(), gpu.indicesAll.size() * sizeof(std::uint32_t), gpu.indexBuffer, "index buffer") ||
        !uploadBuffer(gpu, geoms.data(), geoms.size() * sizeof(std::uint32_t), gpu.geomsBuffer, "geometry table")) {
        return false;
    }
    gpu.vertexBytes = gpu.verticesAll.size() * sizeof(float);
    gpu.indexBytes = gpu.indicesAll.size() * sizeof(std::uint32_t);
    gpu.geomsBytes = geoms.size() * sizeof(std::uint32_t);

    // Instance descriptors (TLAS input) and instance rows (shader input): upload heaps, written when the TLAS changes.
    const std::uint32_t tlasInstances = kInstanceCount * d.primCount;
    if (!makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_UPLOAD, sizeof(D3D12_RAYTRACING_INSTANCE_DESC) * tlasInstances,
                    D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE, gpu.instDescBuffer, "instance descs") ||
        !makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_UPLOAD, sizeof(float) * 16 * tlasInstances, D3D12_RESOURCE_STATE_GENERIC_READ,
                    D3D12_RESOURCE_FLAG_NONE, gpu.instRowsBuffer, "instance rows")) {
        return false;
    }
    gpu.instBytes = sizeof(D3D12_RAYTRACING_INSTANCE_DESC) * tlasInstances + sizeof(float) * 16 * tlasInstances;

    const std::vector<uint8_t> dxil = readFile(g_exeDir / "raytrace_as.dxil");
    if (dxil.empty()) {
        fail("missing raytrace_as.dxil next to the exe");
        return false;
    }
    D3D12_EXPORT_DESC exports[3] = {};
    exports[0].Name = L"RayGen";
    exports[1].Name = L"Miss";
    exports[2].Name = L"ClosestHit";
    D3D12_DXIL_LIBRARY_DESC lib{};
    lib.DXILLibrary = {dxil.data(), dxil.size()};
    lib.NumExports = 3;
    lib.pExports = exports;
    D3D12_HIT_GROUP_DESC hg{};
    hg.HitGroupExport = L"HitGroup";
    hg.Type = D3D12_HIT_GROUP_TYPE_TRIANGLES;
    hg.ClosestHitShaderImport = L"ClosestHit";
    D3D12_RAYTRACING_SHADER_CONFIG sc{};
    sc.MaxPayloadSizeInBytes = 32;
    sc.MaxAttributeSizeInBytes = 8;
    D3D12_RAYTRACING_PIPELINE_CONFIG pc{};
    pc.MaxTraceRecursionDepth = 1;
    D3D12_GLOBAL_ROOT_SIGNATURE grs{};
    grs.pGlobalRootSignature = gpu.rootSignature.Get();
    D3D12_STATE_SUBOBJECT subs[5] = {};
    subs[0].Type = D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY; subs[0].pDesc = &lib;
    subs[1].Type = D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP; subs[1].pDesc = &hg;
    subs[2].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG; subs[2].pDesc = &sc;
    subs[3].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG; subs[3].pDesc = &pc;
    subs[4].Type = D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE; subs[4].pDesc = &grs;
    D3D12_STATE_OBJECT_DESC sd{};
    sd.Type = D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE;
    sd.NumSubobjects = 5;
    sd.pSubobjects = subs;
    if (!checkHr(gpu.device->CreateStateObject(&sd, IID_PPV_ARGS(&gpu.stateObject)), "CreateStateObject") ||
        !checkHr(gpu.stateObject.As(&gpu.stateProps), "stateProps")) {
        return false;
    }
    if (!makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE, gpu.shaderTable,
                    "shader table")) {
        return false;
    }
    void* table = nullptr;
    D3D12_RANGE noRead{0, 0};
    if (!checkHr(gpu.shaderTable->Map(0, &noRead, &table), "shaderTable->Map")) {
        return false;
    }
    std::memset(table, 0, 256);
    auto put = [&](UINT off, const wchar_t* name) {
        const void* id = gpu.stateProps->GetShaderIdentifier(name);
        if (id == nullptr) {
            fail("GetShaderIdentifier returned null");
            return;
        }
        std::memcpy(static_cast<uint8_t*>(table) + off, id, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
    };
    put(0, L"RayGen");
    put(64, L"Miss");
    put(128, L"HitGroup");
    gpu.shaderTable->Unmap(0, nullptr);
    std::printf("[pipeline] ray-tracing state object ready (RayGen/Miss/ClosestHit, payload 32 B, recursion 1)\n");
    return true;
}

// One BLAS per MeshPack primitive (lib_6_3 has no GeometryIndex, so each primitive is its own
// BLAS and the TLAS instance table carries the geometry slot). The whole set is cached under the
// mesh identity hash.
bool buildBlas(Gpu& gpu, int variant, std::uint64_t hash, MeshBlas& out, std::uint64_t& scratchAcc) {
    out = {};
    out.hash = hash;
    out.variant = variant;
    const D3D12_GPU_VIRTUAL_ADDRESS vbVA = gpu.vertexBuffer->GetGPUVirtualAddress();
    const D3D12_GPU_VIRTUAL_ADDRESS ibVA = gpu.indexBuffer->GetGPUVirtualAddress();
    for (std::uint32_t i = 0; i < gpu.primCount; ++i) {
        const Prim& p = gpu.prims[i];
        D3D12_RAYTRACING_GEOMETRY_DESC g{};
        g.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
        g.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
        g.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
        g.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        g.Triangles.IndexCount = p.count;
        g.Triangles.VertexCount = p.vertices;
        // BLAS input covers only the primitive's main triangle list [firstIndex, firstIndex + count).
        g.Triangles.IndexBuffer = ibVA + static_cast<UINT64>(variant * gpu.indexCount + p.firstIndex) * 4;
        g.Triangles.VertexBuffer.StartAddress = vbVA + static_cast<UINT64>(variant * gpu.vertexCount + p.firstVertex) * 68;
        g.Triangles.VertexBuffer.StrideInBytes = 68;
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
        inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        inputs.NumDescs = 1;
        inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        inputs.pGeometryDescs = &g;
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
        gpu.device->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);
        if (info.ResultDataMaxSizeInBytes == 0) {
            fail("BLAS prebuild info is zero");
            return false;
        }
        ComPtr<ID3D12Resource> res, scratch;
        if (!makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_DEFAULT, info.ResultDataMaxSizeInBytes,
                        D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, res, "BLAS result") ||
            !makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_DEFAULT, std::max<std::uint64_t>(info.ScratchDataSizeInBytes, 256),
                        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, scratch, "BLAS scratch")) {
            return false;
        }
        if (!checkHr(gpu.allocator->Reset(), "allocator->Reset(blas)") || !checkHr(gpu.list->Reset(gpu.allocator.Get(), nullptr), "list->Reset(blas)")) {
            return false;
        }
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
        build.DestAccelerationStructureData = res->GetGPUVirtualAddress();
        build.Inputs = inputs;
        build.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
        gpu.list->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
        uavBarrier(gpu.list.Get(), res.Get());
        if (!checkHr(gpu.list->Close(), "list->Close(blas)")) {
            return false;
        }
        ID3D12CommandList* lists[] = {gpu.list.Get()};
        gpu.queue->ExecuteCommandLists(1, lists);
        if (!waitForGpu(gpu)) {
            return false;
        }
        out.bytes += info.ResultDataMaxSizeInBytes;
        out.scratchBytes += info.ScratchDataSizeInBytes;
        scratchAcc += info.ScratchDataSizeInBytes;
        gpu.asScratchPeak = std::max(gpu.asScratchPeak, scratchAcc);
        out.primBlas.push_back(res);
    }
    std::printf("[BLAS] built identity hash=0x%016llX variant=%d: %zu primitive BLAS, result total=%llu B scratch total=%llu B (main index ranges only)\n",
                static_cast<unsigned long long>(hash), variant, out.primBlas.size(), static_cast<unsigned long long>(out.bytes),
                static_cast<unsigned long long>(out.scratchBytes));
    return true;
}

struct HitRecord {
    bool hit = false;
    double t = 0;
    V3 n{};
    int geom = -1, prim = -1, inst = -1;
};

struct RefHit {
    bool hit = false;
    double t = 1e300;
    V3 n{};
    int geom = -1, tri = -1, inst = -1;
};

RefHit castRay(const Gpu& gpu, const PhaseSetup& ph, const V3& o, const V3& d) {
    RefHit best;
    for (int inst = 0; inst < kInstanceCount; ++inst) {
        const int v = ph.variant[inst];
        const float (*r)[4] = ph.rows[inst];
        const auto xf = [&](double x, double y, double z) -> V3 {
            return {r[0][0] * x + r[0][1] * y + r[0][2] * z + r[0][3], r[1][0] * x + r[1][1] * y + r[1][2] * z + r[1][3],
                    r[2][0] * x + r[2][1] * y + r[2][2] * z + r[2][3]};
        };
        for (std::uint32_t g = 0; g < gpu.primCount; ++g) {
            const Prim& p = gpu.prims[g];
            for (std::uint32_t t = 0; t < p.count; t += 3) {
                const std::uint32_t i0 = gpu.indicesAll[v * gpu.indexCount + p.firstIndex + t + 0];
                const std::uint32_t i1 = gpu.indicesAll[v * gpu.indexCount + p.firstIndex + t + 1];
                const std::uint32_t i2 = gpu.indicesAll[v * gpu.indexCount + p.firstIndex + t + 2];
                const float* a = &gpu.verticesAll[(v * gpu.vertexCount + p.firstVertex + i0) * 17];
                const float* b = &gpu.verticesAll[(v * gpu.vertexCount + p.firstVertex + i1) * 17];
                const float* c = &gpu.verticesAll[(v * gpu.vertexCount + p.firstVertex + i2) * 17];
                const V3 v0 = xf(a[0], a[1], a[2]), v1 = xf(b[0], b[1], b[2]), v2 = xf(c[0], c[1], c[2]);
                const V3 e1 = v1 - v0, e2 = v2 - v0;
                const V3 pv = cross(d, e2);
                const double det = dot(e1, pv);
                if (std::fabs(det) < 1e-14) {
                    continue;
                }
                const double inv = 1.0 / det;
                const V3 tv = o - v0;
                const double u = dot(tv, pv) * inv;
                if (u < 0.0 || u > 1.0) {
                    continue;
                }
                const V3 qv = cross(tv, e1);
                const double vv = dot(d, qv) * inv;
                if (vv < 0.0 || u + vv > 1.0) {
                    continue;
                }
                const double tt = dot(e2, qv) * inv;
                if (tt < kTMin || tt > kTMax || tt >= best.t) {
                    continue;
                }
                best.hit = true;
                best.t = tt;
                best.geom = static_cast<int>(v * gpu.primCount + g);
                best.tri = static_cast<int>(t / 3);
                best.inst = inst * static_cast<int>(gpu.primCount) + static_cast<int>(g);
                best.n = normalize(cross(e1, e2));
            }
        }
    }
    return best;
}

struct float4Like { float x, y, z, w; };
struct uint4Like { std::uint32_t x, y, z, w; };

struct PhaseTotals {
    int hits = 0, misses = 0, errors = 0;
};

// Runs one phase: writes instance descriptors/rows, builds the TLAS (only when asked), dispatches
// 256x256 camera rays, reads back, compares every pixel against the CPU reference.
bool runPhase(Gpu& gpu, const std::vector<MeshBlas>& cache, const PhaseSetup& ph, bool buildTlasNow, PhaseTotals& totals,
              std::uint64_t& tlasBuilds, std::uint64_t& tlasScratchAccounting, float fovY) {
    // Instance descriptors (TLAS) and rows (shader).
    D3D12_RAYTRACING_INSTANCE_DESC* descs = nullptr;
    D3D12_RANGE noRead{0, 0};
    if (!checkHr(gpu.instDescBuffer->Map(0, &noRead, reinterpret_cast<void**>(&descs)), "map instance descs")) {
        return false;
    }
    const int totalInstances = kInstanceCount * static_cast<int>(gpu.primCount);
    for (int meshInst = 0; meshInst < kInstanceCount; ++meshInst) {
        const MeshBlas& mb = cache[static_cast<std::size_t>(ph.blasSlot[meshInst])];
        for (std::uint32_t prim = 0; prim < gpu.primCount; ++prim) {
            const int i = meshInst * static_cast<int>(gpu.primCount) + static_cast<int>(prim);
            D3D12_RAYTRACING_INSTANCE_DESC d{};
            for (int r = 0; r < 3; ++r) {
                for (int c = 0; c < 4; ++c) {
                    d.Transform[r][c] = ph.rows[meshInst][r][c];
                }
            }
            d.InstanceID = static_cast<UINT>(i);
            d.InstanceMask = 0xFF;
            d.InstanceContributionToHitGroupIndex = 0;
            d.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;  // two-sided diagnostic rays
            d.AccelerationStructure = mb.primBlas[prim]->GetGPUVirtualAddress();
            descs[i] = d;
        }
    }
    gpu.instDescBuffer->Unmap(0, nullptr);
    float* rowsMapped = nullptr;
    if (!checkHr(gpu.instRowsBuffer->Map(0, &noRead, reinterpret_cast<void**>(&rowsMapped)), "map instance rows")) {
        return false;
    }
    for (int meshInst = 0; meshInst < kInstanceCount; ++meshInst) {
        for (std::uint32_t prim = 0; prim < gpu.primCount; ++prim) {
            const int i = meshInst * static_cast<int>(gpu.primCount) + static_cast<int>(prim);
            for (int c = 0; c < 4; ++c) {
                rowsMapped[i * 16 + c] = ph.rows[meshInst][0][c];
                rowsMapped[i * 16 + 4 + c] = ph.rows[meshInst][1][c];
                rowsMapped[i * 16 + 8 + c] = ph.rows[meshInst][2][c];
            }
            // Geometry slot in the shader table: variant * primCount + primitive.
            rowsMapped[i * 16 + 12] = static_cast<float>(ph.variant[meshInst] * static_cast<int>(gpu.primCount) + static_cast<int>(prim));
            rowsMapped[i * 16 + 13] = rowsMapped[i * 16 + 14] = rowsMapped[i * 16 + 15] = 0.0f;
        }
    }
    gpu.instRowsBuffer->Unmap(0, nullptr);

    const CameraParams cam = makeCamera(ph.camera, fovY, static_cast<float>(kW) / static_cast<float>(kH));

    // Output buffers + readbacks for this dispatch.
    const std::uint64_t outBytes = static_cast<std::uint64_t>(kW) * kH * 16;
    ComPtr<ID3D12Resource> outF, outU, rbF, rbU;
    if (!makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_DEFAULT, outBytes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                    outF, "outF") ||
        !makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_DEFAULT, outBytes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                    outU, "outU") ||
        !makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_READBACK, outBytes, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE, rbF, "rbF") ||
        !makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_READBACK, outBytes, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE, rbU, "rbU")) {
        return false;
    }
    gpu.nonAsPeakBytes = std::max<std::uint64_t>(gpu.nonAsPeakBytes, gpu.vertexBytes + gpu.indexBytes + gpu.geomsBytes + gpu.instBytes + outBytes * 4);

    // TLAS resources.
    ComPtr<ID3D12Resource> tlasScratch;
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO tlasInfo{};
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tlasInputs{};
    if (buildTlasNow) {
        tlasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        tlasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        tlasInputs.NumDescs = static_cast<UINT>(totalInstances);
        tlasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        tlasInputs.InstanceDescs = gpu.instDescBuffer->GetGPUVirtualAddress();
        gpu.device->GetRaytracingAccelerationStructurePrebuildInfo(&tlasInputs, &tlasInfo);
        if (tlasInfo.ResultDataMaxSizeInBytes == 0) {
            fail("TLAS prebuild info is zero");
            return false;
        }
        ComPtr<ID3D12Resource> newTlas;
        if (!makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_DEFAULT, tlasInfo.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, newTlas, "TLAS result") ||
            !makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_DEFAULT, std::max<std::uint64_t>(tlasInfo.ScratchDataSizeInBytes, 256),
                        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, tlasScratch, "TLAS scratch")) {
            return false;
        }
        gpu.tlas = newTlas;  // the GPU is idle here; the previous TLAS can be released
        gpu.tlasBytes = tlasInfo.ResultDataMaxSizeInBytes;
        gpu.tlasScratchBytes = tlasInfo.ScratchDataSizeInBytes;
        tlasScratchAccounting += tlasInfo.ScratchDataSizeInBytes;
        gpu.asScratchPeak = std::max(gpu.asScratchPeak, tlasScratchAccounting);
    }
    if (!gpu.tlas) {
        fail("no TLAS available");
        return false;
    }

    if (!checkHr(gpu.allocator->Reset(), "allocator->Reset(dispatch)") || !checkHr(gpu.list->Reset(gpu.allocator.Get(), nullptr), "list->Reset")) {
        return false;
    }
    ID3D12GraphicsCommandList4* list = gpu.list.Get();
    if (buildTlasNow) {
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC tb{};
        tb.DestAccelerationStructureData = gpu.tlas->GetGPUVirtualAddress();
        tb.Inputs = tlasInputs;
        tb.ScratchAccelerationStructureData = tlasScratch->GetGPUVirtualAddress();
        list->BuildRaytracingAccelerationStructure(&tb, 0, nullptr);
        uavBarrier(list, gpu.tlas.Get());
        ++tlasBuilds;
        std::printf("[TLAS] built (%d instances = 2 mesh instances x %u primitive BLAS) result=%llu B scratch=%llu B\n", totalInstances, gpu.primCount,
                    static_cast<unsigned long long>(tlasInfo.ResultDataMaxSizeInBytes),
                    static_cast<unsigned long long>(tlasInfo.ScratchDataSizeInBytes));
    }
    transition(list, outF.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    transition(list, outU.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->SetComputeRootSignature(gpu.rootSignature.Get());
    list->SetComputeRoot32BitConstants(0, 16, cam.gpu, 0);
    list->SetComputeRootShaderResourceView(1, gpu.tlas->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(2, gpu.vertexBuffer->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(3, gpu.indexBuffer->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(4, gpu.geomsBuffer->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(5, gpu.instRowsBuffer->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(6, outF->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(7, outU->GetGPUVirtualAddress());
    list->SetPipelineState1(gpu.stateObject.Get());
    const D3D12_GPU_VIRTUAL_ADDRESS tableVA = gpu.shaderTable->GetGPUVirtualAddress();
    D3D12_DISPATCH_RAYS_DESC rays{};
    rays.RayGenerationShaderRecord = {tableVA + 0, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES};
    rays.MissShaderTable = {tableVA + 64, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES};
    rays.HitGroupTable = {tableVA + 128, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES};
    rays.Width = kW;
    rays.Height = kH;
    rays.Depth = 1;
    list->DispatchRays(&rays);
    transition(list, outF.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(list, outU.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(rbF.Get(), 0, outF.Get(), 0, outBytes);
    list->CopyBufferRegion(rbU.Get(), 0, outU.Get(), 0, outBytes);
    if (!checkHr(list->Close(), "list->Close")) {
        return false;
    }
    ID3D12CommandList* lists[] = {list};
    gpu.queue->ExecuteCommandLists(1, lists);
    if (!waitForGpu(gpu)) {
        return false;
    }

    D3D12_RANGE readRange{0, static_cast<SIZE_T>(outBytes)};
    float4Like* gpuF = nullptr;
    uint4Like* gpuU = nullptr;
    if (!checkHr(rbF->Map(0, &readRange, reinterpret_cast<void**>(&gpuF)), "map rbF") ||
        !checkHr(rbU->Map(0, &readRange, reinterpret_cast<void**>(&gpuU)), "map rbU")) {
        return false;
    }
    const std::vector<float4Like> hostF(gpuF, gpuF + static_cast<size_t>(kW) * kH);
    const std::vector<uint4Like> hostU(gpuU, gpuU + static_cast<size_t>(kW) * kH);
    D3D12_RANGE noWrite{0, 0};
    rbF->Unmap(0, &noWrite);
    rbU->Unmap(0, &noWrite);

    // CPU reference over every pixel.
    PhaseTotals t{};
    std::vector<int> instHits(static_cast<size_t>(totalInstances), 0);
    std::vector<int> geomHits(static_cast<size_t>(2 * gpu.primCount), 0);
    for (int y = 0; y < kH; ++y) {
        for (int x = 0; x < kW; ++x) {
            const double nx = (x + 0.5) / kW * 2.0 - 1.0;
            const double ny = 1.0 - (y + 0.5) / kH * 2.0;
            const V3 o{cam.eye[0], cam.eye[1], cam.eye[2]};
            const V3 d = normalize(V3{cam.forward[0] + cam.rightScaled[0] * nx + cam.upScaled[0] * ny,
                                      cam.forward[1] + cam.rightScaled[1] * nx + cam.upScaled[1] * ny,
                                      cam.forward[2] + cam.rightScaled[2] * nx + cam.upScaled[2] * ny});
            const RefHit rh = castRay(gpu, ph, o, d);
            const size_t idx = static_cast<size_t>(y) * kW + x;
            const float4Like gf = hostF[idx];
            const uint4Like gu = hostU[idx];
            const bool gpuHit = gu.w != 0;  // shader stores the float 1.0 flag; any nonzero bit pattern means hit
            bool mismatch = false;
            if (gpuHit != rh.hit) {
                mismatch = true;
            } else if (rh.hit) {
                if (gu.x != static_cast<std::uint32_t>(rh.geom) || gu.y != static_cast<std::uint32_t>(rh.tri) ||
                    gu.z != static_cast<std::uint32_t>(rh.inst)) {
                    mismatch = true;
                } else if (std::fabs(static_cast<double>(gf.x) - rh.t) > 2e-3 * std::max(1.0, rh.t)) {
                    mismatch = true;
                } else {
                    const V3 gn{gf.y, gf.z, gf.w};
                    if (dot(gn, rh.n) < 0.999) {
                        mismatch = true;
                    }
                    // The GPU normal must be a unit vector.
                    if (std::fabs(dot(gn, gn) - 1.0) > 1e-3) {
                        mismatch = true;
                    }
                }
            }
            if (mismatch) {
                ++t.errors;
                if (t.errors <= 6) {
                    std::printf("[verify:%s] pixel(%d,%d) GPU hit=%d t=%.4f geom=%u prim=%u inst=%u n=(%.3f,%.3f,%.3f) | CPU hit=%d t=%.4f geom=%d prim=%d inst=%d "
                                "n=(%.3f,%.3f,%.3f)\n",
                                ph.label, x, y, gpuHit ? 1 : 0, gf.x, gu.x, gu.y, gu.z, gf.y, gf.z, gf.w, rh.hit ? 1 : 0, rh.t, rh.geom, rh.tri,
                                rh.inst, rh.n.x, rh.n.y, rh.n.z);
                }
                continue;
            }
            if (rh.hit) {
                ++t.hits;
                ++instHits[static_cast<size_t>(rh.inst)];
                ++geomHits[static_cast<size_t>(rh.geom)];
            } else {
                ++t.misses;
            }
        }
    }
    std::printf("[phase %s] %dx%d rays: hits=%d misses=%d mismatches=%d\n", ph.label, kW, kH, t.hits, t.misses, t.errors);
    std::printf("  hits per TLAS instance (mesh instance * prim + prim): [");
    for (std::size_t i = 0; i < instHits.size(); ++i) {
        std::printf("%s%d", i ? "," : "", instHits[i]);
    }
    std::printf("]\n  hits per geometry slot (mesh variant * prim + prim): [");
    for (std::size_t i = 0; i < geomHits.size(); ++i) {
        std::printf("%s%d", i ? "," : "", geomHits[i]);
    }
    std::printf("]\n");
    totals.hits += t.hits;
    totals.misses += t.misses;
    totals.errors += t.errors;
    if (t.errors != 0) {
        fail("phase produced ray-query mismatches against the CPU reference");
    }
    if (t.hits == 0) {
        fail("phase produced no hits");
    }
    return true;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    g_exeDir = std::filesystem::path(argv[0]).parent_path();
    if (argc < 2) {
        std::printf("usage: dxr_as <dump .ts2m3>\n");
        return 2;
    }
    Dump d;
    if (!loadDump(argv[1], d)) {
        return 1;
    }
    std::printf("== Native DXR static BLAS/TLAS + diagnostic rays (Milestone 4) ==\n");
    std::printf("dump: %s -> %u vertices, %u indices, %u primitives\n", std::filesystem::path(argv[1]).string().c_str(), d.vertexCount,
                d.indexCount, d.primCount);

    const std::uint64_t hash0 = fnv1a(fnv1a(fnv1a(1469598103934665603ull, d.vertices.data(), d.vertices.size() * sizeof(float)), d.indices.data(),
                                           d.indices.size() * sizeof(std::uint32_t)),
                                      d.prims.data(), d.prims.size() * sizeof(Prim));
    std::vector<float> variant1 = d.vertices;
    for (std::uint32_t i = 0; i < d.vertexCount; ++i) {
        variant1[static_cast<size_t>(i) * 17 + 2] += 0.25f;
    }
    const std::uint64_t hash1 = fnv1a(fnv1a(fnv1a(1469598103934665603ull, variant1.data(), variant1.size() * sizeof(float)), d.indices.data(),
                                           d.indices.size() * sizeof(std::uint32_t)),
                                      d.prims.data(), d.prims.size() * sizeof(Prim));
    std::printf("[identity] recomputed content hash = 0x%016llX (expected 0x%016llX from mesh_ingest) -> %s\n",
                static_cast<unsigned long long>(hash0), static_cast<unsigned long long>(kExpectedHash),
                hash0 == kExpectedHash ? "match" : "MISMATCH");
    if (hash0 != kExpectedHash) {
        fail("mesh identity hash does not match the ingest constant");
    }
    std::printf("[identity] replaced mesh variant (z + 0.25) hash = 0x%016llX\n", static_cast<unsigned long long>(hash1));

    Gpu gpu;
    if (!initGpu(gpu, d)) {
        return 1;
    }

    // BLAS cache keyed by content hash.
    std::vector<MeshBlas> cache;
    std::uint64_t blasScratchAccounting = 0;
    int blasBuilds = 0;
    auto getOrBuildBlas = [&](int variant, std::uint64_t hash) -> int {
        for (std::size_t i = 0; i < cache.size(); ++i) {
            if (cache[i].hash == hash) {
                std::printf("[BLAS] cache hit for hash 0x%016llX (entry %zu, no rebuild)\n", static_cast<unsigned long long>(hash), i);
                return static_cast<int>(i);
            }
        }
        MeshBlas e;
        if (!buildBlas(gpu, variant, hash, e, blasScratchAccounting)) {
            return -1;
        }
        cache.push_back(std::move(e));
        ++blasBuilds;
        return static_cast<int>(cache.size() - 1);
    };

    const int slot0 = getOrBuildBlas(0, hash0);
    if (slot0 < 0) {
        return 1;
    }

    const float identity[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
    const float rotatedAt16[3][4] = {{0, -1, 0, 1.6f}, {1, 0, 0, 0}, {0, 0, 1, 0}};
    const float rotatedAt16Moved[3][4] = {{0, -1, 0, 1.6f}, {1, 0, 0, 1.4f}, {0, 0, 1, 0}};
    const CameraSpec cam1{"camera1", {2.554f, -2.651f, 2.517f}, {0.0f, -0.096f, 0.984f}};
    const CameraSpec cam2{"camera2", {3.4f, -4.2f, 3.0f}, {0.55f, -0.05f, 1.0f}};
    const float fovY = 0.7f;

    std::printf("[scene] instance 0: identity, mesh variant 0; instance 1: rotZ(90deg) + translate(1.6, 0, 0), mesh variant 0\n");
    PhaseSetup pA{};
    pA.label = "A";
    pA.camera = cam1;
    pA.variant[0] = 0;
    pA.variant[1] = 0;
    pA.blasSlot[0] = slot0;
    pA.blasSlot[1] = slot0;
    std::memcpy(pA.rows[0], identity, sizeof(identity));
    std::memcpy(pA.rows[1], rotatedAt16, sizeof(rotatedAt16));
    PhaseTotals totals;
    std::uint64_t tlasBuilds = 0, tlasScratchAccounting = 0;
    if (!runPhase(gpu, cache, pA, true, totals, tlasBuilds, tlasScratchAccounting, fovY)) {
        return 1;
    }

    std::printf("\n[phase B] camera moves to a new pose, scene and TLAS are NOT rebuilt\n");
    PhaseSetup pB = pA;
    pB.label = "B";
    pB.camera = cam2;
    if (!runPhase(gpu, cache, pB, false, totals, tlasBuilds, tlasScratchAccounting, fovY)) {
        return 1;
    }

    // Extra view from the opposite side: checks that primitives not visible from camera1/camera2 are
    // simply occluded rather than missing from the acceleration structures.
    const CameraSpec cam3{"camera3", {-2.4f, 2.8f, 2.6f}, {0.2f, -0.05f, 1.0f}};
    std::printf("\n[phase B2] third camera from the opposite side, TLAS not rebuilt\n");
    PhaseSetup pB2 = pA;
    pB2.label = "B2";
    pB2.camera = cam3;
    if (!runPhase(gpu, cache, pB2, false, totals, tlasBuilds, tlasScratchAccounting, fovY)) {
        return 1;
    }

    std::printf("\n[phase C] instance 1 moves by +1.4 in y: TLAS rebuilt, BLAS cache reused\n");
    PhaseSetup pC = pA;
    pC.label = "C";
    std::memcpy(pC.rows[1], rotatedAt16Moved, sizeof(rotatedAt16Moved));
    const int blasBuildsBeforeC = blasBuilds;
    if (!runPhase(gpu, cache, pC, true, totals, tlasBuilds, tlasScratchAccounting, fovY)) {
        return 1;
    }
    const bool cReusedBlas = (blasBuilds == blasBuildsBeforeC);

    std::printf("\n[phase D] mesh replaced (variant 1, z+0.25) on instance 0: new hash -> new BLAS, mixed BLAS identities; instance 1 keeps the old BLAS\n");
    const int slot1 = getOrBuildBlas(1, hash1);
    if (slot1 < 0) {
        return 1;
    }
    PhaseSetup pD = pC;
    pD.label = "D";
    pD.variant[0] = 1;
    pD.blasSlot[0] = slot1;
    pD.blasSlot[1] = slot0;
    if (!runPhase(gpu, cache, pD, true, totals, tlasBuilds, tlasScratchAccounting, fovY)) {
        return 1;
    }

    std::printf("\n[retire] simulated scene swap drops the replaced mesh: retiring BLAS entry for variant 1 after the GPU is idle\n");
    const std::uint64_t retiredBytes = cache[static_cast<std::size_t>(slot1)].bytes;
    cache.erase(cache.begin() + slot1);  // GPU idle: the last waitForGpu already completed
    std::printf("[retire] released 0x%016llX (%llu B); BLAS entries resident now: %zu, %llu B\n", static_cast<unsigned long long>(hash1),
                static_cast<unsigned long long>(retiredBytes), cache.size(),
                static_cast<unsigned long long>(cache.empty() ? 0 : cache[0].bytes));

    // ---- summary ----
    std::uint64_t blasResident = 0;
    for (const MeshBlas& e : cache) {
        blasResident += e.bytes;
    }
    std::printf("\n== summary ==\n");
    std::printf("rays verified: hits=%d misses=%d mismatches=%d (total %d rays over 5 phases: A, B, B2, C, D)\n", totals.hits, totals.misses, totals.errors,
                totals.hits + totals.misses + totals.errors);
    std::printf("BLAS identities built=%d x %u primitive BLAS each (expected 2 identities: initial + replaced mesh; phases B/C reuse the cached entries), "
                "TLAS builds=%llu (expected 3: A, C, D)\n",
                blasBuilds, gpu.primCount, static_cast<unsigned long long>(tlasBuilds));
    std::printf("AS memory (separate accounting): BLAS resident=%llu B, TLAS=%llu B, AS scratch peak=%llu B -> AS total peak=%llu B\n",
                static_cast<unsigned long long>(blasResident), static_cast<unsigned long long>(gpu.tlasBytes),
                static_cast<unsigned long long>(gpu.asScratchPeak),
                static_cast<unsigned long long>(blasResident + gpu.tlasBytes + gpu.asScratchPeak));
    std::printf("non-AS memory peak: vertex+index+geometry+instance=%llu B, output+readback buffers=%llu B\n",
                static_cast<unsigned long long>(gpu.vertexBytes + gpu.indexBytes + gpu.geomsBytes + gpu.instBytes),
                static_cast<unsigned long long>(gpu.nonAsPeakBytes > (gpu.vertexBytes + gpu.indexBytes + gpu.geomsBytes + gpu.instBytes)
                                                    ? gpu.nonAsPeakBytes - (gpu.vertexBytes + gpu.indexBytes + gpu.geomsBytes + gpu.instBytes)
                                                    : 0));
    gpu.info.drain("end of run");

    gpu.shaderTable.Reset();
    gpu.stateObject.Reset();
    gpu.stateProps.Reset();
    gpu.rootSignature.Reset();
    gpu.instDescBuffer.Reset();
    gpu.instRowsBuffer.Reset();
    gpu.geomsBuffer.Reset();
    gpu.indexBuffer.Reset();
    gpu.vertexBuffer.Reset();
    gpu.tlas.Reset();
    cache.clear();
    if (gpu.fenceEvent) {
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

    const bool pass = g_failures == 0 && g_errorsSeen == 0 && totals.errors == 0 && blasBuilds == 2 && tlasBuilds == 3 && cReusedBlas;
    std::printf("info-queue warnings=%d errors=%d failures=%d\n", g_warningsSeen, g_errorsSeen, g_failures);
    std::printf("RESULT: %s\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}
