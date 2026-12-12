#pragma once

// Memory expansion phase A (build/memexp): a Debug diagnostics hook through which a verification harness observes, for the
// frames it captures, which tracked resources each pass transitions and which GPU timing region it is in. The hooks are
// null except while a harness captures, and the calls exist only in Debug builds with the local diagnostics
// (ENGINE_HAS_VERIFICATION); every other build compiles them away.

#if defined(ENGINE_HAS_VERIFICATION)

struct ID3D12Resource;

namespace FrameResourceObserver
{
    struct Hooks
    {
        // A tracked resource wrapper's transition request, whether or not it records a barrier (a request for the state the
        // resource is already in still marks a use by the current pass).
        void (*transition)(const void* commandList, ID3D12Resource* resource, unsigned int newState) = nullptr;
        // GpuTimestampProfiler::BeginRegion (begin true) and EndRegion.
        void (*region)(const void* commandList, unsigned int region, bool begin) = nullptr;
    };

    inline Hooks g_hooks;
}

#define ENGINE_OBSERVE_TRANSITION(observedList, observedResource, observedState) \
    do \
    { \
        if(FrameResourceObserver::g_hooks.transition) \
        { \
            FrameResourceObserver::g_hooks.transition(observedList, observedResource, static_cast<unsigned int>(observedState)); \
        } \
    } while(false)

#define ENGINE_OBSERVE_REGION(observedList, observedRegion, observedBegin) \
    do \
    { \
        if(FrameResourceObserver::g_hooks.region) \
        { \
            FrameResourceObserver::g_hooks.region(observedList, static_cast<unsigned int>(observedRegion), observedBegin); \
        } \
    } while(false)

#else

#define ENGINE_OBSERVE_TRANSITION(commandList, resource, state) static_cast<void>(0)
#define ENGINE_OBSERVE_REGION(commandList, region, begin) static_cast<void>(0)

#endif
