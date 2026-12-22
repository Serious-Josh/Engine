#include "assets/DecalMaterialAsset.h"

#include "assets/AssetID.h"
#include "assets/AssetRecord.h"
#include "assets/AssetRegistrySerializer.h"
#include "assets/ProjectAssetRegistry.h"
#include "Project/ProjectPaths.h"

#include <cmath>
#include <fstream>
#include <utility>

namespace DecalMaterials
{
namespace
{
    using json = nlohmann::json;

    bool Fail(std::string* error, const std::string& message)
    {
        if(error)
        {
            *error = message;
        }

        return false;
    }

    bool InRange(float value, float minimum, float maximum)
    {
        return std::isfinite(value) && value >= minimum && value <= maximum;
    }

    struct FloatField
    {
        const char* key;
        float DecalMaterialData::* member;
        float minimum;
        float maximum;
    };

    // Every scalar with its key and range. Emission luminance is in nits.
    const std::array<FloatField, 18> FloatFields{{
        {"roughness", &DecalMaterialData::roughness, 0.0f, 1.0f},
        {"metalness", &DecalMaterialData::metalness, 0.0f, 1.0f},
        {"emissionLuminance", &DecalMaterialData::emissionLuminance, 0.0f, 1.0e6f},
        {"normalStrength", &DecalMaterialData::normalStrength, 0.0f, 4.0f},
        {"colorOpacity", &DecalMaterialData::colorOpacity, 0.0f, 1.0f},
        {"normalOpacity", &DecalMaterialData::normalOpacity, 0.0f, 1.0f},
        {"roughnessOpacity", &DecalMaterialData::roughnessOpacity, 0.0f, 1.0f},
        {"metalnessOpacity", &DecalMaterialData::metalnessOpacity, 0.0f, 1.0f},
        {"aoOpacity", &DecalMaterialData::aoOpacity, 0.0f, 1.0f},
        {"emissionOpacity", &DecalMaterialData::emissionOpacity, 0.0f, 1.0f},
        {"specular", &DecalMaterialData::specular, 0.0f, 1.0f},
        {"specularOpacity", &DecalMaterialData::specularOpacity, 0.0f, 1.0f},
        {"grime", &DecalMaterialData::grime, 0.0f, 1.0f},
        {"soot", &DecalMaterialData::soot, 0.0f, 1.0f},
        {"dust", &DecalMaterialData::dust, 0.0f, 1.0f},
        {"wet", &DecalMaterialData::wet, 0.0f, 2.0f},
        {"heightBlendThreshold", &DecalMaterialData::heightBlendThreshold, 0.0f, 1.0f},
        {"heightBlendSoftness", &DecalMaterialData::heightBlendSoftness, 0.0f, 1.0f}}};

    struct TextureField
    {
        const char* key;
        std::optional<std::string> DecalMaterialData::* member;
    };

    const std::array<TextureField, 4> TextureFields{{
        {"color", &DecalMaterialData::colorTexture},
        {"normal", &DecalMaterialData::normalTexture},
        {"mask", &DecalMaterialData::maskTexture},
        {"emission", &DecalMaterialData::emissionTexture}}};

    bool ValidColor(const std::array<float, 3>& color)
    {
        for(const float channel : color)
        {
            if(!InRange(channel, 0.0f, 1.0f))
            {
                return false;
            }
        }

        return true;
    }

