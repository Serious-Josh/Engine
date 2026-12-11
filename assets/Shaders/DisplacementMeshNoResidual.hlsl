// The pixel shaders of DisplacementMesh.hlsl without the residual parallax march (ENGINE_DISPLACEMENT_RESIDUAL=0, a
// comparison switch, off by default): displaced pixels shade the drawn geometry alone.
#define DISPLACEMENT_NO_RESIDUAL
#include "DisplacementMesh.hlsl"
