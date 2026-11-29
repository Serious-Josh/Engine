#pragma once

#include "Scene/Camera.h"
#include "Scene/CameraExposure.h"
#include "Scene/SceneLightingSettings.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>

// ECS phase 9 (9h-3): a scene's view and lighting settings, moved unchanged out of Scene (which 9h removes). 9h-6: the procedural
// demos' legacy sun went with the demos; every scene lights through its Light components. Owned by whoever owns
// the scene: FileSceneRuntime for file scenes and Worlds, each procedural demo for its own. The renderer reads them through
// RendererOptions::viewSettings.
class SceneViewSettings
{
public:
    const std::string& GetEnvironmentReference() const noexcept
    {
        return m_environmentReference;
    }

    void SetEnvironmentReference(std::string value)
    {
        m_environmentReference = std::move(value);
    }

    Camera& GetCamera()
    {
        return m_camera;
    }

    const Camera& GetCamera() const
    {
        return m_camera;
    }

    const SceneLightingSettings& GetLightingSettings() const noexcept
    {
        return m_lightingSettings;
    }

    void SetLightingSettings(SceneLightingSettings settings) noexcept
    {
        m_lightingSettings = settings;
    }

    // The Editor viewport camera's exposure (SceneCameraDocument::exposure); scene Cameras carry their own.
    const CameraExposure& GetViewportExposure() const noexcept
    {
        return m_viewportExposure;
    }

    void SetViewportExposure(const CameraExposure& exposure) noexcept
    {
        m_viewportExposure = exposure;
    }

    static constexpr std::size_t kDisplacementPatchCount = 64;

    void SetDisplacementPatchLODs(const std::array<std::uint32_t, kDisplacementPatchCount>& patchLODs)
    {
        m_displacementPatchLODs = patchLODs;
    }

    const std::array<std::uint32_t, kDisplacementPatchCount>& GetDisplacementPatchLODs() const
    {
        return m_displacementPatchLODs;
    }

private:
    std::string m_environmentReference;
    Camera m_camera;
    SceneLightingSettings m_lightingSettings;
    CameraExposure m_viewportExposure;
    // Temporary camera-selected displacement LOD diagnostic.
    std::array<std::uint32_t, kDisplacementPatchCount> m_displacementPatchLODs{};
};
