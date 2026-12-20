#include "assets/ProjectCompositeWorld.h"

#include "Core/JobPool.h"
#include "Project/ProjectPaths.h"
#include "Scene/SceneDocumentCache.h"
#include "assets/AssetReconciliationTransaction.h"
#include "assets/ProjectAssetRegistry.h"
#include "assets/ProjectSceneMembership.h"
#include "Scene/SceneHierarchy.h"

#include <atomic>
#include <exception>
#include <unordered_map>

namespace ProjectCompositeWorld
{
    namespace
    {
        bool Fail(std::string& error, std::string message)
        {
            error = std::move(message);
            return false;
        }

        bool ParseSource(const ProjectPaths& paths, const std::filesystem::path& relativePath, CompositeWorldSource& source,
            std::string& error)
        {
            std::string parseError;
            SceneDocumentCache::Parsed parsed;

            if(!SceneDocumentCache::Parse(paths.GetRoot() / relativePath, source.bytes, parsed, &parseError, "ProjectCompositeWorld"))
            {
                return Fail(error, "Cannot read " + relativePath.generic_string() + ": " + parseError);
            }

            source.document = SceneDocumentCache::Copy(*parsed.document);
            source.relativePath = relativePath;
            return true;
        }

        // Reads every member's file (`locals` holds their paths) on the job pool. With `opens`, a level that does not open loaded
        // keeps only its summary; `tooLarge` is set when the levels it names do not fit in one runtime together.
        bool ReadMembers(const ProjectPaths& paths, const SceneDocument& world, const LevelChoice* opens,
            std::vector<CompositeWorldSource>& locals, bool& tooLarge, std::string& error)
        {
            const std::size_t capacity = SceneHierarchy::Policy{}.maxObjects;
            std::atomic<std::size_t> resident = world.objects.size();
            std::vector<std::string> failures(locals.size());

            try
            {
                AssetReconciliationTransaction::Reader reader(paths);
                JobPool::Pool::Shared().ParallelFor(locals.size(), 4, [&](std::size_t begin, std::size_t end)
                {
                    for(std::size_t index = begin; index < end; ++index)
                    {
                        CompositeWorldSource& local = locals[index];
                        const std::filesystem::path relativePath = local.relativePath;
                        std::string failure;

                        if(!reader.Read(relativePath, local.bytes, failure))
                        {
                            failures[index] = "Cannot read " + relativePath.generic_string() + ": " + failure;
                            continue;
                        }

                        if(!ParseSource(paths, relativePath, local, failures[index]) || !opens)
                        {
                            continue;
                        }

                        const bool opening = (*opens)(world.id, world.members[index], false);
                        const std::size_t total = opening ? resident += local.document.objects.size() + 1 : resident.load();

                        if(!opening || (total > capacity && !(*opens)(world.id, world.members[index], true)))
                        {
                            local.Release();
                        }
                    }
                });
            }
            catch(const std::exception& exception)
            {
                return Fail(error, exception.what());
            }

            for(std::string& failure : failures)
            {
                if(!failure.empty())
                {
                    return Fail(error, std::move(failure));
                }
            }

            tooLarge = opens && resident > capacity;

            for(std::size_t index = 0; tooLarge && index < locals.size(); ++index)
            {
                if(!locals[index].released && !(*opens)(world.id, world.members[index], true))
                {
                    locals[index].Release();
                }
            }

            return true;
        }

        bool LoadWorld(const ProjectPaths& paths, const ProjectAssetRegistry& registry, const std::filesystem::path& worldPath,
            const LevelChoice* opens, bool everyLevelResident, CompositeWorld& composite, std::string& error);
    }

    bool ReadSource(const ProjectPaths& paths, const std::filesystem::path& relativePath, CompositeWorldSource& source,
        std::string& error)
    {
        std::string loadError;

        // The exact bytes are kept as the save baseline: Save hands them to the transaction as the expected original, so a file
        // changed on disk since it was read is never overwritten. The document is parsed once per content (W6.0) and copied,
        // because composition edits it.
        if(!AssetReconciliationTransaction::ReadExisting(paths, relativePath, source.bytes, loadError))
        {
            return Fail(error, "Cannot read " + relativePath.generic_string() + ": " + loadError);
        }

        return ParseSource(paths, relativePath, source, error);
    }

