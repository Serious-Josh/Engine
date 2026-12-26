// Atmosphere and weather A5 (build/atmosphere/DESIGN.md §8): the Sky window's Weather section. The World's Weather block (mode,
// place, date, seed, time scale, climate, volumes and steering) is edited like the sky: a checkbox, combo or button is one history
// entry, a drag shows its value and commits on release, and invalid values are refused, never clamped. The running weather's clock
// (play, pause, step, time scale, scrub forward) acts on the session only. The map view shows a field of the Local, Regional or
// Global tier; a click on a Local or Regional map picks the column the sounding view (a Skew-T diagram) shows. Volumes and steering
// areas are drawn in the viewport.
#include "Editor/Editor.h"
#include "Editor/InspectorLayout.h"
#include "Editor/SliderInput.h"

#include "DemoContent/FileBackedDemoScene.h"
#include "Scene/CompositeWorld.h"
#include "Weather/WeatherField.h"
#include "Weather/WeatherProfiles.h"
#include "Weather/WeatherSystem.h"
#include "Weather/WeatherThermo.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace
{
    constexpr double Pi = 3.14159265358979323846;

    void Tooltip(const char* text)
    {
        if(ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("%s", text);
        }
    }

    // A text field over a std::string (names are short: WeatherProfile::MaximumNameLength).
    bool InputName(const char* label, std::string& value)
    {
        std::array<char, WeatherProfile::MaximumNameLength + 1> buffer{};
        std::strncpy(buffer.data(), value.c_str(), buffer.size() - 1);

        if(!InspectorLayout::InputText(label, buffer.data(), buffer.size()))
        {
            return false;
        }

        value = buffer.data();
        return true;
    }

    // Routes one value widget: a finished edit commits, a held drag only updates the draft.
    void Route(bool changed, bool& commit, bool& editing)
    {
        if(ImGui::IsItemDeactivatedAfterEdit())
        {
            commit = true;
        }
        else if(changed)
        {
            editing = true;
        }
    }

    bool DragDouble(const char* label, double& value, float speed, double minimum, double maximum, const char* format)
    {
        return InspectorLayout::DragScalar(label, ImGuiDataType_Double, &value, speed, &minimum, &maximum, format);
    }

    // The profiles a pinned choice, volume or steering entry can name: the scene's, then the built-in ones not shadowed by them.
    std::vector<std::string> ProfileNames(const WeatherSettings& settings, const Weather::ProfileLibrary* library)
    {
        std::vector<std::string> names;

        for(const WeatherProfile& profile : settings.profiles)
        {
            names.push_back(profile.name);
        }

        if(library != nullptr)
        {
            for(const std::string& name : library->Names())
            {
                if(std::find(names.begin(), names.end(), name) == names.end())
                {
                    names.push_back(name);
                }
            }
        }

        return names;
    }

    // A profile picker; `emptyLabel` names the empty choice.
    bool ProfileCombo(const char* label, std::string& value, const std::vector<std::string>& names, const char* emptyLabel)
    {
        bool changed = false;
        const std::string preview = value.empty() ? std::string(emptyLabel) : value;

        if(InspectorLayout::BeginCombo(label, preview.c_str()))
        {
            if(ImGui::Selectable(emptyLabel, value.empty()))
            {
                changed = !value.empty();
                value.clear();
            }

            for(const std::string& name : names)
            {
                if(ImGui::Selectable(name.c_str(), name == value))
                {
                    changed = name != value;
                    value = name;
                }
            }

            ImGui::EndCombo();
        }

        return changed;
    }

    // Screen position of a world point in front of the camera; nullopt behind it.
    std::optional<ImVec2> ProjectPoint(const Matrix4& viewProjection, const Vector3& point, ImVec2 origin, ImVec2 size)
    {
        float clip[4]{};

        for(size_t row = 0; row < 4; ++row)
        {
            clip[row] = viewProjection.m[row][0] * point.x + viewProjection.m[row][1] * point.y + viewProjection.m[row][2] * point.z +
                viewProjection.m[row][3];
        }

        if(!std::isfinite(clip[0]) || !std::isfinite(clip[1]) || !std::isfinite(clip[3]) || clip[3] <= 0.000001f)
        {
            return std::nullopt;
        }

        return ImVec2(origin.x + (clip[0] / clip[3] + 1.0f) * 0.5f * size.x, origin.y + (1.0f - clip[1] / clip[3]) * 0.5f * size.y);
    }

    void DrawWorldLine(ImDrawList& draw, const Matrix4& viewProjection, ImVec2 origin, ImVec2 size, const Vector3& from, const Vector3& to,
        ImU32 color, float thickness)
    {
        const std::optional<ImVec2> start = ProjectPoint(viewProjection, from, origin, size);
        const std::optional<ImVec2> end = ProjectPoint(viewProjection, to, origin, size);

        if(start && end)
        {
            draw.AddLine(*start, *end, color, thickness);
        }
    }

    // A box with half extents `half` turned by `yawDegrees` about y, as twelve edges.
    void DrawWorldBox(ImDrawList& draw, const Matrix4& viewProjection, ImVec2 origin, ImVec2 size, const Vector3& center,
        const std::array<float, 3>& half, float yawDegrees, ImU32 color, float thickness)
    {
        const float yaw = float(double(yawDegrees) * Pi / 180.0);
        const float cosine = std::cos(yaw);
        const float sine = std::sin(yaw);
        std::array<Vector3, 8> corners;

        for(int corner = 0; corner < 8; ++corner)
        {
            const float x = (corner & 1) != 0 ? half[0] : -half[0];
            const float y = (corner & 2) != 0 ? half[1] : -half[1];
            const float z = (corner & 4) != 0 ? half[2] : -half[2];
            corners[std::size_t(corner)] = Vector3{center.x + x * cosine + z * sine, center.y + y, center.z - x * sine + z * cosine};
        }

        constexpr int Edges[12][2] = {{0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3}, {4, 6}, {5, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};

        for(const auto& edge : Edges)
        {
            DrawWorldLine(draw, viewProjection, origin, size, corners[std::size_t(edge[0])], corners[std::size_t(edge[1])], color, thickness);
        }
    }

    // A horizontal circle (y fixed) of `radius` metres.
    void DrawWorldCircle(ImDrawList& draw, const Matrix4& viewProjection, ImVec2 origin, ImVec2 size, const Vector3& center, float radius,
        int axis, ImU32 color, float thickness)
    {
        constexpr int Segments = 48;

        for(int segment = 0; segment < Segments; ++segment)
        {
            const double a0 = 2.0 * Pi * double(segment) / double(Segments);
            const double a1 = 2.0 * Pi * double(segment + 1) / double(Segments);
            const auto point = [&](double angle)
            {
                const float c = float(std::cos(angle)) * radius;
                const float s = float(std::sin(angle)) * radius;

                if(axis == 0)
                {
                    return Vector3{center.x, center.y + c, center.z + s};
                }

                if(axis == 1)
                {
                    return Vector3{center.x + c, center.y, center.z + s};
                }

                return Vector3{center.x + c, center.y + s, center.z};
            };

            DrawWorldLine(draw, viewProjection, origin, size, point(a0), point(a1), color, thickness);
        }
    }

    // Blue (low) through white to red (high).
    ImU32 Diverging(float t)
    {
        t = std::clamp(t, 0.0f, 1.0f);
        const float r = t < 0.5f ? 0.2f + 1.6f * t : 1.0f;
        const float g = t < 0.5f ? 0.35f + 1.3f * t : 1.0f - 1.3f * (t - 0.5f);
        const float b = t < 0.5f ? 1.0f : 1.0f - 1.6f * (t - 0.5f);
        return ImGui::ColorConvertFloat4ToU32(ImVec4(r, g, b, 1.0f));
    }

    // Dark to bright in one hue (rain: blue, CAPE: orange, cover: grey).
    ImU32 Sequential(float t, ImVec4 hue)
    {
        t = std::clamp(t, 0.0f, 1.0f);
        return ImGui::ColorConvertFloat4ToU32(ImVec4(0.08f + t * hue.x, 0.08f + t * hue.y, 0.1f + t * hue.z, 1.0f));
    }

    enum class MapField
    {
        Pressure,
        Wind,
        Temperature,
        Rain,
        Cape,
        TotalCover,
        CoverS1,
        CoverS2,
        CoverS3,
        CoverS4
    };

    constexpr const char* MapFieldNames = "Pressure (isobars)\0Wind\0Temperature\0Rain\0CAPE\0Total cover\0Cover S1 cumulus\0"
                                          "Cover S2 low\0Cover S3 Ac/As\0Cover S4 cirrus\0";

    // A map's scalar per cell and its display range; the Global tier carries fewer fields.
    struct MapScalars
    {
        int width = 0;
        int height = 0;
        std::vector<float> values;
        std::vector<float> windEast;
        std::vector<float> windNorth;
        float minimum = 0.0f;
        float maximum = 1.0f;
        bool diverging = false;
        ImVec4 hue{0.9f, 0.9f, 0.9f, 1.0f};
        const char* unit = "";
        bool available = true;
    };

    float GroundValue(const Weather::GroundSample& ground, MapField field)
    {
        switch(field)
        {
        case MapField::Pressure:
            return ground.pressurePa / 100.0f;
        case MapField::Wind:
            return std::sqrt(ground.windX * ground.windX + ground.windZ * ground.windZ);
        case MapField::Temperature:
            return ground.temperatureK - 273.15f;
        case MapField::Rain:
            return ground.rainMmPerHour + ground.snowMmPerHour;
        case MapField::Cape:
            return ground.capeJoulesPerKilogram;
        case MapField::TotalCover:
        default:
            return ground.totalCover;
        }
    }

    void SetRange(MapScalars& map, MapField field)
    {
        switch(field)
        {
        case MapField::Pressure:
            map.diverging = true;
            map.unit = "hPa";
            break;
        case MapField::Wind:
            map.minimum = 0.0f;
            map.maximum = 25.0f;
            map.hue = ImVec4(0.3f, 0.85f, 0.6f, 1.0f);
            map.unit = "m/s";
            return;
        case MapField::Temperature:
            map.diverging = true;
            map.unit = "C";
            break;
        case MapField::Rain:
            map.minimum = 0.0f;
            map.maximum = 10.0f;
            map.hue = ImVec4(0.3f, 0.55f, 0.9f, 1.0f);
            map.unit = "mm/h";
            return;
        case MapField::Cape:
            map.minimum = 0.0f;
            map.maximum = 2500.0f;
            map.hue = ImVec4(0.9f, 0.55f, 0.2f, 1.0f);
            map.unit = "J/kg";
            return;
        default:
            map.minimum = 0.0f;
            map.maximum = 1.0f;
            map.unit = "";
            return;
        }

        // Pressure and temperature: the map's own range.
        const auto [low, high] = std::minmax_element(map.values.begin(), map.values.end());

        if(low != map.values.end())
        {
            map.minimum = *low;
            map.maximum = (std::max)(*high, *low + 1.0f);
        }
    }

    MapScalars GridScalars(const Weather::Grid& grid, MapField field)
    {
        MapScalars map;
        map.width = grid.width;
        map.height = grid.height;
        const std::size_t columns = std::size_t(grid.width) * std::size_t(grid.height);
        map.values.resize(columns);
        map.windEast.resize(columns);
        map.windNorth.resize(columns);

        for(int j = 0; j < grid.height; ++j)
        {
            for(int i = 0; i < grid.width; ++i)
            {
                const std::size_t column = grid.ColumnIndex(i, j);
                const Weather::GroundSample& ground = grid.ground[column];
                map.windEast[column] = ground.windX;
                map.windNorth[column] = ground.windZ;

                if(field >= MapField::CoverS1)
                {
                    map.values[column] = grid.SlotAt(std::size_t(int(field) - int(MapField::CoverS1)), i, j).cover;
                }
                else
                {
                    map.values[column] = GroundValue(ground, field);
                }
            }
        }

        SetRange(map, field);
        return map;
    }

    MapScalars GlobalScalars(const Weather::GlobalView& global, MapField field)
    {
        MapScalars map;
        map.width = global.width;
        map.height = global.height;
        map.windEast = global.windEast;
        map.windNorth = global.windNorth;
        const std::size_t columns = std::size_t(global.width) * std::size_t(global.height);
        map.values.resize(columns);

        for(std::size_t column = 0; column < columns; ++column)
        {
            switch(field)
            {
            case MapField::Pressure:
                map.values[column] = global.seaLevelPressureHpa[column];
                break;
            case MapField::Wind:
                map.values[column] = std::sqrt(global.windEast[column] * global.windEast[column] +
                    global.windNorth[column] * global.windNorth[column]);
                break;
            case MapField::Temperature:
                map.values[column] = global.temperatureK[column] - 273.15f;
                break;
            case MapField::Rain:
                // mm/day shown on the mm/h scale x 24.
                map.values[column] = global.precipitationMmPerDay[column] / 24.0f;
                break;
            case MapField::TotalCover:
                map.values[column] = global.cover[column];
                break;
            default:
                map.available = false;
                break;
            }
        }

        SetRange(map, field);
        return map;
    }

    // Isobars every `spacing` (marching squares on cell centres; a saddle cell joins its crossings in order).
    void DrawContours(ImDrawList& draw, const MapScalars& map, ImVec2 corner, float cell, float spacing, ImU32 color)
    {
        const auto point = [&](int i, int j)
        {
            return ImVec2(corner.x + (float(i) + 0.5f) * cell, corner.y + (float(map.height - 1 - j) + 0.5f) * cell);
        };

        const float first = std::ceil(map.minimum / spacing) * spacing;

        for(float level = first; level <= map.maximum; level += spacing)
        {
            for(int j = 0; j + 1 < map.height; ++j)
            {
                for(int i = 0; i + 1 < map.width; ++i)
                {
                    const int corners[4][2] = {{i, j}, {i + 1, j}, {i + 1, j + 1}, {i, j + 1}};
                    ImVec2 crossings[4];
                    int found = 0;

                    for(int edge = 0; edge < 4; ++edge)
                    {
                        const int* a = corners[edge];
                        const int* b = corners[(edge + 1) % 4];
                        const float va = map.values[std::size_t(a[1]) * std::size_t(map.width) + std::size_t(a[0])];
                        const float vb = map.values[std::size_t(b[1]) * std::size_t(map.width) + std::size_t(b[0])];

                        if((va < level) == (vb < level))
                        {
                            continue;
                        }

                        const float t = (level - va) / (vb - va);
                        const ImVec2 pa = point(a[0], a[1]);
                        const ImVec2 pb = point(b[0], b[1]);
                        crossings[found] = ImVec2(pa.x + t * (pb.x - pa.x), pa.y + t * (pb.y - pa.y));
                        ++found;
                    }

                    for(int pair = 0; pair + 1 < found; pair += 2)
                    {
                        draw.AddLine(crossings[pair], crossings[pair + 1], color, 1.0f);
                    }
                }
            }
        }
    }

    // The sounding's parcel from the lowest level: dry adiabatic to its LCL, then pseudo-adiabatic (dT/dln p integrated in small
    // steps), as temperature (K) at each of `pressures`.
    std::vector<double> ParcelPath(double temperature, double vapor, double pressure, const std::vector<double>& pressures,
        double& lclPressure)
    {
        double lclTemperature = temperature;
        Weather::Thermo::LiftingCondensationLevel(temperature, vapor, pressure, lclTemperature, lclPressure);
        std::vector<double> path;
        path.reserve(pressures.size());

        for(const double target : pressures)
        {
            if(target >= lclPressure)
            {
                path.push_back(temperature * std::pow(target / pressure, Weather::Thermo::Kappa));
                continue;
            }

            double parcel = lclTemperature;
            double level = lclPressure;
            constexpr int Steps = 40;
            const double step = std::log(target / lclPressure) / double(Steps);

            for(int index = 0; index < Steps; ++index)
            {
                const double saturation = Weather::Thermo::SaturationMixingRatio(parcel, level);
                const double latent = Weather::Thermo::LatentHeat(parcel);
                const double rate = (Weather::Thermo::DryGasConstant * parcel + latent * saturation) /
                    (Weather::Thermo::HeatCapacity + latent * latent * saturation * Weather::Thermo::Epsilon /
                        (Weather::Thermo::DryGasConstant * parcel * parcel));
                parcel += rate * step;
                level *= std::exp(step);
            }

            path.push_back(parcel);
        }

        return path;
    }
}

size_t Editor::WeatherEditPayloadBytes(const WeatherEdit& edit)
{
    const auto pathBytes = [](const std::filesystem::path& path) { return path.native().capacity() * sizeof(std::filesystem::path::value_type); };
    const auto blockBytes = [](const std::optional<WeatherSettings>& settings) -> size_t
    {
        if(!settings)
        {
            return 0;
        }

        return sizeof(WeatherSettings) + settings->profiles.capacity() * sizeof(WeatherProfile) +
            settings->volumes.capacity() * sizeof(WeatherVolume) + settings->steering.capacity() * sizeof(WeatherSteering);
    };

    return sizeof(SceneHistoryEntry) + sizeof(WeatherEdit) + edit.session.sceneIdentity.capacity() + pathBytes(edit.session.projectIdentity) +
        pathBytes(edit.session.scenePath) + blockBytes(edit.before) + blockBytes(edit.after);
}

bool Editor::CommitWeather(IDemoScene& scene, const std::optional<WeatherSettings>& before, const std::optional<WeatherSettings>& after,
    std::string* error)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);

    if(IsSceneEditingLocked() || !owner || owner->IsArchiveActivation() || !m_historySession ||
        !RenameSessionMatches(scene, *m_historySession) || HasPendingSceneHistoryOperation() || m_sceneOperationPending ||
        HasBlockingObjectCreation())
    {
        if(error)
        {
            *error = "The weather can be changed in a stopped scene without pending edits.";
        }

        return false;
    }

    if(before == after)
    {
        return true;
    }

    if(after && !ValidateWeatherSettings(*after, error))
    {
        return false;
    }

    try
    {
        auto command = std::make_unique<WeatherEdit>(WeatherEdit{*m_historySession, before, after});
        const size_t payload = WeatherEditPayloadBytes(*command);
        SceneHistoryEntry entry{std::move(command), m_historyEpoch, payload};
        m_sceneHistory.reserve(kSceneHistoryCapacity);

        if(!owner->SetSceneWeather(before, after, error))
        {
            return false;
        }

        AppendSceneHistoryEntry(std::move(entry));
        return true;
    }
    catch(const std::exception& exception)
    {
        if(error)
        {
            *error = exception.what();
        }

        return false;
    }
}

