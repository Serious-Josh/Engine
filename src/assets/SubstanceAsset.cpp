#include "assets/SubstanceAsset.h"

#include "assets/AssetID.h"
#include "assets/AssetRecord.h"
#include "assets/AssetRegistrySerializer.h"
#include "assets/ProjectAssetRegistry.h"
#include "Project/ProjectPaths.h"

#include <cmath>
#include <fstream>
#include <utility>

namespace Substances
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
        float SubstanceData::* member;
        float minimum;
        float maximum;
    };

    // Every physical scalar with its key and range (SI units: kg, m, s, K, J).
    const std::array<FloatField, 21> FloatFields{{
        {"density", &SubstanceData::density, MinimumDensity, MaximumDensity},
        {"dragFactor", &SubstanceData::dragFactor, 0.0f, 100.0f},
        {"specificHeat", &SubstanceData::specificHeat, 1.0f, 1.0e5f},
        {"latentHeatFusion", &SubstanceData::latentHeatFusion, 0.0f, 1.0e8f},
        {"latentHeatVaporization", &SubstanceData::latentHeatVaporization, 0.0f, 1.0e8f},
        {"meltingPoint", &SubstanceData::meltingPoint, 0.0f, 6000.0f},
        {"boilingPoint", &SubstanceData::boilingPoint, 0.0f, 6000.0f},
        {"emissivity", &SubstanceData::emissivity, 0.0f, 1.0f},
        {"ignitionTemperature", &SubstanceData::ignitionTemperature, 0.0f, 6000.0f},
        {"burnRate", &SubstanceData::burnRate, 0.0f, 100.0f},
        {"absorption", &SubstanceData::absorption, 0.0f, 1.0f},
        {"refractiveIndex", &SubstanceData::refractiveIndex, 0.0f, 4.0f},
        {"restitution", &SubstanceData::restitution, 0.0f, 1.0f},
        {"friction", &SubstanceData::friction, 0.0f, 1.0f},
        {"depositPerKg", &SubstanceData::depositPerKg, 0.0f, 1.0e6f},
        {"markSize", &SubstanceData::markSize, MinimumMarkSize, MaximumMarkSize},
        {"markLifetime", &SubstanceData::markLifetime, 0.0f, MaximumLifetime},
        {"foldDensityPerKg", &SubstanceData::foldDensityPerKg, 0.0f, 1.0e6f},
        {"importanceWeight", &SubstanceData::importanceWeight, 0.0f, 100.0f},
        {"liftThreshold", &SubstanceData::liftThreshold, 0.0f, 100.0f},
        {"lifetime", &SubstanceData::lifetime, 0.01f, MaximumLifetime}}};

    struct ReferenceField
    {
        const char* key;
        std::string SubstanceData::* member;
    };

    const std::array<ReferenceField, 4> ReferenceFields{{
        {"frozenSubstance", &SubstanceData::frozenSubstance},
        {"meltedSubstance", &SubstanceData::meltedSubstance},
        {"productSubstance", &SubstanceData::productSubstance},
        {"impactDecal", &SubstanceData::impactDecal}}};

    constexpr std::array<std::uint32_t, 9> FeatureBits = {SubstanceFeature::PhaseChange, SubstanceFeature::Thermal,
        SubstanceFeature::Combustion, SubstanceFeature::Surface, SubstanceFeature::Lift, SubstanceFeature::Light,
        SubstanceFeature::Sound, SubstanceFeature::Coupling, SubstanceFeature::Liquid};

    template<typename Enum, std::size_t Count>
    std::optional<Enum> ParseName(std::string_view text, const char* (*name)(Enum))
    {
        for(std::size_t value = 0; value < Count; ++value)
        {
            if(text == name(static_cast<Enum>(value)))
            {
                return static_cast<Enum>(value);
            }
        }

        return std::nullopt;
    }

    template<typename Enum, std::size_t Count>
    void ReadEnum(const json& document, const char* key, const char* (*name)(Enum), Enum& value)
    {
        if(!document.contains(key))
        {
            return;
        }

        const std::optional<Enum> parsed = ParseName<Enum, Count>(document.at(key).get<std::string>(), name);

        if(!parsed)
        {
            throw std::runtime_error(std::string("unknown ") + key);
        }

        value = *parsed;
    }

    std::array<float, 3> ReadColor(const json& value, const char* key)
    {
        if(!value.is_array() || value.size() != 3)
        {
            throw std::runtime_error(std::string(key) + " must be an array of three numbers");
        }

        return {value[0].get<float>(), value[1].get<float>(), value[2].get<float>()};
    }

    bool ValidColor(const std::array<float, 3>& color)
    {
        for(const float channel : color)
        {
            // Linear numbers in a wider gamut may be slightly negative in no primaries we accept; albedo stays 0-1.
            if(!InRange(channel, 0.0f, 1.0f))
            {
                return false;
            }
        }

        return true;
    }

    // Albedo and fold colors: linear sRGB, Display P3 or Rec.2020 numbers (no Kelvin or Wavelength: they are not light colors).
    bool ValidInput(const ColorInput& input)
    {
        return ColorSpace::ValidColorInput(input) && (input.mode == ColorInputMode::Srgb || input.mode == ColorInputMode::DisplayP3 ||
            input.mode == ColorInputMode::Rec2020);
    }

    void WriteInput(json& document, const char* key, const ColorInput& input)
    {
        document[std::string(key) + "Input"] = ColorSpace::InputModeName(input.mode);

        if(input.purity != 0.0f)
        {
            document[std::string(key) + "Purity"] = input.purity;
        }
    }

    void ReadInput(const json& document, const char* key, ColorInput& input)
    {
        const std::string modeKey = std::string(key) + "Input";
        const std::string purityKey = std::string(key) + "Purity";

        if(document.contains(modeKey))
        {
            const json& mode = document.at(modeKey);

            if(!mode.is_string() || !ColorSpace::ParseInputMode(mode.get<std::string>(), input.mode))
            {
                throw std::runtime_error("unknown " + modeKey);
            }
        }

        if(document.contains(purityKey))
        {
            input.purity = document.at(purityKey).get<float>();
        }
    }

    SubstanceData Make(std::uint32_t features, float density, SubstanceShape shape, std::array<float, 3> albedo, SubstanceResponse response,
        float restitution, float friction, float lifetime)
    {
        SubstanceData data;
        data.features = features;
        data.density = density;
        data.shape = shape;
        data.albedo = albedo;
        data.response = response;
        data.restitution = restitution;
        data.friction = friction;
        data.lifetime = lifetime;
        return data;
    }
}

