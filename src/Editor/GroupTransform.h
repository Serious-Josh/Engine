#pragma once

#include "Scene/Transform.h"
#include <algorithm>
#include <cmath>
#include <span>
#include <string>
#include <vector>

namespace GroupTransform
{
    enum class Mode { Translate, Rotate, Scale };

    inline Vector3 Direction(const Matrix4& matrix, const Vector3& value)
    {
        return {matrix.m[0][0] * value.x + matrix.m[0][1] * value.y + matrix.m[0][2] * value.z,
            matrix.m[1][0] * value.x + matrix.m[1][1] * value.y + matrix.m[1][2] * value.z,
            matrix.m[2][0] * value.x + matrix.m[2][1] * value.y + matrix.m[2][2] * value.z};
    }

    inline Vector3 Euler(const Matrix4& rotation)
    {
        const float y = std::asin((std::clamp)(-rotation.m[2][0], -1.0f, 1.0f));
        if(std::abs(std::cos(y)) > 0.00001f)
        {
            return {std::atan2(rotation.m[2][1], rotation.m[2][2]), y,
                std::atan2(rotation.m[1][0], rotation.m[0][0])};
        }
        return {std::atan2(-rotation.m[1][2], rotation.m[1][1]), y, 0.0f};
    }

    // The space a gizmo edits an object in: position, rotation and scale in the World. A root's are its own transform, unchanged; a
    // child's are converted through its parent and back. Under a parent of equal scale on all axes this is exactly where the object
    // is drawn. Under any other the object may be drawn sheared, which no transform can express: the gizmo then leaves the parent's
    // scale out (the handles sit on the object, and a drag still changes only what it drags).
    class ParentFrame
    {
    public:

        ParentFrame() = default;

        explicit ParentFrame(const Matrix4& parentWorld) : m_world(parentWorld), m_inverse(parentWorld.Inverse()), m_isRoot(false)
        {
            Vector3 axes[3];
            float lengths[3];

            for(size_t axis = 0; axis < 3; ++axis)
            {
                axes[axis] = {parentWorld.m[0][axis], parentWorld.m[1][axis], parentWorld.m[2][axis]};
                lengths[axis] = axes[axis].Length();
            }

            // Gram-Schmidt: the parent's own chain may be sheared.
            const Vector3 x = axes[0] * (1.0f / (std::max)(lengths[0], 1.0e-12f));
            Vector3 y = axes[1] - x * Vector3::Dot(x, axes[1]);
            y = y * (1.0f / (std::max)(y.Length(), 1.0e-12f));
            const Vector3 z{x.y * y.z - x.z * y.y, x.z * y.x - x.x * y.z, x.x * y.y - x.y * y.x};
            const Vector3 basis[3] = {x, y, z};

            for(size_t axis = 0; axis < 3; ++axis)
            {
                m_rotation.m[0][axis] = basis[axis].x;
                m_rotation.m[1][axis] = basis[axis].y;
                m_rotation.m[2][axis] = basis[axis].z;
            }

            const bool uniform = std::abs(lengths[0] - lengths[1]) <= 1.0e-4f * lengths[0] &&
                std::abs(lengths[0] - lengths[2]) <= 1.0e-4f * lengths[0];
            m_scale = uniform && lengths[0] > 0.0f ? lengths[0] : 1.0f;
        }

        bool IsRoot() const noexcept
        {
            return m_isRoot;
        }

        Transform ToWorld(const Transform& local) const
        {
            if(m_isRoot)
            {
                return local;
            }

            return {Point(m_world, local.position), Euler(m_rotation * Matrix4::Rotation(local.rotation)), local.scale * m_scale};
        }

        // The local transform of a World-space result. What the edit did not change (against ToWorld of the local transform it
        // started from) keeps its local value exactly, so nothing is rewritten by rounding.
        Transform ToLocal(const Transform& world, const Transform& localBefore) const
        {
            if(m_isRoot)
            {
                return world;
            }

            const Transform worldBefore = ToWorld(localBefore);
            Transform local = localBefore;

            if(!Same(world.position, worldBefore.position))
            {
                local.position = Point(m_inverse, world.position);
            }

            const Matrix4 rotation = Matrix4::Rotation(world.rotation);
            const Matrix4 rotationBefore = Matrix4::Rotation(worldBefore.rotation);
            bool rotated = false;

            for(size_t row = 0; row < 3; ++row)
            {
                for(size_t column = 0; column < 3; ++column)
                {
                    rotated = rotated || std::abs(rotation.m[row][column] - rotationBefore.m[row][column]) > 1.0e-6f;
                }
            }

            if(rotated)
            {
                local.rotation = Euler(m_rotation.Transpose() * rotation);
            }

            if(!Same(world.scale, worldBefore.scale))
            {
                // A ratio, so an axis the drag leaves alone stays exact.
                local.scale = {Ratio(world.scale.x, worldBefore.scale.x, localBefore.scale.x),
                    Ratio(world.scale.y, worldBefore.scale.y, localBefore.scale.y),
                    Ratio(world.scale.z, worldBefore.scale.z, localBefore.scale.z)};
            }

            return local;
        }

    private:

        static Vector3 Point(const Matrix4& matrix, const Vector3& point)
        {
            return Direction(matrix, point) + Vector3{matrix.m[0][3], matrix.m[1][3], matrix.m[2][3]};
        }

