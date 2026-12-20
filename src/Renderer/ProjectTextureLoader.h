#pragma once
#include "Renderer/Texture.h"
#include <filesystem>
#include <string>
#include <vector>
#include <cstddef>
#include <cstdint>
#include <wrl/client.h>

class ResourceUploader;
class DescriptorHeap;
class CopyUploadRing;

enum class ProjectTextureInterpretation
{
    SRGBColor,
    LinearData,
    NormalMap,
    // Masked materials: one-channel opacity (alpha, else greyscale red) with coverage-preserving mips, BC4 where the size
    // allows (R8 otherwise). Renderer/OpacityTexturePreparation.h.
    Opacity,
    // M-13: single-channel data read from .r (roughness, metallic, AO, height). Linear like LinearData; its own value so
    // the automatic import compression (T3) can pick BC4 instead of BC1. Appended so cooked values 0-3 keep their meaning.
    ScalarData,
    // Layer maps: linear data in up to four channels, alpha included (the Layers and Anisotropy maps). Automatic import
    // compression BC7. Appended, so cooked values 0-4 keep their meaning.
    PackedData,
    // Layer maps: sRGB colour with linear data in alpha (the Specular map). Automatic import compression BC7.
    SRGBColorAlpha
};

// Whether a texture's alpha channel is sampled as data, so block compression must keep it.
inline bool TextureInterpretationUsesAlpha(ProjectTextureInterpretation interpretation)
{
    return interpretation == ProjectTextureInterpretation::PackedData ||
        interpretation == ProjectTextureInterpretation::SRGBColorAlpha;
}

// Whether a texture samples as sRGB unless its import settings say otherwise.
inline bool TextureInterpretationIsSRGB(ProjectTextureInterpretation interpretation)
{
    return interpretation == ProjectTextureInterpretation::SRGBColor ||
        interpretation == ProjectTextureInterpretation::SRGBColorAlpha;
}

enum class TextureEncodeEffort : std::uint8_t;

// Streaming phase 1 (p1-04): the levels of a mip chain a request needs, from firstMip to the coarsest. A block-compressed DDS
// (a project file or a Cache/Textures entry) reads only those levels from disk; any other source decodes whole and keeps them.
struct TextureMipRange
{
    unsigned int firstMip = 0;
    // Start at the texture's residency floor (TextureResidencyFloor) instead of firstMip: the coarse levels that always stay
    // resident, for a first load that refines later. Only where those levels can be read alone; a source that decodes whole
    // keeps its whole chain, so it is not decoded again to refine.
    bool fromResidencyFloor = false;

    bool Whole() const noexcept
    {
        return firstMip == 0 && !fromResidencyFloor;
    }
    bool operator==(const TextureMipRange&) const = default;
};

// The coarsest level that may be a texture's top: at least 256 texels on its longer side and, for a block-compressed format,
// a multiple of four on both. 0 for a texture that is never reduced.
unsigned int TextureResidencyFloor(unsigned int width, unsigned int height, unsigned int mips, DXGI_FORMAT format);

// What a preparation read from disk, and what it reads without a range (diagnostics).
struct TextureReadReport
{
    std::uint64_t bytesRead = 0;
    std::uint64_t wholeBytes = 0;
};

// M-13 import compression context for PNG/JPG/TGA/BMP/PSD/GIF sources (assets/TextureImportSettings.h). Without it, or
// with an empty project root, sources load uncompressed exactly as before.
struct ProjectTextureImportContext
{
    std::filesystem::path projectRoot; // Cache/Textures lives under it.
    std::string sourceDigest;          // Content digest of the source (cache key); empty disables the cache.
    TextureEncodeEffort effort{};      // Fast (Editor) by default; Best for Build Game.
    bool persistAutoAssignment = true; // T3: write the first-use choice into the .meta sidecar.
    TextureMipRange range;             // p1-04: the levels wanted; the cache always stores the whole chain.
    TextureReadReport* report = nullptr;
};