const char* FeatureName(std::uint32_t bit)
{
    switch(bit)
    {
    case SubstanceFeature::PhaseChange: return "phaseChange";
    case SubstanceFeature::Thermal: return "thermal";
    case SubstanceFeature::Combustion: return "combustion";
    case SubstanceFeature::Surface: return "surface";
    case SubstanceFeature::Lift: return "lift";
    case SubstanceFeature::Light: return "light";
    case SubstanceFeature::Sound: return "sound";
    case SubstanceFeature::Coupling: return "coupling";
    case SubstanceFeature::Liquid: return "liquid";
    default: return "";
    }
}

const char* ShapeName(SubstanceShape shape)
{
    switch(shape)
    {
    case SubstanceShape::Sphere: return "sphere";
    case SubstanceShape::Flake: return "flake";
    case SubstanceShape::Fiber: return "fiber";
    case SubstanceShape::Plate: return "plate";
    default: return "";
    }
}

const char* ResponseName(SubstanceResponse response)
{
    switch(response)
    {
    case SubstanceResponse::Bounce: return "bounce";
    case SubstanceResponse::Slide: return "slide";
    case SubstanceResponse::Stick: return "stick";
    default: return "";
    }
}

const char* DepositChannelName(SubstanceDepositChannel channel)
{
    switch(channel)
    {
    case SubstanceDepositChannel::None: return "none";
    case SubstanceDepositChannel::Grime: return "grime";
    case SubstanceDepositChannel::Soot: return "soot";
    case SubstanceDepositChannel::Dust: return "dust";
    case SubstanceDepositChannel::Wet: return "wet";
    case SubstanceDepositChannel::Snow: return "snow";
    case SubstanceDepositChannel::Ice: return "ice";
    default: return "";
    }
}

const char* BlendName(SubstanceBlend blend)
{
    switch(blend)
    {
    case SubstanceBlend::Blend: return "blend";
    case SubstanceBlend::Additive: return "additive";
    default: return "";
    }
}

