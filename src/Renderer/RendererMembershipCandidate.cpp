#include "Renderer.h"
#include "Renderer/MeshArena.h"
#include "Renderer/TextureMemoryAllocator.h"
#include "Scene/FileSceneRuntime.h"
#include "Scene/ResidencyPacing.h"
#include "Scene/FileSceneAssetCatalog.h"
#include "Debug/StreamingTelemetry.h"
#include "Debug/MemoryReleaseLog.h"

#include <exception>

void Renderer::CollectBLASMemory()
{
    if (!m_commandContextInitialized)
    {
        return;
    }

    if (AccelerationStructureLedger::Enabled())
    {
        AccelerationStructureLedger::BeginFrame();
    }

    MemoryReleaseLog::BeginFrame(m_commandContext.GetLastSubmissionFenceValue(), m_commandContext.GetCompletedFenceValue());
    m_blasMemoryPool.Collect(m_commandContext.GetSubmissionLifetime(), m_commandContext.GetLastSubmissionFenceValue(),
        m_commandContext.GetCompletedFenceValue());
    MeshArena::Collect(m_commandContext.GetSubmissionLifetime(), m_commandContext.GetLastSubmissionFenceValue(),
        m_commandContext.GetCompletedFenceValue());
}

void Renderer::CollectTextureMemory()
{
    if (!m_commandContextInitialized)
    {
        return;
    }

    TextureMemoryAllocator::Collect(m_commandContext.GetSubmissionLifetime(),
        m_commandContext.GetLastSubmissionFenceValue(), m_commandContext.GetCompletedFenceValue());
    // Memory expansion phase C: retired material table slots and released shader-visible descriptors, behind the same fence.
    CollectMaterialSlots();
    m_resourceDescriptorHeap.Collect(m_commandContext.GetSubmissionLifetime(),
        m_commandContext.GetLastSubmissionFenceValue(), m_commandContext.GetCompletedFenceValue());
}

size_t Renderer::ReclaimIdleEditorDescriptors()
{
    // Never during recording: recorded but unsubmitted work may still reference an SRV.
    if (m_commandRecordingGeneration || m_activeRecordingGeneration)
    {
        return 0;
    }

    // Refresh both caches' view of completed GPU work so retirement checks use the latest fence.
    const auto completed = m_commandContext.GetCompletedFenceValue();
    m_textureThumbnails.SetCompletedFence(completed);
    m_materialPreviewRenderer.PollMeshThumbnailGPUCompletion(completed);

    const size_t textureThumbnails = m_textureThumbnails.ReleaseIdleDescriptors();
    const size_t meshThumbnails = m_materialPreviewRenderer.ReleaseIdleMeshThumbnailImages();
    return textureThumbnails + meshThumbnails;
}

