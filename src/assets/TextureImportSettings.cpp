#include "assets/TextureImportSettings.h"
#include "Renderer/ImageLoader.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <unordered_map>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

namespace TextureImport
{
    namespace
    {
        std::string LowerExtension(const std::filesystem::path& path)
        {
            auto extension = path.extension().string();
            std::transform(extension.begin(), extension.end(), extension.begin(),
                [](unsigned char character) { return static_cast<char>(std::tolower(character)); });
            return extension;
        }

        const char* SRGBName(TextureSRGBMode mode)
        {
            return mode == TextureSRGBMode::On ? "On" : mode == TextureSRGBMode::Off ? "Off" : "Auto";
        }

        std::uint64_t Fnv1a(std::string_view text)
        {
            std::uint64_t hash = 1469598103934665603ull;
            for(unsigned char character : text)
            {
                hash ^= character;
                hash *= 1099511628211ull;
            }
            return hash;
        }
    }

    std::filesystem::path MetaPath(const std::filesystem::path& texture)
    {
        auto meta = texture;
        meta += std::string(MetaExtension);
        return meta;
    }

    bool IsMetaFile(const std::filesystem::path& path)
    {
        return LowerExtension(path) == MetaExtension;
    }

    bool IsCompressibleSource(const std::filesystem::path& path)
    {
        static constexpr std::array<std::string_view, 7> extensions = {".png", ".jpg", ".jpeg", ".tga", ".bmp", ".psd", ".gif"};
        const auto extension = LowerExtension(path);

        if(std::find(extensions.begin(), extensions.end(), extension) != extensions.end())
        {
            return true;
        }

        if(extension != ".dds")
        {
            return false;
        }

        // Uncompressed DDS (Substance Designer's 16-bit exports etc.) is compressed like PNG; block-compressed DDS loads
        // as stored. Asset Browser asks this every frame, so the header answer is kept per path and write time.
        struct Known
        {
            std::filesystem::file_time_type written;
            bool uncompressed = false;
        };
        static std::mutex mutex;
        static std::unordered_map<std::wstring, Known> known;
        std::error_code error;
        const auto written = std::filesystem::last_write_time(path, error);

        if(error)
        {
            return false;
        }

        {
            std::lock_guard lock(mutex);
            const auto found = known.find(path.native());

            if(found != known.end() && found->second.written == written)
            {
                return found->second.uncompressed;
            }
        }

        const bool uncompressed = ImageLoader::IsUncompressedDDS(path);
        std::lock_guard lock(mutex);

        if(known.size() > 4096)
        {
            known.clear();
        }

        known[path.native()] = {written, uncompressed};
        return uncompressed;
    }

    const char* Name(TextureCompression compression)
    {
        switch(compression)
        {
        case TextureCompression::BC1: return "BC1";
        case TextureCompression::BC4: return "BC4";
        case TextureCompression::BC5: return "BC5";
        case TextureCompression::BC7: return "BC7";
        case TextureCompression::R16: return "R16";
        default: return "Uncompressed";
        }
    }

    std::optional<TextureCompression> ParseCompression(std::string_view name)
    {
        for(auto value : {TextureCompression::Uncompressed, TextureCompression::BC1, TextureCompression::BC4,
                 TextureCompression::BC5, TextureCompression::BC7, TextureCompression::R16})
        {
            if(name == Name(value))
            {
                return value;
            }
        }
        return std::nullopt;
    }

    namespace
    {
        // Mip streaming asks for a texture's settings at each of its requests, on the main thread, and opening a file there can
        // take tens of milliseconds. Settings already read are reused while the sidecar's write time and size are the same.
        struct ReadSettings
        {
            std::filesystem::file_time_type written;
            std::uintmax_t size = 0;
            TextureImportSettings settings;
        };
        std::mutex g_readSettingsMutex;
        std::unordered_map<std::wstring, ReadSettings> g_readSettings;

        void ForgetSettings(const std::filesystem::path& meta)
        {
            const std::scoped_lock lock(g_readSettingsMutex);
            g_readSettings.erase(meta.wstring());
        }
    }

