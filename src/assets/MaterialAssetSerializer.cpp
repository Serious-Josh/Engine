#include "assets/MaterialAssetSerializer.h"
#include "assets/AssetID.h"
#include "Renderer/OpenPBRMaterialParameters.h"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

// Material documents.
//
// Schema 2 (current) stores the OpenPBR Surface parameters under OpenPBR's names (base_color, specular_roughness,
// coat_weight, ...), plus Engine's own fields in camelCase (surface detail, preferARM, the path-traced AO extension and
// the texture references).
//
// Schema 1 described one of three material models; it is migrated on load (OpenPBR report, decisions 1 to 3):
// - metallicRoughness: base color, roughness and metalness as they were, specular_ior 1.5 (the fixed F0 0.04 it used);
// - dielectric: metalness 0 (the model ignored it), specular_ior from ior;
// - conductor: metalness 1 with base_color and specular_color fitted to the complex IOR (n, k) as F82-tint colors.
// Schema 1 coupled the diffuse Oren-Nayar roughness to the specular roughness; schema 2 has OpenPBR's separate
// base_diffuse_roughness, and migration takes OpenPBR's default 0 (Lambertian), accepting that change of look.
namespace
{
    using json = nlohmann::json;

    constexpr int CurrentSchemaVersion = 2;

    std::string_view DetailModeName(SurfaceDetailMode mode)
    {
        switch (mode){
            case SurfaceDetailMode::NormalOnly:
                return "normalOnly";
            case SurfaceDetailMode::ParallaxOcclusion:
                return "parallaxOcclusion";
            case SurfaceDetailMode::GeometryWithParallaxFallback:
                return "geometryWithParallaxFallback";
            default:
                throw std::runtime_error("Invalid surface detail mode");
        }
    }

    SurfaceDetailMode ParseDetailMode(const std::string& value)
    {
        if(value == "normalOnly"){
            return SurfaceDetailMode::NormalOnly;
        }

        if(value == "parallaxOcclusion"){
            return SurfaceDetailMode::ParallaxOcclusion;
        }

        if(value == "geometryWithParallaxFallback"){
            return SurfaceDetailMode::GeometryWithParallaxFallback;
        }

        throw std::runtime_error("Invalid surface detail mode");
    }

    std::string_view OpacityModeName(MaterialOpacityMode mode)
    {
        switch(mode)
        {
        case MaterialOpacityMode::Opaque:
            return "opaque";
        case MaterialOpacityMode::Masked:
            return "masked";
        case MaterialOpacityMode::Blend:
            return "blend";
        case MaterialOpacityMode::Additive:
            return "additive";
        }

        throw std::runtime_error("Invalid opacity mode");
    }

    std::string_view DistantCutoutName(MaterialDistantCutout mode)
    {
        switch(mode)
        {
        case MaterialDistantCutout::Dithered:
            return "dithered";
        case MaterialDistantCutout::DitheredLate:
            return "ditheredLate";
        case MaterialDistantCutout::Fixed:
            return "fixed";
        }

        throw std::runtime_error("Invalid distant cutout");
    }

    MaterialDistantCutout ParseDistantCutout(const std::string& value)
    {
        if(value == "dithered")
        {
            return MaterialDistantCutout::Dithered;
        }

        if(value == "ditheredLate")
        {
            return MaterialDistantCutout::DitheredLate;
        }

        if(value == "fixed")
        {
            return MaterialDistantCutout::Fixed;
        }

        throw std::runtime_error("Invalid distantCutout");
    }

    std::string_view WallTextureName(MaterialWallTexture mode)
    {
        switch(mode)
        {
        case MaterialWallTexture::Off:
            return "off";
        case MaterialWallTexture::RaisedSide:
            return "raised";
        case MaterialWallTexture::LowerSide:
            return "lower";
        case MaterialWallTexture::Split:
            return "split";
        }

        throw std::runtime_error("Invalid wall texture");
    }

    MaterialWallTexture ParseWallTexture(const std::string& value)
    {
        if(value == "off")
        {
            return MaterialWallTexture::Off;
        }

        if(value == "raised")
        {
            return MaterialWallTexture::RaisedSide;
        }

        if(value == "lower")
        {
            return MaterialWallTexture::LowerSide;
        }

        if(value == "split")
        {
            return MaterialWallTexture::Split;
        }

        throw std::runtime_error("Invalid wallTexture");
    }

    // Vertex color routes, in MaterialVertexColorRoute order, and the document keys of the four channels.
    constexpr std::array<std::string_view, 8> VertexColorRouteNames =
        {"none", "ao", "roughness", "coat", "fuzz", "specular", "blendMask", "accumulation"};
    constexpr std::array<const char*, 4> VertexColorRouteKeys =
        {"vertexColorRed", "vertexColorGreen", "vertexColorBlue", "vertexColorAlpha"};
    constexpr std::array<const char*, 4> VertexColorInvertKeys =
        {"vertexColorRedInvert", "vertexColorGreenInvert", "vertexColorBlueInvert", "vertexColorAlphaInvert"};

    std::string_view VertexColorRouteName(MaterialVertexColorRoute route)
    {
        const size_t index = static_cast<size_t>(route);

        if(index >= VertexColorRouteNames.size())
        {
            throw std::runtime_error("Invalid vertex color route");
        }

        return VertexColorRouteNames[index];
    }

    MaterialVertexColorRoute ParseVertexColorRoute(const std::string& value)
    {
        for(size_t index = 0; index < VertexColorRouteNames.size(); ++index)
        {
            if(value == VertexColorRouteNames[index])
            {
                return static_cast<MaterialVertexColorRoute>(index);
            }
        }

        throw std::runtime_error("Invalid vertex color route");
    }

    std::string_view ShadowModeName(MaterialShadowMode mode)
    {
        switch(mode)
        {
        case MaterialShadowMode::None:
            return "none";
        case MaterialShadowMode::Cutout:
            return "cutout";
        }

        throw std::runtime_error("Invalid shadow mode");
    }

    MaterialShadowMode ParseShadowMode(const std::string& value)
    {
        if(value == "none")
        {
            return MaterialShadowMode::None;
        }

        if(value == "cutout")
        {
            return MaterialShadowMode::Cutout;
        }

        throw std::runtime_error("Invalid shadowMode");
    }

    std::string_view PassOrderName(MaterialPassOrder order)
    {
        switch(order)
        {
        case MaterialPassOrder::Default:
            return "default";
        case MaterialPassOrder::AfterUpscaling:
            return "afterUpscaling";
        }

        throw std::runtime_error("Invalid pass order");
    }

