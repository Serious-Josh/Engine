#include "Project/ProjectSettings.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <utility>

namespace
{
    constexpr std::pair<ProjectLightingMode, std::string_view> kLightingModes[] = {
        {ProjectLightingMode::Legacy, "legacy"},
        {ProjectLightingMode::ReferencePathTracer, "referencePathTracer"},
        {ProjectLightingMode::PathTracing, "pathTracing"}};
    constexpr std::pair<ProjectSteamAudioRayTracer, std::string_view> kSteamAudioRayTracers[] = {
        {ProjectSteamAudioRayTracer::Default, "default"},
        {ProjectSteamAudioRayTracer::Embree, "embree"},
    };
    constexpr std::pair<ProjectVolumetricQuality, std::string_view> kVolumetricQualities[] = {
        {ProjectVolumetricQuality::Low, "low"},
        {ProjectVolumetricQuality::Medium, "medium"},
        {ProjectVolumetricQuality::High, "high"}};
    constexpr std::pair<ProjectVolumetricResolutionBasis, std::string_view> kVolumetricResolutionBases[] = {
        {ProjectVolumetricResolutionBasis::Internal, "internal"},
        {ProjectVolumetricResolutionBasis::Output, "output"}};
    constexpr std::pair<ProjectHdriSkyQuality, std::string_view> kHdriSkyQualities[] = {
        {ProjectHdriSkyQuality::Q1024, "1024"},
        {ProjectHdriSkyQuality::Q2048, "2048"},
        {ProjectHdriSkyQuality::Q4096, "4096"}};
    constexpr std::pair<ProjectSkyEnvironmentResolution, std::string_view> kSkyEnvironmentResolutions[] = {
        {ProjectSkyEnvironmentResolution::R512, "512"},
        {ProjectSkyEnvironmentResolution::R1024, "1024"},
        {ProjectSkyEnvironmentResolution::R2048, "2048"}};
    constexpr std::pair<ProjectSkyCubeSize, std::string_view> kSkyCubeSizes[] = {
        {ProjectSkyCubeSize::C128, "128"},
        {ProjectSkyCubeSize::C256, "256"},
        {ProjectSkyCubeSize::C512, "512"}};
    constexpr std::pair<ProjectToneMapper, std::string_view> kToneMappers[] = {
        {ProjectToneMapper::AgX, "agx"},
        {ProjectToneMapper::GT7, "gt7"}};
    constexpr std::pair<ProjectWorkingColorSpace, std::string_view> kWorkingColorSpaces[] = {
        {ProjectWorkingColorSpace::Rec709, "rec709"},
        {ProjectWorkingColorSpace::Rec2020, "rec2020"}};
    constexpr std::pair<ProjectDisplacementQuality, std::string_view> kDisplacementQualities[] = {
        {ProjectDisplacementQuality::Off, "off"},
        {ProjectDisplacementQuality::Low, "low"},
        {ProjectDisplacementQuality::Medium, "medium"},
        {ProjectDisplacementQuality::High, "high"}};
    constexpr std::pair<ProjectWindMovement, std::string_view> kWindMovements[] = {
        {ProjectWindMovement::None, "none"},
        {ProjectWindMovement::Inorganic, "inorganic"},
        {ProjectWindMovement::Organic, "organic"},
        {ProjectWindMovement::All, "all"}};
    constexpr std::pair<ProjectDisplayBrightness, std::string_view> kDisplayBrightnessModes[] = {
        {ProjectDisplayBrightness::Auto, "auto"},
        {ProjectDisplayBrightness::Manual, "manual"}};
    constexpr std::pair<ProjectPostQuality, std::string_view> kPostQualities[] = {
        {ProjectPostQuality::Medium, "medium"},
        {ProjectPostQuality::High, "high"}};
    constexpr std::pair<ProjectDisplayGamut, std::string_view> kDisplayGamuts[] = {
        {ProjectDisplayGamut::Auto, "auto"},
        {ProjectDisplayGamut::DisplayP3, "displayP3"},
        {ProjectDisplayGamut::Rec2020, "rec2020"}};
    constexpr std::pair<ProjectReflexMode, std::string_view> kReflexModes[] = {
        {ProjectReflexMode::Off, "off"},
        {ProjectReflexMode::On, "on"},
        {ProjectReflexMode::OnBoost, "onBoost"}};
    constexpr std::pair<ProjectReflectionDenoiser, std::string_view> kReflectionDenoisers[] = {
        {ProjectReflectionDenoiser::Nrd, "nrd"},
        {ProjectReflectionDenoiser::Native, "native"}};
    constexpr std::pair<ProjectPsrMode, std::string_view> kPsrModes[] = {
        {ProjectPsrMode::Off, "off"},
        {ProjectPsrMode::SingleBounce, "singleBounce"},
        {ProjectPsrMode::TwoBounce, "twoBounce"}};
    constexpr std::pair<ProjectDlssQuality, std::string_view> kDlssQualities[] = {
        {ProjectDlssQuality::Quality, "quality"},
        {ProjectDlssQuality::Balanced, "balanced"},
        {ProjectDlssQuality::Performance, "performance"}};
    constexpr std::pair<ProjectPathTraceEstimator, std::string_view> kEstimators[] = {
        {ProjectPathTraceEstimator::ReSTIRDI, "restirDI"},
        {ProjectPathTraceEstimator::ReSTIRPTEnhanced, "restirPTEnhanced"}};
    constexpr std::pair<ProjectPathTraceDenoiserView, std::string_view> kDenoiserViews[] = {
        {ProjectPathTraceDenoiserView::Normal, "normal"},
        {ProjectPathTraceDenoiserView::Temporal, "temporal"},
        {ProjectPathTraceDenoiserView::Spatial, "spatial"},
        {ProjectPathTraceDenoiserView::SpatialTemporalDifference, "spatialTemporalDifference"},
        {ProjectPathTraceDenoiserView::EstimatedUncertainty, "estimatedUncertainty"},
        {ProjectPathTraceDenoiserView::HistoryLength, "historyLength"},
        {ProjectPathTraceDenoiserView::RawExtraction, "rawExtraction"}};
    constexpr std::pair<ProjectPathTraceDenoiserSignal, std::string_view> kDenoiserSignals[] = {
        {ProjectPathTraceDenoiserSignal::Diffuse, "diffuse"},
        {ProjectPathTraceDenoiserSignal::Specular, "specular"}};

