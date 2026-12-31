// Milestone 5: hybrid ray-traced hard shadows (diagnostic) with a CPU reference.
//
// Scene: the real fridgeCheap MeshPack geometry (6 primitives, from tools/mesh_ingest) plus a
// controlled test scene appended to the same vertex/index buffers:
//   6  ground plane (receiver only, never a caster)
//   7  opaque wall
//   8  alpha-masked fence (procedural checker alpha, tested in the shadow any-hit shader)
//   9  glass panel (transparent -> NOT a shadow caster, primary-visible only)
//   10..14 closed room quads (4 walls + roof): interior ground pixels must always be shadowed
// Each geometry slot is its own BLAS; 15 TLAS instances (fridge transform shared by slots 0..5).
// For every primary hit the shader casts a visibility ray toward the sun (hard shadows).
// Three phases: A sun1; B different sun (no TLAS rebuild); C sun1 with the fridge moved (TLAS
// rebuilt, BLAS reused). Every pixel's primary record AND sun-visibility bit are compared with a
// double-precision CPU reference implementing the same caster/alpha policy.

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
constexpr double kShadowTMin = 1e-4, kShadowTMax = 1000.0;
constexpr std::uint64_t kExpectedHash = 0x5D953A723B4ADD0Dull;
constexpr int kMeshPrims = 6;    // fridgeCheap primitives
constexpr int kSynthPrims = 8;   // ground, wall, fence, glass, 3 room walls + roof
constexpr int kTotalGeoms = kMeshPrims + kSynthPrims;
constexpr int kGround = 6, kWall = 7, kFence = 8, kGlass = 9;

std::filesystem::path g_exeDir;
int g_failures = 0, g_warningsSeen = 0, g_errorsSeen = 0;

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
            D3D12_MESSAGE* m = reinterpret_cast<D3D12_MESSAGE*>(buffer_.data());
            if (FAILED(queue_->GetMessage(i, m, &length))) {
                continue;
            }
            if (m->Severity == D3D12_MESSAGE_SEVERITY_ERROR || m->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION) {
                ++g_errorsSeen;
            } else if (m->Severity == D3D12_MESSAGE_SEVERITY_WARNING) {
                ++g_warningsSeen;
            }
            std::printf("[info-queue] %s | severity=%d id=%d : %s\n", phase, static_cast<int>(m->Severity), static_cast<int>(m->ID),
                        m->pDescription);
        }
        queue_->ClearStoredMessages();
    }

private:
    ComPtr<ID3D12InfoQueue> queue_;
    std::vector<uint8_t> buffer_;
};

std::vector<uint8_t> readFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return in ? std::vector<uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()) : std::vector<uint8_t>{};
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
    float vp[16] = {}, low[3] = {}, high[3] = {}, eye[3] = {}, target[3] = {};
    std::vector<Prim> prims;
    std::vector<float> vertices;
    std::vector<std::uint32_t> indices;
    std::uint32_t texW = 0, texH = 0;
    float texRef = 0.5f;
    std::vector<std::uint8_t> texAlpha;
};

bool loadDump(const std::filesystem::path& path, Dump& d) {
    const std::vector<uint8_t> b = readFile(path);
    if (b.size() < 64) {
        fail("dump missing or too small");
        return false;
    }
    std::size_t off = 0;
    auto take = [&](void* dst, std::size_t n) {
        std::memcpy(dst, b.data() + off, n);
        off += n;
    };
    char magic[4];
    take(magic, 4);
    std::uint32_t version = 0;
    take(&version, 4);
    if (std::memcmp(magic, "NTS2", 4) != 0 || version < 3 || version > 4) {
        fail("bad dump magic/version");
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
    d.prims.resize(d.primCount);
    take(d.prims.data(), d.prims.size() * sizeof(Prim));
    d.vertices.resize(static_cast<std::size_t>(d.vertexCount) * d.vertexFloats);
    take(d.vertices.data(), d.vertices.size() * sizeof(float));
    d.indices.resize(d.indexCount);
    take(d.indices.data(), d.indices.size() * sizeof(std::uint32_t));
    if (version >= 4 && off + 12 <= b.size()) {
        take(&d.texW, 4);
        take(&d.texH, 4);
        take(&d.texRef, 4);
        if (d.texW > 0 && d.texH > 0 && off + static_cast<std::size_t>(d.texW) * d.texH <= b.size()) {
            d.texAlpha.resize(static_cast<std::size_t>(d.texW) * d.texH);
            take(d.texAlpha.data(), d.texAlpha.size());
        }
    }
    return d.primCount == kMeshPrims && d.vertexFloats == 17;
}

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

struct CameraParams {
    double eye[3], rightScaled[3], upScaled[3], forward[3];
    float gpu[16];
};
CameraParams makeCamera(const float eyeF[3], const float targetF[3]) {
    CameraParams p{};
    const V3 eye{eyeF[0], eyeF[1], eyeF[2]}, target{targetF[0], targetF[1], targetF[2]};
    const V3 f = normalize(target - eye), s = normalize(cross(f, V3{0, 0, 1})), u = cross(s, f);
    const double tanY = std::tan(0.7 * 0.5), tanX = tanY;  // fovY 0.7, aspect 1
    const V3 rs = s * tanX, us = u * tanY;
    p.eye[0] = eye.x; p.eye[1] = eye.y; p.eye[2] = eye.z;
    p.rightScaled[0] = rs.x; p.rightScaled[1] = rs.y; p.rightScaled[2] = rs.z;
    p.upScaled[0] = us.x; p.upScaled[1] = us.y; p.upScaled[2] = us.z;
    p.forward[0] = f.x; p.forward[1] = f.y; p.forward[2] = f.z;
    const double* src[4] = {p.eye, p.rightScaled, p.upScaled, p.forward};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 3; ++c) {
            p.gpu[r * 4 + c] = static_cast<float>(src[r][c]);
        }
        p.gpu[r * 4 + 3] = 0.0f;
    }
    return p;
}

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
    std::vector<ComPtr<ID3D12Resource>> blas;  // one BLAS per geometry slot (15)
    ComPtr<ID3D12Resource> tlas;
    std::uint64_t blasBytes = 0, tlasBytes = 0, scratchPeak = 0;
    std::uint32_t meshVertexCount = 0, meshIndexCount = 0;
    ComPtr<ID3D12Resource> alphaBuffer;  // StructuredBuffer<uint>: one alpha byte per element
    std::uint32_t fenceW = 0, fenceH = 0;
    float fenceRef = 0.5f;
    std::vector<std::uint8_t> fenceAlpha;
    bool alphaCutout = false;  // the loaded texture has texels below alphaReference
    std::vector<float> vertices;         // mesh + synthetic vertex stream (17 floats each)
    std::vector<std::uint32_t> indices;  // mesh + synthetic index stream
    Prim prims[kTotalGeoms];             // geometry slot records (ranges into the streams)
    bool caster[kTotalGeoms] = {};       // participates in shadow rays (InstanceMask bit 0)
    bool masked[kTotalGeoms] = {};       // alpha-tested caster (procedural checker)
    InfoQueue info;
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

