#include "EditorColliderPass.h"

#include "../SceneDepth.h"
#include "Renderer/Shader/ShaderLibrary.h"
#include "Renderer/DepthBuffer.h"
#include "Renderer/RenderTarget.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace
{
// CPU image of the HLSL ColliderConstants cbuffer, copied as root constants per draw.
struct ColliderDrawConstants
{
    Matrix4 clipFromCollider;
    std::uint32_t colliderShape = 0;
    float capsuleHalfCylinderHeight = 0.0f;
    std::uint32_t colliderRole = 0;
};

static_assert(sizeof(ColliderDrawConstants) == EditorColliderPass::ColliderConstantCount * sizeof(float));

// One collider to validate or draw: its world matrix plus the capsule parameter (zero
// for Box and Sphere).
struct ColliderDraw
{
    const Matrix4& colliderWorldTransform;
    float capsuleHalfCylinderHeight;
};

bool HasFiniteClipCoordinates(const Matrix4& viewProjection, const ColliderDraw& collider, ColliderOverlayShape shape)
{
    const Matrix4 clipFromCollider = viewProjection * collider.colliderWorldTransform;
    float largestElement = 0.0f;

    for(const auto& matrixRow : clipFromCollider.m)
    {
        for(float matrixElement : matrixRow)
        {
            if(!std::isfinite(matrixElement))
            {
                return false;
            }

            largestElement = (std::max)(largestElement, std::fabs(matrixElement));
        }
    }

    const unsigned int vertexCount = ColliderVertexCount(shape);

    // Every unit-shape endpoint lies within 1 of the origin per axis, plus the capsule half height along Y. When the four
    // terms of a clip coordinate are bounded well below FLT_MAX, none can overflow, so every endpoint is finite and the
    // per-endpoint test below (cos/sin for every vertex of every collider, every frame) would pass: skip it.
    const float halfHeight = collider.capsuleHalfCylinderHeight;
    constexpr float SafeTermBound = 1.0e37f;

    if(std::isfinite(halfHeight) && largestElement * (1.0f + std::fabs(halfHeight)) * 4.0f < SafeTermBound)
    {
        return true;
    }

    for(unsigned int vertexIndex = 0; vertexIndex < vertexCount; ++vertexIndex)
    {
        const Vector3 localPosition = ColliderShapeVertex(shape, vertexIndex, collider.capsuleHalfCylinderHeight);

        for(unsigned int coordinate = 0; coordinate < 4; ++coordinate)
        {
            const float clipCoordinate = clipFromCollider[coordinate][0] * localPosition.x +
                clipFromCollider[coordinate][1] * localPosition.y +
                clipFromCollider[coordinate][2] * localPosition.z + clipFromCollider[coordinate][3];

            if(!std::isfinite(clipCoordinate))
            {
                return false;
            }
        }
    }

    return true;
}

void DrawCollider(ID3D12GraphicsCommandList* commandList, const Matrix4& viewProjection, const ColliderDraw& collider,
    ColliderOverlayShape shape, ColliderOverlayRole role)
{
    // The shape constant and vertex count are chosen together here, so one shape can
    // never generate another shape's endpoints.
    ColliderDrawConstants drawConstants;
    drawConstants.clipFromCollider = viewProjection * collider.colliderWorldTransform;
    drawConstants.colliderShape = static_cast<std::uint32_t>(shape);
    drawConstants.capsuleHalfCylinderHeight = collider.capsuleHalfCylinderHeight;
    drawConstants.colliderRole = static_cast<std::uint32_t>(role);

    // Root constants are copied into the command stream per draw. No frame can
    // overwrite another frame's upload storage, and changing counts needs no retirement.
    commandList->SetGraphicsRoot32BitConstants(0, EditorColliderPass::ColliderConstantCount, &drawConstants, 0);
    commandList->DrawInstanced(ColliderVertexCount(shape), 1, 0, 0);
}

// Applies one operation to every collider of all three shapes, in the fixed draw order
// Box, Sphere, Capsule. Returns false as soon as the operation does.
template <typename Operation>
bool ForEachCollider(std::span<const Matrix4> boxColliderWorldTransforms,
    std::span<const Matrix4> sphereColliderWorldTransforms, std::span<const CapsuleColliderOverlay> capsuleColliders,
    ColliderOverlayRole role, Operation operation)
{
    for(const Matrix4& colliderWorldTransform : boxColliderWorldTransforms)
    {
        if(!operation(ColliderDraw{colliderWorldTransform, 0.0f}, ColliderOverlayShape::Box, role))
        {
            return false;
        }
    }

    for(const Matrix4& colliderWorldTransform : sphereColliderWorldTransforms)
    {
        if(!operation(ColliderDraw{colliderWorldTransform, 0.0f}, ColliderOverlayShape::Sphere, role))
        {
            return false;
        }
    }

    for(const CapsuleColliderOverlay& capsuleCollider : capsuleColliders)
    {
        const ColliderDraw collider{capsuleCollider.colliderWorldTransform, capsuleCollider.halfCylinderHeightInRadii};

        if(!operation(collider, ColliderOverlayShape::Capsule, role))
        {
            return false;
        }
    }

    return true;
}

template <typename Operation>
bool ForEachCollider(const EditorColliderOverlay& overlay, Operation operation)
{
    // Preserve the established solid draw order, then draw triggers through the same pipeline.
    const bool collidersDrawn = ForEachCollider(overlay.boxColliderWorldTransforms, overlay.sphereColliderWorldTransforms,
        overlay.capsuleColliders, ColliderOverlayRole::Solid, operation) &&
        ForEachCollider(overlay.triggerBoxWorldTransforms, overlay.triggerSphereWorldTransforms,
            overlay.triggerCapsules, ColliderOverlayRole::Trigger, operation);

    if(!collidersDrawn)
    {
        return false;
    }

    // Controller capsules, diagnostic markers, Camera frusta and Light wireframes carry their own
    // shape and role. Lights draw last, with selected Lights already ordered after the others.
    for(const auto* markers : {&overlay.characterMarkers, &overlay.cameraFrusta, &overlay.lightWireframes, &overlay.airMotorWireframes})
    {
        for(const ColliderOverlayMarker& marker : *markers)
        {
            if(!operation(ColliderDraw{marker.colliderWorldTransform, marker.halfCylinderHeightInRadii}, marker.shape,
                marker.role))
            {
                return false;
            }
        }
    }

    return true;
}
}

