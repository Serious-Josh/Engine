#pragma once

#include "Passes/PsrInPlaceReplacePass.h"

// Private output of an auxiliary job on the existing pipeline worker. No textures, histories, descriptor
// heaps or command lists. Retained compute objects can be re-adopted after ordinary NRD resource eviction.
struct PsrPipelinePreparation
{
    PsrInPlaceReplacePass replacement;

    ~PsrPipelinePreparation()
    {
        replacement.Shutdown();
    }
};
