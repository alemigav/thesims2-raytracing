// Milestone 5.5: the native Direct3D 12 / DXR backend running as the game's own renderer.
//
// This first in-game step owns the device, direct queue and DXGI flip-model swapchain on the HWND
// of the SDL window the game already made (SDL GPU is never created), verifies DXR tier 1.0 at
// initialisation, and draws a deterministic diagnostic pattern both into the swapchain (draw) and
// into an off-screen target read back through the game's drawToFile / drawViewToImage paths. The
// real scene raster through this backend is the next step; every IRenderer method is implemented
// so the game's own code paths run unchanged.

#include "render/dxr/native_dxr_renderer.hpp"

#include "diag/log.hpp"
#include "diag/timing.hpp"
#include "platform/platform.hpp"
#include "render/make_renderer.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ts2::render {

namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT kBufferCount = 2;
constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr unsigned kMaxOffscreen = 16384;

std::string hrText(HRESULT hr) {
    return std::format("0x{:08X}", static_cast<std::uint32_t>(hr));
}

const char* removedReasonText(HRESULT reason) {
    switch (reason) {
    case S_OK: return "no device removal";
    case DXGI_ERROR_DEVICE_HUNG: return "DXGI_ERROR_DEVICE_HUNG";
    case DXGI_ERROR_DEVICE_REMOVED: return "DXGI_ERROR_DEVICE_REMOVED";
    case DXGI_ERROR_DEVICE_RESET: return "DXGI_ERROR_DEVICE_RESET";
    case DXGI_ERROR_DRIVER_INTERNAL_ERROR: return "DXGI_ERROR_DRIVER_INTERNAL_ERROR";
    case E_OUTOFMEMORY: return "E_OUTOFMEMORY";
    default: return "other";
    }
}

std::string wideToUtf8(const wchar_t* text) {
    const int size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (size <= 1) {
        return {};
    }
    std::string out(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), size, nullptr, nullptr);
    out.pop_back();
    return out;
}

std::vector<std::uint8_t> readFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {};
    }
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// A scene uploaded but not drawn yet. This shell draws the diagnostic pattern, so a prepared
// scene holds nothing; the game still hands it around through the same contract.
struct PreparedShell final : IRenderer::PreparedBase {
    void releaseSome(std::size_t) override {}
};

// The debug layer's stored messages, printed to the log and counted. Only made when --gpu-debug
// asked for the checks and the runtime has the layer.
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
            auto* message = reinterpret_cast<D3D12_MESSAGE*>(buffer_.data());
            if (FAILED(queue_->GetMessage(i, message, &length))) {
                continue;
            }
            const std::string text = std::format("dxr: D3D12 message [{}] id={} severity={}: {}", phase, static_cast<int>(message->ID),
                                                 static_cast<int>(message->Severity), message->pDescription);
            if (message->Severity == D3D12_MESSAGE_SEVERITY_ERROR || message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION) {
                ++errors;
                diag::error(text);
            } else if (message->Severity == D3D12_MESSAGE_SEVERITY_WARNING) {
                ++warnings;
                diag::warning(text);
            } else {
                diag::info(text);
            }
        }
        queue_->ClearStoredMessages();
    }
    int errors = 0;
    int warnings = 0;

private:
    ComPtr<ID3D12InfoQueue> queue_;
    std::vector<std::uint8_t> buffer_;
};

} // namespace

struct NativeDxrRenderer::Impl {
    platform::Window* window = nullptr;
    std::filesystem::path shaderFolder;

    ComPtr<IDXGIFactory6> factory;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Device5> device5;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    HANDLE fenceEvent = nullptr;
    UINT64 fenceValue = 0;
    ComPtr<IDXGISwapChain4> swapchain;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;          // the swapchain's two back buffers
    ComPtr<ID3D12DescriptorHeap> offscreenHeap;    // one descriptor, reused by each off-screen draw
    UINT rtvDescriptorSize = 0;
    ComPtr<ID3D12RootSignature> rootSignature;
    ComPtr<ID3D12PipelineState> pipeline;
    InfoQueue info;

