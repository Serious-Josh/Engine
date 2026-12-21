#pragma once

#include "Renderer/Buffer.h"
#include "Renderer/Decals/DecalLights.h"
#include "Renderer/ShaderData.h"

#include <cstdint>
#include <deque>
#include <span>
#include <string>
#include <vector>

class ComputePipeline;
class DescriptorHeap;
class Scene;
class UploadBuffer;
struct ID3D12Device;
struct ID3D12GraphicsCommandList;

// Emissive mesh lights (2026-12-05, NeonCity noise thread): every visible object with an emissive material becomes one light
// the path tracer samples, so emissive surfaces are found by light sampling (next-event estimation) as well as by BSDF
// bounces, combined by MIS (PathTraceLights.hlsli). Before, bounce rays alone found them: rare, very bright samples that
// Ray Reconstruction smeared into slowly boiling blotches.
//
// - On hybrid path-traced frames the renderer appends one GPULight of type 5 (SCENE_LIGHT_MESH) per mesh light after the
//   scene's Lights in the table it uploads (MeshLightFrame::lights), so the light grid, the alias tables, RTXDI's light set
//   and the walks handle them as they do Lights. Every other consumer keeps reading the scene light count.
// - The records and each light's triangle area CDF live in one GPU buffer (this class): a 16-byte header (count, range
//   scale, MIS reference area, 0), 64 bytes per light (object-to-world rows as the TLAS transform, then the
//   RayTracingInstanceData index = slot, CDF byte offset, triangle count, triangle data byte offset), then per light its
//   area CDF (4 bytes per triangle), its guide table (GuideEntries + 1 triangle indices: entry g is the first triangle whose
//   running sum exceeds g / GuideEntries of the total, the last is the last triangle) and, 16-byte aligned, its triangles
//   baked in world space (48 bytes each: vertex 0, edge 1 - 0, edge 2 - 0, the material's emission factor, zero for a
//   triangle that cannot emit). Light sampling reads only those, so a candidate point needs no instance, index, vertex or
//   material fetch; the selected point's full evaluation (texture, alpha test) reads the instance as hits do.
//   PathTraceReference.hlsl and RestirPtMeshLightCdf.hlsl read that layout.
// - Prepare collects the lights and copies the records (before the scene light table is recorded); RecordCdf builds the CDFs
//   on the GPU once the frame's instance data and materials are bound (before any path-tracing pass reads them).
// - A replaced buffer is retired with the last submitted fence and released once that fence completes.
struct MeshLightFrame
{
    std::vector<GPULight> lights;
    std::vector<std::string> ids;
    // Changes whenever any record or appended light changes (0: no mesh lights).
    std::uint64_t signature = 0;
    std::uint32_t count = 0;
    // PathTraceConstants::pathTraceMeshLights: (count << 16) | buffer SRV index, 0 without mesh lights.
    std::uint32_t packedConstant = 0;
};

class MeshLightBuffer
{
    public:
    // A point of an emissive material lights receivers within RangeScale * sqrt(emission luminance in nits) metres by light
    // sampling (BSDF hits alone beyond it); the shaders read the scale and the MIS reference area (m^2, PathTraceLights.hlsli)
    // from the buffer header (words 1 and 2), so the records' ranges and the shaders always agree.
    static constexpr float DefaultRangeScale = 1.0f;
    static constexpr float DefaultReferenceArea = 0.25f;
    // The share of light sampling's candidates mesh lights receive: their proxy power (emission x area / 2, the walks' cheap
    // weight and the light tables' probability) is scaled by this. Only the proposal changes, so the estimate stays unbiased.
    // At 1 the proxy overstated them and they took candidates from nearby Lights (NeonCity bottles view noise 0.30 -> 0.39);
    // at 0.03 bottles 0.32, other views within +-0.02 of 1 (2026-12-05).
    static constexpr double CandidatePowerScale = 0.03;
    // The shader's packing (16-bit count and descriptor index) and a bound on the CDF's size.
    static constexpr std::uint32_t MaximumLights = 0xFFFFu;
    static constexpr std::uint64_t MaximumTriangles = 1ull << 24;
    // Guide table entries per light (PATH_TRACE_MESH_LIGHT_GUIDE_ENTRIES, MESH_LIGHT_GUIDE_ENTRIES in the shaders).
    static constexpr std::uint32_t GuideEntries = 64;
    static constexpr std::uint64_t TriangleBytes = 48;

    MeshLightBuffer() = default;
    MeshLightBuffer(const MeshLightBuffer&) = delete;
    MeshLightBuffer& operator=(const MeshLightBuffer&) = delete;

    // Collects the scene's emissive objects (renderUnitsPerNit: the frame's GPU value per nit of emission) and records the
    // copy of their records, then the decal lights' (p5-emissive-lights). False, with frame empty, when there are none or they
    // cannot all be published (then the frame has no mesh or decal lights at all, so no emissive surface is weighted for a
    // light sampling that cannot take it).
    bool Prepare(ID3D12Device* device, DescriptorHeap& descriptorHeap, ID3D12GraphicsCommandList* commandList,
        UploadBuffer& upload, const Scene& scene, std::span<const DecalLight> decalLights, float renderUnitsPerNit,
        std::uint64_t lastSubmittedFence, std::uint64_t completedFence, MeshLightFrame& frame, std::string& error);


    // Builds the prepared frame's CDFs and leaves the buffer readable by compute and ray tracing. False when nothing was
    // prepared this frame or the pipeline is missing (the caller then turns the frame's mesh lights off).
    bool RecordCdf(ID3D12GraphicsCommandList* commandList, UploadBuffer& upload, const ComputePipeline& pipeline,
        std::uint32_t instanceDataIndex, std::uint32_t materialBufferIndex);

    // Development tuning (ENGINE_MESH_LIGHT_RANGE, ENGINE_MESH_LIGHT_AREA); non-positive or non-finite values keep the defaults.
    void SetTuning(float rangeScale, float referenceArea);

    void Shutdown();

    // Whether the buffer exists (memory expansion phase B: it retires with Path Tracing's resources).
    bool IsAllocated() const noexcept
    {
        return m_buffer.GetResource() != nullptr;
    }

    private:
    bool Grow(ID3D12Device* device, DescriptorHeap& descriptorHeap, std::uint64_t bytes, std::uint64_t lastSubmittedFence,
        std::string& error);

    struct RetiredBuffer
    {
        Buffer buffer;
        std::uint64_t submissionFence = 0;
    };

    Buffer m_buffer;
    std::uint64_t m_capacity = 0;
    std::deque<RetiredBuffer> m_retired;
    // Mesh lights whose records the current frame copied and whose CDFs RecordCdf has yet to build, and whether the frame
    // copied records at all (decal lights need no CDF).
    std::uint32_t m_pendingCount = 0;
    bool m_pendingUpload = false;
    float m_rangeScale = DefaultRangeScale;
    float m_referenceArea = DefaultReferenceArea;
    std::uint64_t m_pendingSignature = 0;
    // The signature of the records and CDFs the buffer holds complete (0: none), so an unchanged frame copies nothing.
    std::uint64_t m_builtSignature = 0;
    // The set last reported in the log (object and triangle counts), so a moving emitter logs nothing new.
    std::uint64_t m_loggedTriangles = 0;
    std::uint32_t m_loggedCount = 0;
    std::uint32_t m_loggedDecalCount = 0;
    std::uint32_t m_loggedDecalGroupCount = 0;
};