bool Editor::ReplayWeather(IDemoScene& scene, const WeatherEdit& edit, bool redo, std::string& error)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);

    if(!owner || !RenameSessionMatches(scene, edit.session))
    {
        error = "Weather replay belongs to a stale scene session.";
        return false;
    }

    return owner->SetSceneWeather(redo ? edit.before : edit.after, redo ? edit.after : edit.before, &error);
}

void Editor::DrawSkyWeatherSection(IDemoScene& scene, FileBackedDemoScene& owner, const SceneDocument& document)
{
    if(!InspectorLayout::CollapsingHeader("Weather"))
    {
        return;
    }

    ImGui::PushID("Weather");
    const EffectiveSceneEnvironment& effective = owner.GetEffectiveEnvironment();
    // A Local Level inside a valid World uses its World's block and has no override (a World preview edits the World).
    const bool worldOwned = document.kind == SceneKind::Local && owner.GetCompositeWorld() == nullptr &&
        effective.source == EffectiveSceneEnvironment::Source::AssignedWorld;
    const bool editable = !worldOwned && !IsSceneEditingLocked() && m_gameState == GameState::Editing && !m_sceneOperationPending;
    const std::uint64_t runtimeIdentity = owner.GetRuntimeIdentity();

    if(!(m_weatherDraft && m_weatherDraft->runtimeIdentity == runtimeIdentity && editable))
    {
        m_weatherDraft.reset();
    }

    const std::optional<WeatherSettings>& stored = document.weather;
    const std::optional<WeatherSettings>& shown = worldOwned ? effective.weather : stored;

    if(worldOwned)
    {
        ImGui::TextWrapped("This Local Level uses World '%s''s weather: edit it there.", effective.worldName.c_str());
    }

    if(owner.GetEffectiveSkyType() != SkyType::Physical)
    {
        InspectorLayout::TextDisabled("Weather drives the clouds of a physically based sky (Sky Type above).");
    }

    ImGui::BeginDisabled(!editable);
    bool enabled = shown.has_value();
    std::optional<WeatherSettings> requested = stored;
    bool commit = false;
    bool editing = false;

    if(InspectorLayout::Checkbox("Weather block", &enabled))
    {
        requested = enabled ? std::optional<WeatherSettings>(WeatherSettings{}) : std::nullopt;
        commit = true;
    }

    Tooltip("Off: the sky's own cloud layers, exactly as before the weather system. On: the World's weather decides the clouds\n"
        "(Pinned: a profile's layers; Simulated: the nested atmosphere simulation for the World's place and date).");
    WeatherSettings edited = m_weatherDraft ? *m_weatherDraft->settings : shown.value_or(WeatherSettings{});

    if(shown && !commit)
    {
        DrawWeatherBlockFields(edited, commit, editing);

        if(commit)
        {
            requested = edited;
        }
    }

    ImGui::EndDisabled();

    if(editable && editing && !commit)
    {
        std::string error;

        if(ValidateWeatherSettings(edited, &error))
        {
            m_weatherDraft = WeatherDraft{runtimeIdentity, std::make_shared<WeatherSettings>(edited)};
            m_weatherStatus.clear();
        }
        else
        {
            m_weatherStatus = error;
        }
    }

    if(editable && commit)
    {
        m_weatherDraft.reset();
        std::string error;
        m_weatherStatus = CommitWeather(scene, stored, requested, &error) ? std::string{} : error;
    }

    if(!m_weatherStatus.empty())
    {
        InspectorLayout::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "%s", m_weatherStatus.c_str());
    }

    DrawWeatherRunning();
    ImGui::PopID();
}

