#include "Engine/PackagedWeather.h"

#include <map>
#include <string>

namespace PackagedWeather
{
    AssetID ID(const File& file)
    {
        return *AssetID::Parse(std::string(file.id));
    }

    Weather::FileReader ArchiveFiles(const CookedMeshSource::ArchiveProvider& provider)
    {
        // Read here, on the calling thread: the weather worker then never touches the archive.
        auto files = std::make_shared<std::map<std::string, std::string>>();

        for(const File& file : Files)
        {
            const AssetID id = ID(file);

            if(provider.ArchiveEntry(id) == nullptr)
            {
                continue;
            }

            const std::vector<std::byte> bytes = provider.ReadEntry(id, EngineAssetPak::Type::Resource, PayloadVersion, MaximumBytes);
            files->emplace(std::string(file.relativePath), std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
        }

        return [files](const std::string& relativePath) -> std::optional<std::string>
        {
            const auto found = files->find(relativePath);
            return found != files->end() ? std::optional<std::string>(found->second) : std::nullopt;
        };
    }
}