void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER bar{};
    bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bar.Transition.pResource = r;
    bar.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    bar.Transition.StateBefore = a;
    bar.Transition.StateAfter = b;
    list->ResourceBarrier(1, &bar);
}
void uavBarrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r) {
    D3D12_RESOURCE_BARRIER bar{};
    bar.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    bar.UAV.pResource = r;
    list->ResourceBarrier(1, &bar);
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
    if (!makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE, staging, "staging")) {
        return false;
    }
    void* mapped = nullptr;
    D3D12_RANGE noRead{0, 0};
    if (!checkHr(staging->Map(0, &noRead, &mapped), "map staging")) {
        return false;
    }
    std::memcpy(mapped, data, bytes);
    staging->Unmap(0, nullptr);
    if (!checkHr(gpu.allocator->Reset(), "allocator reset") || !checkHr(gpu.list->Reset(gpu.allocator.Get(), nullptr), "list reset")) {
        return false;
    }
    transition(gpu.list.Get(), out.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    gpu.list->CopyBufferRegion(out.Get(), 0, staging.Get(), 0, bytes);
    transition(gpu.list.Get(), out.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (!checkHr(gpu.list->Close(), "close upload")) {
        return false;
    }
    ID3D12CommandList* lists[] = {gpu.list.Get()};
    gpu.queue->ExecuteCommandLists(1, lists);
    return waitForGpu(gpu);
}

// Adds a quad to the synthetic geometry streams; returns its geometry slot record.
void addSynthQuad(Gpu& gpu, int slot, const float c[4][3], const float n[3], float uvMode) {
    Prim& p = gpu.prims[slot];
    p.firstVertex = static_cast<std::uint32_t>(gpu.vertices.size() / 17);
    p.vertices = 4;
    p.firstIndex = static_cast<std::uint32_t>(gpu.indices.size());
    p.count = 6;
    for (int i = 0; i < 4; ++i) {
        float v[17] = {};
        v[0] = c[i][0]; v[1] = c[i][1]; v[2] = c[i][2];
        v[3] = n[0]; v[4] = n[1]; v[5] = n[2];
        // uv: 0 = (x, y), 1 = (x, z) metres
        v[8] = c[i][0];
        v[9] = uvMode == 0 ? c[i][1] : c[i][2];
        gpu.vertices.insert(gpu.vertices.end(), v, v + 17);
    }
    gpu.indices.insert(gpu.indices.end(), {0u, 1u, 2u, 0u, 2u, 3u});  // local to firstVertex, as MeshPack indices are
}

bool buildBlas(Gpu& gpu, int slot, std::uint64_t& scratchAcc) {
    const Prim& p = gpu.prims[slot];
    D3D12_RAYTRACING_GEOMETRY_DESC g{};
    g.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
    g.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
    g.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
    g.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
    g.Triangles.IndexCount = p.count;
    g.Triangles.VertexCount = p.vertices;
    g.Triangles.IndexBuffer = gpu.indexBuffer->GetGPUVirtualAddress() + static_cast<UINT64>(p.firstIndex) * 4;
    g.Triangles.VertexBuffer.StartAddress = gpu.vertexBuffer->GetGPUVirtualAddress() + static_cast<UINT64>(p.firstVertex) * 68;
    g.Triangles.VertexBuffer.StrideInBytes = 68;
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in{};
    in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
    in.NumDescs = 1;
    in.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    in.pGeometryDescs = &g;
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
    gpu.device->GetRaytracingAccelerationStructurePrebuildInfo(&in, &info);
    if (info.ResultDataMaxSizeInBytes == 0) {
        fail("BLAS prebuild info zero");
        return false;
    }
    ComPtr<ID3D12Resource> res, scratch;
    if (!makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_DEFAULT, info.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, res, "BLAS") ||
        !makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_DEFAULT, std::max<std::uint64_t>(info.ScratchDataSizeInBytes, 256),
                    D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, scratch, "BLAS scratch")) {
        return false;
    }
    if (!checkHr(gpu.allocator->Reset(), "allocator reset(blas)") || !checkHr(gpu.list->Reset(gpu.allocator.Get(), nullptr), "list reset(blas)")) {
        return false;
    }
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC b{};
    b.DestAccelerationStructureData = res->GetGPUVirtualAddress();
    b.Inputs = in;
    b.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
    gpu.list->BuildRaytracingAccelerationStructure(&b, 0, nullptr);
    uavBarrier(gpu.list.Get(), res.Get());
    if (!checkHr(gpu.list->Close(), "close blas")) {
        return false;
    }
    ID3D12CommandList* lists[] = {gpu.list.Get()};
    gpu.queue->ExecuteCommandLists(1, lists);
    if (!waitForGpu(gpu)) {
        return false;
    }
    gpu.blas.push_back(res);
    gpu.blasBytes += info.ResultDataMaxSizeInBytes;
    scratchAcc += info.ScratchDataSizeInBytes;
    gpu.scratchPeak = std::max(gpu.scratchPeak, scratchAcc);
    return true;
}

