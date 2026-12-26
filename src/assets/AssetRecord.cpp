#include "assets/AssetRecord.h"
#include <algorithm>
#include <string_view>

namespace
{
    // Canonical project content path for discovered assets (Script, AudioBank): below a fixed Content directory,
    // with the expected extension, forward slashes only and no Windows-reserved or traversal components.
    bool IsCanonicalContentPath(const std::filesystem::path& relativePath, std::string_view prefix,
        const wchar_t* extension)
    {
        const auto text = relativePath.generic_u8string();
        const std::string path(text.begin(), text.end());

        if(!path.starts_with(prefix) || path.size() <= prefix.size() ||
            _wcsicmp(relativePath.extension().c_str(), extension) != 0 ||
            path.find_first_of("\\:<>\"|?*") != std::string::npos || path.find("//") != std::string::npos ||
            std::any_of(path.begin(), path.end(), [](unsigned char value) { return value < 32; }))
        {
            return false;
        }

        for(const auto& part : relativePath)
        {
            if(part.empty() || part == "." || part == ".." || part.native().back() == L'.' ||
                part.native().back() == L' ')
            {
                return false;
            }

            const auto value = part.native();
            const auto stem = value.substr(0, value.find(L'.'));

            if(_wcsicmp(stem.c_str(), L"CON") == 0 || _wcsicmp(stem.c_str(), L"PRN") == 0 ||
                _wcsicmp(stem.c_str(), L"AUX") == 0 || _wcsicmp(stem.c_str(), L"NUL") == 0 ||
                (stem.size() == 4 && stem[3] >= L'1' && stem[3] <= L'9' &&
                    (_wcsnicmp(stem.c_str(), L"COM", 3) == 0 || _wcsnicmp(stem.c_str(), L"LPT", 3) == 0)))
            {
                return false;
            }
        }

        return true;
    }

    bool HasExtension(const std::filesystem::path& path, const wchar_t* extension)
    {
        return _wcsicmp(path.extension().c_str(), extension) == 0;
    }
}

bool IsReservedAssetFolder(const std::filesystem::path& relativePath)
{
    // Folders the Engine generates or owns; user content never goes there.
    static constexpr std::wstring_view kReserved[] = {L"Cache", L".engine", L"Content/Audio/Probes", L"Content/Voxels"};
    std::wstring path = relativePath.generic_wstring();

    while(path.starts_with(L"./"))
    {
        path.erase(0, 2);
    }

    for(const std::wstring_view reserved : kReserved)
    {
        if(path.size() >= reserved.size() && _wcsnicmp(path.c_str(), reserved.data(), reserved.size()) == 0 &&
            (path.size() == reserved.size() || path[reserved.size()] == L'/'))
        {
            return true;
        }
    }

    return false;
}

bool ValidateAssetRecord(const AssetRecord& record)
{
    if(!record.meshImportUnits.IsValid() ||
        (record.type != AssetType::Mesh && record.meshImportUnits != MeshImportUnits{}))
    {
        return false;
    }

    switch(record.type){
        case AssetType::Material:
            // Assets in any folder: materials and meshes, like textures, may live in any project folder.
            if(!HasExtension(record.relativePath, L".material"))
            {
                return false;
            }

            break;
        case AssetType::Mesh:
            break;
        case AssetType::Texture:
            // Texture identity is independent of organizational folders.
            break;
        case AssetType::AcousticMaterial:
            // Like textures, identity is independent of organizational folders.
            if(_wcsicmp(record.relativePath.extension().c_str(), L".acousticmaterial") != 0)
            {
                return false;
            }

            break;
        case AssetType::DecalMaterial:
            // Like acoustic materials, identity is independent of organizational folders.
            if(_wcsicmp(record.relativePath.extension().c_str(), L".decalmaterial") != 0)
            {
                return false;
            }

            break;
        case AssetType::Substance:
            if(_wcsicmp(record.relativePath.extension().c_str(), L".substance") != 0)
            {
                return false;
            }

            break;
        case AssetType::ProbeBatch:
            return IsCanonicalContentPath(record.relativePath, "Content/Audio/Probes/", L".probebatch");
        case AssetType::BakedReflections:
            return IsCanonicalContentPath(record.relativePath, "Content/Audio/Probes/", L".bakedreflections");
        case AssetType::BakedPathing:
            return IsCanonicalContentPath(record.relativePath, "Content/Audio/Probes/", L".bakedpathing");
        case AssetType::VoxelRegion:
            return IsCanonicalContentPath(record.relativePath, "Content/Voxels/", L".voxelregion");
        case AssetType::VoxelManifest:
            return IsCanonicalContentPath(record.relativePath, "Content/Voxels/", L".voxelmanifest");
        case AssetType::Script:
            // Assets in any folder: a script may live in any project folder; its section name is its project-relative path.
            return IsCanonicalContentPath(record.relativePath, "", L".as");
        case AssetType::AudioBank:
            return IsCanonicalContentPath(record.relativePath, "Content/Audio/Banks/", L".bank");
        case AssetType::Scene:
            // Scenes may live in any project folder.
            return IsCanonicalContentPath(record.relativePath, "", L".scene");

        default:
            return false;
    }

    const auto& path = record.relativePath;

    if(path.empty() ||
       path.is_absolute() ||
       path.has_root_name() ||
       path.has_root_directory() ||
       !path.has_filename() ||
       path.filename() == "." ||
       path.filename() == "..")
    {
        return false;
    }

    for(const auto& component : path){
        if(component.empty() ||
           component == "." ||
           component == ".."){
            return false;
        }
    }

    return true;
}