const char* SpriteShapeName(SubstanceSpriteShape shape)
{
    switch(shape)
    {
    case SubstanceSpriteShape::SoftDisc: return "softDisc";
    case SubstanceSpriteShape::HardDisc: return "hardDisc";
    case SubstanceSpriteShape::Flake: return "flake";
    default: return "";
    }
}

const char* StreakName(SubstanceStreak streak)
{
    switch(streak)
    {
    case SubstanceStreak::None: return "none";
    case SubstanceStreak::Velocity: return "velocity";
    default: return "";
    }
}

std::optional<SubstanceData> Preset(std::string_view name)
{
    using namespace SubstanceFeature;
    SubstanceData data;

    if(name == "Water")
    {
        // Drizzle, rain, spray, condensate: wets what it lands on; freezes to Ice and evaporates (MP1).
        data = Make(PhaseChange | Thermal | Surface | Coupling, 1000.0f, SubstanceShape::Sphere, {0.85f, 0.88f, 0.92f},
            SubstanceResponse::Stick, 0.1f, 0.2f, 10.0f);
        data.specificHeat = 4186.0f;
        data.latentHeatFusion = 334000.0f;
        data.latentHeatVaporization = 2.26e6f;
        data.meltingPoint = 273.15f;
        data.boilingPoint = 373.15f;
        data.emissivity = 0.96f;
        data.absorption = 0.02f;
        data.refractiveIndex = 1.333f;
        data.depositChannel = SubstanceDepositChannel::Wet;
        data.depositPerKg = 1.0f;
        data.foldDensityPerKg = 1000.0f;
        data.importanceWeight = 1.0f;
        data.liftThreshold = 100.0f;
        data.appearance.colorVariance = 0.03f;
        data.appearance.streak = SubstanceStreak::Velocity;
        data.appearance.drawScale = 4.0f;
    }
    else if(name == "Ice")
    {
        // Snowflake, graupel, frost needle: settles as snow, melts to Water (MP1).
        data = Make(PhaseChange | Thermal | Surface | Lift, 917.0f, SubstanceShape::Flake, {0.93f, 0.95f, 0.98f}, SubstanceResponse::Stick,
            0.05f, 0.6f, 30.0f);
        data.specificHeat = 2100.0f;
        data.latentHeatFusion = 334000.0f;
        data.latentHeatVaporization = 2.83e6f;
        data.meltingPoint = 273.15f;
        data.boilingPoint = 373.15f;
        data.emissivity = 0.97f;
        data.dragFactor = 3.0f;
        data.depositChannel = SubstanceDepositChannel::Snow;
        data.depositPerKg = 1.0f;
        data.liftThreshold = 3.0f;
        data.appearance.spriteShape = SubstanceSpriteShape::Flake;
        data.appearance.colorVariance = 0.02f;
        data.appearance.drawScale = 2.0f;
    }
    else if(name == "Soot")
    {
        // Fractal carbon aggregate: very dark, light in the air, blackens what it settles on.
        data = Make(Surface | Lift | Coupling, 1500.0f, SubstanceShape::Flake, {0.03f, 0.03f, 0.03f}, SubstanceResponse::Stick, 0.0f,
            0.8f, 20.0f);
        data.specificHeat = 710.0f;
        data.emissivity = 0.95f;
        data.absorption = 0.95f;
        data.dragFactor = 2.0f;
        data.depositChannel = SubstanceDepositChannel::Soot;
        data.depositPerKg = 4.0f;
        data.foldDensityPerKg = 2000.0f;
        data.foldMistColor = {0.05f, 0.05f, 0.05f};
        data.liftThreshold = 1.0f;
        data.importanceWeight = 0.5f;
        data.appearance.drawScale = 8.0f;
    }
    else if(name == "Ember")
    {
        // Wood char: burns while hot and turns into Ash (MP1), glows (MP2), may light its surroundings (MP5).
        data = Make(Thermal | Combustion | Surface | Light, 300.0f, SubstanceShape::Sphere, {0.05f, 0.04f, 0.03f},
            SubstanceResponse::Bounce, 0.3f, 0.5f, 8.0f);
        data.specificHeat = 1000.0f;
        data.emissivity = 0.9f;
        data.ignitionTemperature = 600.0f;
        data.burnRate = 0.02f;
        data.canLight = true;
        data.importanceWeight = 2.0f;
        data.appearance.blend = SubstanceBlend::Additive;
        data.appearance.colorVariance = 0.15f;
        data.appearance.drawScale = 2.0f;
    }
    else if(name == "Spark")
    {
        // Burning metal fleck: oxidizes while white-hot and burns out (MP1), bright (MP2), rings on impact (MP5).
        data = Make(Thermal | Combustion | Surface | Light | Sound, 7800.0f, SubstanceShape::Sphere, {0.3f, 0.3f, 0.3f}, SubstanceResponse::Bounce,
            0.5f, 0.3f, 1.5f);
        data.specificHeat = 450.0f;
        data.emissivity = 0.7f;
        // A 0.2 mm fleck spawned near 1700 K burns at 1900-2300 K and goes out after about 1.2 s.
        data.ignitionTemperature = 1100.0f;
        data.burnRate = 0.3f;
        data.canLight = true;
        data.importanceWeight = 2.0f;
        data.appearance.blend = SubstanceBlend::Additive;
        data.appearance.spriteShape = SubstanceSpriteShape::HardDisc;
        data.appearance.streak = SubstanceStreak::Velocity;
        data.appearance.drawScale = 3.0f;
    }
    else if(name == "Dust")
    {
        // Mineral dust: hangs in the air, settles as dust, lifts again in a draught.
        data = Make(Surface | Lift | Coupling, 2600.0f, SubstanceShape::Sphere, {0.55f, 0.5f, 0.44f}, SubstanceResponse::Stick, 0.0f,
            0.9f, 30.0f);
        data.specificHeat = 800.0f;
        data.depositChannel = SubstanceDepositChannel::Dust;
        data.depositPerKg = 2.0f;
        data.foldDensityPerKg = 1000.0f;
        data.foldMistColor = {0.6f, 0.55f, 0.5f};
        data.liftThreshold = 1.5f;
        data.importanceWeight = 0.5f;
        data.appearance.colorVariance = 0.2f;
        data.appearance.drawScale = 8.0f;
    }
    else if(name == "Ash")
    {
        // Grey flakes left by burning: light, slow, settles as dust.
        data = Make(Surface | Lift | Coupling, 700.0f, SubstanceShape::Flake, {0.45f, 0.44f, 0.42f}, SubstanceResponse::Stick, 0.0f,
            0.8f, 30.0f);
        data.specificHeat = 800.0f;
        data.dragFactor = 2.5f;
        data.depositChannel = SubstanceDepositChannel::Dust;
        data.depositPerKg = 2.0f;
        data.liftThreshold = 1.0f;
        data.importanceWeight = 0.7f;
        data.appearance.spriteShape = SubstanceSpriteShape::Flake;
        data.appearance.colorVariance = 0.25f;
        data.appearance.drawScale = 1.5f;
    }
    else if(name == "Grit")
    {
        // Sand and stone chips: heavy, bounces and rattles (MP5).
        data = Make(Surface | Sound, 2650.0f, SubstanceShape::Sphere, {0.35f, 0.32f, 0.28f}, SubstanceResponse::Bounce, 0.4f, 0.6f,
            10.0f);
        data.specificHeat = 830.0f;
        data.importanceWeight = 1.0f;
        data.liftThreshold = 8.0f;
        data.appearance.spriteShape = SubstanceSpriteShape::HardDisc;
        data.appearance.colorVariance = 0.3f;
        data.appearance.drawScale = 1.5f;
    }
    else
    {
        return std::nullopt;
    }

    return data;
}