    template <typename Enum, std::size_t Count>
    std::string_view NameOf(const std::pair<Enum, std::string_view> (&table)[Count], Enum value)
    {
        for(const auto& [entry, name] : table)
        {
            if(entry == value)
            {
                return name;
            }
        }

        return table[0].second;
    }

    template <typename Enum, std::size_t Count>
    bool IsKnown(const std::pair<Enum, std::string_view> (&table)[Count], Enum value)
    {
        return std::any_of(std::begin(table), std::end(table), [value](const auto& entry) { return entry.first == value; });
    }

    // Reads members of one JSON object. A missing member keeps its default silently (a newer
    // Engine may add fields); a member of the wrong type or value is recovered with a warning.
    class FieldReader
    {
    public:
        FieldReader(const nlohmann::json* object, std::string path, std::vector<std::string>& warnings)
            : m_object(object), m_path(std::move(path)), m_warnings(warnings)
        {
        }

        FieldReader Child(std::string_view key) const
        {
            const auto* member = Find(key);

            if(member && !member->is_object())
            {
                Warn(key, "must be an object; its settings use defaults");
                member = nullptr;
            }

            return FieldReader(member, Join(key), m_warnings);
        }

        void Bool(std::string_view key, bool& value) const
        {
            if(const auto* member = Find(key))
            {
                if(member->is_boolean())
                {
                    value = member->get<bool>();
                }
                else
                {
                    Warn(key, "must be true or false; using the default");
                }
            }
        }

        void UInt(std::string_view key, std::uint32_t& value, std::uint32_t minimum, std::uint32_t maximum) const
        {
            const auto* member = Find(key);

            if(!member)
            {
                return;
            }

            if(!member->is_number_integer())
            {
                Warn(key, "must be a whole number; using the default");
                return;
            }

            const auto read = member->get<long long>();
            const auto clamped = std::clamp<long long>(read, minimum, maximum);

            if(clamped != read)
            {
                Warn(key, "is outside " + std::to_string(minimum) + "-" + std::to_string(maximum) +
                    "; clamped to " + std::to_string(clamped));
            }

            value = static_cast<std::uint32_t>(clamped);
        }

        void Float(std::string_view key, float& value, float minimum, float maximum) const
        {
            const auto* member = Find(key);

            if(!member)
            {
                return;
            }

            if(!member->is_number())
            {
                Warn(key, "must be a number; using the default");
                return;
            }

            const double read = member->get<double>();

            if(!std::isfinite(read))
            {
                Warn(key, "must be finite; using the default");
                return;
            }

            const double clamped = std::clamp(read, static_cast<double>(minimum), static_cast<double>(maximum));

            if(clamped != read)
            {
                Warn(key, "is outside " + std::to_string(minimum) + " to " + std::to_string(maximum) +
                    "; clamped to " + std::to_string(clamped));
            }

            value = static_cast<float>(clamped);
        }

        void Float3(std::string_view key, std::array<float, 3>& value, float minimum, float maximum) const
        {
            const auto* member = Find(key);

            if(!member)
            {
                return;
            }

            if(!member->is_array() || member->size() != 3 || !(*member)[0].is_number() || !(*member)[1].is_number() ||
                !(*member)[2].is_number())
            {
                Warn(key, "must be three numbers; using the default");
                return;
            }

            for(std::size_t channel = 0; channel < 3; ++channel)
            {
                const double read = (*member)[channel].get<double>();
                value[channel] = std::isfinite(read) ?
                    static_cast<float>(std::clamp(read, static_cast<double>(minimum), static_cast<double>(maximum))) : value[channel];
            }
        }

        void Text(std::string_view key, std::string& value) const
        {
            if(const auto* member = Find(key))
            {
                if(member->is_string())
                {
                    value = member->get<std::string>();
                }
                else
                {
                    Warn(key, "must be a string; using the default");
                }
            }
        }

        template <typename Enum, std::size_t Count>
        void Name(std::string_view key, Enum& value, const std::pair<Enum, std::string_view> (&table)[Count]) const
        {
            const auto* member = Find(key);

            if(!member)
            {
                return;
            }

            if(member->is_string())
            {
                const auto text = member->get<std::string>();

                for(const auto& [entry, name] : table)
                {
                    if(name == text)
                    {
                        value = entry;
                        return;
                    }
                }
            }

            std::string choices;

            for(const auto& [entry, name] : table)
            {
                choices += (choices.empty() ? "" : ", ") + std::string(name);
            }

            Warn(key, "must be one of " + choices + "; using the default \"" + std::string(NameOf(table, value)) + "\"");
        }

    private:
        const nlohmann::json* Find(std::string_view key) const
        {
            if(!m_object)
            {
                return nullptr;
            }

            const auto found = m_object->find(key);
            return found == m_object->end() ? nullptr : &*found;
        }

        std::string Join(std::string_view key) const
        {
            return m_path + "." + std::string(key);
        }

        void Warn(std::string_view key, const std::string& problem) const
        {
            m_warnings.push_back(Join(key) + " " + problem + ".");
        }

        const nlohmann::json* m_object;
        std::string m_path;
        std::vector<std::string>& m_warnings;
    };