std::optional<RayTracingSceneResources::ReplacementCandidate> Renderer::PrepareDXRMembershipCandidate(
    const FileSceneRuntime& runtime, FileSceneAssetCatalog& catalog,
    const std::vector<RayTracingSceneResources::ResidencyProposal>& proposals,
    unsigned int frameSlot, std::string& error, const FileSceneRuntime* membershipSource,
    RayTracingSceneResources::CandidateFailure* failure)
{
    // S0.0 diagnostics: the whole synchronous preparation (slot wait, allocation, uploads, recording, submission).
    const StreamingTelemetry::Scope prepareTiming(StreamingTelemetry::Metric::CandidatePrepareNs,
        StreamingTelemetry::Metric::CandidatePrepares);
    StreamingTelemetry::Add(StreamingTelemetry::Metric::CandidateProposals, proposals.size());
    error.clear();

    // Deferrals and rejections below are ordinary failures; only the candidate itself
    // classifies descriptor exhaustion.
    if (failure)
    {
        *failure = RayTracingSceneResources::CandidateFailure::Other;
    }

    if (m_scene->sceneResourceIdentity != (membershipSource ? membershipSource->GetScene() : runtime.GetScene()).GetIdentity() || !m_scene->sceneResourceLifetime ||
        m_scene->sceneInitializationAttempt.candidate || m_commandRecordingGeneration || m_resizeFailed ||
        m_scene->geometryUpdateFailed ||
        runtime.HasPreparedScene() || runtime.HasMaterialAssignment() || frameSlot >= CommandContext::FrameCount)
    {
        error = "Candidate preparation requires the active file scene and no conflicting transaction or recording.";
        return std::nullopt;
    }

    // One candidate is outstanding at a time: one that was dropped before its submission completed is waited for, on its own slot.
    // Published ones may still run on the GPU; the next takes another slot.
    m_scene->rayTracingScene.CollectReplacementCandidate(m_commandContext);

    if (!m_scene->rayTracingScene.HasReplacementCandidate())
    {
        m_candidateSlot = ResidencyPacing::OverlapEnabled() ? m_commandContext.SelectCandidateSlot() : CommandContext::CandidateSlot;
    }

    bool slotCompleted = false;

    {
        const StreamingTelemetry::Scope slotWaitTiming(StreamingTelemetry::Metric::CandidateSlotWaitNs);
        const StreamingTelemetry::SampleScope slotWaitSample(StreamingTelemetry::Sample::CandidateSlotWait);
        slotCompleted = m_commandContext.WaitForFrameFence(m_candidateSlot);
    }

    if (!slotCompleted)
    {
        error = "Candidate allocator fence wait failed; renderer requires checked recovery.";
        return std::nullopt;
    }

    m_scene->rayTracingScene.CollectReplacementCandidate(m_commandContext);

    try
    {
        std::optional<StreamingTelemetry::Scope> detailTiming(std::in_place, StreamingTelemetry::Metric::CandidateBuildNs);
        auto candidate = m_scene->rayTracingScene.PrepareReplacementCandidate(m_graphicsDevice.GetRayTracingDevice(),
            m_resourceDescriptorHeap, runtime, catalog, proposals, m_scene->materialPublication.desired.size(), error, membershipSource,
            failure);
        detailTiming.emplace(StreamingTelemetry::Metric::CandidateRecordNs);

        if (!candidate)
        {
            m_scene->rayTracingScene.CollectReplacementCandidate(m_commandContext);
            return std::nullopt;
        }

        candidate->m_rendererLifetime = m_scene->sceneResourceLifetime;

        const bool opened = [&]
        {
            const StreamingTelemetry::SampleScope sample(StreamingTelemetry::Sample::CandidateOpenList);
            return BeginTrackedRecording(m_candidateSlot);
        }();

        const auto record = [&]
        {
            const StreamingTelemetry::SampleScope sample(StreamingTelemetry::Sample::CandidateRecord);
            return m_scene->rayTracingScene.RecordReplacementCandidate(m_graphicsDevice.GetRayTracingDevice(),
                m_commandContext.GetRayTracingCommandList(), m_commandRecordingGeneration, error);
        };
        const auto close = [&]
        {
            const StreamingTelemetry::SampleScope sample(StreamingTelemetry::Sample::CandidateCloseList);
            return EndTrackedRecording();
        };

        if (!opened || !record() || !close())
        {
            if (m_commandRecordingGeneration && !m_commandSubmissionAttempted)
            {
                AbortTrackedRecording(); // Failed discard retains the candidate manager pin.
            }

            if (error.empty())
            {
                error = "Candidate command recording failed; resources remain retained until safe recovery.";
            }

            return std::nullopt;
        }

        const StreamingTelemetry::SampleScope submitSample(StreamingTelemetry::Sample::CandidateSubmit);

        if (!ExecuteTrackedRecording(m_candidateSlot))
        {
            error = "Candidate submission failed or is uncertain; retaining resources for checked recovery.";
            return std::nullopt;
        }

        return candidate;
    }
    catch (const std::exception& exception)
    {
        if (m_commandRecordingGeneration && !m_commandSubmissionAttempted)
        {
            AbortTrackedRecording();
        }

        error = "Candidate preparation failed: " + std::string(exception.what());
        m_scene->rayTracingScene.CollectReplacementCandidate(m_commandContext);
        return std::nullopt;
    }
}

RayTracingSceneResources::CandidateStatus Renderer::PollDXRMembershipCandidate(
    const RayTracingSceneResources::ReplacementCandidate& candidate, const FileSceneRuntime& runtime,
    FileSceneAssetCatalog& catalog, std::string& error) const
{
    error.clear();

    if (!candidate.m_rendererLifetime || candidate.m_rendererLifetime != m_scene->sceneResourceLifetime ||
        m_scene->sceneResourceIdentity != runtime.GetScene().GetIdentity())
    {
        error = "Candidate belongs to an obsolete renderer scene-resource lifetime.";
        return RayTracingSceneResources::CandidateStatus::Stale;
    }

    try
    {
        return m_scene->rayTracingScene.PollReplacementCandidate(candidate, m_commandContext, runtime, catalog, error);
    }
    catch (const std::exception& exception)
    {
        error = "Candidate validation failed: " + std::string(exception.what());
        return RayTracingSceneResources::CandidateStatus::Stale;
    }
}

