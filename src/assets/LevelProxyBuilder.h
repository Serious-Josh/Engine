#pragma once

#include "Math/Matrix4.h"
#include "assets/ImportedMesh.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <vector>

// Builds a Local Level's distant stand-in: its opaque surfaces merged into one simplified mesh, with one set of small textures baked
// from the surfaces it replaces. CPU only, safe from any thread; the same input gives the same output whatever the thread count.
namespace LevelProxy
{
    // An RGBA8 texture's levels, finest first. Colour textures hold sRGB values.
    struct Image
    {
        struct Level
        {
            std::uint32_t width = 0;
            std::uint32_t height = 0;
            std::vector<std::uint8_t> pixels;
        };

        std::vector<Level> levels;
        bool srgb = false;
    };

    // The part of a material that shows from far away. Textures multiply their factors.
    struct Material
    {
        std::array<float, 3> baseColor{1.0f, 1.0f, 1.0f};
        float roughness = 0.5f;
        float metallic = 0.0f;
        // Nits.
        std::array<float, 3> emission{0.0f, 0.0f, 0.0f};
        // Surfaces with less opacity than this are holes; 0 for an opaque material.
        float opacityCutoff = 0.0f;
        float opacity = 1.0f;
        bool vertexColorTint = false;
        std::array<float, 2> uvTiling{1.0f, 1.0f};
        std::array<float, 2> uvOffset{0.0f, 0.0f};

        std::shared_ptr<const Image> baseColorMap;
        std::shared_ptr<const Image> emissionMap;
        // Green is roughness, blue is metalness.
        std::shared_ptr<const Image> armMap;
        // Red.
        std::shared_ptr<const Image> roughnessMap;
        std::shared_ptr<const Image> metallicMap;
        // Null: the base colour map's alpha.
        std::shared_ptr<const Image> opacityMap;
        bool opacityFromAlpha = true;
    };

    struct Object
    {
        std::shared_ptr<const ImportedMesh> mesh;
        // To the level's own space.
        Matrix4 world = Matrix4::Identity();
        // By the mesh's material slot. Null: that part is left out (glass).
        std::vector<std::shared_ptr<const Material>> materials;
    };

    struct Settings
    {
        // Metres the stand-in may deviate, and the size of one texel: about a pixel at the distance it is first seen from.
        float tolerance = 0.2f;
        std::uint32_t maximumTriangles = 20'000;
        // Plants' leaves come on top: neighbours are joined into at most this many, two triangles each.
        std::uint32_t maximumLeaves = 20'000;
        std::uint32_t maximumTextureSize = 1024;
        unsigned threads = 1;
        const std::atomic<bool>* cancel = nullptr;
    };

    struct Result
    {
        // Tangents are not set; a material slot "default" covers every triangle.
        std::vector<Vertex> vertices;
        std::vector<std::uint32_t> indices;

        // Square RGBA8 images. baseColor and emission are sRGB; arm is occlusion (1), roughness, metalness; normal is tangent-space.
        std::uint32_t textureSize = 0;
        std::vector<std::uint8_t> baseColor;
        std::vector<std::uint8_t> normal;
        std::vector<std::uint8_t> arm;
        // Empty without emissive surfaces; otherwise multiplied by emissionNits.
        std::vector<std::uint8_t> emission;
        float emissionNits = 0.0f;

        std::size_t sourceTriangles = 0;
        float error = 0.0f;
        float texelSize = 0.0f;
    };

    inline constexpr const char* Cancelled = "Cancelled.";

    // An empty result (no triangles) when nothing in the level is large enough to show.
    std::expected<Result, std::string> Build(std::span<const Object> objects, const Settings& settings);
}