    UINT width = 0;
    UINT height = 0;
    UINT swapchainFlags = 0;
    bool tearing = false;
    bool waitForScreen = true;
    bool adapterMatchedMonitor = false;

    std::string adapterName;
    std::string driverVersion;
    int dxrTier = 0;
    int bindingTier = 0;

    std::uint64_t framesPresented = 0;
    std::uint64_t framesOffscreen = 0;
    std::uint64_t presentStartNs = 0;
    std::uint64_t presentEndNs = 0;
    bool debugActive = false;
    bool lost = false;

    void init(platform::Window& w, const std::filesystem::path& shaders) {
        window = &w;
        shaderFolder = shaders;
        HWND hwnd = static_cast<HWND>(window->nativeHandle());
        if (hwnd == nullptr) {
            throw std::runtime_error("native dxr: the window has no Windows handle (SDL didn't give an HWND)");
        }

        if (debugChecks()) {
            ComPtr<ID3D12Debug> debug;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) {
                debug->EnableDebugLayer();
                ComPtr<ID3D12Debug1> debug1;
                if (SUCCEEDED(debug.As(&debug1))) {
                    debug1->SetEnableGPUBasedValidation(TRUE);
                }
                ComPtr<ID3D12DeviceRemovedExtendedDataSettings> dredSettings;
                if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dredSettings)))) {
                    dredSettings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                    dredSettings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                }
                debugActive = true;
                diag::info("dxr: D3D12 debug layer on (--gpu-debug)");
            } else {
                diag::warning("dxr: the D3D12 debug layer was asked for but isn't installed (Windows Graphics Tools)");
            }
        }

        HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: CreateDXGIFactory2 failed (" + hrText(hr) + ")");
        }

        // The adapter must be the one that drives the monitor the game's window is on (decision §5).
        const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> candidate;
            if (factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&candidate)) ==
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
                    break;
                }
            }
            diag::info(std::format("dxr: adapter [{}] {} (Vendor 0x{:04X} Device 0x{:04X}, {} MB), owns window monitor: {}", i,
                                   wideToUtf8(desc.Description), desc.VendorId, desc.DeviceId,
                                   static_cast<unsigned long long>(desc.DedicatedVideoMemory) / (1024ull * 1024ull),
                                   ownsMonitor ? "yes" : "no"));
            if (ownsMonitor && !adapter) {
                adapter = candidate;
                adapterMatchedMonitor = true;
                adapterName = wideToUtf8(desc.Description);
            }
        }
        if (!adapter) {
            throw std::runtime_error("native dxr: no graphics adapter drives the monitor this window is on; the native renderer "
                                     "doesn't present across adapters");
        }

        LARGE_INTEGER umdVersion{};
        if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umdVersion))) {
            const auto high = static_cast<DWORD>(umdVersion.HighPart);
            const DWORD low = umdVersion.LowPart;
            driverVersion = std::format("{}.{}.{}.{}", HIWORD(high), LOWORD(high), HIWORD(low), LOWORD(low));
        } else {
            driverVersion = "unknown";
        }

        hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device));
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: Direct3D 12 device creation failed (" + hrText(hr) + ")");
        }
        info.attach(device.Get());

        D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
        if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof options))) {
            bindingTier = static_cast<int>(options.ResourceBindingTier);
        }
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5{};
        hr = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof options5);
        dxrTier = SUCCEEDED(hr) ? static_cast<int>(options5.RaytracingTier) : 0;
        if (dxrTier < static_cast<int>(D3D12_RAYTRACING_TIER_1_0)) {
            throw std::runtime_error("native dxr: this graphics card or driver doesn't support DirectX Raytracing "
                                     "(D3D12_OPTIONS5::RaytracingTier = " + std::to_string(dxrTier) + ", need tier 1.0 or newer)");
        }
        hr = device->QueryInterface(IID_PPV_ARGS(&device5));
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: the device has no ID3D12Device5 (" + hrText(hr) + ")");
        }
        diag::info(std::format("dxr: D3D12 device on {} (driver {}), DXR tier {}, binding tier {}", adapterName, driverVersion, dxrTier,
                               bindingTier));

        D3D12_COMMAND_QUEUE_DESC queueDesc{};
        queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        hr = device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue));
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: CreateCommandQueue failed (" + hrText(hr) + ")");
        }
        hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: CreateCommandAllocator failed (" + hrText(hr) + ")");
        }
        hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list));
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: CreateCommandList failed (" + hrText(hr) + ")");
        }
        hr = list->Close();
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: closing the fresh command list failed (" + hrText(hr) + ")");
        }
        hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: CreateFence failed (" + hrText(hr) + ")");
        }
        fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (fenceEvent == nullptr) {
            throw std::runtime_error("native dxr: CreateEventW failed");
        }

        // Swapchain on the SDL window's HWND. Tearing is asked for only when DXGI says it can.
        BOOL allowTearing = FALSE;
        if (SUCCEEDED(factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof allowTearing)) && allowTearing) {
            tearing = true;
            swapchainFlags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        }
        int wpx = 0, hpx = 0;
        window->sizeInPixels(wpx, hpx);
        const UINT width0 = static_cast<UINT>(std::max(wpx, 1));
        const UINT height0 = static_cast<UINT>(std::max(hpx, 1));
        DXGI_SWAP_CHAIN_DESC1 scDesc{};
        scDesc.Width = width0;
        scDesc.Height = height0;
        scDesc.Format = kFormat;
        scDesc.Stereo = FALSE;
        scDesc.SampleDesc = {1, 0};
        scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scDesc.BufferCount = kBufferCount;
        scDesc.Scaling = DXGI_SCALING_STRETCH;
        scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        scDesc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
        scDesc.Flags = swapchainFlags;
        ComPtr<IDXGISwapChain1> swapchain1;
        hr = factory->CreateSwapChainForHwnd(queue.Get(), hwnd, &scDesc, nullptr, nullptr, &swapchain1);
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: CreateSwapChainForHwnd failed (" + hrText(hr) + ")");
        }
        hr = swapchain1.As(&swapchain);
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: the swapchain has no IDXGISwapChain4 (" + hrText(hr) + ")");
        }
        factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
        width = width0;
        height = height0;
        diag::info(std::format("dxr: swapchain flip-discard, {} buffers, {}x{}, R8G8B8A8_UNORM, tearing {}", kBufferCount, width, height,
                               tearing ? "supported" : "not supported"));

        D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{};
        rtvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtvDesc.NumDescriptors = kBufferCount;
        rtvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        hr = device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&rtvHeap));
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: CreateDescriptorHeap(RTV) failed (" + hrText(hr) + ")");
        }
        rtvDescriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        rtvDesc.NumDescriptors = 1;
        hr = device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&offscreenHeap));
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: CreateDescriptorHeap(offscreen RTV) failed (" + hrText(hr) + ")");
        }
        if (!createRtvViews()) {
            throw std::runtime_error("native dxr: making the back buffer views failed");
        }

        // Root signature: two root constants (target size) at b0, read by the pixel shader.
        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        param.Constants.ShaderRegister = 0;
        param.Constants.RegisterSpace = 0;
        param.Constants.Num32BitValues = 2;
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rsDesc{};
        rsDesc.NumParameters = 1;
        rsDesc.pParameters = &param;
        rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
        ComPtr<ID3DBlob> blob, errorBlob;
        hr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errorBlob);
        if (FAILED(hr)) {
            const std::string why = errorBlob ? std::string(static_cast<const char*>(errorBlob->GetBufferPointer())) : hrText(hr);
            throw std::runtime_error("native dxr: D3D12SerializeRootSignature failed: " + why);
        }
        hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rootSignature));
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: CreateRootSignature failed (" + hrText(hr) + ")");
        }

        const std::filesystem::path vsPath = shaderFolder / "dxr_pattern.vert.dxil";
        const std::filesystem::path psPath = shaderFolder / "dxr_pattern.frag.dxil";
        const std::vector<std::uint8_t> vs = readFile(vsPath);
        const std::vector<std::uint8_t> ps = readFile(psPath);
        if (vs.empty() || ps.empty()) {
            throw std::runtime_error("native dxr: missing compiled shaders in " + diag::utf8(shaderFolder) +
                                     " (dxr_pattern.vert.dxil / dxr_pattern.frag.dxil)");
        }

        D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
        psoDesc.pRootSignature = rootSignature.Get();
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
        hr = device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&pipeline));
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: creating the diagnostic pattern pipeline failed (" + hrText(hr) + ")");
        }
        diag::info(std::format("dxr: pipeline ready ({}, {})", diag::utf8(vsPath.filename()), diag::utf8(psPath.filename())));

        info.drain("init");
    }

    bool createRtvViews() {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        for (UINT i = 0; i < kBufferCount; ++i) {
            ComPtr<ID3D12Resource> buffer;
            if (FAILED(swapchain->GetBuffer(i, IID_PPV_ARGS(&buffer)))) {
                return false;
            }
            device->CreateRenderTargetView(buffer.Get(), nullptr, handle);
            handle.ptr += rtvDescriptorSize;
        }
        return true;
    }

    static void transition(ID3D12GraphicsCommandList* cmd, ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                           D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = resource;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = before;
        barrier.Transition.StateAfter = after;
        cmd->ResourceBarrier(1, &barrier);
    }

    void drawPattern(ID3D12GraphicsCommandList* cmd, D3D12_CPU_DESCRIPTOR_HANDLE rtv, UINT w, UINT h) const {
        cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<FLOAT>(w), static_cast<FLOAT>(h), 0.0f, 1.0f};
        D3D12_RECT scissor{0, 0, static_cast<LONG>(w), static_cast<LONG>(h)};
        cmd->RSSetViewports(1, &viewport);
        cmd->RSSetScissorRects(1, &scissor);
        cmd->SetGraphicsRootSignature(rootSignature.Get());
        cmd->SetPipelineState(pipeline.Get());
        const FLOAT targetSize[2] = {static_cast<FLOAT>(w), static_cast<FLOAT>(h)};
        cmd->SetGraphicsRoot32BitConstants(0, 2, targetSize, 0);
        cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmd->DrawInstanced(3, 1, 0, 0);
    }

    bool waitForGpu() {
        if (device == nullptr || queue == nullptr || fence == nullptr) {
            return false;
        }
        ++fenceValue;
        if (FAILED(queue->Signal(fence.Get(), fenceValue))) {
            return false;
        }
        if (fence->GetCompletedValue() < fenceValue) {
            if (FAILED(fence->SetEventOnCompletion(fenceValue, fenceEvent))) {
                return false;
            }
            if (WaitForSingleObject(fenceEvent, 20000) != WAIT_OBJECT_0) {
                diag::error("dxr: timed out waiting for the GPU fence");
                return false;
            }
        }
        return true;
    }

    bool checkRemoved(const char* when) {
        if (device == nullptr) {
            return true;
        }
        const HRESULT reason = device->GetDeviceRemovedReason();
        if (reason == S_OK) {
            return true;
        }
        if (!lost) {
            lost = true;
            diag::error(std::format("dxr: the graphics device was removed ({}, {}) {}: {}", hrText(reason), removedReasonText(reason), when,
                                    "the run must be restarted; NeoTS2 can't switch back to SDL GPU mid-session"));
            info.drain("device-removed");
        }
        return false;
    }

    // Brings the swapchain to the window's pixel size. False when the window has no drawable size.
    bool syncSize() {
        int wpx = 0, hpx = 0;
        window->sizeInPixels(wpx, hpx);
        if (wpx <= 0 || hpx <= 0) {
            return false;
        }
        const UINT w = static_cast<UINT>(wpx);
        const UINT h = static_cast<UINT>(hpx);
        if (w == width && h == height) {
            return true;
        }
        // Every draw waits for the GPU, so no frame holds the back buffers resized here.
        if (!waitForGpu()) {
            return false;
        }
        const HRESULT hr = swapchain->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, swapchainFlags);
        if (FAILED(hr)) {
            diag::error(std::format("dxr: ResizeBuffers to {}x{} failed ({})", w, h, hrText(hr)));
            return false;
        }
        if (!createRtvViews()) {
            diag::error(std::format("dxr: back buffer views after resize to {}x{} failed", w, h));
            return false;
        }
        width = w;
        height = h;
        diag::info(std::format("dxr: swapchain resized to {}x{}", width, height));
        return true;
    }

    bool presentPattern() {
        if (FAILED(allocator->Reset())) {
            return false;
        }
        if (FAILED(list->Reset(allocator.Get(), nullptr))) {
            return false;
        }
        ID3D12GraphicsCommandList* cmd = list.Get();
        const UINT index = swapchain->GetCurrentBackBufferIndex();
        ComPtr<ID3D12Resource> backBuffer;
        if (FAILED(swapchain->GetBuffer(index, IID_PPV_ARGS(&backBuffer)))) {
            return false;
        }
        transition(cmd, backBuffer.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += static_cast<SIZE_T>(index) * rtvDescriptorSize;
        drawPattern(cmd, rtv, width, height);
        transition(cmd, backBuffer.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        if (FAILED(list->Close())) {
            return false;
        }
        ID3D12CommandList* lists[] = {cmd};
        queue->ExecuteCommandLists(1, lists);
        const std::uint64_t started = platform::ticksNs();
        if (presentStartNs == 0) {
            presentStartNs = started;
        }
        const UINT syncInterval = waitForScreen ? 1 : 0;
        const UINT flags = waitForScreen ? 0 : DXGI_PRESENT_ALLOW_TEARING;
        const HRESULT hr = swapchain->Present(syncInterval, flags);
        if (FAILED(hr)) {
            diag::error(std::format("dxr: Present failed ({})", hrText(hr)));
            checkRemoved("at Present");
            return false;
        }
        if (!waitForGpu()) {
            return false;
        }
        if (!checkRemoved("after Present")) {
            return false;
        }
        presentEndNs = platform::ticksNs();
        ++framesPresented;
        return true;
    }

    std::optional<scene::Image> renderOffscreen(UINT w, UINT h) {
        if (device == nullptr || w == 0 || h == 0 || w > kMaxOffscreen || h > kMaxOffscreen) {
            return std::nullopt;
        }
        if (lost || !checkRemoved("before an off-screen picture")) {
            return std::nullopt;
        }
        if (!waitForGpu()) {
            return std::nullopt;
        }

        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC texDesc{};
        texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        texDesc.Width = w;
        texDesc.Height = h;
        texDesc.DepthOrArraySize = 1;
        texDesc.MipLevels = 1;
        texDesc.Format = kFormat;
        texDesc.SampleDesc = {1, 0};
        texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        texDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        ComPtr<ID3D12Resource> target;
        HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                     IID_PPV_ARGS(&target));
        if (FAILED(hr)) {
            diag::error(std::format("dxr: making a {}x{} off-screen target failed ({})", w, h, hrText(hr)));
            return std::nullopt;
        }
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        UINT64 totalBytes = 0;
        device->GetCopyableFootprints(&texDesc, 0, 1, 0, &footprint, nullptr, nullptr, &totalBytes);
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
        hr = device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&readback));
        if (FAILED(hr)) {
            diag::error(std::format("dxr: making a read-back buffer for {}x{} failed ({})", w, h, hrText(hr)));
            return std::nullopt;
        }

        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr))) {
            return std::nullopt;
        }
        ID3D12GraphicsCommandList* cmd = list.Get();
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = offscreenHeap->GetCPUDescriptorHandleForHeapStart();
        device->CreateRenderTargetView(target.Get(), nullptr, rtv);
        transition(cmd, target.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        drawPattern(cmd, rtv, w, h);
        transition(cmd, target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = target.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = readback.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = footprint;
        cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        if (FAILED(list->Close())) {
            return std::nullopt;
        }
        ID3D12CommandList* lists[] = {cmd};
        queue->ExecuteCommandLists(1, lists);
        if (!waitForGpu() || !checkRemoved("after an off-screen picture")) {
            return std::nullopt;
        }

        std::uint8_t* data = nullptr;
        D3D12_RANGE readRange{0, static_cast<SIZE_T>(totalBytes)};
        if (FAILED(readback->Map(0, &readRange, reinterpret_cast<void**>(&data)))) {
            return std::nullopt;
        }
        scene::Image image;
        image.width = w;
        image.height = h;
        image.rgba.resize(static_cast<std::size_t>(w) * h * 4);
        for (UINT y = 0; y < h; ++y) {
            std::memcpy(image.rgba.data() + static_cast<std::size_t>(y) * w * 4, data + static_cast<std::size_t>(y) * footprint.Footprint.RowPitch,
                        static_cast<std::size_t>(w) * 4);
        }
        D3D12_RANGE written{0, 0};
        readback->Unmap(0, &written);
        ++framesOffscreen;
        return image;
    }

    void destroy() {
        if (device != nullptr && !lost) {
            (void)waitForGpu();
            info.drain("shutdown");
        }
        if (framesPresented > 0 && presentEndNs > presentStartNs) {
            const double seconds = static_cast<double>(presentEndNs - presentStartNs) / 1e9;
            diag::info(std::format("dxr: {} frames presented in {:.2f} s ({:.1f} ms average), {} off-screen frames, {} debug errors, {} debug warnings",
                                   framesPresented, seconds, seconds * 1000.0 / static_cast<double>(framesPresented), framesOffscreen,
                                   info.errors, info.warnings));
        } else if (framesOffscreen > 0) {
            diag::info(std::format("dxr: {} off-screen frames, {} debug errors, {} debug warnings", framesOffscreen, info.errors, info.warnings));
        }
        if (fenceEvent != nullptr) {
            CloseHandle(fenceEvent);
            fenceEvent = nullptr;
        }
        // Release order: what draws, what presents, then the queue and the device last.
        pipeline.Reset();
        rootSignature.Reset();
        offscreenHeap.Reset();
        rtvHeap.Reset();
        swapchain.Reset();
        list.Reset();
        allocator.Reset();
        fence.Reset();
        queue.Reset();
        device5.Reset();
        device.Reset();
        adapter.Reset();
        factory.Reset();
    }
};

