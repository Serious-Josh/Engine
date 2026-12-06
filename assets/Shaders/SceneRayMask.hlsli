#ifndef ENGINE_SCENE_RAY_MASK
#define ENGINE_SCENE_RAY_MASK

// Forward transparency F0: the instance mask of every scene ray (each TraceRay and TraceRayInline call, and the radiance
// trace wrappers' callers). Instance mask bit 0x04 is reserved for the forward-transparent parts' own instances (F4: the
// rays of Cutout shadows trace them on purpose); every other ray skips them. Scene instances use 0xFF, small props 0x01
// (TopLevelAccelerationStructure.cpp InstanceMaskFor) and hidden ones 0, so until an instance has 0x04 alone this mask
// changes no ray. PathTraceRayMask combines it with the small-prop culling.
static const uint SCENE_RAY_MASK = 0xFBu;

// F4 Cutout shadows (decision N4): the mask of shadow rays (the sun and Light shadow rays of every mode, RTXDI visibility,
// path-tracer NEE, the forward pass's sun ray). It adds 0x04, which only an instance made of forward materials with at least
// one Cutout material carries (TopLevelAccelerationStructure.cpp InstanceMaskFor), so only shadow rays meet such an instance,
// and they alpha-test it (MATERIAL_ALPHA_TEST_*_SHADOW). Without Cutout materials no instance has 0x04: no ray changes.
static const uint SHADOW_RAY_MASK = SCENE_RAY_MASK | 0x04u;

#endif