        static bool Same(const Vector3& a, const Vector3& b)
        {
            return a.x == b.x && a.y == b.y && a.z == b.z;
        }

        static float Ratio(float after, float before, float local)
        {
            return after == before || before == 0.0f ? local : (std::max)(0.01f, local * (after / before));
        }

        Matrix4 m_world = Matrix4::Identity();
        Matrix4 m_inverse = Matrix4::Identity();
        Matrix4 m_rotation = Matrix4::Identity();
        float m_scale = 1.0f;
        bool m_isRoot = true;
    };

    // All results derive from drag-start TRS values. Reject shear before publishing any result.
    inline bool Calculate(Mode mode, const Transform& anchorBefore, const Transform& anchorAfter,
        std::span<const Transform> before, std::vector<Transform>& after, std::string& error)
    {
        error.clear();
        after.assign(before.begin(), before.end());
        Matrix4 delta = Matrix4::Identity();
        float uniformRatio = 0.0f;
        if(mode == Mode::Rotate)
        {
            delta = Matrix4::Rotation(anchorAfter.rotation) * Matrix4::Rotation(anchorBefore.rotation).Transpose();
        }
        if(mode == Mode::Scale)
        {
            if(anchorBefore.scale.x <= 0.0f || anchorBefore.scale.y <= 0.0f || anchorBefore.scale.z <= 0.0f)
            {
                error = "Group scaling requires positive anchor scale.";
                return false;
            }
            const Vector3 ratio{anchorAfter.scale.x / anchorBefore.scale.x,
                anchorAfter.scale.y / anchorBefore.scale.y, anchorAfter.scale.z / anchorBefore.scale.z};
            if(!std::isfinite(ratio.x) || !std::isfinite(ratio.y) || !std::isfinite(ratio.z) ||
                ratio.x <= 0.0f || ratio.y <= 0.0f || ratio.z <= 0.0f)
            {
                error = "Group scaling requires finite positive scale ratios.";
                return false;
            }
            const auto basis = Matrix4::Rotation(anchorBefore.rotation);
            delta = basis * Matrix4::Scale(ratio) * basis.Transpose();
            if(std::abs(ratio.x - ratio.y) < 0.000001f && std::abs(ratio.x - ratio.z) < 0.000001f)
            {
                uniformRatio = ratio.x;
                delta = Matrix4::Scale(uniformRatio, uniformRatio, uniformRatio);
            }
        }

        if(mode != Mode::Translate)
        {
            bool unchanged = true;
            for(size_t row = 0; row < 3; ++row)
                for(size_t column = 0; column < 3; ++column)
                    unchanged = unchanged && std::abs(delta.m[row][column] - (row == column ? 1.0f : 0.0f)) < 0.000001f;
            if(unchanged) return true;
        }

        for(size_t index = 0; index < before.size(); ++index)
        {
            const auto& start = before[index];
            auto& result = after[index];
            if(mode == Mode::Translate)
            {
                result.position = start.position + (anchorAfter.position - anchorBefore.position);
                continue;
            }
            result.position = anchorBefore.position + Direction(delta, start.position - anchorBefore.position);
            const auto orientation = delta * Matrix4::Rotation(start.rotation);
            if(mode == Mode::Rotate)
            {
                result.rotation = Euler(orientation);
                continue;
            }

            if(uniformRatio > 0.0f)
            {
                result.scale = start.scale * uniformRatio;
                if(result.scale.x < 0.01f || result.scale.y < 0.01f || result.scale.z < 0.01f)
                {
                    error = "Group scaling cannot reduce any object scale below 0.01.";
                    return false;
                }
                continue;
            }

            Vector3 axes[3];
            float lengths[3];
            for(size_t axis = 0; axis < 3; ++axis)
            {
                axes[axis] = {orientation.m[0][axis], orientation.m[1][axis], orientation.m[2][axis]};
                lengths[axis] = axes[axis].Length();
                if(!std::isfinite(lengths[axis]) || lengths[axis] <= 0.000001f)
                {
                    error = "Group scale is degenerate.";
                    return false;
                }
                axes[axis] = axes[axis] * (1.0f / lengths[axis]);
            }
            if(std::abs(Vector3::Dot(axes[0], axes[1])) > 0.00001f ||
                std::abs(Vector3::Dot(axes[0], axes[2])) > 0.00001f ||
                std::abs(Vector3::Dot(axes[1], axes[2])) > 0.00001f)
            {
                error = "This nonuniform group scale would introduce shear. Use uniform scaling or edit objects individually.";
                return false;
            }
            result.scale = {start.scale.x * lengths[0], start.scale.y * lengths[1], start.scale.z * lengths[2]};
            if(result.scale.x < 0.01f || result.scale.y < 0.01f || result.scale.z < 0.01f)
            {
                error = "Group scaling cannot reduce any object scale below 0.01.";
                return false;
            }
            Matrix4 rotation = Matrix4::Identity();
            for(size_t axis = 0; axis < 3; ++axis)
            {
                rotation.m[0][axis] = axes[axis].x;
                rotation.m[1][axis] = axes[axis].y;
                rotation.m[2][axis] = axes[axis].z;
            }
            result.rotation = Euler(rotation);
        }
        return true;
    }
}
