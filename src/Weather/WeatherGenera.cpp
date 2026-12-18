#include "Weather/WeatherGenera.h"

#include <nlohmann/json.hpp>

#include <cmath>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

namespace Weather
{
    bool LoadGeneraThresholds(const std::filesystem::path& path, GeneraThresholds& thresholds, std::string* error)
    {
        try
        {
            std::ifstream stream(path, std::ios::binary);

            if(!stream)
            {
                throw std::runtime_error("cannot read " + path.generic_string());
            }

            std::ostringstream text;
            text << stream.rdbuf();
            const nlohmann::json document = nlohmann::json::parse(text.str());

            if(!document.is_object() || document.value("format", std::string()) != "EngineCloudGenera" || document.value("version", 0) != 1)
            {
                throw std::runtime_error("the file must be format EngineCloudGenera, version 1");
            }

            GeneraThresholds result;
            const std::vector<std::pair<const char*, double*>> fields = {
                {"lowTopPressure", &result.lowTopPressure},
                {"midTopPressure", &result.midTopPressure},
                {"cumulusMaxDepth", &result.cumulusMaxDepth},
                {"congestusMaxDepth", &result.congestusMaxDepth},
                {"cumulonimbusTopTemperature", &result.cumulonimbusTopTemperature},
                {"cumulonimbusMinPrecipitation", &result.cumulonimbusMinPrecipitation},
                {"stratusMinCover", &result.stratusMinCover},
                {"stratusMaxDepth", &result.stratusMaxDepth},
                {"stratusMaxBase", &result.stratusMaxBase},
                {"nimbostratusMinDepth", &result.nimbostratusMinDepth},
                {"nimbostratusMinPrecipitation", &result.nimbostratusMinPrecipitation},
                {"altostratusMinCover", &result.altostratusMinCover},
                {"altostratusMinDepth", &result.altostratusMinDepth},
                {"altocumulusInstability", &result.altocumulusInstability},
                {"cirrusMaxCover", &result.cirrusMaxCover},
                {"cirrostratusMinCover", &result.cirrostratusMinCover},
                {"cirrocumulusMaxDepth", &result.cirrocumulusMaxDepth},
                {"cirrocumulusInstability", &result.cirrocumulusInstability},
            };

            for(const auto& [key, value] : document.items())
            {
                if(key != "format" && key != "version" && key != "comment" && key != "thresholds")
                {
                    throw std::runtime_error("unknown field '" + key + "'");
                }
            }

            if(document.contains("thresholds"))
            {
                const nlohmann::json& block = document.at("thresholds");

                if(!block.is_object())
                {
                    throw std::runtime_error("'thresholds' must be an object");
                }

                for(const auto& [key, value] : block.items())
                {
                    double* target = nullptr;

                    for(const auto& field : fields)
                    {
                        if(key == field.first)
                        {
                            target = field.second;
                        }
                    }

                    if(target == nullptr)
                    {
                        throw std::runtime_error("unknown threshold '" + key + "'");
                    }

                    if(!value.is_number() || !std::isfinite(value.get<double>()) || value.get<double>() < 0.0)
                    {
                        throw std::runtime_error("threshold '" + key + "' must be a finite number of at least 0");
                    }

                    *target = value.get<double>();
                }
            }

            if(result.midTopPressure >= result.lowTopPressure || result.cumulusMaxDepth > result.congestusMaxDepth ||
                result.cirrusMaxCover > result.cirrostratusMinCover)
            {
                throw std::runtime_error("the thresholds are out of order");
            }

            thresholds = result;
            return true;
        }
        catch(const std::exception& exception)
        {
            if(error != nullptr)
            {
                *error = std::string("Cloud genera: ") + exception.what() + ".";
            }

            return false;
        }
    }

    CloudGenus ClassifyConvective(const GeneraThresholds& thresholds, double depth, double topTemperature, double precipitationMmPerHour)
    {
        const bool coldTop = topTemperature < thresholds.cumulonimbusTopTemperature &&
            precipitationMmPerHour >= thresholds.cumulonimbusMinPrecipitation;

        if(coldTop || depth > thresholds.congestusMaxDepth)
        {
            return CloudGenus::Cumulonimbus;
        }

        return depth > thresholds.cumulusMaxDepth ? CloudGenus::CumulusCongestus : CloudGenus::Cumulus;
    }

    CloudGenus ClassifyLow(const GeneraThresholds& thresholds, double cover, double depth, double baseAboveGround,
        double precipitationMmPerHour)
    {
        if(depth >= thresholds.nimbostratusMinDepth && precipitationMmPerHour >= thresholds.nimbostratusMinPrecipitation)
        {
            return CloudGenus::Nimbostratus;
        }

        if(cover >= thresholds.stratusMinCover && depth <= thresholds.stratusMaxDepth && baseAboveGround <= thresholds.stratusMaxBase)
        {
            return CloudGenus::Stratus;
        }

        return CloudGenus::Stratocumulus;
    }

    CloudGenus ClassifyMid(const GeneraThresholds& thresholds, double cover, double depth, double instability,
        double precipitationMmPerHour, double baseAboveGround)
    {
        // A deep, raining mid deck with a low base is the nimbostratus' upper part.
        if(depth >= thresholds.nimbostratusMinDepth && precipitationMmPerHour >= thresholds.nimbostratusMinPrecipitation &&
            baseAboveGround < thresholds.nimbostratusMinDepth)
        {
            return CloudGenus::Nimbostratus;
        }

        if(cover >= thresholds.altostratusMinCover && depth >= thresholds.altostratusMinDepth &&
            instability < thresholds.altocumulusInstability)
        {
            return CloudGenus::Altostratus;
        }

        return CloudGenus::Altocumulus;
    }

    CloudGenus ClassifyHigh(const GeneraThresholds& thresholds, double cover, double depth, double instability)
    {
        if(depth <= thresholds.cirrocumulusMaxDepth && instability >= thresholds.cirrocumulusInstability)
        {
            return CloudGenus::Cirrocumulus;
        }

        if(cover >= thresholds.cirrostratusMinCover)
        {
            return CloudGenus::Cirrostratus;
        }

        return CloudGenus::Cirrus;
    }

    CloudType CloudTypeForGenus(CloudGenus genus)
    {
        switch(genus)
        {
        // Ten types T5 (2026-12-16): every genus is its own type (congestus is a cumulus species), no longer folded.
        case CloudGenus::Cumulus:
        case CloudGenus::CumulusCongestus:
            return CloudType::Cumulus;
        case CloudGenus::Cumulonimbus:
            return CloudType::Cumulonimbus;
        case CloudGenus::Stratus:
            return CloudType::Stratus;
        case CloudGenus::Nimbostratus:
            return CloudType::Nimbostratus;
        case CloudGenus::Stratocumulus:
            return CloudType::Stratocumulus;
        case CloudGenus::Altocumulus:
            return CloudType::Altocumulus;
        case CloudGenus::Altostratus:
            return CloudType::Altostratus;
        case CloudGenus::Cirrus:
            return CloudType::Cirrus;
        case CloudGenus::Cirrocumulus:
            return CloudType::Cirrocumulus;
        case CloudGenus::Cirrostratus:
            return CloudType::Cirrostratus;
        case CloudGenus::None:
        default:
            return CloudType::Automatic;
        }
    }
}