    std::string_view RefractionModelName(MaterialRefractionModel model)
    {
        switch(model)
        {
        case MaterialRefractionModel::Box:
            return "box";
        case MaterialRefractionModel::Sphere:
            return "sphere";
        }

        throw std::runtime_error("Invalid refraction model");
    }

    MaterialRefractionModel ParseRefractionModel(const std::string& value)
    {
        if(value == "box")
        {
            return MaterialRefractionModel::Box;
        }

        if(value == "sphere")
        {
            return MaterialRefractionModel::Sphere;
        }

        throw std::runtime_error("Invalid refractionModel");
    }

    MaterialPassOrder ParsePassOrder(const std::string& value)
    {
        if(value == "default")
        {
            return MaterialPassOrder::Default;
        }

        if(value == "afterUpscaling")
        {
            return MaterialPassOrder::AfterUpscaling;
        }

        throw std::runtime_error("Invalid passOrder");
    }

    MaterialOpacityMode ParseOpacityMode(const std::string& value)
    {
        if(value == "opaque")
        {
            return MaterialOpacityMode::Opaque;
        }

        if(value == "masked")
        {
            return MaterialOpacityMode::Masked;
        }

        if(value == "blend")
        {
            return MaterialOpacityMode::Blend;
        }

        if(value == "additive")
        {
            return MaterialOpacityMode::Additive;
        }

        throw std::runtime_error("Invalid opacityMode");
    }

    std::string_view CoatNormalName(bool followsBaseNormal)
    {
        return followsBaseNormal ? "base" : "smooth";
    }

    bool ParseCoatNormal(const std::string& value)
    {
        if(value == "smooth")
        {
            return false;
        }

        if(value == "base")
        {
            return true;
        }

        throw std::runtime_error("Invalid coat_normal");
    }

    float ReadFiniteFloat(const json& object, const char* key)
    {
        const json& value = object.at(key);

        if(!value.is_number()){
            throw std::runtime_error(std::string(key) + " must be numeric");
        }

        const float result = value.get<float>();

        if(!std::isfinite(result)){
            throw std::runtime_error(std::string(key) + " must be finite");
        }

        return result;
    }

    std::array<float, 2> ReadFloat2(const json& object, const char* key)
    {
        const json& value = object.at(key);

        if(!value.is_array() || value.size() != 2 || !value[0].is_number() || !value[1].is_number())
        {
            throw std::runtime_error(std::string(key) + " must contain 2 numbers");
        }

        const std::array<float, 2> result = {value[0].get<float>(), value[1].get<float>()};

        if(!std::isfinite(result[0]) || !std::isfinite(result[1]))
        {
            throw std::runtime_error(std::string(key) + " contains a non-finite value");
        }

        return result;
    }

    std::array<float, 3> ReadFloat3(
        const json& object,
        const char* key)
    {
        const json& value = object.at(key);

        if(!value.is_array() || value.size() != 3){
            throw std::runtime_error(std::string(key) + " must contain 3 numbers");
        }

        std::array<float, 3> result{};

        for(std::size_t i = 0; i < 3; ++i)
        {
            if (!value[i].is_number()){
                throw std::runtime_error(std::string(key) + " contains a non-number");
            }

            result[i] = value[i].get<float>();

            if(!std::isfinite(result[i])){
                throw std::runtime_error(std::string(key) + " contains a non-finite value");
            }
        }

        return result;
    }

    void ValidateFloat(float value, const char* name)
    {
        if(!std::isfinite(value)){
            throw std::runtime_error(std::string(name) + " must be finite");
        }
    }

    void ValidateUnitFloat(float value, const char* name)
    {
        ValidateFloat(value, name);

        if(value < 0.0f || value > 1.0f){
            throw std::runtime_error(std::string(name) + " must be between 0 and 1");
        }
    }

    void ValidateUnitColor(const std::array<float, 3>& color, const char* name)
    {
        for(float value : color)
        {
            ValidateUnitFloat(value, name);
        }
    }

    void ValidatePositiveFloat(float value, const char* name)
    {
        ValidateFloat(value, name);

        if(value <= 0.0f)
        {
            throw std::runtime_error(std::string(name) + " must be positive");
        }
    }

    void ValidateNonnegativeFloat(float value, const char* name)
    {
        ValidateFloat(value, name);

        if(value < 0.0f)
        {
            throw std::runtime_error(std::string(name) + " must be nonnegative");
        }
    }

