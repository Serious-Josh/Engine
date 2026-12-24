#include "Scene/MeshResidencyPublication.h"

#include "Debug/MeshLoadTiming.h"
#include "Debug/StreamingTelemetry.h"
#include "Renderer/Renderer.h"
#include "Scene/FileSceneAssetCatalog.h"
#include "Scene/FileSceneRuntime.h"
#include "Scene/ResidencyPacing.h"
#include "Scene/SceneEcsShadow.h"

#include <exception>
#include <optional>
#include <cassert>
#include <vector>
#include <new>
#include <string_view>
#include <utility>

static_assert(FileSceneRuntime::MaxMeshResidencyBatch == RayTracingSceneResources::MaxCandidateProposals,
    "One renderer candidate must be able to carry every entry of a residency batch.");

bool MeshResidencyPublication::PreparedProof::Holds(const Renderer& renderer, const FileSceneRuntime& runtime) const
{
    const Scene& scene = runtime.GetScene();
    // C9: a split batch prepares in the frame after staging (ResidencyPacing::PreparationSplitEnabled).
    const std::uint64_t serial = renderer.GetFrameSerial();
    const bool frameHolds = frame == serial || (ResidencyPacing::PreparationSplitEnabled() && frame + 1 == serial);
    return pins && frameHolds && authored == runtime.GetAuthoredStamp() &&
        residencyRevision == runtime.GetResidencyRevision() && structureRevision == scene.GetStructureRevision() &&
        bindingSequence == scene.GetBindingSequence();
}

MeshResidencyPublication::Readiness MeshResidencyPublication::Check(Renderer& renderer,
    const FileSceneRuntime& runtime, FileSceneAssetCatalog& catalog, const MeshResidencyToken& sceneToken,
    const RayTracingSceneResources::ReplacementCandidate& candidate, unsigned int frameSlot)
{
    return CheckPrepared(renderer, runtime, catalog, sceneToken, candidate, frameSlot, nullptr, nullptr);
}

