#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// M5 (opacity micromaps): the NVIDIA OMM SDK's GPU baker (compute-only), executed on Engine's own D3D12 objects. The SDK
// (omm-lib.dll, loaded at run time from the executable's directory) describes its pipelines and, per bake, a chain of
// dispatches; this class creates the root signatures and pipelines, binds each dispatch's resources from its own
// shader-visible descriptor heap, tracks the states of the buffers it owns, and copies the outputs to readback memory.
//
// One bake: one masked submesh's triangle range of one mesh with one opacity texture, 4-state, automatic subdivision
// level by texel density (dynamicSubdivisionScale texels per micro-triangle edge), capped at maxSubdivisionLevel. The
// SDK's alpha test is "texel > alphaCutoff is opaque", sampled with the runtime sampler Engine's alpha test emulates
// (bilinear, wrap, mip 0). Inputs are read in the states they are in (the mesh buffers and the texture must include
// NON_PIXEL_SHADER_RESOURCE); the baker never transitions a resource it does not own.
//
// Bakes are recorded into a command list the caller owns and submits on the direct queue. BeginList resets the descriptor
// heap and the global constant memory, so the caller must not begin a new list before the previous one completed.
class OpacityMicromapBaker
{
public:
    // The OMM SDK's 8-byte per-micromap description (identical to NVAPI's and D3D12's): data offset, level, format.
    struct MicromapDesc
    {
        std::uint32_t byteOffset = 0;
        std::uint16_t subdivisionLevel = 0;
        std::uint16_t format = 0;
    };
    static_assert(sizeof(MicromapDesc) == 8);

    struct Input
    {
        // Positions are not read: texture coordinates at texCoordOffset in each vertexStride-byte vertex (float2).
        ID3D12Resource* vertexBuffer = nullptr;
        std::uint32_t vertexStride = 0;
        std::uint32_t texCoordOffset = 0;
        // 32-bit indices; [indexOffset, indexOffset + indexCount) is the baked range (whole triangles).
        ID3D12Resource* indexBuffer = nullptr;
        std::uint32_t indexOffset = 0;
        std::uint32_t indexCount = 0;
        // Opacity in channel 0, any format the SRV can read (BC4 included).
        ID3D12Resource* alphaTexture = nullptr;
        float alphaCutoff = 0.5f;
        std::uint32_t maxSubdivisionLevel = 9;
        float dynamicSubdivisionScale = 2.0f;
        // Upper bound of the OMM array data this bake may produce (the SDK then lets further micromaps fall back to
        // "unknown opaque", which the exact test resolves).
        std::uint32_t maxArrayBytes = 64u << 20;
    };

    // A recorded bake: its GPU outputs and readback memory, alive until Read (after the list's completion).
    struct Job
    {
        // GPU outputs and the global constants: alive until the list completed.
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> resources;
        Microsoft::WRL::ComPtr<ID3D12Resource> readback;

        // Readback layout: post-dispatch info, descs, indices, array data.
        std::uint64_t postOffset = 0;
        std::uint64_t postBytes = 0;
        std::uint64_t descOffset = 0;
        std::uint64_t descBytes = 0;
        std::uint64_t indexOffset = 0;
        std::uint64_t indexBytes = 0;
        std::uint64_t arrayOffset = 0;
        std::uint64_t arrayBytes = 0;
        std::uint32_t triangleCount = 0;
    };

    struct Result
    {
        std::vector<std::uint8_t> arrayData;
        std::vector<MicromapDesc> descs;
        // One per triangle of the range: >= 0 an index into descs, < 0 an SDK special index (-1 transparent, -2 opaque,
        // -3/-4 unknown).
        std::vector<std::int32_t> indices;
        // SDK statistics: micro-triangles opaque, transparent and unknown.
        std::uint64_t opaqueMicroTriangles = 0;
        std::uint64_t transparentMicroTriangles = 0;
        std::uint64_t unknownMicroTriangles = 0;
    };

    OpacityMicromapBaker();
    ~OpacityMicromapBaker();
    OpacityMicromapBaker(const OpacityMicromapBaker&) = delete;
    OpacityMicromapBaker& operator=(const OpacityMicromapBaker&) = delete;

    // Loads omm-lib.dll and creates the SDK pipelines. False (with a reason) when the SDK is not compiled in, the DLL is
    // missing or another version, or a pipeline cannot be created; the caller then keeps the exact alpha test.
    bool Initialize(ID3D12Device* device, std::string& reason);
    // After every list that recorded a bake completed.
    void Shutdown();
    bool IsAvailable() const;
    // "1.10.0" while available.
    std::string GetVersion() const;

    // Starts a list: binds the baker's descriptor heap and releases memory retired by the previous list.
    void BeginList(ID3D12GraphicsCommandList* commandList);
    // Records one bake (and the copy of its outputs to readback memory). The caller rebinds its own descriptor heaps
    // afterwards if the list records anything else.
    std::unique_ptr<Job> Record(ID3D12GraphicsCommandList* commandList, const Input& input, std::string& error);
    // After the list completed: the bake's outputs.
    static bool Read(Job& job, Result& result, std::string& error);

private:
    struct State;
    std::unique_ptr<State> m_state;
};