// Owned CPU image. Offsets refer only to pixels, never to decoder storage.
struct PreparedProjectTexture
{
    struct Subresource
    {
        size_t offset = 0;
        size_t rowPitch = 0;
        size_t slicePitch = 0;
    };
    // The whole chain's level 0, whatever part of it `subresources` holds.
    unsigned int width = 0;
    unsigned int height = 0;
    // p1-04: the level subresources[0] is (TextureMipRange). The whole chain has firstMip + subresources.size() levels.
    unsigned int firstMip = 0;
    DXGI_FORMAT resourceFormat = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT srvFormat = DXGI_FORMAT_UNKNOWN;

    ProjectTextureInterpretation interpretation = ProjectTextureInterpretation::LinearData;

    std::vector<unsigned char> pixels;

    std::vector<Subresource> subresources; // One entry per mip; single 2D image.
};

// Path must already be resolved/containment-validated by the project resolver.
// Decode/mip preparation only: no device, descriptors, submission or fence waits.
// Failure preserves the previous output.
bool PrepareProjectTexture(const std::filesystem::path& path, ProjectTextureInterpretation interpretation,
    PreparedProjectTexture& prepared, std::string* errorMessage = nullptr);
bool PrepareProjectTexture(const std::filesystem::path& path, ProjectTextureInterpretation interpretation,
    const ProjectTextureImportContext& import, PreparedProjectTexture& prepared, std::string* errorMessage = nullptr);

// Drops the levels above `range` from a whole chain (p1-04). Throws when the chain has no level there.
void KeepTextureMipRange(PreparedProjectTexture& image, const TextureMipRange& range);

// Validates prepared layout before GPU allocation. Uses the existing checked synchronous uploader.
// Destination must be empty; failure never replaces a live texture or its retained descriptors.
bool UploadPreparedProjectTexture(ID3D12Device* device, ResourceUploader& uploader, DescriptorHeap& heap,
    const PreparedProjectTexture& prepared, Texture& texture, std::string* errorMessage = nullptr);

// Load an already resolver-validated path. Success proves upload completion;
// caller owns the texture, its transitions, and checked retirement.
bool LoadProjectTexture(
    ID3D12Device* device,
    ResourceUploader& uploader,
    DescriptorHeap& heap,
    const std::filesystem::path& path,
    ProjectTextureInterpretation interpretation,
    Texture& texture,
    std::string* errorMessage,
    const ProjectTextureImportContext* import = nullptr); // M-13: null loads without import settings.

