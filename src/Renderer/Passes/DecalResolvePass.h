#pragma once

#include "Math/Matrix4.h"
#include "Math/Vector3.h"
#include "Renderer/Accumulation/AccumulationVolume.h"
#include "Renderer/Accumulation/PaintCanvasTextures.h"
#include "Renderer/Buffer.h"
#include "Renderer/ComputePipeline.h"
#include "Renderer/Decals/DecalGpuTypes.h"
#include "Renderer/Pipeline.h"
#include "Renderer/RenderTarget.h"

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

class DecalScene;
class DescriptorHeap;
class GBuffer;
class ShaderLibrary;
class UploadBuffer;

// Decal phase P0 (build/decals/Decal_System_Design.md §7.3): the decal resolve over the raster G-buffer and the GPU copies of the
// decal tables it reads.
//
// The tables (records, decal materials, world cell hash) are created on the first frame with decals and then only patched: each
// frame copies the records, material rows and hash slots that changed, so an unchanged scene uploads nothing. Execute runs
// DecalResolve.hlsl's classify-and-resolve dispatch into two scratch targets and draws the changed tiles back into the G-buffer
// (DecalResolve.hlsl). The scratch targets exist only while decals are resident, at the render resolution.
//
// Every G-buffer target is returned in the state it was found in.
class DecalResolvePass
{
public:
    struct FrameCamera
    {
        Matrix4 inverseCameraRelativeViewProjection;
        Vector3 position;
        float textureMipBias = 0.0f;
    };

    // Phase P2: what the resolve may write beyond the G-buffer, and the ray tracing scene its height-blend ray reads.
    struct FrameOutputs
    {
        // The emission target's UAV, cleared this frame (UsesEmission), or 0xFFFFFFFF.
        std::uint32_t emissionIndex = 0xFFFFFFFFu;
        // Materials author emission in nits; the emission target holds it at this render scale.
        float emissionRenderScale = 1.0f;
        // The top-level acceleration structure (0: none) and its instance records' SRV.
        D3D12_GPU_VIRTUAL_ADDRESS topLevel = 0;
        std::uint32_t instanceDataIndex = 0xFFFFFFFFu;
        // Phase P4: the Editor's Decals (1) or Accumulation (2) Draw Mode; 0 draws normally.
        std::uint32_t drawMode = 0;
        // Phase P4: the vertex color target's SRV for accumulation routes, or 0xFFFFFFFF.
        std::uint32_t vertexColorIndex = 0xFFFFFFFFu;
    };

    // The heaps hold the tables' views and the scratch targets' views.
    bool Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary, DescriptorHeap& resourceHeap, DescriptorHeap& rtvHeap);
    bool IsInitialized() const
    {
        return m_resolve.GetRootSignature() != nullptr && m_writeBack.IsInitialized() && m_drawSignature != nullptr;
    }

    // After the GPU finished with everything: frees every resource (pipelines included).
    void Shutdown();
    // After the GPU finished with them: frees the tables and scratch targets (no decals resident), keeping the pipelines.
    void ReleaseResources();

    // Copies what changed in the decal set and the decal material table. materials: every row (row = index); dirtyMaterialRows
    // sorted and unique, or every row after the table was replaced. Creates the tables on first use.
    bool Upload(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer, DecalScene& scene,
        std::span<const GPUDecalMaterial> materials, std::span<const std::uint32_t> dirtyMaterialRows,
        std::uint64_t lastSubmissionFence, std::uint64_t completedFence);

    // The resolve and write-back. G-buffer targets must be shader-readable (EndGeometryPass); records nothing and returns false
    // without tables or pipelines.
    bool Execute(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer, GBuffer& gBuffer,
        const DecalScene& scene, const FrameCamera& camera, const FrameOutputs& outputs, std::uint32_t materialTableIndex,
        std::uint64_t lastSubmissionFence, std::uint64_t completedFence);

    // Phase P2: whether some visible decal's material emits, changes the specular weight, or blends by height (Upload keeps
    // these current, rechecking only when the visible set or the material rows change).
    bool UsesEmission() const
    {
        return m_usesEmission;
    }

    bool UsesSpecular() const
    {
        return m_usesSpecular;
    }

    bool UsesHeightBlend() const
    {
        return m_usesHeightBlend;
    }

    // Phase P2: the SurfaceExtras target's SRV (RGBA8: x the specular weight multiplier, 1 where no decal dulls; y-w spare)
    // after this frame's Execute wrote it, else 0xFFFFFFFF.
    std::uint32_t GetExtrasIndex() const
    {
        return m_extrasWritten && m_extras ? m_extras->GetSRVIndex() : 0xFFFFFFFFu;
    }

    // Decal phase P1: the descriptor index of the one-element GPUDecalFrame buffer the ray-traced tiers read, valid after this
    // frame's Upload succeeded; 0xFFFFFFFF without tables.
    std::uint32_t GetFrameIndex() const
    {
        return m_frame.GetResource() ? m_frame.GetDescriptorIndex() : 0xFFFFFFFFu;
    }

    // Bytes the tables and scratch targets hold (0 without decals).
    std::uint64_t ResidentBytes() const;

    // Phase P4: the accumulation volume, created with the first brick (EnsureAccumulation); its tables join the decal frame
    // element, and the resolve runs while it holds bricks even without decals.
    bool EnsureAccumulation(ShaderLibrary& shaderLibrary);
    AccumulationVolume& Accumulation()
    {
        return m_accumulation;
    }

    const AccumulationVolume& Accumulation() const
    {
        return m_accumulation;
    }

    // Paint canvases (2026-12-23): the canvas tiles' textures; Upload records their copies and lists their decals.
    PaintCanvasTextures& Canvases()
    {
        return m_canvases;
    }

    // Decals or accumulation bricks are resident, or a material routes vertex colors to accumulation amounts: the frame's
    // uploads and the resolve have work.
    bool HasWork(const DecalScene& scene) const;
    void SetVertexAmounts(bool used)
    {
        m_vertexAmounts = used;
    }