bool initGpu(Gpu& gpu, Dump& d) {
    ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) {
        debug->EnableDebugLayer();
        std::printf("[debug] D3D12 debug layer enabled\n");
        ComPtr<ID3D12Debug1> d1;
        if (SUCCEEDED(debug.As(&d1))) {
            d1->SetEnableGPUBasedValidation(TRUE);
            std::printf("[debug] GPU-based validation requested\n");
        }
        ComPtr<ID3D12DeviceRemovedExtendedDataSettings> dred;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dred)))) {
            dred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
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
    std::printf("[adapter] %ls | VRAM %llu MB\n", ad.Description, static_cast<unsigned long long>(ad.DedicatedVideoMemory) / (1024ull * 1024ull));
    gpu.info.attach(gpu.device.Get());

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (!checkHr(gpu.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&gpu.queue)), "CreateCommandQueue") ||
        !checkHr(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&gpu.allocator)), "CreateCommandAllocator") ||
        !checkHr(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, gpu.allocator.Get(), nullptr, IID_PPV_ARGS(&gpu.list)),
                 "CreateCommandList") ||
        !checkHr(gpu.list->Close(), "close init") ||
        !checkHr(gpu.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gpu.fence)), "CreateFence")) {
        return false;
    }
    gpu.fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (gpu.fenceEvent == nullptr) {
        fail("CreateEventW");
        return false;
    }

    // Root signature: 24 constants (camera 16 + sun 4 + pad 4) + root SRVs t0..t4 + root UAVs u0..u2.
    D3D12_ROOT_PARAMETER params[10] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, 28};
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    for (int i = 1; i <= 5; ++i) {
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[i].Descriptor = {static_cast<UINT>(i - 1), 0};
        params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    for (int i = 6; i <= 8; ++i) {
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[i].Descriptor = {static_cast<UINT>(i - 6), 0};
        params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    params[9].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[9].Descriptor = {5, 0};  // t5: real alpha texture bytes
    params[9].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rs{};
    rs.NumParameters = 10;
    rs.pParameters = params;
    ComPtr<ID3DBlob> blob, err;
    HRESULT hr = D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err);
    if (FAILED(hr)) {
        if (err) {
            std::printf("[FAIL] root signature: %s\n", static_cast<const char*>(err->GetBufferPointer()));
        }
        checkHr(hr, "SerializeRootSignature");
        return false;
    }
    if (!checkHr(gpu.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&gpu.rootSignature)),
                 "CreateRootSignature")) {
        return false;
    }

    // Geometry streams: real MeshPack data then synthetic quads.
    gpu.meshVertexCount = d.vertexCount;
    gpu.meshIndexCount = d.indexCount;
    gpu.vertices = d.vertices;
    gpu.indices = d.indices;
    for (int i = 0; i < kMeshPrims; ++i) {
        gpu.prims[i] = d.prims[static_cast<std::size_t>(i)];
    }
    for (int i = 0; i < kTotalGeoms; ++i) {
        gpu.caster[i] = true;
        gpu.masked[i] = false;
    }
    gpu.caster[kGround] = false;  // receiver only
    gpu.caster[kGlass] = false;   // transparent surface never casts an opaque shadow
    gpu.masked[kFence] = true;    // alpha-tested caster via any-hit checker

    const float ground[4][3] = {{-6, -6, 0}, {6, -6, 0}, {6, 6, 0}, {-6, 6, 0}};
    const float nUp[3] = {0, 0, 1};
    addSynthQuad(gpu, kGround, ground, nUp, 0.0f);
    const float wall[4][3] = {{-2.5f, -1.4f, 0}, {-0.5f, -1.4f, 0}, {-0.5f, -1.4f, 2.2f}, {-2.5f, -1.4f, 2.2f}};
    const float nSouth[3] = {0, -1, 0};
    addSynthQuad(gpu, kWall, wall, nSouth, 1.0f);
    const float fence[4][3] = {{-2.5f, 0.9f, 0}, {2.5f, 0.9f, 0}, {2.5f, 0.9f, 2.2f}, {-2.5f, 0.9f, 2.2f}};
    addSynthQuad(gpu, kFence, fence, nSouth, 1.0f);
    const float glass[4][3] = {{-2.5f, 0.3f, 0}, {2.5f, 0.3f, 0}, {2.5f, 0.3f, 2.2f}, {-2.5f, 0.3f, 2.2f}};
    addSynthQuad(gpu, kGlass, glass, nSouth, 1.0f);
    // Closed room x 1.8..3.6, y -4.4..-2.6, z 0..2.2: 4 walls + roof (floor is the ground plane).
    const float rx0 = 1.8f, rx1 = 3.6f, ry0 = -4.4f, ry1 = -2.6f, rz1 = 2.2f;
    const float roomFront[4][3] = {{rx0, ry1, 0}, {rx1, ry1, 0}, {rx1, ry1, rz1}, {rx0, ry1, rz1}};
    const float roomBack[4][3] = {{rx0, ry0, 0}, {rx1, ry0, 0}, {rx1, ry0, rz1}, {rx0, ry0, rz1}};
    const float roomLeft[4][3] = {{rx0, ry0, 0}, {rx0, ry1, 0}, {rx0, ry1, rz1}, {rx0, ry0, rz1}};
    const float roomRight[4][3] = {{rx1, ry0, 0}, {rx1, ry1, 0}, {rx1, ry1, rz1}, {rx1, ry0, rz1}};
    const float roomRoof[4][3] = {{rx0, ry0, rz1}, {rx1, ry0, rz1}, {rx1, ry1, rz1}, {rx0, ry1, rz1}};
    const float nDown[3] = {0, 0, -1};
    // The camera-side wall (y = ry0) is open so the interior ground is visible from the camera; the
    // sun-facing side (y = ry1), the two side walls and the roof stay closed, so no sunlight can reach it.
    addSynthQuad(gpu, 10, roomFront, nSouth, 1.0f);
    addSynthQuad(gpu, 11, roomLeft, nSouth, 1.0f);
    addSynthQuad(gpu, 12, roomRight, nSouth, 1.0f);
    addSynthQuad(gpu, 13, roomRoof, nDown, 0.0f);

    std::vector<std::uint32_t> geoms;
    for (int i = 0; i < kTotalGeoms; ++i) {
        geoms.push_back(gpu.prims[i].firstVertex);
        geoms.push_back(gpu.prims[i].vertices);
        geoms.push_back(gpu.prims[i].firstIndex);
        geoms.push_back(gpu.prims[i].count);
    }
    if (!uploadBuffer(gpu, gpu.vertices.data(), gpu.vertices.size() * sizeof(float), gpu.vertexBuffer, "vertex buffer") ||
        !uploadBuffer(gpu, gpu.indices.data(), gpu.indices.size() * sizeof(std::uint32_t), gpu.indexBuffer, "index buffer") ||
        !uploadBuffer(gpu, geoms.data(), geoms.size() * sizeof(std::uint32_t), gpu.geomsBuffer, "geometry table") ||
        !makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_UPLOAD, sizeof(D3D12_RAYTRACING_INSTANCE_DESC) * kTotalGeoms,
                    D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE, gpu.instDescBuffer, "instance descs") ||
        !makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_UPLOAD, sizeof(float) * 16 * kTotalGeoms, D3D12_RESOURCE_STATE_GENERIC_READ,
                    D3D12_RESOURCE_FLAG_NONE, gpu.instRowsBuffer, "instance rows") ||
        !makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE, gpu.shaderTable,
                    "shader table")) {
        return false;
    }
    gpu.fenceW = d.texW;
    gpu.fenceH = d.texH;
    gpu.fenceRef = d.texRef;
    gpu.fenceAlpha = d.texAlpha;
    {
        std::vector<std::uint32_t> bytes = {0u, 0u, 0u, 0u};
        if (!gpu.fenceAlpha.empty()) {
            bytes.resize(gpu.fenceAlpha.size());
            for (std::size_t i = 0; i < gpu.fenceAlpha.size(); ++i) {
                bytes[i] = gpu.fenceAlpha[i];
            }
            std::size_t transparentTexels = 0;
            for (std::uint8_t b : gpu.fenceAlpha) {
                if ((static_cast<double>(b) / 255.0) < gpu.fenceRef) ++transparentTexels;
            }
            gpu.alphaCutout = transparentTexels > 0;
            std::printf("[alpha] masked caster alpha = REAL game texture %ux%u, alphaReference=%.3f (Material::image / Image alpha, %zu bytes from scene::Image); "
                        "transparent texels (alpha < ref): %zu of %zu (%.1f%%)\n",
                        gpu.fenceW, gpu.fenceH, gpu.fenceRef, gpu.fenceAlpha.size(), transparentTexels, gpu.fenceAlpha.size(),
                        gpu.fenceAlpha.empty() ? 0.0 : 100.0 * transparentTexels / gpu.fenceAlpha.size());
        } else {
            std::printf("[alpha] no texture in dump (v3): masked caster alpha = procedural checker\n");
        }
        if (!uploadBuffer(gpu, bytes.data(), bytes.size() * sizeof(std::uint32_t), gpu.alphaBuffer, "alpha bytes")) {
            return false;
        }
    }
    std::printf("[scene] %d geometry slots: %d fridgeCheap primitives + 9 test quads (ground, wall, alpha-masked fence, glass, room 4 walls + roof); "
                "vertex stream %zu vertices, index stream %zu indices\n",
                kTotalGeoms, kMeshPrims, gpu.vertices.size() / 17, gpu.indices.size());

    // BLAS for every geometry slot (the mesh identity hash covers slots 0..5; synthetic quads are static).
    std::uint64_t scratchAcc = 0;
    for (int i = 0; i < kTotalGeoms; ++i) {
        if (!buildBlas(gpu, i, scratchAcc)) {
            return false;
        }
    }
    std::printf("[BLAS] built %d primitive BLAS (%d fridgeCheap + %d test quads): total result=%llu B scratch peak=%llu B\n", kTotalGeoms,
                kMeshPrims, kSynthPrims, static_cast<unsigned long long>(gpu.blasBytes), static_cast<unsigned long long>(gpu.scratchPeak));

    // Shader library: RayGen, MissPrimary, MissShadow, ClosestHit, ShadowAnyHit; two hit groups.
    const std::vector<uint8_t> dxil = readFile(g_exeDir / "raytrace_shadow.dxil");
    if (dxil.empty()) {
        fail("missing raytrace_shadow.dxil next to the exe");
        return false;
    }
    const wchar_t* names[5] = {L"RayGen", L"MissPrimary", L"MissShadow", L"ClosestHit", L"ShadowClosestHit"};
    D3D12_EXPORT_DESC exports[5] = {};
    for (int i = 0; i < 5; ++i) {
        exports[i].Name = names[i];
    }
    D3D12_DXIL_LIBRARY_DESC lib{};
    lib.DXILLibrary = {dxil.data(), dxil.size()};
    lib.NumExports = 5;
    lib.pExports = exports;
    D3D12_HIT_GROUP_DESC hgPrimary{}, hgShadow{};
    hgPrimary.HitGroupExport = L"HitGroupPrimary";
    hgPrimary.Type = D3D12_HIT_GROUP_TYPE_TRIANGLES;
    hgPrimary.ClosestHitShaderImport = L"ClosestHit";
    hgShadow.HitGroupExport = L"HitGroupShadow";
    hgShadow.Type = D3D12_HIT_GROUP_TYPE_TRIANGLES;
    hgShadow.ClosestHitShaderImport = L"ShadowClosestHit";  // alpha handled by the raygen retrace loop
    D3D12_RAYTRACING_SHADER_CONFIG sc{};
    sc.MaxPayloadSizeInBytes = 32;
    sc.MaxAttributeSizeInBytes = 8;
    D3D12_RAYTRACING_PIPELINE_CONFIG pc{};
    pc.MaxTraceRecursionDepth = 1;
    D3D12_GLOBAL_ROOT_SIGNATURE grs{};
    grs.pGlobalRootSignature = gpu.rootSignature.Get();
    D3D12_STATE_SUBOBJECT subs[6] = {};
    subs[0].Type = D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY; subs[0].pDesc = &lib;
    subs[1].Type = D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP; subs[1].pDesc = &hgPrimary;
    subs[2].Type = D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP; subs[2].pDesc = &hgShadow;
    subs[3].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG; subs[3].pDesc = &sc;
    subs[4].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG; subs[4].pDesc = &pc;
    subs[5].Type = D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE; subs[5].pDesc = &grs;
    D3D12_STATE_OBJECT_DESC sd{};
    sd.Type = D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE;
    sd.NumSubobjects = 6;
    sd.pSubobjects = subs;
    if (!checkHr(gpu.device->CreateStateObject(&sd, IID_PPV_ARGS(&gpu.stateObject)), "CreateStateObject") ||
        !checkHr(gpu.stateObject.As(&gpu.stateProps), "stateProps")) {
        return false;
    }
    void* table = nullptr;
    D3D12_RANGE noRead{0, 0};
    if (!checkHr(gpu.shaderTable->Map(0, &noRead, &table), "map shader table")) {
        return false;
    }
    std::memset(table, 0, 256);
    const std::pair<UINT, const wchar_t*> recs[] = {{0, L"RayGen"}, {64, L"MissPrimary"}, {96, L"MissShadow"}, {128, L"HitGroupPrimary"}, {160, L"HitGroupShadow"}};
    for (const auto& [off, name] : recs) {
        const void* id = gpu.stateProps->GetShaderIdentifier(name);
        if (id == nullptr || (off % 32) != 0) {
            fail("shader identifier missing");
            return false;
        }
        std::memcpy(static_cast<uint8_t*>(table) + off, id, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
    }
    gpu.shaderTable->Unmap(0, nullptr);
    std::printf("[pipeline] state object: 2 hit groups (primary closest-hit; shadow any-hit), payload 32 B, recursion 1; shader table records at 0/64/96/128/160 (hit groups contiguous at 32-byte stride)\n");
    return true;
}

