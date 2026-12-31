// Milestone 3: native D3D12 raster ingestion of real NeoTS2 MeshPack data (from tools/mesh_ingest).
//
// For every primitive of the model the tool clears an offscreen RGBA8 target, draws only that
// primitive's triangles with an exact per-primitive tint through the vertex layout
// (POSITION f32x3 @0, NORMAL f32x3 @12, stride 68 bytes = kVertexFloats * 4) and the FrameView
// view-projection matrix, reads the target back and checks:
//   * every triangle whose projected centroid is comfortably inside a pixel hits that pixel with
//     the primitive's exact tint (position / transform / projection / vertex indexing correct),
//   * every primitive covers at least one pixel (no unexplained geometry loss),
//   * coverage under CULL_BACK vs CULL_FRONT measures the winding convention of the game's meshes
//     in D3D12 render-target space (front faces clockwise or counter-clockwise).
// A tint-coloured composite is written as a BMP for visual comparison.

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

void writeBmp24(const std::filesystem::path& path, UINT width, UINT height, const std::vector<uint8_t>& rgba) {
    const UINT rowBytes = ((width * 3 + 3) / 4) * 4;
    std::vector<uint8_t> pixels(static_cast<size_t>(rowBytes) * height, 0);
    for (UINT y = 0; y < height; ++y) {
        const UINT dstRow = height - 1 - y;
        for (UINT x = 0; x < width; ++x) {
            const size_t src = (static_cast<size_t>(y) * width + x) * 4;
            const size_t dst = static_cast<size_t>(dstRow) * rowBytes + x * 3;
            pixels[dst + 0] = rgba[src + 2];
            pixels[dst + 1] = rgba[src + 1];
            pixels[dst + 2] = rgba[src + 0];
        }
    }
    uint8_t header[54] = {};
    header[0] = 'B';
    header[1] = 'M';
    const uint32_t fileSize = 54 + static_cast<uint32_t>(pixels.size());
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
    const uint32_t pixelBytes = static_cast<uint32_t>(pixels.size());
    std::memcpy(header + 34, &pixelBytes, 4);
    std::ofstream out(path, std::ios::binary);
    if (!out) {
        fail("could not open BMP output path");
        return;
    }
    out.write(reinterpret_cast<const char*>(header), sizeof(header));
    out.write(reinterpret_cast<const char*>(pixels.data()), static_cast<std::streamsize>(pixels.size()));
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
        fail("dump file magic/version mismatch");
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
        fail("unexpected kVertexFloats (expected 17)");
        return false;
    }
    d.prims.resize(d.primCount);
    take(d.prims.data(), d.prims.size() * sizeof(Prim));
    d.vertices.resize(static_cast<std::size_t>(d.vertexCount) * d.vertexFloats);
    take(d.vertices.data(), d.vertices.size() * sizeof(float));
    d.indices.resize(d.indexCount);
    take(d.indices.data(), d.indices.size() * sizeof(std::uint32_t));
    if (off != bytes.size()) {
        std::printf("[warn] dump has %zu trailing bytes\n", bytes.size() - off);
    }
    return true;
}

struct Gpu {
    ComPtr<IDXGIFactory6> factory;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    HANDLE fenceEvent = nullptr;
    UINT64 fenceValue = 0;
    ComPtr<ID3D12RootSignature> rootSignature;
    ComPtr<ID3D12PipelineState> psoNone, psoCullBack, psoCullFront;
    ComPtr<ID3D12Resource> target;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    ComPtr<ID3D12Resource> readback;
    ComPtr<ID3D12Resource> vertexBuffer;
    ComPtr<ID3D12Resource> indexBuffer;
    UINT vertexCount = 0;
    UINT indexCount = 0;
    UINT64 readbackBytes = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    D3D12_RESOURCE_STATES targetState = D3D12_RESOURCE_STATE_COMMON;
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
            fail("timed out waiting for the GPU fence");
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
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    list->ResourceBarrier(1, &barrier);
}