bool Validate(const SubstanceData& substance, std::string* error)
{
    if((substance.features & ~SubstanceFeature::All) != 0u)
    {
        return Fail(error, "Substance has an unknown feature bit.");
    }

    for(const FloatField& field : FloatFields)
    {
        if(field.member && !InRange(substance.*field.member, field.minimum, field.maximum))
        {
            return Fail(error, std::string("Substance ") + field.key + " is out of range.");
        }
    }

    if(static_cast<std::uint8_t>(substance.shape) > static_cast<std::uint8_t>(SubstanceShape::Plate) ||
        static_cast<std::uint8_t>(substance.response) > static_cast<std::uint8_t>(SubstanceResponse::Stick) ||
        static_cast<std::uint8_t>(substance.depositChannel) > static_cast<std::uint8_t>(SubstanceDepositChannel::Ice) ||
        static_cast<std::uint8_t>(substance.appearance.blend) > static_cast<std::uint8_t>(SubstanceBlend::Additive) ||
        static_cast<std::uint8_t>(substance.appearance.spriteShape) > static_cast<std::uint8_t>(SubstanceSpriteShape::Flake) ||
        static_cast<std::uint8_t>(substance.appearance.streak) > static_cast<std::uint8_t>(SubstanceStreak::Velocity))
    {
        return Fail(error, "Substance has an unknown enumeration value.");
    }

    if(!InRange(substance.aerosolRadius, 0.0f, SubstanceData::MaximumAerosolRadius))
    {
        return Fail(error, "Substance aerosol radius must be within 0-0.5 mm.");
    }

    if(!ValidColor(substance.albedo) || !ValidColor(substance.foldMistColor))
    {
        return Fail(error, "Substance colors must be finite and within [0, 1].");
    }

    if(!ValidInput(substance.albedoInput) || !ValidInput(substance.foldMistInput))
    {
        return Fail(error, "Substance color inputs must be srgb, displayP3 or rec2020 with purity 0-1.");
    }

    for(const ReferenceField& field : ReferenceFields)
    {
        const std::string& reference = substance.*field.member;

        if(!reference.empty() && !AssetID::ParseReference(reference))
        {
            return Fail(error, std::string("Substance ") + field.key + " is not an asset:<uuid> reference.");
        }
    }

    const SubstanceAppearance& appearance = substance.appearance;

    if(!appearance.spriteTexture.empty() && !AssetID::ParseReference(appearance.spriteTexture))
    {
        return Fail(error, "Substance sprite texture is not an asset:<uuid> reference.");
    }

    if(appearance.atlasColumns < 1u || appearance.atlasRows < 1u || appearance.atlasColumns * appearance.atlasRows > MaximumAtlasFrames)
    {
        return Fail(error, "Substance sprite atlas must have 1-64 frames.");
    }

    if(!InRange(appearance.colorVariance, 0.0f, 1.0f) || !InRange(appearance.drawScale, 0.1f, 100.0f) ||
        !InRange(appearance.readability, 0.0f, 1.0f) || !InRange(appearance.backgroundContrast, 0.0f, 1.0f) ||
        !InRange(appearance.glowGain, 0.0f, SubstanceAppearance::MaximumGlowGain))
    {
        return Fail(error, "Substance appearance values are out of range.");
    }

    if(substance.impactSound.size() > 512)
    {
        return Fail(error, "Substance impact sound event is too long.");
    }

    return true;
}

