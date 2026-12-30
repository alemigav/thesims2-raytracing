// Milestone 2: native D3D12 presentation prototype on an SDL-created Win32 window.
//
// SDL provides the window and events only. A native D3D12 device, direct queue, DXGI flip-model
// swapchain (CreateSwapChainForHwnd on the documented HWND property), command list, fence, RTVs
// and a raster pipeline own the frame and presentation. SDL GPU is never initialised or claimed
// for this window.
//
// The scripted run exercises: initial present, window resize, minimise (presenting skipped),
// restore, fullscreen enter, fullscreen leave, clean shutdown. On the first frame after each
// state the back buffer is copied to a readback buffer and verified pixel-by-pixel against the
// analytic pattern the shader draws (deterministic).

#include <SDL3/SDL.h>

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

constexpr UINT kBufferCount = 2;
constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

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

const char* removedReasonText(HRESULT reason) {
    switch (reason) {
    case S_OK: return "S_OK (no device removal)";
    case DXGI_ERROR_DEVICE_HUNG: return "DXGI_ERROR_DEVICE_HUNG";
    case DXGI_ERROR_DEVICE_REMOVED: return "DXGI_ERROR_DEVICE_REMOVED";
    case DXGI_ERROR_DEVICE_RESET: return "DXGI_ERROR_DEVICE_RESET";
    case DXGI_ERROR_DRIVER_INTERNAL_ERROR: return "DXGI_ERROR_DRIVER_INTERNAL_ERROR";
    case E_OUTOFMEMORY: return "E_OUTOFMEMORY";
    default: return "OTHER";
    }
}

void reportDeviceRemoval(ID3D12Device* device, const char* context) {
    if (device == nullptr) {
        return;
    }
    const HRESULT reason = device->GetDeviceRemovedReason();
    std::printf("[device] %s: GetDeviceRemovedReason = 0x%08lX (%s)\n", context, static_cast<unsigned long>(reason),
                removedReasonText(reason));
    if (reason != S_OK) {
        ++g_failures;
    }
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

// Evaluates the pattern the pixel shader draws. Mirrors fullscreen.hlsl.
struct ExpectedPixel {
    uint8_t r, g, b;
    bool exact;     // marker colours must match exactly; gradient allows +-1
    bool boundary;  // pixel centre sits on a threshold; any class is accepted
};

ExpectedPixel expectedPattern(double u, double v) {
    double r = u, g = v, b = 0.25;
    bool exact = false;
    const double d = std::sqrt((u - 0.5) * (u - 0.5) + (v - 0.5) * (v - 0.5));
    const double cx = std::fabs(u - 0.5), cy = std::fabs(v - 0.5);
    const bool boundary = std::fabs(d - 0.05) < 1e-4 || std::fabs(cx - 0.003) < 1e-4 || std::fabs(cy - 0.003) < 1e-4;
    if (d < 0.05) {
        r = 0.0; g = 0.8; b = 0.0; exact = true;
    }
    if (cx < 0.003 || cy < 0.003) {
        r = 1.0; g = 1.0; b = 1.0; exact = true;
    }
    auto toByte = [](double value) -> uint8_t {
        const double scaled = std::clamp(value, 0.0, 1.0) * 255.0;
        return static_cast<uint8_t>(std::llround(scaled));
    };
    return {toByte(r), toByte(g), toByte(b), exact, boundary};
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
    ComPtr<IDXGISwapChain4> swapchain;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    UINT rtvDescriptorSize = 0;
    ComPtr<ID3D12RootSignature> rootSignature;
    ComPtr<ID3D12PipelineState> pipeline;
    InfoQueue info;
    UINT width = 0;
    UINT height = 0;
    bool adapterMatchedMonitor = false;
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
    return true;
}

void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    list->ResourceBarrier(1, &barrier);
}

bool createRtvHeap(Gpu& gpu) {
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heapDesc.NumDescriptors = kBufferCount;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (!checkHr(gpu.device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&gpu.rtvHeap)), "CreateDescriptorHeap(RTV)")) {
        return false;
    }
    gpu.rtvDescriptorSize = gpu.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    return true;
}