MeshResidencyPublication::Readiness MeshResidencyPublication::CheckPrepared(Renderer& renderer,
    const FileSceneRuntime& runtime, FileSceneAssetCatalog& catalog, const MeshResidencyToken& sceneToken,
    const RayTracingSceneResources::ReplacementCandidate& candidate, unsigned int frameSlot,
    std::optional<MeshResidencySourcePins>* sourcePins,
    RayTracingSceneResources::AdoptionEvidence* adoptionEvidence, MeshResidencySourcePins* preparedPins)
{
    const auto result = [](Status status, std::string message, std::string failedObjectID = {})
    {
        Readiness readiness;
        readiness.status = status;
        readiness.message = std::move(message);
        readiness.failedObjectID = std::move(failedObjectID);
        return readiness;
    };

    // Establish the active transaction and renderer association before any GPU
    // polling, source validation or fallible adoption staging.
    if (!runtime.m_meshResidency || runtime.m_meshResidency->token != sceneToken ||
        sceneToken.runtimeIdentity != runtime.GetRuntimeIdentity() || !renderer.m_scene->sceneResourceLifetime ||
        renderer.m_scene->sceneResourceIdentity != runtime.GetScene().GetIdentity())
    {
        return result(Status::Stale, "Scene preparation token or active renderer scene session changed.");
    }

    if (frameSlot >= CommandContext::FrameCount)
    {
        return result(Status::Unsupported, "Publication readiness requires a valid renderer frame slot.");
    }

    // Preserve failure/retry precedence at the exclusive publication boundary.
    if (renderer.m_commandSubmissionAttempted || renderer.m_resizeFailed ||
        renderer.m_scene->sceneInitializationAttempt.failed)
    {
        return result(Status::Failed, "Renderer submission or resource state requires checked recovery.");
    }

    if (runtime.HasPreparedScene() || runtime.HasMaterialAssignment() ||
        renderer.m_scene->sceneInitializationAttempt.candidate ||
        renderer.m_commandRecordingGeneration || renderer.m_activeRecordingGeneration)
    {
        return result(Status::Retry, "Finish the outstanding scene transaction or command recording before publication.");
    }

    if (renderer.m_scene->geometryUpdateFailed || !renderer.m_scene->materialPublication.revision)
    {
        return result(Status::Failed, "Renderer geometry state requires checked recovery.");
    }

    auto& resources = renderer.m_scene->rayTracingScene;

    if (!resources.m_membership || resources.m_membership->submissionUncertain)
    {
        return result(Status::Failed, "Active membership submission certainty is unavailable.");
    }

    if (!resources.CanRetireActiveMembership())
    {
        return result(Status::Retry, "Active membership is still recorded or the snapshot retirement queue is full.");
    }

    std::string error;
    std::string failedObjectID;

    try
    {
        // S0.3: every check below still runs; the per-object metadata lookups inside them share one whole-scene validation.
        // CheckPrepared reads the runtime only (it is const here), so the pass cannot span a mutation.
        const FileSceneRuntime::MetadataValidationPass metadataPass(runtime);

        // A superseded scene binding is rejected, naming its object, even while GPU preparation is pending.
        // This identity check acquires no source lock and performs no GPU work.
        std::optional<StreamingTelemetry::Scope> detailTiming;

        // Poll proves completion/provenance, then current bindings and transforms.
        std::string candidateError;
        detailTiming.emplace(StreamingTelemetry::Metric::PublicationPollNs);
        const auto candidateStatus = renderer.PollDXRMembershipCandidate(candidate, runtime, catalog, candidateError);
        detailTiming.emplace(StreamingTelemetry::Metric::PublicationIdentityNs);

        // A ready batch's identity is checked with its sources below.
        if (candidateStatus != RayTracingSceneResources::CandidateStatus::Ready &&
            !runtime.ValidatePreparedMeshResidencyIdentity(sceneToken, catalog, &error, &failedObjectID))
        {
            return result(Status::Stale, std::move(error), std::move(failedObjectID));
        }

        detailTiming.reset();
        error = std::move(candidateError);

        if (candidateStatus == RayTracingSceneResources::CandidateStatus::Pending)
        {
            return result(Status::Retry, "Await candidate GPU completion before publication validation.");
        }

        if (candidateStatus == RayTracingSceneResources::CandidateStatus::Stale)
        {
            return result(Status::Stale, std::move(error));
        }

        if (candidateStatus == RayTracingSceneResources::CandidateStatus::Failed)
        {
            return result(Status::Failed, std::move(error));
        }

        // All GPU work is complete. Validation may allocate/hash, but cannot
        // load material resources or submit work. Advisory Check releases these
        // pins; final acceptance moves them to its caller and holds them through
        // commit. The pass ends with this function, before any later recording.
        const FileSceneAssetCatalog::ValidationPass validationPass(catalog);
        detailTiming.emplace(StreamingTelemetry::Metric::PublicationSourceValidationNs);
        MeshResidencySourcePins sources;

        if (preparedPins)
        {
            sources = std::move(*preparedPins);
#ifndef NDEBUG
            if (!runtime.ValidatePreparedMeshResidency(sceneToken, catalog, &error, &failedObjectID))
            {
                SceneEcsShadow::ReportFailure("MeshResidencyPublication", "a batch changed behind its preparation: " + error);
                sources = {};
            }
#endif
        }
        else
        {
            sources = runtime.ValidatePreparedMeshResidency(sceneToken, catalog, &error, &failedObjectID);
        }

        detailTiming.reset();

        if (!sources)
        {
            return result(Status::Stale, std::move(error), std::move(failedObjectID));
        }

        // Match every staged entry to its proposal and stage registry/retirement
        // capacity while the sources remain pinned. This may allocate; it
        // transfers no ownership.
        const auto& entries = runtime.m_meshResidency->entries;
        std::vector<RayTracingSceneResources::AdoptionEntry> adoptionEntries;
        adoptionEntries.reserve(entries.size());

        for (const auto& entry : entries)
        {
            adoptionEntries.push_back({entry.selection.objectID, entry.selection.runtimeIndex, &entry.candidate,
                entry.fallback, &entry.runtimeSlots});
        }

        RayTracingSceneResources::AdoptionEvidence evidence;
        detailTiming.emplace(StreamingTelemetry::Metric::PublicationAdoptionNs);
        const auto adoption = resources.PrepareCandidateAdoption(candidate, adoptionEntries,
            renderer.m_scene->materialPublication.desired.size(), evidence, error, &failedObjectID);
        detailTiming.reset();

        if (adoption == RayTracingSceneResources::AdoptionReadiness::Unsupported)
        {
            return result(Status::Unsupported, std::move(error), std::move(failedObjectID));
        }

        if (adoption != RayTracingSceneResources::AdoptionReadiness::Ready)
        {
            return result(Status::Stale, std::move(error), std::move(failedObjectID));
        }

        // Selection compatibility follows adoption staging; even a Retry here
        // leaves the active registry and scene bindings unchanged.
        for (const auto& entry : entries)
        {
            const auto& layout = entry.candidate.mesh->GetVertexLayout();

            if (renderer.m_selectionMaskPass.IsInitialized())
            {
                if (!renderer.m_selectionMaskPass.IsCompatible(layout))
                {
                    return result(Status::Unsupported, "Arriving mesh is incompatible with the active selection-mask pipeline.",
                        entry.selection.objectID);
                }
            }
            else if (!renderer.m_selectionMaskCandidate ||
                renderer.m_selectionMaskCandidateLifetime != renderer.m_scene->sceneResourceLifetime ||
                !renderer.m_selectionMaskCandidate->IsCompatible(layout))
            {
                return result(Status::Retry, "Prepare a compatible selection-mask pipeline for this renderer lifetime.");
            }
        }

        // Material parameter/texture revisions preserve the index layout and
        // are compatible when current binding epochs, pointers, GPU indices and
        // table cardinality still match. First use must upload the latest desired
        // material revision through the existing per-frame material-table path.
        Readiness readiness;
        readiness.status = Status::Ready;
        readiness.runtimeIdentity = runtime.GetRuntimeIdentity();
        readiness.rendererLifetime = renderer.m_scene->sceneResourceLifetime;

        readiness.materialRevision = renderer.m_scene->materialPublication.revision;
        readiness.candidateFence = evidence.fence;
        readiness.fenceLifetime = evidence.fenceLifetime;

        if (sourcePins)
        {
            sourcePins->emplace(std::move(sources));
        }

        if (adoptionEvidence)
        {
            *adoptionEvidence = evidence;
        }

        return readiness;
    }
    catch (const std::bad_alloc&)
    {
        return result(Status::Retry, "Deferred: publication storage reservation failed; active bindings are unchanged.");
    }
    catch (const std::exception& exception)
    {
        return result(Status::Stale, "Publication readiness validation failed: " + std::string(exception.what()));
    }
}

