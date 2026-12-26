#include "Scene/Matter/MatterComponents.h"

#include "assets/AssetID.h"

#include <nlohmann/json.hpp>

#include <cmath>
#include <cstring>

namespace
{
    bool Fail(std::string* error, const char* message)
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

    bool FiniteVector(const Vector3& value)
    {
        return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
    }

    constexpr std::uint32_t ModuleTypeCount = 4;
}

const char* MatterEdgeName(MatterEdge edge) noexcept
{
    switch(edge)
    {
    case MatterEdge::Kill: return "Kill";
    case MatterEdge::Collide: return "Collide";
    case MatterEdge::Fold: return "Fold";
    case MatterEdge::Wrap: return "Wrap";
    default: return "Kill";
    }
}

const char* MatterTierName(MatterTier tier) noexcept
{
    switch(tier)
    {
    case MatterTier::Auto: return "Auto";
    case MatterTier::Full: return "Full";
    case MatterTier::Reduced: return "Reduced";
    case MatterTier::Minimal: return "Minimal";
    default: return "Auto";
    }
}

const char* MatterEmitterShapeName(MatterEmitterShape shape) noexcept
{
    switch(shape)
    {
    case MatterEmitterShape::Point: return "Point";
    case MatterEmitterShape::Box: return "Box";
    case MatterEmitterShape::Sphere: return "Sphere";
    default: return "Point";
    }
}

const char* MatterModuleTypeName(MatterModuleType type) noexcept
{
    switch(type)
    {
    case MatterModuleType::ColorOverLife: return "colorOverLife";
    case MatterModuleType::Spin: return "spin";
    case MatterModuleType::SizeJitter: return "sizeJitter";
    case MatterModuleType::SubEmitter: return "subEmitter";
    default: return "colorOverLife";
    }
}

bool ValidateMatterVolume(const MatterVolumeComponent& volume, std::string* error)
{
    if(static_cast<std::uint32_t>(volume.edge) > static_cast<std::uint32_t>(MatterEdge::Wrap))
    {
        return Fail(error, "A Matter Volume's edge must be Kill, Collide, Fold or Wrap.");
    }

    if(static_cast<std::uint32_t>(volume.tier) > static_cast<std::uint32_t>(MatterTier::Minimal))
    {
        return Fail(error, "A Matter Volume's tier must be Auto, Full, Reduced or Minimal.");
    }

    if(volume.capacity < MatterVolumeComponent::MinimumCapacity || volume.capacity > MatterVolumeComponent::MaximumCapacity)
    {
        return Fail(error, "A Matter Volume's cap must be between 64 and 1,048,576 particles.");
    }

    if(!InRange(volume.importanceBias, -MatterVolumeComponent::MaximumImportanceBias, MatterVolumeComponent::MaximumImportanceBias))
    {
        return Fail(error, "A Matter Volume's importance bias must be between -8 and 8.");
    }

    if(!InRange(volume.unfoldThreshold, 0.0f, MatterVolumeComponent::MaximumUnfoldThreshold))
    {
        return Fail(error, "A Matter Volume's unfold threshold must be between 0 and 100.");
    }

    if(static_cast<std::uint32_t>(volume.weatherPrecipitation) > static_cast<std::uint32_t>(MatterPrecipitation::Snow))
    {
        return Fail(error, "A Matter Volume's precipitation must be Field, Rain or Snow.");
    }

    if(!InRange(volume.weatherRate, 0.0f, MatterVolumeComponent::MaximumWeatherRate))
    {
        return Fail(error, "A Matter Volume's precipitation rate must be between 0 and 200 mm/h.");
    }

    if(volume.mistDepositSubstance.size() > 512)
    {
        return Fail(error, "A Matter Volume's mist deposit substance reference is too long.");
    }

    return true;
}

bool ValidateMatterSurface(const MatterSurfaceComponent& surface, std::string* error)
{
    if(!InRange(surface.temperature, MatterSurfaceComponent::MinimumTemperature, MatterSurfaceComponent::MaximumTemperature))
    {
        return Fail(error, "A Matter Surface's temperature must be between -100 and 1000 degrees C.");
    }

    return true;
}