    // The project's base look (PostProcessSettings.h). Every value is written; reading clamps to the validator's ranges.
    void ReadPostLook(const FieldReader& reader, PostLook& look)
    {
        reader.Bool("bloom", look.bloom);
        reader.Float("bloomStrength", look.bloomStrength, 0.0f, 1.0f);
        reader.Float("bloomSpread", look.bloomSpread, 0.0f, 4.0f);
        reader.Bool("glare", look.glare);
        reader.Float("glareStrength", look.glareStrength, 0.0f, 10.0f);
        reader.Bool("halation", look.halation);
        reader.Float("halationAmount", look.halationAmount, 0.0f, 4.0f);
        reader.Float3("halationTint", look.halationTint, 0.0f, 1.0f);
        reader.Bool("ghosts", look.ghosts);
        reader.Float("ghostStrength", look.ghostStrength, 0.0f, 10.0f);
        reader.Bool("grading", look.grading);
        const auto grade = reader.Child("grade");
        PostGrade& g = look.grade;
        grade.Float("temperature", g.temperature, PostGrade::MinimumTemperature, PostGrade::MaximumTemperature);
        grade.Float("tint", g.tint, -1.0f, 1.0f);
        grade.Float("exposure", g.exposure, -10.0f, 10.0f);
        grade.Float("contrast", g.contrast, 0.0f, 4.0f);
        grade.Float("saturation", g.saturation, 0.0f, 4.0f);
        grade.Float("vibrance", g.vibrance, -1.0f, 1.0f);
        grade.Float3("lift", g.lift, -1.0f, 1.0f);
        grade.Float3("gamma", g.gamma, 0.1f, 10.0f);
        grade.Float3("gain", g.gain, 0.0f, 10.0f);
        grade.Float3("mixRed", g.mixRed, -4.0f, 4.0f);
        grade.Float3("mixGreen", g.mixGreen, -4.0f, 4.0f);
        grade.Float3("mixBlue", g.mixBlue, -4.0f, 4.0f);
        grade.Text("lut", g.lut);
        grade.Float("lutStrength", g.lutStrength, 0.0f, 1.0f);
    }

    nlohmann::json WritePostLook(const PostLook& look)
    {
        const auto array3 = [](const std::array<float, 3>& value) { return nlohmann::json::array({value[0], value[1], value[2]}); };
        const PostGrade& g = look.grade;
        return {
            {"bloom", look.bloom}, {"bloomStrength", look.bloomStrength}, {"bloomSpread", look.bloomSpread},
            {"glare", look.glare}, {"glareStrength", look.glareStrength},
            {"halation", look.halation}, {"halationAmount", look.halationAmount}, {"halationTint", array3(look.halationTint)},
            {"ghosts", look.ghosts}, {"ghostStrength", look.ghostStrength},
            {"grading", look.grading},
            {"grade", {{"temperature", g.temperature}, {"tint", g.tint}, {"exposure", g.exposure}, {"contrast", g.contrast},
                {"saturation", g.saturation}, {"vibrance", g.vibrance}, {"lift", array3(g.lift)}, {"gamma", array3(g.gamma)},
                {"gain", array3(g.gain)}, {"mixRed", array3(g.mixRed)}, {"mixGreen", array3(g.mixGreen)},
                {"mixBlue", array3(g.mixBlue)}, {"lut", g.lut}, {"lutStrength", g.lutStrength}}}};
    }

