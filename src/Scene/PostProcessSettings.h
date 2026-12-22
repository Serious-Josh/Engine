#pragma once

#include "Math/Matrix4.h"
#include "Math/Vector3.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>

// Post processing (build/postfx/Post_Processing_Design.md). Josh, 2026-12-22 (L1 revised): every post effect is OFF by default in
// every project; each one is opted into by the project (Project Settings > Rendering > Post Processing, the project's base look),
// a level's Look, a Post Volume, or a camera's lens. With everything off the image is exactly the image without post processing.
//
// Where settings live (design §10, L2):
//   CameraLens      - the camera's own optics and sensor (CameraComponent::lens): depth of field, motion blur's shutter angle, chromatic
//                     aberration, vignette, distortion, grain, lens dirt. They follow the camera between levels.
//   PostLook        - the look of a place: bloom, sun glare, halation, sun ghosts, the color grade. The project has a base look, a
//                     level may have its own (SceneDocument::postLook), and Post Volumes override parts of it where the camera is.
//   PostVolumeComponent - a box or sphere (the object's unit box / unit sphere under its transform) that blends its overridden groups
//                     of PostLook over the look outside it.

enum class LensFocusMode : std::uint32_t
{
    // A thin lens: sensor size, focal length from the field of view, the exposure's aperture and the focus distance.
    PhysicalLens = 0,
    // Hand-set distance ranges: blurred nearer than nearBlurEnd, sharp between nearSharpStart and farSharpEnd, blurred beyond
    // farBlurStart, at most maximumBlur.
    ArtistRanges = 1
};

enum class MotionBlurStyle : std::uint32_t
{
    // A real shutter: the object smears over its travel during the exposure, so its leading edge is see-through too.
    TrueShutter = 0,
    // The object stays solid where it is now; only a streak behind it, fading out over its travel.
    Trail = 1
};

struct CameraLens
{
    static constexpr float MinimumSensorMillimeters = 1.0f;
    static constexpr float MaximumSensorMillimeters = 100.0f;
    static constexpr std::uint32_t MinimumBlades = 3;
    static constexpr std::uint32_t MaximumBlades = 16;
    static constexpr float MinimumFocusDistance = 0.01f;
    static constexpr float MaximumFocusDistance = 100000.0f;
    static constexpr float MaximumArtistBlur = 5.0f;
    static constexpr float MaximumShutterAngle = 360.0f;
    static constexpr float MinimumShutterAngle = 1.0f;

    // The sensor (millimetres; full frame 36 x 24). The focal length follows from it and the vertical field of view.
    float sensorWidth = 36.0f;
    float sensorHeight = 24.0f;
    // The aperture's blades: the bokeh's shape and the sun glare's diffraction star (2 x blades spikes for odd counts).
    std::uint32_t bladeCount = 9;
    float bladeRotation = 0.0f;

    // Depth of field (D1, D2: off by default per camera).
    bool depthOfField = false;
    LensFocusMode focusMode = LensFocusMode::PhysicalLens;
    float focusDistance = 10.0f;
    // Focus follows a small depth probe at the centre of the image, smoothed at autofocusSpeed (1/s).
    bool autofocus = false;
    float autofocusSpeed = 4.0f;
    float nearBlurEnd = 0.5f;
    float nearSharpStart = 2.0f;
    float farSharpEnd = 10.0f;
    float farBlurStart = 30.0f;
    // Artist ranges: the largest blur, as a percentage of the image height.
    float maximumBlur = 1.0f;

    // Per-object motion blur (MB0-MB4): moving objects smear along their own travel over the shutter (360 degrees = one frame).
    bool motionBlur = false;
    float shutterAngle = 360.0f;
    MotionBlurStyle motionBlurStyle = MotionBlurStyle::TrueShutter;

    // Lateral chromatic aberration: per-channel radial scale, 0 at the centre (amount: percent of the half diagonal at the corner).
    bool chromaticAberration = false;
    float chromaticAberrationAmount = 0.3f;
    // Vignetting: the natural cos^4 falloff of the lens plus an artistic darkening toward the corners (amount 0-1).
    bool vignette = false;
    float vignetteAmount = 0.3f;
    // Barrel (positive) or pincushion (negative) distortion; the image is overscanned while it is on (F2: off by default).
    bool distortion = false;
    float distortionAmount = 0.05f;
    // Sensor grain in linear light before the tone curve (F1): amount 0-1, size in output pixels; with isoLink the camera's
    // ISO scales it (ISO 100 = amount, each doubling +41%).
    bool grain = false;
    float grainAmount = 0.3f;
    float grainSize = 1.5f;
    bool grainIsoLink = false;
    // Lens dirt (B2: off): a texture multiplied with the wide bloom, so dirt shows only where bright light reaches the lens.
    bool lensDirt = false;
    std::string lensDirtTexture;
    float lensDirtIntensity = 1.0f;