bool ValidateMatterEmitter(const MatterEmitterComponent& emitter, std::string* error)
{
    if(!emitter.substance.empty() && !AssetID::ParseReference(emitter.substance))
    {
        return Fail(error, "A Matter Emitter's substance must be an asset:<uuid> reference.");
    }

    if(static_cast<std::uint32_t>(emitter.shape) > static_cast<std::uint32_t>(MatterEmitterShape::Sphere))
    {
        return Fail(error, "A Matter Emitter's shape must be Point, Box or Sphere.");
    }

    if(!FiniteVector(emitter.halfExtents) || !InRange(emitter.halfExtents.x, 0.0f, MatterEmitterComponent::MaximumExtent) ||
        !InRange(emitter.halfExtents.y, 0.0f, MatterEmitterComponent::MaximumExtent) ||
        !InRange(emitter.halfExtents.z, 0.0f, MatterEmitterComponent::MaximumExtent) ||
        !InRange(emitter.radius, 0.0f, MatterEmitterComponent::MaximumExtent))
    {
        return Fail(error, "A Matter Emitter's box and radius must be between 0 and 256 m.");
    }

    if(!InRange(emitter.rate, 0.0f, MatterEmitterComponent::MaximumRate) || emitter.burstCount > MatterEmitterComponent::MaximumBurst ||
        !InRange(emitter.burstInterval, 0.0f, 3600.0f))
    {
        return Fail(error, "A Matter Emitter's rate (0-100,000/s), burst (0-65,536) or interval (0-3,600 s) is out of range.");
    }

    if(emitter.capacity < 1 || emitter.capacity > MatterVolumeComponent::MaximumCapacity ||
        !InRange(emitter.rateCap, 0.0f, MatterEmitterComponent::MaximumRate))
    {
        return Fail(error, "A Matter Emitter's cap must be 1-1,048,576 particles and its spawn rate cap 0-100,000/s.");
    }

    if(!FiniteVector(emitter.direction) || !InRange(emitter.speedMinimum, 0.0f, MatterEmitterComponent::MaximumSpeed) ||
        !InRange(emitter.speedMaximum, emitter.speedMinimum, MatterEmitterComponent::MaximumSpeed) ||
        !InRange(emitter.spreadDegrees, 0.0f, 180.0f))
    {
        return Fail(error, "A Matter Emitter's velocity (speed 0-200 m/s, minimum below maximum, spread 0-180 degrees) is invalid.");
    }

    if(!InRange(emitter.temperatureMinimum, MatterEmitterComponent::MinimumTemperature, MatterEmitterComponent::MaximumTemperature) ||
        !InRange(emitter.temperatureMaximum, emitter.temperatureMinimum, MatterEmitterComponent::MaximumTemperature))
    {
        return Fail(error, "A Matter Emitter's temperature must be 1-6,000 K with the minimum below the maximum.");
    }

    if(!InRange(emitter.radiusMinimum, MatterEmitterComponent::MinimumRadius, MatterEmitterComponent::MaximumRadius) ||
        !InRange(emitter.radiusMaximum, emitter.radiusMinimum, MatterEmitterComponent::MaximumRadius))
    {
        return Fail(error, "A Matter Emitter's particle radius must be 1 µm to 5 cm with the minimum below the maximum.");
    }

    if(!InRange(emitter.aerosolMassRate, 0.0f, MatterEmitterComponent::MaximumAerosolMassRate))
    {
        return Fail(error, "A Matter Emitter's aerosol mass rate must be 0-1,000 g/s.");
    }

    if(!InRange(emitter.aerosolDensityLimit, 0.0f, MatterEmitterComponent::MaximumAerosolDensityLimit))
    {
        return Fail(error, "A Matter Emitter's cloud density limit must be 0-100.");
    }

    if(!InRange(emitter.airHeating, 0.0f, MatterEmitterComponent::MaximumAirHeating))
    {
        return Fail(error, "A Matter Emitter's air heating must be 0-1,000 K.");
    }

    if(!InRange(emitter.foldDistance, 0.0f, MatterEmitterComponent::MaximumDistance) ||
        !InRange(emitter.fadeDistance, 0.0f, MatterEmitterComponent::MaximumDistance))
    {
        return Fail(error, "A Matter Emitter's fold and fade distances must be 0-10,000 m.");
    }

    if(!InRange(emitter.parcelFoldSpeed, 0.0f, MatterEmitterComponent::MaximumParcelFoldSpeed))
    {
        return Fail(error, "A Matter Emitter's parcel fold speed must be 0-100 m/s.");
    }

    if(emitter.modules.size() > MatterEmitterComponent::MaximumModules)
    {
        return Fail(error, "A Matter Emitter has at most 16 modules.");
    }

    for(const MatterEmitterModule& module : emitter.modules)
    {
        if(static_cast<std::uint32_t>(module.type) >= ModuleTypeCount)
        {
            return Fail(error, "A Matter Emitter module has an unknown type.");
        }

        for(const float parameter : module.parameters)
        {
            if(!std::isfinite(parameter))
            {
                return Fail(error, "A Matter Emitter module parameter is not finite.");
            }
        }

        if(module.reference.size() > 256)
        {
            return Fail(error, "A Matter Emitter module reference is too long.");
        }
    }

    return true;
}