    void ReadRendering(const FieldReader& rendering, RenderingSettings& settings)
    {
        rendering.Name("lightingMode", settings.lightingMode, kLightingModes);
        rendering.Name("toneMapper", settings.toneMapper, kToneMappers);
        // Working color space: an older file has none, so it keeps Rec.709 (exactly its earlier rendering).
        // Files written before the "color" spelling have "workingColourSpace": read as an alias; "workingColorSpace" wins.
        rendering.Name("workingColourSpace", settings.workingColorSpace, kWorkingColorSpaces);
        rendering.Name("workingColorSpace", settings.workingColorSpace, kWorkingColorSpaces);

        // R1.3: an older file has no group, so it keeps the defaults (its earlier behaviour).
        const auto volumetrics = rendering.Child("volumetrics");
        volumetrics.Name("quality", settings.volumetrics.quality, kVolumetricQualities);
        volumetrics.Name("resolutionBasis", settings.volumetrics.resolutionBasis, kVolumetricResolutionBases);

        // NVIDIA Reflex and (FG.3) DLSS Frame Generation: an older file has neither group, so both stay off.
        rendering.Child("latency").Name("reflex", settings.latency.reflex, kReflexModes);
        rendering.Child("frameGeneration").Bool("enabled", settings.frameGeneration.enabled);
        // Physical sky S4: an older file has no group, so it keeps 2048.
        const auto sky = rendering.Child("sky");
        sky.Name("hdriQuality", settings.sky.hdriQuality, kHdriSkyQualities);
        sky.Name("environmentResolution", settings.sky.environmentResolution, kSkyEnvironmentResolutions);
        sky.Name("reflectionCubeSize", settings.sky.reflectionCubeSize, kSkyCubeSizes);
        const auto levelsOfDetail = rendering.Child("levelsOfDetail");
        levelsOfDetail.Float("bias", settings.levelsOfDetail.bias,
            -LevelOfDetailRenderingSettings::MaximumBias, LevelOfDetailRenderingSettings::MaximumBias);
        levelsOfDetail.Bool("megaGeometry", settings.levelsOfDetail.megaGeometry);
        // Close-range displacement: an older file has no group, so it keeps Medium and 256 MB.
        const auto displacement = rendering.Child("displacement");
        displacement.Name("quality", settings.displacement.quality, kDisplacementQualities);
        displacement.UInt("rayTracingBudgetMegabytes", settings.displacement.rayTracingBudgetMegabytes,
            DisplacementRenderingSettings::MinimumRayTracingBudgetMegabytes,
            DisplacementRenderingSettings::MaximumRayTracingBudgetMegabytes);
        // Foliage wind: an older file has no group, so it keeps All, 256 plants and 2,000 thousand triangles.
        const auto wind = rendering.Child("wind");
        wind.Name("movement", settings.wind.movement, kWindMovements);
        wind.UInt("promotedPlants", settings.wind.promotedPlants, 0, WindRenderingSettings::MaximumPromotedPlants);
        wind.UInt("promotionThousands", settings.wind.promotionThousands, 0, WindRenderingSettings::MaximumPromotionThousands);
        // MP6 feedback 2: Matter's particle pool; an older file has no group, so it keeps 262,144.
        rendering.Child("matter").UInt("poolCapacity", settings.matter.poolCapacity, MatterRenderingSettings::MinimumPoolCapacity,
            MatterRenderingSettings::MaximumPoolCapacity);
        // F-08 HDR display output: an older file has no group, so HDR output stays off.
        using Display = DisplayRenderingSettings;
        const auto display = rendering.Child("display");
        display.Bool("hdrOutput", settings.display.hdrOutput);
        display.Name("brightness", settings.display.brightness, kDisplayBrightnessModes);
        display.Float("paperWhiteNits", settings.display.paperWhiteNits, Display::MinimumPaperWhiteNits,
            Display::MaximumPaperWhiteNits);
        display.Float("peakNits", settings.display.peakNits, Display::MinimumPeakNits, Display::MaximumPeakNits);
        display.Name("gamut", settings.display.gamut, kDisplayGamuts);

        // Post processing: an older file has no group, so every effect stays off.
        const auto post = rendering.Child("postProcessing");
        post.Name("quality", settings.postProcessing.quality, kPostQualities);
        ReadPostLook(post.Child("look"), settings.postProcessing.look);

        auto& legacy = settings.legacy;
        const auto legacyReader = rendering.Child("legacy");
        legacyReader.Name("reflectionDenoiser", legacy.reflectionDenoiser, kReflectionDenoisers);
        legacyReader.Bool("contributionLimiter", legacy.contributionLimiter);
        legacyReader.Bool("rtgi", legacy.rtgi);
        legacyReader.Float("rtgiContactAOStrength", legacy.rtgiContactAOStrength,
            LegacyRenderingSettings::MinimumContactAOStrength, LegacyRenderingSettings::MaximumContactAOStrength);
        legacyReader.Float("rtgiContactAORadius", legacy.rtgiContactAORadius,
            LegacyRenderingSettings::MinimumContactAORadius, LegacyRenderingSettings::MaximumContactAORadius);
        legacyReader.Bool("rayTracedSunShadows", legacy.rayTracedSunShadows);

        using PT = PathTracingRenderingSettings;
        auto& pathTracing = settings.pathTracing;
        const auto pathTracingReader = rendering.Child("pathTracing");
        const auto quality = pathTracingReader.Child("quality");
        quality.UInt("samplesPerFrame", pathTracing.samplesPerFrame, 1, PT::MaximumSamplesPerFrame);
        quality.UInt("maxPathDepth", pathTracing.maxPathDepth, 1, PT::MaximumPathDepth);
        quality.UInt("rouletteFromDepth", pathTracing.rouletteFromDepth, 1, PT::MaximumRouletteDepth);
        quality.UInt("sampleTarget", pathTracing.sampleTarget, 1, PT::MaximumSampleTarget);

        const auto psr = pathTracingReader.Child("psr");
        psr.Name("mode", pathTracing.psrMode, kPsrModes);

        const auto dlss = pathTracingReader.Child("dlss");
        dlss.Bool("enabled", pathTracing.dlss);
        dlss.Name("quality", pathTracing.dlssQuality, kDlssQualities);

        const auto denoising = pathTracingReader.Child("denoising");
        denoising.Bool("cameraJitter", pathTracing.cameraJitter);
        // R-45: Path Tracing is denoised by DLSS Ray Reconstruction only. A saved "denoiser" (off, engine, nrdReblur,
        // nrdRelax, nrdHybrid or dlssRayReconstruction) is no longer read: every value loads as Ray Reconstruction.
        denoising.Name("view", pathTracing.denoiserView, kDenoiserViews);
        denoising.Name("signal", pathTracing.denoiserSignal, kDenoiserSignals);
        denoising.Float("viewExposureStops", pathTracing.viewExposureStops, PT::MinimumViewExposureStops,
            PT::MaximumViewExposureStops);
        denoising.Float("differenceAmplification", pathTracing.differenceAmplification,
            PT::MinimumDifferenceAmplification, PT::MaximumDifferenceAmplification);
        denoising.Float("uncertaintyFloorLog10", pathTracing.uncertaintyFloorLog10, PT::MinimumUncertaintyFloorLog10,
            PT::MaximumUncertaintyFloorLog10);

        pathTracingReader.Child("sharc").Bool("enabled", pathTracing.sharc);
        pathTracingReader.Child("transparency").Bool("pathTraced", pathTracing.pathTracedTransparency);
        // M5.1: an older file has no estimator, so it keeps ReSTIR DI.
        pathTracingReader.Name("estimator", pathTracing.estimator, kEstimators);
        // PT.1: an older file's rendering.pathTracing.caustics block (removed estimators) is ignored.
    }

    // The JSON object member `key`, created (or replaced, when it is not an object) for writing.
    nlohmann::json& ObjectMember(nlohmann::json& parent, std::string_view key)
    {
        auto& member = parent[std::string(key)];

        if(!member.is_object())
        {
            member = nlohmann::json::object();
        }

        return member;
    }

    template <typename Value>
    void Repair(Value& value, Value repaired, std::string message, std::vector<std::string>* warnings, bool& valid)
    {
        if(value != repaired)
        {
            value = repaired;
            valid = false;

            if(warnings)
            {
                warnings->push_back(std::move(message));
            }
        }
    }