    void ValidateMaterial(const MaterialAssetData& material)
    {
        DetailModeName(material.surfaceDetailMode);

        ValidateUnitColor(material.baseColor, "base_color");
        ValidateUnitFloat(material.baseWeight, "base_weight");
        ValidateUnitFloat(material.metallic, "base_metalness");
        ValidateUnitFloat(material.diffuseRoughness, "base_diffuse_roughness");

        ValidateUnitFloat(material.roughness, "specular_roughness");
        ValidatePositiveFloat(material.ior, "specular_ior");
        ValidateNonnegativeFloat(material.specularWeight, "specular_weight");
        ValidateUnitColor(material.specularColor, "specular_color");
        ValidateUnitFloat(material.anisotropy, "specular_roughness_anisotropy");
        ValidateFloat(material.anisotropyRotationDegrees, "specularAnisotropyRotationDegrees");

        ValidateUnitFloat(material.coatWeight, "coat_weight");
        ValidateUnitColor(material.coatColor, "coat_color");
        ValidateUnitFloat(material.coatRoughness, "coat_roughness");
        ValidatePositiveFloat(material.coatIor, "coat_ior");
        ValidateUnitFloat(material.coatDarkening, "coat_darkening");

        ValidateUnitFloat(material.fuzzWeight, "fuzz_weight");
        ValidateUnitColor(material.fuzzColor, "fuzz_color");
        ValidateUnitFloat(material.fuzzRoughness, "fuzz_roughness");

        ValidateUnitFloat(material.thinFilmWeight, "thin_film_weight");
        ValidateNonnegativeFloat(material.thinFilmThickness, "thin_film_thickness");
        ValidatePositiveFloat(material.thinFilmIor, "thin_film_ior");

        ValidateUnitFloat(material.aoDiffuse, "pathTracedAODiffuse");
        ValidateUnitFloat(material.aoSpecularWeight, "pathTracedAOSpecularWeight");

        ValidateFloat(material.heightScale, "heightScale");
        ValidateFloat(material.heightBias, "heightBias");

        for(const float tiling : material.legacyUvTiling)
        {
            ValidateFloat(tiling, "uvTiling");

            // Positive only: a mirrored axis would also need the tangent frame flipped (not supported).
            if(!(tiling > 0.0f))
            {
                throw std::runtime_error("uvTiling must be greater than 0");
            }
        }

        for(const float offset : material.legacyUvOffset)
        {
            ValidateFloat(offset, "uvOffset");
        }

        OpacityModeName(material.opacityMode);
        ValidateUnitFloat(material.geometryOpacity, "geometry_opacity");
        ValidateUnitFloat(material.opacityCutoff, "opacityCutoff");

        ValidateUnitFloat(material.transmissionWeight, "transmission_weight");
        ValidateUnitColor(material.transmissionColor, "transmission_color");
        ValidateNonnegativeFloat(material.transmissionDepth, "transmission_depth");
        ValidateNonnegativeFloat(material.emissionLuminance, "emission_luminance");
        ValidateUnitColor(material.emissionColor, "emission_color");

        if(!ColorSpace::ValidColorInput(material.emissionInput) || material.emissionInput.mode == ColorInputMode::Kelvin)
        {
            throw std::runtime_error("emission_color_input must be srgb, displayP3, rec2020 or wavelength, with purity 0-1 and "
                "380-700 nm");
        }
        ValidateUnitFloat(material.subsurfaceWeight, "subsurface_weight");
        ValidateUnitColor(material.subsurfaceColor, "subsurface_color");

        if(material.porosity)
        {
            ValidateUnitFloat(*material.porosity, "porosity");
        }
        ValidateFloat(material.subsurfaceAnisotropy, "subsurface_scatter_anisotropy");

        if(material.subsurfaceAnisotropy < -1.0f || material.subsurfaceAnisotropy > 1.0f)
        {
            throw std::runtime_error("subsurface_scatter_anisotropy must be in [-1, 1]");
        }

        ValidateNonnegativeFloat(material.subsurfaceRadius, "subsurface_radius");

        for(const float scale : material.subsurfaceRadiusScale)
        {
            ValidateFloat(scale, "subsurface_radius_scale");

            if(scale < 0.0f)
            {
                throw std::runtime_error("subsurface_radius_scale must not be negative");
            }
        }

        ShadowModeName(material.shadowMode);
        DistantCutoutName(material.distantCutout);
        WallTextureName(material.wallTexture);
        const MaterialDisplacementGeometry& geometry = material.displacementGeometry;
        ValidatePositiveFloat(geometry.detail, "displacementGeometry.detail");
        ValidatePositiveFloat(geometry.geometryRange, "displacementGeometry.geometryRange");
        ValidatePositiveFloat(geometry.rayDetail, "displacementGeometry.rayDetail");
        ValidatePositiveFloat(geometry.morphSmoothness, "displacementGeometry.morphSmoothness");
        PassOrderName(material.passOrder);
        RefractionModelName(material.refractionModel);

        for(const MaterialVertexColorRoute route : material.vertexColorRoutes)
        {
            VertexColorRouteName(route);
        }

        const std::optional<std::string>* textures[] =
        {
            &material.baseColorTexture,
            &material.normalTexture,
            &material.roughnessTexture,
            &material.metallicTexture,
            &material.armTexture,
            &material.aoTexture,
            &material.heightTexture,
            &material.opacityTexture,
            &material.emissionTexture,
            &material.subsurfaceTexture,
            &material.layersTexture,
            &material.specularTexture,
            &material.anisotropyTexture
        };

        for (const auto* texture : textures)
        {
            if(texture->has_value() && !AssetID::ParseReference(**texture).has_value())
            {
                throw std::runtime_error("Invalid texture asset reference");
            }
        }
    }

    std::optional<std::string> ReadTextureReference(
        const json& textures,
        const char* key)
    {
        const json& value = textures.at(key);

        if(value.is_null()){
            return std::nullopt;
        }

        if(!value.is_string()){
            throw std::runtime_error(std::string(key) + " must be null or a string");
        }

        const std::string reference = value.get<std::string>();

        if(!AssetID::ParseReference(reference).has_value()){
            throw std::runtime_error(std::string(key) + " has an invalid asset ID");
        }

        return reference;
    }

    // Every top-level key Deserialize reads from a schema 1 document: schemaVersion, then ReadSchemaOne's model fields and
    // ReadSharedFields' fields. It must match the keys those functions read (each with its own type, so they cannot read
    // from this list): Build Game rejects a schema 1 source with any key outside it (SchemaOneDocumentKeys).
    constexpr std::array<std::string_view, 13> SchemaOneDocumentKeyList =
    {
        "schemaVersion",
        "model",
        "baseColor",
        "roughness",
        "metallic",
        "ior",
        "conductorN",
        "conductorK",
        "surfaceDetailMode",
        "heightScale",
        "heightBias",
        "preferARM",
        "textures"
    };

    // The "textures" keys ReadSharedFields reads (schema 1 and schema 2 alike); it must match them (SchemaOneTextureKeys).
    constexpr std::array<std::string_view, 7> SchemaOneTextureKeyList =
    {
        "baseColor",
        "normal",
        "roughness",
        "metallic",
        "arm",
        "ao",
        "height"
    };

    // The fields schema 1 and schema 2 share under the same names.
    void ReadSharedFields(const json& document, MaterialAssetData& staged)
    {
        staged.surfaceDetailMode = ParseDetailMode(document.at("surfaceDetailMode").get<std::string>());

        staged.heightScale = ReadFiniteFloat(document, "heightScale");
        staged.heightBias = ReadFiniteFloat(document, "heightBias");
        staged.preferARM = document.at("preferARM").get<bool>();

        const json& textures = document.at("textures");

        if(!textures.is_object()){
            throw std::runtime_error("textures must be an object");
        }

        staged.baseColorTexture = ReadTextureReference(textures, "baseColor");
        staged.normalTexture = ReadTextureReference(textures, "normal");
        staged.roughnessTexture = ReadTextureReference(textures, "roughness");
        staged.metallicTexture = ReadTextureReference(textures, "metallic");
        staged.armTexture = ReadTextureReference(textures, "arm");
        staged.aoTexture = ReadTextureReference(textures, "ao");
        staged.heightTexture = ReadTextureReference(textures, "height");
    }

