#include "Engine/Engine.h"

#include "Core/Log.h"
#include "Scene/Matter/MatterComponents.h"
#include "Scene/Matter/MatterSubstanceRows.h"
#include "assets/SubstanceAsset.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

// Matter MP6 (build/matter design §11, MD11): the weather volume. One a World: a camera-attached Wrap volume (MatterReference::
// WeatherVolumeSize around the camera) that spawns the frame's rain or snow at its roof, at the rate falling at the camera. An authored
// volume with Weather on is it (its precipitation pinned or the Weather Field's); without one, Engine adds it while the Weather Field
// precipitates at the camera. The renderer places it, spawns it (MatterSystem: Marshall-Palmer drops at Gunn-Kinzer speeds, snow by
// rate and temperature) and shelters it (a sky-visibility grid: covered columns do not spawn).
//
// Its rows are appended to the frame's library here, from the Water and Ice presets: rain (it shatters into the splash row when it
// lands hard, wets where it rests, is heard), the splash, and snow (a light flake that sticks and settles into the snow channel).

namespace
{
    // The automatic weather volume's key (no scene object has it: MatterObjectKey hashes object ids).
    constexpr std::uint64_t AutomaticWeatherKey = 0x3EA74E5A7EA7B01Dull;
    // Rain colder than this is snow when the Weather Field gives both; snow never lands warmer than WarmestSnow (K).
    constexpr float WarmestSnow = 274.15f;
    constexpr float ColdestRain = 274.65f;
    // The weather rows' visibility floors (MD20's per-substance boost; the Water and Ice presets have none).
    constexpr float RainReadability = 0.35f;
    constexpr float SnowReadability = 0.6f;

    // Test hook (verification runs only; read once): ENGINE_MATTER_TEST_WEATHER=rain:8 or snow:3 (mm/h) precipitates as if the Weather
    // Field did, at the camera.
    struct TestWeather
    {
        MatterReference::Precipitation kind = MatterReference::Precipitation::None;
        float rate = 0.0f;
    };

    TestWeather ReadTestWeather()
    {
        TestWeather test;
        const char* value = std::getenv("ENGINE_MATTER_TEST_WEATHER");
        char kind[16] = {};
        float rate = 0.0f;

        if(value && std::sscanf(value, "%15[a-z]:%f", kind, &rate) == 2 && rate > 0.0f)
        {
            test.kind = std::strcmp(kind, "snow") == 0 ? MatterReference::Precipitation::Snow :
                std::strcmp(kind, "rain") == 0 ? MatterReference::Precipitation::Rain : MatterReference::Precipitation::None;
            test.rate = (std::min)(rate, MatterVolumeComponent::MaximumWeatherRate);
        }

        return test;
    }

    // A preset made a weather row: constant temperature (no thermal exchange or phase change), no push on AIR (a drop stands for many
    // real ones), the Weather flag.
    MatterSubstanceGpu WeatherRow(SubstanceData data, bool weather)
    {
        data.features &= ~(SubstanceFeature::PhaseChange | SubstanceFeature::Thermal | SubstanceFeature::Coupling |
            SubstanceFeature::Combustion | SubstanceFeature::Lift);
        MatterSubstanceGpu row = MatterSubstanceRow(data);

        if(weather)
        {
            row.features |= MatterGpu::SubstanceFlags::Weather;
        }

        return row;
    }
}

