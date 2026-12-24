// Area lights (2026-12-23, decisions AL1-AL8): the frame's Area Light extension records (ShaderData.h AreaLightExtensionSlots),
// built from the table's SceneAreaLight values once their source textures are resolved.
#include "Renderer/Renderer.h"

#include <cmath>
#include <cstring>

namespace
{
    void SetVector(float (&target)[3], const float* source)
    {
        target[0] = source[0];
        target[1] = source[1];
        target[2] = source[2];
    }

    std::uint32_t FloatBits(float value)
    {
        std::uint32_t bits;
        std::memcpy(&bits, &value, sizeof(bits));
        return bits;
    }
}

void Renderer::BuildAreaLightExtension(ID3D12GraphicsCommandList* commandList, const SceneLightTable& table,
    const std::filesystem::path& textureRoot)
{
    m_frameAreaExtension.clear();

    if(table.areaLights.empty())
    {
        return;
    }

    m_frameAreaExtension.resize(table.areaLights.size() * AreaLightExtensionSlots);

    for(std::size_t index = 0; index < table.areaLights.size(); ++index)
    {
        const SceneAreaLight& area = table.areaLights[index];
        GPULight* slots = &m_frameAreaExtension[index * AreaLightExtensionSlots];
        const AreaLightTextures::Entry& texture = area.sourceTexture.empty() ? AreaLightTextures::Entry{} :
            m_areaLightTextures.Resolve(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, commandList, m_uploadBuffer,
                textureRoot, area.sourceTexture);
        const float normal[3] = {area.normal[0], area.normal[1], area.normal[2]};
        const float tangent[3] = {area.tangent[0], area.tangent[1], area.tangent[2]};
        // The height axis completes the right-handed frame (local Y = Z x X).
        const float bitangent[3] = {normal[1] * tangent[2] - normal[2] * tangent[1], normal[2] * tangent[0] - normal[0] * tangent[2],
            normal[0] * tangent[1] - normal[1] * tangent[0]};
        bool barnDoors = false;

        for(std::uint32_t flap = 0; flap < 4; ++flap)
        {
            barnDoors = barnDoors || (area.barnDoorLengths[flap] > 0.0f && area.barnDoorAngles[flap] < 1.5706f);
        }

        std::uint32_t flags = 0;
        flags |= area.disk ? AreaLightFlagDisk : 0u;
        flags |= area.twoSided ? AreaLightFlagTwoSided : 0u;
        flags |= texture.valid ? AreaLightFlagTextured : 0u;
        flags |= barnDoors && !area.disk ? AreaLightFlagBarnDoors : 0u;
        flags |= area.tanHalfSpread > 0.0f ? AreaLightFlagSpread : 0u;

        GPULight& frame = slots[0];
        SetVector(frame.position, area.centre);
        frame.type = AreaLightExtensionMagic | flags;
        SetVector(frame.direction, normal);
        frame.range = area.halfWidth;

        GPULight& axes = slots[1];
        SetVector(axes.position, tangent);
        axes.type = 0u;
        SetVector(axes.direction, bitangent);
        axes.range = area.halfHeight;

        // The emission scale: textured panels emit texture / average luminance times the untextured radiance, so the texture
        // changes neither the flux nor the luminance; the average radiance then carries the texture's average hue.
        GPULight& emission = slots[2];
        const float textureScale = texture.valid ? 1.0f / texture.averageLuminance : 1.0f;
        float average[3] = {area.emission[0], area.emission[1], area.emission[2]};

        for(int channel = 0; channel < 3; ++channel)
        {
            emission.radiance[channel] = area.emission[channel] * textureScale;

            if(texture.valid)
            {
                average[channel] = area.emission[channel] * texture.average[channel] * textureScale;
            }
        }

        emission.cosOuterCone = texture.valid ? float(texture.descriptorIndex) : -1.0f;
        emission.cosInnerCone = texture.valid ? float(texture.maximumMip) : 0.0f;
        emission.padding[0] = area.tanHalfSpread;
        emission.padding[1] = area.spreadNormalization;
        emission.padding[2] = area.faceArea;

        GPULight& shaping = slots[3];
        shaping.position[0] = area.barnDoorAngles[0];
        shaping.position[1] = area.barnDoorAngles[1];
        shaping.position[2] = area.barnDoorAngles[2];
        shaping.type = FloatBits(area.barnDoorAngles[3]);
        shaping.direction[0] = area.barnDoorLengths[0];
        shaping.direction[1] = area.barnDoorLengths[1];
        shaping.direction[2] = area.barnDoorLengths[2];
        shaping.range = area.barnDoorLengths[3];
        SetVector(shaping.radiance, average);
        shaping.cosOuterCone = area.signedRange;
        shaping.cosInnerCone = area.twoSided ? 2.0f : 1.0f;
    }
}
