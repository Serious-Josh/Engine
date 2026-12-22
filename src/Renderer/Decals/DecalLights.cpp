#include "Renderer/Decals/DecalLights.h"
#include "Renderer/ColorSpace.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <map>

namespace
{
    double Luminance(const float rgb[3])
    {
        return ColorSpace::WorkingLuminance(rgb);
    }

    float Saturate(float value)
    {
        return std::clamp(std::isfinite(value) ? value : 0.0f, 0.0f, 1.0f);
    }

    void WorldColumn(const Matrix4& world, int column, double out[3])
    {
        for(int row = 0; row < 3; ++row)
        {
            out[row] = world.m[row][column];
        }
    }

    void Cross(const double left[3], const double right[3], double out[3])
    {
        out[0] = left[1] * right[2] - left[2] * right[1];
        out[1] = left[2] * right[0] - left[0] * right[2];
        out[2] = left[0] * right[1] - left[1] * right[0];
    }

    double Dot(const double left[3], const double right[3])
    {
        return left[0] * right[0] + left[1] * right[1] + left[2] * right[2];
    }
}

bool BuildDecalLight(const DecalInstance& instance, const GPUDecalMaterial& material, DecalLight& light)
{
    light = DecalLight{};

    if((material.flags & GpuDecalMaterialFlags::Emission) == 0u || instance.blendMode == DecalBlendMode::Accumulation)
    {
        return false;
    }

    // The emission factor as the shaders form it at hits (SurfaceAccumulationDecalLightWeight): emission x emission opacity x
    // the decal's opacity, in float and in that order.
    const float opacity = Saturate(instance.opacity);
    const float emissionOpacity = Saturate(material.emissionOpacity);
    float emission[3];

    for(int component = 0; component < 3; ++component)
    {
        emission[component] = (std::max)(material.emission[component], 0.0f) * emissionOpacity * opacity;
    }

    const double luminance = Luminance(emission);
    double columnX[3];
    double columnY[3];
    double columnZ[3];
    WorldColumn(instance.world, 0, columnX);
    WorldColumn(instance.world, 1, columnY);
    WorldColumn(instance.world, 2, columnZ);
    double normal[3];
    Cross(columnX, columnY, normal);
    const double area = std::sqrt(Dot(normal, normal));
    const double depth = std::sqrt(Dot(columnZ, columnZ));

    if(!(luminance > 0.0) || !std::isfinite(luminance) || !(area > 0.0) || !std::isfinite(area) || !(depth > 0.0) ||
        !std::isfinite(depth))
    {
        return false;
    }

    // The quad faces the way the decal projects from (+Z of its box): Y turns when X x Y points the other way.
    const bool turned = Dot(normal, columnZ) < 0.0;
    DecalLightRecord& record = light.record;

    for(int axis = 0; axis < 3; ++axis)
    {
        record.centre[axis] = instance.world.m[axis][3];
        record.halfX[axis] = static_cast<float>(0.5 * columnX[axis]);
        record.halfY[axis] = static_cast<float>((turned ? -0.5 : 0.5) * columnY[axis]);
    }

    record.emissionRed = emission[0];
    record.emissionGreen = emission[1];
    record.emissionBlue = emission[2];
    record.emissionTexture = material.emissionTexture;
    record.colorTexture = material.colorTexture;
    record.signedHalfDepth = static_cast<float>((turned ? -0.5 : 0.5) * depth);
    light.key = instance.key;
    light.radius = static_cast<float>(0.5 * std::sqrt(Dot(columnX, columnX) + Dot(columnY, columnY)));
    const bool textured = material.emissionTexture != 0xFFFFFFFFu || material.colorTexture != 0xFFFFFFFFu;
    light.emittedLuminanceArea = luminance * area * (textured ? DecalTextureEmissionShare : 1.0);
    return std::isfinite(light.radius) && light.radius > 0.0f;
}

void DecalLightSelection::SetCap(std::uint32_t cap)
{
    const std::uint32_t newCap = cap != 0u ? cap : DefaultCap;

    if(newCap != m_cap)
    {
        m_cap = newCap;
        m_hasRun = false;
    }
}