bool createRtvViews(Gpu& gpu) {
    D3D12_CPU_DESCRIPTOR_HANDLE handle = gpu.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < kBufferCount; ++i) {
        ComPtr<ID3D12Resource> buffer;
        if (!checkHr(gpu.swapchain->GetBuffer(i, IID_PPV_ARGS(&buffer)), "swapchain->GetBuffer")) {
            return false;
        }
        gpu.device->CreateRenderTargetView(buffer.Get(), nullptr, handle);
        handle.ptr += gpu.rtvDescriptorSize;
    }
    return true;
}

bool initGpu(Gpu& gpu, HWND hwnd, UINT width, UINT height) {
    // Debug layer, GPU-based validation and DRED before device creation.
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
    } else {
        std::printf("[debug] D3D12 debug layer NOT available\n");
    }

    checkHr(CreateDXGIFactory2(0, IID_PPV_ARGS(&gpu.factory)), "CreateDXGIFactory2");

    // Adapter must be the one that owns the monitor the SDL window is on (prompt 20.4).
    const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> candidate;
        if (gpu.factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&candidate)) ==
            DXGI_ERROR_NOT_FOUND) {
            break;
        }
        DXGI_ADAPTER_DESC1 desc{};
        candidate->GetDesc1(&desc);
        bool ownsMonitor = false;
        for (UINT o = 0;; ++o) {
            ComPtr<IDXGIOutput> output;
            if (candidate->EnumOutputs(o, &output) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            DXGI_OUTPUT_DESC outputDesc{};
            if (SUCCEEDED(output->GetDesc(&outputDesc)) && outputDesc.Monitor == monitor) {
                ownsMonitor = true;
                std::printf("[adapter] [%u] %ls | Vendor 0x%04X Device 0x%04X | VRAM %llu MB | owns window monitor=%s\n", i,
                            desc.Description, desc.VendorId, desc.DeviceId,
                            static_cast<unsigned long long>(desc.DedicatedVideoMemory) / (1024ull * 1024ull),
                            ownsMonitor ? "yes" : "no");
                break;
            }
        }
        if (!ownsMonitor) {
            std::printf("[adapter] [%u] %ls | Vendor 0x%04X Device 0x%04X | VRAM %llu MB | owns window monitor=no\n", i, desc.Description,
                        desc.VendorId, desc.DeviceId,
                        static_cast<unsigned long long>(desc.DedicatedVideoMemory) / (1024ull * 1024ull));
        }
        if (ownsMonitor && !gpu.adapter) {
            gpu.adapter = candidate;
            gpu.adapterMatchedMonitor = true;
        }
    }
    if (!gpu.adapter) {
        fail("no DXGI adapter owns the monitor of the SDL window");
        return false;
    }
    if (!checkHr(D3D12CreateDevice(gpu.adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&gpu.device)), "D3D12CreateDevice")) {
        return false;
    }
    gpu.info.attach(gpu.device.Get());

    // SDL's GPU backend is deliberately not used (no SDL_CreateGPUDevice / SDL_ClaimWindowForGPUDevice).
    std::printf("[sdl] no SDL GPU device created; SDL owns the window and events, D3D12/DXGI owns presentation\n");

    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (!checkHr(gpu.device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&gpu.queue)), "CreateCommandQueue")) {
        return false;
    }
    if (!checkHr(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&gpu.allocator)), "CreateCommandAllocator")) {
        return false;
    }
    if (!checkHr(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, gpu.allocator.Get(), nullptr, IID_PPV_ARGS(&gpu.list)),
                 "CreateCommandList")) {
        return false;
    }
    checkHr(gpu.list->Close(), "list->Close (initial)");
    if (!checkHr(gpu.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gpu.fence)), "CreateFence")) {
        return false;
    }
    gpu.fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (gpu.fenceEvent == nullptr) {
        fail("CreateEventW");
        return false;
    }

    DXGI_SWAP_CHAIN_DESC1 scDesc{};
    scDesc.Width = width;
    scDesc.Height = height;
    scDesc.Format = kFormat;
    scDesc.Stereo = FALSE;
    scDesc.SampleDesc = {1, 0};
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.BufferCount = kBufferCount;
    scDesc.Scaling = DXGI_SCALING_STRETCH;
    scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scDesc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
    scDesc.Flags = 0;
    ComPtr<IDXGISwapChain1> swapchain1;
    HRESULT hr = gpu.factory->CreateSwapChainForHwnd(gpu.queue.Get(), hwnd, &scDesc, nullptr, nullptr, &swapchain1);
    if (!checkHr(hr, "CreateSwapChainForHwnd")) {
        return false;
    }
    if (!checkHr(swapchain1.As(&gpu.swapchain), "QI IDXGISwapChain4")) {
        return false;
    }
    gpu.factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    gpu.width = width;
    gpu.height = height;
    std::printf("[swapchain] flip-discard, %u buffers, %ux%u, format R8G8B8A8_UNORM, created on SDL HWND\n", kBufferCount, width, height);

    if (!createRtvHeap(gpu) || !createRtvViews(gpu)) {
        return false;
    }

    // Root signature: two root constants (target size) for the pixel shader.
    D3D12_ROOT_PARAMETER param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    param.Constants.ShaderRegister = 0;
    param.Constants.RegisterSpace = 0;
    param.Constants.Num32BitValues = 2;
    param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = 1;
    rsDesc.pParameters = &param;
    rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    ComPtr<ID3DBlob> blob, errorBlob;
    hr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errorBlob);
    if (FAILED(hr)) {
        if (errorBlob) {
            std::printf("[FAIL] D3D12SerializeRootSignature: %s\n", static_cast<const char*>(errorBlob->GetBufferPointer()));
        }
        checkHr(hr, "D3D12SerializeRootSignature");
        return false;
    }
    if (!checkHr(gpu.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&gpu.rootSignature)),
                 "CreateRootSignature")) {
        return false;
    }

    const std::filesystem::path exeDir = std::filesystem::path(SDL_GetBasePath() ? SDL_GetBasePath() : ".");
    const std::vector<uint8_t> vs = readFile(exeDir / "fullscreen_vs.dxil");
    const std::vector<uint8_t> ps = readFile(exeDir / "fullscreen_ps.dxil");
    if (vs.empty() || ps.empty()) {
        std::printf("[FAIL] missing compiled shaders next to the exe (%s)\n", exeDir.string().c_str());
        ++g_failures;
        return false;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = gpu.rootSignature.Get();
    psoDesc.VS = {vs.data(), vs.size()};
    psoDesc.PS = {ps.data(), ps.size()};
    psoDesc.BlendState.RenderTarget[0].BlendEnable = FALSE;
    psoDesc.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE;
    psoDesc.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_ZERO;
    psoDesc.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
    psoDesc.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
    psoDesc.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;
    psoDesc.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
    psoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    psoDesc.SampleMask = UINT_MAX;
    psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    psoDesc.RasterizerState.DepthClipEnable = FALSE;
    psoDesc.DepthStencilState.DepthEnable = FALSE;
    psoDesc.DepthStencilState.StencilEnable = FALSE;
    psoDesc.InputLayout = {nullptr, 0};
    psoDesc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    psoDesc.NumRenderTargets = 1;
    psoDesc.RTVFormats[0] = kFormat;
    psoDesc.DSVFormat = DXGI_FORMAT_UNKNOWN;
    psoDesc.SampleDesc = {1, 0};
    if (!checkHr(gpu.device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&gpu.pipeline)), "CreateGraphicsPipelineState")) {
        return false;
    }
    std::printf("[pipeline] raster PSO created (VS 6_0 + PS 6_0, fullscreen diagnostic pattern)\n");
    return true;
}

