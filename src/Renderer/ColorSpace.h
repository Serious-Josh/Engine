#pragma once

#include "Math/Vector3.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <string_view>

// The working color space (Project Settings > Rendering > General > Working color space): the RGB primaries every lighting
// value, cache and denoiser input is in. assets/Shaders/ColorSpace.hlsli is the shader side, compiled in through
// WORKING_COLOR_SPACE (ShaderCompiler adds -D WORKING_COLOR_SPACE=1 in Rec.2020 mode).
//
// Assets and authored values stay linear Rec.709 sRGB in both modes (color pickers, materials, lights, textures, HDRIs):
// the renderer converts them with WorkingFromAsset where it uploads them. Converted colors keep their luminance
// (Rec2020LuminanceWeights * Rec709ToRec2020 = Rec709LuminanceWeights to four digits), so brightness, exposure and the
// photometric units mean the same in both modes.
//
// One value holds for the whole run: Engine requests the project's setting and latches it before the scene renderer compiles a
// shader (packaged games: their cooked setting), so the CPU conversions and the compiled shaders always agree. A change in
// Project Settings takes effect on the next start. ENGINE_WORKING_COLOR_SPACE=rec709|rec2020 overrides the setting at the latch
// (A/B runs). Before the latch, and in tools and tests that never latch, Working() is the requested value (default Rec.709).
enum class WorkingColorSpace : std::uint8_t
{
    Rec709 = 0,
    Rec2020 = 1,
};

namespace ColorSpace
{
    // Row-major: output channel = row . input (ITU-R BT.2087, both D65). Every row of Rec709ToRec2020 is positive and sums
    // to 1, so Rec.709 colors in [0, 1] stay in [0, 1] and neutral colors stay neutral.
    inline constexpr double Rec709ToRec2020[3][3] = {
        {0.6274038959, 0.3292830384, 0.0433130657},
        {0.0690972894, 0.9195403951, 0.0113623156},
        {0.0163914389, 0.0880133079, 0.8955952532},
    };

    inline constexpr double Rec2020ToRec709[3][3] = {
        {1.6604910021, -0.5876411388, -0.0728498633},
        {-0.1245504745, 1.1328998971, -0.0083494226},
        {-0.0181507634, -0.1005788980, 1.1187296614},
    };

    // Relative luminance Y of linear RGB (ITU-R BT.709, BT.2020).
    inline constexpr std::array<double, 3> Rec709LuminanceWeights{0.2126, 0.7152, 0.0722};
    inline constexpr std::array<double, 3> Rec2020LuminanceWeights{0.2627, 0.6780, 0.0593};

    namespace Detail
    {
        inline std::atomic<int> requested{static_cast<int>(WorkingColorSpace::Rec709)};
        // -1: not latched.
        inline std::atomic<int> latched{-1};

        inline std::array<double, 3> Multiply(const double (&matrix)[3][3], double r, double g, double b)
        {
            return {matrix[0][0] * r + matrix[0][1] * g + matrix[0][2] * b,
                    matrix[1][0] * r + matrix[1][1] * g + matrix[1][2] * b,
                    matrix[2][0] * r + matrix[2][1] * g + matrix[2][2] * b};
        }
    }

    // "rec709" / "rec2020" (ProjectSettings.json, ENGINE_WORKING_COLOR_SPACE).
    inline const char* Name(WorkingColorSpace space)
    {
        return space == WorkingColorSpace::Rec2020 ? "rec2020" : "rec709";
    }

    inline const char* DisplayName(WorkingColorSpace space)
    {
        return space == WorkingColorSpace::Rec2020 ? "Linear Rec.2020" : "Linear Rec.709 (sRGB)";
    }

    inline bool Parse(std::string_view text, WorkingColorSpace& space)
    {
        if(text == "rec709")
        {
            space = WorkingColorSpace::Rec709;
            return true;
        }

        if(text == "rec2020")
        {
            space = WorkingColorSpace::Rec2020;
            return true;
        }

        return false;
    }

    // The project's setting (Engine at startup; RenderingConfigurationResolver on every resolve). After the latch it changes
    // only Requested(): the run keeps its latched space.
    inline void Request(WorkingColorSpace space)
    {
        Detail::requested.store(static_cast<int>(space));
    }

    inline WorkingColorSpace Requested()
    {
        return static_cast<WorkingColorSpace>(Detail::requested.load());
    }