NativeDxrRenderer::NativeDxrRenderer(platform::Window& window, const std::filesystem::path& shaderFolder)
    : impl_(std::make_unique<Impl>()) {
    const std::uint64_t started = platform::ticksNs();
    try {
        impl_->init(window, shaderFolder);
    } catch (...) {
        // The destructor doesn't run when the constructor throws, so what was made is released here.
        impl_->destroy();
        throw;
    }
    diag::info(std::format("dxr: native Direct3D 12 / DXR renderer ready in {:.2f} s (SDL GPU not initialised)",
                           static_cast<double>(platform::ticksNs() - started) / 1e9));
}

NativeDxrRenderer::~NativeDxrRenderer() {
    if (impl_) {
        impl_->destroy();
    }
}

void NativeDxrRenderer::noteFrame(bool worked) {
    // Like the SDL GPU renderer: a device that went away fails every frame from then on, and a run
    // this long is taken as that while a single failure is a lost frame.
    constexpr int kMostFailedFrames = 30;
    if (worked) {
        failedFrames_ = 0;
        return;
    }
    if (++failedFrames_ >= kMostFailedFrames && !deviceLost_) {
        deviceLost_ = true;
        diag::error(std::format("dxr: the graphics device stopped taking work after {} failed frames in a row", failedFrames_));
    }
}

