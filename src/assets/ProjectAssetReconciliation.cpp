#include "ProjectAssetReconciliation.h"
#include "assets/AssetRegistrySerializer.h"
#include "assets/MaterialAssetSerializer.h"
#include "assets/ProjectAssetResolver.h"
#include "Project/ProjectPaths.h"
#include "Scene/SceneDocument.h"

#include <Windows.h>
#include <set>
#include <stdexcept>

namespace
{
    namespace fs = std::filesystem;
    using Json = nlohmann::ordered_json;
    namespace Transaction = AssetReconciliationTransaction;

    Json Parse(const std::string& bytes)
    {
        std::vector<std::set<std::string>> keys;
        return Json::parse(bytes, [&](int, Json::parse_event_t event, Json& value)
        {
            if(event == Json::parse_event_t::object_start)
            {
                keys.emplace_back();
            }

            if(event == Json::parse_event_t::key && !keys.back().insert(value.get<std::string>()).second)
            {
                throw std::runtime_error("Duplicate JSON key; reconciliation cannot safely preserve this document.");
            }

            if(event == Json::parse_event_t::object_end)
            {
                keys.pop_back();
            }

            return true;
        });
    }

    bool SafeRegisteredPath(const ProjectPaths& paths, const fs::path& relative)
    {
        for(const auto& part : relative)
        {
            const auto text = part.native();

            if(text.empty() || text.find_first_of(L":*?\"<>|") != std::wstring::npos ||
               text.back() == L'.' || text.back() == L' ')
            {
                return false;
            }
        }

        auto current = paths.GetRoot();

        for(const auto& part : relative)
        {

            current /= part;
            const auto attributes = GetFileAttributesW(current.c_str());

            if(attributes == INVALID_FILE_ATTRIBUTES)
            {
                const auto code = GetLastError();
                return code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND;
            }

            if(attributes & FILE_ATTRIBUTE_REPARSE_POINT)
            {
                return false;
            }
        }

        return true;
    }

}

bool ProjectAssetReconciliation::Run(
    const ProjectPaths& paths,
    ProjectAssetRegistry& registry,
    Report& report,
    std::string& error)
{
    report = {};
    error.clear();

    try
    {
        std::string registryBytes;

        if(!Transaction::ReadExisting(paths, "Assets.registry.json", registryBytes, error))
        {
            throw std::runtime_error(error);
        }

        auto registryJson = Parse(registryBytes);
        ProjectAssetRegistry candidate;

        if(!AssetRegistrySerializer::Deserialize(registryJson, candidate, &error))
        {
            throw std::runtime_error(error);
        }

        if(AssetRegistrySerializer::Serialize(candidate) != AssetRegistrySerializer::Serialize(registry))
        {
            throw std::runtime_error("Registry changed after project-load validation.");
        }

        // Assets in any folder (D4): a missing asset keeps its registration and every reference to it in .material and .scene
        // files; it is flagged Missing by asset discovery (ProjectAssetDiscovery) and reconnects when its file (with its .meta)
        // or, D7, its exact content reappears. Reconciliation only reports what is missing; it no longer unregisters anything
        // or clears references.
        for(const auto& record : registry.GetAssets())
        {
            // W1.2: scene records belong to scene discovery (ProjectSceneAssets).
            if(record.type == AssetType::Scene)
            {
                continue;
            }

            const auto resolution = ProjectAssetResolver::Resolve(paths, registry, record.id);
            const bool safe = SafeRegisteredPath(paths, record.relativePath);

            if(safe && resolution.status == AssetAvailability::Missing)
            {
                ++report.missingDetected;
            }
            else if(!safe || resolution.status != AssetAvailability::Available)
            {
                report.skipped.push_back(record.id.ToReference() + " (" + record.relativePath.generic_string() +
                    "): unsafe, inaccessible or indeterminate; registration retained.");
            }
        }

        return true;
    }
    catch(const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
}