bool uploadBuffer(Gpu& gpu, const void* data, std::size_t bytes, D3D12_RESOURCE_FLAGS flags, ComPtr<ID3D12Resource>& out,
                  const char* what) {
    D3D12_HEAP_PROPERTIES defaultHeap{};
    defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = (bytes + 15) & ~std::size_t(15);
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc = {1, 0};
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    if (!checkHr(gpu.device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                     IID_PPV_ARGS(&out)),
                 what)) {
        return false;
    }
    D3D12_HEAP_PROPERTIES uploadHeap{};
    uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
    desc.Width = (bytes + 15) & ~std::size_t(15);
    ComPtr<ID3D12Resource> staging;
    if (!checkHr(gpu.device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                     IID_PPV_ARGS(&staging)),
                 "staging buffer")) {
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
    transition(gpu.list.Get(), out.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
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
                 "EnumAdapterByGpuPreference(0)")) {
        return false;
    }
    DXGI_ADAPTER_DESC1 desc{};
    gpu.adapter->GetDesc1(&desc);
    std::printf("[adapter] %ls | Vendor 0x%04X Device 0x%04X | VRAM %llu MB\n", desc.Description, desc.VendorId, desc.DeviceId,
                static_cast<unsigned long long>(desc.DedicatedVideoMemory) / (1024ull * 1024ull));
    if (!checkHr(D3D12CreateDevice(gpu.adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&gpu.device)), "D3D12CreateDevice")) {
        return false;
    }
    gpu.info.attach(gpu.device.Get());

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (!checkHr(gpu.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&gpu.queue)), "CreateCommandQueue") ||
        !checkHr(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&gpu.allocator)), "CreateCommandAllocator") ||
        !checkHr(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, gpu.allocator.Get(), nullptr, IID_PPV_ARGS(&gpu.list)),
                 "CreateCommandList") ||
        !checkHr(gpu.list->Close(), "list->Close(initial)") ||
        !checkHr(gpu.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gpu.fence)), "CreateFence")) {
        return false;
    }
    gpu.fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (gpu.fenceEvent == nullptr) {
        fail("CreateEventW");
        return false;
    }

    D3D12_ROOT_PARAMETER params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, 16};
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = {1, 0, 4};
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rs{};
    rs.NumParameters = 2;
    rs.pParameters = params;
    rs.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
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

    const std::vector<uint8_t> vs = readFile(g_exeDir / "mesh_raster_vs.dxil");
    const std::vector<uint8_t> ps = readFile(g_exeDir / "mesh_raster_ps.dxil");
    if (vs.empty() || ps.empty()) {
        fail("missing mesh_raster vs/ps dxil next to the exe");
        return false;
    }
    D3D12_INPUT_ELEMENT_DESC layout[2] = {};
    layout[0].SemanticName = "POSITION";
    layout[0].Format = DXGI_FORMAT_R32G32B32_FLOAT;
    layout[0].InputSlot = 0;
    layout[0].AlignedByteOffset = 0;
    layout[1].SemanticName = "NORMAL";
    layout[1].Format = DXGI_FORMAT_R32G32B32_FLOAT;
    layout[1].InputSlot = 0;
    layout[1].AlignedByteOffset = 12;

    auto makePso = [&](D3D12_CULL_MODE cull, ComPtr<ID3D12PipelineState>& out) -> bool {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
        pso.pRootSignature = gpu.rootSignature.Get();
        pso.VS = {vs.data(), vs.size()};
        pso.PS = {ps.data(), ps.size()};
        pso.BlendState.RenderTarget[0].BlendEnable = FALSE;
        pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pso.SampleMask = UINT_MAX;
        pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pso.RasterizerState.CullMode = cull;
        pso.RasterizerState.FrontCounterClockwise = FALSE;  // D3D12 default: clockwise = front
        pso.RasterizerState.DepthClipEnable = TRUE;
        pso.DepthStencilState.DepthEnable = FALSE;
        pso.DepthStencilState.StencilEnable = FALSE;
        pso.InputLayout = {layout, 2};
        pso.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
        pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pso.NumRenderTargets = 1;
        pso.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        pso.DSVFormat = DXGI_FORMAT_UNKNOWN;
        pso.SampleDesc = {1, 0};
        return checkHr(gpu.device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&out)), "CreateGraphicsPipelineState");
    };
    if (!makePso(D3D12_CULL_MODE_NONE, gpu.psoNone) || !makePso(D3D12_CULL_MODE_BACK, gpu.psoCullBack) ||
        !makePso(D3D12_CULL_MODE_FRONT, gpu.psoCullFront)) {
        gpu.info.drain("pipeline creation");
        return false;
    }

    D3D12_HEAP_PROPERTIES defaultHeap{};
    defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC tex{};
    tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    tex.Width = d.width;
    tex.Height = d.height;
    tex.DepthOrArraySize = 1;
    tex.MipLevels = 1;
    tex.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    tex.SampleDesc = {1, 0};
    tex.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    tex.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    D3D12_CLEAR_VALUE clearValue{};
    clearValue.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    std::memcpy(clearValue.Color, clear, sizeof(clear));
    if (!checkHr(gpu.device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &tex, D3D12_RESOURCE_STATE_COMMON, &clearValue,
                                                     IID_PPV_ARGS(&gpu.target)),
                 "CreateCommittedResource(target)")) {
        return false;
    }
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heapDesc.NumDescriptors = 1;
    if (!checkHr(gpu.device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&gpu.rtvHeap)), "CreateDescriptorHeap(RTV)")) {
        return false;
    }
    gpu.device->CreateRenderTargetView(gpu.target.Get(), nullptr, gpu.rtvHeap->GetCPUDescriptorHandleForHeapStart());

    D3D12_RESOURCE_DESC rbTex = tex;
    rbTex.Flags = D3D12_RESOURCE_FLAG_NONE;
    gpu.device->GetCopyableFootprints(&rbTex, 0, 1, 0, &gpu.footprint, nullptr, nullptr, &gpu.readbackBytes);
    D3D12_HEAP_PROPERTIES readbackHeap{};
    readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rb{};
    rb.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rb.Width = gpu.readbackBytes;
    rb.Height = 1;
    rb.DepthOrArraySize = 1;
    rb.MipLevels = 1;
    rb.Format = DXGI_FORMAT_UNKNOWN;
    rb.SampleDesc = {1, 0};
    rb.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (!checkHr(gpu.device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &rb, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                     IID_PPV_ARGS(&gpu.readback)),
                 "CreateCommittedResource(readback)")) {
        return false;
    }
    return true;
}

