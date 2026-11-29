#include "Time.h"

#if defined(ENGINE_HAS_VERIFICATION)
#include <cmath>
#include <cstdlib>
#include <string>
#endif

void Time::Initialize()
{
    m_previousTime = Clock::now();

#if defined(ENGINE_HAS_VERIFICATION)
    if(const char* fixed = std::getenv("ENGINE_VERIFICATION_FIXED_FRAME_TIME"); fixed != nullptr && *fixed != '\0')
    {
        char* end = nullptr;
        const double seconds = std::strtod(fixed, &end);

        // Only a positive finite number is accepted; anything else keeps measured time.
        if(end != fixed && *end == '\0' && std::isfinite(seconds) && seconds > 0.0)
        {
            m_fixedDeltaForVerification = seconds;
        }
    }
#endif
}

void Time::Update()
{
    const Clock::time_point currentTime = Clock::now();

    m_deltaTime = std::chrono::duration<double>(currentTime - m_previousTime).count();

    m_previousTime = currentTime;

#if defined(ENGINE_HAS_VERIFICATION)
    if(m_fixedDeltaForVerification)
    {
        m_deltaTime = *m_fixedDeltaForVerification;
    }
#endif
}

double Time::GetDeltaTime() const
{
    return m_deltaTime;
}

#if defined(ENGINE_HAS_VERIFICATION)
void Time::SetFixedDeltaForVerification(std::optional<double> seconds)
{
    m_fixedDeltaForVerification = seconds;
}
#endif
