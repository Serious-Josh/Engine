#include "Renderer/PostProcess/ColorGrading.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>

namespace
{
    using Matrix = std::array<std::array<double, 3>, 3>;
    using Vector = std::array<double, 3>;

    Vector Transform(const Matrix& m, const Vector& v)
    {
        return {m[0][0] * v[0] + m[0][1] * v[1] + m[0][2] * v[2], m[1][0] * v[0] + m[1][1] * v[1] + m[1][2] * v[2],
            m[2][0] * v[0] + m[2][1] * v[1] + m[2][2] * v[2]};
    }

    Matrix Multiply(const Matrix& a, const Matrix& b)
    {
        Matrix result{};

        for(int r = 0; r < 3; ++r)
        {
            for(int c = 0; c < 3; ++c)
            {
                result[r][c] = a[r][0] * b[0][c] + a[r][1] * b[1][c] + a[r][2] * b[2][c];
            }
        }

        return result;
    }

    Matrix Inverse(const Matrix& m)
    {
        const double a = m[0][0], b = m[0][1], c = m[0][2], d = m[1][0], e = m[1][1], f = m[1][2], g = m[2][0], h = m[2][1],
            i = m[2][2];
        const double A = e * i - f * h, B = -(d * i - f * g), C = d * h - e * g;
        const double determinant = a * A + b * B + c * C;
        const double s = 1.0 / determinant;
        return {{{A * s, -(b * i - c * h) * s, (b * f - c * e) * s}, {B * s, (a * i - c * g) * s, -(a * f - c * d) * s},
            {C * s, -(a * h - b * g) * s, (a * e - b * d) * s}}};
    }

    Matrix FromArray(const double (&m)[3][3])
    {
        return {{{m[0][0], m[0][1], m[0][2]}, {m[1][0], m[1][1], m[1][2]}, {m[2][0], m[2][1], m[2][2]}}};
    }

    // Linear Rec.2020 (D65) to CIE XYZ (ITU-R BT.2020).
    const Matrix XyzFromRec2020 = {{{0.636958048301291, 0.144616903586208, 0.168880975164172},
        {0.262700212011267, 0.677998071518871, 0.059301716469862}, {0.0, 0.028072693049087, 1.060985057710791}}};

    const Matrix Bradford = {{{0.8951, 0.2664, -0.1614}, {-0.7502, 1.7135, 0.0367}, {0.0389, -0.0685, 1.0296}}};

    // Planckian locus in CIE 1960 uv (Krystek 1985, 1000-15000 K), offset along the locus normal by `duv` (positive: above the
    // locus, greenish), to XYZ with Y = 1.
    Vector WhiteXyz(double kelvin, double duv)
    {
        const auto locus = [](double t, double& u, double& v)
        {
            u = (0.860117757 + 1.54118254e-4 * t + 1.28641212e-7 * t * t) / (1.0 + 8.42420235e-4 * t + 7.08145163e-7 * t * t);
            v = (0.317398726 + 4.22806245e-5 * t + 4.20481691e-8 * t * t) / (1.0 - 2.89741816e-5 * t + 1.61456053e-7 * t * t);
        };
        double u, v, u1, v1;
        locus(kelvin, u, v);
        locus(kelvin + 1.0, u1, v1);
        double nu = -(v1 - v);
        double nv = u1 - u;
        const double length = std::sqrt(nu * nu + nv * nv);

        if(length > 0.0)
        {
            nu /= length;
            nv /= length;
        }

        if(nv < 0.0)
        {
            nu = -nu;
            nv = -nv;
        }

        u += nu * duv;
        v += nv * duv;
        const double x = 3.0 * u / (2.0 * u - 8.0 * v + 4.0);
        const double y = 2.0 * v / (2.0 * u - 8.0 * v + 4.0);
        return {x / y, 1.0, (1.0 - x - y) / y};
    }

