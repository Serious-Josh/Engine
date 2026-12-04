#pragma once

#include "assets/AssetRecord.h"

#include <array>
#include <optional>
#include <string_view>

// New external imports only. Existing registry assets and runtime loaders do not
// use this policy; their readable formats remain unchanged.
namespace SupportedAssetImportFormats
{
    struct Format
    {
        std::wstring_view extension;
        AssetType category;
    };

    // M-13: PNG/JPG/TGA/BMP/PSD/GIF import as they are (Compression "Uncompressed"); their first material slot or the
    // Inspector's import settings choose a BC format (assets/TextureImportSettings.h).
    inline constexpr std::array<Format, 10> Formats = {{
        {L".fbx", AssetType::Mesh},
        {L".dds", AssetType::Texture},
        {L".hdr", AssetType::Texture},
        {L".png", AssetType::Texture},
        {L".jpg", AssetType::Texture},
        {L".jpeg", AssetType::Texture},
        {L".tga", AssetType::Texture},
        {L".bmp", AssetType::Texture},
        {L".psd", AssetType::Texture},
        {L".gif", AssetType::Texture},
    }};
    inline constexpr const char* UnsupportedMessage =
        "Unsupported import format. Use .fbx for meshes, .png/.jpg/.tga/.bmp/.psd/.gif/.dds for textures, or .hdr for environments.";

    inline std::optional<AssetType> Lookup(const std::filesystem::path& source)
    {
        auto extension = source.extension().wstring();

        for(auto& character : extension)
        {
            if(character >= L'A' && character <= L'Z')
            {
                character += L'a' - L'A';
            }
        }

        for(const auto& format : Formats)
        {
            if(extension == format.extension)
            {
                return format.category;
            }
        }

        return std::nullopt;
    }
}
