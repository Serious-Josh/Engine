#pragma once

#include "Renderer/Buffer.h"
#include "Renderer/ComputePipeline.h"
#include "Math/Matrix4.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

class DepthBuffer;
class DescriptorHeap;
class Pipeline;
class ShaderLibrary;
class UploadBuffer;

// Occlusion culling C2/C3 (2026-11-30): GPU-driven G-buffer draws with two-pass Hi-Z occlusion culling.
// Design: occlusion-culling/Occlusion_Culling_Design.md (project files); shaders: GeometryCulling.hlsl.
//
// The renderer passes the frame's frustum-visible submesh draws as candidates, sorted by bucket (one material pipeline
// and winding each). Record then:
//   1. draws, per bucket through ExecuteIndirect, the candidates whose slot was visible last frame (first pass);
//   2. builds a farthest-depth pyramid from the depth buffer those draws wrote;
//   3. tests every candidate's slot bounds against it, stores the visible slots for the next frame, and draws the ones
//      that are visible and were not drawn in the first pass (second pass).
// A slot visible this frame is always drawn, by one pass or the other, so the G-buffer has no holes. Candidates keep the
// CPU's order inside a bucket (deterministic compaction), so each run draws the same commands in the same order.
//
// The indirect command sets, in this order: vertex buffer (slot 0), index buffer, the 11 material root constants (root
// parameter 0), object constants (root CBV 2), and the indexed draw. Camera constants (root CBV 1) are set per bucket.
//
// The overlay depth prepass has its own instance, with the selection mask pipelines' commands (CommandLayout).
class GeometryCulling
{
    public:
    static constexpr std::uint32_t MaterialRootConstants = 11;
    static constexpr std::uint32_t MaximumBuckets = 64;
    static constexpr std::uint32_t MaximumHiZLevels = 16;
    static constexpr std::uint32_t FlagAlwaysVisible = 1u;
    static constexpr std::uint32_t FlagMesh = 2u;
    // The mesh pipelines' root CBV (TriangleMesh.hlsl b4).
    static constexpr std::uint32_t MeshCullRootParameter = 3;

    // Root arguments must come in increasing root parameter order (constants 0 before the CBV 2); the CBV address is two
    // 32-bit halves so the struct has no padding.
    struct Command
    {
        D3D12_VERTEX_BUFFER_VIEW vertexBuffer{};
        D3D12_INDEX_BUFFER_VIEW indexBuffer{};
        std::uint32_t rootConstants[MaterialRootConstants] = {};
        std::uint32_t objectConstants[2] = {};
        D3D12_DRAW_INDEXED_ARGUMENTS draw{};
    };

    // What a bucket's commands set (Command, or DepthCommand in the same CommandStride bytes).
    enum class CommandLayout : std::uint8_t
    {
        // Command: the G-buffer pipelines.
        Geometry,
        // DepthCommand: the selection mask pipelines, root CBV 1 for the object.
        Depth,
        // The same with the masked pipelines' two material constants (root parameter 2) before the draw.
        DepthMasked,
        // MeshCommand: the G-buffer's mesh shader pipelines.
        Mesh
    };

    // The draw's arguments follow the object constants (Depth) or the material constants (DepthMasked).
    struct DepthCommand
    {
        D3D12_VERTEX_BUFFER_VIEW vertexBuffer{};
        D3D12_INDEX_BUFFER_VIEW indexBuffer{};
        std::uint32_t objectConstants[2] = {};
        std::uint32_t arguments[16] = {};
    };

    struct MeshCommand
    {
        std::uint32_t rootConstants[MaterialRootConstants] = {};
        // Set for the second pass.
        std::uint32_t drawnInFirstPass = 0;
        std::uint32_t objectConstants[2] = {};
        D3D12_DISPATCH_MESH_ARGUMENTS draw{};
        std::uint32_t padding[9] = {};
    };

    struct Candidate
    {
        Command command;
        std::uint32_t slot = 0;
        std::uint32_t flags = 0;
        std::uint32_t padding0[2] = {};
        float boundsMin[3] = {};
        std::uint32_t padding1 = 0;
        float boundsMax[3] = {};
        std::uint32_t padding2 = 0;
        std::uint32_t padding3[2] = {};
    };

