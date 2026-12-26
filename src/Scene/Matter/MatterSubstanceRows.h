#pragma once

#include "Renderer/Matter/MatterGpuTypes.h"

struct SubstanceData;

// Matter MP3b: one substance's GPU row from its constants (as FileSceneRuntime::ResolveSubstance and the asset editor's Substance
// preview use it): the motion, thermal, combustion, look and aerosol constants, colors in the working color space. The rows it turns
// into (frozen, melted, product), its glint row and its sprite atlas are the caller's (NoRow / none here).
MatterSubstanceGpu MatterSubstanceRow(const SubstanceData& data);
