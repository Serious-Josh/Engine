// Forward transparency F3: PSForward with the SHARC radiance cache (ForwardTransparency.hlsl), for Path Tracing frames whose mirror
// and diffuse rays read it. Compiled with native 16-bit types (ShaderCompiler::UsesNative16BitTypes), which NVIDIA's SHARC headers
// need; only when the headers are deployed (a packaged game: Feature::Sharc).

#define FORWARD_TRANSPARENCY_SHARC 1
#include "ForwardTransparency.hlsl"