    static constexpr std::uint32_t CommandStride = 104;
    static constexpr std::uint32_t CandidateStride = 160;
    static_assert(sizeof(Command) == CommandStride, "GeometryCulling.hlsl CommandDwords");
    static_assert(sizeof(DepthCommand) == CommandStride, "a DepthCommand fills a candidate's Command");
    static_assert(sizeof(MeshCommand) == CommandStride && offsetof(MeshCommand, drawnInFirstPass) == 44, "GeometryCulling.hlsl MeshDrawnOffset");
    static_assert(sizeof(Candidate) == CandidateStride, "GeometryCulling.hlsl CandidateStride");
    static_assert(offsetof(Candidate, slot) == 104 && offsetof(Candidate, boundsMin) == 120 &&
        offsetof(Candidate, boundsMax) == 136, "GeometryCulling.hlsl offsets");

    struct Bucket
    {
        const Pipeline* pipeline = nullptr;
        bool mirrored = false;
        std::uint32_t first = 0;
        std::uint32_t count = 0;
        CommandLayout layout = CommandLayout::Geometry;
    };

    // Counters of a recorded frame, read back when its frame slot comes round again (two frames later).
    struct Statistics
    {
        std::uint64_t frameSerial = 0;
        std::uint32_t candidates = 0;
        std::uint32_t buckets = 0;
        std::uint32_t firstPass = 0;
        std::uint32_t secondPass = 0;
        std::uint32_t triangles = 0;
        bool valid = false;
    };

    struct FrameInput
    {
        const std::vector<Candidate>* candidates = nullptr;
        const std::vector<Bucket>* buckets = nullptr;
        // The rasterization view-projection the depth buffer is drawn with.
        Matrix4 viewProjection;
        D3D12_GPU_VIRTUAL_ADDRESS cameraConstants = 0;
        std::uint32_t cameraRootParameter = 1;
        // One past the largest slot index of any candidate.
        std::uint32_t slotCount = 0;
        unsigned int frameSlot = 0;
        std::uint64_t frameSerial = 0;
        std::uint32_t triangles = 0;
    };

    GeometryCulling() = default;
    GeometryCulling(const GeometryCulling&) = delete;
    GeometryCulling& operator=(const GeometryCulling&) = delete;

    // Fills a candidate's command for a Depth bucket, or with materialConstants (two values) for a DepthMasked one.
    static void SetDepthCommand(Candidate& candidate, const D3D12_VERTEX_BUFFER_VIEW& vertexBuffer,
        const D3D12_INDEX_BUFFER_VIEW& indexBuffer, D3D12_GPU_VIRTUAL_ADDRESS objectConstants,
        const std::uint32_t* materialConstants, const D3D12_DRAW_INDEXED_ARGUMENTS& draw);

    // Creates the compute pipelines; buffers are created on first use. False keeps the CPU draw path.
    bool Initialize(ID3D12Device* device, ShaderLibrary& shaders, DescriptorHeap& resourceHeap);
    void Shutdown();
    // Close-range displacement: the farthest-depth pyramid of this frame's first pass, for culling later in the same
    // geometry pass (DisplacementPass). Valid only after Record ran for `frameSerial`; the buffer is in UNORDERED_ACCESS.
    struct PyramidView
    {
        std::uint32_t bufferIndex = 0;
        std::uint32_t levelCount = 0;
        std::uint32_t size[2] = {};
        std::uint32_t levels[MaximumHiZLevels][4] = {};
        Matrix4 viewProjection;
    };
    bool GetCurrentPyramid(std::uint64_t frameSerial, PyramidView& view) const
    {
        if(!m_previousHizValid || m_previousHizSerial != frameSerial || !m_previousHiz.GetResource())
        {
            return false;
        }

        view.bufferIndex = m_previousHiz.GetUAVDescriptorIndex();
        view.levelCount = m_hizLevelCount;
        view.size[0] = m_previousDepthSize[0];
        view.size[1] = m_previousDepthSize[1];
        std::memcpy(view.levels, m_hizLevels, sizeof(m_hizLevels));
        view.viewProjection = m_previousHizViewProjection;
        return true;
    }

    bool IsInitialized() const noexcept
    {
        return m_initialized;
    }

    // At the start of a frame slot's recording (its previous submission has completed): the counters it recorded.
    void ReadStatistics(unsigned int frameSlot);
    const Statistics& GetLastStatistics() const noexcept
    {
        return m_lastStatistics;
    }