void Engine::ApplyMatterWeather(bool inScene, MatterFrameInput& frame, std::size_t sceneRows)
{
    static const TestWeather test = ReadTestWeather();
    frame.weatherKind = 0;
    frame.weatherMmPerHour = 0.0f;
    frame.weatherRainRow = UINT32_MAX;
    frame.weatherSnowRow = UINT32_MAX;
    const Vector3 camera = m_airRequest.cameraPosition;
    const float ambient = frame.ambientTemperature;
    MatterVolumeInput* authored = nullptr;

    for(MatterVolumeInput& volume : frame.volumes)
    {
        if(volume.weather)
        {
            authored = &volume;
            break;
        }
    }

    // What falls: a pinned volume's own, else the test hook's, else the Weather Field's at the camera (snow and rain both: the more).
    MatterReference::Precipitation kind = MatterReference::Precipitation::None;
    float rate = 0.0f;
    float temperature = ambient;

    if(authored && authored->weatherPrecipitation != static_cast<std::uint32_t>(MatterPrecipitation::Field))
    {
        kind = authored->weatherPrecipitation == static_cast<std::uint32_t>(MatterPrecipitation::Snow) ?
            MatterReference::Precipitation::Snow : MatterReference::Precipitation::Rain;
        rate = authored->weatherRate;
    }
    else if(test.kind != MatterReference::Precipitation::None)
    {
        kind = test.kind;
        rate = test.rate;
    }
    else if(m_weather.Active())
    {
        const Weather::GroundSample ground = m_weather.DrawnAt(camera.x, camera.z).ground;
        temperature = ground.temperatureK;

        if(ground.snowMmPerHour > ground.rainMmPerHour)
        {
            kind = MatterReference::Precipitation::Snow;
            rate = ground.snowMmPerHour;
        }
        else
        {
            kind = MatterReference::Precipitation::Rain;
            rate = ground.rainMmPerHour;
        }
    }

    // Below a drizzle's trace nothing is spawned (and no automatic volume made).
    if(kind == MatterReference::Precipitation::None || !(rate >= 0.01f))
    {
        return;
    }

    temperature = kind == MatterReference::Precipitation::Snow ? (std::min)(temperature, WarmestSnow) :
        (std::max)(temperature, ColdestRain);

    if(!authored)
    {
        if(!inScene || frame.volumes.size() >= MatterGpu::MaximumVolumes)
        {
            return;
        }

        MatterVolumeInput volume;
        volume.key = AutomaticWeatherKey;
        volume.world = Matrix4::Translation(camera) * Matrix4::Scale(Vector3{MatterReference::WeatherVolumeSize[0],
            MatterReference::WeatherVolumeSize[1], MatterReference::WeatherVolumeSize[2]});
        volume.edge = MatterGpu::EdgeWrap;
        volume.capacity = MatterVolumeComponent::DefaultWeatherCapacity;
        volume.tier = static_cast<std::uint32_t>(MatterTier::Full);
        volume.airCoupling = true;
        volume.weather = true;
        frame.volumes.push_back(volume);
    }

    // The rows (EngineSubstanceRows: a library reaching them makes no weather).
    if(sceneRows > EngineSubstanceRows::First)
    {
        return;
    }

    if(kind == MatterReference::Precipitation::Rain)
    {
        std::optional<SubstanceData> water = Substances::Preset("Water");

        if(!water)
        {
            return;
        }

        SubstanceData splash = *water;
        splash.lifetime = 2.0f;
        splash.productSubstance.clear();
        SubstanceData drop = *water;
        drop.lifetime = 30.0f;
        drop.features |= SubstanceFeature::Sound;
        // A sub-pixel drop keeps some opacity (MD20): rain reads as streaks, not as nothing.
        drop.appearance.readability = (std::max)(drop.appearance.readability, RainReadability);
        MatterSubstanceGpu rain = WeatherRow(drop, true);
        rain.productRow = EngineSubstanceRows::WeatherSplash;
        EngineSubstanceRows::Place(frame.substances, EngineSubstanceRows::WeatherSplash, WeatherRow(splash, false), sceneRows);
        EngineSubstanceRows::Place(frame.substances, EngineSubstanceRows::Rain, rain, sceneRows);
        frame.weatherRainRow = EngineSubstanceRows::Rain;
    }
    else
    {
        std::optional<SubstanceData> ice = Substances::Preset("Ice");

        if(!ice)
        {
            return;
        }

        // Fresh snow: ~60 kg/m^3 flakes (they fall at Locatelli-Hobbs speeds: the update gives weather rows their measured speed).
        SubstanceData flake = *ice;
        flake.density = 60.0f;
        flake.lifetime = 60.0f;
        flake.response = SubstanceResponse::Stick;
        flake.productSubstance.clear();
        flake.appearance.readability = (std::max)(flake.appearance.readability, SnowReadability);
        EngineSubstanceRows::Place(frame.substances, EngineSubstanceRows::Snow, WeatherRow(flake, true), sceneRows);
        frame.weatherSnowRow = EngineSubstanceRows::Snow;
    }

    frame.weatherKind = static_cast<std::uint32_t>(kind);
    frame.weatherMmPerHour = rate;
    frame.weatherTemperature = temperature;
}
