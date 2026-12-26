#pragma once

#include "Scripting/ScriptHost.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

class Renderer;

// Matter MP6 (build/matter design 12.4): the scripts' view of Matter (namespace Matter). Requests are kept here and applied to the next
// published Matter frame (Engine::ApplyMatterScripts, MatterScripting.cpp): bursts become one-shot emitters in the volume containing
// their place, rates and volume switches override the scene's for the rest of the session.
class MatterScriptService final : public Scripting::MatterService
{
public:
    explicit MatterScriptService(const Renderer& renderer) :
        m_renderer(renderer)
    {
    }

    bool SpawnBurst(const Scripting::MatterBurstRequest& request) override;
    bool SetEmitterRate(const std::string& objectKey, float rate) override;
    bool SetVolumeEnabled(const std::string& objectKey, bool enabled) override;
    std::uint32_t EmitFromImpact(const float (&position)[3], float speed, float area) override;
    std::uint32_t GetVolumeCount(const std::string& objectKey) const override;

    // An impact's spray waiting for the next frame.
    struct Impact
    {
        float position[3] = {0.0f, 0.0f, 0.0f};
        float speed = 0.0f;
        float area = 0.0f;
    };

    // The requests not yet applied, and the session's overrides (by object key).
    std::vector<Scripting::MatterBurstRequest> bursts;
    std::vector<Impact> impacts;
    std::unordered_map<std::string, float> rates;
    std::unordered_map<std::string, bool> volumes;

    // A session ended (or the scene changed): nothing carries over.
    void Clear();

private:
    const Renderer& m_renderer;
};