    float ClampFloat(float value, float minimum, float maximum, float fallback)
    {
        return std::isfinite(value) ? std::clamp(value, minimum, maximum) : fallback;
    }
}

bool ValidateProjectSettings(ProjectSettings& settings, std::vector<std::string>* warnings)
{
    bool valid = true;
    std::uint32_t& bounces = settings.audio.steamAudioReflectionBounces;

    if(bounces != 8 && bounces != 16 && bounces != 32 && bounces != 64)
    {
        if(warnings)
        {
            warnings->push_back("audio.steamAudio.reflectionBounces must be 8, 16, 32 or 64; using 8.");
        }

        bounces = 8;
        valid = false;
    }

    auto& rendering = settings.rendering;
    const RenderingSettings defaults;

    // Enum values outside the named choices can only come from a cast; they recover to the default.
    if(!IsKnown(kLightingModes, rendering.lightingMode))
    {
        Repair(rendering.lightingMode, defaults.lightingMode, "rendering.lightingMode was invalid; using legacy.", warnings, valid);
    }

    if(!IsKnown(kToneMappers, rendering.toneMapper))
    {
        Repair(rendering.toneMapper, defaults.toneMapper, "rendering.toneMapper was invalid; using agx.", warnings, valid);
    }

    if(!IsKnown(kWorkingColorSpaces, rendering.workingColorSpace))
    {
        Repair(rendering.workingColorSpace, defaults.workingColorSpace,
            "rendering.workingColorSpace was invalid; using rec709.", warnings, valid);
    }

    if(!IsKnown(kVolumetricQualities, rendering.volumetrics.quality))
    {
        Repair(rendering.volumetrics.quality, defaults.volumetrics.quality, "rendering.volumetrics.quality was invalid; using medium.",
            warnings, valid);
    }

    if(!IsKnown(kVolumetricResolutionBases, rendering.volumetrics.resolutionBasis))
    {
        Repair(rendering.volumetrics.resolutionBasis, defaults.volumetrics.resolutionBasis,
            "rendering.volumetrics.resolutionBasis was invalid; using internal.", warnings, valid);
    }

    if(!IsKnown(kHdriSkyQualities, rendering.sky.hdriQuality))
    {
        Repair(rendering.sky.hdriQuality, defaults.sky.hdriQuality, "rendering.sky.hdriQuality was invalid; using 2048.", warnings,
            valid);
    }

    if(!IsKnown(kSkyEnvironmentResolutions, rendering.sky.environmentResolution))
    {
        Repair(rendering.sky.environmentResolution, defaults.sky.environmentResolution,
            "rendering.sky.environmentResolution was invalid; using 1024.", warnings, valid);
    }

    if(!IsKnown(kSkyCubeSizes, rendering.sky.reflectionCubeSize))
    {
        Repair(rendering.sky.reflectionCubeSize, defaults.sky.reflectionCubeSize,
            "rendering.sky.reflectionCubeSize was invalid; using 256.", warnings, valid);
    }

    Repair(rendering.levelsOfDetail.bias, ClampFloat(rendering.levelsOfDetail.bias, -LevelOfDetailRenderingSettings::MaximumBias,
        LevelOfDetailRenderingSettings::MaximumBias, defaults.levelsOfDetail.bias),
        "rendering.levelsOfDetail.bias was out of range; it was clamped.", warnings, valid);

    if(!IsKnown(kDisplacementQualities, rendering.displacement.quality))
    {
        Repair(rendering.displacement.quality, defaults.displacement.quality,
            "rendering.displacement.quality was invalid; using medium.", warnings, valid);
    }

    Repair(rendering.displacement.rayTracingBudgetMegabytes, std::clamp(rendering.displacement.rayTracingBudgetMegabytes,
        DisplacementRenderingSettings::MinimumRayTracingBudgetMegabytes,
        DisplacementRenderingSettings::MaximumRayTracingBudgetMegabytes),
        "rendering.displacement.rayTracingBudgetMegabytes was out of range; it was clamped.", warnings, valid);
    Repair(rendering.wind.promotedPlants, (std::min)(rendering.wind.promotedPlants, WindRenderingSettings::MaximumPromotedPlants),
        "rendering.wind.promotedPlants was out of range; it was clamped.", warnings, valid);
    Repair(rendering.wind.promotionThousands, (std::min)(rendering.wind.promotionThousands,
        WindRenderingSettings::MaximumPromotionThousands),
        "rendering.wind.promotionThousands was out of range; it was clamped.", warnings, valid);
    Repair(rendering.matter.poolCapacity, std::clamp(rendering.matter.poolCapacity, MatterRenderingSettings::MinimumPoolCapacity,
        MatterRenderingSettings::MaximumPoolCapacity), "rendering.matter.poolCapacity was out of range; it was clamped.", warnings,
        valid);

    if(!IsKnown(kDisplayBrightnessModes, rendering.display.brightness))
    {
        Repair(rendering.display.brightness, defaults.display.brightness, "rendering.display.brightness was invalid; using auto.",
            warnings, valid);
    }

    Repair(rendering.display.paperWhiteNits, ClampFloat(rendering.display.paperWhiteNits,
        DisplayRenderingSettings::MinimumPaperWhiteNits, DisplayRenderingSettings::MaximumPaperWhiteNits,
        defaults.display.paperWhiteNits), "rendering.display.paperWhiteNits was outside 80-500; clamped.", warnings, valid);
    Repair(rendering.display.peakNits, ClampFloat(rendering.display.peakNits, DisplayRenderingSettings::MinimumPeakNits,
        DisplayRenderingSettings::MaximumPeakNits, defaults.display.peakNits),
        "rendering.display.peakNits was outside 400-10000; clamped.", warnings, valid);

    if(!IsKnown(kPostQualities, rendering.postProcessing.quality))
    {
        Repair(rendering.postProcessing.quality, defaults.postProcessing.quality,
            "rendering.postProcessing.quality was invalid; using high.", warnings, valid);
    }

    if(std::string lookError; !PostProcessSettings::ValidateLook(rendering.postProcessing.look, &lookError))
    {
        Repair(rendering.postProcessing.look, defaults.postProcessing.look,
            "rendering.postProcessing.look was invalid (" + lookError + "); every effect is off.", warnings, valid);
    }

    if(!IsKnown(kReflexModes, rendering.latency.reflex))
    {
        Repair(rendering.latency.reflex, defaults.latency.reflex, "rendering.latency.reflex was invalid; using off.", warnings,
            valid);
    }

    auto& legacy = rendering.legacy;

    if(!IsKnown(kReflectionDenoisers, legacy.reflectionDenoiser))
    {
        Repair(legacy.reflectionDenoiser, defaults.legacy.reflectionDenoiser,
            "rendering.legacy.reflectionDenoiser was invalid; using nrd.", warnings, valid);
    }

    Repair(legacy.rtgiContactAOStrength, ClampFloat(legacy.rtgiContactAOStrength, LegacyRenderingSettings::MinimumContactAOStrength,
        LegacyRenderingSettings::MaximumContactAOStrength, defaults.legacy.rtgiContactAOStrength),
        "rendering.legacy.rtgiContactAOStrength was outside 0-1; clamped.", warnings, valid);
    Repair(legacy.rtgiContactAORadius, ClampFloat(legacy.rtgiContactAORadius, LegacyRenderingSettings::MinimumContactAORadius,
        LegacyRenderingSettings::MaximumContactAORadius, defaults.legacy.rtgiContactAORadius),
        "rendering.legacy.rtgiContactAORadius was outside 0.05-5; clamped.", warnings, valid);

    using PT = PathTracingRenderingSettings;
    auto& pathTracing = rendering.pathTracing;
    const PT& pathTracingDefaults = defaults.pathTracing;
    Repair(pathTracing.samplesPerFrame, std::clamp(pathTracing.samplesPerFrame, 1u, PT::MaximumSamplesPerFrame),
        "rendering.pathTracing.quality.samplesPerFrame was outside 1-64; clamped.", warnings, valid);
    Repair(pathTracing.maxPathDepth, std::clamp(pathTracing.maxPathDepth, 1u, PT::MaximumPathDepth),
        "rendering.pathTracing.quality.maxPathDepth was outside 1-64; clamped.", warnings, valid);
    Repair(pathTracing.rouletteFromDepth, std::clamp(pathTracing.rouletteFromDepth, 1u, PT::MaximumRouletteDepth),
        "rendering.pathTracing.quality.rouletteFromDepth was outside 1-65; clamped.", warnings, valid);
    // The sample target can never be below one frame's samples (the Debug panel raises it the same way).
    Repair(pathTracing.sampleTarget, std::clamp(pathTracing.sampleTarget, pathTracing.samplesPerFrame, PT::MaximumSampleTarget),
        "rendering.pathTracing.quality.sampleTarget must be from samplesPerFrame to 16777216; clamped.", warnings, valid);

    if(!IsKnown(kPsrModes, pathTracing.psrMode))
    {
        Repair(pathTracing.psrMode, pathTracingDefaults.psrMode, "rendering.pathTracing.psr.mode was invalid; using twoBounce.",
            warnings, valid);
    }

    if(!IsKnown(kDlssQualities, pathTracing.dlssQuality))
    {
        Repair(pathTracing.dlssQuality, pathTracingDefaults.dlssQuality,
            "rendering.pathTracing.dlss.quality was invalid; using quality.", warnings, valid);
    }

    if(!IsKnown(kDenoiserViews, pathTracing.denoiserView))
    {
        Repair(pathTracing.denoiserView, pathTracingDefaults.denoiserView,
            "rendering.pathTracing.denoising.view was invalid; using normal.", warnings, valid);
    }

    if(!IsKnown(kDenoiserSignals, pathTracing.denoiserSignal))
    {
        Repair(pathTracing.denoiserSignal, pathTracingDefaults.denoiserSignal,
            "rendering.pathTracing.denoising.signal was invalid; using diffuse.", warnings, valid);
    }

    Repair(pathTracing.viewExposureStops, ClampFloat(pathTracing.viewExposureStops, PT::MinimumViewExposureStops,
        PT::MaximumViewExposureStops, pathTracingDefaults.viewExposureStops),
        "rendering.pathTracing.denoising.viewExposureStops was outside -8 to 16; clamped.", warnings, valid);
    Repair(pathTracing.differenceAmplification, ClampFloat(pathTracing.differenceAmplification, PT::MinimumDifferenceAmplification,
        PT::MaximumDifferenceAmplification, pathTracingDefaults.differenceAmplification),
        "rendering.pathTracing.denoising.differenceAmplification was outside 1-1024; clamped.", warnings, valid);
    Repair(pathTracing.uncertaintyFloorLog10, ClampFloat(pathTracing.uncertaintyFloorLog10, PT::MinimumUncertaintyFloorLog10,
        PT::MaximumUncertaintyFloorLog10, pathTracingDefaults.uncertaintyFloorLog10),
        "rendering.pathTracing.denoising.uncertaintyFloorLog10 was outside -6 to -1; clamped.", warnings, valid);

    return valid;
}