bool MeshResidencyPublication::CanPrepareGeometry(const Renderer& renderer, const FileSceneRuntime& runtime) noexcept
{
    return renderer.m_scene->sceneResourceLifetime && renderer.m_scene->sceneResourceIdentity == runtime.GetScene().GetIdentity() &&
        !renderer.m_scene->sceneInitializationAttempt.candidate && !renderer.m_scene->sceneInitializationAttempt.failed &&
        !renderer.m_commandRecordingGeneration && !renderer.m_activeRecordingGeneration &&
        !renderer.m_commandSubmissionAttempted && !renderer.m_resizeFailed && !renderer.m_scene->geometryUpdateFailed &&
        !runtime.HasPreparedScene() && !runtime.HasMaterialAssignment();
}

bool MeshResidencyPublication::PrepareSelectionMask(Renderer& renderer, const FileSceneRuntime& runtime,
    FileSceneAssetCatalog& catalog, const MeshResidencyToken& sceneToken, std::string& error)
{
    error.clear();

    if (!CanPrepareGeometry(renderer, runtime))
    {
        error = "Selection-mask preparation requires the active scene and an idle, valid renderer boundary.";
        return false;
    }

    try
    {
        auto sources = runtime.ValidatePreparedMeshResidency(sceneToken, catalog, &error);
        return sources && PrepareValidatedSelectionMask(renderer, runtime, error);
    }
    catch (const std::exception& exception)
    {
        error = "Selection-mask preparation failed: " + std::string(exception.what());
        return false;
    }
}