    // Masked materials (2026-12-03), added after schema 2 shipped. Each key is optional and written only when it differs
    // from its default (WriteOpacityFields), so every material saved before keeps its exact document and loads opaque.
    void ReadOpacityFields(const json& document, MaterialAssetData& staged)
    {
        if(document.contains("opacityMode"))
        {
            staged.opacityMode = ParseOpacityMode(document.at("opacityMode").get<std::string>());
        }

        if(document.contains("geometry_opacity"))
        {
            staged.geometryOpacity = ReadFiniteFloat(document, "geometry_opacity");
        }

        if(document.contains("opacityCutoff"))
        {
            staged.opacityCutoff = ReadFiniteFloat(document, "opacityCutoff");
        }

        if(document.contains("twoSided"))
        {
            staged.twoSided = document.at("twoSided").get<bool>();
        }

        if(document.contains("airSolid"))
        {
            staged.airSolid = document.at("airSolid").get<bool>();
        }

        if(document.contains("distantCutout"))
        {
            staged.distantCutout = ParseDistantCutout(document.at("distantCutout").get<std::string>());
        }

        const json& textures = document.at("textures");

        if(textures.contains("opacity"))
        {
            staged.opacityTexture = ReadTextureReference(textures, "opacity");
        }
    }

    void WriteOpacityFields(const MaterialAssetData& material, json& document)
    {
        const MaterialAssetData defaults{};

        if(material.opacityMode != defaults.opacityMode)
        {
            document["opacityMode"] = OpacityModeName(material.opacityMode);
        }

        if(material.geometryOpacity != defaults.geometryOpacity)
        {
            document["geometry_opacity"] = material.geometryOpacity;
        }

        if(material.opacityCutoff != defaults.opacityCutoff)
        {
            document["opacityCutoff"] = material.opacityCutoff;
        }

        if(material.twoSided != defaults.twoSided)
        {
            document["twoSided"] = material.twoSided;
        }

        if(material.airSolid != defaults.airSolid)
        {
            document["airSolid"] = material.airSolid;
        }

        if(material.distantCutout != defaults.distantCutout)
        {
            document["distantCutout"] = DistantCutoutName(material.distantCutout);
        }

        if(material.opacityTexture.has_value())
        {
            document["textures"]["opacity"] = *material.opacityTexture;
        }
    }

    // Forward transparency F0 (2026-12-04): OpenPBR transmission and emission plus the forward materials' shadow mode,
    // render order and pass order. As for the opacity fields, each key is optional and written only when it differs
    // from its default, so every material saved before keeps its exact document (and its cooked bytes).
    void ReadTransmissionAndEmissionFields(const json& document, MaterialAssetData& staged)
    {
        if(document.contains("transmission_weight"))
        {
            staged.transmissionWeight = ReadFiniteFloat(document, "transmission_weight");
        }

        if(document.contains("transmission_color"))
        {
            staged.transmissionColor = ReadFloat3(document, "transmission_color");
        }

        if(document.contains("transmission_depth"))
        {
            staged.transmissionDepth = ReadFiniteFloat(document, "transmission_depth");
        }

        if(document.contains("geometry_thin_walled"))
        {
            staged.thinWalled = document.at("geometry_thin_walled").get<bool>();
        }

        if(document.contains("emission_luminance"))
        {
            staged.emissionLuminance = ReadFiniteFloat(document, "emission_luminance");
        }

        if(document.contains("emission_color"))
        {
            staged.emissionColor = ReadFloat3(document, "emission_color");
        }

        // Working color space CS10/CS10c (optional; absent = sRGB values, purity 0).
        if(document.contains("emission_color_input"))
        {
            const json& input = document.at("emission_color_input");

            if(!input.is_string() || !ColorSpace::ParseInputMode(input.get<std::string>(), staged.emissionInput.mode))
            {
                throw std::runtime_error("emission_color_input must be srgb, displayP3, rec2020 or wavelength");
            }
        }

        if(document.contains("emission_color_wavelength"))
        {
            staged.emissionInput.wavelength = ReadFiniteFloat(document, "emission_color_wavelength");
        }

        if(document.contains("emission_color_purity"))
        {
            staged.emissionInput.purity = ReadFiniteFloat(document, "emission_color_purity");
        }

        if(document.contains("shadowMode"))
        {
            staged.shadowMode = ParseShadowMode(document.at("shadowMode").get<std::string>());
        }

        if(document.contains("renderOrder"))
        {
            const json& value = document.at("renderOrder");

            if(!value.is_number_integer())
            {
                throw std::runtime_error("renderOrder must be an integer");
            }

            staged.renderOrder = value.get<int>();
        }

        if(document.contains("passOrder"))
        {
            staged.passOrder = ParsePassOrder(document.at("passOrder").get<std::string>());
        }

        if(document.contains("refractionModel"))
        {
            staged.refractionModel = ParseRefractionModel(document.at("refractionModel").get<std::string>());
        }

        if(document.contains("screenRefraction"))
        {
            staged.screenRefraction = document.at("screenRefraction").get<bool>();
        }

        if(document.contains("pathTracedTransmission"))
        {
            staged.pathTracedTransmission = document.at("pathTracedTransmission").get<bool>();
        }

        const json& textures = document.at("textures");

        if(textures.contains("emission"))
        {
            staged.emissionTexture = ReadTextureReference(textures, "emission");
        }
    }

    // Subsurface (P-13): OpenPBR subsurface_* and the Engine's base-color tint option, plus the subsurface color texture.
    // Optional keys written only when they differ from their defaults, so every earlier material keeps its exact document.
    void ReadSubsurfaceFields(const json& document, MaterialAssetData& staged)
    {
        if(document.contains("subsurface_weight"))
        {
            staged.subsurfaceWeight = ReadFiniteFloat(document, "subsurface_weight");
        }

        if(document.contains("subsurface_color"))
        {
            staged.subsurfaceColor = ReadFloat3(document, "subsurface_color");
        }

        if(document.contains("subsurface_scatter_anisotropy"))
        {
            staged.subsurfaceAnisotropy = ReadFiniteFloat(document, "subsurface_scatter_anisotropy");
        }

        if(document.contains("subsurface_radius"))
        {
            staged.subsurfaceRadius = ReadFiniteFloat(document, "subsurface_radius");
        }

        if(document.contains("subsurface_radius_scale"))
        {
            staged.subsurfaceRadiusScale = ReadFloat3(document, "subsurface_radius_scale");
        }

        if(document.contains("subsurfaceTintByBaseTexture"))
        {
            staged.subsurfaceTintByBaseTexture = document.at("subsurfaceTintByBaseTexture").get<bool>();
        }

        const json& textures = document.at("textures");

        if(textures.contains("subsurface"))
        {
            staged.subsurfaceTexture = ReadTextureReference(textures, "subsurface");
        }
    }