    // Fixes the run's working space (the requested one, or ENGINE_WORKING_COLOR_SPACE). Later calls change nothing.
    inline WorkingColorSpace Latch()
    {
        int space = Detail::requested.load();

        if(const char* value = std::getenv("ENGINE_WORKING_COLOR_SPACE"))
        {
            WorkingColorSpace overridden{};

            if(Parse(value, overridden))
            {
                space = static_cast<int>(overridden);
            }
        }

        int expected = -1;
        Detail::latched.compare_exchange_strong(expected, space);
        return static_cast<WorkingColorSpace>(Detail::latched.load());
    }

    inline bool Latched()
    {
        return Detail::latched.load() >= 0;
    }

    // p2b live switch: replaces the latched space (render thread, GPU idle; Renderer::SwitchWorkingColorSpace re-creates
    // everything that depends on it). Only the Editor's live switch calls this.
    inline void Relatch(WorkingColorSpace space)
    {
        Detail::latched.store(static_cast<int>(space));
    }

    // The run's working space: the latched value, or the requested one before the latch.
    inline WorkingColorSpace Working()
    {
        const int latched = Detail::latched.load();
        return static_cast<WorkingColorSpace>(latched >= 0 ? latched : Detail::requested.load());
    }

    inline bool WorkingIsRec2020()
    {
        return Working() == WorkingColorSpace::Rec2020;
    }

    inline const std::array<double, 3>& LuminanceWeights(WorkingColorSpace space)
    {
        return space == WorkingColorSpace::Rec2020 ? Rec2020LuminanceWeights : Rec709LuminanceWeights;
    }

    inline const std::array<double, 3>& WorkingLuminanceWeights()
    {
        return LuminanceWeights(Working());
    }

    // Relative luminance of a working-space color.
    inline double WorkingLuminance(double r, double g, double b)
    {
        const std::array<double, 3>& weights = WorkingLuminanceWeights();
        return weights[0] * r + weights[1] * g + weights[2] * b;
    }

    inline double WorkingLuminance(const Vector3& color)
    {
        return WorkingLuminance(double(color.x), double(color.y), double(color.z));
    }

    inline double WorkingLuminance(const float* rgb)
    {
        return WorkingLuminance(double(rgb[0]), double(rgb[1]), double(rgb[2]));
    }

    inline double WorkingLuminance(const double* rgb)
    {
        return WorkingLuminance(rgb[0], rgb[1], rgb[2]);
    }

    // A Rec.709 asset or authored color in the given space (unchanged for Rec.709).
    inline Vector3 FromRec709(const Vector3& color, WorkingColorSpace space)
    {
        if(space != WorkingColorSpace::Rec2020)
        {
            return color;
        }

        const auto converted = Detail::Multiply(Rec709ToRec2020, color.x, color.y, color.z);
        return {float(converted[0]), float(converted[1]), float(converted[2])};
    }

    // A Rec.709 asset or authored color in the working space (unchanged in Rec.709 mode).
    inline Vector3 WorkingFromAsset(const Vector3& color)
    {
        return FromRec709(color, Working());
    }

    // In place, for float RGB triples (material rows, light records, texels).
    inline void WorkingFromAsset(float* rgb)
    {
        if(!WorkingIsRec2020())
        {
            return;
        }

        const auto converted = Detail::Multiply(Rec709ToRec2020, rgb[0], rgb[1], rgb[2]);
        rgb[0] = float(converted[0]);
        rgb[1] = float(converted[1]);
        rgb[2] = float(converted[2]);
    }

    inline void WorkingFromAsset(double* rgb)
    {
        if(!WorkingIsRec2020())
        {
            return;
        }

        const auto converted = Detail::Multiply(Rec709ToRec2020, rgb[0], rgb[1], rgb[2]);
        rgb[0] = converted[0];
        rgb[1] = converted[1];
        rgb[2] = converted[2];
    }

    // A working-space color as linear Rec.709 (unchanged in Rec.709 mode).
    inline Vector3 Rec709FromWorking(const Vector3& color)
    {
        if(!WorkingIsRec2020())
        {
            return color;
        }

        const auto converted = Detail::Multiply(Rec2020ToRec709, color.x, color.y, color.z);
        return {float(converted[0]), float(converted[1]), float(converted[2])};
    }
}
