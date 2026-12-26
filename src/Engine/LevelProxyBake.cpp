#include "Engine/LevelProxyBake.h"

#include "Project/ProjectPaths.h"
#include "Renderer/DDSLoader.h"
#include "Renderer/ImageLoader.h"
#include "Renderer/MaterialTypes.h"
#include "Scene/SceneDocument.h"
#include "Scene/SurfaceUVDocument.h"
#include "assets/MeshSlotUVJson.h"
#include "assets/AssetRegistrySerializer.h"
#include "assets/DecalMaterialAsset.h"
#include "assets/LevelProxyBuilder.h"
#include "assets/MaterialAssetSerializer.h"
#include "assets/ModelImporter.h"
#include "assets/PrimitiveMeshAssets.h"
#include "assets/ProjectAssetResolver.h"
#include "assets/ProjectMeshDiskCache.h"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace LevelProxyBake
{
namespace
{
    namespace fs = std::filesystem;

    // Raise it when the same level gives another stand-in.
    constexpr std::uint32_t Revision = 3;
    // A metre seen from this many metres away covers about one pixel of a 1440-line screen.
    constexpr float PixelDistance = 1000.0f;
    constexpr float MinimumTolerance = 0.05f;
    constexpr float MaximumTolerance = 2.0f;
    constexpr std::size_t MeshByteLimit = std::size_t{1} << 30;
    // Larger source levels only cost memory: a stand-in's texel covers many of theirs.
    constexpr std::uint32_t SampledTextureSize = 1024;

    // Decal phase P3: whether a decal's projection box (the unit cube under its world matrix) reaches past the union of the
    // level's bounds. A level without bounds has nothing to cross.
    bool DecalLeavesBounds(const Matrix4& world, const std::vector<LevelBounds>& bounds)
    {
        if(bounds.empty())
        {
            return false;
        }

        Vector3 low = bounds.front().minimum;
        Vector3 high = bounds.front().maximum;

        for(const LevelBounds& box : bounds)
        {
            low = {(std::min)(low.x, box.minimum.x), (std::min)(low.y, box.minimum.y), (std::min)(low.z, box.minimum.z)};
            high = {(std::max)(high.x, box.maximum.x), (std::max)(high.y, box.maximum.y), (std::max)(high.z, box.maximum.z)};
        }

        for(int corner = 0; corner < 8; ++corner)
        {
            const float x = (corner & 1) ? 0.5f : -0.5f;
            const float y = (corner & 2) ? 0.5f : -0.5f;
            const float z = (corner & 4) ? 0.5f : -0.5f;
            const Vector3 point{world.m[0][0] * x + world.m[0][1] * y + world.m[0][2] * z + world.m[0][3],
                world.m[1][0] * x + world.m[1][1] * y + world.m[1][2] * z + world.m[1][3],
                world.m[2][0] * x + world.m[2][1] * y + world.m[2][2] * z + world.m[2][3]};

            if(point.x < low.x || point.y < low.y || point.z < low.z || point.x > high.x || point.y > high.y || point.z > high.z)
            {
                return true;
            }
        }

        return false;
    }

    LevelProxy::Settings SettingsFor(const Level& level)
    {
        LevelProxy::Settings settings;
        // A level that only a door or a script loads can be looked at from right outside.
        settings.tolerance = level.byDistance ? std::clamp(level.streaming.loadDistance / PixelDistance, MinimumTolerance, MaximumTolerance) :
            MinimumTolerance;
        return settings;
    }

    // Drawn exactly as baked. Its leaves must not turn the whole level into a plant that is thinned out and sways in the wind.
    MeshImportUnits StandInImport()
    {
        MeshImportUnits units;
        units.levels = MeshLevelMode::Off;
        units.wind.profile = MeshWindProfile::None;
        return units;
    }

    // FNV-1a over two lanes: names files and compares inputs, never guards against tampering.
    class Hash
    {
    public:
        void Add(const void* data, std::size_t bytes)
        {
            const auto* source = static_cast<const unsigned char*>(data);

            for(std::size_t index = 0; index < bytes; ++index)
            {
                m_low = (m_low ^ source[index]) * 0x100000001B3ull;
                m_high = (m_high ^ source[index]) * 0x9E3779B97F4A7C15ull;
                m_high ^= m_high >> 31;
            }
        }

        void Add(const std::string& text)
        {
            const std::uint64_t size = text.size();
            Add(&size, sizeof(size));
            Add(text.data(), text.size());
        }

        std::string Text() const
        {
            char text[40];
            std::snprintf(text, sizeof(text), "%016llx%016llx", static_cast<unsigned long long>(m_low), static_cast<unsigned long long>(m_high));
            return text;
        }

    private:
        std::uint64_t m_low = 0xCBF29CE484222325ull;
        std::uint64_t m_high = 0x243F6A8885A308D3ull;
    };

    // A level's file, read and evaluated: the objects its stand-in shows, with the materials of their slots.
    class Reader
    {
    public:
        Reader(const Project& project, const Level& level) : m_project(project), m_level(project, level.relativePath)
        {
            std::ranges::copy_if(m_level.Objects(), std::back_inserter(m_objects),
                [](const Shown& shown) { return !shown.object->meshReference.empty() && !shown.moves; });
            // Decal phase P3: the decals that stay where they are (a decal on a moving object is not baked).
            std::ranges::copy_if(m_level.Objects(), std::back_inserter(m_decals),
                [](const Shown& shown) { return shown.object->decal && !shown.object->decal->material.empty() && !shown.moves; });
        }

        using Shown = LevelFiles::Level::Object;

        const std::vector<Shown>& Objects() const noexcept
        {
            return m_objects;
        }

        const std::vector<Shown>& Decals() const noexcept
        {
            return m_decals;
        }

        std::optional<fs::path> Resolve(const std::string& reference, AssetType type, const AssetRecord** record = nullptr) const
        {
            return LevelFiles::Resolve(m_project, reference, type, record);
        }

    private:
        const Project& m_project;
        LevelFiles::Level m_level;
        std::vector<Shown> m_objects;
        std::vector<Shown> m_decals;
    };

    // Decal phase P3: a decal material's file, or none.
    DecalMaterialData LoadDecalMaterial(const Reader& reader, const std::string& reference)
    {
        DecalMaterialData material;
        const std::optional<fs::path> path = reader.Resolve(reference, AssetType::DecalMaterial);
        std::string error;

        if(!path || !DecalMaterials::LoadFromFile(*path, material, &error))
        {
            throw std::runtime_error("The decal material " + reference + " cannot be read: " + error);
        }

        return material;
    }

    // The textures a stand-in is baked from.
    std::array<const std::optional<std::string>*, 6> TexturesOf(const MaterialAssetData& material)
    {
        return {&material.baseColorTexture, &material.armTexture, &material.roughnessTexture, &material.metallicTexture,
            &material.emissionTexture, &material.opacityTexture};
    }

    MaterialAssetData LoadMaterial(const Reader& reader, const std::string& reference)
    {
        MaterialAssetData material;
        const std::optional<fs::path> path = reference.empty() ? std::nullopt : reader.Resolve(reference, AssetType::Material);

        if(path)
        {
            std::string error;

            if(!MaterialAssetSerializer::LoadFromFile(*path, material, &error))
            {
                throw std::runtime_error("The material " + path->filename().generic_string() + " cannot be read: " + error);
            }
        }

        return material;
    }

    std::string MaterialOf(const SceneObjectDocument& object, const std::string& slot)
    {
        const auto bound = object.materialSlotBindings.find(slot);
        return bound != object.materialSlotBindings.end() ? bound->second : object.materialReference;
    }

    std::string HashInputs(const Reader& reader, const Level& level)
    {
        Hash hash;
        const LevelProxy::Settings settings = SettingsFor(level);
        const std::array<std::uint32_t, 5> versions{Revision, ModelImporter::kImportRevision, settings.maximumTriangles, settings.maximumLeaves,
            settings.maximumTextureSize};
        hash.Add(versions.data(), sizeof(versions));
        hash.Add(&settings.tolerance, sizeof(settings.tolerance));
        // By reference: many objects share a few assets.
        std::map<std::string, std::string> digests;

        const auto digest = [&](const std::string& reference, AssetType type) -> const std::string&
        {
            const auto [found, added] = digests.try_emplace(reference);

            if(!added)
            {
                return found->second;
            }

            Hash inputs;

            try
            {
                const AssetRecord* record = nullptr;

                if(const auto path = reference.empty() ? std::nullopt : reader.Resolve(reference, type, &record))
                {
                    inputs.Add(LevelFiles::DigestOf(*path));

                    if(type == AssetType::Mesh)
                    {
                        const std::uint64_t files = ModelImporter::LevelFilesDigest(*path);
                        inputs.Add(&files, sizeof(files));
                        inputs.Add(ProjectMeshDiskCache::EntryPath({}, "-", ModelImporter::kImportRevision, MeshUVOrientation::FlipV,
                            record->meshImportUnits, files).filename().string());
                    }
                    else if(type == AssetType::DecalMaterial)
                    {
                        const DecalMaterialData material = LoadDecalMaterial(reader, reference);

                        for(const std::optional<std::string>* texture : {&material.colorTexture, &material.maskTexture,
                            &material.emissionTexture})
                        {
                            const auto image = texture->has_value() ? reader.Resolve(**texture, AssetType::Texture) : std::nullopt;
                            inputs.Add(image ? LevelFiles::DigestOf(*image) : texture->value_or(std::string()));
                        }
                    }
                    else
                    {
                        const MaterialAssetData material = LoadMaterial(reader, reference);

                        for(const std::optional<std::string>* texture : TexturesOf(material))
                        {
                            const auto image = texture->has_value() ? reader.Resolve(**texture, AssetType::Texture) : std::nullopt;
                            inputs.Add(image ? LevelFiles::DigestOf(*image) : texture->value_or(std::string()));
                        }
                    }
                }
                else
                {
                    inputs.Add(reference);
                }
            }
            catch(const std::exception&)
            {
                // It comes back with the same stand-in, or a changed one that bakes again.
                inputs.Add("missing " + reference);
            }

            found->second = inputs.Text();
            return found->second;
        };

        for(const Reader::Shown& shown : reader.Objects())
        {
            hash.Add(&shown.world, sizeof(shown.world));
            hash.Add(digest(shown.object->meshReference, AssetType::Mesh));
            hash.Add(digest(shown.object->materialReference, AssetType::Material));

            for(const auto& [slot, reference] : shown.object->materialSlotBindings)
            {
                hash.Add(slot);
                hash.Add(digest(reference, AssetType::Material));
            }

            // UV tiling per mesh and object: what the object's UVs follow. Added only where it applies, so a level without
            // tiling or primitives hashes as before (its stand-in does not bake again).
            const AssetRecord* record = nullptr;

            try
            {
                reader.Resolve(shown.object->meshReference, AssetType::Mesh, &record);
            }
            catch(const std::exception&)
            {
                record = nullptr;
            }

            if(SurfaceUV::MayNeedCopy(*shown.object, record))
            {
                hash.Add("surface-uv-v1");

                if(record && !record->defaultUVTransforms.empty())
                {
                    hash.Add(SerializeMeshSlotUVTransforms(record->defaultUVTransforms).dump());
                }

                if(const auto& surface = shown.object->surfaceUV)
                {
                    hash.Add(std::string(surface->followObjectSize ? "follow " : "fixed ") + std::to_string(surface->textureSize) +
                        " " + SurfaceUV::SlotsToJsonText(surface->slots));
                }
            }
        }

        // Decal phase P3: a level without decals hashes as before (its stand-in does not bake again).
        for(const Reader::Shown& shown : reader.Decals())
        {
            const DecalComponent& decal = *shown.object->decal;
            const std::array<float, 5> values{decal.angleFadeStartDegrees, decal.angleFadeEndDegrees, decal.depthFade, decal.opacity,
                static_cast<float>(decal.priority)};
            hash.Add("decal");
            hash.Add(&shown.world, sizeof(shown.world));
            hash.Add(values.data(), sizeof(values));
            hash.Add(&decal.receiverMask, sizeof(decal.receiverMask));
            hash.Add(digest(decal.material, AssetType::DecalMaterial));
        }

        return hash.Text();
    }

    std::shared_ptr<const LevelProxy::Image> LoadImage(const fs::path& path, bool srgb)
    {
        auto image = std::make_shared<LevelProxy::Image>();
        image->srgb = srgb;
        ImageData decoded;

        if(_wcsicmp(path.extension().c_str(), L".dds") == 0)
        {
            DirectX::ScratchImage source;

            if(!DDSLoader::Load(path, source))
            {
                throw std::runtime_error("The texture " + path.filename().generic_string() + " cannot be read.");
            }

            const DirectX::TexMetadata& metadata = source.GetMetadata();
            std::size_t mip = 0;

            while(mip + 1 < metadata.mipLevels && (std::max)(metadata.width >> mip, metadata.height >> mip) > SampledTextureSize)
            {
                ++mip;
            }

            const DirectX::Image* level = source.GetImage(mip, 0, 0);
            DirectX::ScratchImage converted;
            // Keeps the stored values: whether they are sRGB is the material slot's business.
            const DXGI_FORMAT format = DirectX::IsSRGB(metadata.format) ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
            const HRESULT result = DirectX::IsCompressed(metadata.format) ? DirectX::Decompress(*level, format, converted) :
                DirectX::Convert(*level, format, DirectX::TEX_FILTER_DEFAULT, DirectX::TEX_THRESHOLD_DEFAULT, converted);

            if(level->format != format && FAILED(result))
            {
                throw std::runtime_error("The texture " + path.filename().generic_string() + " has a format that cannot be read.");
            }

            const DirectX::Image& pixels = level->format == format ? *level : *converted.GetImage(0, 0, 0);
            decoded.width = static_cast<unsigned int>(pixels.width);
            decoded.height = static_cast<unsigned int>(pixels.height);
            decoded.channels = 4;
            decoded.pixels.resize(pixels.width * pixels.height * 4);

            for(std::size_t row = 0; row < pixels.height; ++row)
            {
                std::memcpy(decoded.pixels.data() + row * pixels.width * 4, pixels.pixels + row * pixels.rowPitch, pixels.width * 4);
            }
        }
        else if(!ImageLoader::Load(path, decoded) || decoded.channels != 4)
        {
            throw std::runtime_error("The texture " + path.filename().generic_string() + " cannot be read.");
        }

        ImageMipChain chain;

        if(!ImageLoader::GenerateMipChain(decoded, srgb ? MipFilterMode::SRGBColor : MipFilterMode::LinearData, chain))
        {
            throw std::runtime_error("The texture " + path.filename().generic_string() + " cannot be reduced.");
        }

        for(ImageMipLevel& level : chain.levels)
        {
            if((std::max)(level.width, level.height) <= SampledTextureSize || &level == &chain.levels.back())
            {
                image->levels.push_back({level.width, level.height, std::move(level.pixels)});
            }
        }

        return image;
    }

    // Meshes, materials and textures, each loaded once.
    class Assets
    {
    public:
        Assets(const Project& project, const Reader& reader) : m_project(project), m_reader(reader)
        {
        }

        std::shared_ptr<const ImportedMesh> Mesh(const std::string& reference)
        {
            return Once(m_meshes, reference, [&] { return LevelFiles::LoadMesh(m_project, reference); });
        }

        // UV tiling per mesh and object (U1-U3): the mesh as the object draws it in the editor and the game, with its effective
        // UV transform baked (SurfaceUV::ResolveObject: its override, its mesh's slot defaults, a primitive's real size).
        std::shared_ptr<const ImportedMesh> ObjectMesh(const SceneObjectDocument& object, const Matrix4& world)
        {
            std::shared_ptr<const ImportedMesh> base = Mesh(object.meshReference);
            const AssetRecord* record = nullptr;
            m_reader.Resolve(object.meshReference, AssetType::Mesh, &record);

            if(!base || !SurfaceUV::MayNeedCopy(object, record))
            {
                return base;
            }

            const SurfaceUV::BakeSpec spec = SurfaceUV::ResolveObject(object, record, *base, world,
                [&](const std::string& reference) -> UVTransform
                {
                    UVTransform legacy;

                    try
                    {
                        if(const auto material = Material(reference))
                        {
                            legacy.tiling = material->uvTiling;
                            legacy.offset = material->uvOffset;
                        }
                    }
                    catch(const std::exception&)
                    {
                    }

                    return SurfaceUV::IsValid(legacy) ? legacy : UVTransform{};
                });

            if(spec.Empty())
            {
                return base;
            }

            return Once(m_tiledMeshes, object.meshReference + "\n" + spec.Key(), [&]
            {
                auto tiled = std::make_shared<ImportedMesh>(*base);
                std::string error;

                if(!SurfaceUV::Bake(*tiled, spec, &error))
                {
                    throw std::runtime_error("its UV tiling cannot be baked: " + error);
                }

                return std::shared_ptr<const ImportedMesh>(std::move(tiled));
            });
        }

        // Null for a material that shows what is behind it.
        std::shared_ptr<const LevelProxy::Material> Material(const std::string& reference)
        {
            return Once(m_materials, reference, [&]() -> std::shared_ptr<const LevelProxy::Material>
            {
                const MaterialAssetData data = LoadMaterial(m_reader, reference);

                if(MaterialRendersForward(data.opacityMode, data.transmissionWeight))
                {
                    return nullptr;
                }

                auto material = std::make_shared<LevelProxy::Material>();

                for(int channel = 0; channel < 3; ++channel)
                {
                    material->baseColor[channel] = data.baseColor[channel] * data.baseWeight;
                    material->emission[channel] = data.emissionColor[channel] * data.emissionLuminance;
                }

                // CS10/CS10c: a non-sRGB input or purity, as sRGB (the proxy holds authored Rec.709 values).
                if(!data.emissionInput.IsDefault())
                {
                    float emission[3] = {data.emissionColor[0], data.emissionColor[1], data.emissionColor[2]};
                    ColorSpace::Rec709FromAuthored(emission, data.emissionInput);

                    for(int channel = 0; channel < 3; ++channel)
                    {
                        material->emission[channel] = emission[channel] * data.emissionLuminance;
                    }
                }

                material->roughness = data.roughness;
                material->metallic = data.metallic;
                material->decalGroups = data.decalGroups.value_or(MaterialAutomaticDecalGroups(data.opacityMode, data.transmissionWeight,
                    data.twoSided));
                material->vertexColorTint = data.vertexColorTint;
                material->uvTiling = data.legacyUvTiling;
                material->uvOffset = data.legacyUvOffset;
                material->baseColorMap = Texture(data.baseColorTexture, true);
                material->emissionMap = data.emissionLuminance > 0.0f ? Texture(data.emissionTexture, true) : nullptr;

                if(data.preferARM && data.armTexture)
                {
                    material->armMap = Texture(data.armTexture, false);
                }
                else
                {
                    material->roughnessMap = Texture(data.roughnessTexture, false);
                    material->metallicMap = Texture(data.metallicTexture, false);
                }

                if(data.opacityMode == MaterialOpacityMode::Masked)
                {
                    material->opacity = data.geometryOpacity;
                    material->opacityCutoff = data.opacityCutoff;
                    material->opacityMap = Texture(data.opacityTexture, false);
                    material->opacityFromAlpha = !material->opacityMap || HasAlpha(*material->opacityMap);
                }

                return material;
            });
        }

        // Decal phase P3: a decal material as the stand-in bakes it.
        std::shared_ptr<const LevelProxy::DecalMaterial> DecalMaterial(const std::string& reference)
        {
            return Once(m_decalMaterials, reference, [&]() -> std::shared_ptr<const LevelProxy::DecalMaterial>
            {
                const DecalMaterialData data = LoadDecalMaterial(m_reader, reference);
                auto material = std::make_shared<LevelProxy::DecalMaterial>();
                material->blendMode = static_cast<std::uint8_t>(data.blendMode);

                for(int channel = 0; channel < 3; ++channel)
                {
                    // Linear, as the renderer's decal table (DecalMaterials schema 2; older files are decoded when read).
                    material->color[channel] = data.color[channel];
                    material->emission[channel] = data.emissionColor[channel] * data.emissionLuminance;
                }

                // CS10/CS10c: another input mode or a purity, as sRGB.
                if(!data.emissionInput.IsDefault())
                {
                    float emission[3] = {data.emissionColor[0], data.emissionColor[1], data.emissionColor[2]};
                    ColorSpace::Rec709FromAuthored(emission, data.emissionInput);

                    for(int channel = 0; channel < 3; ++channel)
                    {
                        material->emission[channel] = emission[channel] * data.emissionLuminance;
                    }
                }

                material->colorOpacity = data.colorOpacity;
                material->roughness = data.roughness;
                material->roughnessOpacity = data.roughnessOpacity;
                material->metalness = data.metalness;
                material->metalnessOpacity = data.metalnessOpacity;
                material->emissionOpacity = data.emissionLuminance > 0.0f ? data.emissionOpacity : 0.0f;
                material->colorMap = Texture(data.colorTexture, true);
                material->maskMap = Texture(data.maskTexture, false);
                material->emissionMap = data.emissionLuminance > 0.0f ? Texture(data.emissionTexture, true) : nullptr;
                return material;
            });
        }

    private:
        // As materials read an opacity map: its alpha when the image has one, otherwise red.
        static bool HasAlpha(const LevelProxy::Image& image)
        {
            const std::vector<std::uint8_t>& pixels = image.levels.front().pixels;

            for(std::size_t alpha = 3; alpha < pixels.size(); alpha += 4)
            {
                if(pixels[alpha] != 255)
                {
                    return true;
                }
            }

            return false;
        }

        std::shared_ptr<const LevelProxy::Image> Texture(const std::optional<std::string>& reference, bool srgb)
        {
            if(!reference)
            {
                return nullptr;
            }

            return Once(m_images, *reference + (srgb ? " srgb" : ""), [&]() -> std::shared_ptr<const LevelProxy::Image>
            {
                const std::optional<fs::path> path = m_reader.Resolve(*reference, AssetType::Texture);
                return path ? LoadImage(*path, srgb) : nullptr;
            });
        }

        template<typename Value, typename Load>
        static Value Once(std::map<std::string, Value>& cache, const std::string& key, const Load& load)
        {
            const auto found = cache.find(key);
            return found != cache.end() ? found->second : cache.emplace(key, load()).first->second;
        }

        const Project& m_project;
        const Reader& m_reader;
        std::map<std::string, std::shared_ptr<const ImportedMesh>> m_meshes;
        std::map<std::string, std::shared_ptr<const ImportedMesh>> m_tiledMeshes;
        std::map<std::string, std::shared_ptr<const LevelProxy::Material>> m_materials;
        std::map<std::string, std::shared_ptr<const LevelProxy::DecalMaterial>> m_decalMaterials;
        std::map<std::string, std::shared_ptr<const LevelProxy::Image>> m_images;
    };

    void WriteTGA(const fs::path& path, std::uint32_t size, const std::vector<std::uint8_t>& rgba)
    {
        std::vector<std::uint8_t> bytes(18 + static_cast<std::size_t>(size) * size * 3);
        bytes[2] = 2;
        bytes[12] = static_cast<std::uint8_t>(size & 0xFF);
        bytes[13] = static_cast<std::uint8_t>(size >> 8);
        bytes[14] = bytes[12];
        bytes[15] = bytes[13];
        bytes[16] = 24;
        // The first row is the top one.
        bytes[17] = 0x20;

        for(std::size_t pixel = 0; pixel < rgba.size() / 4; ++pixel)
        {
            bytes[18 + pixel * 3] = rgba[pixel * 4 + 2];
            bytes[18 + pixel * 3 + 1] = rgba[pixel * 4 + 1];
            bytes[18 + pixel * 3 + 2] = rgba[pixel * 4];
        }

        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        file.close();

        if(file.fail())
        {
            throw std::runtime_error("Cannot write " + path.generic_string() + ".");
        }
    }

    // A level's name as part of a file name.
    std::string FileNamePart(const std::string& name)
    {
        std::string result;

        for(const char character : name.substr(0, 48))
        {
            const bool plain = (character >= '0' && character <= '9') || (character >= 'A' && character <= 'Z') ||
                (character >= 'a' && character <= 'z') || character == '-' || character == '_';
            result += plain ? character : '_';
        }

        return result.empty() ? "Level" : result;
    }

    constexpr const char* BaseColorSuffix = "_BaseColor.tga";
    constexpr const char* NormalSuffix = "_Normal.tga";
    constexpr const char* ArmSuffix = "_ARM.tga";
    constexpr const char* EmissionSuffix = "_Emission.tga";
    constexpr const char* BakeFolder = "WorldBakes";
}

Files::Files(Files&& other) noexcept
{
    *this = std::move(other);
}

Files& Files::operator=(Files&& other) noexcept
{
    if(this != &other)
    {
        std::error_code ignored;

        if(!directory.empty())
        {
            fs::remove_all(directory, ignored);
        }

        empty = other.empty;
        inputHash = std::move(other.inputHash);
        directory = std::exchange(other.directory, {});
        name = std::move(other.name);
        emission = other.emission;
        emissionNits = other.emissionNits;
        objects = other.objects;
        sourceTriangles = other.sourceTriangles;
        triangles = other.triangles;
        textureSize = other.textureSize;
        error = other.error;
        notes = std::move(other.notes);
    }

    return *this;
}

Files::~Files()
{
    if(!directory.empty())
    {
        std::error_code ignored;
        fs::remove_all(directory, ignored);
    }
}

std::expected<std::string, std::string> InputHash(const Project& project, const Level& level)
{
    try
    {
        return HashInputs(Reader(project, level), level);
    }
    catch(const std::exception& exception)
    {
        return std::unexpected(std::string(exception.what()));
    }
}

std::expected<Files, std::string> Bake(const Project& project, const Level& level, unsigned threads, const std::atomic<bool>& cancel)
{
    try
    {
        const Reader reader(project, level);
        Files files;
        files.inputHash = HashInputs(reader, level);
        Assets assets(project, reader);
        std::vector<LevelProxy::Object> objects;

        for(const Reader::Shown& shown : reader.Objects())
        {
            if(cancel.load(std::memory_order_relaxed))
            {
                return std::unexpected(std::string(LevelProxy::Cancelled));
            }

            try
            {
                LevelProxy::Object object;
                object.mesh = assets.ObjectMesh(*shown.object, shown.world);
                object.world = shown.world;

                for(const MeshMaterialSlot& slot : object.mesh->metadata.materialSlots)
                {
                    object.materials.push_back(assets.Material(MaterialOf(*shown.object, slot.id)));
                }

                objects.push_back(std::move(object));
            }
            catch(const std::exception& exception)
            {
                files.notes.push_back(shown.object->name + " is left out: " + exception.what());
            }
        }

        // Every object failing points at the project, not at an empty level: an empty stand-in must not replace a good one.
        if(objects.empty() && !files.notes.empty())
        {
            return std::unexpected("No object of the level could be read. " + files.notes.front());
        }

        // Decal phase P3: the level's decals, baked into the stand-in's textures.
        std::vector<LevelProxy::Decal> decals;
        std::vector<std::string> crossing;

        for(const Reader::Shown& shown : reader.Decals())
        {
            // A decal reaching past its level's bounds is allowed: it draws on the neighbour's surfaces only while its own level
            // is loaded. Named once in the notes (the bake is where a level's bounds and decals meet).
            if(DecalLeavesBounds(shown.world, level.streaming.bounds))
            {
                crossing.push_back(shown.object->name);
            }

            try
            {
                const DecalComponent& component = *shown.object->decal;
                LevelProxy::Decal decal;
                decal.material = assets.DecalMaterial(component.material);
                decal.world = shown.world;
                decal.priority = component.priority;
                decal.receiverMask = static_cast<std::uint8_t>(component.receiverMask & 0xFFu);
                decal.angleFadeStartDegrees = component.angleFadeStartDegrees;
                decal.angleFadeEndDegrees = component.angleFadeEndDegrees;
                decal.depthFade = component.depthFade;
                decal.opacity = component.opacity;
                decals.push_back(std::move(decal));
            }
            catch(const std::exception& exception)
            {
                files.notes.push_back("The decal " + shown.object->name + " is left out: " + exception.what());
            }
        }

        if(!crossing.empty())
        {
            std::string names;

            for(std::size_t index = 0; index < crossing.size() && index < 8; ++index)
            {
                names += (index ? ", " : "") + crossing[index];
            }

            files.notes.push_back(std::to_string(crossing.size()) + " decal(s) reach outside the level's bounds (" + names +
                (crossing.size() > 8 ? ", ..." : "") + "); they draw there only while this level is loaded.");
        }

        LevelProxy::Settings settings = SettingsFor(level);
        settings.threads = threads;
        settings.cancel = &cancel;
        auto built = LevelProxy::Build(objects, settings, decals);

        if(!built)
        {
            return std::unexpected(built.error());
        }

        files.objects = objects.size();
        files.sourceTriangles = built->sourceTriangles;
        files.triangles = built->indices.size() / 3;
        files.error = built->error;
        files.empty = built->indices.empty();

        if(files.empty)
        {
            return files;
        }

        files.name = FileNamePart(level.name) + "_" + files.inputHash.substr(0, 12);
        files.textureSize = built->textureSize;
        files.emission = !built->emission.empty();
        files.emissionNits = built->emissionNits;
        files.directory = project.root / "Cache" / BakeFolder / (files.name + "." + std::to_string(GetCurrentProcessId()));
        fs::create_directories(files.directory);
        WriteTGA(files.directory / (files.name + BaseColorSuffix), built->textureSize, built->baseColor);
        WriteTGA(files.directory / (files.name + NormalSuffix), built->textureSize, built->normal);
        WriteTGA(files.directory / (files.name + ArmSuffix), built->textureSize, built->arm);

        if(files.emission)
        {
            WriteTGA(files.directory / (files.name + EmissionSuffix), built->textureSize, built->emission);
        }

        ImportedMesh mesh;
        mesh.vertices = std::move(built->vertices);
        mesh.indices = std::move(built->indices);

        // The importer turns V over.
        for(Vertex& vertex : mesh.vertices)
        {
            vertex.uv[1] = 1.0f - vertex.uv[1];
        }

        const fs::path model = files.directory / (files.name + ".fbx");
        PrimitiveMeshAssets::WriteFBX(mesh, model);
        // What every reader of the file will do with it, before anything names it.
        const ImportedMesh imported = ModelImporter::LoadFlattened(model, MeshUVOrientation::FlipV, MeshByteLimit, StandInImport());

        if(imported.indices.size() != mesh.indices.size())
        {
            return std::unexpected("The stand-in of " + level.name + " changed when it was written.");
        }

        return files;
    }
    catch(const std::exception& exception)
    {
        return std::unexpected(std::string(exception.what()));
    }
}

std::expected<LevelProxyAsset, std::string> Publish(const ProjectPaths& paths, ProjectAssetRegistry& registry, const Files& files)
{
    LevelProxyAsset asset;
    asset.inputHash = files.inputHash;

    if(files.empty)
    {
        return asset;
    }

    // Files this call moved into the project, to take back if a later step fails.
    std::vector<fs::path> placed;

    try
    {
        ProjectAssetRegistry staged = registry;

        // Moves one file into its folder and registers it, or finds it there from an earlier bake of the same input.
        const auto place = [&](const std::string& file, AssetType type, const char* folder) -> std::string
        {
            const fs::path relative = fs::path(folder) / BakeFolder / file;

            if(const AssetRecord* existing = staged.FindByPath(relative); existing && existing->type == type &&
                fs::exists(paths.GetRoot() / relative))
            {
                return existing->id.ToReference();
            }

            const std::optional<AssetID> id = AssetID::Generate();

            if(!id)
            {
                throw std::runtime_error("No asset identity could be made for " + relative.generic_string() + ".");
            }

            const AssetRecord record{*id, type, relative, type == AssetType::Mesh ? StandInImport() : MeshImportUnits{}};

            if(!ValidateAssetRecord(record) || !staged.Register(record))
            {
                throw std::runtime_error(relative.generic_string() + " cannot be registered.");
            }

            fs::create_directories((paths.GetRoot() / relative).parent_path());
            fs::rename(files.directory / file, paths.GetRoot() / relative);
            placed.push_back(paths.GetRoot() / relative);
            return id->ToReference();
        };

        const std::string mesh = place(files.name + ".fbx", AssetType::Mesh, "Meshes");
        MaterialAssetData material;
        // The textures hold the values.
        material.roughness = 1.0f;
        material.metallic = 1.0f;
        material.twoSided = true;
        material.baseColorTexture = place(files.name + BaseColorSuffix, AssetType::Texture, "Textures");
        material.normalTexture = place(files.name + NormalSuffix, AssetType::Texture, "Textures");
        material.armTexture = place(files.name + ArmSuffix, AssetType::Texture, "Textures");

        if(files.emission)
        {
            material.emissionTexture = place(files.name + EmissionSuffix, AssetType::Texture, "Textures");
            material.emissionLuminance = files.emissionNits;
        }

        const std::string materialFile = files.name + ".material";
        std::string error;

        if(!MaterialAssetSerializer::SaveToFile(material, files.directory / materialFile, &error))
        {
            throw std::runtime_error("The stand-in's material cannot be written: " + error);
        }

        const std::string materialReference = place(materialFile, AssetType::Material, "Materials");

        if(!placed.empty() && !AssetRegistrySerializer::SaveToFile(staged, paths.GetAssetRegistryPath(), &error))
        {
            throw std::runtime_error("The project's asset registry cannot be saved: " + error);
        }

        registry = std::move(staged);
        asset.mesh = mesh;
        asset.material = materialReference;
        return asset;
    }
    catch(const std::exception& exception)
    {
        for(const fs::path& path : placed)
        {
            std::error_code ignored;
            fs::remove(path, ignored);
        }

        return std::unexpected(std::string(exception.what()));
    }
}
}