std::string_view ToSerializedName(ProjectDisplacementQuality value)
{
    return NameOf(kDisplacementQualities, value);
}

std::string_view ToSerializedName(ProjectWindMovement value)
{
    return NameOf(kWindMovements, value);
}

std::string_view ToSerializedName(ProjectWorkingColorSpace value)
{
    return NameOf(kWorkingColorSpaces, value);
}

std::string_view ToSerializedName(ProjectDisplayBrightness value)
{
    return NameOf(kDisplayBrightnessModes, value);
}

std::string_view ToSerializedName(ProjectDisplayGamut value)
{
    return NameOf(kDisplayGamuts, value);
}

std::string_view ToSerializedName(ProjectPostQuality value)
{
    return NameOf(kPostQualities, value);
}

std::string_view ToSerializedName(ProjectLightingMode value)
{
    return NameOf(kLightingModes, value);
}

std::string_view ToSerializedName(ProjectToneMapper value)
{
    return NameOf(kToneMappers, value);
}

std::string_view ToSerializedName(ProjectReflectionDenoiser value)
{
    return NameOf(kReflectionDenoisers, value);
}

std::string_view ToSerializedName(ProjectPsrMode value)
{
    return NameOf(kPsrModes, value);
}

std::string_view ToSerializedName(ProjectDlssQuality value)
{
    return NameOf(kDlssQualities, value);
}