struct RenderResult {
    std::vector<uint8_t> rgba;
    std::uint64_t covered = 0;
};

bool renderPrim(Gpu& gpu, ID3D12PipelineState* pso, const Dump& d, const Prim& p, const std::uint8_t tint[3], RenderResult& out) {
    if (!checkHr(gpu.allocator->Reset(), "allocator->Reset") || !checkHr(gpu.list->Reset(gpu.allocator.Get(), nullptr), "list->Reset")) {
        return false;
    }
    ID3D12GraphicsCommandList* list = gpu.list.Get();
    if (gpu.targetState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
        transition(list, gpu.target.Get(), gpu.targetState, D3D12_RESOURCE_STATE_RENDER_TARGET);
        gpu.targetState = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = gpu.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(d.width), static_cast<float>(d.height), 0.0f, 1.0f};
    D3D12_RECT sc{0, 0, static_cast<LONG>(d.width), static_cast<LONG>(d.height)};
    list->RSSetViewports(1, &vp);
    list->RSSetScissorRects(1, &sc);
    const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    list->ClearRenderTargetView(rtv, clear, 0, nullptr);
    list->SetGraphicsRootSignature(gpu.rootSignature.Get());
    list->SetPipelineState(pso);
    list->SetGraphicsRoot32BitConstants(0, 16, d.vp, 0);
    const float tintFloat[4] = {tint[0] / 255.0f, tint[1] / 255.0f, tint[2] / 255.0f, 1.0f};
    list->SetGraphicsRoot32BitConstants(1, 4, tintFloat, 0);
    D3D12_VERTEX_BUFFER_VIEW vb{};
    vb.BufferLocation = gpu.vertexBuffer->GetGPUVirtualAddress();
    vb.SizeInBytes = gpu.vertexCount * 17 * sizeof(float);
    vb.StrideInBytes = 17 * sizeof(float);
    D3D12_INDEX_BUFFER_VIEW ib{};
    ib.BufferLocation = gpu.indexBuffer->GetGPUVirtualAddress();
    ib.SizeInBytes = gpu.indexCount * sizeof(std::uint32_t);
    ib.Format = DXGI_FORMAT_R32_UINT;
    list->IASetVertexBuffers(0, 1, &vb);
    list->IASetIndexBuffer(&ib);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawIndexedInstanced(p.count, 1, p.firstIndex, static_cast<INT>(p.firstVertex), 0);
    transition(list, gpu.target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    gpu.targetState = D3D12_RESOURCE_STATE_COPY_SOURCE;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = gpu.target.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = gpu.readback.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = gpu.footprint;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    if (!checkHr(list->Close(), "list->Close")) {
        return false;
    }
    ID3D12CommandList* lists[] = {list};
    gpu.queue->ExecuteCommandLists(1, lists);
    if (!waitForGpu(gpu)) {
        return false;
    }
    uint8_t* data = nullptr;
    D3D12_RANGE readRange{0, static_cast<SIZE_T>(gpu.readbackBytes)};
    if (!checkHr(gpu.readback->Map(0, &readRange, reinterpret_cast<void**>(&data)), "readback->Map")) {
        return false;
    }
    out.rgba.assign(static_cast<size_t>(d.width) * d.height * 4, 0);
    out.covered = 0;
    for (UINT y = 0; y < d.height; ++y) {
        const uint8_t* row = data + static_cast<size_t>(y) * gpu.footprint.Footprint.RowPitch;
        std::memcpy(out.rgba.data() + static_cast<size_t>(y) * d.width * 4, row, static_cast<size_t>(d.width) * 4);
        for (UINT x = 0; x < d.width; ++x) {
            if (row[x * 4 + 0] != 0 || row[x * 4 + 1] != 0 || row[x * 4 + 2] != 0) {
                ++out.covered;
            }
        }
    }
    D3D12_RANGE noWrite{0, 0};
    gpu.readback->Unmap(0, &noWrite);
    return true;
}

struct VerifyStats {
    int tested = 0, hits = 0, mismatches = 0, tiny = 0, behindOrOut = 0;
};

void verifyPrimitive(const Dump& d, const Prim& p, const std::vector<uint8_t>& rgba, const std::uint8_t tint[3], int primIndex,
                     VerifyStats& stats) {
    const int W = static_cast<int>(d.width), H = static_cast<int>(d.height);
    for (std::uint32_t t = 0; t < p.count; t += 3) {
        const std::uint32_t idx[3] = {d.indices[p.firstIndex + t], d.indices[p.firstIndex + t + 1], d.indices[p.firstIndex + t + 2]};
        double px[3], py[3];
        bool ok = true;
        for (int i = 0; i < 3 && ok; ++i) {
            const std::uint32_t vi = p.firstVertex + idx[i];
            const float* v = &d.vertices[static_cast<size_t>(vi) * d.vertexFloats];
            const double x = v[0], y = v[1], z = v[2];
            const double clip[4] = {d.vp[0] * x + d.vp[1] * y + d.vp[2] * z + d.vp[3],
                                    d.vp[4] * x + d.vp[5] * y + d.vp[6] * z + d.vp[7],
                                    d.vp[8] * x + d.vp[9] * y + d.vp[10] * z + d.vp[11],
                                    d.vp[12] * x + d.vp[13] * y + d.vp[14] * z + d.vp[15]};
            if (clip[3] <= 0.0) {
                ok = false;
                break;
            }
            const double ndcX = clip[0] / clip[3], ndcY = clip[1] / clip[3], ndcZ = clip[2] / clip[3];
            if (ndcZ < 0.0 || ndcZ > 1.0) {
                ok = false;
                break;
            }
            px[i] = (ndcX * 0.5 + 0.5) * W;
            py[i] = (1.0 - (ndcY * 0.5 + 0.5)) * H;
        }
        if (!ok) {
            ++stats.behindOrOut;
            continue;
        }
        const double area = 0.5 * std::fabs((px[1] - px[0]) * (py[2] - py[0]) - (px[2] - px[0]) * (py[1] - py[0]));
        const double e0 = std::hypot(px[1] - px[0], py[1] - py[0]);
        const double e1 = std::hypot(px[2] - px[1], py[2] - py[1]);
        const double e2 = std::hypot(px[0] - px[2], py[0] - py[2]);
        const double perimeter = e0 + e1 + e2;
        if (area < 25.0 || perimeter <= 0.0 || (2.0 * area / perimeter) < 1.5) {
            ++stats.tiny;
            continue;
        }
        const double cx = (px[0] + px[1] + px[2]) / 3.0, cy = (py[0] + py[1] + py[2]) / 3.0;
        const int ix = static_cast<int>(std::floor(cx)), iy = static_cast<int>(std::floor(cy));
        if (ix < 0 || ix >= W || iy < 0 || iy >= H) {
            ++stats.behindOrOut;
            continue;
        }
        ++stats.tested;
        const uint8_t* pixel = &rgba[(static_cast<size_t>(iy) * W + ix) * 4];
        if (pixel[0] == tint[0] && pixel[1] == tint[1] && pixel[2] == tint[2] && pixel[3] == 255) {
            ++stats.hits;
        } else {
            ++stats.mismatches;
            if (stats.mismatches <= 4) {
                std::printf("[verify] prim %d triangle %u centroid pixel (%d,%d) got (%u,%u,%u,%u) want (%u,%u,%u,255)\n", primIndex, t / 3, ix,
                            iy, pixel[0], pixel[1], pixel[2], pixel[3], tint[0], tint[1], tint[2]);
            }
        }
    }
}

bool readDumpAndRender(const std::filesystem::path& dumpPath, const std::filesystem::path& outDir, int width, int height) {
    Dump d;
    if (!loadDump(dumpPath, d)) {
        return false;
    }
    if (width > 0 && height > 0) {
        d.width = static_cast<std::uint32_t>(width);
        d.height = static_cast<std::uint32_t>(height);
    }
    std::printf("== Native D3D12 mesh ingestion (Milestone 3) ==\n");
    std::printf("dump: %s -> %u vertices (%u floats each), %u indices, %u primitives, target %ux%u\n", dumpPath.string().c_str(),
                d.vertexCount, d.vertexFloats, d.indexCount, d.primCount, d.width, d.height);
    std::printf("[dump] bounds low=(%.4f %.4f %.4f) high=(%.4f %.4f %.4f) eye=(%.3f %.3f %.3f) target=(%.3f %.3f %.3f)\n", d.low[0], d.low[1],
                d.low[2], d.high[0], d.high[1], d.high[2], d.eye[0], d.eye[1], d.eye[2], d.target[0], d.target[1], d.target[2]);
    std::printf("[dump] viewProjection (row-major, FrameView::make):\n");
    for (int r = 0; r < 4; ++r) {
        std::printf("  [%8.4f %8.4f %8.4f %8.4f]\n", d.vp[r * 4 + 0], d.vp[r * 4 + 1], d.vp[r * 4 + 2], d.vp[r * 4 + 3]);
    }
    if (d.primCount > 28) {
        fail("too many primitives for the tint scheme");
        return false;
    }

    Gpu gpu;
    if (!initGpu(gpu, d)) {
        return false;
    }
    if (!uploadBuffer(gpu, d.vertices.data(), d.vertices.size() * sizeof(float), D3D12_RESOURCE_FLAG_NONE, gpu.vertexBuffer, "vertex buffer") ||
        !uploadBuffer(gpu, d.indices.data(), d.indices.size() * sizeof(std::uint32_t), D3D12_RESOURCE_FLAG_NONE, gpu.indexBuffer, "index buffer")) {
        return false;
    }
    gpu.vertexCount = d.vertexCount;
    gpu.indexCount = d.indexCount;
    std::printf("[upload] vertex buffer %u x %u bytes (stride 68: POSITION f32x3 @0, NORMAL f32x3 @12), index buffer %u x 4 bytes R32_UINT\n",
                d.vertexCount, 17, d.indexCount);

    std::vector<uint8_t> composite(static_cast<size_t>(d.width) * d.height * 4, 0);
    for (size_t i = 0; i < composite.size(); i += 4) {
        composite[i + 3] = 255;
    }
    VerifyStats total;
    std::uint64_t coveredNone = 0, coveredBack = 0, coveredFront = 0;
    std::vector<std::uint64_t> coveredPerPrim;
    for (std::uint32_t k = 0; k < d.primCount; ++k) {
        const Prim& p = d.prims[k];
        const std::uint8_t tint[3] = {static_cast<std::uint8_t>(24 + 8 * k), 204, static_cast<std::uint8_t>(255 - (24 + 8 * k))};
        RenderResult rr;
        if (!renderPrim(gpu, gpu.psoNone.Get(), d, p, tint, rr)) {
            return false;
        }
        VerifyStats st;
        verifyPrimitive(d, p, rr.rgba, tint, static_cast<int>(k), st);
        total.tested += st.tested;
        total.hits += st.hits;
        total.mismatches += st.mismatches;
        total.tiny += st.tiny;
        total.behindOrOut += st.behindOrOut;
        coveredNone += rr.covered;
        coveredPerPrim.push_back(rr.covered);
        std::printf("[prim %u] material=%d verts=%u tris=%u covered=%llu centroid-tested=%d hits=%d mismatches=%d skipped(tiny/behind)=%d/%d tint=(%u,%u,%u)\n", k,
                    static_cast<int>(p.material), p.vertices, p.count / 3, static_cast<unsigned long long>(rr.covered), st.tested, st.hits,
                    st.mismatches, st.tiny, st.behindOrOut, tint[0], tint[1], tint[2]);
        if (rr.covered == 0) {
            fail("primitive drew no pixels");
        }
        for (UINT y = 0; y < d.height; ++y) {
            for (UINT x = 0; x < d.width; ++x) {
                const size_t o = (static_cast<size_t>(y) * d.width + x) * 4;
                if (rr.rgba[o] || rr.rgba[o + 1] || rr.rgba[o + 2]) {
                    composite[o] = rr.rgba[o];
                    composite[o + 1] = rr.rgba[o + 1];
                    composite[o + 2] = rr.rgba[o + 2];
                }
            }
        }
    }

    // Winding measurement: CULL_BACK keeps clockwise (D3D default front) triangles, CULL_FRONT the rest.
    for (int mode = 0; mode < 2; ++mode) {
        std::uint64_t covered = 0;
        for (std::uint32_t k = 0; k < d.primCount; ++k) {
            const std::uint8_t tint[3] = {24, 204, 31};
            RenderResult rr;
            if (!renderPrim(gpu, mode == 0 ? gpu.psoCullBack.Get() : gpu.psoCullFront.Get(), d, d.prims[k], tint, rr)) {
                return false;
            }
            covered += rr.covered;
        }
        (mode == 0 ? coveredBack : coveredFront) = covered;
    }

    writeBmp24(outDir / "mesh_tint.bmp", d.width, d.height, composite);
    std::printf("[output] wrote %s\n", (outDir / "mesh_tint.bmp").string().c_str());
    std::printf("[verify] triangles with centroid tested=%d hits=%d mismatches=%d skipped(tiny=%d behind/out=%d)\n", total.tested, total.hits,
                total.mismatches, total.tiny, total.behindOrOut);
    if (total.mismatches != 0) {
        fail("centroid verification mismatches");
    }
    if (total.tested == 0) {
        fail("no triangle centroid could be verified");
    }
    std::printf("[winding] coverage: CULL_NONE=%llu  CULL_BACK(keeps CW)=%llu  CULL_FRONT(keeps CCW)=%llu\n",
                static_cast<unsigned long long>(coveredNone), static_cast<unsigned long long>(coveredBack),
                static_cast<unsigned long long>(coveredFront));
    if (coveredBack > coveredFront) {
        std::printf("[winding] verdict: the model's front faces are CLOCKWISE in render-target space under FrameView::make — D3D12 default "
                    "(FrontCounterClockwise=FALSE) keeps them; no winding flip needed in the native pipeline\n");
    } else {
        std::printf("[winding] verdict: the model's front faces are COUNTER-CLOCKWISE under FrameView::make — use FrontCounterClockwise=TRUE "
                    "(or flip index order) in the native pipeline\n");
    }

    gpu.info.drain("end of run");
    gpu.readback.Reset();
    gpu.rtvHeap.Reset();
    gpu.target.Reset();
    gpu.psoNone.Reset();
    gpu.psoCullBack.Reset();
    gpu.psoCullFront.Reset();
    gpu.rootSignature.Reset();
    gpu.vertexBuffer.Reset();
    gpu.indexBuffer.Reset();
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
    std::printf("[summary] info-queue warnings=%d errors=%d failures=%d\n", g_warningsSeen, g_errorsSeen, g_failures);
    const bool pass = g_failures == 0 && g_errorsSeen == 0 && total.mismatches == 0 && total.tested > 0;
    std::printf("RESULT: %s\n", pass ? "PASS" : "FAIL");
    return pass;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    g_exeDir = std::filesystem::path(argv[0]).parent_path();
    if (argc < 2) {
        std::printf("usage: dxr_mesh <dump .ts2m3> [--out <dir>] [--width N --height N]\n");
        return 2;
    }
    std::filesystem::path dumpPath = argv[1];
    std::filesystem::path outDir = g_exeDir;
    int width = 0, height = 0;
    for (int i = 2; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if (arg == L"--out" && i + 1 < argc) {
            outDir = argv[++i];
        } else if (arg == L"--width" && i + 1 < argc) {
            width = static_cast<int>(std::wcstol(argv[++i], nullptr, 10));
        } else if (arg == L"--height" && i + 1 < argc) {
            height = static_cast<int>(std::wcstol(argv[++i], nullptr, 10));
        }
    }
    std::error_code ec;
    std::filesystem::create_directories(outDir, ec);
    return readDumpAndRender(dumpPath, outDir, width, height) ? 0 : 1;
}
