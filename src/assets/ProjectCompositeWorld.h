#pragma once

#include "Scene/CompositeWorld.h"

#include <filesystem>
#include <functional>
#include <string>

class ProjectPaths;
class ProjectAssetRegistry;

namespace ProjectCompositeWorld
{
    // W4: reads the World at `worldPath` (absolute, inside the project) and every member through the registry, checks project-wide
    // membership (no member is listed by another World), and builds the composite (BuildCompositeWorld). Reads only; never writes a
    // file. Fails with a description and leaves `composite` unchanged. `everyLevelResident` as BuildCompositeWorld.
    bool Load(const ProjectPaths& paths, const ProjectAssetRegistry& registry, const std::filesystem::path& worldPath,
        CompositeWorld& composite, std::string& error, bool everyLevelResident = true);

    // As Load, with only the content of the levels that open loaded: `opens(worldID, member, aroundCamera)` says which. The levels it names
    // with `aroundCamera` false load when they fit in one runtime together; otherwise those it names with true do, and
    // composite.openedAroundCamera is set. Every file is read and checked either way. Safe on any thread with its own registry.
    using LevelChoice = std::function<bool(const std::string& worldID, const SceneMembership& member, bool aroundCamera)>;
    bool Open(const ProjectPaths& paths, const ProjectAssetRegistry& registry, const std::filesystem::path& worldPath,
        const LevelChoice& opens, CompositeWorld& composite, std::string& error);

    // Reads one scene file as a composite's source.
    bool ReadSource(const ProjectPaths& paths, const std::filesystem::path& relativePath, CompositeWorldSource& source,
        std::string& error);
}
