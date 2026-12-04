#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string_view>

// Mesh loading diagnostics (mesh loading design, step P0). Observational only. Off unless the process starts with
// ENGINE_MESH_LOAD_TIMING set; disabled, every call is one cached flag test.
//
// Enabled, it logs one line per event, each prefixed "MESHLOAD|":
// - MESHLOAD|activate|session=..        automatic mesh residency started (t=0 of the lines below)
// - MESHLOAD|job|..                     one preparation worker stage: pin, digests, Assimp parse, conversion, tangents,
//                                       flatten, peak process commit growth while it ran, result size
// - MESHLOAD|batch|..                   one published residency batch: objects, staging CPU, frames and CPU per frame
//                                       until publication
// - MESHLOAD|hash|..                    content bytes SHA-256 hashed so far, main thread and other threads
// Times are wall-clock milliseconds; t= is milliseconds since the last activate line.
namespace MeshLoadTiming
{
    bool Enabled();

    using Clock = std::chrono::steady_clock;

    // Milliseconds since the last MarkActivation (or process start).
    double Since();
    void MarkActivation(std::uint64_t session, std::size_t eligible);

    // Every full content digest of a mesh, texture or material source (any thread).
    void AddHashedBytes(std::uint64_t bytes);
    void ReportHashedBytes(std::string_view label);

    // ModelImporter's split of one import on the calling thread. Reset by BeginImport, read by TakeImport.
    struct ImportSplit
    {
        double parseMilliseconds = 0.0;
        double convertMilliseconds = 0.0;
        double tangentMilliseconds = 0.0;
        double flattenMilliseconds = 0.0;
        std::uint64_t assimpSceneBytes = 0;
        std::uint64_t meshes = 0;
        // Vertices after welding, before tangent generation may split some (counted even when timing is off; the ufbx
        // parity check reads it).
        std::uint64_t weldedVertices = 0;
    };

    void BeginImport();
    ImportSplit& CurrentImport();
    ImportSplit TakeImport();

    // Samples process commit (private bytes) every millisecond on a helper thread while alive; PeakGrowthBytes is the highest
    // value seen minus the value at construction. Process-wide, so it is per-import only while one import runs at a time.
    class CommitPeakSampler
    {
    public:
        CommitPeakSampler();
        ~CommitPeakSampler();
        CommitPeakSampler(const CommitPeakSampler&) = delete;
        CommitPeakSampler& operator=(const CommitPeakSampler&) = delete;

        std::uint64_t PeakGrowthBytes() const;

    private:
        struct State;
        State* m_state = nullptr;
    };

    // Adds the scope's wall-clock milliseconds to `target` (when enabled).
    class AddScope
    {
    public:
        explicit AddScope(double& target) noexcept
            : m_target(Enabled() ? &target : nullptr), m_start(m_target ? Clock::now() : Clock::time_point{})
        {
        }

        ~AddScope()
        {
            if(m_target)
            {
                *m_target += std::chrono::duration<double, std::milli>(Clock::now() - m_start).count();
            }
        }

        AddScope(const AddScope&) = delete;
        AddScope& operator=(const AddScope&) = delete;

    private:
        double* m_target;
        Clock::time_point m_start;
    };

    // Residency batches (main thread): staged, CPU of each frame while outstanding, published or dropped.
    void BatchStaged(std::size_t objects, double stageMilliseconds);
    void BatchFrame(double residencyMilliseconds, double acceptMilliseconds);
    void BatchPublished(std::size_t objects);
    void BatchDropped();

    void Log(std::string_view line);
}
