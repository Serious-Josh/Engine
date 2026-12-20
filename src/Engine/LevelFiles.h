#pragma once

#include "Math/Matrix4.h"
#include "assets/ProjectAssetRegistry.h"

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

struct ImportedMesh;
struct SceneDocument;
struct SceneObjectDocument;

// Levels and their assets read from the project's saved files, with nothing loaded into the scene: what the World's bakes work from.
// Any thread. Failures are thrown as std::runtime_error.
namespace LevelFiles
{
    // The project as it was when the bake started. A bake reads nothing else that can change.
    struct Project
    {
        std::filesystem::path root;
        std::shared_ptr<const ProjectAssetRegistry> registry;
    };

    // Of the file's content, remembered while the file does not change.
    std::string DigestOf(const std::filesystem::path& path);

    // What a reference resolves to; none for a built-in asset.
    std::optional<std::filesystem::path> Resolve(const Project& project, const std::string& reference, AssetType type,
        const AssetRecord** record = nullptr);

    // Through the project's mesh cache, so a mesh the Editor has imported is not imported again.
    std::shared_ptr<const ImportedMesh> LoadMesh(const Project& project, const std::string& reference);

    // A level's saved objects and where they are.
    class Level
    {
    public:
        // `placement`: the level's own place. Without it, the objects are placed as the level's file has them.
        Level(const Project& project, const std::filesystem::path& relativePath, const std::optional<Matrix4>& placement = std::nullopt);

        // A document already read, in its own place.
        explicit Level(std::shared_ptr<const SceneDocument> document);

        struct Object
        {
            const SceneObjectDocument* object = nullptr;
            Matrix4 world;
            // It, or an object it belongs to, is moved by physics or a character controller.
            bool moves = false;
        };

        // In order of their ids: the file's order does not matter.
        const std::vector<Object>& Objects() const noexcept
        {
            return m_objects;
        }

        const SceneDocument& Document() const noexcept
        {
            return *m_document;
        }

    private:
        void Place(const std::string& name, const std::optional<Matrix4>& placement);

        std::shared_ptr<const SceneDocument> m_document;
        std::vector<Object> m_objects;
    };
}