json Serialize(const SubstanceData& substance)
{
    json document;
    document["schemaVersion"] = SchemaVersion;

    json features = json::array();

    for(const std::uint32_t bit : FeatureBits)
    {
        if((substance.features & bit) != 0u)
        {
            features.push_back(FeatureName(bit));
        }
    }

    document["features"] = std::move(features);
    document["shape"] = ShapeName(substance.shape);
    document["response"] = ResponseName(substance.response);
    document["depositChannel"] = DepositChannelName(substance.depositChannel);

    for(const FloatField& field : FloatFields)
    {
        if(field.member)
        {
            document[field.key] = substance.*field.member;
        }
    }

    for(const ReferenceField& field : ReferenceFields)
    {
        document[field.key] = substance.*field.member;
    }

    document["albedo"] = substance.albedo;
    WriteInput(document, "albedo", substance.albedoInput);
    document["foldMistColor"] = substance.foldMistColor;
    WriteInput(document, "foldMistColor", substance.foldMistInput);

    // MP3a: written only when not the default, so older files stay unchanged.
    if(substance.aerosolRadius != SubstanceData::DefaultAerosolRadius)
    {
        document["aerosolRadius"] = substance.aerosolRadius;
    }

    document["impactSound"] = substance.impactSound;
    document["canLight"] = substance.canLight;

    const SubstanceAppearance& appearance = substance.appearance;
    json look;
    look["spriteTexture"] = appearance.spriteTexture;
    look["atlasColumns"] = appearance.atlasColumns;
    look["atlasRows"] = appearance.atlasRows;
    look["spriteShape"] = SpriteShapeName(appearance.spriteShape);
    look["colorVariance"] = appearance.colorVariance;
    look["streak"] = StreakName(appearance.streak);
    look["blend"] = BlendName(appearance.blend);
    look["drawScale"] = appearance.drawScale;

    // MP2: written only when on (older substance files stay byte-identical).
    if(appearance.lens)
    {
        look["lens"] = true;
    }

    // MD20: written only when raised.
    if(appearance.readability != 0.0f)
    {
        look["readability"] = appearance.readability;
    }

    // MP6 feedback 2: written only when raised.
    if(appearance.backgroundContrast != 0.0f)
    {
        look["backgroundContrast"] = appearance.backgroundContrast;
    }

    // MP6 feedback 3: written only when changed.
    if(appearance.glowGain != 1.0f)
    {
        look["glowGain"] = appearance.glowGain;
    }

    document["appearance"] = std::move(look);
    return document;
}

