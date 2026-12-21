// The haze light cache's trace with the SHARC radiance cache (HazeVisibility.hlsl CSTraceLight), for Path Tracing frames. Compiled with
// native 16-bit types (ShaderCompiler::UsesNative16BitTypes), which NVIDIA's SHARC headers need; only when the headers are deployed (a
// packaged game: Feature::Sharc).

#define HAZE_SHARC 1
#include "HazeVisibility.hlsl"