bool MeshResidencyPublication::PrepareValidatedSelectionMask(Renderer& renderer, const FileSceneRuntime& runtime, std::string& error)
{
    try
    {
        // One selection-mask pipeline serves the whole batch, so every entry must
        // share the first entry's layout.
        const auto& entries = runtime.m_meshResidency->entries;
        const auto& layout = entries.front().candidate.mesh->GetVertexLayout();

        const auto sameLayout = [&](const VertexLayout& other)
        {
            const auto& expected = layout.GetAttributes();
            const auto& actual = other.GetAttributes();

            if (other.GetStride() != layout.GetStride() || actual.size() != expected.size())
            {
                return false;
            }

            for (std::size_t index = 0; index < expected.size(); ++index)
            {
                const bool sameSemantic = expected[index].semantic && actual[index].semantic &&
                    std::string_view(expected[index].semantic) == actual[index].semantic;

                if (!sameSemantic || expected[index].semanticIndex != actual[index].semanticIndex ||
                    expected[index].type != actual[index].type || expected[index].offset != actual[index].offset)
                {
                    return false;
                }
            }

            return true;
        };

        for (const auto& entry : entries)
        {
            if (!sameLayout(entry.candidate.mesh->GetVertexLayout()))
            {
                error = "Residency batch entries use different vertex layouts: " + entry.selection.objectID;
                return false;
            }
        }

        bool position = false;

        for (const auto& attribute : layout.GetAttributes())
        {
            const auto format = VertexLayout::GetDXGIFormat(attribute.type);
            const unsigned int size = attribute.type == VertexAttributeType::Float || attribute.type == VertexAttributeType::UInt ? 4 :
                attribute.type == VertexAttributeType::Float2 ? 8 :
                attribute.type == VertexAttributeType::Float3 ? 12 : 16;

            if (!attribute.semantic || format == DXGI_FORMAT_UNKNOWN || attribute.offset > layout.GetStride() ||
                size > layout.GetStride() - attribute.offset)
            {
                error = "Invalid selection-mask vertex layout.";
                return false;
            }

            if (std::string_view(attribute.semantic) == "POSITION" && attribute.semanticIndex == 0 &&
                attribute.type == VertexAttributeType::Float3)
            {
                position = true;
            }
        }

        if (!position)
        {
            error = "Selection-mask layout requires float3 POSITION0.";
            return false;
        }

        if (renderer.m_selectionMaskPass.IsInitialized())
        {
            if (!renderer.m_selectionMaskPass.IsCompatible(layout))
            {
                error = "Arriving mesh is incompatible with the active selection-mask pipeline.";
                return false;
            }

            return true;
        }

        if (renderer.m_selectionMaskCandidateLifetime == renderer.m_scene->sceneResourceLifetime &&
            renderer.m_selectionMaskCandidate && renderer.m_selectionMaskCandidate->IsCompatible(layout))
        {
            return true;
        }

        auto candidate = std::make_unique<Renderer::SelectionMaskPipelineCandidate>();

        if (!candidate->Initialize(renderer.m_graphicsDevice.GetDevice(), renderer.m_shaderLibrary, layout))
        {
            error = "Selection-mask pipeline preparation failed; active renderer is unchanged.";
            return false;
        }

        renderer.m_selectionMaskCandidate.swap(candidate);
        renderer.m_selectionMaskCandidateLifetime = renderer.m_scene->sceneResourceLifetime;
        return true;
    }
    catch (const std::exception& exception)
    {
        error = "Selection-mask preparation failed: " + std::string(exception.what());
        return false;
    }
}

void MeshResidencyPublication::CancelSelectionMask(Renderer& renderer) noexcept
{
    renderer.m_selectionMaskCandidate.reset();
    renderer.m_selectionMaskCandidateLifetime = 0;
}

void MeshResidencyPublication::KeepStagedChecks(const Renderer& renderer, const FileSceneRuntime& runtime,
    const MeshResidencyToken& sceneToken, MeshResidencySourcePins&& pins)
{
    m_stagedProof.reset();

    if (pins && ResidencyPacing::ReuseStagedChecksEnabled())
    {
        const Scene& scene = runtime.GetScene();
        m_stagedProof.emplace(std::move(pins), runtime.GetAuthoredStamp(), runtime.GetResidencyRevision(),
            scene.GetStructureRevision(), scene.GetBindingSequence(), renderer.GetFrameSerial());
        m_stagedToken = sceneToken;
    }
}

