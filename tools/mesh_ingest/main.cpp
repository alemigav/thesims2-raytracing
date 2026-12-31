// Milestone 3: ingest one static model through NeoTS2's real CPU pipeline
//   scene::Assets (game data) -> scene::SceneBuilder::model -> render::packMesh (MeshPack)
// and write the packed stream + metadata + FrameView view-projection to a binary for the native
// D3D12 ingestion test (tools/dxr_mesh). Also prints the format/bounds/winding facts.
//
// Usage: mesh_ingest <install folder> <model name> <out .ts2m3> [size]

#include "render/frame_plan.hpp"
#include "render/mesh_pack.hpp"
#include "render/types.hpp"
#include "scene/assets.hpp"
#include "scene/builder.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <vector>

using namespace ts2;

namespace {

std::uint64_t fnv1a(std::uint64_t hash, const void* data, std::size_t bytes) {
    const auto* p = static_cast<const std::uint8_t*>(data);
    for (std::size_t i = 0; i < bytes; ++i) {
        hash ^= p[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

struct PrimRecord {
    std::uint32_t firstVertex = 0, vertices = 0, firstIndex = 0, count = 0;
    std::int32_t material = -1;
    float low[3] = {0, 0, 0}, high[3] = {0, 0, 0};
    std::uint32_t flags = 0;  // 1 skinned, 2 lightMapped, 4 vertexColors, 8 tangents, 16 hasBox
};

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 4) {
        std::printf("usage: mesh_ingest <install folder> <model name> <out .ts2m3> [size]\n");
        return 2;
    }
    const std::filesystem::path install = argv[1];
    const std::string model = std::filesystem::path(argv[2]).string();
    const std::filesystem::path outPath = argv[3];
    const unsigned size = argc > 4 ? static_cast<unsigned>(std::wcstoul(argv[4], nullptr, 10)) : 1024u;

    std::printf("== NeoTS2 mesh ingestion (Milestone 3) ==\n");
    std::printf("install: %s\nmodel: %s\n", install.string().c_str(), model.c_str());
    std::printf("MeshPack layout: kVertexFloats=%u floats per vertex (%zu bytes), u32 indices; "
                "stream = position(3) normal(3) uv(2) alpha(1) lightUv(2) color(3) tangent(3)\n",
                render::kVertexFloats, render::kVertexFloats * sizeof(float));

    scene::Assets assets(install);
    scene::SceneBuilder builder(assets);
    const int meshIndex = builder.model(model, {});
    if (meshIndex < 0) {
        std::printf("[FAIL] model '%s' could not be built from the install\n", model.c_str());
        return 1;
    }
    const scene::Scene& scene = builder.scene();
    const scene::Mesh& smesh = scene.meshes[static_cast<std::size_t>(meshIndex)];
    std::printf("[scene] model '%s' -> Scene::meshes[%d], scene::Mesh '%s': %zu source primitives, %zu materials in scene\n", model.c_str(),
                meshIndex, smesh.name.c_str(), smesh.primitives.size(), scene.materials.size());

    render::MeshData data;
    const render::GpuMesh gpu = render::packMesh(smesh, scene.materials, 0, data);
    if (gpu.primitives.empty() || data.vertices.empty() || data.indices.empty()) {
        std::printf("[FAIL] packMesh produced no geometry\n");
        return 1;
    }
    const std::uint32_t vertexCount = static_cast<std::uint32_t>(data.vertices.size() / render::kVertexFloats);
    const std::uint32_t indexCount = static_cast<std::uint32_t>(data.indices.size());
    std::printf("[pack] GpuMesh: %zu packed primitives; MeshData: %u vertices (%zu floats), %u indices, skin bytes=%zu, morph floats=%zu, tooBig=%s\n",
                gpu.primitives.size(), vertexCount, data.vertices.size(), indexCount, data.skin.size(), data.morphs.size(),
                data.tooBig ? "yes" : "no");

    std::vector<PrimRecord> records;
    bool any = false;
    float low[3] = {1e30f, 1e30f, 1e30f}, high[3] = {-1e30f, -1e30f, -1e30f};
    std::uint64_t triangleTotal = 0;
    for (std::size_t i = 0; i < gpu.primitives.size(); ++i) {
        const render::GpuPrimitive& p = gpu.primitives[i];
        PrimRecord r;
        r.firstVertex = p.firstVertex;
        r.vertices = p.vertices;
        r.firstIndex = p.firstIndex;
        r.count = p.count;
        r.material = p.material;
        r.flags = (p.skinned ? 1u : 0u) | (p.lightMapped ? 2u : 0u) | (p.vertexColors ? 4u : 0u) | (p.tangents ? 8u : 0u) | (p.hasBox ? 16u : 0u);
        for (int k = 0; k < 3; ++k) {
            r.low[k] = p.low[k];
            r.high[k] = p.high[k];
        }
        if (p.hasBox) {
            for (int k = 0; k < 3; ++k) {
                low[k] = std::min(low[k], p.low[k]);
                high[k] = std::max(high[k], p.high[k]);
            }
            any = true;
        }
        triangleTotal += r.count / 3;
        records.push_back(r);
        const scene::Material* mat = p.material >= 0 ? &scene.materials[static_cast<std::size_t>(p.material)] : nullptr;
        const std::string head = std::format(
            "[prim {}] material={} alphaMode={} verts={} tris={} firstVertex={} firstIndex={} skinned={} lightMapped={} vcolors={} tangents={} lighterLists={}",
            static_cast<int>(i), static_cast<int>(p.material), mat ? static_cast<int>(mat->alpha) : -1, p.vertices, p.count / 3,
            p.firstVertex, p.firstIndex, p.skinned ? 1 : 0, p.lightMapped ? 1 : 0, p.vertexColors ? 1 : 0, p.tangents ? 1 : 0,
            static_cast<int>(p.lighter.size()), mat ? mat->name.c_str() : "-");
        std::printf("%s\n", head.c_str());
        std::printf("          box=[%.3f %.3f %.3f]..[%.3f %.3f %.3f]\n", p.low[0], p.low[1], p.low[2], p.high[0], p.high[1], p.high[2]);
    }
    if (!any) {
        for (int k = 0; k < 3; ++k) {
            low[k] = 0;
            high[k] = 0;
        }
    }
    std::printf("[bounds] low=(%.4f %.4f %.4f) high=(%.4f %.4f %.4f) size=(%.4f %.4f %.4f) triangles=%llu\n", low[0], low[1], low[2], high[0],
                high[1], high[2], high[0] - low[0], high[1] - low[1], high[2] - low[2], static_cast<unsigned long long>(triangleTotal));

    // Camera framed on the mesh bounds using NeoTS2's own Camera / FrameView math (z up, RH, reversed depth).
    const render::Vec3 center{(low[0] + high[0]) * 0.5f, (low[1] + high[1]) * 0.5f, (low[2] + high[2]) * 0.5f};
    const render::Vec3 extents{high[0] - low[0], high[1] - low[1], high[2] - low[2]};
    const float radius = 0.5f * std::sqrt(extents[0] * extents[0] + extents[1] * extents[1] + extents[2] * extents[2]);
    render::Camera camera;
    camera.target = center;
    camera.up = {0.0f, 0.0f, 1.0f};
    camera.fovY = 0.7f;
    const render::Vec3 dir = render::normalize(render::Vec3{1.0f, -1.0f, 0.6f});
    const float distance = radius / std::tan(camera.fovY * 0.5f) * 1.15f + radius * 0.1f;
    camera.eye = render::add(center, render::scale(dir, distance));
    camera.nearPlane = std::max(0.01f, distance - radius * 1.5f);
    camera.farPlane = distance + radius * 2.0f;
    const render::FrameView fv = render::FrameView::make(camera, size, size);
    std::printf("[camera] eye=(%.3f %.3f %.3f) target=(%.3f %.3f %.3f) up=(0 0 1) fovY=%.3f near=%.3f far=%.3f  picture %ux%u\n",
                camera.eye[0], camera.eye[1], camera.eye[2], camera.target[0], camera.target[1], camera.target[2], camera.fovY,
                camera.nearPlane, camera.farPlane, size, size);
    std::printf("[viewProjection] FrameView::make (row-major, column vectors p' = M p):\n");
    for (int r = 0; r < 4; ++r) {
        std::printf("  [%8.4f %8.4f %8.4f %8.4f]\n", fv.viewProjection.m[r * 4 + 0], fv.viewProjection.m[r * 4 + 1], fv.viewProjection.m[r * 4 + 2],
                    fv.viewProjection.m[r * 4 + 3]);
    }

    const std::uint64_t hash = fnv1a(fnv1a(fnv1a(1469598103934665603ull, data.vertices.data(), data.vertices.size() * sizeof(float)),
                                           data.indices.data(), data.indices.size() * sizeof(std::uint32_t)),
                                     records.data(), records.size() * sizeof(PrimRecord));
    std::printf("[identity] content hash of packed vertices+indices+primitive records: 0x%016llX\n", static_cast<unsigned long long>(hash));

    // Binary dump for the native D3D12 tool.
    std::ofstream out(outPath, std::ios::binary);
    if (!out) {
        std::printf("[FAIL] cannot open %s for writing\n", outPath.string().c_str());
        return 1;
    }
    const char magic[4] = {'N', 'T', 'S', '2'};
    const std::uint32_t version = 4, vf = render::kVertexFloats, primCount = static_cast<std::uint32_t>(records.size()), w = size, h = size;
    out.write(magic, 4);
    out.write(reinterpret_cast<const char*>(&version), 4);
    out.write(reinterpret_cast<const char*>(&vf), 4);
    out.write(reinterpret_cast<const char*>(&vertexCount), 4);
    out.write(reinterpret_cast<const char*>(&indexCount), 4);
    out.write(reinterpret_cast<const char*>(&primCount), 4);
    out.write(reinterpret_cast<const char*>(&w), 4);
    out.write(reinterpret_cast<const char*>(&h), 4);
    out.write(reinterpret_cast<const char*>(fv.viewProjection.m.data()), 16 * sizeof(float));
    out.write(reinterpret_cast<const char*>(low), 3 * sizeof(float));
    out.write(reinterpret_cast<const char*>(high), 3 * sizeof(float));
    out.write(reinterpret_cast<const char*>(camera.eye.data()), 3 * sizeof(float));
    out.write(reinterpret_cast<const char*>(camera.target.data()), 3 * sizeof(float));
    out.write(reinterpret_cast<const char*>(records.data()), static_cast<std::streamsize>(records.size() * sizeof(PrimRecord)));
    out.write(reinterpret_cast<const char*>(data.vertices.data()), static_cast<std::streamsize>(data.vertices.size() * sizeof(float)));
    out.write(reinterpret_cast<const char*>(data.indices.data()), static_cast<std::streamsize>(data.indices.size() * sizeof(std::uint32_t)));
    // v4: one real alpha texture for alpha-tested materials: among the masked materials with an
    // image, the one whose alpha has the most transparent texels (so cutouts are exercised if any exists).
    std::uint32_t texW = 0, texH = 0;
    float texRef = 0.5f;
    std::vector<std::uint8_t> texAlpha;
    std::size_t bestTransparent = 0;
    for (const render::GpuPrimitive& gp : gpu.primitives) {
        if (gp.material < 0 || static_cast<std::size_t>(gp.material) >= scene.materials.size()) continue;
        const scene::Material& m = scene.materials[static_cast<std::size_t>(gp.material)];
        if (m.alpha != scene::AlphaMode::Mask || m.image < 0 || static_cast<std::size_t>(m.image) >= scene.images.size()) continue;
        const scene::Image& img = scene.images[static_cast<std::size_t>(m.image)];
        if (img.width == 0 || img.height == 0 || img.rgba.size() < static_cast<std::size_t>(img.width) * img.height * 4) continue;
        std::vector<std::uint8_t> alpha(static_cast<std::size_t>(img.width) * img.height);
        std::size_t transparent = 0;
        for (std::size_t i = 0; i < alpha.size(); ++i) {
            alpha[i] = img.rgba[i * 4 + 3];
            if ((static_cast<double>(alpha[i]) / 255.0) < m.alphaReference) ++transparent;
        }
        std::printf("[material] masked material '%s' (prim material %d): %ux%u, alphaReference=%.3f, transparent texels %zu/%zu\n", m.name.c_str(),
                    gp.material, img.width, img.height, m.alphaReference, transparent, alpha.size());
        if (texAlpha.empty() || transparent > bestTransparent) {
            texW = img.width; texH = img.height; texRef = m.alphaReference; texAlpha = std::move(alpha); bestTransparent = transparent;
        }
    }
    if (texAlpha.empty()) {
        std::printf("[material] no masked material with an image found: dump carries no alpha texture\n");
    } else {
        std::printf("[material] selected alpha texture: %ux%u, alphaReference=%.3f, transparent texels %zu/%zu\n", texW, texH, texRef, bestTransparent,
                    texAlpha.size());
    }
    out.write(reinterpret_cast<const char*>(&texW), 4);
    out.write(reinterpret_cast<const char*>(&texH), 4);
    out.write(reinterpret_cast<const char*>(&texRef), 4);
    out.write(reinterpret_cast<const char*>(texAlpha.data()), static_cast<std::streamsize>(texAlpha.size()));
    out.close();
    if (!out) {
        std::printf("[FAIL] writing %s failed\n", outPath.string().c_str());
        return 1;
    }
    std::printf("[dump] wrote %s (%llu bytes): header + %u primitive records + %u vertices + %u indices\n", outPath.string().c_str(),
                static_cast<unsigned long long>(std::filesystem::file_size(outPath)), primCount, vertexCount, indexCount);
    return 0;
}
