#pragma once

#include "Renderer/Texture.h"
#include "Renderer/ComputePipeline.h"

class GraphicsDevice;
class DescriptorHeap;
class ShaderLibrary;
class UploadBuffer;

struct NrdDiffuseResolveConstants
{
    // 1: the irradiance input is NRD REBLUR diffuse's packed output (L4), unpacked before upsampling; 0: plain irradiance.
    unsigned int inputPacked = 0;
    unsigned int outputIndex;
    unsigned int width;
    unsigned int height;

    unsigned int viewZIndex;
    float denoisingRange;
    unsigned int depthIndex;
    unsigned int normalIndex;

    unsigned int irradianceIndex;
    // The frame camera's clip planes (Matrix4::Perspective), for the depth target's view Z (R-27).
    float nearPlane;
    float farPlane;
    unsigned int padding{};
};

static_assert(sizeof(NrdDiffuseResolveConstants) == 48);

class GBuffer;

class NrdDiffuseResolvePass
{
    public:
    bool Initialize(
      GraphicsDevice& graphicsDevice,
      ShaderLibrary& shaderLibrary,
      DescriptorHeap& descriptorHeap,
      unsigned int width,
      unsigned int height);

    // M0c.2: releases the render-extent textures and their descriptors; the pipeline stays. Resize creates them again.
    // The caller guarantees the GPU no longer uses them.
    void ReleaseTextures();

    bool Resize(
        GraphicsDevice& graphicsDevice,
        DescriptorHeap& descriptorHeap,
        unsigned int width,
        unsigned int height);

    void Execute(
        ID3D12GraphicsCommandList* commandList,
        GBuffer& gBuffer,
        Texture& viewZ,
        Texture& irradiance,
        UploadBuffer& uploadBuffer,
        unsigned int width,
        unsigned int height,
        float denoisingRange,
        float nearPlane,
        float farPlane,
        bool irradiancePacked = false);

    void Shutdown();

    Texture& GetOutputTexture();
    const Texture& GetOutputTexture() const;

    private:
    bool CreateTexture(
      GraphicsDevice& graphicsDevice,
      DescriptorHeap& descriptorHeap,
      unsigned int width,
      unsigned int height);

    Texture m_outputTexture;

    ComputePipeline m_pipeline;
};
