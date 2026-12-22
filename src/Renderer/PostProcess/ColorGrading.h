#pragma once

#include "Renderer/ColorSpace.h"
#include "Scene/PostProcessSettings.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// Post processing PP2 (build/postfx/Post_Processing_Design.md §6, G1, G2): the scene-referred color grade. The grade's controls are
// baked on the CPU into a 65^3 LUT that the tone map reads after the exposure multiply and before GT7/AgX, so one grade serves SDR
// and HDR output. The LUT is indexed and stores its values through Engine's log shaper (below), so it covers 28 stops around
// mid-grey and an identity interpolates exactly; it is stored as RGBA16 UNORM (shaper-encoded: 0.0004-stop steps). The LUT works in
// Rec.2020 whatever the working space (the tone map converts around it).
//
// Order (Resolve-like), in linear Rec.2020 whatever the working space:
//   white balance (Bradford from the temperature/tint white to D65) -> exposure offset -> contrast around mid-grey (log)
//   -> saturation and vibrance (ICtCp chroma, hue-preserving) -> lift/gamma/gain (ASC CDL) -> channel mixer
//   -> the .cube LUT (in the shaper domain, Engine log / Rec.2020 primaries), blended by its strength.
//
// DaVinci Resolve round trip: "Export grading frame" writes the current frame, exposed, as a 16-bit TIFF in the shaper domain plus an
// identity .cube; a LUT graded on it in Resolve and exported as .cube applies here exactly as Resolve showed it.
namespace ColorGrading
{
    // 65^3 (2.2 MiB): the same GPU cost as 33^3 and ~4x more accurate where saturation bends colors near the gamut edge. The tone
    // map's read (PostToneMap.hlsli) assumes this size.
    constexpr std::uint32_t LutSize = 65;

    // The shaper: s = log2(x + m) - log2(m) normalised over [m, mid-grey x 2^14]: 0 at black, 1 at 2949 (exposed linear).
    constexpr float ShaperToe = 0.18f / 4096.0f;
    constexpr float ShaperMaximum = 0.18f * 16384.0f;
    float ShaperEncode(float linear);
    float ShaperDecode(float encoded);

    // A 3D LUT from a .cube file (size^3 RGB, red fastest), on the input domain [domainMin, domainMax].
    struct CubeLut
    {
        std::uint32_t size = 0;
        float domainMin[3] = {0.0f, 0.0f, 0.0f};
        float domainMax[3] = {1.0f, 1.0f, 1.0f};
        std::vector<float> rgb;

        bool Valid() const noexcept
        {
            return size >= 2 && rgb.size() == std::size_t(size) * size * size * 3;
        }
    };

    // .cube (Adobe/Resolve): LUT_3D_SIZE, DOMAIN_MIN/MAX, TITLE and comments; 1D LUTs are refused.
    bool ParseCube(const std::string& text, CubeLut& lut, std::string& error);
    bool LoadCube(const std::filesystem::path& path, CubeLut& lut, std::string& error);
    std::string WriteCube(const CubeLut& lut, const std::string& title);
    CubeLut IdentityCube(std::uint32_t size);
    // Trilinear lookup (the input clamped to the domain).
    void SampleCube(const CubeLut& lut, const float* input, float* output);

    // Whether the grade changes nothing (the tone map then skips it: identical image).
    bool IsNeutral(const PostGrade& grade);

    // One color through the grade: exposed linear in the working space -> graded exposed linear in the working space. `cube`: the
    // grade's .cube (nullptr: none or unreadable). ApplyRec2020: the same in linear Rec.2020 (the grade's own space).
    void Apply(const PostGrade& grade, const CubeLut* cube, WorkingColorSpace space, const float* input, float* output);
    void ApplyRec2020(const PostGrade& grade, const CubeLut* cube, const float* input, float* output);
    void ToRec2020(WorkingColorSpace space, const float* input, float* output);
    void FromRec2020(WorkingColorSpace space, const float* input, float* output);

    // The LUT: LutSize^3 texels, RGBA (red fastest, alpha 1), each the shaper-encoded grade of the shaper-decoded texel centre, as
    // 16-bit unsigned normalized values; in and out in Rec.2020 (the tone map converts from and back to the working space, so colors
    // outside Rec.709 keep their negative Rec.709 values), the same LUT for either working space.
    std::vector<std::uint16_t> BakeLut(const PostGrade& grade, const CubeLut* cube);

    // The grading frame: `rgba` (width x height, RGBA float, exposed linear in the working space) to Rec.2020 shaper-encoded 16-bit
    // RGB TIFF, beside an identity .cube of the same name.
    bool WriteGradingFrame(const std::filesystem::path& tiffPath, const float* rgba, std::uint32_t width, std::uint32_t height,
        WorkingColorSpace space, std::string& error);
}