bool MeshResidencyPublication::Prepare(Renderer& renderer, const FileSceneRuntime& runtime,
    FileSceneAssetCatalog& catalog, const MeshResidencyToken& sceneToken, std::string& error)
{
    error.clear();

    const StreamingTelemetry::SampleScope prepareSample(StreamingTelemetry::Sample::ResidencyPrepare);
    // Serves this one attempt.
    std::optional<PreparedProof> staged = std::exchange(m_stagedProof, std::nullopt);

    if (std::this_thread::get_id() != m_thread || m_candidate)
    {
        error = "Publication preparation requires the coordinator thread and no outstanding candidate.";
        return false;
    }

    // Mesh loading P5 diagnostics: the parts of one candidate preparation.
    struct PreparationSplit
    {
        double selection = 0.0, validation = 0.0, membership = 0.0;
        size_t entries = 0;
        ~PreparationSplit()
        {
            if (MeshLoadTiming::Enabled())
            {
                MeshLoadTiming::Log("candidate|entries=" + std::to_string(entries) + "|selectionMs=" +
                    std::to_string(selection) + "|validationMs=" + std::to_string(validation) + "|membershipMs=" +
                    std::to_string(membership));
            }
        }
    } split;

    try
    {
        std::vector<RayTracingSceneResources::ResidencyProposal> proposals;
        std::optional<PreparedProof> proof;

        {
            // Closes before candidate recording; no pass pin spans GPU work.
            const FileSceneAssetCatalog::ValidationPass validationPass(catalog);
            // S0.3: the selection-mask and source validations below look up every staged entry; one whole-scene metadata
            // validation serves them (the runtime is const here).
            const FileSceneRuntime::MetadataValidationPass metadataPass(runtime);

            if (!CanPrepareGeometry(renderer, runtime))
            {
                error = "Selection-mask preparation requires the active scene and an idle, valid renderer boundary.";
                return false;
            }

            std::optional<MeshLoadTiming::AddScope> validationTiming(std::in_place, split.validation);
            std::optional<StreamingTelemetry::SampleScope> sourcesSample(std::in_place, StreamingTelemetry::Sample::PrepareSources);
            const bool stagedHolds = staged && m_stagedToken == sceneToken && staged->Holds(renderer, runtime) &&
                runtime.ValidatePreparedMeshResidencyTransaction(sceneToken, catalog, &error);
            MeshResidencySourcePins sources = stagedHolds ? std::move(staged->pins) :
                runtime.ValidatePreparedMeshResidency(sceneToken, catalog, &error);
#ifndef NDEBUG
            if (std::string again; stagedHolds && !runtime.ValidatePreparedMeshResidency(sceneToken, catalog, &again))
            {
                Log::Error("Mesh residency: staging's answer differs from a whole check: " + again);
                error = again;
                return false;
            }
#endif
            sourcesSample.reset();
            validationTiming.reset();

            if (!sources)
            {
                return false;
            }

            const MeshLoadTiming::AddScope selectionTiming(split.selection);

            {
                const StreamingTelemetry::SampleScope maskSample(StreamingTelemetry::Sample::PrepareSelectionMask);

                if (!PrepareValidatedSelectionMask(renderer, runtime, error))
                {
                    return false;
                }
            }

            const auto& entries = runtime.m_meshResidency->entries;
            split.entries = entries.size();
            proposals.reserve(entries.size());
            // The proof below keeps the pins while the candidate is made, so it need not resolve and check the objects again.
            const bool reuse = ResidencyPacing::ReuseStagedChecksEnabled();

            for (const auto& entry : entries)
            {
                proposals.push_back({entry.selection.objectID, entry.selection.entity, entry.selection.runtimeIndex, entry.candidate,
                    reuse ? &entry.selection : nullptr});
            }

            // A batch published in this frame keeps its pins until then; nothing waits for the GPU in between.
            if (ResidencyPacing::OverlapEnabled() && ResidencyPacing::PreparedRecordsEnabled())
            {
                const Scene& scene = runtime.GetScene();
                proof.emplace(std::move(sources), runtime.GetAuthoredStamp(), runtime.GetResidencyRevision(),
                    scene.GetStructureRevision(), scene.GetBindingSequence(), renderer.GetFrameSerial());
            }
        } // Otherwise the source pins are released before command recording/submission.

        std::optional<MeshLoadTiming::AddScope> membershipTiming(std::in_place, split.membership);
        auto candidate = renderer.PrepareDXRMembershipCandidate(runtime, catalog, proposals,
            renderer.GetFrameSlot(), error);
        membershipTiming.reset();

        if (!candidate)
        {
            return false;
        }

        m_candidate = std::move(candidate);
        m_proof = std::move(proof);
        m_sceneToken = sceneToken;
        m_rendererLifetime = renderer.m_scene->sceneResourceLifetime;
        m_submitted = std::chrono::steady_clock::now();
        m_boundaries = 0;
        return true;
    }
    catch (const std::exception& exception)
    {
        error = "Publication coordinator preparation failed: " + std::string(exception.what());
        return false;
    }
}

