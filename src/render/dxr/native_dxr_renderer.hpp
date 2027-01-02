// The native Direct3D 12 / DXR renderer backend (Windows only, NEOTS2_DXR). It owns its device,
// direct queue and DXGI flip-model swapchain on the window SDL made, and satisfies the IRenderer
// contract so the game can draw with it in place of SDL GPU. Opt-in: `--renderer dxr` or the
// launcher's Renderer choice; never the default.
#pragma once

#include "render/frame_plan.hpp"
#include "render/irenderer.hpp"
#include "render/shared_state.hpp"

#include <filesystem>
#include <memory>
#include <string>

namespace ts2::platform {
class Window;
}

namespace ts2::render {

class NativeDxrRenderer final : public RendererState, private ResourceQuery {
public:
    // Throws std::runtime_error saying why when the machine, driver or shaders can't give the
    // native renderer (no DXR tier 1.0, no adapter driving the window's monitor, missing shaders).
    NativeDxrRenderer(platform::Window& window, const std::filesystem::path& shaderFolder);
    ~NativeDxrRenderer() override;

    using IRenderer::upload;
    [[nodiscard]] Capabilities capabilities() const override;
    [[nodiscard]] Prepared prepare(const scene::Scene& scene) const override;
    void upload(Prepared prepared) override;
    [[nodiscard]] Prepared swap(Prepared prepared) override;
    [[nodiscard]] bool uploaded() override;
    void setSprites(const std::vector<std::pair<int, const scene::Image*>>& images) override;
    [[nodiscard]] bool draw(const Camera& camera) override;
    [[nodiscard]] bool deviceLost() const override { return deviceLost_; }
    [[nodiscard]] bool drawToFile(const Camera& camera, unsigned width, unsigned height, const std::filesystem::path& path) override;
    [[nodiscard]] std::optional<scene::Image> drawViewToImage(const Camera& camera, unsigned width, unsigned height) override;
    [[nodiscard]] std::optional<scene::Image> drawInstancesToImage(const Camera& camera, unsigned width, unsigned height,
                                                                   std::optional<scene::ObjectLighting> lighting, bool gameAlpha = false) override;
    std::string backend() const override;
    std::string device() const override;
    void benchmark(const Camera& camera, unsigned width, unsigned height, int frames) override;
    void addMaterials(const scene::Scene& scene) override;
    void addMeshes(const scene::Scene& scene) override;
    void replaceMeshes(const scene::Scene& scene, const std::vector<std::size_t>& indexes) override;
    void setImages(const scene::Scene& scene, const std::vector<int>& indexes, bool fade = false, bool levels = false) override;
    void setImagePixels(int index, const scene::Image& image) override;
    void setLightMapFade(float fade) override;
    void setLightMapFadeFrom(const std::map<int, scene::Image>& images) override;
    void setSkybox(const std::vector<scene::Image>& faces) override;
    void setSunCasters(std::vector<std::uint8_t> casters) override;
    void setShadowOptions(const scene::objectshadow::Options& options) override;
    void setAmbientOcclusion(float strength) override;
    void setAmbientOcclusionHalfSize(bool half) override;
    void setTerrainLightMap(const scene::Image& lightMap) override;
    void setNeighborhoodSky(const std::vector<scene::Image>& faces) override;
    void setSurroundings(const scene::Scene& scene) override;
    void setWaitForScreen(bool on) override;

private:
    // What the frame plan asks about the uploaded scene (see ResourceQuery). The mesh list and the
    // scene's images are real; no environment cube image is uploaded (M6 reflects the scene by
    // ray tracing in place of the cube sample) and no skinned mesh is uploaded yet.
    [[nodiscard]] const std::vector<GpuMesh>& meshes() const override;
    [[nodiscard]] bool hasImage(int index) const override;
    [[nodiscard]] bool hasEnvCube(int index) const override;
    [[nodiscard]] bool hasFadeFrom(int index) const override;
    [[nodiscard]] float lightMapFade() const override { return 0.0f; }
    [[nodiscard]] bool skinReady(std::uint32_t buffers) const override;

    // Re-packs the scene's meshes and uploads them again (full fallback path).
    void rebuildScene(const scene::Scene& scene);
    // Applies geometry/image changes incrementally when possible; falls back to rebuildScene.
    void updateSceneGeometry(const scene::Scene& scene, const std::vector<std::size_t>& replaced);

    struct Impl;
    struct SceneState;
    std::unique_ptr<Impl> impl_;
    std::shared_ptr<SceneState> scene_;
    bool deviceLost_ = false;
    int failedFrames_ = 0;
    bool shadowProxyLogged_ = false;
    void noteFrame(bool worked);
};

} // namespace ts2::render
