#pragma once

#include "assets/MeshImportUnits.h"

// Asset editor tabs AE5: the mesh import settings (units, vertex colors, levels of detail, wind), as the Asset Browser's
// Import Units dialog drew them; now the mesh tab's Import section. Edits the draft in place.
void DrawMeshImportUnitsFields(MeshImportUnits& draft, float& manualScale);
