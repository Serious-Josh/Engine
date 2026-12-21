#pragma once

#include <chrono>
#include <optional>

class Time
{
    public:
    void Initialize();
    void Update();

    double GetDeltaTime() const;

#if defined(ENGINE_HAS_VERIFICATION)
    // Verification builds only: every frame reports exactly `seconds` instead of the measured wall-clock delta, so frame
    // time cannot reach rendering state (exposure adaptation, the sky clock, AIR, scripts and physics in Play). Read from
    // ENGINE_VERIFICATION_FIXED_FRAME_TIME=<seconds> at Initialize; a verifier may also set or clear it. Release and
    // non-verification builds always measure.
    void SetFixedDeltaForVerification(std::optional<double> seconds);

    // True while frames report a fixed delta: rendering state must then not depend on wall-clock timing anywhere.
    bool HasFixedDeltaForVerification() const
    {
        return m_fixedDeltaForVerification.has_value();
    }
#endif

    private:
    using Clock = std::chrono::steady_clock;

    Clock::time_point m_previousTime;

    double m_deltaTime = 0.0;

#if defined(ENGINE_HAS_VERIFICATION)
    std::optional<double> m_fixedDeltaForVerification;
#endif
};