bool applyResize(Gpu& gpu, UINT width, UINT height) {
    if (width == 0 || height == 0 || (width == gpu.width && height == gpu.height)) {
        return true;
    }
    // The GPU is idle after every waitForGpu; no references to back buffers are held here.
    if (!waitForGpu(gpu)) {
        return false;
    }
    if (!checkHr(gpu.swapchain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0), "IDXGISwapChain::ResizeBuffers")) {
        return false;
    }
    gpu.width = width;
    gpu.height = height;
    if (!createRtvViews(gpu)) {
        return false;
    }
    std::printf("[resize] swapchain resized to %ux%u, RTVs recreated\n", width, height);
    return true;
}

bool verifyAndSave(const std::vector<uint8_t>& rgba, UINT width, UINT height, const std::string& label,
                   const std::filesystem::path& outDir, bool save) {
    uint64_t mismatches = 0, boundary = 0, markers = 0;
    for (UINT y = 0; y < height; ++y) {
        for (UINT x = 0; x < width; ++x) {
            const double u = (x + 0.5) / width;
            const double v = (y + 0.5) / height;
            const ExpectedPixel e = expectedPattern(u, v);
            const uint8_t* p = &rgba[(static_cast<size_t>(y) * width + x) * 4];
            if (p[3] != 255) {
                if (mismatches < 6) {
                    std::printf("[verify:%s] alpha byte at (%u,%u) = %u\n", label.c_str(), x, y, p[3]);
                }
                ++mismatches;
                continue;
            }
            if (e.boundary) {
                ++boundary;
                continue;
            }
            if (e.exact) {
                ++markers;
                if (p[0] != e.r || p[1] != e.g || p[2] != e.b) {
                    if (mismatches < 6) {
                        std::printf("[verify:%s] marker pixel (%u,%u) got (%u,%u,%u) want (%u,%u,%u)\n", label.c_str(), x, y, p[0], p[1],
                                    p[2], e.r, e.g, e.b);
                    }
                    ++mismatches;
                }
            } else {
                const int dr = std::abs(static_cast<int>(p[0]) - e.r);
                const int dg = std::abs(static_cast<int>(p[1]) - e.g);
                const int db = std::abs(static_cast<int>(p[2]) - e.b);
                if (dr > 1 || dg > 1 || db > 1) {
                    if (mismatches < 6) {
                        std::printf("[verify:%s] gradient pixel (%u,%u) got (%u,%u,%u) want ~(%u,%u,%u)\n", label.c_str(), x, y, p[0],
                                    p[1], p[2], e.r, e.g, e.b);
                    }
                    ++mismatches;
                }
            }
        }
    }
    const bool ok = mismatches == 0;
    std::printf("[capture] %s: %ux%u mismatches=%llu (exact-marker pixels=%llu, boundary pixels skipped=%llu) -> %s\n", label.c_str(),
                width, height, static_cast<unsigned long long>(mismatches), static_cast<unsigned long long>(markers),
                static_cast<unsigned long long>(boundary), ok ? "verified" : "FAILED");
    if (!ok) {
        ++g_failures;
    }
    if (save) {
        const std::filesystem::path path = outDir / (label + ".bmp");
        writeBmp24(path, width, height, rgba);
        std::printf("[output] wrote %s\n", path.string().c_str());
    }
    return ok;
}