    bool operator==(const CameraLens&) const = default;
};

// The scene-referred grade (G1): applied after the exposure, before GT7 / AgX, baked into a 3D LUT. Neutral by default.
struct PostGrade
{
    static constexpr float MinimumTemperature = 1500.0f;
    static constexpr float MaximumTemperature = 15000.0f;

    // White balance: the scene white the image is balanced from (Kelvin) and a green-magenta tint (-1..1), Bradford in LMS.
    float temperature = 6500.0f;
    float tint = 0.0f;
    // EV, on top of the camera's exposure.
    float exposure = 0.0f;
    // Log contrast around mid-grey (0.18).
    float contrast = 1.0f;
    // ICtCp chroma scaling (hue-preserving); vibrance raises low-chroma colors more than saturated ones.
    float saturation = 1.0f;
    float vibrance = 0.0f;
    // ASC CDL per channel: slope (gain), offset (lift, in log-ish units of mid-grey) and power (gamma).
    std::array<float, 3> lift{0.0f, 0.0f, 0.0f};
    std::array<float, 3> gamma{1.0f, 1.0f, 1.0f};
    std::array<float, 3> gain{1.0f, 1.0f, 1.0f};
    // Channel mixer rows (output red, green, blue from input RGB).
    std::array<float, 3> mixRed{1.0f, 0.0f, 0.0f};
    std::array<float, 3> mixGreen{0.0f, 1.0f, 0.0f};
    std::array<float, 3> mixBlue{0.0f, 0.0f, 1.0f};
    // A .cube LUT made in DaVinci Resolve against Engine's exported log frame (project-relative path; levels and the project base
    // only), applied after the controls above with this strength.
    std::string lut;
    float lutStrength = 1.0f;

    bool operator==(const PostGrade&) const = default;
};

struct PostLook
{
    // Energy-conserving bloom (B1): lerp(image, bloom, strength); no threshold.
    bool bloom = false;
    float bloomStrength = 0.04f;
    // Scales the weights of the wide levels (1 = a lens-like point spread; larger = hazier).
    float bloomSpread = 1.0f;
    // The sun's diffraction star, drawn where the sun is and scaled by how much of its disc is visible.
    bool glare = false;
    float glareStrength = 1.0f;
    // Film halation: a red-orange glow around bright edges (B2: off).
    bool halation = false;
    float halationAmount = 0.5f;
    std::array<float, 3> halationTint{1.0f, 0.3f, 0.08f};
    // Sun lens-flare ghosts along the line through the image centre (B2: off).
    bool ghosts = false;
    float ghostStrength = 0.5f;
    // The color grade.
    bool grading = false;
    PostGrade grade;

    bool operator==(const PostLook&) const = default;
};

enum class PostVolumeShape : std::uint32_t
{
    // The object's unit box ([-0.5, 0.5] per axis) under its transform.
    Box = 0,
    // The object's unit sphere (radius 0.5) under its transform.
    Sphere = 1
};

struct PostVolumeComponent
{
    static constexpr float MaximumBlendDistance = 1000.0f;

    bool enabled = true;
    PostVolumeShape shape = PostVolumeShape::Box;
    // Metres outside the shape over which its influence fades in.
    float blendDistance = 1.0f;
    // Higher priority volumes apply after (over) lower ones.
    std::int32_t priority = 0;
    float weight = 1.0f;
    // Which groups of the look this volume overrides.
    bool overrideBloom = false;
    bool overrideGlare = false;
    bool overrideHalation = false;
    bool overrideGhosts = false;
    bool overrideGrading = false;
    PostLook look;

    bool operator==(const PostVolumeComponent&) const = default;
};

// PP3: an object's rendering options. Motion blur (MB4): every moving or deforming object blurs; an object can opt out (a
// first-person weapon, a HUD-like prop, a vehicle's interior the camera rides in). Without the component everything is on.
struct RenderOptionsComponent
{
    bool motionBlur = true;

    bool operator==(const RenderOptionsComponent&) const = default;
};

// Project Settings > Rendering > Post Processing (rendering.postProcessing). The project's base look (all effects off by default)
// and the quality of the expensive passes.
enum class ProjectPostQuality : std::uint32_t
{
    // Motion blur 16 samples, depth of field 64.
    Medium = 0,
    // Motion blur 24 samples, depth of field 96 (P1: quality first).
    High = 1
};

struct PostProcessingRenderingSettings
{
    PostLook look;
    ProjectPostQuality quality = ProjectPostQuality::High;

    bool operator==(const PostProcessingRenderingSettings&) const = default;
};

namespace PostProcessSettings
{
    inline bool Finite(float value)
    {
        return std::isfinite(value);
    }