Capabilities NativeDxrRenderer::capabilities() const {
    // Honest for the shell: only the diagnostic pattern is drawn, so every scene feature is off.
    // Every flag is re-examined as the native raster path lands; the SDL GPU renderer stays the default.
    Capabilities c;
    c.bumpMapping = false;
    c.floorWallNormalMapping = false;
    c.waterReflection = false;
    c.terrainLayers = false;
    c.gpuSkinning = false;
    c.anisotropic = false;
    c.threadedPrepare = false;
    c.offscreen = false;
    c.projectedShadows = false;
    c.maxTextureSize = 0;
    c.mostSmoothEdgeSamples = 1;
    c.keptFrames = false;
    c.blockTextures = false;
    c.refill = false;
    return c;
}

IRenderer::Prepared NativeDxrRenderer::prepare(const scene::Scene&) const {
    return Prepared(std::make_unique<PreparedShell>());
}

void NativeDxrRenderer::upload(Prepared) {}

IRenderer::Prepared NativeDxrRenderer::swap(Prepared) {
    return Prepared{};
}

bool NativeDxrRenderer::uploaded() {
    return true;
}

void NativeDxrRenderer::setSprites(const std::vector<std::pair<int, const scene::Image*>>&) {}

bool NativeDxrRenderer::draw(const Camera&) {
    if (!impl_ || deviceLost_ || impl_->lost) {
        return false;
    }
    if (impl_->window->minimized()) {
        return false;
    }
    const bool worked = impl_->syncSize() && impl_->presentPattern();
    noteFrame(worked);
    return worked;
}