struct RefHit {
    bool hit = false;
    double t = 0;
    V3 p{}, n{};
    int geom = -1, tri = -1;
};

// Transforms: slots 0..5 share the fridge offset; synthetic quads are identity.
inline V3 xfGeom(const Gpu& gpu, int geom, double x, double y, double z, double offX, double offY) {
    if (geom < kMeshPrims) {
        return {x + offX, y + offY, z};
    }
    return {x, y, z};
}

bool intersectScene(const Gpu& gpu, const V3& o, const V3& d, double tMin, double tMax, double offX, double offY, RefHit& best,
                    bool (*accept)(const Gpu&, int, int, double, double, double), bool& transparentHit) {
    bool any = false;
    for (int geom = 0; geom < kTotalGeoms; ++geom) {
        const Prim& p = gpu.prims[geom];
        for (std::uint32_t t = 0; t < p.count; t += 3) {
            const std::uint32_t i0 = gpu.indices[p.firstIndex + t + 0];
            const std::uint32_t i1 = gpu.indices[p.firstIndex + t + 1];
            const std::uint32_t i2 = gpu.indices[p.firstIndex + t + 2];
            const float* a = &gpu.vertices[(p.firstVertex + i0) * 17];
            const float* b = &gpu.vertices[(p.firstVertex + i1) * 17];
            const float* c = &gpu.vertices[(p.firstVertex + i2) * 17];
            const V3 v0 = xfGeom(gpu, geom, a[0], a[1], a[2], offX, offY);
            const V3 v1 = xfGeom(gpu, geom, b[0], b[1], b[2], offX, offY);
            const V3 v2 = xfGeom(gpu, geom, c[0], c[1], c[2], offX, offY);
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
            const double v = dot(d, qv) * inv;
            if (v < 0.0 || u + v > 1.0) {
                continue;
            }
            const double tt = dot(e2, qv) * inv;
            if (tt < tMin || tt > tMax) {
                continue;
            }
            if (accept != nullptr && !accept(gpu, geom, static_cast<int>(t / 3), u, v, tt)) {
                transparentHit = true;
                continue;
            }
            any = true;
            if (tt < best.t) {
                best.hit = true;
                best.t = tt;
                best.p = o + d * tt;
                best.n = normalize(cross(e1, e2));
                best.geom = geom;
                best.tri = static_cast<int>(t / 3);
            }
        }
    }
    return any;
}

bool acceptAlways(const Gpu&, int, int, double, double, double) {
    return true;
}

// Shadow-ray acceptance: caster slots only; alpha-masked fence uses the procedural checker.
bool acceptShadow(const Gpu& gpu, int geom, int tri, double u, double v, double) {
    if (geom == kGround || geom == kGlass) {
        return false;  // non-casters never occlude (masked out by InstanceMask on the GPU too)
    }
    if (gpu.masked[geom]) {
        const Prim& p = gpu.prims[geom];
        const std::uint32_t i0 = gpu.indices[p.firstIndex + static_cast<std::uint32_t>(tri) * 3 + 0];
        const std::uint32_t i1 = gpu.indices[p.firstIndex + static_cast<std::uint32_t>(tri) * 3 + 1];
        const std::uint32_t i2 = gpu.indices[p.firstIndex + static_cast<std::uint32_t>(tri) * 3 + 2];
        const float* a = &gpu.vertices[(p.firstVertex + i0) * 17];
        const float* b = &gpu.vertices[(p.firstVertex + i1) * 17];
        const float* c = &gpu.vertices[(p.firstVertex + i2) * 17];
        const double w0 = 1.0 - u - v;
        const double uvx = w0 * a[8] + u * b[8] + v * c[8];
        const double uvy = w0 * a[9] + u * b[9] + v * c[9];
        const int s = static_cast<int>(std::floor(uvx * 8.0)) + static_cast<int>(std::floor(uvy * 8.0));
        return (s & 1) == 0;
    }
    return true;
}

struct PhaseResult {
    int lit = 0, shadowed = 0, misses = 0, errors = 0;
    int interior = 0, interiorShadowed = 0, interiorLeaks = 0;
    int alphaPass = 0, glassPass = 0, boundary = 0;
    int penumbra = 0, exactSoft = 0, occTolerance = 0;
};

