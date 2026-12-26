#pragma once

#include <cstdlib>
#include <cstring>

// AIR humidity H0 (build/airhumidity/RC_Brief_H0.md): how the lit mist, the haze and the Matter sprites take their light. Each change has
// a revert switch, read once at start:
//   ENGINE_MIST_AMBIENT_LEGACY=1  the haze light cache's ratio over the open sky capped at 4, the mist's Ambient as a fraction of the
//                                 environment and the enclosed-air fill (ENGINE_MIST_INDOOR_FILL), as before H0. Default: the cache's
//                                 ratio over max(environment, a floor) without the cap, so that the mist and the sprites take the mean
//                                 light that arrives (MistRenderSettings::ambientScale times it), indoors and out, at night and with no
//                                 environment.
//   ENGINE_MIST_MULTISCATTER=0    the old phase blend for MistRenderSettings::multipleScattering. Default: three Wrenninge octaves for the
//                                 mist's sun and ambient (MistRenderSettings::multipleScatteringOctaves).
//   ENGINE_MIST_LIGHT_SHADOWS=0   table Lights unshadowed in mist and haze on frames without shadow maps (Path Tracing). Default: a
//                                 froxel volume of the 4 strongest Lights' visibility (EditorMist.hlsl CSMistLightShadows).
// AIR humidity H1 (RC_Brief_H1.md):
//   ENGINE_MIST_BILLOWS=0         the Billows detail mode draws as the Worley detail (MistRenderSettings::detailMode). Default: cloud-style
//                                 erosion of the mist's edges by the sky's billowy detail noise, stronger where the air turns.
// Header-only so that it needs no build-system change.
namespace MistLightingModel
{
    inline bool SwitchIs(const char* name, const char* value)
    {
        const char* setting = std::getenv(name);
        return setting != nullptr && std::strcmp(setting, value) == 0;
    }

    inline bool AmbientLegacy()
    {
        static const bool legacy = SwitchIs("ENGINE_MIST_AMBIENT_LEGACY", "1");
        return legacy;
    }

    inline bool MultipleScatteringOctaves()
    {
        static const bool octaves = !SwitchIs("ENGINE_MIST_MULTISCATTER", "0");
        return octaves;
    }

    inline bool LightShadows()
    {
        static const bool shadows = !SwitchIs("ENGINE_MIST_LIGHT_SHADOWS", "0");
        return shadows;
    }

    inline bool Billows()
    {
        static const bool billows = !SwitchIs("ENGINE_MIST_BILLOWS", "0");
        return billows;
    }
}
