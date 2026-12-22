#include "Scene/PostProcessSettings.h"

#include <algorithm>
#include <numeric>
#include <vector>

namespace PostProcessSettings
{
    namespace
    {
        Vector3 TransformPoint(const Matrix4& matrix, const Vector3& point)
        {
            return {matrix.m[0][0] * point.x + matrix.m[0][1] * point.y + matrix.m[0][2] * point.z + matrix.m[0][3],
                matrix.m[1][0] * point.x + matrix.m[1][1] * point.y + matrix.m[1][2] * point.z + matrix.m[1][3],
                matrix.m[2][0] * point.x + matrix.m[2][1] * point.y + matrix.m[2][2] * point.z + matrix.m[2][3]};
        }

        float Lerp(float from, float to, float weight)
        {
            return from + (to - from) * weight;
        }

        std::array<float, 3> Lerp3(const std::array<float, 3>& from, const std::array<float, 3>& to, float weight)
        {
            return {Lerp(from[0], to[0], weight), Lerp(from[1], to[1], weight), Lerp(from[2], to[2], weight)};
        }

        // An effect group as an amount: off counts as 0, so blending toward an off group fades it out and toward an on group fades
        // it in. The blended group is on while its amount is above zero.
        void BlendAmount(bool& enabled, float& amount, bool targetEnabled, float targetAmount, float weight)
        {
            const float from = enabled ? amount : 0.0f;
            const float to = targetEnabled ? targetAmount : 0.0f;
            const float blended = Lerp(from, to, weight);
            enabled = blended > 0.0f;

            // An off group keeps its stored amount (it does not matter while off); an on one shows the blended amount.
            if(enabled)
            {
                amount = blended;
            }
        }
    }

    float VolumeInfluence(const VolumeInstance& instance, const Vector3& point)
    {
        const PostVolumeComponent& volume = instance.volume;

        if(!volume.enabled || volume.weight <= 0.0f)
        {
            return 0.0f;
        }

        const Vector3 local = TransformPoint(instance.objectFromWorld, point);
        Vector3 nearest = local;

        if(volume.shape == PostVolumeShape::Box)
        {
            nearest = {std::clamp(local.x, -0.5f, 0.5f), std::clamp(local.y, -0.5f, 0.5f), std::clamp(local.z, -0.5f, 0.5f)};
        }
        else
        {
            const float length = std::sqrt(local.x * local.x + local.y * local.y + local.z * local.z);

            if(length > 0.5f)
            {
                const float scale = 0.5f / length;
                nearest = {local.x * scale, local.y * scale, local.z * scale};
            }
        }

        const Vector3 surface = TransformPoint(instance.worldFromObject, nearest);
        const float dx = point.x - surface.x;
        const float dy = point.y - surface.y;
        const float dz = point.z - surface.z;
        const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);

        if(!std::isfinite(distance))
        {
            return 0.0f;
        }

        float inside = 1.0f;

        if(distance > 0.0f)
        {
            inside = volume.blendDistance > 0.0f ? std::clamp(1.0f - distance / volume.blendDistance, 0.0f, 1.0f) : 0.0f;
        }

        return inside * volume.weight;
    }

    PostGrade BlendGrade(const PostGrade& from, const PostGrade& to, float weight)
    {
        PostGrade result = from;
        result.temperature = Lerp(from.temperature, to.temperature, weight);
        result.tint = Lerp(from.tint, to.tint, weight);
        result.exposure = Lerp(from.exposure, to.exposure, weight);
        result.contrast = Lerp(from.contrast, to.contrast, weight);
        result.saturation = Lerp(from.saturation, to.saturation, weight);
        result.vibrance = Lerp(from.vibrance, to.vibrance, weight);
        result.lift = Lerp3(from.lift, to.lift, weight);
        result.gamma = Lerp3(from.gamma, to.gamma, weight);
        result.gain = Lerp3(from.gain, to.gain, weight);
        result.mixRed = Lerp3(from.mixRed, to.mixRed, weight);
        result.mixGreen = Lerp3(from.mixGreen, to.mixGreen, weight);
        result.mixBlue = Lerp3(from.mixBlue, to.mixBlue, weight);
        return result;
    }

    PostLook BlendLook(const PostLook& base, const VolumeInstance* volumes, std::size_t count, const Vector3& point)
    {
        PostLook look = base;

        if(count == 0)
        {
            return look;
        }

        std::vector<std::size_t> order(count);
        std::iota(order.begin(), order.end(), std::size_t(0));
        std::stable_sort(order.begin(), order.end(), [&](std::size_t left, std::size_t right)
        {
            return volumes[left].volume.priority < volumes[right].volume.priority;
        });

        for(const std::size_t index : order)
        {
            const VolumeInstance& instance = volumes[index];
            const PostVolumeComponent& volume = instance.volume;
            const float weight = VolumeInfluence(instance, point);

            if(weight <= 0.0f)
            {
                continue;
            }

            const PostLook& target = volume.look;

            if(volume.overrideBloom)
            {
                BlendAmount(look.bloom, look.bloomStrength, target.bloom, target.bloomStrength, weight);
                look.bloomSpread = Lerp(look.bloomSpread, target.bloomSpread, weight);
            }

            if(volume.overrideGlare)
            {
                BlendAmount(look.glare, look.glareStrength, target.glare, target.glareStrength, weight);
            }

            if(volume.overrideHalation)
            {
                BlendAmount(look.halation, look.halationAmount, target.halation, target.halationAmount, weight);
                look.halationTint = Lerp3(look.halationTint, target.halationTint, weight);
            }

            if(volume.overrideGhosts)
            {
                BlendAmount(look.ghosts, look.ghostStrength, target.ghosts, target.ghostStrength, weight);
            }

            if(volume.overrideGrading)
            {
                // An off grade is the neutral grade: blending toward it fades the grade out.
                const PostGrade neutral;
                const PostGrade& from = look.grading ? look.grade : neutral;
                const PostGrade& to = target.grading ? target.grade : neutral;
                PostGrade blended = BlendGrade(from, to, weight);
                blended.lut = look.grading ? look.grade.lut : std::string();
                blended.lutStrength = look.grading ? look.grade.lutStrength * (target.grading ? 1.0f : 1.0f - weight) : 0.0f;
                look.grading = look.grading || target.grading;
                look.grade = std::move(blended);

                if(look.grading && look.grade == neutral)
                {
                    look.grading = false;
                    look.grade = neutral;
                }
            }
        }

        return look;
    }
}