// Unpublished, Renderer-owned upload. No independent command queue or submission.
class PreparedTextureUpload
{
public:
    enum class State { Queued, Recorded, Submitted, Ready, Rejected, Cancelled, Uncertain };
    enum class RecordResult { Recorded, Deferred, Rejected };
    // Memory expansion phase E: a texture made from another one's coarser mips (a mip-streaming shrink). Record creates the new
    // texture (width x height, mips levels) and copies the source's levels firstMip.. into it on the frame list, GPU to GPU;
    // the lease keeps the source alive until the copies complete. sourceState is the source's state (restored after).
    struct GpuMipCopy
    {
        Texture::Dependency source;
        D3D12_RESOURCE_STATES sourceState = D3D12_RESOURCE_STATE_COMMON;
        unsigned int firstMip = 0;
        unsigned int width = 0;
        unsigned int height = 0;
        unsigned int mips = 0;
        DXGI_FORMAT resourceFormat = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT srvFormat = DXGI_FORMAT_UNKNOWN;
    };
    explicit PreparedTextureUpload(GpuMipCopy copy);
    bool IsGpuMipCopy() const noexcept
    {
        return m_gpuCopy.source != nullptr;
    }
    // Bytes the GPU copies (phase E diagnostics and per-frame budget).
    size_t GpuCopyBytes() const noexcept
    {
        return m_gpuCopyBytes;
    }
    explicit PreparedTextureUpload(const PreparedProjectTexture& prepared);
    // S0.8A: shares the immutable prepared data instead of copying it (the copy was ~3.5 ms of main-thread time per 4K
    // texture). The lease is released once Record has written the staging buffer, as the copy was.
    // Memory expansion phase E: firstMip > 0 uploads only the levels from firstMip on (a mip-streaming grow; that level is the
    // texture's top). It counts in the whole chain and is at least the prepared firstMip (p1-04).
    explicit PreparedTextureUpload(std::shared_ptr<const PreparedProjectTexture> prepared, unsigned int firstMip = 0);
    ~PreparedTextureUpload();
    PreparedTextureUpload(const PreparedTextureUpload&) = delete;
    PreparedTextureUpload& operator=(const PreparedTextureUpload&) = delete;
    // Memory expansion phase C: with `copyCommands` and `ring`, the copies go on the copy queue's list from ring staging (the
    // texture's activation stays on `commands`, the frame list). The upload then reports Submitted until the copies complete
    // (PollCopy) and a later frame list has transitioned the texture to its shader-resource state (RecordCopyFinish): Ready
    // follows that frame's fence as for a frame-queue upload.
    RecordResult Record(ID3D12Device* device, DescriptorHeap& heap, ID3D12GraphicsCommandList* commands,
        std::uint64_t generation, unsigned int slot, size_t availableStaging, std::string& error,
        ID3D12GraphicsCommandList* copyCommands = nullptr, CopyUploadRing* ring = nullptr);
    // copyFence: the frame's copy submission (CommandContext::GetLastCopySubmissionFenceValue), for copy-queue recordings.
    void ConfirmSubmission(std::uint64_t generation, std::uint64_t fence, std::uint64_t copyFence = 0);
    void PollCopy(std::uint64_t completedCopyFence);
    // The copies completed: the texture waits for its transition on a frame list.
    bool NeedsCopyFinish() const noexcept
    {
        return m_copyPhase == CopyPhase::Copied && m_state == State::Submitted;
    }
    void RecordCopyFinish(ID3D12GraphicsCommandList* commands, std::uint64_t generation);
    // Bytes copied by the copy queue and not yet known complete (diagnostics: copy backlog).
    size_t CopyBacklogBytes() const noexcept
    {
        return m_copyPhase == CopyPhase::Copying ? m_uploadBytes : 0;
    }
    size_t UploadBytes() const noexcept
    {
        return m_uploadBytes;
    }
    void Discard(std::uint64_t generation);
    void MarkUncertain(std::uint64_t generation) noexcept;
    void Poll(std::uint64_t completedFence);
    void Cancel() noexcept;
    void ClearAfterGPUDrain(); // Requires checked completion AND command-list discard.
    bool Take(Texture& destination); // Ready only: never exposes an incomplete catalog texture.
    State GetState() const noexcept
    {
        return m_state;
    }

    size_t CPUBytes() const noexcept
    {
        return m_prepared ? m_prepared->pixels.size() : 0;
    }

    size_t StagingBytes() const noexcept
    {
        return m_stagingBytes;
    }

    bool CanRetire() const noexcept;
private:
    std::shared_ptr<const PreparedProjectTexture> m_prepared;

    Texture m_texture;

    Texture::Dependency m_dependency;

    Microsoft::WRL::ComPtr<ID3D12Resource> m_staging;

    size_t m_stagingBytes = 0;

    State m_state = State::Queued;

    bool m_cancelled = false;

    std::uint64_t m_generation = 0;

    unsigned int m_slot = UINT_MAX;
    std::uint64_t m_fence = 0;

    // Memory expansion phase C: a copy-queue upload's progress. Copying: recorded (Recorded) or submitted (Submitted) on the
    // copy queue; Copied: complete, waiting for (or recording, Recorded) its frame-list transition.
    enum class CopyPhase { None, Copying, Copied };
    CopyPhase m_copyPhase = CopyPhase::None;
    std::uint64_t m_copyFence = 0;
    size_t m_uploadBytes = 0;

    // Phase E GPU mip copy (IsGpuMipCopy); the source lease is dropped once the copies complete.
    GpuMipCopy m_gpuCopy;
    size_t m_gpuCopyBytes = 0;
    unsigned int m_firstMip = 0;
    RecordResult RecordGpuMipCopy(ID3D12Device* device, DescriptorHeap& heap, ID3D12GraphicsCommandList* commands,
        std::uint64_t generation, unsigned int slot, std::string& error);
};

bool ValidatePreparedProjectTexture(const PreparedProjectTexture& prepared);
