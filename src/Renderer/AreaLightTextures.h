#pragma once

#include "Renderer/Texture.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

class DescriptorHeap;
struct HDRImageData;
class UploadBuffer;
struct ID3D12Device;
struct ID3D12GraphicsCommandList;

// Area lights AL6 (2026-12-23): the source textures of the frame's Area Lights. A texture is read once from its project file
// (stb: Radiance .hdr as is; PNG, JPEG, TGA and BMP linearized), reduced to at most MaximumSize texels on its longer side,
// given a box-filtered mip chain (the prefiltered footprint reads of the LTC path, Heitz et al. 2016) and uploaded as
// RGBA16F. Its average color (the 1 x 1 mip, computed in double) normalizes emission: the panel emits texture / average
// luminance times its luminance, so the source texture never changes the light's flux, and the volumetric and glass
// approximations use the average color. A file that cannot be read is remembered (logged once) and the light is untextured.
// Textures stay resident while the renderer lives (an Area Light's texture is small and few scenes have many).
class AreaLightTextures
{
    public:
    static constexpr unsigned int MaximumSize = 1024;

    struct Entry
    {
        bool valid = false;
        std::uint32_t descriptorIndex = UINT32_MAX;
        std::uint32_t maximumMip = 0;
        // Linear working color, and its luminance (> 0 when valid).
        float average[3] = {};
        float averageLuminance = 0.0f;
        // Custom sky (Options::keepLuminance): the base level's size and Rec.709 luminance per texel (row 0 at the top), for
        // statistics the caller computes (CelestialDisk). Empty otherwise.
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::shared_ptr<const std::vector<float>> luminance;
    };

    // Custom sky SK-1 (celestial textures share this cache): what the log calls the texture, whether the entry keeps the base
    // level's luminance, and a loader used instead of reading root / relativePath (packaged games read the cooked bytes). An
    // entry with options is cached apart from one without (the key carries the label).
    struct Options
    {
        const char* label = "Area light source texture";
        bool keepLuminance = false;
        std::function<bool(HDRImageData&)> load;
    };

    AreaLightTextures() = default;
    AreaLightTextures(const AreaLightTextures&) = delete;
    AreaLightTextures& operator=(const AreaLightTextures&) = delete;

    // The texture at root / relativePath, loaded and its upload recorded on first use. An invalid entry when it cannot be read.
    const Entry& Resolve(ID3D12Device* device, DescriptorHeap& descriptorHeap, ID3D12GraphicsCommandList* commandList,
        UploadBuffer& upload, const std::filesystem::path& root, const std::string& relativePath);
    const Entry& Resolve(ID3D12Device* device, DescriptorHeap& descriptorHeap, ID3D12GraphicsCommandList* commandList,
        UploadBuffer& upload, const std::filesystem::path& root, const std::string& relativePath, const Options& options);

    // Releases every texture. Only after the renderer's GPU drain.
    void Shutdown();

    private:
    struct Slot
    {
        Entry entry;
        std::unique_ptr<Texture> texture;
        std::filesystem::file_time_type writeTime{};
    };

    std::map<std::string, Slot> m_slots;
    std::vector<std::unique_ptr<Texture>> m_retired;
    Entry m_invalid;
};