bool NativeDxrRenderer::drawToFile(const Camera&, unsigned width, unsigned height, const std::filesystem::path& path) {
    if (!impl_) {
        return false;
    }
    const auto image = impl_->renderOffscreen(width, height);
    return image && platform::savePng(path, image->rgba.data(), width, height);
}

std::optional<scene::Image> NativeDxrRenderer::drawViewToImage(const Camera&, unsigned width, unsigned height) {
    return impl_ ? impl_->renderOffscreen(width, height) : std::nullopt;
}

std::optional<scene::Image> NativeDxrRenderer::drawInstancesToImage(const Camera&, unsigned, unsigned, std::optional<scene::ObjectLighting>, bool) {
    return std::nullopt;
}

std::string NativeDxrRenderer::backend() const {
    return "direct3d12";
}

std::string NativeDxrRenderer::device() const {
    if (!impl_ || impl_->device == nullptr) {
        return "native dxr (direct3d12)";
    }
    return std::format("{}, driver {} (direct3d12 native dxr)", impl_->adapterName, impl_->driverVersion);
}

void NativeDxrRenderer::benchmark(const Camera&, unsigned width, unsigned height, int frames) {
    if (!impl_ || width == 0 || height == 0 || width > kMaxOffscreen || height > kMaxOffscreen) {
        return;
    }
    const bool wasOn = diag::timingsOn();
    // The first frames warm caches up and aren't counted.
    for (int f = -10; f < frames; ++f) {
        diag::setTimings(f >= 0);
        diag::Timer timer("gpu frame");
        if (!impl_->renderOffscreen(width, height).has_value()) {
            break;
        }
    }
    diag::setTimings(wasOn);
}