void Editor::DrawWeatherBlockFields(WeatherSettings& edited, bool& commit, bool& editing)
{
    const std::shared_ptr<const Weather::ProfileLibrary> library = m_weatherSystem ? m_weatherSystem->Library() : nullptr;
    const std::vector<std::string> profiles = ProfileNames(edited, library.get());
    int mode = edited.mode == WeatherMode::Simulated ? 1 : 0;

    if(InspectorLayout::Combo("Mode", &mode, "Pinned\0Simulated\0"))
    {
        edited.mode = mode == 1 ? WeatherMode::Simulated : WeatherMode::Pinned;
        commit = true;
    }

    Tooltip("Pinned: a Weather Profile's fixed layers (scripts change them with transitions). Simulated: Global -> Regional -> Local\n"
        "atmosphere simulation on worker threads; the clouds, rain, wind, haze and fog follow it.");

    if(edited.mode == WeatherMode::Pinned)
    {
        if(ProfileCombo("Profile", edited.pinnedProfile, profiles, "(the sky's own layers)"))
        {
            commit = true;
        }
    }

    ImGui::SeparatorText("Place and date");
    Route(DragDouble("Latitude", edited.latitudeDegrees, 0.1f, -89.0, 89.0, "%.2f deg"), commit, editing);
    Route(DragDouble("Longitude", edited.longitudeDegrees, 0.1f, -180.0, 180.0, "%.2f deg"), commit, editing);
    Route(InspectorLayout::DragFloat("North", &edited.northDegrees, 0.5f, -180.0f, 180.0f, "%.1f deg"), commit, editing);
    Tooltip("The direction of geographic north in the World: degrees from world +z toward +x.");
    int month = edited.month;

    if(SliderInput::SliderInt("Month", &month, 1, 12))
    {
        edited.month = month;
        edited.day = (std::min)(edited.day, WeatherDaysInMonth(month));
        editing = true;
    }

    Route(false, commit, editing);
    int day = edited.day;

    if(SliderInput::SliderInt("Day", &day, 1, WeatherDaysInMonth(edited.month)))
    {
        edited.day = day;
        editing = true;
    }

    Route(false, commit, editing);
    Route(InspectorLayout::DragFloat("Start hour", &edited.startHour, 0.05f, 0.0f, 24.0f, "%.2f h"), commit, editing);
    Tooltip("Local solar time the weather starts at (the game drives the sun; this places the first hour on the planet's clock).");
    std::uint64_t seed = edited.seed;

    if(InspectorLayout::InputScalar("Seed", ImGuiDataType_U64, &seed))
    {
        edited.seed = seed;
        commit = true;
    }

    Tooltip("The same seed gives the same weather.");
    Route(InspectorLayout::DragFloat("Time scale", &edited.timeScale, 1.0f, 0.0f, WeatherSettings::MaximumTimeScale, "%.1fx",
        ImGuiSliderFlags_Logarithmic), commit, editing);
    Tooltip("Weather time = game time x this (0 pauses). The running weather's own controls below change only this session.");

    if(edited.mode == WeatherMode::Simulated && InspectorLayout::TreeNode("Climate"))
    {
        int ocean = edited.ocean == WeatherOcean::Slab ? 1 : 0;

        if(InspectorLayout::Combo("Ocean", &ocean, "Prescribed\0Slab\0"))
        {
            edited.ocean = ocean == 1 ? WeatherOcean::Slab : WeatherOcean::Prescribed;
            commit = true;
        }

        Route(InspectorLayout::DragFloat("Sea surface anomaly", &edited.climate.seaSurfaceAnomalyK, 0.05f, -10.0f, 10.0f, "%+.2f K"), commit,
            editing);
        Route(InspectorLayout::DragFloat("Air temperature offset", &edited.climate.temperatureOffsetK, 0.05f, -20.0f, 20.0f, "%+.2f K"), commit,
            editing);
        Route(InspectorLayout::DragFloat("Humidity scale", &edited.climate.humidityScale, 0.01f, 0.0f, 3.0f, "%.2f"), commit, editing);
        ImGui::TreePop();
    }

    if(InspectorLayout::TreeNode("Volumes", "Volumes (%zu)", edited.volumes.size()))
    {
        std::optional<std::size_t> removed;

        for(std::size_t index = 0; index < edited.volumes.size(); ++index)
        {
            WeatherVolume& volume = edited.volumes[index];
            ImGui::PushID(int(index));

            if(InspectorLayout::TreeNode("Volume", "%s%s", volume.name.c_str(), volume.enabled ? "" : " (off)"))
            {
                Route(InputName("Name", volume.name), commit, editing);

                if(InspectorLayout::Checkbox("Enabled", &volume.enabled))
                {
                    commit = true;
                }

                int kind = volume.kind == WeatherVolumeKind::Nudge ? 1 : 0;

                if(InspectorLayout::Combo("Kind", &kind, "Force\0Nudge\0"))
                {
                    volume.kind = kind == 1 ? WeatherVolumeKind::Nudge : WeatherVolumeKind::Force;
                    commit = true;
                }

                int shape = volume.shape == WeatherVolumeShape::Sphere ? 1 : 0;

                if(InspectorLayout::Combo("Shape", &shape, "Box\0Sphere\0"))
                {
                    volume.shape = shape == 1 ? WeatherVolumeShape::Sphere : WeatherVolumeShape::Box;
                    commit = true;
                }

                Route(InspectorLayout::DragScalarN("Center", ImGuiDataType_Double, volume.centerMeters.data(), 3, 10.0f, nullptr, nullptr, "%.0f m"),
                    commit, editing);
                Route(InspectorLayout::DragFloat3("Half extents", volume.halfExtentsMeters.data(), 10.0f, 1.0f, WeatherVolume::MaximumExtentMeters,
                    "%.0f m"), commit, editing);
                Route(InspectorLayout::DragFloat("Yaw", &volume.yawDegrees, 0.5f, -180.0f, 180.0f, "%.1f deg"), commit, editing);
                Route(InspectorLayout::DragFloat("Falloff", &volume.falloffMeters, 10.0f, 0.0f, WeatherVolume::MaximumExtentMeters, "%.0f m"), commit,
                    editing);
                Route(SliderInput::SliderFloat("Strength", &volume.strength, 0.0f, 1.0f, "%.2f"), commit, editing);
                Route(SliderInput::SliderInt("Priority", &volume.priority, -WeatherVolume::MaximumPriority, WeatherVolume::MaximumPriority), commit,
                    editing);

                if(volume.kind == WeatherVolumeKind::Force)
                {
                    if(ProfileCombo("Profile", volume.profile, profiles, "(clear sky)"))
                    {
                        commit = true;
                    }
                }
                else
                {
                    Route(InspectorLayout::DragFloat("Heat", &volume.heatWattsPerSquareMeter, 1.0f, -WeatherVolume::MaximumHeatWattsPerSquareMeter,
                        WeatherVolume::MaximumHeatWattsPerSquareMeter, "%.0f W/m2"), commit, editing);
                    Route(InspectorLayout::DragFloat("Moisture", &volume.moistureMillimetersPerDay, 0.1f, -WeatherVolume::MaximumMoistureMillimetersPerDay,
                        WeatherVolume::MaximumMoistureMillimetersPerDay, "%.1f mm/day"), commit, editing);
                    Route(InspectorLayout::DragFloat("Lift", &volume.liftMetersPerSecond, 0.01f, -WeatherVolume::MaximumLiftMetersPerSecond,
                        WeatherVolume::MaximumLiftMetersPerSecond, "%.2f m/s"), commit, editing);
                    int surface = int(volume.surface);

                    if(InspectorLayout::Combo("Surface", &surface, "Unchanged\0Sea\0Land\0Forest\0Urban\0Ice\0"))
                    {
                        volume.surface = WeatherSurfaceType(surface);
                        commit = true;
                    }
                }

                if(InspectorLayout::Button("Remove"))
                {
                    removed = index;
                }

                ImGui::TreePop();
            }

            ImGui::PopID();
        }

        if(removed)
        {
            edited.volumes.erase(edited.volumes.begin() + std::ptrdiff_t(*removed));
            commit = true;
        }

        ImGui::BeginDisabled(edited.volumes.size() >= WeatherSettings::MaximumVolumes);

        if(InspectorLayout::Button("Add Volume"))
        {
            WeatherVolume volume;
            volume.name = "Weather Volume " + std::to_string(edited.volumes.size() + 1);
            edited.volumes.push_back(volume);
            commit = true;
        }

        ImGui::EndDisabled();
        ImGui::TreePop();
    }

    if(edited.mode == WeatherMode::Simulated && InspectorLayout::TreeNode("Steering", "Steering (%zu)", edited.steering.size()))
    {
        std::optional<std::size_t> removed;

        for(std::size_t index = 0; index < edited.steering.size(); ++index)
        {
            WeatherSteering& steering = edited.steering[index];
            ImGui::PushID(int(index));

            if(InspectorLayout::TreeNode("Steering", "%s%s", steering.name.c_str(), steering.enabled ? "" : " (off)"))
            {
                Route(InputName("Name", steering.name), commit, editing);

                if(InspectorLayout::Checkbox("Enabled", &steering.enabled))
                {
                    commit = true;
                }

                if(ProfileCombo("Profile", steering.profile, profiles, "(none)"))
                {
                    commit = true;
                }

                Route(InspectorLayout::DragScalarN("Center", ImGuiDataType_Double, steering.centerMeters.data(), 2, 100.0f, nullptr, nullptr, "%.0f m"),
                    commit, editing);
                Route(InspectorLayout::DragFloat("Radius", &steering.radiusMeters, 100.0f, 1.0f, WeatherVolume::MaximumExtentMeters, "%.0f m"), commit,
                    editing);
                Route(DragDouble("Start", steering.startHours, 0.05f, 0.0, WeatherSteering::MaximumHours, "%.2f h"), commit, editing);
                Route(DragDouble("Peak", steering.peakHours, 0.05f, 0.0, WeatherSteering::MaximumHours, "%.2f h"), commit, editing);
                Route(DragDouble("End", steering.endHours, 0.05f, 0.0, WeatherSteering::MaximumHours, "%.2f h"), commit, editing);
                Route(SliderInput::SliderFloat("Strength", &steering.strength, 0.0f, 1.0f, "%.2f"), commit, editing);
                Tooltip("1: the air relaxes toward the profile's targets over one hour at the peak; 0.1: over ten hours.");

                if(InspectorLayout::Button("Remove"))
                {
                    removed = index;
                }

                ImGui::TreePop();
            }

            ImGui::PopID();
        }

        if(removed)
        {
            edited.steering.erase(edited.steering.begin() + std::ptrdiff_t(*removed));
            commit = true;
        }

        ImGui::BeginDisabled(edited.steering.size() >= WeatherSettings::MaximumSteering);

        if(InspectorLayout::Button("Add Steering"))
        {
            WeatherSteering steering;
            steering.name = "Steering " + std::to_string(edited.steering.size() + 1);
            edited.steering.push_back(steering);
            commit = true;
        }

        ImGui::EndDisabled();
        ImGui::TreePop();
    }

    InspectorLayout::TextDisabled("%zu scene profile(s); built-in profiles: assets/Weather/Profiles.json.", edited.profiles.size());
}

