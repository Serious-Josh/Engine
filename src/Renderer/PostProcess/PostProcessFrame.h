#pragma once

#include "Renderer/PostProcess/ColorGrading.h"
#include "Scene/PostProcessSettings.h"

#include <cstdint>
#include <filesystem>
#include <vector>

// Post processing (build/postfx/Post_Processing_Design.md): what one frame asks of the post chain. The Engine resolves it every
// frame (Engine::ResolvePostProcess): the project's base look or the level's, blended with the Post Volumes around the camera, the
// viewing camera's lens, and the project's quality. Default: every effect off, so the renderer records nothing for post.
struct PostProcessFrame
{
    // The Editor viewport's "Post Processing" toggle (always on during Play and in packaged games). Off: every effect is off.
    bool enabled = true;
    PostLook look;
    CameraLens lens;
    ProjectPostQuality quality = ProjectPostQuality::High;
    // The lens's dirt texture as a file (the Editor resolves the project-relative path); empty: the built-in dirt.
    std::filesystem::path lensDirtFile;
    // The grade's .cube as a file (the Editor resolves the project-relative path); empty: none.
    std::filesystem::path gradeLutFile;
    // The viewing camera's ISO (grain's ISO link) and f-number (the depth of field's aperture).
    float iso = 100.0f;
    float aperture = 4.0f;
    // PP3: render slots that never blur with motion (Render Options; sorted). Points into the scene's cache, valid for the frame.
    const std::vector<std::uint32_t>* motionBlurExclusions = nullptr;
};

// The effects one frame runs, after the frame's own conditions (diagnostic views, preparation screens) are applied.
struct PostProcessStages
{
    // Before the exposure meter, at the output extent (design §4): DoF, then motion blur.
    bool depthOfField = false;
    bool motionBlur = false;
    // After the meter: lens scattering into the bloom image.
    bool bloom = false;
    bool glare = false;
    bool halation = false;
    bool ghosts = false;
    bool lensDirt = false;
    // In the tone-map pass (ToneMapPost.hlsl).
    bool grading = false;
    bool chromaticAberration = false;
    bool vignette = false;
    bool grain = false;
    bool distortion = false;

    bool BeforeMetering() const noexcept
    {
        return depthOfField || motionBlur;
    }

    // Anything drawn into the bloom image (sun glare and ghosts need it even with bloom off).
    bool Scattering() const noexcept
    {
        return bloom || glare || halation || ghosts;
    }

    // Whether the tone-map pass needs its post variant.
    bool ToneMapExtras() const noexcept
    {
        return Scattering() || lensDirt || grading || chromaticAberration || vignette || grain || distortion;
    }

    bool Any() const noexcept
    {
        return BeforeMetering() || ToneMapExtras();
    }
};

// The stages a frame's settings ask for (no renderer conditions yet).
inline PostProcessStages ResolvePostProcessStages(const PostProcessFrame& frame)
{
    PostProcessStages stages;

    if(!frame.enabled)
    {
        return stages;
    }

    const PostLook& look = frame.look;
    const CameraLens& lens = frame.lens;
    stages.depthOfField = lens.depthOfField;
    stages.motionBlur = lens.motionBlur;
    stages.bloom = look.bloom && look.bloomStrength > 0.0f;
    stages.glare = look.glare && look.glareStrength > 0.0f;
    stages.halation = look.halation && look.halationAmount > 0.0f;
    stages.ghosts = look.ghosts && look.ghostStrength > 0.0f;
    // Without a texture the lens uses the built-in dirt.
    stages.lensDirt = lens.lensDirt && lens.lensDirtIntensity > 0.0f;
    // A neutral grade is skipped: the image stays exactly as without grading.
    stages.grading = look.grading && !ColorGrading::IsNeutral(look.grade);
    stages.chromaticAberration = lens.chromaticAberration && lens.chromaticAberrationAmount > 0.0f;
    stages.vignette = lens.vignette;
    stages.grain = lens.grain && lens.grainAmount > 0.0f;
    stages.distortion = lens.distortion && lens.distortionAmount != 0.0f;
    return stages;
}