std::string_view ToSerializedName(ProjectPathTraceEstimator value)
{
    return NameOf(kEstimators, value);
}

std::string_view ToSerializedName(ProjectPathTraceDenoiserView value)
{
    return NameOf(kDenoiserViews, value);
}

std::string_view ToSerializedName(ProjectPathTraceDenoiserSignal value)
{
    return NameOf(kDenoiserSignals, value);
}

std::string_view ToSerializedName(ProjectVolumetricQuality value)
{
    return NameOf(kVolumetricQualities, value);
}

std::string_view ToSerializedName(ProjectVolumetricResolutionBasis value)
{
    return NameOf(kVolumetricResolutionBases, value);
}

std::string_view ToSerializedName(ProjectReflexMode value)
{
    return NameOf(kReflexModes, value);
}

std::string_view ToSerializedName(ProjectHdriSkyQuality value)
{
    return NameOf(kHdriSkyQualities, value);
}

std::string_view ToSerializedName(ProjectSkyEnvironmentResolution value)
{
    return NameOf(kSkyEnvironmentResolutions, value);
}

std::string_view ToSerializedName(ProjectSkyCubeSize value)
{
    return NameOf(kSkyCubeSizes, value);
}

namespace ProjectSettingsFile
{
    LoadedProjectSettings Parse(std::string_view text)
    {
        using Status = PersonalSettingsFile::Status;
        LoadedProjectSettings loaded;
        loaded.status = Status::Malformed;
        nlohmann::json document = nlohmann::json::parse(text, nullptr, false);

        if(document.is_discarded() || !document.is_object())
        {
            loaded.warnings.push_back("ProjectSettings.json is not a JSON object; using default settings. "
                "The file is kept, and moved aside to ProjectSettings.json.invalid on the next save.");
            return loaded;
        }

        const auto format = document.find("format");

        if(format == document.end() || !format->is_string() || format->get<std::string>() != LoadedProjectSettings::kFormatName)
        {
            loaded.warnings.push_back("ProjectSettings.json is not an EngineProjectSettings file; using default settings.");
            return loaded;
        }

        const auto version = document.find("version");

        if(version == document.end() || !version->is_number_integer() || version->get<long long>() < 1)
        {
            loaded.warnings.push_back("ProjectSettings.json has no valid version; using default settings.");
            return loaded;
        }

        if(version->get<long long>() > LoadedProjectSettings::kCurrentVersion)
        {
            // Never interpreted and never replaced: a newer Engine owns this file.
            loaded.status = Status::UnsupportedVersion;
            loaded.warnings.push_back("ProjectSettings.json version " + std::to_string(version->get<long long>()) +
                " was written by a newer Engine; using default settings read-only for this session.");
            return loaded;
        }

        loaded.status = Status::Loaded;
        const FieldReader root(&document, "ProjectSettings", loaded.warnings);
        ReadRendering(root.Child("rendering"), loaded.settings.rendering);
        root.Child("audio").Child("steamAudio").Bool("enabled", loaded.settings.audio.steamAudio);
        root.Child("audio").Child("steamAudio").Name("rayTracer", loaded.settings.audio.steamAudioRayTracer, kSteamAudioRayTracers);
        root.Child("audio").Child("steamAudio").UInt("reflectionBounces", loaded.settings.audio.steamAudioReflectionBounces, 8, 64);
        ValidateProjectSettings(loaded.settings, &loaded.warnings);
        loaded.document = std::move(document);
        return loaded;
    }

    LoadedProjectSettings Load(const std::filesystem::path& path)
    {
        std::string contents;
        std::string error;
        const auto status = PersonalSettingsFile::Read(path, contents, error);

        if(status != PersonalSettingsFile::Status::Loaded)
        {
            LoadedProjectSettings loaded;
            loaded.status = status;

            if(status != PersonalSettingsFile::Status::Missing)
            {
                loaded.warnings.push_back("Cannot read ProjectSettings.json (" + error + "); using default settings read-only.");
            }

            return loaded;
        }

        return Parse(contents);
    }

