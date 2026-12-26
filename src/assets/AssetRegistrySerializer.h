#pragma once

#include "assets/ProjectAssetRegistry.h"

#include <nlohmann/json.hpp>

#include <string>
#include <filesystem>

class AssetRegistrySerializer
{
    public:
        static nlohmann::json Serialize(const ProjectAssetRegistry& registry);
        // The exact file bytes SaveToFile writes (W1.3: staged into a reconciliation transaction by scene migration).
        static std::string ToBytes(const ProjectAssetRegistry& registry);

        static bool Deserialize(
            const nlohmann::json& document,
            ProjectAssetRegistry& registry,
            std::string* errorMessage = nullptr);

        static bool SaveToFile(
            const ProjectAssetRegistry& registry,
            const std::filesystem::path& path,
            std::string* errorMessage = nullptr);

        static bool LoadFromFile(
            const std::filesystem::path& path,
            ProjectAssetRegistry& registry,
            std::string* errorMessage = nullptr);

        // The registry's name of an asset type ("material", "mesh", ...), or nullptr; and the reverse.
        static const char* TypeName(AssetType type);
        static bool ParseTypeName(const std::string& name, AssetType& type);
};