MeshResidencyPublication::AcceptanceResult MeshResidencyPublication::PublishAtBoundary(
    Renderer& renderer, FileSceneRuntime& runtime, FileSceneAssetCatalog& catalog)
{
    if (std::this_thread::get_id() != m_thread)
    {
        return {Status::Failed, "Final acceptance requires the coordinator thread."};
    }

    if (!m_candidate)
    {
        return {Status::Retry, "No coordinated mesh residency candidate is prepared."};
    }

    // S0.0 diagnostics: every boundary attempt with a candidate, including Retry results.
    const StreamingTelemetry::Scope publicationTiming(StreamingTelemetry::Metric::PublicationNs,
        StreamingTelemetry::Metric::PublicationAttempts);
    const StreamingTelemetry::SampleScope publishSample(StreamingTelemetry::Sample::ResidencyPublish);
    ++m_boundaries;

    if (runtime.GetRuntimeIdentity() != m_sceneToken.runtimeIdentity ||
        renderer.m_scene->sceneResourceLifetime != m_rendererLifetime ||
        renderer.m_scene->sceneResourceIdentity != runtime.GetScene().GetIdentity())
    {
        Cancel();
        return {Status::Stale, "Coordinated candidate belongs to an obsolete scene or renderer lifetime."};
    }

    // Intentionally repeat advisory validation after intervening editor/asset changes.
    // CheckPrepared repeats identity, GPU provenance/completion, every effective binding,
    // current transforms, selection layout and ownership/retirement prerequisites.
    // Transform refresh may submit candidate-only work and necessarily returns Retry.
    std::optional<MeshResidencySourcePins> sourcePins;
    RayTracingSceneResources::AdoptionEvidence evidence;
    // Serves this one attempt; a later boundary validates again.
    std::optional<PreparedProof> proof = std::exchange(m_proof, std::nullopt);
    auto readiness = CheckPrepared(renderer, runtime, catalog, m_sceneToken, *m_candidate,
        renderer.GetFrameSlot(), &sourcePins, &evidence, proof && proof->Holds(renderer, runtime) ? &proof->pins : nullptr);
    AcceptanceResult result{readiness.status, std::move(readiness.message)};
    result.failedObjectID = std::move(readiness.failedObjectID);

    if (result.status == Status::Stale || result.status == Status::Unsupported || result.status == Status::Failed)
    {
        Cancel();
    }

    if (result.status != Status::Ready)
    {
        return result;
    }

    // Ordinary readiness is complete. Every unique source stays pinned through the noexcept commit; result strings
    // already exist.
    assert(sourcePins && static_cast<bool>(*sourcePins));
    result.published = true;
    StreamingTelemetry::Add(StreamingTelemetry::Metric::Publications, 1);
    StreamingTelemetry::Add(StreamingTelemetry::Metric::PublicationEntries, m_sceneToken.entryCount);
    StreamingTelemetry::AddSample(StreamingTelemetry::Sample::ResidencyInFlight, StreamingTelemetry::ElapsedNanoseconds(m_submitted));
    StreamingTelemetry::AddSample(StreamingTelemetry::Sample::ResidencyBoundaries, m_boundaries);
    const StreamingTelemetry::Scope applyTiming(StreamingTelemetry::Metric::PublicationApplyNs);
    ApplyPreparedPublication(renderer, runtime, evidence);
    return result;
}

void MeshResidencyPublication::Cancel() noexcept
{
    // Dropping the handle never frees recorded/in-flight candidate resources:
    // RayTracingSceneResources retains its manager pin until checked collection.
    m_candidate.reset();
    m_proof.reset();
    m_stagedProof.reset();
    m_sceneToken = {};
    m_rendererLifetime = 0;
}

void MeshResidencyPublication::ApplyPreparedPublication(Renderer& renderer, FileSceneRuntime& runtime,
    const RayTracingSceneResources::AdoptionEvidence& evidence) noexcept
{
    // Exclusive main-thread pre-recording boundary. No callbacks, validation,
    // allocation, GPU submission/wait or recoverable failure after this point.
    assert(std::this_thread::get_id() == m_thread);
    assert(!renderer.m_commandRecordingGeneration && !renderer.m_activeRecordingGeneration);
    renderer.m_scene->rayTracingScene.AdoptPreparedCandidate(*m_candidate, evidence);
    // SHARC.4B: new residency changes the traced geometry; history is not reset here, but radiance is invalid.
    renderer.InvalidateSceneLighting(SceneLightingInvalidation::Membership);

    if (!renderer.m_selectionMaskPass.IsInitialized())
    {
        renderer.AdoptSelectionMaskCandidate();
    }

    runtime.ApplyPreparedMeshResidency();
    runtime.RevalidatePhysicsPresentationBindings(renderer);

    // The prepared pass is either empty after adoption or was never recorded.
    renderer.m_selectionMaskCandidate.reset();
    renderer.m_selectionMaskCandidateLifetime = 0;
    Cancel();
}