void Editor::DrawWeatherRunning()
{
    ImGui::SeparatorText("Running weather");

    if(m_weatherSystem == nullptr || !m_weatherSystem->Active())
    {
        InspectorLayout::TextDisabled("No weather is running (a physically based sky with a Weather block).");

        if(m_weatherSystem != nullptr)
        {
            m_weatherSystem->RequestProfile(std::nullopt);
        }

        return;
    }

    Weather::WeatherSystem& weather = *m_weatherSystem;
    const double hours = weather.TimeSeconds() / 3600.0;
    InspectorLayout::Text("Weather time %.2f h (%s, %.1fx)", hours, weather.Simulated() ? "simulated" : "pinned", weather.TimeScale());

    if(!weather.Problem().empty())
    {
        InspectorLayout::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "%s", weather.Problem().c_str());
    }

    const bool paused = weather.TimeScale() <= 0.0f;

    if(InspectorLayout::Button(paused ? "Play" : "Pause"))
    {
        if(paused)
        {
            weather.SetTimeScale(m_weatherResumeScale > 0.0f ? m_weatherResumeScale : 1.0f);
        }
        else
        {
            m_weatherResumeScale = weather.TimeScale();
            weather.SetTimeScale(0.0f);
        }
    }

    ImGui::SameLine();

    if(InspectorLayout::Button("Step 10 min"))
    {
        weather.Skip(600.0);
    }

    ImGui::SameLine();
    float scale = weather.TimeScale();
    ImGui::SetNextItemWidth(120.0f);

    if(InspectorLayout::DragFloat("Session scale", &scale, 1.0f, 0.0f, WeatherSettings::MaximumTimeScale, "%.1fx", ImGuiSliderFlags_Logarithmic))
    {
        weather.SetTimeScale(scale);
    }

    Tooltip("This session's time scale (not saved; the block's Time scale is the authored one).");
    ImGui::SetNextItemWidth(160.0f);
    InspectorLayout::SliderFloat("##Scrub", &m_weatherScrubHours, 0.5f, 48.0f, "%.1f h ahead");
    ImGui::SameLine();

    if(InspectorLayout::Button("Scrub forward"))
    {
        weather.Skip(double(m_weatherScrubHours) * 3600.0);
    }

    Tooltip("Shows the weather this much later: the simulation catches up on the worker, coarsened (whole Regional steps).");
    const Weather::WeatherStatistics& statistics = weather.Statistics();
    InspectorLayout::TextDisabled("Worker: state %.1f ms, pack %.2f ms; main thread %.3f ms per frame", statistics.produceMilliseconds,
        statistics.packMilliseconds, statistics.updateMilliseconds);

    if(!statistics.stages.empty() && InspectorLayout::TreeNode("Stages"))
    {
        for(const auto& [name, milliseconds] : statistics.stages)
        {
            InspectorLayout::Text("%s: %.2f ms", name.c_str(), milliseconds);
        }

        ImGui::TreePop();
    }

    InspectorLayout::Checkbox("Draw volumes and steering in the viewport", &m_showWeatherGizmos);

    if(InspectorLayout::TreeNode("Map"))
    {
        DrawWeatherMap();
        ImGui::TreePop();
    }

    if(weather.Simulated() && InspectorLayout::TreeNode("Sounding"))
    {
        DrawWeatherSounding();
        ImGui::TreePop();
    }
    else
    {
        weather.RequestProfile(std::nullopt);
    }
}