    // Records both passes inside the open geometry pass (render targets bound, viewport and descriptor heaps set). The
    // depth buffer is moved to a shader-read state for the pyramid and back to DEPTH_WRITE. False (logged) when nothing
    // was recorded; the caller then draws the candidates itself.
    bool Record(ID3D12GraphicsCommandList* commandList, ID3D12Device* device, UploadBuffer& upload,
        DescriptorHeap& resourceHeap, DepthBuffer& depth, const FrameInput& input);

    private:
    struct CullConstants
    {
        Matrix4 viewProjection;
        std::uint32_t candidateCount = 0;
        std::uint32_t frameStamp = 0;
        std::uint32_t cullPass = 0;
        std::uint32_t bucketCount = 0;
        std::uint32_t capacity = 0;
        std::uint32_t hizLevelCount = 0;
        std::uint32_t depthWidth = 0;
        std::uint32_t depthHeight = 0;
        std::uint32_t commandBufferIndex = 0;
        std::uint32_t countBufferIndex = 0;
        std::uint32_t flagBufferIndex = 0;
        std::uint32_t historyBufferIndex = 0;
        std::uint32_t hizBufferIndex = 0;
        std::uint32_t depthIndex = 0;
        std::uint32_t hizLevel = 0;
        std::uint32_t maximumBuckets = MaximumBuckets;
        std::uint32_t hizLevels[MaximumHiZLevels][4] = {};
        std::uint32_t buckets[MaximumBuckets][4] = {};
    };

    // TriangleMesh.hlsl ClusterCullConstants.
    struct MeshCullConstants
    {
        Matrix4 viewProjection;
        Matrix4 previousViewProjection;
        std::uint32_t hizIndex = 0;
        std::uint32_t previousHizIndex = 0;
        std::uint32_t hizLevelCount = 0;
        std::uint32_t secondPass = 0;
        std::uint32_t hizSize[2] = {};
        std::uint32_t previousHizValid = 0;
        std::uint32_t padding = 0;
        std::uint32_t hizLevels[MaximumHiZLevels][4] = {};
    };

    struct SignatureEntry
    {
        CommandLayout layout = CommandLayout::Geometry;
        Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature;
        Microsoft::WRL::ComPtr<ID3D12CommandSignature> signature;
        std::uint64_t lastUsedSerial = 0;
    };

    bool EnsureCapacity(ID3D12Device* device, DescriptorHeap& resourceHeap, std::uint32_t candidates,
        std::uint32_t slots, std::uint32_t width, std::uint32_t height, std::uint64_t frameSerial);
    ID3D12CommandSignature* SignatureFor(ID3D12Device* device, ID3D12RootSignature* rootSignature, CommandLayout layout,
        std::uint64_t frameSerial);
    static void UavBarrier(ID3D12GraphicsCommandList* commandList, ID3D12Resource* resource);

    bool m_initialized = false;
    ComputePipeline m_testFirst;
    ComputePipeline m_testSecond;
    ComputePipeline m_compact;
    ComputePipeline m_hizFirst;
    ComputePipeline m_hizDown;

    Buffer m_commands;
    Buffer m_counts;
    Buffer m_flags;
    Buffer m_history;
    Buffer m_hiz;
    // Last frame's pyramid, for mesh shader draws.
    Buffer m_previousHiz;
    Matrix4 m_previousHizViewProjection;
    std::uint64_t m_previousHizSerial = 0;
    bool m_previousHizValid = false;
    std::uint32_t m_previousDepthSize[2] = {};
    std::uint32_t m_candidateCapacity = 0;
    std::uint32_t m_slotCapacity = 0;
    std::uint32_t m_hizWidth = 0;
    std::uint32_t m_hizHeight = 0;
    std::uint32_t m_hizLevelCount = 0;
    std::uint32_t m_hizLevels[MaximumHiZLevels][4] = {};
    std::uint32_t m_hizFloats = 0;
    // Buffers replaced by a larger allocation, released once the frames that may read them have completed.
    std::vector<Buffer> m_retired;
    std::vector<std::uint64_t> m_retiredSerials;

    // Starts well above zero so freshly allocated history (zero or anything) rarely matches the previous stamp; a match
    // only adds a first-pass draw.
    std::uint32_t m_frameStamp = 16;

    static constexpr unsigned int ReadbackSlots = 2;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, ReadbackSlots> m_readback;
    std::array<Statistics, ReadbackSlots> m_pending{};
    Statistics m_lastStatistics{};

    std::vector<SignatureEntry> m_signatures;
};