    void WriteSubsurfaceFields(const MaterialAssetData& material, json& document)
    {
        const MaterialAssetData defaults{};

        if(material.subsurfaceWeight != defaults.subsurfaceWeight)
        {
            document["subsurface_weight"] = material.subsurfaceWeight;
        }

        if(material.subsurfaceColor != defaults.subsurfaceColor)
        {
            document["subsurface_color"] = material.subsurfaceColor;
        }

        if(material.subsurfaceAnisotropy != defaults.subsurfaceAnisotropy)
        {
            document["subsurface_scatter_anisotropy"] = material.subsurfaceAnisotropy;
        }

        if(material.subsurfaceRadius != defaults.subsurfaceRadius)
        {
            document["subsurface_radius"] = material.subsurfaceRadius;
        }

        if(material.subsurfaceRadiusScale != defaults.subsurfaceRadiusScale)
        {
            document["subsurface_radius_scale"] = material.subsurfaceRadiusScale;
        }

        if(material.subsurfaceTintByBaseTexture != defaults.subsurfaceTintByBaseTexture)
        {
            document["subsurfaceTintByBaseTexture"] = material.subsurfaceTintByBaseTexture;
        }

        if(material.subsurfaceTexture.has_value())
        {
            document["textures"]["subsurface"] = *material.subsurfaceTexture;
        }
    }

    // Layer maps: three optional texture slots and the base-color tint options. As above, a key is written only when it
    // differs from its default, so every earlier material keeps its exact document.
    void ReadLayerMapFields(const json& document, MaterialAssetData& staged)
    {
        if(document.contains("coatTintByBaseTexture"))
        {
            staged.coatTintByBaseTexture = document.at("coatTintByBaseTexture").get<bool>();
        }

        if(document.contains("fuzzTintByBaseTexture"))
        {
            staged.fuzzTintByBaseTexture = document.at("fuzzTintByBaseTexture").get<bool>();
        }

        const json& textures = document.at("textures");

        if(textures.contains("layers"))
        {
            staged.layersTexture = ReadTextureReference(textures, "layers");
        }

        if(textures.contains("specular"))
        {
            staged.specularTexture = ReadTextureReference(textures, "specular");
        }

        if(textures.contains("anisotropy"))
        {
            staged.anisotropyTexture = ReadTextureReference(textures, "anisotropy");
        }
    }

    void WriteLayerMapFields(const MaterialAssetData& material, json& document)
    {
        const MaterialAssetData defaults{};

        if(material.coatTintByBaseTexture != defaults.coatTintByBaseTexture)
        {
            document["coatTintByBaseTexture"] = material.coatTintByBaseTexture;
        }

        if(material.fuzzTintByBaseTexture != defaults.fuzzTintByBaseTexture)
        {
            document["fuzzTintByBaseTexture"] = material.fuzzTintByBaseTexture;
        }

        if(material.layersTexture.has_value())
        {
            document["textures"]["layers"] = *material.layersTexture;
        }

        if(material.specularTexture.has_value())
        {
            document["textures"]["specular"] = *material.specularTexture;
        }

        if(material.anisotropyTexture.has_value())
        {
            document["textures"]["anisotropy"] = *material.anisotropyTexture;
        }
    }

    // Vertex colors: a key is written only when it differs from its default, so every earlier material keeps its document.
    void ReadVertexColorFields(const json& document, MaterialAssetData& staged)
    {
        if(document.contains("vertexColorTint"))
        {
            staged.vertexColorTint = document.at("vertexColorTint").get<bool>();
        }

        for(size_t channel = 0; channel < VertexColorRouteKeys.size(); ++channel)
        {
            if(document.contains(VertexColorRouteKeys[channel]))
            {
                staged.vertexColorRoutes[channel] =
                    ParseVertexColorRoute(document.at(VertexColorRouteKeys[channel]).get<std::string>());
            }

            if(document.contains(VertexColorInvertKeys[channel]))
            {
                staged.vertexColorInverts[channel] = document.at(VertexColorInvertKeys[channel]).get<bool>();
            }
        }
    }

    void WriteVertexColorFields(const MaterialAssetData& material, json& document)
    {
        if(material.vertexColorTint)
        {
            document["vertexColorTint"] = true;
        }

        for(size_t channel = 0; channel < VertexColorRouteKeys.size(); ++channel)
        {
            if(material.vertexColorRoutes[channel] != MaterialVertexColorRoute::None)
            {
                document[VertexColorRouteKeys[channel]] = VertexColorRouteName(material.vertexColorRoutes[channel]);
            }

            if(material.vertexColorInverts[channel])
            {
                document[VertexColorInvertKeys[channel]] = true;
            }
        }
    }

    // Decals and surface accumulation (decal design DC3/DC7): each key exists only when the material sets its own value, so
    // every earlier material keeps its document and its automatic defaults.
    void ReadDecalFields(const json& document, MaterialAssetData& staged)
    {
        if(document.contains("decalGroups"))
        {
            const json& value = document.at("decalGroups");

            if(!value.is_number_unsigned() || value.get<std::uint64_t>() > 0xFFu)
            {
                throw std::runtime_error("decalGroups must be an integer from 0 to 255");
            }

            staged.decalGroups = static_cast<std::uint8_t>(value.get<std::uint64_t>());
        }

        if(document.contains("porosity"))
        {
            staged.porosity = document.at("porosity").get<float>();
        }

        if(document.contains("acceptsAccumulation"))
        {
            staged.acceptsAccumulation = document.at("acceptsAccumulation").get<bool>();
        }
    }

    void WriteDecalFields(const MaterialAssetData& material, json& document)
    {
        if(material.decalGroups)
        {
            document["decalGroups"] = *material.decalGroups;
        }

        if(material.porosity)
        {
            document["porosity"] = *material.porosity;
        }

        if(material.acceptsAccumulation)
        {
            document["acceptsAccumulation"] = *material.acceptsAccumulation;
        }
    }

