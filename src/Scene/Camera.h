#pragma once

#include "Math/Vector3.h"
#include "Math/Matrix4.h"

class Camera
{
    public:
    void SetPosition(const Vector3& position)
    {
        m_position = position;
    }

    void SetTarget(const Vector3& target)
    {
        m_target = target;
    }

    void SetAspectRatio(float aspectRatio)
    {
        m_aspectRatio = aspectRatio;
    }

    void SetVerticalFov(float verticalFov)
    {
        m_verticalFov = verticalFov;
    }

    void SetNearPlane(float nearPlane)
    {
        m_nearPlane = nearPlane;
    }

    void SetFarPlane(float farPlane)
    {
        m_farPlane = farPlane;
    }

    Matrix4 GetViewMatrix() const
    {
        return Matrix4::LookAt(m_position, m_target, {0.0f, 1.0f, 0.0f});
    }

    Matrix4 GetProjectionMatrix() const
    {
        return Matrix4::ReversedPerspective(m_verticalFov, m_aspectRatio, m_nearPlane, m_farPlane);
    }

    const Vector3& GetPosition() const
    {
        return m_position;
    }

    const Vector3& GetTarget() const
    {
        return m_target;
    }

    float GetVerticalFov() const
    {
        return m_verticalFov;
    }

    float GetAspectRatio() const
    {
        return m_aspectRatio;
    }

    float GetNearPlane() const
    {
        return m_nearPlane;
    }

    float GetFarPlane() const
    {
        return m_farPlane;
    }

    private:
    Vector3 m_position{0.0f, 0.0f, -5.0f};
    Vector3 m_target{0.0f, 0.0f, 0.0f};

    float m_verticalFov = 1.04719755f; // 60 degrees
    float m_aspectRatio = 16.0f / 9.0f;
    float m_nearPlane = 0.1f;
    float m_farPlane = 20000.0f;
};