std::string MatterModulesToJson(const std::vector<MatterEmitterModule>& modules)
{
    nlohmann::json list = nlohmann::json::array();

    for(const MatterEmitterModule& module : modules)
    {
        nlohmann::json entry;
        entry["type"] = MatterModuleTypeName(module.type);
        entry["enabled"] = module.enabled;
        entry["parameters"] = {module.parameters[0], module.parameters[1], module.parameters[2], module.parameters[3]};

        if(!module.reference.empty())
        {
            entry["reference"] = module.reference;
        }

        list.push_back(std::move(entry));
    }

    return list.dump();
}

bool MatterModulesFromJson(std::string_view json, std::vector<MatterEmitterModule>& modules, std::string& error)
{
    const nlohmann::json list = nlohmann::json::parse(json, nullptr, false);

    if(list.is_discarded() || !list.is_array())
    {
        error = "the module stack must be an array";
        return false;
    }

    std::vector<MatterEmitterModule> staged;

    try
    {
        for(const nlohmann::json& entry : list)
        {
            MatterEmitterModule module;
            const std::string type = entry.at("type").get<std::string>();
            bool known = false;

            for(std::uint32_t value = 0; value < ModuleTypeCount; ++value)
            {
                if(type == MatterModuleTypeName(static_cast<MatterModuleType>(value)))
                {
                    module.type = static_cast<MatterModuleType>(value);
                    known = true;
                }
            }

            if(!known)
            {
                error = "unknown module type '" + type + "'";
                return false;
            }

            module.enabled = entry.value("enabled", true);
            const nlohmann::json& parameters = entry.at("parameters");

            if(!parameters.is_array() || parameters.size() != 4)
            {
                error = "a module has four parameters";
                return false;
            }

            for(std::size_t index = 0; index < 4; ++index)
            {
                module.parameters[index] = parameters[index].get<float>();
            }

            module.reference = entry.value("reference", std::string());
            staged.push_back(std::move(module));
        }
    }
    catch(const std::exception& exception)
    {
        error = exception.what();
        return false;
    }

    modules = std::move(staged);
    return true;
}

// Bytes: u32 count, then per module u32 type, u32 enabled, 4 x f32, u32 reference length, the reference's bytes (no padding).
std::vector<std::byte> MatterModulesToBytes(const std::vector<MatterEmitterModule>& modules)
{
    std::vector<std::byte> bytes;
    const auto append = [&](const void* data, std::size_t size)
    {
        const auto* first = static_cast<const std::byte*>(data);
        bytes.insert(bytes.end(), first, first + size);
    };
    const auto appendU32 = [&](std::uint32_t value) { append(&value, 4); };

    appendU32(static_cast<std::uint32_t>(modules.size()));

    for(const MatterEmitterModule& module : modules)
    {
        appendU32(static_cast<std::uint32_t>(module.type));
        appendU32(module.enabled ? 1u : 0u);
        append(module.parameters, sizeof(module.parameters));
        appendU32(static_cast<std::uint32_t>(module.reference.size()));
        append(module.reference.data(), module.reference.size());
    }

    return bytes;
}

bool MatterModulesFromBytes(std::span<const std::byte> bytes, std::vector<MatterEmitterModule>& modules, std::string& error)
{
    std::size_t position = 0;
    const auto take = [&](void* data, std::size_t size)
    {
        if(position + size > bytes.size())
        {
            return false;
        }

        std::memcpy(data, bytes.data() + position, size);
        position += size;
        return true;
    };

    std::uint32_t count = 0;

    if(bytes.empty())
    {
        modules.clear();
        return true;
    }

    if(!take(&count, 4) || count > MatterEmitterComponent::MaximumModules)
    {
        error = "the module stack is cut short or too long";
        return false;
    }

    std::vector<MatterEmitterModule> staged(count);

    for(MatterEmitterModule& module : staged)
    {
        std::uint32_t type = 0;
        std::uint32_t enabled = 0;
        std::uint32_t length = 0;

        if(!take(&type, 4) || !take(&enabled, 4) || !take(module.parameters, sizeof(module.parameters)) || !take(&length, 4) ||
            type >= ModuleTypeCount || length > 256 || position + length > bytes.size())
        {
            error = "a module is cut short or invalid";
            return false;
        }

        module.type = static_cast<MatterModuleType>(type);
        module.enabled = enabled != 0u;
        module.reference.assign(reinterpret_cast<const char*>(bytes.data() + position), length);
        position += length;
    }

    // The side column pads each value to a multiple of four bytes with zeros.
    while(position < bytes.size())
    {
        if(bytes[position++] != std::byte{0})
        {
            error = "the module stack has trailing data";
            return false;
        }
    }

    modules = std::move(staged);
    return true;
}