    void WriteTransmissionAndEmissionFields(const MaterialAssetData& material, json& document)
    {
        const MaterialAssetData defaults{};

        if(material.transmissionWeight != defaults.transmissionWeight)
        {
            document["transmission_weight"] = material.transmissionWeight;
        }

        if(material.transmissionColor != defaults.transmissionColor)
        {
            document["transmission_color"] = material.transmissionColor;
        }

        if(material.transmissionDepth != defaults.transmissionDepth)
        {
            document["transmission_depth"] = material.transmissionDepth;
        }

        if(material.thinWalled != defaults.thinWalled)
        {
            document["geometry_thin_walled"] = material.thinWalled;
        }

        if(material.emissionLuminance != defaults.emissionLuminance)
        {
            document["emission_luminance"] = material.emissionLuminance;
        }

        if(material.emissionColor != defaults.emissionColor)
        {
            document["emission_color"] = material.emissionColor;
        }

        if(material.emissionInput.mode != defaults.emissionInput.mode)
        {
            document["emission_color_input"] = ColorSpace::InputModeName(material.emissionInput.mode);
        }

        if(material.emissionInput.wavelength != defaults.emissionInput.wavelength)
        {
            document["emission_color_wavelength"] = material.emissionInput.wavelength;
        }

        if(material.emissionInput.purity != defaults.emissionInput.purity)
        {
            document["emission_color_purity"] = material.emissionInput.purity;
        }

        if(material.shadowMode != defaults.shadowMode)
        {
            document["shadowMode"] = ShadowModeName(material.shadowMode);
        }

        if(material.renderOrder != defaults.renderOrder)
        {
            document["renderOrder"] = material.renderOrder;
        }

        if(material.passOrder != defaults.passOrder)
        {
            document["passOrder"] = PassOrderName(material.passOrder);
        }

        if(material.refractionModel != defaults.refractionModel)
        {
            document["refractionModel"] = RefractionModelName(material.refractionModel);
        }

        if(material.screenRefraction != defaults.screenRefraction)
        {
            document["screenRefraction"] = material.screenRefraction;
        }

        if(material.pathTracedTransmission != defaults.pathTracedTransmission)
        {
            document["pathTracedTransmission"] = material.pathTracedTransmission;
        }

        if(material.emissionTexture.has_value())
        {
            document["textures"]["emission"] = *material.emissionTexture;
        }
    }

    // Schema 1: one of three material models (see the file comment for the migration).
    void ReadSchemaOne(const json& document, MaterialAssetData& staged)
    {
        const std::string model = document.at("model").get<std::string>();
        staged.baseColor = ReadFloat3(document, "baseColor");
        staged.roughness = ReadFiniteFloat(document, "roughness");
        const float metallic = ReadFiniteFloat(document, "metallic");
        const float ior = ReadFiniteFloat(document, "ior");
        const std::array<float, 3> conductorN = ReadFloat3(document, "conductorN");
        const std::array<float, 3> conductorK = ReadFloat3(document, "conductorK");

        if(model == "metallicRoughness")
        {
            staged.metallic = metallic;
            staged.ior = 1.5f;
        }
        else if(model == "dielectric")
        {
            staged.metallic = 0.0f;
            staged.ior = ior;
        }
        else if(model == "conductor")
        {
            for(size_t channel = 0; channel < 3; ++channel)
            {
                ValidateNonnegativeFloat(conductorN[channel], "conductorN");
                ValidateNonnegativeFloat(conductorK[channel], "conductorK");
            }

            const OpenPBRMaterialParameters::MetalColors colors =
                OpenPBRMaterialParameters::MetalColorsFromComplexIor(conductorN, conductorK);
            staged.metallic = 1.0f;
            staged.ior = 1.5f;
            staged.baseColor = colors.baseColor;
            staged.specularColor = colors.edgeTint;
        }
        else
        {
            throw std::runtime_error("Invalid material model");
        }

        ReadSharedFields(document, staged);

        // A coat over parallax relief follows the base normal by default (the smooth normal would read as a flat sheet
        // of glass over it; POM report decision 4).
        staged.coatFollowsBaseNormal = staged.surfaceDetailMode != SurfaceDetailMode::NormalOnly;
    }

    void ReadSchemaTwo(const json& document, MaterialAssetData& staged)
    {
        staged.baseColor = ReadFloat3(document, "base_color");
        staged.baseWeight = ReadFiniteFloat(document, "base_weight");
        staged.metallic = ReadFiniteFloat(document, "base_metalness");
        staged.diffuseRoughness = ReadFiniteFloat(document, "base_diffuse_roughness");

        staged.roughness = ReadFiniteFloat(document, "specular_roughness");
        staged.ior = ReadFiniteFloat(document, "specular_ior");
        staged.specularWeight = ReadFiniteFloat(document, "specular_weight");
        staged.specularColor = ReadFloat3(document, "specular_color");
        staged.anisotropy = ReadFiniteFloat(document, "specular_roughness_anisotropy");
        staged.anisotropyRotationDegrees = ReadFiniteFloat(document, "specularAnisotropyRotationDegrees");

        staged.coatWeight = ReadFiniteFloat(document, "coat_weight");
        staged.coatColor = ReadFloat3(document, "coat_color");
        staged.coatRoughness = ReadFiniteFloat(document, "coat_roughness");
        staged.coatIor = ReadFiniteFloat(document, "coat_ior");
        staged.coatDarkening = ReadFiniteFloat(document, "coat_darkening");
        staged.coatFollowsBaseNormal = ParseCoatNormal(document.at("coatNormal").get<std::string>());

        staged.fuzzWeight = ReadFiniteFloat(document, "fuzz_weight");
        staged.fuzzColor = ReadFloat3(document, "fuzz_color");
        staged.fuzzRoughness = ReadFiniteFloat(document, "fuzz_roughness");

        staged.thinFilmWeight = ReadFiniteFloat(document, "thin_film_weight");
        staged.thinFilmThickness = ReadFiniteFloat(document, "thin_film_thickness");
        staged.thinFilmIor = ReadFiniteFloat(document, "thin_film_ior");

        staged.aoDiffuse = ReadFiniteFloat(document, "pathTracedAODiffuse");
        staged.aoSpecularWeight = ReadFiniteFloat(document, "pathTracedAOSpecularWeight");

        // Added after schema 2 shipped: a material saved before it keeps the default (on).
        if(document.contains("parallaxSilhouette"))
        {
            staged.parallaxSilhouette = document.at("parallaxSilhouette").get<bool>();
        }

        // Engine extension, added after schema 2 shipped: absent means the default (raised side).
        if(document.contains("wallTexture"))
        {
            staged.wallTexture = ParseWallTexture(document.at("wallTexture").get<std::string>());
        }

        // Engine extension, added after schema 2 shipped: absent means the identity.
        if(document.contains("uvTiling"))
        {
            staged.legacyUvTiling = ReadFloat2(document, "uvTiling");
        }

        if(document.contains("uvOffset"))
        {
            staged.legacyUvOffset = ReadFloat2(document, "uvOffset");
        }

        // Close-range displacement (2026-12-10): absent means the defaults. Out-of-range values clamp.
        if(document.contains("displacementGeometry"))
        {
            using Geometry = MaterialDisplacementGeometry;
            const json& section = document.at("displacementGeometry");
            Geometry& geometry = staged.displacementGeometry;
            const auto readScale = [&](const char* key, float& value, float minimum, float maximum)
            {
                if(section.contains(key))
                {
                    value = std::clamp(ReadFiniteFloat(section, key), minimum, maximum);
                }
            };
            const auto readBool = [&](const char* key, bool& value)
            {
                if(section.contains(key))
                {
                    value = section.at(key).get<bool>();
                }
            };

            readScale("detail", geometry.detail, Geometry::MinimumScale, Geometry::MaximumScale);
            readScale("geometryRange", geometry.geometryRange, Geometry::MinimumScale, Geometry::MaximumScale);
            readScale("rayDetail", geometry.rayDetail, Geometry::MinimumScale, Geometry::MaximumScale);
            readScale("morphSmoothness", geometry.morphSmoothness, Geometry::MinimumMorphSmoothness,
                Geometry::MaximumMorphSmoothness);
            readBool("forceParallax", geometry.forceParallax);
            readBool("seamFade", geometry.seamFade);
            readBool("openEdgeFade", geometry.openEdgeFade);
        }

        ReadSharedFields(document, staged);
        ReadOpacityFields(document, staged);
        ReadTransmissionAndEmissionFields(document, staged);
        ReadSubsurfaceFields(document, staged);
        ReadLayerMapFields(document, staged);
        ReadVertexColorFields(document, staged);
        ReadDecalFields(document, staged);
    }
}