// The scene upload and update entry points the game calls. The shell draws the diagnostic pattern,
// so they accept and drop what the SDL GPU renderer would upload; the next in-game step fills them.
void NativeDxrRenderer::addMaterials(const scene::Scene&) {}
void NativeDxrRenderer::addMeshes(const scene::Scene&) {}
void NativeDxrRenderer::replaceMeshes(const scene::Scene&, const std::vector<std::size_t>&) {}
void NativeDxrRenderer::setImages(const scene::Scene&, const std::vector<int>&, bool, bool) {}
void NativeDxrRenderer::setImagePixels(int, const scene::Image&) {}
void NativeDxrRenderer::setLightMapFade(float) {}
void NativeDxrRenderer::setLightMapFadeFrom(const std::map<int, scene::Image>&) {}
void NativeDxrRenderer::setSkybox(const std::vector<scene::Image>&) {}
void NativeDxrRenderer::setTerrainLightMap(const scene::Image&) {}
void NativeDxrRenderer::setNeighborhoodSky(const std::vector<scene::Image>&) {}
void NativeDxrRenderer::setSurroundings(const scene::Scene&) {}

void NativeDxrRenderer::setWaitForScreen(bool on) {
    if (impl_) {
        impl_->waitForScreen = on;
    }
}

} // namespace ts2::render