void Editor::DrawWeatherMap()
{
    const std::shared_ptr<const Weather::State> state = m_weatherSystem->NewestState();

    if(!state)
    {
        InspectorLayout::TextDisabled("No weather state yet.");
        return;
    }

    InspectorLayout::Combo("Tier", &m_weatherMapTier, "Local (192 km)\0Regional (2560 km)\0Global\0");
    InspectorLayout::Combo("Field", &m_weatherMapField, MapFieldNames);
    const MapField field = MapField(m_weatherMapField);
    MapScalars map;
    const Weather::Grid* grid = nullptr;

    if(m_weatherMapTier == 2)
    {
        if(!state->global)
        {
            InspectorLayout::TextDisabled("The Global tier runs only with simulated weather.");
            return;
        }

        map = GlobalScalars(*state->global, field);
    }
    else
    {
        grid = m_weatherMapTier == 0 ? &state->local : &state->regional;

        if(grid->Empty())
        {
            InspectorLayout::TextDisabled(m_weatherMapTier == 0 ? "This weather has no Local grid (a pinned sky is uniform)." :
                "The Regional tier runs only with simulated weather.");
            return;
        }

        map = GridScalars(*grid, field);
    }

    if(!map.available)
    {
        InspectorLayout::TextDisabled("The Global tier keeps pressure, wind, temperature, rain and total cover.");
        return;
    }

    const float available = (std::max)(160.0f, ImGui::GetContentRegionAvail().x);
    const float cell = available / float(map.width);
    const ImVec2 corner = ImGui::GetCursorScreenPos();
    const ImVec2 extent(cell * float(map.width), cell * float(map.height));
    ImGui::InvisibleButton("##WeatherMap", extent);
    const bool hovered = ImGui::IsItemHovered();
    const bool clicked = ImGui::IsItemClicked(ImGuiMouseButton_Left);
    ImDrawList& draw = *ImGui::GetWindowDrawList();
    const float range = map.maximum - map.minimum;

    for(int j = 0; j < map.height; ++j)
    {
        for(int i = 0; i < map.width; ++i)
        {
            const float value = map.values[std::size_t(j) * std::size_t(map.width) + std::size_t(i)];
            const float t = range > 0.0f ? (value - map.minimum) / range : 0.0f;
            const ImU32 color = map.diverging ? Diverging(t) : Sequential(t, map.hue);
            const ImVec2 low(corner.x + float(i) * cell, corner.y + float(map.height - 1 - j) * cell);
            draw.AddRectFilled(low, ImVec2(low.x + cell + 0.5f, low.y + cell + 0.5f), color);
        }
    }

    if(field == MapField::Pressure)
    {
        DrawContours(draw, map, corner, cell, 4.0f, IM_COL32(20, 20, 20, 220));
    }

    if(field == MapField::Wind || field == MapField::Pressure)
    {
        const int stride = (std::max)(1, map.width / 16);

        for(int j = stride / 2; j < map.height; j += stride)
        {
            for(int i = stride / 2; i < map.width; i += stride)
            {
                const std::size_t column = std::size_t(j) * std::size_t(map.width) + std::size_t(i);
                const float east = map.windEast[column];
                const float north = map.windNorth[column];
                const float speed = std::sqrt(east * east + north * north);

                if(speed < 0.2f)
                {
                    continue;
                }

                const float length = (std::min)(speed / 15.0f, 1.0f) * cell * float(stride) * 0.9f;
                const ImVec2 base(corner.x + (float(i) + 0.5f) * cell, corner.y + (float(map.height - 1 - j) + 0.5f) * cell);
                const ImVec2 tip(base.x + east / speed * length, base.y - north / speed * length);
                draw.AddLine(base, tip, IM_COL32(15, 15, 15, 230), 1.5f);
                draw.AddCircleFilled(tip, 2.0f, IM_COL32(15, 15, 15, 230));
            }
        }
    }

    // The World's place: the Local and Regional maps' centre (world origin), the Global map's latitude and longitude.
    if(grid != nullptr)
    {
        const float x = float((0.0 - grid->originXKm) / grid->cellKm) * cell;
        const float y = float(map.height) * cell - float((0.0 - grid->originZKm) / grid->cellKm) * cell;
        draw.AddCircle(ImVec2(corner.x + x, corner.y + y), 4.0f, IM_COL32(255, 255, 255, 255), 12, 1.5f);

        if(m_weatherSoundingPlace)
        {
            const float sx = float(((*m_weatherSoundingPlace)[0] - grid->originXKm) / grid->cellKm) * cell;
            const float sy = float(map.height) * cell - float(((*m_weatherSoundingPlace)[1] - grid->originZKm) / grid->cellKm) * cell;
            draw.AddLine(ImVec2(corner.x + sx - 5.0f, corner.y + sy), ImVec2(corner.x + sx + 5.0f, corner.y + sy), IM_COL32(255, 230, 80, 255),
                2.0f);
            draw.AddLine(ImVec2(corner.x + sx, corner.y + sy - 5.0f), ImVec2(corner.x + sx, corner.y + sy + 5.0f), IM_COL32(255, 230, 80, 255),
                2.0f);
        }
    }

    if(hovered)
    {
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        const int i = std::clamp(int((mouse.x - corner.x) / cell), 0, map.width - 1);
        const int j = std::clamp(map.height - 1 - int((mouse.y - corner.y) / cell), 0, map.height - 1);
        const float value = map.values[std::size_t(j) * std::size_t(map.width) + std::size_t(i)];

        if(grid != nullptr)
        {
            const double xKm = grid->originXKm + (double((mouse.x - corner.x) / cell)) * grid->cellKm;
            const double zKm = grid->originZKm + (double(float(map.height) - (mouse.y - corner.y) / cell)) * grid->cellKm;
            ImGui::SetTooltip("x %.0f km, z %.0f km: %.2f %s\nClick: sounding here", xKm, zKm, value, map.unit);

            if(clicked)
            {
                m_weatherSoundingPlace = std::array<double, 2>{xKm, zKm};
            }
        }
        else
        {
            const double latitude = -90.0 + (double(j) + 0.5) * 180.0 / double(map.height);
            const double longitude = -180.0 + (double(i) + 0.5) * 360.0 / double(map.width);
            ImGui::SetTooltip("%.1f, %.1f: %.2f %s", latitude, longitude, value, map.unit);
        }
    }

    InspectorLayout::TextDisabled("%.1f to %.1f %s%s", map.minimum, map.maximum, map.unit, field == MapField::Pressure ? ", isobars every 4 hPa" : "");
}