    bool Load(const ProjectPaths& paths, const ProjectAssetRegistry& registry, const std::filesystem::path& worldPath,
        CompositeWorld& composite, std::string& error, bool everyLevelResident)
    {
        return LoadWorld(paths, registry, worldPath, nullptr, everyLevelResident, composite, error);
    }

    bool Open(const ProjectPaths& paths, const ProjectAssetRegistry& registry, const std::filesystem::path& worldPath,
        const LevelChoice& opens, CompositeWorld& composite, std::string& error)
    {
        return LoadWorld(paths, registry, worldPath, &opens, false, composite, error);
    }

    namespace
    {
    bool LoadWorld(const ProjectPaths& paths, const ProjectAssetRegistry& registry, const std::filesystem::path& worldPath,
        const LevelChoice* opens, bool everyLevelResident, CompositeWorld& composite, std::string& error)
    {
        std::error_code relativeError;
        const auto worldRelative = std::filesystem::relative(worldPath, paths.GetRoot(), relativeError);

        if(relativeError || worldRelative.empty() || *worldRelative.begin() == "..")
        {
            return Fail(error, "The World " + worldPath.string() + " is not inside the project.");
        }

        CompositeWorldSource world;

        if(!ReadSource(paths, worldRelative, world, error))
        {
            return false;
        }

        // Project-wide view: each member must be a registered scene and no other World may list it.
        std::vector<ProjectSceneMembership::SceneInfo> scenes;
        std::vector<std::string> problems;

        // An unreadable scene elsewhere in the project does not block this World: members are read and validated individually
        // below, and the scan still returns every readable scene. (An unreadable *other* World cannot be checked for a double claim;
        // W2 membership transactions never create one.) ECS phase 8 (8e): the claim check needs only each scene's kind and members,
        // so headers are read (and cached per file stamp) instead of whole scenes.
        ProjectSceneMembership::ReadSceneHeaders(paths, registry, scenes, problems);

        // The other World that lists a Local Level, if any.
        std::unordered_map<std::string_view, const ProjectSceneMembership::SceneInfo*> claims;

        for(const auto& other : scenes)
        {
            if(other.kind == SceneKind::World && other.id.ToString() != world.document.id)
            {
                for(const SceneMembership& listed : other.members)
                {
                    claims.emplace(listed.level, &other);
                }
            }
        }

        const std::vector<SceneMembership>& members = world.document.members;
        std::vector<CompositeWorldSource> locals(members.size());

        for(std::size_t index = 0; index < members.size(); ++index)
        {
            const SceneMembership& member = members[index];
            const auto id = AssetID::Parse(member.level);
            const auto* record = id ? registry.Find(*id) : nullptr;

            if(!record || record->type != AssetType::Scene)
            {
                return Fail(error, "World '" + world.document.name + "' lists Local Level " + member.level +
                    ", which is not a registered scene (missing or deleted).");
            }

            if(const auto claim = claims.find(member.level); claim != claims.end())
            {
                const ProjectSceneMembership::SceneInfo& other = *claim->second;
                return Fail(error, "Local Level " + member.level + " is listed by World '" + world.document.name + "' and by World '" +
                    other.name + "' (" + other.relativePath.generic_string() + ").");
            }

            locals[index].relativePath = record->relativePath;
        }

        bool tooLarge = false;

        if(!ReadMembers(paths, world.document, opens, locals, tooLarge, error) ||
            !BuildCompositeWorld(world, locals, composite, error, everyLevelResident))
        {
            return false;
        }

        composite.openedAroundCamera = tooLarge;

        // Reported, never hidden: the members themselves were fully validated, but a World that could not be read may still list one.
        composite.unverifiedScenes = std::move(problems);
        return true;
    }
    }
}
