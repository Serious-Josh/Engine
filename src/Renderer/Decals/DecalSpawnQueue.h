#pragma once

#include "Renderer/Buffer.h"

#include <array>
#include <cstdint>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

class DescriptorHeap;

// One runtime decal a GPU pass asks for (DecalSpawnQueue.hlsli writes the same 48 bytes): where it lands, the surface normal it
// projects along, the spawn template Engine registered (Engine::RegisterDecalSpawnTemplate), its size (metres across), its turn
// about the normal (radians) and a factor on the template's lifetime.
struct GPUDecalSpawnRequest
{
    float position[3] = {};
    std::uint32_t templateID = 0;
    float normal[3] = {};
    float size = 0.0f;
    float rotation = 0.0f;
    float lifetimeScale = 1.0f;
    std::uint32_t reserved[2] = {};
};
static_assert(sizeof(GPUDecalSpawnRequest) == 48);

// Decal phase P4 (the brief's P3 item: a GPU spawn append queue for runtime decals). GPU passes (impacts, particles landing)
// append spawn requests to a 256-entry buffer; each frame's requests are copied to a readback slot and, once the GPU has passed
// that frame, handed to Engine, which spawns them as runtime decals of the level holding each position. Appends past 256 in a
// frame are counted and dropped. Nothing is created and nothing is recorded until a pass asks for the queue (Activate).
class DecalSpawnQueue
{
public:
    static constexpr std::uint32_t Capacity = 256;
    // The append counter (and padding to 16 bytes), then the requests.
    static constexpr std::uint32_t HeaderBytes = 16;
    static constexpr std::uint32_t QueueBytes = HeaderBytes + Capacity * sizeof(GPUDecalSpawnRequest);

    // Creates the queue on first use; false when it cannot be created.
    bool Activate(ID3D12Device* device, DescriptorHeap& resourceHeap);
    bool IsActive() const
    {
        return m_ready;
    }

    void Shutdown();

    // The raw UAV the appending passes write (DecalSpawnAppend's queueIndex).
    std::uint32_t UavIndex() const
    {
        return m_queue.GetUAVDescriptorIndex();
    }

    // Frame order: EndFrame copies the requests appended since the last frame's EndFrame to the frame's readback slot and empties
    // the queue (BeginFrame empties it once, before the first frame); MarkSubmitted tags the slot with the frame's fence; Poll
    // reads slots the GPU has finished.
    void BeginFrame(ID3D12GraphicsCommandList* commandList);
    void EndFrame(ID3D12GraphicsCommandList* commandList, unsigned int frameIndex);
    void MarkSubmitted(unsigned int frameIndex, std::uint64_t fence);
    void Poll(std::uint64_t completedFence);

    // The requests read back since the last call (oldest frame first), and how many appends were dropped past the cap.
    void Take(std::vector<GPUDecalSpawnRequest>& requests, std::uint32_t& overflowed);

    // Verification: the queue buffer.
    ID3D12Resource* GetResource() const
    {
        return m_queue.GetResource();
    }

private:
    struct Slot
    {
        Microsoft::WRL::ComPtr<ID3D12Resource> readback;
        std::uint64_t fence = 0;
        bool recorded = false;
    };

    void Reset(ID3D12GraphicsCommandList* commandList);

    Buffer m_queue;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_zero;
    std::array<Slot, 3> m_slots;
    bool m_ready = false;
    bool m_begun = false;
    bool m_needsReset = true;
    std::vector<GPUDecalSpawnRequest> m_requests;
    std::uint32_t m_overflowed = 0;
};
