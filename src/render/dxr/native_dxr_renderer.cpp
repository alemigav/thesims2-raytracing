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
#include "render/image_levels.hpp"
#include "render/make_renderer.hpp"
#include "render/terrain_mesh.hpp"
#include "scene/lot_skirt.hpp"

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
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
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

// Per draw: the game's VertexUniforms (Frame, 784 bytes) at the start, then the material's own
// constants (DxrMaterial) at kMaterialOffset, both in one 1536-byte stride (256-byte aligned).
constexpr UINT kDrawConstantStride = 1536;
constexpr UINT kMaterialOffset = 1024;
static_assert(sizeof(VertexUniforms) == 784 && sizeof(VertexUniforms) <= kMaterialOffset);

// The slice of FragmentUniforms dxr_scene.frag.hlsl reads (cbuffer Material).
struct alignas(16) DxrMaterial {
    float color[4];
    float sunDirection[4];
    float lightMap[4];
    float uvTile[4];
    float emissive[4];
    float extra[4];             // x: cameraUp.w, y: cameraForward.w, z: hasTexture, w: alphaCutoff
    float pixelLightColors[3][4];  // the colours of the lights lit per pixel (w: 1 when the light is the sun)
    float extra2[4];            // x: unlit, y: alphaReplicate, z: pixelLightCount, w: normalMapped
    float sunSplit[4];          // rgb: the sun's light in the light map, w: 1 here, 2 a neighbor's ground, 3 a thing in a room
    float sunWorld[4];          // xyz: toward the sun (Shadows::toSun), w: 1 when ray-traced sun shadows are drawn this frame
    float wallMask[4];          // x: 1 when a wall mask cuts it, y: 1 when the mask runs the other way along u
    float envCube[4];           // rgb: the environment cube's colour scale, w: 1 when the material reflects it
    float gi[4];                // x: AO strength (0: off), y: reflections drawn, z: 1 for a mirror glass
    float specular[4];          // T17: rgb the material's specular coefficient, w its power (0 when none)
    float aoInfo[4];            // xy: 1 / AO buffer size, z: 1 when the AO buffer is half size (bilinear upsample)
    // Water surfaces (T14; see dxr_water.frag / dxr_water_gbuffer.frag): what the water needs beyond
    // the scene's material constants.
    float waterMode[4];         // x: 1 pond, 2 pool, 3 water sheet, 4 sea (T19); y: 1 frozen pond; w: 1 when water
    float waterLight[4];        // pond: the outdoors' texture light rgb; pool: the sun's colour rgb, w: night scale; sea: tint rgb
    float waterMoon[4];         // pond: the night colour rgb, w: moonlit factor; pool: xyz toward the sun; sea: mirror scale rgb, w opacity add
    float waterView[4];         // xyz: the camera's position, w: the lot's time in seconds
    float waterModel[4][4];     // the instance's placement (rows; the last row is 0,0,0,1)
    // T20 (M7): optional PBR metadata (docs/materials-m7.md). Identity / off when no sidecar names
    // the material, so the faithful default look is unchanged: albedo rgb (1,1,1), roughness 0 (no
    // reflection-direction jitter), metallic 0, dielectric IOR 1.5, emission scale 1.
    float pbr0[4];              // rgb: albedo multiplier on the material's diffuse; w: roughness 0..1 (0 = faithful)
    float pbr1[4];              // x: metallic 0..1; y: dielectric IOR; z: emission scale; w: unused
    float pbr2[4];              // x: opacity multiplier (alpha, cut-out test); y: cutoff override (negative = faithful); z: 1 (reserved); w: unused
};
static_assert(sizeof(DxrMaterial) == 448 && kMaterialOffset + sizeof(DxrMaterial) <= kDrawConstantStride);

constexpr unsigned kSpriteFloats = 8;  // position, texture coordinates, colour
constexpr unsigned kSamplerCount = 24;
// Shader-visible descriptor slots. CBV/SRV/UAV heap: 0/1 unused, 2 white, 3 sky cube, 4 sprites,
// 5..9 terrain (paints, alphas, cells, light map, gradient); 10..18 per-frame ray-pass resources;
// from 24 on, four per scene draw (base texture, light map, normal map, wall mask) then one per
// sprite run. Sampler heap: 0 repeat, 1 clamped, 2 point, 3 sprite, 4..8 terrain, 9..11 the scene's
// repeat table, 12..14 clamped, 15..17 point.
constexpr UINT kSrvWhite = 2, kSrvSky = 3, kSrvSprite = 4, kSrvTerrain = 5;
// Descriptors from here on are rewritten for every draw and sprite run of a frame; the GPU only
// executes after the whole list is recorded, so each draw needs slots of its own.
constexpr UINT kSrvDepth = 10, kSrvCutouts = 11, kSrvSunMask = 12, kSrvSunUav = 13;
// M6: the geometry pre-pass G-buffer targets (normal+flag, reflection scale), the reflection colour
// and the ambient visibility; the first three sit next to each other for the composite pass's table
// (t0..t2). The colour copy of the frame (for screen-space reflection hit colours) follows.
constexpr UINT kSrvGbuf = 14, kSrvGbuf2 = 15, kSrvRefl = 16, kSrvAo = 17, kSrvAoUav = 18, kSrvReflUav = 19;
constexpr UINT kSrvColour = 20;
// P0.2: the AO history descriptors live in the two otherwise unused leading slots of the heap.
constexpr UINT kSrvAoHistPrev = 0, kSrvAoHistOut = 1;
// T19: the neighborhood's road texture array (and, next to it, the terrain light map the roads are
// multiplied by) for the road pass; the lot imposters' own textures follow each frame's dynamic slots.
constexpr UINT kSrvRoads = 21;
// P0.3: the sun-visibility history descriptors (previous frame's history SRV, this frame's UAV).
constexpr UINT kSrvSunHistPrev = 24, kSrvSunHistOut = 25;
// M8-D: the GI ray-hit shader's texture table. Scene images (base maps, normal maps) get one SRV
// each in this reserved static region; GiHit indexes it with the shared material record's image
// indices, so off-screen and occluded reflection hits sample the real GPU textures at full size.
constexpr UINT kSrvGiBase = 26, kSrvGiMax = 4096;
constexpr UINT kSrvDynamicBase = kSrvGiBase + kSrvGiMax;
constexpr UINT kGiComposeTextures = 3;  // G-buffer, G-buffer scale and reflection: one table
constexpr UINT kSrvPerDraw = 4;      // base texture, light map, normal map, wall mask
constexpr UINT kDrawBaseCount = 3;   // the base, light map and normal map share a table and the sampler pair
constexpr UINT kSrvInitialCapacity = kSrvDynamicBase + kSrvPerDraw * 8192;
constexpr UINT kVertexStride = 68;  // MeshPack's 17 floats
// Sun-disc samples for soft shadow edges and the tangent of its half-angle (Ã¢â€°Ë†1.15Ã‚Â°): enough to
// soften silhouettes like SDL's 4-texel-filtered sun map without a visible sample banding.
constexpr float kSunDiscSamples = 8.0f;
constexpr float kSunHalfAngleTan = 0.02f;
// M6: ambient occlusion rays per pixel, their reach in world units, and how many transparent hits a
// reflection ray passes before it gives up.
constexpr UINT kAoSamples = 8;
constexpr float kAoRadius = 1.0f;
constexpr UINT kGiMaxRetrace = 8;
// M8-A: independent ray-scene feature bits (D3D12 InstanceMask). Rays trace with exactly the bit
// of the feature they serve; instance categories set the bits they take part in. This replaces
// reading one feature's inclusion list (sun casters) for another feature's rays.
constexpr std::uint8_t kRayMaskAo = 0x01, kRayMaskReflections = 0x02, kRayMaskSun = 0x04, kRayMaskGi = 0x08;
// Opaque/GI-visible scene geometry takes part in AO, reflections and future GI; sun casters add sun.
constexpr std::uint8_t kRayMaskScene = kRayMaskAo | kRayMaskReflections | kRayMaskGi;   // 0x0B
constexpr std::uint8_t kRayMaskSceneAndSun = kRayMaskScene | kRayMaskSun;                // 0x0F
constexpr UINT kSamplerSprite = 3, kSamplerTerrain = 4;
constexpr UINT kSamplerPairRepeat = 9, kSamplerPairClamped = 12, kSamplerPairPoint = 15;

// One image's pixels kept for the GPU upload (parallel to scene::Scene::images).
struct ImageBytes {
    std::uint32_t width = 0, height = 0;
    std::vector<std::uint8_t> rgba;
};

// One ray instance's record for dxr_sun.hlsl and dxr_gi.hlsl (9 float4 rows, see the shaders'
// comments; rows e..i are only read by the GI pass). M8-A: rows a..i are filled from the shared
// MaterialGpu record produced once per material, so raster material constants and ray-hit shading
// consume the same interpretation. Rows h/i carry the hook fields for the M8-D ray-hit evaluator:
//   h = (baseTexture, normalTexture, maskTexture image indices; alphaMode)
//   i = (transmission, emissionScale, effectiveCutoff, ior)
struct alignas(16) ShadowDraw {
    float a[4];  // firstVertex, firstIndex, uvTile.x, uvTile.y
    float b[4];  // uvTile.z, uvTile.w, alphaReference, material colour alpha (times opacity)
    float c[4];  // cut-out slice + 1, wall-mask slice + 1, flags, hair flag
    float d[4];  // turning uv: add v to u, add u to v
    float e[4];  // material colour rgb, 0
    float f[4];  // M8-A: albedo multiplier rgb, metallic
    float g[4];  // emission coefficient rgb (material emissive x emission scale), roughness
    float h[4];  // M8-A: base/normal/mask texture image indices, alpha mode
    float i[4];  // M8-A: transmission hook, emission scale, effective alpha cutoff, IOR hook
    float j[4];  // M8-B: x = first deformed skinned vertex slot in the skinned ray buffer (-1: static mesh)
};
static_assert(sizeof(ShadowDraw) == 160);

// The sun shadow ray pass's constants (dxr_sun.hlsl, cbuffer Sun, 48 floats).
struct alignas(16) SunConstants {
    float inverseViewProjection[16];
    float eye[4];           // xyz: the camera's position (P0.3: camera distance for history rejection)
    float sunDirection[4];  // xyz: unit vector toward the sun, w: ray origin bias in world units
    float params[4];        // x: sun-disc samples, y: tan(half angle)
    // P0.3: temporal sun-visibility accumulation (docs/audit-visual-fidelity.md).
    float prevViewProjection[16];  // the previous sun frame's view-projection, to reproject into its history
    float history[4];              // x: 1 when the previous history is valid; y: weight of the new sample; z: sun frame index
};
static_assert(sizeof(SunConstants) == 192);

// The GI ray pass's constants (dxr_gi.hlsl, cbuffer Gi, 60 floats).
struct alignas(16) GiConstants {
    float inverseViewProjection[16];
    float viewProjection[16];  // world to clip space: projects a reflection hit to its pixel
    float eye[4];              // xyz: the camera's position
    float sunDirection[4];     // xyz: toward the lighting state's sun, w: reflection ray origin bias
    float sunColor[4];         // rgb: the sun's light on a hit surface
    float ambient[4];          // rgb: the ambient light on a hit surface
    float params[4];           // x: AO rays, y: AO radius in world units, z: 1 when AO is computed, w: most cut-out retraces
    float extra[4];            // x: 1 when the sky cube is bound, y: 1 when reflections are computed
    float screen[4];           // xy: the target's size in pixels
    float sunExtra[4];         // T18: x: 1 when the frame's sun mask holds ray-traced sun visibility
    // P0.2: temporal AO accumulation (docs/audit-visual-fidelity.md).
    float prevViewProjection[16];  // the previous AO frame's view-projection, to reproject into its history
    float history[4];              // x: 1 when the previous frame's history is valid; y: weight of the new sample (1 = no history)
};
static_assert(sizeof(GiConstants) == 336);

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

using Microsoft::WRL::ComPtr;

// One uploaded scene: the packed meshes the frame plan walks, the scene's images, the painted
// terrain, their CPU bytes until uploaded, and the native resources made from them. Shared with a
// Prepared when scenes swap.
struct NativeDxrRenderer::SceneState {
    std::vector<GpuMesh> meshes;
    std::vector<float> vertices;
    std::vector<std::uint32_t> indices;
    // Skinned geometry: MeshPack's per-vertex skin stream (joints, weights, morph index, eye coords)
    // and the morph deltas, waiting until upload; then their GPU buffers. skinView is the second
    // vertex stream of skinned draws, morphBuffer the ByteAddressBuffer the skinned vertex shader reads.
    std::vector<std::uint8_t> skin;
    std::vector<float> morphs;
    ComPtr<ID3D12Resource> vertexBuffer;
    ComPtr<ID3D12Resource> indexBuffer;
    ComPtr<ID3D12Resource> skinBuffer;
    ComPtr<ID3D12Resource> morphBuffer;
    D3D12_VERTEX_BUFFER_VIEW vertexView{};
    D3D12_VERTEX_BUFFER_VIEW skinView{};
    D3D12_INDEX_BUFFER_VIEW indexView{};
    std::uint64_t skinBytes = 0, morphBytes = 0;
    // M8-C/C2: bytes in use and reserved capacity of the scene's shared geometry buffers. The
    // buffers keep their GPU virtual addresses for the life of the state: new and replaced meshes
    // are appended into the reserved room, so every existing static BLAS, skinned ray BLAS and
    // descriptor keeps pointing at valid data. A full rebuild re-reserves with slack; if an
    // incremental update ever needs more room than is reserved it falls back to a full rebuild.
    std::uint64_t vertexBytesUsed = 0, indexBytesUsed = 0;
    std::uint64_t vertexCapacityBytes = 0, indexCapacityBytes = 0;
    std::uint64_t skinCapacityBytes = 0, morphCapacityBytes = 0;
    // Resource generations: bumped when the corresponding GPU/CPU resource set changes. Geometry
    // (append/replace) changes geometryGeneration, textures/images appearanceGeneration, and each
    // mesh replacement meshGeneration. Logged with incremental updates for diagnostics.
    std::uint64_t geometryGeneration = 0, appearanceGeneration = 0, meshGeneration = 0, surroundingsGeneration = 0;
    // M8-B: CPU copies of the skinned primitives' positions/skin stream and the morph deltas, kept
    // after upload so the per-frame deformation into the ray-tracing position buffer can be done.
    struct SkinnedPrimCpu {
        std::vector<float> vertices;       // 6 floats per vertex: position xyz, normal xyz (MeshPack model space, bind pose)
        std::vector<std::uint8_t> skin;    // kSkinBytes per vertex
    };
    std::unordered_map<const GpuPrimitive*, SkinnedPrimCpu> skinnedCpu;
    std::vector<float> morphCpu;
    std::size_t primitives = 0;
    std::size_t triangles = 0;
    bool uploaded = false;

    // Images, parallel to scene.images: CPU pixels until uploaded, then the GPU texture (null for
    // ones that aren't uploadable).
    std::vector<ImageBytes> imageData;
    std::vector<ComPtr<ID3D12Resource>> images;
    std::size_t imagesUploaded = 0;

    // The scene's own skybox faces (a lot's sky at upload time, as the SDL renderer takes them in
    // renderer_upload.cpp). Kept until the upload makes the cube, then cleared.
    std::vector<scene::Image> skyFaces;

    // The painted terrain (ground), uploaded separately from the mesh list.
    bool hasTerrain = false;
    // M8-C/C2: the scene's terrain object as packScene saw it (set even when no terrain grid was
    // packed, as in a lot view whose unpainted terrain produces no grid): an incremental mesh
    // update only applies while the app keeps the same terrain object. Changes made to that same
    // terrain object (paints, roads, water sheet, imposters) are applied by refreshSurroundings;
    // a different terrain object goes through a full rebuild.
    const scene::PaintedTerrain* sceneTerrainSeen = nullptr;
    std::vector<float> terrainVertices;
    std::vector<std::uint32_t> terrainIndices;
    std::uint32_t terrainPaints = 0, terrainPaintCount = 0, terrainAlphaSize = 0, terrainCellsX = 0, terrainCellsY = 0;
    std::vector<ImageBytes> terrainPaintData;
    std::vector<std::uint8_t> terrainAlphas, terrainCells;
    ImageBytes terrainLight, terrainGradient;
    TerrainUniforms terrainUniforms{};
    ComPtr<ID3D12Resource> terrainVertexBuffer, terrainIndexBuffer;
    D3D12_VERTEX_BUFFER_VIEW terrainVertexView{};
    D3D12_INDEX_BUFFER_VIEW terrainIndexView{};
    unsigned terrainIndexCount = 0;
    ComPtr<ID3D12Resource> terrainPaintsTex, terrainAlphasTex, terrainCellsTex, terrainLightTex, terrainGradientTex;
    // T16: the terrain grid in the ray scene: its vertex count and the one BLAS built for it on the
    // first ray frame (its vertices are the terrain pass's 8-float layout, not MeshPack's).
    std::uint32_t terrainVertexCount = 0;
    ComPtr<ID3D12Resource> terrainBlasBuffer;
    UINT64 terrainBlasAddress = 0;
    bool terrainBlasTried = false;
    // T19: the lot imposters' mesh and the road quads as opaque stand-in instances in the ray scene
    // while it is the GI scene (sun shadows off): one BLAS each over their own vertex buffers (the
    // imposter index list is made absolute at pack time so the whole mesh is one BLAS).
    std::uint32_t imposterVertexCount = 0, imposterIndexCount = 0, roadVertexCount = 0;
    ComPtr<ID3D12Resource> imposterBlasBuffer, roadBlasBuffer;
    UINT64 imposterBlasAddress = 0, roadBlasAddress = 0;
    bool imposterBlasTried = false, roadBlasTried = false;

    // T19: the neighborhood's roads (a quad per road tile, its texture blended over the terrain and
    // multiplied by the terrain's light map) and the lots' imposters (flat models of each lot's
    // terrain, walls, object slices and roofs, each part textured from imposterTextures). Drawn with
    // the game's own road.vert/frag and imposter.vert/frag shaders, like the sky and terrain.
    bool hasRoads = false;
    std::vector<float> roadVertices;
    std::vector<std::uint32_t> roadIndices;
    unsigned roadIndexCount = 0;
    float roadLightMapSize = 1.0f;
    std::uint32_t roadTextureCount = 0;
    std::vector<ImageBytes> roadTextureData;
    ComPtr<ID3D12Resource> roadVertexBuffer, roadIndexBuffer, roadTexturesTex;
    D3D12_VERTEX_BUFFER_VIEW roadVertexView{};
    D3D12_INDEX_BUFFER_VIEW roadIndexView{};
    struct ImposterDraw {
        int kind = 0;  // 0 terrain, 1 wall, 2 object slice, 3 roof (PaintedTerrain::ImposterPart::Kind)
        std::uint32_t lot = 0, texture = 0;
        int lightMap = -1;
        float tint[3] = {1, 1, 1};
        std::uint32_t firstIndex = 0, indexCount = 0;
        std::int32_t vertexOffset = 0;
    };
    std::vector<ImposterDraw> imposterDraws;
    std::vector<float> imposterVertices;
    std::vector<std::uint32_t> imposterIndices;
    std::vector<ImageBytes> imposterTextureData;
    std::vector<ComPtr<ID3D12Resource>> imposterTextures;  // by the terrain's imposter texture index
    ComPtr<ID3D12Resource> imposterVertexBuffer, imposterIndexBuffer;
    D3D12_VERTEX_BUFFER_VIEW imposterVertexView{};
    D3D12_INDEX_BUFFER_VIEW imposterIndexView{};

    // T19: the neighborhood's sea/water sheet (a quad per wet tile at the water level, scene::PaintedTerrain
    // waterTiles), drawn with the water shaders' sheet mode (mode 3) through the shared ray path:
    // its base keeps what is below at (1 - reflection strength), the composite adds the ray-traced
    // reflection at reflection tint * strength. The vertices use MeshPack's 17-float layout so the
    // scene vertex shader draws them.
    bool hasWaterSheet = false;
    std::vector<float> waterSheetVertices;
    std::vector<std::uint32_t> waterSheetIndices;
    ComPtr<ID3D12Resource> waterSheetVertexBuffer, waterSheetIndexBuffer;
    D3D12_VERTEX_BUFFER_VIEW waterSheetVertexView{};
    D3D12_INDEX_BUFFER_VIEW waterSheetIndexView{};
    unsigned waterSheetIndexCount = 0;
    float waterTint[3] = {0.55f, 0.6f, 0.65f};
    float waterStrength = 0.75f;
    // T19: the terrain is a neighborhood's pool-style sea (PaintedTerrain::poolStyleSea): its sea and
    // pond surfaces use the pool-style adjustments the SDL renderer applies in drawSkirtSea.
    bool terrainPoolStyleSea = false;

    // M5.8: BLASes of the primitives used as sun-shadow casters, built the first time a shadow frame
    // needs them. Keyed by primitive (they point into this state's vertex and index buffers, so
    // they live and die with the scene state).
    struct BlasRef {
        ComPtr<ID3D12Resource> buffer;  // the batch result buffer every BLAS of one build shares
        UINT64 address = 0;             // this BLAS's acceleration structure address in it
    };
    std::unordered_map<const GpuPrimitive*, BlasRef> blas;
    std::uint64_t blasBytes = 0;
    std::size_t blasBuilt = 0;
    // Cut-out and wall-mask images kept as pixels for the shadow ray alpha test (image index -> bytes).
    std::vector<std::pair<int, ImageBytes>> cutoutImages;

    // M6: one flag per scene.envCubes entry: 1 when the cube is uploadable (six equal square faces
    // the SDL renderer would bind), so a material's env-cube reflection is on for it.
    std::vector<std::uint8_t> envCubeValid;
    float boundsLo[3] = {0, 0, 0}, boundsHi[3] = {0, 0, 0};  // the placed instances' bounds (logged)
    // M6: the instances drawn with an env-cube reflective material, by mesh name and place (logged).
    struct EnvInstance {
        std::string mesh;
        float at[3];
    };
    std::vector<EnvInstance> envInstances;

    // M6: the scene's materials by surface category (see docs/native-reflections-ao-m6.md).
    struct SurfaceClasses {
        std::size_t opaque = 0, alphaTested = 0, blended = 0, hair = 0;
        std::size_t emissive = 0, withCube = 0, envReflective = 0, specular = 0, specReflected = 0;
        std::size_t mirror = 0, pool = 0, pond = 0, sea = 0, wireframe = 0;
        float maxCubeCoef = 0.0f;
        std::size_t total() const { return opaque + alphaTested + blended; }
    };
    SurfaceClasses classes;
};

struct NativeDxrRenderer::Impl {
    // A scene packed but not uploaded yet (IRenderer::Prepared). It holds the CPU copy of the
    // meshes and mirrors the scene's materials, instances and lighting for the shared state.
    struct PreparedScene final : IRenderer::PreparedBase {
        std::shared_ptr<SceneState> scene;
        void releaseSome(std::size_t) override {}
    };

    // One texture subresource to upload: `src` holds `height` rows of `bytesPerRow` bytes.
    struct TextureJob {
        ID3D12Resource* texture = nullptr;
        UINT subresource = 0;
        const std::uint8_t* src = nullptr;
        UINT width = 0, height = 0, bytesPerRow = 0;
        D3D12_RESOURCE_STATES before = D3D12_RESOURCE_STATE_COPY_DEST;
    };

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
    // M8-C/C3: asynchronous upload queue. Uploads are recorded on their own ring of command
    // allocators/lists and executed on the same direct queue ahead of the next frame; the CPU does
    // not wait for them. Staging buffers are retired by the upload fence once the GPU copied them.
    struct UploadSlot {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        UINT64 fenceValue = 0;
    };
    static constexpr UINT kUploadSlots = 4;
    UploadSlot uploadSlots[kUploadSlots];
    UINT uploadSlotNext = 0;
    ComPtr<ID3D12Fence> uploadFence;
    HANDLE uploadEvent = nullptr;
    UINT64 uploadFenceValue = 0;
    struct UploadStaging {
        UINT64 fenceValue = 0;
        ComPtr<ID3D12Resource> resource;
    };
    std::vector<UploadStaging> uploadStaging;
    UINT64 uploadsQueued = 0;
    UINT64 lastPresentedFence = 0;  // main-fence value signalled for the most recent Present
    ComPtr<IDXGISwapChain4> swapchain;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;          // the swapchain's two back buffers
    ComPtr<ID3D12DescriptorHeap> offscreenHeap;    // one descriptor, reused by each off-screen draw
    ComPtr<ID3D12DescriptorHeap> dsvHeap;          // one depth view, reused by each render target
    UINT rtvDescriptorSize = 0;
    ComPtr<ID3D12RootSignature> rootSignature;
    ComPtr<ID3D12PipelineState> pipeline;
    ComPtr<ID3D12RootSignature> sceneRootSignature;
    // [two-sided][blend kind]: 0 opaque, 1 alpha blend, 2 additive (Add), 3 sum, 4 brighten,
    // 5 alpha blend writing depth (see the blend kind table in the PSO creation).
    ComPtr<ID3D12PipelineState> scenePipelines[2][6];
    ComPtr<ID3D12PipelineState> sceneSkinnedPipelines[6];  // dxr_skinned.vert + dxr_scene.frag, by blend kind
    ComPtr<ID3D12Resource> jointGpuBuffer;                  // mapped upload of RendererState::jointData_ (joints + morph weights)
    float* jointGpuMapped = nullptr;
    std::size_t jointGpuBytes = 0;

    // M8-B: dynamic ray geometry for animated (skinned) instances. The per-frame CPU deformation
    // writes model-space positions into mapped slices; each (instance, primitive) owns a dynamic
    // BLAS created with ALLOW_UPDATE and updated with PERFORM_UPDATE while its pose revision changes.
    struct SkinnedKey {
        const GpuPrimitive* primitive = nullptr;
        const scene::Instance* instance = nullptr;
        bool operator==(const SkinnedKey& o) const { return primitive == o.primitive && instance == o.instance; }
    };
    struct SkinnedKeyHash {
        std::size_t operator()(const SkinnedKey& k) const {
            return std::hash<const void*>{}(k.primitive) ^ (std::hash<const void*>{}(k.instance) * 1099511628211ull);
        }
    };
    struct DynamicBlas {
        ComPtr<ID3D12Resource> result;
        ComPtr<ID3D12Resource> scratch;
        UINT64 address = 0;
        UINT64 poseHash = 0;
        std::uint32_t vertexSlot = 0;  // in vertices (float3 stride 12) in skinnedRayPositions
        std::uint32_t vertexCount = 0;
        bool valid = false;
    };
    std::unordered_map<SkinnedKey, DynamicBlas, SkinnedKeyHash> skinnedBlas;
    ComPtr<ID3D12Resource> skinnedRayPositions;   // mapped upload: model-space float3 per skinned ray vertex
    float* skinnedRayPositionsMapped = nullptr;
    std::size_t skinnedRayPositionBytes = 0;
    std::uint32_t nextSkinnedVertexSlot = 0;
    std::uint64_t skinnedBlasBuilds = 0, skinnedBlasUpdates = 0;
    ComPtr<ID3D12Resource> windowDepth;            // the swapchain-sized depth buffer (reversed-Z, D32)
    UINT windowDepthWidth = 0, windowDepthHeight = 0;
    ComPtr<ID3D12Resource> drawConstants;          // mapped upload buffer: one stride of constants per draw
    std::uint8_t* drawConstantsMapped = nullptr;
    UINT64 drawConstantsCapacity = 0;
    ComPtr<ID3D12RootSignature> skyRootSignature, terrainRootSignature, spriteRootSignature;
    ComPtr<ID3D12PipelineState> skyPipeline, terrainPipeline, spritePipeline;
    ComPtr<ID3D12PipelineState> terrainDepthPipeline, roadDepthPipeline;  // P0.3 receiver visibility pre-pass (depth only)
    ComPtr<ID3D12DescriptorHeap> srvHeap;          // shader-visible textures (slots at kSrv*)
    UINT srvCapacity = 0;
    ComPtr<ID3D12DescriptorHeap> samplerHeap;      // shader-visible samplers (slots at kSampler*)
    UINT srvDescriptorSize = 0, samplerDescriptorSize = 0;
    ComPtr<ID3D12Resource> whiteTexture;
    ComPtr<ID3D12Resource> skyCube;                // the lot's or neighborhood's sky cube (6 faces)
    bool hasSky = false;
    std::vector<ComPtr<ID3D12Resource>> spriteTextures;   // UI textures by sprite texture index
    std::vector<std::array<unsigned, 2>> spriteSizes;
    ComPtr<ID3D12Resource> spriteVertices;         // mapped upload buffer: 6 vertices per sprite
    std::uint8_t* spriteVerticesMapped = nullptr;
    UINT64 spriteVerticesCapacity = 0;
    std::size_t lastSpriteCount = 0;
    bool lastHadSky = false, lastHadTerrain = false, lastHadSun = false;
    InfoQueue info;

    // M5.8: ray-traced sun shadows.
    ComPtr<ID3D12RootSignature> sunRootSignature;
    ComPtr<ID3D12StateObject> sunState;
    ComPtr<ID3D12StateObjectProperties> sunProps;
    ComPtr<ID3D12Resource> sunShaderTable;          // RayGen, Miss, SunHitGroup (64-byte records)
    ComPtr<ID3D12PipelineState> sceneDepthOnly;     // the opaque list's depth pre-pass (no render target)
    ComPtr<ID3D12PipelineState> sceneDepthOnlySkinned;   // the same for skinned (Sim) primitives
    ComPtr<ID3D12PipelineState> sceneGbufferSkinned;     // skinned G-buffer pre-pass with cut-outs/wall masks
    ComPtr<ID3D12PipelineState> sceneGbufferSolidSkinned;  // skinned G-buffer pre-pass, solid materials
    ComPtr<ID3D12GraphicsCommandList4> list4;       // the frame list as a DXR-capable list
    ComPtr<ID3D12CommandAllocator> asAllocator;     // for caster BLAS batches (executed and waited)
    ComPtr<ID3D12GraphicsCommandList4> asList;
    ComPtr<ID3D12Resource> tlas, tlasScratch;       // per-frame top level acceleration structure
    UINT tlasCapacity = 0;                          // instances the TLAS was sized for
    ComPtr<ID3D12Resource> shadowInstances;         // mapped upload: D3D12_RAYTRACING_INSTANCE_DESC per caster
    D3D12_RAYTRACING_INSTANCE_DESC* shadowInstancesMapped = nullptr;
    UINT shadowInstancesCapacity = 0;
    ComPtr<ID3D12Resource> shadowDraws;             // mapped upload: ShadowDraw per caster
    ShadowDraw* shadowDrawsMapped = nullptr;
    UINT shadowDrawsCapacity = 0;
    ComPtr<ID3D12Resource> sunMask;                 // R8_UNORM sun visibility, screen-sized
    UINT sunMaskWidth = 0, sunMaskHeight = 0;
    D3D12_RESOURCE_STATES sunMaskState = D3D12_RESOURCE_STATE_COMMON;
    // P0.3: ping-pong sun-visibility history (RGBA16F: r accumulated visibility, a camera distance).
    ComPtr<ID3D12Resource> sunHistory[2];
    D3D12_RESOURCE_STATES sunHistState[2] = {D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON};
    int sunHistCur = 0;
    bool sunHistValid = false;
    Mat4 sunPrevViewProjection{};
    Vec3 sunHistToSun{};
    float sunFrame = 0.0f;  // rotates the sun-disc sample pattern every frame
    ComPtr<ID3D12Resource> cutoutArray;             // Texture2DArray of cut-out / wall-mask textures
    UINT cutoutSlices = 0;
    std::unordered_map<int, int> cutoutSliceOf;     // scene image index -> slice in cutoutArray
    bool cutoutsTried = false;
    std::uint64_t sunFrames = 0, sunTlasBuilds = 0, sunBlasTotal = 0;
    // The caster set the TLAS was last built for: signature over the caster draws (instances,
    // primitives, materials, transforms and the scene) so a static frame reuses it as is.
    std::uint64_t tlasSignature = 0;
    UINT tlasInstances = 0;
    bool tlasValid = false;
    bool sunTlasDirty = true;

    // M6: ray-traced ambient occlusion and reflections.
    ComPtr<ID3D12RootSignature> giRootSignature;
    ComPtr<ID3D12StateObject> giState;
    ComPtr<ID3D12StateObjectProperties> giProps;
    ComPtr<ID3D12Resource> giShaderTable;           // RayGen, Miss, GiHitGroup (64-byte records)
    ComPtr<ID3D12PipelineState> sceneGbuffer;       // the opaque list's geometry pre-pass (depth + G-buffer)
    ComPtr<ID3D12PipelineState> sceneGbufferSolid;  // the same for materials without holes (no texture reads)
    ComPtr<ID3D12DescriptorHeap> giRtvHeap;         // two RTVs: the G-buffer's two targets
    UINT giRtvDescriptorSize = 0;
    ComPtr<ID3D12Resource> gbufferTarget;           // RGBA16_FLOAT: world normal xyz, reflection flag w
    ComPtr<ID3D12Resource> gbufferTarget2;          // RGBA16_FLOAT: the reflection's colour scale rgb
    D3D12_RESOURCE_STATES gbufferState = D3D12_RESOURCE_STATE_COMMON;  // both targets move together
    ComPtr<ID3D12Resource> giAo;                    // R8_UNORM ambient visibility (full or half size)
    D3D12_RESOURCE_STATES giAoState = D3D12_RESOURCE_STATE_COMMON;
    bool giAoSrvValid = false;                      // kSrvAo holds this frame's AO SRV
    bool aoHalf = false;                            // IRenderer::setAmbientOcclusionHalfSize
    float lightMapFade = 1.0f;                      // M8-C: last requested light-map fade (visual cross-fade not yet in shader)
    // M8-C crash mitigation: addMeshes/replaceMeshes only note that the app's scene changed; the
    // full re-pack and upload runs once from the frame loop after the burst of changes has gone
    // quiet (see noteGeometryChange / flushPendingGeometry). The pointer is the app's live Scene
    // (lot_ or a neighborhood's scene), valid until the next swap()/rebuildScene.
    const scene::Scene* pendingGeometryScene = nullptr;
    std::uint64_t pendingGeometryFirstNs = 0, pendingGeometryLastNs = 0, lastGeometryFlushNs = 0;
    unsigned pendingGeometryEvents = 0;
    std::vector<std::size_t> pendingReplacedMeshes;  // mesh indices the app replaced since the last flush
    // M8-C/C2 diagnostics: incremental updates applied vs full rebuilds fallen back to.
    std::uint64_t incrementalUpdates = 0, incrementalMeshesAdded = 0, incrementalMeshesReplaced = 0;
    std::uint64_t incrementalImagesUploaded = 0, incrementalFallbacks = 0;
    std::uint64_t incrementalSurroundingsRefreshes = 0, surroundingsFallbacks = 0, geometryCompactions = 0;
    std::string incrementalFailReason;
    UINT aoWidth = 0, aoHeight = 0;                 // the AO buffer's size in pixels
    bool giHalf = false;                            // the half-size flag the targets were made for
    ComPtr<ID3D12Resource> giRefl;                  // RGBA16_FLOAT reflection colour, screen-sized
    D3D12_RESOURCE_STATES giReflState = D3D12_RESOURCE_STATE_COMMON;
    ComPtr<ID3D12Resource> colourCopy;              // RGBA8 copy of the rendered frame (reflection hits)
    D3D12_RESOURCE_STATES colourCopyState = D3D12_RESOURCE_STATE_COMMON;
    ComPtr<ID3D12Resource> giAoConstants, giReflConstants;  // mapped upload: GiConstants per GI dispatch
    std::uint8_t* giAoConstantsMapped = nullptr;
    std::uint8_t* giReflConstantsMapped = nullptr;
    ComPtr<ID3D12RootSignature> compositeRootSignature;  // the reflection composite pass (3 SRVs)
    ComPtr<ID3D12PipelineState> compositePipeline;       // additive blend, no depth
    ComPtr<ID3D12PipelineState> waterPondPipeline;       // pond water base (premultiplied blend, scene root sig)
    ComPtr<ID3D12PipelineState> waterPoolPipeline;       // pool water base (alpha blend, scene root sig)
    ComPtr<ID3D12PipelineState> waterGbufferPipeline;    // water G-buffer pre-pass (normal + reflection scale)
    UINT giWidth = 0, giHeight = 0;
    float aoStrength = 0.0f;                        // IRenderer::setAmbientOcclusion (0: off)
    std::uint64_t giFrames = 0, giAoFrames = 0, giReflFrames = 0;
    bool lastHadGi = false, lastHadAo = false;

    // T14: a water draw of this frame's blended list: its row in the draw-constant / SRV table and
    // the draw itself (for its primitive and index range in the water G-buffer pass).
    struct WaterDraw {
        UINT table = 0;
        UINT count = 0, firstIndex = 0;
        INT baseVertex = 0;
        // The scene's packed buffers unless the draw has its own (the neighborhood water sheet).
        const D3D12_VERTEX_BUFFER_VIEW* vb = nullptr;
        const D3D12_INDEX_BUFFER_VIEW* ib = nullptr;
    };
    std::size_t lastWaterPond = 0, lastWaterPool = 0, lastWaterSea = 0;
    // T18 lean: per dynamic descriptor slot, the texture last written there, so unchanged per-draw
    // descriptors are not rewritten every frame (cleared when the heap is replaced or a scene loads).
    std::vector<const ID3D12Resource*> srvCache;
    // M8-D: the ray-hit texture table (kSrvGiBase + image index) and the last texture written per slot.
    std::vector<const ID3D12Resource*> giTextureCache;
    const SceneState* giTextureState = nullptr;

    // T19: neighborhood roads and lot imposters (the game's road and imposter shaders).
    ComPtr<ID3D12RootSignature> roadRootSignature, imposterRootSignature;
    ComPtr<ID3D12PipelineState> roadPipeline;
    ComPtr<ID3D12PipelineState> imposterLightPipeline, imposterTerrainPipeline, imposterWallPipeline, imposterRoofPipeline,
        imposterFadedWallPipeline, imposterFadedRoofPipeline;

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
    std::size_t lastFrameDraws = 0;
    std::size_t lastFrameTriangles = 0;
    bool debugActive = false;
    bool lost = false;
    // P0.1 (docs/audit-visual-fidelity.md): GPU timestamps per pass. Slots: 0 frame start, 1 geometry
    // and water G-buffer pre-pass done, 2 TLAS built, 3 sun rays done, 4 AO rays done, 5 scene draws
    // done, 6 reflection rays and composite done, 7 frame end (after sprites).
    static constexpr UINT kStampSlots = 8;
    ComPtr<ID3D12QueryHeap> stampHeap;
    ComPtr<ID3D12Resource> stampReadback;
    std::uint64_t stampFrequency = 0;
    std::uint64_t stampFrames = 0;
    bool stampLoggedOnce = false;
    // P0.2: ping-pong AO history (RGBA16F: r accumulated visibility, gb octahedral oriented normal,
    // a camera distance; all three take part in history rejection).
    ComPtr<ID3D12Resource> giAoHistory[2];
    D3D12_RESOURCE_STATES giAoHistState[2] = {D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON};
    int giAoHistCur = 0;
    bool giAoHistValid = false;
    Mat4 giAoPrevViewProjection{};
    float giAoFrame = 0.0f;  // P0.2: AO frame index passed to the shader to rotate the sample pattern

    // T20 (M7): optional PBR material metadata (docs/materials-m7.md), keyed by material name
    // (lower-case) or "*" for every material without its own entry. The sidecar is an external text
    // file named by the NEOTS2_PBR_MATERIALS environment variable (never part of the repository);
    // without it every material keeps the faithful defaults, which leave the look unchanged.
    struct PbrMaterial {
        float albedo[3] = {1.0f, 1.0f, 1.0f};  // multiplier on the material's diffuse colour / texture
        float roughness = 0.0f;                 // 0: no reflection-direction jitter (faithful default)
        float metallic = 0.0f;                  // 0..1: diffuse fades, reflections take the albedo
        float ior = 1.5f;                       // dielectric index of refraction: F0 = ((ior-1)/(ior+1))^2
        float emission = 1.0f;                  // scale on the material's emissive term
        float opacity = 1.0f;                   // multiplier on the alpha (cut-out test and blending; 1 = faithful)
        float cutoff = -1.0f;                   // >= 0: replaces the material's alpha-test cutoff (-1 = faithful)
    };
    std::unordered_map<std::string, PbrMaterial> pbrRegistry;
    std::unordered_map<const scene::Material*, PbrMaterial> pbrCache;  // resolved per material of the current scene
    std::size_t pbrMatched = 0;                                        // scene materials with a sidecar entry

    // M8-A: the single material record shared by raster material constants and ray-hit shading.
    // Built once per scene material from the material's own fields + optional PBR-style metadata;
    // the raster DxrMaterial (pbr0..pbr2) and the ray draw table's rows e..i are both filled from it.
    struct MaterialGpu {
        float baseColor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        float emissive[3] = {0.0f, 0.0f, 0.0f};
        float emissionScale = 1.0f;
        float albedoMul[3] = {1.0f, 1.0f, 1.0f};
        float roughness = 0.0f;
        float metallic = 0.0f;
        float ior = 1.5f;
        float transmission = 0.0f;  // hook for M10 (not driven by metadata yet)
        float opacity = 1.0f;
        float cutoff = 0.0f;         // effective alpha-test cutoff (sidecar override or material's own)
        float cutoffOverride = -1.0f;  // >= 0: sidecar replaced the material's cutoff (-1: faithful)
        float alphaMode = 0.0f;      // scene::AlphaMode as a float (0 Opaque, 1 Mask, 2 Blend, 3 Layer, 4 Add, 5 Sum, 6 Brighten)
        float baseTexture = -1.0f;   // image index or -1
        float normalTexture = -1.0f;
        float maskTexture = -1.0f;
    };
    std::unordered_map<const scene::Material*, MaterialGpu> materialGpuCache;
    static float alphaModeCode(scene::AlphaMode mode) {
        switch (mode) {
        case scene::AlphaMode::Opaque: return 0.0f;
        case scene::AlphaMode::Mask: return 1.0f;
        case scene::AlphaMode::Blend: return 2.0f;
        case scene::AlphaMode::Layer: return 3.0f;
        case scene::AlphaMode::Add: return 4.0f;
        case scene::AlphaMode::Sum: return 5.0f;
        case scene::AlphaMode::Brighten: return 6.0f;
        }
        return 0.0f;
    }
    const MaterialGpu& materialGpuFor(const scene::Material* material) {
        static const MaterialGpu fallback;
        if (material == nullptr) {
            return fallback;
        }
        if (const auto cached = materialGpuCache.find(material); cached != materialGpuCache.end()) {
            return cached->second;
        }
        MaterialGpu m;
        std::copy(material->color.begin(), material->color.end(), m.baseColor);
        for (int k = 0; k < 3; ++k) {
            m.emissive[k] = material->emissive[k];
        }
        const PbrMaterial& pbr = pbrFor(material);
        std::copy(pbr.albedo, pbr.albedo + 3, m.albedoMul);
        m.emissionScale = pbr.emission;
        m.roughness = pbr.roughness;
        m.metallic = pbr.metallic;
        m.ior = pbr.ior;
        m.opacity = pbr.opacity;
        m.cutoff = pbr.cutoff >= 0.0f ? pbr.cutoff : material->alphaReference;
        m.cutoffOverride = pbr.cutoff;
        m.alphaMode = alphaModeCode(material->alpha);
        m.baseTexture = static_cast<float>(material->image);
        m.normalTexture = static_cast<float>(material->normalMap);
        m.maskTexture = static_cast<float>(material->mask);
        return materialGpuCache.emplace(material, m).first->second;
    }

    static std::string pbrLower(std::string s) {
        for (char& c : s) {
            if (c >= 'A' && c <= 'Z') {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }
        return s;
    }

    // Reads the sidecar: one material per line, "<material name or *> key=value ...", '#' starts a
    // comment; keys albedo=r,g,b roughness=0..1 metallic=0..1 ior=1..3 emission=scale. Malformed
    // lines are reported and skipped; the defaults stay for everything not named.
    void loadPbrMaterials() {
#if defined(_MSC_VER)
        char* raw = nullptr;
        std::size_t rawSize = 0;
        const errno_t got = _dupenv_s(&raw, &rawSize, "NEOTS2_PBR_MATERIALS");
        const std::string fromEnv = got == 0 && raw != nullptr ? std::string(raw) : std::string();
        std::free(raw);
        const char* path = fromEnv.empty() ? nullptr : fromEnv.c_str();
#else
        const char* path = std::getenv("NEOTS2_PBR_MATERIALS");
#endif
        if (path == nullptr || path[0] == '\0') {
            diag::info("dxr: PBR materials: faithful default mode (no NEOTS2_PBR_MATERIALS sidecar)");
            return;
        }
        std::ifstream in(path);
        if (!in) {
            diag::warning(std::format("dxr: PBR materials: sidecar {} could not be opened; faithful default mode", path));
            return;
        }
        std::size_t lineNo = 0, entries = 0, badLines = 0;
        std::string line;
        while (std::getline(in, line)) {
            ++lineNo;
            if (const auto hash = line.find('#'); hash != std::string::npos) {
                line.erase(hash);
            }
            std::istringstream fields(line);
            std::string key;
            if (!(fields >> key)) {
                continue;
            }
            PbrMaterial m;
            bool bad = false;
            std::string token;
            while (!bad && (fields >> token)) {
                const auto eq = token.find('=');
                if (eq == std::string::npos || eq == 0 || eq + 1 >= token.size()) {
                    bad = true;
                    break;
                }
                const std::string name = pbrLower(token.substr(0, eq));
                std::string rest = token.substr(eq + 1);
                const auto numbers = [&rest](float* out, std::size_t n) {
                    for (std::size_t i = 0; i < n; ++i) {
                        const auto comma = rest.find(',');
                        const std::string part = comma == std::string::npos ? rest : rest.substr(0, comma);
                        try {
                            std::size_t used = 0;
                            out[i] = std::stof(part, &used);
                            if (used != part.size()) {
                                return false;
                            }
                        } catch (const std::exception&) {
                            return false;
                        }
                        rest = comma == std::string::npos ? std::string() : rest.substr(comma + 1);
                    }
                    return rest.empty();
                };
                float v[3] = {0, 0, 0};
                if (name == "albedo") {
                    bad = !numbers(v, 3);
                    for (int k = 0; k < 3; ++k) {
                        if (std::isfinite(v[k])) {
                            m.albedo[k] = std::max(v[k], 0.0f);
                        }
                    }
                } else if (name == "roughness") {
                    bad = !numbers(v, 1) || !std::isfinite(v[0]);
                    m.roughness = std::clamp(v[0], 0.0f, 1.0f);
                } else if (name == "metallic") {
                    bad = !numbers(v, 1) || !std::isfinite(v[0]);
                    m.metallic = std::clamp(v[0], 0.0f, 1.0f);
                } else if (name == "ior") {
                    bad = !numbers(v, 1) || !std::isfinite(v[0]);
                    m.ior = std::clamp(v[0], 1.0f, 3.0f);
                } else if (name == "emission") {
                    bad = !numbers(v, 1) || !std::isfinite(v[0]);
                    m.emission = std::clamp(v[0], 0.0f, 16.0f);
                } else if (name == "opacity") {
                    bad = !numbers(v, 1) || !std::isfinite(v[0]);
                    m.opacity = std::clamp(v[0], 0.0f, 1.0f);
                } else if (name == "cutoff") {
                    bad = !numbers(v, 1) || !std::isfinite(v[0]);
                    m.cutoff = std::clamp(v[0], 0.0f, 1.0f);
                } else {
                    bad = true;
                }
            }
            if (bad) {
                ++badLines;
                diag::warning(std::format("dxr: PBR materials: line {} not understood, skipped", lineNo));
                continue;
            }
            pbrRegistry[pbrLower(key)] = m;
            ++entries;
        }
        diag::info(std::format("dxr: PBR materials: {} entries from {} ({} lines skipped); faithful defaults for all other materials",
                               entries, path, badLines));
    }

    // The metadata in force for a scene material: its own entry, else the "*" entry, else defaults.
    const PbrMaterial& pbrFor(const scene::Material* material) {
        static const PbrMaterial faithful;
        if (material == nullptr || pbrRegistry.empty()) {
            return faithful;
        }
        if (const auto cached = pbrCache.find(material); cached != pbrCache.end()) {
            return cached->second;
        }
        PbrMaterial resolved;
        if (const auto own = pbrRegistry.find(pbrLower(material->name)); own != pbrRegistry.end()) {
            resolved = own->second;
            ++pbrMatched;
        } else if (const auto any = pbrRegistry.find("*"); any != pbrRegistry.end()) {
            resolved = any->second;
            ++pbrMatched;
        }
        return pbrCache.emplace(material, resolved).first->second;
    }

    void init(platform::Window& w, const std::filesystem::path& shaders) {
        window = &w;
        shaderFolder = shaders;
        pbrCache.clear();
        pbrMatched = 0;
        loadPbrMaterials();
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

        // The adapter must be the one that drives the monitor the game's window is on (decision Ã‚Â§5).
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
        // The same frame list seen as a DXR-capable one (BuildRaytracingAccelerationStructure, DispatchRays),
        // and a second list just for caster BLAS batches, which are executed and waited mid-frame.
        hr = list.As(&list4);
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: the command list is not a D3D12 DXR command list (" + hrText(hr) + ")");
        }
        hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&asAllocator));
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: CreateCommandAllocator (acceleration structures) failed (" + hrText(hr) + ")");
        }
        hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, asAllocator.Get(), nullptr, IID_PPV_ARGS(&asList));
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: CreateCommandList (acceleration structures) failed (" + hrText(hr) + ")");
        }
        hr = asList->Close();
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: closing the acceleration structure command list failed (" + hrText(hr) + ")");
        }
        hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: CreateFence failed (" + hrText(hr) + ")");
        }
        fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (fenceEvent == nullptr) {
            throw std::runtime_error("native dxr: CreateEventW failed");
        }
        // P0.1: GPU timestamp query heap and its read-back buffer (best effort: no timestamps if it fails).
        {
            D3D12_QUERY_HEAP_DESC qh{};
            qh.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
            qh.Count = kStampSlots;
            if (SUCCEEDED(device->CreateQueryHeap(&qh, IID_PPV_ARGS(&stampHeap)))) {
                D3D12_HEAP_PROPERTIES rbHeap{};
                rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
                D3D12_RESOURCE_DESC rbDesc{};
                rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rbDesc.Width = kStampSlots * sizeof(std::uint64_t);
                rbDesc.Height = 1;
                rbDesc.DepthOrArraySize = 1;
                rbDesc.MipLevels = 1;
                rbDesc.Format = DXGI_FORMAT_UNKNOWN;
                rbDesc.SampleDesc = {1, 0};
                rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                if (SUCCEEDED(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                              IID_PPV_ARGS(&stampReadback))) &&
                    SUCCEEDED(queue->GetTimestampFrequency(&stampFrequency)) && stampFrequency > 0) {
                    diag::info(std::format("dxr: GPU timestamps on ({} slots, {} ticks/s)", kStampSlots, stampFrequency));
                } else {
                    stampHeap.Reset();
                    stampReadback.Reset();
                }
            }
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
        D3D12_DESCRIPTOR_HEAP_DESC dsvDesc{};
        dsvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        dsvDesc.NumDescriptors = 2;  // slot 0: window depth; slot 1: the off-screen picture depth (M8-F)
        dsvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        hr = device->CreateDescriptorHeap(&dsvDesc, IID_PPV_ARGS(&dsvHeap));
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: CreateDescriptorHeap(DSV) failed (" + hrText(hr) + ")");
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

        // Shader-visible descriptor heaps: scenes, sky, terrain and sprites bind their textures and
        // samplers through root descriptor tables (slot layout at the constants above).
        D3D12_DESCRIPTOR_HEAP_DESC srvDesc{};
        srvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        srvDesc.NumDescriptors = kSrvInitialCapacity;
        srvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        hr = device->CreateDescriptorHeap(&srvDesc, IID_PPV_ARGS(&srvHeap));
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: CreateDescriptorHeap(SRV, shader visible) failed (" + hrText(hr) + ")");
        }
        srvCapacity = kSrvInitialCapacity;
        srvDescriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_DESCRIPTOR_HEAP_DESC smpDesc{};
        smpDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
        smpDesc.NumDescriptors = kSamplerCount;
        smpDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        hr = device->CreateDescriptorHeap(&smpDesc, IID_PPV_ARGS(&samplerHeap));
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: CreateDescriptorHeap(Sampler, shader visible) failed (" + hrText(hr) + ")");
        }
        samplerDescriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);

        // Samplers mirror the SDL renderer's: 0 repeat/anisotropic, 1 clamped/anisotropic, 2 point,
        // 3 sprite (linear, clamp, no mips, as spriteSampler_), 4..8 the terrain's five
        // (paints repeat, alphas/cells/gradient sprite-clamped, light map repeat), 9..17 the scene's
        // (base, light map, normal map) tables: repeat, clamped and point base samplers with a
        // clamped light map and a repeating normal map each.
        const auto makeSampler = [&](UINT slot, D3D12_FILTER filter, D3D12_TEXTURE_ADDRESS_MODE address) {
            D3D12_SAMPLER_DESC sd{};
            sd.Filter = filter;
            sd.AddressU = address;
            sd.AddressV = address;
            sd.AddressW = address;
            sd.MaxAnisotropy = 8;
            sd.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
            sd.MinLOD = 0;
            sd.MaxLOD = D3D12_FLOAT32_MAX;
            device->CreateSampler(&sd, samplerCpu(slot));
        };
        constexpr D3D12_FILTER kAniso = D3D12_FILTER_ANISOTROPIC;
        constexpr D3D12_FILTER kPoint = D3D12_FILTER_MIN_MAG_MIP_POINT;
        constexpr D3D12_FILTER kSprite = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        constexpr D3D12_TEXTURE_ADDRESS_MODE kWrap = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        constexpr D3D12_TEXTURE_ADDRESS_MODE kClamp = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        makeSampler(0, kAniso, kWrap);
        makeSampler(1, kAniso, kClamp);
        makeSampler(2, kPoint, kWrap);
        makeSampler(kSamplerSprite, kSprite, kClamp);
        makeSampler(kSamplerTerrain + 0, kAniso, kWrap);
        makeSampler(kSamplerTerrain + 1, kSprite, kClamp);
        makeSampler(kSamplerTerrain + 2, kSprite, kClamp);
        makeSampler(kSamplerTerrain + 3, kAniso, kWrap);
        makeSampler(kSamplerTerrain + 4, kSprite, kClamp);
        makeSampler(kSamplerPairRepeat + 0, kAniso, kWrap);
        makeSampler(kSamplerPairRepeat + 1, kAniso, kClamp);
        makeSampler(kSamplerPairRepeat + 2, kAniso, kWrap);
        makeSampler(kSamplerPairClamped + 0, kAniso, kClamp);
        makeSampler(kSamplerPairClamped + 1, kAniso, kClamp);
        makeSampler(kSamplerPairClamped + 2, kAniso, kWrap);
        makeSampler(kSamplerPairPoint + 0, kPoint, kWrap);
        makeSampler(kSamplerPairPoint + 1, kAniso, kClamp);
        makeSampler(kSamplerPairPoint + 2, kAniso, kWrap);

        // A 1x1 white texture: untextured surfaces and sprites without a picture.
        {
            const std::uint8_t whitePixel[4] = {255, 255, 255, 255};
            whiteTexture = makeTexture2D(1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, 1);
            std::vector<TextureJob> whiteJob;
            whiteJob.push_back({whiteTexture.Get(), 0, whitePixel, 1, 1, 4});
            if (!whiteTexture || !uploadTextures(whiteJob)) {
                throw std::runtime_error("native dxr: making the white texture failed");
            }
            fillStaticSrvs(nullptr);
        }

        // The scene pass: per draw vertex constants (Frame, b0) and material constants (Material,
        // b1), a table of three textures (base, light map, normal map) and three samplers, the
        // frame's sun visibility mask (M5.8) in a table of its own, the draw's wall mask (a wall's
        // door and window mask) in another, and (M6) the frame's ray-traced ambient visibility and
        // reflection colour in a third;
        // MeshPack's 17-float vertex layout as input (with its tangent at 56), reversed-Z depth.
        D3D12_ROOT_PARAMETER sceneParams[9]{};
        sceneParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        sceneParams[0].Descriptor = {0, 0};
        sceneParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        sceneParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        sceneParams[1].Descriptor = {1, 0};
        sceneParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_DESCRIPTOR_RANGE sceneSrvRange{};
        sceneSrvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        sceneSrvRange.NumDescriptors = kDrawBaseCount;
        sceneSrvRange.BaseShaderRegister = 0;
        sceneSrvRange.RegisterSpace = 0;
        sceneParams[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        sceneParams[2].DescriptorTable = {1, &sceneSrvRange};
        sceneParams[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_DESCRIPTOR_RANGE sceneSmpRange{};
        sceneSmpRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        sceneSmpRange.NumDescriptors = kDrawBaseCount;
        sceneSmpRange.BaseShaderRegister = 0;
        sceneSmpRange.RegisterSpace = 0;
        sceneParams[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        sceneParams[3].DescriptorTable = {1, &sceneSmpRange};
        sceneParams[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_DESCRIPTOR_RANGE sunMaskRange{};
        sunMaskRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        sunMaskRange.NumDescriptors = 1;
        sunMaskRange.BaseShaderRegister = 3;
        sunMaskRange.RegisterSpace = 0;
        sceneParams[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        sceneParams[4].DescriptorTable = {1, &sunMaskRange};
        sceneParams[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_DESCRIPTOR_RANGE wallMaskRange{};
        wallMaskRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        wallMaskRange.NumDescriptors = 1;
        wallMaskRange.BaseShaderRegister = 4;
        wallMaskRange.RegisterSpace = 0;
        sceneParams[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        sceneParams[5].DescriptorTable = {1, &wallMaskRange};
        sceneParams[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_DESCRIPTOR_RANGE giRange{};
        giRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        giRange.NumDescriptors = 1;
        giRange.BaseShaderRegister = 5;
        giRange.RegisterSpace = 0;
        sceneParams[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        sceneParams[6].DescriptorTable = {1, &giRange};
        sceneParams[6].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        // P0 bug fix: the skinned scene vertex shader reads the renderer's joint/morph table (t6) and
        // the scene's morph deltas (t7) as raw SRVs (vertex stage only; the pixel stage's t0..t5 tables
        // are separate).
        sceneParams[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        sceneParams[7].Descriptor = {6, 0};
        sceneParams[7].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
        sceneParams[8].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        sceneParams[8].Descriptor = {7, 0};
        sceneParams[8].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
        sceneRootSignature = createRootSignature(sceneParams, 9, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT, "scene");

        const std::filesystem::path sceneVsPath = shaderFolder / "dxr_scene.vert.dxil";
        const std::filesystem::path scenePsPath = shaderFolder / "dxr_scene.frag.dxil";
        const std::vector<std::uint8_t> sceneVs = readFile(sceneVsPath);
        const std::vector<std::uint8_t> scenePs = readFile(scenePsPath);
        if (sceneVs.empty() || scenePs.empty()) {
            throw std::runtime_error("native dxr: missing compiled shaders in " + diag::utf8(shaderFolder) +
                                     " (dxr_scene.vert.dxil / dxr_scene.frag.dxil)");
        }
        const D3D12_INPUT_ELEMENT_DESC sceneLayout[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 2, DXGI_FORMAT_R32G32_FLOAT, 0, 36, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"COLOR", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 44, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"TANGENT", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 56, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        };
        D3D12_GRAPHICS_PIPELINE_STATE_DESC scenePsoDesc{};
        scenePsoDesc.pRootSignature = sceneRootSignature.Get();
        scenePsoDesc.VS = {sceneVs.data(), sceneVs.size()};
        scenePsoDesc.PS = {scenePs.data(), scenePs.size()};
        scenePsoDesc.BlendState.RenderTarget[0].BlendEnable = FALSE;
        scenePsoDesc.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE;
        scenePsoDesc.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_ZERO;
        scenePsoDesc.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
        scenePsoDesc.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
        scenePsoDesc.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;
        scenePsoDesc.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
        scenePsoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        scenePsoDesc.SampleMask = UINT_MAX;
        scenePsoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        scenePsoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
        scenePsoDesc.RasterizerState.FrontCounterClockwise = FALSE;
        scenePsoDesc.RasterizerState.DepthClipEnable = TRUE;
        scenePsoDesc.DepthStencilState.DepthEnable = TRUE;
        scenePsoDesc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        scenePsoDesc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
        scenePsoDesc.DepthStencilState.StencilEnable = FALSE;
        scenePsoDesc.InputLayout = {sceneLayout, static_cast<UINT>(std::size(sceneLayout))};
        scenePsoDesc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
        scenePsoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        scenePsoDesc.NumRenderTargets = 1;
        scenePsoDesc.RTVFormats[0] = kFormat;
        scenePsoDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        scenePsoDesc.SampleDesc = {1, 0};
        // Six blend kinds as the SDL renderer builds them, each single- or double-sided (cull is
        // NONE for both for now, see below): 0 opaque; 1 alpha blend (SRC_ALPHA / 1-SRC_ALPHA, alpha
        // 1 / 1-SRC_ALPHA); 2 Add (SRC_ALPHA / ONE, alpha 0 / 1); 3 Sum (ONE / ONE, alpha 0 / 1);
        // 4 Brighten (ONE / SRC_ALPHA, alpha 0 / 1); 5 alpha blend that writes depth (blended hair /
        // blendWritesDepth). Kinds 1-4 keep the depth test but not the write, like the layers pass.
        struct BlendKind {
            bool enable;
            D3D12_BLEND src, dst, srcAlpha, dstAlpha;
            bool depthWrite;
        };
        const BlendKind blendKinds[6] = {
            {false, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, true},
            {true, D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_ONE, D3D12_BLEND_INV_SRC_ALPHA, false},
            {true, D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_ONE, false},
            {true, D3D12_BLEND_ONE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_ONE, false},
            {true, D3D12_BLEND_ONE, D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_ZERO, D3D12_BLEND_ONE, false},
            {true, D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_ONE, D3D12_BLEND_INV_SRC_ALPHA, true},
        };
        for (int twoSided = 0; twoSided < 2; ++twoSided) {
            for (int blend = 0; blend < 6; ++blend) {
                // Both-sided rasterising for every scene draw for now: the scene's assets disagree on
                // winding (authored meshes wind clockwise-front, the procedural ground the other way),
                // and depth testing hides the back faces of closed geometry anyway. Back-face culling
                // per material is a later optimisation once a per-primitive winding rule is established.
                scenePsoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
                scenePsoDesc.RasterizerState.FrontCounterClockwise = FALSE;
                const BlendKind& bk = blendKinds[blend];
                scenePsoDesc.DepthStencilState.DepthWriteMask = bk.depthWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
                scenePsoDesc.BlendState.RenderTarget[0].BlendEnable = bk.enable ? TRUE : FALSE;
                scenePsoDesc.BlendState.RenderTarget[0].SrcBlend = bk.src;
                scenePsoDesc.BlendState.RenderTarget[0].DestBlend = bk.dst;
                scenePsoDesc.BlendState.RenderTarget[0].SrcBlendAlpha = bk.srcAlpha;
                scenePsoDesc.BlendState.RenderTarget[0].DestBlendAlpha = bk.dstAlpha;
                hr = device->CreateGraphicsPipelineState(&scenePsoDesc, IID_PPV_ARGS(&scenePipelines[twoSided][blend]));
                if (FAILED(hr)) {
                    throw std::runtime_error("native dxr: creating a scene raster pipeline failed (" + hrText(hr) + ")");
                }
            }
        }
        // P0 bug fix: skinned (Sim) scene pipelines: dxr_skinned.vert poses each vertex on the GPU from
        // the joint/morph table and the per-vertex skin stream, then the same dxr_scene.frag shades it.
        // The second input stream is MeshPack's skin data (joints u8x4, weights f32x4, morph index u32,
        // eye coordinates f32x2); skinned surfaces are rasterised two-sided.
        {
            const std::vector<std::uint8_t> skinnedVs = readFile(shaderFolder / "dxr_skinned.vert.dxil");
            if (skinnedVs.empty()) {
                throw std::runtime_error("native dxr: missing compiled shader in " + diag::utf8(shaderFolder) + " (dxr_skinned.vert.dxil)");
            }
            const D3D12_INPUT_ELEMENT_DESC skinLayout[] = {
                {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"TEXCOORD", 2, DXGI_FORMAT_R32G32_FLOAT, 0, 36, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"COLOR", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 44, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"TANGENT", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 56, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"JOINTS", 0, DXGI_FORMAT_R8G8B8A8_UINT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"WEIGHTS", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 4, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"MORPHVER", 0, DXGI_FORMAT_R32_UINT, 1, 20, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"EYEUV", 0, DXGI_FORMAT_R32G32_FLOAT, 1, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            };
            D3D12_GRAPHICS_PIPELINE_STATE_DESC skinDesc = scenePsoDesc;
            skinDesc.VS = {skinnedVs.data(), skinnedVs.size()};
            skinDesc.InputLayout = {skinLayout, static_cast<UINT>(std::size(skinLayout))};
            skinDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            skinDesc.RasterizerState.FrontCounterClockwise = FALSE;
            for (int blend = 0; blend < 6; ++blend) {
                const BlendKind& k = blendKinds[blend];
                skinDesc.BlendState.RenderTarget[0].BlendEnable = k.enable ? TRUE : FALSE;
                skinDesc.BlendState.RenderTarget[0].SrcBlend = k.src;
                skinDesc.BlendState.RenderTarget[0].DestBlend = k.dst;
                skinDesc.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
                skinDesc.BlendState.RenderTarget[0].SrcBlendAlpha = k.srcAlpha;
                skinDesc.BlendState.RenderTarget[0].DestBlendAlpha = k.dstAlpha;
                skinDesc.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
                skinDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
                skinDesc.DepthStencilState.DepthWriteMask = k.depthWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
                hr = device->CreateGraphicsPipelineState(&skinDesc, IID_PPV_ARGS(&sceneSkinnedPipelines[blend]));
                if (FAILED(hr)) {
                    throw std::runtime_error("native dxr: creating a skinned scene pipeline failed (" + hrText(hr) + ")");
                }
            }
        }
        // The depth pre-pass of the opaque list (M5.8): the scene vertex shader and dxr_depth.frag
        // (which only discards alpha-tested cut-outs), no render target, the same reversed-Z depth
        // state. The ray generator reads the depth it leaves.
        {
            const std::filesystem::path depthPsPath = shaderFolder / "dxr_depth.frag.dxil";
            const std::vector<std::uint8_t> depthPs = readFile(depthPsPath);
            if (depthPs.empty()) {
                throw std::runtime_error("native dxr: missing compiled shader in " + diag::utf8(shaderFolder) + " (dxr_depth.frag.dxil)");
            }
            D3D12_GRAPHICS_PIPELINE_STATE_DESC depthPso{};
            depthPso.pRootSignature = sceneRootSignature.Get();
            depthPso.VS = {sceneVs.data(), sceneVs.size()};
            depthPso.PS = {depthPs.data(), depthPs.size()};
            depthPso.SampleMask = UINT_MAX;
            depthPso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            depthPso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            depthPso.RasterizerState.DepthClipEnable = TRUE;
            depthPso.DepthStencilState.DepthEnable = TRUE;
            depthPso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            depthPso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
            depthPso.InputLayout = {sceneLayout, static_cast<UINT>(std::size(sceneLayout))};
            depthPso.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
            depthPso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            depthPso.NumRenderTargets = 0;
            depthPso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
            depthPso.SampleDesc = {1, 0};
            hr = device->CreateGraphicsPipelineState(&depthPso, IID_PPV_ARGS(&sceneDepthOnly));
            if (FAILED(hr)) {
                throw std::runtime_error("native dxr: creating the scene depth pre-pass pipeline failed (" + hrText(hr) + ")");
            }
        }
        // The geometry pre-pass of the opaque list (M6): the same vertex shader, dxr_gbuffer.frag
        // (wall-mask holes and alpha-tested cut-outs discarded, like the scene shader) and the depth
        // state, writing the world normal and reflection flag to the G-buffer target.
        {
            const std::filesystem::path gbufferPsPath = shaderFolder / "dxr_gbuffer.frag.dxil";
            const std::vector<std::uint8_t> gbufferPs = readFile(gbufferPsPath);
            if (gbufferPs.empty()) {
                throw std::runtime_error("native dxr: missing compiled shader in " + diag::utf8(shaderFolder) + " (dxr_gbuffer.frag.dxil)");
            }
            D3D12_GRAPHICS_PIPELINE_STATE_DESC gbufPso{};
            gbufPso.pRootSignature = sceneRootSignature.Get();
            gbufPso.VS = {sceneVs.data(), sceneVs.size()};
            gbufPso.PS = {gbufferPs.data(), gbufferPs.size()};
            gbufPso.BlendState.RenderTarget[0].BlendEnable = FALSE;
            gbufPso.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE;
            gbufPso.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_ZERO;
            gbufPso.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
            gbufPso.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
            gbufPso.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;
            gbufPso.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
            gbufPso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            gbufPso.SampleMask = UINT_MAX;
            gbufPso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            gbufPso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            gbufPso.RasterizerState.DepthClipEnable = TRUE;
            gbufPso.DepthStencilState.DepthEnable = TRUE;
            gbufPso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            gbufPso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
            gbufPso.InputLayout = {sceneLayout, static_cast<UINT>(std::size(sceneLayout))};
            gbufPso.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
            gbufPso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            gbufPso.NumRenderTargets = 2;
            gbufPso.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
            gbufPso.RTVFormats[1] = DXGI_FORMAT_R16G16B16A16_FLOAT;  // the reflection's colour scale
            gbufPso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
            gbufPso.SampleDesc = {1, 0};
            hr = device->CreateGraphicsPipelineState(&gbufPso, IID_PPV_ARGS(&sceneGbuffer));
            if (FAILED(hr)) {
                throw std::runtime_error("native dxr: creating the scene geometry pre-pass pipeline failed (" + hrText(hr) + ")");
            }
            // The same pipeline with the solid shader: dxr_gbuffer_solid.frag only writes the normal
            // and the reflection flag (materials with neither a wall mask nor an alpha test).
            const std::filesystem::path gbufSolidPsPath = shaderFolder / "dxr_gbuffer_solid.frag.dxil";
            const std::vector<std::uint8_t> gbufSolidPs = readFile(gbufSolidPsPath);
            if (gbufSolidPs.empty()) {
                throw std::runtime_error("native dxr: missing compiled shader in " + diag::utf8(shaderFolder) + " (dxr_gbuffer_solid.frag.dxil)");
            }
            gbufPso.PS = {gbufSolidPs.data(), gbufSolidPs.size()};
            hr = device->CreateGraphicsPipelineState(&gbufPso, IID_PPV_ARGS(&sceneGbufferSolid));
            if (FAILED(hr)) {
                throw std::runtime_error("native dxr: creating the solid scene geometry pre-pass pipeline failed (" + hrText(hr) + ")");
            }
        }
        // Skinned (Sim) variants of the depth and G-buffer pre-pass pipelines: dxr_skinned.vert poses
        // the vertices exactly as the raster skinned scene pipelines do, so Sim pixels write their own
        // depth, world normal and reflection flag. The reflection composite and AO then see the Sim
        // surface instead of the background behind it.
        {
            const std::vector<std::uint8_t> skinnedVs = readFile(shaderFolder / "dxr_skinned.vert.dxil");
            const std::vector<std::uint8_t> depthPs = readFile(shaderFolder / "dxr_depth.frag.dxil");
            const std::vector<std::uint8_t> gbufferPs = readFile(shaderFolder / "dxr_gbuffer.frag.dxil");
            const std::vector<std::uint8_t> gbufSolidPs = readFile(shaderFolder / "dxr_gbuffer_solid.frag.dxil");
            if (skinnedVs.empty() || depthPs.empty() || gbufferPs.empty() || gbufSolidPs.empty()) {
                throw std::runtime_error("native dxr: missing compiled shader for the skinned pre-pass pipelines");
            }
            const D3D12_INPUT_ELEMENT_DESC skinLayout[] = {
                {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"TEXCOORD", 2, DXGI_FORMAT_R32G32_FLOAT, 0, 36, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"COLOR", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 44, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"TANGENT", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 56, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"JOINTS", 0, DXGI_FORMAT_R8G8B8A8_UINT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"WEIGHTS", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 4, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"MORPHVER", 0, DXGI_FORMAT_R32_UINT, 1, 20, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"EYEUV", 0, DXGI_FORMAT_R32G32_FLOAT, 1, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            };
            D3D12_GRAPHICS_PIPELINE_STATE_DESC skinnedPre{};
            skinnedPre.pRootSignature = sceneRootSignature.Get();
            skinnedPre.VS = {skinnedVs.data(), skinnedVs.size()};
            skinnedPre.SampleMask = UINT_MAX;
            skinnedPre.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            skinnedPre.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            skinnedPre.RasterizerState.DepthClipEnable = TRUE;
            skinnedPre.DepthStencilState.DepthEnable = TRUE;
            skinnedPre.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            skinnedPre.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
            skinnedPre.InputLayout = {skinLayout, static_cast<UINT>(std::size(skinLayout))};
            skinnedPre.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
            skinnedPre.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            skinnedPre.DSVFormat = DXGI_FORMAT_D32_FLOAT;
            skinnedPre.SampleDesc = {1, 0};
            // Depth-only pre-pass.
            skinnedPre.PS = {depthPs.data(), depthPs.size()};
            skinnedPre.NumRenderTargets = 0;
            hr = device->CreateGraphicsPipelineState(&skinnedPre, IID_PPV_ARGS(&sceneDepthOnlySkinned));
            if (FAILED(hr)) {
                throw std::runtime_error("native dxr: creating the skinned depth pre-pass pipeline failed (" + hrText(hr) + ")");
            }
            // G-buffer pre-pass: cut-out shader and solid shader.
            skinnedPre.PS = {gbufferPs.data(), gbufferPs.size()};
            skinnedPre.BlendState.RenderTarget[0].BlendEnable = FALSE;
            skinnedPre.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE;
            skinnedPre.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_ZERO;
            skinnedPre.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
            skinnedPre.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
            skinnedPre.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;
            skinnedPre.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
            skinnedPre.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            skinnedPre.NumRenderTargets = 2;
            skinnedPre.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
            skinnedPre.RTVFormats[1] = DXGI_FORMAT_R16G16B16A16_FLOAT;
            hr = device->CreateGraphicsPipelineState(&skinnedPre, IID_PPV_ARGS(&sceneGbufferSkinned));
            if (FAILED(hr)) {
                throw std::runtime_error("native dxr: creating the skinned geometry pre-pass pipeline failed (" + hrText(hr) + ")");
            }
            skinnedPre.PS = {gbufSolidPs.data(), gbufSolidPs.size()};
            hr = device->CreateGraphicsPipelineState(&skinnedPre, IID_PPV_ARGS(&sceneGbufferSolidSkinned));
            if (FAILED(hr)) {
                throw std::runtime_error("native dxr: creating the skinned solid geometry pre-pass pipeline failed (" + hrText(hr) + ")");
            }
        }
        // T14: water surfaces (dxr_water.frag / dxr_water_gbuffer.frag) on the scene vertex shader and
        // root signature. The base pipelines draw the non-reflected part of pond water (premultiplied
        // ONE / 1-SRC_ALPHA) and pool water (SRC_ALPHA / 1-SRC_ALPHA) over the blended pass, writing
        // depth so the reflection pass reconstructs the water surface from the depth buffer. The
        // water G-buffer pipeline (two targets, depth test against the opaque depth, no depth write,
        // no blend) marks the water pixels reflective with their perturbed normal before the ray
        // passes; the shared GI reflection dispatch then traces their mirror rays.
        {
            const std::vector<std::uint8_t> waterPs = readFile(shaderFolder / "dxr_water.frag.dxil");
            const std::vector<std::uint8_t> waterGbufPs = readFile(shaderFolder / "dxr_water_gbuffer.frag.dxil");
            if (waterPs.empty() || waterGbufPs.empty()) {
                throw std::runtime_error("native dxr: missing compiled shader in " + diag::utf8(shaderFolder) +
                                         " (dxr_water.frag.dxil / dxr_water_gbuffer.frag.dxil)");
            }
            D3D12_GRAPHICS_PIPELINE_STATE_DESC waterPso{};
            waterPso.pRootSignature = sceneRootSignature.Get();
            waterPso.VS = {sceneVs.data(), sceneVs.size()};
            waterPso.PS = {waterPs.data(), waterPs.size()};
            waterPso.BlendState.RenderTarget[0].BlendEnable = TRUE;
            waterPso.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE;
            waterPso.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
            waterPso.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
            waterPso.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
            waterPso.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
            waterPso.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
            waterPso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            waterPso.SampleMask = UINT_MAX;
            waterPso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            waterPso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            waterPso.RasterizerState.DepthClipEnable = TRUE;
            waterPso.DepthStencilState.DepthEnable = TRUE;
            waterPso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            waterPso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
            waterPso.DepthStencilState.StencilEnable = FALSE;
            waterPso.InputLayout = {sceneLayout, static_cast<UINT>(std::size(sceneLayout))};
            waterPso.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
            waterPso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            waterPso.NumRenderTargets = 1;
            waterPso.RTVFormats[0] = kFormat;
            waterPso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
            waterPso.SampleDesc = {1, 0};
            hr = device->CreateGraphicsPipelineState(&waterPso, IID_PPV_ARGS(&waterPondPipeline));
            if (FAILED(hr)) {
                throw std::runtime_error("native dxr: creating the pond water pipeline failed (" + hrText(hr) + ")");
            }
            waterPso.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
            hr = device->CreateGraphicsPipelineState(&waterPso, IID_PPV_ARGS(&waterPoolPipeline));
            if (FAILED(hr)) {
                throw std::runtime_error("native dxr: creating the pool water pipeline failed (" + hrText(hr) + ")");
            }
            waterPso.PS = {waterGbufPs.data(), waterGbufPs.size()};
            waterPso.BlendState.RenderTarget[0].BlendEnable = FALSE;
            waterPso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
            waterPso.NumRenderTargets = 2;
            waterPso.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
            waterPso.RTVFormats[1] = DXGI_FORMAT_R16G16B16A16_FLOAT;
            hr = device->CreateGraphicsPipelineState(&waterPso, IID_PPV_ARGS(&waterGbufferPipeline));
            if (FAILED(hr)) {
                throw std::runtime_error("native dxr: creating the water G-buffer pipeline failed (" + hrText(hr) + ")");
            }
        }

        // The sky, terrain and sprite passes reuse the game's own compiled shaders (the same DXIL
        // the SDL GPU renderer loads) with native root signatures matching their register spaces:
        // sky.vert/frag (Camera b0 space3, cube t0/s0 space2), terrain.vert/frag (Frame b0 space1,
        // Terrain b0 space3, arrays/light map t0..t4 + s0..s4 space2), ui.vert/frag (Screen b0
        // space1, Picture b0 space3, image t0/s0 space2).
        const auto requireShader = [&](const char* name) {
            std::vector<std::uint8_t> bytes = readFile(shaderFolder / name);
            if (bytes.empty()) {
                throw std::runtime_error(std::string("native dxr: missing compiled shader ") + name + " in " + diag::utf8(shaderFolder));
            }
            return bytes;
        };
        const std::vector<std::uint8_t> skyVs = requireShader("sky.vert.dxil");
        const std::vector<std::uint8_t> skyPs = requireShader("sky.frag.dxil");
        const std::vector<std::uint8_t> terrainVs = requireShader("terrain.vert.dxil");
        const std::vector<std::uint8_t> terrainPs = requireShader("dxr_terrain.frag.dxil");  // P0.3 native receiver variant (AO + sun)
        const std::vector<std::uint8_t> spriteVs = requireShader("ui.vert.dxil");
        const std::vector<std::uint8_t> spritePs = requireShader("ui.frag.dxil");

        // Sky root signature: Camera constants (b0 space3), cube (t0 space2), sampler (s0 space2).
        D3D12_ROOT_PARAMETER skyParams[3]{};
        skyParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        skyParams[0].Constants = {0, 3, 12};
        skyParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_DESCRIPTOR_RANGE skySrvRange{};
        skySrvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        skySrvRange.NumDescriptors = 1;
        skySrvRange.BaseShaderRegister = 0;
        skySrvRange.RegisterSpace = 2;
        skyParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        skyParams[1].DescriptorTable = {1, &skySrvRange};
        skyParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_DESCRIPTOR_RANGE skySmpRange{};
        skySmpRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        skySmpRange.NumDescriptors = 1;
        skySmpRange.BaseShaderRegister = 0;
        skySmpRange.RegisterSpace = 2;
        skyParams[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        skyParams[2].DescriptorTable = {1, &skySmpRange};
        skyParams[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        skyRootSignature = createRootSignature(skyParams, 3, D3D12_ROOT_SIGNATURE_FLAG_NONE, "sky");

        // Terrain root signature: view-projection (b0 space1), TerrainUniforms (b0 space3, 20
        // floats), five textures (t0..t4 space2) and their samplers (s0..s4 space2).
        D3D12_ROOT_PARAMETER terrainParams[8]{};
        terrainParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        terrainParams[0].Constants = {0, 1, 16};
        terrainParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
        terrainParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        terrainParams[1].Constants = {0, 3, 20};
        terrainParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_DESCRIPTOR_RANGE terrainSrvRange{};
        terrainSrvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        terrainSrvRange.NumDescriptors = 5;
        terrainSrvRange.BaseShaderRegister = 0;
        terrainSrvRange.RegisterSpace = 2;
        terrainParams[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        terrainParams[2].DescriptorTable = {1, &terrainSrvRange};
        terrainParams[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_DESCRIPTOR_RANGE terrainSmpRange{};
        terrainSmpRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        terrainSmpRange.NumDescriptors = 5;
        terrainSmpRange.BaseShaderRegister = 0;
        terrainSmpRange.RegisterSpace = 2;
        terrainParams[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        terrainParams[3].DescriptorTable = {1, &terrainSmpRange};
        terrainParams[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        // P0.3 native receiver visibility: the frame's AO buffer (t5) and sun mask (t6), plus the
        // visibility constants (b1 space3: AO strength, AO half-size flag, sun traced flag).
        D3D12_DESCRIPTOR_RANGE terrainAoRange{};
        terrainAoRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        terrainAoRange.NumDescriptors = 1;
        terrainAoRange.BaseShaderRegister = 5;
        terrainAoRange.RegisterSpace = 2;
        terrainParams[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        terrainParams[4].DescriptorTable = {1, &terrainAoRange};
        terrainParams[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_DESCRIPTOR_RANGE terrainSunRange = terrainAoRange;
        terrainSunRange.BaseShaderRegister = 6;
        terrainParams[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        terrainParams[5].DescriptorTable = {1, &terrainSunRange};
        terrainParams[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        terrainParams[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        terrainParams[6].Constants = {1, 3, 4};
        terrainParams[6].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        terrainRootSignature = createRootSignature(terrainParams, 7, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT, "terrain");

        // Sprite root signature: screen size (b0 space1), picture (b0 space3), texture (t0 space2),
        // sampler (s0 space2).
        D3D12_ROOT_PARAMETER spriteParams[4]{};
        spriteParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        spriteParams[0].Constants = {0, 1, 4};
        spriteParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
        spriteParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        spriteParams[1].Constants = {0, 3, 4};
        spriteParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_DESCRIPTOR_RANGE spriteSrvRange{};
        spriteSrvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        spriteSrvRange.NumDescriptors = 1;
        spriteSrvRange.BaseShaderRegister = 0;
        spriteSrvRange.RegisterSpace = 2;
        spriteParams[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        spriteParams[2].DescriptorTable = {1, &spriteSrvRange};
        spriteParams[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_DESCRIPTOR_RANGE spriteSmpRange{};
        spriteSmpRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        spriteSmpRange.NumDescriptors = 1;
        spriteSmpRange.BaseShaderRegister = 0;
        spriteSmpRange.RegisterSpace = 2;
        spriteParams[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        spriteParams[3].DescriptorTable = {1, &spriteSmpRange};
        spriteParams[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        spriteRootSignature = createRootSignature(spriteParams, 4, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT, "sprite");

        // T19: the neighborhood road and lot imposter root signatures (the game's road/imposter
        // shaders' register spaces): view-projection (b0 space1, vertex), the pass's own constants
        // (b0 space3, pixel: 4 floats for Road, 12 for Part), the textures (t0.. space2) and a pair of
        // samplers (s0..s1 space2).
        const auto neighborhoodRoot = [&](UINT pixelConstants, UINT srvTables, const char* what) {
            D3D12_ROOT_PARAMETER params[7]{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[0].Constants = {0, 1, 16};
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[1].Constants = {0, 3, pixelConstants};
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            D3D12_DESCRIPTOR_RANGE srvRange{};
            srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            srvRange.NumDescriptors = 1;
            srvRange.BaseShaderRegister = 0;
            srvRange.RegisterSpace = 2;
            D3D12_DESCRIPTOR_RANGE srvRange1{};
            srvRange1.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            srvRange1.NumDescriptors = 1;
            srvRange1.BaseShaderRegister = 1;
            srvRange1.RegisterSpace = 2;
            D3D12_DESCRIPTOR_RANGE both = srvRange;  // one table of two consecutive descriptors (roads)
            both.NumDescriptors = 2;
            if (srvTables == 1) {
                // One table: t0 = road texture array, t1 = the terrain light map next to it.
                params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                params[2].DescriptorTable = {1, &both};
                params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            } else {
                // Two tables of one: t0 = the imposter's texture, t1 = its second picture (never used
                // apart from the snow layers, which stay out).
                params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                params[2].DescriptorTable = {1, &srvRange};
                params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
                params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                params[3].DescriptorTable = {1, &srvRange1};
                params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            }
            D3D12_DESCRIPTOR_RANGE smpRange{};
            smpRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
            smpRange.NumDescriptors = 2;
            smpRange.BaseShaderRegister = 0;
            smpRange.RegisterSpace = 2;
            const UINT samplerParam = srvTables == 1 ? 3 : 4;
            params[samplerParam].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[samplerParam].DescriptorTable = {1, &smpRange};
            params[samplerParam].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            // P0.3: roads (srvTables == 1) also receive the frame's AO buffer (t5) and sun mask (t6)
            // plus the visibility constants (b1 space3). Imposters keep the old four-parameter shape.
            if (srvTables == 1) {
                D3D12_DESCRIPTOR_RANGE aoRange{};
                aoRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
                aoRange.NumDescriptors = 1;
                aoRange.BaseShaderRegister = 5;
                aoRange.RegisterSpace = 2;
                params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                params[4].DescriptorTable = {1, &aoRange};
                params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
                D3D12_DESCRIPTOR_RANGE sunRange = aoRange;
                sunRange.BaseShaderRegister = 6;
                params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                params[5].DescriptorTable = {1, &sunRange};
                params[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
                params[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                params[6].Constants = {1, 3, 4};
                params[6].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
                return createRootSignature(params, 7, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT, what);
            }
            return createRootSignature(params, samplerParam + 1, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT, what);
        };
        roadRootSignature = neighborhoodRoot(4, 1, "road");
        imposterRootSignature = neighborhoodRoot(12, 2, "lot imposter");

        const auto makePso = [&](const char* what, ID3D12RootSignature* rootSignature, const std::vector<std::uint8_t>& vs,
                                 const std::vector<std::uint8_t>& ps, const D3D12_INPUT_ELEMENT_DESC* layout, UINT layoutCount,
                                 D3D12_CULL_MODE cull, bool depthTest, bool depthWrite, bool blend) {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
            d.pRootSignature = rootSignature;
            d.VS = {vs.data(), vs.size()};
            d.PS = {ps.data(), ps.size()};
            d.BlendState.RenderTarget[0].BlendEnable = blend ? TRUE : FALSE;
            d.BlendState.RenderTarget[0].SrcBlend = blend ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_ONE;
            d.BlendState.RenderTarget[0].DestBlend = blend ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_ZERO;
            d.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
            d.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
            d.BlendState.RenderTarget[0].DestBlendAlpha = blend ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_ZERO;
            d.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
            d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            d.SampleMask = UINT_MAX;
            d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            d.RasterizerState.CullMode = cull;
            d.RasterizerState.FrontCounterClockwise = TRUE;
            d.RasterizerState.DepthClipEnable = TRUE;
            d.DepthStencilState.DepthEnable = depthTest ? TRUE : FALSE;
            d.DepthStencilState.DepthWriteMask = depthWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
            d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
            d.DepthStencilState.StencilEnable = FALSE;
            d.InputLayout = {layout, layoutCount};
            d.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
            d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            d.NumRenderTargets = 1;
            d.RTVFormats[0] = kFormat;
            d.DSVFormat = DXGI_FORMAT_D32_FLOAT;
            d.SampleDesc = {1, 0};
            ComPtr<ID3D12PipelineState> out;
            const HRESULT hr2 = device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&out));
            if (FAILED(hr2)) {
                throw std::runtime_error(std::string("native dxr: creating the ") + what + " pipeline failed (" + hrText(hr2) + ")");
            }
            return out;
        };
        // P0.3 receivers: depth-only variants of a pass's own pipeline, writing only the depth buffer
        // so the sun/AO rays see raster-only geometry (no colour targets; the pixel shader's output is
        // discarded, alpha discards still apply).
        const auto makeDepthPso = [&](const char* what, ID3D12RootSignature* rootSignature, const std::vector<std::uint8_t>& vs,
                                      const std::vector<std::uint8_t>& ps, const D3D12_INPUT_ELEMENT_DESC* layout, UINT layoutCount) {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
            d.pRootSignature = rootSignature;
            d.VS = {vs.data(), vs.size()};
            (void)ps;  // no pixel shader: terrain and roads discard nothing, depth only
            d.BlendState.RenderTarget[0].BlendEnable = FALSE;
            d.BlendState.RenderTarget[0].RenderTargetWriteMask = 0;
            d.SampleMask = UINT_MAX;
            d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            d.RasterizerState.DepthClipEnable = TRUE;
            d.DepthStencilState.DepthEnable = TRUE;
            d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
            d.DepthStencilState.StencilEnable = FALSE;
            d.InputLayout = {layout, layoutCount};
            d.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
            d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            d.NumRenderTargets = 0;
            d.DSVFormat = DXGI_FORMAT_D32_FLOAT;
            d.SampleDesc = {1, 0};
            ComPtr<ID3D12PipelineState> out;
            const HRESULT hr2 = device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&out));
            if (FAILED(hr2)) {
                throw std::runtime_error(std::string("native dxr: creating the ") + what + " depth-only pipeline failed (" + hrText(hr2) + ")");
            }
            return out;
        };
        skyPipeline = makePso("sky", skyRootSignature.Get(), skyVs, skyPs, nullptr, 0, D3D12_CULL_MODE_NONE, false, false, false);
        const D3D12_INPUT_ELEMENT_DESC terrainLayout[] = {
            {"TEXCOORD", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 1, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 2, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        };
        terrainPipeline = makePso("terrain", terrainRootSignature.Get(), terrainVs, terrainPs, terrainLayout, 3, D3D12_CULL_MODE_NONE,
                                  true, true, false);
        terrainDepthPipeline = makeDepthPso("terrain", terrainRootSignature.Get(), terrainVs, terrainPs, terrainLayout, 3);  // P0.3 receiver visibility
        const D3D12_INPUT_ELEMENT_DESC spriteLayout[] = {
            {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 1, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        };
        spritePipeline = makePso("sprite", spriteRootSignature.Get(), spriteVs, spritePs, spriteLayout, 3, D3D12_CULL_MODE_NONE, false, false, true);

        // T19: the neighborhood road and lot imposter pipelines, from the game's road.vert/frag and
        // imposter.vert/frag shaders. Roads blend over the terrain (SRC_ALPHA / 1-SRC_ALPHA) writing
        // depth. Imposters: the terrain light map darkens what is below (DST_COLOR / 1-SRC_ALPHA), the
        // terrain picture goes over it premultiplied (ONE / 1-SRC_ALPHA), walls and object slices are
        // premultiplied alpha-tested with depth writes, roofs are opaque and two-sided; a fading
        // imposter's walls and roofs blend by their alpha without depth writes.
        {
            const std::vector<std::uint8_t> roadVs = requireShader("road.vert.dxil");
            const std::vector<std::uint8_t> roadPs = requireShader("dxr_road.frag.dxil");  // P0.3 native receiver variant (AO + sun)
            const std::vector<std::uint8_t> imposterVs = requireShader("imposter.vert.dxil");
            const std::vector<std::uint8_t> imposterPs = requireShader("imposter.frag.dxil");
            const auto makeNeighborhoodPso = [&](const char* what, ID3D12RootSignature* root, const std::vector<std::uint8_t>& vs,
                                                 const std::vector<std::uint8_t>& ps, const D3D12_INPUT_ELEMENT_DESC* layout, UINT layoutCount,
                                                 bool blend, D3D12_BLEND src, D3D12_BLEND dst, bool depthWrite, D3D12_CULL_MODE cull,
                                                 bool frontCcw) {
                D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
                d.pRootSignature = root;
                d.VS = {vs.data(), vs.size()};
                d.PS = {ps.data(), ps.size()};
                d.BlendState.RenderTarget[0].BlendEnable = blend ? TRUE : FALSE;
                d.BlendState.RenderTarget[0].SrcBlend = src;
                d.BlendState.RenderTarget[0].DestBlend = dst;
                d.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
                // SrcBlendAlpha must be an alpha-combining factor: DEST_COLOR (the imposter light
                // map's multiply) is colour-only, so the alpha channel uses ONE there (the target's
                // alpha is never read).
                d.BlendState.RenderTarget[0].SrcBlendAlpha = src == D3D12_BLEND_DEST_COLOR ? D3D12_BLEND_ONE : src;
                d.BlendState.RenderTarget[0].DestBlendAlpha = dst;
                d.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
                d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
                d.SampleMask = UINT_MAX;
                d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
                d.RasterizerState.CullMode = cull;
                d.RasterizerState.FrontCounterClockwise = frontCcw ? TRUE : FALSE;
                d.RasterizerState.DepthClipEnable = TRUE;
                d.DepthStencilState.DepthEnable = TRUE;
                d.DepthStencilState.DepthWriteMask = depthWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
                d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
                d.DepthStencilState.StencilEnable = FALSE;
                d.InputLayout = {layout, layoutCount};
                d.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
                d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
                d.NumRenderTargets = 1;
                d.RTVFormats[0] = kFormat;
                d.DSVFormat = DXGI_FORMAT_D32_FLOAT;
                d.SampleDesc = {1, 0};
                ComPtr<ID3D12PipelineState> out;
                const HRESULT hr2 = device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&out));
                if (FAILED(hr2)) {
                    throw std::runtime_error(std::string("native dxr: creating the ") + what + " pipeline failed (" + hrText(hr2) + ")");
                }
                return out;
            };
            const D3D12_INPUT_ELEMENT_DESC roadLayout[] = {
                {"TEXCOORD", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"TEXCOORD", 1, DXGI_FORMAT_R32G32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"TEXCOORD", 2, DXGI_FORMAT_R32_FLOAT, 0, 20, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            };
            const D3D12_INPUT_ELEMENT_DESC imposterLayout[] = {
                {"TEXCOORD", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"TEXCOORD", 1, DXGI_FORMAT_R32G32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"TEXCOORD", 2, DXGI_FORMAT_R32G32_FLOAT, 0, 20, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            };
            roadPipeline = makeNeighborhoodPso("road", roadRootSignature.Get(), roadVs, roadPs, roadLayout, 3, true, D3D12_BLEND_SRC_ALPHA,
                                               D3D12_BLEND_INV_SRC_ALPHA, true, D3D12_CULL_MODE_NONE, false);
            roadDepthPipeline = makeDepthPso("road", roadRootSignature.Get(), roadVs, roadPs, roadLayout, 3);  // P0.3 receiver visibility
            imposterLightPipeline = makeNeighborhoodPso("imposter light map", imposterRootSignature.Get(), imposterVs, imposterPs, imposterLayout, 3,
                                                        true, D3D12_BLEND_DEST_COLOR, D3D12_BLEND_INV_SRC_ALPHA, false, D3D12_CULL_MODE_BACK, true);
            imposterTerrainPipeline = makeNeighborhoodPso("imposter terrain", imposterRootSignature.Get(), imposterVs, imposterPs, imposterLayout, 3,
                                                          true, D3D12_BLEND_ONE, D3D12_BLEND_INV_SRC_ALPHA, false, D3D12_CULL_MODE_BACK, true);
            imposterWallPipeline = makeNeighborhoodPso("imposter wall", imposterRootSignature.Get(), imposterVs, imposterPs, imposterLayout, 3, true,
                                                       D3D12_BLEND_ONE, D3D12_BLEND_INV_SRC_ALPHA, true, D3D12_CULL_MODE_BACK, true);
            imposterRoofPipeline = makeNeighborhoodPso("imposter roof", imposterRootSignature.Get(), imposterVs, imposterPs, imposterLayout, 3, false,
                                                       D3D12_BLEND_ONE, D3D12_BLEND_ZERO, true, D3D12_CULL_MODE_NONE, true);
            imposterFadedWallPipeline = makeNeighborhoodPso("faded imposter wall", imposterRootSignature.Get(), imposterVs, imposterPs, imposterLayout, 3,
                                                            true, D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_INV_SRC_ALPHA, false, D3D12_CULL_MODE_BACK, true);
            imposterFadedRoofPipeline = makeNeighborhoodPso("faded imposter roof", imposterRootSignature.Get(), imposterVs, imposterPs, imposterLayout, 3,
                                                            true, D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_INV_SRC_ALPHA, false, D3D12_CULL_MODE_NONE, true);
        }

        createSunPipeline();
        createGiPipeline();
        createCompositePipeline();
        diag::info(std::format("dxr: pipelines ready (pattern {}, {}; scene {}, {}; sky, terrain, ui from the game's shaders; sun dxr_sun.dxil; "
                               "reflections and AO dxr_gi.dxil, G-buffer dxr_gbuffer.frag.dxil, composite dxr_composite.frag.dxil, water "
                               "dxr_water.frag.dxil / dxr_water_gbuffer.frag.dxil; roads and lot imposters road.vert/frag.dxil, imposter.vert/frag.dxil)",
                               diag::utf8(vsPath.filename()), diag::utf8(psPath.filename()), diag::utf8(sceneVsPath.filename()),
                               diag::utf8(scenePsPath.filename())));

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

    D3D12_CPU_DESCRIPTOR_HANDLE srvCpu(UINT slot) const {
        D3D12_CPU_DESCRIPTOR_HANDLE h = srvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(slot) * srvDescriptorSize;
        return h;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE srvGpu(UINT slot) const {
        D3D12_GPU_DESCRIPTOR_HANDLE h = srvHeap->GetGPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<UINT64>(slot) * srvDescriptorSize;
        return h;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE samplerCpu(UINT slot) const {
        D3D12_CPU_DESCRIPTOR_HANDLE h = samplerHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(slot) * samplerDescriptorSize;
        return h;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE samplerGpu(UINT slot) const {
        D3D12_GPU_DESCRIPTOR_HANDLE h = samplerHeap->GetGPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<UINT64>(slot) * samplerDescriptorSize;
        return h;
    }

    ComPtr<ID3D12RootSignature> createRootSignature(const D3D12_ROOT_PARAMETER* params, UINT count, D3D12_ROOT_SIGNATURE_FLAGS flags,
                                                    const char* what) {
        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = count;
        desc.pParameters = params;
        desc.Flags = flags;
        ComPtr<ID3DBlob> blob, error;
        HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error);
        if (FAILED(hr)) {
            const std::string why = error ? std::string(static_cast<const char*>(error->GetBufferPointer())) : hrText(hr);
            throw std::runtime_error(std::string("native dxr: serializing the ") + what + " root signature failed: " + why);
        }
        ComPtr<ID3D12RootSignature> out;
        hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&out));
        if (FAILED(hr)) {
            throw std::runtime_error(std::string("native dxr: creating the ") + what + " root signature failed (" + hrText(hr) + ")");
        }
        return out;
    }

    // A one-mip texture-2D (or array of `arraySize` slices) in COPY_DEST, ready for uploadTextures.
    ComPtr<ID3D12Resource> makeTexture2D(UINT w, UINT h, DXGI_FORMAT format, UINT arraySize) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = w;
        desc.Height = h;
        desc.DepthOrArraySize = static_cast<UINT16>(arraySize);
        desc.MipLevels = 1;
        desc.Format = format;
        desc.SampleDesc = {1, 0};
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        ComPtr<ID3D12Resource> out;
        const HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                           IID_PPV_ARGS(&out));
        if (FAILED(hr)) {
            if (!lost) {
                diag::error(std::format("dxr: making a {}x{} texture failed ({})", w, h, hrText(hr)));
            }
            return {};
        }
        return out;
    }

    // M8-C/C3: makes the upload queue's fence, event and slot ring on first use.
    bool ensureUploadQueue() {
        if (uploadFence) {
            return true;
        }
        if (device == nullptr || queue == nullptr) {
            return false;
        }
        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&uploadFence)))) {
            uploadFence.Reset();
            return false;
        }
        uploadEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (uploadEvent == nullptr) {
            uploadFence.Reset();
            return false;
        }
        for (UploadSlot& slot : uploadSlots) {
            if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator))) ||
                FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.allocator.Get(), nullptr, IID_PPV_ARGS(&slot.list))) ||
                FAILED(slot.list->Close())) {
                diag::error("dxr: making the asynchronous upload queue failed");
                uploadFence.Reset();
                return false;
            }
        }
        uploadSlotNext = 0;
        uploadFenceValue = 0;
        return true;
    }

    // Releases the staging buffers whose upload fence value the GPU has passed.
    void retireUploadStaging() {
        if (uploadStaging.empty() || !uploadFence) {
            return;
        }
        const UINT64 done = uploadFence->GetCompletedValue();
        for (std::size_t i = 0; i < uploadStaging.size();) {
            if (uploadStaging[i].fenceValue <= done) {
                uploadStaging[i] = std::move(uploadStaging.back());
                uploadStaging.pop_back();
            } else {
                ++i;
            }
        }
    }

    // Waits until the frame most recently presented has finished on the GPU (the upload queue may
    // still hold earlier uploads; they are ordered before the next frame on the same queue).
    bool waitForPresentedFrames() {
        if (lost || device == nullptr || queue == nullptr || fence == nullptr) {
            return false;
        }
        const UINT64 value = lastPresentedFence;
        if (value == 0 || fence->GetCompletedValue() >= value) {
            return true;
        }
        if (FAILED(fence->SetEventOnCompletion(value, fenceEvent))) {
            return false;
        }
        if (WaitForSingleObject(fenceEvent, 20000) != WAIT_OBJECT_0) {
            diag::error("dxr: timed out waiting for the GPU fence");
            return false;
        }
        return true;
    }

    // Takes the next upload slot, waiting for its previous submission only if the GPU has not
    // reached it yet, and resets its allocator and list for a new batch of copies.
    UploadSlot* beginUploadSlot() {
        if (!ensureUploadQueue()) {
            return nullptr;
        }
        retireUploadStaging();
        UploadSlot& slot = uploadSlots[uploadSlotNext];
        uploadSlotNext = (uploadSlotNext + 1) % kUploadSlots;
        if (slot.fenceValue != 0 && uploadFence->GetCompletedValue() < slot.fenceValue) {
            if (FAILED(uploadFence->SetEventOnCompletion(slot.fenceValue, uploadEvent))) {
                return nullptr;
            }
            if (WaitForSingleObject(uploadEvent, 20000) != WAIT_OBJECT_0) {
                diag::error("dxr: timed out waiting for the upload queue fence");
                return nullptr;
            }
        }
        if (FAILED(slot.allocator->Reset()) || FAILED(slot.list->Reset(slot.allocator.Get(), nullptr))) {
            return nullptr;
        }
        return &slot;
    }

    // Closes and submits the slot's list on the direct queue (ordered before the next frame) and
    // signals the upload fence for it. The CPU does not wait for the copies to complete.
    bool submitUploadSlot(UploadSlot& slot) {
        if (FAILED(slot.list->Close())) {
            return false;
        }
        ID3D12CommandList* lists[] = {slot.list.Get()};
        queue->ExecuteCommandLists(1, lists);
        ++uploadFenceValue;
        if (FAILED(queue->Signal(uploadFence.Get(), uploadFenceValue))) {
            return false;
        }
        slot.fenceValue = uploadFenceValue;
        ++uploadsQueued;
        return true;
    }

    // Uploads every job through one staging buffer and one command list (rows are copied into the
    // copyable footprint), leaving every texture in PIXEL_SHADER_RESOURCE.
    bool uploadTextures(std::vector<TextureJob>& jobs, ID3D12CommandAllocator* onAllocator = nullptr,
                        ID3D12GraphicsCommandList* onList = nullptr) {
        if (jobs.empty()) {
            return true;
        }
        const bool async = onAllocator == nullptr && onList == nullptr;
        if (!(async ? waitForPresentedFrames() : waitForGpu())) {
            return false;
        }
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(jobs.size());
        UINT64 total = 0;
        for (std::size_t i = 0; i < jobs.size(); ++i) {
            total = (total + 511) & ~static_cast<UINT64>(511);
            const D3D12_RESOURCE_DESC desc = jobs[i].texture->GetDesc();
            UINT64 bytes = 0;
            device->GetCopyableFootprints(&desc, jobs[i].subresource, 1, total, &footprints[i], nullptr, nullptr, &bytes);
            // Keep the running end from the footprint itself: rows of RowPitch bytes from its Offset.
            total = footprints[i].Offset + static_cast<UINT64>(footprints[i].Footprint.RowPitch) * footprints[i].Footprint.Height;
        }
        D3D12_HEAP_PROPERTIES uploadHeap{};
        uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC stagingDesc{};
        stagingDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        stagingDesc.Width = total;
        stagingDesc.Height = 1;
        stagingDesc.DepthOrArraySize = 1;
        stagingDesc.MipLevels = 1;
        stagingDesc.Format = DXGI_FORMAT_UNKNOWN;
        stagingDesc.SampleDesc = {1, 0};
        stagingDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> staging;
        HRESULT hr = device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &stagingDesc, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                     nullptr, IID_PPV_ARGS(&staging));
        if (FAILED(hr)) {
            if (!lost) {
                diag::error(std::format("dxr: making a {} byte texture staging buffer failed ({})", total, hrText(hr)));
            }
            return false;
        }
        std::uint8_t* mapped = nullptr;
        hr = staging->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
        if (FAILED(hr)) {
            if (!lost) {
                diag::error(std::format("dxr: mapping the texture staging buffer failed ({})", hrText(hr)));
            }
            return false;
        }
        for (std::size_t i = 0; i < jobs.size(); ++i) {
            std::uint8_t* dst = mapped + footprints[i].Offset;
            const UINT rowPitch = footprints[i].Footprint.RowPitch;
            for (UINT y = 0; y < jobs[i].height; ++y) {
                std::memcpy(dst + static_cast<std::size_t>(y) * rowPitch, jobs[i].src + static_cast<std::size_t>(y) * jobs[i].bytesPerRow,
                            jobs[i].bytesPerRow);
            }
        }
        staging->Unmap(0, nullptr);
        ID3D12CommandAllocator* useAllocator = onAllocator != nullptr ? onAllocator : allocator.Get();
        ID3D12GraphicsCommandList* cmd = onList != nullptr ? onList : list.Get();
        UploadSlot* slot = nullptr;
        if (async) {
            slot = beginUploadSlot();
            if (slot == nullptr) {
                return false;
            }
            useAllocator = slot->allocator.Get();
            cmd = slot->list.Get();
        } else if (FAILED(useAllocator->Reset()) || FAILED(cmd->Reset(useAllocator, nullptr))) {
            return false;
        }
        for (const TextureJob& job : jobs) {
            if (job.before != D3D12_RESOURCE_STATE_COPY_DEST) {
                transition(cmd, job.texture, job.before, D3D12_RESOURCE_STATE_COPY_DEST, job.subresource);
            }
        }
        for (std::size_t i = 0; i < jobs.size(); ++i) {
            D3D12_TEXTURE_COPY_LOCATION dstLoc{};
            dstLoc.pResource = jobs[i].texture;
            dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dstLoc.SubresourceIndex = jobs[i].subresource;
            D3D12_TEXTURE_COPY_LOCATION srcLoc{};
            srcLoc.pResource = staging.Get();
            srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            srcLoc.PlacedFootprint = footprints[i];
            cmd->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
        }
        for (const TextureJob& job : jobs) {
            transition(cmd, job.texture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, job.subresource);
        }
        if (async) {
            if (!submitUploadSlot(*slot)) {
                diag::error("dxr: submitting a texture upload command list failed");
                return false;
            }
            uploadStaging.push_back({slot->fenceValue, staging});
            return true;
        }
        if (FAILED(cmd->Close())) {
            diag::error("dxr: closing a texture upload command list failed");
            return false;
        }
        ID3D12CommandList* lists[] = {cmd};
        queue->ExecuteCommandLists(1, lists);
        return waitForGpu() && checkRemoved("after a texture upload");
    }

    // Makes the sky cube from six faces (decoding DXT if needed) and (re)writes the sky SRV slot.
    void setSkyCube(const std::vector<scene::Image>& faces) {
        if (!waitForGpu()) {
            return;
        }
        skyCube.Reset();
        hasSky = false;
        if (faces.size() != 6) {
            return;
        }
        std::vector<scene::Image> storage;
        storage.reserve(6);
        std::array<const scene::Image*, 6> ptrs{};
        for (std::size_t i = 0; i < 6; ++i) {
            if (complete(faces[i])) {
                ptrs[i] = &faces[i];
                continue;
            }
            scene::Image decoded;
            const scene::Image& plain = withPixels(faces[i], decoded);
            if (!complete(plain)) {
                return;
            }
            storage.push_back(std::move(decoded));
            ptrs[i] = &storage.back();
        }
        const UINT w = ptrs[0]->width, h = ptrs[0]->height;
        for (std::size_t i = 1; i < 6; ++i) {
            if (ptrs[i]->width != w || ptrs[i]->height != h) {
                return;
            }
        }
        ComPtr<ID3D12Resource> cube = makeTexture2D(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, 6);
        if (!cube) {
            return;
        }
        std::vector<TextureJob> jobs;
        jobs.reserve(6);
        for (UINT layer = 0; layer < 6; ++layer) {
            jobs.push_back({cube.Get(), layer, ptrs[layer]->rgba.data(), w, h, w * 4});
        }
        if (!uploadTextures(jobs)) {
            return;
        }
        skyCube = cube;
        hasSky = true;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.TextureCube.MostDetailedMip = 0;
        srv.TextureCube.MipLevels = 1;
        device->CreateShaderResourceView(skyCube.Get(), &srv, srvCpu(kSrvSky));
        diag::info(std::format("dxr: sky cube uploaded ({}x{}, 6 faces)", w, h));
    }

    // Uploads the UI's pictures by texture index (as SdlGpuRenderer::setSprites does: a new texture
    // when the slot is empty or the picture changed size, the same texture written again otherwise).
    void setSpriteImages(const std::vector<std::pair<int, const scene::Image*>>& images) {
        if (images.empty() || !waitForGpu()) {
            return;
        }
        struct Pending {
            std::size_t slot;
            ComPtr<ID3D12Resource> texture;
        };
        std::vector<TextureJob> jobs;
        std::vector<Pending> pending;
        for (const auto& [index, image] : images) {
            if (index < 0 || image == nullptr || image->width == 0 || image->height == 0 ||
                image->rgba.size() != static_cast<std::size_t>(image->width) * image->height * 4) {
                continue;
            }
            const auto slot = static_cast<std::size_t>(index);
            if (slot >= spriteTextures.size()) {
                spriteTextures.resize(slot + 1);
                spriteSizes.resize(slot + 1, {0, 0});
            }
            if (spriteTextures[slot] && spriteSizes[slot][0] == image->width && spriteSizes[slot][1] == image->height) {
                jobs.push_back({spriteTextures[slot].Get(), 0, image->rgba.data(), image->width, image->height, image->width * 4,
                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE});
                continue;
            }
            ComPtr<ID3D12Resource> fresh = makeTexture2D(image->width, image->height, DXGI_FORMAT_R8G8B8A8_UNORM, 1);
            if (!fresh) {
                continue;
            }
            jobs.push_back({fresh.Get(), 0, image->rgba.data(), image->width, image->height, image->width * 4});
            pending.push_back({slot, fresh});
            spriteSizes[slot] = {image->width, image->height};
        }
        if (!uploadTextures(jobs)) {
            return;
        }
        for (auto& p : pending) {
            spriteTextures[p.slot] = std::move(p.texture);
        }
    }

    // Room for `sprites` sprites' worth of quads in the mapped sprite vertex buffer.
    bool ensureSpriteVertices(std::size_t sprites) {
        const UINT64 needed = static_cast<UINT64>(sprites) * 6 * kSpriteFloats * sizeof(float);
        if (spriteVertices && needed <= spriteVerticesCapacity) {
            return true;
        }
        if (!waitForGpu()) {
            return false;
        }
        spriteVertices.Reset();
        spriteVerticesMapped = nullptr;
        spriteVerticesCapacity = 0;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = needed;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc = {1, 0};
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                     IID_PPV_ARGS(&spriteVertices));
        if (FAILED(hr)) {
            diag::error(std::format("dxr: making the sprite vertex buffer ({} bytes) failed ({})", needed, hrText(hr)));
            return false;
        }
        hr = spriteVertices->Map(0, nullptr, reinterpret_cast<void**>(&spriteVerticesMapped));
        if (FAILED(hr)) {
            diag::error(std::format("dxr: mapping the sprite vertex buffer failed ({})", hrText(hr)));
            spriteVertices.Reset();
            return false;
        }
        spriteVerticesCapacity = needed;
        return true;
    }

    // Writes the descriptors that do not change per draw: white, the sky cube and the terrain's
    // five textures. Run at init and again whenever the SRV heap is replaced (it grows).
    void fillStaticSrvs(const NativeDxrRenderer* r) {
        if (whiteTexture) {
            device->CreateShaderResourceView(whiteTexture.Get(), nullptr, srvCpu(kSrvWhite));
        }
        if (hasSky && skyCube) {
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.TextureCube.MostDetailedMip = 0;
            srv.TextureCube.MipLevels = 1;
            device->CreateShaderResourceView(skyCube.Get(), &srv, srvCpu(kSrvSky));
        }
        const SceneState* s = r != nullptr ? r->scene_.get() : nullptr;
        if (s == nullptr || !s->hasTerrain) {
            return;
        }
        const auto arraySrv = [&](ID3D12Resource* res, DXGI_FORMAT format, UINT count, UINT slot) {
            if (!res) {
                return;
            }
            D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
            desc.Format = format;
            desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            desc.Texture2DArray.MostDetailedMip = 0;
            desc.Texture2DArray.MipLevels = 1;
            desc.Texture2DArray.FirstArraySlice = 0;
            desc.Texture2DArray.ArraySize = count;
            device->CreateShaderResourceView(res, &desc, srvCpu(slot));
        };
        arraySrv(s->terrainPaintsTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, s->terrainPaintCount, kSrvTerrain + 0);
        arraySrv(s->terrainAlphasTex.Get(), DXGI_FORMAT_R8_UNORM, s->terrainPaints, kSrvTerrain + 1);
        arraySrv(s->terrainCellsTex.Get(), DXGI_FORMAT_R8_UNORM, s->terrainPaints, kSrvTerrain + 2);
        if (s->terrainLightTex) {
            device->CreateShaderResourceView(s->terrainLightTex.Get(), nullptr, srvCpu(kSrvTerrain + 3));
        }
        if (s->terrainGradientTex) {
            device->CreateShaderResourceView(s->terrainGradientTex.Get(), nullptr, srvCpu(kSrvTerrain + 4));
        }
        // T19: the road texture array at kSrvRoads and, right next to it (the road shader's t1), the
        // terrain light map the roads are multiplied by.
        if (s->hasRoads && s->roadTexturesTex) {
            arraySrv(s->roadTexturesTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, s->roadTextureCount, kSrvRoads);
        }
        if (s->terrainLightTex) {
            device->CreateShaderResourceView(s->terrainLightTex.Get(), nullptr, srvCpu(kSrvRoads + 1));
        }
    }

    // M8-D: writes SRVs for the scene's images into the GI ray-hit texture table. Runs before the
    // ray passes; only slots whose texture changed (new scene, new image, replaced image) are rewritten.
    void fillGiTextureSrvs(const NativeDxrRenderer* r) {
        const SceneState* s = r != nullptr ? r->scene_.get() : nullptr;
        if (s == nullptr || !srvHeap || whiteTexture == nullptr) {
            return;
        }
        const std::size_t count = std::min<std::size_t>(s->images.size(), kSrvGiMax);
        if (giTextureState != s || giTextureCache.size() != count) {
            giTextureState = s;
            giTextureCache.assign(count, nullptr);
        }
        for (std::size_t i = 0; i < count; ++i) {
            ID3D12Resource* tex = s->images[i] ? s->images[i].Get() : whiteTexture.Get();
            if (giTextureCache[i] != tex) {
                device->CreateShaderResourceView(tex, nullptr, srvCpu(kSrvGiBase + static_cast<UINT>(i)));
                giTextureCache[i] = tex;
            }
        }
    }

    // Room for `needed` CBV/SRV/UAV descriptors; replaces the shader-visible heap (and rewrites the
    // static descriptors) when a frame holds more draws than any before it.
    bool ensureSrvCapacity(const NativeDxrRenderer& r, UINT needed) {
        if (srvHeap && needed <= srvCapacity) {
            return true;
        }
        if (!waitForGpu()) {
            return false;
        }
        UINT capacity = kSrvInitialCapacity;
        while (capacity < needed && capacity < (1u << 20)) {
            capacity *= 2;
        }
        D3D12_DESCRIPTOR_HEAP_DESC desc{};
        desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        desc.NumDescriptors = capacity;
        desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        ComPtr<ID3D12DescriptorHeap> heap;
        const HRESULT hr = device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap));
        if (FAILED(hr)) {
            if (!lost) {
                diag::error(std::format("dxr: growing the texture descriptor heap to {} descriptors failed ({})", capacity, hrText(hr)));
            }
            return false;
        }
        srvHeap = heap;
        srvCapacity = capacity;
        srvDescriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        srvCache.clear();
        giTextureState = nullptr;
        giTextureCache.clear();
        fillStaticSrvs(&r);
        return true;
    }

    // --- M5.8: ray-traced sun shadows -------------------------------------------------------------

    static void uavBarrier(ID3D12GraphicsCommandList* cmd, ID3D12Resource* resource) {
        D3D12_RESOURCE_BARRIER bar{};
        bar.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        bar.UAV.pResource = resource;
        cmd->ResourceBarrier(1, &bar);
    }

    // A buffer resource of `bytes` in `state` (alignment 16), as the acceleration structure builds need.
    bool makeRawBuffer(D3D12_HEAP_TYPE heapType, UINT64 bytes, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags,
                       ComPtr<ID3D12Resource>& out, const char* what) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = heapType;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = (bytes + 15) & ~static_cast<UINT64>(15);
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc = {1, 0};
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = flags;
        const HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&out));
        if (FAILED(hr)) {
            diag::error(std::format("dxr: sun shadows: making the {} buffer ({} bytes) failed ({})", what, bytes, hrText(hr)));
            return false;
        }
        return true;
    }

    bool makeMappedUpload(UINT64 bytes, ComPtr<ID3D12Resource>& out, void** mapped, const char* what) {
        if (!makeRawBuffer(D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE, out, what)) {
            return false;
        }
        if (FAILED(out->Map(0, nullptr, mapped))) {
            diag::error(std::format("dxr: sun shadows: mapping the {} buffer failed", what));
            out.Reset();
            return false;
        }
        return true;
    }

    // The ray-tracing pipeline (dxr_sun.dxil): root signature, state object, shader table.
    void createSunPipeline() {
        const std::filesystem::path sunPath = shaderFolder / "dxr_sun.dxil";
        const std::vector<std::uint8_t> dxil = readFile(sunPath);
        if (dxil.empty()) {
            throw std::runtime_error("native dxr: missing compiled shader in " + diag::utf8(shaderFolder) + " (dxr_sun.dxil)");
        }
        D3D12_DESCRIPTOR_RANGE depthRange{};
        depthRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        depthRange.NumDescriptors = 1;
        depthRange.BaseShaderRegister = 3;
        depthRange.RegisterSpace = 0;
        D3D12_DESCRIPTOR_RANGE cutoutRange{};
        cutoutRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        cutoutRange.NumDescriptors = 1;
        cutoutRange.BaseShaderRegister = 4;
        cutoutRange.RegisterSpace = 0;
        D3D12_ROOT_PARAMETER params[11]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants = {0, 0, static_cast<UINT>(sizeof(SunConstants) / sizeof(float))};
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        static const UINT kRootRegisters[4] = {0, 1, 2, 5};  // TLAS, vertices, indices, caster draw table
        for (UINT k = 0; k < 4; ++k) {
            params[1 + k].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            params[1 + k].Descriptor = {kRootRegisters[k], 0};
            params[1 + k].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }
        params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[5].DescriptorTable = {1, &depthRange};
        params[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[6].DescriptorTable = {1, &cutoutRange};
        params[6].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_DESCRIPTOR_RANGE maskRange{};
        maskRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        maskRange.NumDescriptors = 1;
        maskRange.BaseShaderRegister = 0;
        maskRange.RegisterSpace = 0;
        params[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[7].DescriptorTable = {1, &maskRange};
        params[7].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        // P0.3: the temporal sun history: previous frame's accumulation (t10) and this frame's output (u1).
        D3D12_DESCRIPTOR_RANGE historyInRange{};
        historyInRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        historyInRange.NumDescriptors = 1;
        historyInRange.BaseShaderRegister = 10;
        historyInRange.RegisterSpace = 0;
        D3D12_DESCRIPTOR_RANGE historyOutRange{};
        historyOutRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        historyOutRange.NumDescriptors = 1;
        historyOutRange.BaseShaderRegister = 1;
        historyOutRange.RegisterSpace = 0;
        params[8].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[8].DescriptorTable = {1, &historyInRange};
        params[8].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[9].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[9].DescriptorTable = {1, &historyOutRange};
        params[9].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        // P0.3: the geometry pre-pass G-buffer (t6) for the oriented surface normal kept in the sun history.
        D3D12_DESCRIPTOR_RANGE gbufRange{};
        gbufRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        gbufRange.NumDescriptors = 1;
        gbufRange.BaseShaderRegister = 6;
        gbufRange.RegisterSpace = 0;
        params[10].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[10].DescriptorTable = {1, &gbufRange};
        params[10].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_STATIC_SAMPLER_DESC samplers[2]{};
        samplers[0].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samplers[0].AddressU = samplers[0].AddressV = samplers[0].AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        samplers[0].MipLODBias = 0.0f;
        samplers[0].MaxAnisotropy = 1;
        samplers[0].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        samplers[0].BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
        samplers[0].MinLOD = 0.0f;
        samplers[0].MaxLOD = D3D12_FLOAT32_MAX;
        samplers[0].ShaderRegister = 0;
        samplers[0].RegisterSpace = 0;
        samplers[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        samplers[1] = samplers[0];
        samplers[1].AddressU = samplers[1].AddressV = samplers[1].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samplers[1].ShaderRegister = 1;
        D3D12_ROOT_SIGNATURE_DESC rs{};
        rs.NumParameters = 11;
        rs.pParameters = params;
        rs.NumStaticSamplers = 2;
        rs.pStaticSamplers = samplers;
        rs.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
        ComPtr<ID3DBlob> blob, errorBlob;
        HRESULT hr = D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errorBlob);
        if (FAILED(hr)) {
            const std::string why = errorBlob ? std::string(static_cast<const char*>(errorBlob->GetBufferPointer())) : hrText(hr);
            throw std::runtime_error("native dxr: serializing the sun ray-tracing root signature failed: " + why);
        }
        hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&sunRootSignature));
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: creating the sun ray-tracing root signature failed (" + hrText(hr) + ")");
        }
        const wchar_t* names[3] = {L"RayGen", L"Miss", L"ShadowHit"};
        D3D12_EXPORT_DESC exports[3] = {};
        for (int k = 0; k < 3; ++k) {
            exports[k].Name = names[k];
        }
        D3D12_DXIL_LIBRARY_DESC lib{};
        lib.DXILLibrary = {dxil.data(), dxil.size()};
        lib.NumExports = 3;
        lib.pExports = exports;
        D3D12_HIT_GROUP_DESC hitGroup{};
        hitGroup.HitGroupExport = L"SunHitGroup";
        hitGroup.Type = D3D12_HIT_GROUP_TYPE_TRIANGLES;
        hitGroup.ClosestHitShaderImport = L"ShadowHit";
        D3D12_RAYTRACING_SHADER_CONFIG shaderConfig{};
        shaderConfig.MaxPayloadSizeInBytes = 8;
        shaderConfig.MaxAttributeSizeInBytes = 8;
        D3D12_RAYTRACING_PIPELINE_CONFIG pipelineConfig{};
        pipelineConfig.MaxTraceRecursionDepth = 1;
        D3D12_GLOBAL_ROOT_SIGNATURE globalRoot{};
        globalRoot.pGlobalRootSignature = sunRootSignature.Get();
        D3D12_STATE_SUBOBJECT subs[5]{};
        subs[0].Type = D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY;
        subs[0].pDesc = &lib;
        subs[1].Type = D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP;
        subs[1].pDesc = &hitGroup;
        subs[2].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG;
        subs[2].pDesc = &shaderConfig;
        subs[3].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG;
        subs[3].pDesc = &pipelineConfig;
        subs[4].Type = D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE;
        subs[4].pDesc = &globalRoot;
        D3D12_STATE_OBJECT_DESC sd{};
        sd.Type = D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE;
        sd.NumSubobjects = 5;
        sd.pSubobjects = subs;
        hr = device5->CreateStateObject(&sd, IID_PPV_ARGS(&sunState));
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: creating the sun ray-tracing state object failed (" + hrText(hr) + ")");
        }
        hr = sunState.As(&sunProps);
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: querying the sun state object's properties failed (" + hrText(hr) + ")");
        }
        if (!makeRawBuffer(D3D12_HEAP_TYPE_UPLOAD, 192, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE, sunShaderTable,
                           "sun shader table")) {
            throw std::runtime_error("native dxr: making the sun shader table failed");
        }
        std::uint8_t* table = nullptr;
        if (FAILED(sunShaderTable->Map(0, nullptr, reinterpret_cast<void**>(&table)))) {
            throw std::runtime_error("native dxr: mapping the sun shader table failed");
        }
        std::memset(table, 0, 192);
        const std::pair<UINT, const wchar_t*> records[] = {{0, L"RayGen"}, {64, L"Miss"}, {128, L"SunHitGroup"}};
        for (const auto& [offset, name] : records) {
            const void* id = sunProps->GetShaderIdentifier(name);
            if (id == nullptr) {
                throw std::runtime_error("native dxr: the sun ray-tracing pipeline has no shader record for one of its exports");
            }
            std::memcpy(table + offset, id, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
        }
        sunShaderTable->Unmap(0, nullptr);
    }

    // The GI ray-tracing pipeline (dxr_gi.dxil): root signature, state object, shader table.
    // Root: constants (Gi, b0), root SRVs for the TLAS, vertices, indices and the instance draw
    // table, then descriptor tables for the depth, the cut-out array, the G-buffer, the sky cube,
    // the AO output and the reflection output, and two static samplers (linear wrap and clamp).
    void createGiPipeline() {
        const std::filesystem::path giPath = shaderFolder / "dxr_gi.dxil";
        const std::vector<std::uint8_t> dxil = readFile(giPath);
        if (dxil.empty()) {
            throw std::runtime_error("native dxr: missing compiled shader in " + diag::utf8(shaderFolder) + " (dxr_gi.dxil)");
        }
        const auto srvRange = [](UINT base, UINT count) {
            D3D12_DESCRIPTOR_RANGE range{};
            range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            range.NumDescriptors = count;
            range.BaseShaderRegister = base;
            range.RegisterSpace = 0;
            return range;
        };
        D3D12_DESCRIPTOR_RANGE ranges[6] = {srvRange(3, 1), srvRange(4, 1), srvRange(6, 1), srvRange(7, 1), {}, {}};
        ranges[4].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        ranges[4].NumDescriptors = 1;
        ranges[4].BaseShaderRegister = 0;
        ranges[4].RegisterSpace = 0;
        ranges[5] = ranges[4];
        ranges[5].BaseShaderRegister = 1;
        D3D12_DESCRIPTOR_RANGE colourRange = srvRange(8, 1);
        D3D12_DESCRIPTOR_RANGE sunRange = srvRange(9, 1);  // T18: the frame's sun visibility for hit shading
        D3D12_DESCRIPTOR_RANGE aoHistRange = srvRange(10, 1);  // P0.2: the previous frame's AO history (t10)
        D3D12_DESCRIPTOR_RANGE aoHistOutRange{};
        aoHistOutRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        aoHistOutRange.NumDescriptors = 1;
        aoHistOutRange.BaseShaderRegister = 2;  // u2: this frame's accumulated AO history
        aoHistOutRange.RegisterSpace = 0;
        D3D12_DESCRIPTOR_RANGE giTexRange = srvRange(12, kSrvGiMax);  // M8-D: scene image table (t12)
        D3D12_ROOT_PARAMETER params[17]{};
        // The constants are a root CBV (b1) to a small upload buffer (a 256-byte root-constant block
        // plus four root SRVs and eight tables would exceed the 64-unit root signature limit).
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[0].Descriptor = {1, 0};
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        static const UINT kRootRegisters[4] = {0, 1, 2, 5};  // TLAS, vertices, indices, instance draw table
        for (UINT k = 0; k < 4; ++k) {
            params[1 + k].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            params[1 + k].Descriptor = {kRootRegisters[k], 0};
            params[1 + k].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }
        for (UINT k = 0; k < 6; ++k) {
            params[5 + k].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[5 + k].DescriptorTable = {1, &ranges[k]};
            params[5 + k].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }
        params[11].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[11].DescriptorTable = {1, &colourRange};
        params[11].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[12].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[12].DescriptorTable = {1, &sunRange};
        params[12].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[13].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[13].DescriptorTable = {1, &aoHistRange};
        params[13].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[14].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[14].DescriptorTable = {1, &aoHistOutRange};
        params[14].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        // M8-B: deformed skinned vertices (position + normal, 6 floats each) for posed ray hits.
        params[15].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[15].Descriptor = {11, 0};
        params[15].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        // M8-D: the scene's image textures for ray-hit base/normal map sampling.
        params[16].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[16].DescriptorTable = {1, &giTexRange};
        params[16].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_STATIC_SAMPLER_DESC samplers[2]{};
        samplers[0].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samplers[0].AddressU = samplers[0].AddressV = samplers[0].AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        samplers[0].MipLODBias = 0.0f;
        samplers[0].MaxAnisotropy = 1;
        samplers[0].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        samplers[0].BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
        samplers[0].MinLOD = 0.0f;
        samplers[0].MaxLOD = D3D12_FLOAT32_MAX;
        samplers[0].ShaderRegister = 0;
        samplers[0].RegisterSpace = 0;
        samplers[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        samplers[1] = samplers[0];
        samplers[1].AddressU = samplers[1].AddressV = samplers[1].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samplers[1].ShaderRegister = 1;
        D3D12_ROOT_SIGNATURE_DESC rs{};
        rs.NumParameters = 17;
        rs.pParameters = params;
        rs.NumStaticSamplers = 2;
        rs.pStaticSamplers = samplers;
        rs.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
        ComPtr<ID3DBlob> blob, errorBlob;
        HRESULT hr = D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errorBlob);
        if (FAILED(hr)) {
            const std::string why = errorBlob ? std::string(static_cast<const char*>(errorBlob->GetBufferPointer())) : hrText(hr);
            throw std::runtime_error("native dxr: serializing the GI ray-tracing root signature failed: " + why);
        }
        hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&giRootSignature));
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: creating the GI ray-tracing root signature failed (" + hrText(hr) + ")");
        }
        const wchar_t* names[3] = {L"RayGen", L"Miss", L"GiHit"};
        D3D12_EXPORT_DESC exports[3] = {};
        for (int k = 0; k < 3; ++k) {
            exports[k].Name = names[k];
        }
        D3D12_DXIL_LIBRARY_DESC lib{};
        lib.DXILLibrary = {dxil.data(), dxil.size()};
        lib.NumExports = 3;
        lib.pExports = exports;
        D3D12_HIT_GROUP_DESC hitGroup{};
        hitGroup.HitGroupExport = L"GiHitGroup";
        hitGroup.Type = D3D12_HIT_GROUP_TYPE_TRIANGLES;
        hitGroup.ClosestHitShaderImport = L"GiHit";
        D3D12_RAYTRACING_SHADER_CONFIG shaderConfig{};
        shaderConfig.MaxPayloadSizeInBytes = 48;  // T18: colour, mirror normal + hit distance, kind
        shaderConfig.MaxAttributeSizeInBytes = 8;
        D3D12_RAYTRACING_PIPELINE_CONFIG pipelineConfig{};
        pipelineConfig.MaxTraceRecursionDepth = 1;
        D3D12_GLOBAL_ROOT_SIGNATURE globalRoot{};
        globalRoot.pGlobalRootSignature = giRootSignature.Get();
        D3D12_STATE_SUBOBJECT subs[5]{};
        subs[0].Type = D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY;
        subs[0].pDesc = &lib;
        subs[1].Type = D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP;
        subs[1].pDesc = &hitGroup;
        subs[2].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG;
        subs[2].pDesc = &shaderConfig;
        subs[3].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG;
        subs[3].pDesc = &pipelineConfig;
        subs[4].Type = D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE;
        subs[4].pDesc = &globalRoot;
        D3D12_STATE_OBJECT_DESC sd{};
        sd.Type = D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE;
        sd.NumSubobjects = 5;
        sd.pSubobjects = subs;
        hr = device5->CreateStateObject(&sd, IID_PPV_ARGS(&giState));
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: creating the GI ray-tracing state object failed (" + hrText(hr) + ")");
        }
        hr = giState.As(&giProps);
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: querying the GI state object's properties failed (" + hrText(hr) + ")");
        }
        if (!makeRawBuffer(D3D12_HEAP_TYPE_UPLOAD, 192, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE, giShaderTable,
                           "GI shader table")) {
            throw std::runtime_error("native dxr: making the GI shader table failed");
        }
        std::uint8_t* table = nullptr;
        if (FAILED(giShaderTable->Map(0, nullptr, reinterpret_cast<void**>(&table)))) {
            throw std::runtime_error("native dxr: mapping the GI shader table failed");
        }
        std::memset(table, 0, 192);
        const std::pair<UINT, const wchar_t*> records[] = {{0, L"RayGen"}, {64, L"Miss"}, {128, L"GiHitGroup"}};
        for (const auto& [offset, name] : records) {
            const void* id = giProps->GetShaderIdentifier(name);
            if (id == nullptr) {
                throw std::runtime_error("native dxr: the GI ray-tracing pipeline has no shader record for one of its exports");
            }
            std::memcpy(table + offset, id, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
        }
        giShaderTable->Unmap(0, nullptr);
    }

    // The reflection composite pipeline (dxr_composite.vert/frag.dxil): a full-screen triangle with
    // additive blending reading the G-buffer's two targets and the reflection colour (t0..t2), no
    // depth. Drawn after the scene and before the UI sprites.
    void createCompositePipeline() {
        const std::vector<std::uint8_t> vs = readFile(shaderFolder / "dxr_composite.vert.dxil");
        const std::vector<std::uint8_t> ps = readFile(shaderFolder / "dxr_composite.frag.dxil");
        if (vs.empty() || ps.empty()) {
            throw std::runtime_error("native dxr: missing compiled shader in " + diag::utf8(shaderFolder) +
                                     " (dxr_composite.vert.dxil / dxr_composite.frag.dxil)");
        }
        D3D12_DESCRIPTOR_RANGE range{};
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors = kGiComposeTextures;
        range.BaseShaderRegister = 0;
        range.RegisterSpace = 0;
        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param.DescriptorTable = {1, &range};
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC rs{};
        rs.NumParameters = 1;
        rs.pParameters = &param;
        rs.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
        ComPtr<ID3DBlob> blob, errorBlob;
        HRESULT hr = D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errorBlob);
        if (FAILED(hr)) {
            const std::string why = errorBlob ? std::string(static_cast<const char*>(errorBlob->GetBufferPointer())) : hrText(hr);
            throw std::runtime_error("native dxr: serializing the composite root signature failed: " + why);
        }
        hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&compositeRootSignature));
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: creating the composite root signature failed (" + hrText(hr) + ")");
        }
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = compositeRootSignature.Get();
        d.VS = {vs.data(), vs.size()};
        d.PS = {ps.data(), ps.size()};
        d.BlendState.RenderTarget[0].BlendEnable = TRUE;
        d.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE;
        d.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_ONE;
        d.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
        d.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ZERO;
        d.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ONE;
        d.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
        d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        d.SampleMask = UINT_MAX;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.RasterizerState.DepthClipEnable = TRUE;
        d.DepthStencilState.DepthEnable = FALSE;
        d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        d.DepthStencilState.StencilEnable = FALSE;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = kFormat;
        d.DSVFormat = DXGI_FORMAT_UNKNOWN;
        d.SampleDesc = {1, 0};
        hr = device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&compositePipeline));
        if (FAILED(hr)) {
            throw std::runtime_error("native dxr: creating the composite pipeline failed (" + hrText(hr) + ")");
        }
    }

    // The screen-sized GI targets: the geometry pre-pass's two G-buffer targets (RGBA16_FLOAT: world
    // normal xyz / reflection flag w, and the reflection colour scale), the AO visibility (R8_UNORM,
    // full or half size), the reflection (RGBA16_FLOAT) output, and the colour copy the reflection
    // pass reads; remade when the target size or the half-size AO option changes.
    bool ensureGiTargets(UINT w, UINT h, bool half) {
        if (gbufferTarget && gbufferTarget2 && giAo && giRefl && colourCopy && giRtvHeap && giWidth == w && giHeight == h &&
            giHalf == half) {
            return true;
        }
        if (!waitForGpu()) {
            return false;
        }
        gbufferTarget.Reset();
        gbufferTarget2.Reset();
        giAo.Reset();
        giRefl.Reset();
        giAoHistory[0].Reset();
        giAoHistory[1].Reset();
        giAoHistState[0] = giAoHistState[1] = D3D12_RESOURCE_STATE_COMMON;
        giAoHistCur = 0;
        giAoHistValid = false;
        colourCopy.Reset();
        giRtvHeap.Reset();
        giWidth = 0;
        giHeight = 0;
        aoWidth = 0;
        aoHeight = 0;
        gbufferState = giAoState = giReflState = D3D12_RESOURCE_STATE_COMMON;
        colourCopyState = D3D12_RESOURCE_STATE_COMMON;
        giAoSrvValid = false;
        const UINT aoW = half ? (w + 1) / 2 : w;
        const UINT aoH = half ? (h + 1) / 2 : h;
        const auto make = [&](DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, UINT tw, UINT th, ComPtr<ID3D12Resource>& out,
                              const char* what) {
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            desc.Width = tw;
            desc.Height = th;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.Format = format;
            desc.SampleDesc = {1, 0};
            desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            desc.Flags = flags;
            D3D12_CLEAR_VALUE clear{};
            const D3D12_CLEAR_VALUE* clearValue = nullptr;
            if ((flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0) {
                clear.Format = format;
                clearValue = &clear;
            }
            const HRESULT hr =
                device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, clearValue, IID_PPV_ARGS(&out));
            if (FAILED(hr)) {
                diag::error(std::format("dxr: reflections/AO: making the {} target ({}x{}) failed ({})", what, tw, th, hrText(hr)));
                return false;
            }
            return true;
        };
        if (!make(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, w, h, gbufferTarget, "G-buffer") ||
            !make(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, w, h, gbufferTarget2, "G-buffer scale") ||
            !make(DXGI_FORMAT_R8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, aoW, aoH, giAo, "AO") ||
            !make(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, aoW, aoH, giAoHistory[0], "AO history 0") ||
            !make(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, aoW, aoH, giAoHistory[1], "AO history 1") ||
            !make(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, w, h, giRefl, "reflection") ||
            !make(kFormat, D3D12_RESOURCE_FLAG_NONE, w, h, colourCopy, "colour copy")) {
            gbufferTarget.Reset();
            gbufferTarget2.Reset();
            giAo.Reset();
            giRefl.Reset();
            giAoHistory[0].Reset();
            giAoHistory[1].Reset();
            colourCopy.Reset();
            return false;
        }
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        heapDesc.NumDescriptors = 2;  // G-buffer and G-buffer scale
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        const HRESULT hr = device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&giRtvHeap));
        if (FAILED(hr)) {
            diag::error(std::format("dxr: reflections/AO: making the GI RTV heap failed ({})", hrText(hr)));
            gbufferTarget.Reset();
            gbufferTarget2.Reset();
            giAo.Reset();
            giRefl.Reset();
            giAoHistory[0].Reset();
            giAoHistory[1].Reset();
            colourCopy.Reset();
            return false;
        }
        giRtvDescriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = giRtvHeap->GetCPUDescriptorHandleForHeapStart();
        device->CreateRenderTargetView(gbufferTarget.Get(), nullptr, rtv);
        rtv.ptr += giRtvDescriptorSize;
        device->CreateRenderTargetView(gbufferTarget2.Get(), nullptr, rtv);
        if (!giAoConstants &&
            !makeMappedUpload(sizeof(GiConstants), giAoConstants, reinterpret_cast<void**>(&giAoConstantsMapped), "GI AO constants")) {
            return false;
        }
        if (!giReflConstants &&
            !makeMappedUpload(sizeof(GiConstants), giReflConstants, reinterpret_cast<void**>(&giReflConstantsMapped), "GI reflection constants")) {
            return false;
        }
        // P0.2: valid default descriptors for the AO history slots, so the reflection dispatch can
        // always bind the history tables even on frames where no AO pass runs.
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC huav{};
            huav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            huav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            device->CreateShaderResourceView(giAoHistory[0].Get(), nullptr, srvCpu(kSrvAoHistPrev));
            device->CreateUnorderedAccessView(giAoHistory[1].Get(), nullptr, &huav, srvCpu(kSrvAoHistOut));
        }
        giWidth = w;
        giHeight = h;
        aoWidth = aoW;
        aoHeight = aoH;
        giHalf = half;
        return true;
    }

    // The screen-sized R8_UNORM sun visibility texture, made again when the target size changes.
    bool ensureSunMask(UINT w, UINT h) {
        if (sunMask && sunMaskWidth == w && sunMaskHeight == h) {
            return true;
        }
        if (!waitForGpu()) {
            return false;
        }
        sunMask.Reset();
        sunHistory[0].Reset();
        sunHistory[1].Reset();
        sunMaskWidth = 0;
        sunMaskHeight = 0;
        sunMaskState = D3D12_RESOURCE_STATE_COMMON;
        sunHistState[0] = sunHistState[1] = D3D12_RESOURCE_STATE_COMMON;
        sunHistCur = 0;
        sunHistValid = false;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = w;
        desc.Height = h;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_R8_UNORM;
        desc.SampleDesc = {1, 0};
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        const HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                           IID_PPV_ARGS(&sunMask));
        if (FAILED(hr)) {
            diag::error(std::format("dxr: sun shadows: making the {}x{} mask failed ({})", w, h, hrText(hr)));
            return false;
        }
        // P0.3: the two RGBA16F sun-visibility history textures (r accumulated visibility, a camera distance).
        D3D12_RESOURCE_DESC histDesc = desc;
        histDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        for (int k = 0; k < 2; ++k) {
            const HRESULT hrHist = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &histDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                                   IID_PPV_ARGS(&sunHistory[k]));
            if (FAILED(hrHist)) {
                diag::error(std::format("dxr: sun shadows: making the {}x{} history {} failed ({})", w, h, k, hrText(hrHist)));
                sunMask.Reset();
                sunHistory[0].Reset();
                sunHistory[1].Reset();
                return false;
            }
        }
        sunMaskWidth = w;
        sunMaskHeight = h;
        return true;
    }

    // The cut-out / wall-mask textures as one RGBA8 array (nearest-resampled to a common square side,
    // capped at 512: a cut-out test for shadow rays). Built once per scene upload.
    bool ensureCutoutArray(SceneState& state) {
        if (cutoutsTried) {
            return true;
        }
        cutoutsTried = true;
        cutoutArray.Reset();
        cutoutSliceOf.clear();
        cutoutSlices = 0;
        if (state.cutoutImages.empty()) {
            return true;
        }
        UINT maxDim = 1;
        for (const auto& [index, bytes] : state.cutoutImages) {
            (void)index;
            maxDim = std::max<UINT>(maxDim, std::max(bytes.width, bytes.height));
        }
        const UINT side = std::min<UINT>(std::max<UINT>(maxDim, 1), 512);
        const UINT slices = static_cast<UINT>(state.cutoutImages.size());
        ComPtr<ID3D12Resource> tex = makeTexture2D(side, side, DXGI_FORMAT_R8G8B8A8_UNORM, slices);
        if (!tex) {
            return false;
        }
        std::vector<std::vector<std::uint8_t>> pixels(slices, std::vector<std::uint8_t>(static_cast<std::size_t>(side) * side * 4));
        std::vector<TextureJob> jobs;
        jobs.reserve(slices);
        for (std::size_t s = 0; s < slices; ++s) {
            const ImageBytes& b = state.cutoutImages[s].second;
            std::vector<std::uint8_t>& out = pixels[s];
            for (UINT y = 0; y < side; ++y) {
                const UINT sy = std::min(b.height - 1, static_cast<UINT>((static_cast<std::uint64_t>(y) * b.height) / side));
                for (UINT x = 0; x < side; ++x) {
                    const UINT sx = std::min(b.width - 1, static_cast<UINT>((static_cast<std::uint64_t>(x) * b.width) / side));
                    std::memcpy(&out[(static_cast<std::size_t>(y) * side + x) * 4],
                                &b.rgba[(static_cast<std::size_t>(sy) * b.width + sx) * 4], 4);
                }
            }
            jobs.push_back({tex.Get(), static_cast<UINT>(s), out.data(), side, side, side * 4});
            cutoutSliceOf[state.cutoutImages[s].first] = static_cast<int>(s);
        }
        if (!uploadTextures(jobs, asAllocator.Get(), asList.Get())) {
            return false;
        }
        cutoutArray = tex;
        cutoutSlices = slices;
        diag::info(std::format("dxr: rays: {} cut-out textures in a {}x{} array", slices, side, side));
        return true;
    }

    // Makes room for `count` casters: the instance descriptors, the draw table and the TLAS.
    bool ensureShadowUpload(UINT count) {
        const UINT want = std::max<UINT>(count, 64);
        if (!shadowInstances || shadowInstancesCapacity < want) {
            if (!waitForGpu()) {
                return false;
            }
            shadowInstances.Reset();
            shadowInstancesMapped = nullptr;
            shadowInstancesCapacity = want + want / 2;
            tlasValid = false;
            if (!makeMappedUpload(sizeof(D3D12_RAYTRACING_INSTANCE_DESC) * shadowInstancesCapacity, shadowInstances,
                                  reinterpret_cast<void**>(&shadowInstancesMapped), "shadow instances")) {
                return false;
            }
        }
        if (!shadowDraws || shadowDrawsCapacity < want) {
            if (!waitForGpu()) {
                return false;
            }
            shadowDraws.Reset();
            shadowDrawsMapped = nullptr;
            shadowDrawsCapacity = want + want / 2;
            tlasValid = false;
            if (!makeMappedUpload(sizeof(ShadowDraw) * shadowDrawsCapacity, shadowDraws, reinterpret_cast<void**>(&shadowDrawsMapped),
                                  "shadow draws")) {
                return false;
            }
        }
        if (!tlas || tlasCapacity < want) {
            if (!waitForGpu()) {
                return false;
            }
            tlas.Reset();
            tlasScratch.Reset();
            tlasCapacity = want + want / 2;
            tlasValid = false;
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in{};
            in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
            in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
            in.NumDescs = tlasCapacity;
            in.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
            device5->GetRaytracingAccelerationStructurePrebuildInfo(&in, &info);
            if (info.ResultDataMaxSizeInBytes == 0) {
                diag::error("dxr: sun shadows: the TLAS prebuild info is empty");
                return false;
            }
            if (!makeRawBuffer(D3D12_HEAP_TYPE_DEFAULT, info.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, tlas, "TLAS") ||
                !makeRawBuffer(D3D12_HEAP_TYPE_DEFAULT, std::max<std::uint64_t>(info.ScratchDataSizeInBytes, 256),
                               D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, tlasScratch, "TLAS scratch")) {
                return false;
            }
        }
        return true;
    }

    // Builds one single-geometry BLAS per primitive that doesn't have one yet, in one batch.
    bool buildBlas(SceneState& state, const std::vector<const GpuPrimitive*>& missing) {
        if (!asAllocator || !asList || !waitForGpu()) {
            return false;
        }
        const std::uint64_t started = platform::ticksNs();
        struct Pending {
            const GpuPrimitive* prim = nullptr;
            UINT64 resultOffset = 0;
            UINT64 scratchOffset = 0;
            UINT64 bytes = 0;
        };
        std::vector<Pending> pending;
        pending.reserve(missing.size());
        std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geoms(missing.size());
        std::vector<std::vector<D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS>> inputs(missing.size(), std::vector<D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS>(1));
        UINT64 scratchTotal = 0;
        UINT64 resultTotal = 0;
        for (std::size_t i = 0; i < missing.size(); ++i) {
            const GpuPrimitive& p = *missing[i];
            D3D12_RAYTRACING_GEOMETRY_DESC& g = geoms[i];
            std::memset(&g, 0, sizeof g);
            g.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
            g.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
            g.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
            g.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
            g.Triangles.IndexCount = p.count;
            g.Triangles.VertexCount = p.vertices;
            g.Triangles.IndexBuffer = state.indexBuffer->GetGPUVirtualAddress() + static_cast<UINT64>(p.firstIndex) * 4;
            g.Triangles.VertexBuffer.StartAddress = state.vertexBuffer->GetGPUVirtualAddress() + static_cast<UINT64>(p.firstVertex) * kVertexStride;
            g.Triangles.VertexBuffer.StrideInBytes = kVertexStride;
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS& in = inputs[i][0];
            std::memset(&in, 0, sizeof in);
            in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
            in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
            in.NumDescs = 1;
            in.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
            in.pGeometryDescs = &g;
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
            device5->GetRaytracingAccelerationStructurePrebuildInfo(&in, &info);
            if (info.ResultDataMaxSizeInBytes == 0) {
                diag::error("dxr: sun shadows: a caster BLAS prebuild info is empty");
                return false;
            }
            Pending item;
            item.prim = missing[i];
            item.bytes = info.ResultDataMaxSizeInBytes;
            item.resultOffset = (resultTotal + 255) & ~static_cast<UINT64>(255);
            resultTotal = item.resultOffset + info.ResultDataMaxSizeInBytes;
            item.scratchOffset = (scratchTotal + 255) & ~static_cast<UINT64>(255);
            scratchTotal = item.scratchOffset + std::max<std::uint64_t>(info.ScratchDataSizeInBytes, 256);
            pending.push_back(std::move(item));
        }
        // One buffer for every BLAS of the batch (256-byte aligned inside it) and one scratch buffer:
        // far fewer allocations than one committed resource per primitive.
        ComPtr<ID3D12Resource> results, scratch;
        if (!makeRawBuffer(D3D12_HEAP_TYPE_DEFAULT, resultTotal, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, results, "BLAS results") ||
            !makeRawBuffer(D3D12_HEAP_TYPE_DEFAULT, scratchTotal, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                           scratch, "BLAS scratch")) {
            return false;
        }
        if (FAILED(asAllocator->Reset()) || FAILED(asList->Reset(asAllocator.Get(), nullptr))) {
            return false;
        }
        for (std::size_t i = 0; i < pending.size(); ++i) {
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC b{};
            b.DestAccelerationStructureData = results->GetGPUVirtualAddress() + pending[i].resultOffset;
            b.Inputs = inputs[i][0];
            b.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress() + pending[i].scratchOffset;
            asList->BuildRaytracingAccelerationStructure(&b, 0, nullptr);
        }
        uavBarrier(asList.Get(), results.Get());
        uavBarrier(asList.Get(), scratch.Get());
        if (FAILED(asList->Close())) {
            diag::error("dxr: sun shadows: closing the BLAS batch list failed");
            return false;
        }
        ID3D12CommandList* lists[] = {asList.Get()};
        queue->ExecuteCommandLists(1, lists);
        if (!waitForGpu() || !checkRemoved("after a caster BLAS batch")) {
            return false;
        }
        for (auto& item : pending) {
            state.blasBytes += item.bytes;
            state.blas.emplace(item.prim, SceneState::BlasRef{results, results->GetGPUVirtualAddress() + item.resultOffset});
            ++state.blasBuilt;
        }
        sunBlasTotal += pending.size();
        diag::info(std::format("dxr: rays: built {} BLAS ({} total, {:.2f} MB, {:.2f} MB scratch) in {:.1f} ms", missing.size(),
                               state.blasBuilt, static_cast<double>(state.blasBytes) / 1.0e6, static_cast<double>(scratchTotal) / 1.0e6,
                               static_cast<double>(platform::ticksNs() - started) / 1.0e6));
        return true;
    }

    // Builds the BLASes of every sun caster's primitives that doesn't have one yet. Called when the
    // app hands over its caster set (`setSunCasters`) and after a scene upload/re-pack, so the first
    // shadow frame doesn't stall on them. (prepareSunShadows still builds any that turn up later.)
    void prebuildCasterBlas(NativeDxrRenderer& r) {
        if (!r.scene_ || !asList || !sunState || !r.scene_->uploaded) {
            return;
        }
        SceneState& state = *r.scene_;
        const auto& meshes = state.meshes;
        std::vector<const GpuPrimitive*> missing;
        for (std::size_t i = 0; i < r.instances_.size() && i < r.sunCasters_.size(); ++i) {
            if (!r.sunCasters_[i]) {
                continue;
            }
            const auto& instance = r.instances_[i];
            if (instance.mesh < 0 || static_cast<std::size_t>(instance.mesh) >= meshes.size() || instance.part == scene::Part::Skirt ||
                (instance.part == scene::Part::Other && instance.object == 0)) {
                continue;
            }
            const auto instanceIndex = i;
            for (const auto& p : meshes[static_cast<std::size_t>(instance.mesh)].primitives) {
                if (p.skinned || p.shadowGroup || p.count < 3 || p.vertices == 0) {
                    continue;
                }
                // The same material filters as FramePlan::eachCaster: only solid casters (opaque, masked
                // or see-through hair) that aren't water, wireframe or hidden. Building BLASes for the
                // big excluded sheets (water) is what dominated the batch before.
                int material = p.material;
                if (instanceIndex < r.instanceMaterials_.size() && p.source < r.instanceMaterials_[instanceIndex].size()) {
                    material = r.instanceMaterials_[instanceIndex][p.source];
                }
                if (material == scene::kHiddenMaterial) {
                    continue;
                }
                const scene::Material* m = material >= 0 && static_cast<std::size_t>(material) < r.materials_.size()
                                               ? &r.materials_[static_cast<std::size_t>(material)]
                                               : nullptr;
                const bool solid = !m || m->alpha == scene::AlphaMode::Opaque || m->alpha == scene::AlphaMode::Mask || m->blendedHair;
                if (!solid || (m && (m->poolSurface || m->wireframe))) {
                    continue;
                }
                if (state.blas.find(&p) != state.blas.end()) {
                    continue;
                }
                if (std::find(missing.begin(), missing.end(), &p) == missing.end()) {
                    missing.push_back(&p);
                }
            }
        }
        if (!missing.empty()) {
            (void)buildBlas(state, missing);
        }
    }

    // ---- M8-B: animated (skinned) ray geometry ------------------------------------------------
    static constexpr UINT64 kFnvOffset = 1469598103934665603ull;
    static constexpr UINT64 kFnvPrime = 1099511628211ull;
    static void fnvMix(std::uint64_t& h, const void* data, std::size_t bytes) {
        const auto* b = static_cast<const unsigned char*>(data);
        for (std::size_t k = 0; k < bytes; ++k) {
            h ^= b[k];
            h *= kFnvPrime;
        }
    }
    // Pose/morph revision hash of one skinned instance: its joint matrices and morph weights,
    // independent of its model transform (which the TLAS signature already tracks).
    std::uint64_t poseHashForInstance(const NativeDxrRenderer& r, std::size_t instance) const {
        if (instance >= r.jointBase_.size() || r.jointBase_[instance] < 0) {
            return 0;
        }
        std::uint64_t h = kFnvOffset;
        const int base = r.jointBase_[instance];
        const int count = instance < r.jointCount_.size() ? r.jointCount_[instance] : 0;
        const std::uint32_t morphRow = r.morphRow(instance);
        fnvMix(h, &base, sizeof base);
        fnvMix(h, &count, sizeof count);
        fnvMix(h, &morphRow, sizeof morphRow);
        const std::size_t first = static_cast<std::size_t>(base) * 12;
        const std::size_t floats = static_cast<std::size_t>(std::max(count, 0)) * 12;
        if (first + floats <= r.jointData_.size()) {
            fnvMix(h, r.jointData_.data() + first, floats * sizeof(float));
        }
        if (morphRow != 0xFFFFFFFFu) {
            const std::size_t mfirst = static_cast<std::size_t>(morphRow) * 4;
            if (mfirst < r.jointData_.size()) {
                const std::size_t mfloats = std::min<std::size_t>(256, r.jointData_.size() - mfirst);
                fnvMix(h, r.jointData_.data() + mfirst, mfloats * sizeof(float));
            }
        }
        return h;
    }
    // Deforms one skinned primitive's bind-pose positions and normals into model space exactly as
    // dxr_skinned.vert does (morph deltas, then four weighted joint matrices). Output is interleaved
    // position xyz + normal xyz (6 floats per vertex): the BLAS reads positions at stride 24 and the
    // GI hit shader reads the deformed normals from the same buffer.
    bool deformSkinnedPrimitive(const NativeDxrRenderer& r, const Draw& d, float* out) const {
        SceneState& state = *r.scene_;
        const auto cpuIt = state.skinnedCpu.find(d.primitive);
        if (cpuIt == state.skinnedCpu.end()) {
            return false;
        }
        const SceneState::SkinnedPrimCpu& cpu = cpuIt->second;
        if (d.instance < r.instances_.data() || d.instance >= r.instances_.data() + r.instances_.size()) {
            return false;
        }
        const std::size_t inst = static_cast<std::size_t>(d.instance - r.instances_.data());
        if (inst >= r.jointBase_.size() || r.jointBase_[inst] < 0) {
            return false;
        }
        const int jointBase = r.jointBase_[inst];
        const int jointCount = inst < r.jointCount_.size() ? r.jointCount_[inst] : 0;
        const std::uint32_t morphRow = r.morphRow(inst);
        const float* jd = r.jointData_.data();
        const std::size_t jdSize = r.jointData_.size();
        const float* morphs = state.morphCpu.data();
        const std::size_t morphFloats = state.morphCpu.size();
        const std::uint32_t vertexCount = d.primitive->vertices;
        for (std::uint32_t v = 0; v < vertexCount; ++v) {
            const float* src = &cpu.vertices[static_cast<std::size_t>(v) * 6];
            float px = src[0], py = src[1], pz = src[2];
            float nx = src[3], ny = src[4], nz = src[5];
            const std::uint8_t* sk = (static_cast<std::size_t>(v) + 1) * kSkinBytes <= cpu.skin.size() ? &cpu.skin[static_cast<std::size_t>(v) * kSkinBytes] : nullptr;
            if (sk != nullptr && morphs != nullptr && morphRow != 0xFFFFFFFFu) {
                std::uint32_t mv = 0;
                std::memcpy(&mv, sk + 20, sizeof mv);
                if (mv != kNoMorphVertex && static_cast<std::size_t>(mv) * kMorphVertexFloats + kMorphVertexFloats <= morphFloats) {
                    const std::size_t row = static_cast<std::size_t>(mv) * kMorphVertexFloats;
                    for (std::uint32_t s = 0; s < scene::Primitive::kMorphStreams; ++s) {
                        const float* move = morphs + row + s * 4;
                        const float* nmove = morphs + row + (8 + s) * 4;
                        const std::uint32_t morph = static_cast<std::uint32_t>(move[3]);
                        const std::size_t wi = static_cast<std::size_t>(morphRow) * 4 + morph;
                        const float w = wi < jdSize ? jd[wi] : 0.0f;
                        px += w * move[0];
                        py += w * move[1];
                        pz += w * move[2];
                        nx += w * nmove[0];
                        ny += w * nmove[1];
                        nz += w * nmove[2];
                    }
                }
            }
            float ox = 0.0f, oy = 0.0f, oz = 0.0f;
            float onx = 0.0f, ony = 0.0f, onz = 0.0f;
            bool posed = false;
            if (sk != nullptr) {
                float wt[4];
                std::memcpy(wt, sk + 4, sizeof wt);
                for (int k = 0; k < 4; ++k) {
                    const std::uint8_t j = sk[k];
                    if (j == 255 || wt[k] <= 0.0f || j >= jointCount) {
                        continue;
                    }
                    const std::size_t row = static_cast<std::size_t>(jointBase + j) * 12;
                    if (row + 11 >= jdSize) {
                        continue;
                    }
                    const float* m = jd + row;
                    const float w = wt[k];
                    ox += w * (m[0] * px + m[1] * py + m[2] * pz + m[3]);
                    oy += w * (m[4] * px + m[5] * py + m[6] * pz + m[7]);
                    oz += w * (m[8] * px + m[9] * py + m[10] * pz + m[11]);
                    // Normals follow the 3x3 part of the joint matrix (as skinned.vert.hlsl).
                    onx += w * (m[0] * nx + m[1] * ny + m[2] * nz);
                    ony += w * (m[4] * nx + m[5] * ny + m[6] * nz);
                    onz += w * (m[8] * nx + m[9] * ny + m[10] * nz);
                    posed = true;
                }
            }
            if (!posed) {
                ox = px; oy = py; oz = pz;
                onx = nx; ony = ny; onz = nz;
            }
            const float nl = std::sqrt(onx * onx + ony * ony + onz * onz);
            if (nl > 1e-12f) {
                onx /= nl; ony /= nl; onz /= nl;
            }
            out[static_cast<std::size_t>(v) * 6 + 0] = ox;
            out[static_cast<std::size_t>(v) * 6 + 1] = oy;
            out[static_cast<std::size_t>(v) * 6 + 2] = oz;
            out[static_cast<std::size_t>(v) * 6 + 3] = onx;
            out[static_cast<std::size_t>(v) * 6 + 4] = ony;
            out[static_cast<std::size_t>(v) * 6 + 5] = onz;
        }
        return true;
    }
    bool ensureSkinnedRayPositions(std::size_t vertices) {
        const std::size_t bytes = std::max<std::size_t>(vertices * 6 * sizeof(float), 4096);
        if (skinnedRayPositions && skinnedRayPositionBytes >= bytes) {
            return true;
        }
        if (!waitForGpu()) {
            return false;
        }
        skinnedRayPositions.Reset();
        skinnedRayPositionsMapped = nullptr;
        skinnedRayPositionBytes = 0;
        if (!makeMappedUpload(bytes, skinnedRayPositions, reinterpret_cast<void**>(&skinnedRayPositionsMapped), "skinned ray positions")) {
            return false;
        }
        skinnedRayPositionBytes = bytes;
        // Vertex-buffer addresses changed: every dynamic BLAS is rebuilt against the new buffer.
        skinnedBlas.clear();
        nextSkinnedVertexSlot = 0;
        return true;
    }
    // Builds (first pose / new geometry) or updates (same geometry, new pose) one dynamic BLAS of a
    // skinned primitive from its deformed positions in skinnedRayPositions. Recorded on the frame
    // list, before the TLAS build that references it.
    bool recordSkinnedBlas(ID3D12GraphicsCommandList* cmd, DynamicBlas& dyn, const GpuPrimitive& p, const SceneState& state, UINT64 poseHash) {
        D3D12_RAYTRACING_GEOMETRY_DESC g{};
        g.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
        g.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
        g.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
        g.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        g.Triangles.IndexCount = p.count;
        g.Triangles.VertexCount = p.vertices;
        g.Triangles.IndexBuffer = state.indexBuffer->GetGPUVirtualAddress() + static_cast<UINT64>(p.firstIndex) * 4;
        g.Triangles.VertexBuffer.StartAddress = skinnedRayPositions->GetGPUVirtualAddress() + static_cast<UINT64>(dyn.vertexSlot) * 24;
        g.Triangles.VertexBuffer.StrideInBytes = 24;
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in{};
        in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        in.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        in.NumDescs = 1;
        in.pGeometryDescs = &g;
        // Every pose change is a full build into the same persistent result buffer, never a
        // PERFORM_UPDATE: in-place updates were observed to hang the GPU (DXGI_ERROR_DEVICE_HUNG,
        // driver TDR) on animated Sims on the RTX 2070 / driver 32.0.16.1062, even with valid
        // Source/Dest fields, while full rebuilds of the same geometry run cleanly. The buffers are
        // allocated once per skinned primitive and reused, so a rebuild allocates nothing.
        const bool firstBuild = !dyn.result || !dyn.scratch;
        in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
        if (firstBuild) {
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
            device5->GetRaytracingAccelerationStructurePrebuildInfo(&in, &info);
            if (info.ResultDataMaxSizeInBytes == 0) {
                return false;
            }
            const UINT64 scratchBytes = std::max<std::uint64_t>(info.ScratchDataSizeInBytes, 256);
            if (!makeRawBuffer(D3D12_HEAP_TYPE_DEFAULT, info.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, dyn.result, "skinned BLAS result") ||
                !makeRawBuffer(D3D12_HEAP_TYPE_DEFAULT, scratchBytes, D3D12_RESOURCE_STATE_COMMON,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, dyn.scratch, "skinned BLAS scratch")) {
                dyn.result.Reset();
                dyn.scratch.Reset();
                return false;
            }
            dyn.address = dyn.result->GetGPUVirtualAddress();
        }
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC b{};
        b.DestAccelerationStructureData = dyn.address;
        b.Inputs = in;
        b.ScratchAccelerationStructureData = dyn.scratch->GetGPUVirtualAddress();
        list4->BuildRaytracingAccelerationStructure(&b, 0, nullptr);
        uavBarrier(cmd, dyn.result.Get());
        dyn.valid = true;
        dyn.poseHash = poseHash;
        ++skinnedBlasBuilds;
        return true;
    }

    // T16/T19: builds one BLAS over a single mesh buffer whose vertices start with the position and
    // have a fixed stride Ã¢â‚¬â€ the terrain grid (8 floats: position, normal, grid coordinates), the lot
    // imposters' mesh (7 floats) and the road quads (6 floats). Their vertices are not MeshPack's, so
    // each gets a geometry description of its own; the hit shaders recognise the instances by their
    // draw table's flag bits (8 terrain, 32 lot imposters, 64 roads) and never fetch MeshPack
    // vertices for them.
    bool buildFixedLayoutBlas(SceneState& state, ComPtr<ID3D12Resource>& out, UINT64& address, ID3D12Resource* vertexBuffer,
                              ID3D12Resource* indexBuffer, UINT vertexCount, UINT vertexStride, UINT indexCount, const char* what) {
        if (!device5 || !asAllocator || !asList || !vertexBuffer || !indexBuffer || vertexCount == 0 || indexCount < 3 || !waitForGpu()) {
            return false;
        }
        D3D12_RAYTRACING_GEOMETRY_DESC g{};
        g.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
        g.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
        g.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
        g.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        g.Triangles.IndexCount = indexCount;
        g.Triangles.VertexCount = vertexCount;
        g.Triangles.IndexBuffer = indexBuffer->GetGPUVirtualAddress();
        g.Triangles.VertexBuffer.StartAddress = vertexBuffer->GetGPUVirtualAddress();
        g.Triangles.VertexBuffer.StrideInBytes = vertexStride;
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in{};
        in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        in.NumDescs = 1;
        in.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        in.pGeometryDescs = &g;
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
        device5->GetRaytracingAccelerationStructurePrebuildInfo(&in, &info);
        if (info.ResultDataMaxSizeInBytes == 0) {
            return false;
        }
        ComPtr<ID3D12Resource> result, scratch;
        if (!makeRawBuffer(D3D12_HEAP_TYPE_DEFAULT, info.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, result, "fixed-layout BLAS") ||
            !makeRawBuffer(D3D12_HEAP_TYPE_DEFAULT, std::max<std::uint64_t>(info.ScratchDataSizeInBytes, 256), D3D12_RESOURCE_STATE_COMMON,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, scratch, "fixed-layout BLAS scratch")) {
            return false;
        }
        if (FAILED(asAllocator->Reset()) || FAILED(asList->Reset(asAllocator.Get(), nullptr))) {
            return false;
        }
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC b{};
        b.DestAccelerationStructureData = result->GetGPUVirtualAddress();
        b.Inputs = in;
        b.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
        asList->BuildRaytracingAccelerationStructure(&b, 0, nullptr);
        uavBarrier(asList.Get(), result.Get());
        uavBarrier(asList.Get(), scratch.Get());
        if (FAILED(asList->Close())) {
            return false;
        }
        ID3D12CommandList* lists[] = {asList.Get()};
        queue->ExecuteCommandLists(1, lists);
        if (!waitForGpu() || !checkRemoved("after a fixed-layout BLAS")) {
            return false;
        }
        out = result;
        address = result->GetGPUVirtualAddress();
        state.blasBytes += info.ResultDataMaxSizeInBytes;
        sunBlasTotal += 1;
        diag::info(std::format("dxr: rays: {} BLAS built ({} triangles, {:.2f} MB)", what, indexCount / 3,
                               static_cast<double>(info.ResultDataMaxSizeInBytes) / 1.0e6));
        return true;
    }

    // T16: the terrain grid's BLAS, built once per scene state.
    bool buildTerrainBlas(SceneState& state) {
        state.terrainBlasTried = true;
        return buildFixedLayoutBlas(state, state.terrainBlasBuffer, state.terrainBlasAddress, state.terrainVertexBuffer.Get(),
                                    state.terrainIndexBuffer.Get(), state.terrainVertexCount, kTerrainFloats * sizeof(float), state.terrainIndexCount,
                                    "terrain");
    }

    // T19: the lot imposters' mesh as one BLAS (its indices were made absolute at pack time), built
    // once per scene state on the first GI ray frame of a neighborhood.
    bool buildImposterBlas(SceneState& state) {
        state.imposterBlasTried = true;
        return buildFixedLayoutBlas(state, state.imposterBlasBuffer, state.imposterBlasAddress, state.imposterVertexBuffer.Get(),
                                    state.imposterIndexBuffer.Get(), state.imposterVertexCount, kImposterFloats * sizeof(float),
                                    state.imposterIndexCount, "lot imposters");
    }

    // T19: the road quads' BLAS, built once per scene state on the first GI ray frame of a neighborhood.
    bool buildRoadBlas(SceneState& state) {
        state.roadBlasTried = true;
        return buildFixedLayoutBlas(state, state.roadBlasBuffer, state.roadBlasAddress, state.roadVertexBuffer.Get(),
                                    state.roadIndexBuffer.Get(), state.roadVertexCount, kRoadFloats * sizeof(float), state.roadIndexCount, "roads");
    }

    // Everything a ray frame needs before its command list records the passes: the sun mask, the
    // G-buffer/AO/reflection targets, the cut-out array, the TLAS room, the instances' BLASes and the
    // per-instance instance / draw tables. The ray instances are the sun casters when sun shadows are
    // drawn, otherwise the opaque list's draws (M6: reflections and AO without sun shadows). T16: the
    // terrain grid is always one more instance (when the scene has one). T19: while the ray scene is
    // the GI scene (`sunScene` false, sun shadows off) the neighborhood's raster-only lot imposters
    // and road quads join as opaque stand-in instances, so reflections and AO see the houses and roads.
    // P0.3 decoupling: one TLAS holds the union of the sun-caster list (instance-mask bit 0x02, also
    // 0x01 so they take part in GI) and the full GI scene list (bit 0x01: the opaque list, mirror
    // glass and other GI-only geometry). Sun rays trace with mask 0x02 and see only casters; AO and
    // reflection rays trace with mask 0x01 and see the whole GI scene, exactly as they did before
    // ray-traced sun became the default on lots. The terrain grid takes part in both.
    bool prepareRayScene(NativeDxrRenderer& r, ID3D12GraphicsCommandList* cmd, UINT w, UINT h, const std::vector<Draw>& sunCasters,
                         const std::vector<Draw>& giDraws) {
        if ((sunCasters.empty() && giDraws.empty()) || !r.scene_) {
            return false;
        }
        SceneState& state = *r.scene_;
        struct RayEntry {
            const Draw* d;
            std::uint8_t mask;  // TLAS InstanceMask: bit 0 GI (AO/reflections), bit 1 sun shadow rays
        };
        std::vector<RayEntry> entries;
        entries.reserve(sunCasters.size() + giDraws.size());
        for (const Draw& d : sunCasters) {
            entries.push_back({&d, kRayMaskSceneAndSun});
        }
        for (const Draw& d : giDraws) {
            entries.push_back({&d, kRayMaskScene});
        }
        const bool giScene = !giDraws.empty();
        // T16/T19: extra slots for the terrain grid's, the lot imposters' and the roads' instances.
        if (!ensureSunMask(w, h) || !ensureCutoutArray(state) || !ensureShadowUpload(static_cast<UINT>(entries.size()) + 3)) {
            return false;
        }
        // GI targets are best effort: without them the rays still run for the sun shadows.
        // GI targets are best effort: without them the rays still run for the sun shadows.
        if (giState && sceneGbuffer && !ensureGiTargets(w, h, aoHalf)) {
            diag::warnOnce("reflections/AO: no video memory for its targets, so they are left out");
        }
        std::vector<const GpuPrimitive*> missing;
        for (const RayEntry& e : entries) {
            const Draw& d = *e.d;
            // M8-B: skinned primitives use the dynamic per-pose BLAS path below, never the static cache.
            if (d.primitive == nullptr || d.primitive->skinned || d.primitive->count < 3 || d.primitive->vertices == 0) {
                continue;
            }
            if (state.blas.find(d.primitive) == state.blas.end() &&
                std::find(missing.begin(), missing.end(), d.primitive) == missing.end()) {
                missing.push_back(d.primitive);
            }
        }
        if (!missing.empty() && !buildBlas(state, missing)) {
            return false;
        }
        // T16: the terrain grid's BLAS (built once), so hills, the ground and pond beds block sun and
        // AO rays and show up in reflections as one more TLAS instance.
        const bool terrainGrid = state.hasTerrain && state.terrainVertexCount > 0 && state.terrainIndexCount > 0 && state.terrainVertexBuffer &&
                                 state.terrainIndexBuffer;
        if (terrainGrid && !state.terrainBlasTried && !buildTerrainBlas(state)) {
            diag::warnOnce("dxr: the terrain grid could not be added to the ray scene");
        }
        const bool terrainRay = terrainGrid && state.terrainBlasAddress != 0;
        // T19: the neighborhood's lot imposters and road quads (raster-only passes) as opaque stand-in
        // instances in the GI ray scene. A reflected hit that is the visible surface at its pixel keeps
        // taking this frame's rendered colour through the colour copy; only off-screen or occluded hits
        // show the flat fallback colour of their draw table row. When the ray scene is the sun casters'
        // set (sun shadows drawn) they are left out, as mirror glass is (see docs/reflections-t18.md).
        // T20 fix: only the neighborhood's own passes (the scene with the painted terrain) take part;
        // a lot view also carries the neighbours' lot imposters as backdrop cards, which must not be
        // ray-traced as solid boxes in front of the lot's own trees and fences.
        const bool imposterMesh = state.hasTerrain && state.imposterVertexCount > 0 && state.imposterIndexCount >= 3 && state.imposterVertexBuffer &&
                                  state.imposterIndexBuffer;
        const bool roadMesh = state.hasTerrain && state.roadVertexCount > 0 && state.roadIndexCount >= 3 && state.roadVertexBuffer && state.roadIndexBuffer;
        if (giScene) {
            if (imposterMesh && !state.imposterBlasTried && !buildImposterBlas(state)) {
                diag::warnOnce("dxr: the lot imposters could not be added to the ray scene");
            }
            if (roadMesh && !state.roadBlasTried && !buildRoadBlas(state)) {
                diag::warnOnce("dxr: the roads could not be added to the ray scene");
            }
        }
        const bool imposterRay = giScene && imposterMesh && state.imposterBlasAddress != 0;
        const bool roadRay = giScene && roadMesh && state.roadBlasAddress != 0;
        // M8-B: dynamic ray geometry for skinned (animated) draws. Collect the unique (instance,
        // primitive) pairs this frame needs, deform their bind-pose positions on the CPU exactly as
        // dxr_skinned.vert poses the raster vertices, write them into the persistent mapped slices
        // and build/update each pair's BLAS only when its pose revision changed. Static draws keep
        // their cached BLASes untouched.
        struct SkinnedWork {
            SkinnedKey key;
            const GpuPrimitive* primitive = nullptr;
            const Draw* draw = nullptr;
            std::size_t instance = 0;
            std::uint64_t poseHash = 0;
        };
        std::vector<SkinnedWork> skinnedWork;
        std::size_t totalSkinnedVertices = 0;
        for (const RayEntry& e : entries) {
            const Draw& d = *e.d;
            if (d.primitive == nullptr || !d.primitive->skinned || d.primitive->count < 3 || d.primitive->vertices == 0) {
                continue;
            }
            const SkinnedKey key{d.primitive, d.instance};
            bool seen = false;
            for (const SkinnedWork& sw : skinnedWork) {
                if (sw.key == key) {
                    seen = true;
                    break;
                }
            }
            if (seen) {
                continue;
            }
            if (d.instance < r.instances_.data() || d.instance >= r.instances_.data() + r.instances_.size()) {
                continue;
            }
            const std::size_t inst = static_cast<std::size_t>(d.instance - r.instances_.data());
            skinnedWork.push_back({key, d.primitive, &d, inst, poseHashForInstance(r, inst)});
            totalSkinnedVertices += d.primitive->vertices;
        }
        if (!skinnedWork.empty()) {
            if (!ensureSkinnedRayPositions(static_cast<std::size_t>(nextSkinnedVertexSlot) + totalSkinnedVertices)) {
                return false;
            }
            for (const SkinnedWork& sw : skinnedWork) {
                DynamicBlas& dyn = skinnedBlas[sw.key];
                if (!dyn.result) {
                    dyn.vertexSlot = nextSkinnedVertexSlot;
                    dyn.vertexCount = sw.primitive->vertices;
                    nextSkinnedVertexSlot += sw.primitive->vertices;
                    dyn.poseHash = 0;
                    dyn.valid = false;
                }
                const std::size_t base = static_cast<std::size_t>(dyn.vertexSlot) * 6;
                if (!deformSkinnedPrimitive(r, *sw.draw, skinnedRayPositionsMapped + base)) {
                    return false;
                }
                if (!dyn.valid || dyn.poseHash != sw.poseHash) {
                    if (!recordSkinnedBlas(cmd, dyn, *sw.primitive, state, sw.poseHash)) {
                        return false;
                    }
                }
            }
            // The dynamic BLAS builds/updates above must complete before the TLAS build later on
            // this list reads them (the per-result UAV barriers were recorded in recordSkinnedBlas).
        }
        // The TLAS and the per-caster tables only change when the caster draws or poses do: a static
        // frame reuses the ones already uploaded.
        std::uint64_t signature = 1469598103934665603ull;
        const auto mix = [&signature](const void* data, std::size_t bytes) {
            const auto* bytesAt = static_cast<const unsigned char*>(data);
            for (std::size_t k = 0; k < bytes; ++k) {
                signature ^= bytesAt[k];
                signature *= 1099511628211ull;
            }
        };
        const auto mixValue = [&mix](const auto& value) { mix(&value, sizeof value); };
        const std::uintptr_t sceneBits = reinterpret_cast<std::uintptr_t>(&state);
        mixValue(sceneBits);
        const std::size_t entryCount = entries.size();
        mixValue(entryCount);
        const std::uint8_t terrainFlag = terrainRay ? 1 : 0;
        const std::uint8_t imposterFlag = imposterRay ? 1 : 0;
        const std::uint8_t roadFlag = roadRay ? 1 : 0;
        mixValue(terrainFlag);
        mixValue(imposterFlag);
        mixValue(roadFlag);
        for (const RayEntry& e : entries) {
            const Draw& d = *e.d;
            mixValue(e.mask);
            mixValue(d.instance);
            mixValue(d.primitive);
            mixValue(d.material);
            mix(d.instance->transform.m.data(), sizeof(float) * 12);
            if (d.primitive != nullptr && d.primitive->skinned) {
                const auto dyn = skinnedBlas.find(SkinnedKey{d.primitive, d.instance});
                if (dyn != skinnedBlas.end()) {
                    mixValue(dyn->second.poseHash);
                    mixValue(dyn->second.address);
                }
            }
        }
        // The instances after the draws: the terrain grid, then the lot imposters and roads.
        UINT nextInstance = static_cast<UINT>(entries.size());
        const UINT terrainIndex = terrainRay ? nextInstance++ : 0u;
        const UINT imposterIndex = imposterRay ? nextInstance++ : 0u;
        const UINT roadIndex = roadRay ? nextInstance++ : 0u;
        const UINT instanceCount = nextInstance;
        if (tlasValid && signature == tlasSignature && tlasInstances == instanceCount && shadowInstancesMapped != nullptr &&
            shadowDrawsMapped != nullptr) {
            sunTlasDirty = false;
            return true;
        }
        sunTlasDirty = true;
        tlasSignature = signature;
        tlasInstances = instanceCount;
        tlasValid = true;
        for (std::size_t i = 0; i < entries.size(); ++i) {
            const Draw& d = *entries[i].d;
            const auto& m = d.instance->transform.m;
            D3D12_RAYTRACING_INSTANCE_DESC& desc = shadowInstancesMapped[i];
            std::memset(&desc, 0, sizeof desc);
            for (int row = 0; row < 3; ++row) {
                for (int col = 0; col < 4; ++col) {
                    desc.Transform[row][col] = m[static_cast<std::size_t>(row * 4 + col)];
                }
            }
            desc.InstanceID = static_cast<UINT>(i);
            desc.InstanceMask = entries[i].mask;
            desc.InstanceContributionToHitGroupIndex = 0;
            desc.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
            if (d.primitive->skinned) {
                const auto dyn = skinnedBlas.find(SkinnedKey{d.primitive, d.instance});
                if (dyn == skinnedBlas.end() || !dyn->second.valid) {
                    return false;
                }
                desc.AccelerationStructure = dyn->second.address;
            } else {
                desc.AccelerationStructure = state.blas.at(d.primitive).address;
            }
            ShadowDraw& sd = shadowDrawsMapped[i];
            std::memset(&sd, 0, sizeof sd);
            sd.j[0] = -1.0f;  // M8-B: static mesh unless this is a posed skinned instance
            if (d.primitive->skinned) {
                const auto dyn = skinnedBlas.find(SkinnedKey{d.primitive, d.instance});
                if (dyn != skinnedBlas.end()) {
                    sd.j[0] = static_cast<float>(dyn->second.vertexSlot);
                }
            }
            const scene::Material* mat = d.material;
            const SunCasterUniforms cut = FramePlan::sunCasterUniforms(r, r, d, true);
            sd.a[0] = static_cast<float>(d.primitive->firstVertex);
            sd.a[1] = static_cast<float>(d.primitive->firstIndex);
            sd.a[2] = cut.uvTile[0];
            sd.a[3] = cut.uvTile[1];
            sd.b[0] = cut.uvTile[2];
            sd.b[1] = cut.uvTile[3];
            sd.b[2] = cut.cut[0];
            sd.b[3] = cut.cut[2];
            int texSlice = -1, maskSlice = -1;
            if (mat && cut.cut[1] > 0.5f) {
                if (const auto it = cutoutSliceOf.find(mat->image); it != cutoutSliceOf.end()) {
                    texSlice = it->second;
                }
            }
            if (mat && cut.mask[0] > 0.5f) {
                if (const auto it = cutoutSliceOf.find(mat->mask); it != cutoutSliceOf.end()) {
                    maskSlice = it->second;
                }
            }
            const unsigned flagsBits = (cut.cut[1] > 0.5f && texSlice >= 0 ? 1u : 0u) | (cut.mask[0] > 0.5f && maskSlice >= 0 ? 2u : 0u) |
                                       (cut.mask[1] > 0.5f ? 4u : 0u) | (mat && mat->mirror ? 16u : 0u);  // 16: T18 mirror glass bounce
            sd.c[0] = static_cast<float>(texSlice + 1);
            sd.c[1] = static_cast<float>(maskSlice + 1);
            sd.c[2] = static_cast<float>(flagsBits);
            sd.c[3] = cut.cut[3];
            sd.d[0] = cut.mask[2];
            sd.d[1] = cut.mask[3];
            if (mat) {
                sd.e[0] = mat->color[0];
                sd.e[1] = mat->color[1];
                sd.e[2] = mat->color[2];
            } else {
                sd.e[0] = sd.e[1] = sd.e[2] = 1.0f;
            }
            // T20 (M7): the material's optional PBR metadata for the ray-hit shading (albedo,
            // metallic, emission, roughness) and the opacity / alpha-test cutoff overrides for the
            // cut-out test above. Defaults leave the faithful values untouched.
            // M8-A: rows e..i from the shared MaterialGpu record (same interpretation as raster).
            const MaterialGpu& mg = materialGpuFor(mat);
            sd.f[0] = mg.albedoMul[0];
            sd.f[1] = mg.albedoMul[1];
            sd.f[2] = mg.albedoMul[2];
            sd.f[3] = mg.metallic;
            sd.g[0] = mg.emissive[0] * mg.emissionScale;
            sd.g[1] = mg.emissive[1] * mg.emissionScale;
            sd.g[2] = mg.emissive[2] * mg.emissionScale;
            sd.g[3] = mg.roughness;
            sd.h[0] = mg.baseTexture;
            sd.h[1] = mg.normalTexture;
            sd.h[2] = mg.maskTexture;
            sd.h[3] = mg.alphaMode;
            sd.i[0] = mg.transmission;
            sd.i[1] = mg.emissionScale;
            sd.i[2] = mg.cutoff;
            sd.i[3] = mg.ior;
            if (mg.cutoffOverride >= 0.0f) {
                sd.b[2] = mg.cutoffOverride;
            }
            if (mg.opacity != 1.0f) {
                sd.b[3] *= mg.opacity;
            }
        }
        // T16: the terrain grid as the last instance: identity transform, an opaque hit with no
        // cut-outs (flag bit 8 in the draw table) and a grass-ground colour for the flat fallback.
        // One identity-transform, two-sided instance with a single draw-table row carrying the flag
        // bits the hit shaders branch on and a flat fallback colour in `e`.
        const auto fixedInstance = [&](UINT at, UINT64 blas, float flags, float r, float g, float b) {
            D3D12_RAYTRACING_INSTANCE_DESC& desc = shadowInstancesMapped[at];
            std::memset(&desc, 0, sizeof desc);
            desc.Transform[0][0] = desc.Transform[1][1] = desc.Transform[2][2] = 1.0f;
            desc.InstanceID = at;
            desc.InstanceMask = kRayMaskScene;
            desc.InstanceContributionToHitGroupIndex = 0;
            desc.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
            desc.AccelerationStructure = blas;
            ShadowDraw& sd = shadowDrawsMapped[at];
            std::memset(&sd, 0, sizeof sd);
            sd.c[2] = flags;
            sd.e[0] = r;
            sd.e[1] = g;
            sd.e[2] = b;
        };
        if (terrainRay) {
            fixedInstance(terrainIndex, state.terrainBlasAddress, 8.0f, 0.33f, 0.40f, 0.22f);  // flags bit 3: the terrain grid
            shadowInstancesMapped[terrainIndex].InstanceMask = kRayMaskSceneAndSun;  // terrain blocks sun as well as AO/reflection rays
        }
        if (imposterRay) {
            // T19: the lot imposters' mesh (flag bit 5); flat fallback a light warm wall tone.
            fixedInstance(imposterIndex, state.imposterBlasAddress, 32.0f, 0.60f, 0.55f, 0.47f);
        }
        if (roadRay) {
            // T19: the road quads (flag bit 6); flat fallback asphalt grey.
            fixedInstance(roadIndex, state.roadBlasAddress, 64.0f, 0.17f, 0.17f, 0.18f);
        }
        return true;
    }

    // T14: the native water shader a draw needs: 1 pond, 2 pool, 4 lot skirt sea / pool-style sea
    // (T19), 0 for no water or a water draw whose ripple or bump image is missing (the SDL renderer
    // skips those as well). Water draws live in the blended list.
    static int waterKind(const NativeDxrRenderer& r, const Draw& d) {
        const scene::Material* m = d.material;
        if (m == nullptr) {
            return 0;
        }
        if (m->skirtSea) {
            return m->normalMap >= 0 && r.hasImage(m->normalMap) ? 4 : 0;
        }
        if (m->pondWater) {
            return m->ripples[0] >= 0 && m->ripples[1] >= 0 && r.hasImage(m->ripples[0]) && r.hasImage(m->ripples[1]) ? 1 : 0;
        }
        if (m->poolSurface) {
            return m->normalMap >= 0 && r.hasImage(m->normalMap) ? 2 : 0;
        }
        return 0;
    }

    // Records the pre-scene ray work into the frame's command list: the opaque list's geometry
    // pre-pass (depth and, when GI runs, the two G-buffer targets), the water surfaces into the
    // G-buffer (T14: depth test against the opaque depth, no depth write), the TLAS build from this
    // frame's ray instances, the sun shadow dispatch (when sunOn) writing the sun mask, and the
    // ambient occlusion dispatch (when giOn and AO is on) writing the ambient visibility the scene
    // shader reads. The reflection dispatch and composite run later, after the scene is drawn.
    void recordPreSceneRays(NativeDxrRenderer& r, ID3D12GraphicsCommandList* cmd, const Mat4& viewProjection, const Vec3& eye, UINT w, UINT h,
                            const SunView* sun, bool sunOn, bool giOn, std::size_t casterCount, const std::vector<Draw>& opaque,
                            const std::vector<UINT>& drawSamplers, const std::vector<WaterDraw>& waterDraws, ID3D12Resource* depth,
                            D3D12_CPU_DESCRIPTOR_HANDLE dsv, D3D12_CPU_DESCRIPTOR_HANDLE rtv) {
        SceneState& state = *r.scene_;
        const bool gbuffer = giOn && sceneGbuffer && gbufferTarget && gbufferTarget2 && giRtvHeap;
        if (gbuffer) {
            if (gbufferState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
                transition(cmd, gbufferTarget.Get(), gbufferState, D3D12_RESOURCE_STATE_RENDER_TARGET);
                transition(cmd, gbufferTarget2.Get(), gbufferState, D3D12_RESOURCE_STATE_RENDER_TARGET);
                gbufferState = D3D12_RESOURCE_STATE_RENDER_TARGET;
            }
            D3D12_CPU_DESCRIPTOR_HANDLE gbufRtvs[2] = {giRtvHeap->GetCPUDescriptorHandleForHeapStart(), giRtvHeap->GetCPUDescriptorHandleForHeapStart()};
            gbufRtvs[1].ptr += giRtvDescriptorSize;
            cmd->OMSetRenderTargets(2, gbufRtvs, FALSE, &dsv);
            const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            cmd->ClearRenderTargetView(gbufRtvs[0], zero, 0, nullptr);
            cmd->ClearRenderTargetView(gbufRtvs[1], zero, 0, nullptr);
        } else {
            cmd->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
        }
        cmd->SetGraphicsRootSignature(sceneRootSignature.Get());
        // The skinned pre-pass pipelines read the same joint/morph table and vertex/skin streams as
        // the skinned scene pipelines.
        const bool skinBound = state.skinBuffer && state.skinView.SizeInBytes > 0 && jointGpuBuffer && jointGpuMapped;
        if (skinBound) {
            cmd->SetGraphicsRootShaderResourceView(7, jointGpuBuffer->GetGPUVirtualAddress());
            cmd->SetGraphicsRootShaderResourceView(8, (state.morphBuffer ? state.morphBuffer : jointGpuBuffer)->GetGPUVirtualAddress());
        }
        cmd->IASetVertexBuffers(0, 1, &state.vertexView);
        cmd->IASetIndexBuffer(&state.indexView);
        cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D12PipelineState* boundPso = nullptr;
        const auto setPrePso = [&](ID3D12PipelineState* pso) {
            if (pso != boundPso) {
                cmd->SetPipelineState(pso);
                boundPso = pso;
            }
        };
        bool skinnedVbBound = false;
        std::size_t index = 0;
        for (const Draw& d : opaque) {
            if (d.material && (d.material->pondWater || d.material->poolSurface || d.material->skirtSea)) {
                continue;
            }
            const bool skinned = d.primitive->skinned && skinBound;
            const UINT64 base = drawConstants->GetGPUVirtualAddress() + static_cast<std::size_t>(index) * kDrawConstantStride;
            if (skinned) {
                ID3D12PipelineState* pso;
                if (gbuffer) {
                    const DxrMaterial& mat = *reinterpret_cast<const DxrMaterial*>(drawConstantsMapped + static_cast<std::size_t>(index) * kDrawConstantStride + kMaterialOffset);
                    const bool holes = mat.wallMask[0] > 0.5f || mat.extra[3] > 0.0f;
                    pso = holes ? sceneGbufferSkinned.Get() : sceneGbufferSolidSkinned.Get();
                } else {
                    pso = sceneDepthOnlySkinned.Get();
                }
                setPrePso(pso);
                const UINT64 vertexOffset = static_cast<UINT64>(d.primitive->firstVertex) * kVertexStride;
                const D3D12_VERTEX_BUFFER_VIEW streams[2] = {
                    {state.vertexView.BufferLocation + vertexOffset, state.vertexView.SizeInBytes - static_cast<UINT>(vertexOffset), kVertexStride},
                    {state.skinView.BufferLocation + d.primitive->firstSkin, state.skinView.SizeInBytes - d.primitive->firstSkin, kSkinBytes},
                };
                cmd->IASetVertexBuffers(0, 2, streams);
                skinnedVbBound = true;
                cmd->SetGraphicsRootConstantBufferView(0, base);
                cmd->SetGraphicsRootConstantBufferView(1, base + kMaterialOffset);
                cmd->SetGraphicsRootDescriptorTable(2, srvGpu(kSrvDynamicBase + static_cast<UINT>(index) * kSrvPerDraw));
                cmd->SetGraphicsRootDescriptorTable(3, samplerGpu(drawSamplers[index]));
                cmd->SetGraphicsRootDescriptorTable(5, srvGpu(kSrvDynamicBase + static_cast<UINT>(index) * kSrvPerDraw + 3));
                cmd->DrawIndexedInstanced(d.count(), 1, d.firstIndex(), 0, 0);
            } else {
                if (skinnedVbBound) {
                    cmd->IASetVertexBuffers(0, 1, &state.vertexView);
                    skinnedVbBound = false;
                }
                if (gbuffer) {
                    // Materials with a wall mask or an alpha test need the shader that discards; the rest
                    // take the solid shader without texture reads (as the SDL AO pass splits solid/holes).
                    const DxrMaterial& mat = *reinterpret_cast<const DxrMaterial*>(drawConstantsMapped + static_cast<std::size_t>(index) * kDrawConstantStride + kMaterialOffset);
                    const bool holes = mat.wallMask[0] > 0.5f || mat.extra[3] > 0.0f;
                    setPrePso(holes ? sceneGbuffer.Get() : sceneGbufferSolid.Get());
                } else {
                    setPrePso(sceneDepthOnly.Get());
                }
                cmd->SetGraphicsRootConstantBufferView(0, base);
                cmd->SetGraphicsRootConstantBufferView(1, base + kMaterialOffset);
                cmd->SetGraphicsRootDescriptorTable(2, srvGpu(kSrvDynamicBase + static_cast<UINT>(index) * kSrvPerDraw));
                cmd->SetGraphicsRootDescriptorTable(3, samplerGpu(drawSamplers[index]));
                cmd->SetGraphicsRootDescriptorTable(5, srvGpu(kSrvDynamicBase + static_cast<UINT>(index) * kSrvPerDraw + 3));
                cmd->DrawIndexedInstanced(d.count(), 1, d.firstIndex(), d.primitive->firstVertex, 0);
            }
            ++index;
        }
        if (skinnedVbBound) {
            cmd->IASetVertexBuffers(0, 1, &state.vertexView);
        }
        // T14: the water surfaces into the G-buffer, right after the opaque geometry: depth test
        // against the opaque depth (the water surface is nearer than the pool floor it covers), no
        // depth write, no blend. The water shader writes the water normal and, into the second
        // target, the reflection's colour scale and reflect flag.
        if (gbuffer && waterGbufferPipeline && !waterDraws.empty()) {
            cmd->SetPipelineState(waterGbufferPipeline.Get());
            bool ownBound = false;
            for (const WaterDraw& wd : waterDraws) {
                const bool own = wd.vb != nullptr;
                if (own && !ownBound) {
                    cmd->IASetVertexBuffers(0, 1, wd.vb);
                    cmd->IASetIndexBuffer(wd.ib);
                    ownBound = true;
                } else if (!own && ownBound) {
                    cmd->IASetVertexBuffers(0, 1, &state.vertexView);
                    cmd->IASetIndexBuffer(&state.indexView);
                    ownBound = false;
                }
                const UINT64 base = drawConstants->GetGPUVirtualAddress() + static_cast<UINT64>(wd.table) * kDrawConstantStride;
                cmd->SetGraphicsRootConstantBufferView(0, base);
                cmd->SetGraphicsRootConstantBufferView(1, base + kMaterialOffset);
                // A draw with its own buffers (the water sheet) samples nothing: valid stand-ins.
                cmd->SetGraphicsRootDescriptorTable(2, srvGpu(own ? kSrvWhite : kSrvDynamicBase + wd.table * kSrvPerDraw));
                cmd->SetGraphicsRootDescriptorTable(3, samplerGpu(own ? kSamplerPairRepeat : drawSamplers[wd.table]));
                cmd->SetGraphicsRootDescriptorTable(5, srvGpu(own ? kSrvWhite : kSrvDynamicBase + wd.table * kSrvPerDraw + 3));
                cmd->DrawIndexedInstanced(wd.count, 1, wd.firstIndex, wd.baseVertex, 0);
            }
            if (ownBound) {
                cmd->IASetVertexBuffers(0, 1, &state.vertexView);
                cmd->IASetIndexBuffer(&state.indexView);
            }
        }
        // P0.3 receivers: terrain and roads depth-only into the frame's depth buffer, so the sun and AO
        // ray passes see the raster-only ground and roads (their final draws sample the results).
        if (gbuffer && (terrainDepthPipeline || roadDepthPipeline)) {
            cmd->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
            recordReceiverDepth(r, cmd, viewProjection);
        }
        transition(cmd, depth, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (gbuffer) {
            transition(cmd, gbufferTarget.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            transition(cmd, gbufferTarget2.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            gbufferState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        }
        stamp(cmd, 1);
        // The TLAS, built only when this frame's ray instances changed. It holds every instance
        // prepareRayScene wrote this frame Ã¢â‚¬â€ the casters' draws plus the terrain grid and, in the GI
        // scene, the lot imposters and roads Ã¢â‚¬â€ not just the casters' draws: building with only
        // `casterCount` descriptors silently left the extra instances out of the TLAS (T16/T19).
        (void)casterCount;
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS ti{};
        ti.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        ti.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        ti.NumDescs = tlasInstances;
        ti.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        ti.InstanceDescs = shadowInstances->GetGPUVirtualAddress();
        if (sunTlasDirty) {
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC tb{};
            tb.DestAccelerationStructureData = tlas->GetGPUVirtualAddress();
            tb.Inputs = ti;
            tb.ScratchAccelerationStructureData = tlasScratch->GetGPUVirtualAddress();
            list4->BuildRaytracingAccelerationStructure(&tb, 0, nullptr);
            uavBarrier(cmd, tlas.Get());
            ++sunTlasBuilds;
            sunTlasDirty = false;
        }
        stamp(cmd, 2);
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = DXGI_FORMAT_R32_FLOAT;
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(depth, &srv, srvCpu(kSrvDepth));
            if (cutoutArray && cutoutSlices > 0) {
                D3D12_SHADER_RESOURCE_VIEW_DESC a{};
                a.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                a.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                a.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                a.Texture2DArray.MipLevels = 1;
                a.Texture2DArray.FirstArraySlice = 0;
                a.Texture2DArray.ArraySize = cutoutSlices;
                device->CreateShaderResourceView(cutoutArray.Get(), &a, srvCpu(kSrvCutouts));
            } else {
                device->CreateShaderResourceView(whiteTexture.Get(), nullptr, srvCpu(kSrvCutouts));
            }
        }
        if (sunOn && sun != nullptr && sunState) {
            if (sunMaskState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                transition(cmd, sunMask.Get(), sunMaskState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            const float toSunLen = std::sqrt(dot(sun->toSun, sun->toSun));
            const Vec3 toSunN = toSunLen > 1e-6f ? scale(sun->toSun, 1.0f / toSunLen) : Vec3{0.0f, 0.0f, 1.0f};
            // P0.3: history is only valid while the sun keeps its direction (time of day, light change).
            const bool lightSame = sunHistValid && dot(toSunN, sunHistToSun) > 0.9999f;
            const int histCur = sunHistCur;
            const int histPrev = 1 - histCur;
            if (sunHistState[histPrev] != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
                transition(cmd, sunHistory[histPrev].Get(), sunHistState[histPrev], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                sunHistState[histPrev] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            }
            if (sunHistState[histCur] != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                transition(cmd, sunHistory[histCur].Get(), sunHistState[histCur], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                sunHistState[histCur] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            }
            {
                D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
                uav.Format = DXGI_FORMAT_R8_UNORM;
                uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                device->CreateUnorderedAccessView(sunMask.Get(), nullptr, &uav, srvCpu(kSrvSunUav));
                uav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                device->CreateUnorderedAccessView(sunHistory[histCur].Get(), nullptr, &uav, srvCpu(kSrvSunHistOut));
                D3D12_SHADER_RESOURCE_VIEW_DESC hs{};
                hs.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                hs.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                hs.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                hs.Texture2D.MipLevels = 1;
                device->CreateShaderResourceView(sunHistory[histPrev].Get(), &hs, srvCpu(kSrvSunHistPrev));
                // P0.3: the G-buffer's oriented normals for the history's normal validation.
                if (gbuffer) {
                    device->CreateShaderResourceView(gbufferTarget.Get(), &hs, srvCpu(kSrvGbuf));
                }
            }
            SunConstants c{};
            std::memcpy(c.inverseViewProjection, viewProjection.inverse().m.data(), sizeof c.inverseViewProjection);
            c.eye[0] = eye[0];
            c.eye[1] = eye[1];
            c.eye[2] = eye[2];
            c.eye[3] = 1.0f;
            c.sunDirection[0] = sun->toSun[0];
            c.sunDirection[1] = sun->toSun[1];
            c.sunDirection[2] = sun->toSun[2];
            c.sunDirection[3] = std::max(sun->texel * 4.0f, 0.01f);
            c.params[0] = kSunDiscSamples;
            c.params[1] = kSunHalfAngleTan;
            std::memcpy(c.prevViewProjection, sunPrevViewProjection.m.data(), sizeof c.prevViewProjection);
            c.history[0] = lightSame ? 1.0f : 0.0f;
            c.history[1] = 0.10f;  // weight of the new sample: ~10 frames to converge, 90 % history
            c.history[2] = sunFrame;
            c.history[3] = gbuffer ? 1.0f : 0.0f;  // P0.3: G-buffer normals bound for history validation
            cmd->SetComputeRootSignature(sunRootSignature.Get());
            list4->SetPipelineState1(sunState.Get());
            cmd->SetComputeRoot32BitConstants(0, static_cast<UINT>(sizeof(SunConstants) / sizeof(float)), &c, 0);
            cmd->SetComputeRootShaderResourceView(1, tlas->GetGPUVirtualAddress());
            cmd->SetComputeRootShaderResourceView(2, state.vertexBuffer->GetGPUVirtualAddress());
            cmd->SetComputeRootShaderResourceView(3, state.indexBuffer->GetGPUVirtualAddress());
            cmd->SetComputeRootShaderResourceView(4, shadowDraws->GetGPUVirtualAddress());
            cmd->SetComputeRootDescriptorTable(5, srvGpu(kSrvDepth));
            cmd->SetComputeRootDescriptorTable(6, srvGpu(kSrvCutouts));
            cmd->SetComputeRootDescriptorTable(7, srvGpu(kSrvSunUav));
            cmd->SetComputeRootDescriptorTable(8, srvGpu(kSrvSunHistPrev));
            cmd->SetComputeRootDescriptorTable(9, srvGpu(kSrvSunHistOut));
            cmd->SetComputeRootDescriptorTable(10, srvGpu(gbuffer ? kSrvGbuf : kSrvWhite));
            const D3D12_GPU_VIRTUAL_ADDRESS tva = sunShaderTable->GetGPUVirtualAddress();
            D3D12_DISPATCH_RAYS_DESC dr{};
            dr.RayGenerationShaderRecord = {tva, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES};
            dr.MissShaderTable = {tva + 64, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES};
            dr.HitGroupTable = {tva + 128, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES};
            dr.Width = w;
            dr.Height = h;
            dr.Depth = 1;
            list4->DispatchRays(&dr);
            ++sunFrames;
            transition(cmd, sunMask.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            sunMaskState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            {
                D3D12_SHADER_RESOURCE_VIEW_DESC s{};
                s.Format = DXGI_FORMAT_R8_UNORM;
                s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                s.Texture2D.MipLevels = 1;
                device->CreateShaderResourceView(sunMask.Get(), &s, srvCpu(kSrvSunMask));
            }
            sunPrevViewProjection = viewProjection;
            sunHistToSun = toSunN;
            sunHistValid = true;
            sunHistCur = histPrev;
            sunFrame = sunFrame >= 1023.0f ? 0.0f : sunFrame + 1.0f;
        } else {
            sunHistValid = false;  // no sun pass this frame: the next one starts a fresh history
        }
        stamp(cmd, 3);
        giAoSrvValid = false;
        if (gbuffer && aoStrength > 0.0f) {
            // P0.2: this frame writes the accumulated AO into history[histCur] and reads the previous
            // frame's accumulation from history[histPrev] (ping-pong).
            const int histCur = giAoHistCur;
            const int histPrev = 1 - histCur;
            if (giAoHistState[histPrev] != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
                transition(cmd, giAoHistory[histPrev].Get(), giAoHistState[histPrev], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                giAoHistState[histPrev] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            }
            if (giAoState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                transition(cmd, giAo.Get(), giAoState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            if (giReflState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                transition(cmd, giRefl.Get(), giReflState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            if (giAoHistState[histCur] != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                transition(cmd, giAoHistory[histCur].Get(), giAoHistState[histCur], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            {
                D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
                uav.Format = DXGI_FORMAT_R8_UNORM;
                uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                device->CreateUnorderedAccessView(giAo.Get(), nullptr, &uav, srvCpu(kSrvAoUav));
                uav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                device->CreateUnorderedAccessView(giRefl.Get(), nullptr, &uav, srvCpu(kSrvReflUav));
                device->CreateUnorderedAccessView(giAoHistory[histCur].Get(), nullptr, &uav, srvCpu(kSrvAoHistOut));
                D3D12_SHADER_RESOURCE_VIEW_DESC s{};
                s.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                s.Texture2D.MipLevels = 1;
                device->CreateShaderResourceView(gbufferTarget.Get(), &s, srvCpu(kSrvGbuf));
                device->CreateShaderResourceView(giAoHistory[histPrev].Get(), nullptr, srvCpu(kSrvAoHistPrev));
            }
            GiConstants* c = reinterpret_cast<GiConstants*>(giAoConstantsMapped);
            std::memset(c, 0, sizeof *c);
            std::memcpy(c->inverseViewProjection, viewProjection.inverse().m.data(), sizeof c->inverseViewProjection);
            std::memcpy(c->viewProjection, viewProjection.m.data(), sizeof c->viewProjection);
            c->eye[0] = eye[0];
            c->eye[1] = eye[1];
            c->eye[2] = eye[2];
            c->eye[3] = 1.0f;
            const float sunLength = std::sqrt(dot(r.shadows_.toSun, r.shadows_.toSun));
            const Vec3 toSun = sunLength > 1e-6f ? scale(r.shadows_.toSun, 1.0f / sunLength) : Vec3{0.0f, 0.0f, 1.0f};
            c->sunDirection[0] = toSun[0];
            c->sunDirection[1] = toSun[1];
            c->sunDirection[2] = toSun[2];
            c->sunDirection[3] = 0.03f;  // reflection ray origin bias along the normal, in world units
            const std::array<float, 3> sunLight = r.shadows_.sunLight ? *r.shadows_.sunLight : std::array<float, 3>{0.55f, 0.50f, 0.42f};
            c->sunColor[0] = sunLight[0];
            c->sunColor[1] = sunLight[1];
            c->sunColor[2] = sunLight[2];
            c->ambient[0] = 0.40f;
            c->ambient[1] = 0.43f;
            c->ambient[2] = 0.48f;
            c->params[0] = static_cast<float>(kAoSamples);
            c->params[1] = kAoRadius;
            c->params[2] = 1.0f;  // AO pass: no reflections
            c->params[3] = static_cast<float>(kGiMaxRetrace);
            c->extra[0] = hasSky && skyCube ? 1.0f : 0.0f;
            c->extra[1] = 0.0f;
            c->extra[2] = aoHalf ? 2.0f : 1.0f;  // AO pass downscale (extra.z of dxr_gi.hlsl)
            c->screen[0] = static_cast<float>(w);
            c->screen[1] = static_cast<float>(h);
            c->sunExtra[0] = sunOn && sun != nullptr && sunState ? 1.0f : 0.0f;
            // P0.2: temporal AO accumulation constants.
            std::memcpy(c->prevViewProjection, giAoPrevViewProjection.m.data(), sizeof c->prevViewProjection);
            c->history[0] = giAoHistValid ? 1.0f : 0.0f;
            c->history[1] = 0.10f;  // weight of the new sample: ~10 frames to converge, 90 % history
            c->history[2] = giAoFrame;  // rotates the AO sample pattern every frame (P0.2)
            cmd->SetComputeRootSignature(giRootSignature.Get());
            list4->SetPipelineState1(giState.Get());
            cmd->SetComputeRootConstantBufferView(0, giAoConstants->GetGPUVirtualAddress());
            cmd->SetComputeRootShaderResourceView(1, tlas->GetGPUVirtualAddress());
            cmd->SetComputeRootShaderResourceView(2, state.vertexBuffer->GetGPUVirtualAddress());
            cmd->SetComputeRootShaderResourceView(3, state.indexBuffer->GetGPUVirtualAddress());
            cmd->SetComputeRootShaderResourceView(4, shadowDraws->GetGPUVirtualAddress());
            cmd->SetComputeRootDescriptorTable(5, srvGpu(kSrvDepth));
            cmd->SetComputeRootDescriptorTable(6, srvGpu(kSrvCutouts));
            cmd->SetComputeRootDescriptorTable(7, srvGpu(kSrvGbuf));
            cmd->SetComputeRootDescriptorTable(8, srvGpu(hasSky && skyCube ? kSrvSky : kSrvWhite));
            cmd->SetComputeRootDescriptorTable(9, srvGpu(kSrvAoUav));
            cmd->SetComputeRootDescriptorTable(10, srvGpu(kSrvReflUav));
            cmd->SetComputeRootDescriptorTable(11, srvGpu(kSrvWhite));  // the colour copy: not read in the AO pass
            cmd->SetComputeRootDescriptorTable(12, srvGpu(c->sunExtra[0] > 0.5f ? kSrvSunMask : kSrvWhite));
            cmd->SetComputeRootDescriptorTable(13, srvGpu(kSrvAoHistPrev));
            cmd->SetComputeRootDescriptorTable(14, srvGpu(kSrvAoHistOut));
            cmd->SetComputeRootShaderResourceView(15, (skinnedRayPositions ? skinnedRayPositions : jointGpuBuffer)->GetGPUVirtualAddress());
            cmd->SetComputeRootDescriptorTable(16, srvGpu(kSrvGiBase));
            const D3D12_GPU_VIRTUAL_ADDRESS gva = giShaderTable->GetGPUVirtualAddress();
            D3D12_DISPATCH_RAYS_DESC gr{};
            gr.RayGenerationShaderRecord = {gva, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES};
            gr.MissShaderTable = {gva + 64, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES};
            gr.HitGroupTable = {gva + 128, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES};
            gr.Width = aoWidth;
            gr.Height = aoHeight;
            gr.Depth = 1;
            list4->DispatchRays(&gr);
            ++giFrames;
            ++giAoFrames;
            transition(cmd, giAo.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            giAoState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            transition(cmd, giRefl.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            giReflState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            transition(cmd, giAoHistory[histCur].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            giAoHistState[histCur] = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            {
                // P0.2: the scene shader reads this frame's accumulated AO history (RGBA16F, .r):
                // point-sampled at full size, bilinearly upsampled from half size when Half Size is on.
                D3D12_SHADER_RESOURCE_VIEW_DESC s{};
                s.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                s.Texture2D.MipLevels = 1;
                device->CreateShaderResourceView(giAoHistory[histCur].Get(), &s, srvCpu(kSrvAo));
                giAoSrvValid = true;
            }
            giAoPrevViewProjection = viewProjection;
            giAoHistValid = true;
            giAoHistCur = histPrev;
            // Wrap the rotation counter so its float fractional part stays precise in a long session.
            giAoFrame = giAoFrame >= 1023.0f ? 0.0f : giAoFrame + 1.0f;
        } else {
            giAoHistValid = false;  // no AO pass this frame: the next one starts a fresh history
        }
        stamp(cmd, 4);
        transition(cmd, depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        cmd->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    }

    // Records the post-scene reflection work: copies the rendered colour, dispatches one mirror ray
    // per reflective pixel (screen-space hit colours from the copy; T18: textured/lit fallback and
    // mirror bounces inside the same dispatch), and composes the reflection over the frame with
    // additive blending (mirror pixels are black from the scene shader).
    void recordReflectionPass(NativeDxrRenderer& r, ID3D12GraphicsCommandList* cmd, const Mat4& viewProjection, const Vec3& eye, UINT w, UINT h,
                              bool sunOn, ID3D12Resource* depth, ID3D12Resource* colour, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
                              D3D12_CPU_DESCRIPTOR_HANDLE dsv) {
        SceneState& state = *r.scene_;
        if (!colourCopy || !colour) {
            return;
        }
        if (colourCopyState != D3D12_RESOURCE_STATE_COPY_DEST) {
            transition(cmd, colourCopy.Get(), colourCopyState, D3D12_RESOURCE_STATE_COPY_DEST);
        }
        transition(cmd, colour, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmd->CopyResource(colourCopy.Get(), colour);
        transition(cmd, colour, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        transition(cmd, colourCopy.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        colourCopyState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        if (giAoState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            transition(cmd, giAo.Get(), giAoState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        if (giReflState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            transition(cmd, giRefl.Get(), giReflState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.Format = DXGI_FORMAT_R8_UNORM;
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            device->CreateUnorderedAccessView(giAo.Get(), nullptr, &uav, srvCpu(kSrvAoUav));
            uav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            device->CreateUnorderedAccessView(giRefl.Get(), nullptr, &uav, srvCpu(kSrvReflUav));
            D3D12_SHADER_RESOURCE_VIEW_DESC s{};
            s.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            s.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(gbufferTarget.Get(), &s, srvCpu(kSrvGbuf));
            device->CreateShaderResourceView(gbufferTarget2.Get(), &s, srvCpu(kSrvGbuf2));
            s.Format = kFormat;
            device->CreateShaderResourceView(colourCopy.Get(), &s, srvCpu(kSrvColour));
            D3D12_SHADER_RESOURCE_VIEW_DESC d{};
            d.Format = DXGI_FORMAT_R32_FLOAT;
            d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            d.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(depth, &d, srvCpu(kSrvDepth));
            if (cutoutArray && cutoutSlices > 0) {
                D3D12_SHADER_RESOURCE_VIEW_DESC a{};
                a.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                a.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                a.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                a.Texture2DArray.MipLevels = 1;
                a.Texture2DArray.FirstArraySlice = 0;
                a.Texture2DArray.ArraySize = cutoutSlices;
                device->CreateShaderResourceView(cutoutArray.Get(), &a, srvCpu(kSrvCutouts));
            } else {
                device->CreateShaderResourceView(whiteTexture.Get(), nullptr, srvCpu(kSrvCutouts));
            }
        }
        transition(cmd, depth, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        GiConstants* c = reinterpret_cast<GiConstants*>(giReflConstantsMapped);
        std::memset(c, 0, sizeof *c);
        std::memcpy(c->inverseViewProjection, viewProjection.inverse().m.data(), sizeof c->inverseViewProjection);
        std::memcpy(c->viewProjection, viewProjection.m.data(), sizeof c->viewProjection);
        c->eye[0] = eye[0];
        c->eye[1] = eye[1];
        c->eye[2] = eye[2];
        c->eye[3] = 1.0f;
        const float sunLength = std::sqrt(dot(r.shadows_.toSun, r.shadows_.toSun));
        const Vec3 toSun = sunLength > 1e-6f ? scale(r.shadows_.toSun, 1.0f / sunLength) : Vec3{0.0f, 0.0f, 1.0f};
        c->sunDirection[0] = toSun[0];
        c->sunDirection[1] = toSun[1];
        c->sunDirection[2] = toSun[2];
        c->sunDirection[3] = 0.03f;  // reflection ray origin bias along the normal, in world units
        const std::array<float, 3> sunLight = r.shadows_.sunLight ? *r.shadows_.sunLight : std::array<float, 3>{0.55f, 0.50f, 0.42f};
        c->sunColor[0] = sunLight[0];
        c->sunColor[1] = sunLight[1];
        c->sunColor[2] = sunLight[2];
        c->ambient[0] = 0.40f;
        c->ambient[1] = 0.43f;
        c->ambient[2] = 0.48f;
        c->params[0] = static_cast<float>(kAoSamples);
        c->params[1] = kAoRadius;
        c->params[2] = 0.0f;  // reflection pass: no AO
        c->params[3] = static_cast<float>(kGiMaxRetrace);
        c->extra[0] = hasSky && skyCube ? 1.0f : 0.0f;
        c->extra[1] = 1.0f;
        c->extra[2] = 1.0f;  // reflections run at the full target size
        c->screen[0] = static_cast<float>(w);
        c->screen[1] = static_cast<float>(h);
        c->sunExtra[0] = sunOn ? 1.0f : 0.0f;
        cmd->SetComputeRootSignature(giRootSignature.Get());
        list4->SetPipelineState1(giState.Get());
        cmd->SetComputeRootConstantBufferView(0, giReflConstants->GetGPUVirtualAddress());
        cmd->SetComputeRootShaderResourceView(1, tlas->GetGPUVirtualAddress());
        cmd->SetComputeRootShaderResourceView(2, state.vertexBuffer->GetGPUVirtualAddress());
        cmd->SetComputeRootShaderResourceView(3, state.indexBuffer->GetGPUVirtualAddress());
        cmd->SetComputeRootShaderResourceView(4, shadowDraws->GetGPUVirtualAddress());
        cmd->SetComputeRootDescriptorTable(5, srvGpu(kSrvDepth));
        cmd->SetComputeRootDescriptorTable(6, srvGpu(kSrvCutouts));
        cmd->SetComputeRootDescriptorTable(7, srvGpu(kSrvGbuf));
        cmd->SetComputeRootDescriptorTable(8, srvGpu(hasSky && skyCube ? kSrvSky : kSrvWhite));
        cmd->SetComputeRootDescriptorTable(9, srvGpu(kSrvAoUav));
        cmd->SetComputeRootDescriptorTable(10, srvGpu(kSrvReflUav));
        cmd->SetComputeRootDescriptorTable(11, srvGpu(kSrvColour));
        cmd->SetComputeRootDescriptorTable(12, srvGpu(sunOn ? kSrvSunMask : kSrvWhite));
        // P0.2: the reflection pass does not read the AO history, but binds valid tables to its slots.
        cmd->SetComputeRootDescriptorTable(13, srvGpu(kSrvAoHistPrev));
        cmd->SetComputeRootDescriptorTable(14, srvGpu(kSrvAoHistOut));
            cmd->SetComputeRootShaderResourceView(15, (skinnedRayPositions ? skinnedRayPositions : jointGpuBuffer)->GetGPUVirtualAddress());
            cmd->SetComputeRootDescriptorTable(16, srvGpu(kSrvGiBase));
        const D3D12_GPU_VIRTUAL_ADDRESS gva = giShaderTable->GetGPUVirtualAddress();
        D3D12_DISPATCH_RAYS_DESC gr{};
        gr.RayGenerationShaderRecord = {gva, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES};
        gr.MissShaderTable = {gva + 64, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES};
        gr.HitGroupTable = {gva + 128, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES};
        gr.Width = w;
        gr.Height = h;
        gr.Depth = 1;
        list4->DispatchRays(&gr);
        ++giFrames;
        ++giReflFrames;
        transition(cmd, giAo.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        giAoState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        transition(cmd, giRefl.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        giReflState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC s{};
            s.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            s.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(giRefl.Get(), &s, srvCpu(kSrvRefl));
        }
        transition(cmd, depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        if (gbufferState == D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
            transition(cmd, gbufferTarget.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            transition(cmd, gbufferTarget2.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            gbufferState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        }
        // The composite: additive over the scene, under the UI sprites.
        cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        cmd->SetGraphicsRootSignature(compositeRootSignature.Get());
        cmd->SetPipelineState(compositePipeline.Get());
        cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmd->SetGraphicsRootDescriptorTable(0, srvGpu(kSrvGbuf));
        cmd->DrawInstanced(3, 1, 0, 0);
        cmd->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    }

    // The GPU texture a plan's texture reference stands for: its scene image, or the white stand-in.
    ID3D12Resource* textureFor(const TextureRef& ref, const NativeDxrRenderer& r) const {
        if (ref.kind == TextureRef::Kind::Image && r.scene_ && ref.index >= 0 &&
            static_cast<std::size_t>(ref.index) < r.scene_->images.size() && r.scene_->images[static_cast<std::size_t>(ref.index)]) {
            return r.scene_->images[static_cast<std::size_t>(ref.index)].Get();
        }
        return whiteTexture.Get();
    }

    // Which of the static sampler pairs (base, light map) a draw's sampler kinds pick.
    static UINT samplerPair(SamplerKind base) {
        switch (base) {
        case SamplerKind::Clamped: return kSamplerPairClamped;
        case SamplerKind::Point: return kSamplerPairPoint;
        default: return kSamplerPairRepeat;
        }
    }

    static void transition(ID3D12GraphicsCommandList* cmd, ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                           D3D12_RESOURCE_STATES after, UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = resource;
        barrier.Transition.Subresource = subresource;
        barrier.Transition.StateBefore = before;
        barrier.Transition.StateAfter = after;
        cmd->ResourceBarrier(1, &barrier);
    }

    // M8-C/C2: how much room a shared scene geometry buffer gets when first uploaded: its data
    // plus half again (at least 8 MiB) so later mesh appends and replacements fit without moving
    // the buffer. A buffer that outgrows this falls back to a full scene rebuild, which reserves
    // again from the larger scene.
    static std::size_t geometryBufferCapacity(std::size_t bytes) {
        if (bytes == 0) {
            return 0;
        }
        const std::size_t slack = std::max<std::size_t>(bytes / 2, 8ull << 20);
        return ((bytes + slack) + 255) & ~std::size_t(255);
    }

    // Uploads `bytes` of `data` to a new default-heap buffer, left in `after`. Empty on failure.
    // `capacity`, when given, reserves room beyond the bytes uploaded for later appends.
    ComPtr<ID3D12Resource> uploadBuffer(const void* data, std::size_t bytes, D3D12_RESOURCE_STATES after, const char* what,
                                        std::size_t capacity = 0) {
        ComPtr<ID3D12Resource> out;
        if (bytes == 0 || !waitForPresentedFrames()) {
            return out;
        }
        D3D12_HEAP_PROPERTIES defaultHeap{};
        defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = (std::max(capacity, bytes) + 255) & ~std::size_t(255);
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc = {1, 0};
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        HRESULT hr = device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                     IID_PPV_ARGS(&out));
        if (FAILED(hr)) {
            if (!lost) {
                diag::error(std::format("dxr: making the {} failed ({})", what, hrText(hr)));
            }
            return {};
        }
        D3D12_HEAP_PROPERTIES uploadHeap{};
        uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC stagingDesc = desc;
        stagingDesc.Width = (bytes + 255) & ~std::size_t(255);
        ComPtr<ID3D12Resource> staging;
        hr = device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &stagingDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                             IID_PPV_ARGS(&staging));
        if (FAILED(hr)) {
            if (!lost) {
                diag::error(std::format("dxr: making the staging buffer for the {} failed ({})", what, hrText(hr)));
            }
            return {};
        }
        void* mapped = nullptr;
        D3D12_RANGE noRead{0, 0};
        hr = staging->Map(0, &noRead, &mapped);
        if (FAILED(hr)) {
            if (!lost) {
                diag::error(std::format("dxr: mapping the staging buffer for the {} failed ({})", what, hrText(hr)));
            }
            return {};
        }
        std::memcpy(mapped, data, bytes);
        staging->Unmap(0, nullptr);
        UploadSlot* slot = beginUploadSlot();
        if (slot == nullptr) {
            if (!lost) {
                diag::error(std::format("dxr: no upload slot for the {}", what));
            }
            return {};
        }
        ID3D12GraphicsCommandList* cmd = slot->list.Get();
        transition(cmd, out.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        cmd->CopyBufferRegion(out.Get(), 0, staging.Get(), 0, bytes);
        transition(cmd, out.Get(), D3D12_RESOURCE_STATE_COPY_DEST, after);
        if (!submitUploadSlot(*slot)) {
            if (!lost) {
                diag::error(std::format("dxr: submitting the upload command list for the {} failed", what));
            }
            return {};
        }
        uploadStaging.push_back({slot->fenceValue, staging});
        return out;
    }

    // T19: the neighborhood's lot imposters as packed CPU data: absolute-indexed mesh, one draw per
    // part, and only the textures parts use decoded to RGBA8. Used by the full pack and by the
    // incremental surroundings refresh (the lot's margin changes only the imposters).
    static void packImposters(const scene::PaintedTerrain& t, SceneState& state) {
        state.imposterDraws.clear();
        state.imposterVertices.clear();
        state.imposterIndices.clear();
        state.imposterTextureData.clear();
        if (t.imposters.empty() || t.imposterTextures.empty()) {
            return;
        }
        const ImposterMesh im = imposterParts(t);
        if (im.mesh.indices.empty() || im.mesh.vertices.empty() || im.draws.empty()) {
            return;
        }
        state.imposterVertices = im.mesh.vertices;
        state.imposterIndices = im.mesh.indices;
        state.imposterDraws.reserve(im.draws.size());
        std::vector<std::uint8_t> used(t.imposterTextures.size(), 0);
        for (const auto& p : im.draws) {
            SceneState::ImposterDraw d;
            d.kind = static_cast<int>(p.kind);
            d.lot = p.lot;
            d.texture = p.texture;
            d.lightMap = p.lightMap;
            std::copy_n(p.tint.begin(), 3, d.tint);
            d.firstIndex = p.firstIndex;
            d.indexCount = p.indexCount;
            d.vertexOffset = p.vertexOffset;
            state.imposterDraws.push_back(d);
            if (p.texture < used.size()) {
                used[p.texture] = 1;
            }
            if (p.lightMap >= 0 && static_cast<std::size_t>(p.lightMap) < used.size()) {
                used[static_cast<std::size_t>(p.lightMap)] = 1;
            }
        }
        // T19: the parts' index lists are local to each part's vertex block; made absolute here
        // (plus the part's vertex offset) so the whole imposter mesh can be one ray-tracing BLAS as
        // well as the raster draws, which then pass no base vertex.
        for (auto& d : state.imposterDraws) {
            for (std::uint32_t k = d.firstIndex; k < d.firstIndex + d.indexCount; ++k) {
                state.imposterIndices[k] += static_cast<std::uint32_t>(d.vertexOffset);
            }
            d.vertexOffset = 0;
        }
        state.imposterTextureData.resize(used.size());
        for (std::size_t i = 0; i < used.size(); ++i) {
            if (!used[i]) {
                continue;
            }
            scene::Image decoded;
            const scene::Image& plain = withPixels(t.imposterTextures[i], decoded);
            if (complete(plain)) {
                state.imposterTextureData[i] = {plain.width, plain.height, plain.rgba};
            }
        }
    }

    // The painted terrain (the lot's or the neighborhood's ground): grid, paint arrays, light map and
    // gradient, the neighborhood's roads, lot imposters and water sheet. Shared by the full pack and
    // the incremental surroundings refresh, which repacks it when the terrain object changed in place.
    static void packTerrainData(const scene::Scene& scene, SceneState& state) {
            state.hasTerrain = false;
            state.terrainPaints = state.terrainPaintCount = state.terrainAlphaSize = state.terrainCellsX = state.terrainCellsY = 0;
            state.terrainVertexCount = 0;
            state.terrainPaintData.clear();
            state.terrainAlphas.clear();
            state.terrainCells.clear();
            state.terrainLight = {};
            state.terrainGradient = {};
            state.terrainUniforms = {};
            state.terrainPoolStyleSea = false;
            state.hasRoads = false;
            state.roadLightMapSize = 1.0f;
            state.roadTextureCount = 0;
            state.roadTextureData.clear();
            state.hasWaterSheet = false;
            state.waterTint[0] = 0.55f; state.waterTint[1] = 0.6f; state.waterTint[2] = 0.65f;
            state.waterStrength = 0.75f;
        // The painted terrain (the lot's or the neighborhood's ground).
        if (scene.terrain && scene.terrain->columns > 1 && scene.terrain->rows > 1) {
            const scene::PaintedTerrain& t = *scene.terrain;
            const IndexedMesh grid = terrainGrid(t);
            if (!grid.indices.empty()) {
                state.hasTerrain = true;
                state.terrainPoolStyleSea = t.poolStyleSea;
                state.terrainVertices = grid.vertices;
                state.terrainIndices = grid.indices;
                state.terrainVertexCount = static_cast<std::uint32_t>(grid.vertices.size() / kTerrainFloats);
                state.terrainPaints = static_cast<std::uint32_t>(t.paints());
                state.terrainAlphaSize = t.alphaSize;
                state.terrainCellsX = t.cellsX;
                state.terrainCellsY = t.cellsY;
                state.terrainAlphas = t.alphas;
                state.terrainCells = t.cellTextures;
                state.terrainPaintCount = static_cast<std::uint32_t>(t.textures.size());
                state.terrainPaintData.resize(t.textures.size());
                for (std::size_t i = 0; i < t.textures.size(); ++i) {
                    scene::Image decoded;
                    const scene::Image& plain = withPixels(t.textures[i], decoded);
                    if (complete(plain)) {
                        state.terrainPaintData[i] = {plain.width, plain.height, plain.rgba};
                    }
                }
                const auto copyImage = [](const scene::Image& image, ImageBytes& out) {
                    if (complete(image)) {
                        out = {image.width, image.height, image.rgba};
                    }
                };
                copyImage(t.lightMap, state.terrainLight);
                copyImage(t.underwaterGradient, state.terrainGradient);
                TerrainUniforms& u = state.terrainUniforms;
                u.alphaSize = static_cast<float>(t.alphaSize);
                u.textureRepeat = t.textureRepeat;
                u.cellTiles = static_cast<float>(t.cellTiles);
                u.layers = static_cast<float>(t.paints());
                u.cellsX = static_cast<float>(t.cellsX);
                u.cellsY = static_cast<float>(t.cellsY);
                u.lightMapScale = t.lightMap.width ? t.lightMapScale : 1.0f;
                u.litFrom = t.litFrom;
                u.gradientDepth = t.gradientDepth;
                u.reflected = 0.0f;
                u.slice = 0.0f;
                u.passAlpha = 0.0f;
                u.seaHaze = t.poolStyleSea ? 1.0f : t.seaHazesGround ? 2.0f : 0.0f;
                u.seaLevel = t.waterLevel;
                u.seaLight = std::isfinite(t.seaLight) ? t.seaLight : 1.0f;
                u.breakTiling = 0.0f;
                u.snowLight[0] = t.snowLight[0];
                u.snowLight[1] = t.snowLight[1];
                u.snowLight[2] = t.snowLight[2];
                u.snowLight[3] = 0.0f;
            }
            // T19: the neighborhood's roads (a quad per road tile, blended over the terrain, multiplied
            // by the terrain light map) and the lots' imposters (flat terrain, wall, object-slice and
            // roof parts, each part with its texture from imposterTextures).
            if (!t.roads.empty() && !t.roadTextures.empty()) {
                const RoadMesh rm = roadQuads(t);
                if (!rm.mesh.indices.empty() && !rm.mesh.vertices.empty()) {
                    state.hasRoads = true;
                    state.roadVertices = rm.mesh.vertices;
                    state.roadIndices = rm.mesh.indices;
                    state.roadLightMapSize = t.lightMapScale * t.tileSize;
                    state.roadTextureCount = static_cast<std::uint32_t>(t.roadTextures.size());
                    state.roadTextureData.resize(t.roadTextures.size());
                    for (std::size_t i = 0; i < t.roadTextures.size(); ++i) {
                        scene::Image decoded;
                        const scene::Image& plain = withPixels(t.roadTextures[i], decoded);
                        if (complete(plain)) {
                            state.roadTextureData[i] = {plain.width, plain.height, plain.rgba};
                        }
                    }
                }
            }
            packImposters(t, state);
            // T19: the neighborhood water sheet (one quad per wet tile at the water level), when the
            // scene has its six sky faces and its ripple map Ã¢â‚¬â€ the SDL renderer's uploadWater checks.
            // Repacked into MeshPack's 17-float vertex layout (position, normal up, tile uv, alpha 1,
            // white colour) so the scene vertex shader draws it into the water shaders' sheet mode.
            if (!t.poolStyleSea && t.sky.size() == 6 && t.ripples.width) {
                const IndexedMesh sheet = waterSheet(t);
                if (!sheet.indices.empty() && !sheet.vertices.empty()) {
                    state.hasWaterSheet = true;
                    state.waterTint[0] = t.reflectionTint[0];
                    state.waterTint[1] = t.reflectionTint[1];
                    state.waterTint[2] = t.reflectionTint[2];
                    state.waterStrength = t.reflectionStrength;
                    const std::size_t count = sheet.vertices.size() / kWaterFloats;
                    state.waterSheetVertices.assign(count * 17, 0.0f);
                    for (std::size_t v = 0; v < count; ++v) {
                        const float* src = &sheet.vertices[v * kWaterFloats];
                        float* dst = &state.waterSheetVertices[v * 17];
                        dst[0] = src[0];  // world position x, y, z = water level
                        dst[1] = src[1];
                        dst[2] = src[2];
                        dst[5] = 1.0f;    // normal (0, 0, 1)
                        dst[6] = src[3];  // tile coordinates
                        dst[7] = src[4];
                        dst[8] = 1.0f;    // vertex alpha
                        dst[11] = dst[12] = dst[13] = 1.0f;  // vertex colour white
                    }
                    state.waterSheetIndices = sheet.indices;
                }
            }
    }
    }

    // All the scene's meshes packed into one vertex/index set, its images decoded to RGBA8 (DXT
    // decoded through withPixels), and its painted terrain gathered; the CPU bytes wait in the
    // state until the buffers and textures are made.
    static std::shared_ptr<SceneState> packScene(const scene::Scene& scene) {
        auto state = std::make_shared<SceneState>();
        MeshData data;
        state->meshes.reserve(scene.meshes.size());
        for (const auto& mesh : scene.meshes) {
            state->meshes.push_back(packMesh(mesh, scene.materials, 0, data));
        }
        if (data.tooBig) {
            diag::warning("dxr: the scene's meshes are too big for one native buffer; some are left out");
        }
        for (const auto& mesh : state->meshes) {
            state->primitives += mesh.primitives.size();
            for (const auto& p : mesh.primitives) {
                state->triangles += p.count / 3;
            }
        }
        state->vertices = std::move(data.vertices);
        state->indices = std::move(data.indices);
        state->skin = std::move(data.skin);
        state->morphs = std::move(data.morphs);
        if (scene.skybox.size() == 6) {
            state->skyFaces = scene.skybox;
        }

        // Images: everything the SDL renderer would upload (complete RGBA images and DXT ones,
        // decoded to RGBA8 here). A broken image stays out (hasImage false -> white stand-in).
        state->imageData.resize(scene.images.size());
        for (std::size_t i = 0; i < scene.images.size(); ++i) {
            const scene::Image& image = scene.images[i];
            if (!uploadable(image)) {
                continue;
            }
            scene::Image decoded;
            const scene::Image& plain = withPixels(image, decoded);
            if (!complete(plain)) {
                continue;
            }
            state->imageData[i] = {plain.width, plain.height, plain.rgba};
        }
        // M6 surface classification: every material of the scene by how the raster and ray passes
        // treat it. Counted here, where the scene's materials are at hand; logged once per upload.
        {
            SceneState::SurfaceClasses c;
            for (const auto& m : scene.materials) {
                switch (m.alpha) {
                case scene::AlphaMode::Opaque: ++c.opaque; break;
                case scene::AlphaMode::Mask: ++c.alphaTested; break;
                default: ++c.blended; break;
                }
                if (m.blendedHair) {
                    ++c.hair;
                }
                if (m.emissive[0] > 0 || m.emissive[1] > 0 || m.emissive[2] > 0) {
                    ++c.emissive;
                }
                const bool specialWater = m.poolSurface || m.pondWater || m.skirtSea;
                const float coef = std::max({m.envCubeCoef[0], m.envCubeCoef[1], m.envCubeCoef[2]});
                if (m.envCube >= 0) {
                    ++c.withCube;
                    c.maxCubeCoef = std::max(c.maxCubeCoef, coef);
                    if (coef > 0.0f && !specialWater && !m.mirror) {
                        ++c.envReflective;
                    }
                }
                if (m.specPower > 0 && (m.specCoef[0] > 0 || m.specCoef[1] > 0 || m.specCoef[2] > 0)) {
                    ++c.specular;
                    // T17: glossy specular materials without an environment cube reflect the traced scene.
                    if (m.specPower >= 8 && m.envCube < 0 && !specialWater && !m.mirror) {
                        ++c.specReflected;
                    }
                }
                if (m.mirror) ++c.mirror;
                if (m.poolSurface) ++c.pool;
                if (m.pondWater) ++c.pond;
                if (m.skirtSea) ++c.sea;
                if (m.wireframe) ++c.wireframe;
            }
            state->classes = c;
            {
                // The placed instances' bounds (as the app's frameScene frames the lot), for the log.
                float lo[3] = {1e9f, 1e9f, 1e9f}, hi[3] = {-1e9f, -1e9f, -1e9f};
                for (const auto& inst : scene.instances) {
                    if (inst.mesh < 0) {
                        continue;
                    }
                    for (int k = 0; k < 3; ++k) {
                        const float at = inst.transform.m[static_cast<std::size_t>(k * 4 + 3)];
                        lo[k] = std::min(lo[k], at);
                        hi[k] = std::max(hi[k], at);
                    }
                }
                std::copy_n(lo, 3, state->boundsLo);
                std::copy_n(hi, 3, state->boundsHi);
            }
            // The instances that carry one of those reflective materials (for the log; the ray pass
            // itself uses the per-draw envCube uniform).
            std::vector<std::uint8_t> reflective(scene.materials.size(), 0);
            for (std::size_t i = 0; i < scene.materials.size(); ++i) {
                const auto& m = scene.materials[i];
                const float coef = std::max({m.envCubeCoef[0], m.envCubeCoef[1], m.envCubeCoef[2]});
                if (m.envCube >= 0 && coef > 0.0f && !m.poolSurface && !m.pondWater && !m.skirtSea && !m.mirror) {
                    reflective[i] = 1;
                }
            }
            for (const auto& inst : scene.instances) {
                if (inst.mesh < 0 || static_cast<std::size_t>(inst.mesh) >= scene.meshes.size()) {
                    continue;
                }
                const auto& mesh = scene.meshes[static_cast<std::size_t>(inst.mesh)];
                const bool uses = std::any_of(mesh.primitives.begin(), mesh.primitives.end(), [&](const scene::Primitive& p) {
                    return p.material >= 0 && static_cast<std::size_t>(p.material) < reflective.size() &&
                           reflective[static_cast<std::size_t>(p.material)] != 0;
                });
                const bool mirror = std::any_of(mesh.primitives.begin(), mesh.primitives.end(), [&](const scene::Primitive& p) {
                    return p.material >= 0 && static_cast<std::size_t>(p.material) < scene.materials.size() &&
                           scene.materials[static_cast<std::size_t>(p.material)].mirror;
                });
                if (uses || mirror) {
                    state->envInstances.push_back({(mirror ? "mirror:" : "") + mesh.name, {inst.transform.m[3], inst.transform.m[7], inst.transform.m[11]}});
                }
            }
        }
        // M6: which environment cubes the frame plan may turn on (see hasEnvCube), by the same rule
        // as the SDL renderer's uploadCube: six faces all present (or decodable), square and equal.
        state->envCubeValid.assign(scene.envCubes.size(), 0);
        for (std::size_t i = 0; i < scene.envCubes.size(); ++i) {
            const auto& faces = scene.envCubes[i];
            if (faces.size() != 6 || faces[0].width == 0 || faces[0].width != faces[0].height) {
                continue;
            }
            bool ok = true;
            for (const auto& face : faces) {
                scene::Image decoded;
                const scene::Image& plain = withPixels(face, decoded);
                if (face.width != faces[0].width || face.height != faces[0].height || !complete(plain)) {
                    ok = false;
                    break;
                }
            }
            state->envCubeValid[i] = ok ? 1 : 0;
        }

        // Images the shadow ray pass can need as cut-outs: masked materials' base textures and every
        // wall mask (see FramePlan::sunCasterUniforms). Kept as pixels until the cut-out array is made.
        {
            std::vector<int> wanted;
            for (const auto& m : scene.materials) {
                // Masked base textures AND blended-hair textures: both are alpha-tested sun/AO casters
                // (sunCasterUniforms gives blended hair a 0.5 cutoff), so both need cut-out slices.
                if ((m.alpha == scene::AlphaMode::Mask || m.blendedHair) && m.image >= 0) {
                    wanted.push_back(m.image);
                }
                if (m.mask >= 0) {
                    wanted.push_back(m.mask);
                }
            }
            std::sort(wanted.begin(), wanted.end());
            wanted.erase(std::unique(wanted.begin(), wanted.end()), wanted.end());
            for (const int index : wanted) {
                if (index >= 0 && static_cast<std::size_t>(index) < state->imageData.size() &&
                    state->imageData[static_cast<std::size_t>(index)].width > 0) {
                    state->cutoutImages.emplace_back(index, state->imageData[static_cast<std::size_t>(index)]);
                }
            }
        }

        packTerrainData(scene, *state);
        state->sceneTerrainSeen = scene.terrain ? &*scene.terrain : nullptr;
        return state;
    }

    // T19: uploads the packed lot-imposter mesh, its index/vertex buffers and the textures its
    // parts use. Shared by the full scene upload and the incremental surroundings refresh.
    bool uploadImposters(SceneState& state) {
        if (state.imposterDraws.empty() || state.imposterVertices.empty() || state.imposterIndices.empty()) {
            return true;
        }
        const std::size_t ivBytes = state.imposterVertices.size() * sizeof(float);
        const std::size_t iiBytes = state.imposterIndices.size() * sizeof(std::uint32_t);
        ComPtr<ID3D12Resource> iv = uploadBuffer(state.imposterVertices.data(), ivBytes, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                                                 "imposter vertex buffer");
        ComPtr<ID3D12Resource> ii = uploadBuffer(state.imposterIndices.data(), iiBytes, D3D12_RESOURCE_STATE_INDEX_BUFFER,
                                                 "imposter index buffer");
        if (!iv || !ii) {
            return false;
        }
        state.imposterVertexBuffer = iv;
        state.imposterIndexBuffer = ii;
        state.imposterVertexView = {iv->GetGPUVirtualAddress(), static_cast<UINT>(ivBytes), kImposterFloats * sizeof(float)};
        state.imposterIndexView = {ii->GetGPUVirtualAddress(), static_cast<UINT>(iiBytes), DXGI_FORMAT_R32_UINT};
        state.imposterVertexCount = static_cast<std::uint32_t>(state.imposterVertices.size() / kImposterFloats);
        state.imposterIndexCount = static_cast<std::uint32_t>(state.imposterIndices.size());
        state.imposterVertices.clear();
        state.imposterVertices.shrink_to_fit();
        state.imposterIndices.clear();
        state.imposterIndices.shrink_to_fit();
        std::vector<TextureJob> jobs;
        state.imposterTextures.assign(state.imposterTextureData.size(), nullptr);
        std::size_t uploaded = 0;
        for (std::size_t i = 0; i < state.imposterTextureData.size(); ++i) {
            const ImageBytes& p = state.imposterTextureData[i];
            if (p.width == 0 || p.height == 0 || p.rgba.empty()) {
                continue;
            }
            ComPtr<ID3D12Resource> tex = makeTexture2D(p.width, p.height, DXGI_FORMAT_R8G8B8A8_UNORM, 1);
            if (!tex) {
                continue;
            }
            jobs.push_back({tex.Get(), 0, p.rgba.data(), p.width, p.height, p.width * 4});
            state.imposterTextures[i] = std::move(tex);
            ++uploaded;
        }
        if (!jobs.empty() && !uploadTextures(jobs)) {
            return false;
        }
        state.imposterTextureData.clear();
        state.imposterTextureData.shrink_to_fit();
        diag::info(std::format("dxr: neighborhood: {} road quads ({} indices), {} lot imposter parts ({} textures)", state.roadIndexCount / 6,
                               state.roadIndexCount, state.imposterDraws.size(), uploaded));
        return true;
    }

    // Makes the GPU buffers and textures for the packed terrain, roads, lot imposters and water sheet,
    // and writes their static descriptors. Shared by the full scene upload and the surroundings refresh.
    bool uploadTerrainData(SceneState& state) {
    // Terrain: its grid, paint arrays, light map and gradient.
    if (state.hasTerrain) {
        const std::size_t tvBytes = state.terrainVertices.size() * sizeof(float);
        const std::size_t tiBytes = state.terrainIndices.size() * sizeof(std::uint32_t);
        ComPtr<ID3D12Resource> tv = uploadBuffer(state.terrainVertices.data(), tvBytes, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                                                 "terrain vertex buffer");
        ComPtr<ID3D12Resource> ti = uploadBuffer(state.terrainIndices.data(), tiBytes, D3D12_RESOURCE_STATE_INDEX_BUFFER,
                                                 "terrain index buffer");
        if (!tv || !ti) {
            return false;
        }
        state.terrainVertexBuffer = tv;
        state.terrainIndexBuffer = ti;
        state.terrainVertexView = {tv->GetGPUVirtualAddress(), static_cast<UINT>(tvBytes), kTerrainFloats * sizeof(float)};
        state.terrainIndexView = {ti->GetGPUVirtualAddress(), static_cast<UINT>(tiBytes), DXGI_FORMAT_R32_UINT};
        state.terrainIndexCount = static_cast<unsigned>(state.terrainIndices.size());
        state.terrainVertices.clear();
        state.terrainVertices.shrink_to_fit();
        state.terrainIndices.clear();
        state.terrainIndices.shrink_to_fit();

        const UINT layers = state.terrainPaints;
        const UINT alphaSize = state.terrainAlphaSize;
        const UINT cellsX = state.terrainCellsX, cellsY = state.terrainCellsY;
        const UINT paintCount = static_cast<UINT>(state.terrainPaintData.size());
        std::vector<TextureJob> jobs;
        UINT paintW = 0, paintH = 0;
        for (const ImageBytes& p : state.terrainPaintData) {
            if (p.width > 0 && p.height > 0) {
                paintW = p.width;
                paintH = p.height;
                break;
            }
        }
        if (paintCount > 0 && paintW > 0) {
            state.terrainPaintsTex = makeTexture2D(paintW, paintH, DXGI_FORMAT_R8G8B8A8_UNORM, paintCount);
            if (state.terrainPaintsTex) {
                for (UINT layer = 0; layer < paintCount; ++layer) {
                    const ImageBytes& p = state.terrainPaintData[layer];
                    if (p.width == paintW && p.height == paintH) {
                        jobs.push_back({state.terrainPaintsTex.Get(), layer, p.rgba.data(), paintW, paintH, paintW * 4});
                    }
                }
            }
        }
        if (layers > 0 && alphaSize > 0) {
            state.terrainAlphasTex = makeTexture2D(alphaSize, alphaSize, DXGI_FORMAT_R8_UNORM, layers);
            if (state.terrainAlphasTex) {
                const std::size_t per = static_cast<std::size_t>(alphaSize) * alphaSize;
                for (UINT layer = 0; layer < layers && (layer + 1) * per <= state.terrainAlphas.size(); ++layer) {
                    jobs.push_back({state.terrainAlphasTex.Get(), layer, state.terrainAlphas.data() + layer * per, alphaSize, alphaSize, alphaSize});
                }
            }
        }
        if (layers > 0 && cellsX > 0 && cellsY > 0) {
            state.terrainCellsTex = makeTexture2D(cellsX, cellsY, DXGI_FORMAT_R8_UNORM, layers);
            if (state.terrainCellsTex) {
                const std::size_t per = static_cast<std::size_t>(cellsX) * cellsY;
                for (UINT layer = 0; layer < layers && (layer + 1) * per <= state.terrainCells.size(); ++layer) {
                    jobs.push_back({state.terrainCellsTex.Get(), layer, state.terrainCells.data() + layer * per, cellsX, cellsY, cellsX});
                }
            }
        }
        const std::uint8_t whitePixel[4] = {255, 255, 255, 255};
        const auto makePlain = [&](const ImageBytes& bytes, ComPtr<ID3D12Resource>& out) {
            if (bytes.width > 0 && bytes.height > 0 && !bytes.rgba.empty()) {
                out = makeTexture2D(bytes.width, bytes.height, DXGI_FORMAT_R8G8B8A8_UNORM, 1);
                if (out) {
                    jobs.push_back({out.Get(), 0, bytes.rgba.data(), bytes.width, bytes.height, bytes.width * 4});
                    return false;
                }
            }
            // No image: a 1x1 white texture (the light map and gradient then change nothing).
            out = makeTexture2D(1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, 1);
            if (out) {
                jobs.push_back({out.Get(), 0, whitePixel, 1, 1, 4});
            }
        };
        makePlain(state.terrainLight, state.terrainLightTex);
        makePlain(state.terrainGradient, state.terrainGradientTex);
        if (!uploadTextures(jobs)) {
            return false;
        }
        const auto arraySrv = [&](ID3D12Resource* res, DXGI_FORMAT format, UINT count, UINT slot) {
            if (!res) {
                return false;
            }
            D3D12_SHADER_RESOURCE_VIEW_DESC s{};
            s.Format = format;
            s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            s.Texture2DArray.MostDetailedMip = 0;
            s.Texture2DArray.MipLevels = 1;
            s.Texture2DArray.FirstArraySlice = 0;
            s.Texture2DArray.ArraySize = count;
            device->CreateShaderResourceView(res, &s, srvCpu(slot));
        };
        arraySrv(state.terrainPaintsTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, paintCount, kSrvTerrain + 0);
        arraySrv(state.terrainAlphasTex.Get(), DXGI_FORMAT_R8_UNORM, layers, kSrvTerrain + 1);
        arraySrv(state.terrainCellsTex.Get(), DXGI_FORMAT_R8_UNORM, layers, kSrvTerrain + 2);
        if (state.terrainLightTex) {
            device->CreateShaderResourceView(state.terrainLightTex.Get(), nullptr, srvCpu(kSrvTerrain + 3));
        }
        if (state.terrainGradientTex) {
            device->CreateShaderResourceView(state.terrainGradientTex.Get(), nullptr, srvCpu(kSrvTerrain + 4));
        }
        state.terrainPaintData.clear();
        state.terrainPaintData.shrink_to_fit();
        state.terrainAlphas.clear();
        state.terrainAlphas.shrink_to_fit();
        state.terrainCells.clear();
        state.terrainCells.shrink_to_fit();
        state.terrainLight = {};
        state.terrainGradient = {};
    }
    // T19: the roads: their quads and the road texture array.
    if (state.hasRoads && !state.roadVertices.empty() && !state.roadIndices.empty()) {
        const std::size_t rvBytes = state.roadVertices.size() * sizeof(float);
        const std::size_t riBytes = state.roadIndices.size() * sizeof(std::uint32_t);
        ComPtr<ID3D12Resource> rv = uploadBuffer(state.roadVertices.data(), rvBytes, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                                                 "road vertex buffer");
        ComPtr<ID3D12Resource> ri = uploadBuffer(state.roadIndices.data(), riBytes, D3D12_RESOURCE_STATE_INDEX_BUFFER, "road index buffer");
        if (!rv || !ri) {
            return false;
        }
        state.roadVertexBuffer = rv;
        state.roadIndexBuffer = ri;
        state.roadVertexView = {rv->GetGPUVirtualAddress(), static_cast<UINT>(rvBytes), kRoadFloats * sizeof(float)};
        state.roadIndexView = {ri->GetGPUVirtualAddress(), static_cast<UINT>(riBytes), DXGI_FORMAT_R32_UINT};
        state.roadIndexCount = static_cast<unsigned>(state.roadIndices.size());
        state.roadVertexCount = static_cast<std::uint32_t>(state.roadVertices.size() / kRoadFloats);
        state.roadVertices.clear();
        state.roadVertices.shrink_to_fit();
        state.roadIndices.clear();
        state.roadIndices.shrink_to_fit();
        std::vector<TextureJob> jobs;
        UINT tw = 0, th = 0;
        for (const ImageBytes& p : state.roadTextureData) {
            if (p.width > 0 && p.height > 0) {
                tw = p.width;
                th = p.height;
                break;
            }
        }
        if (tw > 0 && state.roadTextureCount > 0) {
            state.roadTexturesTex = makeTexture2D(tw, th, DXGI_FORMAT_R8G8B8A8_UNORM, state.roadTextureCount);
            if (state.roadTexturesTex) {
                for (UINT layer = 0; layer < state.roadTextureCount; ++layer) {
                    const ImageBytes& p = state.roadTextureData[layer];
                    if (p.width == tw && p.height == th) {
                        jobs.push_back({state.roadTexturesTex.Get(), layer, p.rgba.data(), tw, th, tw * 4});
                    }
                }
            }
        }
        if (!jobs.empty() && !uploadTextures(jobs)) {
            return false;
        }
        state.roadTextureData.clear();
        state.roadTextureData.shrink_to_fit();
        // The road pass's two descriptors: the road texture array (t0) and the terrain light map
        // (t1) the roads are multiplied by. (fillStaticSrvs writes them again if the heap grows.)
        if (state.roadTexturesTex) {
            D3D12_SHADER_RESOURCE_VIEW_DESC s{};
            s.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            s.Texture2DArray.MipLevels = 1;
            s.Texture2DArray.ArraySize = state.roadTextureCount;
            device->CreateShaderResourceView(state.roadTexturesTex.Get(), &s, srvCpu(kSrvRoads));
        }
        if (state.terrainLightTex) {
            device->CreateShaderResourceView(state.terrainLightTex.Get(), nullptr, srvCpu(kSrvRoads + 1));
        }
    }
    // T19: the lot imposters: their vertices and indices, and one texture per picture the parts use.
    if (!uploadImposters(state)) {
        return false;
    }
    // T19: the neighborhood water sheet's vertex and index buffers.
    if (state.hasWaterSheet && !state.waterSheetVertices.empty() && !state.waterSheetIndices.empty()) {
        const std::size_t wvBytes = state.waterSheetVertices.size() * sizeof(float);
        const std::size_t wiBytes = state.waterSheetIndices.size() * sizeof(std::uint32_t);
        ComPtr<ID3D12Resource> wv = uploadBuffer(state.waterSheetVertices.data(), wvBytes, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                                                 "water sheet vertex buffer");
        ComPtr<ID3D12Resource> wi = uploadBuffer(state.waterSheetIndices.data(), wiBytes, D3D12_RESOURCE_STATE_INDEX_BUFFER,
                                                 "water sheet index buffer");
        if (!wv || !wi) {
            return false;
        }
        state.waterSheetVertexBuffer = wv;
        state.waterSheetIndexBuffer = wi;
        state.waterSheetVertexView = {wv->GetGPUVirtualAddress(), static_cast<UINT>(wvBytes), kVertexStride};
        state.waterSheetIndexView = {wi->GetGPUVirtualAddress(), static_cast<UINT>(wiBytes), DXGI_FORMAT_R32_UINT};
        state.waterSheetIndexCount = static_cast<unsigned>(state.waterSheetIndices.size());
        state.waterSheetVertices.clear();
        state.waterSheetVertices.shrink_to_fit();
        state.waterSheetIndices.clear();
        state.waterSheetIndices.shrink_to_fit();
        diag::info(std::format("dxr: neighborhood: water sheet {} quads ({} indices), reflection tint ({:.2f},{:.2f},{:.2f}) strength {:.2f}",
                               state.waterSheetIndexCount / 6, state.waterSheetIndexCount, state.waterTint[0], state.waterTint[1],
                               state.waterTint[2], state.waterStrength));
    }
        return true;
    }

    // Makes the native buffers and textures for a packed scene (once).
    void ensureSceneUploaded(std::shared_ptr<SceneState>& state) {
        if (!state || state->uploaded) {
            return;
        }
        srvCache.clear();  // new textures mean new descriptor resources
        pbrCache.clear();  // and new material objects to resolve the PBR metadata for
        materialGpuCache.clear();  // M8-A shared material records belong to the old scene's material objects
        // The shadow cut-out array is rebuilt from the new scene's images on its first shadow frame.
        cutoutArray.Reset();
        cutoutSliceOf.clear();
        cutoutSlices = 0;
        cutoutsTried = false;
        {
            const SceneState::SurfaceClasses& c = state->classes;
            if (c.total() > 0) {
                diag::info(std::format("dxr: surface classes: {} materials - opaque {}, alpha-tested {}, blended {} ({} hair); emissive {}, "
                                       "env-cube {}/{} (max coef {:.2f}), specular {} ({} ray-reflected); special: mirror {}, pool {}, pond {}, sea {}, "
                                       "wireframe {}",
                                       c.total(), c.opaque, c.alphaTested, c.blended, c.hair, c.emissive, c.envReflective, c.withCube,
                                       c.maxCubeCoef, c.specular, c.specReflected, c.mirror, c.pool, c.pond, c.sea, c.wireframe));
                diag::info(std::format("dxr: scene bounds ({:.1f},{:.1f},{:.1f}) .. ({:.1f},{:.1f},{:.1f}), centre ({:.1f},{:.1f},{:.1f})",
                                       state->boundsLo[0], state->boundsLo[1], state->boundsLo[2], state->boundsHi[0], state->boundsHi[1],
                                       state->boundsHi[2], (state->boundsLo[0] + state->boundsHi[0]) / 2, (state->boundsLo[1] + state->boundsHi[1]) / 2,
                                       (state->boundsLo[2] + state->boundsHi[2]) / 2));
                if (!state->envInstances.empty()) {
                    std::string list, mirrors;
                    std::size_t shown = 0;
                    for (const auto& e : state->envInstances) {
                        if (e.mesh.rfind("mirror:", 0) == 0) {
                            mirrors += std::format("{}{}@({:.1f},{:.1f},{:.1f})", mirrors.empty() ? "" : ", ", e.mesh.substr(7), e.at[0], e.at[1],
                                                   e.at[2]);
                        } else if (shown < 8) {
                            list += std::format("{}{}@({:.1f},{:.1f},{:.1f})", shown == 0 ? "" : ", ", e.mesh, e.at[0], e.at[1], e.at[2]);
                            ++shown;
                        }
                    }
                    diag::info(std::format("dxr: env-cube reflective instances: {} ({}{}){}", state->envInstances.size(), list,
                                           state->envInstances.size() > 8 ? ", ..." : "", mirrors.empty() ? "" : "; mirror: " + mirrors));
                }
            }
        }
        std::size_t vertexBytes = 0, indexBytes = 0;
        if (!state->indices.empty() && !state->vertices.empty()) {
            vertexBytes = state->vertices.size() * sizeof(float);
            indexBytes = state->indices.size() * sizeof(std::uint32_t);
            state->vertexBytesUsed = vertexBytes;
            state->indexBytesUsed = indexBytes;
            state->vertexCapacityBytes = geometryBufferCapacity(vertexBytes);
            state->indexCapacityBytes = geometryBufferCapacity(indexBytes);
            ComPtr<ID3D12Resource> vb = uploadBuffer(state->vertices.data(), vertexBytes, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                                                      "scene vertex buffer", static_cast<std::size_t>(state->vertexCapacityBytes));
            if (!vb) {
                return;
            }
            ComPtr<ID3D12Resource> ib = uploadBuffer(state->indices.data(), indexBytes, D3D12_RESOURCE_STATE_INDEX_BUFFER, "scene index buffer",
                                                      static_cast<std::size_t>(state->indexCapacityBytes));
            if (!ib) {
                return;
            }
            state->vertexBuffer = vb;
            state->indexBuffer = ib;
            state->vertexView = {vb->GetGPUVirtualAddress(), static_cast<UINT>(vertexBytes), 17 * sizeof(float)};
            state->indexView = {ib->GetGPUVirtualAddress(), static_cast<UINT>(indexBytes), DXGI_FORMAT_R32_UINT};
            // M8-B: keep CPU copies only for skinned primitives (positions + skin stream) and the
            // morph deltas before the big upload vectors are released.
            state->skinnedCpu.clear();
            for (const GpuMesh& mesh : state->meshes) {
                for (const GpuPrimitive& p : mesh.primitives) {
                    if (!p.skinned) {
                        continue;
                    }
                    SceneState::SkinnedPrimCpu c;
                    c.vertices.resize(static_cast<std::size_t>(p.vertices) * 6);
                    for (unsigned v = 0; v < p.vertices; ++v) {
                        const float* src = &state->vertices[(static_cast<std::size_t>(p.firstVertex) + v) * kVertexFloats];
                        c.vertices[static_cast<std::size_t>(v) * 6 + 0] = src[0];
                        c.vertices[static_cast<std::size_t>(v) * 6 + 1] = src[1];
                        c.vertices[static_cast<std::size_t>(v) * 6 + 2] = src[2];
                        c.vertices[static_cast<std::size_t>(v) * 6 + 3] = src[3];
                        c.vertices[static_cast<std::size_t>(v) * 6 + 4] = src[4];
                        c.vertices[static_cast<std::size_t>(v) * 6 + 5] = src[5];
                    }
                    if (p.firstSkin + static_cast<std::size_t>(p.vertices) * kSkinBytes <= state->skin.size()) {
                        c.skin.assign(state->skin.begin() + p.firstSkin, state->skin.begin() + p.firstSkin + static_cast<std::size_t>(p.vertices) * kSkinBytes);
                    }
                    state->skinnedCpu.emplace(&p, std::move(c));
                }
            }
            state->morphCpu = state->morphs;
            state->vertices.clear();
            state->vertices.shrink_to_fit();
            state->indices.clear();
            state->indices.shrink_to_fit();
            // P0 bug fix: the per-vertex skin stream and the morph deltas of skinned (Sim) geometry.
            if (!state->skin.empty()) {
                const UINT64 bytes = state->skin.size();
                state->skinCapacityBytes = geometryBufferCapacity(static_cast<std::size_t>(bytes));
                ComPtr<ID3D12Resource> sb = uploadBuffer(state->skin.data(), bytes, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                                                         "scene skin buffer", static_cast<std::size_t>(state->skinCapacityBytes));
                if (!sb) {
                    return;
                }
                state->skinBuffer = sb;
                state->skinBytes = bytes;
                state->skinView = {sb->GetGPUVirtualAddress(), static_cast<UINT>(bytes), kSkinBytes};
                state->skin.clear();
                state->skin.shrink_to_fit();
            }
            if (!state->morphs.empty()) {
                const UINT64 bytes = state->morphs.size() * sizeof(float);
                state->morphCapacityBytes = geometryBufferCapacity(static_cast<std::size_t>(bytes));
                ComPtr<ID3D12Resource> mb = uploadBuffer(state->morphs.data(), bytes, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                         "scene morph buffer", static_cast<std::size_t>(state->morphCapacityBytes));
                if (!mb) {
                    return;
                }
                state->morphBuffer = mb;
                state->morphBytes = bytes;
                state->morphs.clear();
                state->morphs.shrink_to_fit();
            }
        }

        // Images: one RGBA8 texture each, uploaded in one batch of jobs.
        state->images.resize(state->imageData.size());
        state->imagesUploaded = 0;
        {
            std::vector<TextureJob> jobs;
            for (std::size_t i = 0; i < state->imageData.size(); ++i) {
                const ImageBytes& bytes = state->imageData[i];
                if (bytes.width == 0 || bytes.height == 0 || bytes.rgba.empty()) {
                    continue;
                }
                ComPtr<ID3D12Resource> tex = makeTexture2D(bytes.width, bytes.height, DXGI_FORMAT_R8G8B8A8_UNORM, 1);
                if (!tex) {
                    continue;
                }
                jobs.push_back({tex.Get(), 0, bytes.rgba.data(), bytes.width, bytes.height, bytes.width * 4});
                state->images[i] = std::move(tex);
                ++state->imagesUploaded;
            }
            if (!uploadTextures(jobs)) {
                return;
            }
            state->imageData.clear();
            state->imageData.shrink_to_fit();
        }

        if (!uploadTerrainData(*state)) {
            return;
        }
        // The scene's own skybox (none when the scene has none), as the SDL renderer's upload sets it.
        // The daylight refresh can replace it later through setSkybox.
        setSkyCube(state->skyFaces);
        state->skyFaces.clear();
        state->skyFaces.shrink_to_fit();

        state->uploaded = true;
        diag::info(std::format("dxr: scene uploaded: {} meshes ({} primitives, {:.2f} MB vertices + {:.2f} MB indices), {} images, terrain {}, roads {}, "
                               "imposters {}",
                               state->meshes.size(), state->primitives, static_cast<double>(vertexBytes) / 1.0e6,
                               static_cast<double>(indexBytes) / 1.0e6, state->imagesUploaded, state->hasTerrain ? "yes" : "no",
                               state->roadIndexCount / 6, state->imposterDraws.size()));
    }

    // ---- M8-C/C2: incremental geometry and image updates --------------------------------------
    // Copies `bytes` from `data` into `buffer` at `offset`, leaving the buffer in `state`. The
    // caller has already checked that the write fits the reserved capacity and does not touch
    // live data. Every existing BLAS and descriptor keeps its GPU virtual address because the
    // buffer resource itself never changes.
    bool appendBuffer(ID3D12Resource* buffer, D3D12_RESOURCE_STATES state, UINT64 offset, const void* data, std::size_t bytes,
                      const char* what) {
        if (bytes == 0) {
            return true;
        }
        if (buffer == nullptr || data == nullptr || !waitForPresentedFrames()) {
            return false;
        }
        ComPtr<ID3D12Resource> staging;
        if (!makeRawBuffer(D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE, staging, what)) {
            return false;
        }
        void* mapped = nullptr;
        if (FAILED(staging->Map(0, nullptr, &mapped)) || mapped == nullptr) {
            if (!lost) {
                diag::error(std::format("dxr: mapping the staging buffer for the {} failed", what));
            }
            return false;
        }
        std::memcpy(mapped, data, bytes);
        staging->Unmap(0, nullptr);
        UploadSlot* slot = beginUploadSlot();
        if (slot == nullptr) {
            return false;
        }
        ID3D12GraphicsCommandList* cmd = slot->list.Get();
        transition(cmd, buffer, state, D3D12_RESOURCE_STATE_COPY_DEST);
        cmd->CopyBufferRegion(buffer, offset, staging.Get(), 0, bytes);
        transition(cmd, buffer, D3D12_RESOURCE_STATE_COPY_DEST, state);
        if (!submitUploadSlot(*slot)) {
            return false;
        }
        uploadStaging.push_back({slot->fenceValue, staging});
        return true;
    }

    // Tries to apply the scene's mesh growth and replacements (and any new images) without
    // re-packing the scene. Returns false when anything outside the incremental contract changed
    // (mesh removed, terrain/roads/imposters/water sheet changed, old cut-out pixels unavailable,
    // or the append would not fit the buffers' reserved room); the caller then falls back to a
    // full rebuildScene. On success the existing GPU buffers, static BLASes and skinned ray BLASes
    // stay valid: new geometry lives after the previously used bytes, replaced meshes get fresh
    // ranges with their old BLAS entries dropped, and only new images are decoded and uploaded.
    bool tryIncrementalGeometry(NativeDxrRenderer& r, const scene::Scene& scene, const std::vector<std::size_t>& replaced) {
        if (!r.scene_ || lost || !device || !queue) {
            return false;
        }
        SceneState& state = *r.scene_;
        auto fail = [this](const char* why) {
            incrementalFailReason = why;
            return false;
        };
        if (!state.uploaded || !state.vertexBuffer || !state.indexBuffer) {
            return fail("state not incremental-ready");
        }
        const std::size_t oldCount = state.meshes.size(), newCount = scene.meshes.size();
        if (newCount < oldCount) {
            return fail("mesh count shrank");
        }
        // Terrain, roads, lot imposters and the water sheet stay as packed here. Changes to the
        // same terrain object are applied separately by refreshSurroundings; a different terrain
        // object falls back to a full rebuild.
        const scene::PaintedTerrain* terrainNow = scene.terrain ? &*scene.terrain : nullptr;
        if (terrainNow != state.sceneTerrainSeen) {
            return fail("terrain object changed");
        }
        const std::size_t oldEnvCubes = state.envCubeValid.size();
        if (scene.envCubes.size() < oldEnvCubes) {
            return fail("env cube count shrank");
        }
        // Environment cubes the scene gained: validity by the same rule as packScene (six equal,
        // square, decodable faces).
        std::vector<std::uint8_t> newEnvValid;
        for (std::size_t i = oldEnvCubes; i < scene.envCubes.size(); ++i) {
            const auto& faces = scene.envCubes[i];
            bool ok = faces.size() == 6 && faces[0].width != 0 && faces[0].width == faces[0].height;
            for (std::size_t f = 0; ok && f < faces.size(); ++f) {
                scene::Image decoded;
                const scene::Image& plain = withPixels(faces[f], decoded);
                ok = faces[f].width == faces[0].width && faces[f].height == faces[0].height && complete(plain);
            }
            newEnvValid.push_back(ok ? 1 : 0);
        }
        const std::size_t oldImages = state.images.size(), newImages = scene.images.size();
        if (newImages < oldImages) {
            return fail("image count shrank");
        }

        struct MeshJob {
            std::size_t sceneIndex = 0;
            bool replace = false;
        };
        std::vector<MeshJob> jobs;
        for (std::size_t i = oldCount; i < newCount; ++i) {
            jobs.push_back({i, false});
        }
        std::vector<std::size_t> replacedUnique;
        for (const std::size_t index : replaced) {
            if (index >= oldCount) {
                if (index >= newCount) {
                    return fail("replacement index past scene");
                }
                continue;  // already covered as a new appended mesh
            }
            if (std::find(replacedUnique.begin(), replacedUnique.end(), index) == replacedUnique.end()) {
                replacedUnique.push_back(index);
            }
        }
        for (const std::size_t index : replacedUnique) {
            jobs.push_back({index, true});
        }
        const std::size_t newImageCount = newImages - oldImages;
        if (jobs.empty() && newImageCount == 0) {
            return true;  // nothing to change
        }

        // Pack only the new/replaced meshes into a fresh scratch set. packMesh lays each out from
        // offset 0; the offsets are shifted to the end of the existing shared buffers below.
        MeshData add;
        std::vector<GpuMesh> packed;
        packed.reserve(jobs.size());
        for (const MeshJob& job : jobs) {
            packed.push_back(packMesh(scene.meshes[job.sceneIndex], scene.materials, 0, add));
        }
        if (add.tooBig) {
            return fail("packed additions exceed 32-bit buffer");
        }
        const std::size_t addVertexBytes = add.vertices.size() * sizeof(float);
        const std::size_t addIndexBytes = add.indices.size() * sizeof(std::uint32_t);
        const std::size_t addSkinBytes = add.skin.size();
        const std::size_t addMorphBytes = add.morphs.size() * sizeof(float);
        // Skin and morph streams are not read by any acceleration structure, so a scene that had no
        // skinned geometry yet can create those buffers on first use. Vertex and index buffers are
        // referenced by every static BLAS: they must already exist and the additions must fit
        // their reserved room (otherwise a full rebuild re-reserves).
        const bool createSkinBuffer = addSkinBytes > 0 && !state.skinBuffer;
        const bool createMorphBuffer = addMorphBytes > 0 && !state.morphBuffer;
        if (state.vertexBytesUsed + addVertexBytes > state.vertexCapacityBytes || state.indexBytesUsed + addIndexBytes > state.indexCapacityBytes ||
            (!createSkinBuffer && state.skinBytes + addSkinBytes > state.skinCapacityBytes) ||
            (!createMorphBuffer && state.morphBytes + addMorphBytes > state.morphCapacityBytes)) {
            return fail("reserved geometry buffer room exhausted");
        }
        if ((addVertexBytes > 0 && !state.vertexBuffer) || (addIndexBytes > 0 && !state.indexBuffer)) {
            return fail("a required geometry buffer does not exist yet");
        }
        const std::uint32_t baseVertex = static_cast<std::uint32_t>(state.vertexBytesUsed / (kVertexFloats * sizeof(float)));
        const std::uint32_t baseIndex = static_cast<std::uint32_t>(state.indexBytesUsed / sizeof(std::uint32_t));
        const std::uint32_t baseSkin = static_cast<std::uint32_t>(state.skinBytes);
        const std::uint32_t baseMorph = static_cast<std::uint32_t>(state.morphCpu.size() / kMorphVertexFloats);
        for (GpuMesh& mesh : packed) {
            for (GpuPrimitive& p : mesh.primitives) {
                p.firstVertex += baseVertex;
                p.firstIndex += baseIndex;
                if (p.skinned) {
                    const std::size_t localSkin = p.firstSkin;
                    for (std::uint32_t v = 0; v < p.vertices; ++v) {
                        std::uint8_t* at = &add.skin[localSkin + static_cast<std::size_t>(v) * kSkinBytes + 20];
                        std::uint32_t morphVertex = kNoMorphVertex;
                        std::memcpy(&morphVertex, at, sizeof morphVertex);
                        if (morphVertex != kNoMorphVertex) {
                            morphVertex += baseMorph;
                            std::memcpy(at, &morphVertex, sizeof morphVertex);
                        }
                    }
                    p.firstSkin += baseSkin;
                }
            }
        }

        // Decode only the images the scene gained since the last upload.
        std::vector<ImageBytes> newPixels(newImageCount);
        for (std::size_t k = 0; k < newImageCount; ++k) {
            const scene::Image& image = scene.images[oldImages + k];
            if (!uploadable(image)) {
                continue;
            }
            scene::Image decoded;
            const scene::Image& plain = withPixels(image, decoded);
            if (!complete(plain)) {
                continue;
            }
            newPixels[k] = {plain.width, plain.height, plain.rgba};
        }
        // Cut-outs and wall masks: the cut-out array holds a slice per wanted image. New wanted
        // images come from the new pixels; an old image that was not a cut-out before has no kept
        // pixels, so that needs a full rebuild.
        std::vector<int> wanted;
        for (const auto& material : scene.materials) {
            if ((material.alpha == scene::AlphaMode::Mask || material.blendedHair) && material.image >= 0) {
                wanted.push_back(material.image);
            }
            if (material.mask >= 0) {
                wanted.push_back(material.mask);
            }
        }
        std::sort(wanted.begin(), wanted.end());
        wanted.erase(std::unique(wanted.begin(), wanted.end()), wanted.end());
        std::unordered_map<int, std::size_t> oldCutoutIndex;
        for (std::size_t i = 0; i < state.cutoutImages.size(); ++i) {
            oldCutoutIndex.emplace(state.cutoutImages[i].first, i);
        }
        std::vector<int> desiredCutouts;
        desiredCutouts.reserve(wanted.size());
        for (const int index : wanted) {
            if (index < 0 || static_cast<std::size_t>(index) >= newImages) {
                continue;
            }
            if (static_cast<std::size_t>(index) < oldImages) {
                if (oldCutoutIndex.find(index) == oldCutoutIndex.end()) {
                    return fail("old image newly needed as a cut-out");
                }
                desiredCutouts.push_back(index);
            } else {
                const ImageBytes& bytes = newPixels[static_cast<std::size_t>(index) - oldImages];
                if (bytes.width > 0 && bytes.height > 0 && !bytes.rgba.empty()) {
                    desiredCutouts.push_back(index);
                }
            }
        }
        bool cutoutsSame = desiredCutouts.size() == state.cutoutImages.size();
        if (cutoutsSame) {
            for (std::size_t i = 0; i < desiredCutouts.size(); ++i) {
                if (state.cutoutImages[i].first != desiredCutouts[i]) {
                    cutoutsSame = false;
                    break;
                }
            }
        }

        // Create and upload the new textures before touching the state.
        std::vector<ComPtr<ID3D12Resource>> newTextures(newImageCount);
        std::vector<TextureJob> textureJobs;
        textureJobs.reserve(newImageCount);
        for (std::size_t k = 0; k < newImageCount; ++k) {
            ImageBytes& bytes = newPixels[k];
            if (bytes.width == 0 || bytes.height == 0 || bytes.rgba.empty()) {
                continue;
            }
            ComPtr<ID3D12Resource> tex = makeTexture2D(bytes.width, bytes.height, DXGI_FORMAT_R8G8B8A8_UNORM, 1);
            if (!tex) {
                continue;
            }
            textureJobs.push_back({tex.Get(), 0, bytes.rgba.data(), bytes.width, bytes.height, bytes.width * 4});
            newTextures[k] = std::move(tex);
        }
        if (!textureJobs.empty() && !uploadTextures(textureJobs)) {
            return fail("new texture upload failed");
        }
        // Append only new geometry bytes into the reserved room; the existing data stays put.
        ComPtr<ID3D12Resource> newSkinBuffer, newMorphBuffer;
        UINT64 newSkinCapacity = 0, newMorphCapacity = 0;
        if (createSkinBuffer) {
            newSkinCapacity = geometryBufferCapacity(addSkinBytes);
            if (!makeRawBuffer(D3D12_HEAP_TYPE_DEFAULT, newSkinCapacity, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_FLAG_NONE,
                               newSkinBuffer, "incremental scene skin buffer")) {
                return fail("could not create the skin buffer");
            }
        }
        if (createMorphBuffer) {
            newMorphCapacity = geometryBufferCapacity(addMorphBytes);
            if (!makeRawBuffer(D3D12_HEAP_TYPE_DEFAULT, newMorphCapacity, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE,
                               newMorphBuffer, "incremental scene morph buffer")) {
                return fail("could not create the morph buffer");
            }
        }
        if (!appendBuffer(state.vertexBuffer.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, state.vertexBytesUsed, add.vertices.data(),
                          addVertexBytes, "incremental scene vertex buffer") ||
            !appendBuffer(state.indexBuffer.Get(), D3D12_RESOURCE_STATE_INDEX_BUFFER, state.indexBytesUsed, add.indices.data(), addIndexBytes,
                          "incremental scene index buffer") ||
            !appendBuffer(createSkinBuffer ? newSkinBuffer.Get() : state.skinBuffer.Get(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                          createSkinBuffer ? 0 : state.skinBytes, add.skin.data(), addSkinBytes, "incremental scene skin buffer") ||
            !appendBuffer(createMorphBuffer ? newMorphBuffer.Get() : state.morphBuffer.Get(), D3D12_RESOURCE_STATE_GENERIC_READ,
                          createMorphBuffer ? 0 : state.morphBytes, add.morphs.data(), addMorphBytes, "incremental scene morph buffer")) {
            return fail("geometry buffer append failed");
        }

        // Nothing may still be reading the old caches/BLAS buffers being dropped below.
        if (!waitForGpu()) {
            return fail("GPU wait before committing the update failed");
        }
        // The GPU now holds the additions; commit the new resources to the state.
        std::size_t uploadedImages = 0;
        if (!newEnvValid.empty()) {
            state.envCubeValid.insert(state.envCubeValid.end(), newEnvValid.begin(), newEnvValid.end());
        }
        if (newImageCount > 0) {
            state.images.resize(newImages);
            for (std::size_t k = 0; k < newImageCount; ++k) {
                if (newTextures[k]) {
                    state.images[oldImages + k] = std::move(newTextures[k]);
                    ++uploadedImages;
                }
            }
            state.imagesUploaded += uploadedImages;
            state.appearanceGeneration += 1;
        }
        state.vertexBytesUsed += addVertexBytes;
        state.indexBytesUsed += addIndexBytes;
        if (createSkinBuffer) {
            state.skinBuffer = newSkinBuffer;
            state.skinCapacityBytes = newSkinCapacity;
            state.skinBytes = 0;
            state.skinView = {state.skinBuffer->GetGPUVirtualAddress(), 0, kSkinBytes};
        }
        if (createMorphBuffer) {
            state.morphBuffer = newMorphBuffer;
            state.morphCapacityBytes = newMorphCapacity;
            state.morphBytes = 0;
        }
        if (!add.morphs.empty()) {
            state.morphCpu.insert(state.morphCpu.end(), add.morphs.begin(), add.morphs.end());
            state.morphBytes += addMorphBytes;
        }
        state.skinBytes += addSkinBytes;
        state.vertexView.SizeInBytes = static_cast<UINT>(state.vertexBytesUsed);
        state.indexView.SizeInBytes = static_cast<UINT>(state.indexBytesUsed);
        if (state.skinBytes > 0) {
            state.skinView.SizeInBytes = static_cast<UINT>(state.skinBytes);
        }

        if (!cutoutsSame) {
            // Merge the wanted list, moving the kept old cut-out pixels and copying the new ones.
            std::unordered_map<int, ImageBytes> oldCutouts;
            for (auto& entry : state.cutoutImages) {
                oldCutouts.emplace(entry.first, std::move(entry.second));
            }
            state.cutoutImages.clear();
            state.cutoutImages.reserve(desiredCutouts.size());
            for (const int index : desiredCutouts) {
                if (static_cast<std::size_t>(index) < oldImages) {
                    const auto it = oldCutouts.find(index);
                    if (it != oldCutouts.end()) {
                        state.cutoutImages.emplace_back(index, std::move(it->second));
                    }
                } else {
                    state.cutoutImages.emplace_back(index, newPixels[static_cast<std::size_t>(index) - oldImages]);
                }
            }
            cutoutArray.Reset();
            cutoutSliceOf.clear();
            cutoutSlices = 0;
            cutoutsTried = false;
            tlasValid = false;  // the draw table's cut-out slices changed
        }

        // Apply packed meshes to the scene's mesh table. Replaced primitives lose their cached
        // BLASes, CPU skin copies and dynamic skinned BLASes before their storage is overwritten;
        // appended meshes keep every existing primitive's address (each GpuMesh owns its own
        // primitive vector). Deformable CPU copies of the new primitives are registered from the
        // packed scratch data before it is released.
        state.meshes.reserve(newCount);
        std::size_t addedMeshes = 0, replacedMeshes = 0;
        const auto registerSkinned = [&](std::size_t slot) {
            for (GpuPrimitive& p : state.meshes[slot].primitives) {
                if (!p.skinned) {
                    continue;
                }
                const std::size_t localVertex = static_cast<std::size_t>(p.firstVertex - baseVertex);
                const std::size_t localSkin = static_cast<std::size_t>(p.firstSkin - baseSkin);
                SceneState::SkinnedPrimCpu cpu;
                cpu.vertices.resize(static_cast<std::size_t>(p.vertices) * 6);
                for (std::uint32_t v = 0; v < p.vertices; ++v) {
                    const float* src = &add.vertices[(localVertex + v) * kVertexFloats];
                    float* dst = &cpu.vertices[static_cast<std::size_t>(v) * 6];
                    dst[0] = src[0];
                    dst[1] = src[1];
                    dst[2] = src[2];
                    dst[3] = src[3];
                    dst[4] = src[4];
                    dst[5] = src[5];
                }
                cpu.skin.assign(add.skin.begin() + static_cast<std::ptrdiff_t>(localSkin),
                                add.skin.begin() + static_cast<std::ptrdiff_t>(localSkin + static_cast<std::size_t>(p.vertices) * kSkinBytes));
                state.skinnedCpu.emplace(&p, std::move(cpu));
            }
        };
        const auto dropMeshCaches = [&](std::size_t slot) {
            for (GpuPrimitive& p : state.meshes[slot].primitives) {
                state.blas.erase(&p);
                state.skinnedCpu.erase(&p);
                for (auto it = skinnedBlas.begin(); it != skinnedBlas.end();) {
                    it = it->first.primitive == &p ? skinnedBlas.erase(it) : std::next(it);
                }
            }
        };
        for (std::size_t j = 0; j < jobs.size(); ++j) {
            const MeshJob& job = jobs[j];
            if (job.replace) {
                dropMeshCaches(job.sceneIndex);
                state.primitives -= state.meshes[job.sceneIndex].primitives.size();
                for (const GpuPrimitive& p : state.meshes[job.sceneIndex].primitives) {
                    state.triangles -= p.count / 3;
                }
                state.meshes[job.sceneIndex] = std::move(packed[j]);
                state.primitives += state.meshes[job.sceneIndex].primitives.size();
                for (const GpuPrimitive& p : state.meshes[job.sceneIndex].primitives) {
                    state.triangles += p.count / 3;
                }
                registerSkinned(job.sceneIndex);
                ++replacedMeshes;
            } else {
                state.meshes.push_back(std::move(packed[j]));
                state.primitives += state.meshes.back().primitives.size();
                for (const GpuPrimitive& p : state.meshes.back().primitives) {
                    state.triangles += p.count / 3;
                }
                registerSkinned(state.meshes.size() - 1);
                ++addedMeshes;
            }
        }
        if (addedMeshes > 0) {
            state.meshGeneration += 1;
        }
        if (replacedMeshes > 0) {
            state.meshGeneration += 1;
        }
        state.geometryGeneration += 1;
        r.meshesChanged();  // visible-instance blocks in the frame plan depend on mesh bounds
        ++incrementalUpdates;
        incrementalMeshesAdded += addedMeshes;
        incrementalMeshesReplaced += replacedMeshes;
        incrementalImagesUploaded += uploadedImages;
        diag::info(std::format("dxr: incremental geometry update: +{} meshes, {} replaced; +{:.2f} MB vertices, +{:.2f} MB indices, +{} images, "
                               "cut-outs {}; generation geometry {} mesh {} appearance {} (update #{})",
                               addedMeshes, replacedMeshes, static_cast<double>(addVertexBytes) / 1.0e6, static_cast<double>(addIndexBytes) / 1.0e6,
                               uploadedImages, cutoutsSame ? "unchanged" : "refreshed", state.geometryGeneration, state.meshGeneration,
                               state.appearanceGeneration, incrementalUpdates));
        prebuildCasterBlas(r);
        return true;
    }

    // M8-C: geometry-only compaction. Replaced meshes leave dead ranges in the shared vertex/index
    // buffers because existing primitives keep their addresses; once the reserved room is used up
    // the dead ranges are dropped by repacking every live mesh into new, freshly reserved buffers.
    // Images, cut-outs, terrain, surroundings and the skinned CPU copies are re-registered from the
    // packed data; static BLASes are rebuilt against the new addresses. Falls back (returns false)
    // when something else than geometry changed, leaving the state untouched for a full rebuild.
    bool compactGeometry(NativeDxrRenderer& r, const scene::Scene& scene) {
        if (!r.scene_ || lost || !device || !queue) {
            return false;
        }
        SceneState& state = *r.scene_;
        auto fail = [this](const char* why) {
            incrementalFailReason = why;
            return false;
        };
        if (!state.uploaded || !state.vertexBuffer || !state.indexBuffer) {
            return fail("compaction: state not ready");
        }
        const scene::PaintedTerrain* terrainNow = scene.terrain ? &*scene.terrain : nullptr;
        if (terrainNow != state.sceneTerrainSeen) {
            return fail("compaction: terrain object changed");
        }
        if (scene.images.size() != state.images.size()) {
            return fail("compaction: image count changed");
        }
        if (scene.envCubes.size() != state.envCubeValid.size()) {
            return fail("compaction: env-cube count changed");
        }
        MeshData data;
        std::vector<GpuMesh> meshes;
        meshes.reserve(scene.meshes.size());
        for (const auto& mesh : scene.meshes) {
            meshes.push_back(packMesh(mesh, scene.materials, 0, data));
        }
        if (data.tooBig) {
            return fail("compaction: packed scene exceeds 32-bit buffers");
        }
        const std::size_t vertexBytes = data.vertices.size() * sizeof(float);
        const std::size_t indexBytes = data.indices.size() * sizeof(std::uint32_t);
        const std::size_t skinBytes = data.skin.size();
        const std::size_t morphBytes = data.morphs.size() * sizeof(float);
        if (vertexBytes == 0 || indexBytes == 0) {
            return fail("compaction: scene has no geometry");
        }
        const std::size_t vertexCapacity = geometryBufferCapacity(vertexBytes);
        const std::size_t indexCapacity = geometryBufferCapacity(indexBytes);
        const std::size_t skinCapacity = skinBytes > 0 ? geometryBufferCapacity(skinBytes) : 0;
        const std::size_t morphCapacity = morphBytes > 0 ? geometryBufferCapacity(morphBytes) : 0;
        const std::uint64_t oldUsedV = state.vertexBytesUsed, oldUsedI = state.indexBytesUsed;
        const std::uint64_t oldUsedS = state.skinBytes, oldUsedM = state.morphBytes;
        // uploadBuffer waits for the GPU, so the old buffers stay valid until every new upload succeeded.
        ComPtr<ID3D12Resource> vb = uploadBuffer(data.vertices.data(), vertexBytes, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                                                 "compacted scene vertex buffer", vertexCapacity);
        if (!vb) {
            return fail("compaction: vertex buffer upload failed");
        }
        ComPtr<ID3D12Resource> ib = uploadBuffer(data.indices.data(), indexBytes, D3D12_RESOURCE_STATE_INDEX_BUFFER,
                                                 "compacted scene index buffer", indexCapacity);
        if (!ib) {
            return fail("compaction: index buffer upload failed");
        }
        ComPtr<ID3D12Resource> sb;
        if (skinBytes > 0) {
            sb = uploadBuffer(data.skin.data(), skinBytes, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, "compacted scene skin buffer",
                              skinCapacity);
            if (!sb) {
                return fail("compaction: skin buffer upload failed");
            }
        }
        ComPtr<ID3D12Resource> mb;
        if (morphBytes > 0) {
            mb = uploadBuffer(data.morphs.data(), morphBytes, D3D12_RESOURCE_STATE_GENERIC_READ, "compacted scene morph buffer", morphCapacity);
            if (!mb) {
                return fail("compaction: morph buffer upload failed");
            }
        }
        if (!waitForGpu()) {
            return fail("compaction: GPU wait failed");
        }
        // The GPU is idle on the old buffers: commit the freshly packed scene.
        state.meshes = std::move(meshes);
        state.vertexBuffer = vb;
        state.indexBuffer = ib;
        state.vertexBytesUsed = vertexBytes;
        state.indexBytesUsed = indexBytes;
        state.vertexCapacityBytes = vertexCapacity;
        state.indexCapacityBytes = indexCapacity;
        state.vertexView = {vb->GetGPUVirtualAddress(), static_cast<UINT>(vertexBytes), kVertexFloats * sizeof(float)};
        state.indexView = {ib->GetGPUVirtualAddress(), static_cast<UINT>(indexBytes), DXGI_FORMAT_R32_UINT};
        state.skinBuffer = sb;
        state.skinBytes = skinBytes;
        state.skinCapacityBytes = skinCapacity;
        state.skinView = sb ? D3D12_VERTEX_BUFFER_VIEW{sb->GetGPUVirtualAddress(), static_cast<UINT>(skinBytes), kSkinBytes}
                            : D3D12_VERTEX_BUFFER_VIEW{};
        state.morphBuffer = mb;
        state.morphBytes = morphBytes;
        state.morphCapacityBytes = morphCapacity;
        state.morphCpu = std::move(data.morphs);
        // Every static BLAS pointed into the old buffers; the skinned CPU copies and dynamic BLASes
        // were keyed by the old primitives' addresses. All are rebuilt from the new mesh table.
        state.blas.clear();
        state.blasBuilt = 0;
        state.blasBytes = 0;
        skinnedBlas.clear();
        nextSkinnedVertexSlot = 0;
        state.skinnedCpu.clear();
        state.primitives = 0;
        state.triangles = 0;
        for (GpuMesh& mesh : state.meshes) {
            state.primitives += mesh.primitives.size();
            for (GpuPrimitive& p : mesh.primitives) {
                state.triangles += p.count / 3;
                if (!p.skinned) {
                    continue;
                }
                SceneState::SkinnedPrimCpu cpu;
                cpu.vertices.resize(static_cast<std::size_t>(p.vertices) * 6);
                for (std::uint32_t v = 0; v < p.vertices; ++v) {
                    const float* src = &data.vertices[(static_cast<std::size_t>(p.firstVertex) + v) * kVertexFloats];
                    float* dst = &cpu.vertices[static_cast<std::size_t>(v) * 6];
                    std::copy_n(src, 6, dst);
                }
                const std::size_t skinAt = static_cast<std::size_t>(p.firstSkin);
                if (skinAt + static_cast<std::size_t>(p.vertices) * kSkinBytes <= data.skin.size()) {
                    cpu.skin.assign(data.skin.begin() + static_cast<std::ptrdiff_t>(skinAt),
                                    data.skin.begin() + static_cast<std::ptrdiff_t>(skinAt + static_cast<std::size_t>(p.vertices) * kSkinBytes));
                }
                state.skinnedCpu.emplace(&p, std::move(cpu));
            }
        }
        state.geometryGeneration += 1;
        state.meshGeneration += 1;
        tlasValid = false;
        sunTlasDirty = true;
        r.meshesChanged();
        ++geometryCompactions;
        diag::info(std::format("dxr: geometry compaction #{}: {} meshes repacked into {:.2f} MB vertices + {:.2f} MB indices (was {:.2f} + {:.2f} MB with dead ranges), "
                               "skin {:.2f} -> {:.2f} MB, morph {:.2f} -> {:.2f} MB; static BLASes rebuilt; images, cut-outs, terrain and surroundings untouched; "
                               "generation geometry {} mesh {}",
                               geometryCompactions, state.meshes.size(), static_cast<double>(vertexBytes) / 1.0e6, static_cast<double>(indexBytes) / 1.0e6,
                               static_cast<double>(oldUsedV) / 1.0e6, static_cast<double>(oldUsedI) / 1.0e6, static_cast<double>(oldUsedS) / 1.0e6,
                               static_cast<double>(skinBytes) / 1.0e6, static_cast<double>(oldUsedM) / 1.0e6, static_cast<double>(morphBytes) / 1.0e6,
                               state.geometryGeneration, state.meshGeneration));
        prebuildCasterBlas(r);
        return true;
    }

    // M8-C C1 remainder: incremental surroundings refresh. setSurroundings replaces the lot's
    // surroundings (terrain paints, roads, water sheet, lot imposters, sea haze) on the same terrain
    // object. Everything terrain-related is repacked and uploaded again here; the scene's mesh
    // geometry buffers, images, static mesh BLASes and skinned ray state are left untouched.
    bool refreshSurroundings(NativeDxrRenderer& r, const scene::Scene& scene) {
        if (!r.scene_ || lost || !device || !queue) {
            return false;
        }
        SceneState& state = *r.scene_;
        auto fail = [this](const char* why) {
            incrementalFailReason = why;
            return false;
        };
        const scene::PaintedTerrain* t = scene.terrain ? &*scene.terrain : nullptr;
        // A lot view can carry a terrain object whose painted grid produced no terrain pass (terrain
        // no), yet whose neighbours' lot imposters are still drawn; the refresh is valid for it too.
        if (!state.uploaded || t == nullptr || t != state.sceneTerrainSeen) {
            return fail("surroundings: state not ready or terrain object changed");
        }
        if (scene.meshes.size() != state.meshes.size() || scene.images.size() != state.images.size() ||
            scene.envCubes.size() != state.envCubeValid.size()) {
            return fail("surroundings: mesh/image/env-cube counts differ");
        }
        if (!waitForGpu()) {
            return fail("surroundings: GPU wait failed");
        }
        // Drop the old terrain resources and their BLASes first; the wait above makes that safe.
        state.terrainBlasBuffer.Reset();
        state.terrainBlasAddress = 0;
        state.terrainBlasTried = false;
        state.roadBlasBuffer.Reset();
        state.roadBlasAddress = 0;
        state.roadBlasTried = false;
        state.imposterBlasBuffer.Reset();
        state.imposterBlasAddress = 0;
        state.imposterBlasTried = false;
        state.terrainVertexBuffer.Reset();
        state.terrainIndexBuffer.Reset();
        state.terrainVertexView = {};
        state.terrainIndexView = {};
        state.terrainIndexCount = 0;
        state.terrainPaintsTex.Reset();
        state.terrainAlphasTex.Reset();
        state.terrainCellsTex.Reset();
        state.terrainLightTex.Reset();
        state.terrainGradientTex.Reset();
        state.terrainVertices.clear();
        state.terrainIndices.clear();
        state.roadVertexBuffer.Reset();
        state.roadIndexBuffer.Reset();
        state.roadTexturesTex.Reset();
        state.roadVertexView = {};
        state.roadIndexView = {};
        state.roadIndexCount = 0;
        state.roadVertexCount = 0;
        state.roadVertices.clear();
        state.roadIndices.clear();
        state.imposterTextures.clear();
        state.imposterDraws.clear();
        state.imposterVertices.clear();
        state.imposterIndices.clear();
        state.imposterVertexBuffer.Reset();
        state.imposterIndexBuffer.Reset();
        state.imposterVertexView = {};
        state.imposterIndexView = {};
        state.imposterVertexCount = 0;
        state.imposterIndexCount = 0;
        state.waterSheetVertexBuffer.Reset();
        state.waterSheetIndexBuffer.Reset();
        state.waterSheetVertexView = {};
        state.waterSheetIndexView = {};
        state.waterSheetIndexCount = 0;
        state.waterSheetVertices.clear();
        state.waterSheetIndices.clear();
        packTerrainData(scene, state);
        if (!uploadTerrainData(state)) {
            return fail("surroundings: terrain upload failed");
        }
        state.surroundingsGeneration += 1;
        tlasValid = false;  // the GI ray scene's stand-ins (terrain, roads, imposters) now point at new BLASes
        ++incrementalSurroundingsRefreshes;
        diag::info(std::format("dxr: incremental surroundings refresh: terrain {} ({} layers, {} indices), roads {} quads, water sheet {} quads, {} lot imposter parts "
                               "({} imposter textures), sea haze {}; scene geometry, images and static mesh BLASes untouched; generation surroundings {} (refresh #{})",
                               state.hasTerrain ? "yes" : "no", state.terrainPaints, state.terrainIndexCount, state.roadIndexCount / 6,
                               state.hasWaterSheet ? state.waterSheetIndexCount / 6 : 0u, state.imposterDraws.size(), state.imposterTextures.size(),
                               state.terrainUniforms.seaHaze > 1.5f ? "on" : "off", state.surroundingsGeneration, incrementalSurroundingsRefreshes));
        return true;
    }

    // Room for `draws` draws' constants in the mapped upload buffer.
    bool ensureDrawConstants(std::size_t draws) {
        const UINT64 needed = static_cast<UINT64>(draws) * kDrawConstantStride;
        if (drawConstants && needed <= drawConstantsCapacity) {
            return true;
        }
        if (drawConstants) {
            if (!waitForGpu()) {
                return false;
            }
            drawConstants.Reset();
            drawConstantsMapped = nullptr;
            drawConstantsCapacity = 0;
        }
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = needed;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc = {1, 0};
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                     IID_PPV_ARGS(&drawConstants));
        if (FAILED(hr)) {
            diag::error(std::format("dxr: making the draw constant buffer ({} bytes) failed ({})", needed, hrText(hr)));
            return false;
        }
        hr = drawConstants->Map(0, nullptr, reinterpret_cast<void**>(&drawConstantsMapped));
        if (FAILED(hr)) {
            diag::error(std::format("dxr: mapping the draw constant buffer failed ({})", hrText(hr)));
            drawConstants.Reset();
            return false;
        }
        drawConstantsCapacity = needed;
        return true;
    }

    // The swapchain-sized reversed-Z depth buffer, made again when the window size changes.
    bool ensureWindowDepth() {
        if (windowDepth && windowDepthWidth == width && windowDepthHeight == height) {
            return true;
        }
        if (!waitForGpu()) {
            return false;
        }
        windowDepth.Reset();
        windowDepthWidth = 0;
        windowDepthHeight = 0;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_D32_FLOAT;
        desc.SampleDesc = {1, 0};
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE clear{};
        clear.Format = DXGI_FORMAT_D32_FLOAT;
        clear.DepthStencil = {0.0f, 0};
        const HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, &clear,
                                                           IID_PPV_ARGS(&windowDepth));
        if (FAILED(hr)) {
            diag::error(std::format("dxr: making the {}x{} depth buffer failed ({})", width, height, hrText(hr)));
            return false;
        }
        device->CreateDepthStencilView(windowDepth.Get(), nullptr, dsvHeap->GetCPUDescriptorHandleForHeapStart());
        windowDepthWidth = width;
        windowDepthHeight = height;
        return true;
    }

    // T19: draws one half of the lot imposters through the game's imposter shader: `building` false
    // for the ground parts (the terrain light map at mode 0, then the lot's terrain picture at mode 1),
    // true for the buildings' walls (mode 1, alpha above 64, premultiplied, depth write), object
    // slices (mode 1, alpha above 127) and roofs (mode 2, opaque, two-sided). `srvBase` is where this
    // frame's imposter texture descriptors start.
    void drawImposterParts(NativeDxrRenderer& r, ID3D12GraphicsCommandList* cmd, const Mat4& viewProjection, bool building, UINT srvBase) {
        const SceneState& s = *r.scene_;
        cmd->SetGraphicsRootSignature(imposterRootSignature.Get());
        cmd->SetGraphicsRoot32BitConstants(0, 16, viewProjection.m.data(), 0);
        cmd->IASetVertexBuffers(0, 1, &s.imposterVertexView);
        cmd->IASetIndexBuffer(&s.imposterIndexView);
        cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const float light[3] = {r.imposterLight_[0], r.imposterLight_[1], r.imposterLight_[2]};
        const auto drawPart = [&](ID3D12PipelineState* pso, const SceneState::ImposterDraw& d, UINT textureSlot, float cutoff, float mode, float alpha,
                                  UINT samplerSlot) {
            if (!pso) {
                return;
            }
            cmd->SetPipelineState(pso);
            const float u[12] = {d.tint[0], d.tint[1], d.tint[2], cutoff, mode, light[0], light[1], light[2], alpha, 0.0f, 0.0f, 0.0f};
            cmd->SetGraphicsRoot32BitConstants(1, 12, u, 0);
            cmd->SetGraphicsRootDescriptorTable(2, srvGpu(textureSlot));
            cmd->SetGraphicsRootDescriptorTable(3, srvGpu(textureSlot));
            cmd->SetGraphicsRootDescriptorTable(4, samplerGpu(samplerSlot));
            cmd->DrawIndexedInstanced(d.indexCount, 1, d.firstIndex, d.vertexOffset, 0);
        };
        if (!building) {
            for (const SceneState::ImposterDraw& d : s.imposterDraws) {
                if (d.kind != 0 || r.imposterLeftOut(d.lot)) {
                    continue;
                }
                if (d.lightMap >= 0) {
                    drawPart(imposterLightPipeline.Get(), d, srvBase + static_cast<UINT>(d.lightMap), 0.0f, 0.0f, 1.0f, 0);
                }
                drawPart(imposterTerrainPipeline.Get(), d, srvBase + d.texture, 0.0f, 1.0f, 1.0f, 0);
            }
            return;
        }
        for (const SceneState::ImposterDraw& d : s.imposterDraws) {
            if (d.kind == 0 || r.imposterLeftOut(d.lot)) {
                continue;
            }
            const float alpha = r.imposterAlpha(d.lot);
            const UINT texture = srvBase + d.texture;
            switch (d.kind) {
            case 1:  // wall
                drawPart(alpha < 1.0f ? imposterFadedWallPipeline.Get() : imposterWallPipeline.Get(), d, texture, 64.0f / 255.0f, 1.0f, alpha, 2);
                break;
            case 2:  // object slice: keeps its blend and depth write as it fades
                drawPart(imposterWallPipeline.Get(), d, texture, 127.0f / 255.0f, 1.0f, alpha, 2);
                break;
            case 3:  // roof
                drawPart(alpha < 1.0f ? imposterFadedRoofPipeline.Get() : imposterRoofPipeline.Get(), d, texture, -1.0f, 2.0f, alpha, 1);
                break;
            default:
                break;
            }
        }
    }

    // T19: the neighborhood roads: one draw of all the road quads with the road texture array (t0)
    // and the terrain light map (t1), blended over the terrain.
    void drawRoads(NativeDxrRenderer& r, ID3D12GraphicsCommandList* cmd, const Mat4& viewProjection, bool sunOn) {
        const SceneState& s = *r.scene_;
        const bool aoOn = giAoSrvValid && aoStrength > 0.0f;
        cmd->SetGraphicsRootSignature(roadRootSignature.Get());
        cmd->SetPipelineState(roadPipeline.Get());
        cmd->SetGraphicsRoot32BitConstants(0, 16, viewProjection.m.data(), 0);
        const float road[4] = {s.roadLightMapSize, 0.0f, 0.0f, 0.0f};
        cmd->SetGraphicsRoot32BitConstants(1, 4, road, 0);
        cmd->SetGraphicsRootDescriptorTable(2, srvGpu(kSrvRoads));
        cmd->SetGraphicsRootDescriptorTable(3, samplerGpu(0));
        // P0.3 native receiver visibility: AO buffer, sun mask and their constants.
        cmd->SetGraphicsRootDescriptorTable(4, srvGpu(aoOn ? kSrvAo : kSrvWhite));
        cmd->SetGraphicsRootDescriptorTable(5, srvGpu(sunOn ? kSrvSunMask : kSrvWhite));
        const float vis[4] = {aoOn ? aoStrength : 0.0f, aoHalf ? 1.0f : 0.0f, sunOn ? 1.0f : 0.0f, 0.0f};
        cmd->SetGraphicsRoot32BitConstants(6, 4, vis, 0);
        cmd->IASetVertexBuffers(0, 1, &s.roadVertexView);
        cmd->IASetIndexBuffer(&s.roadIndexView);
        cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmd->DrawIndexedInstanced(s.roadIndexCount, 1, 0, 0, 0);
    }

    // P0.3 receivers: draws terrain and roads depth-only into the frame's depth buffer before the
    // sun and AO ray passes, so those passes see the raster-only ground and roads. Their final draws
    // (dxr_terrain.frag / dxr_road.frag) sample the resulting AO buffer and sun mask. The bound
    // visibility constants are zero here: nothing is shaded in this pass.
    void recordReceiverDepth(NativeDxrRenderer& r, ID3D12GraphicsCommandList* cmd, const Mat4& viewProjection) {
        SceneState& s = *r.scene_;
        const float vis[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        if (terrainDepthPipeline && s.hasTerrain && s.terrainIndexCount > 0 && s.terrainIndexBuffer && s.terrainVertexBuffer) {
            TerrainUniforms tu = s.terrainUniforms;
            if (r.terrainTiles_ > 0) {
                tu.textureRepeat = r.terrainTiles_;
                tu.breakTiling = 1.0f;
            }
            tu.reflected = 0.0f;
            cmd->SetGraphicsRootSignature(terrainRootSignature.Get());
            cmd->SetPipelineState(terrainDepthPipeline.Get());
            cmd->SetGraphicsRoot32BitConstants(0, 16, viewProjection.m.data(), 0);
            cmd->SetGraphicsRoot32BitConstants(1, 20, &tu, 0);
            cmd->SetGraphicsRootDescriptorTable(2, srvGpu(kSrvTerrain));
            cmd->SetGraphicsRootDescriptorTable(3, samplerGpu(kSamplerTerrain));
            cmd->SetGraphicsRootDescriptorTable(4, srvGpu(kSrvWhite));
            cmd->SetGraphicsRootDescriptorTable(5, srvGpu(kSrvWhite));
            cmd->SetGraphicsRoot32BitConstants(6, 4, vis, 0);
            cmd->IASetVertexBuffers(0, 1, &s.terrainVertexView);
            cmd->IASetIndexBuffer(&s.terrainIndexView);
            cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            cmd->DrawIndexedInstanced(s.terrainIndexCount, 1, 0, 0, 0);
        }
        if (roadDepthPipeline && s.hasRoads && s.roadIndexCount > 0 && s.roadVertexBuffer && s.roadTexturesTex) {
            cmd->SetGraphicsRootSignature(roadRootSignature.Get());
            cmd->SetPipelineState(roadDepthPipeline.Get());
            cmd->SetGraphicsRoot32BitConstants(0, 16, viewProjection.m.data(), 0);
            const float road[4] = {s.roadLightMapSize, 0.0f, 0.0f, 0.0f};
            cmd->SetGraphicsRoot32BitConstants(1, 4, road, 0);
            cmd->SetGraphicsRootDescriptorTable(2, srvGpu(kSrvRoads));
            cmd->SetGraphicsRootDescriptorTable(3, samplerGpu(0));
            cmd->SetGraphicsRootDescriptorTable(4, srvGpu(kSrvWhite));
            cmd->SetGraphicsRootDescriptorTable(5, srvGpu(kSrvWhite));
            cmd->SetGraphicsRoot32BitConstants(6, 4, vis, 0);
            cmd->IASetVertexBuffers(0, 1, &s.roadVertexView);
            cmd->IASetIndexBuffer(&s.roadIndexView);
            cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            cmd->DrawIndexedInstanced(s.roadIndexCount, 1, 0, 0, 0);
        }
    }

    // Records one complete frame into `cmd`: the clear, the sky, the frame plan's opaque list, the
    // terrain, the layered list, then the UI sprites (or the diagnostic pattern when there is
    // neither a scene to draw nor a sprite to show).
    // P0 bug fix: copies this frame's joint matrices and morph weights (RendererState::jointData_) into
    // the mapped upload buffer the skinned vertex shader reads. Grown only when the table needs more
    // room; a small zeroed buffer exists even without any posed instance.
    bool updateJointBuffer(NativeDxrRenderer& r) {
        const std::size_t bytes = std::max<std::size_t>(r.jointData_.size(), 64) * sizeof(float);
        if (!jointGpuBuffer || jointGpuBytes < bytes) {
            jointGpuBuffer.Reset();
            jointGpuMapped = nullptr;
            if (!makeMappedUpload(bytes, jointGpuBuffer, reinterpret_cast<void**>(&jointGpuMapped), "skin joints")) {
                jointGpuBytes = 0;
                return false;
            }
            jointGpuBytes = bytes;
            std::memset(jointGpuMapped, 0, jointGpuBytes);
        }
        if (!r.jointData_.empty()) {
            std::memcpy(jointGpuMapped, r.jointData_.data(), r.jointData_.size() * sizeof(float));
        }
        return true;
    }

    void recordFrame(NativeDxrRenderer& r, ID3D12GraphicsCommandList* cmd, D3D12_CPU_DESCRIPTOR_HANDLE rtv, ID3D12Resource* colour,
                     D3D12_CPU_DESCRIPTOR_HANDLE dsv, ID3D12Resource* depth, UINT w, UINT h, const Camera& camera) {
        (void)updateJointBuffer(r);
        // M8-F: an instance-only picture (family cloud, portraits, Sim thumbnails) draws just the
        // shown instances over a transparent clear: no sky, terrain, roads, water sheet, ray passes
        // or sprites. The game's transient picture state (instancesOnly_/ownLights_/objectLighting_/
        // gameAlpha_) is set by drawInstancesToImage around this call.
        const bool pictures = r.instancesOnly_;
        const float clear[4] = {pictures ? 0.0f : r.clear_[0], pictures ? 0.0f : r.clear_[1], pictures ? 0.0f : r.clear_[2],
                                pictures ? 0.0f : 1.0f};
        cmd->ClearRenderTargetView(rtv, clear, 0, nullptr);
        cmd->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, nullptr);
        D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<FLOAT>(w), static_cast<FLOAT>(h), 0.0f, 1.0f};
        D3D12_RECT scissor{0, 0, static_cast<LONG>(w), static_cast<LONG>(h)};
        cmd->RSSetViewports(1, &viewport);
        cmd->RSSetScissorRects(1, &scissor);

        const bool hasScene = scenePipelines[0][0] && r.scene_ && !r.scene_->meshes.empty() && r.scene_->indexBuffer != nullptr;
        stamp(cmd, 0);
        const bool drawScene3D = hasScene && (r.drawScene_ || r.instancesOnly_);
        const bool haveSprites = !pictures && !r.sprites_.empty();
        if (!drawScene3D && !haveSprites) {
            // Nothing to draw: the diagnostic pattern keeps a visible, verifiable image.
            cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            cmd->SetGraphicsRootSignature(rootSignature.Get());
            cmd->SetPipelineState(pipeline.Get());
            const FLOAT targetSize[2] = {static_cast<FLOAT>(w), static_cast<FLOAT>(h)};
            cmd->SetGraphicsRoot32BitConstants(0, 2, targetSize, 0);
            cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            cmd->DrawInstanced(3, 1, 0, 0);
            return;
        }
        cmd->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
        ID3D12DescriptorHeap* heaps[] = {srvHeap.Get(), samplerHeap.Get()};
        cmd->SetDescriptorHeaps(2, heaps);

        std::size_t draws = 0, skippedBlended = 0;
        std::size_t waterPond = 0, waterPool = 0, waterSea = 0;
        std::uint64_t triangles = 0;
        bool drewSky = false, drewTerrain = false, drewSun = false, drewGi = false, drewAo = false;
        if (drawScene3D) {
            const FrameView view = FrameView::make(camera, w, h);
            FramePlan::refreshInstanceBlocks(r, r);
            FramePlan::refreshSkinBoxes(r, r.scene_->meshes);
            // M5.8: ray-traced sun shadows in the lighting state the SDL renderer's sun map uses
            // (Shadows::sunLight, --sun-shadows). The casters are FramePlan's sun casters: the same
            // set of draws the SDL sun map holds.
            thread_local std::vector<Draw> casters;
            casters.clear();
            std::optional<SunView> sunView;
            bool sunOn = false;
            if (!pictures && sunState && sceneDepthOnly && list4 && r.shadows_.sunLight && camera.orthographic[1] <= camera.orthographic[0]) {
                sunView = FramePlan::lotSunView(r, r);
                if (sunView) {
                    FramePlan::sunCasters(r, r, sunView->clip, casters);
                    sunOn = !casters.empty();
                }
            }
            r.sunSeen_ = sunOn;
            if (!pictures && hasSky && camera.orthographic[1] <= camera.orthographic[0]) {
                cmd->SetGraphicsRootSignature(skyRootSignature.Get());
                cmd->SetPipelineState(skyPipeline.Get());
                const auto sky = skyCamera(view, 1.0f);
                cmd->SetGraphicsRoot32BitConstants(0, 12, sky.data(), 0);
                cmd->SetGraphicsRootDescriptorTable(1, srvGpu(kSrvSky));
                cmd->SetGraphicsRootDescriptorTable(2, samplerGpu(0));
                cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                cmd->DrawInstanced(3, 1, 0, 0);
                drewSky = true;
            }
            thread_local std::vector<Draw> opaque, layers, blended;
            opaque.clear();
            layers.clear();
            blended.clear();
            FramePlan::collectDraws(r, r, view, opaque, layers, blended);
            // T14: pond and pool water surfaces are drawn natively with their own shaders and the
            // shared ray path; the sea (neighborhood / lot skirt) and water drawables missing their
            // ripple or bump images are skipped, as the SDL renderer skips them too.
            const auto skipped = [&](const Draw& d) {
                return d.material && (d.material->pondWater || d.material->poolSurface || d.material->skirtSea) &&
                       Impl::waterKind(r, d) == 0;
            };
            skippedBlended = 0;
            for (const Draw& d : blended) {
                if (skipped(d)) {
                    ++skippedBlended;
                }
            }
            const std::size_t total = opaque.size() + layers.size() + blended.size();
            // T19: the neighborhood water sheet, when the scene has one and the water pipelines exist.
            const bool sheetOn = !pictures && r.scene_ && r.scene_->hasWaterSheet && r.scene_->waterSheetVertexBuffer && r.scene_->waterSheetIndexBuffer &&
                                 r.scene_->waterSheetIndexCount > 0 && waterPondPipeline && waterGbufferPipeline;
            const std::size_t drawRows = total + (sheetOn ? 1 : 0);  // the sheet's constants come last
            const bool constantsOk = drawRows == 0 || ensureDrawConstants(drawRows);
            const UINT spriteRuns = haveSprites ? static_cast<UINT>(r.sprites_.size()) : 0;
            const UINT imposterSlots = r.scene_ ? static_cast<UINT>(r.scene_->imposterTextures.size()) : 0u;
            const UINT dynamicNeeded = kSrvDynamicBase + static_cast<UINT>(kSrvPerDraw * total) + spriteRuns + 2;
            // T19: this frame's lot imposter texture descriptors sit right after the dynamic slots.
            const UINT imposterSrvBase = dynamicNeeded;
            const bool srvOk = ensureSrvCapacity(r, dynamicNeeded + imposterSlots);
            if (srvOk) {
                fillGiTextureSrvs(&r);  // M8-D: keep the ray-hit texture table current
            }
            if (srvOk && imposterSlots > 0) {
                for (UINT i = 0; i < imposterSlots; ++i) {
                    ID3D12Resource* tex = r.scene_->imposterTextures[i] ? r.scene_->imposterTextures[i].Get() : whiteTexture.Get();
                    device->CreateShaderResourceView(tex, nullptr, srvCpu(imposterSrvBase + i));
                }
            }
            // The ray passes' resources are readied before the draw constants, so the material constants
            // say truthfully whether this frame's mask, AO and reflection textures are there. M6: when
            // sun shadows are off the ray instances are the opaque list's casts (for reflections/AO).
            const bool giPossible = !pictures && giState && sceneGbuffer && list4 && camera.orthographic[1] <= camera.orthographic[0];
            bool giOn = false;
            bool raysOk = false;
            if (sunOn || giPossible) {
                // P0.3 decoupling: the sun-caster list (`casters`) and the full GI scene list (`giDraws`)
                // are both handed to prepareRayScene, which packs them into one TLAS with instance
                // masks: sun rays see only casters, AO/reflection rays see the whole GI scene.
                thread_local std::vector<Draw> giDraws;
                giDraws.clear();
                if (giPossible) {
                    for (const Draw& d : opaque) {
                        if (!skipped(d)) {
                            giDraws.push_back(d);
                        }
                    }
                }
                if ((!casters.empty() || !giDraws.empty()) && constantsOk && srvOk && prepareRayScene(r, cmd, w, h, casters, giDraws)) {
                    raysOk = true;
                    giOn = giPossible && gbufferTarget && giRtvHeap;
                } else {
                    sunOn = false;
                    r.sunSeen_ = false;
                }
            }
            thread_local std::vector<UINT> drawSamplers;
            drawSamplers.clear();
            thread_local std::vector<WaterDraw> waterDraws;
            waterDraws.clear();
            // T18 lean: writes a dynamic descriptor slot only when its texture changed since the last
            // frame (on a static scene the per-draw descriptors are written once).
            const auto writeSrv = [&](UINT slot, ID3D12Resource* tex) {
                if (srvCache.size() <= slot) {
                    srvCache.resize(static_cast<std::size_t>(slot) + 1, nullptr);
                }
                if (srvCache[slot] != tex) {
                    device->CreateShaderResourceView(tex, nullptr, srvCpu(slot));
                    srvCache[slot] = tex;
                }
            };
            const auto writeList = [&](const std::vector<Draw>& list) {
                for (const Draw& d : list) {
                    if (skipped(d)) {
                        continue;
                    }
                    const std::size_t idx = drawSamplers.size();
                    const DrawUniforms u = FramePlan::uniformsFor(r, r, view, d, 0);
                    DxrMaterial mat{};
                    std::memcpy(mat.color, u.fragment.color, sizeof mat.color);
                    std::memcpy(mat.sunDirection, u.fragment.sunDirection, sizeof mat.sunDirection);
                    std::memcpy(mat.lightMap, u.fragment.lightMap, sizeof mat.lightMap);
                    std::memcpy(mat.uvTile, u.fragment.uvTile, sizeof mat.uvTile);
                    std::memcpy(mat.emissive, u.fragment.emissive, sizeof mat.emissive);
                    mat.extra[0] = u.fragment.cameraUp[3];
                    mat.extra[1] = u.fragment.cameraForward[3];
                    mat.extra[2] = u.fragment.hasTexture;
                    mat.extra[3] = u.fragment.alphaCutoff;
                    for (int k = 0; k < 3; ++k) {
                        std::memcpy(mat.pixelLightColors[k], u.fragment.pixelLightColors[k], sizeof mat.pixelLightColors[k]);
                    }
                    mat.extra2[0] = u.fragment.unlit;
                    mat.extra2[1] = u.fragment.alphaReplicate;
                    mat.extra2[2] = u.fragment.pixelLightCount;
                    mat.extra2[3] = u.fragment.normalMapped;
                    std::memcpy(mat.sunSplit, u.fragment.sunSplit, sizeof mat.sunSplit);
                    mat.sunWorld[0] = sunView ? sunView->toSun[0] : 0.0f;
                    mat.sunWorld[1] = sunView ? sunView->toSun[1] : 0.0f;
                    mat.sunWorld[2] = sunView ? sunView->toSun[2] : 1.0f;
                    mat.sunWorld[3] = sunOn ? 1.0f : 0.0f;
                    mat.wallMask[0] = u.fragment.wallMask[0];
                    mat.wallMask[1] = u.fragment.wallMask[1];
                    std::memcpy(mat.envCube, u.fragment.envCube, sizeof mat.envCube);
                    mat.gi[0] = giOn && aoStrength > 0.0f ? aoStrength : 0.0f;
                    mat.gi[1] = giOn ? 1.0f : 0.0f;
                    mat.gi[2] = giOn && d.material && d.material->mirror ? 1.0f : 0.0f;
                    // T17: the material's specular coefficient and power (what the vertex shader's
                    // per-vertex highlight is computed from), for the specular reflection category.
                    std::memcpy(mat.specular, u.vertex.frame.specular, sizeof mat.specular);
                    mat.aoInfo[0] = giWidth > 0 ? 1.0f / static_cast<float>(giWidth) : 0.0f;
                    mat.aoInfo[1] = giHeight > 0 ? 1.0f / static_cast<float>(giHeight) : 0.0f;
                    mat.aoInfo[2] = aoHalf ? 1.0f : 0.0f;
                    // T14: water surfaces pass the shared pond / pool uniforms to the water shaders
                    // (the material's raw colour is the pool's tint and murk; the pond takes the
                    // outdoors' texture light and moonlight, the pool the sun's colour and night scale,
                    // the camera's eye and the lot's time).
                    const int water = Impl::waterKind(r, d);
                    if (water == 0) {
                        // T20 (M7): the material's optional PBR metadata; faithful defaults (albedo 1,
                        // roughness 0, metallic 0, IOR 1.5, emission 1) when no sidecar names it.
                        const MaterialGpu& mg = materialGpuFor(d.material);
                        mat.pbr0[0] = mg.albedoMul[0];
                        mat.pbr0[1] = mg.albedoMul[1];
                        mat.pbr0[2] = mg.albedoMul[2];
                        mat.pbr0[3] = mg.roughness;
                        mat.pbr1[0] = mg.metallic;
                        mat.pbr1[1] = mg.ior;
                        mat.pbr1[2] = mg.emissionScale;
                        mat.pbr1[3] = 0.0f;
                        mat.pbr2[0] = mg.opacity;
                        mat.pbr2[1] = mg.cutoffOverride;
                        mat.pbr2[2] = 1.0f;
                        mat.pbr2[3] = 0.0f;
                        if (mg.cutoffOverride >= 0.0f) {
                            // The metadata's alpha-test cutoff replaces the material's: the scene shader
                            // and the G-buffer prepass both test alpha against extra.w, and a material
                            // that had no cut-out becomes alpha-tested.
                            mat.extra[3] = mg.cutoff;
                        }
                    }
                    if (water != 0) {
                        // The water shaders have their own model; identity metadata keeps the constants
                        // well-formed (IOR 1.5, not the zero-initialised 0 that would divide oddly).
                        mat.pbr0[0] = mat.pbr0[1] = mat.pbr0[2] = 1.0f;
                        mat.pbr0[3] = 0.0f;
                        mat.pbr1[0] = 0.0f;
                        mat.pbr1[1] = 1.5f;
                        mat.pbr1[2] = 1.0f;
                        mat.pbr1[3] = 0.0f;
                        mat.pbr2[0] = 1.0f;
                        mat.pbr2[1] = -1.0f;
                        mat.pbr2[2] = 1.0f;
                        mat.pbr2[3] = 0.0f;
                        std::memcpy(mat.color, d.material->color.data(), sizeof mat.color);
                        mat.waterMode[0] = static_cast<float>(water);
                        mat.waterMode[3] = 1.0f;
                        mat.waterView[0] = camera.eye[0];
                        mat.waterView[1] = camera.eye[1];
                        mat.waterView[2] = camera.eye[2];
                        if (water == 1) {
                            const PondUniforms wu = FramePlan::pondUniformsFor(r, view, d);
                            mat.waterMode[1] = wu.ripple[3] > 0.5f ? 1.0f : 0.0f;
                            std::memcpy(mat.waterLight, wu.light, sizeof mat.waterLight);
                            std::memcpy(mat.waterMoon, wu.moonlight, sizeof mat.waterMoon);
                            mat.waterView[3] = wu.ripple[0];
                            std::memcpy(mat.waterModel, wu.model, sizeof mat.waterModel);
                        } else if (water == 4) {
                            // T19: the lot skirt sea / pool-style sea takes the sea uniforms the SDL
                            // renderer's drawSkirtSea uses (its tint, mirror scale, opacity add and
                            // time), with the pool-style adjustments: a neighborhood's pool-style sea
                            // takes the hood scales (a lot's pool and pond their own), tint zeroed;
                            // a lot's pool in a pool-style sea takes the hood sea's scale.
                            const SeaUniforms wu = FramePlan::seaUniformsFor(r, view, d);
                            float tint[3] = {wu.tint[0], wu.tint[1], wu.tint[2]};
                            float scale[4] = {wu.scale[0], wu.scale[1], wu.scale[2], wu.scale[3]};
                            constexpr float kHoodSea[4] = {0.56f, 0.63f, 0.6f, -0.06f};
                            if (r.scene_->terrainPoolStyleSea) {
                                constexpr float kHoodPool[4] = {0.8f, 1.0f, 1.0f, 0.0f};
                                constexpr float kHoodPond[4] = {0.48f, 0.66f, 0.9f, 0.2f};
                                const bool pool = d.material && d.material->seaPoolWater;
                                const bool pond = !pool && d.instance && d.instance->name == scene::kNeighborhoodPondsName;
                                const float* chosen = pool ? kHoodPool : pond ? kHoodPond : kHoodSea;
                                std::copy(chosen, chosen + 4, scale);
                                tint[0] = tint[1] = tint[2] = 0.0f;
                            } else if (d.instance && d.instance->poolWater) {
                                std::copy(kHoodSea, kHoodSea + 4, scale);
                                tint[0] = tint[1] = tint[2] = 0.0f;
                            }
                            mat.waterLight[0] = tint[0];
                            mat.waterLight[1] = tint[1];
                            mat.waterLight[2] = tint[2];
                            mat.waterMoon[0] = scale[0];
                            mat.waterMoon[1] = scale[1];
                            mat.waterMoon[2] = scale[2];
                            mat.waterMoon[3] = scale[3];
                            mat.waterView[3] = wu.time[0];
                            std::memcpy(mat.waterModel, wu.model, sizeof mat.waterModel);
                        } else {
                            const PoolUniforms wu = FramePlan::poolUniformsFor(r, view, d);
                            mat.waterLight[0] = wu.lightColor[0];
                            mat.waterLight[1] = wu.lightColor[1];
                            mat.waterLight[2] = wu.lightColor[2];
                            mat.waterLight[3] = wu.night[0];
                            mat.waterMoon[0] = wu.light[0];
                            mat.waterMoon[1] = wu.light[1];
                            mat.waterMoon[2] = wu.light[2];
                            mat.waterView[3] = wu.time[0];
                            std::memcpy(mat.waterModel, wu.model, sizeof mat.waterModel);
                        }
                    }
                    const UINT64 offset = static_cast<UINT64>(idx) * kDrawConstantStride;
                    // The whole SkinnedUniforms (Frame plus jointBase/morphRow/eyes for skinned draws).
                    std::memcpy(drawConstantsMapped + offset, &u.vertex, sizeof(SkinnedUniforms));
                    std::memcpy(drawConstantsMapped + offset + kMaterialOffset, &mat, sizeof mat);
                    // This draw's own four descriptors: base, light map, normal map and wall mask
                    // (unique slots, since the GPU executes the list after all of it is recorded).
                    const UINT slot = kSrvDynamicBase + static_cast<UINT>(idx) * kSrvPerDraw;
                    if (water != 0) {
                        // Water: t0 = pond ripple 0, t2 = pond ripple 1 or the pool's bump map; the
                        // rest white, the repeat sampler pair.
                        const int first = water == 1 ? d.material->ripples[0] : -1;
                        const int bump = water == 1 ? d.material->ripples[1] : d.material->normalMap;
                        writeSrv(slot, first >= 0 ? textureFor({TextureRef::Kind::Image, first}, r) : whiteTexture.Get());
                        writeSrv(slot + 1, whiteTexture.Get());
                        writeSrv(slot + 2, bump >= 0 ? textureFor({TextureRef::Kind::Image, bump}, r) : whiteTexture.Get());
                        writeSrv(slot + 3, whiteTexture.Get());
                        drawSamplers.push_back(kSamplerPairRepeat);
                        waterDraws.push_back({static_cast<UINT>(idx), d.count(), d.firstIndex(), static_cast<INT>(d.primitive->firstVertex), nullptr,
                                              nullptr});
                        if (water == 1) {
                            ++waterPond;
                        } else if (water == 4) {
                            ++waterSea;
                        } else {
                            ++waterPool;
                        }
                    } else {
                        writeSrv(slot, textureFor(u.samplers[0].texture, r));
                        writeSrv(slot + 1, textureFor(u.samplers[1].texture, r));
                        writeSrv(slot + 2, textureFor(u.samplers[2].texture, r));
                        writeSrv(slot + 3, textureFor(u.samplers[6].texture, r));
                        drawSamplers.push_back(samplerPair(u.samplers[0].sampler));
                    }
                }
            };
            // The blend kind of a blended-list draw (see the PSO blend kinds): the material's alpha mode.
            const auto blendKind = [](const Draw& d) {
                const scene::Material* m = d.material;
                if (!m) {
                    return 1;
                }
                switch (m->alpha) {
                case scene::AlphaMode::Add: return 2;
                case scene::AlphaMode::Sum: return 3;
                case scene::AlphaMode::Brighten: return 4;
                default: break;
                }
                return (m->blendedHair || m->blendWritesDepth) ? 5 : 1;
            };
            std::size_t index = 0;
            const auto drawList = [&](const std::vector<Draw>& list, int blend) {
                if (list.empty()) {
                    return;
                }
                cmd->SetGraphicsRootSignature(sceneRootSignature.Get());
                cmd->IASetVertexBuffers(0, 1, &r.scene_->vertexView);
                cmd->IASetIndexBuffer(&r.scene_->indexView);
                cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                // Table 4: this frame's sun visibility (or the white stand-in when shadows are off).
                cmd->SetGraphicsRootDescriptorTable(4, srvGpu(sunOn ? kSrvSunMask : kSrvWhite));
                // Table 6: this frame's ray-traced ambient visibility (or the white stand-in when it wasn't computed).
                cmd->SetGraphicsRootDescriptorTable(6, srvGpu(giAoSrvValid ? kSrvAo : kSrvWhite));
                // P0 bug fix: the skinned vertex shader's joint/morph table (t6) and the scene's morph
                // deltas (t7); a dummy joint buffer stands in when the scene has no morph deltas.
                const bool skinBound = r.scene_->skinBuffer && r.scene_->skinView.SizeInBytes > 0 && jointGpuBuffer && jointGpuMapped;
                if (skinBound) {
                    cmd->SetGraphicsRootShaderResourceView(7, jointGpuBuffer->GetGPUVirtualAddress());
                    cmd->SetGraphicsRootShaderResourceView(8, (r.scene_->morphBuffer ? r.scene_->morphBuffer : jointGpuBuffer)->GetGPUVirtualAddress());
                }
                bool skinnedVbBound = false;
                for (const Draw& d : list) {
                    if (skipped(d)) {
                        continue;
                    }
                    const int water = Impl::waterKind(r, d);
                    if (water == 1) {
                        cmd->SetPipelineState(waterPondPipeline.Get());
                    } else if (water == 2 || water == 4) {
                        // Pool and sea (T19) both blend straight alpha.
                        cmd->SetPipelineState(waterPoolPipeline.Get());
                    } else {
                        const int kind = blend >= 0 ? blend : blendKind(d);
                        if (d.primitive->skinned && skinBound) {
                            cmd->SetPipelineState(sceneSkinnedPipelines[kind].Get());
                        } else {
                            cmd->SetPipelineState(scenePipelines[d.material && d.material->doubleSided ? 1 : 0][kind].Get());
                        }
                    }
                    const UINT64 base = drawConstants->GetGPUVirtualAddress() + static_cast<UINT64>(index) * kDrawConstantStride;
                    cmd->SetGraphicsRootConstantBufferView(0, base);
                    cmd->SetGraphicsRootConstantBufferView(1, base + kMaterialOffset);
                    cmd->SetGraphicsRootDescriptorTable(2, srvGpu(kSrvDynamicBase + static_cast<UINT>(index) * kSrvPerDraw));
                    cmd->SetGraphicsRootDescriptorTable(3, samplerGpu(drawSamplers[index]));
                    // Table 5: this draw's wall mask (white when the material has none, and wallMask.x 0).
                    cmd->SetGraphicsRootDescriptorTable(5, srvGpu(kSrvDynamicBase + static_cast<UINT>(index) * kSrvPerDraw + 3));
                    const unsigned count = d.count();
                    if (d.primitive->skinned && skinBound) {
                        // Skinned draws start both streams at the primitive's own vertices and use no
                        // base vertex (the main stream already includes firstVertex, the skin stream firstSkin).
                        const UINT64 vertexOffset = static_cast<UINT64>(d.primitive->firstVertex) * kVertexStride;
                        const D3D12_VERTEX_BUFFER_VIEW streams[2] = {
                            {r.scene_->vertexView.BufferLocation + vertexOffset, r.scene_->vertexView.SizeInBytes - static_cast<UINT>(vertexOffset), kVertexStride},
                            {r.scene_->skinView.BufferLocation + d.primitive->firstSkin, r.scene_->skinView.SizeInBytes - d.primitive->firstSkin, kSkinBytes},
                        };
                        cmd->IASetVertexBuffers(0, 2, streams);
                        skinnedVbBound = true;
                        cmd->DrawIndexedInstanced(count, 1, d.firstIndex(), 0, 0);
                    } else {
                        if (skinnedVbBound) {
                            cmd->IASetVertexBuffers(0, 1, &r.scene_->vertexView);
                            skinnedVbBound = false;
                        }
                        cmd->DrawIndexedInstanced(count, 1, d.firstIndex(), d.primitive->firstVertex, 0);
                    }
                    triangles += count / 3;
                    ++index;
                }
            };
            UINT sheetRow = 0;
            if (constantsOk && srvOk) {
                writeList(opaque);
                writeList(layers);
                writeList(blended);
                if (sheetOn) {
                    // The water sheet's constants row (not a FramePlan draw): the water shaders'
                    // sheet mode, flat up, reflection tint * strength, the eye and the lot's time;
                    // its frame constants only supply the view-projection (the model is identity).
                    sheetRow = static_cast<UINT>(drawSamplers.size());
                    const UINT64 offset = static_cast<UINT64>(sheetRow) * kDrawConstantStride;
                    VertexUniforms frame{};
                    std::memcpy(frame.viewProjection, view.viewProjection.m.data(), sizeof frame.viewProjection);
                    frame.model[0] = frame.model[5] = frame.model[10] = frame.model[15] = 1.0f;
                    DxrMaterial mat{};
                    mat.waterMode[0] = 3.0f;
                    mat.waterMode[3] = 1.0f;
                    mat.waterLight[0] = r.scene_->waterTint[0];
                    mat.waterLight[1] = r.scene_->waterTint[1];
                    mat.waterLight[2] = r.scene_->waterTint[2];
                    mat.waterLight[3] = r.scene_->waterStrength;
                    mat.waterView[0] = camera.eye[0];
                    mat.waterView[1] = camera.eye[1];
                    mat.waterView[2] = camera.eye[2];
                    mat.waterView[3] = r.time_;
                    mat.waterModel[0][0] = mat.waterModel[1][1] = mat.waterModel[2][2] = mat.waterModel[3][3] = 1.0f;
                    mat.pbr0[0] = mat.pbr0[1] = mat.pbr0[2] = 1.0f;
                    mat.pbr1[1] = 1.5f;
                    mat.pbr1[2] = 1.0f;
                    mat.pbr2[0] = 1.0f;
                    mat.pbr2[1] = -1.0f;
                    mat.pbr2[2] = 1.0f;
                    std::memcpy(drawConstantsMapped + offset, &frame, sizeof(VertexUniforms));
                    std::memcpy(drawConstantsMapped + offset + kMaterialOffset, &mat, sizeof mat);
                    waterDraws.push_back({sheetRow, r.scene_->waterSheetIndexCount, 0, 0, &r.scene_->waterSheetVertexView,
                                          &r.scene_->waterSheetIndexView});
                }
                if (raysOk) {
                    recordPreSceneRays(r, cmd, view.viewProjection, camera.eye, w, h, sunView ? &*sunView : nullptr, sunOn, giOn, casters.size(),
                                       opaque, drawSamplers, waterDraws, depth, dsv, rtv);
                    drewSun = sunOn;
                    drewAo = giOn && aoStrength > 0.0f;
                } else {
                    // No ray work this frame (nothing to trace or targets unavailable): keep the
                    // timestamp slots monotonic so the pass deltas read zero instead of leaking.
                    stamp(cmd, 1);
                    stamp(cmd, 2);
                    stamp(cmd, 3);
                    stamp(cmd, 4);
                }
                drawList(opaque, 0);
                draws = index;
                if (!pictures && r.scene_->hasTerrain && r.scene_->terrainIndexCount > 0 && r.scene_->terrainIndexBuffer != nullptr) {
                    TerrainUniforms tu = r.scene_->terrainUniforms;
                    if (r.terrainTiles_ > 0) {
                        tu.textureRepeat = r.terrainTiles_;
                        tu.breakTiling = 1.0f;
                    }
                    tu.reflected = 0.0f;
                    cmd->SetGraphicsRootSignature(terrainRootSignature.Get());
                    cmd->SetPipelineState(terrainPipeline.Get());
                    cmd->SetGraphicsRoot32BitConstants(0, 16, view.viewProjection.m.data(), 0);
                    cmd->SetGraphicsRoot32BitConstants(1, 20, &tu, 0);
                    cmd->SetGraphicsRootDescriptorTable(2, srvGpu(kSrvTerrain));
                    cmd->SetGraphicsRootDescriptorTable(3, samplerGpu(kSamplerTerrain));
                    // P0.3 native receiver visibility: the AO buffer, sun mask and their constants.
                    const bool terrainAo = drewAo && aoStrength > 0.0f;
                    cmd->SetGraphicsRootDescriptorTable(4, srvGpu(terrainAo ? kSrvAo : kSrvWhite));
                    cmd->SetGraphicsRootDescriptorTable(5, srvGpu(sunOn ? kSrvSunMask : kSrvWhite));
                    const float terrainVis[4] = {terrainAo ? aoStrength : 0.0f, aoHalf ? 1.0f : 0.0f, sunOn ? 1.0f : 0.0f, 0.0f};
                    cmd->SetGraphicsRoot32BitConstants(6, 4, terrainVis, 0);
                    cmd->IASetVertexBuffers(0, 1, &r.scene_->terrainVertexView);
                    cmd->IASetIndexBuffer(&r.scene_->terrainIndexView);
                    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    cmd->DrawIndexedInstanced(r.scene_->terrainIndexCount, 1, 0, 0, 0);
                    drewTerrain = true;
                }
                // T19: the neighborhood's lot imposters' ground parts, its roads and its buildings'
                // imposters, in the SDL renderer's order (terrain, imposters' terrain, roads, then
                // walls, object slices and roofs), between the terrain and the layers.
                const bool impostersDrawable = !pictures && r.impostersShown_ && r.scene_->imposterVertexBuffer && r.scene_->imposterIndexBuffer &&
                                               !r.scene_->imposterDraws.empty() && imposterSlots > 0;
                if (impostersDrawable) {
                    drawImposterParts(r, cmd, view.viewProjection, false, imposterSrvBase);
                }
                if (!pictures && r.scene_->hasRoads && r.scene_->roadIndexCount > 0 && r.scene_->roadVertexBuffer && r.scene_->roadTexturesTex) {
                    drawRoads(r, cmd, view.viewProjection, sunOn);
                }
                if (impostersDrawable) {
                    drawImposterParts(r, cmd, view.viewProjection, true, imposterSrvBase);
                }
                drawList(layers, 1);
                if (sheetOn) {
                    // T19: the neighborhood water sheet's base over what the terrain and layers drew:
                    // premultiplied (0, strength) with depth write so the reflection pass reconstructs
                    // the water surface from it (the water shaders' sheet mode, pond base pipeline).
                    cmd->SetGraphicsRootSignature(sceneRootSignature.Get());
                    cmd->SetPipelineState(waterPondPipeline.Get());
                    const UINT64 base = drawConstants->GetGPUVirtualAddress() + static_cast<UINT64>(sheetRow) * kDrawConstantStride;
                    cmd->SetGraphicsRootConstantBufferView(0, base);
                    cmd->SetGraphicsRootConstantBufferView(1, base + kMaterialOffset);
                    cmd->SetGraphicsRootDescriptorTable(2, srvGpu(kSrvWhite));
                    cmd->SetGraphicsRootDescriptorTable(3, samplerGpu(kSamplerPairRepeat));
                    cmd->SetGraphicsRootDescriptorTable(4, srvGpu(sunOn ? kSrvSunMask : kSrvWhite));
                    cmd->SetGraphicsRootDescriptorTable(5, srvGpu(kSrvWhite));
                    cmd->SetGraphicsRootDescriptorTable(6, srvGpu(kSrvWhite));
                    cmd->IASetVertexBuffers(0, 1, &r.scene_->waterSheetVertexView);
                    cmd->IASetIndexBuffer(&r.scene_->waterSheetIndexView);
                    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    cmd->DrawIndexedInstanced(r.scene_->waterSheetIndexCount, 1, 0, 0, 0);
                    triangles += r.scene_->waterSheetIndexCount / 3;
                }
                drawList(blended, -1);
                draws = index;
                stamp(cmd, 5);
                if (raysOk && giOn) {
                    recordReflectionPass(r, cmd, view.viewProjection, camera.eye, w, h, sunOn, depth, colour, rtv, dsv);
                    drewGi = true;
                }
                stamp(cmd, 6);
            }
        }
        if (haveSprites) {
            const std::size_t n = r.sprites_.size();
            if (spritePipeline && ensureSpriteVertices(n)) {
                float* out = reinterpret_cast<float*>(spriteVerticesMapped);
                const auto put = [&out](const Sprite& s) {
                    const float corners[6][4] = {{s.x0, s.y0, s.u0, s.v0}, {s.x1, s.y0, s.u1, s.v0}, {s.x1, s.y1, s.u1, s.v1},
                                                 {s.x0, s.y0, s.u0, s.v0}, {s.x1, s.y1, s.u1, s.v1}, {s.x0, s.y1, s.u0, s.v1}};
                    for (const auto& c : corners) {
                        const float vertex[kSpriteFloats] = {c[0], c[1], c[2], c[3], s.color[0], s.color[1], s.color[2], s.color[3]};
                        std::memcpy(out, vertex, sizeof(vertex));
                        out += kSpriteFloats;
                    }
                };
                for (const Sprite& s : r.sprites_) {
                    put(s);
                }
                cmd->SetGraphicsRootSignature(spriteRootSignature.Get());
                cmd->SetPipelineState(spritePipeline.Get());
                const float screen[4] = {static_cast<float>(w), static_cast<float>(h), 0.0f, 0.0f};
                cmd->SetGraphicsRoot32BitConstants(0, 4, screen, 0);
                D3D12_VERTEX_BUFFER_VIEW vb{spriteVertices->GetGPUVirtualAddress(), static_cast<UINT>(n * 6 * kSpriteFloats * sizeof(float)),
                                            kSpriteFloats * sizeof(float)};
                cmd->IASetVertexBuffers(0, 1, &vb);
                cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                cmd->SetGraphicsRootDescriptorTable(3, samplerGpu(kSamplerSprite));
                UINT nextSlot = kSrvDynamicBase + static_cast<UINT>(kSrvPerDraw * draws) + 2;
                for (std::size_t i = 0; i < n;) {
                    const int t = r.sprites_[i].texture;
                    std::size_t j = i;
                    while (j < n && r.sprites_[j].texture == t && r.sprites_[j].moving == r.sprites_[i].moving) {
                        ++j;
                    }
                    if (t == kInsetTexture) {
                        i = j;  // no inset picture yet (drawInset is not implemented)
                        continue;
                    }
                    ID3D12Resource* tex = whiteTexture.Get();
                    std::array<unsigned, 2> size{1, 1};
                    if (t >= 0 && static_cast<std::size_t>(t) < spriteTextures.size() && spriteTextures[static_cast<std::size_t>(t)]) {
                        tex = spriteTextures[static_cast<std::size_t>(t)].Get();
                        size = spriteSizes[static_cast<std::size_t>(t)];
                    }
                    const UINT slot = nextSlot++;
                    if (!ensureSrvCapacity(r, slot + 1)) {
                        break;
                    }
                    device->CreateShaderResourceView(tex, nullptr, srvCpu(slot));
                    cmd->SetGraphicsRootDescriptorTable(2, srvGpu(slot));
                    const float picture[4] = {static_cast<float>(size[0]), static_cast<float>(size[1]), r.spriteScale_,
                                              r.sprites_[i].moving ? 1.0f : 0.0f};
                    cmd->SetGraphicsRoot32BitConstants(1, 4, picture, 0);
                    cmd->DrawInstanced(static_cast<UINT>((j - i) * 6), 1, static_cast<UINT>(i * 6), 0);
                    i = j;
                }
            }
        }
        stamp(cmd, 7);
        resolveStamps(cmd);
        if (lastFrameDraws != draws || lastFrameTriangles != triangles || lastSpriteCount != r.sprites_.size() ||
            lastHadSky != drewSky || lastHadTerrain != drewTerrain || lastHadSun != drewSun || lastHadGi != drewGi || lastHadAo != drewAo ||
            lastWaterPond != waterPond || lastWaterPool != waterPool || lastWaterSea != waterSea) {
            lastFrameDraws = draws;
            lastFrameTriangles = static_cast<std::size_t>(triangles);
            lastSpriteCount = r.sprites_.size();
            lastHadSky = drewSky;
            lastHadTerrain = drewTerrain;
            lastHadSun = drewSun;
            lastHadGi = drewGi;
            lastHadAo = drewAo;
            lastWaterPond = waterPond;
            lastWaterPool = waterPool;
            lastWaterSea = waterSea;
            std::string rays;
            if (drewSun) {
                rays += ", ray-traced sun shadows";
            }
            if (drewGi) {
                rays += ", ray-traced reflections";
            }
            if (drewAo) {
                rays += ", ray-traced AO";
            }
            diag::info(std::format("dxr: native frame {}x{}: {} scene draws ({} blended skipped, {} water draws: {} pond, {} pool, {} sea), {} triangles, {} "
                                   "sprites, sky {}, terrain {}{}",
                                   w, h, draws, skippedBlended, waterPond + waterPool + waterSea, waterPond, waterPool, waterSea, triangles,
                                   r.sprites_.size(), drewSky ? "yes" : "no", drewTerrain ? "yes" : "no", rays));
        }
    }

    // P0.1: records a timestamp into the frame's list (no-op when the query heap is unavailable).
    void stamp(ID3D12GraphicsCommandList* cmd, UINT slot) {
        if (stampHeap && slot < kStampSlots) {
            cmd->EndQuery(stampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot);
        }
    }

    void resolveStamps(ID3D12GraphicsCommandList* cmd) {
        if (stampHeap && stampReadback) {
            cmd->ResolveQueryData(stampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, kStampSlots, stampReadback.Get(), 0);
        }
    }

    // Called once the GPU has finished the frame: reads the timestamp read-back and logs the GPU
    // milliseconds per pass on the first complete timed frame and every 180 frames after.
    void readStamps() {
        if (!stampHeap || !stampReadback || stampFrequency == 0) {
            return;
        }
        void* mapped = nullptr;
        D3D12_RANGE readRange{0, kStampSlots * sizeof(std::uint64_t)};
        if (FAILED(stampReadback->Map(0, &readRange, &mapped)) || mapped == nullptr) {
            return;
        }
        std::uint64_t v[kStampSlots] = {};
        std::memcpy(v, mapped, sizeof v);
        D3D12_RANGE noWrite{0, 0};
        stampReadback->Unmap(0, &noWrite);
        if (v[0] == 0 || v[1] == 0 || v[4] == 0 || v[5] == 0 || v[6] == 0 || v[7] == 0 || v[7] <= v[0]) {
            return;
        }
        ++stampFrames;
        if (stampLoggedOnce && (stampFrames % 180) != 0) {
            return;
        }
        stampLoggedOnce = true;
        const double toMs = 1000.0 / static_cast<double>(stampFrequency);
        const auto ms = [&v, toMs](int a, int b) { return v[b] > v[a] ? static_cast<double>(v[b] - v[a]) * toMs : 0.0; };
        diag::info(std::format("dxr: gpu passes (frame {}): geometry {:.2f} ms, TLAS {:.2f} ms, sun {:.2f} ms, AO {:.2f} ms, scene {:.2f} ms, "
                               "reflections {:.2f} ms, total {:.2f} ms",
                               stampFrames, ms(0, 1), ms(1, 2), ms(2, 3), ms(3, 4), ms(4, 5), ms(5, 6), ms(0, 7)));
    }

    // M8-C crash mitigation: geometry changes (new Sim parts, outfits, replaced meshes) arrive in
    // bursts of many small appends, often several per frame. A full re-pack and upload of the whole
    // scene costs seconds while a household dresses, so doing it on every append froze the window
    // for tens of seconds. Instead changes are coalesced: a lone change is uploaded after a short
    // quiet period, and a burst (changes a second apart or less, or following a recent upload)
    // waits for a longer quiet period, capped so continuous change still gets drawn eventually.
    void noteGeometryChange(const scene::Scene& scene) {
        const std::uint64_t now = platform::ticksNs();
        constexpr std::uint64_t kRecentUploadNs = 2000000000ull;  // shortly after an upload: still a burst
        constexpr std::uint64_t kBurstGapNs = 1000000000ull;      // changes this close together are a burst
        if (pendingGeometryScene != &scene) {
            pendingGeometryScene = &scene;
            pendingGeometryEvents = 0;
            pendingGeometryFirstNs = now;
            pendingReplacedMeshes.clear();
        }
        if (pendingGeometryEvents == 0) {
            pendingGeometryFirstNs = now;
            pendingGeometryEvents = (lastGeometryFlushNs != 0 && now - lastGeometryFlushNs <= kRecentUploadNs) ? 2u : 1u;
        } else if (now - pendingGeometryLastNs <= kBurstGapNs) {
            pendingGeometryEvents = std::max(pendingGeometryEvents, 2u);
        } else {
            pendingGeometryEvents = 1u;
            pendingGeometryFirstNs = now;
        }
        pendingGeometryLastNs = now;
    }
    void flushPendingGeometry(NativeDxrRenderer& r, bool force = false) {
        if (pendingGeometryScene == nullptr || lost) {
            return;
        }
        constexpr std::uint64_t kQuietNs = 150000000ull;            // lone change: ~9 frames at 60 Hz
        constexpr std::uint64_t kBurstQuietNs = 1200000000ull;      // burst: wait for it to settle
        constexpr std::uint64_t kLoneMaxDeferNs = 1000000000ull;
        constexpr std::uint64_t kBurstMaxDeferNs = 6000000000ull;
        const std::uint64_t now = platform::ticksNs();
        const bool burst = pendingGeometryEvents >= 2u;
        const std::uint64_t quiet = burst ? kBurstQuietNs : kQuietNs;
        const std::uint64_t maxDefer = burst ? kBurstMaxDeferNs : kLoneMaxDeferNs;
        if (!force && now - pendingGeometryLastNs < quiet && now - pendingGeometryFirstNs < maxDefer) {
            return;
        }
        const scene::Scene* scene = pendingGeometryScene;
        pendingGeometryScene = nullptr;
        pendingGeometryEvents = 0;
        std::vector<std::size_t> replaced = std::move(pendingReplacedMeshes);
        pendingReplacedMeshes.clear();
        r.updateSceneGeometry(*scene, replaced);
        lastGeometryFlushNs = platform::ticksNs();
    }

    bool waitForGpu() {
        if (lost || device == nullptr || queue == nullptr || fence == nullptr) {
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
        retireUploadStaging();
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

    bool present(NativeDxrRenderer& r, const Camera& camera) {
        if (lost) {
            return false;
        }
        if (!ensureWindowDepth()) {
            return false;
        }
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
        transition(cmd, windowDepth.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += static_cast<SIZE_T>(index) * rtvDescriptorSize;
        recordFrame(r, cmd, rtv, backBuffer.Get(), dsvHeap->GetCPUDescriptorHandleForHeapStart(), windowDepth.Get(), width, height, camera);
        transition(cmd, windowDepth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON);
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
        // The frame's fence value is signalled after the frame list (and every earlier upload) so
        // the asynchronous upload queue knows which work may still touch live scene resources.
        ++fenceValue;
        if (FAILED(queue->Signal(fence.Get(), fenceValue))) {
            return false;
        }
        lastPresentedFence = fenceValue;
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
        readStamps();
        presentEndNs = platform::ticksNs();
        ++framesPresented;
        return true;
    }

    std::optional<scene::Image> renderOffscreen(NativeDxrRenderer& r, UINT w, UINT h, const Camera& camera,
                                               std::optional<scene::ObjectLighting> lighting = std::nullopt, bool instancesOnly = false,
                                               bool gameAlpha = false) {
        if (device == nullptr || w == 0 || h == 0 || w > kMaxOffscreen || h > kMaxOffscreen) {
            return std::nullopt;
        }
        if (lost || !checkRemoved("before an off-screen picture")) {
            return std::nullopt;
        }
        if (!waitForGpu()) {
            return std::nullopt;
        }
        // M8-F: instance-only pictures temporarily switch the shared renderer state to the game's
        // picture mode and restore it afterwards, even on failure.
        struct PictureState {
            NativeDxrRenderer& r;
            std::optional<scene::ObjectLighting> oldLighting;
            bool oldInstances = false, oldOwnLights = false, oldGameAlpha = false;
            ~PictureState() {
                r.objectLighting_ = std::move(oldLighting);
                r.instancesOnly_ = oldInstances;
                r.ownLights_ = oldOwnLights;
                r.gameAlpha_ = oldGameAlpha;
            }
        } saved{r, r.objectLighting_, r.instancesOnly_, r.ownLights_, r.gameAlpha_};
        if (instancesOnly) {
            r.instancesOnly_ = true;
            r.ownLights_ = lighting.has_value();
            if (lighting) {
                r.objectLighting_ = std::move(lighting);
            }
            r.gameAlpha_ = gameAlpha;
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
        D3D12_CLEAR_VALUE targetClear{};
        targetClear.Format = kFormat;
        targetClear.Color[0] = instancesOnly ? 0.0f : r.clear_[0];
        targetClear.Color[1] = instancesOnly ? 0.0f : r.clear_[1];
        targetClear.Color[2] = instancesOnly ? 0.0f : r.clear_[2];
        targetClear.Color[3] = instancesOnly ? 0.0f : 1.0f;
        ComPtr<ID3D12Resource> target;
        HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_COMMON, &targetClear,
                                                     IID_PPV_ARGS(&target));
        if (FAILED(hr)) {
            diag::error(std::format("dxr: making a {}x{} off-screen target failed ({})", w, h, hrText(hr)));
            return std::nullopt;
        }
        D3D12_RESOURCE_DESC depthDesc{};
        depthDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        depthDesc.Width = w;
        depthDesc.Height = h;
        depthDesc.DepthOrArraySize = 1;
        depthDesc.MipLevels = 1;
        depthDesc.Format = DXGI_FORMAT_D32_FLOAT;
        depthDesc.SampleDesc = {1, 0};
        depthDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE depthClear{};
        depthClear.Format = DXGI_FORMAT_D32_FLOAT;
        depthClear.DepthStencil = {0.0f, 0};
        ComPtr<ID3D12Resource> depth;
        hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &depthDesc, D3D12_RESOURCE_STATE_COMMON, &depthClear,
                                             IID_PPV_ARGS(&depth));
        if (FAILED(hr)) {
            diag::error(std::format("dxr: making a {}x{} off-screen depth buffer failed ({})", w, h, hrText(hr)));
            return std::nullopt;
        }
        D3D12_CPU_DESCRIPTOR_HANDLE dsv = dsvHeap->GetCPUDescriptorHandleForHeapStart();
        dsv.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);  // own slot: never stale for the window
        device->CreateDepthStencilView(depth.Get(), nullptr, dsv);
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
        transition(cmd, depth.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        recordFrame(r, cmd, rtv, target.Get(), dsv, depth.Get(), w, h, camera);
        transition(cmd, depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON);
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
        readStamps();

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

    // ---- M8-C: incremental image / light-map updates -------------------------------------------
    // Uploads one image into the existing scene's texture slot without touching geometry, BLASes or
    // any other texture. Returns false for an unusable image (the old texture stays).
    bool reuploadSceneImage(NativeDxrRenderer& r, int index, const scene::Image& image) {
        if (!r.scene_ || index < 0 || !device) {
            return false;
        }
        SceneState& state = *r.scene_;
        scene::Image decoded;
        const scene::Image& plain = withPixels(image, decoded);
        if (!uploadable(image) || !complete(plain)) {
            return false;
        }
        if (state.images.size() <= static_cast<std::size_t>(index)) {
            state.images.resize(static_cast<std::size_t>(index) + 1);
        }
        ComPtr<ID3D12Resource> tex = makeTexture2D(plain.width, plain.height, DXGI_FORMAT_R8G8B8A8_UNORM, 1);
        if (!tex) {
            return false;
        }
        std::vector<TextureJob> jobs{{tex.Get(), 0, plain.rgba.data(), plain.width, plain.height, plain.width * 4}};
        if (!uploadTextures(jobs)) {
            return false;
        }
        state.images[static_cast<std::size_t>(index)] = std::move(tex);
        // Descriptors that mirror the old texture must be rebuilt; the cut-out array is rebuilt on
        // the next shadow frame if a cut-out image changed.
        srvCache.clear();
        cutoutArray.Reset();
        cutoutSliceOf.clear();
        cutoutSlices = 0;
        cutoutsTried = false;
        return true;
    }
    // M8-C: terrain/road light map replacement (neighbourhood daylight changes).
    bool reuploadTerrainLightMap(NativeDxrRenderer& r, const scene::Image& image) {
        if (!r.scene_ || !r.scene_->hasTerrain || !device) {
            return false;
        }
        SceneState& state = *r.scene_;
        ComPtr<ID3D12Resource> tex;
        const std::uint8_t whitePixel[4] = {255, 255, 255, 255};
        TextureJob job{};
        scene::Image decoded;
        const scene::Image* plain = nullptr;
        if (uploadable(image) || image.width > 0) {
            const scene::Image& p = withPixels(image, decoded);
            if (complete(p)) {
                plain = &p;
            }
        }
        if (plain != nullptr) {
            tex = makeTexture2D(plain->width, plain->height, DXGI_FORMAT_R8G8B8A8_UNORM, 1);
            if (!tex) {
                return false;
            }
            job = {tex.Get(), 0, plain->rgba.data(), plain->width, plain->height, plain->width * 4};
        } else {
            tex = makeTexture2D(1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, 1);
            if (!tex) {
                return false;
            }
            job = {tex.Get(), 0, whitePixel, 1, 1, 4};
        }
        std::vector<TextureJob> jobs{job};
        if (!uploadTextures(jobs)) {
            return false;
        }
        state.terrainLightTex = std::move(tex);
        device->CreateShaderResourceView(state.terrainLightTex.Get(), nullptr, srvCpu(kSrvTerrain + 3));
        if (state.terrainLightTex) {
            device->CreateShaderResourceView(state.terrainLightTex.Get(), nullptr, srvCpu(kSrvRoads + 1));
        }
        return true;
    }

    void destroy() {
        if (device != nullptr && !lost) {
            (void)waitForGpu();
            info.drain("shutdown");
        }
        if (sunFrames > 0 || giFrames > 0) {
            diag::info(std::format("dxr: rays: {} sun frames, {} reflection frames, {} AO frames, {} TLAS builds of {} instances, {} BLAS built, {} skinned BLAS builds, {} skinned BLAS updates",
                                   sunFrames, giReflFrames, giAoFrames, sunTlasBuilds, tlasInstances, sunBlasTotal, skinnedBlasBuilds, skinnedBlasUpdates));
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
        tlas.Reset();
        tlasScratch.Reset();
        tlasCapacity = 0;
        shadowInstances.Reset();
        shadowInstancesMapped = nullptr;
        shadowInstancesCapacity = 0;
        shadowDraws.Reset();
        shadowDrawsMapped = nullptr;
        shadowDrawsCapacity = 0;
        sunMask.Reset();
        sunHistory[0].Reset();
        sunHistory[1].Reset();
        sunMaskWidth = 0;
        sunMaskHeight = 0;
        sunMaskState = D3D12_RESOURCE_STATE_COMMON;
        sunHistState[0] = sunHistState[1] = D3D12_RESOURCE_STATE_COMMON;
        sunHistValid = false;
        cutoutArray.Reset();
        cutoutSliceOf.clear();
        cutoutSlices = 0;
        sunShaderTable.Reset();
        sunState.Reset();
        sunProps.Reset();
        sunRootSignature.Reset();
        sceneDepthOnly.Reset();
        giShaderTable.Reset();
        giState.Reset();
        giProps.Reset();
        giRootSignature.Reset();
        sceneGbuffer.Reset();
        sceneGbufferSolid.Reset();
        compositePipeline.Reset();
        compositeRootSignature.Reset();
        gbufferTarget.Reset();
        gbufferTarget2.Reset();
        giAo.Reset();
        giRefl.Reset();
        colourCopy.Reset();
        giAoConstants.Reset();
        giReflConstants.Reset();
        giAoConstantsMapped = nullptr;
        giReflConstantsMapped = nullptr;
        giRtvHeap.Reset();
        giRtvDescriptorSize = 0;
        giWidth = 0;
        giHeight = 0;
        aoWidth = 0;
        aoHeight = 0;
        giHalf = false;
        giAoSrvValid = false;
        gbufferState = giAoState = giReflState = D3D12_RESOURCE_STATE_COMMON;
        colourCopyState = D3D12_RESOURCE_STATE_COMMON;
        list4.Reset();
        asList.Reset();
        asAllocator.Reset();
        drawConstants.Reset();
        drawConstantsMapped = nullptr;
        drawConstantsCapacity = 0;
        spriteVertices.Reset();
        spriteVerticesMapped = nullptr;
        spriteVerticesCapacity = 0;
        spriteTextures.clear();
        spriteSizes.clear();
        skyCube.Reset();
        whiteTexture.Reset();
        skyPipeline.Reset();
        terrainPipeline.Reset();
        spritePipeline.Reset();
        skyRootSignature.Reset();
        terrainRootSignature.Reset();
        spriteRootSignature.Reset();
        srvHeap.Reset();
        samplerHeap.Reset();
        windowDepth.Reset();
        for (auto& row : scenePipelines) {
            for (auto& pso : row) {
                pso.Reset();
            }
        }
        sceneRootSignature.Reset();
        pipeline.Reset();
        rootSignature.Reset();
        dsvHeap.Reset();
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
    shadowOptions_.groups = false;  // fallback shadow-group proxies are not drawn under ray-traced sun/AO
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
    // Honest capability report (M8-A/M8-B truthfulness): this backend draws the opaque/layered/
    // blended passes, sky, terrain, neighbourhood passes, water, UI sprites and ray-traced sun/AO/
    // reflections; skinned geometry is posed on the GPU for raster (dxr_skinned.vert) and its posed
    // positions/normals now also enter the ray scene through dynamic BLASes. Projected Sim/object
    // shadow pictures, off-screen instance pictures (drawInstancesToImage), environment-cube textures
    // (replaced by ray-traced reflections), kept frames, block textures and refill are still
    // unsupported and stay off. SDL GPU remains the default and reference renderer.
    Capabilities c;
    c.bumpMapping = false;
    c.floorWallNormalMapping = false;
    c.waterReflection = false;
    c.terrainLayers = false;
    c.gpuSkinning = true;  // P0 bug fix: dxr_skinned.vert poses skinned (Sim) scene geometry on the GPU
    c.anisotropic = false;
    c.threadedPrepare = false;
    c.offscreen = true;  // drawToFile, drawViewToImage and drawInstancesToImage (M8-F)
    c.projectedShadows = false;
    c.sunShadows = true;
    c.maxTextureSize = 0;
    c.mostSmoothEdgeSamples = 1;
    c.keptFrames = false;
    c.blockTextures = false;
    c.refill = false;
    return c;
}

// The ResourceQuery the frame plan asks: the packed mesh list and the scene's uploaded images are
// real; no environment cube or skinned mesh is uploaded, so the plan uses the white cube and skips
// skinned parts.
const std::vector<GpuMesh>& NativeDxrRenderer::meshes() const {
    static const std::vector<GpuMesh> empty;
    return scene_ ? scene_->meshes : empty;
}

bool NativeDxrRenderer::hasImage(int index) const {
    return scene_ && index >= 0 && static_cast<std::size_t>(index) < scene_->images.size() &&
           scene_->images[static_cast<std::size_t>(index)] != nullptr;
}

bool NativeDxrRenderer::hasEnvCube(int index) const {
    // M6: the cube's image is not uploaded (the reflection is ray traced in its place), but a material
    // reflects only where the SDL renderer would have a cube: six square faces it can decode.
    return scene_ && index >= 0 && static_cast<std::size_t>(index) < scene_->envCubeValid.size() &&
           scene_->envCubeValid[static_cast<std::size_t>(index)] != 0;
}

bool NativeDxrRenderer::hasFadeFrom(int) const {
    return false;
}

bool NativeDxrRenderer::skinReady(std::uint32_t buffers) const {
    return buffers == 0 && scene_ && scene_->uploaded && scene_->skinBuffer && scene_->skinBytes > 0;
}

IRenderer::Prepared NativeDxrRenderer::prepare(const scene::Scene& scene) const {
    auto p = std::make_unique<Impl::PreparedScene>();
    p->scene = Impl::packScene(scene);
    copyScene(*p, scene);
    return Prepared(std::move(p));
}

void NativeDxrRenderer::upload(Prepared prepared) {
    (void)swap(std::move(prepared));
}

IRenderer::Prepared NativeDxrRenderer::swap(Prepared prepared) {
    if (!prepared.get()) {
        prepared = Prepared(std::make_unique<Impl::PreparedScene>());
    }
    auto* made = dynamic_cast<Impl::PreparedScene*>(prepared.get());
    if (made == nullptr) {
        throw std::logic_error("a scene prepared by another renderer was given to the native DXR one");
    }
    if (!made->scene) {
        made->scene = std::make_shared<SceneState>();
    }
    swapScene(*made);
    std::swap(scene_, made->scene);
    if (impl_ && scene_) {
        impl_->ensureSceneUploaded(scene_);
        impl_->prebuildCasterBlas(*this);
        // A freshly swapped scene supersedes any deferred geometry change of the previous one.
        impl_->pendingGeometryScene = nullptr;
        impl_->pendingGeometryEvents = 0;
        impl_->pendingReplacedMeshes.clear();
        impl_->lastGeometryFlushNs = platform::ticksNs();
    }
    return prepared;
}

bool NativeDxrRenderer::uploaded() {
    return true;
}

void NativeDxrRenderer::setSprites(const std::vector<std::pair<int, const scene::Image*>>& images) {
    if (impl_) {
        impl_->setSpriteImages(images);
    }
}

bool NativeDxrRenderer::draw(const Camera& camera) {
    if (!impl_ || deviceLost_ || impl_->lost) {
        return false;
    }
    impl_->flushPendingGeometry(*this);
    if (impl_->window->minimized()) {
        return false;
    }
    const bool worked = impl_->syncSize() && impl_->present(*this, camera);
    noteFrame(worked);
    return worked;
}

bool NativeDxrRenderer::drawToFile(const Camera& camera, unsigned width, unsigned height, const std::filesystem::path& path) {
    if (!impl_) {
        return false;
    }
    // Explicit one-off pictures must show the scene as it is now, not the debounced one.
    impl_->flushPendingGeometry(*this, true);
    const auto image = impl_->renderOffscreen(*this, width, height, camera);
    return image && platform::savePng(path, image->rgba.data(), width, height);
}

std::optional<scene::Image> NativeDxrRenderer::drawViewToImage(const Camera& camera, unsigned width, unsigned height) {
    if (!impl_) {
        return std::nullopt;
    }
    impl_->flushPendingGeometry(*this, true);
    return impl_->renderOffscreen(*this, width, height, camera);
}

std::optional<scene::Image> NativeDxrRenderer::drawInstancesToImage(const Camera& camera, unsigned width, unsigned height,
                                                                    std::optional<scene::ObjectLighting> lighting, bool gameAlpha) {
    if (!impl_ || deviceLost_ || impl_->lost) {
        return std::nullopt;
    }
    // M8-F: family cloud, household portraits, Sim thumbnails, recolour/decor pictures. The shown
    // instances are drawn over a transparent clear, lit by the given lighting or the scene's own.
    impl_->flushPendingGeometry(*this, true);
    return impl_->renderOffscreen(*this, width, height, camera, std::move(lighting), true, gameAlpha);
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

void NativeDxrRenderer::benchmark(const Camera& camera, unsigned width, unsigned height, int frames) {
    if (!impl_ || width == 0 || height == 0 || width > kMaxOffscreen || height > kMaxOffscreen) {
        return;
    }
    impl_->flushPendingGeometry(*this, true);
    const bool wasOn = diag::timingsOn();
    // The first frames warm caches up and aren't counted.
    for (int f = -10; f < frames; ++f) {
        diag::setTimings(f >= 0);
        diag::Timer timer("gpu frame");
        if (!impl_->renderOffscreen(*this, width, height, camera).has_value()) {
            break;
        }
    }
    diag::setTimings(wasOn);
}

// Scene growth and replaced meshes re-pack the scene's mesh list and upload it again. The model is
// small enough for the lot shot path, which calls these only when the simulation changes something.
void NativeDxrRenderer::rebuildScene(const scene::Scene& scene) {
    if (!impl_) {
        return;
    }
    impl_->pendingGeometryScene = nullptr;
    impl_->pendingGeometryEvents = 0;
    impl_->pendingReplacedMeshes.clear();
    (void)impl_->waitForGpu();
    std::shared_ptr<SceneState> fresh = Impl::packScene(scene);
    impl_->ensureSceneUploaded(fresh);
    scene_ = std::move(fresh);
    impl_->prebuildCasterBlas(*this);
    impl_->lastGeometryFlushNs = platform::ticksNs();
}

// M8-C/C2: applies pending mesh growth/replacements (and new images) incrementally when the
// scene only changed in ways the incremental path covers; otherwise falls back to a full rebuild.
void NativeDxrRenderer::updateSceneGeometry(const scene::Scene& scene, const std::vector<std::size_t>& replaced) {
    if (!impl_) {
        return;
    }
    impl_->pendingGeometryScene = nullptr;
    impl_->pendingGeometryEvents = 0;
    impl_->pendingReplacedMeshes.clear();
    if (impl_->tryIncrementalGeometry(*this, scene, replaced)) {
        impl_->lastGeometryFlushNs = platform::ticksNs();
        return;
    }
    // Dead ranges from earlier replacements are dropped by a geometry-only compaction before
    // paying for a full rebuild (which would also re-decode every image and repack the terrain).
    if (impl_->incrementalFailReason == "reserved geometry buffer room exhausted" && impl_->compactGeometry(*this, scene)) {
        impl_->lastGeometryFlushNs = platform::ticksNs();
        return;
    }
    ++impl_->incrementalFallbacks;
    diag::info(std::format("dxr: incremental geometry update fell back to a full rebuild: {}", impl_->incrementalFailReason));
    impl_->incrementalFailReason.clear();
    rebuildScene(scene);
}

void NativeDxrRenderer::addMaterials(const scene::Scene& scene) {
    const scene::Material* oldData = materials_.data();
    const std::size_t oldSize = materials_.size();
    materials_ = scene.materials;
    if (impl_ && (materials_.data() != oldData || materials_.size() != oldSize)) {
        // Cached per-material records are keyed by the material's address in materials_.
        impl_->materialGpuCache.clear();
        impl_->pbrCache.clear();
    }
    addLightSets(scene);
}

void NativeDxrRenderer::addMeshes(const scene::Scene& scene) {
    // The scene's meshes only ever grow: the same count means nothing new to upload.
    if (scene_ && scene.meshes.size() == scene_->meshes.size()) {
        return;
    }
    if (!impl_) {
        return;
    }
    impl_->noteGeometryChange(scene);
}

void NativeDxrRenderer::replaceMeshes(const scene::Scene& scene, const std::vector<std::size_t>& indexes) {
    if (!impl_) {
        return;
    }
    impl_->noteGeometryChange(scene);
    impl_->pendingReplacedMeshes.insert(impl_->pendingReplacedMeshes.end(), indexes.begin(), indexes.end());
}

// M8-C: texture-only updates. Each changed image is re-uploaded into its own slot; geometry,
// acceleration structures and every other texture are untouched.
void NativeDxrRenderer::setImages(const scene::Scene& scene, const std::vector<int>& indexes, bool fade, bool levels) {
    (void)fade;
    (void)levels;
    if (!impl_ || !scene_ || impl_->lost) {
        return;
    }
    for (const int index : indexes) {
        if (index >= 0 && static_cast<std::size_t>(index) < scene.images.size()) {
            (void)impl_->reuploadSceneImage(*this, index, scene.images[static_cast<std::size_t>(index)]);
        }
    }
}

void NativeDxrRenderer::setImagePixels(int index, const scene::Image& image) {
    if (impl_ && scene_ && !impl_->lost && index >= 0) {
        (void)impl_->reuploadSceneImage(*this, index, image);
    }
}

void NativeDxrRenderer::setLightMapFade(float fade) {
    if (impl_) {
        impl_->lightMapFade = fade;
    }
}

void NativeDxrRenderer::setLightMapFadeFrom(const std::map<int, scene::Image>& images) {
    if (!impl_ || !scene_ || impl_->lost) {
        return;
    }
    // Native light maps are single textures with no cross-fade shader path yet: hold the new map at
    // once (the old images are not kept as a second sampled map). Track that a fade was requested.
    impl_->lightMapFade = 1.0f;
    for (const auto& [index, image] : images) {
        if (index >= 0) {
            (void)impl_->reuploadSceneImage(*this, index, image);
        }
    }
}

void NativeDxrRenderer::setSkybox(const std::vector<scene::Image>& faces) {
    if (impl_) {
        impl_->setSkyCube(faces);
    }
}

void NativeDxrRenderer::setAmbientOcclusion(float strength) {
    if (impl_) {
        impl_->aoStrength = std::max(0.0f, strength);
    }
}

void NativeDxrRenderer::setAmbientOcclusionHalfSize(bool half) {
    if (impl_) {
        impl_->aoHalf = half;
    }
}

void NativeDxrRenderer::setSunCasters(std::vector<std::uint8_t> casters) {
    RendererState::setSunCasters(std::move(casters));
    // Build the new casters' BLASes now, outside any frame's command list, so the next shadow frame
    // doesn't stall on them.
    if (impl_) {
        impl_->prebuildCasterBlas(*this);
    }
}

void NativeDxrRenderer::setTerrainLightMap(const scene::Image& lightMap) {
    if (impl_ && scene_ && !impl_->lost) {
        (void)impl_->reuploadTerrainLightMap(*this, lightMap);
    }
}

void NativeDxrRenderer::setNeighborhoodSky(const std::vector<scene::Image>& faces) {
    if (impl_) {
        impl_->setSkyCube(faces);
    }
}

void NativeDxrRenderer::setShadowOptions(const scene::objectshadow::Options& options) {
    // M8-F / tree-shadow caveat: models' shadow groups are the game's fallback blob proxies, meant
    // to be drawn as dark geometry only when no projected/ray-traced shadow system replaces them.
    // Under the native DXR renderer they were showing up as dark squares under objects and trees;
    // keep them hidden and let the ray-traced sun/AO do the shadowing. Log once when the game asks
    // for them so the suppression is visible in bug reports.
    const bool wanted = options.groups;
    scene::objectshadow::Options adjusted = options;
    adjusted.groups = false;
    RendererState::setShadowOptions(adjusted);
    if (wanted && !shadowProxyLogged_) {
        shadowProxyLogged_ = true;
        diag::info("dxr: hiding the game's fallback shadow-group proxy meshes; ray-traced sun/AO shadows replace them");
    }
}

void NativeDxrRenderer::setSurroundings(const scene::Scene& scene) {
    if (!impl_ || !scene_ || impl_->lost) {
        return;
    }
    // Apply any deferred mesh/image change of the same scene first, so the incremental
    // surroundings refresh sees mesh/image counts that match the state.
    if (impl_->pendingGeometryScene != nullptr || !impl_->pendingReplacedMeshes.empty()) {
        const scene::Scene* pending = impl_->pendingGeometryScene != nullptr ? impl_->pendingGeometryScene : &scene;
        std::vector<std::size_t> replaced = std::move(impl_->pendingReplacedMeshes);
        impl_->pendingReplacedMeshes.clear();
        impl_->pendingGeometryScene = nullptr;
        impl_->pendingGeometryEvents = 0;
        updateSceneGeometry(*pending, replaced);
    }
    if (impl_->refreshSurroundings(*this, scene)) {
        return;
    }
    ++impl_->surroundingsFallbacks;
    diag::info(std::format("dxr: surroundings refresh fell back to a full rebuild: {}", impl_->incrementalFailReason));
    impl_->incrementalFailReason.clear();
    rebuildScene(scene);
}

void NativeDxrRenderer::setWaitForScreen(bool on) {
    if (impl_) {
        impl_->waitForScreen = on;
    }
}

} // namespace ts2::render
