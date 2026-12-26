#pragma once

#include "Editor/AssetPreviewStageRequest.h"
#include "Renderer/Material.h"
#include "Renderer/Matter/MatterFrame.h"
#include "Renderer/Texture.h"
#include "Scene/FileSceneAssetCatalog.h"
#include "Scene/Scene.h"
#include "Scene/SceneLighting.h"
#include "Scene/SceneViewSettings.h"

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

class ProjectAssetRegistry;
class Renderer;
class Shader;
struct RendererOptions;

// Asset editor stage 2 (build/asseteditors/stage2/DESIGN.md section 3): the scene an asset tab's Full view renders. It has its
// own asset catalog (its own meshes, materials and texture copies, D5), its own Scene (the asset, a ground plane) and its own
// lights (the Studio rig: three rectangular Area Lights, D1), and lives in the renderer's AssetPreview scene slot. The level's
// slot is untouched; nothing here drains the GPU (D6) except the one-time Studio environment (Renderer::UseStudioEnvironment).
class AssetPreviewStage
{
public:
    struct Services
    {
        Renderer* renderer = nullptr;
        const ProjectAssetRegistry* registry = nullptr;
        const Shader* vertexShader = nullptr;
        const Shader* pixelShader = nullptr;
    };

    AssetPreviewStage() = default;
    AssetPreviewStage(const AssetPreviewStage&) = delete;
    AssetPreviewStage& operator=(const AssetPreviewStage&) = delete;

    // Between frames, with no recording open, before the preview frame: loads or reloads what the request shows and
    // publishes the working copy's parameters. Returns true when the slot can render this frame.
    bool Update(const AssetPreviewStageRequest& request, const Services& services);

    // The preview frame's options: the level frame's resolved configuration (lighting mode, quality, upscaler, post
    // processing) with every scene-derived input replaced by the lighting preset's (Level environment copies the level's sky
    // inputs from `options` first). Also selects the slot's environment. False when the Studio environment is unavailable.
    bool ConfigureFrame(RendererOptions& options, Renderer& renderer);

    // A note for the toolbar while Ready (Level environment without an open level), else empty.
    const std::string& GetNotice() const noexcept
    {
        return m_notice;
    }

    Scene& GetScene() noexcept
    {
        return *m_scene;
    }

    SceneViewSettings& GetViewSettings() noexcept
    {
        return m_view;
    }

    // A preview frame failed: the stage stops rendering until the request changes (the tab shows Fast with `message`).
    void Fail(const std::string& message, Renderer& renderer);

    // Background release (D6): the slot retires once its last frame completed; the catalog and scenes follow once no
    // retired slot remains.
    void Release(Renderer& renderer);
    // Every frame: frees what released slots no longer use.
    void Collect(Renderer& renderer);
    // Engine shutdown: releases, drains and frees everything (Renderer still alive).
    void Shutdown(Renderer& renderer);

    AssetPreviewStageStatus::State GetState() const noexcept
    {
        return m_state;
    }

    const std::string& GetMessage() const noexcept
    {
        return m_message;
    }

    bool HasResources() const noexcept
    {
        return m_catalog != nullptr || !m_retired.empty();
    }

    // Diagnostics: how often the scene was built, and the last build's milliseconds.
    // What the last rendered preview frame showed (set by the Engine after a frame it rendered).
    const AssetPreviewStageSubject& GetRenderedSubject() const noexcept
    {
        return m_renderedSubject;
    }

    void SetRenderedSubject(AssetPreviewStageSubject subject)
    {
        m_renderedSubject = std::move(subject);
    }

    std::uint64_t GetBuildCount() const noexcept
    {
        return m_buildCount;
    }

    double GetLastBuildMilliseconds() const noexcept
    {
        return m_lastBuildMilliseconds;
    }

    const Material* GetAssetMaterial() const noexcept
    {
        return m_assetMaterial;
    }

