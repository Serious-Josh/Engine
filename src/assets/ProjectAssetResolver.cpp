
#include "assets/ProjectAssetResolver.h"

#include <chrono>
#include <mutex>
#include <string>
#include <system_error>
#include <unordered_map>

namespace
{
    // Resolving directory aliases opens every path component on disk (about 0.3 ms per asset), and level streaming resolves the
    // same assets many times. The answer only changes when a folder, link or junction is replaced, so it is kept for a while.
    // Whether the file still exists is checked on every call.
    class CanonicalPaths
    {
        public:
            std::filesystem::path Resolve(const std::filesystem::path& path, bool mustExist, std::error_code& error)
            {
                const auto now = std::chrono::steady_clock::now();
                error.clear();

                {
                    const std::lock_guard lock(m_mutex);
                    const auto found = m_paths.find(path.native());

                    if(found != m_paths.end() && now - found->second.resolvedAt < kLifetime)
                    {
                        return found->second.resolved;
                    }
                }

                std::filesystem::path resolved = mustExist ? std::filesystem::canonical(path, error) :
                    std::filesystem::weakly_canonical(path, error);

                if(error)
                {
                    return {};
                }

                const std::lock_guard lock(m_mutex);

                if(m_paths.size() >= kCapacity)
                {
                    m_paths.clear();
                }

                m_paths.insert_or_assign(path.native(), Entry{resolved, now});
                return resolved;
            }

            void Forget(const std::filesystem::path& path)
            {
                const std::lock_guard lock(m_mutex);
                m_paths.erase(path.native());
            }

        private:
            static constexpr std::chrono::seconds kLifetime{30};
            static constexpr std::size_t kCapacity = 65536;

            struct Entry
            {
                std::filesystem::path resolved;
                std::chrono::steady_clock::time_point resolvedAt;
            };

            std::mutex m_mutex;
            std::unordered_map<std::wstring, Entry> m_paths;
    };

    CanonicalPaths& ResolvedPaths()
    {
        static CanonicalPaths paths;
        return paths;
    }

    bool IsContainedWithin(
        const std::filesystem::path& child,
        const std::filesystem::path& directory)
    {
        const auto relative = child.lexically_relative(directory);

        if(relative.empty() || relative.is_absolute())
        {
            return false;
        }

        for(const auto& component : relative)
        {
            if(component == "..")
            {
                return false;
            }
        }

        return relative != ".";
    }

    std::filesystem::path GetCategoryDirectory(
        const ProjectPaths& paths,
        AssetType type)
    {
        switch(type){
            case AssetType::Material:
                return paths.GetMaterialsDirectory();

            case AssetType::Mesh:
                return paths.GetMeshesDirectory();
            case AssetType::AcousticMaterial:
            case AssetType::DecalMaterial:
            case AssetType::ProbeBatch:
            case AssetType::BakedReflections:
            case AssetType::BakedPathing:
            case AssetType::VoxelRegion:
            case AssetType::VoxelManifest:
            case AssetType::Scene:
                return paths.GetRoot();
            case AssetType::Script:
                return paths.GetScriptsDirectory();
            case AssetType::AudioBank:
                return paths.GetAudioBanksDirectory();

            case AssetType::Texture:
                // Textures may live anywhere below the project's asset root.
                return paths.GetRoot();

            default:
                return {};
        }
    }
}

AssetResolution ProjectAssetResolver::Resolve(
    const ProjectPaths& projectPaths,
    const ProjectAssetRegistry& registry,
    const AssetID& id)
{
    namespace fs = std::filesystem;

    const AssetRecord* record = registry.Find(id);

    if(!record)
    {
        return { AssetAvailability::NotRegistered, {} };
    }

    if(!ValidateAssetRecord(*record))
    {
        return { AssetAvailability::InvalidPath, {} };
    }

    const fs::path categoryDirectory = GetCategoryDirectory(projectPaths, record->type);

    if(categoryDirectory.empty() ||
       projectPaths.GetRoot().empty() ||
       !projectPaths.GetRoot().is_absolute())
    {
        return { AssetAvailability::InvalidPath, {} };
    }

    const fs::path candidate = projectPaths.GetRoot() / record->relativePath;

    std::error_code error;

    // Resolve existing directory aliases, including junctions.
    const fs::path resolvedRoot = ResolvedPaths().Resolve(projectPaths.GetRoot(), true, error);

    if(error)
    {
        return { AssetAvailability::Unreadable, {} };
    }

    const fs::path resolvedCategory = ResolvedPaths().Resolve(categoryDirectory, true, error);

    if(error)
    {
        return { AssetAvailability::Unreadable, {} };
    }

    // Texture resolution uses the root itself; other category directories
    // must still remain strictly inside it, including through junctions.
    const bool textureRoot = (record->type == AssetType::Texture || record->type == AssetType::AcousticMaterial || record->type == AssetType::ProbeBatch ||
        record->type == AssetType::BakedReflections || record->type == AssetType::BakedPathing || record->type == AssetType::VoxelRegion ||
        record->type == AssetType::VoxelManifest || record->type == AssetType::Scene ||
        record->type == AssetType::DecalMaterial) &&
        resolvedCategory == resolvedRoot;

    if(!textureRoot && !IsContainedWithin(resolvedCategory, resolvedRoot))
    {
        return { AssetAvailability::InvalidPath, {} };
    }

    // weakly_canonical resolves existing path components even when
    // the final asset file does not exist.
    const fs::path resolvedCandidate = ResolvedPaths().Resolve(candidate, false, error);

    if(error)
    {
        return { AssetAvailability::Unreadable, {} };
    }

    if(!IsContainedWithin(resolvedCandidate, resolvedCategory))
    {
        return { AssetAvailability::InvalidPath, {} };
    }

    const fs::file_status status = fs::status(resolvedCandidate, error);

    // A missing file may come back as a link to somewhere else.
    if(error || !fs::exists(status))
    {
        ResolvedPaths().Forget(candidate);
    }

    if(error == std::errc::no_such_file_or_directory)
    {
        return { AssetAvailability::Missing, {} };
    }

    if(error)
    {
        return { AssetAvailability::Unreadable, {} };
    }

    if(!fs::exists(status))
    {
        return { AssetAvailability::Missing, {} };
    }

    if(!fs::is_regular_file(status))
    {
        return { AssetAvailability::InvalidPath, {} };
    }

    return {
        AssetAvailability::Available,
        resolvedCandidate
    };
}

std::filesystem::path ProjectAssetResolver::ResolveForWarm(const std::filesystem::path& projectRoot,
    const std::filesystem::path& relativePath)
{
    std::error_code error;
    std::filesystem::path resolved = ResolvedPaths().Resolve(projectRoot / relativePath, false, error);
    return error ? std::filesystem::path{} : resolved;
}

void ProjectAssetResolver::Warm(const std::filesystem::path& projectRoot, const std::vector<std::filesystem::path>& relativePaths)
{
    std::error_code error;

    for(const std::filesystem::path& relative : relativePaths)
    {
        const std::filesystem::path resolved = ResolvedPaths().Resolve(projectRoot / relative, false, error);

        if(!error)
        {
            std::filesystem::status(resolved, error);
        }
    }
}