    // The white balance as one Rec.2020 matrix: Bradford from the grade's white (temperature, tint) to the white at 6500 K with no
    // tint, so the default grade is exactly neutral. A warm white (low Kelvin) is balanced away: the image turns cooler, as a camera's
    // white balance setting (Lightroom's convention).
    Matrix WhiteBalance(float temperature, float tint)
    {
        const Vector source = Transform(Bradford, WhiteXyz(temperature, tint * 0.02));
        const Vector target = Transform(Bradford, WhiteXyz(6500.0, 0.0));
        const Matrix scale = {{{target[0] / source[0], 0.0, 0.0}, {0.0, target[1] / source[1], 0.0}, {0.0, 0.0, target[2] / source[2]}}};
        const Matrix xyz = Multiply(Inverse(Bradford), Multiply(scale, Bradford));
        return Multiply(Inverse(XyzFromRec2020), Multiply(xyz, XyzFromRec2020));
    }

    // ICtCp (ITU-T T.302) with 1.0 = 100 cd/m^2, as GT7's (ToneMap.hlsl).
    constexpr double PqM1 = 0.1593017578125, PqM2 = 78.84375, PqC1 = 0.8359375, PqC2 = 18.8515625, PqC3 = 18.6875;

    double PqEncode(double linear)
    {
        const double y = (std::max)(linear * 100.0 / 10000.0, 0.0);
        const double ym = std::pow(y, PqM1);
        return std::pow((PqC1 + PqC2 * ym) / (1.0 + PqC3 * ym), PqM2);
    }

    double PqDecode(double encoded)
    {
        const double np = std::pow(std::clamp(encoded, 0.0, 1.0), 1.0 / PqM2);
        const double l = (std::max)(np - PqC1, 0.0) / (PqC2 - PqC3 * np);
        return std::pow(l, 1.0 / PqM1) * 10000.0 / 100.0;
    }

    const Matrix LmsFromRec2020 = {{{1688.0 / 4096.0, 2146.0 / 4096.0, 262.0 / 4096.0}, {683.0 / 4096.0, 2951.0 / 4096.0, 462.0 / 4096.0},
        {99.0 / 4096.0, 309.0 / 4096.0, 3688.0 / 4096.0}}};
    const Matrix IctcpFromPq = {{{0.5, 0.5, 0.0}, {6610.0 / 4096.0, -13613.0 / 4096.0, 7003.0 / 4096.0},
        {17933.0 / 4096.0, -17390.0 / 4096.0, -543.0 / 4096.0}}};

    // Saturation and vibrance as ICtCp chroma scaling (hue and intensity kept). Colors brighter than the PQ range are scaled into it
    // and back, so their ratios are kept.
    Vector Chroma(const Vector& rgb, double saturation, double vibrance)
    {
        const double peak = (std::max)({rgb[0], rgb[1], rgb[2]});

        if(!(peak > 0.0))
        {
            return rgb;
        }

        const double fit = peak > 90.0 ? peak / 90.0 : 1.0;
        const Vector lms = Transform(LmsFromRec2020, {(std::max)(rgb[0], 0.0) / fit, (std::max)(rgb[1], 0.0) / fit,
            (std::max)(rgb[2], 0.0) / fit});
        Vector ictcp = Transform(IctcpFromPq, {PqEncode(lms[0]), PqEncode(lms[1]), PqEncode(lms[2])});
        const double chroma = std::sqrt(ictcp[1] * ictcp[1] + ictcp[2] * ictcp[2]);
        // Vibrance: up to its full effect on grey, none from a chroma of 0.15 (strongly saturated colors) on.
        const double low = std::clamp(1.0 - chroma / 0.15, 0.0, 1.0);
        const double scale = (std::max)(saturation * (1.0 + vibrance * low), 0.0);
        ictcp[1] *= scale;
        ictcp[2] *= scale;
        static const Matrix PqFromIctcp = Inverse(IctcpFromPq);
        static const Matrix Rec2020FromLms = Inverse(LmsFromRec2020);
        const Vector pq = Transform(PqFromIctcp, ictcp);
        const Vector out = Transform(Rec2020FromLms, {PqDecode(pq[0]), PqDecode(pq[1]), PqDecode(pq[2])});
        // Chroma raised past the Rec.2020 gamut is clipped at its edge (the LUT, like any grading LUT, holds no negative light).
        return {(std::max)(out[0], 0.0) * fit, (std::max)(out[1], 0.0) * fit, (std::max)(out[2], 0.0) * fit};
    }

