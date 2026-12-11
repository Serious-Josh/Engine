#pragma once

#include "Math/Vector3.h"
#include "Renderer/AirField.h"
#include "Renderer/Buffer.h"
#include "Renderer/ComputePipeline.h"
#include "Renderer/Wind/WindSway.h"

#include <array>
#include <cstdint>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

class DescriptorHeap;
class ShaderLibrary;
class UploadBuffer;

// Foliage wind (build/wind/RC_Brief.md step 1): AIR's simulated wind at the wind groups' crowns (WindAirSample.hlsl),
// recorded on the AIR list right after the solver (so the async compute split is unchanged) and read back to the CPU two
// frames later, when the same frame slot comes round again. Nothing is recorded while AIR is off: the springs read the
// ambient wind.
class WindAirSampler
{
    public:
    // At most this many crowns a frame (the first ones; the rest read the ambient wind).
    static constexpr std::uint32_t MaximumPoints = 4096;

    bool Initialize(ID3D12Device* device, DescriptorHeap& descriptorHeap, ShaderLibrary& shaderLibrary);
    void Shutdown();

    // The samples this frame slot took two frames ago, for the groups of that revision (empty if none).
    void Collect(std::uint32_t frameIndex, std::uint64_t& groupRevision, std::vector<WindSway::AirSample>& samples);

    // Samples `field` at `crowns` into this frame slot's readback. `list` may be the compute queue's.
    void Record(ID3D12GraphicsCommandList* list, DescriptorHeap& descriptorHeap, UploadBuffer& uploadBuffer,
        std::uint32_t frameIndex, const AirFieldBinding& field, const std::vector<Vector3>& crowns,
        std::uint64_t groupRevision);

    private:
    struct Slot
    {
        Buffer results;
        Microsoft::WRL::ComPtr<ID3D12Resource> readback;
        std::uint32_t count = 0;
        std::uint64_t groupRevision = 0;
        bool pending = false;
    };

    ComputePipeline m_pipeline;
    std::array<Slot, 2> m_slots;
    bool m_initialized = false;
    bool m_failed = false;
};