    namespace Detail
    {
        inline bool Fail(std::string* error, const char* message)
        {
            if(error)
            {
                *error = message;
            }

            return false;
        }

        inline bool Within(float value, float minimum, float maximum)
        {
            return std::isfinite(value) && value >= minimum && value <= maximum;
        }

        inline bool Finite3(const std::array<float, 3>& value, float minimum, float maximum)
        {
            return Within(value[0], minimum, maximum) && Within(value[1], minimum, maximum) && Within(value[2], minimum, maximum);
        }
    }

    inline bool ValidateLens(const CameraLens& lens, std::string* error = nullptr)
    {
        if(!Detail::Within(lens.sensorWidth, CameraLens::MinimumSensorMillimeters, CameraLens::MaximumSensorMillimeters) ||
            !Detail::Within(lens.sensorHeight, CameraLens::MinimumSensorMillimeters, CameraLens::MaximumSensorMillimeters))
        {
            return Detail::Fail(error, "Lens sensor size must be between 1 and 100 mm.");
        }

        if(lens.bladeCount < CameraLens::MinimumBlades || lens.bladeCount > CameraLens::MaximumBlades)
        {
            return Detail::Fail(error, "Lens blade count must be between 3 and 16.");
        }

        if(!Detail::Within(lens.bladeRotation, -7.0f, 7.0f))
        {
            return Detail::Fail(error, "Lens blade rotation must be within one turn.");
        }

        if(static_cast<std::uint32_t>(lens.focusMode) > static_cast<std::uint32_t>(LensFocusMode::ArtistRanges))
        {
            return Detail::Fail(error, "Lens focus mode must be Physical Lens or Artist Ranges.");
        }

        if(!Detail::Within(lens.focusDistance, CameraLens::MinimumFocusDistance, CameraLens::MaximumFocusDistance))
        {
            return Detail::Fail(error, "Lens focus distance must be between 0.01 and 100000 m.");
        }

        if(!Detail::Within(lens.autofocusSpeed, 0.0f, 100.0f))
        {
            return Detail::Fail(error, "Lens autofocus speed must be between 0 and 100 per second.");
        }

        const float limit = CameraLens::MaximumFocusDistance;

        if(!Detail::Within(lens.nearBlurEnd, 0.0f, limit) || !Detail::Within(lens.nearSharpStart, lens.nearBlurEnd, limit) ||
            !Detail::Within(lens.farSharpEnd, lens.nearSharpStart, limit) || !Detail::Within(lens.farBlurStart, lens.farSharpEnd, limit))
        {
            return Detail::Fail(error, "Lens artist ranges must be in order: near blur end <= sharp start <= sharp end <= far blur start.");
        }

        if(!Detail::Within(lens.maximumBlur, 0.0f, CameraLens::MaximumArtistBlur))
        {
            return Detail::Fail(error, "Lens maximum blur must be between 0 and 5% of the image height.");
        }

        if(!Detail::Within(lens.shutterAngle, CameraLens::MinimumShutterAngle, CameraLens::MaximumShutterAngle))
        {
            return Detail::Fail(error, "Lens shutter angle must be between 1 and 360 degrees.");
        }

        if(static_cast<std::uint32_t>(lens.motionBlurStyle) > static_cast<std::uint32_t>(MotionBlurStyle::Trail))
        {
            return Detail::Fail(error, "Lens motion blur style must be True Shutter or Trail.");
        }

        if(!Detail::Within(lens.chromaticAberrationAmount, 0.0f, 5.0f))
        {
            return Detail::Fail(error, "Chromatic aberration must be between 0 and 5%.");
        }

        if(!Detail::Within(lens.vignetteAmount, 0.0f, 1.0f))
        {
            return Detail::Fail(error, "Vignette amount must be between 0 and 1.");
        }

        if(!Detail::Within(lens.distortionAmount, -0.5f, 0.5f))
        {
            return Detail::Fail(error, "Lens distortion must be between -0.5 and 0.5.");
        }

        if(!Detail::Within(lens.grainAmount, 0.0f, 2.0f) || !Detail::Within(lens.grainSize, 0.5f, 8.0f))
        {
            return Detail::Fail(error, "Grain amount must be between 0 and 2 and grain size between 0.5 and 8 pixels.");
        }

        if(!Detail::Within(lens.lensDirtIntensity, 0.0f, 100.0f))
        {
            return Detail::Fail(error, "Lens dirt intensity must be between 0 and 100.");
        }

        return true;
    }