// Renders and presents one frame. When `capture` is set, copies the back buffer before Present
// and verifies/saves it. Returns false on a D3D12 failure.
bool renderFrame(Gpu& gpu, bool capture, const std::string& label, const std::filesystem::path& outDir, bool saveCapture) {
    if (!checkHr(gpu.allocator->Reset(), "allocator->Reset") || !checkHr(gpu.list->Reset(gpu.allocator.Get(), nullptr), "list->Reset")) {
        return false;
    }
    ID3D12GraphicsCommandList* list = gpu.list.Get();
    const UINT index = gpu.swapchain->GetCurrentBackBufferIndex();
    ComPtr<ID3D12Resource> backBuffer;
    if (!checkHr(gpu.swapchain->GetBuffer(index, IID_PPV_ARGS(&backBuffer)), "swapchain->GetBuffer")) {
        return false;
    }

    transition(list, backBuffer.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = gpu.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += static_cast<SIZE_T>(index) * gpu.rtvDescriptorSize;
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(gpu.width), static_cast<float>(gpu.height), 0.0f, 1.0f};
    D3D12_RECT scissor{0, 0, static_cast<LONG>(gpu.width), static_cast<LONG>(gpu.height)};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->SetGraphicsRootSignature(gpu.rootSignature.Get());
    list->SetPipelineState(gpu.pipeline.Get());
    const FLOAT targetSize[2] = {static_cast<FLOAT>(gpu.width), static_cast<FLOAT>(gpu.height)};
    list->SetGraphicsRoot32BitConstants(0, 2, targetSize, 0);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawInstanced(3, 1, 0, 0);

    // Readback target created only for capture frames.
    ComPtr<ID3D12Resource> readback;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 totalBytes = 0;
    D3D12_RESOURCE_DESC backDesc = backBuffer->GetDesc();
    if (capture) {
        gpu.device->GetCopyableFootprints(&backDesc, 0, 1, 0, &footprint, nullptr, nullptr, &totalBytes);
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
        if (!checkHr(gpu.device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                         IID_PPV_ARGS(&readback)),
                     "CreateCommittedResource(readback)")) {
            return false;
        }
        transition(list, backBuffer.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = backBuffer.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = readback.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = footprint;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        transition(list, backBuffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    } else {
        transition(list, backBuffer.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    }
    if (!checkHr(list->Close(), "list->Close")) {
        return false;
    }
    ID3D12CommandList* lists[] = {list};
    gpu.queue->ExecuteCommandLists(1, lists);
    HRESULT hr = gpu.swapchain->Present(1, 0);
    if (!checkHr(hr, "IDXGISwapChain::Present")) {
        reportDeviceRemoval(gpu.device.Get(), "after Present");
        return false;
    }
    if (!waitForGpu(gpu)) {
        return false;
    }
    if (gpu.device->GetDeviceRemovedReason() != S_OK) {
        reportDeviceRemoval(gpu.device.Get(), "after frame");
        return false;
    }
    if (capture) {
        uint8_t* data = nullptr;
        D3D12_RANGE readRange{0, static_cast<SIZE_T>(totalBytes)};
        if (!checkHr(readback->Map(0, &readRange, reinterpret_cast<void**>(&data)), "readback->Map")) {
            return false;
        }
        std::vector<uint8_t> rgba(static_cast<size_t>(gpu.width) * gpu.height * 4, 0);
        for (UINT y = 0; y < gpu.height; ++y) {
            std::memcpy(rgba.data() + static_cast<size_t>(y) * gpu.width * 4, data + static_cast<size_t>(y) * footprint.Footprint.RowPitch,
                        static_cast<size_t>(gpu.width) * 4);
        }
        D3D12_RANGE written{0, 0};
        readback->Unmap(0, &written);
        verifyAndSave(rgba, gpu.width, gpu.height, label, outDir, saveCapture);
    }
    return true;
}

struct Timeline {
    int phase = 0;
    double phaseTime = 0.0;
    bool pendingResize = false;
    bool havePendingCapture = false;
    std::string expectLabel;
    double expectSince = 0.0;
    bool minimizedObserved = false;
    bool minimizedLogged = false;
    int capturesDone = 0;
    bool restoreSeen = false;
    bool fullscreenSeen = false;
};

}  // namespace

int wmain(int argc, wchar_t** argv) {
    UINT width = 960, height = 600;
    std::filesystem::path outDir;
    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if (arg == L"--out" && i + 1 < argc) {
            outDir = argv[++i];
        } else if (arg == L"--width" && i + 1 < argc) {
            width = static_cast<UINT>(std::wcstoul(argv[++i], nullptr, 10));
        } else if (arg == L"--height" && i + 1 < argc) {
            height = static_cast<UINT>(std::wcstoul(argv[++i], nullptr, 10));
        }
    }
    if (outDir.empty()) {
        outDir = std::filesystem::current_path();
    }
    std::error_code ec;
    std::filesystem::create_directories(outDir, ec);

    std::printf("== NeoTS2 native D3D12 presentation prototype (Milestone 2) ==\n");
    const int sdlVersion = SDL_GetVersion();
    std::printf("[sdl] version %d.%d.%d\n", SDL_VERSIONNUM_MAJOR(sdlVersion), SDL_VERSIONNUM_MINOR(sdlVersion), SDL_VERSIONNUM_MICRO(sdlVersion));

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::printf("[FAIL] SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    SDL_Window* window = SDL_CreateWindow("NeoTS2 native D3D12 presenter prototype", static_cast<int>(width), static_cast<int>(height),
                                          SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (window == nullptr) {
        std::printf("[FAIL] SDL_CreateWindow: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    SDL_ShowWindow(window);
    void* hwndPtr = SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
    if (hwndPtr == nullptr) {
        std::printf("[FAIL] SDL_PROP_WINDOW_WIN32_HWND_POINTER returned null\n");
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }
    HWND hwnd = static_cast<HWND>(hwndPtr);
    int pw = 0, ph = 0;
    SDL_GetWindowSizeInPixels(window, &pw, &ph);
    std::printf("[sdl] window created; HWND from documented property API; pixel size %dx%d\n", pw, ph);

    Gpu gpu;
    if (!initGpu(gpu, hwnd, static_cast<UINT>(pw), static_cast<UINT>(ph))) {
        return 1;
    }
    applyResize(gpu, static_cast<UINT>(pw), static_cast<UINT>(ph));

    const auto start = std::chrono::steady_clock::now();
    auto now = [&]() { return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(); };

    Timeline tl;
    tl.havePendingCapture = true;
    tl.expectLabel = "initial";
    tl.expectSince = now() - 1.0;

    uint64_t frames = 0, presented = 0, skippedMinimized = 0;
    bool quitRequested = false;

    while (tl.phase != 13 && !quitRequested) {
        double t = now();
        if (t > 20.0) {
            fail("timed out before the scripted presentation sequence completed");
            break;
        }

        // --- SDL events (window/input only). ---
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            switch (event.type) {
            case SDL_EVENT_QUIT:
            case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                quitRequested = true;
                std::printf("[event] quit requested\n");
                break;
            case SDL_EVENT_WINDOW_RESIZED:
                tl.pendingResize = true;
                std::printf("[event] SDL_EVENT_WINDOW_RESIZED\n");
                break;
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
                tl.pendingResize = true;
                std::printf("[event] SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED\n");
                break;
            case SDL_EVENT_WINDOW_MINIMIZED:
                std::printf("[event] SDL_EVENT_WINDOW_MINIMIZED\n");
                break;
            case SDL_EVENT_WINDOW_RESTORED:
                tl.restoreSeen = true;
                tl.pendingResize = true;
                std::printf("[event] SDL_EVENT_WINDOW_RESTORED\n");
                break;
            case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
                tl.fullscreenSeen = true;
                tl.pendingResize = true;
                std::printf("[event] SDL_EVENT_WINDOW_ENTER_FULLSCREEN\n");
                break;
            case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
                tl.pendingResize = true;
                std::printf("[event] SDL_EVENT_WINDOW_LEAVE_FULLSCREEN\n");
                break;
            case SDL_EVENT_WINDOW_FOCUS_LOST:
                std::printf("[event] SDL_EVENT_WINDOW_FOCUS_LOST (alt-tab / focus change)\n");
                break;
            case SDL_EVENT_WINDOW_FOCUS_GAINED:
                std::printf("[event] SDL_EVENT_WINDOW_FOCUS_GAINED\n");
                break;
            case SDL_EVENT_WINDOW_SHOWN:
            case SDL_EVENT_WINDOW_HIDDEN:
            case SDL_EVENT_WINDOW_EXPOSED:
            case SDL_EVENT_WINDOW_MOVED:
                break;
            default:
                break;
            }
        }

        if (tl.pendingResize) {
            SDL_GetWindowSizeInPixels(window, &pw, &ph);
            if (pw > 0 && ph > 0) {
                if (!applyResize(gpu, static_cast<UINT>(pw), static_cast<UINT>(ph))) {
                    break;
                }
            }
            tl.pendingResize = false;
        }

        t = now();
        const bool minimized = (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) != 0;

        // --- Scripted sequence. ---
        auto schedule = [&](const char* label, double since) {
            tl.havePendingCapture = true;
            tl.expectLabel = label;
            tl.expectSince = since;
        };
        switch (tl.phase) {
        case 1:
            if (t - tl.phaseTime > 0.45) {
                SDL_SetWindowSize(window, 800, 520);
                std::printf("[script] SDL_SetWindowSize(800, 520)\n");
                schedule("after_resize", t + 0.30);
                tl.phase = 2;
            }
            break;
        case 3:
            if (t - tl.phaseTime > 0.35) {
                SDL_MinimizeWindow(window);
                std::printf("[script] SDL_MinimizeWindow\n");
                tl.phase = 4;
                tl.phaseTime = t;
            }
            break;
        case 4:
            if (tl.minimizedObserved && t - tl.phaseTime > 0.7) {
                SDL_RestoreWindow(window);
                std::printf("[script] SDL_RestoreWindow\n");
                tl.phase = 5;
                tl.phaseTime = t;
            }
            break;
        case 5:
            if (!minimized && t - tl.phaseTime > 0.35) {
                schedule("after_restore", t + 0.30);
                tl.phase = 6;
            }
            break;
        case 7:
            if (t - tl.phaseTime > 0.35) {
                SDL_SetWindowFullscreen(window, SDL_WINDOW_FULLSCREEN);
                std::printf("[script] SDL_SetWindowFullscreen(FULLSCREEN)\n");
                tl.phase = 8;
                tl.phaseTime = t;
            }
            break;
        case 8:
            if (t - tl.phaseTime > 0.5) {
                schedule("fullscreen", t + 0.35);
                tl.phase = 9;
            }
            break;
        case 10:
            if (t - tl.phaseTime > 0.35) {
                SDL_SetWindowFullscreen(window, 0);
                std::printf("[script] SDL_SetWindowFullscreen(0)\n");
                tl.phase = 11;
                tl.phaseTime = t;
            }
            break;
        case 11:
            if (t - tl.phaseTime > 0.5) {
                schedule("windowed_again", t + 0.35);
                tl.phase = 12;
            }
            break;
        default:
            break;
        }

        // --- Render / present, or skip while minimised. ---
        bool captureThisFrame = false;
        if (tl.havePendingCapture && !minimized && t - tl.expectSince > 0.0 && !tl.pendingResize) {
            captureThisFrame = true;
        }
        if (minimized) {
            if (!tl.minimizedLogged) {
                tl.minimizedLogged = true;
                std::printf("[present] window minimised: presenting skipped\n");
            }
            tl.minimizedObserved = true;
            ++skippedMinimized;
            SDL_Delay(10);
            continue;
        }
        if (!renderFrame(gpu, captureThisFrame, tl.expectLabel, outDir, captureThisFrame)) {
            break;
        }
        ++frames;
        ++presented;
        if (captureThisFrame) {
            const std::string label = tl.expectLabel;
            tl.havePendingCapture = false;
            ++tl.capturesDone;
            gpu.info.drain("after capture");
            if (label == "initial") {
                tl.phase = 1;
                tl.phaseTime = now();
            } else if (label == "after_resize") {
                tl.phase = 3;
                tl.phaseTime = now();
            } else if (label == "after_restore") {
                tl.phase = 7;
                tl.phaseTime = now();
            } else if (label == "fullscreen") {
                tl.phase = 10;
                tl.phaseTime = now();
            } else if (label == "windowed_again") {
                tl.phase = 13;
            }
        } else {
            SDL_Delay(1);
        }
    }

    std::printf("\n== run summary ==\n");
    std::printf("frames looped=%llu presented=%llu skipped_while_minimized=%llu captures=%d\n", static_cast<unsigned long long>(frames),
                static_cast<unsigned long long>(presented), static_cast<unsigned long long>(skippedMinimized), tl.capturesDone);
    std::printf("events: minimized_observed=%s restore_seen=%s fullscreen_seen=%s\n", tl.minimizedObserved ? "yes" : "no",
                tl.restoreSeen ? "yes" : "no", tl.fullscreenSeen ? "yes" : "no");
    std::printf("adapter matched window monitor: %s\n", gpu.adapterMatchedMonitor ? "yes" : "no");
    reportDeviceRemoval(gpu.device.Get(), "end of run");
    gpu.info.drain("end of run");

    // Shutdown: release the swapchain before the SDL window is destroyed; every GPU wait completed.
    gpu.swapchain.Reset();
    gpu.rtvHeap.Reset();
    gpu.pipeline.Reset();
    gpu.rootSignature.Reset();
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
    SDL_DestroyWindow(window);
    SDL_Quit();
    gpu.info.drain("after release");

    const bool allCaptures = tl.capturesDone == 5;
    const bool minimizedOk = tl.minimizedObserved && skippedMinimized > 0;
    std::printf("info-queue warnings=%d errors=%d failures=%d\n", g_warningsSeen, g_errorsSeen, g_failures);
    const bool pass = g_failures == 0 && g_errorsSeen == 0 && allCaptures && minimizedOk;
    std::printf("RESULT: %s\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}