    bool Load(const std::filesystem::path& texture, TextureImportSettings& settings, std::string* error)
    {
        settings = {};
        const auto meta = MetaPath(texture);
        std::error_code missing;
        // Both come from one attribute query of the file, taken before it is read.
        const std::filesystem::directory_entry entry(meta, missing);

        if(missing || !entry.exists(missing))
        {
            return true;
        }

        std::error_code failed;
        const auto written = entry.last_write_time(failed);
        const auto size = failed ? 0 : entry.file_size(failed);

        if(!failed)
        {
            const std::scoped_lock lock(g_readSettingsMutex);
            const auto found = g_readSettings.find(meta.wstring());

            if(found != g_readSettings.end() && found->second.written == written && found->second.size == size)
            {
                settings = found->second.settings;
                return true;
            }
        }

        try
        {
            if(std::filesystem::file_size(meta) > 64 * 1024)
            {
                throw std::runtime_error("sidecar larger than 64 KiB");
            }

            std::ifstream stream(meta, std::ios::binary);
            const auto json = nlohmann::json::parse(stream);

            if(!json.is_object() || json.value("schemaVersion", 0) != static_cast<int>(SchemaVersion))
            {
                throw std::runtime_error("unsupported schemaVersion");
            }

            TextureImportSettings parsed;
            const auto compression = ParseCompression(json.value("compression", std::string("Uncompressed")));
            if(!compression)
            {
                throw std::runtime_error("unknown compression");
            }
            parsed.compression = *compression;
            parsed.compressionAssigned = json.value("compressionAssigned", false);
            const auto srgb = json.value("srgb", std::string("Auto"));
            parsed.srgb = srgb == "On" ? TextureSRGBMode::On : srgb == "Off" ? TextureSRGBMode::Off : TextureSRGBMode::Auto;
            if(srgb != "On" && srgb != "Off" && srgb != "Auto")
            {
                throw std::runtime_error("unknown srgb mode");
            }
            parsed.maxSize = json.value("maxSize", 0u);
            if(parsed.maxSize != 0 && (parsed.maxSize < 4 || parsed.maxSize > 16384 || (parsed.maxSize & (parsed.maxSize - 1))))
            {
                throw std::runtime_error("maxSize must be 0 or a power of two from 4 to 16384");
            }
            parsed.mipmaps = json.value("mipmaps", true);
            parsed.flipGreen = json.value("flipGreen", false);
            settings = parsed;

            if(!failed)
            {
                const std::scoped_lock lock(g_readSettingsMutex);
                g_readSettings.insert_or_assign(meta.wstring(), ReadSettings{written, size, parsed});
            }

            return true;
        }
        catch(const std::exception& exception)
        {
            if(error)
            {
                *error = "Texture import settings " + meta.string() + ": " + exception.what();
            }
            settings = {};
            return false;
        }
    }

    namespace
    {
        // Assets in any folder (D2): the sidecar is the texture's .meta and also holds its identity (assets/AssetMeta.h). The
        // settings are written into the existing object, keeping every member they do not own.
        std::string Serialize(const std::filesystem::path& meta, const TextureImportSettings& settings)
        {
            nlohmann::ordered_json json = nlohmann::ordered_json::object();
            std::error_code missing;

            if(std::filesystem::is_regular_file(meta, missing) && std::filesystem::file_size(meta, missing) <= 1024 * 1024 && !missing)
            {
                std::ifstream stream(meta, std::ios::binary);
                auto existing = nlohmann::ordered_json::parse(stream, nullptr, false);

                if(existing.is_object())
                {
                    json = std::move(existing);
                }
            }

            json["schemaVersion"] = SchemaVersion;
            json["compression"] = Name(settings.compression);
            json["compressionAssigned"] = settings.compressionAssigned;
            json["srgb"] = SRGBName(settings.srgb);
            json["maxSize"] = settings.maxSize;
            json["mipmaps"] = settings.mipmaps;
            json["flipGreen"] = settings.flipGreen;
            return json.dump(2) + "\n";
        }