    std::uint16_t ToUnorm16(float value)
    {
        return static_cast<std::uint16_t>(std::lround(std::clamp(value, 0.0f, 1.0f) * 65535.0f));
    }
}

namespace ColorGrading
{
    float ShaperEncode(float linear)
    {
        static const float Base = std::log2(ShaperToe);
        static const float Range = std::log2(ShaperMaximum + ShaperToe) - Base;
        return std::clamp((std::log2((std::max)(linear, 0.0f) + ShaperToe) - Base) / Range, 0.0f, 1.0f);
    }

    float ShaperDecode(float encoded)
    {
        static const float Base = std::log2(ShaperToe);
        static const float Range = std::log2(ShaperMaximum + ShaperToe) - Base;
        return (std::max)(std::exp2(Base + std::clamp(encoded, 0.0f, 1.0f) * Range) - ShaperToe, 0.0f);
    }

    bool ParseCube(const std::string& text, CubeLut& lut, std::string& error)
    {
        lut = {};
        std::istringstream stream(text);
        std::string line;
        std::size_t expected = 0;

        while(std::getline(stream, line))
        {
            if(!line.empty() && line.back() == '\r')
            {
                line.pop_back();
            }

            const std::size_t first = line.find_first_not_of(" \t");

            if(first == std::string::npos || line[first] == '#')
            {
                continue;
            }

            std::istringstream words(line.substr(first));
            std::string keyword;
            words >> keyword;

            if(keyword == "TITLE")
            {
                continue;
            }

            if(keyword == "LUT_1D_SIZE")
            {
                error = "1D LUTs are not supported (export a 3D LUT)";
                return false;
            }

            if(keyword == "LUT_3D_SIZE")
            {
                words >> lut.size;

                if(!words || lut.size < 2 || lut.size > 256)
                {
                    error = "LUT_3D_SIZE out of range";
                    return false;
                }

                expected = std::size_t(lut.size) * lut.size * lut.size;
                lut.rgb.reserve(expected * 3);
                continue;
            }

            if(keyword == "DOMAIN_MIN" || keyword == "DOMAIN_MAX")
            {
                float* target = keyword == "DOMAIN_MIN" ? lut.domainMin : lut.domainMax;
                words >> target[0] >> target[1] >> target[2];

                if(!words)
                {
                    error = keyword + " needs three numbers";
                    return false;
                }

                continue;
            }

            if(keyword == "LUT_3D_INPUT_RANGE")
            {
                float minimum = 0.0f, maximum = 1.0f;
                words >> minimum >> maximum;
                lut.domainMin[0] = lut.domainMin[1] = lut.domainMin[2] = minimum;
                lut.domainMax[0] = lut.domainMax[1] = lut.domainMax[2] = maximum;
                continue;
            }

            // A data line: three numbers.
            std::istringstream numbers(line.substr(first));
            float r, g, b;
            numbers >> r >> g >> b;

            if(!numbers || !std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b))
            {
                // Unknown keywords (Resolve writes a few) are skipped.
                if(std::isalpha(static_cast<unsigned char>(line[first])))
                {
                    continue;
                }

                error = "unreadable line: " + line.substr(first, 40);
                return false;
            }

            if(expected == 0)
            {
                error = "data before LUT_3D_SIZE";
                return false;
            }

            lut.rgb.push_back(r);
            lut.rgb.push_back(g);
            lut.rgb.push_back(b);
        }

        if(expected == 0 || lut.rgb.size() != expected * 3)
        {
            error = expected == 0 ? "no LUT_3D_SIZE" :
                "expected " + std::to_string(expected) + " entries, found " + std::to_string(lut.rgb.size() / 3);
            lut = {};
            return false;
        }