void Editor::DrawWeatherSounding()
{
    if(!m_weatherSoundingPlace)
    {
        m_weatherSoundingPlace = std::array<double, 2>{0.0, 0.0};
    }

    m_weatherSystem->RequestProfile(m_weatherSoundingPlace);
    const std::shared_ptr<const Weather::State> state = m_weatherSystem->NewestState();
    const Weather::ColumnProfile* profile = state && state->profile ? state->profile.get() : nullptr;
    InspectorLayout::Text("Column at x %.0f km, z %.0f km (pick another on the Local or Regional map)", (*m_weatherSoundingPlace)[0],
        (*m_weatherSoundingPlace)[1]);

    if(profile == nullptr || profile->pressurePa.empty())
    {
        InspectorLayout::TextDisabled("Waiting for the next weather state.");
        return;
    }

    // Skew-T log-p: y by ln p from 1050 to 100 hPa, x by temperature plus a skew that leans isotherms 45 degrees.
    const float width = (std::max)(200.0f, ImGui::GetContentRegionAvail().x);
    const float height = width;
    const ImVec2 corner = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(width, height));
    ImDrawList& draw = *ImGui::GetWindowDrawList();
    draw.PushClipRect(corner, ImVec2(corner.x + width, corner.y + height), true);
    draw.AddRectFilled(corner, ImVec2(corner.x + width, corner.y + height), IM_COL32(24, 26, 30, 255));
    const double bottom = std::log(105000.0);
    const double top = std::log(10000.0);
    const auto yOf = [&](double pressure)
    {
        return corner.y + float((bottom - std::log(pressure)) / (bottom - top)) * height;
    };

    const auto xOf = [&](double temperatureK, double pressure)
    {
        const double skew = (yOf(105000.0) - yOf(pressure)) / height * 80.0;
        return corner.x + float((temperatureK - 273.15 + 40.0 + skew) / 80.0) * width;
    };

    for(const double isobar : {100000.0, 85000.0, 70000.0, 50000.0, 30000.0, 20000.0, 10000.0})
    {
        const float y = yOf(isobar);
        draw.AddLine(ImVec2(corner.x, y), ImVec2(corner.x + width, y), IM_COL32(70, 72, 80, 255));
        char label[16];
        std::snprintf(label, sizeof(label), "%d", int(isobar / 100.0));
        draw.AddText(ImVec2(corner.x + 2.0f, y - 14.0f), IM_COL32(140, 140, 150, 255), label);
    }

    for(int isotherm = -120; isotherm <= 40; isotherm += 10)
    {
        const double kelvin = double(isotherm) + 273.15;
        draw.AddLine(ImVec2(xOf(kelvin, 105000.0), yOf(105000.0)), ImVec2(xOf(kelvin, 10000.0), yOf(10000.0)),
            isotherm == 0 ? IM_COL32(90, 110, 150, 255) : IM_COL32(50, 55, 65, 255));
    }

    // Levels run top to bottom; the lowest is the parcel's start.
    const std::size_t levels = profile->pressurePa.size();
    std::vector<ImVec2> temperature;
    std::vector<ImVec2> dewPoint;

    for(std::size_t k = 0; k < levels; ++k)
    {
        const double pressure = profile->pressurePa[k];
        temperature.push_back(ImVec2(xOf(profile->temperatureK[k], pressure), yOf(pressure)));
        const double dew = Weather::Thermo::DewPoint((std::max)(profile->vapor[k], 1.0e-7), pressure);
        dewPoint.push_back(ImVec2(xOf(dew, pressure), yOf(pressure)));
    }

    double lclPressure = profile->pressurePa.back();
    const std::vector<double> parcel = ParcelPath(profile->temperatureK.back(), profile->vapor.back(), profile->pressurePa.back(),
        profile->pressurePa, lclPressure);
    std::vector<ImVec2> parcelPoints;

    for(std::size_t k = 0; k < levels; ++k)
    {
        parcelPoints.push_back(ImVec2(xOf(parcel[k], profile->pressurePa[k]), yOf(profile->pressurePa[k])));
    }

    // Cloud: a bar at each level holding cloud water.
    for(std::size_t k = 0; k < levels; ++k)
    {
        if(profile->cloud[k] > 1.0e-6)
        {
            const float y = yOf(profile->pressurePa[k]);
            const float strength = float((std::min)(profile->cloud[k] / 5.0e-4, 1.0));
            draw.AddRectFilled(ImVec2(corner.x + width - 18.0f, y - 3.0f), ImVec2(corner.x + width - 4.0f, y + 3.0f),
                ImGui::ColorConvertFloat4ToU32(ImVec4(0.8f, 0.8f, 0.85f, 0.3f + 0.7f * strength)));
        }
    }

    draw.AddPolyline(parcelPoints.data(), int(parcelPoints.size()), IM_COL32(230, 200, 90, 255), ImDrawFlags_None, 1.5f);
    draw.AddPolyline(dewPoint.data(), int(dewPoint.size()), IM_COL32(90, 200, 110, 255), ImDrawFlags_None, 2.0f);
    draw.AddPolyline(temperature.data(), int(temperature.size()), IM_COL32(230, 80, 70, 255), ImDrawFlags_None, 2.0f);
    const float lclY = yOf(lclPressure);
    draw.AddLine(ImVec2(corner.x + width * 0.75f, lclY), ImVec2(corner.x + width - 20.0f, lclY), IM_COL32(230, 200, 90, 255), 1.0f);
    draw.AddText(ImVec2(corner.x + width * 0.75f, lclY - 14.0f), IM_COL32(230, 200, 90, 255), "LCL");
    draw.PopClipRect();
    const Weather::Sample sample = m_weatherSystem->At((*m_weatherSoundingPlace)[0] * 1000.0, (*m_weatherSoundingPlace)[1] * 1000.0);
    const double lclHeight = (profile->temperatureK.back() / 0.0065) * (1.0 - std::pow(lclPressure / profile->surfacePressurePa, 0.19));
    InspectorLayout::TextDisabled("Red: temperature, green: dew point, yellow: surface parcel; bars: cloud water.");
    InspectorLayout::Text("Surface %.0f hPa at %.0f m; LCL %.0f hPa (~%.0f m above ground); CAPE %.0f J/kg; mixed layer %.0f m; cover %.0f%%",
        profile->surfacePressurePa / 100.0, profile->elevationMeters, lclPressure / 100.0, lclHeight, sample.ground.capeJoulesPerKilogram,
        sample.ground.boundaryLayerHeightMeters, sample.ground.totalCover * 100.0f);

    for(std::size_t slot = 0; slot < Weather::PrimarySlotCount; ++slot)
    {
        const Weather::SlotSample& clouds = sample.slots[slot];

        if(clouds.cover > 0.01f)
        {
            InspectorLayout::Text("S%zu %s: %.0f%% from %.2f km, %.2f km deep", slot + 1, Weather::CloudGenusName(clouds.genus), clouds.cover * 100.0f,
                clouds.baseKm, clouds.depthKm);
        }
    }
}