        bool WriteSidecar(const std::filesystem::path& path, const std::string& bytes, bool replace, std::string* error)
        {
#ifdef _WIN32
            const auto temporary = std::filesystem::path(path).concat(L".tmp");
            // Assets in any folder: .meta files are ordinary files now, so Explorer users see and move them with the texture.
            const HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                FILE_ATTRIBUTE_NORMAL, nullptr);
            if(file == INVALID_HANDLE_VALUE)
            {
                if(error)
                {
                    *error = "Cannot create " + temporary.string();
                }
                return false;
            }
            DWORD written = 0;
            const bool ok = ::WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
                written == bytes.size() && FlushFileBuffers(file);
            CloseHandle(file);
            if(ok && replace)
            {
                // A hidden (pre-D2) destination can refuse replacement.
                SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
            }
            if(!ok || !MoveFileExW(temporary.c_str(), path.c_str(), replace ? MOVEFILE_REPLACE_EXISTING : 0))
            {
                DeleteFileW(temporary.c_str());
                if(error)
                {
                    *error = "Cannot write " + path.string();
                }
                return false;
            }
            return true;
#else
            std::error_code exists;
            if(!replace && std::filesystem::exists(path, exists))
            {
                if(error)
                {
                    *error = path.string() + " exists";
                }
                return false;
            }
            const auto temporary = std::filesystem::path(path).concat(".tmp");
            {
                std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
                stream << bytes;
                if(!stream)
                {
                    if(error)
                    {
                        *error = "Cannot write " + temporary.string();
                    }
                    return false;
                }
            }
            std::filesystem::rename(temporary, path);
            return true;
#endif
        }
    }

    bool Save(const std::filesystem::path& texture, const TextureImportSettings& settings, std::string* error)
    {
        const bool saved = WriteSidecar(MetaPath(texture), Serialize(MetaPath(texture), settings), true, error);
        ForgetSettings(MetaPath(texture));
        return saved;
    }

    bool SaveIfAbsent(const std::filesystem::path& texture, const TextureImportSettings& settings)
    {
        // "Absent" means no settings yet: a .meta holding only the texture's identity (D2) still takes the first-use choice.
        std::error_code exists;
        bool hasSidecar = false;
        if(std::filesystem::exists(MetaPath(texture), exists))
        {
            std::ifstream stream(MetaPath(texture), std::ios::binary);
            const auto existing = nlohmann::json::parse(stream, nullptr, false);

            if(!existing.is_object() || existing.contains("compression"))
            {
                return false;
            }

            hasSidecar = true;
        }
        // MoveFileEx without REPLACE_EXISTING fails if another thread created it meanwhile.
        const bool saved = WriteSidecar(MetaPath(texture), Serialize(MetaPath(texture), settings), hasSidecar, nullptr);
        ForgetSettings(MetaPath(texture));
        return saved;
    }

    TextureCompression AutoCompression(ProjectTextureInterpretation interpretation)
    {
        switch(interpretation)
        {
        case ProjectTextureInterpretation::NormalMap: return TextureCompression::BC5;
        case ProjectTextureInterpretation::ScalarData:
        case ProjectTextureInterpretation::Opacity: return TextureCompression::BC4;
        case ProjectTextureInterpretation::PackedData:
        case ProjectTextureInterpretation::SRGBColorAlpha: return TextureCompression::BC7; // Layer maps: alpha is data.
        default: return TextureCompression::BC1; // Base color and ARM / packed masks.
        }
    }

    Effective Resolve(const TextureImportSettings& settings, ProjectTextureInterpretation interpretation)
    {
        Effective effective;
        effective.compression = settings.compressionAssigned ? settings.compression : AutoCompression(interpretation);

        // 16-bit height only applies where one channel of data is read (height maps).
        if(effective.compression == TextureCompression::R16 && interpretation != ProjectTextureInterpretation::ScalarData)
        {
            effective.compression = AutoCompression(interpretation);
        }

        const bool colorSlot = interpretation == ProjectTextureInterpretation::SRGBColor ||
            interpretation == ProjectTextureInterpretation::LinearData || TextureInterpretationUsesAlpha(interpretation);
        effective.srgb = colorSlot && (settings.srgb == TextureSRGBMode::Auto ?
            TextureInterpretationIsSRGB(interpretation) : settings.srgb == TextureSRGBMode::On);
        // BC4, BC5 and R16 have no sRGB formats.
        if(effective.compression == TextureCompression::BC4 || effective.compression == TextureCompression::BC5 ||
           effective.compression == TextureCompression::R16)
        {
            effective.srgb = false;
        }
        effective.maxSize = settings.maxSize;
        effective.mipmaps = settings.mipmaps;
        effective.flipGreen = settings.flipGreen;
        return effective;
    }

    std::uint64_t Key(const Effective& effective)
    {
        std::ostringstream text;
        text << Name(effective.compression) << '|' << effective.srgb << '|' << effective.maxSize << '|'
             << effective.mipmaps << '|' << effective.flipGreen << "|v" << EncoderVersion;
        return Fnv1a(text.str()) | 1; // Never 0, which means "no settings apply".
    }

    std::uint64_t KeyFor(const std::filesystem::path& texture, ProjectTextureInterpretation interpretation)
    {
        if(interpretation == ProjectTextureInterpretation::Opacity || !IsCompressibleSource(texture))
        {
            return 0;
        }
        TextureImportSettings settings;
        Load(texture, settings);
        return Key(Resolve(settings, interpretation));
    }

    std::filesystem::path CacheDirectory(const std::filesystem::path& projectRoot)
    {
        return projectRoot / "Cache" / "Textures";
    }

    std::filesystem::path CacheFile(const std::filesystem::path& projectRoot, std::string_view sourceDigestHex,
        const Effective& effective, ProjectTextureInterpretation interpretation, TextureEncodeEffort effort)
    {
        char key[17]{};
        std::snprintf(key, sizeof(key), "%016llx", static_cast<unsigned long long>(Key(effective)));
        const std::string digest(sourceDigestHex.substr(0, (std::min<size_t>)(32, sourceDigestHex.size())));
        return CacheDirectory(projectRoot) / (digest + "-" + key + "-i" + std::to_string(static_cast<int>(interpretation)) +
            (effort == TextureEncodeEffort::Best ? "-best" : "-fast") + ".dds");
    }
}
