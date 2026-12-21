#include "Debug/MemoryRegistry.h"
#include "Debug/MemoryReleaseLog.h"

// Linked by every EngineCore consumer except the Editor, whose MemoryRegistry.cpp object takes precedence over this
// library member. Keep this file's function set identical to MemoryRegistry.cpp: the linker then never loads this
// member into the Editor, and never loads MemoryRegistry.cpp into anything else. MemoryMonitorDisabled.cpp and
// MemoryProfilerWindowDisabled.cpp are separate members for the same reason, so each real file replaces only its own.

namespace MemoryRegistry
{
    void TrackResource(ID3D12Resource* resource, MemoryCategory category)
    {
        // Diagnostics only; off by default.
        MemoryReleaseLog::Watch(resource, CategoryName(category));
    }

    MemoryRegistrySnapshot Snapshot()
    {
        return {};
    }

    bool IsTracked(ID3D12Resource*)
    {
        return false;
    }

    std::optional<MemoryResourceRecord> FindTrackedResource(ID3D12Resource*)
    {
        return std::nullopt;
    }

    MemoryCategory PushAttribution(MemoryCategory)
    {
        return MemoryCategory::Unattributed;
    }

    void PopAttribution(MemoryCategory)
    {
    }
}