bool EditorColliderPass::Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary)
{
    const Shader* vertexShader = shaderLibrary.Load({"EditorCollider.hlsl", "VSMain", ShaderStage::Vertex});
    const Shader* pixelShader = shaderLibrary.Load({"EditorCollider.hlsl", "PSMain", ShaderStage::Pixel});

    if(!vertexShader || !pixelShader)
    {
        return false;
    }

    PipelineDescription pipelineDescription;
    pipelineDescription.vertexShader = vertexShader;
    pipelineDescription.pixelShader = pixelShader;
    pipelineDescription.renderTargets.count = 1;
    pipelineDescription.renderTargets.formats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    // F-08: the display image is FP16 while HDR output runs.
    pipelineDescription.renderTarget0Variant = DXGI_FORMAT_R16G16B16A16_FLOAT;
    pipelineDescription.topologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;

    // Read the viewport depth for occlusion without contributing collider geometry to scene depth.
    pipelineDescription.depthEnabled = true;
    pipelineDescription.depthFormat = DXGI_FORMAT_D32_FLOAT;
    pipelineDescription.depthComparison = SceneDepth::NearerOrEqual;
    pipelineDescription.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pipelineDescription.rootParameters.push_back(
        {RootParameterType::Constants, 0, ColliderConstantCount, D3D12_SHADER_VISIBILITY_VERTEX});

    return m_pipeline.Initialize(device, pipelineDescription);
}

void EditorColliderPass::Shutdown()
{
    m_pipeline.Shutdown();
}

void EditorColliderPass::Execute(ID3D12GraphicsCommandList* commandList, RenderTarget& viewportColor,
    DepthBuffer& viewportDepth, const Matrix4& viewProjection, const EditorColliderOverlay& overlay) const
{
    // All shapes share one capacity bound; an empty batch records no GPU work.
    const std::size_t colliderCount = overlay.GetColliderCount();

    if(colliderCount == 0 || colliderCount > EditorColliderOverlay::MaxColliders)
    {
        return;
    }

    if(!m_pipeline.IsInitialized())
    {
        return;
    }

    const bool matchingTargetDimensions = viewportColor.GetWidth() == viewportDepth.GetWidth() &&
        viewportColor.GetHeight() == viewportDepth.GetHeight();

    if(!matchingTargetDimensions)
    {
        return;
    }

    // Validate the whole batch, every shape, before changing state or recording any
    // partial visualization.
    const bool finiteBatch = ForEachCollider(overlay,
        [&](const ColliderDraw& collider, ColliderOverlayShape shape, ColliderOverlayRole)
        {
            return HasFiniteClipCoordinates(viewProjection, collider, shape);
        });

    if(!finiteBatch)
    {
        return;
    }

    const D3D12_RESOURCE_STATES previousDepthState = viewportDepth.GetState();
    viewportDepth.Transition(commandList, D3D12_RESOURCE_STATE_DEPTH_READ);

    const D3D12_CPU_DESCRIPTOR_HANDLE colorTarget = viewportColor.GetRTV();
    const D3D12_CPU_DESCRIPTOR_HANDLE readOnlyDepth = viewportDepth.GetReadOnlyDSV();
    commandList->OMSetRenderTargets(1, &colorTarget, FALSE, &readOnlyDepth);
    m_pipeline.Bind(commandList, false, viewportColor.GetFormat());
    commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_LINELIST);

    ForEachCollider(overlay,
        [&](const ColliderDraw& collider, ColliderOverlayShape shape, ColliderOverlayRole role)
        {
            DrawCollider(commandList, viewProjection, collider, shape, role);
            return true;
        });

    // Unbind the read-only DSV before restoring the tracked state for later consumers.
    commandList->OMSetRenderTargets(1, &colorTarget, FALSE, nullptr);
    viewportDepth.Transition(commandList, previousDepthState);
}