    std::string Serialize(const ProjectSettings& settings, const nlohmann::json& retainedDocument)
    {
        nlohmann::json document = retainedDocument.is_object() ? retainedDocument : nlohmann::json::object();
        document["format"] = LoadedProjectSettings::kFormatName;
        document["version"] = LoadedProjectSettings::kCurrentVersion;

        const auto& source = settings.rendering;
        auto& rendering = ObjectMember(document, "rendering");
        rendering["lightingMode"] = ToSerializedName(source.lightingMode);
        rendering["toneMapper"] = ToSerializedName(source.toneMapper);
        rendering["workingColorSpace"] = ToSerializedName(source.workingColorSpace);

        auto& volumetrics = ObjectMember(rendering, "volumetrics");
        volumetrics["quality"] = ToSerializedName(source.volumetrics.quality);
        volumetrics["resolutionBasis"] = ToSerializedName(source.volumetrics.resolutionBasis);

        auto& latency = ObjectMember(rendering, "latency");
        latency["reflex"] = ToSerializedName(source.latency.reflex);

        auto& frameGeneration = ObjectMember(rendering, "frameGeneration");
        frameGeneration["enabled"] = source.frameGeneration.enabled;

        auto& sky = ObjectMember(rendering, "sky");
        sky["hdriQuality"] = ToSerializedName(source.sky.hdriQuality);
        sky["environmentResolution"] = ToSerializedName(source.sky.environmentResolution);
        sky["reflectionCubeSize"] = ToSerializedName(source.sky.reflectionCubeSize);

        auto& levelsOfDetail = ObjectMember(rendering, "levelsOfDetail");
        levelsOfDetail["bias"] = source.levelsOfDetail.bias;
        levelsOfDetail["megaGeometry"] = source.levelsOfDetail.megaGeometry;

        auto& displacement = ObjectMember(rendering, "displacement");
        displacement["quality"] = ToSerializedName(source.displacement.quality);
        displacement["rayTracingBudgetMegabytes"] = source.displacement.rayTracingBudgetMegabytes;

        auto& wind = ObjectMember(rendering, "wind");
        wind["movement"] = ToSerializedName(source.wind.movement);
        wind["promotedPlants"] = source.wind.promotedPlants;
        wind["promotionThousands"] = source.wind.promotionThousands;

        ObjectMember(rendering, "matter")["poolCapacity"] = source.matter.poolCapacity;

        auto& display = ObjectMember(rendering, "display");
        display["hdrOutput"] = source.display.hdrOutput;
        display["brightness"] = ToSerializedName(source.display.brightness);
        display["paperWhiteNits"] = source.display.paperWhiteNits;
        display["peakNits"] = source.display.peakNits;
        display["gamut"] = ToSerializedName(source.display.gamut);

        auto& postProcessing = ObjectMember(rendering, "postProcessing");
        postProcessing["quality"] = ToSerializedName(source.postProcessing.quality);
        postProcessing["look"] = WritePostLook(source.postProcessing.look);

        auto& legacy = ObjectMember(rendering, "legacy");
        legacy["reflectionDenoiser"] = ToSerializedName(source.legacy.reflectionDenoiser);
        legacy["contributionLimiter"] = source.legacy.contributionLimiter;
        legacy["rtgi"] = source.legacy.rtgi;
        legacy["rtgiContactAOStrength"] = source.legacy.rtgiContactAOStrength;
        legacy["rtgiContactAORadius"] = source.legacy.rtgiContactAORadius;
        legacy["rayTracedSunShadows"] = source.legacy.rayTracedSunShadows;

        const auto& pt = source.pathTracing;
        auto& pathTracing = ObjectMember(rendering, "pathTracing");
        auto& quality = ObjectMember(pathTracing, "quality");
        quality["samplesPerFrame"] = pt.samplesPerFrame;
        quality["maxPathDepth"] = pt.maxPathDepth;
        quality["rouletteFromDepth"] = pt.rouletteFromDepth;
        quality["sampleTarget"] = pt.sampleTarget;

        auto& psr = ObjectMember(pathTracing, "psr");
        psr["mode"] = ToSerializedName(pt.psrMode);

        auto& dlss = ObjectMember(pathTracing, "dlss");
        dlss["enabled"] = pt.dlss;
        dlss["quality"] = ToSerializedName(pt.dlssQuality);

        auto& denoising = ObjectMember(pathTracing, "denoising");
        denoising["cameraJitter"] = pt.cameraJitter;
        // R-45: always Ray Reconstruction, so an older Engine opening this project selects it too.
        denoising["denoiser"] = "dlssRayReconstruction";
        denoising["view"] = ToSerializedName(pt.denoiserView);
        denoising["signal"] = ToSerializedName(pt.denoiserSignal);
        denoising["viewExposureStops"] = pt.viewExposureStops;
        denoising["differenceAmplification"] = pt.differenceAmplification;
        denoising["uncertaintyFloorLog10"] = pt.uncertaintyFloorLog10;

        ObjectMember(pathTracing, "sharc")["enabled"] = pt.sharc;
        ObjectMember(pathTracing, "transparency")["pathTraced"] = pt.pathTracedTransparency;
        pathTracing["estimator"] = ToSerializedName(pt.estimator);
        // PT.1: the removed estimators' block is not carried forward from an older file.
        pathTracing.erase("caustics");

        auto& steamAudio = ObjectMember(ObjectMember(document, "audio"), "steamAudio");
        steamAudio["enabled"] = settings.audio.steamAudio;
        steamAudio["rayTracer"] = std::string(NameOf(kSteamAudioRayTracers, settings.audio.steamAudioRayTracer));
        steamAudio["reflectionBounces"] = settings.audio.steamAudioReflectionBounces;

        return document.dump(4) + "\n";
    }

    bool Save(const std::filesystem::path& path, LoadedProjectSettings& loaded, ProjectSettings settings,
        std::string& errorMessage)
    {
        errorMessage.clear();

        if(loaded.IsReadOnly())
        {
            errorMessage = std::string("ProjectSettings.json is read-only this session (") +
                PersonalSettingsFile::Describe(loaded.status) + "); it was not changed.";
            return false;
        }

        ValidateProjectSettings(settings);
        const std::string contents = Serialize(settings, loaded.document);

        // Preserves a malformed original as .invalid, then replaces the file atomically.
        if(!PersonalSettingsFile::Save(path, loaded.status, contents, errorMessage))
        {
            return false;
        }

        loaded.settings = settings;
        loaded.status = PersonalSettingsFile::Status::Loaded;
        loaded.warnings.clear();
        loaded.document = nlohmann::json::parse(contents);
        return true;
    }
}