        for(int c = 0; c < 3; ++c)
        {
            if(!(lut.domainMax[c] > lut.domainMin[c]))
            {
                error = "DOMAIN_MAX must be above DOMAIN_MIN";
                lut = {};
                return false;
            }
        }

        return true;
    }

    bool LoadCube(const std::filesystem::path& path, CubeLut& lut, std::string& error)
    {
        std::ifstream file(path, std::ios::binary);

        if(!file)
        {
            error = "cannot open " + path.string();
            return false;
        }

        std::ostringstream text;
        text << file.rdbuf();
        return ParseCube(text.str(), lut, error);
    }

    std::string WriteCube(const CubeLut& lut, const std::string& title)
    {
        std::string text = "TITLE \"" + title + "\"\n";
        text += "# Engine grading LUT: input and output in Engine log (Rec.2020 primaries, ColorGrading::ShaperEncode).\n";
        text += "LUT_3D_SIZE " + std::to_string(lut.size) + "\n";
        char buffer[96];

        for(std::size_t i = 0; i < lut.rgb.size(); i += 3)
        {
            std::snprintf(buffer, sizeof(buffer), "%.6f %.6f %.6f\n", lut.rgb[i], lut.rgb[i + 1], lut.rgb[i + 2]);
            text += buffer;
        }

        return text;
    }

    CubeLut IdentityCube(std::uint32_t size)
    {
        CubeLut lut;
        lut.size = size;
        lut.rgb.resize(std::size_t(size) * size * size * 3);

        for(std::uint32_t b = 0; b < size; ++b)
        {
            for(std::uint32_t g = 0; g < size; ++g)
            {
                for(std::uint32_t r = 0; r < size; ++r)
                {
                    float* entry = &lut.rgb[((std::size_t(b) * size + g) * size + r) * 3];
                    entry[0] = float(r) / float(size - 1);
                    entry[1] = float(g) / float(size - 1);
                    entry[2] = float(b) / float(size - 1);
                }
            }
        }

        return lut;
    }

    void SampleCube(const CubeLut& lut, const float* input, float* output)
    {
        const std::uint32_t n = lut.size;
        float position[3];
        std::uint32_t base[3];
        float fraction[3];

        for(int c = 0; c < 3; ++c)
        {
            const float t = std::clamp((input[c] - lut.domainMin[c]) / (lut.domainMax[c] - lut.domainMin[c]), 0.0f, 1.0f);
            position[c] = t * float(n - 1);
            base[c] = (std::min)(std::uint32_t(position[c]), n - 2);
            fraction[c] = position[c] - float(base[c]);
        }

        output[0] = output[1] = output[2] = 0.0f;

        for(int corner = 0; corner < 8; ++corner)
        {
            const std::uint32_t r = base[0] + (corner & 1), g = base[1] + ((corner >> 1) & 1), b = base[2] + ((corner >> 2) & 1);
            const float weight = ((corner & 1) ? fraction[0] : 1.0f - fraction[0]) *
                (((corner >> 1) & 1) ? fraction[1] : 1.0f - fraction[1]) * (((corner >> 2) & 1) ? fraction[2] : 1.0f - fraction[2]);
            const float* entry = &lut.rgb[((std::size_t(b) * n + g) * n + r) * 3];

            for(int c = 0; c < 3; ++c)
            {
                output[c] += entry[c] * weight;
            }
        }
    }

    bool IsNeutral(const PostGrade& grade)
    {
        PostGrade neutral;
        neutral.lutStrength = grade.lutStrength;
        PostGrade compared = grade;

        // Without a LUT its strength does nothing.
        if(compared.lut.empty())
        {
            compared.lutStrength = neutral.lutStrength;
        }

        return compared == neutral;
    }

    void ToRec2020(WorkingColorSpace space, const float* input, float* output)
    {
        static const Matrix Convert = FromArray(ColorSpace::Rec709ToRec2020);
        const Vector out = space == WorkingColorSpace::Rec2020 ? Vector{input[0], input[1], input[2]} :
            Transform(Convert, {input[0], input[1], input[2]});

        for(int c = 0; c < 3; ++c)
        {
            output[c] = float(out[c]);
        }
    }

    void FromRec2020(WorkingColorSpace space, const float* input, float* output)
    {
        static const Matrix Convert = FromArray(ColorSpace::Rec2020ToRec709);
        const Vector out = space == WorkingColorSpace::Rec2020 ? Vector{input[0], input[1], input[2]} :
            Transform(Convert, {input[0], input[1], input[2]});

        for(int c = 0; c < 3; ++c)
        {
            output[c] = float(out[c]);
        }
    }

    void Apply(const PostGrade& grade, const CubeLut* cube, WorkingColorSpace space, const float* input, float* output)
    {
        float rec2020[3];
        float graded[3];
        ToRec2020(space, input, rec2020);
        ApplyRec2020(grade, cube, rec2020, graded);
        FromRec2020(space, graded, output);
    }

    void ApplyRec2020(const PostGrade& grade, const CubeLut* cube, const float* input, float* output)
    {
        Vector color = {input[0], input[1], input[2]};

        // White balance, exposure.
        if(grade.temperature != 6500.0f || grade.tint != 0.0f)
        {
            color = Transform(WhiteBalance(grade.temperature, grade.tint), color);
        }

        const double exposure = std::exp2(double(grade.exposure));

        for(double& channel : color)
        {
            channel = (std::max)(channel, 0.0) * exposure;
        }

        // Contrast around mid-grey, in log: 0.18 * (x / 0.18)^contrast.
        if(grade.contrast != 1.0f)
        {
            for(double& channel : color)
            {
                channel = channel > 0.0 ? 0.18 * std::pow(channel / 0.18, double(grade.contrast)) : 0.0;
            }
        }

        if(grade.saturation != 1.0f || grade.vibrance != 0.0f)
        {
            color = Chroma(color, grade.saturation, grade.vibrance);
        }

        // ASC CDL: (x * slope + offset)^power with slope = gain, offset = lift x 0.05 (a lift of 1 raises black by a quarter of
        // mid-grey) and power = 1 / gamma (gamma above 1 brightens the mid-tones; 0 and 1 stay).
        for(int c = 0; c < 3; ++c)
        {
            double value = (std::max)(color[c] * grade.gain[c] + grade.lift[c] * 0.05, 0.0);

            if(grade.gamma[c] != 1.0f)
            {
                value = std::pow(value, 1.0 / (std::max)(double(grade.gamma[c]), 1.0e-3));
            }

            color[c] = value;
        }

        const Matrix mixer = {{{grade.mixRed[0], grade.mixRed[1], grade.mixRed[2]}, {grade.mixGreen[0], grade.mixGreen[1], grade.mixGreen[2]},
            {grade.mixBlue[0], grade.mixBlue[1], grade.mixBlue[2]}}};
        color = Transform(mixer, color);
        color = {(std::max)(color[0], 0.0), (std::max)(color[1], 0.0), (std::max)(color[2], 0.0)};

        // The .cube in Engine log (Rec.2020 primaries).
        if(cube && cube->Valid() && grade.lutStrength > 0.0f)
        {
            const float encoded[3] = {ShaperEncode(float(color[0])), ShaperEncode(float(color[1])), ShaperEncode(float(color[2]))};
            float graded[3];
            SampleCube(*cube, encoded, graded);

            for(int c = 0; c < 3; ++c)
            {
                color[c] += (double(ShaperDecode(graded[c])) - color[c]) * grade.lutStrength;
            }
        }

        for(int c = 0; c < 3; ++c)
        {
            output[c] = std::isfinite(color[c]) ? float(color[c]) : 0.0f;
        }
    }

    std::vector<std::uint16_t> BakeLut(const PostGrade& grade, const CubeLut* cube)
    {
        constexpr std::uint32_t N = LutSize;
        std::vector<std::uint16_t> texels(std::size_t(N) * N * N * 4);

        for(std::uint32_t b = 0; b < N; ++b)
        {
            for(std::uint32_t g = 0; g < N; ++g)
            {
                for(std::uint32_t r = 0; r < N; ++r)
                {
                    const float input[3] = {ShaperDecode(float(r) / float(N - 1)), ShaperDecode(float(g) / float(N - 1)),
                        ShaperDecode(float(b) / float(N - 1))};
                    float graded[3];
                    ApplyRec2020(grade, cube, input, graded);
                    std::uint16_t* texel = &texels[((std::size_t(b) * N + g) * N + r) * 4];

                    for(int c = 0; c < 3; ++c)
                    {
                        texel[c] = ToUnorm16(ShaperEncode(graded[c]));
                    }

                    texel[3] = 65535;
                }
            }
        }

        return texels;
    }

    bool WriteGradingFrame(const std::filesystem::path& tiffPath, const float* rgba, std::uint32_t width, std::uint32_t height,
        WorkingColorSpace space, std::string& error)
    {
        static const Matrix ToRec2020[2] = {FromArray(ColorSpace::Rec709ToRec2020), Matrix{{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}}};
        const Matrix& toRec2020 = ToRec2020[space == WorkingColorSpace::Rec2020 ? 1 : 0];

        // Baseline TIFF, little-endian, one uncompressed strip of 16-bit RGB.
        const std::uint32_t pixelBytes = width * height * 6;
        constexpr std::uint16_t TagCount = 10;
        const std::uint32_t ifdOffset = 8;
        const std::uint32_t bitsOffset = ifdOffset + 2 + TagCount * 12 + 4;
        const std::uint32_t dataOffset = bitsOffset + 6;
        std::vector<std::uint8_t> file(dataOffset + std::size_t(pixelBytes));
        std::size_t cursor = 0;
        const auto put16 = [&](std::uint16_t value) { file[cursor++] = std::uint8_t(value); file[cursor++] = std::uint8_t(value >> 8); };
        const auto put32 = [&](std::uint32_t value) { put16(std::uint16_t(value)); put16(std::uint16_t(value >> 16)); };
        const auto tag = [&](std::uint16_t id, std::uint16_t type, std::uint32_t count, std::uint32_t value)
        {
            put16(id);
            put16(type);
            put32(count);

            if(type == 3 && count == 1)
            {
                put16(std::uint16_t(value));
                put16(0);
            }
            else
            {
                put32(value);
            }
        };
        file[0] = 'I';
        file[1] = 'I';
        cursor = 2;
        put16(42);
        put32(ifdOffset);
        put16(TagCount);
        tag(256, 4, 1, width);
        tag(257, 4, 1, height);
        tag(258, 3, 3, bitsOffset);
        tag(259, 3, 1, 1);
        tag(262, 3, 1, 2);
        tag(273, 4, 1, dataOffset);
        tag(277, 3, 1, 3);
        tag(278, 4, 1, height);
        tag(279, 4, 1, pixelBytes);
        tag(284, 3, 1, 1);
        put32(0);
        put16(16);
        put16(16);
        put16(16);

        for(std::size_t pixel = 0; pixel < std::size_t(width) * height; ++pixel)
        {
            const float* source = rgba + pixel * 4;
            const Vector rec2020 = Transform(toRec2020, {source[0], source[1], source[2]});

            for(int c = 0; c < 3; ++c)
            {
                put16(ToUnorm16(ShaperEncode(std::isfinite(rec2020[c]) ? float(rec2020[c]) : 0.0f)));
            }
        }

        std::ofstream tiff(tiffPath, std::ios::binary);
        tiff.write(reinterpret_cast<const char*>(file.data()), std::streamsize(file.size()));

        std::filesystem::path cubePath = tiffPath;
        cubePath.replace_extension(".cube");
        std::ofstream cube(cubePath, std::ios::binary);
        // 33^3, Resolve's usual size (an identity is exact at any size; the graded LUT Resolve exports may be 33 or 65).
        cube << WriteCube(IdentityCube(33), "Engine identity (Engine log, Rec.2020)");

        if(!tiff || !cube)
        {
            error = "cannot write " + tiffPath.string() + " or its .cube";
            return false;
        }

        return true;
    }
}
