#pragma once

// Atmosphere and weather S-20 (A1, DESIGN.md §5.2, AT9): the cloud genus of each slot from the column's physical state. The thresholds
// are data (assets/Weather/CloudGenera.json); the defaults below are the design's table.

#include "Weather/WeatherField.h"

#include <filesystem>
#include <string>

namespace Weather
{
    struct GeneraThresholds
    {
        // Slot bands by pressure (ISCCP): low below 680 hPa's height, mid to 440 hPa, high above.
        double lowTopPressure = 68000.0;
        double midTopPressure = 44000.0;
        // S1: cumulus up to this depth (m), congestus to the next; cumulonimbus when the top is colder than this (K) and it rains at
        // least this much (mm/h), or deeper than the congestus limit.
        double cumulusMaxDepth = 2500.0;
        double congestusMaxDepth = 6000.0;
        double cumulonimbusTopTemperature = 253.15;
        double cumulonimbusMinPrecipitation = 0.5;
        // S2: stratus when the cover is at least this, the depth at most this (m) and the base at most this above the ground (m);
        // stratocumulus otherwise; nimbostratus when at least this deep (m) and raining at least this much (mm/h).
        double stratusMinCover = 0.9;
        double stratusMaxDepth = 500.0;
        double stratusMaxBase = 500.0;
        double nimbostratusMinDepth = 2000.0;
        double nimbostratusMinPrecipitation = 0.5;
        // S3: altostratus when the cover is at least this and the layer at least this deep (m); altocumulus otherwise (or unstable).
        double altostratusMinCover = 0.9;
        double altostratusMinDepth = 800.0;
        double altocumulusInstability = 0.5;
        // S4: cirrus below this cover, cirrostratus above the next, cirrocumulus when thin (m) and unstable.
        double cirrusMaxCover = 0.5;
        double cirrostratusMinCover = 0.7;
        double cirrocumulusMaxDepth = 500.0;
        double cirrocumulusInstability = 0.5;
    };

    // Reads assets/Weather/CloudGenera.json ({"format": "EngineCloudGenera", "version": 1, "thresholds": {...}}): every field
    // optional, unknown fields and invalid values refused. False with `error` (the thresholds keep their defaults).
    bool LoadGeneraThresholds(const std::filesystem::path& path, GeneraThresholds& thresholds, std::string* error = nullptr);

    CloudGenus ClassifyConvective(const GeneraThresholds& thresholds, double depth, double topTemperature, double precipitationMmPerHour);
    CloudGenus ClassifyLow(const GeneraThresholds& thresholds, double cover, double depth, double baseAboveGround,
        double precipitationMmPerHour);
    CloudGenus ClassifyMid(const GeneraThresholds& thresholds, double cover, double depth, double instability,
        double precipitationMmPerHour, double baseAboveGround);
    CloudGenus ClassifyHigh(const GeneraThresholds& thresholds, double cover, double depth, double instability);

    // The renderer type a genus draws as (the CloudType closest to it).
    CloudType CloudTypeForGenus(CloudGenus genus);
}