std::span<const std::string_view> MaterialAssetSerializer::SchemaOneDocumentKeys()
{
    return SchemaOneDocumentKeyList;
}

std::span<const std::string_view> MaterialAssetSerializer::SchemaOneTextureKeys()
{
    return SchemaOneTextureKeyList;
}

nlohmann::json MaterialAssetSerializer::Serialize(
    const MaterialAssetData& material)
{
    ValidateMaterial(material);

    json document = {
        { "schemaVersion", CurrentSchemaVersion },
        { "base_color", material.baseColor },
        { "base_weight", material.baseWeight },
        { "base_metalness", material.metallic },
        { "base_diffuse_roughness", material.diffuseRoughness },
        { "specular_roughness", material.roughness },
        { "specular_ior", material.ior },
        { "specular_weight", material.specularWeight },
        { "specular_color", material.specularColor },
        { "specular_roughness_anisotropy", material.anisotropy },
        { "specularAnisotropyRotationDegrees", material.anisotropyRotationDegrees },
        { "coat_weight", material.coatWeight },
        { "coat_color", material.coatColor },
        { "coat_roughness", material.coatRoughness },
        { "coat_ior", material.coatIor },
        { "coat_darkening", material.coatDarkening },
        { "coatNormal", CoatNormalName(material.coatFollowsBaseNormal) },
        { "fuzz_weight", material.fuzzWeight },
        { "fuzz_color", material.fuzzColor },
        { "fuzz_roughness", material.fuzzRoughness },
        { "thin_film_weight", material.thinFilmWeight },
        { "thin_film_thickness", material.thinFilmThickness },
        { "thin_film_ior", material.thinFilmIor },
        { "pathTracedAODiffuse", material.aoDiffuse },
        { "pathTracedAOSpecularWeight", material.aoSpecularWeight },
        { "surfaceDetailMode", DetailModeName(material.surfaceDetailMode) },
        { "heightScale", material.heightScale },
        { "heightBias", material.heightBias },
        { "parallaxSilhouette", material.parallaxSilhouette },
        { "preferARM", material.preferARM },
        { "textures", {
            { "baseColor", material.baseColorTexture },
            { "normal", material.normalTexture },
            { "roughness", material.roughnessTexture },
            { "metallic", material.metallicTexture },
            { "arm", material.armTexture },
            { "ao", material.aoTexture },
            { "height", material.heightTexture }
        }}
    };

    // The texture coordinate transform only when it is not the identity, so untiled materials save as before.
    const MaterialAssetData defaults{};

    // The wall texture only when it is not the default, so existing materials save as before.
    if(material.wallTexture != defaults.wallTexture)
    {
        document["wallTexture"] = WallTextureName(material.wallTexture);
    }

    if(material.legacyUvTiling != defaults.legacyUvTiling)
    {
        document["uvTiling"] = material.legacyUvTiling;
    }

    if(material.legacyUvOffset != defaults.legacyUvOffset)
    {
        document["uvOffset"] = material.legacyUvOffset;
    }

    if(material.displacementGeometry != defaults.displacementGeometry)
    {
        const MaterialDisplacementGeometry& geometry = material.displacementGeometry;
        document["displacementGeometry"] = {
            { "detail", geometry.detail },
            { "geometryRange", geometry.geometryRange },
            { "rayDetail", geometry.rayDetail },
            { "morphSmoothness", geometry.morphSmoothness },
            { "forceParallax", geometry.forceParallax },
            { "seamFade", geometry.seamFade },
            { "openEdgeFade", geometry.openEdgeFade } };
    }

    WriteOpacityFields(material, document);
    WriteTransmissionAndEmissionFields(material, document);
    WriteSubsurfaceFields(material, document);
    WriteLayerMapFields(material, document);
    WriteVertexColorFields(material, document);
    WriteDecalFields(material, document);
    return document;
}

