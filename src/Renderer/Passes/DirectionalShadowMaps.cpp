#include "DirectionalShadowMaps.h"

#include "Core/Log.h"
#include "Debug/MemoryRegistry.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/Shader/ShaderLibrary.h"

#include <algorithm>
#include <cmath>
#include <string>

namespace
{
    // Depth bias in D32 units (2^-23 at depth 1) and per unit of the triangle's depth slope: keeps a lit surface from
    // shadowing itself; the sampler adds a normal offset of a texel or so on top (RayTracedShadow.hlsl).
    constexpr int CasterDepthBias = 64;
    constexpr float CasterSlopeScaledDepthBias = 2.0f;
    constexpr float CasterDepthBiasClamp = 0.0005f;
    // Practical split scheme: the weight of the logarithmic split against the uniform one.
    constexpr float SplitLogarithmicWeight = 0.8f;

    // Off-centre orthographic projection, +Z forward, depth 0 at zNear and 1 at zFar (Matrix4::Perspective's convention).
    Matrix4 OrthographicOffCenter(float left, float right, float bottom, float top, float zNear, float zFar)
    {
        Matrix4 result{};
        result.m[0][0] = 2.0f / (right - left);
        result.m[0][3] = -(right + left) / (right - left);
        result.m[1][1] = 2.0f / (top - bottom);
        result.m[1][3] = -(top + bottom) / (top - bottom);
        result.m[2][2] = 1.0f / (zFar - zNear);
        result.m[2][3] = -zNear / (zFar - zNear);
        result.m[3][3] = 1.0f;
        return result;
    }
}

bool DirectionalShadowMaps::InitializePipelines(ID3D12Device* device, ShaderLibrary& shaderLibrary,
    const VertexLayout& vertexLayout)
{
    ShutdownPipelines();

    if(!device)
    {
        return false;
    }

    for(unsigned int variant = 0; variant < VariantCount; ++variant)
    {
        const bool masked = (variant & VariantMasked) != 0u;
        Shader* vertexShader = shaderLibrary.Load({"SelectionMask.hlsl", masked ? "VSMainMasked" : "VSMain",
            ShaderStage::Vertex});
        Shader* pixelShader = shaderLibrary.Load({"SelectionMask.hlsl", masked ? "PSDepthOnlyMasked" : "PSDepthOnly",
            ShaderStage::Pixel});

        if(!vertexShader || !pixelShader)
        {
            Log::Warning("Shadow map caster shaders (variant " + std::to_string(variant) + ") are unavailable.");
            continue;
        }

        PipelineDescription description{};
        description.vertexShader = vertexShader;
        description.pixelShader = pixelShader;
        description.vertexLayout = &vertexLayout;
        description.renderTargets.count = 0;
        description.depthEnabled = true;
        description.mirroredWindingVariant = true;
        description.depthFormat = DXGI_FORMAT_D32_FLOAT;
        description.depthComparison = D3D12_COMPARISON_FUNC_LESS;
        description.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        description.cullMode = (variant & VariantTwoSided) != 0u ? D3D12_CULL_MODE_NONE : D3D12_CULL_MODE_BACK;
        description.depthBias = CasterDepthBias;
        description.slopeScaledDepthBias = CasterSlopeScaledDepthBias;
        description.depthBiasClamp = CasterDepthBiasClamp;
        description.rootParameters.push_back({RootParameterType::ConstantBuffer, 1, 0, D3D12_SHADER_VISIBILITY_VERTEX});
        description.rootParameters.push_back({RootParameterType::ConstantBuffer, 2, 0, D3D12_SHADER_VISIBILITY_VERTEX});

        if(masked)
        {
            description.rootParameters.push_back({RootParameterType::Constants, 0, 2, D3D12_SHADER_VISIBILITY_PIXEL});
            // Tiled opacity textures wrap, as the G-buffer's do (SelectionMaskPass).
            description.sampler = MaterialSamplerDescription();
        }

        if(!m_pipelines[variant].Initialize(device, description))
        {
            Log::Warning("Shadow map caster pipeline (variant " + std::to_string(variant) + ") failed to build.");
        }
    }

    if(!m_pipelines[0].IsInitialized())
    {
        ShutdownPipelines();
        m_pipelinesFailed = true;
        return false;
    }

    return true;
}

void DirectionalShadowMaps::ShutdownPipelines()
{
    for(Pipeline& pipeline : m_pipelines)
    {
        pipeline.Shutdown();
    }

    m_pipelinesFailed = false;
}