    // Matter MP3b (Josh's feedback #1): a Substance tab's particles for the preview frame (the Engine hands them to the renderer):
    // one emitter of the working substance 2 m above the floor, pointing down, in a Matter Volume over the floor. Empty for other
    // tabs (and the level's particles are not drawn in the preview). After Update and ConfigureFrame.
    void CaptureMatter(MatterFrameInput& frame, double deltaSeconds, const ProjectAssetRegistry& registry);

private:
    // What a scene build depends on: a change rebuilds the scene (the slot is re-initialized in the background).
    struct StructureKey
    {
        std::filesystem::path projectRoot;
        std::string assetReference;
        bool meshTab = false;
        MaterialPreviewShape shape = MaterialPreviewShape::Sphere;
        std::string meshReference;
        bool ground = true;
        std::string savedBytes;
        // Mesh tabs: each slot's default material ("slot=reference;"), so an edited default rebuilds the view.
        std::string slotDefaults;
        // Matter MP3b: a Substance tab (the floor only; the particles are not scene objects).
        bool substance = false;

        bool operator==(const StructureKey&) const = default;
    };

    // Matter MP3b: the Substance preview's rows (the working copy at row 0, its glint row, and the substances it turns into, read
    // from their files), the sprite atlases being loaded and the resident ones with their leases.
    struct SubstanceRows
    {
        std::vector<MatterSubstanceGpu> rows;
        std::vector<std::pair<std::uint32_t, std::string>> pendingSprites;
        std::vector<Texture*> spriteTextures;
        std::unordered_map<const Texture*, Texture::Dependency> leases;
    };

    // Kept until no retired slot can still reference them.
    struct Retired
    {
        std::unique_ptr<FileSceneAssetCatalog> catalog;
        std::unique_ptr<Scene> scene;
        std::unique_ptr<Material> groundMaterial;
        // Matter MP3b: the Substance preview's sprite leases (textures of the retired catalog).
        std::unordered_map<const Texture*, Texture::Dependency> spriteLeases;
    };

    std::unique_ptr<FileSceneAssetCatalog> m_catalog;
    std::filesystem::path m_catalogProject;
    std::string m_catalogAsset;
    std::unique_ptr<Scene> m_scene = std::make_unique<Scene>();
    std::unique_ptr<Material> m_groundMaterial;
    std::vector<Retired> m_retired;
    SceneViewSettings m_view;
    SceneLightingSnapshot m_studioLighting;
    AssetPreviewLighting m_frameLighting = AssetPreviewLighting::Studio;
    float m_frameTimeOfDayHours = 10.0f;
    bool m_frameVolumetrics = false;
    float m_frameHazeDensity = 0.02f;
    bool m_frameWind = false;
    float m_frameWindStrength = 1.0f;
    float m_frameWindDirectionDegrees = 0.0f;
    // Matter MP3b: the frame's Substance preview (none for other tabs), its rows (built for m_substanceRowsFor) and the wind velocity
    // ConfigureVolumetricsAndWind resolved.
    std::optional<SubstancePreviewRequest> m_frameSubstance;
    std::optional<SubstanceData> m_substanceRowsFor;
    SubstanceRows m_substanceRows;
    Vector3 m_frameWindVelocity{0.0f, 0.0f, 0.0f};
    // The wind clock (seconds the preview's wind ran) and its identity, new with every scene build (the springs start at rest).
    double m_windSeconds = 0.0;
    std::uint64_t m_windClockIdentity = 0;
    std::string m_notice;
    Material* m_assetMaterial = nullptr;

    std::optional<StructureKey> m_built;
    std::optional<StructureKey> m_failedKey;
    std::string m_publishedDraft;
    AssetPreviewStageStatus::State m_state = AssetPreviewStageStatus::State::Idle;
    std::string m_message;
    MaterialPreviewView m_frameView;
    AssetPreviewStageSubject m_renderedSubject;
    std::uint64_t m_buildCount = 0;
    double m_lastBuildMilliseconds = 0.0;

    bool Build(const StructureKey& key, const AssetPreviewStageRequest& request, const Services& services);
    bool EnsureCatalog(const StructureKey& key, const Services& services);
    void RetireCurrent(Renderer& renderer, bool catalogToo);
    void BuildStudioLighting();
    static SceneLightingSnapshot BuildProjectSkyLighting(float timeOfDayHours);
    void ConfigureVolumetricsAndWind(RendererOptions& options, Renderer& renderer, AssetPreviewLighting preset);
    void UpdateCamera(const MaterialPreviewView& view);
    void PublishDraft(const AssetPreviewStageRequest& request, Renderer& renderer);
    void BuildSubstanceRows(const SubstanceData& draft, const std::filesystem::path& projectRoot, const ProjectAssetRegistry& registry);
};