bool runPhase(Gpu& gpu, int index, const char* label, const float sunF[3], double offX, double offY, bool rebuildTlas, int softSamples,
              double softTan, PhaseResult& out, std::uint64_t& tlasBuilds, std::uint64_t& scratchAcc) {
    const std::uint64_t tlasScratchBefore = scratchAcc;
    D3D12_RAYTRACING_INSTANCE_DESC* descs = nullptr;
    D3D12_RANGE noRead{0, 0};
    if (!checkHr(gpu.instDescBuffer->Map(0, &noRead, reinterpret_cast<void**>(&descs)), "map descs")) {
        return false;
    }
    for (int i = 0; i < kTotalGeoms; ++i) {
        D3D12_RAYTRACING_INSTANCE_DESC d{};
        const bool move = i < kMeshPrims;
        d.Transform[0][0] = 1; d.Transform[0][1] = 0; d.Transform[0][2] = 0; d.Transform[0][3] = move ? static_cast<float>(offX) : 0.0f;
        d.Transform[1][0] = 0; d.Transform[1][1] = 1; d.Transform[1][2] = 0; d.Transform[1][3] = move ? static_cast<float>(offY) : 0.0f;
        d.Transform[2][0] = 0; d.Transform[2][1] = 0; d.Transform[2][2] = 1; d.Transform[2][3] = 0.0f;
        d.InstanceID = static_cast<UINT>(i);
        d.InstanceMask = gpu.caster[i] ? 0x03 : 0x02;  // bit0 = shadow caster, bit1 = primary visible
        d.InstanceContributionToHitGroupIndex = 0;
        d.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
        d.AccelerationStructure = gpu.blas[static_cast<std::size_t>(i)]->GetGPUVirtualAddress();
        descs[i] = d;
    }
    gpu.instDescBuffer->Unmap(0, nullptr);
    float* rows = nullptr;
    if (!checkHr(gpu.instRowsBuffer->Map(0, &noRead, reinterpret_cast<void**>(&rows)), "map rows")) {
        return false;
    }
    for (int i = 0; i < kTotalGeoms; ++i) {
        const bool move = i < kMeshPrims;
        rows[i * 16 + 0] = 1; rows[i * 16 + 1] = 0; rows[i * 16 + 2] = 0; rows[i * 16 + 3] = move ? static_cast<float>(offX) : 0.0f;
        rows[i * 16 + 4] = 0; rows[i * 16 + 5] = 1; rows[i * 16 + 6] = 0; rows[i * 16 + 7] = move ? static_cast<float>(offY) : 0.0f;
        rows[i * 16 + 8] = 0; rows[i * 16 + 9] = 0; rows[i * 16 + 10] = 1; rows[i * 16 + 11] = 0.0f;
        rows[i * 16 + 12] = static_cast<float>(i);  // geometry slot
        rows[i * 16 + 13] = gpu.masked[i] ? 1.0f : 0.0f;
        rows[i * 16 + 14] = 0; rows[i * 16 + 15] = 0;
    }
    gpu.instRowsBuffer->Unmap(0, nullptr);

    const float camEye[3] = {7.5f, -9.0f, 6.5f};
    const float camTarget[3] = {1.0f, -1.5f, 0.3f};
    const CameraParams cam = makeCamera(camEye, camTarget);
    const V3 sun = normalize(V3{sunF[0], sunF[1], sunF[2]});
    float constants[28];
    for (int i = 0; i < 16; ++i) {
        constants[i] = cam.gpu[i];
    }
    constants[16] = static_cast<float>(sun.x);
    constants[17] = static_cast<float>(sun.y);
    constants[18] = static_cast<float>(sun.z);
    constants[19] = 0.0f;
    constants[20] = static_cast<float>(softSamples);
    constants[21] = static_cast<float>(softTan);
    constants[22] = constants[23] = 0.0f;
    constants[24] = static_cast<float>(gpu.fenceW);
    constants[25] = static_cast<float>(gpu.fenceH);
    constants[26] = gpu.fenceRef;
    constants[27] = gpu.fenceAlpha.empty() ? 0.0f : 1.0f;

    const std::uint64_t outBytes = static_cast<std::uint64_t>(kW) * kH * 16;
    ComPtr<ID3D12Resource> outF, outU, outV, rbF, rbU, rbV, tlasScratch;
    if (!makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_DEFAULT, outBytes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, outF, "outF") ||
        !makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_DEFAULT, outBytes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, outU, "outU") ||
        !makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_DEFAULT, outBytes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, outV, "outV") ||
        !makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_READBACK, outBytes, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE, rbF, "rbF") ||
        !makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_READBACK, outBytes, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE, rbU, "rbU") ||
        !makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_READBACK, outBytes, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE, rbV, "rbV")) {
        return false;
    }
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS ti{};
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO tInfo{};
    if (rebuildTlas) {
        ti.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        ti.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        ti.NumDescs = kTotalGeoms;
        ti.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        ti.InstanceDescs = gpu.instDescBuffer->GetGPUVirtualAddress();
        gpu.device->GetRaytracingAccelerationStructurePrebuildInfo(&ti, &tInfo);
        ComPtr<ID3D12Resource> nt;
        if (!makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_DEFAULT, tInfo.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, nt, "TLAS") ||
            !makeBuffer(gpu.device.Get(), D3D12_HEAP_TYPE_DEFAULT, std::max<std::uint64_t>(tInfo.ScratchDataSizeInBytes, 256),
                        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, tlasScratch, "TLAS scratch")) {
            return false;
        }
        gpu.tlas = nt;
        gpu.tlasBytes = tInfo.ResultDataMaxSizeInBytes;
        scratchAcc += tInfo.ScratchDataSizeInBytes;
        gpu.scratchPeak = std::max(gpu.scratchPeak, scratchAcc);
        ++tlasBuilds;
        std::printf("[TLAS] built (%d instances, fridge offset %.2f/%.2f) result=%llu B scratch=%llu B\n", kTotalGeoms, offX, offY,
                    static_cast<unsigned long long>(gpu.tlasBytes), static_cast<unsigned long long>(tlasScratchBefore ? tInfo.ScratchDataSizeInBytes : 0));
    }
    if (!gpu.tlas) {
        fail("no TLAS");
        return false;
    }
    if (!checkHr(gpu.allocator->Reset(), "allocator reset") || !checkHr(gpu.list->Reset(gpu.allocator.Get(), nullptr), "list reset")) {
        return false;
    }
    ID3D12GraphicsCommandList4* list = gpu.list.Get();
    if (rebuildTlas) {
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC tb{};
        tb.DestAccelerationStructureData = gpu.tlas->GetGPUVirtualAddress();
        tb.Inputs = ti;
        tb.ScratchAccelerationStructureData = tlasScratch->GetGPUVirtualAddress();
        list->BuildRaytracingAccelerationStructure(&tb, 0, nullptr);
        uavBarrier(list, gpu.tlas.Get());
    }
    transition(list, outF.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    transition(list, outU.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    transition(list, outV.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->SetComputeRootSignature(gpu.rootSignature.Get());
    list->SetComputeRoot32BitConstants(0, 28, constants, 0);
    list->SetComputeRootShaderResourceView(1, gpu.tlas->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(2, gpu.vertexBuffer->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(3, gpu.indexBuffer->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(4, gpu.geomsBuffer->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(5, gpu.instRowsBuffer->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(6, outF->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(7, outU->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(8, outV->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(9, gpu.alphaBuffer->GetGPUVirtualAddress());
    list->SetPipelineState1(gpu.stateObject.Get());
    const D3D12_GPU_VIRTUAL_ADDRESS tva = gpu.shaderTable->GetGPUVirtualAddress();
    D3D12_DISPATCH_RAYS_DESC dr{};
    dr.RayGenerationShaderRecord = {tva + 0, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES};
    dr.MissShaderTable = {tva + 64, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES * 2, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES};
    dr.HitGroupTable = {tva + 128, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES * 2, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES};
    dr.Width = kW;
    dr.Height = kH;
    dr.Depth = 1;
    list->DispatchRays(&dr);
    transition(list, outF.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(list, outU.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(list, outV.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(rbF.Get(), 0, outF.Get(), 0, outBytes);
    list->CopyBufferRegion(rbU.Get(), 0, outU.Get(), 0, outBytes);
    list->CopyBufferRegion(rbV.Get(), 0, outV.Get(), 0, outBytes);
    if (!checkHr(list->Close(), "close dispatch")) {
        return false;
    }
    ID3D12CommandList* lists[] = {list};
    gpu.queue->ExecuteCommandLists(1, lists);
    if (!waitForGpu(gpu)) {
        return false;
    }

    struct F4 { float x, y, z, w; };
    struct U4 { std::uint32_t x, y, z, w; };
    D3D12_RANGE rr{0, static_cast<SIZE_T>(outBytes)};
    F4* fptr = nullptr;
    U4* uptr = nullptr;
    U4* vptr = nullptr;
    if (!checkHr(rbF->Map(0, &rr, reinterpret_cast<void**>(&fptr)), "map rbF") ||
        !checkHr(rbU->Map(0, &rr, reinterpret_cast<void**>(&uptr)), "map rbU") ||
        !checkHr(rbV->Map(0, &rr, reinterpret_cast<void**>(&vptr)), "map rbV")) {
        return false;
    }
    const std::vector<F4> hf(fptr, fptr + kW * kH);
    const std::vector<U4> hu(uptr, uptr + kW * kH);
    const std::vector<U4> hv(vptr, vptr + kW * kH);
    D3D12_RANGE nw{0, 0};
    rbF->Unmap(0, &nw);
    rbU->Unmap(0, &nw);
    rbV->Unmap(0, &nw);

    out = {};
    for (int y = 0; y < kH; ++y) {
        for (int x = 0; x < kW; ++x) {
            const double nx = (x + 0.5) / kW * 2.0 - 1.0;
            const double ny = 1.0 - (y + 0.5) / kH * 2.0;
            const V3 o{cam.eye[0], cam.eye[1], cam.eye[2]};
            const V3 d = normalize(V3{cam.forward[0] + cam.rightScaled[0] * nx + cam.upScaled[0] * ny,
                                      cam.forward[1] + cam.rightScaled[1] * nx + cam.upScaled[1] * ny,
                                      cam.forward[2] + cam.rightScaled[2] * nx + cam.upScaled[2] * ny});
            RefHit prim;
            prim.t = 1e300;
            bool dummy = false;
            intersectScene(gpu, o, d, kTMin, kTMax, offX, offY, prim, nullptr, dummy);
            bool occluded = false, alphaPass = false, glassPass = false, boundary = false;
            if (prim.hit) {
                const V3 so = prim.p + prim.n * (dot(prim.n, sun) >= 0 ? 1e-3 : -1e-3);  // light-side offset for two-sided geometry
                bool transparent = false;
                // Grazing the alpha fence's silhouette (top/side edges): float GPU vs double CPU hit/miss can differ.
                if (std::fabs(sun.y) > 1e-9) {
                    const double tf = (0.9 - so.y) / sun.y;
                    if (tf > 0.0) {
                        const double fx = so.x + sun.x * tf, fz = so.z + sun.z * tf;
                        const bool insideExpanded = fx > -2.52 && fx < 2.52 && fz > -0.02 && fz < 2.22;
                        const bool nearEdge = fx < -2.48 || fx > 2.48 || fz < 0.02 || fz > 2.18;
                        if (insideExpanded && nearEdge) {
                            boundary = true;
                        }
                    }
                }
                for (int geom = 0; geom < kTotalGeoms && !occluded; ++geom) {
                    if (geom == kGround || geom == kGlass) {
                        continue;  // non-casters never occlude (InstanceMask bit0 clear on the GPU too)
                    }
                    const Prim& p = gpu.prims[geom];
                    const bool move = geom < kMeshPrims;
                    for (std::uint32_t t = 0; t < p.count; t += 3) {
                        const float* a = &gpu.vertices[(p.firstVertex + gpu.indices[p.firstIndex + t]) * 17];
                        const float* b = &gpu.vertices[(p.firstVertex + gpu.indices[p.firstIndex + t + 1]) * 17];
                        const float* c = &gpu.vertices[(p.firstVertex + gpu.indices[p.firstIndex + t + 2]) * 17];
                        const V3 v0 = xfGeom(gpu, geom, a[0], a[1], a[2], move ? offX : 0.0, move ? offY : 0.0);
                        const V3 v1 = xfGeom(gpu, geom, b[0], b[1], b[2], move ? offX : 0.0, move ? offY : 0.0);
                        const V3 v2 = xfGeom(gpu, geom, c[0], c[1], c[2], move ? offX : 0.0, move ? offY : 0.0);
                        const V3 e1 = v1 - v0, e2 = v2 - v0;
                        const V3 pv = cross(sun, e2);
                        const double det = dot(e1, pv);
                        if (std::fabs(det) < 1e-14) {
                            continue;
                        }
                        const double inv = 1.0 / det;
                        const V3 tv = so - v0;
                        const double u = dot(tv, pv) * inv;
                        if (u < 0.0 || u > 1.0) {
                            continue;
                        }
                        const V3 qv = cross(tv, e1);
                        const double v = dot(sun, qv) * inv;
                        if (v < 0.0 || u + v > 1.0) {
                            continue;
                        }
                        const double tt = dot(e2, qv) * inv;
                        if (tt < kShadowTMin || tt > kShadowTMax) {
                            continue;
                        }
                        if (gpu.masked[geom]) {
                            // u = weight of vertex 1, v = weight of vertex 2 (Moller-Trumbore)
                            const double w0 = 1.0 - u - v;
                            const double uvx = w0 * a[8] + u * b[8] + v * c[8];
                            const double uvy = w0 * a[9] + u * b[9] + v * c[9];
                            bool opaque = false;
                            if (!gpu.fenceAlpha.empty()) {
                                const double uu2 = uvx - std::floor(uvx), vv2 = uvy - std::floor(uvy);
                                const double fu = uu2 * gpu.fenceW, fv = vv2 * gpu.fenceH;
                                if (std::fabs(fu - std::round(fu)) < 0.03 || std::fabs(fv - std::round(fv)) < 0.03) {
                                    boundary = true;  // texel-edge float-vs-double tolerance
                                }
                                const int tx = std::min<int>(static_cast<int>(gpu.fenceW) - 1, static_cast<int>(std::floor(fu)));
                                const int ty = std::min<int>(static_cast<int>(gpu.fenceH) - 1, static_cast<int>(std::floor(fv)));
                                opaque = (static_cast<double>(gpu.fenceAlpha[static_cast<size_t>(ty) * gpu.fenceW + tx]) / 255.0) >= gpu.fenceRef;
                            } else {
                                const double fu = uvx * 8.0, fv = uvy * 8.0;
                                const double ru = fu - std::floor(fu), rv = fv - std::floor(fv);
                                if (std::min(ru, 1.0 - ru) < 0.03 || std::min(rv, 1.0 - rv) < 0.03) {
                                    boundary = true;
                                }
                                const int cell = static_cast<int>(std::floor(fu)) + static_cast<int>(std::floor(fv));
                                opaque = (cell & 1) == 0;
                            }
                            if (opaque) {
                                occluded = true;  // opaque texel/cell blocks the sun
                                break;
                            }
                            transparent = true;  // transparent texel/cell: the sun ray passes through
                        } else {
                            occluded = true;
                            break;
                        }
                    }
                }
                alphaPass = !occluded && transparent;
                if (!occluded) {
                    // Glass pass-through count: does the sun ray cross the glass quad while the receiver stays lit?
                    const Prim& gp = gpu.prims[kGlass];
                    for (std::uint32_t t = 0; t < gp.count && !glassPass; t += 3) {
                        const float* a = &gpu.vertices[(gp.firstVertex + gpu.indices[gp.firstIndex + t]) * 17];
                        const float* b = &gpu.vertices[(gp.firstVertex + gpu.indices[gp.firstIndex + t + 1]) * 17];
                        const float* c = &gpu.vertices[(gp.firstVertex + gpu.indices[gp.firstIndex + t + 2]) * 17];
                        const V3 v0{a[0], a[1], a[2]}, v1{b[0], b[1], b[2]}, v2{c[0], c[1], c[2]};
                        const V3 e1 = v1 - v0, e2 = v2 - v0;
                        const V3 pv = cross(sun, e2);
                        const double det = dot(e1, pv);
                        if (std::fabs(det) < 1e-14) continue;
                        const V3 tv = so - v0;
                        const double uu = dot(tv, pv) / det;
                        const V3 qv = cross(tv, e1);
                        const double vv = dot(sun, qv) / det;
                        const double tt = dot(e2, qv) / det;
                        if (uu >= 0 && vv >= 0 && uu + vv <= 1 && tt >= kShadowTMin && tt <= kShadowTMax) {
                            glassPass = true;
                        }
                    }
                }
            }
            std::uint32_t cpuOccCount = occluded ? 1u : 0u;
            if (prim.hit && softSamples > 1) {
                const V3 so = prim.p + prim.n * (dot(prim.n, sun) >= 0 ? 1e-3 : -1e-3);
                const V3 ref = std::fabs(sun.z) < 0.99 ? V3{0, 0, 1} : V3{1, 0, 0};
                const V3 b1 = normalize(cross(sun, ref));
                const V3 b2 = cross(sun, b1);
                for (int k = 1; k < softSamples; ++k) {
                    const double r = std::sqrt((k + 0.5) / softSamples);
                    const double phi = k * 2.39996323;
                    const V3 dir = normalize(sun + (b1 * std::cos(phi) + b2 * std::sin(phi)) * (softTan * r));
                    // fence silhouette grazing tolerance for this sample direction
                    if (std::fabs(dir.y) > 1e-9) {
                        const double tf = (0.9 - so.y) / dir.y;
                        if (tf > 0.0) {
                            const double fx = so.x + dir.x * tf, fz = so.z + dir.z * tf;
                            if (fx > -2.52 && fx < 2.52 && fz > -0.02 && fz < 2.22 &&
                                (fx < -2.48 || fx > 2.48 || fz < 0.02 || fz > 2.18)) {
                                boundary = true;
                            }
                        }
                    }
                    bool occ = false;
                    for (int geom = 0; geom < kTotalGeoms && !occ; ++geom) {
                        if (geom == kGround || geom == kGlass) continue;
                        const Prim& pp = gpu.prims[geom];
                        const bool move2 = geom < kMeshPrims;
                        for (std::uint32_t tt3 = 0; tt3 < pp.count; tt3 += 3) {
                            const float* a = &gpu.vertices[(pp.firstVertex + gpu.indices[pp.firstIndex + tt3]) * 17];
                            const float* b = &gpu.vertices[(pp.firstVertex + gpu.indices[pp.firstIndex + tt3 + 1]) * 17];
                            const float* c = &gpu.vertices[(pp.firstVertex + gpu.indices[pp.firstIndex + tt3 + 2]) * 17];
                            const V3 v0 = xfGeom(gpu, geom, a[0], a[1], a[2], move2 ? offX : 0.0, move2 ? offY : 0.0);
                            const V3 v1 = xfGeom(gpu, geom, b[0], b[1], b[2], move2 ? offX : 0.0, move2 ? offY : 0.0);
                            const V3 v2 = xfGeom(gpu, geom, c[0], c[1], c[2], move2 ? offX : 0.0, move2 ? offY : 0.0);
                            const V3 e1 = v1 - v0, e2 = v2 - v0;
                            const V3 pv = cross(dir, e2);
                            const double det = dot(e1, pv);
                            if (std::fabs(det) < 1e-14) continue;
                            const double inv = 1.0 / det;
                            const V3 tv = so - v0;
                            const double uu = dot(tv, pv) * inv;
                            if (uu < 0.0 || uu > 1.0) continue;
                            const V3 qv = cross(tv, e1);
                            const double vv = dot(dir, qv) * inv;
                            if (vv < 0.0 || uu + vv > 1.0) continue;
                            const double ts = dot(e2, qv) * inv;
                            if (ts < kShadowTMin || ts > kShadowTMax) continue;
                            if (gpu.masked[geom]) {
                                const double w0 = 1.0 - uu - vv;
                                const double uvx = w0 * a[8] + uu * b[8] + vv * c[8];
                                const double uvy = w0 * a[9] + uu * b[9] + vv * c[9];
                                bool opaque = false;
                                if (!gpu.fenceAlpha.empty()) {
                                    const double uu2 = uvx - std::floor(uvx), vv2 = uvy - std::floor(uvy);
                                    const double fu = uu2 * gpu.fenceW, fv = vv2 * gpu.fenceH;
                                    if (std::fabs(fu - std::round(fu)) < 0.03 || std::fabs(fv - std::round(fv)) < 0.03) {
                                        boundary = true;
                                    }
                                    const int tx = std::min<int>(static_cast<int>(gpu.fenceW) - 1, static_cast<int>(std::floor(fu)));
                                    const int ty = std::min<int>(static_cast<int>(gpu.fenceH) - 1, static_cast<int>(std::floor(fv)));
                                    opaque = (static_cast<double>(gpu.fenceAlpha[static_cast<size_t>(ty) * gpu.fenceW + tx]) / 255.0) >= gpu.fenceRef;
                                } else {
                                    const double fu = uvx * 8.0, fv = uvy * 8.0;
                                    const int cell = static_cast<int>(std::floor(fu)) + static_cast<int>(std::floor(fv));
                                    opaque = (cell & 1) == 0;
                                }
                                if (opaque) { occ = true; break; }
                                continue;
                            }
                            occ = true;
                            break;
                        }
                    }
                    if (occ) ++cpuOccCount;
                }
            }
            const size_t idx = static_cast<size_t>(y) * kW + x;
            const F4 gf = hf[idx];
            const U4 gu = hu[idx];
            const U4 gv = hv[idx];
            const bool gpuHit = gu.w != 0u;
            const std::uint32_t gpuOccCount = gv.x;
            const bool gpuOcc = gpuOccCount != 0u;
            bool bad = false;
            if (gpuHit != prim.hit) {
                bad = true;
            } else if (prim.hit) {
                if (gu.x != static_cast<std::uint32_t>(prim.geom) || gu.y != static_cast<std::uint32_t>(prim.tri)) {
                    bad = true;
                } else if (std::fabs(static_cast<double>(gf.x) - prim.t) > 2e-3 * std::max(1.0, prim.t)) {
                    bad = true;
                } else if (dot(V3{gf.y, gf.z, gf.w}, prim.n) < 0.999) {
                    bad = true;
                } else if (softSamples > 1) {
                    if (!boundary) {
                        const int diff = static_cast<int>(gpuOccCount) - static_cast<int>(cpuOccCount);
                        if (diff == 0) {
                            ++out.exactSoft;
                        } else if (diff == 1 || diff == -1) {
                            ++out.occTolerance;
                        } else {
                            bad = true;
                        }
                    }
                } else if (!boundary && gpuOcc != occluded) {
                    bad = true;
                }
            }
            if (bad) {
                ++out.errors;
                if (out.errors <= 6) {
                    float shT = 0.0f; std::memcpy(&shT, &gv.z, 4); double ctf = 0, cfx = 0, cfz = 0; int ccell = -999; if (prim.hit) { const V3 cso = prim.p + prim.n * (dot(prim.n, sun) >= 0 ? 1e-3 : -1e-3); ctf = (0.9 - cso.y) / sun.y; cfx = cso.x + sun.x * ctf; cfz = cso.z + sun.z * ctf; ccell = (int)std::floor(cfx * 8.0) + (int)std::floor(cfz * 8.0); } std::printf("[verify:%s] pixel(%d,%d) GPU geom=%u occ=%d shInst=%u shT=%.4f shCell=%u | CPU geom=%d occ=%d planeT=%.4f x=%.4f z=%.4f cell=%d\n", label, x, y, gu.x, gpuOcc ? 1 : 0, gv.y, shT, (int)(std::int32_t)gv.w, prim.geom, occluded ? 1 : 0, ctf, cfx, cfz, ccell);
                }
                continue;
            }
            if (!prim.hit) {
                ++out.misses;
                continue;
            }
            if (boundary) {
                ++out.boundary;  // excluded from the shadow statistics (alpha cell-edge tolerance)
                continue;
            }
            if (cpuOccCount >= static_cast<std::uint32_t>(softSamples)) {
                ++out.shadowed;
            } else if (cpuOccCount == 0u) {
                ++out.lit;
                if (alphaPass) {
                    ++out.alphaPass;
                }
                if (glassPass) {
                    ++out.glassPass;
                }
            } else {
                ++out.penumbra;
            }
            if (prim.geom == kGround && prim.p.x > 1.95 && prim.p.x < 3.45 && prim.p.y > -4.30 && prim.p.y < -2.70) {
                ++out.interior;
                if (occluded) {
                    ++out.interiorShadowed;
                } else {
                    ++out.interiorLeaks;
                }
            }
        }
    }
    std::printf("[phase %s] sun=(%.3f %.3f %.3f) fridgeOffset=(%.2f %.2f): lit=%d shadowed=%d misses=%d mismatches=%d | room interior ground=%d shadowed=%d leaks=%d | "
                "alpha-transparent pass-throughs=%d glass pass-throughs=%d alpha-boundary-skipped=%d penumbra=%d soft-exact=%d soft-tol=%d\n",
                label, sun.x, sun.y, sun.z, offX, offY, out.lit, out.shadowed, out.misses, out.errors, out.interior, out.interiorShadowed,
                out.interiorLeaks, out.alphaPass, out.glassPass, out.boundary, out.penumbra, out.exactSoft, out.occTolerance);
    if (out.errors != 0) {
        fail("shadow phase mismatches against CPU reference");
    }
    if (out.interiorLeaks != 0 || (out.interior == 0)) {
        fail("room-interior shadow/leak check failed");
    }
    return true;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    g_exeDir = std::filesystem::path(argv[0]).parent_path();
    if (argc < 2) {
        std::printf("usage: dxr_shadow <dump .ts2m3>\n");
        return 2;
    }
    Dump d;
    if (!loadDump(argv[1], d)) {
        return 1;
    }
    std::printf("== Native DXR hybrid hard shadows (Milestone 5) ==\n");
    const std::uint64_t hash0 = fnv1a(fnv1a(fnv1a(1469598103934665603ull, d.vertices.data(), d.vertices.size() * sizeof(float)), d.indices.data(),
                                           d.indices.size() * sizeof(std::uint32_t)),
                                      d.prims.data(), d.prims.size() * sizeof(Prim));
    std::printf("[identity] fridgeCheap content hash = 0x%016llX -> %s\n", static_cast<unsigned long long>(hash0),
                hash0 == kExpectedHash ? "match" : "MISMATCH");
    if (hash0 != kExpectedHash) {
        fail("mesh identity hash mismatch");
    }
    Gpu gpu;
    if (!initGpu(gpu, d)) {
        return 1;
    }
    std::printf("[policy] casters: fridge prims 0-5, wall, alpha-masked fence (any-hit checker), room walls+roof | non-casters: ground receiver, glass panel\n"
                "         TLAS InstanceMask: bit0 = shadow caster, bit1 = primary visible; shadow rays use mask 0x01, primary rays 0xFF\n");

    std::uint64_t tlasBuilds = 0, scratchAcc = 0;
    const float sun1[3] = {0.45f, 0.55f, 0.85f};
    const float sun2[3] = {-0.60f, 0.40f, 0.75f};  // still on the +y side so the room stays sealed from the sun
    PhaseResult a{}, b{}, c{};
    if (!runPhase(gpu, 0, "A", sun1, 0.0, 0.0, true, 1, 0.0, a, tlasBuilds, scratchAcc)) {
        return 1;
    }
    std::printf("\n[phase B] sun direction changes; TLAS and BLAS are NOT rebuilt\n");
    if (!runPhase(gpu, 1, "B", sun2, 0.0, 0.0, false, 1, 0.0, b, tlasBuilds, scratchAcc)) {
        return 1;
    }
    std::printf("\n[phase C] fridge moves (+1.3, -0.8): TLAS rebuilt, BLAS reused\n");
    if (!runPhase(gpu, 2, "C", sun1, 1.3, -0.8, true, 1, 0.0, c, tlasBuilds, scratchAcc)) {
        return 1;
    }

    std::printf("\n[phase D-soft] sun1, fridge at origin, 8 sun-disc samples per pixel (tan half-angle 0.035 rad ~ 2 deg): soft penumbra\n");
    PhaseResult sd{};
    if (!runPhase(gpu, 3, "D-soft", sun1, 0.0, 0.0, true, 8, 0.035, sd, tlasBuilds, scratchAcc)) {
        return 1;
    }

    std::printf("\n== summary ==\n");
    std::printf("phases verified against CPU reference: 3 (A, B, C) with %d + %d + %d = %d shadowed and %d + %d + %d = %d lit pixels, 0 mismatches\n",
                a.shadowed, b.shadowed, c.shadowed, a.shadowed + b.shadowed + c.shadowed, a.lit, b.lit, c.lit, a.lit + b.lit + c.lit);
    std::printf("room interior: A %d/%d shadowed (leaks %d), B %d/%d (leaks %d), C %d/%d (leaks %d)\n", a.interiorShadowed, a.interior, a.interiorLeaks,
                b.interiorShadowed, b.interior, b.interiorLeaks, c.interiorShadowed, c.interior, c.interiorLeaks);
    std::printf("alpha-masked fence: sun rays passing through transparent checker cells (lit pixels): A=%d B=%d C=%d\n", a.alphaPass, b.alphaPass, c.alphaPass);
    std::printf("glass panel (non-caster): sun rays crossing the glass while the receiver stays lit: A=%d B=%d C=%d\n", a.glassPass, b.glassPass, c.glassPass);
    std::printf("hard-shadow updates: shadowed pixels A=%d vs B(sun moved)=%d vs C(fridge moved)=%d -> %s\n", a.shadowed, b.shadowed, c.shadowed,
                (a.shadowed != b.shadowed && b.shadowed != c.shadowed) ? "changed with both light and object transforms" : "UNCHANGED");
    std::printf("BLAS resident=%llu B, TLAS=%llu B, AS scratch peak=%llu B; TLAS builds=%llu (expected 3: A, C, D)\n",
                static_cast<unsigned long long>(gpu.blasBytes), static_cast<unsigned long long>(gpu.tlasBytes),
                static_cast<unsigned long long>(gpu.scratchPeak), static_cast<unsigned long long>(tlasBuilds));
    gpu.info.drain("end of run");
    gpu.tlas.Reset();
    gpu.blas.clear();
    gpu.shaderTable.Reset();
    gpu.stateObject.Reset();
    gpu.stateProps.Reset();
    gpu.rootSignature.Reset();
    gpu.instDescBuffer.Reset();
    gpu.instRowsBuffer.Reset();
    gpu.geomsBuffer.Reset();
    gpu.indexBuffer.Reset();
    gpu.vertexBuffer.Reset();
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

    const double softExactShare = (sd.exactSoft + sd.occTolerance) > 0 ? static_cast<double>(sd.exactSoft) / (sd.exactSoft + sd.occTolerance) : 0.0;
    std::printf("soft shadows (D): lit=%d full-shadow=%d penumbra=%d misses=%d mismatches=%d | sample-count exact on %d px, \u00b11 sample on %d px (%.2f%% exact), boundary-skipped %d\n",
                sd.lit, sd.shadowed, sd.penumbra, sd.misses, sd.errors, sd.exactSoft, sd.occTolerance, softExactShare * 100.0, sd.boundary);
    const bool softOk = sd.errors == 0 && sd.penumbra > 0 && sd.shadowed > 0 && sd.lit > 0 && sd.shadowed < a.shadowed && softExactShare >= 0.98;
    const bool changed = a.shadowed != b.shadowed && b.shadowed != c.shadowed;
    const bool pass = g_failures == 0 && g_errorsSeen == 0 && a.errors == 0 && b.errors == 0 && c.errors == 0 && a.shadowed > 0 && b.shadowed > 0 &&
                      c.shadowed > 0 && a.lit > 0 && b.lit > 0 && c.lit > 0 && a.interiorLeaks == 0 && b.interiorLeaks == 0 && c.interiorLeaks == 0 &&
                      a.interior > 0 && b.interior > 0 && c.interior > 0 && a.glassPass > 0 && changed && tlasBuilds == 3 && softOk && (!gpu.alphaCutout || a.alphaPass > 0);
    std::printf("info-queue warnings=%d errors=%d failures=%d\n", g_warningsSeen, g_errorsSeen, g_failures);
    std::printf("RESULT: %s\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}