    inline bool ValidateGrade(const PostGrade& grade, std::string* error = nullptr)
    {
        if(!Detail::Within(grade.temperature, PostGrade::MinimumTemperature, PostGrade::MaximumTemperature))
        {
            return Detail::Fail(error, "Grade temperature must be between 1500 and 15000 K.");
        }

        if(!Detail::Within(grade.tint, -1.0f, 1.0f) || !Detail::Within(grade.exposure, -10.0f, 10.0f) || !Detail::Within(grade.contrast, 0.0f, 4.0f) ||
            !Detail::Within(grade.saturation, 0.0f, 4.0f) || !Detail::Within(grade.vibrance, -1.0f, 1.0f))
        {
            return Detail::Fail(error, "Grade tint (-1..1), exposure (-10..10 EV), contrast, saturation (0..4) or vibrance (-1..1) is out of range.");
        }

        if(!Detail::Finite3(grade.lift, -1.0f, 1.0f) || !Detail::Finite3(grade.gamma, 0.1f, 10.0f) || !Detail::Finite3(grade.gain, 0.0f, 10.0f))
        {
            return Detail::Fail(error, "Grade lift (-1..1), gamma (0.1..10) or gain (0..10) is out of range.");
        }

        if(!Detail::Finite3(grade.mixRed, -4.0f, 4.0f) || !Detail::Finite3(grade.mixGreen, -4.0f, 4.0f) || !Detail::Finite3(grade.mixBlue, -4.0f, 4.0f))
        {
            return Detail::Fail(error, "Grade channel mixer values must be between -4 and 4.");
        }

        if(!Detail::Within(grade.lutStrength, 0.0f, 1.0f))
        {
            return Detail::Fail(error, "Grade LUT strength must be between 0 and 1.");
        }

        if(grade.lut.size() > 1024)
        {
            return Detail::Fail(error, "Grade LUT path is too long.");
        }

        return true;
    }

    inline bool ValidateLook(const PostLook& look, std::string* error = nullptr)
    {
        if(!Detail::Within(look.bloomStrength, 0.0f, 1.0f) || !Detail::Within(look.bloomSpread, 0.0f, 4.0f))
        {
            return Detail::Fail(error, "Bloom strength must be between 0 and 1 and spread between 0 and 4.");
        }

        if(!Detail::Within(look.glareStrength, 0.0f, 10.0f) || !Detail::Within(look.ghostStrength, 0.0f, 10.0f))
        {
            return Detail::Fail(error, "Glare and ghost strength must be between 0 and 10.");
        }

        if(!Detail::Within(look.halationAmount, 0.0f, 4.0f) || !Detail::Finite3(look.halationTint, 0.0f, 1.0f))
        {
            return Detail::Fail(error, "Halation amount must be between 0 and 4 and its tint between 0 and 1.");
        }

        return ValidateGrade(look.grade, error);
    }

    inline bool ValidateVolume(const PostVolumeComponent& volume, std::string* error = nullptr)
    {
        if(static_cast<std::uint32_t>(volume.shape) > static_cast<std::uint32_t>(PostVolumeShape::Sphere))
        {
            return Detail::Fail(error, "Post Volume shape must be Box or Sphere.");
        }

        if(!Detail::Within(volume.blendDistance, 0.0f, PostVolumeComponent::MaximumBlendDistance))
        {
            return Detail::Fail(error, "Post Volume blend distance must be between 0 and 1000 m.");
        }

        if(!Detail::Within(volume.weight, 0.0f, 1.0f))
        {
            return Detail::Fail(error, "Post Volume weight must be between 0 and 1.");
        }

        return ValidateLook(volume.look, error);
    }


    // Whether any group of the look is on.
    inline bool AnyLookEffect(const PostLook& look)
    {
        return look.bloom || look.glare || look.halation || look.ghosts || look.grading;
    }

    // Whether any effect of the lens is on.
    inline bool AnyLensEffect(const CameraLens& lens)
    {
        return lens.depthOfField || lens.motionBlur || lens.chromaticAberration || lens.vignette || lens.distortion || lens.grain ||
            lens.lensDirt;
    }

    // Volume influence at a point: 1 inside, fading to 0 over blendDistance outside (in world metres), times the weight.
    // `worldFromObject` maps the unit shape to the world; `objectFromWorld` is its inverse.
    struct VolumeInstance
    {
        PostVolumeComponent volume;
        // Matrix4 convention (world = worldFromObject * local).
        Matrix4 worldFromObject = Matrix4::Identity();
        Matrix4 objectFromWorld = Matrix4::Identity();
    };

    float VolumeInfluence(const VolumeInstance& instance, const Vector3& point);

    // The look at `point`: `base` with each volume's overridden groups blended over it in ascending priority (ties in list order).
    // Booleans blend as amounts: an off group counts as strength 0, the blended group is on when its blended amount is non-zero.
    PostLook BlendLook(const PostLook& base, const VolumeInstance* volumes, std::size_t count, const Vector3& point);

    // Lerp of two grades (for volumes); the LUT stays the first's.
    PostGrade BlendGrade(const PostGrade& from, const PostGrade& to, float weight);
}