void Editor::DrawWeatherOverlay(const IDemoScene& scene, ImDrawList& draw, const Matrix4& viewProjection, ImVec2 origin, ImVec2 size)
{
    if(!m_showWeatherGizmos || !m_showSkyWindow)
    {
        return;
    }

    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);

    if(owner == nullptr)
    {
        return;
    }

    const std::optional<WeatherSettings> weather = owner->GetEffectiveWeather();

    if(!weather)
    {
        return;
    }

    // Force volumes in blue, Nudge volumes in orange; the falloff's outer edge dimmer. Steering areas as green circles on the ground.
    for(const WeatherVolume& volume : weather->volumes)
    {
        const bool force = volume.kind == WeatherVolumeKind::Force;
        const ImU32 inner = volume.enabled ? (force ? IM_COL32(90, 160, 255, 230) : IM_COL32(255, 160, 60, 230)) : IM_COL32(140, 140, 140, 160);
        const ImU32 outer = volume.enabled ? (force ? IM_COL32(90, 160, 255, 90) : IM_COL32(255, 160, 60, 90)) : IM_COL32(140, 140, 140, 60);
        const Vector3 center{float(volume.centerMeters[0]), float(volume.centerMeters[1]), float(volume.centerMeters[2])};

        if(volume.shape == WeatherVolumeShape::Sphere)
        {
            for(int axis = 0; axis < 3; ++axis)
            {
                DrawWorldCircle(draw, viewProjection, origin, size, center, volume.halfExtentsMeters[0], axis, inner, 1.5f);
            }

            DrawWorldCircle(draw, viewProjection, origin, size, center, volume.halfExtentsMeters[0] + volume.falloffMeters, 1, outer, 1.0f);
        }
        else
        {
            DrawWorldBox(draw, viewProjection, origin, size, center, volume.halfExtentsMeters, volume.yawDegrees, inner, 1.5f);
            const std::array<float, 3> outerHalf{volume.halfExtentsMeters[0] + volume.falloffMeters,
                volume.halfExtentsMeters[1] + volume.falloffMeters, volume.halfExtentsMeters[2] + volume.falloffMeters};
            DrawWorldBox(draw, viewProjection, origin, size, center, outerHalf, volume.yawDegrees, outer, 1.0f);
        }

        if(const std::optional<ImVec2> label = ProjectPoint(viewProjection, center, origin, size))
        {
            draw.AddText(*label, inner, volume.name.c_str());
        }
    }

    if(weather->mode != WeatherMode::Simulated)
    {
        return;
    }

    for(const WeatherSteering& steering : weather->steering)
    {
        const ImU32 color = steering.enabled ? IM_COL32(110, 230, 120, 220) : IM_COL32(140, 140, 140, 140);
        const Vector3 center{float(steering.centerMeters[0]), 0.0f, float(steering.centerMeters[1])};
        DrawWorldCircle(draw, viewProjection, origin, size, center, steering.radiusMeters, 1, color, 1.5f);
        // The full-strength core (half the radius).
        DrawWorldCircle(draw, viewProjection, origin, size, center, steering.radiusMeters * 0.5f, 1, color, 1.0f);

        if(const std::optional<ImVec2> label = ProjectPoint(viewProjection, center, origin, size))
        {
            const std::string text = steering.name + " -> " + steering.profile;
            draw.AddText(*label, color, text.c_str());
        }
    }
}