bool DirectionalShadowMaps::EnsureMaps(ID3D12Device* device, DescriptorHeap& dsvHeap, DescriptorHeap& resourceHeap,
    std::uint32_t cascadeCount, std::uint32_t resolution)
{
    cascadeCount = (std::min)(cascadeCount, MaximumCascades);

    if(m_mapCount == cascadeCount && m_resolution == resolution)
    {
        return true;
    }

    ReleaseMaps();
    const MemoryCategoryScope memoryScope(MemoryCategory::LegacyRayTracing);

    for(std::uint32_t cascade = 0; cascade < cascadeCount; ++cascade)
    {
        if(!m_maps[cascade].Initialize(device, resolution, resolution, dsvHeap, resourceHeap, 1.0f))
        {
            Log::Error("Failed to create sun shadow map cascade " + std::to_string(cascade) + ".");
            ReleaseMaps();
            return false;
        }
    }

    m_mapCount = cascadeCount;
    m_resolution = resolution;
    return true;
}

void DirectionalShadowMaps::ReleaseMaps()
{
    for(DepthBuffer& map : m_maps)
    {
        map.Shutdown();
    }

    m_mapCount = 0;
    m_resolution = 0;
}

DirectionalShadowMaps::Frame DirectionalShadowMaps::Fit(const Matrix4& view, const Matrix4& projection,
    const Vector3& cameraPosition, float nearPlane, const Vector3& directionToLight, float distance) const
{
    Frame frame{};

    if(m_mapCount == 0 || m_resolution == 0 || !(projection.m[0][0] > 0.0f) || !(projection.m[1][1] > 0.0f) ||
        !(distance > nearPlane) || !(nearPlane > 0.0f))
    {
        return frame;
    }

    // The camera's basis: the view matrix's rows are right, up and forward (RenderView).
    const Vector3 forward{view.m[2][0], view.m[2][1], view.m[2][2]};
    const float tanX = 1.0f / projection.m[0][0];
    const float tanY = 1.0f / projection.m[1][1];
    const float k2 = tanX * tanX + tanY * tanY;

    // The light's rotation, fixed for the frame (only the direction moves it), so texel snapping is in a stable frame.
    const Vector3 lightForward = directionToLight * -1.0f;
    const Vector3 up = std::abs(lightForward.y) > 0.99f ? Vector3{1.0f, 0.0f, 0.0f} : Vector3{0.0f, 1.0f, 0.0f};
    const Matrix4 lightRotation = Matrix4::LookAt(Vector3{0.0f, 0.0f, 0.0f}, lightForward, up);

    float sliceNear = nearPlane;

    for(std::uint32_t cascade = 0; cascade < m_mapCount; ++cascade)
    {
        const float fraction = float(cascade + 1) / float(m_mapCount);
        const float logarithmic = nearPlane * std::pow(distance / nearPlane, fraction);
        const float uniform = nearPlane + (distance - nearPlane) * fraction;
        const float sliceFar = SplitLogarithmicWeight * logarithmic + (1.0f - SplitLogarithmicWeight) * uniform;

        // The slice's bounding sphere, centred on the view axis: its radius depends only on the slice and the field of
        // view, so it does not change as the camera turns (stable cascade edges).
        float centreDistance = 0.5f * (sliceNear + sliceFar) * (1.0f + k2);
        centreDistance = (std::min)(centreDistance, sliceFar);
        float radius = std::sqrt(sliceFar * sliceFar * k2 + (sliceFar - centreDistance) * (sliceFar - centreDistance));
        radius = std::ceil(radius * 16.0f) / 16.0f;
        const Vector3 centre = cameraPosition + forward * centreDistance;

        // Snap the centre to whole texels in the light's frame.
        const float texel = 2.0f * radius / float(m_resolution);
        const float lightX = lightRotation.m[0][0] * centre.x + lightRotation.m[0][1] * centre.y +
            lightRotation.m[0][2] * centre.z;
        const float lightY = lightRotation.m[1][0] * centre.x + lightRotation.m[1][1] * centre.y +
            lightRotation.m[1][2] * centre.z;
        const float lightZ = lightRotation.m[2][0] * centre.x + lightRotation.m[2][1] * centre.y +
            lightRotation.m[2][2] * centre.z;
        const float snappedX = std::floor(lightX / texel) * texel;
        const float snappedY = std::floor(lightY / texel) * texel;

        const float zNear = lightZ - radius - CasterReach;
        const float zFar = lightZ + radius;
        Cascade& result = frame.cascades[cascade];
        result.viewProjection = OrthographicOffCenter(snappedX - radius, snappedX + radius, snappedY - radius,
            snappedY + radius, zNear, zFar) * lightRotation;
        result.texelWorldSize = texel;
        result.depthRange = zFar - zNear;
        sliceNear = sliceFar;
    }

    frame.cascadeCount = m_mapCount;
    return frame;
}

void DirectionalShadowMaps::Bind(ID3D12GraphicsCommandList* commandList, unsigned int variant, bool mirroredWinding) const
{
    const Pipeline& pipeline = HasVariant(variant) ? m_pipelines[variant] : m_pipelines[0];
    pipeline.Bind(commandList, mirroredWinding);
}
