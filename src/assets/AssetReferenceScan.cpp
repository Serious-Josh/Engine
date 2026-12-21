#include "assets/AssetReferenceScan.h"

#include "assets/ProjectAssetRegistry.h"

namespace AssetReferenceScan
{
    bool ScansSource(AssetType type)
    {
        switch(type)
        {
            case AssetType::Mesh:
            case AssetType::Texture:
            case AssetType::AudioBank:
            case AssetType::ProbeBatch:
            case AssetType::BakedReflections:
            case AssetType::BakedPathing:
            case AssetType::VoxelRegion:
            case AssetType::VoxelManifest:
                return false;
            default:
                return true;
        }
    }

    std::set<std::string> FindReferences(std::string_view source, const ProjectAssetRegistry& registry, AssetType wanted)
    {
        std::set<std::string> found;
        constexpr std::string_view Prefix = "asset:";
        // An AssetID's text is a 36-character UUID.
        constexpr std::size_t IdentityLength = 36;

        // Stage 1: asset references.
        for(std::size_t at = source.find(Prefix); at != std::string_view::npos; at = source.find(Prefix, at + 1))
        {
            if(at + Prefix.size() + IdentityLength > source.size())
            {
                break;
            }

            const std::optional<AssetID> id = AssetID::ParseReference(source.substr(at, Prefix.size() + IdentityLength));
            const AssetRecord* record = id ? registry.Find(*id) : nullptr;

            if(record && record->type == wanted)
            {
                found.insert(record->id.ToString());
            }
        }

        // Stage 2: project paths. Bounded by the records of the wanted type.
        for(const AssetRecord& record : registry.GetRecords())
        {
            if(record.type != wanted || found.contains(record.id.ToString()))
            {
                continue;
            }

            const std::string path = record.relativePath.generic_string();

            if(!path.empty() && source.find(path) != std::string_view::npos)
            {
                found.insert(record.id.ToString());
            }
        }

        return found;
    }
}