bool DecalLightSelection::Update(DecalScene& scene, std::span<const GPUDecalMaterial> materials,
    std::uint64_t materialsVersion, const Vector3& camera, bool enabled)
{
    const float moved = (camera - m_camera).Length();
    const bool inputsChanged = !m_hasRun || enabled != m_enabled || scene.LightInputVersion() != m_sceneVersion ||
        materialsVersion != m_materialsVersion;
    const bool cameraReselect = m_candidateCount > m_cap && !(moved < ReselectDistance);

    if(!inputsChanged && !cameraReselect)
    {
        return false;
    }

    m_hasRun = true;
    m_enabled = enabled;
    m_sceneVersion = scene.LightInputVersion();
    m_materialsVersion = materialsVersion;
    m_camera = camera;
    ++m_selectionCount;
    m_candidates.clear();

    if(enabled)
    {
        for(std::uint32_t row = 0; row < materials.size(); ++row)
        {
            const std::uint32_t flags = materials[row].flags;

            if((flags & GpuDecalMaterialFlags::Emission) == 0u || (flags & GpuDecalMaterialFlags::CastsLight) == 0u)
            {
                continue;
            }

            for(const std::uint32_t slot : scene.VisibleSlotsOfRow(row))
            {
                const DecalInstance* instance = scene.InstanceInSlot(slot);
                Candidate candidate;

                if(!instance || !BuildDecalLight(*instance, materials[row], candidate.light))
                {
                    continue;
                }

                const float* centre = candidate.light.record.centre;
                const double offset[3] = {double{centre[0]} - camera.x, double{centre[1]} - camera.y,
                    double{centre[2]} - camera.z};
                const double radius = candidate.light.radius;
                candidate.slot = slot;
                candidate.score = candidate.light.emittedLuminanceArea / (std::max)(Dot(offset, offset), radius * radius);
                m_candidates.push_back(candidate);
            }
        }
    }

    m_candidateCount = static_cast<std::uint32_t>(m_candidates.size());

    // The highest scores; ties (and the light table's order) by key, so the same inputs give the same table.
    const auto higher = [](const Candidate& left, const Candidate& right)
    {
        return left.score != right.score ? left.score > right.score : left.light.key < right.light.key;
    };

    if(m_candidates.size() > m_cap)
    {
        std::nth_element(m_candidates.begin(), m_candidates.begin() + m_cap, m_candidates.end(), higher);
        m_candidates.resize(m_cap);
    }

    std::sort(m_candidates.begin(), m_candidates.end(),
        [](const Candidate& left, const Candidate& right)
        {
            return left.light.key < right.light.key;
        });

    std::vector<DecalLight> lights;
    std::vector<std::uint32_t> slots;
    lights.reserve(m_candidates.size());
    slots.reserve(m_candidates.size());

    for(const Candidate& candidate : m_candidates)
    {
        lights.push_back(candidate.light);
        slots.push_back(candidate.slot);
    }

    const bool changed = slots != m_slots || lights.size() != m_lights.size() ||
        !std::equal(lights.begin(), lights.end(), m_lights.begin(),
            [](const DecalLight& left, const DecalLight& right)
            {
                return std::memcmp(&left.record, &right.record, sizeof(DecalLightRecord)) == 0 &&
                    left.emittedLuminanceArea == right.emittedLuminanceArea;
            });

    if(changed)
    {
        scene.SetLightSlots(slots);
        m_lights = std::move(lights);
        m_slots = std::move(slots);
    }

    return changed;
}

std::vector<DecalLightGroup> GroupDecalLights(std::span<const DecalLight> lights)
{
    // Stage 1: the lights of each cube, in key order within it.
    std::map<std::array<std::int64_t, 3>, std::vector<std::uint32_t>> cubes;

    for(std::uint32_t index = 0; index < lights.size(); ++index)
    {
        const float* centre = lights[index].record.centre;
        const std::array<std::int64_t, 3> cube = {
            static_cast<std::int64_t>(std::floor(centre[0] / DecalLightGroupCellSize)),
            static_cast<std::int64_t>(std::floor(centre[1] / DecalLightGroupCellSize)),
            static_cast<std::int64_t>(std::floor(centre[2] / DecalLightGroupCellSize))};
        cubes[cube].push_back(index);
    }

    // Stage 2: each cube's lights in groups of at most the member limit, with their bounding spheres.
    std::vector<DecalLightGroup> groups;

    for(auto& [cube, members] : cubes)
    {
        std::sort(members.begin(), members.end(),
            [&lights](std::uint32_t left, std::uint32_t right)
            {
                return lights[left].key < lights[right].key;
            });

        for(std::size_t first = 0; first < members.size(); first += DecalLightGroupMemberLimit)
        {
            DecalLightGroup group;
            const std::size_t last = (std::min)(members.size(), first + DecalLightGroupMemberLimit);
            group.members.assign(members.begin() + static_cast<std::ptrdiff_t>(first),
                members.begin() + static_cast<std::ptrdiff_t>(last));

            for(const std::uint32_t member : group.members)
            {
                for(int axis = 0; axis < 3; ++axis)
                {
                    group.centre[axis] += lights[member].record.centre[axis] / static_cast<double>(group.members.size());
                }
            }

            for(const std::uint32_t member : group.members)
            {
                const float* centre = lights[member].record.centre;
                const double offset[3] = {centre[0] - group.centre[0], centre[1] - group.centre[1], centre[2] - group.centre[2]};
                const double distance = std::sqrt(offset[0] * offset[0] + offset[1] * offset[1] + offset[2] * offset[2]);
                group.radius = (std::max)(group.radius, distance + double{lights[member].radius});
            }

            groups.push_back(std::move(group));
        }
    }

    return groups;
}