bool MaterialAssetSerializer::Deserialize(
    const nlohmann::json& document,
    MaterialAssetData& material,
    std::string* errorMessage)
{
    try
    {
        if(!document.is_object()){
            throw std::runtime_error("Material document must be an object");
        }

        if(!document.contains("schemaVersion") || !document.at("schemaVersion").is_number_integer())
        {
            throw std::runtime_error("Unsupported material schema version");
        }

        const int schemaVersion = document.at("schemaVersion").get<int>();
        MaterialAssetData staged{};

        if(schemaVersion == 1)
        {
            ReadSchemaOne(document, staged);
        }
        else if(schemaVersion == CurrentSchemaVersion)
        {
            ReadSchemaTwo(document, staged);
        }
        else
        {
            throw std::runtime_error("Unsupported material schema version");
        }

        ValidateMaterial(staged);

        material = std::move(staged);

        if(errorMessage)
            errorMessage->clear();

        return true;
    }
    catch (const std::exception& exception)
    {
        if(errorMessage){
            *errorMessage = exception.what();
        }

        return false;
    }
}

bool MaterialAssetSerializer::SaveToFile(
    const MaterialAssetData& material,
    const std::filesystem::path& path,
    std::string* errorMessage)
{
    namespace fs = std::filesystem;

    fs::path temporaryPath;

    try
    {
        if(path.empty() ||
           !path.has_filename() ||
           path.extension() != L".material")
        {
            throw std::runtime_error("Material file must have a .material extension.");
        }

        // Validate and serialize before touching the filesystem.
        const std::string serialized = Serialize(material).dump(4) + '\n';

        const fs::path directory = path.has_parent_path() ? path.parent_path() : fs::path(".");

        wchar_t temporaryName[MAX_PATH + 1]{};

        if(GetTempFileNameW(directory.c_str(), L"MAT", 0, temporaryName) == 0)
        {
            throw std::runtime_error("Failed to create temporary material file. Windows error " + std::to_string(GetLastError()));
        }

        temporaryPath = temporaryName;

        {
            std::ofstream file(temporaryPath, std::ios::binary | std::ios::trunc);

            if(!file)
            {
                throw std::runtime_error("Failed to open temporary material file.");
            }

            file.write(serialized.data(), static_cast<std::streamsize>(serialized.size()));

            file.flush();

            if(!file)
            {
                throw std::runtime_error("Failed to write temporary material file.");
            }

            file.close();

            if(!file)
            {
                throw std::runtime_error("Failed to close temporary material file.");
            }
        }

        if(!MoveFileExW(temporaryPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        {
            throw std::runtime_error("Failed to publish material file. Windows error " + std::to_string(GetLastError()));
        }

        temporaryPath.clear();

        if(errorMessage)
        {
            errorMessage->clear();
        }

        return true;
    }
    catch (const std::exception& exception)
    {
        if(!temporaryPath.empty())
        {
            std::error_code cleanupError;
            fs::remove(temporaryPath, cleanupError);
        }

        if(errorMessage)
        {
            *errorMessage = exception.what();
        }

        return false;
    }
}


bool MaterialAssetSerializer::LoadFromFile(
    const std::filesystem::path& path,
    MaterialAssetData& material,
    std::string* errorMessage)
{
    try
    {
        if(path.empty() ||
           !path.has_filename() ||
           path.extension() != L".material")
        {
            throw std::runtime_error("Material file must have a .material extension.");
        }

        std::ifstream file(path, std::ios::binary);

        if(!file)
        {
            throw std::runtime_error("Failed to open material file.");
        }

        const nlohmann::json document = nlohmann::json::parse(file);

        // Deserialize stages changes and commits only
        // after the entire document passes validation.
        return Deserialize(document, material, errorMessage);
    }
    catch (const std::exception& exception)
    {
        if(errorMessage)
        {
            *errorMessage = exception.what();
        }

        return false;
    }
}

namespace
{
    // C9: parsed material files waiting for their admission (MaterialAssetSerializer::Preload).
    struct PreloadedMaterial
    {
        std::filesystem::file_time_type modified{};
        std::uintmax_t size = 0;
        MaterialAssetData data;
        std::chrono::steady_clock::time_point loadedAt{};
    };

    // Entries never taken (a level unloaded before its commit) go after this long, and the cache never holds more than this.
    constexpr auto kPreloadLifetime = std::chrono::seconds(60);
    constexpr std::size_t kPreloadCapacity = 4096;

    std::mutex& PreloadMutex()
    {
        static std::mutex mutex;
        return mutex;
    }

    std::unordered_map<std::wstring, PreloadedMaterial>& PreloadedMaterials()
    {
        static std::unordered_map<std::wstring, PreloadedMaterial> materials;
        return materials;
    }
}

bool MaterialAssetSerializer::PreloadEnabled()
{
    static const bool enabled = []
    {
        const char* value = std::getenv("ENGINE_LEVEL_MATERIAL_PRELOAD");
        return !value || value[0] != '0';
    }();
    return enabled;
}

void MaterialAssetSerializer::Preload(const std::filesystem::path& path)
{
    if(!PreloadEnabled())
    {
        return;
    }

    std::error_code error;
    const auto modified = std::filesystem::last_write_time(path, error);
    const auto size = error ? 0 : std::filesystem::file_size(path, error);

    if(error)
    {
        return;
    }

    PreloadedMaterial entry{modified, size, {}, std::chrono::steady_clock::now()};

    // A file that fails to load is left to the admission, which reports the error itself.
    if(!LoadFromFile(path, entry.data, nullptr))
    {
        return;
    }

    // The bytes read belong to this write time and size only if neither changed while reading.
    if(std::filesystem::last_write_time(path, error) != modified || error || std::filesystem::file_size(path, error) != size || error)
    {
        return;
    }

    const std::lock_guard lock(PreloadMutex());
    auto& materials = PreloadedMaterials();

    if(materials.size() >= kPreloadCapacity)
    {
        std::erase_if(materials, [now = entry.loadedAt](const auto& item) { return now - item.second.loadedAt > kPreloadLifetime; });

        if(materials.size() >= kPreloadCapacity)
        {
            materials.clear();
        }
    }

    materials.insert_or_assign(path.native(), std::move(entry));
}

bool MaterialAssetSerializer::TakePreloaded(const std::filesystem::path& path, std::filesystem::file_time_type modified,
    std::uintmax_t size, MaterialAssetData& material)
{
    if(!PreloadEnabled())
    {
        return false;
    }

    const std::lock_guard lock(PreloadMutex());
    auto& materials = PreloadedMaterials();
    const auto found = materials.find(path.native());

    if(found == materials.end())
    {
        return false;
    }

    const bool matches = found->second.modified == modified && found->second.size == size &&
        std::chrono::steady_clock::now() - found->second.loadedAt <= kPreloadLifetime;

    if(matches)
    {
        material = std::move(found->second.data);
    }

    materials.erase(found);
    return matches;
}