private:
    struct RetiredTarget
    {
        std::unique_ptr<RenderTarget> target;
        std::uint64_t fence = 0;
    };

    struct RetiredBuffer
    {
        Buffer buffer;
        std::uint64_t fence = 0;
    };

    bool EnsureTables(ID3D12Device* device);
    bool EnsureScratch(ID3D12Device* device, unsigned int width, unsigned int height, std::uint64_t lastSubmissionFence);
    void AssumeDecayed(std::uint64_t lastSubmissionFence);
    void CollectRetired(std::uint64_t completedFence);
    // Copies `count` elements of `stride` bytes from `source` at the given sorted, unique indices, as runs of neighbours.
    bool CopyRuns(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer, Buffer& destination, const void* source,
        std::size_t stride, std::span<const std::uint32_t> indices);
    // Copies the frame element when it changed (the decal count or the hash's longest probe moved).
    bool UploadFrame(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer, const DecalScene& scene);
    // Phase P2: which optional channels the visible decals' materials use (UsesEmission and the rest).
    void CountChannelUse(const DecalScene& scene, std::span<const GPUDecalMaterial> materials);
    // Phase P2: the SurfaceExtras target at the render resolution while UsesSpecular, retired when not.
    bool EnsureExtras(ID3D12Device* device, unsigned int width, unsigned int height, std::uint64_t lastSubmissionFence);

    ID3D12Device* m_device = nullptr;
    DescriptorHeap* m_resourceHeap = nullptr;
    DescriptorHeap* m_rtvHeap = nullptr;
    ComputePipeline m_resolve;
    Pipeline m_writeBack;
    ID3D12CommandSignature* m_drawSignature = nullptr;
    AccumulationVolume m_accumulation;
    PaintCanvasTextures m_canvases;
    bool m_vertexAmounts = false;

    Buffer m_records;
    Buffer m_materials;
    Buffer m_cells;
    Buffer m_dynamicCells;
    Buffer m_frame;
    GPUDecalFrame m_uploadedFrame;
    Buffer m_tileList;
    Buffer m_tileArguments;
    std::uint32_t m_tileCapacity = 0;
    std::unique_ptr<RenderTarget> m_scratchMaterial;
    std::unique_ptr<RenderTarget> m_scratchSurface;
    std::unique_ptr<RenderTarget> m_scratchOcclusion;
    std::unique_ptr<RenderTarget> m_extras;
    bool m_extrasWritten = false;
    bool m_usesEmission = false;
    bool m_usesSpecular = false;
    bool m_usesHeightBlend = false;
    std::uint64_t m_countedVisibleVersion = UINT64_MAX;
    std::vector<RetiredTarget> m_retiredTargets;
    std::vector<RetiredBuffer> m_retiredBuffers;
    std::uint64_t m_tablesSubmission = UINT64_MAX;
    // Material rows copied so far; rows past it are new and copied whole.
    std::uint32_t m_materialRowsUploaded = 0;
};
