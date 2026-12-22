#pragma once

#include "Math/Matrix4.h"
#include "Math/Vector3.h"
#include "Renderer/ComputePipeline.h"
#include "Renderer/RenderTarget.h"

#include <d3d12.h>

#include <cstdint>
#include <vector>

class DepthBuffer;
class DescriptorHeap;
class ShaderLibrary;
class UploadBuffer;

// Post processing PP3: per-object true-shutter motion blur (PostMotionBlur.hlsl; design §0, §7). Owned by PostProcessing, which
// runs it after depth of field and before the exposure meter. Its targets exist only while motion blur runs:
//   velocity  RGBA16F output extent (moving velocity, camera velocity), tiles and neighbourhood RG16F per 16x16 tile,
//   output    the blurred image (the color's format), history the previous frame's pre-blur image (MB3; ~40 MiB at 3440x1440).
class MotionBlur
{
public:
    // What the renderer knows about the frame (all at the post spot, after reconstruction).
    struct Inputs
    {
        // G-buffer at the render extent.
        std::uint32_t motionIndex = 0;
        std::uint32_t identityIndex = 0;
        std::uint32_t renderDepthIndex = 0;
        unsigned int renderWidth = 0;
        unsigned int renderHeight = 0;
        // The jittered render view-projection (the G-buffer depth's), the unjittered current and previous ones.
        Matrix4 jitteredViewProjection;
        Matrix4 viewProjection;
        Matrix4 previousViewProjection;
        Vector3 cameraPosition{0.0f, 0.0f, 0.0f};
        float nearPlane = 0.1f;
        float farPlane = 1000.0f;
        // A changed count (a camera cut) drops the history.
        std::uint64_t cameraCutCount = 0;
        float shutterAngle = 360.0f;
        // Trail style: moving objects stay solid, the streak only behind them (else a true shutter).
        bool trail = false;
        std::uint32_t sampleCount = 24;
        // Sorted render slots that never blur (Render Options), or null.
        const std::vector<std::uint32_t>* exclusions = nullptr;
        std::uint64_t frameNumber = 0;
    };

    void Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary, DescriptorHeap& rtvHeap, DescriptorHeap& resourceHeap);
    void Release();
    void Shutdown();

    // Blurs `color` into the output; returns it (nullptr when motion blur cannot run: the frame continues unblurred).
    RenderTarget* Record(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer, RenderTarget& color, DepthBuffer& depth,
        const Inputs& inputs);

    static constexpr unsigned int Tile = 16;
    // The longest blur, in output pixels at a 1440-pixel-high output (scaled with the height): 4 tiles of reach.
    static constexpr float MaximumLengthAt1440 = 64.0f;

private:
    bool EnsurePipelines();
    bool EnsureTargets(const RenderTarget& color);

    ID3D12Device* m_device = nullptr;
    ShaderLibrary* m_shaderLibrary = nullptr;
    DescriptorHeap* m_rtvHeap = nullptr;
    DescriptorHeap* m_resourceHeap = nullptr;
    bool m_pipelinesTried = false;
    bool m_pipelinesReady = false;
    ComputePipeline m_velocityPipeline;
    ComputePipeline m_neighborPipeline;
    ComputePipeline m_gatherPipeline;
    RenderTarget m_velocity;
    RenderTarget m_tiles;
    RenderTarget m_neighbors;
    RenderTarget m_output;
    RenderTarget m_history;
    unsigned int m_width = 0;
    unsigned int m_height = 0;
    DXGI_FORMAT m_format = DXGI_FORMAT_UNKNOWN;
    // The history holds the previous frame's pre-blur image when the last Record was the previous frame, same camera cut.
    bool m_historyValid = false;
    std::uint64_t m_historyFrame = 0;
    std::uint64_t m_historyCut = 0;
    std::vector<std::uint32_t> m_exclusionWords;
};