bool Deserialize(const json& document, SubstanceData& substance, std::string* error)
{
    try
    {
        if(!document.is_object() || !document.contains("schemaVersion") || document.at("schemaVersion").get<int>() != SchemaVersion)
        {
            return Fail(error, "Unsupported substance schema.");
        }

        SubstanceData staged;

        if(document.contains("features"))
        {
            const json& features = document.at("features");

            if(!features.is_array())
            {
                return Fail(error, "Substance features must be an array of names.");
            }

            for(const json& feature : features)
            {
                const std::string name = feature.get<std::string>();
                bool known = false;

                for(const std::uint32_t bit : FeatureBits)
                {
                    if(name == FeatureName(bit))
                    {
                        staged.features |= bit;
                        known = true;
                    }
                }

                if(!known)
                {
                    return Fail(error, "Unknown substance feature '" + name + "'.");
                }
            }
        }

        ReadEnum<SubstanceShape, 4>(document, "shape", ShapeName, staged.shape);
        ReadEnum<SubstanceResponse, 3>(document, "response", ResponseName, staged.response);
        ReadEnum<SubstanceDepositChannel, 7>(document, "depositChannel", DepositChannelName, staged.depositChannel);

        for(const FloatField& field : FloatFields)
        {
            if(field.member && document.contains(field.key))
            {
                staged.*field.member = document.at(field.key).get<float>();
            }
        }

        for(const ReferenceField& field : ReferenceFields)
        {
            if(document.contains(field.key))
            {
                staged.*field.member = document.at(field.key).get<std::string>();
            }
        }

        if(document.contains("albedo"))
        {
            staged.albedo = ReadColor(document.at("albedo"), "albedo");
        }

        ReadInput(document, "albedo", staged.albedoInput);

        if(document.contains("foldMistColor"))
        {
            staged.foldMistColor = ReadColor(document.at("foldMistColor"), "foldMistColor");
        }

        ReadInput(document, "foldMistColor", staged.foldMistInput);

        if(document.contains("aerosolRadius"))
        {
            staged.aerosolRadius = document.at("aerosolRadius").get<float>();
        }
        else if(document.contains("aerosolDiameter"))
        {
            // MP3a files stored the diameter.
            staged.aerosolRadius = 0.5f * document.at("aerosolDiameter").get<float>();
        }

        if(document.contains("impactSound"))
        {
            staged.impactSound = document.at("impactSound").get<std::string>();
        }

        if(document.contains("canLight"))
        {
            staged.canLight = document.at("canLight").get<bool>();
        }

        if(document.contains("appearance"))
        {
            const json& look = document.at("appearance");
            SubstanceAppearance& appearance = staged.appearance;

            if(!look.is_object())
            {
                return Fail(error, "Substance appearance must be an object.");
            }

            if(look.contains("spriteTexture"))
            {
                appearance.spriteTexture = look.at("spriteTexture").get<std::string>();
            }

            if(look.contains("atlasColumns"))
            {
                appearance.atlasColumns = look.at("atlasColumns").get<std::uint32_t>();
            }

            if(look.contains("atlasRows"))
            {
                appearance.atlasRows = look.at("atlasRows").get<std::uint32_t>();
            }

            ReadEnum<SubstanceSpriteShape, 3>(look, "spriteShape", SpriteShapeName, appearance.spriteShape);

            if(look.contains("colorVariance"))
            {
                appearance.colorVariance = look.at("colorVariance").get<float>();
            }

            ReadEnum<SubstanceStreak, 2>(look, "streak", StreakName, appearance.streak);
            ReadEnum<SubstanceBlend, 2>(look, "blend", BlendName, appearance.blend);

            if(look.contains("drawScale"))
            {
                appearance.drawScale = look.at("drawScale").get<float>();
            }

            if(look.contains("lens"))
            {
                appearance.lens = look.at("lens").get<bool>();
            }

            if(look.contains("readability"))
            {
                appearance.readability = look.at("readability").get<float>();
            }

            if(look.contains("backgroundContrast"))
            {
                appearance.backgroundContrast = look.at("backgroundContrast").get<float>();
            }

            if(look.contains("glowGain"))
            {
                appearance.glowGain = look.at("glowGain").get<float>();
            }
        }

        if(!Validate(staged, error))
        {
            return false;
        }

        substance = std::move(staged);
        return true;
    }
    catch(const std::exception& exception)
    {
        return Fail(error, std::string("Invalid substance: ") + exception.what());
    }
}