    std::array<float, 3> ReadColor(const json& value, const char* key)
    {
        if(!value.is_array() || value.size() != 3)
        {
            throw std::runtime_error(std::string(key) + " must be an array of three numbers");
        }

        return {value[0].get<float>(), value[1].get<float>(), value[2].get<float>()};
    }
}

const char* BlendModeName(DecalBlendMode mode)
{
    switch(mode)
    {
    case DecalBlendMode::Paint:
        return "paint";
    case DecalBlendMode::Multiply:
        return "multiply";
    case DecalBlendMode::NormalOnly:
        return "normalOnly";
    case DecalBlendMode::Emissive:
        return "emissive";
    case DecalBlendMode::Accumulation:
        return "accumulation";
    default:
        return "paint";
    }
}

std::optional<DecalBlendMode> ParseBlendMode(std::string_view name)
{
    for(const DecalBlendMode mode : {DecalBlendMode::Paint, DecalBlendMode::Multiply, DecalBlendMode::NormalOnly,
        DecalBlendMode::Emissive, DecalBlendMode::Accumulation})
    {
        if(name == BlendModeName(mode))
        {
            return mode;
        }
    }

    return std::nullopt;
}

bool Validate(const DecalMaterialData& material, std::string* error)
{
    if(static_cast<std::uint8_t>(material.blendMode) > static_cast<std::uint8_t>(DecalBlendMode::Accumulation))
    {
        return Fail(error, "Unknown decal blend mode.");
    }

    for(const FloatField& field : FloatFields)
    {
        if(!InRange(material.*field.member, field.minimum, field.maximum))
        {
            return Fail(error, std::string("Decal material ") + field.key + " is out of range.");
        }
    }

    if(!ValidColor(material.color) || !ValidColor(material.emissionColor))
    {
        return Fail(error, "Decal material colors must be finite and within [0, 1].");
    }

    if(!ColorSpace::ValidColorInput(material.emissionInput) || material.emissionInput.mode == ColorInputMode::Kelvin)
    {
        return Fail(error, "Decal material emissionColorInput must be srgb, displayP3, rec2020 or wavelength, with purity 0-1 "
            "and 380-700 nm.");
    }

    for(const TextureField& field : TextureFields)
    {
        const std::optional<std::string>& reference = material.*field.member;

        if(reference && !AssetID::ParseReference(*reference))
        {
            return Fail(error, std::string("Decal material texture ") + field.key + " is not an asset:<uuid> reference.");
        }
    }

    return true;
}

json Serialize(const DecalMaterialData& material)
{
    const DecalMaterialData defaults{};
    json document;
    document["schemaVersion"] = SchemaVersion;
    document["blendMode"] = BlendModeName(material.blendMode);

    if(material.color != defaults.color)
    {
        document["color"] = material.color;
    }

    if(material.emissionColor != defaults.emissionColor)
    {
        document["emissionColor"] = material.emissionColor;
    }

    if(material.emissionInput.mode != defaults.emissionInput.mode)
    {
        document["emissionColorInput"] = ColorSpace::InputModeName(material.emissionInput.mode);
    }

    if(material.emissionInput.wavelength != defaults.emissionInput.wavelength)
    {
        document["emissionColorWavelength"] = material.emissionInput.wavelength;
    }

    if(material.emissionInput.purity != defaults.emissionInput.purity)
    {
        document["emissionColorPurity"] = material.emissionInput.purity;
    }

    for(const FloatField& field : FloatFields)
    {
        if(material.*field.member != defaults.*field.member)
        {
            document[field.key] = material.*field.member;
        }
    }

    if(material.heightBlend)
    {
        document["heightBlend"] = true;
    }

    if(material.saveRuntimeDecals)
    {
        document["saveRuntimeDecals"] = true;
    }

    if(!material.castsLight)
    {
        document["castsLight"] = false;
    }

    json textures = json::object();

    for(const TextureField& field : TextureFields)
    {
        const std::optional<std::string>& reference = material.*field.member;
        textures[field.key] = reference ? json(*reference) : json(nullptr);
    }

    document["textures"] = std::move(textures);
    return document;
}

bool Deserialize(const json& document, DecalMaterialData& material, std::string* error)
{
    try
    {
        if(!document.is_object() || !document.contains("schemaVersion"))
        {
            return Fail(error, "Unsupported decal material schema.");
        }

        const int schemaVersion = document.at("schemaVersion").get<int>();

        if(schemaVersion != 1 && schemaVersion != SchemaVersion)
        {
            return Fail(error, "Unsupported decal material schema.");
        }

        DecalMaterialData staged;

        if(document.contains("blendMode"))
        {
            const std::optional<DecalBlendMode> mode = ParseBlendMode(document.at("blendMode").get<std::string>());

            if(!mode)
            {
                return Fail(error, "Unknown decal blend mode.");
            }

            staged.blendMode = *mode;
        }

        if(document.contains("color"))
        {
            staged.color = ReadColor(document.at("color"), "color");
        }

        if(document.contains("emissionColor"))
        {
            staged.emissionColor = ReadColor(document.at("emissionColor"), "emissionColor");
        }

        if(document.contains("emissionColorInput"))
        {
            const json& input = document.at("emissionColorInput");

            if(!input.is_string() || !ColorSpace::ParseInputMode(input.get<std::string>(), staged.emissionInput.mode))
            {
                return Fail(error, "Unknown decal emissionColorInput.");
            }
        }

        if(document.contains("emissionColorWavelength"))
        {
            staged.emissionInput.wavelength = document.at("emissionColorWavelength").get<float>();
        }

        if(document.contains("emissionColorPurity"))
        {
            staged.emissionInput.purity = document.at("emissionColorPurity").get<float>();
        }

        for(const FloatField& field : FloatFields)
        {
            if(document.contains(field.key))
            {
                staged.*field.member = document.at(field.key).get<float>();
            }
        }

        if(document.contains("heightBlend"))
        {
            staged.heightBlend = document.at("heightBlend").get<bool>();
        }

        if(document.contains("saveRuntimeDecals"))
        {
            staged.saveRuntimeDecals = document.at("saveRuntimeDecals").get<bool>();
        }

        if(document.contains("castsLight"))
        {
            staged.castsLight = document.at("castsLight").get<bool>();
        }

        if(document.contains("textures"))
        {
            const json& textures = document.at("textures");

            for(const TextureField& field : TextureFields)
            {
                if(textures.contains(field.key) && !textures.at(field.key).is_null())
                {
                    staged.*field.member = textures.at(field.key).get<std::string>();
                }
            }
        }

        // Schema 1 stored color, and an sRGB or Wavelength-preview emissionColor, sRGB-encoded: decoded once here exactly as
        // the renderer decoded them at upload, so an old decal renders identically. Display P3 / Rec.2020 numbers were
        // already linear.
        if(schemaVersion < LinearColorSchemaVersion)
        {
            for(float& value : staged.color)
            {
                value = LinearFromSchema1(value);
            }

            if(staged.emissionInput.mode == ColorInputMode::Srgb || staged.emissionInput.mode == ColorInputMode::Wavelength)
            {
                for(float& value : staged.emissionColor)
                {
                    value = LinearFromSchema1(value);
                }
            }
        }

        if(!Validate(staged, error))
        {
            return false;
        }

        material = std::move(staged);
        return true;
    }
    catch(const std::exception& exception)
    {
        return Fail(error, std::string("Invalid decal material: ") + exception.what());
    }
}

bool SaveToFile(const DecalMaterialData& material, const std::filesystem::path& path, std::string* error)
{
    if(!Validate(material, error))
    {
        return false;
    }

    // Written beside the file, then renamed over it, so a failed write cannot damage an existing material.
    std::filesystem::path temporary = path;
    temporary += L".saving";

    {
        std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
        file << Serialize(material).dump(4) << '\n';
        file.flush();

        if(!file.good())
        {
            return Fail(error, "Cannot write decal material file.");
        }
    }

    std::error_code filesystemError;
    std::filesystem::rename(temporary, path, filesystemError);

    if(filesystemError)
    {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        return Fail(error, "Cannot replace decal material file: " + filesystemError.message());
    }

    return true;
}

bool LoadFromFile(const std::filesystem::path& path, DecalMaterialData& material, std::string* error)
{
    std::ifstream file(path, std::ios::binary);

    if(!file)
    {
        return Fail(error, "Cannot read decal material file.");
    }

    const json document = json::parse(file, nullptr, false);

    if(document.is_discarded())
    {
        return Fail(error, "Decal material file is not valid JSON.");
    }

    return Deserialize(document, material, error);
}

std::vector<std::byte> EncodePackaged(const DecalMaterialData& material)
{
    const std::string text = Serialize(material).dump();
    const auto* first = reinterpret_cast<const std::byte*>(text.data());
    return std::vector<std::byte>(first, first + text.size());
}

bool DecodePackaged(std::span<const std::byte> bytes, DecalMaterialData& material, std::string* error)
{
    if(bytes.size() > PackagedLimit)
    {
        return Fail(error, "Packaged decal material is too large.");
    }

    const char* first = reinterpret_cast<const char*>(bytes.data());
    const json document = json::parse(first, first + bytes.size(), nullptr, false);

    if(document.is_discarded())
    {
        return Fail(error, "Packaged decal material is not valid JSON.");
    }

    return Deserialize(document, material, error);
}

std::optional<std::string> CreateAsset(const ProjectPaths& paths, ProjectAssetRegistry& registry,
    const std::filesystem::path& relativePath, const DecalMaterialData& material, std::string* error)
{
    if(!Validate(material, error))
    {
        return std::nullopt;
    }

    const auto id = AssetID::Generate();

    if(!id)
    {
        Fail(error, "Cannot generate an asset ID.");
        return std::nullopt;
    }

    const AssetRecord record{*id, AssetType::DecalMaterial, relativePath};
    ProjectAssetRegistry staged = registry;

    if(!ValidateAssetRecord(record) || !staged.Register(record))
    {
        Fail(error, "Invalid or already registered decal material path.");
        return std::nullopt;
    }

    const std::filesystem::path destination = paths.GetRoot() / relativePath;
    std::error_code filesystemError;
    std::filesystem::create_directories(destination.parent_path(), filesystemError);

    if(std::filesystem::exists(destination, filesystemError))
    {
        Fail(error, "A file with this name already exists.");
        return std::nullopt;
    }

    if(!SaveToFile(material, destination, error))
    {
        return std::nullopt;
    }

    std::string registryError;

    if(!AssetRegistrySerializer::SaveToFile(staged, paths.GetAssetRegistryPath(), &registryError))
    {
        std::filesystem::remove(destination, filesystemError);
        Fail(error, "Cannot persist the registration: " + registryError);
        return std::nullopt;
    }

    registry = std::move(staged);
    return id->ToReference();
}
}
