#pragma once

#include "Renderer/Shader/Shader.h"

#include <cstddef>
#include <string>

struct ID3D12Device5;
class ShaderLibrary;
class Pipeline;
class ComputePipeline;
class RayTracingPipeline;

// Live working color space switch (p2b). Every Pipeline, ComputePipeline and RayTracingPipeline registers itself while it
// exists and keeps how it was last built: its description, and its shaders by their ShaderLibrary key (a Shader pointer may
// belong to a worker's private library that is gone by then). RebuildAll builds every initialised one again from the current
// shader sources and compiler arguments - the working color space's WORKING_COLOR_SPACE define - and swaps the new objects
// into the same C++ object, so the passes that own them keep working without knowing. Root signatures come back as the same
// objects (D3D12 returns the existing root signature for an identical blob), so nothing that cached one goes stale.
// Call RebuildAll on the render thread with the GPU idle and no pipeline being built on another thread.
namespace PipelineRegistry
{
    // A shader as ShaderLibrary::Load finds it again. invalid: a shader that did not come from a ShaderLibrary (no name).
    struct ShaderKey
    {
        std::string path;
        std::string entryPoint;
        ShaderStage stage = ShaderStage::Vertex;
        bool valid = false;
    };

    // What one pipeline's Rebuild did. Idle: not initialised, or never built through Initialize (nothing to rebuild).
    enum class RebuildResult
    {
        Idle,
        Rebuilt,
        Skipped,
        Failed
    };

    ShaderKey KeyOf(const Shader* shader, ShaderStage stage);
    // The library's shader for the key (compiled now when the library does not hold it), or nullptr.
    const Shader* Resolve(ShaderLibrary& library, const ShaderKey& key);

    struct Report
    {
        std::size_t graphics = 0;
        std::size_t compute = 0;
        std::size_t rayTracing = 0;
        // Initialised pipelines that cannot be rebuilt (a shader without a library key): they keep their old objects.
        std::size_t skipped = 0;
        std::size_t failed = 0;
        // Rebuilt pipelines whose root signature came back as a different object (expected 0: D3D12 returns the existing root
        // signature for an identical blob). Non-zero means something that kept an old root signature may bind a released one.
        std::size_t rootSignaturesReplaced = 0;
        std::string replacedRootSignatures;
        double seconds = 0.0;
        std::string firstProblem;
    };

    Report RebuildAll(ID3D12Device5* device, ShaderLibrary& library);
    // A Rebuild got a different root signature object (Report::rootSignaturesReplaced).
    void NoteRootSignatureReplaced(const std::string& pipeline);

    void Register(Pipeline* pipeline);
    void Unregister(Pipeline* pipeline);
    void Register(ComputePipeline* pipeline);
    void Unregister(ComputePipeline* pipeline);
    void Register(RayTracingPipeline* pipeline);
    void Unregister(RayTracingPipeline* pipeline);
}