bool SaveToFile(const SubstanceData& substance, const std::filesystem::path& path, std::string* error)
{
    if(!Validate(substance, error))
    {
        return false;
    }

    // Written beside the file, then renamed over it, so a failed write cannot damage an existing substance.
    std::filesystem::path temporary = path;
    temporary += L".saving";

    {
        std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
        file << Serialize(substance).dump(4) << '\n';
        file.flush();

        if(!file.good())
        {
            return Fail(error, "Cannot write substance file.");
        }
    }

    std::error_code filesystemError;
    std::filesystem::rename(temporary, path, filesystemError);

    if(filesystemError)
    {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        return Fail(error, "Cannot replace substance file: " + filesystemError.message());
    }

    return true;
}

bool LoadFromFile(const std::filesystem::path& path, SubstanceData& substance, std::string* error)
{
    std::ifstream file(path, std::ios::binary);

    if(!file)
    {
        return Fail(error, "Cannot read substance file.");
    }

    const json document = json::parse(file, nullptr, false);

    if(document.is_discarded())
    {
        return Fail(error, "Substance file is not valid JSON.");
    }

    return Deserialize(document, substance, error);
}

std::vector<std::byte> EncodePackaged(const SubstanceData& substance)
{
    const std::string text = Serialize(substance).dump();
    const auto* first = reinterpret_cast<const std::byte*>(text.data());
    return std::vector<std::byte>(first, first + text.size());
}

bool DecodePackaged(std::span<const std::byte> bytes, SubstanceData& substance, std::string* error)
{
    if(bytes.size() > PackagedLimit)
    {
        return Fail(error, "Packaged substance is too large.");
    }

    const char* first = reinterpret_cast<const char*>(bytes.data());
    const json document = json::parse(first, first + bytes.size(), nullptr, false);

    if(document.is_discarded())
    {
        return Fail(error, "Packaged substance is not valid JSON.");
    }

    return Deserialize(document, substance, error);
}

std::vector<std::string> ReferencedAssets(const SubstanceData& substance)
{
    std::vector<std::string> references;

    for(const ReferenceField& field : ReferenceFields)
    {
        if(!(substance.*field.member).empty())
        {
            references.push_back(substance.*field.member);
        }
    }

    if(!substance.appearance.spriteTexture.empty())
    {
        references.push_back(substance.appearance.spriteTexture);
    }

    return references;
}

std::optional<std::string> CreateAsset(const ProjectPaths& paths, ProjectAssetRegistry& registry, const std::filesystem::path& relativePath,
    const SubstanceData& substance, std::string* error)
{
    if(!Validate(substance, error))
    {
        return std::nullopt;
    }

    const auto id = AssetID::Generate();

    if(!id)
    {
        Fail(error, "Cannot generate an asset ID.");
        return std::nullopt;
    }

    const AssetRecord record{*id, AssetType::Substance, relativePath};
    ProjectAssetRegistry staged = registry;

    if(!ValidateAssetRecord(record) || !staged.Register(record))
    {
        Fail(error, "Invalid or already registered substance path.");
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

    if(!SaveToFile(substance, destination, error))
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
