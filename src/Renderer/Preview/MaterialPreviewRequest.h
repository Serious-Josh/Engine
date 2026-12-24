#pragma once

#include "Renderer/ShaderData.h"
#include <d3d12.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <algorithm>
#include <array>
#include <cmath>
#include <optional>

// Asset editor tabs AE2/AE8: an asset tab's interactive view of the preview. Without one the preview is the fixed 256x256
// Inspector sphere (unchanged, so thumbnails and the Inspector look as before).
enum class MaterialPreviewShape : std::uint8_t
{
    Sphere,
    Cube,
    Plane,
    Cylinder,
    // The mesh named by meshReference (a mesh dragged onto a material's viewport, or a mesh tab's own mesh).
    Mesh
};

enum class MaterialPreviewDrawMode : std::uint8_t
{
    Lit,
    Unlit,
    Wireframe,
    ShadedWireframe
};

enum class MaterialPreviewLighting : std::uint8_t
{
    // The three-light studio of the Inspector and thumbnails.
    Studio,
    // An analytic sky: blue sky light from above, warm ground bounce, one sun.
    Sky
};

struct MaterialPreviewView
{
    // The viewport in pixels.
    unsigned int width = 0;
    unsigned int height = 0;

    // Orbit camera around target: yaw and pitch in radians, distance in preview units (the shape's radius is 1).
    float yaw = 0.0f;
    float pitch = 0.0f;
    float distance = 0.0f;
    float target[3] = {0.0f, 0.0f, 0.0f};

    MaterialPreviewShape shape = MaterialPreviewShape::Sphere;
    std::string meshReference;
    // The mesh's level of detail (0 = full detail).
    unsigned int meshLevel = 0;

    MaterialPreviewDrawMode drawMode = MaterialPreviewDrawMode::Lit;
    MaterialPreviewLighting lighting = MaterialPreviewLighting::Studio;
    bool ground = true;
    // Mesh view (asset editor stage 2, P5-1): the material slot (index in slot order) drawn with the request's material; the
    // other submeshes are neutral grey. -1: every submesh takes the material.
    int meshSlot = -1;

    bool operator==(const MaterialPreviewView&) const = default;
};

// The default orbit: the Inspector sphere's camera (eye (2.6, 1.7, -3.2) looking at the origin).
inline MaterialPreviewView DefaultMaterialPreviewView()
{
    MaterialPreviewView view;
    view.yaw = std::atan2(2.6f, -3.2f);
    view.pitch = std::atan2(1.7f, std::sqrt(2.6f * 2.6f + 3.2f * 3.2f));
    view.distance = std::sqrt(2.6f * 2.6f + 1.7f * 1.7f + 3.2f * 3.2f);
    return view;
}

// The orbit camera's eye and view-projection (the renderer and the Editor's overlays use the same one).
struct MaterialPreviewCamera
{
    Matrix4 viewProjection = Matrix4::Identity();
    Vector3 eye;
};

inline MaterialPreviewCamera ComputeMaterialPreviewCamera(const MaterialPreviewView& view)
{
    constexpr float verticalFov = 0.65f;
    const Vector3 target{view.target[0], view.target[1], view.target[2]};
    const float cosinePitch = std::cos(view.pitch);
    const Vector3 direction{std::sin(view.yaw) * cosinePitch, std::sin(view.pitch), std::cos(view.yaw) * cosinePitch};
    const float aspect = view.height > 0 ? float(view.width) / float(view.height) : 1.0f;
    MaterialPreviewCamera camera;
    camera.eye = target + direction * view.distance;
    // Near and far follow the distance so zooming far out or close in keeps depth precision.
    const float nearPlane = (std::max)(0.01f, view.distance * 0.02f);
    const float farPlane = view.distance + 40.0f;
    camera.viewProjection = Matrix4::Perspective(verticalFov, aspect, nearPlane, farPlane) *
        Matrix4::LookAt(camera.eye, target, Vector3{0.0f, 1.0f, 0.0f});
    return camera;
}

// Owned CPU snapshot; texture descriptors remain invalid until texture support exists.
struct MaterialPreviewRequest
{
    std::filesystem::path projectRoot;
    std::string materialIdentity;
    std::uint64_t revision = 0;

    GPUMaterial material{};

    // Temporary Inspector orientation, independent of material/scene persistence.
    float yaw = 0.0f;
    float pitch = 0.0f;

    // Base, normal, roughness, metallic, ARM, AO, height, opacity, emission, subsurface color (canonical references in
    // cooked slot order; opacity is MaterialOpacityTexture, prepared as ProjectTextureInterpretation::Opacity).
    std::array<std::optional<std::string>, 10> textures;
    unsigned int dependencyRevision = 0;

    // Asset editor tabs: the interactive view; absent for the Inspector's fixed sphere.
    std::optional<MaterialPreviewView> view;
};

// Borrowed display descriptor. Renderer owns it; valid only during the current UI frame.
struct MaterialPreviewImage
{
    D3D12_GPU_DESCRIPTOR_HANDLE srv{};
    std::filesystem::path projectRoot;
    std::string materialIdentity;
    std::uint64_t revision = 0;

    // Saved-thumbnail cache entry that produced this image. The serial changes whenever the entry is
    // reassigned, so a retained (slot, serial) pair can never resolve to a recycled image.
    size_t cacheSlot = SIZE_MAX;
    std::uint64_t cacheSerial = 0;

    // The part of the image the view covers (an interactive view renders into a larger, reused target).
    float uvMax[2] = {1.0f, 1.0f};
};
