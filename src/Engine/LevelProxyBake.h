#pragma once

#include "Engine/LevelFiles.h"
#include "Scene/LevelStreamingSettings.h"
#include "assets/ProjectAssetRegistry.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

class ProjectPaths;

// Bakes a Local Level's distant stand-in (assets/LevelProxyBuilder.h) from the level's saved file: nothing is loaded into the scene, so
// a World of any size can be baked one level at a time. The result is an ordinary mesh, material and textures in the project's
// WorldBakes folders, which the level's streaming settings name.
namespace LevelProxyBake
{
    using Project = LevelFiles::Project;

    struct Level
    {
        std::string id;
        std::string name;
        std::filesystem::path relativePath;
        LevelStreamingSettings streaming;
        // LevelStreaming::Level::byDistance.
        bool byDistance = true;
    };

    // Everything the stand-in of a level depends on, as text. The level's place in the World, its lights and its moving objects do not
    // change it. Any thread.
    std::expected<std::string, std::string> InputHash(const Project& project, const Level& level);

    struct Files
    {
        // Without one, the level has nothing to show from far away.
        bool empty = true;
        std::string inputHash;
        // Where the bake wrote them, under Cache. Removed with this object.
        std::filesystem::path directory;
        // What the files are called in the project, without extension.
        std::string name;
        bool emission = false;
        float emissionNits = 0.0f;

        std::size_t objects = 0;
        std::size_t sourceTriangles = 0;
        std::size_t triangles = 0;
        std::uint32_t textureSize = 0;
        float error = 0.0f;
        // What was left out, for the report.
        std::vector<std::string> notes;

        Files() = default;
        Files(Files&& other) noexcept;
        Files& operator=(Files&& other) noexcept;
        ~Files();
    };

    // Any thread.
    std::expected<Files, std::string> Bake(const Project& project, const Level& level, unsigned threads, const std::atomic<bool>& cancel);

    // Main thread: moves the files into the project and registers them, all or nothing. Returns what the level's streaming settings name.
    std::expected<LevelProxyAsset, std::string> Publish(const ProjectPaths& paths, ProjectAssetRegistry& registry, const Files& files);
}
