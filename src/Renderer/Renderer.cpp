#include "Renderer/BuiltinEnvironment.h"
#include "Scene/SceneViewSettings.h"
#include "Renderer/RenderSlotView.h"
#include "Debug/MemoryRegistry.h"
#include "Debug/StreamingTelemetry.h"
#include "Scene/SceneDocument.h"
#include "Platform/Windows/WindowsWindow.h"
#include <bit>
#include <cassert>
#include "Debug/TransitionTiming.h"
#include <cstring>
#include <cwchar>
#include "Scene/SceneSwitchTiming.h"
#include "Scene/FileSceneRuntime.h"
#include "Scene/SceneEcsShadow.h"
#include "Scene/FileSceneAssetCatalog.h"
#include "Core/Log.h"
#include "Core/Assert.h"
#include "Renderer.h"
#include "MeshArena.h"
#include "ResourceStateTransaction.h"
#include "DisplacementGPUIndexLayout.h"
#include "Displacement/DisplacementUpdateCoordinator.h"
#include "Displacement/DisplacementCommandRecorder.h"
#include "Displacement/DisplacementRequestValidation.h"
#include "../../assets/Shaders/GIModeConfig.hlsli"
#include "Renderer/Mesh.h"
#include "Renderer/TextureMemoryAllocator.h"
#include "Renderer/Passes/EquirectangularToCubemapPass.h"
#include "Renderer/Passes/EnvironmentMipPass.h"
#include "Renderer/Passes/DiffuseIrradiancePass.h"
#include "Renderer/Passes/GGXMultiscatterIrradiancePass.h"
#include "Renderer/Texture.h"
#include "Renderer/Vertex.h"
#include "Material.h"
#include "Scene/Camera.h"
#include "ShaderData.h"
#include "Scene/DirectionalLight.h"
#include "Renderer/FrameLighting.h"
#include "Renderer/SkyAtmosphereModel.h"
#include "Renderer/Rtxdi/RtxdiShaderData.h"
#include "Scene/Scene.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

#include <string>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <algorithm>
#include <cctype>
#include <iterator>
#include <utility>
#include <cstdlib>
#include <string_view>
#include <climits>
#include <chrono>
#include <atomic>
#include <optional>
#include <stdexcept>
#include <array>
#include <sstream>

namespace
{

    // Scene lifetimes and command recordings share one non-reusing ID source.
    std::uint64_t AllocateRendererIdentity()
    {
        static std::atomic<std::uint64_t> next{1};
        std::uint64_t value = next.load(std::memory_order_relaxed);

        while (value != UINT64_MAX)
        {
            if (next.compare_exchange_weak(value, value + 1, std::memory_order_relaxed))
            {
                return value;
            }
        }

        return 0; // Never wrap and accept a stale lifetime.
    }

    // UPSCALING.2B: the radical inverse of index in base (Halton sequence), in [0, 1).
    float Halton(std::uint32_t index, std::uint32_t base)
    {
        float result = 0.0f;
        float fraction = 1.0f;

        while(index > 0)
        {
            fraction /= static_cast<float>(base);
            result += fraction * static_cast<float>(index % base);
            index /= base;
        }

        return result;
    }

    // UPSCALING.2B: projection whose pixel centres sample the unjittered image at centre + (x, y) render pixels (x right,
    // y down). NDC y points up, so a sample further down needs the image shifted up. Adding the offset times the w row
    // moves every clip position by the same NDC amount.
    Matrix4 JitterProjection(const Matrix4& projection, float x, float y, unsigned int width, unsigned int height)
    {
        const float clipX = -2.0f * x / static_cast<float>(width);
        const float clipY = 2.0f * y / static_cast<float>(height);
        Matrix4 jittered = projection;

        for(int column = 0; column < 4; ++column)
        {
            jittered.m[0][column] += clipX * projection.m[3][column];
            jittered.m[1][column] += clipY * projection.m[3][column];
        }

        return jittered;
    }

    // The hybrid lighting mode's NRD instances: REBLUR_SPECULAR on the full-resolution RT reflections and REBLUR_DIFFUSE
    // on the half-resolution RTGI, each its own instance. NRD.2 moved this configuration out of NrdDenoiser unchanged,
    // including the shared integration name. It is independent of any path-tracing denoiser configuration.
    constexpr nrd::Identifier HybridNrdReflectionIdentifier = 0;
    constexpr nrd::Identifier HybridNrdGIIdentifier = 1;
    constexpr std::uint32_t HybridNrdQueuedFrames = 2;

    // NRD.4B path-traced REBLUR: one REBLUR_DIFFUSE_SPECULAR instance, SDK defaults except the hit-distance parameters
    // the extraction and prepare pass normalize with (NrdPathTracePrepareConstants, PathTraceReference.hlsl), area 3x3
    // hit-distance reconstruction (a 1 spp pixel often has no sample of one lobe; the default pre-pass radii stay on, as
    // reconstruction requires) and diffuse material comparison (no diffuse blending across the dielectric/metal ID).
    constexpr nrd::Identifier PathTraceNrdIdentifier = 0;
    // The prepare pass's no-surface view Z is 2 * range + 1; surfaces beyond the range are left undenoised.
    constexpr float PathTraceNrdDenoisingRange = 1000.0f;

    NrdDenoiser::Description PathTraceNrdDescription()
    {
        NrdDenoiser::Description description;
        description.name = "PathTraceREBLUR";
        description.denoisers.push_back({PathTraceNrdIdentifier, nrd::Denoiser::REBLUR_DIFFUSE_SPECULAR});
        description.queuedFrameCount = HybridNrdQueuedFrames;
        // ER.1 Phase 3.1: retained while inactive and evicted only after its last use completed.
        description.externallySynchronized = true;
        return description;
    }

    nrd::ReblurSettings PathTraceNrdSettings()
    {
        const NrdPathTracePrepareConstants prepare{};
        nrd::ReblurSettings settings;
        settings.hitDistanceParameters.A = prepare.hitDistanceA;
        settings.hitDistanceParameters.B = prepare.hitDistanceB;
        settings.hitDistanceParameters.C = prepare.hitDistanceC;
        settings.hitDistanceReconstructionMode = nrd::HitDistanceReconstructionMode::AREA_3X3;
        settings.minMaterialForDiffuse = 0.0f;
        return settings;
    }

    // NRD.RELAX.3 diagnostic RELAX: one RELAX_DIFFUSE_SPECULAR instance of its own. SDK defaults (nrd::RelaxSettings{})
    // except:
    //   - hit-distance reconstruction AREA_3X3: Engine's vertex-0 lobe selection is probabilistic, so a pixel can lack
    //     one lobe's sample ("hitT = 0 for the skipped lobe"); NRDSettings.h requires reconstruction then, and the default
    //     non-zero pre-pass radii it also requires stay on. Engine's selection does not meet the [1/4, 3/4] + Bayer
    //     condition that guarantees a 3x3 sample (NRDRelax0.md section 9), so this is the conservative setting, not a
    //     guarantee.
    //   - antilag off (accelerationAmount 0, resetAmount 0): the SDK README's instruction for an initial integration.
    //   - NRD.RELAX.5D: 5 A-trous iterations, set explicitly. NRD.RELAX.5C's 4 measured better and cost about 10 % less
    //     (NRDRelax5B.md, NRDRelax5C.md), but showed low-frequency noise across surfaces during and just after camera
    //     movement in the Editor (NRDRelax5D.md).
    // Nothing else is tuned; REBLUR's settings are not reused.
    constexpr nrd::Identifier PathTraceRelaxIdentifier = 0;

    NrdDenoiser::Description PathTraceRelaxDescription()
    {
        NrdDenoiser::Description description;
        description.name = "PathTraceRELAX";
        description.denoisers.push_back({PathTraceRelaxIdentifier, nrd::Denoiser::RELAX_DIFFUSE_SPECULAR});
        description.queuedFrameCount = HybridNrdQueuedFrames;
        // ER.1 Phase 3.1: retained while inactive and evicted only after its last use completed.
        description.externallySynchronized = true;
        return description;
    }

    nrd::RelaxSettings PathTraceRelaxSettings()
    {
        nrd::RelaxSettings settings;
        settings.hitDistanceReconstructionMode = nrd::HitDistanceReconstructionMode::AREA_3X3;
        settings.antilagSettings.accelerationAmount = 0.0f;
        settings.antilagSettings.resetAmount = 0.0f;
        settings.atrousIterationNum = 5;
        return settings;
    }

    constexpr nrd::Identifier PathTraceHybridDiffuseIdentifier = 17;
    constexpr nrd::Identifier PathTraceHybridSpecularIdentifier = 29;

    NrdDenoiser::Description PathTraceHybridDescription()
    {
        NrdDenoiser::Description description;
        description.name = "PathTraceHybridDiagnostic";
        description.denoisers = {
            {PathTraceHybridDiffuseIdentifier, nrd::Denoiser::RELAX_DIFFUSE},
            {PathTraceHybridSpecularIdentifier, nrd::Denoiser::REBLUR_SPECULAR}};
        description.queuedFrameCount = HybridNrdQueuedFrames;
        // M0c.3 Phase B: like RELAX and path-traced REBLUR (ER.1 Phase 3.1), so NRD retention can evict it without a wait;
        // every other path that destroys it drains the GPU first.
        description.externallySynchronized = true;
        return description;
    }

    NrdDenoiser::Description HybridNrdReflectionDescription()
    {
        // ER.1 Phase 3.1: retained across path tracing and evicted only after its last use completed.
        return {"ReflectionREBLUR", {{HybridNrdReflectionIdentifier, nrd::Denoiser::REBLUR_SPECULAR}},
            HybridNrdQueuedFrames, false, true};
    }

    NrdDenoiser::Description HybridNrdGIDescription()
    {
        return {"ReflectionREBLUR", {{HybridNrdGIIdentifier, nrd::Denoiser::REBLUR_DIFFUSE}}, HybridNrdQueuedFrames, false,
            true};
    }

    nrd::ReblurSettings HybridNrdReflectionSettings()
    {
        nrd::ReblurSettings settings{};

        settings.hitDistanceParameters.A = 3.0f;
        settings.hitDistanceParameters.B = 0.1f;
        settings.hitDistanceParameters.C = 20.0f;
        settings.maxAccumulatedFrameNum = 8;

        settings.checkerboardMode = nrd::CheckerboardMode::OFF;
        settings.hitDistanceReconstructionMode = nrd::HitDistanceReconstructionMode::OFF;

        // Temporary A/B test: skip specular reconstruction after history rejection.
        // NRD permits zero reconstructed frames; keep the remaining History Fix work.
        constexpr bool kDisableSpecularHistoryReconstruction = true;

        if(kDisableSpecularHistoryReconstruction)
        {
            settings.historyFixFrameNum = 0;
        }

        return settings;
    }

    // The same hit-distance normalization as NrdReflectionPrepare.hlsl.
    nrd::ReblurSettings HybridNrdGISettings()
    {
        nrd::ReblurSettings settings{};

        settings.hitDistanceParameters.A = 3.0f;
        settings.hitDistanceParameters.B = 0.1f;
        settings.hitDistanceParameters.C = 20.0f;

        settings.maxAccumulatedFrameNum = 30;
        settings.diffusePrepassBlurRadius = 30.0f;
        settings.checkerboardMode = nrd::CheckerboardMode::OFF;
        settings.hitDistanceReconstructionMode = nrd::HitDistanceReconstructionMode::OFF;
        return settings;
    }

    // A reflecting model matrix reverses triangle winding on screen (FOUNDATION.6).
    bool HasMirroredWinding(const Matrix4& model)
    {
        const float determinant = model.m[0][0] * (model.m[1][1] * model.m[2][2] - model.m[1][2] * model.m[2][1]) -
            model.m[0][1] * (model.m[1][0] * model.m[2][2] - model.m[1][2] * model.m[2][0]) +
            model.m[0][2] * (model.m[1][0] * model.m[2][1] - model.m[1][1] * model.m[2][0]);
        return determinant < 0.0f;
    }
} // namespace

// --------------
// Pending displacement ownership and recording validation
// --------------

Renderer::~Renderer()
{
    if (m_heightmapRegistration.registered)
    {
        Log::Error("Renderer destroyed before checked displacement heightmap unregistration.");
        std::abort();
    }
}

bool Renderer::ValidateDisplacementHeightmapRegistration() const
{
    const auto& registration = m_heightmapRegistration;

    if (!registration.registered ||
        !registration.sceneLifetime ||
        registration.sceneLifetime != m_sceneResourceLifetime ||
        registration.scene != m_sceneResourceIdentity)
    {
        return false;
    }

    if (registration.descriptorHeap != &m_resourceDescriptorHeap ||
        !registration.heapResource ||
        registration.heapResource != m_resourceDescriptorHeap.GetHeap())
    {
        return false;
    }

    // ECS phase 9 (9h-6): the owner checks (Mirror Test's lease on its mesh and heightmap) went with the hook; a future file-scene
    // hook registers its own owner here (Future_Work).
    if (!registration.mesh || !registration.texture || !registration.resource || registration.descriptor == UINT_MAX ||
        registration.texture->GetResource() != registration.resource || registration.texture->GetDescriptorIndex() != registration.descriptor)
    {
        return false;
    }

    return true;
}

void Renderer::InvalidateRecordingEligibility()
{
    m_activeRecordingGeneration = 0;
    m_activeRecordingSlot = UINT_MAX;
    m_frameDisplacementPreparation = {};
}

bool Renderer::BeginTrackedRecording(unsigned int frameSlot)
{
    if(m_commandRecordingGeneration != 0)
    {
        return false; // Resolve the previous list before resetting its ownership.
    }

    if (m_sceneInitializationAttempt.candidate &&
        (m_sceneInitializationAttempt.failed ||
         m_sceneInitializationAttempt.commands != SceneInitializationCommands::BeginAttempted))
    {
        return false;
    }

    if (m_displacementCoverage.enabled)
    {
        const auto outcome = m_displacementCoverage.current.outcome;

        if (m_displacementCoverage.admissionClosed || !ValidatePendingDisplacementCoverage() ||

            m_displacementCoverage.current.ownsReservation || m_displacementCoverage.current.ownsSubmission ||
            (outcome == DisplacementRecordingOutcome::Submitted &&

             m_pendingDisplacementUpdate.status != DisplacementUpdateStatus::Submitted) ||
            (outcome != DisplacementRecordingOutcome::Submitted && outcome != DisplacementRecordingOutcome::Discarded))
        {
            return false; // Never reset an unresolved covered recording.
        }
    }

    m_rayTracingScene.CollectRetiredMemberships(m_commandContext);
    InvalidateRecordingEligibility(); // Includes allocator/list reset attempts.
    const std::uint64_t generation = AllocateRendererIdentity();

    if (generation == 0 || !m_commandContext.Begin(frameSlot))
    {
        return false;
    }

    m_activeRecordingGeneration = generation;
    m_commandRecordingGeneration = generation;
    m_commandSubmissionAttempted = false;
    m_activeRecordingSlot = frameSlot;

    if (!m_rayTracingScene.BeginMembershipRecording(generation))
    {
        return false;
    }

    // ECS phase 9 (9b-4): a material-binding publication's queued table fill, before anything on this recording reads them.
    m_rayTracingScene.RecordTableCopies(m_commandContext.GetRayTracingCommandList(), generation);

    if(!m_materialPreviewRenderer.BeginRecording(generation))
    {
        return false;
    }

    m_textureThumbnails.BeginRecording(generation);

    m_frameDisplacementPreparation.generation = generation;
    m_frameDisplacementPreparation.slot = frameSlot;

    m_frameDisplacementPreparation.slotAcquired = true;

    if (m_displacementCoverage.enabled)
    {
        m_displacementCoverage.current = {};
        m_displacementCoverage.current.generation = generation;
        m_displacementCoverage.current.frameSlot = frameSlot;
        m_displacementCoverage.current.outcome = DisplacementRecordingOutcome::Active;
    }

    return true;
}

void Renderer::ObserveFrameUploadReset(unsigned int frameSlot)
{
    auto& preparation = m_frameDisplacementPreparation;

    const bool matchesRecording =
        m_activeRecordingGeneration != 0 && preparation.generation == m_activeRecordingGeneration;
    const bool matchesSlot =
        frameSlot < kDisplacementLODFrameCount && m_activeRecordingSlot == frameSlot && preparation.slot == frameSlot;

    if (!matchesRecording || !matchesSlot || !preparation.slotAcquired)
    {
        preparation = {};
        return;
    }

    if (!m_uploadBuffer.GetResource() || preparation.uploadResetCount != 0)
    {
        preparation = {}; // Failed/duplicate observation cannot authorize displacement.
        return;
    }

    preparation.uploadResetCount = 1;
}

void Renderer::ObserveDiagnosticLODBinding(
    unsigned int frameSlot,
    D3D12_GPU_VIRTUAL_ADDRESS address,
    size_t bytes,
    bool descriptorCreated)
{
    auto& preparation = m_frameDisplacementPreparation;

    const bool matchesRecording =
        m_activeRecordingGeneration != 0 && preparation.generation == m_activeRecordingGeneration;

    const bool matchesSlot =
        frameSlot < kDisplacementLODFrameCount && m_activeRecordingSlot == frameSlot && preparation.slot == frameSlot;

    if (!matchesRecording || !matchesSlot || !preparation.slotAcquired)
    {
        preparation = {};
        return;
    }

    if (preparation.uploadResetCount != 1 || preparation.diagnosticConsistent)
    {
        preparation = {};
        return;
    }

    if (address == 0 || bytes == 0 || m_displacementLODDescriptorIndices[frameSlot] == UINT_MAX ||
        !m_uploadBuffer.GetResource())
    {
        preparation = {};
        return;
    }

    auto& identity = m_diagnosticLODBindings[frameSlot];

    // Publish identity only after CreateRawSRV actually succeeded. Ordinary
    // frames must match that resource, address, size and unchanged descriptor.

    if (descriptorCreated)
    {
        identity = {m_uploadBuffer.GetResource(), address, bytes, m_displacementLODDescriptorIndices[frameSlot]};
    }

    preparation.diagnosticConsistent = identity.resource == m_uploadBuffer.GetResource() &&
                                       identity.address == address && identity.bytes == bytes &&

                                       identity.descriptor == m_displacementLODDescriptorIndices[frameSlot];

    if (!preparation.diagnosticConsistent)
    {
        preparation = {};
    }
}

bool Renderer::ValidateFrameDisplacementPreparation(unsigned int frameSlot) const
{
    return RendererDisplacement::ValidateFramePreparation(m_frameDisplacementPreparation, m_activeRecordingGeneration,
                                                          m_activeRecordingSlot, frameSlot, kDisplacementLODFrameCount);
}

bool Renderer::EndTrackedRecording()
{
    if(m_commandRecordingGeneration == 0 || m_commandSubmissionAttempted ||
        m_commandRecordingGeneration != m_activeRecordingGeneration)
    {
        return false;
    }

    if (m_displacementCoverage.enabled && !ValidateCoveredDisplacementRecording())
    {
        m_displacementCoverage.failed = true;
        InvalidateRecordingEligibility();
        return false;
    }

    const bool ended = m_commandContext.End();

    auto& recovery = m_pendingDisplacementUpdate.frameRecovery;

    if (recovery.state == DisplacementFrameExitState::Recording && ended)
    {
        recovery.state = DisplacementFrameExitState::Ended;
    }

    if (m_displacementCoverage.enabled)
    {
        if (ended)
        {
            m_displacementCoverage.current.outcome = DisplacementRecordingOutcome::Recorded;
        }
        else
        {
            m_displacementCoverage.failed = true;
        }
    }

    InvalidateRecordingEligibility();
    return ended;
}

bool Renderer::AbortTrackedRecording()
{
    if(m_commandRecordingGeneration == 0)
    {
        return false;
    }

    if(m_commandSubmissionAttempted)
    {
        m_textureThumbnails.Uncertain(m_commandRecordingGeneration);
        m_materialPreviewRenderer.MarkSubmissionUncertain(m_commandRecordingGeneration);
        return false;
    }

    if (m_displacementCoverage.enabled)
    {
        const auto outcome = m_displacementCoverage.current.outcome;

        if (outcome != DisplacementRecordingOutcome::Active && outcome != DisplacementRecordingOutcome::Recorded)
        {
            return false; // No abort resolution after any possible submission.
        }
    }

    const auto materialSlot = m_activeRecordingSlot;
    const auto uploadGeneration = m_commandRecordingGeneration;
    const bool discarded = m_commandContext.AbortRecording();

    if(!discarded)
    {
        m_textureThumbnails.Uncertain(m_commandRecordingGeneration);
    }

    if(discarded)
    {
        DiscardNgxRecordingState();
        m_referenceRayCounts.Abort(materialSlot, uploadGeneration);
        // M4.1: a light-sampling copy recorded in the discarded list never ran.
        m_lightSamplingBuffer.DiscardRecording(m_commandContext.GetLastSubmissionFenceValue());
        m_frameLightSamplingConstants = 0;
        m_textureThumbnails.Discarded(m_commandRecordingGeneration);
        m_rayTracingScene.DiscardMembershipRecording(m_commandRecordingGeneration);

        if(!m_materialPreviewRenderer.DiscardRecording(m_commandRecordingGeneration))
        {
            return false;
        }

        m_commandRecordingGeneration = 0;
        m_materialDependencies.Discard(materialSlot);

        for(auto& entry : m_preparedTextureUploads)
        {
            entry.upload->Discard(uploadGeneration);
        }
    }

    if (m_displacementCoverage.enabled)
    {
        if (discarded)
        {
            m_displacementCoverage.current.outcome = DisplacementRecordingOutcome::Discarded;
        }
        else
        {
            m_displacementCoverage.failed = true;
        }
    }

    InvalidateRecordingEligibility();
    return discarded;
}

bool Renderer::ExecuteTrackedRecording(unsigned int frameSlot)
{
    if(m_commandRecordingGeneration == 0 || m_commandSubmissionAttempted)
    {
        return false;
    }

    if (m_sceneInitializationAttempt.candidate &&
        (m_sceneInitializationAttempt.failed ||
         m_sceneInitializationAttempt.commands != SceneInitializationCommands::SubmissionAttempted))
    {
        return false;
    }

    if (m_displacementCoverage.enabled)
    {
        m_displacementCoverage.failed = true;

        InvalidateRecordingEligibility();
        return false; // Covered submissions require reserved exact provenance.
    }

    InvalidateRecordingEligibility();

    if constexpr (kEnableFrameHitchDiagnostics)
    {
        m_frameHitchDiagnostics.current.contextStart = CpuTiming::Clock::now();
    }

    if (!m_rayTracingScene.AttemptMembershipSubmission(m_commandRecordingGeneration))
    {
        return false;
    }

    m_commandSubmissionAttempted = true;
    // RR.1A: read before submission, while the recording is still open.
    const std::uint64_t ngxRecording = ResourceStateTransaction::RecordingFor(m_commandContext.GetCommandList());
    const bool executed = m_commandContext.Execute(frameSlot);

    if(executed)
    {
        ConfirmNgxRecordingSubmitted(ngxRecording, m_commandContext.GetLastSubmissionFenceValue());

        if (!m_rayTracingScene.ConfirmMembershipSubmission(m_commandRecordingGeneration, m_commandContext))
        {
            Log::Error("DXR membership submission association failed; retaining snapshot ownership.");
            return false;
        }

        m_textureThumbnails.Submitted(m_commandRecordingGeneration, m_commandContext.GetLastSubmissionFenceValue());
        // M4.2C: the light-sampling staging copies of this recording are released once its fence completes.
        m_lightSamplingBuffer.Submitted(m_commandRecordingGeneration, m_commandContext.GetLastSubmissionFenceValue());

        if(!m_materialPreviewRenderer.ConfirmSubmission(m_commandRecordingGeneration,
            m_commandContext.GetLastSubmissionFenceValue()))
        {
            m_textureThumbnails.Uncertain(m_commandRecordingGeneration);
            m_materialPreviewRenderer.MarkSubmissionUncertain(m_commandRecordingGeneration);
            return false;
        }

        m_commandRecordingGeneration = 0;
        m_commandSubmissionAttempted = false;
    }
    else
    {
        m_textureThumbnails.Uncertain(m_commandRecordingGeneration);
        m_materialPreviewRenderer.MarkSubmissionUncertain(m_commandRecordingGeneration);
    }

    if constexpr (kEnableFrameHitchDiagnostics)
    {
        m_frameHitchDiagnostics.current.contextEnd = CpuTiming::Clock::now();
    }

    return executed;
}

void Renderer::SubmitArchiveMaterialProgress(unsigned int frameSlot)
{
    const auto requireProgress = [](bool condition, const std::string& message)
    {
        if (!condition)
        {
            throw std::runtime_error(message);
        }
    };

    requireProgress(BeginTrackedRecording(frameSlot), "Archive admission cannot begin tracked frame.");

    // Capture both identities before uploads; End invalidates active recording eligibility.
    const auto recordingGeneration = m_activeRecordingGeneration;
    const auto recordedMaterialRevision = m_materialPublication.revision;
    auto* commandList = m_commandContext.GetCommandList();
    RecordPreparedTextureUploads(commandList);

    // Preserve short circuit and the archive failure policy: a false Execute may follow
    // queue execution. Neither failed recording nor uncertain submission permits cleanup here.
    requireProgress(RecordMaterialTable(frameSlot, commandList) && EndTrackedRecording() &&
                        ExecuteTrackedRecording(frameSlot),
                    "Archive material frame submission failed.");

    const auto submissionFence = m_commandContext.GetLastSubmissionFenceValue();
    const bool confirmed = ConfirmRecordedMaterialSubmission(
        frameSlot, recordingGeneration, recordedMaterialRevision, submissionFence);
    requireProgress(confirmed, "Archive texture dependency submission failed.");
}

bool Renderer::ConfirmRecordedMaterialSubmission(
    unsigned int frameSlot,
    std::uint64_t recordingGeneration,
    std::uint64_t recordedRevision,
    std::uint64_t submissionFence)
{
    // Uploads acquire the exact generation/fence before the slot's dependencies do.
    // A dependency failure can therefore leave uploads associated; do not roll them back.
    for (auto& entry : m_preparedTextureUploads)
    {
        entry.upload->ConfirmSubmission(recordingGeneration, submissionFence);
    }

    if (!m_materialDependencies.Confirm(frameSlot, submissionFence))
    {
        return false;
    }

    // Publish the submitted table revision only after dependency association succeeds.
    // Uncertainty, logging and exceptions remain each caller's responsibility.
    m_materialPublication.ConfirmSubmission(frameSlot, recordedRevision);
    return true;
}

bool Renderer::BeginPendingDisplacementCoverage()
{
    const RendererDisplacement::ValidationContext context{m_sceneResourceScene, m_sceneResourceIdentity, m_sceneResourceLifetime,
                                                          m_activeRecordingGeneration, kDisplacementLODFrameCount,
                                                          m_geometryUpdateFailed};
    return RendererDisplacement::BeginCoverage(m_pendingDisplacementUpdate, m_displacementCoverage, context,
                                               m_activeRecordingSlot);
}

bool Renderer::ValidatePendingDisplacementCoverage() const
{
    const RendererDisplacement::ValidationContext context{m_sceneResourceScene, m_sceneResourceIdentity, m_sceneResourceLifetime,
                                                          m_activeRecordingGeneration, kDisplacementLODFrameCount,
                                                          m_geometryUpdateFailed};
    return RendererDisplacement::ValidateCoverage(m_pendingDisplacementUpdate, m_displacementCoverage, context);
}

bool Renderer::ValidatePendingDisplacementRetirementCoverage() const
{
    if (!ValidatePendingDisplacementCoverage())
    {
        return false;
    }

    const auto& coverage = m_displacementCoverage;
    const auto& pending = m_pendingDisplacementUpdate;
    const auto& original = coverage.original;

    if (coverage.submittedCount == 0 ||
        original.outcome != DisplacementRecordingOutcome::Submitted ||
        original.generation != pending.recordingGeneration ||
        original.frameSlot != pending.frameSlot)
    {
        return false;
    }

    if (original.submission.lifetime != pending.submission.lifetime ||
        original.submission.retentionID != pending.submission.retentionID ||
        original.submission.fenceValue != pending.submission.fenceValue ||
        m_commandContext.QuerySubmissionFenceStatus(pending.submission) == SubmissionFenceStatus::Error)
    {
        return false;
    }

    if (!m_rayTracingScene.ValidateRetirementBatch(pending.mesh, pending.retirementBatch))
    {
        return false;
    }

    if (!RendererDisplacement::ValidateHistoricalRetirementCoverage(coverage, kDisplacementLODFrameCount))
    {
        return false;
    }

    switch (coverage.current.outcome)
    {
    case DisplacementRecordingOutcome::Active:
        return ValidateCoveredDisplacementRecording();
    case DisplacementRecordingOutcome::Recorded:
        return m_activeRecordingGeneration == 0 && ValidateCoveredDisplacementGeometry();
    case DisplacementRecordingOutcome::Submitted:

    case DisplacementRecordingOutcome::Discarded:

        return m_activeRecordingGeneration == 0;
    default:
        return false;
    }
}

bool Renderer::ValidatePendingDisplacementCoverageResolution() const
{
    const auto& coverage = m_displacementCoverage;
    const auto& pending = m_pendingDisplacementUpdate;

    if (ObservePendingDisplacementCompletion() != DisplacementCompletionObservation::Complete ||
        !ValidatePendingDisplacementRetirementCoverage() ||
        m_activeRecordingGeneration != 0 ||
        m_displacementExitScopeGeneration != 0)
    {
        return false;
    }

    if (!ValidateDisplacementHeightmapRegistration() ||
        coverage.current.outcome != DisplacementRecordingOutcome::Submitted ||
        !ValidateCoveredDisplacementGeometry())
    {
        return false;
    }

    if (coverage.current.ownsReservation || coverage.current.ownsSubmission)
    {
        return false;
    }

    for (const auto& receipt : coverage.submitted)
    {
        if (receipt.ownsReservation)
        {
            return false; // A reservation cannot be discharged as a successful submission.
        }
    }

    if (!RendererDisplacement::ValidateCoverageResolutionRecords(pending, coverage))
    {
        return false;
    }

    SubmittedDisplacementBinding binding{};

    if (!TryBuildPendingDisplacementBinding(pending.mesh, binding) ||

        pending.mesh->GetVertexBufferUAVDescriptorIndex() == UINT_MAX ||

        pending.mesh->GetIndexBufferUAVDescriptorIndex() == UINT_MAX)
    {
        return false;
    }

    return true;
}

bool Renderer::BeginPendingDisplacementCoverageResolution()
{
    if (!ValidatePendingDisplacementCoverageResolution())
    {

        return false;
    }

    auto& coverage = m_displacementCoverage;

    for (const auto& receipt : coverage.submitted)
    {
        if (receipt.ownsSubmission)
        {
            return false; // Provenance ownership must be explicitly discharged first.
        }
    }

    // Single-threaded Renderer ownership: freeze Begin/End/submission eligibility
    // before any completion/publication mutation. Preserve the original receipt
    // throughout partial failure; no retry or teardown is authorized by failure.
    coverage.resolving = true;
    return true;
}

bool Renderer::ValidateCoveredDisplacementGeometry() const
{
    if (!ValidatePendingDisplacementCoverage())
    {
        return false;
    }

    const auto& pending = m_pendingDisplacementUpdate;
    const auto& receipt = m_displacementCoverage.current;

    if (m_displacementCoverage.submittedCount != 0)
    {
        const auto& original = m_displacementCoverage.original.geometry;

        if (receipt.geometry.blasAddress != original.blasAddress ||
            receipt.geometry.retirement.sceneLifetime != original.retirement.sceneLifetime ||
            receipt.geometry.retirement.blas.ownerLifetime != original.retirement.blas.ownerLifetime ||

            receipt.geometry.retirement.blas.batchID != original.retirement.blas.batchID)
        {

            return false; // Never absorb a second replacement into this coverage window.
        }
    }

    if (receipt.geometry.geometryVersion != pending.requestRevision ||

        receipt.geometry.blasAddress != pending.replacementBLASAddress || !pending.replacementBLASAddress)
    {
        return false;
    }

    // Validate only the current, unsubmitted recording against mutable TLAS
    // state. Frozen submission receipts retain this checked fact historically.
    return m_rayTracingScene.ValidateRetirementBatch(pending.mesh, pending.retirementBatch) &&
           m_rayTracingScene.ValidateTLASGeometryEvidence(pending.mesh, receipt.geometry) &&

           receipt.geometry.retirement.sceneLifetime == pending.retirementBatch.sceneLifetime &&

           receipt.geometry.retirement.blas.ownerLifetime == pending.retirementBatch.blas.ownerLifetime &&
           receipt.geometry.retirement.blas.batchID == pending.retirementBatch.blas.batchID;
}

bool Renderer::ValidateCoveredDisplacementRecording() const
{
    const auto& receipt = m_displacementCoverage.current;

    if (receipt.outcome != DisplacementRecordingOutcome::Active ||
        receipt.generation == 0 ||
        receipt.generation != m_activeRecordingGeneration ||
        receipt.frameSlot != m_activeRecordingSlot)
    {
        return false;
    }

    if (!ValidateFrameDisplacementPreparation(receipt.frameSlot) ||
        !ValidateCoveredDisplacementGeometry())
    {
        return false;
    }

    const auto& pending = m_pendingDisplacementUpdate;

    if (m_displacementCoverage.submittedCount == 0)
    {
        return pending.recordingGeneration == receipt.generation &&
               pending.recordingStage == DisplacementRecordingStage::MergedTLAS &&

               pending.historyPreparation == DisplacementHistoryPreparation::Performed &&
               pending.tlasPreparation[receipt.frameSlot] == DisplacementTLASPreparation::Recorded;
    }

    return pending.status == DisplacementUpdateStatus::Submitted;
}

ReservedSubmissionResult Renderer::ExecuteCoveredDisplacementRecording(
    unsigned int frameSlot,
    SubmissionFenceReservation reservation,
    SubmissionFenceToken& token)
{
    auto& coverage = m_displacementCoverage;
    auto& receipt = coverage.current;

    const auto& frameRecovery = m_pendingDisplacementUpdate.frameRecovery;

    if(m_commandSubmissionAttempted || receipt.outcome == DisplacementRecordingOutcome::Submitted ||
        receipt.outcome == DisplacementRecordingOutcome::SubmissionUncertain)
    {
        return ReservedSubmissionResult::SubmissionUncertain;
    }

    if(m_commandRecordingGeneration == 0 || m_commandRecordingGeneration != receipt.generation)
    {
        return ReservedSubmissionResult::NotSubmitted;
    }

    if (coverage.submittedCount == 0 && frameRecovery.state != DisplacementFrameExitState::Empty &&
        (frameRecovery.state != DisplacementFrameExitState::Ended || frameRecovery.generation != receipt.generation ||
         frameRecovery.frameSlot != frameSlot || frameRecovery.sceneLifetime != coverage.sceneLifetime))
    {
        return frameRecovery.state == DisplacementFrameExitState::Uncertain
                   ? ReservedSubmissionResult::SubmissionUncertain
                   : ReservedSubmissionResult::NotSubmitted;
    }

    if (coverage.enabled && receipt.outcome == DisplacementRecordingOutcome::SubmissionUncertain)
    {
        return ReservedSubmissionResult::SubmissionUncertain;
    }

    if (!ValidateCoveredDisplacementGeometry() || receipt.outcome != DisplacementRecordingOutcome::Recorded ||
        m_activeRecordingGeneration != 0 || receipt.frameSlot != frameSlot ||
        coverage.submittedCount == coverage.submitted.size() || !reservation.lifetime || !reservation.reservationID)
    {
        return ReservedSubmissionResult::NotSubmitted;
    }

    if (coverage.submittedCount == 0)
    {
        const auto& pending = m_pendingDisplacementUpdate;

        if (pending.status != DisplacementUpdateStatus::Submitting ||

            pending.reservation.lifetime != reservation.lifetime ||

            pending.reservation.reservationID != reservation.reservationID)
        {
            return ReservedSubmissionResult::NotSubmitted;
        }
    }
    else if (!receipt.ownsReservation || receipt.reservation.lifetime != reservation.lifetime ||
             receipt.reservation.reservationID != reservation.reservationID)
    {
        return ReservedSubmissionResult::NotSubmitted;
    }

    receipt.reservation = reservation;

    receipt.outcome = DisplacementRecordingOutcome::SubmissionUncertain;

    auto& recovery = m_pendingDisplacementUpdate.frameRecovery;

    if (coverage.submittedCount == 0 && recovery.state != DisplacementFrameExitState::Empty)
    {
        // Arm before the API call. No exit may attempt abort recovery once
        // Execute could have handed this recording to the GPU.

        recovery.state = DisplacementFrameExitState::Uncertain;
    }

    SubmissionFenceToken submitted{};

    if constexpr (kEnableFrameHitchDiagnostics)
    {
        m_frameHitchDiagnostics.current.contextStart = CpuTiming::Clock::now();
    }

    if (!m_rayTracingScene.AttemptMembershipSubmission(m_commandRecordingGeneration))
    {
        return ReservedSubmissionResult::SubmissionUncertain;
    }

    m_commandSubmissionAttempted = true;
    // RR.1A: read before submission, while the recording is still open.
    const std::uint64_t ngxRecording = ResourceStateTransaction::RecordingFor(m_commandContext.GetCommandList());
    const auto result = m_commandContext.ExecuteReserved(frameSlot, reservation, submitted);

    if(result == ReservedSubmissionResult::Submitted)
    {
        ConfirmNgxRecordingSubmitted(ngxRecording, submitted.fenceValue);

        if (!m_rayTracingScene.ConfirmMembershipSubmission(m_commandRecordingGeneration, m_commandContext))
        {
            Log::Error("DXR membership reserved submission association failed; retaining snapshot ownership.");
            return ReservedSubmissionResult::SubmissionUncertain;
        }

        m_textureThumbnails.Submitted(m_commandRecordingGeneration, submitted.fenceValue);

        if(!m_materialPreviewRenderer.ConfirmSubmission(m_commandRecordingGeneration, submitted.fenceValue))
        {
            m_textureThumbnails.Uncertain(m_commandRecordingGeneration);
            m_materialPreviewRenderer.MarkSubmissionUncertain(m_commandRecordingGeneration);
            Log::Error("Preview submission association failed; retaining quarantine and submission provenance.");
        }
        else
        {
            m_commandRecordingGeneration = 0;
            m_commandSubmissionAttempted = false;
        }
    }
    else if(result == ReservedSubmissionResult::NotSubmitted)
    {
        m_rayTracingScene.MembershipNotSubmitted(m_commandRecordingGeneration);
        m_commandSubmissionAttempted = false;
    }
    else
    {
        m_textureThumbnails.Uncertain(m_commandRecordingGeneration);
        m_materialPreviewRenderer.MarkSubmissionUncertain(m_commandRecordingGeneration);
    }

    if constexpr (kEnableFrameHitchDiagnostics)
    {
        m_frameHitchDiagnostics.current.contextEnd = CpuTiming::Clock::now();
    }

    if (coverage.submittedCount == 0 && result == ReservedSubmissionResult::Submitted)
    {
        m_displacementWallClock.submissionReturned = CpuTiming::Clock::now();
    }

    if (result == ReservedSubmissionResult::NotSubmitted)
    {
        if (coverage.submittedCount == 0 && recovery.state != DisplacementFrameExitState::Empty)
        {
            recovery.state = DisplacementFrameExitState::Ended;
        }

        if (!receipt.ownsReservation)
        {
            receipt.reservation = {};
        }

        receipt.outcome = DisplacementRecordingOutcome::Recorded;
        return result;
    }

    // Preserve provenance even if a post-submit check fails. Never cancel or
    // reset ownership after a possible submission. The caller still owns it.
    receipt.submission = submitted;

    if (coverage.submittedCount != 0 && submitted.fenceValue != 0)
    {
        // Preserve returned ownership even if validation below fails. An
        // uncertain receipt is never eligible for cancellation or cleanup.
        receipt.ownsSubmission = true;
    }

    token = submitted;

    const bool exactSubmission = result == ReservedSubmissionResult::Submitted &&

                                 submitted.lifetime == reservation.lifetime &&
                                 submitted.retentionID == reservation.reservationID &&

                                 m_commandContext.GetFrameFenceValue(frameSlot) == submitted.fenceValue &&

                                 m_commandContext.QuerySubmissionFenceStatus(submitted) != SubmissionFenceStatus::Error;

    bool ordered = true;

    if (coverage.submittedCount != 0)
    {
        const auto previous = coverage.submitted[coverage.submittedCount - 1].submission;
        ordered = submitted.lifetime == previous.lifetime && submitted.fenceValue > previous.fenceValue;
    }

    if (!exactSubmission || !ordered)
    {
        coverage.failed = true;
        return ReservedSubmissionResult::SubmissionUncertain;
    }

    receipt.outcome = DisplacementRecordingOutcome::Submitted;
    receipt.ownsReservation = false; // ExecuteReserved consumed the reservation.
    coverage.submitted[coverage.submittedCount] = receipt;

    if (coverage.submittedCount == 0)
    {
        coverage.original = receipt;
    }

    ++coverage.submittedCount;

    receipt.ownsSubmission = false; // Sole later-token owner is the history entry.
    return ReservedSubmissionResult::Submitted;
}

bool Renderer::ReserveLaterDisplacementSubmission()
{
    auto& coverage = m_displacementCoverage;
    auto& receipt = coverage.current;

    if (coverage.admissionClosed ||
        !ValidatePendingDisplacementCoverage() ||
        coverage.submittedCount == 0 ||
        m_pendingDisplacementUpdate.status != DisplacementUpdateStatus::Submitted)
    {
        return false;
    }

    if (receipt.outcome != DisplacementRecordingOutcome::Active ||
        receipt.generation != m_activeRecordingGeneration ||
        receipt.frameSlot != m_activeRecordingSlot ||
        receipt.ownsReservation)
    {
        return false;
    }

    if (receipt.ownsSubmission ||
        m_displacementExitScopeGeneration == 0 ||
        m_displacementExitScopeGeneration != receipt.generation ||
        receipt.reservation.lifetime != 0)
    {
        return false;
    }

    if (receipt.reservation.reservationID != 0)
    {
        return false;
    }

    if (coverage.submittedCount == coverage.submitted.size())
    {
        coverage.failed = true; // Never evict historical evidence to make room.

        return false;
    }

    const auto reservation = m_commandContext.ReserveSubmissionFence();

    if (!reservation.lifetime || !reservation.reservationID)
    {
        coverage.failed = true;
        return false;
    }

    receipt.reservation = reservation;
    receipt.ownsReservation = true;
    return true;
}

bool Renderer::CleanupLaterDisplacementSubmissions()
{
    auto& coverage = m_displacementCoverage;

    // Preflight the entire closed frontier before releasing any provenance.
    // This includes original completion, exact old-batch ownership, current
    // replacement TLAS references, and target geometry/count validation.

    if (!ValidatePendingDisplacementCoverageResolution())
    {
        coverage.failed = true;
        return false;
    }

    for (size_t index = 1; index < coverage.submittedCount; ++index)
    {
        const auto& receipt = coverage.submitted[index];

        if (receipt.ownsSubmission &&
            m_commandContext.QuerySubmissionFenceStatus(receipt.submission) == SubmissionFenceStatus::Error)
        {
            coverage.failed = true;
            return false;
        }
    }

    // Pending is permitted: these exact successful submissions were validated
    // against replacement-only geometry before submission. The completed
    // original fence covers earlier old-BLAS users. Retention owns provenance,
    // not resources; slot fences still protect allocator and upload reuse.

    for (size_t index = 1; index < coverage.submittedCount; ++index)
    {
        auto& receipt = coverage.submitted[index];

        if (!receipt.ownsSubmission)
        {

            continue; // Immutable receipt survives release; never query it again.
        }

        if (!m_commandContext.ReleaseSubmissionFence(receipt.submission))
        {
            coverage.failed = true;
            return false;
        }

        receipt.ownsSubmission = false;
    }

    return true;
}

bool Renderer::ResolveLaterDisplacementFrameExit()
{
    auto& coverage = m_displacementCoverage;

    auto& receipt = coverage.current;
    const auto fail = [&]()
    {
        coverage.failed = true;
        m_geometryUpdateFailed = true;
        InvalidateRecordingEligibility();
        return false;
    };

    if (!coverage.enabled || coverage.submittedCount == 0 ||

        m_pendingDisplacementUpdate.status != DisplacementUpdateStatus::Submitted ||

        !ValidatePendingDisplacementIdentity() || !ValidateDisplacementHeightmapRegistration() ||
        coverage.sceneLifetime != m_pendingDisplacementUpdate.sceneResourceLifetime ||

        coverage.mesh != m_pendingDisplacementUpdate.mesh ||

        coverage.requestRevision != m_pendingDisplacementUpdate.requestRevision ||
        m_displacementExitScopeGeneration == 0 || receipt.generation != m_displacementExitScopeGeneration ||

        receipt.frameSlot >= kDisplacementLODFrameCount ||
        (m_activeRecordingGeneration != 0 &&
         (m_activeRecordingGeneration != receipt.generation || m_activeRecordingSlot != receipt.frameSlot)))
    {
        return fail(); // Never abort a stale or different command recording.
    }

    // No mutable current-TLAS query is needed for an immutable submitted
    // receipt. Token ownership already transferred to its history entry.

    if (receipt.outcome == DisplacementRecordingOutcome::Submitted)
    {
        if (coverage.submittedCount < 2)
        {
            return fail();
        }

        const auto& submitted = coverage.submitted[coverage.submittedCount - 1];

        if (receipt.generation != submitted.generation || receipt.frameSlot != submitted.frameSlot ||
            receipt.submission.lifetime != submitted.submission.lifetime ||
            receipt.submission.retentionID != submitted.submission.retentionID ||
            receipt.submission.fenceValue != submitted.submission.fenceValue || receipt.ownsReservation ||
            receipt.ownsSubmission)
        {
            return fail();
        }

        return true;
    }

    if (receipt.outcome != DisplacementRecordingOutcome::Active &&

        receipt.outcome != DisplacementRecordingOutcome::Recorded &&

        receipt.outcome != DisplacementRecordingOutcome::Discarded)
    {
        return fail(); // Possible submission: retain every identity and owner.
    }

    if (receipt.ownsSubmission ||
        (receipt.outcome != DisplacementRecordingOutcome::Discarded && !AbortTrackedRecording()))
    {
        return fail(); // End/eligibility invalidation alone never proves discard.
    }

    if (receipt.ownsReservation)
    {
        if (!m_commandContext.CancelSubmissionFenceReservation(receipt.reservation))
        {
            return fail();
        }

        receipt.ownsReservation = false;
    }

    // Preserve the discarded receipt and all original ownership. Ordinary
    // frame CPU history/TLAS mutations have no rollback contract here.
    coverage.failed = true;

    m_geometryUpdateFailed = true;

    return true;
}

bool Renderer::ValidatePendingDisplacementRecording(unsigned int frameSlot) const
{
    const RendererDisplacement::ValidationContext context{m_sceneResourceScene, m_sceneResourceIdentity, m_sceneResourceLifetime,
                                                          m_activeRecordingGeneration, kDisplacementLODFrameCount,
                                                          m_geometryUpdateFailed};
    return RendererDisplacement::ValidateRecording(m_pendingDisplacementUpdate, context, m_activeRecordingSlot,
                                                   frameSlot);
}

bool Renderer::AdvancePendingDisplacementRecording(
    unsigned int frameSlot,
    DisplacementRecordingStage stage,
    bool recordingSucceeded)
{
    const RendererDisplacement::ValidationContext context{m_sceneResourceScene, m_sceneResourceIdentity, m_sceneResourceLifetime,
                                                          m_activeRecordingGeneration, kDisplacementLODFrameCount,
                                                          m_geometryUpdateFailed};

    if (!RendererDisplacement::AdvanceRecording(m_pendingDisplacementUpdate, m_frameDisplacementPreparation, context,
                                                m_activeRecordingSlot, frameSlot, stage, recordingSucceeded,
                                                m_rayTracingScene))
    {
        InvalidateRecordingEligibility();
        return false;
    }

    return true;
}

bool Renderer::HasUnresolvedDisplacementUpdate() const
{
    return m_heightmapRegistration.useUnresolved ||
           RendererDisplacement::HasUnresolvedState(m_pendingDisplacementUpdate, m_displacementCoverage);
}

bool Renderer::ValidatePendingDisplacementReservation() const
{
    const RendererDisplacement::ValidationContext context{m_sceneResourceScene, m_sceneResourceIdentity, m_sceneResourceLifetime,
                                                          m_activeRecordingGeneration, kDisplacementLODFrameCount,
                                                          m_geometryUpdateFailed};

    return RendererDisplacement::ValidateReservation(m_pendingDisplacementUpdate, context);
}

bool Renderer::ReservePendingDisplacementSubmission()
{
    auto& pending = m_pendingDisplacementUpdate;

    const bool prepared = pending.status == DisplacementUpdateStatus::Prepared && m_activeRecordingGeneration == 0 &&
                          pending.recordingGeneration == 0 && pending.frameSlot == UINT_MAX &&

                          pending.requestRevision != 0 && !m_geometryUpdateFailed &&
                          ValidatePendingDisplacementIdentity();

    if ((!prepared && !ValidatePendingDisplacementRecording(pending.frameSlot)) ||
        pending.reservationOwnership != DisplacementReservationOwnership::None || pending.reservation.lifetime != 0 ||
        pending.reservation.reservationID != 0)
    {
        return false;
    }

    const auto reservation = m_commandContext.ReserveSubmissionFence();

    if (reservation.lifetime == 0 || reservation.reservationID == 0)
    {
        return false;
    }

    pending.reservation = reservation;
    pending.reservationOwnership = DisplacementReservationOwnership::Reserved;
    return true;
}

bool Renderer::CancelPendingDisplacementReservation()
{
    auto& pending = m_pendingDisplacementUpdate;

    if (!ValidatePendingDisplacementReservation())
    {
        return false;
    }

    // CommandContext proves this exact reservation has not attempted submission.

    if (!m_commandContext.CancelSubmissionFenceReservation(pending.reservation))
    {
        pending.reservationOwnership = DisplacementReservationOwnership::Uncertain;
        pending.status = DisplacementUpdateStatus::FailedUncertain;
        InvalidateRecordingEligibility();
        return false;
    }

    pending.reservation = {};
    pending.reservationOwnership = DisplacementReservationOwnership::None;
    // Cancellation resolves only token capacity, never geometry/AS/patch state.

    return true;
}

bool Renderer::ArmPendingDisplacementSubmission()
{
    auto& pending = m_pendingDisplacementUpdate;

    if (!ValidatePendingDisplacementReservation() ||
        m_activeRecordingGeneration != 0 ||
        pending.recordingGeneration == 0 ||
        pending.recordingStage != DisplacementRecordingStage::MergedTLAS)
    {
        return false;
    }

    if (pending.historyPreparation != DisplacementHistoryPreparation::Performed ||
        pending.tlasPreparation[pending.frameSlot] != DisplacementTLASPreparation::Recorded)
    {
        return false;
    }

    pending.reservationOwnership = DisplacementReservationOwnership::Attempting;
    pending.status = DisplacementUpdateStatus::Submitting;
    return true;
}

bool Renderer::ResolvePendingDisplacementSubmission(
    ReservedSubmissionResult result,
    SubmissionFenceToken token)
{
    auto& pending = m_pendingDisplacementUpdate;

    if (pending.status != DisplacementUpdateStatus::Submitting ||
        pending.reservationOwnership != DisplacementReservationOwnership::Attempting)
    {
        return false;
    }

    InvalidateRecordingEligibility();

    const bool emptyToken = token.fenceValue == 0 && token.lifetime == 0 && token.retentionID == 0;

    if (result == ReservedSubmissionResult::NotSubmitted && emptyToken)
    {
        pending.status = DisplacementUpdateStatus::Recording;
        pending.reservationOwnership = DisplacementReservationOwnership::Reserved;
        return true; // Still unresolved; cancellation must succeed explicitly.
    }

    pending.submission = token; // Preserve even erroneous returned ownership.
    const auto& recovery = pending.frameRecovery;

    const auto& original = m_displacementCoverage.original;
    const bool coveredFrameSubmission =
        recovery.state == DisplacementFrameExitState::Empty ||
        (recovery.state == DisplacementFrameExitState::Uncertain && recovery.generation == original.generation &&

         recovery.frameSlot == original.frameSlot && recovery.sceneLifetime == pending.sceneResourceLifetime &&
         original.outcome == DisplacementRecordingOutcome::Submitted &&
         original.submission.lifetime == token.lifetime && original.submission.retentionID == token.retentionID &&

         original.submission.fenceValue == token.fenceValue);

    if (result == ReservedSubmissionResult::Submitted && token.lifetime == pending.reservation.lifetime &&
        token.retentionID == pending.reservation.reservationID && m_geometryUpdateFailed && coveredFrameSubmission &&
        ValidatePendingDisplacementIdentity() &&
        m_commandContext.QuerySubmissionFenceStatus(token) != SubmissionFenceStatus::Error &&

        AssociatePendingDisplacementTLASSubmission(pending.frameSlot, pending.recordingGeneration, result, token))
    {
        pending.reservation = {};
        pending.reservationOwnership = DisplacementReservationOwnership::None;
        pending.status = DisplacementUpdateStatus::Submitted;

        if constexpr (kEnableFrameHitchDiagnostics)
        {
            m_frameHitchDiagnostics.current.submitted = true;
        }

        {
            FrameHitchProbe loggingProbe(
                *this,
                FrameHitchRegion::SubmittedPhaseLogging,
                !kSuppressDisplacementLifecycleLoggingForDiagnostics);

            if constexpr (!kSuppressDisplacementLifecycleLoggingForDiagnostics)
            {
                Log::Info("Async displacement submitted revision " + std::to_string(pending.requestRevision) +
                          ", fence " + std::to_string(token.fenceValue) + ".");
            }
        }

        if (pending.frameRecovery.state == DisplacementFrameExitState::Uncertain)
        {
            // Ownership transfers only after exact token and TLAS association.
            pending.frameRecovery.state = DisplacementFrameExitState::Submitted;
        }

        return true;
    }

    pending.reservationOwnership = DisplacementReservationOwnership::Uncertain;
    pending.status = DisplacementUpdateStatus::FailedUncertain;
    m_geometryUpdateFailed = true;
    return false;
}

bool Renderer::CapturePendingDisplacementTLASUse(
    unsigned int frameSlot,
    bool rebuilt,
    bool recordingSucceeded,
    std::uint64_t previousTLASRecording)
{
    auto& pending = m_pendingDisplacementUpdate;

    if (m_displacementCoverage.enabled)
    {
        const auto& receipt = m_displacementCoverage.current;

        if (!ValidatePendingDisplacementCoverage() ||
            receipt.outcome != DisplacementRecordingOutcome::Active ||
            receipt.generation != m_activeRecordingGeneration ||
            receipt.frameSlot != frameSlot)
        {
            return false;
        }

        if (receipt.geometry.tlasRecording != 0)
        {
            return false;
        }
    }

    const bool isDisplacementFrame = pending.status == DisplacementUpdateStatus::Recording;

    if (!m_geometryUpdateFailed || !ValidatePendingDisplacementIdentity() ||
        !ValidateFrameDisplacementPreparation(frameSlot))
    {
        return false;
    }

    if (isDisplacementFrame)
    {
        if (!ValidatePendingDisplacementRecording(frameSlot))
        {
            return false;
        }
    }
    else
    {
        const auto completion = ObservePendingDisplacementCompletion();

        if (completion != DisplacementCompletionObservation::Pending &&
            completion != DisplacementCompletionObservation::Complete)
        {
            return false;
        }
    }

    auto& use = pending.tlasUses[frameSlot];

    if (use.consumerGeneration == m_activeRecordingGeneration)
    {
        return false; // No second upload/build evidence for this consumer recording.
    }

    TLASGeometryRecordingEvidence evidence{};

    if (rebuilt)
    {
        if (!recordingSucceeded || previousTLASRecording == m_rayTracingScene.GetTLASRecordingIdentity() ||
            (isDisplacementFrame && pending.recordingStage != DisplacementRecordingStage::BLAS))
        {
            return false;
        }

        const auto batch =

            isDisplacementFrame ? m_rayTracingScene.GetExclusiveRetirementBatch(pending.mesh) : pending.retirementBatch;

        if (!m_rayTracingScene.TryGetTLASGeometryEvidence(pending.mesh, batch, pending.requestRevision,
                                                          m_activeRecordingGeneration, frameSlot, evidence))
        {
            return false;
        }
    }
    else
    {
        if (isDisplacementFrame)
        {
            return false; // The displacement-containing frame must build merged TLAS.
        }

        if (m_displacementCoverage.enabled && m_displacementCoverage.submittedCount != 0)
        {
            // Revalidate the current shared TLAS for this new consumer. The
            // prior receipt itself remains immutable historical evidence.

            const auto& source = m_displacementCoverage.submitted[m_displacementCoverage.submittedCount - 1];

            if (m_rayTracingScene.ValidateTLASGeometryEvidence(pending.mesh, source.geometry))
            {
                evidence = source.geometry;
            }
        }
        else
        {
            for (const auto& source : pending.tlasUses)
            {

                if (source.evidence.geometryVersion == pending.requestRevision &&

                    m_commandContext.QuerySubmissionFenceStatus(source.submission) != SubmissionFenceStatus::Error &&
                    m_rayTracingScene.ValidateTLASGeometryEvidence(pending.mesh, source.evidence))
                {
                    evidence = source.evidence;
                    break;
                }
            }
        }

        if (evidence.tlasRecording == 0)
        {
            return false;
        }
    }

    if (!isDisplacementFrame && evidence.blasAddress != pending.replacementBLASAddress)
    {
        return false;
    }

    if (isDisplacementFrame)
    {
        pending.retirementBatch = evidence.retirement;
        pending.replacementBLASAddress = evidence.blasAddress;
    }

    use = {evidence, m_activeRecordingGeneration, {}};

    if (m_displacementCoverage.enabled)
    {
        m_displacementCoverage.current.geometry = evidence;
    }

    if (!isDisplacementFrame && rebuilt)
    {
        pending.tlasPreparation[frameSlot] = DisplacementTLASPreparation::Recorded;
    }

    // No-build use leaves this slot's upload preparation pending: consuming the
    // shared TLAS does not mean this slot's instance upload was rewritten.
    return true;
}

bool Renderer::AssociatePendingDisplacementTLASSubmission(
    unsigned int frameSlot,
    std::uint64_t generation,
    ReservedSubmissionResult result,
    SubmissionFenceToken token)
{
    auto& pending = m_pendingDisplacementUpdate;

    const auto fail = [&]()
    {
        m_geometryUpdateFailed = true;
        pending.status = DisplacementUpdateStatus::FailedUncertain;

        return false;
    };

    if (frameSlot >= kDisplacementLODFrameCount || !generation || m_activeRecordingGeneration != 0 ||

        !ValidatePendingDisplacementIdentity() || !m_geometryUpdateFailed ||

        (pending.status != DisplacementUpdateStatus::Submitting &&

         pending.status != DisplacementUpdateStatus::Submitted))
    {
        return fail();
    }

    auto& use = pending.tlasUses[frameSlot];

    const bool alreadyAssociated =

        use.submission.fenceValue != 0 || use.submission.lifetime != 0 || use.submission.retentionID != 0;

    const bool matchesGeometry = use.evidence.geometryVersion == pending.requestRevision &&

                                 use.evidence.blasAddress == pending.replacementBLASAddress;

    if (result != ReservedSubmissionResult::Submitted || use.consumerGeneration != generation || alreadyAssociated ||
        !matchesGeometry || !m_rayTracingScene.ValidateTLASGeometryEvidence(pending.mesh, use.evidence) ||
        m_commandContext.GetFrameFenceValue(frameSlot) != token.fenceValue ||
        m_commandContext.QuerySubmissionFenceStatus(token) == SubmissionFenceStatus::Error)
    {
        return fail();
    }

    // Later frames must belong to this queue lifetime and follow the original
    // displacement submission. The first submission has no predecessor token.

    if (pending.status == DisplacementUpdateStatus::Submitted &&
        (token.lifetime != pending.submission.lifetime || token.fenceValue <= pending.submission.fenceValue))
    {
        return fail();
    }

    use.submission = token;
    return true;
}

bool Renderer::ValidatePendingDisplacementIdentity() const
{
    const RendererDisplacement::ValidationContext context{m_sceneResourceScene, m_sceneResourceIdentity, m_sceneResourceLifetime};

    return RendererDisplacement::ValidateIdentity(m_pendingDisplacementUpdate, context);
}

bool Renderer::PreparePendingDisplacementForFrame(unsigned int frameSlot)
{
    PendingDisplacementUpdate& pending = m_pendingDisplacementUpdate;

    // One record owns the exclusive update: replacement/release/Render entry
    // points remain guarded until it is resolved. Never prepare a submitted or
    // uncertain record, or invalidate history for a different slot/lifetime.

    if (pending.status != DisplacementUpdateStatus::Recording ||
        frameSlot >= kDisplacementLODFrameCount ||
        pending.frameSlot != frameSlot ||
        pending.submission.fenceValue != 0)
    {
        return false;
    }

    if (pending.submission.lifetime != 0 ||
        pending.submission.retentionID != 0 ||
        pending.requestRevision == 0 ||
        !m_geometryUpdateFailed)
    {
        return false;
    }

    if (!HasUnresolvedDisplacementUpdate() ||
        !ValidatePendingDisplacementIdentity() ||
        !ValidatePendingDisplacementRecording(frameSlot) ||
        !ValidateFrameDisplacementPreparation(frameSlot))
    {
        return false;
    }

    if (pending.historyPreparation == DisplacementHistoryPreparation::NotRequested)
    {
        pending.historyPreparation = DisplacementHistoryPreparation::Requested;
    }

    if (pending.historyPreparation == DisplacementHistoryPreparation::Requested)
    {
        InvalidateSceneLighting(SceneLightingInvalidation::Displacement);
        ResetSceneHistory();
        pending.historyPreparation = DisplacementHistoryPreparation::Performed;
    }

    for (unsigned int slot = 0; slot < kDisplacementLODFrameCount; ++slot)
    {
        if (pending.tlasPreparation[slot] == DisplacementTLASPreparation::NotRequested)
        {
            pending.tlasPreparation[slot] = DisplacementTLASPreparation::Requested;
            m_pendingGeometryTLASRefresh[slot] = true;
        }

        // Repeated preparation must not re-arm consumed requests or downgrade
        // a Recorded milestone. No TLAS upload/build occurs in this helper.
    }

    return true;
}

bool Renderer::PrepareFrameDisplacementRequest(
    const Scene& scene,
    Mesh& mesh,
    std::uint64_t requestRevision,
    const DisplacementMeshSettings& settings)
{
    if (!kEnableFrameDisplacementRequestPreparation ||
        HasUnresolvedDisplacementUpdate() ||
        m_geometryUpdateFailed ||
        m_completedDisplacementUpdate.requestRevision != 0)
    {
        return false;
    }

    if (m_activeRecordingGeneration != 0 ||
        !requestRevision ||
        !m_sceneResourceLifetime ||
        m_sceneResourceIdentity != scene.GetIdentity())
    {
        return false;
    }

    if (settings.patchLODs.empty())
    {
        return false;
    }

    if (!ValidateDisplacementHeightmapRegistration() || m_heightmapRegistration.scene != scene.GetIdentity() ||

        m_heightmapRegistration.mesh != &mesh)
    {
        return false;
    }

    if (!RenderSlotView(scene).Presents(&mesh))
    {
        return false;
    }

    // Allocate/build the owned CPU snapshot before reserving scarce token capacity.
    std::vector<std::uint32_t> patchLODs(
        settings.patchLODs.begin(),
        settings.patchLODs.end());
    DisplacementMeshSettings ownedSettings = settings;

    ownedSettings.patchLODs = patchLODs;
    DisplacementGPUIndexLayout layout{};

    RayTracingGeometryCounts counts{};

    if (!BuildDisplacementRequestLayout(mesh, ownedSettings, layout, counts) ||

        !m_displacementGPUPatchBuffer.HasReadyPersistentCapacity(layout.patches.size()))
    {
        return false; // Growth belongs to a separate confirmed-idle preparation stage.
    }

    auto& pending = m_pendingDisplacementUpdate;
    pending.scene = &scene;
    pending.sceneIdentity = scene.GetIdentity();
    pending.sceneResourceLifetime = m_sceneResourceLifetime;
    pending.sceneRevision = scene.GetStructureRevision();

    pending.requestRevision = requestRevision;
    pending.mesh = &mesh;
    pending.targetCounts = counts;

    pending.patchLODs = std::move(patchLODs);

    pending.settings = settings;
    pending.settings.patchLODs = {}; // Never store a view into caller/local memory.
    pending.layout = std::move(layout);

    pending.preparedPatchResource = m_displacementGPUPatchBuffer.GetResource();
    pending.preparedPatchDescriptor = m_displacementGPUPatchBuffer.GetDescriptorIndex();
    pending.status = DisplacementUpdateStatus::Prepared;

    // Reservation is the final fallible acquisition. Failure cannot have submitted
    // anything or changed patch tracking, so there is no reservation to cancel.

    if (!ReservePendingDisplacementSubmission())
    {
        pending.status = DisplacementUpdateStatus::Discarded;

        if (!pending.ResetResolved())
        {
            m_geometryUpdateFailed = true;
        }

        return false;
    }

    return true;
}

bool Renderer::CancelPreparedDisplacementRequest()
{
    auto& pending = m_pendingDisplacementUpdate;

    if (pending.status != DisplacementUpdateStatus::Prepared || m_displacementCoverage.enabled ||
        !ValidatePendingDisplacementReservation())
    {
        return false;
    }

    if (!CancelPendingDisplacementReservation())
    {
        m_geometryUpdateFailed = true;
        return false;
    }

    pending.status = DisplacementUpdateStatus::Discarded;

    if (!pending.ResetResolved())
    {
        m_geometryUpdateFailed = true;
        return false;
    }

    return true;
}

bool Renderer::ActivatePreparedDisplacementRequest(unsigned int frameSlot)
{
    auto& pending = m_pendingDisplacementUpdate;

    if (!kEnableFrameDisplacementRequestPreparation ||
        pending.status != DisplacementUpdateStatus::Prepared ||
        !ValidatePendingDisplacementIdentity() ||
        !ValidateDisplacementHeightmapRegistration())
    {
        return false;
    }

    if (m_geometryUpdateFailed ||
        m_displacementCoverage.enabled ||
        m_activeRecordingGeneration == 0 ||
        m_activeRecordingSlot != frameSlot)
    {
        return false;
    }

    if (frameSlot >= kDisplacementLODFrameCount ||
        !m_frameDisplacementPreparation.slotAcquired ||
        m_frameDisplacementPreparation.uploadResetCount != 0 ||
        pending.reservationOwnership != DisplacementReservationOwnership::Reserved)
    {
        return false;
    }

    if (!pending.reservation.lifetime ||
        !pending.reservation.reservationID ||
        pending.preparedPatchResource != m_displacementGPUPatchBuffer.GetResource() ||
        pending.preparedPatchDescriptor != m_displacementGPUPatchBuffer.GetDescriptorIndex())
    {
        return false;
    }

    if (!m_displacementGPUPatchBuffer.HasReadyPersistentCapacity(pending.layout.patches.size()))
    {
        return false;
    }

    const RendererDisplacement::ValidationContext context{m_sceneResourceScene, m_sceneResourceIdentity, m_sceneResourceLifetime,
                                                          m_activeRecordingGeneration, kDisplacementLODFrameCount,
                                                          m_geometryUpdateFailed};
    return RendererDisplacement::ActivateRecording(pending, m_displacementCoverage, context, m_activeRecordingSlot,
                                                   frameSlot, m_geometryUpdateFailed);
}

Renderer::DisplacementFrameExitScope::DisplacementFrameExitScope(Renderer& owner) : renderer(owner)
{
    const auto& coverage = renderer.m_displacementCoverage;
    const bool laterFrame = renderer.ValidatePendingDisplacementCoverage() && coverage.submittedCount != 0 &&
                            renderer.m_pendingDisplacementUpdate.status == DisplacementUpdateStatus::Submitted &&
                            coverage.current.outcome == DisplacementRecordingOutcome::Active &&
                            coverage.current.generation == renderer.m_activeRecordingGeneration &&
                            coverage.current.frameSlot == renderer.m_activeRecordingSlot &&
                            renderer.m_activeRecordingGeneration != 0 &&
                            renderer.ValidateDisplacementHeightmapRegistration();

    if (kEnableDisplacementFrameExitResolution && renderer.m_displacementExitScopeGeneration == 0 &&
        (renderer.ValidatePendingDisplacementRecording(renderer.m_activeRecordingSlot) || laterFrame))
    {
        renderer.m_displacementExitScopeGeneration = renderer.m_activeRecordingGeneration;
        armed = true;
    }
}

Renderer::DisplacementFrameExitScope::~DisplacementFrameExitScope()
{
    // Not instantiated by active Render. The future scope covers every return,
    // rather than relying on each individual allocation/pass failure branch.

    if (!armed)
    {
        return;
    }

    if (!renderer.ResolveDisplacementFrameExit())
    {
        Log::Error("Displacement frame exit remains unresolved; rendering and teardown remain blocked.");
    }

    renderer.m_displacementExitScopeGeneration = 0;
}

bool Renderer::CaptureDisplacementFrameRecovery(unsigned int frameSlot)
{
    auto& pending = m_pendingDisplacementUpdate;

    if (!kEnableDisplacementFrameExitResolution ||
        m_displacementExitScopeGeneration == 0 ||
        m_displacementExitScopeGeneration != m_activeRecordingGeneration ||
        pending.frameRecovery.state != DisplacementFrameExitState::Empty)
    {
        return false;
    }

    if (!ValidatePendingDisplacementRecording(frameSlot) ||
        !ValidatePendingDisplacementReservation() ||
        !ValidatePendingDisplacementCoverage() ||
        !ValidateFrameDisplacementPreparation(frameSlot))
    {
        return false;
    }

    if (!ValidateDisplacementHeightmapRegistration() ||
        m_heightmapRegistration.mesh != pending.mesh ||
        m_heightmapRegistration.sceneLifetime != pending.sceneResourceLifetime)
    {
        return false;
    }

    DisplacementFrameRecovery recovery{};
    recovery.generation = m_activeRecordingGeneration;
    recovery.sceneLifetime = pending.sceneResourceLifetime;
    recovery.frameSlot = frameSlot;

    recovery.mesh = pending.mesh;

    recovery.heightmap = m_heightmapRegistration.texture;
    recovery.patchResource = m_displacementGPUPatchBuffer.GetResource();
    recovery.vertexState = pending.mesh->GetVertexBufferState();

    recovery.indexState = pending.mesh->GetIndexBufferState();

    recovery.heightmapStates = recovery.heightmap->GetSubresourceStates();

    recovery.patchState = m_displacementGPUPatchBuffer.GetStateSnapshot();
    recovery.state = DisplacementFrameExitState::Recording;

    pending.frameRecovery = std::move(recovery);
    return true;
}

bool Renderer::ResolveDisplacementFrameExit()
{
    // Later frames own their coverage recording, not the original update's
    // snapshots. In particular, never restore already-submitted patch states.

    if (m_displacementCoverage.enabled && m_displacementCoverage.submittedCount != 0 &&
        m_displacementCoverage.current.generation != m_pendingDisplacementUpdate.recordingGeneration)
    {
        return ResolveLaterDisplacementFrameExit();
    }

    auto& pending = m_pendingDisplacementUpdate;
    auto& recovery = pending.frameRecovery;

    if (recovery.state == DisplacementFrameExitState::Empty && m_displacementCoverage.enabled)
    {
        // Diagnostic allocation can fail before snapshots/compute exist.
        // Resolve that original whole-frame recording too, without inventing
        // snapshots or treating eligibility invalidation as discard.
        const auto& receipt = m_displacementCoverage.current;
        const bool matching =
            ValidatePendingDisplacementIdentity() && pending.status == DisplacementUpdateStatus::Recording &&
            receipt.generation == pending.recordingGeneration &&
            receipt.generation == m_displacementExitScopeGeneration && receipt.frameSlot == pending.frameSlot;
        const bool discarded = matching && AbortTrackedRecording();
        const bool canceled = discarded && CancelPendingDisplacementReservation();
        m_displacementCoverage.failed = true;
        m_geometryUpdateFailed = true;

        if (!canceled)
        {
            pending.status = DisplacementUpdateStatus::FailedUncertain;
        }

        return canceled;
    }

    if (recovery.state == DisplacementFrameExitState::Empty ||
        recovery.state == DisplacementFrameExitState::Discarded ||

        recovery.state == DisplacementFrameExitState::Submitted)
    {
        return true; // Submitted ownership belongs to completion, never abort.
    }

    m_geometryUpdateFailed = true;
    const auto& receipt = m_displacementCoverage.current;
    const bool unsubmitted =

        recovery.state == DisplacementFrameExitState::Recording || recovery.state == DisplacementFrameExitState::Ended;
    const bool matchingRecording =
        recovery.generation != 0 && recovery.generation == pending.recordingGeneration &&
        recovery.generation == receipt.generation && recovery.frameSlot == pending.frameSlot &&
        recovery.frameSlot == receipt.frameSlot &&
        (m_activeRecordingGeneration == 0 ||
         (m_activeRecordingGeneration == recovery.generation && m_activeRecordingSlot == recovery.frameSlot));
    const bool validIdentity = ValidatePendingDisplacementIdentity() && ValidateDisplacementHeightmapRegistration() &&
                               recovery.sceneLifetime == pending.sceneResourceLifetime &&
                               recovery.mesh == pending.mesh && recovery.heightmap == m_heightmapRegistration.texture &&
                               recovery.patchResource == m_displacementGPUPatchBuffer.GetResource();

    if (!unsubmitted || !matchingRecording || !validIdentity ||
        pending.reservationOwnership != DisplacementReservationOwnership::Reserved ||

        (receipt.outcome != DisplacementRecordingOutcome::Active &&

         receipt.outcome != DisplacementRecordingOutcome::Recorded) ||
        !AbortTrackedRecording())
    {
        // Failed Close (including Close after End) is not discard confirmation.
        // Keep snapshots, staging, reservation/token and all AS resources owned.
        recovery.state = DisplacementFrameExitState::Uncertain;

        pending.status = DisplacementUpdateStatus::FailedUncertain;
        m_displacementCoverage.failed = true;
        InvalidateRecordingEligibility();
        return false;
    }

    recovery.mesh->RestoreBufferStatesAfterAbort(recovery.vertexState, recovery.indexState);
    recovery.heightmap->RestoreStatesAfterAbort(recovery.heightmapStates);
    m_displacementGPUPatchBuffer.RestoreStateAfterAbort(recovery.patchState);
    recovery.state = DisplacementFrameExitState::Discarded;

    // This restores only tracking for discarded barriers. AS ownership and
    // TLAS CPU instance descriptions have no rollback contract. Retain both
    // old/new resources and the reservation; never resume this failed frame.

    if (recovery.asMutationStarted)
    {
        pending.status = DisplacementUpdateStatus::FailedUncertain;
    }

    return true;
}

Renderer::FrameDisplacementRecordingResult Renderer::RecordPendingDisplacementForFrame(unsigned int frameSlot)
{
    FrameHitchProbe displacementProbe(
        *this,
        FrameHitchRegion::Displacement);

    auto& pending = m_pendingDisplacementUpdate;

    if (!kEnableFrameIntegratedDisplacementRecording || !ValidatePendingDisplacementRecording(frameSlot) ||
        !ValidateFrameDisplacementPreparation(frameSlot) || !ValidatePendingDisplacementReservation() ||
        !ValidatePendingDisplacementCoverage() || m_frameDisplacementPreparation.ordinaryTLASRecorded ||
        m_frameDisplacementPreparation.mergedTLASRecorded || pending.recordingStage != DisplacementRecordingStage::None)
    {
        return FrameDisplacementRecordingResult::Rejected;
    }

    if (!ValidateDisplacementHeightmapRegistration() || m_heightmapRegistration.mesh != pending.mesh ||
        m_heightmapRegistration.sceneLifetime != pending.sceneResourceLifetime)
    {

        return FrameDisplacementRecordingResult::Rejected;
    }

    Texture& heightmap = *m_heightmapRegistration.texture;

    if (pending.patchLODs.empty() || pending.preparedPatchResource != m_displacementGPUPatchBuffer.GetResource() ||
        pending.preparedPatchDescriptor != m_displacementGPUPatchBuffer.GetDescriptorIndex())
    {
        return FrameDisplacementRecordingResult::Rejected;
    }

    const auto& layout = pending.layout;
    const auto& settings = pending.settings;

    if (pending.targetCounts.indexCount != layout.totalIndexCount ||
        !m_displacementGPUPatchBuffer.HasReadyPersistentCapacity(layout.patches.size()))
    {
        return FrameDisplacementRecordingResult::Rejected;
    }

    SubmittedDisplacementBinding binding{};

    if (!TryBuildPendingDisplacementBinding(pending.mesh, binding))
    {
        return FrameDisplacementRecordingResult::Rejected;
    }

    m_displacementWallClock.recordingStart = CpuTiming::Clock::now();
    Mesh& mesh = *pending.mesh;

    if (!CaptureDisplacementFrameRecovery(frameSlot))
    {
        return FrameDisplacementRecordingResult::Rejected;
    }

    const auto abortFrame = [&]()
    {
        const bool discarded = ResolveDisplacementFrameExit();
        return discarded ? FrameDisplacementRecordingResult::Discarded : FrameDisplacementRecordingResult::Unresolved;
    };

    if (!PreparePendingDisplacementForFrame(frameSlot))
    {
        return abortFrame();
    }

    ID3D12GraphicsCommandList* commandList = m_commandContext.GetCommandList();

    ID3D12DescriptorHeap* heaps[] = {m_resourceDescriptorHeap.GetHeap()};
    commandList->SetDescriptorHeaps(1, heaps);

    CpuTiming::Clock::time_point diagnosticStageStart{};

    if constexpr (kEnableFrameHitchDiagnostics)
    {
        diagnosticStageStart = CpuTiming::Clock::now();
    }

    if (!RendererDisplacement::RecordPatchAndCompute(commandList, m_displacementGPUPatchBuffer, m_uploadBuffer,
                                                     m_displacementVerticesPass, m_displacementIndicesPass, mesh,
                                                     heightmap, layout, settings))
    {
        return abortFrame();
    }

    if constexpr (kEnableFrameHitchDiagnostics)
    {
        m_displacementWallClock.diagnosticComputeMilliseconds = CpuTiming::MillisecondsSince(diagnosticStageStart);

        m_frameHitchDiagnostics.current.compute = m_displacementWallClock.diagnosticComputeMilliseconds;
    }

    if (!AdvancePendingDisplacementRecording(frameSlot, DisplacementRecordingStage::Compute, true))
    {
        return abortFrame();
    }

    m_displacementWallClock.computeEnd = CpuTiming::Clock::now();

    // Read transitions and UAV barriers come from the existing compute/AS APIs.
    // No inter-submission decay occurs between compute and BLAS input reads.

    pending.frameRecovery.asMutationStarted = true;
    ID3D12GraphicsCommandList4* buildList = m_commandContext.GetRayTracingCommandList();

    if constexpr (kEnableFrameHitchDiagnostics)
    {
        diagnosticStageStart = CpuTiming::Clock::now();
    }

    if (!m_rayTracingScene.RebuildMeshBLAS(m_graphicsDevice.GetRayTracingDevice(), buildList, &mesh,
                                           pending.targetCounts))
    {
        return abortFrame();
    }

    if constexpr (kEnableFrameHitchDiagnostics)
    {
        m_displacementWallClock.diagnosticBLASMilliseconds = CpuTiming::MillisecondsSince(diagnosticStageStart);

        m_frameHitchDiagnostics.current.blas = m_displacementWallClock.diagnosticBLASMilliseconds;
    }

    if (!AdvancePendingDisplacementRecording(frameSlot, DisplacementRecordingStage::BLAS, true))
    {
        return abortFrame();
    }

    const auto previousTLASRecording = m_rayTracingScene.GetTLASRecordingIdentity();

    if constexpr (kEnableFrameHitchDiagnostics)
    {
        diagnosticStageStart = CpuTiming::Clock::now();
    }

    if (!m_rayTracingScene.UpdateTransformsAndRefreshTLASReferences(buildList, frameSlot, *pending.scene))
    {
        return abortFrame();
    }

    if constexpr (kEnableFrameHitchDiagnostics)
    {
        m_displacementWallClock.diagnosticTLASMilliseconds = CpuTiming::MillisecondsSince(diagnosticStageStart);
        m_frameHitchDiagnostics.current.tlas = m_displacementWallClock.diagnosticTLASMilliseconds;
    }

    if (!CapturePendingDisplacementTLASUse(frameSlot, true, true, previousTLASRecording) ||

        !AdvancePendingDisplacementRecording(frameSlot, DisplacementRecordingStage::MergedTLAS, true))
    {
        return abortFrame();
    }

    m_pendingGeometryTLASRefresh[frameSlot] = false;
    m_displacementWallClock.recordingEnd = CpuTiming::Clock::now();

    if constexpr (kEnableFrameHitchDiagnostics)
    {
        m_frameHitchDiagnostics.current.recorded = true;
    }

    {
        FrameHitchProbe loggingProbe(
            *this,
            FrameHitchRegion::RecordedPhaseLogging,
            !kSuppressDisplacementLifecycleLoggingForDiagnostics);

        if constexpr (!kSuppressDisplacementLifecycleLoggingForDiagnostics)
        {
            Log::Info("Async displacement recorded revision " + std::to_string(pending.requestRevision) +
                      ", frame slot " + std::to_string(frameSlot) + ".");
        }
    }

    return FrameDisplacementRecordingResult::Recorded;
}

Renderer::DisplacementCompletionObservation Renderer::ObservePendingDisplacementCompletion() const
{
    const PendingDisplacementUpdate& pending = m_pendingDisplacementUpdate;

    if (pending.status == DisplacementUpdateStatus::Empty)
    {
        // An allegedly empty record must not conceal a retained submission.

        return HasUnresolvedDisplacementUpdate() ? DisplacementCompletionObservation::Error
                                                 : DisplacementCompletionObservation::NoUpdate;
    }

    if (pending.status != DisplacementUpdateStatus::Submitted ||
        pending.reservationOwnership != DisplacementReservationOwnership::None || pending.reservation.lifetime != 0 ||
        pending.reservation.reservationID != 0 || !ValidatePendingDisplacementIdentity() ||

        pending.frameSlot >= kDisplacementLODFrameCount)
    {
        return DisplacementCompletionObservation::Error;
    }

    // Query validates token provenance and detects device loss. No state is
    // changed, even on completion/error: unresolved lifecycle guards stay armed.

    switch (m_commandContext.QuerySubmissionFenceStatus(pending.submission))
    {
    case SubmissionFenceStatus::Pending:
        return DisplacementCompletionObservation::Pending;
    case SubmissionFenceStatus::Complete:
        return DisplacementCompletionObservation::Complete;
    case SubmissionFenceStatus::Error:
        return DisplacementCompletionObservation::Error;
    }

    return DisplacementCompletionObservation::Error;
}

bool Renderer::FinalizePendingDisplacementUpdate(DisplacementCompletionResult& result)
{
    if (m_displacementCoverage.enabled)
    {
        return false; // Covered updates require selective, async-aware retirement.
    }

    PendingDisplacementUpdate& pending = m_pendingDisplacementUpdate;

    const auto fail = [&]()
    {
        m_geometryUpdateFailed = true;
        pending.status = DisplacementUpdateStatus::FailedUncertain;

        Log::Error("Pending displacement finalization failed; rendering and resource reuse remain disabled.");
        return false;
    };
    const DisplacementCompletionObservation observation = ObservePendingDisplacementCompletion();

    if (observation != DisplacementCompletionObservation::Complete)
    {
        if (observation == DisplacementCompletionObservation::Error)
        {
            return fail();
        }

        return false; // NoUpdate/Pending: observation only, no mutation.
    }

    // The single record plus guarded Render/replacement/release paths excludes
    // later old-BLAS readers and other retirement batches. This update's DIRECT
    // fence covers earlier queue users. Do not relax those guards independently.

    if (!m_geometryUpdateFailed || !HasUnresolvedDisplacementUpdate() || !ValidatePendingDisplacementIdentity() ||

        pending.requestRevision == 0)
    {
        return fail();
    }

    Mesh& mesh = *pending.mesh; // Identity/lifetime validated before dereference.
    const size_t vertexCount = pending.targetCounts.vertexCount;
    const size_t indexCount = pending.targetCounts.indexCount;

    ID3D12Resource* vertices = mesh.GetVertexBufferResource();
    ID3D12Resource* indices = mesh.GetIndexBufferResource();

    if (vertexCount == 0 || indexCount == 0 || indexCount % 3 != 0 || vertexCount > mesh.GetVertexCapacity() ||

        indexCount > mesh.GetIndexCapacity() || mesh.GetVertexStride() != sizeof(PackedVertex) || vertexCount > UINT_MAX / sizeof(PackedVertex) ||
        indexCount > UINT_MAX / sizeof(unsigned int) || mesh.GetIndexFormat() != DXGI_FORMAT_R32_UINT || !vertices ||
        !indices || mesh.GetVertexBufferAddress() == 0 || mesh.GetIndexBufferAddress() == 0 ||

        mesh.GetVertexBufferUAVDescriptorIndex() == UINT_MAX || mesh.GetIndexBufferUAVDescriptorIndex() == UINT_MAX)
    {
        return fail();
    }

    const D3D12_RESOURCE_DESC vertexDesc = vertices->GetDesc();
    const D3D12_RESOURCE_DESC indexDesc = indices->GetDesc();

    if (vertexDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||

        indexDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || vertexDesc.Width < vertexCount * sizeof(PackedVertex) ||

        indexDesc.Width < indexCount * sizeof(unsigned int))
    {
        return fail();
    }

    const DisplacementCompletionResult completed{pending.sceneIdentity, pending.sceneResourceLifetime, pending.sceneRevision,
                                                 pending.requestRevision};
    // One-shot boundary: any subsequent failure becomes terminal, so neither
    // non-idempotent patch completion nor publication can be repeated.

    pending.status = DisplacementUpdateStatus::Finalizing;

    if (!m_displacementGPUPatchBuffer.ConfirmUpdateCompletion(true))
    {
        return fail();
    }

    if (!mesh.SetGPUGeneratedGeometryCounts(vertexCount, indexCount))
    {
        return fail();
    }

    m_rayTracingScene.ReleaseRetiredBLASResources();
    InvalidateSceneLighting(SceneLightingInvalidation::Displacement);
    ResetSceneHistory();
    m_pendingGeometryTLASRefresh[0] = true;
    m_pendingGeometryTLASRefresh[1] = true;

    if (!m_commandContext.ReleaseSubmissionFence(pending.submission))
    {
        return fail();
    }

    pending.submission = {};
    pending.status = DisplacementUpdateStatus::Completed;

    if (!pending.ResetResolved())
    {
        return fail();
    }

    result = completed;
    m_geometryUpdateFailed = false;
    return true;
}

bool Renderer::FinalizeCoveredDisplacementUpdate(DisplacementCompletionResult& result)
{
    auto& pending = m_pendingDisplacementUpdate;
    auto& coverage = m_displacementCoverage;

    const auto fail = [&]()
    {
        coverage.failed = true;
        pending.status = DisplacementUpdateStatus::FailedUncertain;
        m_geometryUpdateFailed = true;
        Log::Error("Covered displacement finalization failed; ownership and rendering remain blocked.");

        return false;
    };

    const auto observation = ObservePendingDisplacementCompletion();

    if (observation != DisplacementCompletionObservation::Complete)
    {
        if (observation == DisplacementCompletionObservation::Error)
        {
            return fail();
        }

        return false; // NoUpdate/Pending cannot resolve coverage or publish geometry.
    }

    if (!ValidatePendingDisplacementRetirementCoverage() || m_activeRecordingGeneration != 0)
    {
        return fail();
    }

    // Discharge later provenance only after the full retirement proof. Their
    // replacement resources remain owned even when their fences are pending.

    if (!CleanupLaterDisplacementSubmissions())
    {
        return fail();
    }

    if (!BeginPendingDisplacementCoverageResolution())
    {
        return fail();
    }

    const DisplacementCompletionResult completed{pending.sceneIdentity, pending.sceneResourceLifetime, pending.sceneRevision,
                                                 pending.requestRevision};
    pending.status = DisplacementUpdateStatus::Finalizing;

    if (!m_displacementGPUPatchBuffer.ConfirmUpdateCompletion(true))
    {
        return fail();
    }

    if (!pending.mesh->SetGPUGeneratedGeometryCounts(pending.targetCounts.vertexCount, pending.targetCounts.indexCount))
    {
        return fail();
    }

    // The completed original DIRECT submission covers all earlier old-BLAS
    // users. Every later accepted submission uses this replacement version.
    // Release only this exclusive batch; later readers may still use the new AS.

    if (!m_rayTracingScene.ReleaseRetirementBatch(pending.mesh, pending.retirementBatch, true, true))
    {
        return fail();
    }

    // History was performed before the original frame's temporal consumers.
    // Keep TLAS flags and pending per-slot uploads as recorded; shared-TLAS reuse
    // never implies that another slot's instance upload has been consumed.

    if (!m_commandContext.ReleaseSubmissionFence(pending.submission))
    {
        return fail();
    }

    pending.submission = {};

    pending.status = DisplacementUpdateStatus::Completed;

    if (!pending.ResetResolved())
    {
        return fail();
    }

    // This is the sole coverage-clear point. All fallible finalization steps
    // succeeded; no active/unsubmitted recording or owned original token remains.
    // Checked cleanup resolved all later-token owners; historical receipts
    // remained intact throughout finalization, including every failure path.

    coverage = {};
    result = completed;
    m_geometryUpdateFailed = false;
    return true;
}

bool Renderer::TryGetSubmittedDisplacementBinding(
    const Mesh* mesh,
    SubmittedDisplacementBinding& binding) const
{
    const PendingDisplacementUpdate& pending = m_pendingDisplacementUpdate;

    // Compare identity without dereferencing the caller's pointer. Observation
    // validates scene lifetime/membership and retained submission provenance.

    if (!mesh || mesh != pending.mesh || pending.requestRevision == 0)
    {
        return false;
    }

    const DisplacementCompletionObservation observation = ObservePendingDisplacementCompletion();

    if (observation != DisplacementCompletionObservation::Pending &&
        observation != DisplacementCompletionObservation::Complete)
    {

        return false;
    }

    return TryBuildPendingDisplacementBinding(mesh, binding);
}

bool Renderer::TryGetRecordingDisplacementBinding(
    const Mesh* mesh,
    unsigned int frameSlot,
    SubmittedDisplacementBinding& binding) const
{
    const PendingDisplacementUpdate& pending = m_pendingDisplacementUpdate;

    if (!mesh ||
        mesh != pending.mesh ||
        !ValidatePendingDisplacementRecording(frameSlot) ||
        !ValidateFrameDisplacementPreparation(frameSlot))
    {
        return false;
    }

    if (!m_frameDisplacementPreparation.mergedTLASRecorded ||
        pending.historyPreparation != DisplacementHistoryPreparation::Performed ||
        pending.recordingStage != DisplacementRecordingStage::MergedTLAS ||
        pending.tlasPreparation[frameSlot] != DisplacementTLASPreparation::Recorded)
    {
        return false;
    }

    return TryBuildPendingDisplacementBinding(mesh, binding);
}

bool Renderer::TryBuildPendingDisplacementBinding(

    const Mesh* mesh,
    SubmittedDisplacementBinding& binding) const
{
    const PendingDisplacementUpdate& pending = m_pendingDisplacementUpdate;

    // Independently protect the dereference; lifecycle/queue eligibility is
    // established by the recording-time or submitted-version caller.

    if (!mesh || mesh != pending.mesh || !ValidatePendingDisplacementIdentity())
    {
        return false;
    }

    return RendererDisplacement::TryBuildGeometryBinding(*mesh, pending.targetCounts, binding);
}

// --------------
// Initialization
// --------------

bool Renderer::Initialize(
    void* windowHandle,
    unsigned int width,
    unsigned int height,
    const std::filesystem::path& assetRoot, std::span<const std::byte> packagedShaders,
    const HDRImageData* initialEnvironment, std::string environmentIdentity, bool deferEditorResources,
    std::span<const std::byte> packagedMaterialTables, const RenderingConfiguration* initialConfiguration,
    bool deferSceneRenderer, bool projectWorkflowStart)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::CoreRenderer);

    // M0c.5 Stage 5.0 diagnostics (ENGINE_STARTUP_TIMING): back-to-back phases of initialization on the startup timeline.
    // Each beginStartupPhase ends the previous phase; the last ends when this function returns. One flag test when disabled.
    std::optional<TransitionTiming::Scope> startupPhase;
    const auto beginStartupPhase = [&startupPhase](std::string_view phase)
    {
        if(!TransitionTiming::StartupEnabled())
        {
            return;
        }

        startupPhase.reset();
        startupPhase.emplace(std::string("Renderer::Initialize: ") + std::string(phase), 0.0, TransitionTiming::Startup);
    };
    beginStartupPhase("Settings and diagnostic configuration");

    if (m_heightmapRegistration.registered)
    {
        Log::Error("Cannot reinitialize Renderer before checked heightmap unregistration.");
        return false;
    }

    RecordingEligibilityScope recordingEligibility{*this};

    if (HasUnresolvedDisplacementUpdate())
    {
        Log::Error("Cannot initialize Renderer with an unresolved displacement update.");
        return false;
    }

    // Render targets, depth buffers and unordered-access textures created on this thread are placed in Engine-owned heaps
    // and activated on the frame recording, so resizes and mode changes free nothing to the OS (TextureMemoryAllocator.h).
    TextureMemoryAllocator::PlaceRenderThreadTargets();

    m_dlssFailure.clear();
    m_dlssRetryPending = false;
    m_dlssPublishedState.clear();
    m_dlssPublishedDetail.clear();
    m_packagedRuntime = !packagedShaders.empty();
    // Cooked-game port: Ray Reconstruction runs in packaged games too (Build Game deploys nvngx_dlssd.dll beside the
    // game when the project selects it, user decision 2026-11-26), so NGX is queried for it there as in the Editor.
    m_dlssBackend.SetRayReconstructionPermitted(true);
    // FG.1, cooked-game port: Frame Generation too (nvngx_dlssg.dll ships when the saved settings enable it; a packaged
    // frame generates from its offscreen final image, RecordPackagedPresentationCopy).
    m_dlssBackend.SetFrameGenerationPermitted(true);
    m_projectWorkflowStart = projectWorkflowStart && !m_packagedRuntime;
    // PS.5C: the worker's private shader library for the PSR auxiliary pipelines reads the same cooked bootstrap.
    m_packagedShaderPayload = m_packagedRuntime ?
        std::make_shared<const std::vector<std::byte>>(packagedShaders.begin(), packagedShaders.end()) : nullptr;
    m_sceneResourceLifetime = 0;
    m_sceneResourceScene = nullptr;
    m_sceneResourceIdentity = 0;
    m_rayTracingScene.SetBLASMemoryPool(&m_blasMemoryPool);
    m_rayTracingScene.SetPlaceholderSources(&m_resourceUploader, &m_resourceDescriptorHeap);
    m_rayTracingScene.SetShaderLibrary(&m_shaderLibrary);

    // Diagnostics only: the existing CPU frame-hitch report is logged when ENGINE_FRAME_HITCH_LOGGING is exactly "1".
    // A longer value does not fit the buffer and returns its required size, so it leaves the report off.
    char frameHitchLogging[2]{};
    m_frameHitchDiagnostics.loggingEnabled = IsFrameHitchDiagnosticsEnabled() &&
        GetEnvironmentVariableA("ENGINE_FRAME_HITCH_LOGGING", frameHitchLogging, sizeof(frameHitchLogging)) == 1 &&
        frameHitchLogging[0] == '1';

    // NRD RELAX diagnostics, each applied on top of PathTraceRelaxSettings() into the one override that regular RELAX
    // and the hybrid's RELAX diffuse share; every other RELAX setting stays production.
    //   R.2 ENGINE_NRD_RELAX_ANTILAG exactly "1": the SDK's default antilag (nrd::RelaxAntilagSettings{}) in place of
    //   the production off. R.8 exactly "2": NVIDIA RTXPT's antilag (Rtxpt/NRD/NrdConfig.cpp, NRD 4.17.3), acceleration
    //   0.55, reset 0.5, spatial sigma 2.5, temporal sigma 0.3; its other RELAX settings are not taken. "0", unset or
    //   anything else: production.
    //   R.5 ENGINE_NRD_RELAX_DIFFUSE_HISTORY exactly "16": diffuseMaxAccumulatedFrameNum 16 in place of 30 (still above
    //   diffuseMaxFastAccumulatedFrameNum 6 and historyFixFrameNum 3). "30", unset or anything else: production.
    //   R.7 ENGINE_NRD_RELAX_DIFFUSE_PREPASS exactly "0": diffusePrepassBlurRadius 0 in place of 30 (specular stays 50,
    //   reconstruction stays AREA_3X3). An approved diagnostic deviation: NRD 4.17.3 documents both prepass radii as
    //   required with probabilistic lobe selection. Engine's rough-surface diffuse has no probabilistic zeros, but its
    //   indirect diffuse on delta-specular surfaces with a diffuse layer does. "30", unset or anything else: production.
    {
        nrd::RelaxSettings relaxSettings = PathTraceRelaxSettings();
        std::string selectors;

        char relaxAntilag[2]{};

        const bool antilagRead =
            GetEnvironmentVariableA("ENGINE_NRD_RELAX_ANTILAG", relaxAntilag, sizeof(relaxAntilag)) == 1;

        if (antilagRead && relaxAntilag[0] == '1')
        {
            relaxSettings.antilagSettings = nrd::RelaxAntilagSettings{};
            selectors += " ENGINE_NRD_RELAX_ANTILAG=1 (SDK defaults)";
        }
        else if (antilagRead && relaxAntilag[0] == '2')
        {
            relaxSettings.antilagSettings.accelerationAmount = 0.55f;
            relaxSettings.antilagSettings.resetAmount = 0.5f;
            relaxSettings.antilagSettings.spatialSigmaScale = 2.5f;
            relaxSettings.antilagSettings.temporalSigmaScale = 0.3f;
            selectors += " ENGINE_NRD_RELAX_ANTILAG=2 (RTXPT)";
        }

        char relaxDiffuseHistory[3]{};

        if (GetEnvironmentVariableA("ENGINE_NRD_RELAX_DIFFUSE_HISTORY", relaxDiffuseHistory,
            sizeof(relaxDiffuseHistory)) == 2 && std::string(relaxDiffuseHistory) == "16")
        {
            relaxSettings.diffuseMaxAccumulatedFrameNum = 16;
            selectors += " ENGINE_NRD_RELAX_DIFFUSE_HISTORY";
        }

        char relaxDiffusePrepass[2]{};

        if (GetEnvironmentVariableA("ENGINE_NRD_RELAX_DIFFUSE_PREPASS", relaxDiffusePrepass,
            sizeof(relaxDiffusePrepass)) == 1 && relaxDiffusePrepass[0] == '0')
        {
            relaxSettings.diffusePrepassBlurRadius = 0.0f;
            selectors += " ENGINE_NRD_RELAX_DIFFUSE_PREPASS";
        }

        // M4.2C firefly investigation: ENGINE_NRD_RELAX_ANTI_FIREFLY exactly "1" enables RELAX's anti-firefly filter
        // (SDK default off for RELAX; REBLUR's, which the hybrid's specular uses, is on). Unset or anything else:
        // production.
        char relaxAntiFirefly[2]{};

        if (GetEnvironmentVariableA("ENGINE_NRD_RELAX_ANTI_FIREFLY", relaxAntiFirefly, sizeof(relaxAntiFirefly)) == 1 &&
            relaxAntiFirefly[0] == '1')
        {
            relaxSettings.enableAntiFirefly = true;
            selectors += " ENGINE_NRD_RELAX_ANTI_FIREFLY";
        }

        if (!selectors.empty())
        {
            m_nrdRelaxSettingsOverride = relaxSettings;
        }

        Log::Info("NRD RELAX: diffusePrepassBlurRadius " + std::to_string(relaxSettings.diffusePrepassBlurRadius) +
            ", specularPrepassBlurRadius " + std::to_string(relaxSettings.specularPrepassBlurRadius) +
            ", diffuseMaxAccumulatedFrameNum " +
            std::to_string(relaxSettings.diffuseMaxAccumulatedFrameNum) + ", specularMaxAccumulatedFrameNum " +
            std::to_string(relaxSettings.specularMaxAccumulatedFrameNum) + ", antilag accelerationAmount " +
            std::to_string(relaxSettings.antilagSettings.accelerationAmount) + ", resetAmount " +
            std::to_string(relaxSettings.antilagSettings.resetAmount) + ", spatialSigmaScale " +
            std::to_string(relaxSettings.antilagSettings.spatialSigmaScale) + ", temporalSigmaScale " +
            std::to_string(relaxSettings.antilagSettings.temporalSigmaScale) +
            (selectors.empty() ? " (production)" : " (" + selectors.substr(1) + ")"));
    }

    // NRD RELAX R.9A diagnostics: ENGINE_NRD_RELAX_HISTORY_CONFIDENCE exactly "1" or "2" enables NRD history confidence
    // for regular RELAX with a constant diffuse confidence of 1 or 0.1 (specular 1). Anything else, or unset, is
    // production (confidence disabled). The hybrid's instance never enables it.
    char relaxHistoryConfidence[2]{};

    if (GetEnvironmentVariableA("ENGINE_NRD_RELAX_HISTORY_CONFIDENCE", relaxHistoryConfidence,
        sizeof(relaxHistoryConfidence)) == 1 && (relaxHistoryConfidence[0] == '1' || relaxHistoryConfidence[0] == '2'))
    {
        m_nrdRelaxHistoryConfidence = static_cast<std::uint32_t>(relaxHistoryConfidence[0] - '0');
    }

    // NRD RELAX R.9B diagnostics: ENGINE_NRD_RELAX_CONFIDENCE_PROBES exactly "1" generates the paired-visibility history
    // confidence for signal views 4, 5 and 6. It is bound to NRD only under ENGINE_NRD_RELAX_GENERATED_CONFIDENCE.
    // Anything else, or unset, is off.
    char confidenceProbes[2]{};
    m_nrdConfidenceProbesEnabled = GetEnvironmentVariableA("ENGINE_NRD_RELAX_CONFIDENCE_PROBES", confidenceProbes,
        sizeof(confidenceProbes)) == 1 && confidenceProbes[0] == '1';

    // NRD RELAX R.9C diagnostics: ENGINE_NRD_RELAX_GENERATED_CONFIDENCE exactly "1" binds the probe confidence as regular
    // RELAX's diffuse history confidence (specular 1). It enables the probes, and replaces the R.9A constant confidence
    // rather than combining with it. Anything else, or unset, is off.
    char generatedConfidence[2]{};
    m_nrdRelaxGeneratedConfidence = GetEnvironmentVariableA("ENGINE_NRD_RELAX_GENERATED_CONFIDENCE",
        generatedConfidence, sizeof(generatedConfidence)) == 1 && generatedConfidence[0] == '1';

    if(m_nrdRelaxGeneratedConfidence)
    {
        if(m_nrdRelaxHistoryConfidence != 0)
        {
            Log::Warning("NRD RELAX history confidence: ENGINE_NRD_RELAX_HISTORY_CONFIDENCE=" +
                std::to_string(m_nrdRelaxHistoryConfidence) + " ignored; ENGINE_NRD_RELAX_GENERATED_CONFIDENCE=1 "
                "takes precedence (the sources are exclusive).");
            m_nrdRelaxHistoryConfidence = 0;
        }

        m_nrdConfidenceProbesEnabled = true;
        Log::Info("NRD RELAX history confidence: generated (ENGINE_NRD_RELAX_GENERATED_CONFIDENCE=1), diffuse from the "
            "confidence probes (1.0 on frames without them), specular 1.0; regular RELAX only");
    }
    else
    {
        Log::Info(m_nrdRelaxHistoryConfidence == 0 ? std::string("NRD RELAX history confidence: disabled (production)") :
            std::string("NRD RELAX history confidence: enabled, diffuse ") +
            (m_nrdRelaxHistoryConfidence == 1 ? "1.0" : "0.1 (R16F 0.0999756)") +
            ", specular 1.0 (ENGINE_NRD_RELAX_HISTORY_CONFIDENCE=" + std::to_string(m_nrdRelaxHistoryConfidence) + ")");
    }

    // R.9F: strict single-character selector; never enables generated confidence or probe allocation by itself.
    char confidenceStrength[2]{};
    const DWORD confidenceStrengthLength = GetEnvironmentVariableA("ENGINE_NRD_RELAX_CONFIDENCE_STRENGTH",
        confidenceStrength, sizeof(confidenceStrength));

    if(confidenceStrengthLength != 0)
    {
        if(confidenceStrengthLength != 1 || (confidenceStrength[0] != '1' && confidenceStrength[0] != '2' &&
            confidenceStrength[0] != '4' && confidenceStrength[0] != '6'))
        {
            Log::Warning("NRD RELAX confidence strength: unsupported ENGINE_NRD_RELAX_CONFIDENCE_STRENGTH; "
                "expected exactly 1, 2, 4 or 6; override ignored.");
        }
        else if(confidenceStrength[0] != '1' && !m_nrdRelaxGeneratedConfidence)
        {
            Log::Warning("NRD RELAX confidence strength: override ignored; "
                "ENGINE_NRD_RELAX_GENERATED_CONFIDENCE=1 is required.");
        }
        else
        {
            m_nrdRelaxConfidenceStrength = static_cast<std::uint32_t>(confidenceStrength[0] - '0');
        }
    }

    Log::Info("NRD RELAX confidence strength: " + std::to_string(m_nrdRelaxConfidenceStrength) +
        (m_nrdRelaxConfidenceStrength == 1 ? " (original R.9C mapping)" :
        " (filtered confidence exponent; View 5 displays strengthened confidence, NRD samples it bilinearly)"));

    Log::Info(m_nrdConfidenceProbesEnabled ?
        std::string("NRD RELAX confidence probes: enabled, one probe per 2x2 "
            "pixels, records 32 B, signal RG32F, confidence R16F, " +
            std::to_string(NrdHistoryConfidencePass::RaysPerProbe) + " shadow rays per probe, " +
            std::to_string(NrdHistoryConfidencePass::FilterPasses) + " filter passes; " +
            (m_nrdRelaxGeneratedConfidence ? "bound to NRD as IN_DIFF_CONFIDENCE" : "not bound to NRD")) :
        std::string("NRD RELAX confidence probes: disabled"));

    // NRD RELAX R.4 diagnostics: ENGINE_NRD_RELAX_SIGNAL_VIEW exactly "1" (RTXDI direct diffuse), "2" (RELAX's diffuse
    // input) or "3" (RELAX's denoised diffuse) presents that signal in place of RELAX's production resolve. R.9B: "4" (raw
    // probe visibility change), "5" (probe confidence) and (R.9B.2) "6" (probe state), shown only while the probes run.
    // Anything else, or unset, is production.
    char relaxSignalView[2]{};

    if (GetEnvironmentVariableA("ENGINE_NRD_RELAX_SIGNAL_VIEW", relaxSignalView, sizeof(relaxSignalView)) == 1 &&
        relaxSignalView[0] >= '1' && relaxSignalView[0] <= '6')
    {
        m_nrdRelaxSignalView = static_cast<std::uint32_t>(relaxSignalView[0] - '0');
        constexpr const char* signalNames[] = {"", "A, RTXDI direct diffuse", "B, RELAX diffuse input",
            "C, RELAX denoised diffuse", "4, raw probe visibility change (previous-frame space)",
            "5, probe history confidence (previous-frame space)",
            "6, probe state before filtering (previous-frame space)"};
        Log::Info(std::string("NRD RELAX signal view: ") + signalNames[m_nrdRelaxSignalView] +
            " (ENGINE_NRD_RELAX_SIGNAL_VIEW)");
    }

    m_applicationWidth = width;
    m_applicationHeight = height;

    bool initialPresetSupported = true;
    const SceneResolution initialResolution = ResolveSceneResolution(width, height, m_renderScale,
        initialPresetSupported);
    m_sceneWidth = initialResolution.renderWidth;
    m_sceneHeight = initialResolution.renderHeight;
    m_outputWidth = initialResolution.outputWidth;
    m_outputHeight = initialResolution.outputHeight;

    beginStartupPhase("Device (D3D12 device, debug layer, DRED, queue, command context)");
    if (!InitializeDevice())
    {
        return false;
    }

    // UPSCALING.3A: DLSS is a capability; any failure is reported, never fatal. PS.5E, M0c.5 Stage 5.1: NGX is initialized
    // in SetRenderScale by the first configuration that requests DLSS, in every runtime, so starts without DLSS skip its cost.

    // M0c.5 Stage 5.5: a command-line project's configuration is known now; when it requests DLSS, NGX initializes on its own
    // thread while the rest of startup runs (packaged games keep PS.5E's first-request initialization).
    if(!m_packagedRuntime && initialConfiguration)
    {
        BeginDlssBackend(initialConfiguration->dlssRequested ||
            IsDlssRenderScale(static_cast<RenderScale>(initialConfiguration->renderScaleIndex)));
    }

    beginStartupPhase("GPU timestamp profiler");
    if (!m_gpuTimestampProfiler.Initialize(m_graphicsDevice.GetDevice(), m_commandContext.GetCommandQueue()))
    {
        Log::Error("Failed to init GPU timestamp profiler.");

        return false;
    }

    ID3D12Device* device = m_graphicsDevice.GetDevice();

    m_assetRoot = assetRoot;

    const std::filesystem::path shaderRoot = m_assetRoot / "Shaders";

    if (!m_packagedRuntime && !DiscoverEnvironments())
    {
        return false;
    }

    beginStartupPhase("Shader library and DXR workers");
    if (!(m_packagedRuntime ? m_shaderLibrary.InitializePackaged(packagedShaders) : m_shaderLibrary.Initialize(shaderRoot)))
    {
        Log::Error("Failed to initialize shader library.");
        return false;
    }

    SelectPathTraceLibraries();

    // The Editor compiles DXR libraries on the compile worker; packaged games admit their cooked libraries directly
    // (PathTraceReferencePass::PrepareLibrary). Either way, once a configuration's libraries are ready its DXR
    // pipelines are created on the pipeline worker (PS.5B.1: packaged games too), and lighting modes activate only
    // when everything is prepared. Without the workers, lighting modes keep their synchronous first-use creation.
    m_lightingModeTransition.Reset();
    m_preparedDxrLibraries.clear();
    m_denoiserPreparation.clear();
    m_sharcPreparation.clear();
    m_shaderCompileWorkerRunning = false;
    m_asynchronousDxrPreparation = false;

    // Packaged games keep the worker object for PrepareLibrary's signature but never start its thread.
    m_shaderCompileWorker = std::make_unique<ShaderLibraryCompileWorker>();

    if(!m_packagedRuntime)
    {
        // M0c.5 Stage 5.4: DXR libraries compile on several threads, each with its own DXC (a cold cache compiles 16
        // libraries of 4.5–8 s each). Startup work (4.8): one per four hardware threads, from 1 to 8, at below-normal
        // priority (ShaderLibraryCompileWorker), and at most one per 768 MiB of free physical memory (a large DXC compile
        // holds several hundred MiB); ENGINE_SHADER_COMPILE_WORKERS (1–8) overrides it for measurement.
        const unsigned int hardwareThreads = (std::max)(std::thread::hardware_concurrency(), 1u);
        unsigned int compileThreads = std::clamp(hardwareThreads / 4u, 1u, 8u);
        MEMORYSTATUSEX memory{};
        memory.dwLength = sizeof(memory);

        if(GlobalMemoryStatusEx(&memory))
        {
            const std::uint64_t byMemory = memory.ullAvailPhys / (768ull * 1024ull * 1024ull);
            compileThreads = static_cast<unsigned int>(std::clamp<std::uint64_t>(byMemory, 1u, compileThreads));
        }
        char workerOverride[3]{};
        const DWORD overrideLength = GetEnvironmentVariableA("ENGINE_SHADER_COMPILE_WORKERS", workerOverride,
            sizeof(workerOverride));

        if(overrideLength >= 1 && overrideLength < sizeof(workerOverride))
        {
            const int requested = std::atoi(workerOverride);

            if(requested >= 1 && requested <= 8)
            {
                compileThreads = static_cast<unsigned int>(requested);
            }
        }

        m_shaderCompileWorkerRunning = m_shaderCompileWorker->Start(compileThreads);
        Log::Info("DXR shader compile worker: " + std::to_string(compileThreads) + " thread(s) for " +
            std::to_string(hardwareThreads) + " hardware threads.");

        if(!m_shaderCompileWorkerRunning)
        {
            Log::Warning("DXR shader compile worker unavailable; lighting modes compile synchronously.");
        }
    }

    // ER.1 Phase 4: DXR state objects and shader tables are created on their own worker once the libraries are ready.
    const bool librariesPreparable = m_packagedRuntime || m_shaderCompileWorkerRunning;
    m_pipelineWorker = std::make_unique<RayTracingPipelineWorker>();
    // Startup work (4.5): several threads (RayTracingPipelineWorker::DefaultThreadCount), CreateStateObject being
    // free-threaded; each pipeline still has one job.
    const unsigned int pipelineThreads = RayTracingPipelineWorker::DefaultThreadCount();
    m_pipelineWorkerRunning = librariesPreparable && m_pipelineWorker->Start(pipelineThreads);

    if(m_pipelineWorkerRunning)
    {
        Log::Info("DXR pipeline worker: " + std::to_string(pipelineThreads) + " thread(s).");
    }
    m_asynchronousDxrPreparation = m_shaderCompileWorkerRunning || m_pipelineWorkerRunning;

    if(librariesPreparable && !m_pipelineWorkerRunning)
    {
        Log::Warning("DXR pipeline worker unavailable; DXR pipelines are created on the render thread.");
    }

    m_configurationPreparation.Reset();
    m_preparedSteps = 0;
    m_preparedStepsGeneration = 0;

    beginStartupPhase("Uploader, upload ring, descriptor heaps");
    if (!m_resourceUploader.Initialize(device))
    {
        Log::Error("Failed to init resource uploader.");
        return false;
    }

    if (!m_uploadBuffer.Initialize(device, 1024 * 1024, 2))
    {
        Log::Error("Failed to init upload buffer.");
        return false;
    }

    if (!m_resourceDescriptorHeap.Initialize(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, ResourceDescriptorCapacity, true))
    {
        Log::Error("Failed to init resource descriptor heap.");

        return false;
    }

    if (!m_rtvDescriptorHeap.Initialize(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 256, false))
    {
        Log::Error("Failed to init rtv descriptor heap.");

        return false;
    }

    if (!m_dsvDescriptorHeap.Initialize(device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 16, false))
    {
        Log::Error("Failed to init dsv descriptor heap.");

        return false;
    }

    // Many-light M3: the one-record scene light buffer exists from the start, so a frame whose table cannot be published
    // always has a valid empty binding to fall back to (released in Shutdown, after the GPU drain).
    if(!m_sceneLightBuffer.Initialize(device, m_resourceDescriptorHeap))
    {
        Log::Error("Failed to init the scene light buffer.");
        return false;
    }

    // Emissive mesh lights (MeshLights.h): on by default; ENGINE_MESH_LIGHTS=0 leaves emissive surfaces to BSDF hits alone.
    if(const char* meshLights = std::getenv("ENGINE_MESH_LIGHTS"); meshLights && std::strcmp(meshLights, "0") == 0)
    {
        m_meshLightsEnabled = false;
        Log::Info("Emissive mesh lights off (ENGINE_MESH_LIGHTS=0).");
    }
    else if(meshLights && std::strcmp(meshLights, "reference") == 0)
    {
        // Test only: the Reference path tracer samples them too (its unbiased loop checks the MIS against Reference without).
        m_meshLightsInReference = true;
        Log::Info("Emissive mesh lights also in Reference (ENGINE_MESH_LIGHTS=reference).");
    }

    {
        const auto tuning = [](const char* name)
        {
            const char* value = std::getenv(name);
            return value && *value ? std::strtof(value, nullptr) : 0.0f;
        };
        m_meshLightBuffer.SetTuning(tuning("ENGINE_MESH_LIGHT_RANGE"), tuning("ENGINE_MESH_LIGHT_AREA"));
    }

    // M4.1: the shared light-sampling structures are built only on request until a consumer exists (M4.2).
    if(const char* lightSampling = std::getenv("ENGINE_LIGHT_SAMPLING"); lightSampling && std::strcmp(lightSampling, "1") == 0)
    {
        m_lightSamplingEnabled = true;
        m_lightSamplingAlways = true;
        Log::Info("Shared light sampling enabled (ENGINE_LIGHT_SAMPLING=1).");
    }

    // World-level noise fix: ENGINE_LIGHT_SAMPLING_CAMERA_WEIGHT=0 restores the pure power global distribution.
    if(const char* cameraWeight = std::getenv("ENGINE_LIGHT_SAMPLING_CAMERA_WEIGHT"); cameraWeight && std::strcmp(cameraWeight, "0") == 0)
    {
        m_lightSamplingSettings.cameraWeighting = false;
        Log::Info("Light sampling camera weighting off (ENGINE_LIGHT_SAMPLING_CAMERA_WEIGHT=0).");
    }

    // Tuning (LightSamplingSettings): ENGINE_LIGHT_SAMPLING_CAMERA_REACH (metres), ENGINE_LIGHT_SAMPLING_CAMERA_FAR (factor).
    if(const char* reach = std::getenv("ENGINE_LIGHT_SAMPLING_CAMERA_REACH"); reach && *reach)
    {
        m_lightSamplingSettings.cameraReachRadius = std::strtof(reach, nullptr);
    }

    if(const char* farFactor = std::getenv("ENGINE_LIGHT_SAMPLING_CAMERA_FAR"); farFactor && *farFactor)
    {
        m_lightSamplingSettings.cameraFarFactor = std::strtod(farFactor, nullptr);
    }

    if(const char* frustum = std::getenv("ENGINE_LIGHT_SAMPLING_CAMERA_FRUSTUM"); frustum && std::strcmp(frustum, "0") == 0)
    {
        m_lightSamplingSettings.cameraFrustum = false;
    }

    // S-17: ENGINE_FOG_PRE_UPSCALE=0 composites the aerial perspective, clouds and lit haze / mist after DLSS again.
    if(const char* fogBeforeUpscale = std::getenv("ENGINE_FOG_PRE_UPSCALE"); fogBeforeUpscale && std::strcmp(fogBeforeUpscale, "0") == 0)
    {
        m_fogBeforeUpscale = false;
        Log::Info("Fog after upscaling (ENGINE_FOG_PRE_UPSCALE=0).");
    }

    if(const char* redraw = std::getenv("ENGINE_EDITOR_OVERLAY_REDRAW"); redraw && std::strcmp(redraw, "1") == 0)
    {
        m_editorOverlayRedraw = true;
        Log::Info("Editor overlay depth rasterized again (ENGINE_EDITOR_OVERLAY_REDRAW=1).");
    }

    // M4.3: ReGIR presampling reads the shared light sampling. M4.3.5: on by default (ENGINE_REGIR=0 disables ReGIR); the
    // structures are built only on frames that use ReGIR (path-traced ReSTIR DI above the local-light threshold).
    if(PathTraceReferencePass::ReGIRLibrariesRequested())
    {
        m_lightSamplingEnabled = true;
        Log::Info("ReGIR enabled above " + std::to_string(m_regirSettings.localLightThreshold) +
            " local lights (ENGINE_REGIR=0 disables it).");
    }
    else
    {
        Log::Info("ReGIR disabled (ENGINE_REGIR=0).");
    }

    // M5.1 ReSTIR PT Enhanced (configuration B) diagnostics (unpackaged runs; never selected by a project): the M5.1 gates'
    // estimator variants. ENGINE_RESTIR_PT_RIS=0 (one light-tile candidate), _RESERVOIR=0 (every candidate accumulated),
    // _NORMALIZATION=onem (the Q-2 counter-hypothesis), _ISOLATE=direct|indirect, _CANDIDATES=<primary RIS candidates>,
    // _ROULETTE=production|never|<paper vertex>, _DEBUG_VIEW=<n>, _COUNTERS=1.
    // Cooked-game port: many production defaults are set here rather than in ReSTIRPTSettings (spatial reuse, for one), so
    // a packaged game runs the same block with every switch read as unset. It then renders the Editor's defaults and only
    // the production kernels Build Game cooks (ReSTIRPTPass's PipelineSource::production).
    {
        const bool developmentSwitches = !m_packagedRuntime;
        const auto environment = [developmentSwitches](const char* name)
        {
            const char* value = developmentSwitches ? std::getenv(name) : nullptr;
            return std::string(value ? value : "");
        };
        const std::string ris = environment("ENGINE_RESTIR_PT_RIS");
        const std::string isolate = environment("ENGINE_RESTIR_PT_ISOLATE");
        const std::string candidates = environment("ENGINE_RESTIR_PT_CANDIDATES");
        const std::string roulette = environment("ENGINE_RESTIR_PT_ROULETTE");
        const std::string debugView = environment("ENGINE_RESTIR_PT_DEBUG_VIEW");
        m_restirPtSettings.ris = ris != "0";
        m_restirPtSettings.directOnly = isolate == "direct";
        m_restirPtSettings.indirectOnly = isolate == "indirect";
        m_restirPtSettings.counters = environment("ENGINE_RESTIR_PT_COUNTERS") == "1";
        // M5.1 T-1.8 test only: ENGINE_RESTIR_PT_INJECT=candidate|result injects NaN at a sparse pixel lattice.
        const std::string inject = environment("ENGINE_RESTIR_PT_INJECT");
        m_restirPtSettings.inject = inject == "candidate" ? ReSTIRPTSettings::Inject::CandidateNaN :
            inject == "result" ? ReSTIRPTSettings::Inject::ResultNaN : ReSTIRPTSettings::Inject::None;
        // M5.4 C4: the published criteria by default (validated); ENGINE_RESTIR_PT_CRITERIA=original for the old ones; ENGINE_RESTIR_PT_NEE_INVERSE=proxy (test only, A').
        m_restirPtSettings.footprintCriteria = environment("ENGINE_RESTIR_PT_CRITERIA") != "original";
        m_restirPtSettings.neeInverseProxy = environment("ENGINE_RESTIR_PT_NEE_INVERSE") == "proxy";
        // P-03 glass reflection smear (default on, 2026-12-06): ENGINE_PT_GLASS_REFLECTION=off turns off the reflection floor;
        // the Editor checkbox starts from it.
        m_restirPtSettings.glassReflectionFloor = environment("ENGINE_PT_GLASS_REFLECTION") != "off";
        m_restirPtUiGlassReflectionFloor = m_restirPtSettings.glassReflectionFloor;
        m_debugUI.SetRestirPtGlassReflectionFloor(m_restirPtUiGlassReflectionFloor);
        // ReSTIR GI boiling filter by distance (2026-12-06, on by default): ENGINE_GI_BOILING_BY_DISTANCE=0 starts the
        // Rendering Settings checkbox off (the fixed RTXDI_HYBRID_GI_BOILING everywhere, as before).
        {
            DebugUI::GiBoilingDistanceSettings boiling;
            boiling.enabled = environment("ENGINE_GI_BOILING_BY_DISTANCE") != "0";
            m_debugUI.SetGiBoilingDistance(boiling);
        }
        // Residual boiling P1 (on by default, user decision 2026-11-24): ENGINE_RESTIR_PT_MIRROR_X1=0 turns off x1's light
        // sampler at camera mirror chains' first non-delta vertex (ReSTIRPTSettings::mirrorChainX1Sampling).
        // Table-light NEE optimization (2026-12-02, Josh's visual check): off by default in the hybrid (=1 turns it on).
        const std::string mirrorX1 = environment("ENGINE_RESTIR_PT_MIRROR_X1");
        m_restirPtSettings.mirrorChainX1Sampling = !mirrorX1.empty() && mirrorX1 != "0";
        m_restirPtUiMirrorX1 = m_restirPtSettings.mirrorChainX1Sampling;
        m_debugUI.SetRestirPtMirrorX1(m_restirPtUiMirrorX1);
        // Window noise (2026-12-08): ENGINE_PT_GLASS_MESH_LIGHTS=0, ENGINE_PT_PATH_REGULARIZATION=<roughness floor> (0 off) and
        // ENGINE_PT_INDIRECT_LIMIT=<luminance> (0 off); the Editor controls start from them.
        {
            DebugUI::PathStabilitySettings stability;
            stability.chainMeshLights = environment("ENGINE_PT_GLASS_MESH_LIGHTS") != "0";
            stability.roughnessFloor = m_restirPtSettings.roughnessFloor;
            stability.indirectLimit = m_restirPtSettings.indirectLimit;

            if(const std::string floor = environment("ENGINE_PT_PATH_REGULARIZATION"); !floor.empty())
            {
                stability.roughnessFloor = std::clamp(std::strtof(floor.c_str(), nullptr), 0.0f, 1.0f);
            }

            if(const std::string limit = environment("ENGINE_PT_INDIRECT_LIMIT"); !limit.empty())
            {
                stability.indirectLimit = (std::max)(std::strtof(limit.c_str(), nullptr), 0.0f);
            }

            m_debugUI.SetPathStability(stability);
        }
        // M5.6 O0 (default on): ENGINE_RESTIR_PT_REGIR=0 keeps the global light tiles; the Editor checkbox starts from it.
        m_restirPtSettings.regir = environment("ENGINE_RESTIR_PT_REGIR") != "0";
        m_restirPtUiRegir = m_restirPtSettings.regir;
        m_debugUI.SetRestirPtRegir(m_restirPtUiRegir);

        // M5.6 O0.1: ReSTIR PT's own ReGIR window (16 or 32 cells per axis) and spatial pairs on ReGIR frames (0: same).
        if(const std::string window = environment("ENGINE_RESTIR_PT_REGIR_WINDOW"); !window.empty())
        {
            m_restirPtSettings.regirWindow = std::clamp(static_cast<std::uint32_t>(std::stoul(window)), 4u,
                ReGIRMaximumWindowCells);
        }

        // M5.6 flashing fix: ReSTIR PT's ReGIR slots per cell (default 512; 64 is the pre-fix value); the Editor slider
        // starts from it.
        if(const std::string slots = environment("ENGINE_RESTIR_PT_REGIR_SLOTS"); !slots.empty())
        {
            m_restirPtSettings.regirSlots = std::clamp(static_cast<std::uint32_t>(std::stoul(slots)), 1u, 4096u);
        }

        m_restirPtUiRegirSlots = m_restirPtSettings.regirSlots;
        m_debugUI.SetRestirPtRegirSlots(m_restirPtUiRegirSlots);

        // M5.6 O0.2: spot-cone bound and direct fetch (default on; "0" turns either off).
        m_restirPtSettings.regirCone = environment("ENGINE_RESTIR_PT_REGIR_CONE") != "0";
        m_restirPtSettings.regirDirectFetch = environment("ENGINE_RESTIR_PT_REGIR_DIRECT") != "0";
        m_restirPtUiRegirCone = m_restirPtSettings.regirCone;
        m_restirPtUiRegirDirect = m_restirPtSettings.regirDirectFetch;
        m_debugUI.SetRestirPtRegirCone(m_restirPtUiRegirCone);
        m_debugUI.SetRestirPtRegirDirect(m_restirPtUiRegirDirect);
        // Point-light noise fix #1: exact slot proposal (default on; ENGINE_RESTIR_PT_REGIR_PROPOSAL=ris restores RIS).
        m_restirPtSettings.regirExactProposal = environment("ENGINE_RESTIR_PT_REGIR_PROPOSAL") != "ris";
        m_restirPtUiRegirExact = m_restirPtSettings.regirExactProposal;
        m_debugUI.SetRestirPtRegirExact(m_restirPtUiRegirExact);
        // Point-light noise fix #2: representative spot target (default on; ENGINE_RESTIR_PT_REGIR_SPOT_TARGET=bound off).
        m_restirPtSettings.regirSpotTarget = environment("ENGINE_RESTIR_PT_REGIR_SPOT_TARGET") != "bound";
        m_restirPtUiRegirSpotTarget = m_restirPtSettings.regirSpotTarget;
        m_debugUI.SetRestirPtRegirSpotTarget(m_restirPtUiRegirSpotTarget);
        // ReGIR architecture investigation (experimental): the list prototype's switch (on when compiled in).
        const bool listAvailable = environment("ENGINE_RESTIR_PT_LIST_PROTOTYPE") != "0";

        if(environment("ENGINE_RESTIR_PT_LIST_START") == "off")
        {
            m_restirPtSettings.regirListPrototype = false;
        }

        m_restirPtUiRegirList = m_restirPtSettings.regirListPrototype;
        m_debugUI.SetRestirPtRegirList(m_restirPtUiRegirList, listAvailable);
        // The SHARC radiance cache's switch: offered once ReSTIR PT has found NVIDIA SHARC usable (EnsureReSTIRPT).
        m_restirPtUiSharc = m_restirPtSettings.sharc;
        m_debugUI.SetRestirPtSharc(m_restirPtUiSharc, false);
        m_restirPtUiRegirWindow = m_restirPtSettings.regirWindow;
        m_debugUI.SetRestirPtRegirWindow(m_restirPtUiRegirWindow);

        if(!candidates.empty())
        {
            m_restirPtSettings.primaryCandidates = std::clamp(static_cast<std::uint32_t>(std::stoul(candidates)), 1u, 256u);
        }
        else
        {
            // Table-light NEE optimization (2026-12-02, Josh's visual check): the hybrid samples no table light at x1, so
            // this count only sets x2's candidates (count / vertex^2): 4 instead of 8.
            m_restirPtSettings.primaryCandidates = 16u;
        }

        if(roulette == "never")
        {
            m_restirPtSettings.rouletteFromVertex = ReSTIRPTSettings::NeverRoulette;
        }
        else if(!roulette.empty() && roulette != "production")
        {
            m_restirPtSettings.rouletteFromVertex = std::clamp(static_cast<std::uint32_t>(std::stoul(roulette)), 1u, 64u);
        }

        if(!debugView.empty())
        {
            m_restirPtSettings.debugView = static_cast<std::uint32_t>(std::stoul(debugView));
        }
    }

    // M4.2A experimental sampled indirect NEE: the M42A libraries need the shared light sampling. Environment overrides:
    // ENGINE_SAMPLED_NEE_ESTIMATOR=exhaustive, ENGINE_SAMPLED_NEE_K=<2..8>, ENGINE_SAMPLED_NEE_THRESHOLD=<lights>,
    // ENGINE_SAMPLED_NEE_CLAMP=nee-off|off (test only).
    m_sampledNeeReport.librariesRequested = PathTraceReferencePass::SampledIndirectNeeLibrariesRequested();

    if(m_sampledNeeReport.librariesRequested)
    {
        m_lightSamplingEnabled = true;
        m_lightSamplingAlways = true;
        const auto environment = [](const char* name)
        {
            const char* value = std::getenv(name);
            return std::string(value ? value : "");
        };
        const std::string estimator = environment("ENGINE_SAMPLED_NEE_ESTIMATOR");
        const std::string candidates = environment("ENGINE_SAMPLED_NEE_K");
        const std::string threshold = environment("ENGINE_SAMPLED_NEE_THRESHOLD");
        const std::string clamp = environment("ENGINE_SAMPLED_NEE_CLAMP");
        m_sampledNeeSettings.sampled = estimator != "exhaustive";

        if(!candidates.empty())
        {
            m_sampledNeeSettings.candidates = std::clamp(static_cast<std::uint32_t>(std::stoul(candidates)), 2u, 8u);
        }

        if(!threshold.empty())
        {
            m_sampledNeeSettings.threshold = static_cast<std::uint32_t>(std::stoul(threshold));
        }

        m_sampledNeeSettings.noNeeClamp = clamp == "nee-off";
        m_sampledNeeSettings.noClamp = clamp == "off";
        const std::string clampPolicy = environment("ENGINE_SAMPLED_NEE_CLAMP_POLICY");
        const std::string temper = environment("ENGINE_SAMPLED_NEE_TEMPER");

        if(!clampPolicy.empty())
        {
            m_sampledNeeSettings.clampPolicy = clampPolicy == "joint" ? 0u : (clampPolicy == "separate" ? 2u : 1u);
        }

        m_sampledNeeSettings.targetTemper = temper == "0.75" ? 1u : (temper == "0.5" ? 2u : 0u);
        // M4.2C: SHARC training's estimator and clamp policy.
        const std::string training = environment("ENGINE_SAMPLED_NEE_TRAINING");
        const std::string trainingClampPolicy = environment("ENGINE_SAMPLED_NEE_TRAINING_CLAMP_POLICY");
        m_sampledNeeSettings.trainingSampled = training != "exhaustive";

        if(!trainingClampPolicy.empty())
        {
            m_sampledNeeSettings.trainingClampPolicy = trainingClampPolicy == "joint" ? 0u :
                (trainingClampPolicy == "separate" ? 2u : 1u);
        }

        // ReSTIR DI estimator update: ENGINE_SAMPLED_NEE_PROPOSAL=m42|union|walk (default walk), ENGINE_SAMPLED_NEE_VERTEX_K=0
        // keeps K at every vertex.
        const std::string proposal = environment("ENGINE_SAMPLED_NEE_PROPOSAL");
        m_sampledNeeSettings.proposal = proposal == "m42" ? 0u : (proposal == "union" ? 1u : (proposal == "walkall" ? 3u : 2u));
        m_sampledNeeSettings.vertexCandidates = environment("ENGINE_SAMPLED_NEE_VERTEX_K") != "0";
        Log::Info("M4.2C experimental sampled NEE permutations (ENGINE_SAMPLED_NEE=1): estimator " +
            std::string(m_sampledNeeSettings.sampled ? "sampled" : "exhaustive") + ", K " +
            std::to_string(m_sampledNeeSettings.candidates) + ", above " + std::to_string(m_sampledNeeSettings.threshold) +
            " lights, clamp " + (m_sampledNeeSettings.noClamp ? "off (test)" : m_sampledNeeSettings.noNeeClamp ?
            "off for NEE (test)" : "on") + ", sampled-NEE clamp policy " + std::to_string(m_sampledNeeSettings.clampPolicy) +
            ", target temper " + std::to_string(m_sampledNeeSettings.targetTemper) + ", SHARC training " +
            (m_sampledNeeSettings.trainingSampled ? "sampled" : "exhaustive") + " (clamp policy " +
            std::to_string(m_sampledNeeSettings.trainingClampPolicy) + ").");
    }

    // M0c.5 Stage 5.1: the Project Browser needs only the core above, ImGui and the swap chain; its project's selection
    // initializes the scene renderer (EnsureSceneRenderer). Every other start initializes it here, before the UI.
    startupPhase.reset();

    if(deferSceneRenderer)
    {
        Log::Info("Scene renderer deferred until a project is selected.");
    }
    else if(!InitializeSceneRenderer(initialEnvironment, std::move(environmentIdentity), packagedMaterialTables))
    {
        return false;
    }

    beginStartupPhase("DebugUI (ImGui, Editor icons)");
    if (!m_packagedRuntime && !m_debugUI.Initialize(static_cast<HWND>(windowHandle), device, m_commandContext.GetCommandQueue(),
                              m_resourceDescriptorHeap))
    {
        Log::Error("Failed to init debug UI.");
        return false;
    }

    m_debugUIInitialized = !m_packagedRuntime;

    if(m_debugUIInitialized)
    {
        const DlssStatus& dlss = m_dlssBackend.GetStatus();
        m_debugUI.SetDlssReadout(DlssAvailabilityName(dlss.availability), dlss.detail);
    }

    beginStartupPhase("Swap chain");
    if (!InitializeSwapChain(windowHandle))
    {
        return false;
    }

    beginStartupPhase("Editor preview resources and initial configuration");
    if(!m_packagedRuntime && !deferEditorResources && !InitializeEditorResources())
    {
        return false;
    }

    m_resizeFailed = false;

    // M0c.4 Stage 4.4: a configuration already known at startup (packaged preflight, a command-line project) starts
    // preparing now, before the project and scene initialize; its unused Legacy textures are released at once.
    if(initialConfiguration)
    {
        if(deferSceneRenderer)
        {
            Log::Error("An initial rendering configuration requires the scene renderer at startup.");
            return false;
        }

        BeginConfigurationPreparation(*initialConfiguration);
    }

    return true;
}

bool Renderer::EnsureSceneRenderer()
{
    if(m_sceneRendererState == SceneRendererState::Initialized)
    {
        return true;
    }

    // Not retried: a failed attempt may have created part of the group, which only Shutdown releases.
    if(m_sceneRendererState == SceneRendererState::Failed || m_packagedRuntime || !m_commandContextInitialized ||
        m_commandRecordingGeneration != 0)
    {
        Log::Error("The scene renderer cannot be initialized in this renderer state.");
        return false;
    }

    // The Project Browser's frames may still be in flight; the scene group starts, as at startup, on an idle GPU.
    if(!m_commandContext.WaitForGPU())
    {
        m_sceneRendererState = SceneRendererState::Failed;
        Log::Error("Failed to confirm GPU completion before scene renderer initialization.");
        return false;
    }

    return InitializeSceneRenderer(nullptr, {}, {});
}

bool Renderer::InitializeSceneRenderer(const HDRImageData* initialEnvironment, std::string environmentIdentity,
    std::span<const std::byte> packagedMaterialTables)
{
    // A Project Browser start knows the project's setting only now.
    m_graphicsDevice.EnableRayClusters();

    const MemoryCategoryScope memoryScope(MemoryCategory::CoreRenderer);
    const TransitionTiming::Scope sceneRendererTiming("Renderer::InitializeSceneRenderer", 0.0, TransitionTiming::Startup);

    // Same phase helper as Initialize; one flag test when disabled.
    std::optional<TransitionTiming::Scope> startupPhase;
    const auto beginStartupPhase = [&startupPhase](std::string_view phase)
    {
        if(!TransitionTiming::StartupEnabled())
        {
            return;
        }

        startupPhase.reset();
        startupPhase.emplace(std::string("Renderer::InitializeSceneRenderer: ") + std::string(phase), 0.0,
            TransitionTiming::Startup);
    };

    // Failed until every step below succeeds; a failure leaves the partial group to Shutdown.
    m_sceneRendererState = SceneRendererState::Failed;
    ID3D12Device* device = m_graphicsDevice.GetDevice();

    beginStartupPhase("Core passes (displacement, deferred lighting, tone map)");
    if (!m_displacementVerticesPass.Initialize(m_graphicsDevice, m_shaderLibrary))
    {

        Log::Error("Failed to initialize displacement vertices pass.");
        return false;
    }

    if (!m_displacementIndicesPass.Initialize(m_graphicsDevice, m_shaderLibrary))
    {
        Log::Error("Failed to initialize displacement indices pass.");
        return false;
    }

    if (!m_deferredLightingPass.Initialize(device, m_shaderLibrary))
    {
        Log::Error("Failed to initialize deferred lighting pass.");

        return false;
    }

    if (!m_toneMapPass.Initialize(device, m_shaderLibrary))
    {
        Log::Error("Failed to initialize tone map pass.");

        return false;
    }

    // Not fatal: without it parallax materials draw with their own pipeline and keep the triangle's depth.
    if(!InitializeParallaxGeometryPipeline())
    {
        Log::Warning("Parallax depth offset is unavailable; parallax materials keep a flat depth.");
    }

    beginStartupPhase("Editor overlay passes (collider, grid, voxel)");
    if(!m_packagedRuntime && !m_editorColliderPass.Initialize(device, m_shaderLibrary))
    {
        Log::Error("Failed to initialize editor collider line pass.");
        return false;
    }

    if(!m_packagedRuntime && !m_editorGridPass.Initialize(device, m_shaderLibrary))
    {
        Log::Error("Failed to initialize editor viewport grid pass.");
        return false;
    }

    if(!m_packagedRuntime && !m_editorVoxelPass.Initialize(device, m_shaderLibrary))
    {
        Log::Error("Failed to initialize editor voxel overlay pass.");
        return false;
    }

    // VX.5: allocates nothing until residency is configured.
    beginStartupPhase("Voxel residency");
    m_voxelResidency.Initialize(device, m_resourceDescriptorHeap, {});

    // PSR replacement and denoiser variants are queued on first supported request.

    // M0c.5 Stage 5.3: a project workflow start prepares the AIR field, AIR views and mist pass (haze included) on the first
    // frame that requests any of them (PrepareVolumetrics). Developer and verification starts create them here, as before. R1.2b:
    // a packaged runtime initializes the haze core only (PackagedShaderFeature::Volumetrics); R1.5b adds its AIR through
    // InitializePackagedAir.
    m_volumetricState = VolumetricState::NotRequested;

    if(m_packagedRuntime)
    {
        beginStartupPhase("Mist pass (haze core)");

        if(!m_editorMistPass.Initialize(device, m_resourceDescriptorHeap, m_shaderLibrary, m_resourceUploader, {}))
        {
            Log::Error("Failed to initialize the editor mist pass.");
            return false;
        }
    }
    else if(!m_projectWorkflowStart)
    {
        beginStartupPhase("AIR field, AIR views and mist pass");

        if(!InitializeVolumetrics())
        {
            return false;
        }

        m_volumetricState = VolumetricState::Ready;
    }

    beginStartupPhase("LUT resources and passes");
    if (!m_brdfIntegrationLUT.Initialize(device, 512, 512, 1, 1, DXGI_FORMAT_R16G16_FLOAT,
                                         D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET))
    {
        Log::Error("Failed to init BRDF integration LUT.");
        return false;
    }

    if (!m_brdfIntegrationLUT.CreateSRV(device, m_resourceDescriptorHeap))
    {
        Log::Error("Failed to create BRDF integration LUT SRV.");
        return false;
    }

    if (!m_brdfIntegrationPass.Initialize(device, m_shaderLibrary, m_rtvDescriptorHeap, m_brdfIntegrationLUT))
    {
        Log::Error("Failed to init BRDF integration pass.");

        return false;
    }

    if (!m_ggxAverageAlbedoLUT.Initialize(device, 512, 1, 1, 1, DXGI_FORMAT_R16_FLOAT,
                                          D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET))
    {
        Log::Error("Failed to init GGX average albedo LUT.");

        return false;
    }

    if (!m_ggxAverageAlbedoLUT.CreateSRV(device, m_resourceDescriptorHeap))
    {
        Log::Error("Failed to create GGX average albedo LUT SRV.");

        return false;
    }

    if (!m_ggxAverageAlbedoPass.Initialize(device, m_shaderLibrary, m_rtvDescriptorHeap, m_ggxAverageAlbedoLUT))
    {
        Log::Error("Failed to init GGX average albedo pass.");

        return false;
    }

    // Optional for Legacy: unavailable tables only disable the path-traced reference mode.
    beginStartupPhase("Material tables");
    LoadMaterialTables(packagedMaterialTables);

    beginStartupPhase("Legacy Ray Tracing passes and textures");
    // M0c.5 Stage 5.3: a project workflow start creates the Legacy passes (pipelines, four DXR state objects and textures) with
    // its first Legacy frame, in EnsureLegacyLightingExtent; until then the set is not resident, as after a retirement. Packaged,
    // developer and verification starts create it here, as before.
    m_legacyLighting.retention = {};
    m_legacyLighting.retention.lastActive = std::chrono::steady_clock::now();

    if(!m_projectWorkflowStart && !InitializeLegacyLighting())
    {
        return false;
    }

    if(m_projectWorkflowStart)
    {
        m_legacyLighting.retention.resident = false;
    }
    m_pathTracingResidency = {};
    m_pathTracingResidency.lastActive = m_legacyLighting.retention.lastActive;

    beginStartupPhase("Bootstrap environment");
    if(m_packagedRuntime)
    {
        const bool none = environmentIdentity == SceneDocument::NoneEnvironmentReference;
        m_availableEnvironments = {{none ? "None" : (initialEnvironment ? "Packaged scene HDRI" : "Embedded neutral environment"),
            {}, none ? SceneDocument::NoneEnvironmentReference : ""}};
    }
    if (m_availableEnvironments.empty())
    {
        Log::Error("No HDR environments were discovered.");
        return false;
    }

    m_currentEnvironmentIndex = 0;

    // M0c.5 Stage 5.2: Project Browser workflow starts (a Browser selection or a command-line project) bootstrap with the
    // packaged runtime's 16x8 neutral source. Their scene applies its own environment on activation (ApplySceneEnvironment),
    // so the first .hdr was decoded, uploaded and preprocessed only to be replaced. The neutral entry is the one
    // SetEnvironmentImage(nullptr, "neutral", "Neutral", …) uses, so a scene without an environment reuses it. Developer and
    // verification starts keep the first .hdr, which their non-file demo scenes show.
    const bool neutralBootstrap = m_projectWorkflowStart;

    if(neutralBootstrap)
    {
        const auto neutral = std::find_if(m_availableEnvironments.begin(), m_availableEnvironments.end(), [](const EnvironmentAsset& entry)
        {
            return entry.relativePath.empty() && entry.reference.empty() && entry.displayName == "Neutral";
        });

        if(neutral == m_availableEnvironments.end())
        {
            m_availableEnvironments.push_back({"Neutral", {}, ""});
            m_currentEnvironmentIndex = m_availableEnvironments.size() - 1;
        }
        else
        {
            m_currentEnvironmentIndex = static_cast<size_t>(neutral - m_availableEnvironments.begin());
        }
    }

    const EnvironmentAsset& defaultEnvironment = m_availableEnvironments[m_currentEnvironmentIndex];

    const std::filesystem::path environmentPath = m_packagedRuntime || neutralBootstrap ? std::filesystem::path{} :
        m_assetRoot / defaultEnvironment.relativePath;

    m_environmentIdentity = m_packagedRuntime ? (environmentIdentity.empty()?"neutral":environmentIdentity) : "bootstrap:"+defaultEnvironment.displayName;
    if (!(initialEnvironment ? m_environment.Initialize(device,*initialEnvironment,m_resourceUploader,m_resourceDescriptorHeap) :
        m_environment.Initialize(device, environmentPath, m_resourceUploader, m_resourceDescriptorHeap)))
    {
        Log::Error("Failed to initialize environment: " + defaultEnvironment.displayName);

        m_environment.Shutdown();
        return false;
    }

    Log::Info("Initial environment: " + defaultEnvironment.displayName);

    beginStartupPhase("LUT generation (GPU)");
    if (!BeginTrackedRecording(0))
    {
        Log::Error("Failed to begin environment-independent LUT generation.");

        return false;
    }

    ID3D12GraphicsCommandList* lutCommandList = m_commandContext.GetCommandList();

    ID3D12DescriptorHeap* descriptorHeaps[] = {m_resourceDescriptorHeap.GetHeap()};

    lutCommandList->SetDescriptorHeaps(1, descriptorHeaps);

    m_brdfIntegrationPass.Execute(lutCommandList, m_brdfIntegrationLUT);

    m_ggxAverageAlbedoPass.Execute(lutCommandList, m_ggxAverageAlbedoLUT);

    if (!EndTrackedRecording())
    {
        Log::Error("Failed to end environment-independent LUT generation.");
        return false;
    }

    const bool lutSubmitted = ExecuteTrackedRecording(0);

    // Execute can fail to signal after submitting work; still attempt to drain it.

    if (!m_commandContext.WaitForGPU())
    {
        Log::Error("Failed to confirm GPU completion after LUT generation.");
        return false;
    }

    if (!lutSubmitted)
    {
        Log::Error("Failed to execute or signal environment-independent LUT generation.");
        return false;
    }

    if (!PreprocessEnvironment(m_environment))
    {
        Log::Error("Failed to preprocess environment.");
        return false;
    }

    // Physical sky S1: allocated once for the session, in the Editor and in EngineRuntime, whatever the scene's sky (§4.4). A
    // failure is not fatal: frames then light from the S0.5 environment only, as before the physical sky.
    beginStartupPhase("Physical sky resources");
    m_skyResourceSizes.frameCount = CommandContext::FrameCount;

    {
        // The sky's session-lifetime sets are never freed during a session, and its passes record no activation for them
        // (EnvironmentMap::InitializePersistentSky): they stay committed, as written.
        const TextureMemoryAllocator::CommittedTargetScope committedSky;
        m_skyAtmosphere.Initialize(device, m_shaderLibrary, m_resourceDescriptorHeap, m_skyResourceSizes);
    }

    m_skyAtmosphere.EnableDiagnostics(device, m_gpuTimestampProfiler.GetTimestampFrequency());

    beginStartupPhase("Scene and final colour");
    if (!m_sceneColor.Initialize(device, m_sceneWidth, m_sceneHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, m_rtvDescriptorHeap,
                                 m_resourceDescriptorHeap))
    {
        Log::Error("Failed to init HDR scene color");
        return false;
    }

    if(!m_finalSceneColor.Initialize(device, m_outputWidth, m_outputHeight, DXGI_FORMAT_R8G8B8A8_UNORM,
                                    m_rtvDescriptorHeap, m_resourceDescriptorHeap))
    {
        Log::Error("Failed to initialize final scene color.");
        return false;
    }

    // Physical sky S5B: the camera clouds' quarter-resolution targets for the initial output. Later resizes recreate them
    // (ResizeSceneResources); a packaged game whose window never resizes had none, so it drew no camera clouds.
    if(m_skyAtmosphere.IsInitialized())
    {
        m_skyAtmosphere.ResizeClouds(device, m_resourceDescriptorHeap, m_outputWidth, m_outputHeight);
    }

    beginStartupPhase("G-buffer and selection mask");
    if (!m_gBuffer.Initialize(device, m_sceneWidth, m_sceneHeight, m_rtvDescriptorHeap, m_dsvDescriptorHeap,
                              m_resourceDescriptorHeap))
    {
        Log::Error("Failed to init G-Buffer.");
        return false;
    }

    if (!m_selectionMask.Initialize(device, m_sceneWidth, m_sceneHeight, DXGI_FORMAT_R8_UNORM, m_rtvDescriptorHeap,
                                    m_resourceDescriptorHeap))
    {
        Log::Error("Failed to init selection mask.");
        return false;
    }

    m_sceneRendererState = SceneRendererState::Initialized;
    return true;
}

// M0c.5 Stage 5.3: the Legacy (Ray Tracing) passes at the current render extent, once: from InitializeSceneRenderer, or for a
// project workflow start from EnsureLegacyLightingExtent, before its first Legacy frame reads a pass. A failure is final;
// Shutdown releases a partial set.
// The G-buffer variant pipelines: the layout every material pipeline has (FileSceneAssetCatalog and the demo scenes
// create identical ones) with another Triangle.hlsl pixel shader in place of PSMain. ENGINE_POM_DEPTH_OFFSET=0 leaves the
// parallax ones out, for comparisons against the flat depth. Returns whether the parallax pipeline exists; a missing
// masked or two-sided variant is logged (those materials then draw opaque, one-sided).
bool Renderer::InitializeParallaxGeometryPipeline()
{
    for(Pipeline& pipeline : m_geometryVariantPipelines)
    {
        pipeline.Shutdown();
    }

    InitializeGeometryMeshPipelines();

    for(unsigned int variant = 2u; variant < GeometryVariantCount; ++variant)
    {
        if((variant & GeometryVariantParallax) == 0u && !InitializeGeometryVariantPipeline(variant))
        {
            Log::Warning("Masked/two-sided G-buffer pipeline variant " + std::to_string(variant) + " is unavailable.");
        }
    }

    const char* depthOffsetSetting = std::getenv("ENGINE_POM_DEPTH_OFFSET");

    if(depthOffsetSetting && std::string_view(depthOffsetSetting) == "0")
    {
        return false;
    }

    bool parallax = InitializeGeometryVariantPipeline(GeometryVariantParallax);

    for(unsigned int variant = GeometryVariantParallax | GeometryVariantMasked; variant < GeometryVariantCount;
        variant += 2u)
    {
        if(!InitializeGeometryVariantPipeline(variant))
        {
            Log::Warning("Parallax masked/two-sided G-buffer pipeline variant " + std::to_string(variant) +
                " is unavailable.");
        }
    }

    return parallax;
}

namespace
{
    constexpr const char* GeometryPixelShaders[] = {"PSMain", "PSMainParallax", "PSMainMasked", "PSMainParallaxMasked",
        "PSMainTwoSided", "PSMainParallaxTwoSided", "PSMainMaskedTwoSided", "PSMainParallaxMaskedTwoSided"};

    // All of a G-buffer pipeline but its shaders and vertex layout.
    PipelineDescription GeometryPipelineDescription(bool twoSided)
    {
        PipelineDescription description{};
        description.sampler = MaterialSamplerDescription();
        description.renderTargets.count = 5;
        description.renderTargets.formats[0] = GBuffer::MaterialFormat;
        description.renderTargets.formats[1] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        description.renderTargets.formats[2] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        description.renderTargets.formats[3] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        description.renderTargets.formats[4] = GBuffer::IdentityFormat;
        description.depthEnabled = true;
        // Two-sided pipelines keep the mirrored-winding variant: SV_IsFrontFace follows it.
        description.mirroredWindingVariant = true;
        description.depthFormat = DXGI_FORMAT_D32_FLOAT;
        description.cullMode = twoSided ? D3D12_CULL_MODE_NONE : D3D12_CULL_MODE_BACK;
        return description;
    }
}

void Renderer::InitializeGeometryMeshPipelines()
{
    for(Pipeline& pipeline : m_geometryMeshPipelines)
    {
        pipeline.Shutdown();
    }

    ID3D12Device* const device = m_graphicsDevice.GetDevice();
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 waves{};
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 options{};

    // The amplification shader numbers a group's clusters within one wave of at least 32 lanes.
    if(!MeshClusters::Enabled() ||
        FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &waves, sizeof(waves))) || waves.WaveLaneCountMin < 32 ||
        FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &options, sizeof(options))) ||
        options.MeshShaderTier == D3D12_MESH_SHADER_TIER_NOT_SUPPORTED)
    {
        return;
    }

    for(unsigned int variant = 0; variant < GeometryVariantCount; ++variant)
    {
        const bool twoSided = (variant & GeometryVariantTwoSided) != 0u;
        PipelineDescription description = GeometryPipelineDescription(twoSided);
        description.amplificationShader = m_shaderLibrary.Load({"TriangleMesh.hlsl", twoSided ? "ASMainTwoSided" : "ASMain",
            ShaderStage::Amplification});
        description.meshShader = m_shaderLibrary.Load({"TriangleMesh.hlsl", "MSMain", ShaderStage::Mesh});
        description.pixelShader = m_shaderLibrary.Load({"Triangle.hlsl", GeometryPixelShaders[variant], ShaderStage::Pixel});
        description.rootParameters.push_back({RootParameterType::Constants, 0, GeometryCulling::MaterialRootConstants + 1,
            D3D12_SHADER_VISIBILITY_ALL});
        description.rootParameters.push_back({RootParameterType::ConstantBuffer, 1, 0, D3D12_SHADER_VISIBILITY_ALL});
        description.rootParameters.push_back({RootParameterType::ConstantBuffer, 2, 0, D3D12_SHADER_VISIBILITY_ALL});
        description.rootParameters.push_back({RootParameterType::ConstantBuffer, 4, 0, D3D12_SHADER_VISIBILITY_ALL});

        if(!description.amplificationShader || !description.meshShader || !description.pixelShader ||
            !m_geometryMeshPipelines[variant].Initialize(device, description))
        {
            m_geometryMeshPipelines[variant].Shutdown();
            Log::Warning("Mesh shader G-buffer pipeline " + std::to_string(variant) + " is unavailable.");
        }
    }
}

bool Renderer::InitializeGeometryVariantPipeline(unsigned int variant)
{
    Pipeline& pipeline = m_geometryVariantPipelines[variant];
    pipeline.Shutdown();

    const Shader* vertexShader = m_shaderLibrary.Load({"Triangle.hlsl", "VSMain", ShaderStage::Vertex});
    const Shader* pixelShader = m_shaderLibrary.Load({"Triangle.hlsl", GeometryPixelShaders[variant], ShaderStage::Pixel});

    if(!vertexShader || !pixelShader)
    {
        return false;
    }

    const VertexLayout vertexLayout = CreatePackedVertexLayout();
    PipelineDescription description = GeometryPipelineDescription((variant & GeometryVariantTwoSided) != 0u);
    description.vertexShader = vertexShader;
    description.pixelShader = pixelShader;
    description.vertexLayout = &vertexLayout;

    // MaterialConstants (root constants; the vertex shader reads the material's UV transform through them), CameraConstants
    // and ObjectConstants, as DrawMaterialRange sets them.
    description.rootParameters.push_back({RootParameterType::Constants, 0, 11, D3D12_SHADER_VISIBILITY_ALL});
    description.rootParameters.push_back({RootParameterType::ConstantBuffer, 1, 0, D3D12_SHADER_VISIBILITY_ALL});
    description.rootParameters.push_back({RootParameterType::ConstantBuffer, 2, 0, D3D12_SHADER_VISIBILITY_ALL});

    if(!pipeline.Initialize(m_graphicsDevice.GetDevice(), description))
    {
        pipeline.Shutdown();
        return false;
    }

    return true;
}

Pipeline* Renderer::SelectGeometryPipeline(const GPUMaterial& material, Pipeline* materialPipeline)
{
    unsigned int variant = 0u;
    variant |= SurfaceDetailUsesParallax(material) ? GeometryVariantParallax : 0u;
    variant |= (material.opacityFlags & GpuMaterialOpacityFlags::ModeMask) ==
        static_cast<unsigned int>(MaterialOpacityMode::Masked) ? GeometryVariantMasked : 0u;
    variant |= (material.opacityFlags & GpuMaterialOpacityFlags::TwoSided) != 0u ? GeometryVariantTwoSided : 0u;

    // Without the parallax variant (ENGINE_POM_DEPTH_OFFSET=0 or a failed pipeline), its flat-depth twin.
    if((variant & GeometryVariantParallax) != 0u && !m_geometryVariantPipelines[variant].IsInitialized())
    {
        variant &= ~GeometryVariantParallax;
    }

    if(variant == 0u || !m_geometryVariantPipelines[variant].IsInitialized())
    {
        return materialPipeline;
    }

    return &m_geometryVariantPipelines[variant];
}

bool Renderer::InitializeLegacyLighting()
{
    if(m_legacyLightingInitialized)
    {
        return true;
    }

    if(m_legacyLightingFailed)
    {
        return false;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::CoreRenderer);
    const TransitionTiming::Scope legacyTiming("Legacy Ray Tracing pass initialization", 0.0, TransitionTiming::TransitionsAndStartup);
    m_legacyLightingFailed = true;

    if (!m_legacyLighting.rayTracedShadowPass.Initialize(m_graphicsDevice, m_shaderLibrary, m_resourceDescriptorHeap, m_sceneWidth,
                                          m_sceneHeight))
    {
        Log::Error("Faield to init ray traced shadow pass.");
        return false;
    }

    if (!m_legacyLighting.rayTracedReflectionPass.Initialize(m_graphicsDevice, m_shaderLibrary, m_resourceDescriptorHeap, m_sceneWidth,
                                              m_sceneHeight))
    {
        Log::Error("Failed to init ray traced reflection pass.");
        return false;
    }

    const uint32_t giWidth = (m_sceneWidth + 1u) / 2u;

    const uint32_t giHeight = (m_sceneHeight + 1u) / 2u;

    const uint32_t aoWidth = (m_sceneWidth + 1u) / 2u;
    const uint32_t aoHeight = (m_sceneHeight + 1u) / 2u;

    if (!m_legacyLighting.rayTracedGIPass.Initialize(m_graphicsDevice, m_shaderLibrary, m_resourceDescriptorHeap, giWidth, giHeight))
    {
        Log::Error("Failed to init ray traced gi pass.");
        return false;
    }

    if (!m_legacyLighting.rayTracedAOPass.Initialize(m_graphicsDevice, m_shaderLibrary, m_resourceDescriptorHeap, aoWidth, aoHeight))
    {
        Log::Error("Failed to init ray traced AO pass.");

        return false;
    }

    if (!m_legacyLighting.aoTemporalPass.Initialize(m_graphicsDevice, m_shaderLibrary, m_resourceDescriptorHeap, aoWidth, aoHeight))
    {
        Log::Error("Failed to init AO temporal pass.");

        return false;
    }

    if (!m_legacyLighting.aoDenoisePass.Initialize(m_graphicsDevice, m_shaderLibrary, m_resourceDescriptorHeap, aoWidth, aoHeight))
    {
        Log::Error("Failed to init ray traced ao denoise pass.");

        return false;
    }

    if (!m_legacyLighting.aoResolvePass.Initialize(m_graphicsDevice, m_shaderLibrary, m_resourceDescriptorHeap, m_sceneWidth, m_sceneHeight))
    {
        Log::Error("Failed to initialize AO resolve pass.");
        return false;
    }

    if (!m_legacyLighting.rayTracedReflectionTemporalPass.Initialize(m_graphicsDevice, m_shaderLibrary, m_resourceDescriptorHeap,
                                                      m_sceneWidth, m_sceneHeight))
    {
        Log::Error("Failed to init ray traced reflection temporal pass.");

        return false;
    }

    if (!m_legacyLighting.rayTracedReflectionDenoisePass.Initialize(m_graphicsDevice, m_shaderLibrary, m_resourceDescriptorHeap,
                                                     m_sceneWidth, m_sceneHeight))
    {
        Log::Error("Failed to init ray traced reflection denoise pass.");
        return false;
    }

    if (!m_legacyLighting.reflectionContributionLimitPass.Initialize(m_graphicsDevice, m_shaderLibrary, m_resourceDescriptorHeap,
                                                      m_sceneWidth, m_sceneHeight))
    {
        Log::Error("Failed to initialize reflection contribution limiter.");
        return false;
    }

    if (!m_legacyLighting.nrdReflectionPreparePass.Initialize(m_graphicsDevice, m_shaderLibrary, m_resourceDescriptorHeap, m_sceneWidth,
                                               m_sceneHeight))
    {
        Log::Error("Failed to initialize NRD reflection preparation pass.");
        return false;
    }

    if (!m_legacyLighting.nrdGIPreparePass.Initialize(m_graphicsDevice, m_shaderLibrary, m_resourceDescriptorHeap, giWidth, giHeight,
                                       NrdPreparePass::Signal::Diffuse))
    {
        Log::Error("Failed to initialize NRD GI preparation pass.");

        return false;
    }

    if (!m_legacyLighting.nrdReflectionResolvePass.Initialize(m_graphicsDevice, m_shaderLibrary, m_resourceDescriptorHeap, m_sceneWidth,
                                               m_sceneHeight))
    {
        Log::Error("Failed to initialize NRD reflection resolve pass.");
        return false;
    }

    if (!m_legacyLighting.nrdDiffuseResolvePass.Initialize(m_graphicsDevice, m_shaderLibrary, m_resourceDescriptorHeap, m_sceneWidth,
                                            m_sceneHeight))
    {
        Log::Error("Failed to initialize NRD diffuse resolve pass.");
        return false;
    }

    if (!m_legacyLighting.giSpatialDenoisePass.Initialize(m_graphicsDevice, m_shaderLibrary, m_resourceDescriptorHeap, m_sceneWidth,
                                           m_sceneHeight))
    {
        Log::Error("Failed to init the ray traced GI spatial denoise pass.");

        return false;
    }

    // NRD.2: the hybrid mode's NRD instances are created on its first NRD frame (EnsureHybridNrdDenoisers).

    if (!m_legacyLighting.shadowDenoisePass.Initialize(m_graphicsDevice, m_shaderLibrary, m_resourceDescriptorHeap, m_sceneWidth, m_sceneHeight))
    {
        Log::Error("Failed to init shadow denoise pass.");

        return false;
    }

    m_legacyLighting.MarkSized(m_sceneWidth, m_sceneHeight);
    m_legacyLighting.retention.resident = true;
    m_legacyLightingFailed = false;
    m_legacyLightingInitialized = true;
    return true;
}

bool Renderer::InitializeEditorResources()
{
    if(m_editorResourcesInitialized)
    {
        return true;
    }

    // The material preview renders with the scene renderer's LUTs and environment.
    if(m_packagedRuntime || !m_graphicsDevice.GetDevice() || m_commandRecordingGeneration != 0 ||
        m_sceneRendererState != SceneRendererState::Initialized)
    {
        return false;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::Editor);

    if(!m_materialPreviewRenderer.Initialize(
            m_graphicsDevice.GetDevice(),
            m_shaderLibrary,
            m_resourceUploader,
            m_rtvDescriptorHeap,
            m_dsvDescriptorHeap,
            m_resourceDescriptorHeap))
    {
        Log::Error("Failed to initialize material preview resources.");
        return false;
    }

    m_textureThumbnails.Configure(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap);
    m_editorResourcesInitialized = true;
    Log::Info("Editor preview resources initialized.");
    return true;
}

void Renderer::SelectPathTraceLibraries()
{
    char overrideBuffer[32]{};
    const DWORD overrideLength = GetEnvironmentVariableA("ENGINE_PATH_TRACE_LIBRARIES", overrideBuffer,
        sizeof(overrideBuffer));
    std::string libraryOverride;

    // A value too long for the buffer is not copied; no valid value is that long, so it is reported as invalid.
    if(overrideLength >= sizeof(overrideBuffer))
    {
        libraryOverride = "(value too long)";
    }
    else
    {
        libraryOverride.assign(overrideBuffer, overrideLength);
    }

    PathTraceLibraryCapabilities capabilities{};
    capabilities.rayTracing = m_graphicsDevice.SupportsRayTracing() && m_graphicsDevice.GetRayTracingDevice();
    capabilities.shaderModel69 = m_graphicsDevice.GetHighestShaderModel() >= D3D_SHADER_MODEL_6_9;
    capabilities.rayTracingTier12 = m_graphicsDevice.GetRayTracingTier() >= D3D12_RAYTRACING_TIER_1_2;
    capabilities.serActuallyReorders = m_graphicsDevice.ShaderExecutionReorderingActuallyReorders();
    capabilities.packagedRuntime = m_packagedRuntime;

    const PathTraceLibrarySelection selection = SelectPathTraceLibraryVariant(libraryOverride, capabilities);

    if(!m_pathTraceReferencePass.SelectLibraryVariant(selection.variant))
    {
        Log::Warning(std::string("Path-tracing library variant ") + PathTraceLibraryVariantName(selection.variant) +
            " selected after path-tracing libraries were prepared; keeping " +
            PathTraceLibraryVariantName(m_pathTraceReferencePass.GetLibraryVariant()) + ".");
        return;
    }

    // Startup work (4.6): a game cooked with the RayQuery flavour only builds its pipelines from the twins.
    m_pathTraceReferencePass.SelectRayQueryOnly(m_shaderLibrary);
    const std::string message = std::string("Path-tracing libraries: ") +
        PathTraceLibraryVariantName(selection.variant) + " (" + selection.reason + ")" +
        (m_pathTraceReferencePass.IsRayQueryOnly() ? "; RayQuery shadow rays only (no TraceRay originals cooked)." : ".");

    if(selection.warning)
    {
        Log::Warning(message);
    }
    else
    {
        Log::Info(message);
    }
}

bool Renderer::InitializeDevice()
{
    const MemoryCategoryScope memoryScope(MemoryCategory::CoreRenderer);

    RecordingEligibilityScope recordingEligibility{*this};

    if (!m_graphicsDevice.Initialize())
    {
        Log::Error("Failed to init graphics device.");
        return false;
    }

    if (!m_commandContext.Initialize(m_graphicsDevice.GetDevice()))
    {
        Log::Error("Failed to init command context");
        return false;
    }
    m_commandContextInitialized=true;

    return true;
}

bool Renderer::InitializeSwapChain(void* windowHandle)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::CoreRenderer);

    // FG.2: kept to recreate the swap chain when the Frame Generation present path switches.
    m_windowHandle = windowHandle;
    const bool initialized = m_swapChain.Initialize(m_graphicsDevice.GetFactory(), m_graphicsDevice.GetDevice(),
                                  m_commandContext.GetCommandQueue(), windowHandle, m_applicationWidth, m_applicationHeight);
    SyncFrameSlotToSwapChain();
    return initialized;
}

// Resize and geometry drawing
bool Renderer::Resize(
    unsigned int width,
    unsigned int height)
{
    m_gpuTimestampProfiler.BreakFrameSequence();
    ResetCpuSubmissionCadence();

    if(m_resizeFailed)
    {
        return false;
    }

    if(width == 0 || height == 0)
    {
        return true;
    }

    if(!m_commandContext.WaitForGPU())
    {
        m_resizeFailed = true;
        Log::Error("Failed to confirm GPU completion before resize.");
        return false;
    }

    // In-place recreation is not transactional. Keep rendering disabled until both stages succeed.
    m_resizeFailed = true;

    if(!ResizeApplicationResources(width, height))
    {
        return false;
    }

    m_resizeFailed = false;
    return true;
}

void Renderer::SetRenderScale(RenderScale scale, bool eligible, bool retry, bool normalRequest)
{
    if(scale != m_requestedRenderScale || eligible != m_dlssEligible)
        m_dlssFailure.clear();
    m_requestedRenderScale = scale;
    m_dlssEligible = eligible;
    m_dlssNormalRequest = normalRequest;
    m_dlssRetryPending |= retry;

    // PS.5E: a packaged game's first DLSS request initializes NGX (between frames, before ResizeScene applies the scale).
    // M0c.5 Stage 5.1: the Editor initializes it with a project that requests DLSS (EnsureDlssBackend from
    // InitializeProject); this covers a first request made later in the session. Without nvngx_dlss.dll beside the
    // executable the backend reports RuntimeMissing: Native.
    // M0c.5 Stage 5.5: only an eligible request (the next ResizeScene may size the scene for DLSS) needs NGX now; an ineligible
    // one renders Native, so NGX initializes on its own thread for later.
    if(eligible)
    {
        EnsureDlssBackend(normalRequest || IsDlssRenderScale(scale));
    }
    else
    {
        BeginDlssBackend(normalRequest || IsDlssRenderScale(scale));
    }
}

void Renderer::EnsureDlssBackend(bool dlssRequested)
{
    // M0c.5 Stage 5.5: an initialization started by BeginDlssBackend is completed (waited for) rather than repeated.
    if(m_dlssBackend.IsInitializing())
    {
        if(dlssRequested)
        {
            const TransitionTiming::Scope ngxWaitTiming("DLSS backend (NGX) wait for its thread", 0.0, TransitionTiming::Startup);
            m_dlssBackend.CompleteInitialize(true);
        }

        return;
    }

    if(!dlssRequested || m_dlssBackend.GetStatus().availability != DlssAvailability::NotInitialized ||
        !m_graphicsDevice.GetDevice())
    {
        return;
    }

    const TransitionTiming::Scope ngxTiming("DLSS backend (NGX) initialization", 0.0, TransitionTiming::Startup);
    m_dlssBackend.Initialize(m_graphicsDevice.GetDevice());
}

void Renderer::BeginDlssBackend(bool dlssRequested)
{
    if(!dlssRequested || m_dlssBackend.IsInitializing() ||
        m_dlssBackend.GetStatus().availability != DlssAvailability::NotInitialized || !m_graphicsDevice.GetDevice())
    {
        return;
    }

    Log::Info("DLSS (NGX) initialization started on its own thread.");
    m_dlssBackend.BeginInitialize(m_graphicsDevice.GetDevice());
}

bool Renderer::PollDlssBackend()
{
    return m_dlssBackend.CompleteInitialize(false);
}

bool Renderer::ResizeScene(unsigned int width, unsigned int height)
{
    if(m_resizeFailed || m_activeRecordingGeneration != 0 || m_displacementExitScopeGeneration != 0)
    {
        return false;
    }

    if(width == 0 || height == 0) return true;
    if(width != m_outputWidth || height != m_outputHeight) m_dlssFailure.clear();

    // RR.1C diagnostics: ENGINE_EXPERIMENTAL_RR requests experimental Ray Reconstruction for the session, whatever the
    // project selects (manual inspection, the dev-DLL overlay). Never persisted; the packaged runtime ignores it
    // (RayReconstructionApplicable).
    if(!m_rayReconstructionEnvironmentApplied)
    {
        m_rayReconstructionEnvironmentApplied = true;

        if(std::getenv("ENGINE_EXPERIMENTAL_RR") && !m_packagedRuntime)
        {
            Log::Info("DLSS Ray Reconstruction: experimental path requested by ENGINE_EXPERIMENTAL_RR.");
            m_rayReconstructionEnvironmentRequest = true;
            SetRayReconstructionRequested(true);
        }
    }

    const auto effectiveScale = [&]()
    {
        // RR.1C: Ray Reconstruction renders at its own preset extent (or DLAA at Native), independently of Super
        // Resolution's state.
        if(RayReconstructionApplicable(m_requestedRenderScale))
        {
            return m_requestedRenderScale;
        }

        return IsDlssRenderScale(m_requestedRenderScale) &&
            (!m_dlssEligible || m_dlssBackend.GetStatus().availability != DlssAvailability::Available || !m_dlssFailure.empty()) ?
            RenderScale::Native : m_requestedRenderScale;
    };
    if(width == m_outputWidth && height == m_outputHeight && effectiveScale() == m_renderScale && !m_dlssRetryPending &&
        RayReconstructionApplicable(m_requestedRenderScale) == m_rayReconstructionEffective)
    {
        PublishDlssReadout();
        return true;
    }

    TransitionTiming::Scope er1Scope("ResizeScene", 0.1, TransitionTiming::TransitionsAndStartup);
    m_gpuTimestampProfiler.BreakFrameSequence();
    ResetCpuSubmissionCadence();
    m_resizeFailed = true;

    if(!m_commandContext.WaitForGPU())
    {
        Log::Error("Failed to confirm GPU completion before scene resize.");
        return false;
    }

    // Allocator P6a: the targets released below are recreated into their own memory once the frame queue has completed
    // them, checked against its fence at each release, instead of only from the next frame (TextureMemoryAllocator.h).
    const TextureMemoryAllocator::ReclaimScope reclaim({{m_commandContext.GetFence(),
        [this]() { return m_commandContext.GetLastSubmissionFenceValue(); }, m_commandContext.GetSubmissionLifetime()}});

    if(m_dlssRetryPending)
    {
        // Drained above.
        ReleaseDlssFeature(DlssFeatureKind::SuperResolution, false, true);
        if(m_dlssBackend.RecoveryRequired())
        {
            // RR.1A: a failed NGX restart is attempted again before the next frame (RecoverNgxIfRequired), which also
            // reinitializes; nothing is initialized twice here.
            m_ngxRecoveryBlocked = false;
        }
        else if(m_dlssBackend.GetStatus().availability != DlssAvailability::Available)
        {
            m_dlssBackend.Shutdown();
            m_dlssBackend.Initialize(m_graphicsDevice.GetDevice());
        }
        m_dlssFailure.clear();
        m_rrFailure.clear();
        m_dlssRetryPending = false;
    }
    bool presetSupported = true;
    RenderScale effective = effectiveScale();
    // RR.1C: ResizeSceneResources releases both NGX features (the GPU is drained above); the next RR frame creates its
    // feature on the lifecycle list.
    bool rayReconstruction = RayReconstructionApplicable(m_requestedRenderScale);
    SceneResolution resolution = ResolveSceneResolution(width, height, effective, presetSupported, rayReconstruction);
    if(!presetSupported && rayReconstruction)
    {
        FailRayReconstruction("Optimal settings", m_dlssBackend.GetRayReconstructionFeatureStatus().detail);
        rayReconstruction = false;
        effective = effectiveScale();
        presetSupported = true;
        resolution = ResolveSceneResolution(width, height, effective, presetSupported, false);
    }
    if(!presetSupported)
    {
        FailDlss("Optimal settings", m_dlssBackend.GetFeatureStatus().detail);
        effective = RenderScale::Native;
    }

    // Read by ResizeSceneResources (RR at DLAA presents through the output-extent targets as well).
    m_rayReconstructionEffective = rayReconstruction;

    if(!ResizeSceneResources(resolution))
    {
        return false;
    }

    m_renderScale = effective;
    m_dlssActiveLastFrame = false;
    m_dlssEvaluatedLastFrame = false;
    m_rrEvaluatedLastFrame = false;
    m_dlssPresetUnsupported = !presetSupported;
    m_resizeFailed = false;
    PublishDlssReadout();
    return true;
}

std::optional<DlssQualityPreset> Renderer::GetDlssPreset(RenderScale scale) noexcept
{
    switch(scale)
    {
    case RenderScale::DlssQuality:
        return DlssQualityPreset::Quality;
    case RenderScale::DlssBalanced:
        return DlssQualityPreset::Balanced;
    case RenderScale::DlssPerformance:
        return DlssQualityPreset::Performance;
    default:
        return std::nullopt;
    }
}

Renderer::SceneResolution Renderer::ResolveSceneResolution(unsigned int outputWidth, unsigned int outputHeight,
    RenderScale scale, bool& presetSupported, bool rayReconstruction)
{
    presetSupported = true;

    if(scale == RenderScale::Native)
    {
        return {outputWidth, outputHeight, outputWidth, outputHeight};
    }

    // UPSCALING.3D: a preset renders at NGX's optimal extent for this output extent. RR.1C: Ray Reconstruction's own
    // optimal settings (NGX_DLSSD_GET_OPTIMAL_SETTINGS) for its frames.
    const std::optional<DlssQualityPreset> preset = GetDlssPreset(scale);

    if(preset)
    {
        unsigned int renderWidth = 0;
        unsigned int renderHeight = 0;
        presetSupported = rayReconstruction ?
            m_dlssBackend.QueryRayReconstructionOptimalRenderExtent(RayReconstructionQuality(scale), outputWidth, outputHeight,
                renderWidth, renderHeight) :
            m_dlssBackend.QueryOptimalRenderExtent(*preset, outputWidth, outputHeight, renderWidth, renderHeight);

        if(presetSupported)
        {
            return {renderWidth, renderHeight, outputWidth, outputHeight};
        }

        return {outputWidth, outputHeight, outputWidth, outputHeight};
    }

    // round(0.75 * extent), half up, in integers.
    const auto scaled = [](unsigned int extent)
    {
        return (std::max)(1u, (extent * 3u + 2u) / 4u);
    };

    return {scaled(outputWidth), scaled(outputHeight), outputWidth, outputHeight};
}

bool Renderer::ResizeApplicationResources(
    unsigned int width,
    unsigned int height)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::CoreRenderer);

    // ResizeBuffers or view creation can fail after destroying the previous backbuffers.
    m_applicationWidth = 0;
    m_applicationHeight = 0;

    // FG.2: the present thread owns the swap chain while the Frame Generation present path is active. It stops (presenting
    // what was submitted) for the resize and restarts with composites at the new extent.
    const bool presentingFromThread = m_frameGenerationPresentation;

    if(presentingFromThread)
    {
        m_framePresenter.Stop();
    }

    if(!m_swapChain.Resize(width, height))
    {
        Log::Error("Failed to resize swap chain.");
        return false;
    }

    if(presentingFromThread)
    {
        std::string failure;

        if(!m_framePresenter.Start(m_swapChain, m_commandContext.GetFence(), width, height, DXGI_FORMAT_R8G8B8A8_UNORM,
            failure))
        {
            Log::Error("Frame Generation present path: " + failure + " after the resize.");
            return false;
        }
    }
    else
    {
        SyncFrameSlotToSwapChain();
    }

    m_applicationWidth = width;
    m_applicationHeight = height;
    return true;
}

bool Renderer::ResizeSceneResources(const SceneResolution& resolution)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::CoreRenderer);

    // No coherent scene extent is published while resources are partially recreated.
    m_sceneWidth = 0;
    m_sceneHeight = 0;
    m_outputWidth = 0;
    m_outputHeight = 0;

    // Everything below except the final scene image is sized from the render extent.
    const unsigned int width = resolution.renderWidth;
    const unsigned int height = resolution.renderHeight;

    if(!m_gBuffer.Resize(m_graphicsDevice.GetDevice(), width, height, m_rtvDescriptorHeap, m_dsvDescriptorHeap,
                          m_resourceDescriptorHeap))
    {
        Log::Error("Failed to resize G-Buffer.");

        return false;
    }

    // Lighting Mode switch hitch: the presented configuration is what the next recording renders (ResizeScene runs after
    // SelectPresentedConfiguration, so in a switching frame it is already the new one). A resize for a configuration that
    // does not render Ray Tracing leaves Ray Tracing's own resources alone: recreating its two NRD instances for an extent
    // it would never render at cost about 120 ms of the switch from Ray Tracing to Path Tracing at a DLSS preset.
    const bool presentedLeavesLegacy = m_configurationPreparation.HasPresented() &&
        m_configurationPreparation.GetPresented().lightingMode != RendererLightingMode::Legacy;

    // M0c.1: Legacy's own passes follow the render extent only while Legacy is the active (last rendered) mode. Otherwise
    // they keep their previous extent (stale) and EnsureLegacyLightingExtent resizes them before the next Legacy frame.
    // M0c.4: and only while resident: released textures (retired, or never used at startup, where the transition's active
    // mode is still Legacy while nothing is lit) are created by that same first Legacy frame, not by a resize. Also stale
    // when the presented configuration leaves Legacy (a switching frame, where Legacy is still the active mode).
    if(m_lightingModeTransition.GetStatus().active == RendererLightingMode::Legacy && m_legacyLighting.retention.resident &&
        !presentedLeavesLegacy && !m_legacyLighting.Resize(m_graphicsDevice, m_resourceDescriptorHeap, width, height))
    {
        return false;
    }

    const uint32_t giWidth = (width + 1u) / 2u;
    const uint32_t giHeight = (height + 1u) / 2u;

    if(m_giSignedCorrectionInitialized &&

        !m_giSignedCorrectionPass.Resize(m_graphicsDevice, m_resourceDescriptorHeap, width, height))
    {
        return false;
    }

    // NRD.2: instances that do not exist yet are created at the new extent when first needed. Ray Tracing's two instances
    // are released instead while the presented configuration does not render it (ResizeScene drained the GPU, so nothing
    // references them); its next frame creates them at its own extent (EnsureHybridNrdDenoisers), as after retirement.
    if(presentedLeavesLegacy && (m_nrdReflectionDenoiser.IsInitialized() || m_nrdGIDenoiser.IsInitialized()))
    {
        m_nrdReflectionDenoiser.Shutdown();
        m_nrdGIDenoiser.Shutdown();
        m_nrdExecutedLastFrame = false;
        Log::Info("NRD REBLUR released by a resize for a configuration that does not render Ray Tracing.");
    }

    if(m_nrdReflectionDenoiser.IsInitialized() &&
        !m_nrdReflectionDenoiser.Resize(m_resourceDescriptorHeap, width, height))
    {
        Log::Error("Failed to resize NRD reflection denoiser.");
        return false;
    }

    if(m_nrdGIDenoiser.IsInitialized() && !m_nrdGIDenoiser.Resize(m_resourceDescriptorHeap, giWidth, giHeight))
    {
        Log::Error("Failed to resize NRD diffuse GI denoiser.");
        return false;
    }

    m_hybridNrdCreationFailed = false;
    m_hasPreviousNrdCamera = false;

    // Forward transparency F0: created again, at the new size, by the next emissive frame.
    m_emissionTarget.Shutdown();
    m_emissionThisFrame = false;
    m_layerMapTarget.Shutdown();
    m_layerMapsThisFrame = false;
    m_vertexColorTarget.Shutdown();
    m_vertexColorPrimaryThisFrame = UINT_MAX;
    // F1: the forward pass's Light lists, likewise by the next frame with transparents.
    m_forwardTransparencyPass.ReleaseResources();
    m_sceneColor.Shutdown();

    if(!m_sceneColor.Initialize(m_graphicsDevice.GetDevice(), width, height, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                 m_rtvDescriptorHeap, m_resourceDescriptorHeap))
    {
        Log::Error("Failed to resize HDR scene color.");

        return false;
    }

    m_selectionMask.Shutdown();

    if(!m_selectionMask.Initialize(m_graphicsDevice.GetDevice(), width, height, DXGI_FORMAT_R8_UNORM,
                                    m_rtvDescriptorHeap, m_resourceDescriptorHeap))
    {

        Log::Error("Failed to resize selection mask.");
        return false;
    }

    m_finalSceneColor.Shutdown();

    if(!m_finalSceneColor.Initialize(m_graphicsDevice.GetDevice(), resolution.outputWidth, resolution.outputHeight,
                                    DXGI_FORMAT_R8G8B8A8_UNORM, m_rtvDescriptorHeap, m_resourceDescriptorHeap))
    {
        Log::Error("Failed to resize final scene color.");
        return false;
    }

    // Physical sky S5: the camera clouds' quarter-resolution targets follow the output (after the GPU drain above).
    if(m_skyAtmosphere.IsInitialized())
    {
        m_skyAtmosphere.ResizeClouds(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, resolution.outputWidth,
            resolution.outputHeight);
    }

    // UPSCALING.2C: the presentation resolve's output-extent targets exist only while the extents differ.
    m_presentationColor.Shutdown();
    m_presentationSelectionMask.Shutdown();
    m_presentationDepth.Shutdown();
    // P-03 phase 3: the fog's depth follows the render extent; the next frame with glass creates it again.
    m_pathTracedGlassFogDepth.Shutdown();

    // RR.1C: Ray Reconstruction at DLAA writes its output there too (NGX's output must not alias its colour input).
    const bool presentationResolve = width != resolution.outputWidth || height != resolution.outputHeight ||
        m_rayReconstructionEffective;

    if(presentationResolve)
    {
        ID3D12Device* const device = m_graphicsDevice.GetDevice();
        const bool allocated =
            m_presentationColor.Initialize(device, resolution.outputWidth, resolution.outputHeight,
                DXGI_FORMAT_R16G16B16A16_FLOAT, m_rtvDescriptorHeap, m_resourceDescriptorHeap, {0.0f, 0.0f, 0.0f, 1.0f},
                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
            m_presentationSelectionMask.Initialize(device, resolution.outputWidth, resolution.outputHeight,
                DXGI_FORMAT_R8_UNORM, m_rtvDescriptorHeap, m_resourceDescriptorHeap) &&
            m_presentationDepth.Initialize(device, resolution.outputWidth, resolution.outputHeight, m_dsvDescriptorHeap,
                m_resourceDescriptorHeap) &&
            m_presentationResolvePass.Initialize(device, m_shaderLibrary);

        if(!allocated)
        {
            Log::Error("Failed to create the presentation resolve's output targets.");
            return false;
        }
    }

    // M5.1: configuration B's reservoirs are recreated at the new extent by its next frame (the GPU is idle here).
    m_restirPtPass.ReleaseTextures();

    // The reference path tracer is optional: a failed resize disables it but never fails Legacy.
    // M0c.3: retired textures stay released; EnsurePathTracingResident creates them at the extent of their next frame.
    if(m_pathTracingResidency.resident && m_pathTraceReferencePass.IsInitialized() &&
        !m_pathTraceReferencePass.Resize(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, width, height))
    {
        m_pathTraceStatus.availability = PathTraceReferenceAvailability::Unavailable;
        m_pathTraceStatus.unavailableReason = "Path tracing resources could not be resized.";
        Log::Error(m_pathTraceStatus.unavailableReason);
    }

    m_pathTraceStatus.resourceBytes = m_pathTraceReferencePass.GetResourceBytes();

    // RTXPT D.2B temporal history is sized for the old extent; the next temporal frame creates it again.
    m_pathTraceTemporalPass.ReleaseHistory();
    m_pathTraceSpatialPass.ReleaseIntermediate();
    // NRD.3: sized for the old extent; the next diagnostic frame creates them again. NRD.RELAX.2: the RELAX preparation too
    // (the raw diffuse hit distance went with the path tracer's resize).
    m_nrdPathTracePreparePass.ReleaseTextures();
    m_nrdRelaxPreparePass.ReleaseTextures();
    // NRD.4B: the GPU is idle here; the next REBLUR frame creates the instance again (CLEAR_AND_RESTART). A new extent
    // also retries a failed creation.
    m_nrdPathTraceDenoiser.Shutdown();
    m_nrdPathTraceValidationTexture.Shutdown();
    m_nrdPathTraceCreationFailed = false;
    m_nrdPathTraceHistoryValid = false;
    m_nrdPathTraceExecutedLastFrame = false;
    // NRD.RELAX.3: the same for the diagnostic RELAX instance (recreated with CLEAR_AND_RESTART by its next frame).
    m_nrdRelaxDenoiser.Shutdown();
    m_nrdRelaxResolvedTexture.Shutdown();
    m_nrdRelaxConfidenceOne.Shutdown();
    m_nrdRelaxConfidenceLow.Shutdown();
    m_nrdConfidencePass.Shutdown();
    m_nrdRelaxCreationFailed = false;
    m_nrdRelaxHistoryValid = false;
    m_nrdRelaxExecutedLastFrame = false;
    // HYBRID.3: the same for the hybrid diagnostic instance and its inputs.
    m_nrdHybridDenoiser.Shutdown();
    m_nrdHybridPreparePass.ReleaseTextures();
    m_nrdHybridCreationFailed = false;
    m_nrdHybridHistoryValid = false;
    m_nrdHybridExecutedLastFrame = false;
    m_nrdHybridDispatchedThisFrame = false;

    // Recreated only if a PT mode already allocated it; a new extent also clears an earlier failure.
    InvalidatePreviousGBufferHistory();
    m_previousGBufferReadSlot = 0;
    m_previousGBufferHistoryFailed = false;

    if(!m_previousGBufferHistory.Resize(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, width, height))
    {
        m_previousGBufferHistoryFailed = true;
        Log::Error("Previous-frame G-buffer history could not be resized; path tracing continues without it.");
    }

    m_rtxdiResources.InvalidateHistory();
    m_rtxdiResourcesFailed = false;

    if(!m_rtxdiResources.Resize(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, width, height))
    {
        m_rtxdiResourcesFailed = true;
        Log::Error("RTXDI resources could not be resized.");
    }

    m_pathTraceResetPending = true;
    m_cameraJitterPhase = 0;
    m_upscalerHistoryResetPending = true;
    // UPSCALING.3B: sized for the old render extent; the next prepared frame creates them again.
    m_dlssInputPreparationPass.ReleaseTextures();
    // RR.1B: sized for the old render extent too.
    m_rrInputPreparationPass.ReleaseTextures();
    // UPSCALING.3C: the GPU is idle here (ResizeScene drained it); the next DLSS frame creates the feature again. RR.1A: the
    // Ray Reconstruction feature is sized for the old extents too.
    ReleaseDlssFeature(DlssFeatureKind::SuperResolution, false, true);
    ReleaseDlssFeature(DlssFeatureKind::RayReconstruction, true, true);
    // UPSCALING.3C.4: output-extent overlay targets; the next jittered Editor frame creates them again.
    m_overlayDepth.Shutdown();
    m_overlaySelectionMask.Shutdown();
    m_overlayDepthHistory.Shutdown();
    // S-17: the RR fog colour follows the render extent.
    m_rrFogColor.Shutdown();
    m_rrColorBeforeTransparency.Shutdown();
    m_rrTransparencyLayer.Shutdown();
    m_rrTransparencyLayerOpacity.Shutdown();
    m_rrTransparencyLayerMotion.Shutdown();
    m_forwardFrontMotion.Shutdown();
    m_forwardFrontDepth.Shutdown();
    ReleaseForwardSceneColor();
    m_dlssEvaluatedLastFrame = false;

    m_sceneWidth = width;
    m_sceneHeight = height;
    m_outputWidth = resolution.outputWidth;
    m_outputHeight = resolution.outputHeight;
    return true;
}

// The Legacy passes are not sized for this recording in two cases, and neither needs a wait:
// - M0c.1, stale: a scene resize while another mode rendered left them at an older extent. That resize drained the GPU
//   (ResizeScene waits before ResizeSceneResources), and no Legacy frame has been recorded since (one would have run this
//   first), so no submitted work and nothing in this recording references their resources or descriptors.
// - M0c.2, retired: UpdateLegacyLightingRetention released them after their last use completed; nothing remains to
//   replace.
// The passes recreate their textures and descriptors exactly as an active-mode resize does. After a retirement their
// temporal histories restart as well.
bool Renderer::EnsureLegacyLightingExtent()
{
    // M0c.5 Stage 5.3: a project workflow start's first Legacy frame creates the passes, sized for this frame and resident.
    if(!m_legacyLightingInitialized)
    {
        if(!InitializeLegacyLighting())
        {
            Log::Error("Legacy lighting passes could not be created on first use.");
            return false;
        }

        Log::Info("Legacy lighting passes created on first use at " + std::to_string(m_sceneWidth) + "x" +
            std::to_string(m_sceneHeight) + ".");
        return true;
    }

    if(m_legacyLighting.IsSizedFor(m_sceneWidth, m_sceneHeight))
    {
        return true;
    }

    TransitionTiming::Scope er1Scope("EnsureLegacyLightingExtent");
    const MemoryCategoryScope memoryScope(MemoryCategory::CoreRenderer);
    LegacyLightingResources::Retention& retention = m_legacyLighting.retention;
    const bool retired = !retention.resident;
    const auto started = std::chrono::steady_clock::now();

    if(!m_legacyLighting.Resize(m_graphicsDevice, m_resourceDescriptorHeap, m_sceneWidth, m_sceneHeight))
    {
        Log::Error(retired ? "Legacy lighting resources could not be recreated after retirement." :
            "Legacy lighting resources could not be resized for reactivation.");
        return false;
    }

    if(retired)
    {
        m_legacyLighting.rayTracedShadowPass.ResetHistory();
        m_legacyLighting.rayTracedReflectionTemporalPass.ResetHistory();
        m_legacyLighting.aoTemporalPass.ResetHistory();
        retention.resident = true;
        ++retention.recreations;
        retention.lastRecreationMilliseconds =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    }

    Log::Info("Legacy lighting resources " + std::string(retired ? "recreated after retirement" : "resized on reactivation") +
        " at " + std::to_string(m_sceneWidth) + "x" + std::to_string(m_sceneHeight) + ".");
    return true;
}

// M0c.2 / M0c.3: retirement releases resources and returns descriptor indices to the shader-visible heap at once, so it
// happens only when the GPU has completed the last submission that used them (never waiting: a later recording retries),
// and never while a mode transition is pending, since that may still need the mode's resources.
Renderer::ModeResourceDecision Renderer::EvaluateModeResourceRetirement(ModeResourceResidency& residency,
    bool transitionPending, bool dueRegardless)
{
    if(!residency.resident || transitionPending)
    {
        return ModeResourceDecision::Keep;
    }

    const bool graceExpired =
        dueRegardless || std::chrono::steady_clock::now() - residency.lastActive >= ModeResourceGracePeriod;
    const bool underPressure = !graceExpired && IsModeResourceMemoryUnderPressure();

    if(!graceExpired && !underPressure)
    {
        return ModeResourceDecision::Keep;
    }

    // The last fence that may reference the resources is unknown after an unconfirmed submission; such a session ends anyway.
    if(residency.submissionUncertain)
    {
        return ModeResourceDecision::Keep;
    }

    if(m_commandContext.GetCompletedFenceValue() < residency.lastUseFence)
    {
        ++residency.deferrals;
        return ModeResourceDecision::Deferred;
    }

    ++residency.retirements;

    if(underPressure)
    {
        ++residency.pressureRetirements;
        return ModeResourceDecision::RetireUnderPressure;
    }

    return ModeResourceDecision::Retire;
}

void Renderer::BeginModeResourceRecording(ModeResourceResidency& residency) noexcept
{
    if(residency.usedThisRecording)
    {
        // The previous recording used the resources but never reached CommitModeResourceSubmission.
        residency.usedThisRecording = false;
        residency.submissionUncertain = true;
    }
}

void Renderer::MarkModeResourceUsed(ModeResourceResidency& residency) noexcept
{
    residency.usedThisRecording = true;
    residency.lastActive = std::chrono::steady_clock::now();
}

void Renderer::CommitModeResourceSubmission(ModeResourceResidency& residency)
{
    if(residency.usedThisRecording)
    {
        residency.usedThisRecording = false;
        residency.lastUseFence = m_commandContext.GetLastSubmissionFenceValue();
    }
}

bool Renderer::IsModeResourceMemoryUnderPressure()
{
    double headroom = 1.0;

    if(m_modeResourceHeadroomOverrideForTesting >= 0.0)
    {
        headroom = m_modeResourceHeadroomOverrideForTesting;
    }
    else if(!QueryVideoMemoryHeadroom(headroom))
    {
        // Without a budget only the grace period retires resources.
        return false;
    }

    // The thresholds NRD retention uses: below 10% headroom is pressure, above 20% ends it.
    if(headroom < NrdRetentionEvictHeadroom)
    {
        m_modeResourceUnderPressure = true;
    }
    else if(headroom > NrdRetentionResumeHeadroom)
    {
        m_modeResourceUnderPressure = false;
    }

    return m_modeResourceUnderPressure;
}

// M0c.2: called on recordings that do not render Legacy, after the frame's mode is committed and before it records
// anything. Pipelines stay resident, so recreation is the ordinary Resize.
void Renderer::UpdateLegacyLightingRetention()
{
    const LightingModeTransitionStatus& status = m_lightingModeTransition.GetStatus();
    // M0c.4: a pending configuration that renders Legacy keeps them for its switch.
    const bool transitionPending = status.stage != LightingModeTransitionStage::Idle ||
        status.requested == RendererLightingMode::Legacy || IsPendingConfigurationMode(false);
    const ModeResourceDecision decision = EvaluateModeResourceRetirement(m_legacyLighting.retention, transitionPending);

    if(decision != ModeResourceDecision::Retire && decision != ModeResourceDecision::RetireUnderPressure)
    {
        return;
    }

    m_legacyLighting.ReleaseTextures();
    m_legacyLighting.retention.resident = false;

    // VRAM quick win M-03 (c) (2026-12-02): Legacy RTGI's signed correction lives outside m_legacyLighting, so it is released
    // here with Legacy's textures (the same completed fence covers it; only Legacy frames use it). The next Legacy RTGI frame
    // creates it again, as on first use (RecordRenderFrame, runSignedCorrection); until then no mode resizes it.
    if(m_giSignedCorrectionInitialized)
    {
        m_giSignedCorrectionPass.Shutdown();
        m_giSignedCorrectionInitialized = false;
    }

    Log::Info(std::string("Retired the inactive Legacy lighting resources (") +
        (decision == ModeResourceDecision::RetireUnderPressure ? "video memory pressure" : "grace period ended") + ").");
}

// M0c.3 Phase A: called on recordings that do not render a path-traced mode, after the frame's mode is committed and
// before it records anything. Any requested path-traced mode counts as a pending transition (its activation, or a
// failure it is still retrying), so Path Tracing never retires while it is wanted. Switching between Reference, Raster
// Primary and ReSTIR DI renders a path-traced mode on every frame and never reaches this.
void Renderer::UpdatePathTracingRetention()
{
    // Nothing was ever created (a Legacy-only session): nothing to retire.
    if(!m_pathTraceReferencePass.IsInitialized())
    {
        return;
    }

    const LightingModeTransitionStatus& status = m_lightingModeTransition.GetStatus();
    // M0c.4: so does a pending path-traced configuration, prepared while another one is presented.
    const bool transitionPending = status.stage != LightingModeTransitionStage::Idle ||
        status.requested != RendererLightingMode::Legacy || IsPendingConfigurationMode(true);

    // While retired, ReSTIR DI's per-frame availability check for a requested (but not rendering) Path Tracing creates the
    // RTXDI resources again. Their creation records no GPU work, and no recording has used them since (a path-traced
    // recording makes the set resident first), so once nothing requests Path Tracing they are released without a fence.
    if(!m_pathTracingResidency.resident)
    {
        if(!transitionPending && m_rtxdiResources.IsInitialized())
        {
            m_rtxdiResources.Shutdown();
            Log::Info("Released RTXDI resources created while Path Tracing was retired and not rendering.");
        }

        return;
    }

    const ModeResourceDecision decision = EvaluateModeResourceRetirement(m_pathTracingResidency, transitionPending);

    if(decision != ModeResourceDecision::Retire && decision != ModeResourceDecision::RetireUnderPressure)
    {
        return;
    }

    ReleasePathTracingResources();
    m_pathTracingResidency.resident = false;
    Log::Info(std::string("Retired the inactive Path Tracing resources (") +
        (decision == ModeResourceDecision::RetireUnderPressure ? "video memory pressure" : "grace period ended") + ").");
}

void Renderer::ReleasePathTracingResources()
{
    m_pathTraceReferencePass.ReleaseTextures();
    m_restirPtPass.ReleaseTextures();
    m_pathTraceTemporalPass.ReleaseHistory();
    m_pathTraceSpatialPass.ReleaseIntermediate();
    // Both are created again on their next path-traced use (EnsureRtxdiResources, EnsurePreviousGBufferHistory).
    m_rtxdiResources.Shutdown();
    m_previousGBufferHistory.Shutdown();
    InvalidatePreviousGBufferHistory();
    m_previousGBufferReadSlot = 0;
    m_pathTraceResetPending = true;
    m_pathTraceStatus.resourceBytes = 0;
}

// The reference pass is initialized but its textures were released: Resize creates them at the render extent, as a scene
// resize does. No wait is needed: they were released only after their last use completed, and nothing in this recording
// has referenced them yet (path-traced work is recorded after this). The other released resources are created on first
// use, and every history restarts.
bool Renderer::EnsurePathTracingResident()
{
    if(m_pathTracingResidency.resident)
    {
        return true;
    }

    TransitionTiming::Scope er1Scope("EnsurePathTracingResident");
    const MemoryCategoryScope memoryScope(MemoryCategory::CoreRenderer);
    const auto started = std::chrono::steady_clock::now();

    if(m_pathTracingRecreationFailureForTesting ||
        !m_pathTraceReferencePass.Resize(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, m_sceneWidth, m_sceneHeight))
    {
        m_pathTracingRecreationFailureForTesting = false;
        m_pathTraceStatus.availability = PathTraceReferenceAvailability::Unavailable;
        m_pathTraceStatus.unavailableReason = "Path tracing resources could not be recreated after retirement.";
        Log::Error(m_pathTraceStatus.unavailableReason);
        return false;
    }

    m_pathTraceStatus.resourceBytes = m_pathTraceReferencePass.GetResourceBytes();
    m_pathTraceResetPending = true;
    InvalidatePreviousGBufferHistory();
    m_pathTracingResidency.resident = true;
    ++m_pathTracingResidency.recreations;
    m_pathTracingResidency.lastRecreationMilliseconds =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    Log::Info("Path Tracing resources recreated after retirement at " + std::to_string(m_sceneWidth) + "x" +
        std::to_string(m_sceneHeight) + ".");
    return true;
}

bool Renderer::TryResolveDrawGeometryBinding(

    ID3D12GraphicsCommandList* commandList,
    const Mesh& mesh,
    DrawGeometryBinding& binding) const
{
    DrawGeometryBinding resolved{};
    const auto& pending = m_pendingDisplacementUpdate;

    if (kEnablePendingDisplacementDrawBindings && pending.mesh == &mesh)
    {
        if (!commandList || commandList != m_commandContext.GetCommandList() || m_activeRecordingGeneration == 0 ||

            m_activeRecordingSlot >= kDisplacementLODFrameCount)
        {
            return false;
        }

        switch (pending.status)
        {
        case DisplacementUpdateStatus::Recording:

            if (!TryGetRecordingDisplacementBinding(&mesh, m_activeRecordingSlot, resolved.displacement))
            {
                return false;
            }

            resolved.source = DrawGeometrySource::RecordingDisplacement;
            break;

        case DisplacementUpdateStatus::Submitted:

            if (!TryGetSubmittedDisplacementBinding(&mesh, resolved.displacement) ||

                (m_displacementCoverage.enabled && !ValidateCoveredDisplacementRecording()))
            {
                return false;
            }

            resolved.source = DrawGeometrySource::SubmittedDisplacement;
            break;

        default:

            return false; // Unsubmitted, uncertain or finalizing versions cannot be drawn.
        }

        // Both provenance helpers construct matching views and counts from the
        // same immutable target. Publication to Mesh remains completion-only.

        resolved.vertexCount = resolved.displacement.vertexCount;
        resolved.indexCount = resolved.displacement.indexCount;
        resolved.indexed = true;
    }
    else
    {
        resolved.publishedMesh = &mesh;

        resolved.vertexCount = mesh.GetVertexCount();
        resolved.indexCount = mesh.GetIndexCount();
        resolved.indexed = mesh.IsIndexed();
    }

    binding = resolved;

    return true;
}

void Renderer::BindDrawGeometry(
    ID3D12GraphicsCommandList* commandList,
    const DrawGeometryBinding& binding) const
{
    if (binding.source == DrawGeometrySource::PublishedMesh)
    {
        binding.publishedMesh->Bind(commandList);
        return;
    }

    // Pending versions use validated views, including the target index size.

    commandList->IASetVertexBuffers(0, 1, &binding.displacement.vertexView);

    if (binding.indexed)
    {
        commandList->IASetIndexBuffer(&binding.displacement.indexView);
    }
}

// Threads (T13): whether a slot may be drawn by the view culling, which only Thread Set cells take part in. A cell's mesh
// bounds go through its model and the unjittered view projection; it is culled when all eight corners lie beyond one clip
// plane (the left, right, bottom or top plane, with a small margin for the minimum-width widening, or behind the near plane).
// The far plane is ignored.
bool Renderer::ThreadCellInView(const RenderSlotView& slots, std::size_t renderObjectIndex, const Matrix4& viewProjection) const
{
    const Mesh* mesh = slots.GetMesh(renderObjectIndex);

    if(!mesh || !mesh->IsThreadCell() || !mesh->GetBounds().valid)
    {
        return true;
    }

    const MeshBounds& bounds = mesh->GetBounds();
    const Matrix4 clip = viewProjection * slots.GetPresentationTransform(renderObjectIndex).currentModel;
    constexpr float margin = 1.02f;
    std::uint32_t outside[5] = {};

    for(std::uint32_t corner = 0; corner < 8; ++corner)
    {
        const float p[3] = {(corner & 1) ? bounds.max.x : bounds.min.x, (corner & 2) ? bounds.max.y : bounds.min.y,
            (corner & 4) ? bounds.max.z : bounds.min.z};
        float c[4];

        for(int row = 0; row < 4; ++row)
        {
            c[row] = clip.m[row][0] * p[0] + clip.m[row][1] * p[1] + clip.m[row][2] * p[2] + clip.m[row][3];
        }

        const float w = c[3] * margin;
        outside[0] += c[0] < -w ? 1u : 0u;
        outside[1] += c[0] > w ? 1u : 0u;
        outside[2] += c[1] < -w ? 1u : 0u;
        outside[3] += c[1] > w ? 1u : 0u;
        outside[4] += c[2] < 0.0f ? 1u : 0u;
    }

    return std::none_of(std::begin(outside), std::end(outside), [](std::uint32_t count) { return count == 8u; });
}

void Renderer::Draw(ID3D12GraphicsCommandList* commandList, const RenderSlotView& slots, std::size_t renderObjectIndex,
    D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress)
{
    const Mesh* mesh = GetDrawnMesh(slots, renderObjectIndex);

    if(!mesh)
    {
        return;
    }

    const auto& metadata = mesh->GetMetadata();

    for(const auto& submesh : metadata.submeshes)
    {
        const auto& slot = metadata.materialSlots[submesh.materialSlot];
        Material* material = slots.GetSlotMaterial(renderObjectIndex, slot.id);
        // Single-range procedural geometry may have provisional GPU counts this
        // frame. Preserve the existing geometry-binding count in that case.
        const auto count = metadata.submeshes.size() == 1 ? UINT_MAX : submesh.indexCount;
        DrawMaterialRange(commandList, slots, renderObjectIndex, *material, submesh.firstIndex, count,
            cameraConstantsAddress);
    }
}

void Renderer::DrawMaterialRange(
    ID3D12GraphicsCommandList* commandList,
    const RenderSlotView& slots, std::size_t renderObjectIndex,
    Material& selectedMaterial, unsigned int firstIndex, unsigned int rangeCount,
    D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress)
{
    PreparedDraw prepared{};

    if(PrepareMaterialRange(commandList, slots, renderObjectIndex, selectedMaterial, firstIndex, rangeCount, prepared))
    {
        IssuePreparedDraw(commandList, prepared, cameraConstantsAddress);
    }
}

// Occlusion culling C2 (2026-11-30): everything DrawMaterialRange did before its draw, without recording any draw state,
// so the same draw can be issued directly (IssuePreparedDraw) or become an indirect command (GeometryCulling). Material
// textures are transitioned here, before the draw that reads them in either case.
bool Renderer::PrepareMaterialRange(
    ID3D12GraphicsCommandList* commandList,
    const RenderSlotView& slots, std::size_t renderObjectIndex,
    Material& selectedMaterial, unsigned int firstIndex, unsigned int rangeCount,
    PreparedDraw& prepared)
{
    Mesh* const mesh = GetDrawnMesh(slots, renderObjectIndex);

    if (!mesh || !selectedMaterial.pipeline || !selectedMaterial.texture)
    {
        return false;
    }

    // Forward transparency F0 (decision D7): a forward material (Blend, Additive or transmission) leaves the G-buffer, so it
    // is neither drawn here nor an occluder nor in a draw bucket. The selection mask still draws it (DrawSelectionMask
    // draws whole meshes) and picking ignores materials, so an all-forward object stays selectable.
    // F1: a forward submesh in the view is prepared as below and kept for the forward pass (m_forwardDraws) instead.
    const bool forwardMaterial = selectedMaterial.gpuIndex < m_materialPublication.desired.size() &&
        GpuMaterialRendersForward(m_materialPublication.desired[selectedMaterial.gpuIndex]);
    // P-03 phase 2: on the hybrid's frames opted-in glass is a G-buffer surface (the bounce kernel samples its transmission).
    const bool pathTracedPrimary = forwardMaterial && m_pathTracedGlassHybridThisFrame &&
        (m_materialPublication.desired[selectedMaterial.gpuIndex].opacityFlags & GpuMaterialOpacityFlags::PathTraced) != 0u;
    const bool forward = forwardMaterial && !pathTracedPrimary;
    SlotWorldBounds forwardWorld{};

    if(forward && (!m_forwardTransparencyEnabled ||
        !SlotInView(slots, renderObjectIndex, m_forwardCullViewProjection, forwardWorld)))
    {
        return false;
    }

    // P-03: the path tracer draws opted-in glass on this frame's path-traced image.
    if(forward && m_pathTracedGlassThisFrame &&
        (m_materialPublication.desired[selectedMaterial.gpuIndex].opacityFlags & GpuMaterialOpacityFlags::PathTraced) != 0u)
    {
        return false;
    }

    const SlotTransformCache::Matrices& matrices = m_slotTransforms.Get(slots, renderObjectIndex);
    ObjectConstants objectConstants{};
    objectConstants.model = matrices.model;
    objectConstants.normalMatrix = matrices.normalMatrix;
    objectConstants.previousModel = m_slotTransforms.GetPrevious(slots, renderObjectIndex);
    objectConstants.threadWideningIndex = mesh->GetThreadWideningDescriptorIndex();
    objectConstants.vertexColorIndex = mesh->GetVertexColorDescriptorIndex();
    objectConstants.levelMorphIndex = mesh->GetLevelMorphDescriptorIndex();

    if(renderObjectIndex < m_slotMeshLevels.size())
    {
        objectConstants.levelBlend = m_slotMeshLevels[renderObjectIndex].blend;
    }

    const MeshClusters::Range* const clusters = mesh->FindClusters(firstIndex);

    if(clusters)
    {
        objectConstants.clusterBufferIndex = mesh->GetClusterDescriptorIndex();
        objectConstants.vertexBufferIndex = mesh->GetVertexBufferDescriptorIndex();
        objectConstants.firstCluster = clusters->firstCluster;
        objectConstants.clusterCount = clusters->clusterCount;
    }

    D3D12_GPU_VIRTUAL_ADDRESS objectConstantsAddress = m_uploadBuffer.Allocate(
        &objectConstants, sizeof(ObjectConstants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if (objectConstantsAddress == 0)
    {
        Log::Error("Failed to allocate object constants.");
        return false;
    }

    const auto materialIndex = selectedMaterial.gpuIndex;

    if(materialIndex >= m_materialPublication.desired.size())
    {
        Log::Error("Render object references an invalid material-table index.");
        return false;
    }

    // Legacy raster root constants must agree with the table used by deferred/DXR passes.
    // Snapshot changes are rejected during recording, so this is the recorded revision.
    const auto& material = m_materialPublication.desired[materialIndex];

    // A parallax, masked or two-sided material draws with its variant pixel shader and culling, decided from the record
    // the shader reads. The variants have every material pipeline's layout, and all root arguments are set below.
    prepared.pipeline = SelectGeometryPipeline(material, selectedMaterial.pipeline);

    if(clusters)
    {
        unsigned int variant = 0;

        for(unsigned int index = 1; index < GeometryVariantCount; ++index)
        {
            variant = prepared.pipeline == &m_geometryVariantPipelines[index] ? index : variant;
        }

        prepared.meshPipeline = m_geometryMeshPipelines[variant].IsInitialized() ? &m_geometryMeshPipelines[variant] : nullptr;
        prepared.clusterCount = clusters->clusterCount;
    }
    const bool maskedDraw = (material.opacityFlags & GpuMaterialOpacityFlags::ModeMask) ==
        static_cast<unsigned int>(MaterialOpacityMode::Masked);
    const bool twoSidedDraw = (material.opacityFlags & GpuMaterialOpacityFlags::TwoSided) != 0u;
    prepared.drawClass = maskedDraw ? 2u : (twoSidedDraw ? 1u : 0u);
    prepared.mirrored = HasMirroredWinding(objectConstants.model);
    prepared.objectConstants = objectConstantsAddress;

    MaterialConstants materialConstants{};
    materialConstants.textureIndex = material.textureIndex;
    materialConstants.roughness = material.roughness;
    materialConstants.materialIndex = materialIndex;
    materialConstants.materialBufferIndex = CurrentMaterialBuffer().GetDescriptorIndex();

    materialConstants.roughnessTextureIndex = material.roughnessTextureIndex;
    std::copy(std::begin(material.baseColor), std::end(material.baseColor), materialConstants.baseColor);

    static_assert(sizeof(MaterialConstants) == 8 * sizeof(std::uint32_t), "root constants 0-7");
    std::memcpy(prepared.rootConstants, &materialConstants, sizeof(MaterialConstants));
    prepared.rootConstants[8] = m_displacementLODDescriptorIndices[m_frameSlot];

    if (!TryResolveDrawGeometryBinding(commandList, *mesh, prepared.geometry))
    {
        if (kEnableFrameIntegratedDisplacement && m_displacementCoverage.enabled)
        {
            m_displacementCoverage.failed = true;
        }

        return false;
    }

    const DrawGeometryBinding& geometry = prepared.geometry;
    const auto availableCount = geometry.indexed ? geometry.indexCount : geometry.vertexCount;

    if(rangeCount == UINT_MAX)
    {
        rangeCount = static_cast<unsigned int>(availableCount);
    }

    if(firstIndex > availableCount || rangeCount > availableCount - firstIndex)
    {
        Log::Error("Submesh draw range exceeds the active geometry binding.");
        return false;
    }

    prepared.firstIndex = firstIndex;
    prepared.rangeCount = rangeCount;

    // P5D.2A raster identity: the TLAS InstanceID is the render object index, and each BLAS geometry is the mesh's
    // whole index buffer, so the TLAS primitive is firstIndex / 3 + SV_PrimitiveID. That holds only for the published
    // indexed mesh of an object the membership places in the TLAS; any other draw writes the invalid identity.
    const bool exactMapping = geometry.source == DrawGeometrySource::PublishedMesh && geometry.indexed &&
        firstIndex % 3 == 0 && renderObjectIndex < UINT32_MAX - 1 &&
        m_rayTracingScene.GetNativeInstance(renderObjectIndex) != RayTracingSceneResources::InvalidInstanceIndex;
    prepared.rootConstants[9] = exactMapping ? static_cast<std::uint32_t>(renderObjectIndex) : GBuffer::InvalidIdentity;
    prepared.rootConstants[10] = exactMapping ? firstIndex / 3 : GBuffer::InvalidIdentity;

    const D3D12_RESOURCE_STATES textureState =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    for(Texture* texture : {selectedMaterial.texture, selectedMaterial.normalTexture, selectedMaterial.roughnessTexture,
        selectedMaterial.metallicTexture, selectedMaterial.armTexture, selectedMaterial.aoTexture,
        selectedMaterial.heightTexture, selectedMaterial.opacityTexture, selectedMaterial.emissionTexture,
        selectedMaterial.subsurfaceTexture, selectedMaterial.layersTexture, selectedMaterial.specularTexture,
        selectedMaterial.anisotropyTexture})
    {
        if(texture)
        {
            texture->Transition(commandList, textureState);
        }
    }

    // Forward transparency F1: the forward pass draws it (its own emission included), the G-buffer does not.
    if(forward)
    {
        ForwardDraw draw{};
        draw.prepared = prepared;
        draw.renderOrder = selectedMaterial.renderOrder;
        draw.twoSided = twoSidedDraw;
        draw.afterUpscaling = (material.opacityFlags & GpuMaterialOpacityFlags::AfterUpscaling) != 0u;
        // F3: the shader refracts transmissive thick glass and frosted glass (its roughness texture only scales roughness down,
        // so the constant is the bound). The pass's frostedRoughness default.
        const unsigned int forwardMode = material.opacityFlags & GpuMaterialOpacityFlags::ModeMask;
        // Josh 21:58Z: thick glass refracts only with screenRefraction (or the Debug panel's all-thick switch, thickGlass).
        const bool transmits = forwardMode != static_cast<unsigned int>(MaterialOpacityMode::Additive) &&
            material.transmissionWeight > 0.0f && material.metallic < 1.0f;
        const bool thick = (material.opacityFlags & GpuMaterialOpacityFlags::ThinWalled) == 0u;
        const bool frosted = material.roughness >= ForwardTransparencyConstants{}.frostedRoughness;
        draw.refracts = transmits && (frosted || (thick && (material.opacityFlags & GpuMaterialOpacityFlags::ScreenRefraction) != 0u));
        draw.thickGlass = transmits && thick && !draw.refracts;

        if(forwardWorld.valid)
        {
            for(int axis = 0; axis < 3; ++axis)
            {
                draw.centre[axis] = 0.5f * (forwardWorld.min[axis] + forwardWorld.max[axis]);
            }

            draw.thickness = (std::min)({forwardWorld.max[0] - forwardWorld.min[0], forwardWorld.max[1] - forwardWorld.min[1],
                forwardWorld.max[2] - forwardWorld.min[2]});
            std::copy(std::begin(forwardWorld.min), std::end(forwardWorld.min), draw.boundsMin);
            std::copy(std::begin(forwardWorld.max), std::end(forwardWorld.max), draw.boundsMax);
            draw.boundsValid = true;
        }
        else
        {
            const Matrix4& model = objectConstants.model;
            draw.centre[0] = model.m[0][3];
            draw.centre[1] = model.m[1][3];
            draw.centre[2] = model.m[2][3];
        }

        m_forwardDraws.push_back(draw);
        return false;
    }

    // Forward transparency F0: the emissive pass draws it again (RecordEmissionPass).
    if(GpuMaterialEmits(material))
    {
        m_emissionDraws.push_back({prepared, twoSidedDraw});
    }

    // Layer maps: the layer map UV pass draws it again (RecordLayerMapPass).
    if((material.lobeFlags & (GpuMaterialLobeFlags::SpecularMap | GpuMaterialLobeFlags::LayerMaps)) != 0u)
    {
        m_layerMapDraws.push_back({prepared, twoSidedDraw});
    }

    // Vertex colours: the vertex colour pass draws it again (RecordVertexColorPass).
    if((material.lobeFlags & GpuMaterialLobeFlags::VertexColorLobes) != 0u)
    {
        m_vertexColorDraws.push_back({prepared, twoSidedDraw});
    }

    // P-03 phase 3: the hybrid's glass is drawn after everything else (RecordPathTracedGlassDraws).
    if(pathTracedPrimary)
    {
        m_pathTracedGlassDraws.push_back(prepared);
        return false;
    }

    return true;
}

void Renderer::IssuePreparedDraw(ID3D12GraphicsCommandList* commandList, const PreparedDraw& prepared,
    D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress)
{
    prepared.pipeline->Bind(commandList, prepared.mirrored);
    commandList->SetGraphicsRoot32BitConstants(0, GeometryCulling::MaterialRootConstants, prepared.rootConstants, 0);
    commandList->SetGraphicsRootConstantBufferView(1, cameraConstantsAddress);
    commandList->SetGraphicsRootConstantBufferView(2, prepared.objectConstants);
    BindDrawGeometry(commandList, prepared.geometry);

    if (prepared.geometry.indexed)
    {
        commandList->DrawIndexedInstanced(prepared.rangeCount, 1, prepared.firstIndex, 0, 0);
    }
    else
    {
        commandList->DrawInstanced(prepared.rangeCount, 1, prepared.firstIndex, 0);
    }

    ++m_currentFrameStatistics.geometryDrawCalls;
    m_currentFrameStatistics.submittedTriangles += static_cast<std::uint64_t>(prepared.rangeCount) / 3;
}

// Occlusion culling C1 (2026-11-30): whether a slot's mesh bounds may be in view, for every slot (ThreadCellInView's test).
// The bounds go through the model and the unjittered view projection; the slot is culled when all eight corners lie beyond
// one clip plane (left, right, bottom or top, with ThreadCellInView's small margin, or behind the near plane). The far
// plane is ignored. Also returns the bounds in world space (the box around the transformed corners) when they are valid.
bool Renderer::SlotInView(const RenderSlotView& slots, std::size_t renderObjectIndex, const Matrix4& viewProjection,
    SlotWorldBounds& world) const
{
    world.valid = false;
    const Mesh* mesh = slots.GetMesh(renderObjectIndex);

    if(!mesh || !mesh->GetBounds().valid)
    {
        return true;
    }

    const MeshBounds bounds = mesh->GetRenderBounds();
    const Matrix4& model = m_slotTransforms.Get(slots, renderObjectIndex).model;
    const Matrix4 clip = viewProjection * model;
    constexpr float margin = 1.02f;
    std::uint32_t outside[5] = {};

    for(std::uint32_t corner = 0; corner < 8; ++corner)
    {
        const float p[3] = {(corner & 1) ? bounds.max.x : bounds.min.x, (corner & 2) ? bounds.max.y : bounds.min.y,
            (corner & 4) ? bounds.max.z : bounds.min.z};
        float c[4];

        for(int row = 0; row < 4; ++row)
        {
            c[row] = clip.m[row][0] * p[0] + clip.m[row][1] * p[1] + clip.m[row][2] * p[2] + clip.m[row][3];
        }

        for(int row = 0; row < 3; ++row)
        {
            const float w = model.m[row][0] * p[0] + model.m[row][1] * p[1] + model.m[row][2] * p[2] + model.m[row][3];
            world.min[row] = corner == 0 ? w : (std::min)(world.min[row], w);
            world.max[row] = corner == 0 ? w : (std::max)(world.max[row], w);
        }

        const float w = c[3] * margin;
        outside[0] += c[0] < -w ? 1u : 0u;
        outside[1] += c[0] > w ? 1u : 0u;
        outside[2] += c[1] < -w ? 1u : 0u;
        outside[3] += c[1] > w ? 1u : 0u;
        outside[4] += c[2] < 0.0f ? 1u : 0u;
    }

    world.valid = std::isfinite(world.min[0]) && std::isfinite(world.min[1]) && std::isfinite(world.min[2]) &&
        std::isfinite(world.max[0]) && std::isfinite(world.max[1]) && std::isfinite(world.max[2]);
    return std::none_of(std::begin(outside), std::end(outside), [](std::uint32_t count) { return count == 8u; });
}

// Occlusion culling (2026-11-30) mode: ENGINE_GEOMETRY_CULLING = off (only Thread Set cells are frustum-culled, as before),
// frustum (every slot), occlusion (frustum plus GPU occlusion every frame) or auto (the default: occlusion once a frame has
// at least ENGINE_OCCLUSION_MIN_DRAWS frustum-visible draws, default 256; frustum below that).
void Renderer::ReadGeometryCullingSettings()
{
    if(m_geometryCullingSettingsRead)
    {
        return;
    }

    m_geometryCullingSettingsRead = true;

    if(const char* forward = std::getenv("ENGINE_FORWARD_TRANSPARENCY"); forward && std::string_view(forward) == "0")
    {
        m_forwardTransparencyEnabled = false;
    }

    // Forward transparency F3: each glass feature can be turned off (A/B captures and timings); ENGINE_FORWARD_GLASS=0 turns off all.
    const auto switchOff = [](const char* name)
    {
        const char* value = std::getenv(name);
        return value && std::string_view(value) == "0";
    };
    const bool glassOff = switchOff("ENGINE_FORWARD_GLASS");
    m_forwardMirrorEnabled = !glassOff && !switchOff("ENGINE_FORWARD_MIRROR");
    m_forwardDiffuseRayEnabled = !glassOff && !switchOff("ENGINE_FORWARD_DIFFUSE_RAY");
    m_forwardRefractionEnabled = !glassOff && !switchOff("ENGINE_FORWARD_REFRACTION");

    const char* allLights = std::getenv("ENGINE_FORWARD_MIRROR_ALL_LIGHTS");
    m_forwardMirrorAllLights = allLights && std::string_view(allLights) == "1";

    m_forwardStableCacheAllowed = !switchOff("ENGINE_FORWARD_STABLE_CACHE");
    m_forwardSmoothedRefractionAllowed = !switchOff("ENGINE_FORWARD_SMOOTHED_REFRACTION");
    m_forwardSmoothedDiffuseAllowed = !switchOff("ENGINE_FORWARD_SMOOTHED_DIFFUSE");
    m_forwardOutlierAllowed = !switchOff("ENGINE_FORWARD_OUTLIER");
    const auto switchOn = [](const char* name)
    {
        const char* value = std::getenv(name);
        return value && std::string_view(value) == "1";
    };
    m_forwardThickRefractionForced = switchOn("ENGINE_FORWARD_THICK_REFRACTION");
    m_forwardFrostedDiffuseRayForced = switchOn("ENGINE_FORWARD_FROSTED_DIFFUSE_RAY");
    {
        const char* copies = std::getenv("ENGINE_FORWARD_COPIES");
        const char* mirrorLights = std::getenv("ENGINE_FORWARD_MIRROR_LIGHTS");
        m_forwardMultipleCopiesForced = copies && std::string_view(copies) == "4";
        m_forwardMirrorAllTileLightsForced = mirrorLights && std::string_view(mirrorLights) == "all";
    }

    if(const char* terms = std::getenv("ENGINE_FORWARD_MIRROR_TERMS"))
    {
        const std::string_view value(terms);
        m_forwardMirrorTermsSet = true;
        m_forwardMirrorTermsFlags = value == "cache" ? ForwardTransparencyFlags::MirrorCacheLighting :
            value == "direct" ? ForwardTransparencyFlags::MirrorDirect : value == "nolist" ? ForwardTransparencyFlags::MirrorNoLights : 0u;
        Log::Info(std::string("Forward transparency mirror terms: ") + std::string(value) + ".");
    }

    if(!m_forwardMirrorEnabled || !m_forwardDiffuseRayEnabled || !m_forwardRefractionEnabled)
    {
        Log::Info(std::string("Forward transparency F3 features: mirror ") + (m_forwardMirrorEnabled ? "on" : "off") +
            ", diffuse ray " + (m_forwardDiffuseRayEnabled ? "on" : "off") + ", refraction " +
            (m_forwardRefractionEnabled ? "on" : "off") + ".");
    }

    // Forward transparency F2: option (a), RR's transparency overlay, for the A/B against the default composite (option b).
    // 1: the 6-channel form (colour + RGB opacity); 4: the 4-channel form (premultiplied colour, coverage in its alpha).
    if(const char* layer = std::getenv("ENGINE_RR_TRANSPARENCY_LAYER");
        layer && (std::string_view(layer) == "1" || std::string_view(layer) == "4"))
    {
        m_rrTransparencyLayerEnabled = true;
        m_rrTransparencyLayerFourChannel = std::string_view(layer) == "4";
        Log::Info(std::string("Forward transparency: Ray Reconstruction frames pass transparents as RR's transparency layer, ") +
            (m_rrTransparencyLayerFourChannel ? "4-channel" : "6-channel") + " form (ENGINE_RR_TRANSPARENCY_LAYER=" + layer + ").");
    }

    if(const char* mode = std::getenv("ENGINE_GEOMETRY_CULLING"); mode && *mode)
    {
        const std::string_view value(mode);
        m_geometryCullingMode = value == "off" ? GeometryCullingMode::Off : value == "frustum" ?
            GeometryCullingMode::Frustum : value == "occlusion" ? GeometryCullingMode::Occlusion :
            GeometryCullingMode::Automatic;
    }

    if(const char* minimum = std::getenv("ENGINE_OCCLUSION_MIN_DRAWS"); minimum && *minimum)
    {
        m_occlusionMinimumDraws = static_cast<std::uint32_t>(std::strtoul(minimum, nullptr, 10));
    }
}

void Renderer::RecordGeometryDraws(ID3D12GraphicsCommandList* commandList, const RenderSlotView& slots,
    const CameraConstants& cameraConstants, D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress)
{
    ReadGeometryCullingSettings();
    m_emissionDraws.clear();
    m_layerMapDraws.clear();
    m_vertexColorDraws.clear();
    m_forwardDraws.clear();
    m_pathTracedGlassDraws.clear();
    m_pathTracedGlassFogDepthThisFrame = false;
    m_forwardCullViewProjection = cameraConstants.unjitteredViewProjection;
    const GeometryCullingMode mode = m_geometryCullingModeForTesting.value_or(m_geometryCullingMode);
    m_currentFrameStatistics.geometryCullingMode = static_cast<std::uint32_t>(mode);
    // The occlusion counters read back at the frame's start are kept only when this frame records occlusion culling too
    // (they belong to the frame two back).
    const RendererStatistics readBack = m_currentFrameStatistics;
    m_currentFrameStatistics.occlusionStatisticsSerial = 0;
    m_currentFrameStatistics.occlusionCandidates = 0;
    m_currentFrameStatistics.occlusionFirstPass = 0;
    m_currentFrameStatistics.occlusionSecondPass = 0;

    if(mode == GeometryCullingMode::Off)
    {
        for (std::size_t index = 0; index < slots.Count(); ++index)
        {
            // ECS phase 6 (6d): a slot hidden by the render mask is not drawn. Threads (T13): a Thread Set cell outside
            // the view is not drawn either.
            if(slots.IsRendered(index) && ThreadCellInView(slots, index, cameraConstants.unjitteredViewProjection))
            {
                Draw(commandList, slots, index, cameraConstantsAddress);
            }
        }

        return;
    }

    bool occlusion = mode != GeometryCullingMode::Frustum;

    if(occlusion && !m_geometryCullingAttempted)
    {
        m_geometryCullingAttempted = true;
        m_geometryCulling.Initialize(m_graphicsDevice.GetDevice(), m_shaderLibrary, m_resourceDescriptorHeap);
    }

    occlusion = occlusion && m_geometryCulling.IsInitialized();
    m_geometryPrepared.clear();
    m_geometryPreparedSlots.clear();
    std::uint64_t frustumCulled = 0;

    for (std::size_t index = 0; index < slots.Count(); ++index)
    {
        // ECS phase 6 (6d): a slot hidden by the render mask is not drawn.
        if(!slots.IsRendered(index))
        {
            continue;
        }

        SlotWorldBounds world{};

        if(!SlotInView(slots, index, cameraConstants.unjitteredViewProjection, world))
        {
            ++frustumCulled;
            continue;
        }

        const Mesh* mesh = GetDrawnMesh(slots, index);

        if(!mesh)
        {
            continue;
        }

        const auto& metadata = mesh->GetMetadata();

        for(const auto& submesh : metadata.submeshes)
        {
            const auto& materialSlot = metadata.materialSlots[submesh.materialSlot];
            Material* material = slots.GetSlotMaterial(index, materialSlot.id);
            // Single-range procedural geometry may have provisional GPU counts this frame (Draw keeps the binding's count).
            const auto count = metadata.submeshes.size() == 1 ? UINT_MAX : submesh.indexCount;
            PreparedDraw prepared{};

            if(!material || !PrepareMaterialRange(commandList, slots, index, *material, submesh.firstIndex, count, prepared))
            {
                continue;
            }

            // Only the published indexed geometry becomes an indirect command; everything else (pending displacement
            // versions, non-indexed meshes) is drawn now, before both culled passes, and never culled.
            if(occlusion && prepared.geometry.source == DrawGeometrySource::PublishedMesh && prepared.geometry.indexed)
            {
                m_geometryPrepared.push_back(prepared);
                m_geometryPreparedSlots.push_back({static_cast<std::uint32_t>(index), world});
            }
            else
            {
                IssuePreparedDraw(commandList, prepared, cameraConstantsAddress);
            }
        }
    }

    m_currentFrameStatistics.frustumCulledSlots = frustumCulled;

    const auto drawPreparedDirectly = [&]()
    {
        // In draw class order (opaque, two-sided, masked), each class in slot order.
        for(std::uint8_t drawClass = 0; drawClass < GeometryDrawClassCount; ++drawClass)
        {
            for(const PreparedDraw& prepared : m_geometryPrepared)
            {
                if(prepared.drawClass == drawClass)
                {
                    IssuePreparedDraw(commandList, prepared, cameraConstantsAddress);
                }
            }
        }
    };

    if(m_geometryPrepared.empty())
    {
        return;
    }

    if(mode == GeometryCullingMode::Automatic && m_geometryPrepared.size() < m_occlusionMinimumDraws)
    {
        drawPreparedDirectly();
        return;
    }

    // Buckets: one per pipeline and winding, in draw class order (opaque, two-sided, masked) and in order of first use
    // within a class; candidates keep the slot order inside a bucket. A pipeline belongs to one class only.
    std::vector<GeometryCulling::Bucket> buckets;
    std::vector<std::uint32_t> bucketOf(m_geometryPrepared.size(), 0);

    for(std::uint8_t drawClass = 0; drawClass < GeometryDrawClassCount; ++drawClass)
    {
        for(std::size_t draw = 0; draw < m_geometryPrepared.size(); ++draw)
        {
            const PreparedDraw& prepared = m_geometryPrepared[draw];

            if(prepared.drawClass != drawClass)
            {
                continue;
            }

            auto found = std::find_if(buckets.begin(), buckets.end(), [&](const GeometryCulling::Bucket& bucket)
            {
                return bucket.pipeline == (prepared.meshPipeline ? prepared.meshPipeline : prepared.pipeline) &&
                    bucket.mirrored == prepared.mirrored;
            });

            if(found == buckets.end())
            {
                buckets.push_back({prepared.meshPipeline ? prepared.meshPipeline : prepared.pipeline, prepared.mirrored, 0, 0,
                    prepared.meshPipeline ? GeometryCulling::CommandLayout::Mesh : GeometryCulling::CommandLayout::Geometry});
                found = buckets.end() - 1;
            }

            bucketOf[draw] = static_cast<std::uint32_t>(found - buckets.begin());
            ++found->count;
        }
    }

    if(buckets.size() > GeometryCulling::MaximumBuckets)
    {
        drawPreparedDirectly();
        return;
    }

    std::uint32_t first = 0;

    for(GeometryCulling::Bucket& bucket : buckets)
    {
        bucket.first = first;
        first += bucket.count;
    }

    std::vector<std::uint32_t> next(buckets.size(), 0);
    m_geometryCandidates.resize(m_geometryPrepared.size());
    std::uint64_t triangles = 0;

    for(std::size_t draw = 0; draw < m_geometryPrepared.size(); ++draw)
    {
        const PreparedDraw& prepared = m_geometryPrepared[draw];
        const PreparedSlot& slot = m_geometryPreparedSlots[draw];
        const std::uint32_t bucket = bucketOf[draw];
        GeometryCulling::Candidate& candidate = m_geometryCandidates[buckets[bucket].first + next[bucket]++];
        candidate = {};
        candidate.command.objectConstants[0] = static_cast<std::uint32_t>(prepared.objectConstants);
        candidate.command.objectConstants[1] = static_cast<std::uint32_t>(prepared.objectConstants >> 32);
        candidate.command.vertexBuffer = prepared.geometry.publishedMesh->GetVertexBufferView();
        candidate.command.indexBuffer = prepared.geometry.publishedMesh->GetIndexBufferView();
        std::copy(std::begin(prepared.rootConstants), std::end(prepared.rootConstants), candidate.command.rootConstants);
        candidate.command.draw.IndexCountPerInstance = prepared.rangeCount;
        candidate.command.draw.InstanceCount = 1;
        candidate.command.draw.StartIndexLocation = prepared.firstIndex;
        candidate.slot = slot.slot;
        // Bounds that are missing or not finite: always drawn (first pass), never tested.
        candidate.flags = slot.world.valid ? 0u : GeometryCulling::FlagAlwaysVisible;
        std::copy(std::begin(slot.world.min), std::end(slot.world.min), candidate.boundsMin);
        std::copy(std::begin(slot.world.max), std::end(slot.world.max), candidate.boundsMax);

        if(prepared.meshPipeline)
        {
            constexpr std::uint32_t clustersPerGroup = 32; // TriangleMesh.hlsl
            GeometryCulling::MeshCommand command{};
            std::copy(std::begin(prepared.rootConstants), std::end(prepared.rootConstants), command.rootConstants);
            std::copy(std::begin(candidate.command.objectConstants), std::end(candidate.command.objectConstants),
                command.objectConstants);
            command.draw = {(prepared.clusterCount + clustersPerGroup - 1) / clustersPerGroup, 1, 1};
            std::memcpy(&candidate.command, &command, sizeof(command));
            candidate.flags |= GeometryCulling::FlagMesh;
        }

        triangles += prepared.rangeCount / 3;
    }

    GeometryCulling::FrameInput input{};
    input.candidates = &m_geometryCandidates;
    input.buckets = &buckets;
    input.viewProjection = cameraConstants.viewProjection;
    input.cameraConstants = cameraConstantsAddress;
    input.slotCount = static_cast<std::uint32_t>(slots.Count());
    input.frameSlot = m_frameSlot;
    input.frameSerial = m_gpuProfilerFrameSerial;
    input.triangles = static_cast<std::uint32_t>((std::min)(triangles, std::uint64_t{UINT32_MAX}));

    if(!m_geometryCulling.Record(commandList, m_graphicsDevice.GetDevice(), m_uploadBuffer, m_resourceDescriptorHeap,
        m_gBuffer.GetDepth(), input))
    {
        drawPreparedDirectly();
        return;
    }

    // The candidates count as submitted; how many of them each pass drew is read back two frames later
    // (RendererStatistics::occlusion*).
    m_currentFrameStatistics.geometryDrawCalls += m_geometryCandidates.size();
    m_currentFrameStatistics.submittedTriangles += triangles;
    m_currentFrameStatistics.occlusionCullingActive = true;
    m_currentFrameStatistics.occlusionStatisticsSerial = readBack.occlusionStatisticsSerial;
    m_currentFrameStatistics.occlusionCandidates = readBack.occlusionCandidates;
    m_currentFrameStatistics.occlusionFirstPass = readBack.occlusionFirstPass;
    m_currentFrameStatistics.occlusionSecondPass = readBack.occlusionSecondPass;
}

void Renderer::DrawSelectionMask(
    ID3D12GraphicsCommandList* commandList,
    const RenderSlotView& slots,
    std::size_t renderObjectIndex,
    D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress,
    bool depthPrepass,
    bool depthOnly)
{
    Mesh* const mesh = GetDrawnMesh(slots, renderObjectIndex);

    if (!mesh)
    {
        return;
    }

    const PresentationTransform presentation = slots.GetPresentationTransform(renderObjectIndex);
    ObjectConstants objectConstants{};
    objectConstants.model = presentation.currentModel;

    objectConstants.previousModel = presentation.previousModel;
    objectConstants.normalMatrix = objectConstants.model.Inverse().Transpose();

    const D3D12_GPU_VIRTUAL_ADDRESS objectConstantsAddress = m_uploadBuffer.Allocate(

        &objectConstants, sizeof(ObjectConstants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if (objectConstantsAddress == 0)
    {
        Log::Error("Failed to allocate selection mask object constants.");
        return;
    }

    const bool mirroredWinding = HasMirroredWinding(objectConstants.model);

    if(depthPrepass)
    {
        m_selectionMaskPass.BindDepthPrepass(commandList, mirroredWinding, depthOnly);
    }
    else
    {
        m_selectionMaskPass.Bind(commandList, mirroredWinding);
    }

    commandList->SetGraphicsRootConstantBufferView(0, cameraConstantsAddress);
    commandList->SetGraphicsRootConstantBufferView(1, objectConstantsAddress);

    DrawGeometryBinding geometry{};

    if (!TryResolveDrawGeometryBinding(commandList, *mesh, geometry))
    {
        if (kEnableFrameIntegratedDisplacement && m_displacementCoverage.enabled)
        {
            m_displacementCoverage.failed = true;
        }

        return;
    }

    BindDrawGeometry(commandList, geometry);

    // Masked and two-sided materials: their submeshes draw with the matching variant (alpha test, no culling) so the
    // outline and the overlay depth follow the holes and the back faces; the rest of the mesh as before. A mesh without
    // such materials draws in one call, exactly as it always did.
    const auto& metadata = mesh->GetMetadata();

    const auto submeshVariant = [&](std::size_t submesh, unsigned int& materialIndex)
    {
        return geometry.indexed ? SelectionMaskVariant(slots, renderObjectIndex, submesh, materialIndex) : 0u;
    };

    bool anyVariant = false;

    for(std::size_t submesh = 0; submesh < metadata.submeshes.size() && !anyVariant; ++submesh)
    {
        unsigned int materialIndex = 0u;
        anyVariant = submeshVariant(submesh, materialIndex) != 0u;
    }

    if(!anyVariant)
    {
        if (geometry.indexed)
        {
            commandList->DrawIndexedInstanced(static_cast<UINT>(geometry.indexCount), 1, 0, 0, 0);
        }
        else
        {
            commandList->DrawInstanced(static_cast<UINT>(geometry.vertexCount), 1, 0, 0);
        }

        return;
    }

    for(std::size_t submesh = 0; submesh < metadata.submeshes.size(); ++submesh)
    {
        unsigned int materialIndex = 0u;
        const unsigned int variant = submeshVariant(submesh, materialIndex);

        if(variant == 0u)
        {
            depthPrepass ? m_selectionMaskPass.BindDepthPrepass(commandList, mirroredWinding, depthOnly) :
                m_selectionMaskPass.Bind(commandList, mirroredWinding);
        }
        else
        {
            m_selectionMaskPass.BindVariant(commandList, variant, depthPrepass, mirroredWinding, depthOnly);
        }

        commandList->SetGraphicsRootConstantBufferView(0, cameraConstantsAddress);
        commandList->SetGraphicsRootConstantBufferView(1, objectConstantsAddress);

        if((variant & SelectionMaskPass::VariantMasked) != 0u)
        {
            const std::uint32_t constants[2] = {CurrentMaterialBuffer().GetDescriptorIndex(), materialIndex};
            commandList->SetGraphicsRoot32BitConstants(2, 2, constants, 0);
        }

        // A single range covers the whole published index count (procedural geometry may change it per frame).
        const auto& range = metadata.submeshes[submesh];
        const UINT count = metadata.submeshes.size() == 1 ? static_cast<UINT>(geometry.indexCount) : range.indexCount;
        const UINT first = metadata.submeshes.size() == 1 ? 0u : range.firstIndex;
        commandList->DrawIndexedInstanced(count, 1, first, 0, 0);
    }
}

unsigned int Renderer::SelectionMaskVariant(const RenderSlotView& slots, std::size_t renderObjectIndex,
    std::size_t submesh, unsigned int& materialIndex) const
{
    const auto& metadata = GetDrawnMesh(slots, renderObjectIndex)->GetMetadata();
    const auto& materialSlot = metadata.materialSlots[metadata.submeshes[submesh].materialSlot];
    const Material* material = slots.GetSlotMaterial(renderObjectIndex, materialSlot.id);

    if(!material || material->gpuIndex >= m_materialPublication.desired.size())
    {
        return 0u;
    }

    const GPUMaterial& record = m_materialPublication.desired[material->gpuIndex];
    unsigned int variant = (record.opacityFlags & GpuMaterialOpacityFlags::ModeMask) ==
        static_cast<unsigned int>(MaterialOpacityMode::Masked) ? SelectionMaskPass::VariantMasked : 0u;
    variant |= (record.opacityFlags & GpuMaterialOpacityFlags::TwoSided) != 0u ? SelectionMaskPass::VariantTwoSided : 0u;
    materialIndex = material->gpuIndex;
    return m_selectionMaskPass.HasVariant(variant) ? variant : 0u;
}

// The G-buffer's occlusion culling tested the jittered render-extent depth, whose samples miss gaps the output extent
// shows (leaves), so the overlay depth gets its own two passes: what it showed last frame, then whatever its own pyramid
// cannot hide. The depth is the one drawing every slot in view gives.
void Renderer::RecordOverlayDepthDraws(ID3D12GraphicsCommandList* commandList, const RenderSlotView& slots,
    D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress, const Matrix4& viewProjection, bool depthOnly)
{
    const GeometryCullingMode mode = m_geometryCullingModeForTesting.value_or(m_geometryCullingMode);
    bool occlusion = mode == GeometryCullingMode::Occlusion || mode == GeometryCullingMode::Automatic;

    if(occlusion && !m_overlayCullingAttempted)
    {
        const MemoryCategoryScope memoryScope(MemoryCategory::Editor);
        m_overlayCullingAttempted = true;
        m_overlayCulling.Initialize(m_graphicsDevice.GetDevice(), m_shaderLibrary, m_resourceDescriptorHeap);
    }

    occlusion = occlusion && m_overlayCulling.IsInitialized();

    // Stage 1: the slots in view. Only published indexed geometry becomes an indirect command; the rest is drawn now.
    std::vector<std::pair<std::size_t, SlotWorldBounds>> culledSlots;

    for(std::size_t slot = 0; slot < slots.Count(); ++slot)
    {
        SlotWorldBounds world{};

        if(!SlotInView(slots, slot, viewProjection, world))
        {
            continue;
        }

        const Mesh* mesh = GetDrawnMesh(slots, slot);
        DrawGeometryBinding geometry{};
        const bool indirect = occlusion && mesh && !mesh->GetMetadata().submeshes.empty() &&
            TryResolveDrawGeometryBinding(commandList, *mesh, geometry) &&
            geometry.source == DrawGeometrySource::PublishedMesh && geometry.indexed;

        if(indirect)
        {
            culledSlots.emplace_back(slot, world);
        }
        else
        {
            DrawSelectionMask(commandList, slots, slot, cameraConstantsAddress, true, depthOnly);
        }
    }

    const auto drawDirectly = [&]()
    {
        for(const auto& [slot, world] : culledSlots)
        {
            DrawSelectionMask(commandList, slots, slot, cameraConstantsAddress, true, depthOnly);
        }
    };

    if(mode == GeometryCullingMode::Automatic && culledSlots.size() < m_occlusionMinimumDraws)
    {
        drawDirectly();
        return;
    }

    // Stage 2: the draws, as DrawSelectionMask splits them: one for the whole mesh, or one per submesh where any of its
    // materials is masked or two-sided.
    m_overlayDepthDraws.clear();

    for(const auto& [slot, world] : culledSlots)
    {
        const Mesh* mesh = GetDrawnMesh(slots, slot);
        const auto& submeshes = mesh->GetMetadata().submeshes;
        const SlotTransformCache::Matrices& matrices = m_slotTransforms.Get(slots, slot);
        ObjectConstants objectConstants{};
        objectConstants.model = matrices.model;
        objectConstants.normalMatrix = matrices.normalMatrix;
        objectConstants.previousModel = m_slotTransforms.GetPrevious(slots, slot);

        OverlayDepthDraw draw{};
        draw.slot = static_cast<std::uint32_t>(slot);
        draw.world = world;
        draw.mesh = mesh;
        draw.mirrored = HasMirroredWinding(objectConstants.model);
        draw.objectConstants = m_uploadBuffer.Allocate(&objectConstants, sizeof(ObjectConstants),
            D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

        if(draw.objectConstants == 0)
        {
            Log::Error("Failed to allocate overlay depth object constants.");
            continue;
        }

        bool anyVariant = false;

        for(std::size_t submesh = 0; submesh < submeshes.size() && !anyVariant; ++submesh)
        {
            unsigned int materialIndex = 0u;
            anyVariant = SelectionMaskVariant(slots, slot, submesh, materialIndex) != 0u;
        }

        // A single range covers the whole published index count (procedural geometry may change it per frame).
        const bool perSubmesh = anyVariant && submeshes.size() > 1;
        const std::size_t drawCount = perSubmesh ? submeshes.size() : 1;

        for(std::size_t submesh = 0; submesh < drawCount; ++submesh)
        {
            unsigned int materialIndex = 0u;
            draw.variant = anyVariant ? SelectionMaskVariant(slots, slot, submesh, materialIndex) : 0u;
            draw.materialConstants[0] = CurrentMaterialBuffer().GetDescriptorIndex();
            draw.materialConstants[1] = materialIndex;
            draw.firstIndex = perSubmesh ? submeshes[submesh].firstIndex : 0u;
            draw.indexCount = perSubmesh ? submeshes[submesh].indexCount : static_cast<unsigned int>(mesh->GetIndexCount());
            m_overlayDepthDraws.push_back(draw);
        }
    }

    if(m_overlayDepthDraws.empty())
    {
        return;
    }

    // Stage 3: one bucket per pipeline variant and winding, the unmasked ones first (they cover the most depth).
    constexpr unsigned int variantOrder[SelectionMaskPass::VariantCount] = {0u, SelectionMaskPass::VariantTwoSided,
        SelectionMaskPass::VariantMasked, SelectionMaskPass::VariantMasked | SelectionMaskPass::VariantTwoSided};
    std::vector<GeometryCulling::Bucket> buckets;
    m_overlayCandidates.clear();

    for(const unsigned int variant : variantOrder)
    {
        const bool masked = (variant & SelectionMaskPass::VariantMasked) != 0u;

        for(const bool mirrored : {false, true})
        {
            GeometryCulling::Bucket bucket{};
            bucket.pipeline = &m_selectionMaskPass.DepthPrepassPipeline(variant, depthOnly);
            bucket.mirrored = mirrored;
            bucket.first = static_cast<std::uint32_t>(m_overlayCandidates.size());
            bucket.layout = masked ? GeometryCulling::CommandLayout::DepthMasked : GeometryCulling::CommandLayout::Depth;

            for(const OverlayDepthDraw& draw : m_overlayDepthDraws)
            {
                if(draw.variant != variant || draw.mirrored != mirrored)
                {
                    continue;
                }

                D3D12_DRAW_INDEXED_ARGUMENTS arguments{};
                arguments.IndexCountPerInstance = draw.indexCount;
                arguments.InstanceCount = 1;
                arguments.StartIndexLocation = draw.firstIndex;

                GeometryCulling::Candidate candidate{};
                GeometryCulling::SetDepthCommand(candidate, draw.mesh->GetVertexBufferView(),
                    draw.mesh->GetIndexBufferView(), draw.objectConstants, masked ? draw.materialConstants : nullptr,
                    arguments);
                candidate.slot = draw.slot;
                // Bounds that are missing or not finite: always drawn, never tested.
                candidate.flags = draw.world.valid ? 0u : GeometryCulling::FlagAlwaysVisible;
                std::copy(std::begin(draw.world.min), std::end(draw.world.min), candidate.boundsMin);
                std::copy(std::begin(draw.world.max), std::end(draw.world.max), candidate.boundsMax);
                m_overlayCandidates.push_back(candidate);
            }

            bucket.count = static_cast<std::uint32_t>(m_overlayCandidates.size()) - bucket.first;

            if(bucket.count != 0)
            {
                buckets.push_back(bucket);
            }
        }
    }

    // Stage 4: both culled passes.
    GeometryCulling::FrameInput input{};
    input.candidates = &m_overlayCandidates;
    input.buckets = &buckets;
    input.viewProjection = viewProjection;
    input.cameraConstants = cameraConstantsAddress;
    input.cameraRootParameter = 0;
    input.slotCount = static_cast<std::uint32_t>(slots.Count());
    input.frameSlot = m_frameSlot;
    input.frameSerial = m_gpuProfilerFrameSerial;

    if(!m_overlayCulling.Record(commandList, m_graphicsDevice.GetDevice(), m_uploadBuffer, m_resourceDescriptorHeap,
        m_overlayDepth, input))
    {
        drawDirectly();
    }
}

// --------------
// Geometry pass
// --------------
void Renderer::BeginGeometryPass(ID3D12GraphicsCommandList* commandList)
{
    RenderTarget& albedo = m_gBuffer.GetMaterial();
    RenderTarget& normal = m_gBuffer.GetSurface();
    RenderTarget& motion = m_gBuffer.GetMotion();

    RenderTarget& geometricNormal = m_gBuffer.GetGeometricNormal();

    DepthBuffer& depth = m_gBuffer.GetDepth();

    albedo.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
    normal.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);

    motion.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);

    geometricNormal.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
    depth.Transition(commandList, D3D12_RESOURCE_STATE_DEPTH_WRITE);

    const float albedoClearColor[] = {1.0f, 0.0f, 1.0f, 1.0f};

    const float normalClearColor[] = {0.0f, 1.0f, 0.0f, 1.0f};

    const float motionClearColor[] = {0.0f, 0.0f, 0.0f, 0.0f};

    const float geometricNormalClearColor[] = {0.0f, 1.0f, 0.0f, 0.0f};

    D3D12_CPU_DESCRIPTOR_HANDLE renderTargets[] = {albedo.GetRTV(), normal.GetRTV(), motion.GetRTV(),
                                                   geometricNormal.GetRTV(), m_gBuffer.GetIdentity().GetRTV()};

    commandList->ClearRenderTargetView(renderTargets[0], albedoClearColor, 0, nullptr);
    commandList->ClearRenderTargetView(renderTargets[1], normalClearColor, 0, nullptr);

    commandList->ClearRenderTargetView(renderTargets[2], motionClearColor, 0, nullptr);
    commandList->ClearRenderTargetView(renderTargets[3], geometricNormalClearColor, 0, nullptr);

    // Raster identity background is (0, 0): exact for an integer target, unlike an all-ones float clear.
    const float backgroundIdentity[] = {0.0f, 0.0f, 0.0f, 0.0f};
    m_gBuffer.GetIdentity().Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
    commandList->ClearRenderTargetView(renderTargets[4], backgroundIdentity, 0, nullptr);

    commandList->ClearDepthStencilView(depth.GetDSV(), D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

    D3D12_CPU_DESCRIPTOR_HANDLE dsv = depth.GetDSV();

    commandList->OMSetRenderTargets(5, renderTargets, FALSE, &dsv);
}

void Renderer::EndGeometryPass(ID3D12GraphicsCommandList* commandList)
{
    constexpr D3D12_RESOURCE_STATES shaderReadState =

        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    m_gBuffer.GetMaterial().Transition(commandList, shaderReadState);

    m_gBuffer.GetIdentity().Transition(commandList, shaderReadState);

    m_gBuffer.GetSurface().Transition(commandList, shaderReadState);
    m_gBuffer.GetMotion().Transition(commandList, shaderReadState);
    m_gBuffer.GetGeometricNormal().Transition(commandList, shaderReadState);

    m_gBuffer.GetDepth().Transition(commandList, shaderReadState);
}

void Renderer::RecordPathTracedGlassDraws(ID3D12GraphicsCommandList* commandList,
    D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress)
{
    m_pathTracedGlassFogDepthThisFrame = false;

    if(m_pathTracedGlassDraws.empty())
    {
        return;
    }

    DepthBuffer& depth = m_gBuffer.GetDepth();

    if(!m_pathTracedGlassFogDepth.GetResource())
    {
        // Scoped to creation only, so the per-frame path pays nothing for attribution.
        const MemoryCategoryScope memoryScope(MemoryCategory::CoreRenderer);

        if(!m_pathTracedGlassFogDepth.Initialize(m_graphicsDevice.GetDevice(), depth.GetWidth(), depth.GetHeight(),
            m_dsvDescriptorHeap, m_resourceDescriptorHeap))
        {
            m_pathTracedGlassFogDepth.Shutdown();
        }
    }

    // Without the copy (creation failed) the fog reads the G-buffer depth, as before phase 3.
    if(m_pathTracedGlassFogDepth.GetResource() && m_pathTracedGlassFogDepth.GetWidth() == depth.GetWidth() &&
        m_pathTracedGlassFogDepth.GetHeight() == depth.GetHeight())
    {
        depth.Transition(commandList, D3D12_RESOURCE_STATE_COPY_SOURCE);
        m_pathTracedGlassFogDepth.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
        commandList->CopyResource(m_pathTracedGlassFogDepth.GetResource(), depth.GetResource());
        m_pathTracedGlassFogDepth.Transition(commandList,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        depth.Transition(commandList, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        m_pathTracedGlassFogDepthThisFrame = true;
    }

    // BeginGeometryPass's targets again (the copy changed the depth's state, not the bindings; restated for clarity).
    const D3D12_CPU_DESCRIPTOR_HANDLE renderTargets[] = {m_gBuffer.GetMaterial().GetRTV(), m_gBuffer.GetSurface().GetRTV(),
        m_gBuffer.GetMotion().GetRTV(), m_gBuffer.GetGeometricNormal().GetRTV(), m_gBuffer.GetIdentity().GetRTV()};
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv = depth.GetDSV();
    commandList->OMSetRenderTargets(5, renderTargets, FALSE, &dsv);

    for(const PreparedDraw& prepared : m_pathTracedGlassDraws)
    {
        IssuePreparedDraw(commandList, prepared, cameraConstantsAddress);
    }
}

bool Renderer::InitializeEmissionPipelines()
{
    const Shader* vertexShader = m_shaderLibrary.Load({"Triangle.hlsl", "VSMain", ShaderStage::Vertex});
    const Shader* pixelShader = m_shaderLibrary.Load({"Triangle.hlsl", "PSEmission", ShaderStage::Pixel});
    const Shader* compositeVertexShader = m_shaderLibrary.Load({"EmissionComposite.hlsl", "VSComposite", ShaderStage::Vertex});
    const Shader* compositePixelShader = m_shaderLibrary.Load({"EmissionComposite.hlsl", "PSComposite", ShaderStage::Pixel});

    if(!vertexShader || !pixelShader || !compositeVertexShader || !compositePixelShader)
    {
        return false;
    }

    const VertexLayout vertexLayout = CreatePackedVertexLayout();

    for(unsigned int twoSided = 0u; twoSided < 2u; ++twoSided)
    {
        PipelineDescription description{};
        description.vertexShader = vertexShader;
        description.pixelShader = pixelShader;
        description.vertexLayout = &vertexLayout;
        description.sampler = MaterialSamplerDescription();
        description.renderTargets.count = 1;
        description.renderTargets.formats[0] = DXGI_FORMAT_R11G11B10_FLOAT;
        // The G-buffer draw's root arguments (InitializeGeometryVariantPipeline), then the identity target's SRV (b3).
        description.rootParameters.push_back({RootParameterType::Constants, 0, 11, D3D12_SHADER_VISIBILITY_ALL});
        description.rootParameters.push_back({RootParameterType::ConstantBuffer, 1, 0, D3D12_SHADER_VISIBILITY_ALL});
        description.rootParameters.push_back({RootParameterType::ConstantBuffer, 2, 0, D3D12_SHADER_VISIBILITY_ALL});
        description.rootParameters.push_back({RootParameterType::Constants, 3, 2, D3D12_SHADER_VISIBILITY_PIXEL});
        description.depthEnabled = true;
        description.depthFormat = DXGI_FORMAT_D32_FLOAT;
        description.depthComparison = D3D12_COMPARISON_FUNC_LESS_EQUAL;
        description.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        description.mirroredWindingVariant = true;
        description.cullMode = twoSided != 0u ? D3D12_CULL_MODE_NONE : D3D12_CULL_MODE_BACK;

        if(!m_emissionPipelines[twoSided].Initialize(m_graphicsDevice.GetDevice(), description))
        {
            return false;
        }
    }

    // scene x 1 + emission (transmittanceBlend with alpha 1).
    PipelineDescription composite{};
    composite.vertexShader = compositeVertexShader;
    composite.pixelShader = compositePixelShader;
    composite.renderTargets.count = 1;
    composite.renderTargets.formats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    composite.transmittanceBlend = true;
    composite.rootParameters.push_back({RootParameterType::Constants, 0, 1, D3D12_SHADER_VISIBILITY_PIXEL});
    return m_emissionCompositePipeline.Initialize(m_graphicsDevice.GetDevice(), composite);
}

// Forward transparency F0 (decision N2): after EndGeometryPass, which left the identity target readable; the depth is
// read-only meanwhile. Returns whether m_emissionTarget holds this frame's emission.
bool Renderer::RecordEmissionPass(ID3D12GraphicsCommandList* commandList, D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress)
{
    if(m_emissionDraws.empty())
    {
        return false;
    }

    if(!m_emissionPipelinesAttempted)
    {
        m_emissionPipelinesAttempted = true;

        if(!InitializeEmissionPipelines())
        {
            Log::Error("The emissive pass's pipelines are unavailable; emission is not drawn.");
        }
    }

    if(!m_emissionCompositePipeline.IsInitialized())
    {
        return false;
    }

    // Created on the first emissive frame; a resize releases it (the GPU is idle there), so its size is the scene's.
    if(!m_emissionTarget.GetResource() && !m_emissionTarget.Initialize(m_graphicsDevice.GetDevice(), m_sceneWidth,
        m_sceneHeight, DXGI_FORMAT_R11G11B10_FLOAT, m_rtvDescriptorHeap, m_resourceDescriptorHeap))
    {
        Log::Error("Failed to create the emission target.");
        m_emissionTarget.Shutdown();
        return false;
    }

    if(m_emissionTarget.GetWidth() != m_sceneWidth || m_emissionTarget.GetHeight() != m_sceneHeight)
    {
        return false;
    }

    constexpr D3D12_RESOURCE_STATES shaderReadState =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    MarkDredStage(commandList, L"Frame: emission");
    DepthBuffer& depth = m_gBuffer.GetDepth();
    m_emissionTarget.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
    depth.Transition(commandList, D3D12_RESOURCE_STATE_DEPTH_READ | shaderReadState);

    const float clearColor[] = {0.0f, 0.0f, 0.0f, 1.0f};
    const D3D12_CPU_DESCRIPTOR_HANDLE renderTarget = m_emissionTarget.GetRTV();
    const D3D12_CPU_DESCRIPTOR_HANDLE depthView = depth.GetReadOnlyDSV();
    commandList->ClearRenderTargetView(renderTarget, clearColor, 0, nullptr);
    commandList->OMSetRenderTargets(1, &renderTarget, FALSE, &depthView);
    const std::uint32_t emissionConstants[2] = {m_gBuffer.GetIdentity().GetSRVIndex(),
        std::bit_cast<std::uint32_t>(m_emissionRenderScale)};

    for(const EmissionDraw& draw : m_emissionDraws)
    {
        const PreparedDraw& prepared = draw.prepared;
        m_emissionPipelines[draw.twoSided ? 1 : 0].Bind(commandList, prepared.mirrored);
        commandList->SetGraphicsRoot32BitConstants(0, GeometryCulling::MaterialRootConstants, prepared.rootConstants, 0);
        commandList->SetGraphicsRootConstantBufferView(1, cameraConstantsAddress);
        commandList->SetGraphicsRootConstantBufferView(2, prepared.objectConstants);
        commandList->SetGraphicsRoot32BitConstants(3, 2, emissionConstants, 0);
        BindDrawGeometry(commandList, prepared.geometry);

        if(prepared.geometry.indexed)
        {
            commandList->DrawIndexedInstanced(prepared.rangeCount, 1, prepared.firstIndex, 0, 0);
        }
        else
        {
            commandList->DrawInstanced(prepared.rangeCount, 1, prepared.firstIndex, 0);
        }
    }

    m_emissionTarget.Transition(commandList, shaderReadState);
    depth.Transition(commandList, shaderReadState);
    return true;
}

bool Renderer::InitializeRedrawPipelines(const char* pixelEntryPoint, DXGI_FORMAT format, Pipeline (&pipelines)[2])
{
    const Shader* vertexShader = m_shaderLibrary.Load({"Triangle.hlsl", "VSMain", ShaderStage::Vertex});
    const Shader* pixelShader = m_shaderLibrary.Load({"Triangle.hlsl", pixelEntryPoint, ShaderStage::Pixel});

    if(!vertexShader || !pixelShader)
    {
        return false;
    }

    const VertexLayout vertexLayout = CreatePackedVertexLayout();

    for(unsigned int twoSided = 0u; twoSided < 2u; ++twoSided)
    {
        PipelineDescription description{};
        description.vertexShader = vertexShader;
        description.pixelShader = pixelShader;
        description.vertexLayout = &vertexLayout;
        description.sampler = MaterialSamplerDescription();
        description.renderTargets.count = 1;
        description.renderTargets.formats[0] = format;
        // The emissive pass's root arguments and depth test (InitializeEmissionPipelines).
        description.rootParameters.push_back({RootParameterType::Constants, 0, 11, D3D12_SHADER_VISIBILITY_ALL});
        description.rootParameters.push_back({RootParameterType::ConstantBuffer, 1, 0, D3D12_SHADER_VISIBILITY_ALL});
        description.rootParameters.push_back({RootParameterType::ConstantBuffer, 2, 0, D3D12_SHADER_VISIBILITY_ALL});
        description.rootParameters.push_back({RootParameterType::Constants, 3, 2, D3D12_SHADER_VISIBILITY_PIXEL});
        description.depthEnabled = true;
        description.depthFormat = DXGI_FORMAT_D32_FLOAT;
        description.depthComparison = D3D12_COMPARISON_FUNC_LESS_EQUAL;
        description.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        description.mirroredWindingVariant = true;
        description.cullMode = twoSided != 0u ? D3D12_CULL_MODE_NONE : D3D12_CULL_MODE_BACK;

        if(!pipelines[twoSided].Initialize(m_graphicsDevice.GetDevice(), description))
        {
            return false;
        }
    }

    return true;
}

// The target at the scene's size. A resize releases it (the GPU is idle there).
bool Renderer::EnsureLayerMapTarget()
{
    if(!m_layerMapTarget.GetResource())
    {
        // The UAV is the PSR replacement pass's, which stores its replacements' texture coordinates.
        if(!m_layerMapTarget.Initialize(m_graphicsDevice.GetDevice(), m_sceneWidth, m_sceneHeight,
            DXGI_FORMAT_R16G16B16A16_UNORM, m_rtvDescriptorHeap, m_resourceDescriptorHeap, {0.0f, 0.0f, 0.0f, 0.0f},
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) || !m_layerMapTarget.CreateUAV(m_graphicsDevice.GetDevice()))
        {
            Log::Error("Failed to create the layer map UV target.");
            m_layerMapTarget.Shutdown();
            return false;
        }

        m_layerMapTarget.GetResource()->SetName(L"Layer Map UV");
    }

    return m_layerMapTarget.GetWidth() == m_sceneWidth && m_layerMapTarget.GetHeight() == m_sceneHeight;
}

// Layer maps: after EndGeometryPass, as the emissive pass. Returns whether m_layerMapTarget holds this frame's coordinates.
bool Renderer::RecordLayerMapPass(ID3D12GraphicsCommandList* commandList, D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress)
{
    if(m_layerMapDraws.empty())
    {
        return false;
    }

    if(!m_layerMapPipelinesAttempted)
    {
        m_layerMapPipelinesAttempted = true;

        if(!InitializeRedrawPipelines("PSLayerMapUV", DXGI_FORMAT_R16G16B16A16_UNORM, m_layerMapPipelines))
        {
            Log::Error("The layer map pass's pipelines are unavailable; visible surfaces ignore their layer maps.");
        }
    }

    if(!m_layerMapPipelines[0].IsInitialized() || !m_layerMapPipelines[1].IsInitialized() || !EnsureLayerMapTarget())
    {
        return false;
    }

    MarkDredStage(commandList, L"Frame: layer maps");
    RecordRedraws(commandList, cameraConstantsAddress, m_layerMapDraws, m_layerMapPipelines, m_layerMapTarget,
        {0.0f, 0.0f, 0.0f, 0.0f});
    return true;
}

// Vertex colours: after EndGeometryPass, as the layer map pass. Returns the target's SRV index, or UINT_MAX without one.
unsigned int Renderer::RecordVertexColorPass(ID3D12GraphicsCommandList* commandList,
    D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress)
{
    if(m_vertexColorDraws.empty())
    {
        return UINT_MAX;
    }

    constexpr DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM;
    constexpr std::array<float, 4> white{1.0f, 1.0f, 1.0f, 1.0f};

    if(!m_vertexColorPipelinesAttempted)
    {
        m_vertexColorPipelinesAttempted = true;

        if(!InitializeRedrawPipelines("PSVertexColor", format, m_vertexColorPipelines))
        {
            Log::Error("The vertex colour pass's pipelines are unavailable; visible surfaces ignore their coat, fuzz and "
                "specular vertex colours.");
        }
    }

    if(!m_vertexColorPipelines[0].IsInitialized() || !m_vertexColorPipelines[1].IsInitialized())
    {
        return UINT_MAX;
    }

    // A resize releases the target (the GPU is idle there). The UAV is the PSR replacement pass's.
    if(!m_vertexColorTarget.GetResource())
    {
        if(!m_vertexColorTarget.Initialize(m_graphicsDevice.GetDevice(), m_sceneWidth, m_sceneHeight, format,
            m_rtvDescriptorHeap, m_resourceDescriptorHeap, white, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
            !m_vertexColorTarget.CreateUAV(m_graphicsDevice.GetDevice()))
        {
            Log::Error("Failed to create the vertex colour target.");
            m_vertexColorTarget.Shutdown();
            return UINT_MAX;
        }

        m_vertexColorTarget.GetResource()->SetName(L"Vertex Color");
    }

    if(m_vertexColorTarget.GetWidth() != m_sceneWidth || m_vertexColorTarget.GetHeight() != m_sceneHeight)
    {
        return UINT_MAX;
    }

    MarkDredStage(commandList, L"Frame: vertex colours");
    RecordRedraws(commandList, cameraConstantsAddress, m_vertexColorDraws, m_vertexColorPipelines, m_vertexColorTarget, white);
    return m_vertexColorTarget.GetSRVIndex();
}

// G-buffer draws drawn again into a target of their own, which is left readable.
void Renderer::RecordRedraws(ID3D12GraphicsCommandList* commandList, D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress,
    const std::vector<EmissionDraw>& draws, Pipeline (&pipelines)[2], RenderTarget& target,
    const std::array<float, 4>& clearColor)
{
    constexpr D3D12_RESOURCE_STATES shaderReadState =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    DepthBuffer& depth = m_gBuffer.GetDepth();
    target.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
    depth.Transition(commandList, D3D12_RESOURCE_STATE_DEPTH_READ | shaderReadState);

    const D3D12_CPU_DESCRIPTOR_HANDLE renderTarget = target.GetRTV();
    const D3D12_CPU_DESCRIPTOR_HANDLE depthView = depth.GetReadOnlyDSV();
    commandList->ClearRenderTargetView(renderTarget, clearColor.data(), 0, nullptr);
    commandList->OMSetRenderTargets(1, &renderTarget, FALSE, &depthView);
    // PSEmission's constants: the identity target's SRV (the emission scale is unused).
    const std::uint32_t constants[2] = {m_gBuffer.GetIdentity().GetSRVIndex(), 0u};

    for(const EmissionDraw& draw : draws)
    {
        const PreparedDraw& prepared = draw.prepared;
        pipelines[draw.twoSided ? 1 : 0].Bind(commandList, prepared.mirrored);
        commandList->SetGraphicsRoot32BitConstants(0, GeometryCulling::MaterialRootConstants, prepared.rootConstants, 0);
        commandList->SetGraphicsRootConstantBufferView(1, cameraConstantsAddress);
        commandList->SetGraphicsRootConstantBufferView(2, prepared.objectConstants);
        commandList->SetGraphicsRoot32BitConstants(3, 2, constants, 0);
        BindDrawGeometry(commandList, prepared.geometry);

        if(prepared.geometry.indexed)
        {
            commandList->DrawIndexedInstanced(prepared.rangeCount, 1, prepared.firstIndex, 0, 0);
        }
        else
        {
            commandList->DrawInstanced(prepared.rangeCount, 1, prepared.firstIndex, 0);
        }
    }

    target.Transition(commandList, shaderReadState);
    depth.Transition(commandList, shaderReadState);
}

unsigned int Renderer::LayerMapUVIndex() const
{
    return m_layerMapsThisFrame ? m_layerMapTarget.GetSRVIndex() : UINT_MAX;
}

// Forward transparency F0: m_emissionTarget added into m_sceneColor (render resolution), before exposure metering.
void Renderer::RecordEmissionComposite(ID3D12GraphicsCommandList* commandList)
{
    MarkDredStage(commandList, L"Frame: emission composite");
    m_sceneColor.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
    m_emissionTarget.Transition(commandList,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    D3D12_VIEWPORT viewport{};
    viewport.Width = static_cast<float>(m_sceneWidth);
    viewport.Height = static_cast<float>(m_sceneHeight);
    viewport.MaxDepth = 1.0f;
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(m_sceneWidth), static_cast<LONG>(m_sceneHeight)};
    commandList->RSSetViewports(1, &viewport);
    commandList->RSSetScissorRects(1, &scissor);

    const D3D12_CPU_DESCRIPTOR_HANDLE renderTarget = m_sceneColor.GetRTV();
    commandList->OMSetRenderTargets(1, &renderTarget, FALSE, nullptr);
    m_emissionCompositePipeline.Bind(commandList);
    const std::uint32_t emissionIndex = m_emissionTarget.GetSRVIndex();
    commandList->SetGraphicsRoot32BitConstants(0, 1, &emissionIndex, 0);
    commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    commandList->DrawInstanced(3, 1, 0, 0);
}

// Forward transparency F1 (decision D8): the frame's forward draws, render order first (ascending), then back to front by the
// distance to their bounds' centre (ties keep the slot order). A two-sided material draws its back faces, then its front
// faces. The depth is read-only: transparents neither write depth nor occlude one another.
// F2: a recording draws one set of the list (BeforeUpscaling / AfterUpscaling on reconstructed frames, All otherwise). After the
// light draws, the same draws again write RR's transparency-layer opacity and motion (layerOpacity), or the front layer's motion
// into DLSS's motion vectors (motionDraws).
bool Renderer::HasForwardDraws(ForwardDrawSet set) const
{
    return std::any_of(m_forwardDraws.begin(), m_forwardDraws.end(), [set](const ForwardDraw& draw)
    {
        return set == ForwardDrawSet::All || draw.afterUpscaling == (set == ForwardDrawSet::AfterUpscaling);
    });
}

bool Renderer::RecordForwardTransparency(ID3D12GraphicsCommandList* commandList, const ForwardRecording& recording,
    const ForwardTransparencyConstants& constants, D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress)
{
    if(!recording.color || !recording.depth || !HasForwardDraws(recording.set))
    {
        return false;
    }

    if(!m_forwardTransparencyAttempted)
    {
        m_forwardTransparencyAttempted = true;

        // F3: the SHARC twin only where NVIDIA's headers are deployed (a packaged game: where the cook included it).
        const bool sharc = NvidiaSharcCapabilityFailure().empty() && (!m_shaderLibrary.IsPackaged() ||
            m_shaderLibrary.HasPackagedShader("ForwardTransparencySharc.hlsl", "PSForward", ShaderStage::Pixel));

        if(!m_forwardTransparencyPass.Initialize(m_graphicsDevice.GetDevice(), m_shaderLibrary, DXGI_FORMAT_R16G16B16A16_FLOAT,
            sharc))
        {
            Log::Error("The forward transparency pass's pipelines are unavailable; transparent materials are not drawn.");
        }
    }

    if(!m_forwardTransparencyPass.IsInitialized())
    {
        return false;
    }

    for(ForwardDraw& draw : m_forwardDraws)
    {
        const float offset[3] = {draw.centre[0] - constants.cameraPosition[0], draw.centre[1] - constants.cameraPosition[1],
            draw.centre[2] - constants.cameraPosition[2]};
        draw.distanceSquared = offset[0] * offset[0] + offset[1] * offset[1] + offset[2] * offset[2];
    }

    std::stable_sort(m_forwardDraws.begin(), m_forwardDraws.end(), [](const ForwardDraw& a, const ForwardDraw& b)
    {
        if(a.renderOrder != b.renderOrder)
        {
            return a.renderOrder < b.renderOrder;
        }

        return a.distanceSquared > b.distanceSquared;
    });

    RenderTarget& color = *recording.color;
    DepthBuffer& depth = *recording.depth;
    MarkDredStage(commandList, L"Frame: forward transparency");
    const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(color.GetWidth()), static_cast<float>(color.GetHeight()), 0.0f, 1.0f};
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(color.GetWidth()), static_cast<LONG>(color.GetHeight())};
    ID3D12DescriptorHeap* heaps[] = {m_resourceDescriptorHeap.GetHeap()};
    commandList->SetDescriptorHeaps(1, heaps);
    ForwardTransparencyConstants passConstants = constants;

    const auto inSet = [&](const ForwardDraw& draw)
    {
        return recording.set == ForwardDrawSet::All || draw.afterUpscaling == (recording.set == ForwardDrawSet::AfterUpscaling);
    };

    // Josh 21:58Z: thick glass without screen refraction refracts only with "Glass refraction: all thick glass".
    const auto refracts = [&](const ForwardDraw& draw) { return draw.refracts || (draw.thickGlass && recording.thickRefraction); };

    // F3: thick and frosted glass read a copy of the colour behind them, and its blurred levels (only when one is drawn). The copy
    // is taken in the light draws, just before a refracting draw, so the transparents already drawn behind it are in it.
    const bool refraction = recording.refraction &&
        std::any_of(m_forwardDraws.begin(), m_forwardDraws.end(), [&](const ForwardDraw& draw) { return inSet(draw) && refracts(draw); }) &&
        EnsureForwardSceneColor(color.GetWidth(), color.GetHeight());

    if(refraction)
    {
        passConstants.sceneColorLevels = ForwardTransparencyPass::SceneColorLevels;

        for(unsigned int level = 0; level < ForwardTransparencyPass::SceneColorLevels; ++level)
        {
            passConstants.sceneColorIndices[level] = m_forwardSceneColor[level].GetDescriptorIndex();
        }
    }
    else
    {
        passConstants.flags &= ~ForwardTransparencyFlags::Refraction;
    }

    // Glass noise (option a): the smoothed background refraction reads (CSForwardRefractionHistory), from the frame's G-buffer motion.
    const RenderTarget* const engineMotion = m_upscalerInputs.prepared ? m_upscalerInputs.engineMotion : nullptr;
    const bool smoothedRefraction = refraction && recording.smoothedRefraction && engineMotion &&
        engineMotion->GetWidth() == color.GetWidth() && engineMotion->GetHeight() == color.GetHeight() &&
        color.GetFormat() == DXGI_FORMAT_R16G16B16A16_FLOAT && EnsureForwardRefractionHistory(color.GetWidth(), color.GetHeight());

    // F3: the front-layer depth, for the rays only the nearest transparent traces (and, glass noise, where the smoothed background
    // goes).
    bool frontDepth = (recording.frontDepth && (passConstants.flags & (ForwardTransparencyFlags::Mirror |
        ForwardTransparencyFlags::DiffuseRay)) != 0u) || smoothedRefraction;

    if(frontDepth && (m_forwardFrontDepth.GetWidth() != color.GetWidth() || m_forwardFrontDepth.GetHeight() != color.GetHeight()))
    {
        frontDepth = false;

        if(!m_forwardFrontDepth.GetResource())
        {
            const MemoryCategoryScope memoryScope(MemoryCategory::CoreRenderer);
            const std::array<float, 4> cleared = {1.0f, 1.0f, 1.0f, 1.0f};
            frontDepth = m_forwardFrontDepth.Initialize(m_graphicsDevice.GetDevice(), color.GetWidth(), color.GetHeight(),
                ForwardTransparencyPass::FrontDepthFormat, m_rtvDescriptorHeap, m_resourceDescriptorHeap, cleared);

            if(!frontDepth)
            {
                Log::Error("Failed to create the forward front-layer depth; transparent glass traces no rays.");
                m_forwardFrontDepth.Shutdown();
            }
        }
    }

    if(frontDepth)
    {
        passConstants.flags |= ForwardTransparencyFlags::FrontDepth;
        passConstants.frontDepthIndex = m_forwardFrontDepth.GetSRVIndex();
    }
    else
    {
        passConstants.flags &= ~(ForwardTransparencyFlags::FrontDepth | ForwardTransparencyFlags::Mirror |
            ForwardTransparencyFlags::DiffuseRay);
    }

    // Glass noise: the front layer's diffuse irradiance as a per-pixel running mean (ForwardDiffuseHistory); the fragments read the
    // previous history and write the other one, so both are transitioned here, before the draws.
    const bool smoothedDiffuse = frontDepth && recording.smoothedDiffuse &&
        (passConstants.flags & ForwardTransparencyFlags::DiffuseRay) != 0u &&
        EnsureForwardDiffuseHistory(color.GetWidth(), color.GetHeight());

    if(smoothedDiffuse)
    {
        constexpr D3D12_RESOURCE_STATES shaderReadState =
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const std::uint32_t previous = m_forwardDiffuseHistoryIndex;
        const std::uint32_t next = previous ^ 1u;
        m_forwardDiffuseColor[previous].Transition(commandList, shaderReadState);
        m_forwardDiffusePosition[previous].Transition(commandList, shaderReadState);
        m_forwardDiffuseExcess[previous].Transition(commandList, shaderReadState);
        m_forwardDiffuseColor[next].Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m_forwardDiffusePosition[next].Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m_forwardDiffuseExcess[next].Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        passConstants.flags |= ForwardTransparencyFlags::DiffuseSmoothed;
        passConstants.diffusePreviousColorIndex = m_forwardDiffuseColor[previous].GetDescriptorIndex();
        passConstants.diffusePreviousPositionIndex = m_forwardDiffusePosition[previous].GetDescriptorIndex();
        passConstants.diffuseColorUAV = m_forwardDiffuseColor[next].GetUAVIndex();
        passConstants.diffusePositionUAV = m_forwardDiffusePosition[next].GetUAVIndex();
        passConstants.diffusePreviousExcessIndex = m_forwardDiffuseExcess[previous].GetDescriptorIndex();
        passConstants.diffuseExcessUAV = m_forwardDiffuseExcess[next].GetUAVIndex();
        // The fragments write it in this recording's light draws; the next frame reads it.
        m_forwardDiffuseHistoryIndex = next;
    }
    else
    {
        passConstants.flags &= ~ForwardTransparencyFlags::DiffuseSmoothed;
    }

    if(!m_forwardTransparencyPass.Begin(commandList, m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, m_uploadBuffer, color,
        depth, passConstants, cameraConstantsAddress, m_rayTracingScene.GetTopLevel().GetGPUAddress(), recording.tileCapacity))
    {
        return false;
    }

    commandList->RSSetViewports(1, &viewport);
    commandList->RSSetScissorRects(1, &scissor);
    commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    // F3: a refracting light draw copies the colour first (takeCopy) so the glass drawn behind it shows through it; at most
    // ForwardSceneColorCopyLimit copies a recording, chosen below (copy budget). Glass cost (Josh 2026-12-06): one by default, as
    // Unreal and Unity HDRP take (glass drawn after it is missing behind refracting glass); up to 4 with Debug "up to 4 copies".
    const unsigned int ForwardSceneColorCopyLimit = recording.sceneColorCopyLimit > 1u ? 4u : 1u;
    unsigned int sceneColorCopies = 0;
    std::vector<std::uint8_t> takeCopy(m_forwardDraws.size(), 0u);
    // Set once the smoothed background is built this recording: the copies then select it (see copySceneColor).
    bool smoothedBackgroundLive = false;

    // Transparency perf: each copy (and its blurred levels) covers only what the refracting draws that read it can read: the union
    // of their screen rectangles (bounds grown by the farthest a refracted ray exits, 5 thicknesses), grown by the blur levels' reach
    // and the band their downsample leaves stale at the region's edge, in multiples of the coarsest level's texel. Elsewhere the
    // copy keeps older pixels that no draw reads. A draw without bounds, or reaching behind the camera, reads the whole screen.
    const std::uint32_t pixelWidth = color.GetWidth();
    const std::uint32_t pixelHeight = color.GetHeight();
    std::vector<std::array<float, 4>> copyRegions;

    if(refraction)
    {
        constexpr float Empty = (std::numeric_limits<float>::max)();
        const std::array<float, 4> wholeScreen{0.0f, 0.0f, static_cast<float>(pixelWidth), static_cast<float>(pixelHeight)};
        const auto readRect = [&](const ForwardDraw& draw)
        {
            if(!draw.boundsValid)
            {
                return wholeScreen;
            }

            const float grow = 5.0f * draw.thickness;
            const Matrix4& m = m_forwardCullViewProjection;
            std::array<float, 4> rect{Empty, Empty, -Empty, -Empty};

            for(int corner = 0; corner < 8; ++corner)
            {
                const float p[3] = {(corner & 1) ? draw.boundsMax[0] + grow : draw.boundsMin[0] - grow,
                    (corner & 2) ? draw.boundsMax[1] + grow : draw.boundsMin[1] - grow,
                    (corner & 4) ? draw.boundsMax[2] + grow : draw.boundsMin[2] - grow};
                float clip[4];

                for(int row = 0; row < 4; ++row)
                {
                    clip[row] = m.m[row][0] * p[0] + m.m[row][1] * p[1] + m.m[row][2] * p[2] + m.m[row][3];
                }

                if(!(clip[3] > 1.0e-4f))
                {
                    return wholeScreen;
                }

                const float x = (clip[0] / clip[3] * 0.5f + 0.5f) * static_cast<float>(pixelWidth);
                const float y = (0.5f - clip[1] / clip[3] * 0.5f) * static_cast<float>(pixelHeight);
                rect = {(std::min)(rect[0], x), (std::min)(rect[1], y), (std::max)(rect[2], x), (std::max)(rect[3], y)};
            }

            return rect;
        };

        // Copy budget (glass noise, 2026-12-05: bottles went missing behind the fridge door once the 4 copies were spent on the first
        // bottles drawn). A refracting draw needs a copy of its own only when a draw since the last copy can show in what it reads (their
        // screen rectangles overlap; the first refracting draw always copies). With more such points than the limit, the first and the
        // last (the front-most refractor, which sees everything behind it) are kept, and in between the points serving the largest
        // screen area; a dropped point's draws read the copy before it (glass drawn in between is missing from their background, as
        // before, but only for the smaller draws).
        const auto unite = [](std::array<float, 4>& region, const std::array<float, 4>& rect)
        {
            region = {(std::min)(region[0], rect[0]), (std::min)(region[1], rect[1]), (std::max)(region[2], rect[2]),
                (std::max)(region[3], rect[3])};
        };
        const auto overlaps = [](const std::array<float, 4>& a, const std::array<float, 4>& b)
        {
            return a[0] < b[2] && b[0] < a[2] && a[1] < b[3] && b[1] < a[3];
        };
        const auto area = [&](const std::array<float, 4>& rect)
        {
            const float width = (std::min)(rect[2], static_cast<float>(pixelWidth)) - (std::max)(rect[0], 0.0f);
            const float height = (std::min)(rect[3], static_cast<float>(pixelHeight)) - (std::max)(rect[1], 0.0f);
            return width > 0.0f && height > 0.0f ? width * height : 0.0f;
        };

        struct CopyPoint
        {
            std::size_t draw = 0;
            float area = 0.0f;
            std::array<float, 4> region{};
        };

        std::vector<CopyPoint> points;
        std::vector<std::array<float, 4>> drawnSince;

        for(std::size_t index = 0; index < m_forwardDraws.size(); ++index)
        {
            const ForwardDraw& draw = m_forwardDraws[index];

            if(!inSet(draw))
            {
                continue;
            }

            const std::array<float, 4> rect = readRect(draw);

            if(refracts(draw))
            {
                const bool needed = points.empty() ||
                    std::any_of(drawnSince.begin(), drawnSince.end(), [&](const std::array<float, 4>& drawn) { return overlaps(drawn, rect); });

                if(needed)
                {
                    points.push_back({index, 0.0f, {Empty, Empty, -Empty, -Empty}});
                    drawnSince.clear();
                }

                unite(points.back().region, rect);
                points.back().area += area(rect);
            }

            drawnSince.push_back(rect);
        }

        std::vector<std::uint8_t> keep(points.size(), 1u);

        if(points.size() > ForwardSceneColorCopyLimit && ForwardSceneColorCopyLimit == 1u)
        {
            // One copy: the first point's (every refracting draw reads it; none can read a copy taken after it is drawn).
            std::fill(keep.begin() + 1, keep.end(), std::uint8_t{0u});
        }
        else if(points.size() > ForwardSceneColorCopyLimit)
        {
            std::vector<std::size_t> middle;

            for(std::size_t point = 1; point + 1 < points.size(); ++point)
            {
                middle.push_back(point);
            }

            std::stable_sort(middle.begin(), middle.end(), [&](std::size_t a, std::size_t b) { return points[a].area > points[b].area; });

            for(std::size_t rank = ForwardSceneColorCopyLimit - 2; rank < middle.size(); ++rank)
            {
                keep[middle[rank]] = 0u;
            }
        }

        for(std::size_t point = 0; point < points.size(); ++point)
        {
            if(keep[point])
            {
                takeCopy[points[point].draw] = 1u;
                copyRegions.push_back(points[point].region);
            }
            else
            {
                // Its draws read the last kept copy before it.
                unite(copyRegions.back(), points[point].region);
            }
        }
    }

    const auto copySceneColor = [&]()
    {
        // The coarsest level's texel in level-0 pixels; the blur reads two of them around a sample (3 x 3 tent plus bilinear) and
        // each downsample leaves about one texel of its level stale at the region's edge (at most two coarsest texels in all).
        constexpr std::uint32_t Coarsest = 1u << (ForwardTransparencyPass::SceneColorLevels - 1u);
        const float margin = static_cast<float>(5u * Coarsest);
        std::uint32_t region[4] = {0u, 0u, pixelWidth, pixelHeight};

        if(sceneColorCopies < copyRegions.size())
        {
            const std::array<float, 4>& rect = copyRegions[sceneColorCopies];
            const auto snapDown = [&](float value, std::uint32_t limit)
            {
                const float clamped = std::clamp(std::floor(value - margin), 0.0f, static_cast<float>(limit));
                return static_cast<std::uint32_t>(clamped) / Coarsest * Coarsest;
            };
            const auto snapUp = [&](float value, std::uint32_t limit)
            {
                const float clamped = std::clamp(std::ceil(value + margin), 0.0f, static_cast<float>(limit));
                return (std::min)((static_cast<std::uint32_t>(clamped) + Coarsest - 1u) / Coarsest * Coarsest, limit);
            };

            if(rect[0] <= rect[2] && rect[1] <= rect[3])
            {
                region[0] = snapDown(rect[0], pixelWidth);
                region[1] = snapDown(rect[1], pixelHeight);
                region[2] = snapUp(rect[2], pixelWidth);
                region[3] = snapUp(rect[3], pixelHeight);
            }
        }

        if(smoothedBackgroundLive && region[2] > region[0] && region[3] > region[1])
        {
            // The smoothed background where no glass is drawn yet, the colour where it is (CSForwardRefractionHistory, select mode).
            constexpr D3D12_RESOURCE_STATES shaderReadState =
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            color.Transition(commandList, shaderReadState);
            m_forwardRefractionComposed.Transition(commandList, shaderReadState);
            m_forwardRefractionRaw.Transition(commandList, shaderReadState);
            m_forwardSceneColor[0].Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            const std::uint32_t selectConstants[ForwardTransparencyPass::RefractionHistoryConstantCount] = {color.GetSRVIndex(), 0u,
                m_forwardRefractionComposed.GetDescriptorIndex(), m_forwardRefractionRaw.GetDescriptorIndex(),
                m_forwardSceneColor[0].GetUAVIndex(), region[2], region[3], ForwardTransparencyPass::RefractionSelectFlag, 0u,
                region[0], region[1], 0u, 0u, 0u};
            m_forwardTransparencyPass.RecordRefractionHistory(commandList, selectConstants, region[2] - region[0],
                region[3] - region[1]);
        }
        else if(region[2] > region[0] && region[3] > region[1])
        {
            color.Transition(commandList, D3D12_RESOURCE_STATE_COPY_SOURCE);
            m_forwardSceneColor[0].Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);

            if(region[0] == 0u && region[1] == 0u && region[2] == pixelWidth && region[3] == pixelHeight)
            {
                commandList->CopyResource(m_forwardSceneColor[0].GetResource(), color.GetResource());
            }
            else
            {
                D3D12_TEXTURE_COPY_LOCATION destination{};
                destination.pResource = m_forwardSceneColor[0].GetResource();
                destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                D3D12_TEXTURE_COPY_LOCATION source{};
                source.pResource = color.GetResource();
                source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                const D3D12_BOX box{region[0], region[1], 0u, region[2], region[3], 1u};
                commandList->CopyTextureRegion(&destination, region[0], region[1], 0, &source, &box);
            }
        }

        m_forwardTransparencyPass.RecordColorLevels(commandList, m_forwardSceneColor, ForwardTransparencyPass::SceneColorLevels, region);
        RenderTarget* const colorTargets[1] = {&color};
        m_forwardTransparencyPass.BindTargets(commandList, colorTargets, 1u, depth);
        ++sceneColorCopies;
    };

    const auto drawList = [&](ForwardDrawKind kind)
    {
        for(std::size_t index = 0; index < m_forwardDraws.size(); ++index)
        {
            const ForwardDraw& draw = m_forwardDraws[index];

            if(!inSet(draw))
            {
                continue;
            }

            if(kind == ForwardDrawKind::Shade && refraction && takeCopy[index] && sceneColorCopies < ForwardSceneColorCopyLimit)
            {
                copySceneColor();
            }

            const PreparedDraw& prepared = draw.prepared;

            for(int pass = draw.twoSided ? 0 : 1; pass < 2; ++pass)
            {
                m_forwardTransparencyPass.BindDraw(commandList, kind, pass == 0, prepared.mirrored, draw.thickness);
                commandList->SetGraphicsRoot32BitConstants(0, GeometryCulling::MaterialRootConstants, prepared.rootConstants, 0);
                commandList->SetGraphicsRootConstantBufferView(2, prepared.objectConstants);
                BindDrawGeometry(commandList, prepared.geometry);

                if(prepared.geometry.indexed)
                {
                    commandList->DrawIndexedInstanced(prepared.rangeCount, 1, prepared.firstIndex, 0, 0);
                }
                else
                {
                    commandList->DrawInstanced(prepared.rangeCount, 1, prepared.firstIndex, 0);
                }
            }
        }
    };

    if(frontDepth)
    {
        constexpr float cleared[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        m_forwardFrontDepth.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
        commandList->ClearRenderTargetView(m_forwardFrontDepth.GetRTV(), cleared, 0, nullptr);
        RenderTarget* const frontTargets[1] = {&m_forwardFrontDepth};
        m_forwardTransparencyPass.BindTargets(commandList, frontTargets, 1u, depth);
        drawList(ForwardDrawKind::FrontDepth);
        m_forwardFrontDepth.Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        RenderTarget* const colorTargets[1] = {&color};
        m_forwardTransparencyPass.BindTargets(commandList, colorTargets, 1u, depth);
    }

    // Glass noise (option a): before any light draw, the smoothed background's history (from the colour without glass) and the colour
    // the draws composite over (the smoothed background around the transparents), copied into the recording's colour.
    if(smoothedRefraction && frontDepth)
    {
        constexpr D3D12_RESOURCE_STATES shaderReadState =
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const std::uint32_t previous = m_forwardRefractionHistoryIndex;
        const std::uint32_t next = previous ^ 1u;
        const bool historyValid = m_forwardRefractionHistoryValid && !m_upscalerInputs.reset &&
            m_forwardRefractionHistorySerial + 1u == m_gpuProfilerFrameSerial;
        RenderTarget& motion = *m_upscalerInputs.engineMotion;
        color.Transition(commandList, shaderReadState);
        motion.Transition(commandList, shaderReadState);
        m_forwardFrontDepth.Transition(commandList, shaderReadState);
        m_forwardRefractionColor[previous].Transition(commandList, shaderReadState);
        m_forwardRefractionStatistics[previous].Transition(commandList, shaderReadState);
        m_forwardRefractionExcess[previous].Transition(commandList, shaderReadState);
        m_forwardRefractionExcess[next].Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m_forwardRefractionColor[next].Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m_forwardRefractionStatistics[next].Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m_forwardRefractionComposed.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m_forwardRefractionRaw.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        // At most this many frames in the running mean (about a quarter second at 60 fps; larger changes the depth test misses fall
        // back to a 4-frame window).
        constexpr std::uint32_t RefractionHistoryFrames = 16;
        const std::uint32_t historyConstants[ForwardTransparencyPass::RefractionHistoryConstantCount] = {color.GetSRVIndex(),
            motion.GetSRVIndex(), m_forwardRefractionColor[previous].GetDescriptorIndex(),
            m_forwardRefractionStatistics[previous].GetDescriptorIndex(), m_forwardRefractionColor[next].GetUAVIndex(),
            m_forwardRefractionStatistics[next].GetUAVIndex(), m_forwardRefractionComposed.GetUAVIndex(), historyValid ? 1u : 0u,
            RefractionHistoryFrames, 0u, 0u, m_forwardRefractionRaw.GetUAVIndex(), m_forwardRefractionExcess[previous].GetDescriptorIndex(),
            m_forwardRefractionExcess[next].GetUAVIndex()};
        m_forwardTransparencyPass.RecordRefractionHistory(commandList, historyConstants, color.GetWidth(), color.GetHeight());
        smoothedBackgroundLive = true;
        m_forwardFrontDepth.Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        m_forwardRefractionHistoryIndex = next;
        m_forwardRefractionHistoryValid = true;
        m_forwardRefractionHistorySerial = m_gpuProfilerFrameSerial;
        RenderTarget* const colorTargets[1] = {&color};
        m_forwardTransparencyPass.BindTargets(commandList, colorTargets, 1u, depth);
    }

    drawList(ForwardDrawKind::Shade);

    // F2: the opacity of RR's transparency layer (cleared to none) and its front-layer motion, or the motion alone.
    if(recording.layerOpacity)
    {
        constexpr float noOpacity[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        recording.layerOpacity->Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
        commandList->ClearRenderTargetView(recording.layerOpacity->GetRTV(), noOpacity, 0, nullptr);
        RenderTarget* const targets[3] = {recording.layerOpacity, recording.frontMotion, recording.color};
        m_forwardTransparencyPass.BindTargets(commandList, targets, 3u, depth);
        drawList(ForwardDrawKind::LayerOpacity);
    }
    else if(recording.frontMotion)
    {
        RenderTarget* const targets[1] = {recording.frontMotion};
        m_forwardTransparencyPass.BindTargets(commandList, targets, 1u, depth);
        drawList(ForwardDrawKind::Motion);
    }

    constexpr D3D12_RESOURCE_STATES shaderReadState =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    depth.Transition(commandList, shaderReadState);
    // A frame counts once (its After upscaling recording, when it has one, follows the first).
    if(recording.set != ForwardDrawSet::AfterUpscaling || !HasForwardDraws(ForwardDrawSet::BeforeUpscaling))
    {
        ++m_forwardTransparencyFrames;
    }

    m_forwardDrawsLastFrame = static_cast<std::uint32_t>(m_forwardDraws.size());
    return true;
}

// F3: the scene colour chain at `width` x `height` (level 0; each next level half, rounded up). False when it cannot exist at that
// size this frame (created for another extent: a resize releases it while the GPU is idle).
bool Renderer::EnsureForwardSceneColor(std::uint32_t width, std::uint32_t height)
{
    if(m_forwardSceneColor[0].GetResource())
    {
        const D3D12_RESOURCE_DESC description = m_forwardSceneColor[0].GetResource()->GetDesc();
        return description.Width == width && description.Height == height;
    }

    if(m_forwardSceneColorFailed || width == 0 || height == 0)
    {
        return false;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::CoreRenderer);
    std::uint32_t levelWidth = width;
    std::uint32_t levelHeight = height;

    for(unsigned int level = 0; level < ForwardTransparencyPass::SceneColorLevels; ++level)
    {
        Texture& texture = m_forwardSceneColor[level];
        const bool created = texture.Initialize(m_graphicsDevice.GetDevice(), levelWidth, levelHeight, 1, 1,
            DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST) &&
            texture.CreateSRV(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap) &&
            texture.CreateUAV(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap);

        if(!created)
        {
            Log::Error("Failed to create the forward scene colour copy; thick and frosted glass show the background unrefracted.");
            ReleaseForwardSceneColor();
            m_forwardSceneColorFailed = true;
            return false;
        }

        levelWidth = (std::max)((levelWidth + 1u) / 2u, 1u);
        levelHeight = (std::max)((levelHeight + 1u) / 2u, 1u);
    }

    return true;
}

void Renderer::ReleaseForwardSceneColor()
{
    for(Texture& texture : m_forwardSceneColor)
    {
        texture.Shutdown();
    }

    // Glass noise (option a): the smoothed background's history goes with the chain (a resize, or shutdown).
    for(unsigned int index = 0; index < 2u; ++index)
    {
        m_forwardRefractionColor[index].Shutdown();
        m_forwardRefractionStatistics[index].Shutdown();
        m_forwardRefractionExcess[index].Shutdown();
    }

    m_forwardRefractionComposed.Shutdown();
    m_forwardRefractionRaw.Shutdown();
    m_forwardRefractionHistoryValid = false;

    for(unsigned int index = 0; index < 2u; ++index)
    {
        m_forwardDiffuseColor[index].Shutdown();
        m_forwardDiffusePosition[index].Shutdown();
        m_forwardDiffuseExcess[index].Shutdown();
    }
}

bool Renderer::EnsureForwardDiffuseHistory(std::uint32_t width, std::uint32_t height)
{
    if(m_forwardDiffuseColor[0].GetResource())
    {
        const D3D12_RESOURCE_DESC description = m_forwardDiffuseColor[0].GetResource()->GetDesc();
        return description.Width == width && description.Height == height;
    }

    if(m_forwardDiffuseHistoryFailed || width == 0 || height == 0)
    {
        return false;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::CoreRenderer);
    ID3D12Device* const device = m_graphicsDevice.GetDevice();
    const auto create = [&](Texture& texture, DXGI_FORMAT format)
    {
        return texture.Initialize(device, width, height, 1, 1, format, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS) && texture.CreateSRV(device, m_resourceDescriptorHeap) &&
            texture.CreateUAV(device, m_resourceDescriptorHeap);
    };
    // The positions' frame stamps never match a new texture's zeros on the first frames that read it (frame - 1), so no clear.
    const bool created = create(m_forwardDiffuseColor[0], DXGI_FORMAT_R16G16B16A16_FLOAT) &&
        create(m_forwardDiffuseColor[1], DXGI_FORMAT_R16G16B16A16_FLOAT) &&
        create(m_forwardDiffusePosition[0], DXGI_FORMAT_R32G32B32A32_FLOAT) &&
        create(m_forwardDiffusePosition[1], DXGI_FORMAT_R32G32B32A32_FLOAT) &&
        create(m_forwardDiffuseExcess[0], DXGI_FORMAT_R16G16B16A16_FLOAT) &&
        create(m_forwardDiffuseExcess[1], DXGI_FORMAT_R16G16B16A16_FLOAT);

    if(!created)
    {
        Log::Error("Failed to create the glass diffuse history; the glass diffuse ray is not smoothed.");

        for(unsigned int index = 0; index < 2u; ++index)
        {
            m_forwardDiffuseColor[index].Shutdown();
            m_forwardDiffusePosition[index].Shutdown();
            m_forwardDiffuseExcess[index].Shutdown();
        }

        m_forwardDiffuseHistoryFailed = true;
        return false;
    }

    return true;
}

bool Renderer::EnsureForwardRefractionHistory(std::uint32_t width, std::uint32_t height)
{
    if(m_forwardRefractionComposed.GetResource())
    {
        const D3D12_RESOURCE_DESC description = m_forwardRefractionComposed.GetResource()->GetDesc();
        return description.Width == width && description.Height == height;
    }

    if(m_forwardRefractionHistoryFailed || width == 0 || height == 0)
    {
        return false;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::CoreRenderer);
    ID3D12Device* const device = m_graphicsDevice.GetDevice();
    const auto create = [&](Texture& texture, DXGI_FORMAT format)
    {
        return texture.Initialize(device, width, height, 1, 1, format, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS) && texture.CreateSRV(device, m_resourceDescriptorHeap) &&
            texture.CreateUAV(device, m_resourceDescriptorHeap);
    };
    const bool created = create(m_forwardRefractionColor[0], DXGI_FORMAT_R16G16B16A16_FLOAT) &&
        create(m_forwardRefractionColor[1], DXGI_FORMAT_R16G16B16A16_FLOAT) &&
        create(m_forwardRefractionStatistics[0], DXGI_FORMAT_R16G16B16A16_FLOAT) &&
        create(m_forwardRefractionStatistics[1], DXGI_FORMAT_R16G16B16A16_FLOAT) &&
        create(m_forwardRefractionComposed, DXGI_FORMAT_R16G16B16A16_FLOAT) &&
        create(m_forwardRefractionRaw, DXGI_FORMAT_R16G16B16A16_FLOAT) &&
        create(m_forwardRefractionExcess[0], DXGI_FORMAT_R16G16B16A16_FLOAT) &&
        create(m_forwardRefractionExcess[1], DXGI_FORMAT_R16G16B16A16_FLOAT);

    if(!created)
    {
        Log::Error("Failed to create the glass refraction history; refraction reads the raw background.");

        for(unsigned int index = 0; index < 2u; ++index)
        {
            m_forwardRefractionColor[index].Shutdown();
            m_forwardRefractionStatistics[index].Shutdown();
            m_forwardRefractionExcess[index].Shutdown();
        }

        m_forwardRefractionComposed.Shutdown();
        m_forwardRefractionRaw.Shutdown();
        m_forwardRefractionHistoryFailed = true;
        return false;
    }

    m_forwardRefractionHistoryValid = false;
    return true;
}

// Scene resources and history

bool Renderer::InitializeSceneResources(
    const Scene& scene,
    const std::vector<Material*>& materials)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::CoreRenderer);

    if (m_sceneRendererState != SceneRendererState::Initialized)
    {
        Log::Error("Scene resources require the scene renderer (M0c.5 Stage 5.1: EnsureSceneRenderer).");
        return false;
    }

    if (scene.HasPhysicsPresentation())
    {
        Log::Error("Clear physics presentation before initializing another renderer scene lifetime.");
        return false;
    }
    if (m_sceneInitializationAttempt.candidate || m_sceneResourceScene || m_activeRecordingGeneration != 0 ||
        m_displacementExitScopeGeneration != 0)
    {
        Log::Error("Scene initialization requires checked release and no unresolved initialization or recording.");
        return false;
    }

    if (m_heightmapRegistration.registered)
    {
        Log::Error("Cannot replace registered scene resources before checked release.");

        return false;
    }

    if (HasUnresolvedDisplacementUpdate())
    {
        Log::Error("Cannot initialize scene resources with an unresolved displacement update.");

        return false;
    }

    const std::uint64_t lifetime = AllocateRendererIdentity();

    if (lifetime == 0)
    {
        Log::Error("Scene-resource lifetime identifiers exhausted.");
        return false;
    }

    m_sceneInitializationAttempt = {};
    m_sceneInitializationAttempt.candidate = scene.GetIdentity();

    const auto initialize = [&]() -> bool
    {
        // A failed replacement has no valid published lifetime identity.
        m_sceneResourceLifetime = 0;
        m_sceneResourceScene = nullptr;
        m_sceneResourceIdentity = 0;

        if (!InitializeMaterials(materials))
        {
            Log::Error("Failed to init scene materials.");
            return false;
        }

        if(!ValidateSceneMaterialSlots(scene, materials))
        {
            return false;
        }

        if (!InitializeRayTracingScene(scene))
        {
            Log::Error("Failed to init ray tracing scene.");
            // Retain resources until checked failed-attempt cleanup proves safety.
            return false;
        }

        m_selectionMaskCandidate.reset();
        m_selectionMaskCandidateLifetime = 0;
        m_selectionMaskPass.Shutdown();

        const Mesh* firstRenderableMesh = nullptr;
        const RenderSlotView slots(scene);

        for (std::size_t slot = 0; slot < slots.Count() && !firstRenderableMesh; ++slot)
        {
            firstRenderableMesh = slots.GetMesh(slot);
        }

        if (firstRenderableMesh)
        {
            if (!m_selectionMaskPass.Initialize(m_graphicsDevice.GetDevice(), m_shaderLibrary,
                                                firstRenderableMesh->GetVertexLayout()))
            {
                Log::Error("Failed to init selection mask pass.");
                return false;
            }
        }

        InvalidateSceneLighting(SceneLightingInvalidation::SceneLifetime);
        ResetSceneHistory();
        m_sceneResourceLifetime = lifetime;
        m_sceneResourceScene = &scene;
        m_sceneResourceIdentity = scene.GetIdentity();
        return true;
    };

    bool initialized = false;

    try
    {
        initialized = initialize();
    }
    catch (...)
    {
        m_sceneInitializationAttempt.failed = true;
        throw;
    }

    if (initialized)
    {
        m_sceneInitializationAttempt = {};
    }
    else
    {
        m_sceneInitializationAttempt.failed = true;
    }

    return initialized;
}

bool Renderer::InitializeMaterials(const std::vector<Material*>& materials)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::MeshesTextures);

    if (materials.empty())
    {
        Log::Error("Cannot init an empty material buffer.");
        return false;
    }

    if (materials.size() > UINT_MAX)
    {
        Log::Error("Material count exceeds the supported 32-bit limit.");
        return false;
    }

    std::vector<GPUMaterial> gpuMaterials;
    gpuMaterials.reserve(materials.size());

    m_publishedMaterialIdentities.assign(materials.begin(), materials.end());

    for (size_t i = 0; i < materials.size(); ++i)
    {
        if (!materials[i])
        {
            Log::Error("Cannot init null material.");
            return false;
        }

        materials[i]->gpuIndex = static_cast<unsigned int>(i);
        gpuMaterials.push_back(materials[i]->GetGPUData());
    }

    // ECS phase 9 (9e-0): memberships whose bindings were taken before compare every slot's material indices again.
    m_rayTracingScene.NoteMaterialIndicesReassigned();

    std::vector<Texture::Dependency> dependencies;

    for(auto* material : materials)
    {
        Texture* textures[] = {material->texture, material->normalTexture, material->roughnessTexture,
            material->metallicTexture, material->armTexture, material->aoTexture, material->heightTexture,
            material->opacityTexture, material->emissionTexture, material->subsurfaceTexture, material->layersTexture,
            material->specularTexture, material->anisotropyTexture};

        for(auto* texture : textures)
        {
            if(!texture)
            {
                continue;
            }

            auto retained = texture->Retain();

            if(!retained)
            {
                Log::Error("Cannot retain a material texture allocation and descriptor.");
                return false;
            }

            dependencies.push_back(std::move(retained));
        }
    }

    if(!m_materialDependencies.SetDesired(std::move(dependencies)))
    {
        Log::Error("Material texture dependency capacity exceeded.");
        return false;
    }

    m_materialPublication = {};
    // Masked materials: a new table restarts its revisions, so the masked set (and M5's micromap inputs) is read again.
    m_maskedMaterialsPublicationRevision = UINT64_MAX;

    if(!m_materialPublication.SetSnapshot(gpuMaterials))
    {
        Log::Error("Failed to prepare frame-slot material uploads.");
        return false;
    }

    for(auto& buffer : m_materialBuffers)
    {
        if(!buffer.InitializeStorage(m_graphicsDevice.GetDevice(), sizeof(GPUMaterial),
            static_cast<unsigned int>(gpuMaterials.size()), m_resourceDescriptorHeap))
        {
            Log::Error("Failed to allocate frame-slot material table.");
            return false; // Retained until checked failed-initialization cleanup.
        }
    }

    for(auto& upload : m_materialUpload)
        if(!upload.Initialize(m_graphicsDevice.GetDevice(), gpuMaterials.size() * sizeof(GPUMaterial), 1))
            return false;

    return true;
}

namespace
{
    // S0.0 diagnostics: the newest completed GPU frame and TLAS update time, as per-frame gauges.
    void RecordStreamingGpuGauges(const GpuTimestampProfiler::Results& results)
    {
        if(!StreamingTelemetry::Enabled())
        {
            return;
        }

        const auto record = [&](GpuTimestampProfiler::Region region, StreamingTelemetry::Gauge gauge)
        {
            const auto index = static_cast<unsigned int>(region);

            if((results.validRegions & (1ull << index)) != 0)
            {
                StreamingTelemetry::Raise(gauge, static_cast<std::uint64_t>(results.milliseconds[index] * 1000.0));
            }
        };

        record(GpuTimestampProfiler::Region::TotalFrame, StreamingTelemetry::Gauge::GpuFrameMicroseconds);
        record(GpuTimestampProfiler::Region::TlasUpdate, StreamingTelemetry::Gauge::GpuTlasUpdateMicroseconds);
    }
}

bool Renderer::InitializeRayTracingScene(const Scene& scene)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::AccelerationStructures);

    SceneSwitchTiming::Measure asTiming(SceneSwitchTiming::Stage::AccelerationStructures);
    const StreamingTelemetry::Scope streamingAsTiming(StreamingTelemetry::Metric::SceneInitialAsNs);
    // No AS or instance buffer is needed when every object is intentionally meshless.
    // Scene-resource release still owns draining and destruction when switching scenes.
    if(!scene.HasRenderableMeshes())
    {
        return true;
    }

    RecordingEligibilityScope recordingEligibility{*this};

    if (!m_graphicsDevice.SupportsRayTracing())
    {
        Log::Error("Cannot initialize ray tracing scene: ray tracing is not supported.");

        return false;
    }

    auto& attempt = m_sceneInitializationAttempt;
    attempt.commands = SceneInitializationCommands::BeginAttempted;

    if (!BeginTrackedRecording(0))
    {
        Log::Error("Failed to begin acceleration structure construction.");

        return false;
    }

    attempt.commands = SceneInitializationCommands::Recording;
    attempt.recordingGeneration = m_activeRecordingGeneration;

    if (!m_rayTracingScene.Initialize(m_graphicsDevice.GetRayTracingDevice(),
                                      m_commandContext.GetRayTracingCommandList(), m_resourceUploader,
                                      m_resourceDescriptorHeap, scene))
    {
        Log::Error("Failed to init ray tracing scene resources.");
        return false;
    }

    attempt.commands = SceneInitializationCommands::Recorded;
    attempt.commands = SceneInitializationCommands::CloseAttempted;

    if (!EndTrackedRecording())
    {
        return false;
    }

    attempt.commands = SceneInitializationCommands::Closed;
    attempt.commands = SceneInitializationCommands::SubmissionAttempted;
    const bool buildSubmitted = ExecuteTrackedRecording(0);

    if (buildSubmitted)
    {
        attempt.commands = SceneInitializationCommands::Submitted;
    }

    // A failed submission fence signal does not mean the build was discarded.
    const bool completed = SceneSwitchTiming::MeasureCall(SceneSwitchTiming::Stage::ASWait, [&]()
    {
        const StreamingTelemetry::Scope streamingWaitTiming(StreamingTelemetry::Metric::SceneInitialAsWaitNs);
        return m_commandContext.WaitForGPU();
    });

    if (!completed)
    {
        Log::Error("Failed to confirm acceleration structure build completion.");

        return false;
    }

    attempt.gpuCompletionProven = true;
    attempt.commands = SceneInitializationCommands::Complete;

    if (!buildSubmitted)
    {
        Log::Error("Failed to execute or signal acceleration structure construction.");
        return false;
    }

    return true;
}

bool Renderer::CleanupFailedSceneInitialization(const Scene& candidate)
{
    auto& attempt = m_sceneInitializationAttempt;

    if (attempt.candidate != candidate.GetIdentity() || !attempt.failed || m_sceneResourceScene || m_sceneResourceLifetime != 0)
    {
        return false;
    }

    if (HasUnresolvedDisplacementUpdate() || m_heightmapRegistration.registered ||
        m_completedDisplacementUpdate.requestRevision != 0 || m_displacementExitScopeGeneration != 0)
    {
        return false;
    }

    if (m_activeRecordingGeneration != 0 &&
        (m_activeRecordingGeneration != attempt.recordingGeneration || m_activeRecordingSlot != 0))
    {
        return false;
    }

    // Also handles Begin/Close failures and ended-but-unsubmitted lists. A
    // successful drain alone does not prevent those old commands executing later.
    if (!m_commandContext.DiscardCommandsAfterGPUDrain())
    {
        return false;
    }

    attempt.gpuCompletionProven = true;
    attempt.commands = SceneInitializationCommands::Abandoned;
    if(!ResolvePreviewAfterGPUDrain())
    {
        return false;
    }

    InvalidateRecordingEligibility();

    m_rayTracingScene.Shutdown();
    ShutdownMaterialTables();
    m_selectionMaskCandidate.reset();
    m_selectionMaskCandidateLifetime = 0;
    m_selectionMaskPass.Shutdown();
    InvalidateSceneLighting(SceneLightingInvalidation::SceneRelease);
    ResetSceneHistory();

    m_sceneInitializationAttempt = {};
    return true;
}

bool Renderer::ReleaseSceneResources()
{
    if (m_sceneResourceScene && m_sceneResourceScene->HasPhysicsPresentation())
    {
        Log::Error("Clear physics presentation at the idle boundary before releasing scene resources.");
        return false;
    }
    if (m_sceneInitializationAttempt.candidate)
    {
        Log::Error("Partial scene initialization requires checked failed-attempt cleanup.");
        return false;
    }

    if (m_completedDisplacementUpdate.requestRevision != 0)
    {
        Log::Error("Cannot release scene resources before delivering displacement completion.");
        return false;
    }

    if (HasUnresolvedDisplacementUpdate())
    {
        Log::Error("Cannot release scene resources with an unresolved displacement update.");
        return false;
    }

    if (m_heightmapRegistration.registered && !ValidateDisplacementHeightmapRegistration())
    {
        Log::Error("Cannot release scene resources with invalid heightmap ownership.");
        return false;
    }

    if(!m_commandContext.DiscardCommandsAfterGPUDrain())
    {
        Log::Error("Scene resource release could not prove material dependency retirement safety.");
        return false;
    }

    // S0.8B: the scene's catalog releases its geometry next; no queued copy may outlive it.
    ReleaseGeometryUploads();

    if(!ResolvePreviewAfterGPUDrain())
    {
        return false;
    }

    InvalidateRecordingEligibility();
    m_sceneResourceLifetime = 0;
    m_sceneResourceScene = nullptr;
    m_sceneResourceIdentity = 0;
    m_rayTracingScene.Shutdown();
    // The GPU is drained, so the scene's BLAS ranges and texture ranges are reusable by the next scene at once; the
    // blocks and heaps stay.
    CollectBLASMemory();
    CollectTextureMemory();
    ShutdownMaterialTables();

    m_selectionMaskCandidate.reset();
    m_selectionMaskCandidateLifetime = 0;
    m_selectionMaskPass.Shutdown();

    InvalidateSceneLighting(SceneLightingInvalidation::SceneRelease);
    ResetSceneHistory();

    if (m_heightmapRegistration.registered)
    {
        m_heightmapRegistration = {};
    }

    return true;
}

void Renderer::ResetSceneHistory()
{
    m_referenceRayCounts.Invalidate();
    m_debugUI.SetReferenceRayCounts(m_referenceRayCounts.Get());
    ++m_pathTraceStatus.visibilityTimingEpoch;
    m_gpuTimestampProfiler.BreakFrameSequence();
    ResetCpuSubmissionCadence();
    m_giSignedCorrectionPass.ResetHistory();

    m_signedCorrectionExecutedLastFrame = false;
    m_legacyLighting.rayTracedShadowPass.ResetHistory();

    m_legacyLighting.rayTracedReflectionTemporalPass.ResetHistory();

    m_legacyLighting.aoTemporalPass.ResetHistory();

    m_hasPreviousViewProjection = false;
    m_hasPreviousShadowLightDirection = false;
    m_hasPreviousGILight = false;
    m_hasPreviousGILocalLights = false;
    m_hasPreviousNrdCamera = false;

    m_nrdExecutedLastFrame = false;
    m_nativeReflectionExecutedLastFrame = false;
    m_aoExecutedLastFrame = false;

    m_shadowSampleIndex = 0;

    m_reflectionSampleIndex = 0;
    m_nrdFrameIndex = 0;

    m_pathTraceResetPending = true;
    m_pathTraceSequenceOrigin = m_gpuProfilerFrameSerial;
    m_cameraJitterPhase = 0;
    m_upscalerHistoryResetPending = true;
    InvalidatePreviousGBufferHistory();
    m_rtxdiResources.InvalidateHistory();
}

void Renderer::LoadMaterialTables(std::span<const std::byte> packagedMaterialTables)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::MeshesTextures);

    std::vector<std::byte> developmentBytes;
    std::span<const std::byte> bytes = packagedMaterialTables;
    std::string failureReason;

    if(!m_packagedRuntime)
    {
        const std::filesystem::path path = m_assetRoot / MaterialTables::BundledTableRelativePath;

        if(!MaterialTables::ReadMaterialTableBytes(path, developmentBytes, &failureReason))
        {
            m_materialTableUnavailableReason = failureReason;
            Log::Warning("Path-tracing material tables unavailable: " + failureReason);
            return;
        }

        bytes = developmentBytes;
    }
    else if(bytes.empty())
    {
        m_materialTableUnavailableReason = "This packaged archive predates the bundled material tables.";
        Log::Info("Path-tracing material tables unavailable: " + m_materialTableUnavailableReason);
        return;
    }

    if(!m_materialTables.Initialize(m_graphicsDevice.GetDevice(), m_resourceUploader, m_resourceDescriptorHeap,
        bytes, failureReason))
    {
        m_materialTableUnavailableReason = failureReason;
        Log::Warning("Path-tracing material tables unavailable: " + failureReason);
        return;
    }

    m_materialTableUnavailableReason.clear();
    Log::Info("Path-tracing material tables published (SHA-256 " + std::string(MaterialTables::BundledTableSha256) + ").");
}

bool Renderer::EnsurePathTraceReference()
{
    if(m_pathTraceReferencePass.IsInitialized())
    {
        return true;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::PathTracing);

    // A failure is sticky for this renderer lifetime so a missing shader is not retried every frame.
    if(m_pathTraceStatus.availability == PathTraceReferenceAvailability::Unavailable)
    {
        return false;
    }

    std::string failureReason;

    if(!m_materialTables.IsAvailable())
    {
        m_pathTraceStatus.availability = PathTraceReferenceAvailability::Unavailable;
        m_pathTraceStatus.unavailableReason = "Material tables unavailable: " + m_materialTableUnavailableReason;
        Log::Error("Path traced reference mode unavailable: " + m_pathTraceStatus.unavailableReason);
        return false;
    }

    if(!m_pathTraceReferencePass.Initialize(m_graphicsDevice, m_shaderLibrary, m_resourceDescriptorHeap,
        m_sceneWidth, m_sceneHeight, failureReason))
    {
        m_pathTraceStatus.availability = PathTraceReferenceAvailability::Unavailable;
        m_pathTraceStatus.unavailableReason = failureReason;
        Log::Error("Path traced reference mode unavailable: " + failureReason);
        return false;
    }

    m_pathTraceStatus.availability = PathTraceReferenceAvailability::Available;
    m_pathTraceStatus.unavailableReason.clear();
    m_pathTraceStatus.resourceBytes = m_pathTraceReferencePass.GetResourceBytes();
    m_pathTraceResetPending = true;
    return true;
}

void Renderer::EnsurePreviousGBufferHistory()
{
    if(m_previousGBufferHistory.IsInitialized() || m_previousGBufferHistoryFailed)
    {
        return;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::CoreRenderer);

    // Creation only: no GPU work is recorded, so allocating during recording is safe. A failure leaves the
    // path-traced modes rendering without history.
    if(!m_previousGBufferHistory.Initialize(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, m_sceneWidth,
        m_sceneHeight))
    {
        m_previousGBufferHistoryFailed = true;
        Log::Error("Previous-frame G-buffer history unavailable; path tracing continues without it.");
        return;
    }

    Log::Info("Previous-frame G-buffer history allocated (" +
        std::to_string(m_previousGBufferHistory.GetResourceBytes()) + " bytes).");
}

bool Renderer::EnsureHybridNrdDenoisers()
{
    if(m_nrdReflectionDenoiser.IsInitialized() && m_nrdGIDenoiser.IsInitialized())
    {
        return true;
    }

    if(m_hybridNrdCreationFailed)
    {
        return false;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::DenoisersUpscaling);

    ID3D12Device* device = m_graphicsDevice.GetDevice();
    const uint32_t giWidth = (m_sceneWidth + 1u) / 2u;
    const uint32_t giHeight = (m_sceneHeight + 1u) / 2u;

    if(!m_nrdReflectionDenoiser.Initialize(device, m_commandContext.GetCommandQueue(), m_resourceDescriptorHeap,
        m_sceneWidth, m_sceneHeight, HybridNrdReflectionDescription()))
    {
        Log::Error("Failed to init NRD reflection denoiser.");
        m_hybridNrdCreationFailed = true;
        return false;
    }

    if(!m_nrdGIDenoiser.Initialize(device, m_commandContext.GetCommandQueue(), m_resourceDescriptorHeap, giWidth,
        giHeight, HybridNrdGIDescription()))
    {
        Log::Error("Failed to init NRD diffuse GI denoiser.");
        m_nrdReflectionDenoiser.Shutdown();
        m_hybridNrdCreationFailed = true;
        return false;
    }

    // No history reset is needed here: a frame that creates the instances follows one that did not run NRD, so its
    // reset flag (m_nrdExecutedLastFrame) already restarts them.
    Log::Info("NRD REBLUR initialized.");
    Log::Info("NRD persistent memory: " + std::to_string(m_nrdReflectionDenoiser.GetPersistentMemoryUsageInMb()) +
        " MiB");
    Log::Info("NRD transient memory: " + std::to_string(m_nrdReflectionDenoiser.GetAliasableMemoryUsageInMb()) +
        " MiB");
    Log::Info("NRD total memory: " + std::to_string(m_nrdReflectionDenoiser.GetTotalMemoryUsageInMb()) + " MiB");
    Log::Info("NRD GI total memory: " + std::to_string(m_nrdGIDenoiser.GetTotalMemoryUsageInMb()) + " MiB");
    return true;
}

void Renderer::ReleaseHybridNrdDenoisers()
{
    TransitionTiming::Scope er1Scope("ReleaseHybridNrdDenoisers");
    if(!m_nrdReflectionDenoiser.IsInitialized() && !m_nrdGIDenoiser.IsInitialized())
    {
        return;
    }

    // Submitted frames may still read or write the instances' resources.
    if(!m_commandContext.WaitForGPU())
    {
        Log::Error("Failed to wait for the GPU before releasing the hybrid NRD denoisers; they are kept.");
        return;
    }

    m_nrdReflectionDenoiser.Shutdown();
    m_nrdGIDenoiser.Shutdown();
    m_nrdExecutedLastFrame = false;
    Log::Info("NRD REBLUR released (not used by path tracing).");
}

void Renderer::ReleaseNrdPathTraceDiagnostic()
{
    TransitionTiming::Scope er1Scope("ReleaseNrdPathTraceDiagnostic");
    if(!m_nrdPathTracePreparePass.HasTextures())
    {
        return;
    }

    // Submitted frames may still read or write the textures.
    if(!m_commandContext.WaitForGPU())
    {
        Log::Error("Failed to wait for the GPU before releasing the path-traced NRD preparation; it is kept.");
        return;
    }

    m_nrdPathTracePreparePass.ReleaseTextures();
}

void Renderer::ReleaseNrdRelaxPrepareDiagnostic()
{
    TransitionTiming::Scope er1Scope("ReleaseNrdRelaxPrepareDiagnostic");
    const bool releaseRawDistance = !m_nrdHybridDispatchDiagnostic &&
        m_pathTraceDenoiserMode != PathTraceDenoiserMode::NrdHybrid &&
        m_pathTraceReferencePass.HasRawDiffuseHitDistanceResources();

    if(!m_nrdRelaxPreparePass.IsInitialized() && !m_nrdRelaxPreparePass.HasTextures() &&
        !releaseRawDistance)
    {
        return;
    }

    // Submitted frames may still use the pipelines or textures.
    if(!m_commandContext.WaitForGPU())
    {
        Log::Error("Failed to wait for the GPU before releasing the RELAX preparation; it is kept.");
        return;
    }

    // NRD.RELAX.2B: the raw-distance extraction pipelines go with it, so ordinary rendering holds none.
    m_nrdRelaxPreparePass.Shutdown();
    // HYBRID.3 (diagnostic) and HYBRID.5 (selected) consume the same optional raw-distance producer independently of
    // standalone RELAX.
    if(releaseRawDistance)
    {
        m_pathTraceReferencePass.ReleaseRawDiffuseHitDistanceResources();
    }
}

bool Renderer::IsNrdRetentionGroupAllocated(NrdRetentionGroup group) const
{
    switch(group)
    {
    case NrdRetentionGroup::Relax:
        return m_nrdRelaxDenoiser.IsInitialized() || m_nrdRelaxResolvedTexture.GetResource() ||
            m_nrdRelaxPreparePass.IsInitialized() || m_nrdRelaxPreparePass.HasTextures();
    case NrdRetentionGroup::RawDiffuseHitDistance:
        return m_pathTraceReferencePass.HasRawDiffuseHitDistanceResources();
    case NrdRetentionGroup::PathTraceReblur:
        return m_nrdPathTraceDenoiser.IsInitialized() || m_nrdPathTraceValidationTexture.GetResource() ||
            m_nrdPathTracePreparePass.HasTextures();
    case NrdRetentionGroup::Hybrid:
        return m_nrdHybridDenoiser.IsInitialized() || m_nrdHybridPreparePass.HasTextures();
    case NrdRetentionGroup::EngineDenoiser:
        return m_pathTraceTemporalPass.HasHistoryTextures() || m_pathTraceSpatialPass.HasIntermediate();
    case NrdRetentionGroup::Legacy:
        return m_nrdReflectionDenoiser.IsInitialized() || m_nrdGIDenoiser.IsInitialized();
    case NrdRetentionGroup::Count:
        break;
    }

    return false;
}

// Whether this recording may reference the group. Selection counts even on frames the denoiser does not dispatch.
// M0c.3 Phase B: the path-traced groups are active only on recordings that render a path-traced mode (and the diagnostics
// that hold them regardless), so a session in Legacy lets them retire. The raw diffuse hit distance is shared by RELAX and
// the hybrid, so it is its own group, active for either; the Engine denoiser's group is active while it is selected or
// ran on the previous frame (a fallback when an NRD denoiser could not be created).
bool Renderer::IsNrdRetentionGroupActive(NrdRetentionGroup group, bool runPathTrace) const
{
    const bool relaxDiagnostic = m_nrdRelaxPrepareDiagnostic || m_nrdRelaxDispatchDiagnostic || m_nrdHybridDispatchDiagnostic;

    switch(group)
    {
    case NrdRetentionGroup::Relax:
        return (runPathTrace && m_pathTraceDenoiserMode == PathTraceDenoiserMode::NrdRelax) || relaxDiagnostic;
    case NrdRetentionGroup::RawDiffuseHitDistance:
        return (runPathTrace && (m_pathTraceDenoiserMode == PathTraceDenoiserMode::NrdRelax ||
            m_pathTraceDenoiserMode == PathTraceDenoiserMode::NrdHybrid)) || relaxDiagnostic;
    case NrdRetentionGroup::PathTraceReblur:
        return (runPathTrace && m_pathTraceDenoiserMode == PathTraceDenoiserMode::NrdReblur) || m_nrdPathTraceDiagnostic;
    case NrdRetentionGroup::Hybrid:
        return (runPathTrace && m_pathTraceDenoiserMode == PathTraceDenoiserMode::NrdHybrid) || m_nrdHybridDispatchDiagnostic;
    case NrdRetentionGroup::EngineDenoiser:
        return runPathTrace && (m_pathTraceDenoiserMode == PathTraceDenoiserMode::Engine || m_pathTraceTemporalRanLastFrame);
    case NrdRetentionGroup::Legacy:
        return !runPathTrace;
    case NrdRetentionGroup::Count:
        break;
    }

    return true;
}

// M0c.3 Phase B: an inactive group is kept while a transition may still need it: the path-traced groups while a path-traced
// mode is requested but not rendering (its activation, or a failure it retries), the Legacy pair while Legacy is requested
// but not rendering, and every group while a lighting-mode activation is in progress or a denoiser change is preparing.
bool Renderer::IsNrdRetentionGroupTransitionPending(NrdRetentionGroup group, bool runPathTrace) const
{
    const LightingModeTransitionStatus& status = m_lightingModeTransition.GetStatus();

    if(status.stage != LightingModeTransitionStage::Idle || !m_denoiserPreparation.empty())
    {
        return true;
    }

    // M0c.4: a group the pending configuration will use is kept for its switch.
    if(IsPendingConfigurationNrdGroup(static_cast<int>(group)))
    {
        return true;
    }

    if(group == NrdRetentionGroup::Legacy)
    {
        return runPathTrace && status.requested == RendererLightingMode::Legacy;
    }

    return !runPathTrace && status.requested != RendererLightingMode::Legacy;
}

// DXGI local-segment headroom, (budget - usage) / budget. False when the adapter or its budget is unavailable.
bool Renderer::QueryVideoMemoryHeadroom(double& headroom)
{
    if(!m_videoMemoryAdapterQueried)
    {
        m_videoMemoryAdapterQueried = true;
        IDXGIFactory4* factory = m_graphicsDevice.GetFactory();
        ID3D12Device* device = m_graphicsDevice.GetDevice();

        if(!factory || !device || FAILED(factory->EnumAdapterByLuid(device->GetAdapterLuid(),
            IID_PPV_ARGS(&m_videoMemoryAdapter))))
        {
            m_videoMemoryAdapter = nullptr;
            Log::Warning("Video-memory budget unavailable; at most one inactive NRD group is retained.");
        }
    }

    DXGI_QUERY_VIDEO_MEMORY_INFO info{};

    if(!m_videoMemoryAdapter ||
        FAILED(m_videoMemoryAdapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) || info.Budget == 0)
    {
        m_nrdRetentionStatus.budgetAvailable = false;
        return false;
    }

    m_nrdRetentionStatus.budgetAvailable = true;
    m_nrdRetentionStatus.budgetBytes = info.Budget;
    m_nrdRetentionStatus.usageBytes = info.CurrentUsage;
    headroom = (static_cast<double>(info.Budget) - static_cast<double>(info.CurrentUsage)) /
        static_cast<double>(info.Budget);
    return true;
}

// Called before this recording records anything that could reference an NRD group (where the groups used to be released
// with a GPU wait). M0c.3 Phase B: each group carries the shared ModeResourceResidency, and the least recently active
// inactive group retires through EvaluateModeResourceRetirement: after the 5 s grace period, earlier under DXGI memory
// pressure (below 10% headroom, until above 20%), never while a transition may need it, never after an unconfirmed
// submission, and only once its last use completed (never waiting). Without a budget, at most one inactive group is
// retained (the ER.1 rule, applied through the same evaluation). One eviction per frame lets DXGI usage settle between them.
void Renderer::UpdateNrdRetention(bool runPathTrace)
{
    ++m_nrdRetentionFrame;
    std::optional<NrdRetentionGroup> leastRecent;
    std::uint32_t inactiveGroups = 0;

    for(size_t index = 0; index < m_nrdRetention.size(); ++index)
    {
        const NrdRetentionGroup group = static_cast<NrdRetentionGroup>(index);
        NrdRetentionState& state = m_nrdRetention[index];
        BeginModeResourceRecording(state.residency);

        if(!IsNrdRetentionGroupAllocated(group))
        {
            // Nothing to track until the group is created again; its counters stay.
            state.residency.resident = false;
            state.residency.submissionUncertain = false;
            state.residency.lastUseFence = 0;
            continue;
        }

        state.residency.resident = true;

        if(IsNrdRetentionGroupActive(group, runPathTrace))
        {
            MarkModeResourceUsed(state.residency);
            state.lastActiveFrame = m_nrdRetentionFrame;
            continue;
        }

        // The raw diffuse hit distance group is an input shared by RELAX and the hybrid, not a denoiser of its own: it is
        // not counted against the no-budget limit, so keeping the most recently used denoiser keeps its input as well
        // (it still retires through the grace period or pressure). Counting it made RELAX and its input two groups with
        // the same last-active frame, and the tie evicted RELAX at once.
        if(group != NrdRetentionGroup::RawDiffuseHitDistance)
        {
            ++inactiveGroups;
        }

        if(!state.residency.submissionUncertain && (!leastRecent ||
            state.lastActiveFrame < m_nrdRetention[static_cast<size_t>(*leastRecent)].lastActiveFrame))
        {
            leastRecent = group;
        }
    }

    if(!leastRecent)
    {
        return;
    }

    // ER.1 fallback: without a budget, at most one inactive group is retained, so a second one is due at once.
    double headroom = 1.0;
    const bool budgetAvailable = !m_nrdRetentionBudgetUnavailableForTesting &&
        (m_modeResourceHeadroomOverrideForTesting >= 0.0 || QueryVideoMemoryHeadroom(headroom));
    const bool dueWithoutBudget = !budgetAvailable && inactiveGroups > 1;
    NrdRetentionState& state = m_nrdRetention[static_cast<size_t>(*leastRecent)];
    const ModeResourceDecision decision = EvaluateModeResourceRetirement(state.residency,
        IsNrdRetentionGroupTransitionPending(*leastRecent, runPathTrace), dueWithoutBudget);
    m_nrdRetentionStatus.underPressure = m_modeResourceUnderPressure;

    if(decision != ModeResourceDecision::Retire && decision != ModeResourceDecision::RetireUnderPressure)
    {
        return;
    }

    if(EvictNrdRetentionGroup(*leastRecent, decision == ModeResourceDecision::RetireUnderPressure))
    {
        state.residency.resident = false;
    }
    else
    {
        // Kept (an instance that is not externally synchronized): the evaluation counted a retirement that did not happen.
        --state.residency.retirements;

        if(decision == ModeResourceDecision::RetireUnderPressure)
        {
            --state.residency.pressureRetirements;
        }
    }
}

void Renderer::CommitNrdRetentionSubmission()
{
    for(NrdRetentionState& state : m_nrdRetention)
    {
        CommitModeResourceSubmission(state.residency);
    }
}

// No wait: UpdateNrdRetention proved the group inactive in this recording, confirmed every recording that used it
// submitted, and saw its last submission's fence complete. The instances are externally synchronized, so NRD does not
// wait either; their next creation starts with CLEAR_AND_RESTART like any new instance.
bool Renderer::EvictNrdRetentionGroup(NrdRetentionGroup group, bool underPressure)
{
    TransitionTiming::Scope er1Scope("EvictNrdRetentionGroup");
    const auto synchronized = [](const NrdDenoiser& denoiser)
    {
        return !denoiser.IsInitialized() || denoiser.IsExternallySynchronized();
    };

    // An instance that would wait for the GPU in Destroy is never evicted here; the release paths that drain own it.
    const bool external = synchronized(m_nrdRelaxDenoiser) && synchronized(m_nrdPathTraceDenoiser) &&
        synchronized(m_nrdHybridDenoiser) && synchronized(m_nrdReflectionDenoiser) && synchronized(m_nrdGIDenoiser);

    if(!external)
    {
        Log::Error("An NRD instance eligible for eviction is not externally synchronized; it is kept.");
        return false;
    }

    const char* name = "";
    // NRD's own report of the instances' pools (persistent + transient), which Engine's registry does not track.
    double nrdReportedMegabytes = 0.0;

    switch(group)
    {
    case NrdRetentionGroup::Relax:
        nrdReportedMegabytes = m_nrdRelaxDenoiser.IsInitialized() ? m_nrdRelaxDenoiser.GetTotalMemoryUsageInMb() : 0.0;
        m_nrdRelaxDenoiser.Shutdown();
        m_nrdRelaxResolvedTexture.Shutdown();
        m_nrdRelaxConfidenceOne.Shutdown();
        m_nrdRelaxConfidenceLow.Shutdown();
        m_nrdConfidencePass.Shutdown();
        m_nrdRelaxPreparePass.Shutdown();
        m_nrdRelaxCreationFailed = false;
        m_nrdRelaxHistoryValid = false;
        m_nrdRelaxExecutedLastFrame = false;
        m_nrdRelaxFailure.clear();
        name = "RELAX";
        break;
    case NrdRetentionGroup::RawDiffuseHitDistance:
        m_pathTraceReferencePass.ReleaseRawDiffuseHitDistanceResources();
        name = "raw diffuse hit distance";
        break;
    case NrdRetentionGroup::PathTraceReblur:
        nrdReportedMegabytes = m_nrdPathTraceDenoiser.IsInitialized() ? m_nrdPathTraceDenoiser.GetTotalMemoryUsageInMb() : 0.0;
        m_nrdPathTraceDenoiser.Shutdown();
        m_nrdPathTraceValidationTexture.Shutdown();
        m_nrdPathTracePreparePass.ReleaseTextures();
        m_nrdPathTraceHistoryValid = false;
        m_nrdPathTraceExecutedLastFrame = false;
        name = "path-traced REBLUR";
        break;
    case NrdRetentionGroup::Hybrid:
        // The preparation pass keeps its pipelines (Initialize is a no-op on the next hybrid frame); its textures go.
        nrdReportedMegabytes = m_nrdHybridDenoiser.IsInitialized() ? m_nrdHybridDenoiser.GetTotalMemoryUsageInMb() : 0.0;
        m_nrdHybridDenoiser.Shutdown();
        m_nrdHybridPreparePass.ReleaseTextures();
        m_nrdHybridCreationFailed = false;
        m_nrdHybridHistoryValid = false;
        m_nrdHybridExecutedLastFrame = false;
        m_nrdHybridDispatchedThisFrame = false;
        m_nrdHybridKey.reset();
        name = "path-traced hybrid";
        break;
    case NrdRetentionGroup::EngineDenoiser:
        // Created again by the next temporal or spatial frame (EnsureHistory, EnsureIntermediate), starting a new history.
        m_pathTraceTemporalPass.ReleaseHistory();
        m_pathTraceSpatialPass.ReleaseIntermediate();
        name = "Engine denoiser";
        break;
    case NrdRetentionGroup::Legacy:
        nrdReportedMegabytes = (m_nrdReflectionDenoiser.IsInitialized() ? m_nrdReflectionDenoiser.GetTotalMemoryUsageInMb() : 0.0) +
            (m_nrdGIDenoiser.IsInitialized() ? m_nrdGIDenoiser.GetTotalMemoryUsageInMb() : 0.0);
        m_nrdReflectionDenoiser.Shutdown();
        m_nrdGIDenoiser.Shutdown();
        m_nrdExecutedLastFrame = false;
        name = "legacy REBLUR";
        break;
    case NrdRetentionGroup::Count:
        return false;
    }

    m_nrdRetentionLastEvictedReportedMegabytes = nrdReportedMegabytes;
    Log::Info(std::string("Evicted the inactive ") + name + " NRD resources (" +
        (underPressure ? "video memory pressure" : "retention policy") + "; NRD-reported instance pools " +
        std::to_string(nrdReportedMegabytes) + " MiB).");
    return true;
}

void Renderer::EnsureRtxdiResources()
{
    const MemoryCategoryScope memoryScope(MemoryCategory::PathTracing);

    TransitionTiming::Scope er1Scope("EnsureRtxdiResources");
    if(m_rtxdiResources.IsInitialized() || m_rtxdiResourcesFailed)
    {
        return;
    }

    // Creation only: no GPU work is recorded, so allocating during recording is safe.
    if(!m_rtxdiResources.Initialize(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, m_sceneWidth,
        m_sceneHeight))
    {
        m_rtxdiResourcesFailed = true;
        Log::Error("RTXDI resources unavailable.");
        return;
    }

    Log::Info("RTXDI resources allocated (" + std::to_string(m_rtxdiResources.GetResourceBytes()) + " bytes).");
}

// The primary constructor whose pipeline a DXR lighting mode records with.
PathTracePrimary Renderer::GetLightingModePrimary(RendererLightingMode mode) const
{
    switch(mode)
    {
    case RendererLightingMode::PathTracedRasterPrimaryReSTIRPT:
        return PathTracePrimary::RasterReSTIRDI;
    case RendererLightingMode::PathTracedReference:
    case RendererLightingMode::Legacy:
        break;
    }

    return m_pathTraceReferencePrimary;
}

bool Renderer::IsLightingModeReady(RendererLightingMode mode) const
{
    // M5.1: ReSTIR PT Enhanced needs its own pass instead of the RTXDI reservoirs. Startup work (4.1): and the path tracer's
    // targets, not the ReSTIR DI primary's pipelines, which it never records.
    if(mode == RendererLightingMode::PathTracedRasterPrimaryReSTIRPT)
    {
        // Side fix 3 (2026-12-07): and the RTXDI direct pass's non-extraction pipeline. After Reference initialized the path
        // tracer and the configuration preparation adopted ReSTIR PT's pipelines, this was true without it, so the activation
        // skipped CreateLightingModeResources and a denoiser-off frame (no extraction pipeline) could not record.
        return m_pathTraceReferencePass.IsInitialized() && m_restirPtPass.IsInitialized() &&
            m_pathTraceReferencePass.IsReSTIRDISplitReady();
    }

    return m_pathTraceReferencePass.IsPrimaryReady(GetLightingModePrimary(mode));
}

// Polls the worker for every DXR library the mode needs, never blocking. ER.1 Phase 2: that is the whole set its
// pipelines acquire (GetRequiredLibraries: RayQuery twins, the ReSTIR DI direct and extraction libraries, and those of
// the effective denoiser and SHARC), so CreateLightingModeResources compiles nothing on the render thread.
ShaderLibraryPreparation Renderer::PrepareLightingModeLibraries(RendererLightingMode mode)
{
    TransitionTiming::Scope er1Scope("PrepareLightingModeLibraries", 0.5);
    return PrepareDxrLibraries(GetPathTraceLibraryNeeds(mode, m_pathTraceDenoiserMode, m_sharcSettings.enabled));
}

PathTraceLibraryNeeds Renderer::GetPathTraceLibraryNeeds(RendererLightingMode mode, PathTraceDenoiserMode denoiser,
    bool sharc) const
{
    PathTraceLibraryNeeds needs{};
    needs.primary = GetLightingModePrimary(mode);
    const bool split = needs.primary == PathTracePrimary::RasterReSTIRDI;
    const bool rasterPrimary = split;

    // RecordPathTraceReference: the denoisers record signal extraction; RELAX, the hybrid and their diagnostics also
    // record the raw diffuse hit distance.
    const bool extract = rasterPrimary && denoiser != PathTraceDenoiserMode::Off;
    needs.extraction = extract;
    needs.rawDiffuseHitDistance = extract && (denoiser == PathTraceDenoiserMode::NrdRelax ||
        denoiser == PathTraceDenoiserMode::NrdHybrid || m_nrdHybridDispatchDiagnostic || m_nrdRelaxPrepareDiagnostic ||
        m_nrdRelaxDispatchDiagnostic);
    needs.radianceCache = sharc && rasterPrimary;
    needs.radianceCacheImplementation = m_pathTraceReferencePass.GetRadianceCacheImplementation();
    // Startup work (4.1): ReSTIR PT Enhanced prepares only what its frames dispatch (GetRequiredLibraries).
    needs.restirPt = mode == RendererLightingMode::PathTracedRasterPrimaryReSTIRPT;
    return needs;
}

ShaderLibraryPreparation Renderer::PrepareDxrLibraries(const PathTraceLibraryNeeds& needs, bool background)
{
    ShaderLibraryPreparation combined{};
    combined.state = ShaderLibraryPreparationState::Ready;

    // Without the workers pipelines keep their synchronous first-use creation.
    if(!m_asynchronousDxrPreparation)
    {
        return combined;
    }

    const std::uint64_t resultsTakenBefore = GetDxrResultsTaken();
    const auto readinessRank = [](ShaderLibraryPreparationState state)
    {
        switch(state)
        {
        case ShaderLibraryPreparationState::Ready:
            return 0;
        case ShaderLibraryPreparationState::Queued:
            return 1;
        case ShaderLibraryPreparationState::Compiling:
            return 2;
        case ShaderLibraryPreparationState::PreparingPipelines:
            return 3;
        case ShaderLibraryPreparationState::Failed:
            return 4;
        }

        return 4;
    };

    const std::vector<PathTraceLibraryRequirement> libraries = m_pathTraceReferencePass.GetRequiredLibraries(needs);

    for(size_t index = 0; index < libraries.size(); ++index)
    {
        const PathTraceLibraryRequirement& library = libraries[index];

        if(std::find(m_preparedDxrLibraries.begin(), m_preparedDxrLibraries.end(), library.path) !=
            m_preparedDxrLibraries.end())
        {
            continue;
        }

        ShaderLibraryPreparation preparation =
            m_pathTraceReferencePass.PrepareLibrary(m_shaderLibrary, *m_shaderCompileWorker, library.path);

        // The reference library is listed first (not for ReSTIR PT, which needs none). A new revision of it may fix a
        // sticky reference failure; the next gate retries it.
        if(index == 0 && !needs.restirPt && preparation.acceptedNewRevision && !m_pathTraceReferencePass.IsInitialized() &&
            m_pathTraceStatus.availability == PathTraceReferenceAvailability::Unavailable)
        {
            m_pathTraceStatus.availability = PathTraceReferenceAvailability::NotRequested;
            m_pathTraceStatus.unavailableReason.clear();
        }

        // Startup work (4.6): a required twin (RayQuery first, Editor) that fails to compile switches the Editor back to the
        // TraceRay originals, which the next poll lists and compiles; the request keeps preparing rather than failing.
        if(!library.optional && preparation.state == ShaderLibraryPreparationState::Failed && !m_packagedRuntime &&
            PathTraceReferencePass::IsRayQueryTwinLibrary(library.path) && m_pathTraceReferencePass.AbandonRayQueryFirst())
        {
            Log::Warning("RayQuery library " + library.path.generic_string() + " failed to compile; the TraceRay "
                "visibility fallback is compiled instead.");
            preparation = {};
            preparation.state = ShaderLibraryPreparationState::Queued;
        }

        // A RayQuery twin that fails leaves its pipeline on TraceRay (InitializeVisibilityPipelines warns), as a
        // synchronous failure always did; it does not hold back activation.
        if(library.optional && preparation.state == ShaderLibraryPreparationState::Failed)
        {
            preparation = {};
            preparation.state = ShaderLibraryPreparationState::Ready;
        }

        if(preparation.state == ShaderLibraryPreparationState::Ready)
        {
            m_preparedDxrLibraries.push_back(library.path);
        }

        // Every library is polled so they compile back to back; the least ready one decides.
        if(readinessRank(preparation.state) > readinessRank(combined.state))
        {
            combined = preparation;
        }
    }

    // ER.1 Phase 4: with every library ready, the configuration's DXR pipelines are created in the background; the
    // creation paths then adopt them instead of calling CreateStateObject while recording. Startup work (4.5): the
    // pipelines of the libraries already accepted are queued meanwhile, so creation overlaps the remaining compiles.
    const bool librariesReady = combined.state == ShaderLibraryPreparationState::Ready;

    if(m_pipelineWorkerRunning)
    {
        if(librariesReady)
        {
            combined = m_pathTraceReferencePass.PreparePipelines(*m_pipelineWorker, m_graphicsDevice.GetRayTracingDevice(),
                needs, nullptr, background);
        }
        else if(combined.state != ShaderLibraryPreparationState::Failed)
        {
            m_pathTraceReferencePass.PreparePipelines(*m_pipelineWorker, m_graphicsDevice.GetRayTracingDevice(), needs,
                &m_preparedDxrLibraries, background);
        }
    }

    if(!background)
    {
        RecordDxrPreparation(combined, librariesReady, GetDxrResultsTaken() != resultsTakenBefore);
    }

    return combined;
}

std::uint64_t Renderer::GetDxrResultsTaken() const
{
    const std::uint64_t libraries = m_shaderCompileWorker ? m_shaderCompileWorker->GetTakenCount() : 0;
    const std::uint64_t pipelines = m_pipelineWorker ? m_pipelineWorker->GetTakenCount() : 0;
    return libraries + pipelines;
}

void Renderer::RecordDxrPreparation(const ShaderLibraryPreparation& preparation, bool pipelinePhase, bool tookResult)
{
    switch(preparation.state)
    {
    case ShaderLibraryPreparationState::Ready:
        break;
    case ShaderLibraryPreparationState::Queued:
    case ShaderLibraryPreparationState::Compiling:
    case ShaderLibraryPreparationState::PreparingPipelines:
        m_dxrPreparationReport.waiting = true;
        break;
    case ShaderLibraryPreparationState::Failed:
    {
        if(!tookResult)
        {
            break;
        }

        std::string& failure = pipelinePhase ? m_dxrPreparationReport.pipelineFailure :
            m_dxrPreparationReport.libraryFailure;

        if(failure.empty())
        {
            const std::string_view diagnostic = preparation.diagnostic;
            failure = diagnostic.empty() ? std::string("DXR preparation failed; see the log.") :
                std::string(diagnostic.substr(0, diagnostic.find('\n')));
        }

        break;
    }
    }
}

void Renderer::GetDxrWorkerActivity(AsyncWorkerActivity& libraries, AsyncWorkerActivity& pipelines) const
{
    if(m_shaderCompileWorker)
    {
        m_shaderCompileWorker->GetActivity(libraries);
    }
    else
    {
        libraries = {};
    }

    if(m_pipelineWorker)
    {
        m_pipelineWorker->GetActivity(pipelines);
    }
    else
    {
        pipelines = {};
    }
}

ShaderLibraryPreparation Renderer::PrepareDxrLibraries(RendererLightingMode requestedMode,
    PathTraceDenoiserMode denoiser, bool sharc)
{
    const RendererLightingMode modes[] = {requestedMode, m_lightingModeTransition.GetStatus().active};
    ShaderLibraryPreparation combined{};
    combined.state = ShaderLibraryPreparationState::Ready;

    for(const RendererLightingMode mode : modes)
    {
        if(mode == RendererLightingMode::Legacy)
        {
            continue;
        }

        const ShaderLibraryPreparation preparation = PrepareDxrLibraries(GetPathTraceLibraryNeeds(mode, denoiser, sharc));

        if(preparation.state != ShaderLibraryPreparationState::Ready &&
            combined.state != ShaderLibraryPreparationState::Failed)
        {
            combined = preparation;
        }
    }

    return combined;
}

// ER.1 Phase 2: an NRD denoiser whose libraries (the raw-distance producer for RELAX and the hybrid) are not prepared
// is not switched to: the previous effective denoiser keeps presenting, so no frame records it half-created. A
// request that changes before its libraries are ready is simply never activated.
PathTraceDenoiserMode Renderer::GateDenoiserRequest(RendererLightingMode requestedMode, PathTraceDenoiserMode requested)
{
    const PathTraceDenoiserMode previous = m_pathTraceDenoiserMode;

    if(requested == previous)
    {
        m_denoiserPreparation.clear();
        return requested;
    }

    const ShaderLibraryPreparation preparation =
        PrepareDxrLibraries(requestedMode, requested, m_sharcSettings.enabled);
    std::string status;

    switch(preparation.state)
    {
    case ShaderLibraryPreparationState::Ready:
        if(!m_denoiserPreparation.empty())
        {
            Log::Info("PT denoiser libraries prepared; switching denoiser.");
        }

        m_denoiserPreparation.clear();
        return requested;
    case ShaderLibraryPreparationState::Queued:
    case ShaderLibraryPreparationState::Compiling:
        status = "Preparing the denoiser's shader libraries; the previous denoiser stays active.";
        break;
    case ShaderLibraryPreparationState::PreparingPipelines:
        status = "Preparing the denoiser's DXR pipelines; the previous denoiser stays active.";
        break;
    case ShaderLibraryPreparationState::Failed:
        status = "Denoiser unavailable: its shader libraries or DXR pipelines could not be prepared; the previous denoiser stays active.";
        break;
    }

    if(status != m_denoiserPreparation)
    {
        if(preparation.state == ShaderLibraryPreparationState::Failed)
        {
            Log::Error(status + "\n" + preparation.diagnostic);
        }
        else
        {
            Log::Info(status);
        }
    }

    m_denoiserPreparation = status;
    return previous;
}

// ER.1 Phase 2: SHARC stays effectively off until its training and render libraries are prepared, so no training or
// query pass records with a missing pipeline. Once on, a pending library of a later change keeps it on.
bool Renderer::GateSharcRequest(RendererLightingMode requestedMode, PathTraceDenoiserMode denoiser, bool requested)
{
    const bool previous = m_sharcSettings.enabled;

    if(!requested)
    {
        m_sharcPreparation.clear();
        return false;
    }

    const ShaderLibraryPreparation preparation = PrepareDxrLibraries(requestedMode, denoiser, true);
    std::string status;

    switch(preparation.state)
    {
    case ShaderLibraryPreparationState::Ready:
        if(!m_sharcPreparation.empty())
        {
            Log::Info("SHARC libraries prepared; enabling SHARC.");
        }

        m_sharcPreparation.clear();
        return true;
    case ShaderLibraryPreparationState::Queued:
    case ShaderLibraryPreparationState::Compiling:
        status = "Preparing SHARC's shader libraries; SHARC is not active yet.";
        break;
    case ShaderLibraryPreparationState::PreparingPipelines:
        status = "Preparing SHARC's pipelines; SHARC is not active yet.";
        break;
    case ShaderLibraryPreparationState::Failed:
        status = "SHARC unavailable: its shader libraries or pipelines could not be prepared.";
        break;
    }

    if(status != m_sharcPreparation)
    {
        if(preparation.state == ShaderLibraryPreparationState::Failed)
        {
            Log::Error(status + "\n" + preparation.diagnostic);
        }
        else
        {
            Log::Info(status);
        }
    }

    m_sharcPreparation = status;
    return previous;
}

// The render-thread half of an activation, after the libraries were accepted: the same idempotent creation
// the mode gates perform, ordered so the transition status names each stage. Failures are reported by the
// gates that follow.
void Renderer::CreateLightingModeResources(RendererLightingMode mode)
{
    TransitionTiming::Scope er1Scope("CreateLightingModeResources");
    const PathTracePrimary primary = GetLightingModePrimary(mode);
    const bool restirPt = mode == RendererLightingMode::PathTracedRasterPrimaryReSTIRPT;

    // Startup work (4.1): ReSTIR PT Enhanced creates the path tracer's targets but no primary pipeline; every other mode
    // creates its primary's pipelines (the Camera one included: Initialize no longer builds it).
    if(EnsurePathTraceReference() && !restirPt)
    {
        std::string ignoredFailure;
        m_pathTraceReferencePass.EnsurePrimaryPipeline(m_graphicsDevice, m_shaderLibrary, primary, ignoredFailure);
    }

    m_lightingModeTransition.SetActivationStage(LightingModeTransitionStage::InitializingResources);

    if(mode == RendererLightingMode::PathTracedRasterPrimaryReSTIRPT)
    {
        // M5.1: configuration B's pipelines, light tiles and counters. The configuration's preparation normally adopted the
        // pipelines already (prepared on their worker); only a direct Render caller creates them here, blocking.
        EnsureReSTIRPT();

        // ReSTIR DI estimator update (experimental hybrid): the RTXDI direct pass's pipelines (the split pair; extraction
        // frames add theirs through EnsureSignalExtraction) and resources, which the ReSTIR PT mode otherwise never creates.
        {
            std::string hybridFailure;

            if(m_pathTraceReferencePass.EnsurePrimaryPipeline(m_graphicsDevice, m_shaderLibrary,
                PathTracePrimary::RasterReSTIRDI, hybridFailure))
            {
                EnsureRtxdiResources();
            }
            else
            {
                Log::Warning("ReSTIR PT hybrid: the RTXDI direct pass is unavailable: " + hybridFailure);
            }
        }
    }
    else if(primary == PathTracePrimary::RasterReSTIRDI && m_pathTraceReferencePass.IsPrimaryReady(primary))
    {
        EnsureRtxdiResources();
    }

    m_lightingModeTransition.SetActivationStage(LightingModeTransitionStage::ReadyToActivate);
}

// RTXPT.2: unprojection relative to the camera (the view without its translation), so positions far from
// the world origin keep their precision; callers then place results at the camera position.
static Matrix4 CameraRelativeViewProjection(const Matrix4& view, const Matrix4& projection)
{
    Matrix4 rotationOnlyView = view;
    rotationOnlyView.m[0][3] = 0.0f;
    rotationOnlyView.m[1][3] = 0.0f;
    rotationOnlyView.m[2][3] = 0.0f;
    return projection * rotationOnlyView;
}

static Matrix4 CameraRelativeInverseViewProjection(const Matrix4& view, const Matrix4& projection)
{
    return CameraRelativeViewProjection(view, projection).Inverse();
}

// Guide-only PSR's auxiliary pipelines (the in-place replacement pass), prepared on the pipeline worker.
ShaderLibraryPreparation Renderer::PreparePsrAuxiliary()
{
    const MemoryCategoryScope memoryScope(MemoryCategory::PathTracing);

    ShaderLibraryPreparation result{};
    result.state = ShaderLibraryPreparationState::PreparingPipelines;
    if(m_psrAuxiliaryFailed || !m_pipelineWorkerRunning)
    {
        result.state = ShaderLibraryPreparationState::Failed;
        result.diagnostic = "PSR auxiliary pipeline preparation unavailable";
        return result;
    }
    if(!m_psrAuxiliaryReady)
    {
        const std::string key = "PSR auxiliary pipelines";
        if(m_pipelineWorker->GetState(key) == RayTracingPipelineJobState::Completed)
        {
            auto outcome = m_pipelineWorker->TakeCompleted(key);
            if(!outcome || !outcome->succeeded || outcome->device != m_graphicsDevice.GetRayTracingDevice())
            {
                m_psrAuxiliaryFailed = true;
                result.state = ShaderLibraryPreparationState::Failed;
                result.diagnostic = "PSR auxiliary pipeline compilation failed";
                return result;
            }
            // Nothing in this private bundle was ever bound. Publish only on the renderer thread.
            m_psrInPlaceReplacePass.AdoptPrepared(m_psrPreparedAuxiliary->replacement);
            m_psrAuxiliaryReady = true;
        }
        else if(m_pipelineWorker->GetState(key) == RayTracingPipelineJobState::None)
        {
            auto prepared = std::make_shared<PsrPipelinePreparation>();
            m_psrPreparedAuxiliary = prepared;
            const auto root = m_assetRoot / "Shaders";
            const std::shared_ptr<const std::vector<std::byte>> packagedShaders = m_packagedShaderPayload;
            // The device wrapper is read only (GetDevice); Shutdown joins the worker before releasing it.
            auto* device = &m_graphicsDevice;
            RayTracingPipelineRequest request{};
            request.key = key;
            request.device = m_graphicsDevice.GetRayTracingDevice();
            request.prepareAuxiliary = [prepared, root, device, packagedShaders]()
            {
                ShaderLibrary shaders;
                const bool shadersReady = packagedShaders ? shaders.InitializePackaged(*packagedShaders) :
                    shaders.Initialize(root);
                // Guide-only PSR needs the replacement pass alone (the denoisers' PSR variants were retired with PSR's
                // mirror lighting on 2026-12-02).
                const bool ready = shadersReady && prepared->replacement.Initialize(device->GetDevice(), shaders);
                shaders.Shutdown();
                return ready;
            };
            if(!m_pipelineWorker->Submit(std::move(request))) m_psrAuxiliaryFailed = true;
        }
    }
    if(m_psrAuxiliaryReady)
    {
        result.state = ShaderLibraryPreparationState::Ready;
    }
    return result;
}

// PSR.2 Stage 2 (development prototype): the in-place replacement pass, after EndGeometryPass, with this frame's
// per-object transforms (the geometry pass's ObjectConstants, indexed by TLAS InstanceID = render-object index), its
// motion matrices (the geometry pass's CameraConstants) and its TLAS.
bool Renderer::RecordPsrInPlaceReplacement(ID3D12GraphicsCommandList* commandList, const Scene& scene,
    const Matrix4& view, const Matrix4& renderProjection, const Vector3& cameraPosition,
    const CameraConstants& cameraConstants)
{
    const RenderSlotView slots(scene);
    const D3D12_GPU_VIRTUAL_ADDRESS topLevel = m_rayTracingScene.GetTopLevel().GetGPUAddress();

    if(slots.Count() == 0 || topLevel == 0)
    {
        return false;
    }

    std::vector<PsrInPlaceReplacePass::ObjectTransform> transforms(slots.Count());

    for(std::size_t index = 0; index < slots.Count(); ++index)
    {
        const SlotTransformCache::Matrices& matrices = m_slotTransforms.Get(slots, index);
        transforms[index].model = matrices.model;
        transforms[index].normalMatrix = matrices.normalMatrix;
        const Matrix4 previousModel = m_slotTransforms.GetPrevious(slots, index);
        // An unchanged object gets the exact identity, so static geometry has exactly zero object motion (PSR.1b).
        const bool unchanged = std::memcmp(matrices.model.m, previousModel.m, sizeof(previousModel.m)) == 0;
        transforms[index].currentToPrevious = unchanged ? Matrix4::Identity() : previousModel * matrices.model.Inverse();
    }

    PsrInPlaceReplacePass::Constants constants{};
    constants.cameraRelativeViewProjection = CameraRelativeViewProjection(view, renderProjection);
    constants.inverseCameraRelativeViewProjection = CameraRelativeInverseViewProjection(view, renderProjection);
    constants.unjitteredViewProjection = cameraConstants.unjitteredViewProjection;
    constants.previousViewProjection = cameraConstants.previousViewProjection;
    // DLSS: the mirror's recovered texture samples use the geometry pass's bias, as Triangle.hlsl's do.
    constants.textureMipBias = cameraConstants.textureMipBias;

    for(int column = 0; column < 4; ++column)
    {
        constants.viewDepthRow[column] = cameraConstants.view.m[2][column];
        constants.previousViewDepthRow[column] = cameraConstants.previousView.m[2][column];
    }

    constants.materialBufferIndex = CurrentMaterialBuffer().GetDescriptorIndex();
    constants.materialTableIndex = m_materialTables.GetMissingEnergyTexture().GetDescriptorIndex();
    constants.materialAverageTableIndex = m_materialTables.GetAverageTexture().GetDescriptorIndex();
    constants.materialTableCosineMapping = static_cast<std::uint32_t>(m_materialTables.GetCosineMapping());
#ifndef NDEBUG
    // M0c.4 (GBV #940): the replacement's surfaces read these as Texture2D<float2>; an absent or zero index reads another
    // resource (descriptor 0 is a 3D texture).
    ENGINE_ASSERT(IsValidMaterialTableDescriptor(m_materialTables.GetMissingEnergyTexture()) &&
        IsValidMaterialTableDescriptor(m_materialTables.GetAverageTexture()));
#endif
    constants.diagnosticHitsIndex = m_psrDiagnosticHits ? m_psrDiagnosticHits->GetUAVDescriptorIndex() : 0u;

    // The diagnostic variant samples at PSR.1's reflected-hit UV; without PSR.1's records it reads its own buffer, whose
    // state words are never 1 for the probe's purpose (the harness only uses the probe after a PSR.1 frame).
    if(m_psrDiagnosticHits)
    {
        // (PSR.1 was retired on 2026-12-02: the diagnostic variant reads its own buffer.)
        constants.psr1RecordsIndex = constants.diagnosticHitsIndex;
    }
    constants.cameraPosition[0] = cameraPosition.x;
    constants.cameraPosition[1] = cameraPosition.y;
    constants.cameraPosition[2] = cameraPosition.z;
    constants.identityIndex = m_gBuffer.GetIdentity().GetSRVIndex();
    constants.layerMapUVOutputIndex = m_layerMapsThisFrame ? m_layerMapTarget.GetUAVIndex() : UINT32_MAX;
    const bool vertexColors = m_vertexColorPrimaryThisFrame != UINT_MAX;
    constants.vertexColorOutputIndex = vertexColors ? m_vertexColorTarget.GetUAVIndex() : UINT32_MAX;
    constants.instanceDataIndex = m_rayTracingScene.GetInstanceDataDescriptorIndex();
    constants.transformCount = static_cast<std::uint32_t>(transforms.size());
    constants.resolution[0] = m_sceneWidth;
    constants.resolution[1] = m_sceneHeight;

#ifndef NDEBUG
    ValidatePsrFrameRecords();
#endif

    const D3D12_GPU_VIRTUAL_ADDRESS constantsAddress = m_uploadBuffer.Allocate(&constants, sizeof(constants),
        D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    const D3D12_GPU_VIRTUAL_ADDRESS transformsAddress = m_uploadBuffer.Allocate(transforms.data(),
        transforms.size() * sizeof(PsrInPlaceReplacePass::ObjectTransform), D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT);

    // Guide-only PSR: RR's inputs recover each mirror with this pass's camera and transforms.
    if(m_psrGuideOnlyThisFrame && constantsAddress != 0 && transformsAddress != 0)
    {
        m_psrGBufferTransformsAddress = transformsAddress;

        PsrDenoiseConstants denoise{};
        denoise.cameraRelativeViewProjection = constants.cameraRelativeViewProjection;
        denoise.inverseCameraRelativeViewProjection = constants.inverseCameraRelativeViewProjection;
        std::copy(std::begin(constants.cameraPosition), std::end(constants.cameraPosition), denoise.cameraPosition);
        denoise.identityIndex = constants.identityIndex;
        denoise.transformCount = constants.transformCount;
        denoise.instanceDataIndex = constants.instanceDataIndex;
        denoise.materialBufferIndex = constants.materialBufferIndex;
        denoise.materialTableIndex = m_materialTables.GetMissingEnergyTexture().GetDescriptorIndex();
        denoise.materialAverageTableIndex = m_materialTables.GetAverageTexture().GetDescriptorIndex();
        denoise.materialTableCosineMapping = static_cast<std::uint32_t>(m_materialTables.GetCosineMapping());
        denoise.resolution[0] = m_sceneWidth;
        denoise.resolution[1] = m_sceneHeight;
        denoise.textureMipBias = constants.textureMipBias;
        m_psrDenoiseConstantsAddress = m_psrGBufferTransformsAddress != 0 ? m_uploadBuffer.Allocate(&denoise,
            sizeof(denoise), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT) : 0;
    }

    // Layer maps: a replacement of a mapped material stores its own texture coordinates for RR's guides.
    const D3D12_RESOURCE_STATES layerMapState = m_layerMapTarget.GetState();

    if(m_layerMapsThisFrame)
    {
        m_layerMapTarget.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }

    // Vertex colours: likewise its colour.
    const D3D12_RESOURCE_STATES vertexColorState = m_vertexColorTarget.GetState();

    if(vertexColors)
    {
        m_vertexColorTarget.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }

    const bool replaced = m_psrInPlaceReplacePass.Execute(commandList, m_gBuffer, constantsAddress, transformsAddress,
        topLevel, m_sceneWidth, m_sceneHeight, m_psrDiagnosticHits, m_psrChainThisFrame >= 2u);

    if(m_layerMapsThisFrame)
    {
        m_layerMapTarget.Transition(commandList, layerMapState);
    }

    if(vertexColors)
    {
        m_vertexColorTarget.Transition(commandList, vertexColorState);
    }

    return replaced;
}

void Renderer::InvalidatePreviousGBufferHistory()
{
    m_previousGBufferValid = false;
    m_pendingPreviousGBufferCopy.reset();

    // RTXPT D.2B: temporal history is validated against the previous G-buffer, so it never outlives it (scene
    // history resets, camera cuts, resize, failed frames, path-tracing entry and primary changes). NRD.4B: neither does
    // REBLUR's. NRD.RELAX.3: nor RELAX's.
    m_pathTraceTemporalPass.InvalidateHistory();
    m_nrdPathTraceHistoryValid = false;
    m_nrdRelaxHistoryValid = false;
    m_nrdHybridHistoryValid = false;
}

void Renderer::RecordPreviousGBufferCopy(ID3D12GraphicsCommandList* commandList, const PreviousGBufferCamera& camera)
{
    if(!m_previousGBufferHistory.IsInitialized())
    {
        return;
    }

    // Never the read slot: this frame's consumers may still read it earlier in the same command list.
    const unsigned int writeSlot = 1u - m_previousGBufferReadSlot;

    if(!m_previousGBufferHistory.RecordCopy(commandList, m_gBuffer, writeSlot))
    {
        return;
    }

    m_pendingPreviousGBufferCopy = PendingPreviousGBufferCopy{writeSlot, camera};
    ++m_previousGBufferCopiesRecorded;
}

void Renderer::CommitPreviousGBufferCopy()
{
    if(!m_pendingPreviousGBufferCopy)
    {
        return;
    }

    const PendingPreviousGBufferCopy& pending = *m_pendingPreviousGBufferCopy;
    m_previousGBufferReadSlot = pending.slot;
    m_previousGBufferCameras[pending.slot] = pending.camera;
    m_previousGBufferValid = true;
    ++m_previousGBufferCopiesSubmitted;
    m_pendingPreviousGBufferCopy.reset();
}

bool Renderer::TryGetPreviousGBuffer(PreviousGBufferView& view) const
{
    if(!m_previousGBufferValid || !m_previousGBufferHistory.IsInitialized())
    {
        return false;
    }

    const PreviousGBufferHistory::Slot& slot = m_previousGBufferHistory.GetSlot(m_previousGBufferReadSlot);
    view.depthIndex = slot.depth.GetDescriptorIndex();
    view.surfaceIndex = slot.surface.GetDescriptorIndex();
    view.geometricNormalIndex = slot.geometricNormal.GetDescriptorIndex();
    view.materialIndex = slot.material.GetDescriptorIndex();
    view.camera = m_previousGBufferCameras[m_previousGBufferReadSlot];
    return true;
}

// Startup work (4.1): the prerequisites every raster-primary mode shares, without any pipeline: DXR, the G-buffer, the
// material count and the path tracer's targets. Empty when they hold, else why not.
std::string Renderer::RasterPrimaryPrerequisiteFailure()
{
    if(!m_graphicsDevice.SupportsRayTracing())
    {
        return "Ray tracing is not supported.";
    }

    if(m_gBuffer.GetDepth().GetResource() == nullptr || m_gBuffer.GetSurface().GetResource() == nullptr ||
        m_gBuffer.GetMaterial().GetResource() == nullptr || m_gBuffer.GetGeometricNormal().GetResource() == nullptr)
    {
        return "The G-buffer is not available.";
    }

    if(m_materialPublication.desired.size() > PathTraceRasterPrimaryMaximumMaterials)
    {
        return std::to_string(m_materialPublication.desired.size()) + " materials exceed the " +
            std::to_string(PathTraceRasterPrimaryMaximumMaterials) + " indices the G-buffer stores exactly.";
    }

    // The path tracer's own gate: material tables and its resources. Its failure is sticky, so this does not retry every
    // frame.
    if(!EnsurePathTraceReference())
    {
        return "Reference path tracer unavailable: " + m_pathTraceStatus.unavailableReason;
    }

    return {};
}

// M5.1 ReSTIR PT Enhanced (configuration B): the raster-primary prerequisites (configuration B records the ReSTIR DI
// primary's G-buffer path, targets and denoisers), then its own pass. Packaged games run it from the
// cooked production kernels (PackagedShaderInventory's ReSTIR PT rows).
void Renderer::EvaluatePathTraceReSTIRPT()
{
    // Startup work (4.1): the raster-primary prerequisites without any primary pipeline (configuration B records the ReSTIR
    // DI primary's G-buffer path and targets, but none of its DXR pipelines).
    PathTraceModeAvailability& status = m_restirPtAvailability;
    const PathTraceModeAvailability previous = status;

    if(std::string prerequisite = RasterPrimaryPrerequisiteFailure(); !prerequisite.empty())
    {
        status = {PathTraceRasterPrimaryAvailability::Unavailable, std::move(prerequisite)};
    }
    else if(!EnsureReSTIRPT())
    {
        status = {PathTraceRasterPrimaryAvailability::Unavailable, "ReSTIR PT: " + m_restirPtPass.GetFailure()};
    }
    else
    {
        status = {PathTraceRasterPrimaryAvailability::Available, std::string()};
    }

    if(status != previous)
    {
        if(status.availability == PathTraceRasterPrimaryAvailability::Available)
        {
            Log::Info("Path Tracing available.");
        }
        else
        {
            Log::Info("Path Tracing unavailable, rendering Legacy: " + status.reason);
        }
    }
}

// M5.1: records a configuration B frame in the split passes' place, inside the PathTraceReference region: this frame's light
// tiles from the light sampling published for exactly this table, then the unified initial path sampling into the path
// tracer's own targets. A frame without published light sampling for a table that has lights records nothing and logs once
// (the finite table lights could not be sampled; rendering them incompletely would be silently biased).
// The adaptive light sampler (RESTIR_PT_LIST_PROTOTYPE, see ShaderCompiler) builds only ReSTIR PT's ReGIR header (presample
// flag 16) unless a mode reads the slots: the list walk reads none.
// ReGIR architecture investigation (experimental): ENGINE_RESTIR_PT_REGIR_STRATIFIED=1 stratifies ReSTIR PT's exact slots
// (presample flag 32).
static bool ReGIRStratifiedExperiment()
{
    static const bool enabled = []
    {
        // Default on (user decision 2026-11-23); ENGINE_RESTIR_PT_REGIR_STRATIFIED=0 restores independent slot draws.
        const char* value = std::getenv("ENGINE_RESTIR_PT_REGIR_STRATIFIED");
        return !(value && std::string(value) == "0");
    }();
    return enabled;
}

// The adaptive light sampler's research modes (ENGINE_RESTIR_PT_LIST_MODE, ';'-separated; RESTIR_PT_LIST_* in
// RestirPtInitialBody.hlsli). Unset: production, the adaptive walk at x1 and uniform list draws at deeper vertices.
// A value without "x1": the adaptive walk at every vertex (the research report's upper bound).
struct ReGIRListMode
{
    bool x1Only = true;
};

static const ReGIRListMode& ReGIRListModeFromEnvironment()
{
    static const ReGIRListMode mode = []
    {
        ReGIRListMode parsed;
        const char* value = std::getenv("ENGINE_RESTIR_PT_LIST_MODE");

        if(value == nullptr)
        {
            return parsed;
        }

        const std::string text(value);
        parsed.x1Only = text.find("x1") != std::string::npos;

        // The single-pass, two-pass and compact-record samplers, ReGIR slots at deeper vertices and the M override no
        // longer exist (deepregir: measured 2026-11-24, no gain under the current defaults).
        const bool removedMode = text.find("single") != std::string::npos ||
            text.find("fallback") != std::string::npos || text.find("compact") != std::string::npos ||
            text.find("deepregir") != std::string::npos;

        if(removedMode || std::getenv("ENGINE_RESTIR_PT_LIST_M") != nullptr)
        {
            Log::Warning("ENGINE_RESTIR_PT_LIST_MODE: single, fallback, compact, deepregir and ENGINE_RESTIR_PT_LIST_M "
                "were removed; only x1 is read.");
        }

        return parsed;
    }();
    return mode;
}

// packaged: a packaged game's cooked kernels always have the adaptive sampler compiled in (ShaderCompiler's
// ProductionArgumentsScope), so the switch is not read there.
static bool ReGIRListPrototype(bool packaged)
{
    static const bool enabled = [packaged]
    {
        // Default on (user decision 2026-11-23); ENGINE_RESTIR_PT_LIST_PROTOTYPE=0 compiles the adaptive sampler out.
        const char* value = packaged ? nullptr : std::getenv("ENGINE_RESTIR_PT_LIST_PROTOTYPE");
        return !(value && std::string(value) == "0");
    }();
    return enabled;
}

void Renderer::RecordReSTIRPTFrame(ID3D12GraphicsCommandList* commandList, unsigned int frameIndex,
    D3D12_GPU_VIRTUAL_ADDRESS constantsAddress, D3D12_GPU_VIRTUAL_ADDRESS sceneLightConstantsAddress,
    const FrameLighting& frameLighting, const PathTraceReferenceSettings& settings, std::uint32_t frameSamples,
    const Matrix4& view, const Matrix4& projection, bool extract, bool rawExtraction)
{
    m_restirPtFrameLastFrame = false;

    // Window noise: the Editor's bounce stability settings (the bounce kernel keeps no history, so they apply at once).
    const DebugUI::PathStabilitySettings& stability = m_debugUI.GetPathStability();
    m_restirPtSettings.chainMeshLights = stability.chainMeshLights;
    m_restirPtSettings.roughnessFloor = stability.roughnessFloor;
    m_restirPtSettings.indirectLimit = stability.indirectLimit;

    // Residual boiling P1: the Editor's mirror-chain x1 sampling, applied only when it changes (proposal only, so the
    // history is kept).
    if(const bool mirrorX1 = m_debugUI.GetRestirPtMirrorX1(); mirrorX1 != m_restirPtUiMirrorX1)
    {
        m_restirPtUiMirrorX1 = mirrorX1;
        m_restirPtSettings.mirrorChainX1Sampling = mirrorX1;
    }

    // P-03: the Editor's path-traced glass reflection floor, applied only when it changes.
    if(const bool floor = m_debugUI.GetRestirPtGlassReflectionFloor(); floor != m_restirPtUiGlassReflectionFloor)
    {
        m_restirPtUiGlassReflectionFloor = floor;
        m_restirPtSettings.glassReflectionFloor = floor;
    }

    // M5.6 O0: the Editor's ReGIR light candidates, applied only when it changes.
    if(const bool regir = m_debugUI.GetRestirPtRegir(); regir != m_restirPtUiRegir)
    {
        m_restirPtUiRegir = regir;
        m_restirPtSettings.regir = regir;
    }

    // M5.6 flashing fix: the Editor's ReGIR slots per cell, applied only when it changes (clamped to the buffer's capacity
    // when the slots are built).
    if(const std::uint32_t slots = m_debugUI.GetRestirPtRegirSlots(); slots != m_restirPtUiRegirSlots)
    {
        m_restirPtUiRegirSlots = slots;
        m_restirPtSettings.regirSlots = slots;
    }

    // M5.6 O0.2: the Editor's spot-cone bound and direct fetch, applied only when they change.
    if(const bool cone = m_debugUI.GetRestirPtRegirCone(); cone != m_restirPtUiRegirCone)
    {
        m_restirPtUiRegirCone = cone;
        m_restirPtSettings.regirCone = cone;
    }

    if(const bool exact = m_debugUI.GetRestirPtRegirExact(); exact != m_restirPtUiRegirExact)
    {
        m_restirPtUiRegirExact = exact;
        m_restirPtSettings.regirExactProposal = exact;
    }

    if(const bool spotTarget = m_debugUI.GetRestirPtRegirSpotTarget(); spotTarget != m_restirPtUiRegirSpotTarget)
    {
        m_restirPtUiRegirSpotTarget = spotTarget;
        m_restirPtSettings.regirSpotTarget = spotTarget;
    }

    if(const bool sharc = m_debugUI.GetRestirPtSharc(); sharc != m_restirPtUiSharc)
    {
        // The SHARC radiance cache's switch drops ReSTIR PT's reservoirs (they hold cache endings), RR's history and the
        // accumulation, like the sampler switch below; the cache itself is released while off.
        m_restirPtUiSharc = sharc;
        m_restirPtSettings.sharc = sharc;
        m_upscalerHistoryResetPending = true;
        m_pathTraceResetPending = true;
    }

    if(const bool list = m_debugUI.GetRestirPtRegirList(); list != m_restirPtUiRegirList)
    {
        // Switching samplers drops ReSTIR PT's reservoirs, RR's history (InReset) and the accumulation, so a comparison
        // never shows one sampler's history under the other.
        m_restirPtUiRegirList = list;
        m_restirPtSettings.regirListPrototype = list;
        m_upscalerHistoryResetPending = true;
        m_pathTraceResetPending = true;
    }

    if(const bool direct = m_debugUI.GetRestirPtRegirDirect(); direct != m_restirPtUiRegirDirect)
    {
        m_restirPtUiRegirDirect = direct;
        m_restirPtSettings.regirDirectFetch = direct;
    }

    // M5.6 O0.1: the Editor's ReGIR grid, applied only when it changes.
    if(const std::uint32_t window = m_debugUI.GetRestirPtRegirWindow(); window != m_restirPtUiRegirWindow)
    {
        m_restirPtUiRegirWindow = window;
        m_restirPtSettings.regirWindow = window;
    }

    if(!EnsureReSTIRPT() || !m_restirPtPass.EnsureReservoirs(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap,
        m_sceneWidth, m_sceneHeight))
    {
        return;
    }

    // Material tiers: the layered kernels only while this frame's material table has a coat, fuzz, thin film or
    // anisotropic material, the relief kernels only while it has a parallax material (each prepared on first need).
    UpdateReSTIRPTTierPipelines();
    m_restirPtPass.SetMaterialTier(NeededReSTIRPTMaterialTier());

    // Startup work (4.2): a development switch whose kernels are not prepared yet is off for this recording (its group is
    // prepared meanwhile; the production kernels render). The requested settings are restored when the recording ends.
    UpdateReSTIRPTKernelGroups();
    struct RequestedSettings
    {
        ReSTIRPTSettings& live;
        ReSTIRPTSettings requested;
        ~RequestedSettings() { live = requested; }
    } requestedSettings{m_restirPtSettings, m_restirPtSettings};
    m_restirPtPass.RestrictToAdoptedKernels(m_restirPtSettings);

    const std::uint32_t tableLights = frameLighting.table.lightCount;
    const bool samplingPublished = m_lightSamplingReport.available && m_lightSamplingPublishedLightCount == tableLights;

    if(tableLights != 0 && !samplingPublished)
    {
        if(!m_restirPtSamplingFailureLogged)
        {
            Log::Error("ReSTIR PT (configuration B): no light sampling was published for this frame's " +
                std::to_string(tableLights) + " Lights; the frame is not recorded.");
            m_restirPtSamplingFailureLogged = true;
        }

        // M5.2: no reservoirs are written, so the committed ones would no longer belong to the immediately preceding frame.
        return;
    }

    m_restirPtSamplingFailureLogged = false;
    const std::uint32_t lightSamplingIndex = samplingPublished ? m_frameLightSamplingBufferIndex : 0xFFFFFFFFu;
    ++m_restirPtFrame;

    m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::RestirPtLightTiles);
    m_restirPtPass.RecordLightTiles(commandList, m_uploadBuffer, lightSamplingIndex, tableLights,
        m_restirPtFrame * 0x9E3779B9u);
    m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::RestirPtLightTiles);

    // M5.6 O0: the shared ReGIR slots (PrepareReGIRFrame applies ENGINE_REGIR, the local-light threshold and the published
    // light sampling) and ReSTIR PT's light map for them; both or neither (then the light tiles are used everywhere).
    std::uint32_t regirSlotsIndex = 0xFFFFFFFFu;
    std::uint32_t regirLightsIndex = 0xFFFFFFFFu;

    if(m_restirPtSettings.regir && samplingPublished)
    {
        m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::RestirPtReGIR);
        const std::uint32_t slots = PrepareReGIRFrame(commandList, frameLighting, m_frameCameraPosition, true,
            m_restirPtSettings.regirWindow, (m_restirPtSettings.regirCone ? 1u : 0u) |
            (m_restirPtSettings.regirDirectFetch ? 2u : 0u) | (m_restirPtSettings.regirExactProposal ? 4u : 0u) |
            (m_restirPtSettings.regirSpotTarget ? 8u : 0u) |
            (ReGIRListPrototype(m_packagedRuntime) && m_restirPtSettings.regirListPrototype ? 16u : 0u) |
            (ReGIRStratifiedExperiment() ? 32u : 0u),
            m_restirPtSettings.regirSlots);

        if(slots != UINT_MAX)
        {
            regirLightsIndex = m_restirPtPass.RecordReGIRLights(commandList, m_uploadBuffer, lightSamplingIndex, tableLights);
            regirSlotsIndex = regirLightsIndex != 0xFFFFFFFFu ? slots : 0xFFFFFFFFu;
        }

        m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::RestirPtReGIR);
    }

    m_restirPtReGIRLastFrame = regirSlotsIndex != 0xFFFFFFFFu;


    const bool geometryThisFrame = m_restirPtGeometryFrame == m_gpuProfilerFrameSerial;

    // Path Tracing (the hybrid): no reservoirs, history or reuse in the bounce kernel (plain ReSTIR PT's were retired on
    // 2026-12-02): every candidate path is accumulated.
    ReSTIRPTConstants constants = m_restirPtPass.MakeConstants(m_restirPtSettings, extract, rawExtraction,
        lightSamplingIndex, tableLights, m_restirPtFrame, settings.russianRouletteDepth);
    constants.regirSlotsIndex = regirSlotsIndex;
    constants.regirLightsIndex = regirLightsIndex;

    // The adaptive light sampler: bit 2 on (the Editor's "Adaptive x1 light sampling"), bit 4 at x1 only (RESTIR_PT_LIST_ON
    // and _X1_ONLY in RestirPtInitialBody.hlsli).
    const ReGIRListMode& listMode = ReGIRListModeFromEnvironment();
    const std::uint32_t listModeBits = 4u | (listMode.x1Only ? 16u : 0u);
    // Bit 10: residual boiling P1, x1's light sampler at the first non-delta vertex of camera mirror chains (applies to the
    // list sampler and the light tiles alike).
    constexpr std::uint32_t mirrorChainX1Bit = 1024u;
    // Bit 11: emissive mesh lights sampled there too (RESTIR_PT_CHAIN_MESH_LIGHTS).
    constexpr std::uint32_t chainMeshLightsBit = 2048u;
    // (Bits 0 and 1, the M5.6 x1 exact check and the point-light-noise log, and bits 11-12, the light-traced bounce test,
    // belonged to plain ReSTIR PT's investigations and were retired with it on 2026-12-02.)
    constants.regirPadding[0] = (ReGIRListPrototype(m_packagedRuntime) && m_restirPtSettings.regirListPrototype ? listModeBits : 0u) |
        (m_restirPtSettings.mirrorChainX1Sampling ? mirrorChainX1Bit : 0u) |
        (m_restirPtSettings.chainMeshLights ? chainMeshLightsBit : 0u);
    // Window noise: path regularization, and the indirect limit in this frame's render units.
    constants.roughnessFloor = m_restirPtSettings.roughnessFloor;
    constexpr float indirectLimitReferenceEV100 = 10.0f;
    constants.indirectLimit = m_restirPtSettings.indirectLimit * m_emissionRenderScale /
        static_cast<float>(Photometry::RenderScale(indirectLimitReferenceEV100));

    // The SHARC radiance cache: this frame's, resolved before configuration B's kernels (sharcCapacity 0: none).
    if(m_restirPtSharcConstants)
    {
        const SharcCache::Constants& sharc = *m_restirPtSharcConstants;
        constants.sharcHashEntriesIndex = sharc.hashEntriesIndex;
        constants.sharcAccumulationIndex = sharc.accumulationIndex;
        constants.sharcResolvedIndex = sharc.resolvedIndex;
        constants.sharcCapacity = sharc.capacity;
        constants.sharcCameraPosition[0] = sharc.cameraPosition[0];
        constants.sharcCameraPosition[1] = sharc.cameraPosition[1];
        constants.sharcCameraPosition[2] = sharc.cameraPosition[2];
        constants.sharcSceneScale = sharc.sceneScale;
        constants.sharcRadianceScale = sharc.radianceScale;
    }
    // M5.6 B4 cost attribution (diagnostic only, biased): ENGINE_RESTIR_PT_DIAG_SKIP_DISTANT = 1 sun NEE, 2 environment NEE,
    // 3 both skipped (timing comparisons only; never a rendering mode).
    static const std::uint32_t skipDistant = []
    {
        const char* value = std::getenv("ENGINE_RESTIR_PT_DIAG_SKIP_DISTANT");
        return value && *value ? static_cast<std::uint32_t>(std::strtoul(value, nullptr, 0)) & 3u : 0u;
    }();
    // M5.6 B4a: ENGINE_RESTIR_PT_ENV_SEARCH=8ary (experimental, identical samples) and ENGINE_RESTIR_PT_DIAG_ENV (bits
    // 2-5 of restirPtDiagnosticFlags; diagnostic only, biased: timing attribution of the environment sampler).
    static const std::uint32_t environmentFlags = []
    {
        const char* search = std::getenv("ENGINE_RESTIR_PT_ENV_SEARCH");
        const char* diagnostic = std::getenv("ENGINE_RESTIR_PT_DIAG_ENV");
        const std::uint32_t eightAry = search && std::string(search) == "8ary" ? 64u : 0u;
        const std::uint32_t parts = diagnostic && *diagnostic ?
            (static_cast<std::uint32_t>(std::strtoul(diagnostic, nullptr, 0)) & 15u) << 2 : 0u;
        return eightAry | parts;
    }();
    // RT perf diagnostics: ENGINE_RTPERF_DIAG bits 0-3 become bits 16-19 of restirPtDiagnosticFlags (RestirPtInitialBody.hlsli
    // RESTIR_PT_RTPERF_*, read by the relief tiers: 0 the secondary parallax march at every hit, 1 none, 2/3 no primary relief
    // tests), and ENGINE_RTPERF_DISTANT_PMIN (percent, 1-100; default 10) bits 24-30, the distant-light roulette's minimum
    // probability.
    static const std::uint32_t rtperfFlags = []
    {
        const char* value = std::getenv("ENGINE_RTPERF_DIAG");
        const char* minimum = std::getenv("ENGINE_RTPERF_DISTANT_PMIN");
        const std::uint32_t bits = value && *value ? (static_cast<std::uint32_t>(std::strtoul(value, nullptr, 0)) & 15u) << 16 : 0u;
        const std::uint32_t percent = minimum && *minimum ?
            std::min<std::uint32_t>(static_cast<std::uint32_t>(std::strtoul(minimum, nullptr, 0)), 100u) : 0u;
        return bits | (percent << 24);
    }();
    constants.diagnosticFlags = skipDistant | environmentFlags | rtperfFlags;

    constants.motionIndex = m_gBuffer.GetMotion().GetSRVIndex();
    // M5.4 C6: the current camera-relative view-projection and the raster identity (dual motion vectors).
    const Matrix4 cameraRelativeViewProjection = CameraRelativeViewProjection(view, projection);
    std::memcpy(constants.cameraRelativeViewProjection, &cameraRelativeViewProjection, sizeof(float) * 16);
    constants.identityIndex = m_gBuffer.GetIdentity().GetSRVIndex();
    // Linear depth along each camera's forward axis (row 2 of a left-handed view, as Matrix4::LookAt builds it).
    constants.cameraForward[0] = view.m[2][0];
    constants.cameraForward[1] = view.m[2][1];
    constants.cameraForward[2] = view.m[2][2];


    if(m_restirPtTransforms.empty())
    {
        m_restirPtTransforms.assign(1, ReSTIRPTInstanceTransform{});
    }

    constants.reconnectionMinDistance = m_restirPtReconnectionMinDistance;
    constants.transformCount = static_cast<std::uint32_t>(m_restirPtTransforms.size());

    // The geometry-change bits were read by temporal reuse only (retired on 2026-12-02): the binding gets a valid root SRV.
    D3D12_GPU_VIRTUAL_ADDRESS geometryChangesAddress = 0;

    // The bounce split (R-41).
    if(!m_restirPtPass.EnsureBounceSplit(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap))
    {
        Log::Error("ReSTIR PT (configuration B): the bounce kernels' pixel list or dispatch arguments could not be created.");
        return;
    }

    PathTraceReferencePass::BounceSplit split;
    constants.bounceListIndex = m_restirPtPass.GetBounceList().GetUAVDescriptorIndex();
    constants.regirPadding[1] = m_restirPtPass.GetBounceArguments().GetUAVDescriptorIndex();
    split.signature = m_restirPtPass.GetBounceSignature();
    split.list = &m_restirPtPass.GetBounceList();
    split.arguments = &m_restirPtPass.GetBounceArguments();

    for(std::uint32_t sample = 0; sample < frameSamples; ++sample)
    {
        constants.bounceSample = sample;
        const D3D12_GPU_VIRTUAL_ADDRESS sampleAddress = m_uploadBuffer.Allocate(&constants, sizeof(constants),
            D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

        if(sampleAddress == 0)
        {
            Log::Error("ReSTIR PT (configuration B): its constants could not be allocated.");
            return;
        }

        split.constants.push_back(sampleAddress);
    }

    const D3D12_GPU_VIRTUAL_ADDRESS transformsAddress = m_uploadBuffer.Allocate(m_restirPtTransforms.data(),
        m_restirPtTransforms.size() * sizeof(ReSTIRPTInstanceTransform), D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT);

    if(transformsAddress == 0)
    {
        Log::Error("ReSTIR PT (configuration B): its instance transforms could not be allocated.");
        return;
    }

    if(geometryChangesAddress == 0)
    {
        geometryChangesAddress = transformsAddress; // A valid root SRV; never read with no words.
    }

    m_restirPtPass.PrepareInitialPass(commandList);
    // Material tiers: the layered kernels only while this frame's material table has a coat, fuzz, thin film or
    // anisotropic material, the relief kernels only while it has a parallax material (each prepared on first need).
    m_restirPtPass.SetMaterialTier(NeededReSTIRPTMaterialTier());

    split.first = &m_restirPtPass.GetBounceFirstPipeline();
    split.second[0] = &m_restirPtPass.GetBounceSecondPipeline(true);
    split.second[1] = &m_restirPtPass.GetBounceSecondPipeline(false);

    m_pathTraceReferencePass.ExecuteReSTIRPT(commandList, m_gpuTimestampProfiler, frameIndex, m_resourceDescriptorHeap,
        m_rayTracingScene, constantsAddress, sceneLightConstantsAddress, m_sceneWidth, m_sceneHeight,
        split, transformsAddress, geometryChangesAddress, extract, rawExtraction);
    m_restirPtFrameLastFrame = true;
}


namespace
{
    constexpr std::array<float, 6> NoReSTIRPTBounds{1.0e30f, 1.0e30f, 1.0e30f, -1.0e30f, -1.0e30f, -1.0e30f};

    // One slot's record and world bounds (exactly the whole-table loop's body).
    void WriteReSTIRPTTransform(const RenderSlotView& slots, std::size_t slot, ReSTIRPTInstanceTransform& record,
        std::array<float, 6>& slotBounds)
    {
        record = ReSTIRPTInstanceTransform{};
        slotBounds = NoReSTIRPTBounds;
        // The geometry the TLAS holds this frame: the presentation transform (PSR's transforms use the same).
        const PresentationTransform& presentation = slots.GetPresentationTransform(slot);
        const Matrix4 model = presentation.currentModel;
        const Matrix4 inverse = model.Inverse();
        // M5.4 C6: exactly the identity for an unmoved instance (as PSR's currentToPrevious), so static geometry has
        // exactly zero dual motion.
        const bool unchanged = std::memcmp(presentation.currentModel.m, presentation.previousModel.m,
            sizeof(presentation.currentModel.m)) == 0;
        const Matrix4 previousToCurrent = unchanged ? Matrix4::Identity() :
            presentation.currentModel * presentation.previousModel.Inverse();
        // M5.5 Stage 1: the history scene's transforms (exactly the current ones for an unmoved instance).
        const Matrix4 previousModel = unchanged ? model : presentation.previousModel;
        const Matrix4 previousInverse = unchanged ? inverse : presentation.previousModel.Inverse();

        for(int row = 0; row < 3; ++row)
        {
            for(int column = 0; column < 4; ++column)
            {
                record.objectToWorld[row * 4 + column] = model.m[row][column];
                record.worldToObject[row * 4 + column] = inverse.m[row][column];
                record.previousToCurrent[row * 4 + column] = previousToCurrent.m[row][column];
                record.previousObjectToWorld[row * 4 + column] = previousModel.m[row][column];
                record.previousWorldToObject[row * 4 + column] = previousInverse.m[row][column];
            }
        }

        const Mesh* mesh = slots.GetMesh(slot);

        if(!mesh || !mesh->GetBounds().valid)
        {
            return;
        }

        const MeshBounds& bounds = mesh->GetBounds();

        for(int corner = 0; corner < 8; ++corner)
        {
            const float x = corner & 1 ? bounds.max.x : bounds.min.x;
            const float y = corner & 2 ? bounds.max.y : bounds.min.y;
            const float z = corner & 4 ? bounds.max.z : bounds.min.z;
            const Vector3 world{model.m[0][0] * x + model.m[0][1] * y + model.m[0][2] * z + model.m[0][3],
                model.m[1][0] * x + model.m[1][1] * y + model.m[1][2] * z + model.m[1][3],
                model.m[2][0] * x + model.m[2][1] * y + model.m[2][2] * z + model.m[2][3]};
            slotBounds = {(std::min)(slotBounds[0], world.x), (std::min)(slotBounds[1], world.y),
                (std::min)(slotBounds[2], world.z), (std::max)(slotBounds[3], world.x), (std::max)(slotBounds[4], world.y),
                (std::max)(slotBounds[5], world.z)};
        }
    }
}

void Renderer::PrepareReSTIRPTTransforms(const Scene& scene)
{
    const RenderSlotView slots(scene);
    const std::size_t slotCount = slots.Count();
    ReSTIRPTTransformExtract& extract = m_restirPtTransformExtract;
    const std::size_t count = (std::max)(slotCount, std::size_t{1});
    // Consecutive path-traced frames of the same scene structure (a retried frame keeps its serial).
    const bool continuous = LightExtractionEnabled() && extract.valid && extract.scene == scene.GetIdentity() &&
        extract.structureRevision == scene.GetStructureRevision() && m_restirPtTransforms.size() == count &&
        extract.membership == m_rayTracingScene.m_membership.get() &&
        extract.bounds.size() == slotCount &&
        (m_gpuProfilerFrameSerial == extract.frameSerial + 1 || m_gpuProfilerFrameSerial == extract.frameSerial);
    std::vector<RenderObjectID> changes = slots.GetChangedTransforms();
    const auto& presentationChanges = slots.GetChangedPresentationTransforms();
    changes.insert(changes.end(), presentationChanges.begin(), presentationChanges.end());

    // ECS phase 9 (9b-2): the slots whose ray-traced geometry changed since the committed identity, with their bounds before
    // this frame's update (the table still holds them). Without a logged chain, or without last frame's table, the change is
    // global.
    const std::uint64_t activeGeometry = m_rayTracingScene.GetTLASGeometryIdentity();
    std::vector<std::uint32_t> geometrySlots;
    std::vector<std::array<float, 6>> geometryBefore;
    bool geometryCovered = false;

    if(activeGeometry != m_restirPtGeometryCommitted && m_restirPtGeometryCommitted != 0 && extract.valid &&
        extract.scene == scene.GetIdentity() && m_rayTracingScene.CollectGeometryChanges(m_restirPtGeometryCommitted, geometrySlots))
    {
        std::sort(geometrySlots.begin(), geometrySlots.end());
        geometrySlots.erase(std::unique(geometrySlots.begin(), geometrySlots.end()), geometrySlots.end());
        geometryCovered = true;

        for(const std::uint32_t slot : geometrySlots)
        {
            geometryBefore.push_back(slot < extract.bounds.size() ? extract.bounds[slot] : NoReSTIRPTBounds);
        }
    }

    if(continuous)
    {
        ++extract.keptFrames;
        std::vector<RenderObjectID> touched = changes;
        touched.insert(touched.end(), extract.previousChanges.begin(), extract.previousChanges.end());
        std::sort(touched.begin(), touched.end());
        touched.erase(std::unique(touched.begin(), touched.end()), touched.end());

        for(const RenderObjectID slot : touched)
        {
            if(slot < slotCount)
            {
                WriteReSTIRPTTransform(slots, slot, m_restirPtTransforms[slot], extract.bounds[slot]);
            }
        }

        // A retried frame keeps what its first attempt changed for the next frame as well.
        if(m_gpuProfilerFrameSerial == extract.frameSerial)
        {
            changes.insert(changes.end(), extract.previousChanges.begin(), extract.previousChanges.end());
        }
    }
    else
    {
        // At least one record, so the root SRV is always valid (the shader reads only below transformCount).
        m_restirPtTransforms.assign(count, ReSTIRPTInstanceTransform{});
        extract.bounds.assign(slotCount, NoReSTIRPTBounds);

        for(std::size_t index = 0; index < slotCount; ++index)
        {
            WriteReSTIRPTTransform(slots, index, m_restirPtTransforms[index], extract.bounds[index]);
        }
    }

    std::sort(changes.begin(), changes.end());
    changes.erase(std::unique(changes.begin(), changes.end()), changes.end());
    extract.previousChanges = std::move(changes);
    extract.scene = scene.GetIdentity();
    extract.structureRevision = scene.GetStructureRevision();
    extract.membership = m_rayTracingScene.m_membership.get();
    extract.frameSerial = m_gpuProfilerFrameSerial;
    extract.valid = true;

#ifndef NDEBUG
    // ECS phase 6 Debug compare: the kept table equals a whole recompute.
    if(continuous && SceneEcsShadow::CheckEnabled())
    {
        for(std::size_t index = 0; index < slotCount; ++index)
        {
            ReSTIRPTInstanceTransform record;
            std::array<float, 6> slotBounds;
            WriteReSTIRPTTransform(slots, index, record, slotBounds);

            if(std::memcmp(&record, &m_restirPtTransforms[index], sizeof(record)) != 0 ||
                std::memcmp(slotBounds.data(), extract.bounds[index].data(), sizeof(slotBounds)) != 0)
            {
                Log::Error("ECS phase 6: a kept ReSTIR PT transform differs from a whole recompute at slot " +
                    std::to_string(index) + ".");
                ++extract.mismatches;
                m_restirPtTransforms[index] = record;
                extract.bounds[index] = slotBounds;
            }
        }
    }
#endif

    Vector3 low{1.0e30f, 1.0e30f, 1.0e30f};
    Vector3 high{-1.0e30f, -1.0e30f, -1.0e30f};

    for(const std::array<float, 6>& slotBounds : extract.bounds)
    {
        low = {(std::min)(low.x, slotBounds[0]), (std::min)(low.y, slotBounds[1]), (std::min)(low.z, slotBounds[2])};
        high = {(std::max)(high.x, slotBounds[3]), (std::max)(high.y, slotBounds[4]), (std::max)(high.z, slotBounds[5])};
    }

    // [P 14] original criteria: d_min = 2% of the smallest scene dimension (0 without bounds: distance never rejects).
    const float smallest = high.x >= low.x ? (std::min)({high.x - low.x, high.y - low.y, high.z - low.z}) : 0.0f;
    m_restirPtReconnectionMinDistance = 0.02f * (std::max)(smallest, 0.0f);

    if(activeGeometry != m_restirPtGeometryCommitted)
    {
        FinishReSTIRPTGeometryChanges(geometryCovered, geometrySlots, geometryBefore, low, high);
    }

    m_restirPtGeometryCommitted = activeGeometry;
}

void Renderer::FinishReSTIRPTGeometryChanges(bool covered, const std::vector<std::uint32_t>& slots,
    const std::vector<std::array<float, 6>>& before, const Vector3& sceneLow, const Vector3& sceneHigh)
{
    const std::vector<std::array<float, 6>>& after = m_restirPtTransformExtract.bounds;
    const auto valid = [](const std::array<float, 6>& box)
    {
        return box[0] <= box[3] && box[1] <= box[4] && box[2] <= box[5];
    };
    const auto sphere = [](const std::array<float, 6>& box) -> std::array<float, 4>
    {
        const float dx = box[3] - box[0];
        const float dy = box[4] - box[1];
        const float dz = box[5] - box[2];
        return {0.5f * (box[0] + box[3]), 0.5f * (box[1] + box[4]), 0.5f * (box[2] + box[5]),
            0.5f * std::sqrt(dx * dx + dy * dy + dz * dz)};
    };
    std::array<float, 6> merged = NoReSTIRPTBounds;
    std::vector<std::array<float, 4>> regions;
    const auto add = [&](const std::array<float, 6>& box)
    {
        if(!valid(box))
        {
            return;
        }

        regions.push_back(sphere(box));
        merged = {(std::min)(merged[0], box[0]), (std::min)(merged[1], box[1]), (std::min)(merged[2], box[2]),
            (std::max)(merged[3], box[3]), (std::max)(merged[4], box[4]), (std::max)(merged[5], box[5])};
    };

    if(covered)
    {
        // Each changed slot's bounds before and after the change (a removed object only before, an arriving one only after).
        for(std::size_t index = 0; index < slots.size(); ++index)
        {
            add(before[index]);

            // An unmoved slot (hidden, revealed, masked) has the same bounds after: one region.
            if(slots[index] < after.size() && after[slots[index]] != before[index])
            {
                add(after[slots[index]]);
            }
        }
    }

    const Vector3 extent = sceneHigh - sceneLow;
    m_restirPtGeometrySceneRadius = sceneHigh.x >= sceneLow.x ? 0.5f * extent.Length() : 0.0f;
    m_restirPtGeometryMergedRegion = valid(merged) ? sphere(merged) : std::array<float, 4>{};
    const char* path = "regional";

    // More regions than SHARC takes: the merged sphere stands for them, unless it covers most of the scene.
    if(covered && regions.size() > SharcCache::MaximumInvalidationRegions)
    {
        regions = {m_restirPtGeometryMergedRegion};
        path = "merged";

        if(m_restirPtGeometryMergedRegion[3] > GeometryRegionGlobalFraction * m_restirPtGeometrySceneRadius)
        {
            covered = false;
        }
    }

    m_restirPtGeometryRegions.clear();
    m_restirPtGeometryChangedBits.clear();

    if(!covered)
    {
        ++m_restirPtUncoveredGeometry;
        path = "global";
    }
    else
    {
        m_restirPtGeometryRegions = std::move(regions);
        const std::size_t slotCount = (std::max)(after.size(), slots.empty() ? std::size_t{0} : std::size_t{slots.back()} + 1);
        m_restirPtGeometryChangedBits.assign((slotCount + 31) / 32, 0u);

        for(const std::uint32_t slot : slots)
        {
            m_restirPtGeometryChangedBits[slot / 32] |= 1u << (slot % 32);
        }
    }

    m_restirPtGeometryFrame = m_gpuProfilerFrameSerial;
    Log::Info("ReSTIR PT geometry change: " + std::to_string(slots.size()) + " slot(s), " +
        std::to_string(m_restirPtGeometryRegions.size()) + " region(s), " + path + ".");

#ifndef NDEBUG
    // Debug compare: every changed slot's bounds, before and after, lie inside one of the regions (or the path is global).
    if(covered && SceneEcsShadow::CheckEnabled())
    {
        const auto inside = [&](const std::array<float, 6>& box)
        {
            if(!valid(box))
            {
                return true;
            }

            const std::array<float, 4> own = sphere(box);
            return std::any_of(m_restirPtGeometryRegions.begin(), m_restirPtGeometryRegions.end(), [&](const std::array<float, 4>& region)
            {
                const float dx = own[0] - region[0];
                const float dy = own[1] - region[1];
                const float dz = own[2] - region[2];
                return std::sqrt(dx * dx + dy * dy + dz * dz) + own[3] <= region[3] * 1.0001f + 1.0e-4f;
            });
        };

        for(std::size_t index = 0; index < slots.size(); ++index)
        {
            if(!inside(before[index]) || (slots[index] < after.size() && !inside(after[slots[index]])))
            {
                Log::Error("ECS phase 9 (9b-2): a changed slot's bounds lie outside the geometry regions at slot " +
                    std::to_string(slots[index]) + ".");
            }
        }
    }
#endif
}

bool Renderer::EnsureReSTIRPT()
{
    if(m_restirPtPass.IsInitialized())
    {
        return true;
    }

    if(m_restirPtPass.HasFailed())
    {
        return false;
    }

    // Creation only: no GPU work is recorded, so creating during recording is safe.
    TransitionTiming::Scope er1Scope("EnsureReSTIRPT");
    // The SHARC radiance cache at x3 is in the kernels (their SHARC twins) exactly when NVIDIA SHARC is usable here.
    const bool sharcAvailable = ReSTIRPTSharcAvailable();
    m_debugUI.SetRestirPtSharc(m_restirPtSettings.sharc, sharcAvailable);

    // Pipelines prepared on the worker for the same SHARC choice are adopted (or their failure is the pass's). Otherwise
    // (a direct Render caller, no worker, a job still running, or a set compiled for the other SHARC choice) they are
    // created here, blocking.
    if(m_restirPtPipelinePreparation == ReSTIRPTPipelinePreparation::Prepared && m_restirPtPreparedPipelines)
    {
        const bool sameSharc = m_restirPtPreparedPipelines->sharc == sharcAvailable;
        bool initialized = false;

        if(sameSharc)
        {
            initialized = m_restirPtPass.Initialize(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, m_resourceUploader,
                m_restirPtSettings, *m_restirPtPreparedPipelines);
        }

        ReleasePreparedReSTIRPTPipelines();

        if(sameSharc)
        {
            return initialized;
        }
    }

    return m_restirPtPass.Initialize(m_graphicsDevice.GetDevice(), GetReSTIRPTShaderSource(), sharcAvailable,
        m_resourceDescriptorHeap, m_resourceUploader, m_restirPtSettings);
}

ShaderLibraryPreparation Renderer::PrepareReSTIRPTPipelines()
{
    ShaderLibraryPreparation result{};
    result.state = ShaderLibraryPreparationState::PreparingPipelines;

    // A finished job is taken first, also when the pass was meanwhile created synchronously (its set is then released).
    if(m_restirPtPipelinePreparation == ReSTIRPTPipelinePreparation::Preparing)
    {
        TakeReSTIRPTPipelines();
    }

    if(m_restirPtPass.HasFailed())
    {
        result.state = ShaderLibraryPreparationState::Failed;
        result.diagnostic = m_restirPtPass.GetFailure();
        return result;
    }

    if(m_restirPtPass.IsInitialized())
    {
        if(m_restirPtPipelinePreparation == ReSTIRPTPipelinePreparation::Prepared)
        {
            ReleasePreparedReSTIRPTPipelines();
        }

        result.state = ShaderLibraryPreparationState::Ready;
        return result;
    }

    if(m_restirPtPipelinePreparation == ReSTIRPTPipelinePreparation::NotSubmitted && !SubmitReSTIRPTPipelines())
    {
        m_restirPtPipelinePreparation = ReSTIRPTPipelinePreparation::Synchronous;
        Log::Warning("ReSTIR PT pipelines: no pipeline worker could take them; they are created when ReSTIR PT starts.");
    }

    if(m_restirPtPipelinePreparation == ReSTIRPTPipelinePreparation::Prepared ||
        m_restirPtPipelinePreparation == ReSTIRPTPipelinePreparation::Synchronous)
    {
        result.state = ShaderLibraryPreparationState::Ready;
    }

    return result;
}

bool Renderer::SubmitReSTIRPTPipelines()
{
    if(!m_graphicsDevice.GetDevice() || !m_graphicsDevice.GetRayTracingDevice())
    {
        return false;
    }

    // A worker of its own, so a slow preparation (seconds per kernel after a shader change) never delays the
    // configuration's DXR pipelines on the shared pipeline worker. Layered prep (F1): two threads, so a material tier's set
    // prepares beside the base set or a kernel group instead of queuing behind it.
    if(!m_restirPtPipelineWorker)
    {
        auto worker = std::make_unique<RayTracingPipelineWorker>();

        if(!worker->Start(ReSTIRPTPipelineWorkerThreads))
        {
            return false;
        }

        m_restirPtPipelineWorker = std::move(worker);
    }

    // As EnsureReSTIRPT creates them: the SHARC twins exactly when the SHARC radiance cache can run here.
    const bool sharcAvailable = ReSTIRPTSharcAvailable();
    auto prepared = std::make_shared<ReSTIRPTPreparedPipelines>();
    prepared->sharc = sharcAvailable;
    // Startup work (4.2): the production kernels and only the kernel groups the settings already use; the others are
    // prepared on first use (UpdateReSTIRPTKernelGroups).
    prepared->groups = ReSTIRPTPass::KernelGroupsFor(m_restirPtSettings);
    const ReSTIRPTShaderSource shaderSource = GetReSTIRPTShaderSource();
    // Read only by the job (free-threaded device methods); Shutdown joins the worker before the device is released.
    ID3D12Device* device = m_graphicsDevice.GetDevice();
    RayTracingPipelineRequest request{};
    request.key = ReSTIRPTPipelineJobKey;
    request.device = m_graphicsDevice.GetRayTracingDevice();
    request.prepareAuxiliary = [prepared, shaderSource, device]()
    {
        return ReSTIRPTPass::PreparePipelines(device, shaderSource, *prepared);
    };

    if(!m_restirPtPipelineWorker->Submit(std::move(request)))
    {
        return false;
    }

    m_restirPtPreparedPipelines = std::move(prepared);
    m_restirPtPipelinePreparation = ReSTIRPTPipelinePreparation::Preparing;
    m_restirPtPipelinesRequested = std::chrono::steady_clock::now();
    Log::Info("ReSTIR PT pipelines: preparing on their own worker.");
    return true;
}

void Renderer::TakeReSTIRPTPipelines()
{
    if(!m_restirPtPipelineWorker ||
        m_restirPtPipelineWorker->GetState(ReSTIRPTPipelineJobKey) != RayTracingPipelineJobState::Completed)
    {
        return;
    }

    const std::optional<RayTracingPipelineOutcome> outcome = m_restirPtPipelineWorker->TakeCompleted(ReSTIRPTPipelineJobKey);
    m_restirPtPipelinePreparation = ReSTIRPTPipelinePreparation::Prepared;

    // Created on another device (the device was recreated meanwhile): released, and prepared again on the next poll.
    if(!outcome || outcome->device != m_graphicsDevice.GetRayTracingDevice())
    {
        ReleasePreparedReSTIRPTPipelines();
        m_restirPtPipelinePreparation = ReSTIRPTPipelinePreparation::NotSubmitted;
        return;
    }

    if(!outcome->succeeded && m_restirPtPreparedPipelines->failure.empty())
    {
        m_restirPtPreparedPipelines->failure = "the pipeline preparation job failed.";
    }

    const double milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
        m_restirPtPipelinesRequested).count();

    if(m_restirPtPreparedPipelines->failure.empty())
    {
        Log::Info("ReSTIR PT pipelines: prepared on their worker " + std::to_string(milliseconds) + " ms after the request.");
    }
    else
    {
        Log::Error("ReSTIR PT pipelines: preparation failed after " + std::to_string(milliseconds) + " ms: " +
            m_restirPtPreparedPipelines->failure);
    }
}

void Renderer::ReleasePreparedReSTIRPTPipelines()
{
    if(m_restirPtPreparedPipelines)
    {
        m_restirPtPreparedPipelines->Shutdown();
        m_restirPtPreparedPipelines.reset();
    }
}

bool Renderer::SubmitReSTIRPTTierPipelines(ReSTIRPTMaterialTier tier)
{
    if(!m_graphicsDevice.GetDevice() || !m_graphicsDevice.GetRayTracingDevice())
    {
        return false;
    }

    if(!m_restirPtPipelineWorker)
    {
        auto worker = std::make_unique<RayTracingPipelineWorker>();

        if(!worker->Start(ReSTIRPTPipelineWorkerThreads))
        {
            return false;
        }

        m_restirPtPipelineWorker = std::move(worker);
    }

    // The same SHARC choice as the base set (EnsureReSTIRPT).
    const bool sharcAvailable = ReSTIRPTSharcAvailable();
    auto prepared = std::make_shared<ReSTIRPTPreparedPipelines>();
    prepared->sharc = sharcAvailable;
    prepared->tier = tier;
    // A tier's set has no kernel group (plain ReSTIR PT's temporal reuse was retired on 2026-12-02).
    prepared->groups = 0u;
    const ReSTIRPTShaderSource shaderSource = GetReSTIRPTShaderSource();
    ID3D12Device* device = m_graphicsDevice.GetDevice();
    RayTracingPipelineRequest request{};
    request.key = ReSTIRPTTierPipelineJobKeys[static_cast<std::size_t>(tier)];
    request.device = m_graphicsDevice.GetRayTracingDevice();
    request.prepareAuxiliary = [prepared, shaderSource, device]()
    {
        return ReSTIRPTPass::PreparePipelines(device, shaderSource, *prepared);
    };

    if(!m_restirPtPipelineWorker->Submit(std::move(request)))
    {
        return false;
    }

    ReSTIRPTTierPreparation& preparation = m_restirPtTierPreparations[static_cast<std::size_t>(tier)];
    preparation.prepared = std::move(prepared);
    preparation.preparing = true;
    preparation.requested = std::chrono::steady_clock::now();
    Log::Info(std::string("ReSTIR PT ") + ReSTIRPTMaterialTierDescription(tier) +
        " pipelines: preparing on the ReSTIR PT worker; until they are ready those features are not rendered.");
    return true;
}

void Renderer::TakeReSTIRPTTierPipelines(ReSTIRPTMaterialTier tier)
{
    ReSTIRPTTierPreparation& preparation = m_restirPtTierPreparations[static_cast<std::size_t>(tier)];
    const char* jobKey = ReSTIRPTTierPipelineJobKeys[static_cast<std::size_t>(tier)];

    if(!m_restirPtPipelineWorker || m_restirPtPipelineWorker->GetState(jobKey) != RayTracingPipelineJobState::Completed)
    {
        return;
    }

    const std::optional<RayTracingPipelineOutcome> outcome = m_restirPtPipelineWorker->TakeCompleted(jobKey);
    preparation.preparing = false;

    // Created on another device: released, and prepared again on the next frame that needs them.
    if(!outcome || outcome->device != m_graphicsDevice.GetRayTracingDevice())
    {
        ReleasePreparedReSTIRPTTierPipelines(tier);
        return;
    }

    if(!outcome->succeeded && preparation.prepared->failure.empty())
    {
        preparation.prepared->failure = "the pipeline preparation job failed.";
    }

    const double milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
        preparation.requested).count();
    const bool sameSharc = preparation.prepared->sharc == NvidiaSharcCapabilityFailure().empty();
    const std::string name = std::string("ReSTIR PT ") + ReSTIRPTMaterialTierDescription(tier) + " pipelines: ";

    if(sameSharc && m_restirPtPass.AdoptTierPipelines(*preparation.prepared))
    {
        Log::Info(name + "prepared and adopted " + std::to_string(milliseconds) + " ms after the request.");
    }
    else
    {
        preparation.failed = true;
        Log::Error(name + "preparation failed after " + std::to_string(milliseconds) + " ms: " +
            (sameSharc ? preparation.prepared->failure : std::string("the SHARC choice changed.")));
    }

    ReleasePreparedReSTIRPTTierPipelines(tier);
}

void Renderer::UpdateReSTIRPTTierPipelines()
{
    if(!m_restirPtPass.IsInitialized())
    {
        return;
    }

    // Every tier's finished preparation, also one the material table no longer needs (it stays adopted for later).
    for(std::size_t index = 1; index < ReSTIRPTMaterialTierCount; ++index)
    {
        if(m_restirPtTierPreparations[index].preparing)
        {
            TakeReSTIRPTTierPipelines(static_cast<ReSTIRPTMaterialTier>(index));
        }
    }

    RequestReSTIRPTTierPipelines();
}

ReSTIRPTMaterialTier Renderer::NeededReSTIRPTMaterialTier() const
{
    const ReSTIRPTMaterialTier published = ReSTIRPTMaterialTierFor(m_materialPublication.layeredLobes,
        m_materialPublication.parallax);
    return static_cast<ReSTIRPTMaterialTier>(static_cast<std::uint32_t>(published) |
        static_cast<std::uint32_t>(m_sceneMaterialTierHint.value_or(ReSTIRPTMaterialTier::Base)));
}

ShaderLibraryPreparation Renderer::PrepareReSTIRPTMaterialTier()
{
    ShaderLibraryPreparation result{};
    result.state = ShaderLibraryPreparationState::Ready;

    if(!m_restirPtPass.IsInitialized())
    {
        result.state = ShaderLibraryPreparationState::PreparingPipelines;
        return result;
    }

    UpdateReSTIRPTTierPipelines();
    const ReSTIRPTMaterialTier tier = NeededReSTIRPTMaterialTier();

    if(m_restirPtPass.HasTierPipelines(tier) || m_restirPtTierPreparations[static_cast<std::size_t>(tier)].failed)
    {
        return result;
    }

    // The wait's limit counts from this request's first poll here, i.e. once its base set was ready.
    static const std::chrono::milliseconds limit = []()
    {
        char value[16]{};
        const DWORD length = GetEnvironmentVariableA("ENGINE_TIER_GATE_SECONDS", value, sizeof(value));
        return length > 0 && length < sizeof(value) ?
            std::chrono::milliseconds(static_cast<long long>((std::max)(0.0, std::atof(value)) * 1000.0)) :
            std::chrono::milliseconds(ReSTIRPTTierGateLimit);
    }();
    const std::uint64_t generation = m_configurationPreparation.GetStatus().generation;
    const auto now = std::chrono::steady_clock::now();

    if(generation != m_restirPtTierGateGeneration)
    {
        m_restirPtTierGateGeneration = generation;
        m_restirPtTierGateStart = now;
        m_restirPtTierGateExpired = false;
    }

    if(now - m_restirPtTierGateStart >= limit)
    {
        if(!m_restirPtTierGateExpired)
        {
            m_restirPtTierGateExpired = true;
            Log::Warning(std::string("ReSTIR PT ") + ReSTIRPTMaterialTierDescription(tier) + " pipelines: not ready " +
                std::to_string(std::chrono::duration<double>(limit).count()) + " s after the base set; presenting "
                "without those features until they are adopted.");
        }

        return result;
    }

    result.state = ShaderLibraryPreparationState::PreparingPipelines;
    return result;
}

void Renderer::RequestReSTIRPTTierPipelines()
{
    // Layered prep (F5): a table published after this frame's hint waits for the next hint (one frame), so its tier is
    // never decided without the definitions (it would ask for layered before layered relief).
    if(m_sceneMaterialTierHint && m_sceneMaterialTierHintRevision != m_materialPublication.revision)
    {
        return;
    }

    const ReSTIRPTMaterialTier tier = NeededReSTIRPTMaterialTier();

    if(tier == ReSTIRPTMaterialTier::Base)
    {
        return;
    }

    ReSTIRPTTierPreparation& preparation = m_restirPtTierPreparations[static_cast<std::size_t>(tier)];

    // Layered prep (F1): a smaller tier this one contains (layered or relief, when layered relief is needed) that no thread
    // has started yet is dropped: the needed set supersedes it (its materials render through the base tier meanwhile).
    for(std::size_t index = 1; index < ReSTIRPTMaterialTierCount; ++index)
    {
        ReSTIRPTTierPreparation& smaller = m_restirPtTierPreparations[index];

        // The needed tier without its layered lobes, which K2 runs, is requested on purpose (below).
        const bool secondTier = index == (static_cast<std::size_t>(tier) & ~static_cast<std::size_t>(ReSTIRPTMaterialTier::Layered));

        if(index != static_cast<std::size_t>(tier) && (index & static_cast<std::size_t>(tier)) == index && !secondTier &&
            smaller.preparing && m_restirPtPipelineWorker &&
            m_restirPtPipelineWorker->CancelQueued(ReSTIRPTTierPipelineJobKeys[index]))
        {
            smaller.preparing = false;
            ReleasePreparedReSTIRPTTierPipelines(static_cast<ReSTIRPTMaterialTier>(index));
            Log::Info(std::string("ReSTIR PT ") + ReSTIRPTMaterialTierDescription(static_cast<ReSTIRPTMaterialTier>(index)) +
                " pipelines: dropped before they started; the " + ReSTIRPTMaterialTierDescription(tier) +
                " set supersedes them.");
        }
    }

    // The bounce split's K2 has no layered lobes: the needed tier without them as well (the relief tier for layered relief; the
    // base tier is always there), once the needed set is adopted.
    const auto withoutLayers = static_cast<ReSTIRPTMaterialTier>(static_cast<std::uint32_t>(tier) &
        ~static_cast<std::uint32_t>(ReSTIRPTMaterialTier::Layered));

    if(m_restirPtPass.HasTierPipelines(tier) && withoutLayers != tier &&
        withoutLayers != ReSTIRPTMaterialTier::Base && !m_restirPtPass.HasTierPipelines(withoutLayers))
    {
        ReSTIRPTTierPreparation& first = m_restirPtTierPreparations[static_cast<std::size_t>(withoutLayers)];

        if(!first.preparing && !first.failed && !SubmitReSTIRPTTierPipelines(withoutLayers))
        {
            first.failed = true;
        }
    }

    if(m_restirPtPass.HasTierPipelines(tier) || preparation.preparing || preparation.failed)
    {
        return;
    }

    if(!SubmitReSTIRPTTierPipelines(tier))
    {
        preparation.failed = true;
        Log::Warning(std::string("ReSTIR PT ") + ReSTIRPTMaterialTierDescription(tier) + " pipelines: no worker could "
            "take them; those features are not rendered in ReSTIR PT.");
    }
}

bool Renderer::IsReSTIRPTMaterialWorkPreparing() const
{
    for(std::size_t index = 0; index < ReSTIRPTMaterialTierCount; ++index)
    {
        if(m_restirPtTierPreparations[index].preparing || m_restirPtKernelGroupPreparations[index].preparing)
        {
            return true;
        }
    }

    return false;
}

std::optional<ReSTIRPTMaterialTier> Renderer::GetSettledReSTIRPTMaterialTier() const
{
    if(!m_restirPtPass.IsInitialized())
    {
        return std::nullopt;
    }

    for(const ReSTIRPTTierPreparation& preparation : m_restirPtTierPreparations)
    {
        if(preparation.preparing)
        {
            return std::nullopt;
        }
    }

    const ReSTIRPTMaterialTier tier = NeededReSTIRPTMaterialTier();

    if(!m_restirPtPass.HasTierPipelines(tier) && !m_restirPtTierPreparations[static_cast<std::size_t>(tier)].failed)
    {
        return std::nullopt;
    }

    return tier;
}

bool Renderer::SubmitReSTIRPTKernelGroups(ReSTIRPTMaterialTier tier, std::uint32_t groups)
{
    if(!m_restirPtPipelineWorker || !m_graphicsDevice.GetDevice() || !m_graphicsDevice.GetRayTracingDevice())
    {
        return false;
    }

    auto prepared = std::make_shared<ReSTIRPTPreparedPipelines>();
    prepared->sharc = ReSTIRPTSharcAvailable();
    prepared->tier = tier;
    prepared->production = false;
    prepared->groups = groups;
    const ReSTIRPTShaderSource shaderSource = GetReSTIRPTShaderSource();
    ID3D12Device* device = m_graphicsDevice.GetDevice();
    RayTracingPipelineRequest request{};
    request.key = ReSTIRPTKernelGroupJobKeys[static_cast<std::size_t>(tier)];
    request.device = m_graphicsDevice.GetRayTracingDevice();
    request.prepareAuxiliary = [prepared, shaderSource, device]()
    {
        return ReSTIRPTPass::PreparePipelines(device, shaderSource, *prepared);
    };

    if(!m_restirPtPipelineWorker->Submit(std::move(request)))
    {
        return false;
    }

    ReSTIRPTKernelGroupPreparation& preparation = m_restirPtKernelGroupPreparations[static_cast<std::size_t>(tier)];
    preparation.prepared = std::move(prepared);
    preparation.preparing = true;
    preparation.requested = std::chrono::steady_clock::now();
    Log::Info(std::string("ReSTIR PT kernel groups 0x") + std::to_string(groups) + " (" +
        ReSTIRPTMaterialTierDescription(tier) + " tier): preparing on first use; the production kernels render meanwhile.");
    return true;
}

void Renderer::UpdateReSTIRPTKernelGroups()
{
    // Packaged games cook no group (nothing selects one without a development switch).
    if(m_packagedRuntime || !m_restirPtPass.IsInitialized())
    {
        return;
    }

    for(std::size_t index = 0; index < ReSTIRPTMaterialTierCount; ++index)
    {
        ReSTIRPTKernelGroupPreparation& preparation = m_restirPtKernelGroupPreparations[index];
        const char* jobKey = ReSTIRPTKernelGroupJobKeys[index];

        if(!preparation.preparing || !m_restirPtPipelineWorker ||
            m_restirPtPipelineWorker->GetState(jobKey) != RayTracingPipelineJobState::Completed)
        {
            continue;
        }

        const std::optional<RayTracingPipelineOutcome> outcome = m_restirPtPipelineWorker->TakeCompleted(jobKey);
        preparation.preparing = false;
        const std::uint32_t groups = preparation.prepared->groups;
        const double milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
            preparation.requested).count();
        const bool sameSharc = preparation.prepared->sharc == ReSTIRPTSharcAvailable();

        if(outcome && outcome->device == m_graphicsDevice.GetRayTracingDevice() && outcome->succeeded && sameSharc &&
            m_restirPtPass.AdoptKernelGroups(*preparation.prepared))
        {
            Log::Info("ReSTIR PT kernel groups 0x" + std::to_string(groups) + ": prepared and adopted " +
                std::to_string(milliseconds) + " ms after the request.");
        }
        else if(outcome && outcome->device == m_graphicsDevice.GetRayTracingDevice())
        {
            preparation.failedGroups |= groups;
            Log::Error("ReSTIR PT kernel groups 0x" + std::to_string(groups) + ": preparation failed after " +
                std::to_string(milliseconds) + " ms: " + (preparation.prepared->failure.empty() ?
                std::string("the set could not be adopted.") : preparation.prepared->failure));
        }

        preparation.prepared->Shutdown();
        preparation.prepared.reset();
    }

    // The base tier's groups (material tiers have none since temporal reuse was retired).
    const std::uint32_t needed = ReSTIRPTPass::KernelGroupsFor(m_restirPtSettings);
    ReSTIRPTKernelGroupPreparation& base = m_restirPtKernelGroupPreparations[0];
    const std::uint32_t baseMissing = needed & ~m_restirPtPass.GetAdoptedBaseKernelGroups() & ~base.failedGroups;

    if(baseMissing != 0u && !base.preparing && !SubmitReSTIRPTKernelGroups(ReSTIRPTMaterialTier::Base, baseMissing))
    {
        base.failedGroups |= baseMissing;
    }
}

void Renderer::ReleasePreparedReSTIRPTTierPipelines(ReSTIRPTMaterialTier tier)
{
    ReSTIRPTTierPreparation& preparation = m_restirPtTierPreparations[static_cast<std::size_t>(tier)];

    if(preparation.prepared)
    {
        preparation.prepared->Shutdown();
        preparation.prepared.reset();
    }
}

// M4.3 ReGIR presampling (experimental; ReGIR_M4_3_Math.md): fills the slots the DirectLighting/ReGIR permutation reads,
// in this frame's command list after the light-sampling publication (RecordLightSampling) and before the direct pass.
// ReGIR is used only when every input belongs to this frame's light table: the structures were published for exactly this
// table (the presampling pass reads their header and translation; table light indices of this table become RTXDI local
// indices of the RTXDI light set built from the same table this frame), the table has more lights than the sampled-NEE
// threshold, and the pipeline and slot buffer exist. The slots are rebuilt every frame, so no slot outlives the frame or
// ReSTIR DI estimator update (2026-11-30, default; ENGINE_DI_DIRECT_WALK=0 restores the ReGIR slots): the direct pass's
// light walk over the M4.1 cell lists replaces the ReGIR slot draws (see PrepareRtxdiFrame).
static bool DIDirectLightWalk()
{
    static const bool directWalk = []
    {
        const char* value = std::getenv("ENGINE_DI_DIRECT_WALK");
        return !(value && std::string(value) == "0");
    }();
    return directWalk;
}

// VRAM quick win M-03 (2026-12-02): whether any shader reads the ReGIR slots. In production none does: the direct pass
// walks the light lists (DIDirectLightWalk) and Path Tracing's bounce kernel compiles the slot draws out next to the
// adaptive list sampler (RESTIR_PT_LIST_PRODUCTION, RestirPtInitialBody.hlsli). Only the development switches
// ENGINE_DI_DIRECT_WALK=0, ENGINE_RESTIR_PT_LIST_PROTOTYPE=0 and ENGINE_RTPERF_KEEP_REGIR_SLOTS=1 bring the reads back.
// Without readers the slot buffer is its 64-byte header instead of 256 MiB.
static bool ReGIRSlotsRead(bool packaged)
{
    const char* keepSlots = packaged ? nullptr : std::getenv("ENGINE_RTPERF_KEEP_REGIR_SLOTS");
    return !DIDirectLightWalk() || !ReGIRListPrototype(packaged) || (keepSlots && std::string(keepSlots) == "1");
}

// its table; ReSTIR reservoirs hold lights, never slots, and stay under the existing RTXDI history rules. Otherwise UINT_MAX
// (the uniform candidates run).
std::uint32_t Renderer::PrepareReGIRFrame(ID3D12GraphicsCommandList* commandList, const FrameLighting& frameLighting,
    const float cameraPosition[3], bool restirPt, std::uint32_t windowCells, std::uint32_t presampleFlags,
    std::uint32_t slotsPerCell)
{
    CpuTiming::ScopedDuration prepareDuration(m_regirPrepareMillisecondsForTesting);
    const std::uint32_t tableLights = frameLighting.table.lightCount;
    // M5.6 O0: ReSTIR PT also accepts the structures published this frame without a known revision (never cached); they are
    // exactly what the GPU buffer holds for this table. ReSTIR DI keeps the cached structures only (unchanged).
    const bool cached = m_lightSamplingCache && m_lightSamplingCacheTable.lightCount == tableLights;
    const LightSamplingData* sampling = cached ? m_lightSamplingCache.get() :
        restirPt && m_lightSamplingPublishedLightCount == tableLights ? m_frameLightSamplingData.get() : nullptr;

    if(!m_regirRequestedForTesting || !PathTraceReferencePass::ReGIRLibrariesRequested() ||
        m_frameReGIRLocalLights <= m_regirSettings.localLightThreshold || !sampling ||
        !m_lightSamplingReport.available || m_frameLightSamplingBufferIndex == 0 ||
        m_frameLightSamplingBufferIndex == UINT_MAX || m_frameSceneLightBufferIndex == UINT_MAX)
    {
        return UINT_MAX;
    }

    ID3D12Device* device = m_graphicsDevice.GetDevice();

    if(!m_regirPresampleAttempted)
    {
        m_regirPresampleAttempted = true;
        const auto setting = [](const char* name, std::uint32_t fallback)
        {
            const char* value = std::getenv(name);
            return value && *value ? static_cast<std::uint32_t>(std::strtoul(value, nullptr, 0)) : fallback;
        };
        const std::uint32_t cells = setting("ENGINE_REGIR_WINDOW", m_regirSettings.windowCells[0]);
        m_regirSettings.windowCells[0] = m_regirSettings.windowCells[1] = m_regirSettings.windowCells[2] = cells;
        m_regirSettings.lightsPerCell = setting("ENGINE_REGIR_SLOTS", m_regirSettings.lightsPerCell);
        m_regirSettings.buildSamples = setting("ENGINE_REGIR_CANDIDATES", m_regirSettings.buildSamples);

        if(const char* wide = std::getenv("ENGINE_REGIR_WIDE_FRACTION"); wide && *wide)
        {
            m_regirSettings.wideFraction = std::strtof(wide, nullptr);
        }

        const Shader* shader = m_shaderLibrary.Load({"ReGIRPresample.hlsl", "main", ShaderStage::Compute});
        ComputePipelineDescription description{};
        description.computeShader = shader;
        RootParameterDescription parameter{};
        parameter.type = RootParameterType::ConstantBuffer;
        parameter.shaderRegister = 0;
        parameter.visibility = D3D12_SHADER_VISIBILITY_ALL;
        description.rootParameters.push_back(parameter);
        // M5.6 O0.1: room for ReSTIR PT's window too (ReGIRMaximumWindowCells), whichever estimator creates the buffer.
        const std::uint64_t capacityCells = (std::max)(m_regirSettings.windowCells[0], ReGIRMaximumWindowCells);
        // M5.6 flashing fix: room for ReSTIR PT's slots per cell too.
        m_regirSlotCapacity = (std::max)((std::max)(m_regirSettings.lightsPerCell, m_restirPtSettings.regirSlots),
            ReGIRMaximumSlotsPerCell);
        m_regirHeaderOnly = !ReGIRSlotsRead(m_packagedRuntime);
        const std::uint64_t slotBytes = m_regirHeaderOnly ? std::uint64_t{ReGIRSlotHeaderBytes} : ReGIRSlotHeaderBytes +
            (std::max)(std::uint64_t{m_regirSettings.windowCells[0]} * m_regirSettings.windowCells[1] *
            m_regirSettings.windowCells[2], capacityCells * capacityCells * capacityCells) * m_regirSlotCapacity * 8u;

        // Point-light noise fix #1: ReSTIR PT's exact build, the same root signature (a missing one keeps the RIS build).
        ComputePipelineDescription exactDescription = description;
        exactDescription.computeShader = m_shaderLibrary.Load({"ReGIRPresample.hlsl", "mainExact", ShaderStage::Compute});

        if(!exactDescription.computeShader || !m_regirPresampleExactPipeline.Initialize(device, exactDescription))
        {
            Log::Warning("ReGIR exact slot proposal unavailable; ReSTIR PT keeps the RIS slot build.");
            m_regirPresampleExactPipeline.Shutdown();
        }

        if(!shader || !m_regirPresamplePipeline.Initialize(device, description) ||
            !m_regirSlots.InitializeGPUWritable(device, static_cast<std::size_t>(slotBytes)) ||
            !m_regirSlots.CreateRawUAV(device, m_resourceDescriptorHeap))
        {
            Log::Error("M4.3 ReGIR presampling unavailable; ReSTIR DI keeps its uniform candidates.");
            m_regirSlots.Shutdown();
            m_regirPresamplePipeline.Shutdown();
            return UINT_MAX;
        }

        Log::Info("M4.3 ReGIR presampling: window " + std::to_string(cells) + "^3, " +
            std::to_string(m_regirSettings.lightsPerCell) + " slots per cell, " +
            std::to_string(m_regirSettings.buildSamples) + " candidates, wide fraction " +
            std::to_string(m_regirSettings.wideFraction) + ", " + std::to_string(slotBytes) + " bytes" +
            (m_regirHeaderOnly ? " (header only: no shader reads the slots)." : "."));
    }

    if(!m_regirSlots.GetResource())
    {
        return UINT_MAX;
    }

    // M5.6 O0.1: a caller's own window (ReSTIR PT), within the buffer's capacity; ReSTIR DI passes 0 (its own settings).
    ReGIRSettings settings = m_regirSettings;

    if(windowCells != 0)
    {
        const std::uint32_t cells = (std::min)(windowCells, (std::max)(m_regirSettings.windowCells[0],
            ReGIRMaximumWindowCells));
        settings.windowCells[0] = settings.windowCells[1] = settings.windowCells[2] = cells;
    }

    // M5.6 flashing fix: a caller's own slots per cell (ReSTIR PT), within the buffer's capacity.
    if(slotsPerCell != 0)
    {
        settings.lightsPerCell = std::clamp(slotsPerCell, 1u, m_regirSlotCapacity);
    }

    const ReGIRWindow window = MakeReGIRWindow(*sampling, cameraPosition, settings);

    if(!window.valid)
    {
        return UINT_MAX;
    }

    ReGIRPresampleConstants presample = MakeReGIRPresampleConstants(window, settings, tableLights,
        0x52454749u ^ (++m_regirFrame * 0x9E3779B9u));
    presample.lightSamplingIndex = m_frameLightSamplingBufferIndex;
    presample.sceneLightBufferIndex = m_frameSceneLightBufferIndex;
    presample.outputIndex = m_regirSlots.GetUAVDescriptorIndex();
    // M5.6 O0.2: ReSTIR PT's build options (ReGIRPresample.hlsl REGIR_FLAG_*; 0 for ReSTIR DI). A header-only buffer takes
    // REGIR_FLAG_HEADER_ONLY (16) always: there is no room for slots.
    if(m_regirHeaderOnly)
    {
        presampleFlags |= 16u;
    }

    presample.headerPadding = presampleFlags;
    const D3D12_GPU_VIRTUAL_ADDRESS address = m_uploadBuffer.Allocate(&presample, sizeof(presample),
        D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if(address == 0)
    {
        return UINT_MAX;
    }

    const std::uint32_t slots = window.CellCount() * settings.lightsPerCell;
    m_regirSlots.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    // Point-light noise fix #1 (ReSTIR PT, presample flag 4): one group per window cell draws the cell's slots exactly.
    // A header-only build needs one group of the RIS entry point, not one exact group per window cell.
    const bool exact = (presampleFlags & 4u) != 0u && (presampleFlags & 16u) == 0u &&
        m_regirPresampleExactPipeline.GetRootSignature() != nullptr;
    (exact ? m_regirPresampleExactPipeline : m_regirPresamplePipeline).Bind(commandList);
    commandList->SetComputeRootConstantBufferView(0, address);

    if(exact)
    {
        commandList->Dispatch(window.cells[0], window.cells[1], window.cells[2]);
    }
    else
    {
        // ReGIRPresample.hlsl REGIR_FLAG_HEADER_ONLY (16): only the header is written, by slot 0.
        commandList->Dispatch((presampleFlags & 16u) != 0u ? 1u : (slots + 63) / 64, 1, 1);
    }
    // The direct pass reads the slots through the same UAV.
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.UAV.pResource = m_regirSlots.GetResource();
    commandList->ResourceBarrier(1, &barrier);
    return m_regirSlots.GetUAVDescriptorIndex();
}

bool Renderer::PrepareRtxdiFrame(ID3D12GraphicsCommandList* commandList, const FrameLighting& frameLighting,
    const PathTraceReferenceConstants& constants, const Matrix4& view,
    D3D12_GPU_VIRTUAL_ADDRESS& rtxdiConstantsAddress)
{
    // The same HDRI distribution the path tracer binds this frame.
    RtxdiEnvironmentSource environment;
    environment.textureIndex = constants.environmentTextureIndex;
    environment.conditionalCDFIndex = constants.environmentConditionalCDFIndex;
    environment.marginalCDFIndex = constants.environmentMarginalCDFIndex;
    environment.width = constants.environmentWidth;
    environment.height = constants.environmentHeight;
    environment.totalWeight = constants.environmentTotalWeight;

    // RTXPT.3 R3.5: previous reservoirs are reusable only against identical visibility geometry and materials
    // (the renderer's accumulation-reset identities) and with the previous frame's surfaces (R4 history).
    RtxdiHistorySignature signature;
    signature.sceneResourceLifetime = m_sceneResourceLifetime;
    signature.topLevelAddress = m_rayTracingScene.GetTopLevel().GetGPUAddress();
    signature.topLevelGeometry = m_rayTracingScene.GetTLASGeometryIdentity();
    signature.topLevelRecording = m_rayTracingScene.GetTLASRecordingIdentity();
    signature.materialRevision = m_materialPublication.revision;

    PreviousGBufferView previousGBuffer;
    const bool previousSurfacesAvailable = TryGetPreviousGBuffer(previousGBuffer);

    // PT.2B: the HDRI's place in the light set follows the strategy the path tracer libraries were compiled with.
    const RtxdiEnvironmentStrategy strategy = m_rtxdiEnvironmentStrategyForTesting.value_or(
        CompiledRtxdiEnvironmentStrategy());
    RtxdiHistoryPolicy policy;
    policy.preserveThroughTransforms = m_rtxdiPreserveHistoryThroughTransforms;
    policy.preserveThroughLightChanges = m_rtxdiPreserveHistoryThroughLightChanges;

    RtxdiLightSet lights;
    RtxdiFrame frame;

    if(!BuildRtxdiLightSet(frameLighting, environment, strategy, lights) ||
        !m_rtxdiResources.BeginFrame(lights, signature, previousSurfacesAvailable, policy, frame) ||
        !m_rtxdiResources.RecordLightData(m_graphicsDevice.GetDevice(), commandList, m_uploadBuffer, frame,
            m_commandContext.GetLastSubmissionFenceValue(), m_commandContext.GetCompletedFenceValue()))
    {
        Log::Error("Failed to prepare the RTXDI frame.");
        return false;
    }

    PathTraceRtxdiConstants rtxdiConstants{};
    rtxdiConstants.lightBuffer = frame.lightBufferParameters;
    rtxdiConstants.reservoirBuffer = frame.reservoirBufferParameters;
    rtxdiConstants.bufferIndices = frame.bufferIndices;
    rtxdiConstants.reservoirBufferIndex = m_rtxdiResources.GetReservoirUAVIndex();
    rtxdiConstants.localLightSamples = m_rtxdiLocalLightSamplesForTesting != 0 ? m_rtxdiLocalLightSamplesForTesting :
        RtxdiInitialLocalLightSamples;
    rtxdiConstants.infiniteLightSamples = m_rtxdiInfiniteLightSamplesForTesting != 0 ?
        m_rtxdiInfiniteLightSamplesForTesting : RtxdiInitialInfiniteLightSamples;
    // Hybrid frames reuse no DI reservoir (see hybridFrame below), so the initial shadow ray would only repeat the final one,
    // which the direct pass always traces. It also tested a point other than the one the reservoir kept on mesh lights, which
    // discarded visible samples and darkened rooms lit by emissive meshes (measured, build/fuzzpt).
    rtxdiConstants.initialVisibility = m_rtxdiInitialVisibility && !m_restirPtFrameThisFrame ? 1u : 0u;
    rtxdiConstants.lightDataIndex = m_rtxdiResources.GetLightDataSRVIndex();
    rtxdiConstants.currentLightCount = static_cast<std::uint32_t>(frame.lightRecords.size());
    rtxdiConstants.previousLightCount = frame.previousLightCount;

    if(strategy == RtxdiEnvironmentStrategy::Reservoir)
    {
        rtxdiConstants.environmentSamples = m_rtxdiEnvironmentSamplesForTesting != UINT_MAX ?
            m_rtxdiEnvironmentSamplesForTesting : RtxdiInitialEnvironmentSamples;
        rtxdiConstants.brdfSamples = m_rtxdiBrdfSamplesForTesting != UINT_MAX ? m_rtxdiBrdfSamplesForTesting :
            RtxdiInitialBrdfSamples;
    }

    rtxdiConstants.runtime = frame.runtimeParameters;
    rtxdiConstants.spatioTemporal = frame.spatioTemporalParameters;
    // ReSTIR DI estimator update (hybrid, 2026-12-01, Josh: "make no reuse hybrid's default"): hybrid frames use RTXDI's
    // initial sampling (RIS) only. Under Ray Reconstruction its temporal and spatial reuse measured no better than none on
    // NeonCity and about 28% worse on the colored ManyLight fixture (correlated input), and looked worse in Josh's pass.
    const bool hybridFrame = m_restirPtFrameThisFrame;
    rtxdiConstants.historyValid = frame.historyValid && !hybridFrame && RtxdiResources::DIReservoirHistory ? 1u : 0u;

    // ReSTIR GI for the hybrid (step 2): the GI reservoirs, and whether last frame's may be reused (RTXDI's history
    // decision, and the GI reuse passes recorded last frame).
    if(hybridFrame && PathTraceReferencePass::HybridGiRequested())
    {
        rtxdiConstants.giReservoirIndex = m_rtxdiResources.EnsureGIReservoirs(m_graphicsDevice.GetDevice());
        rtxdiConstants.giHistoryValid = rtxdiConstants.giReservoirIndex != UINT_MAX && frame.historyValid &&
            m_hybridGiReuseLastFrame ? 1u : 0u;
    }

    m_hybridGiReuseThisFrame = rtxdiConstants.giReservoirIndex != 0xFFFFFFFFu;

    // ReSTIR GI boiling filter by distance (Rendering Settings > Path Tracing; read by the GI temporal pass only).
    {
        const DebugUI::GiBoilingDistanceSettings& boiling = m_debugUI.GetGiBoilingDistance();
        rtxdiConstants.giBoilingByDistance = boiling.enabled ? 1u : 0u;
        rtxdiConstants.giBoilingNear = boiling.nearStrength;
        rtxdiConstants.giBoilingFar = boiling.farStrength;
        rtxdiConstants.giBoilingStart = boiling.startDistance;
        rtxdiConstants.giBoilingEnd = boiling.endDistance;
    }
    rtxdiConstants.reuseInitialVisibility = !m_rtxdiReuseInitialVisibility ? 0u :
        m_rtxdiVerifyInitialVisibilityReuseForTesting ? 2u : 1u;
    rtxdiConstants.diagnosticCountersIndex = m_rtxdiDiagnosticCountersIndexForTesting;
    // ReSTIR DI estimator update: the split direct pass's compact reuse surfaces. Without them the split pass stores none
    // and reuses no history.
    if(PathTraceReferencePass::SplitDirectPassRequested() && !hybridFrame)
    {
        rtxdiConstants.reuseSurfaceIndex = m_pathTraceReferencePass.EnsureReuseSurfaceRecord(m_graphicsDevice.GetDevice(),
            m_resourceDescriptorHeap, m_commandContext.GetLastSubmissionFenceValue(),
            m_commandContext.GetCompletedFenceValue());

        if(rtxdiConstants.reuseSurfaceIndex == UINT_MAX)
        {
            rtxdiConstants.historyValid = 0u;
        }
    }
    rtxdiConstants.neighborOffsetsIndex = m_rtxdiResources.GetNeighborOffsetsSRVIndex();
    // M4.3 ReGIR (experimental): this frame's presampled slots (their UAV, read by the DirectLighting/ReGIR permutation the
    // pass then selects), or none. Production permutations never read padding0.
    m_regirUsedLastFrameForTesting = m_pathTraceReferencePass.RecordedReGIR();
    // ReSTIR DI estimator update (2026-11-30, default; ENGINE_DI_DIRECT_WALK=0 restores the ReGIR slots): on ReGIR frames,
    // ReSTIR PT's adaptive light walk over the surface's M4.1 cell list and the wide pool replaces the ReGIR slot draws in
    // RTXDI's initial sampling (RtxdiApplicationBridge.hlsli). The slots' shared per-cell subsets showed as square patches
    // on lit surfaces; the walk removes them, is unbiased and lowers the direct pass's cost on the NeonCity scenes. The
    // presampling then writes only the header (REGIR_FLAG_HEADER_ONLY), and padding1 is the published light-sampling buffer,
    // valid whenever PrepareReGIRFrame returns.
    const bool directWalk = DIDirectLightWalk();
    // 2026-12-01: the walk no longer goes through ReGIR. Every direct pass compiles the local-light hook (no separate ReGIR
    // permutation), and the walk runs above ReGIR's local-light threshold whenever this frame's light table is published:
    // padding1 is that buffer, padding0 stays empty (no presampling). With ENGINE_DI_DIRECT_WALK=0 ReGIR presamples its
    // slots into padding0 as before.
    const bool walkFrame = directWalk &&
        CountReGIRLocalLights(frameLighting.table) > m_regirSettings.localLightThreshold &&
        SampledLightStructuresTrusted(m_lightSamplingReport.available, m_lightSamplingPublishedLightCount,
            frameLighting.table.lightCount) &&
        m_frameLightSamplingBufferIndex != 0 && m_frameLightSamplingBufferIndex != UINT_MAX;
    rtxdiConstants.padding0 = directWalk ? UINT_MAX : PrepareReGIRFrame(commandList, frameLighting, constants.cameraPosition);
    m_pathTraceReferencePass.SelectReGIR(false);
    rtxdiConstants.padding1 = walkFrame ? m_frameLightSamplingBufferIndex : UINT_MAX;
    rtxdiConstants.motionIndex = m_gBuffer.GetMotion().GetSRVIndex();

    // Linear depth along each camera's forward axis (row 2 of a left-handed view, as Matrix4::LookAt builds it).
    rtxdiConstants.cameraForward[0] = view.m[2][0];
    rtxdiConstants.cameraForward[1] = view.m[2][1];
    rtxdiConstants.cameraForward[2] = view.m[2][2];

    if(frame.historyValid)
    {
        rtxdiConstants.previousDepthIndex = previousGBuffer.depthIndex;
        rtxdiConstants.previousSurfaceIndex = previousGBuffer.surfaceIndex;
        rtxdiConstants.previousGeometricNormalIndex = previousGBuffer.geometricNormalIndex;
        rtxdiConstants.previousMaterialIndex = previousGBuffer.materialIndex;
        rtxdiConstants.previousCameraPosition[0] = previousGBuffer.camera.position.x;
        rtxdiConstants.previousCameraPosition[1] = previousGBuffer.camera.position.y;
        rtxdiConstants.previousCameraPosition[2] = previousGBuffer.camera.position.z;
        rtxdiConstants.previousCameraForward[0] = previousGBuffer.camera.view.m[2][0];
        rtxdiConstants.previousCameraForward[1] = previousGBuffer.camera.view.m[2][1];
        rtxdiConstants.previousCameraForward[2] = previousGBuffer.camera.view.m[2][2];
        rtxdiConstants.previousInverseCameraRelativeViewProjection =
            previousGBuffer.camera.inverseCameraRelativeViewProjection;
    }

    rtxdiConstantsAddress = m_uploadBuffer.Allocate(&rtxdiConstants, sizeof(PathTraceRtxdiConstants),
        D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if(rtxdiConstantsAddress == 0)
    {
        Log::Error("Failed to allocate RTXDI constants.");
        return false;
    }

    m_rtxdiResources.GetReservoirBuffer().Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    return true;
}

bool Renderer::SamePathTraceAccumulationKey(const PathTraceAccumulationKey& left, const PathTraceAccumulationKey& right)
{
    // Bitwise comparison: any representable change, however small, restarts accumulation.
    const bool sameMatrices = std::memcmp(&left.view, &right.view, sizeof(Matrix4)) == 0 &&
        std::memcmp(&left.projection, &right.projection, sizeof(Matrix4)) == 0;
    const bool sameSun = std::memcmp(&left.sun.direction, &right.sun.direction, sizeof(Vector3)) == 0 &&
        std::memcmp(&left.sun.color, &right.sun.color, sizeof(Vector3)) == 0 &&
        left.sun.intensity == right.sun.intensity && left.sun.angularRadius == right.sun.angularRadius;
    bool sameLights = left.lights.lightCount == right.lights.lightCount;

    for(std::uint32_t index = 0; sameLights && index < left.lights.lightCount; ++index)
    {
        sameLights = left.lights.lights[index] == right.lights.lights[index];
    }

    return left.primary == right.primary && sameMatrices && sameSun && sameLights && left.width == right.width &&
        left.height == right.height &&
        left.settings == right.settings && left.topLevelAddress == right.topLevelAddress &&
        left.topLevelRecording == right.topLevelRecording && left.materialRevision == right.materialRevision &&
        left.sceneResourceLifetime == right.sceneResourceLifetime &&
        left.environmentTextureIndex == right.environmentTextureIndex &&
        left.environmentConditionalCDFIndex == right.environmentConditionalCDFIndex &&
        left.environmentTotalWeight == right.environmentTotalWeight && left.skyGeneration == right.skyGeneration;
}

Renderer::SceneLightingInputs Renderer::MakeSceneLightingInputs(const PathTraceAccumulationKey& key,
    std::uint64_t materialBindingEpoch, PathTraceLibraryVariant libraryVariant,
    const RadianceCacheConfigurationIdentity& cache)
{
    SceneLightingInputs inputs{};
    inputs.key = key;
    // World-space radiance does not depend on the camera, the image size or how many samples a pixel accumulates.
    inputs.key.view = Matrix4{};
    inputs.key.projection = Matrix4{};
    inputs.key.width = 0;
    inputs.key.height = 0;
    inputs.key.settings.samplesPerFrame = 0;
    inputs.key.settings.maxAccumulatedSamples = 0;
    inputs.materialBindingEpoch = materialBindingEpoch;
    inputs.libraryVariant = libraryVariant;
    inputs.cache = cache;
    return inputs;
}

bool Renderer::SameSceneLightingInputs(const SceneLightingInputs& left, const SceneLightingInputs& right)
{
    return SamePathTraceAccumulationKey(left.key, right.key) && left.materialBindingEpoch == right.materialBindingEpoch &&
        left.libraryVariant == right.libraryVariant && left.cache == right.cache;
}

void Renderer::LatchSceneLighting(const PathTraceAccumulationKey& key)
{
    const SceneLightingInputs inputs = MakeSceneLightingInputs(key, m_rayTracingScene.m_materialBindingEpoch,
        m_pathTraceReferencePass.GetLibraryVariant(), RadianceCacheConfigurationIdentity{});
    const bool changed = !m_sceneLightingInputs || !SameSceneLightingInputs(*m_sceneLightingInputs, inputs);
    const bool usable = key.sceneResourceLifetime != 0 && m_sceneResourceScene != nullptr;
    m_sceneLightingEpoch.Latch(changed, usable);
    m_sceneLightingInputs = inputs;
}

void Renderer::InvalidateSceneLighting(SceneLightingInvalidation reason) noexcept
{
    m_sceneLightingEpoch.Invalidate(reason);
}

const SceneLightingEpoch::Status& Renderer::GetSceneLightingEpoch() const noexcept
{
    return m_sceneLightingEpoch.GetStatus();
}

bool Renderer::ReSTIRPTSharcAvailable()
{
    if(!NvidiaSharcCapabilityFailure().empty())
    {
        return false;
    }

    // SharcCache::CapabilityFailure does not look at a packaged game's shaders; the twins' presence is the cook's choice.
    if(m_shaderLibrary.IsPackaged())
    {
        return m_shaderLibrary.HasPackagedShader("ReSTIRPT/RestirPtInitialSharc.hlsl", "RestirPtBounceFirstCS",
            ShaderStage::Compute);
    }

    return true;
}

ReSTIRPTShaderSource Renderer::GetReSTIRPTShaderSource() const
{
    ReSTIRPTShaderSource source{};
    source.shaderRoot = m_shaderLibrary.GetShaderRoot();
    source.packagedShaders = m_shaderLibrary.IsPackaged() ? m_packagedShaderPayload : nullptr;
    return source;
}

const std::string& Renderer::NvidiaSharcCapabilityFailure()
{
    if(m_sharcNvidiaCapabilityFailureForTesting)
    {
        return *m_sharcNvidiaCapabilityFailureForTesting;
    }

    if(!m_sharcNvidiaCapabilityFailure)
    {
        m_sharcNvidiaCapabilityFailure = SharcCache::CapabilityFailure(m_graphicsDevice, m_shaderLibrary.GetShaderRoot(),
            m_shaderLibrary.IsPackaged());

        if(!m_sharcNvidiaCapabilityFailure->empty())
        {
            Log::Info("NVIDIA SHARC is unavailable: " + *m_sharcNvidiaCapabilityFailure);
        }
    }

    return *m_sharcNvidiaCapabilityFailure;
}

void Renderer::UpdateNvidiaSharc(bool enabled)
{
    m_sharcNvidia.BeginRecording();
    m_sharcNvidia.ReleaseRetired(m_commandContext.GetCompletedFenceValue());
    const std::uint64_t lastSubmissionFence = m_commandContext.GetLastSubmissionFenceValue();

    if(!enabled)
    {
        m_sharcNvidia.Retire(lastSubmissionFence);
        m_sharcNvidiaFailed = false;
        m_sharcNvidiaSemantics.reset();
        m_sharcNvidiaPreviousCamera.reset();
        return;
    }

    if(m_sharcNvidiaFailed)
    {
        return;
    }

    SharcCache::Settings settings;
    settings.capacityLog2 = m_sharcSettings.nvidiaCapacityLog2;
    settings.sceneScale = m_sharcSettings.nvidiaSceneScale;
    settings.accumulationFrames = m_sharcSettings.nvidiaAccumulationFrames;
    settings.staleFrames = m_sharcSettings.nvidiaStaleFrames;

    if(m_sharcNvidiaRadianceScaleForTesting)
    {
        settings.radianceScale = *m_sharcNvidiaRadianceScaleForTesting;
    }

    if(!m_sharcNvidia.EnsureResources(m_graphicsDevice.GetDevice(), m_shaderLibrary, m_resourceDescriptorHeap, settings,
        lastSubmissionFence, std::exchange(m_sharcNvidiaFailAllocationForTesting, false)))
    {
        m_sharcNvidiaFailed = true;
    }
}

void Renderer::ApplyNvidiaSharcValidity(const PathTraceAccumulationKey& key)
{
    if(!m_sharcNvidia.HasResources())
    {
        return;
    }

    const SceneLightingEpoch::Status& epoch = m_sceneLightingEpoch.GetStatus();
    NvidiaSharcSemantics semantics;
    semantics.sceneResourceLifetime = key.sceneResourceLifetime;
    semantics.environmentTextureIndex = key.environmentTextureIndex;
    semantics.environmentConditionalCDFIndex = key.environmentConditionalCDFIndex;
    semantics.maxPathDepth = key.settings.maxPathDepth;
    semantics.russianRouletteDepth = key.settings.russianRouletteDepth;
    semantics.implementation = m_pathTraceReferencePass.GetRadianceCacheImplementation();

    // The latch's explicit reasons that change what radiance means everywhere: a new scene lifetime or release, and an
    // environment replacement. Geometry, displacement, material, membership and input (light, TLAS) changes adapt.
    constexpr SceneLightingInvalidation clearing = SceneLightingInvalidation::SceneLifetime |
        SceneLightingInvalidation::SceneRelease | SceneLightingInvalidation::Environment | SceneLightingInvalidation::Initial;
    const bool advanced = epoch.advances != m_sharcNvidiaEpochAdvances;
    m_sharcNvidiaEpochAdvances = epoch.advances;

    if((advanced && HasSceneLightingInvalidation(epoch.reasons, clearing)) || !m_sharcNvidiaSemantics ||
        *m_sharcNvidiaSemantics != semantics)
    {
        m_sharcNvidia.RequestClear();
        m_sharcNvidiaPreviousCamera.reset();
    }

    m_sharcNvidiaSemantics = semantics;
}

void Renderer::ApplySharcLightingDiscontinuities(const FrameLighting& lighting)
{
    if(m_sharcPreviousLighting)
    {
        const FrameLighting& previous = *m_sharcPreviousLighting;
        const auto same = [](const Vector3& left, const Vector3& right)
        {
            return left.x == right.x && left.y == right.y && left.z == right.z;
        };
        const bool unchanged = same(previous.sun.direction, lighting.sun.direction) &&
            previous.sun.intensity == lighting.sun.intensity && same(previous.sun.color, lighting.sun.color) &&
            previous.table == lighting.table && previous.tableLightIDs == lighting.tableLightIDs;

        if(unchanged)
        {
            return;
        }

        const LightingDiscontinuities changes = DetectLightingDiscontinuities(previous, lighting);

        if(changes.global)
        {
            m_sharcNvidia.RequestClear();
        }
        else
        {
            m_sharcNvidia.RequestInvalidation(changes.regions);
        }

        *m_sharcPreviousLighting = lighting;
        return;
    }

    m_sharcPreviousLighting = std::make_shared<FrameLighting>(lighting);
}

// ReSTIR PT frames' cap on each SHARC training deposit's luminance (see the training setup in the frame recording), in render
// units at reference EV100 SharcReSTIRPTDepositReferenceEV100 (NeonCity's, where 0.1 was chosen). The frame scales it to its own
// scene's reference EV100, so the cap is the same scene luminance whatever that is.
static constexpr float SharcReSTIRPTDepositLimit = 0.1f;
static constexpr float SharcReSTIRPTDepositReferenceEV100 = 10.0f;

SharcCache::Constants Renderer::MakeNvidiaSharcConstants(const Vector3& cameraPosition,
    const PathTraceReferenceSettings& settings)
{
    SharcCache::Constants constants = m_sharcNvidia.MakeConstants();
    const Vector3 previous = m_sharcNvidiaPreviousCamera.value_or(cameraPosition);
    constants.cameraPosition[0] = cameraPosition.x;
    constants.cameraPosition[1] = cameraPosition.y;
    constants.cameraPosition[2] = cameraPosition.z;
    constants.previousCameraPosition[0] = previous.x;
    constants.previousCameraPosition[1] = previous.y;
    constants.previousCameraPosition[2] = previous.z;
    constants.frameIndex = m_sharcNvidiaFrameIndex++;
    constants.trainingTile = m_sharcSettings.trainingTile;
    constants.trainingTilesX = (m_sceneWidth + constants.trainingTile - 1) / constants.trainingTile;
    constants.trainingTilesY = (m_sceneHeight + constants.trainingTile - 1) / constants.trainingTile;
    constants.queryVertex = m_sharcNvidiaQueryVertexForTesting;
    constants.flags = m_sharcSettings.statistics ? SharcCache::FlagStatistics : 0u;
    constants.depositLuminanceLimit = m_sharcNvidiaDepositLuminanceLimitForTesting;

    // Feedback (cache resampling): every vertex from x1 deposits and the training paths run until NVIDIA's resampling ends
    // them. Depth-matched: only the query vertex deposits, along paths of the production depth, so its cached outgoing
    // radiance is exactly what the production path adds from that vertex on.
    if(m_pathTraceReferencePass.GetRadianceCacheImplementation() == PathTraceRadianceCacheImplementation::NvidiaDepthMatched)
    {
        constants.trainingMaxDepth = settings.maxPathDepth;
        constants.depositFirstVertex = constants.queryVertex;
        constants.depositLastVertex = constants.queryVertex;
    }
    else
    {
        constants.trainingMaxDepth = (std::max)(settings.maxPathDepth, m_sharcNvidiaTrainingMaxDepthForTesting);
        constants.depositFirstVertex = 1;
        constants.depositLastVertex = UINT_MAX;
    }

    m_sharcNvidiaPreviousCamera = cameraPosition;
    return constants;
}

void Renderer::ApplySharcSettings(const SharcSettings& requested, bool rasterPrimary)
{
    TransitionTiming::Scope er1Scope("ApplySharcSettings", 0.5);
    SharcSettings settings = requested;
    settings.enabled = requested.enabled && rasterPrimary;
    settings.trainingTile = requested.trainingTile == 8 ? 8u : 5u;
    const SharcSettings previous = std::exchange(m_sharcSettings, settings);

    // A different estimator (on/off, feedback, capacity, scale) or a reset cache restarts accumulation; density, freezing
    // and the statistics do not change what a path estimates.
    const bool estimatorChanged = settings.resetRequest != previous.resetRequest ||
        settings.nvidiaCacheFeedback != previous.nvidiaCacheFeedback ||
        settings.nvidiaCapacityLog2 != previous.nvidiaCapacityLog2 || settings.nvidiaSceneScale != previous.nvidiaSceneScale;

    if(settings.enabled != previous.enabled || (settings.enabled && estimatorChanged))
    {
        // The denoiser's temporal history is kept across accumulation restarts (camera motion); a different estimator
        // must not be blended with it.
        m_pathTraceResetPending = true;
        m_pathTraceTemporalPass.InvalidateHistory();
        m_nrdPathTraceHistoryValid = false;
        m_nrdRelaxHistoryValid = false;
        m_nrdHybridHistoryValid = false;
    }

    if(!settings.enabled)
    {
        m_sharcStatus = {};
        return;
    }

    if(settings.resetRequest != previous.resetRequest)
    {
        m_sharcNvidia.RequestClear();
    }
}

void Renderer::ApplyPathTraceDenoiser(PathTraceDenoiserMode requested, bool rasterPrimary)
{
    // NRD.4B: REBLUR is implemented; NRD.RELAX.4: so is RELAX; HYBRID.5: so is the hybrid.
    const PathTraceDenoiserMode mode = rasterPrimary ? requested : PathTraceDenoiserMode::Off;

    // NRD.4B: histories never cross modes; entering or leaving REBLUR restarts its history. NRD.RELAX.4: RELAX's too, and a
    // mode change retries a failed RELAX creation. HYBRID.5: the same for the hybrid.
    if(mode != m_pathTraceDenoiserMode)
    {
        m_nrdPathTraceHistoryValid = false;
        m_nrdPathTraceCreationFailed = false;
        m_nrdRelaxHistoryValid = false;
        m_nrdHybridHistoryValid = false;
        m_nrdRelaxCreationFailed = false;
        m_nrdHybridCreationFailed = false;
    }

    m_pathTraceDenoiserMode = mode;
    // REBLUR, (NRD.RELAX.4) RELAX and (HYBRID.5) the hybrid keep the Engine stages enabled: a frame they cannot denoise
    // falls back to them (RecordPathTraceReference skips them on frames an NRD mode presents).
    const bool denoise = mode == PathTraceDenoiserMode::Engine || mode == PathTraceDenoiserMode::NrdReblur ||
        mode == PathTraceDenoiserMode::NrdRelax || mode == PathTraceDenoiserMode::NrdHybrid;

    if(denoise == m_pathTraceDenoiserOption)
    {
        return;
    }

    // Extraction feeds the temporal pass, whose history the spatial pass filters and presents. Each stage's own
    // history rules apply: a frame without the temporal pass breaks its chain, so turning it back on starts afresh.
    m_pathTraceDenoiserOption = denoise;
    m_pathTraceSignalExtraction = denoise;
    m_pathTraceTemporal = denoise;
    m_pathTraceTemporalPresentation = denoise;
    m_pathTraceSpatial = denoise;
}

void Renderer::ApplyCameraJitter(bool requested)
{
    if(requested == m_cameraJitterOption)
    {
        return;
    }

    // Histories recorded with the other sampling pattern are not reused.
    m_cameraJitterOption = requested;
    m_cameraJitterPhase = 0;
    m_upscalerHistoryResetPending = true;
    m_pathTraceResetPending = true;
    m_pathTraceTemporalPass.InvalidateHistory();
    InvalidatePreviousGBufferHistory();
    m_rtxdiResources.InvalidateHistory();
}

std::uint32_t Renderer::DlssJitterPhaseCount(unsigned int renderWidth, unsigned int renderHeight,
    unsigned int outputWidth, unsigned int outputHeight) noexcept
{
    if(renderWidth == 0 || renderHeight == 0)
    {
        return 16u;
    }

    // The pixel-area ratio: the guide scales the base count by it (8, 18, 24, 32, 72 for 1, 1.5, 1.724, 2, 3 per axis).
    // Rounded to the nearest count, so an odd render extent (853 x 480 for 1280 x 720 Quality) keeps the table's 18.
    const double areaRatio = (static_cast<double>(outputWidth) * outputHeight) /
        (static_cast<double>(renderWidth) * renderHeight);
    const auto scaled = static_cast<std::uint32_t>(std::lround(8.0 * areaRatio));
    return (std::max)(16u, scaled);
}

void Renderer::FailDlss(const std::string& stage, const std::string& detail)
{
    const std::string failure = stage + ": " + (detail.empty() ? "unavailable" : detail);
    if(m_dlssFailure != failure) Log::Warning("DLSS: " + failure + "; Native fallback scheduled.");
    m_dlssFailure = failure;
    m_dlssActiveLastFrame = false;
    m_dlssEvaluatedLastFrame = false;
}

bool Renderer::EnsureDlssFeature(const UpscalerFrameInputs& inputs, std::string& failure)
{
    const std::optional<DlssQualityPreset> preset = GetDlssPreset(m_renderScale);

    // An existing feature for these extents (or a memoized failure): no NGX creation, nothing recorded.
    if(!m_dlssBackend.FeatureCreationNeeded(inputs.renderWidth, inputs.renderHeight, inputs.outputWidth, inputs.outputHeight,
        preset))
    {
        return m_dlssBackend.EnsureFeature(nullptr, inputs.renderWidth, inputs.renderHeight, inputs.outputWidth,
            inputs.outputHeight, preset);
    }

    // Only the reconstruction feature in use keeps NGX resources: Ray Reconstruction's is released (and its memory freed),
    // and a Super Resolution feature for other extents is released before the new one is created.
    if(!ReleaseDlssFeature(DlssFeatureKind::RayReconstruction, true, false) ||
        !ReleaseDlssFeature(DlssFeatureKind::SuperResolution, false, false))
    {
        failure = "an earlier NGX feature could not be released safely";
        return false;
    }

    return CreateDlssFeatureOnLifecycleList(DlssFeatureKind::SuperResolution, [&](ID3D12GraphicsCommandList* list)
    {
        return m_dlssBackend.EnsureFeature(list, inputs.renderWidth, inputs.renderHeight, inputs.outputWidth,
            inputs.outputHeight, preset);
    }, failure);
}

void Renderer::RecoverNgxIfRequired()
{
    // Only between frames: never while a recording (which may hold an NGX evaluation) is open, never after a failed
    // attempt until Retry, and only when a discarded evaluation made the instance's state tracking unreliable.
    if(!m_dlssBackend.RecoveryRequired() || m_ngxRecoveryBlocked || m_commandRecordingGeneration != 0 ||
        m_activeRecordingGeneration != 0)
    {
        return;
    }

    using Clock = std::chrono::steady_clock;
    const auto milliseconds = [](Clock::time_point from, Clock::time_point to)
    {
        return std::chrono::duration<double, std::milli>(to - from).count();
    };
    const TransitionTiming::Scope recoveryTiming("NGX restart after a discarded evaluation", 0.0,
        TransitionTiming::TransitionsAndStartup);
    NgxRecoveryTiming timing;
    const Clock::time_point start = Clock::now();

    // 1. Every submitted use of NGX (frames and lifecycle submissions, all on this queue) completes.
    if(!m_commandContext.WaitForGPU())
    {
        m_ngxRecoveryBlocked = true;
        FailDlss("NGX recovery", "the GPU drain before the NGX restart failed");
        return;
    }

    const Clock::time_point drained = Clock::now();
    // 2. Every feature handle and parameter map, then the instance itself (and with it NGX's pooled resources).
    m_dlssBackend.Shutdown();
    const Clock::time_point shutDown = Clock::now();
    // 3. The existing initialization path, synchronously (this is the failure path).
    m_dlssBackend.Initialize(m_graphicsDevice.GetDevice());
    const Clock::time_point initialized = Clock::now();
    timing.drainMilliseconds = milliseconds(start, drained);
    timing.shutdownMilliseconds = milliseconds(drained, shutDown);
    timing.initializeMilliseconds = milliseconds(shutDown, initialized);
    m_lastNgxRecoveryTiming = timing;

    if(m_dlssBackend.GetStatus().availability != DlssAvailability::Available)
    {
        // Fail closed: the recovery requirement stays set, so nothing evaluates or creates on this instance; the existing
        // failure latch presents Native from the next safe boundary. Retry may attempt the restart again.
        m_ngxRecoveryBlocked = true;
        FailDlss("NGX recovery", "NGX reinitialization failed: " + m_dlssBackend.GetStatus().detail);
        return;
    }

    // 4. A consistent instance: the next eligible frame creates its feature on the lifecycle list and evaluates it from a
    // reset (a new feature has no submitted evaluation; the upscaler reset is requested as well).
    m_dlssBackend.MarkRecovered();
    m_upscalerHistoryResetPending = true;
    m_dlssEvaluatedLastFrame = false;
    m_dlssActiveLastFrame = false;
    m_rrEvaluatedLastFrame = false;
    ++m_ngxRecoveriesForTesting;
    Log::Info("DLSS: NGX restarted after a discarded evaluation (drain " + std::to_string(timing.drainMilliseconds) +
        " ms, shutdown " + std::to_string(timing.shutdownMilliseconds) + " ms, initialize " +
        std::to_string(timing.initializeMilliseconds) + " ms).");
}

bool Renderer::CreateDlssFeatureOnLifecycleList(DlssFeatureKind kind,
    const std::function<bool(ID3D12GraphicsCommandList*)>& create, std::string& failure)
{
    const auto creationStart = std::chrono::steady_clock::now();
    ID3D12GraphicsCommandList* const lifecycleList = m_commandContext.BeginLifecycleCommands();

    if(!lifecycleList)
    {
        failure = "the NGX lifecycle command list is unavailable";
        return false;
    }

    const bool created = create(lifecycleList);

    if(!m_dlssBackend.HasFeature(kind))
    {
        // NGX created nothing: whatever it may have recorded is never executed.
        m_commandContext.AbandonLifecycleCommands();
        return false;
    }

    if(!created)
    {
        // A handle without a usable creation (a partial initialization): its creation commands never execute, so the
        // handle is released at once.
        std::string detail = m_dlssBackend.GetFeatureStatus().detail;

        if(kind == DlssFeatureKind::RayReconstruction)
        {
            detail = m_dlssBackend.GetRayReconstructionFeatureStatus().detail;
        }
        else if(kind == DlssFeatureKind::FrameGeneration)
        {
            detail = m_dlssBackend.GetFrameGenerationFeatureStatus().detail;
        }

        m_commandContext.AbandonLifecycleCommands();
        m_dlssBackend.AbandonFeatureCreation(kind, detail);
        return false;
    }

    std::uint64_t fenceValue = 0;

    if(!m_commandContext.SubmitLifecycleCommands(fenceValue))
    {
        failure = "the NGX lifecycle command list could not be submitted";
        m_dlssBackend.AbandonFeatureCreation(kind, failure);
        return false;
    }

    // On the frame queue ahead of every later frame submission, so the first evaluation follows the creation; no wait.
    m_dlssBackend.ConfirmFeatureCreation(kind, fenceValue);
    ++m_ngxLifecycleCreationsForTesting;
    m_dlssFeatureCreatedThisRecording = true;
    m_lastNgxCreationMilliseconds =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - creationStart).count();
    return true;
}

bool Renderer::ReleaseDlssFeature(DlssFeatureKind kind, bool freeMemory, bool gpuIdle)
{
    // Without a handle the release still clears the feature status, including a memoized creation failure, so a resize or
    // Retry tries the creation again (the pre-RR.1A ReleaseFeature behaviour).
    if(!m_dlssBackend.HasFeature(kind))
    {
        return m_dlssBackend.ReleaseFeature(kind, 0, true, freeMemory);
    }

    const std::uint64_t completed = m_commandContext.GetCompletedFenceValue();

    if(gpuIdle || m_dlssBackend.CanReleaseFeature(kind, completed, false))
    {
        return m_dlssBackend.ReleaseFeature(kind, completed, gpuIdle, freeMemory);
    }

    // A lifecycle transition whose feature's last submitted use has not completed: wait for it (never in steady frames).
    const TransitionTiming::Scope waitTiming("DLSS feature release wait", 0.0, TransitionTiming::TransitionsAndStartup);
    ++m_ngxReleaseWaitsForTesting;
    return m_commandContext.WaitForGPU() &&
        m_dlssBackend.ReleaseFeature(kind, m_commandContext.GetCompletedFenceValue(), true, freeMemory);
}

void Renderer::ConfirmNgxRecordingSubmitted(std::uint64_t recording, std::uint64_t fenceValue)
{
    m_dlssBackend.ConfirmRecordingSubmitted(recording, fenceValue);
    m_upscalerResetConsumedInRecording = false;
}

void Renderer::DiscardNgxRecordingState()
{
    // A discarded recording's DLSS outcome never reached the GPU: it is not "the last frame evaluated", and a history reset
    // it consumed is requested again. The backend independently resets any feature whose evaluation it discarded.
    m_dlssEvaluatedLastFrame = false;
    m_dlssActiveLastFrame = false;
    m_rrEvaluatedLastFrame = false;

    if(std::exchange(m_upscalerResetConsumedInRecording, false))
    {
        m_upscalerHistoryResetPending = true;
    }

    // RR.1A: resolves the backend's pending evaluation now, so a discarded one marks the NGX instance for its restart
    // before the next frame (RecoverNgxIfRequired).
    m_dlssBackend.RecoveryRequired();
}

bool Renderer::CreateRayReconstructionFeatureForTesting(DlssRayReconstructionQuality quality, std::string& failure)
{
    unsigned int renderWidth = m_outputWidth;
    unsigned int renderHeight = m_outputHeight;

    if(quality != DlssRayReconstructionQuality::Dlaa && !m_dlssBackend.QueryRayReconstructionOptimalRenderExtent(quality,
        m_outputWidth, m_outputHeight, renderWidth, renderHeight))
    {
        failure = m_dlssBackend.GetRayReconstructionFeatureStatus().detail;
        return false;
    }

    if(!m_dlssBackend.RayReconstructionCreationNeeded(renderWidth, renderHeight, m_outputWidth, m_outputHeight, quality))
    {
        return m_dlssBackend.EnsureRayReconstructionFeature(nullptr, renderWidth, renderHeight, m_outputWidth, m_outputHeight,
            quality);
    }

    // The ownership policy RR.1C will use: Super Resolution's feature is released (memory freed) before Ray Reconstruction's
    // is created.
    if(!ReleaseDlssFeature(DlssFeatureKind::SuperResolution, true, false) ||
        !ReleaseDlssFeature(DlssFeatureKind::RayReconstruction, true, false))
    {
        failure = "an earlier NGX feature could not be released safely";
        return false;
    }

    const bool created = CreateDlssFeatureOnLifecycleList(DlssFeatureKind::RayReconstruction,
        [&](ID3D12GraphicsCommandList* list)
    {
        return m_dlssBackend.EnsureRayReconstructionFeature(list, renderWidth, renderHeight, m_outputWidth, m_outputHeight,
            quality);
    }, failure);

    if(!created && failure.empty())
    {
        failure = m_dlssBackend.GetRayReconstructionFeatureStatus().detail;
    }

    // The next Super Resolution frame recreates its feature (and with it the history).
    m_dlssEvaluatedLastFrame = false;
    return created;
}

void Renderer::SetRrInputPreparationForTesting(bool enabled, bool diagnostics)
{
    m_rrInputPreparationForTesting = enabled;
    m_rrInputDiagnosticsForTesting = enabled && diagnostics;

    if(!enabled && m_rrInputPreparationPass.HasTextures() && m_commandContext.WaitForGPU())
    {
        m_rrInputPreparationPass.ReleaseTextures();
    }
}

bool Renderer::ReleaseRayReconstructionFeatureForTesting()
{
    return ReleaseDlssFeature(DlssFeatureKind::RayReconstruction, true, false);
}

void Renderer::RestoreDlssGraphicsState(ID3D12GraphicsCommandList* commandList)
{
    ID3D12DescriptorHeap* heaps[] = {m_resourceDescriptorHeap.GetHeap()};
    commandList->SetDescriptorHeaps(1, heaps);
    commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const D3D12_VIEWPORT viewport{0, 0, float(m_outputWidth), float(m_outputHeight), 0, 1};
    const D3D12_RECT scissor{0, 0, LONG(m_outputWidth), LONG(m_outputHeight)};
    commandList->RSSetViewports(1, &viewport);
    commandList->RSSetScissorRects(1, &scissor);
    // Each following pass binds its own root signature, pipeline and targets.
}

void Renderer::PublishDlssReadout()
{
    if(!m_debugUIInitialized) return;
    const auto& backend = m_dlssBackend.GetStatus();
    const auto& feature = m_dlssBackend.GetFeatureStatus();
    const bool requested = m_dlssNormalRequest || IsDlssRenderScale(m_requestedRenderScale);
    std::string state;
    // RR.1D: an effective Ray Reconstruction replaces Super Resolution on every frame.
    if(m_rayReconstructionEffective) state = "Replaced by DLSS Ray Reconstruction";
    else if(!requested) state = backend.availability == DlssAvailability::Available ? "Available (disabled)" : "Disabled";
    else if(!m_dlssFailure.empty()) state = "Failed";
    else if(backend.availability != DlssAvailability::Available) state = "Unavailable";
    else if(!m_dlssEligible) state = m_debugUI.IsDlssPreparing() ? "Initializing (waiting for mode / denoiser)" : "Unavailable";
    else if(m_dlssActiveLastFrame) state = "Active";
    else state = "Initializing / awaiting eligible frame";
    std::string detail = std::string("Backend: ") + DlssAvailabilityName(backend.availability) + ". " + backend.detail;
    detail += " Internal " + std::to_string(m_sceneWidth) + "x" + std::to_string(m_sceneHeight) +
        "; output " + std::to_string(m_outputWidth) + "x" + std::to_string(m_outputHeight) + ".";
    if(auto preset = GetDlssPreset(m_requestedRenderScale)) detail += std::string(" Requested ") + DlssQualityPresetName(*preset) + ".";
    detail += feature.active ? " Feature created." : " No feature created.";
    if(requested && !m_dlssEligible) detail += " Requires active raster-primary rendering and a ready denoiser.";
    if(!m_dlssFailure.empty()) detail += " " + m_dlssFailure;
    else if(requested && m_dlssInactiveReason[0] != '\0') detail += std::string(" ") + m_dlssInactiveReason;
    if(!feature.detail.empty() && (feature.active || !m_dlssFailure.empty())) detail += " " + feature.detail;
    if(!m_dlssFailure.empty() && PresentationResolveActive())
        detail += " Transitional bilinear output; Native scheduled at the next safe resize boundary.";
    else if(m_renderScale == RenderScale::Native) detail += " Effective Native.";
    if(state != m_dlssPublishedState || detail != m_dlssPublishedDetail)
    {
        Log::Info("DLSS: " + state + ". " + detail);
        m_dlssPublishedState = state;
        m_dlssPublishedDetail = detail;
    }
    const bool canRetry = backend.availability != DlssAvailability::NotCompiled &&
        (!m_dlssFailure.empty() || (requested && backend.availability != DlssAvailability::Available));
    m_debugUI.SetDlssReadout(std::move(state), std::move(detail), canRetry);

    // RR.1A: Ray Reconstruction's capability and feature slot. RR.1D: the selection's requested and effective state.
    const DlssRayReconstructionStatus& rr = backend.rayReconstruction;
    const DlssFeatureStatus& rrFeature = m_dlssBackend.GetRayReconstructionFeatureStatus();
    const bool srFeature = m_dlssBackend.HasFeature(DlssFeatureKind::SuperResolution);
    const bool rrHandle = m_dlssBackend.HasFeature(DlssFeatureKind::RayReconstruction);
    const char* const rrQuality = DlssRayReconstructionQualityName(RayReconstructionQuality(m_renderScale));
    std::string rrState;

    if(!m_rayReconstructionRequested)
    {
        rrState = std::string("Not selected (") + DlssRayReconstructionAvailabilityName(rr.availability) + ")";
    }
    else if(!m_rrFailure.empty())
    {
        rrState = "Failed; NRD Hybrid fallback";
    }
    else if(!m_rayReconstructionEffective)
    {
        rrState = std::string("Selected but unavailable (") + DlssRayReconstructionAvailabilityName(rr.availability) +
            "); NRD Hybrid renders";
    }
    else if(m_rrEvaluatedLastFrame)
    {
        rrState = std::string("Active (") + rrQuality + ")";
    }
    else
    {
        rrState = std::string("Selected (") + rrQuality + "); awaiting an eligible frame";
    }

#if defined(ENGINE_HAS_DLSS_RR)
    std::string rrDetail = "Compiled: yes. ";
#else
    std::string rrDetail = "Compiled: no. ";
#endif
    rrDetail += std::string("Runtime nvngx_dlssd.dll: ") + (rr.runtimePresent ? "present" : "not found") + ". NGX: " +
        (rr.available ? "available" : "not available") + ". " + rr.detail;
    rrDetail += rrHandle ? " Feature: created (" + std::to_string(rrFeature.renderWidth) + "x" +
        std::to_string(rrFeature.renderHeight) + " -> " + std::to_string(rrFeature.outputWidth) + "x" +
        std::to_string(rrFeature.outputHeight) + ")." : " Feature: none.";
    rrDetail += std::string(" Active NGX feature: ") + (srFeature ? "Super Resolution" : rrHandle ? "Ray Reconstruction" : "none") +
        ".";
    rrDetail += std::string(" Requested: ") + (m_rayReconstructionRequested ? "yes" : "no") +
        "; effective: " + (m_rayReconstructionEffective ? "yes" : "no") + "; last frame: " +
        (m_rrEvaluatedLastFrame ? "evaluated" : m_rrInactiveReason[0] != '\0' ? m_rrInactiveReason : "not evaluated") + ".";
    if(!m_rrFailure.empty()) rrDetail += " Failure: " + m_rrFailure + " (NRD Hybrid fallback).";
    if(m_rrEvaluatedLastFrame && !rrFeature.detail.empty()) rrDetail += " " + rrFeature.detail;

    if(m_rayReconstructionRequested && !m_rayReconstructionEffective && m_rrFailure.empty() &&
        rr.availability == DlssRayReconstructionAvailability::Available)
        rrDetail += " Ray Reconstruction needs Native or a DLSS preset (the diagnostic render scales keep their paths).";

    if(rrState != m_rayReconstructionPublishedState || rrDetail != m_rayReconstructionPublishedDetail)
    {
        Log::Info("DLSS Ray Reconstruction: " + rrState + ". " + rrDetail);
        m_rayReconstructionPublishedState = rrState;
        m_rayReconstructionPublishedDetail = rrDetail;
        // A latched failure can be retried: Retry clears it at the next ResizeScene (an unavailable runtime cannot).
        const bool rrCanRetry = m_rayReconstructionRequested && !m_rrFailure.empty();
        m_debugUI.SetRayReconstructionReadout(std::move(rrState), std::move(rrDetail), rrCanRetry);
    }

    // FG.1: Frame Generation's capability and feature slot; FG.3: its requested and effective state.
    const DlssFrameGenerationStatus& fg = backend.frameGeneration;
    const DlssFeatureStatus& fgFeature = m_dlssBackend.GetFrameGenerationFeatureStatus();
    const bool fgHandle = m_dlssBackend.HasFeature(DlssFeatureKind::FrameGeneration);
    const bool fgAvailable = fg.availability == DlssFrameGenerationAvailability::Available;
    std::string fgState;

    if(!m_frameGenerationRequested)
    {
        fgState = std::string("Off (") + DlssFrameGenerationAvailabilityName(fg.availability) + ")";
    }
    else if(!fgAvailable)
    {
        fgState = std::string("On but unavailable (") + DlssFrameGenerationAvailabilityName(fg.availability) + ")";
    }
    else if(m_frameGenerationEvaluatedLastFrame)
    {
        fgState = "Active (2x)";
    }
    else
    {
        fgState = std::string("On; not generating: ") +
            (m_frameGenerationInactiveReason.empty() ? "waiting for a frame" : m_frameGenerationInactiveReason);
    }

#if defined(ENGINE_HAS_DLSS_FG)
    std::string fgDetail = "Compiled: yes. ";
#else
    std::string fgDetail = "Compiled: no. ";
#endif
    fgDetail += std::string("Runtime nvngx_dlssg.dll: ") + (fg.runtimePresent ? "present" : "not found") + ". NGX: " +
        (fg.available ? "available" : "not available") + "; multi-frame count maximum " +
        std::to_string(fg.multiFrameCountMax) + ". " + fg.detail;

    if(fgHandle)
    {
        fgDetail += " Feature: created (" + std::to_string(fgFeature.outputWidth) + "x" +
            std::to_string(fgFeature.outputHeight) + " output, " + std::to_string(fgFeature.renderWidth) + "x" +
            std::to_string(fgFeature.renderHeight) + " depth and motion vectors).";
    }
    else
    {
        fgDetail += " Feature: none.";
    }

    if(fgState != m_frameGenerationPublishedState || fgDetail != m_frameGenerationPublishedDetail)
    {
        Log::Info("DLSS Frame Generation: " + fgState + ". " + fgDetail);
        m_frameGenerationPublishedState = fgState;
        m_frameGenerationPublishedDetail = fgDetail;
        m_debugUI.SetFrameGenerationReadout(std::move(fgState), std::move(fgDetail), fgAvailable);
    }
}

namespace
{
    // viewProjection with every depth moved to that of a point nearer by `fraction` of its view distance. Clip z is
    // A * w + B for constant A and B, so scaling B does it.
    Matrix4 PullDepthNearer(const Matrix4& viewProjection, float fraction)
    {
        const auto& z = viewProjection.m[2];
        const auto& w = viewProjection.m[3];
        const float lengthSquared = w[0] * w[0] + w[1] * w[1] + w[2] * w[2];

        // Orthographic: w is constant.
        if(!(lengthSquared > 0.0f))
        {
            return viewProjection;
        }

        const float a = (z[0] * w[0] + z[1] * w[1] + z[2] * w[2]) / lengthSquared;
        Matrix4 pulled = viewProjection;
        pulled.m[2][3] += (z[3] - a * w[3]) * fraction;
        return pulled;
    }
}

bool Renderer::EnsureEditorOverlayTargets()
{
    if(m_overlayDepth.GetResource())
    {
        return true;
    }

    // Scoped to creation only, so the per-frame path pays nothing for attribution.
    const MemoryCategoryScope memoryScope(MemoryCategory::Editor);
    ID3D12Device* const device = m_graphicsDevice.GetDevice();
    const bool created = m_overlayDepth.Initialize(device, m_outputWidth, m_outputHeight, m_dsvDescriptorHeap,
        m_resourceDescriptorHeap) && m_overlaySelectionMask.Initialize(device, m_outputWidth, m_outputHeight,
        DXGI_FORMAT_R8_UNORM, m_rtvDescriptorHeap, m_resourceDescriptorHeap);

    if(!created)
    {
        m_overlayDepth.Shutdown();
        m_overlaySelectionMask.Shutdown();
    }

    return created;
}

void Renderer::ResolveEditorOverlayDepth(ID3D12GraphicsCommandList* commandList, const Matrix4& unjitteredViewProjection,
    bool objectsMoved)
{
    ID3D12Device* const device = m_graphicsDevice.GetDevice();
    m_overlayDepthResolvedThisFrame = !m_editorOverlayRedraw && !m_packagedRuntime && m_cameraJitterStatus.active &&
        EnsureEditorOverlayTargets() && m_presentationResolvePass.InitializeDepth(device, m_shaderLibrary);

    if(m_overlayDepthResolvedThisFrame && !m_overlayDepthHistory.GetResource())
    {
        const MemoryCategoryScope memoryScope(MemoryCategory::Editor);
        m_overlayDepthHistoryValid = false;
        m_overlayDepthResolvedThisFrame = m_overlayDepthHistory.Initialize(device, m_outputWidth, m_outputHeight,
            DXGI_FORMAT_R32G32_FLOAT, m_rtvDescriptorHeap, m_resourceDescriptorHeap, {0.0f, 0.0f, 0.0f, 1.0f},
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) && m_overlayDepthHistory.CreateUAV(device);

        if(!m_overlayDepthResolvedThisFrame)
        {
            m_overlayDepthHistory.Shutdown();
        }
    }

    if(!m_overlayDepthResolvedThisFrame)
    {
        m_overlayDepthHistoryValid = false;
        return;
    }

    // Longer than any jitter cycle. A moving object must not leave its old depth behind.
    constexpr std::uint32_t StillSceneMisses = 80;
    const std::uint32_t allowedMisses = objectsMoved ? 0u : StillSceneMisses;
    const bool historyValid = m_overlayDepthHistoryValid &&
        std::memcmp(m_overlayDepthHistoryView.m, unjitteredViewProjection.m, sizeof(unjitteredViewProjection.m)) == 0;
    m_overlayDepthHistoryView = unjitteredViewProjection;
    m_overlayDepthHistoryValid = true;

    const auto setExtent = [&](unsigned int width, unsigned int height)
    {
        const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        commandList->RSSetViewports(1, &viewport);
        commandList->RSSetScissorRects(1, &scissor);
    };

    setExtent(m_outputWidth, m_outputHeight);
    m_presentationResolvePass.ExecuteDepth(commandList, m_gBuffer.GetDepth(), m_sceneWidth, m_sceneHeight, m_overlayDepth,
        m_outputWidth, m_outputHeight, m_cameraJitterStatus.x, m_cameraJitterStatus.y, m_overlayDepthHistory, historyValid,
        allowedMisses);
    setExtent(m_sceneWidth, m_sceneHeight);
}

bool Renderer::RecordEditorOverlayPrepass(ID3D12GraphicsCommandList* commandList, const Scene& scene,
    const RendererOptions& options, D3D12_GPU_VIRTUAL_ADDRESS unjitteredCameraConstantsAddress,
    const Matrix4& unjitteredViewProjection, bool depthOnly, bool reuseDepth,
    D3D12_GPU_VIRTUAL_ADDRESS selectionCameraConstantsAddress)
{
    // Stage 1: output-extent targets, created on first use and after each resize.
    if(!EnsureEditorOverlayTargets())
    {
        return false;
    }

    const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(m_outputWidth), static_cast<float>(m_outputHeight),
        0.0f, 1.0f};
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(m_outputWidth), static_cast<LONG>(m_outputHeight)};
    commandList->RSSetViewports(1, &viewport);
    commandList->RSSetScissorRects(1, &scissor);
    commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    // Stage 2: depth of every mesh object in view with the unjittered camera (the mask target takes the pipeline's
    // colour writes and is cleared afterwards). Objects wholly outside the view (SlotInView) or behind nearer depth
    // (RecordOverlayDepthDraws) are skipped; they show in no pixel, so the depth is unchanged.
    // Depth only (packaged frames, haze depth step 1): no colour target is bound, so the pass writes depth alone; used only
    // when every pipeline the slots may need has its depth-only twin.
    const bool depthOnlyDraws = depthOnly && m_selectionMaskPass.HasDepthOnly();
    m_overlaySelectionMask.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const D3D12_CPU_DESCRIPTOR_HANDLE maskRTV = m_overlaySelectionMask.GetRTV();
    const RenderSlotView slots(scene);

    if(!reuseDepth)
    {
        m_overlayDepth.Transition(commandList, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        commandList->ClearDepthStencilView(m_overlayDepth.GetDSV(), D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
        const D3D12_CPU_DESCRIPTOR_HANDLE depthDSV = m_overlayDepth.GetDSV();
        commandList->OMSetRenderTargets(depthOnlyDraws ? 0u : 1u, depthOnlyDraws ? nullptr : &maskRTV, FALSE, &depthDSV);
        RecordOverlayDepthDraws(commandList, slots, unjitteredCameraConstantsAddress, unjitteredViewProjection, depthOnlyDraws);
    }

    // Stage 3: the selected objects into the mask, depth-tested (LESS_EQUAL, read-only) as the geometry pass's mask.
    // Packaged frames have no selection: the cleared mask is all the tone map needs.
    const float maskClearColor[] = {0.0f, 0.0f, 0.0f, 1.0f};
    commandList->ClearRenderTargetView(maskRTV, maskClearColor, 0, nullptr);

    if(depthOnly)
    {
        m_overlaySelectionMask.Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        m_overlayDepth.Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        return true;
    }

    m_overlayDepth.Transition(commandList, D3D12_RESOURCE_STATE_DEPTH_READ);
    const D3D12_CPU_DESCRIPTOR_HANDLE readOnlyDSV = m_overlayDepth.GetReadOnlyDSV();
    commandList->OMSetRenderTargets(1, &maskRTV, FALSE, &readOnlyDSV);
    const size_t selectionCount = options.selectedObjects.empty() ? 1 : options.selectedObjects.size();

    for(size_t selection = 0; selection < selectionCount; ++selection)
    {
        const size_t index = options.selectedObjects.empty() ? options.selectedObject : options.selectedObjects[selection];

        if(index < slots.Count())
        {
            DrawSelectionMask(commandList, slots, index, selectionCameraConstantsAddress);
        }
    }

    // The tone map reads both; the overlays test the depth (they transition it themselves).
    m_overlaySelectionMask.Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    m_overlayDepth.Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    return true;
}

bool Renderer::RecordDlssEvaluation(ID3D12GraphicsCommandList* commandList, unsigned int frameIndex)
{
    const UpscalerFrameInputs& inputs = m_upscalerInputs;

    // Stage 1: DLSS needs this frame's denoised, changing image and the prepared inputs.
    if(m_dlssEvaluationFailureForTesting)
    {
        FailDlss("Evaluation", "forced diagnostic failure");
        m_dlssInactiveReason = "DLSS evaluation failed (diagnostic)";
        return false;
    }

    if(!inputs.prepared)
    {
        FailDlss("Input preparation", "inputs not prepared");
        m_dlssInactiveReason = "inputs not prepared";
        return false;
    }

    if(!inputs.colorIsPerFrameDenoised && !m_dlssColorOverrideForTesting)
    {
        FailDlss("Color input", "no fresh per-frame denoised color");
        m_dlssInactiveReason = "the path-tracing denoiser is off (no per-frame denoised colour)";
        return false;
    }

    // RR.1A: an NGX instance awaiting its restart (a discard detected during this recording) is not used. This frame
    // presents the transitional resolve without latching a DLSS failure; the restart runs before the next recording.
    if(m_dlssBackend.RecoveryRequired())
    {
        m_dlssInactiveReason = "NGX recovery pending after a discarded evaluation";
        return false;
    }

    TransitionTiming::Scope dlssFeatureScope("DlssEnsureFeature", 0.5);
    m_dlssFeatureCreatedThisRecording = false;
    // RR.1A: created (when needed) on a lifecycle list submitted ahead of this frame, never on this discardable recording.
    std::string creationFailure;
    const bool featureReady = EnsureDlssFeature(inputs, creationFailure);
    if(!featureReady)
    {
        FailDlss("Feature creation", creationFailure.empty() ? m_dlssBackend.GetFeatureStatus().detail : creationFailure);
        m_dlssInactiveReason = m_dlssBackend.GetStatus().availability != DlssAvailability::Available ?
            "DLSS unavailable" : "DLSS feature creation failed";
        return false;
    }

    // Stage 2: the states DLSS requires (Programming Guide 3.4); it returns the resources to them.
    RenderTarget& color = m_dlssColorOverrideForTesting ? *m_dlssColorOverrideForTesting : *inputs.color;
    constexpr D3D12_RESOURCE_STATES input = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    color.Transition(commandList, input);
    inputs.depth->Transition(commandList, input);
    inputs.dlssMotionVectors->Transition(commandList, input);
    inputs.exposure->Transition(commandList, input);
    m_presentationColor.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    // Stage 3: the evaluation. Jitter converts from Engine's convention (sample = pixel centre + offset) to NGX's.
    const float signX = m_dlssJitterSignForTesting ? (*m_dlssJitterSignForTesting)[0] : DlssJitterSignX;
    const float signY = m_dlssJitterSignForTesting ? (*m_dlssJitterSignForTesting)[1] : DlssJitterSignY;
    DlssEvaluation evaluation{};
    evaluation.color = color.GetResource();
    evaluation.output = m_presentationColor.GetResource();
    evaluation.depth = inputs.depth->GetResource();
    evaluation.motionVectors = inputs.dlssMotionVectors->GetResource();
    evaluation.exposure = inputs.exposure->GetResource();
    evaluation.jitterOffsetX = signX * inputs.jitterX;
    evaluation.jitterOffsetY = signY * inputs.jitterY;
    evaluation.renderWidth = inputs.renderWidth;
    evaluation.renderHeight = inputs.renderHeight;
    // A history discontinuity or a gap in DLSS frames starts DLSS history again. RR.1A: Evaluate adds a fresh feature (no
    // submitted evaluation yet) and a discarded or unconfirmed earlier evaluation (DlssBackend::EvaluationNeedsReset).
    evaluation.reset = inputs.reset || !m_dlssEvaluatedLastFrame;

    m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::DlssEvaluate);
    const bool evaluated = m_dlssBackend.Evaluate(commandList, evaluation);
    RestoreDlssGraphicsState(commandList);
    m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::DlssEvaluate);

    if(!evaluated)
    {
        // The caller overwrites the complete output with a transitional resolve, even if NGX partially wrote it.
        FailDlss("Evaluation", m_dlssBackend.GetFeatureStatus().detail);
        m_dlssInactiveReason = "DLSS evaluation failed";
        return false;
    }

    m_dlssInactiveReason = "";
    return true;
}

void Renderer::SetRayReconstructionRequested(bool requested)
{
    requested = requested || m_rayReconstructionEnvironmentRequest;

    // A changed request clears a latched failure (a new attempt); an unchanged one, made every frame, keeps it, so the
    // fallback holds without ever rewriting the request.
    if(requested != m_rayReconstructionRequested)
    {
        m_rrFailure.clear();
    }

    m_rayReconstructionRequested = requested;

    // As a DLSS request: NGX initializes (between frames) before the next ResizeScene applies the request.
    if(requested)
    {
        EnsureDlssBackend(true);
    }
}

bool Renderer::RayReconstructionApplicable(RenderScale scale) const
{
    return m_rayReconstructionRequested && m_rrFailure.empty() &&
        m_dlssBackend.GetStatus().rayReconstruction.availability == DlssRayReconstructionAvailability::Available &&
        (scale == RenderScale::Native || GetDlssPreset(scale).has_value());
}

DlssRayReconstructionQuality Renderer::RayReconstructionQuality(RenderScale scale) noexcept
{
    switch(scale)
    {
    case RenderScale::DlssQuality:
        return DlssRayReconstructionQuality::Quality;
    case RenderScale::DlssBalanced:
        return DlssRayReconstructionQuality::Balanced;
    case RenderScale::DlssPerformance:
        return DlssRayReconstructionQuality::Performance;
    default:
        return DlssRayReconstructionQuality::Dlaa;
    }
}

void Renderer::FailRayReconstruction(const std::string& stage, const std::string& detail)
{
    const std::string failure = stage + ": " + (detail.empty() ? "unavailable" : detail);

    if(m_rrFailure.empty())
    {
        Log::Warning("DLSS Ray Reconstruction: " + failure + "; NRD Hybrid fallback scheduled.");
        m_rrFailure = failure;
    }

    m_rrEvaluatedLastFrame = false;
}

bool Renderer::EnsureRayReconstructionFeature(std::string& failure)
{
    const DlssRayReconstructionQuality quality = RayReconstructionQuality(m_renderScale);

    // An existing feature for these extents (or a memoized failure): no NGX creation, nothing recorded.
    if(!m_dlssBackend.RayReconstructionCreationNeeded(m_sceneWidth, m_sceneHeight, m_outputWidth, m_outputHeight, quality))
    {
        return m_dlssBackend.EnsureRayReconstructionFeature(nullptr, m_sceneWidth, m_sceneHeight, m_outputWidth,
            m_outputHeight, quality);
    }

    // Only the feature in use keeps NGX resources: Super Resolution's is released with its memory freed, and a Ray
    // Reconstruction feature for other extents is released before the new one is created.
    if(!ReleaseDlssFeature(DlssFeatureKind::SuperResolution, true, false) ||
        !ReleaseDlssFeature(DlssFeatureKind::RayReconstruction, true, false))
    {
        failure = "an earlier NGX feature could not be released safely";
        return false;
    }

    const bool created = CreateDlssFeatureOnLifecycleList(DlssFeatureKind::RayReconstruction,
        [&](ID3D12GraphicsCommandList* list)
    {
        return m_dlssBackend.EnsureRayReconstructionFeature(list, m_sceneWidth, m_sceneHeight, m_outputWidth, m_outputHeight,
            quality);
    }, failure);

    if(!created && failure.empty())
    {
        failure = m_dlssBackend.GetRayReconstructionFeatureStatus().detail;
    }

    return created;
}

bool Renderer::RecordRayReconstructionEvaluation(ID3D12GraphicsCommandList* commandList, unsigned int frameIndex)
{
    const UpscalerFrameInputs& inputs = m_upscalerInputs;

    // Stage 1: this frame's prepared inputs and a usable NGX instance.
    if(!inputs.prepared || !m_rrInputsPreparedLastFrame)
    {
        FailRayReconstruction("Input preparation", "inputs not prepared");
        return false;
    }

    // RR.1A: an NGX instance awaiting its restart is not used; this frame presents the resolve without latching a failure,
    // and the restart runs before the next recording.
    if(m_dlssBackend.RecoveryRequired())
    {
        m_rrInactiveReason = "NGX recovery pending after a discarded evaluation";
        return false;
    }

    TransitionTiming::Scope featureScope("RrEnsureFeature", 0.5);
    m_dlssFeatureCreatedThisRecording = false;
    std::string creationFailure;

    if(!EnsureRayReconstructionFeature(creationFailure))
    {
        FailRayReconstruction("Feature creation", creationFailure);
        return false;
    }

    // Stage 2: the states NGX requires; the RR inputs already end there (RrInputPreparationPass::Record).
    constexpr D3D12_RESOURCE_STATES input = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    RrInputPreparationPass& rr = m_rrInputPreparationPass;
    rr.GetColor().Transition(commandList, input);

    // S-17: the noisy colour with this frame's fog composited, when it was (RecordFogBeforeUpscale).
    if(m_rrColorOverride)
    {
        m_rrColorOverride->Transition(commandList, input);
    }

    // Forward transparency F1: the colour before the transparents (RR guide 3.4.11).
    const bool colorBeforeTransparency = m_rrColorBeforeTransparencyThisFrame && m_rrColorOverride == &m_rrFogColor;

    if(colorBeforeTransparency)
    {
        m_rrColorBeforeTransparency.Transition(commandList, input);
    }

    // F2, option (a): the transparency layer drawn this frame (RR guide 3.4.10, the 6-channel form). The noisy colour then has no
    // transparents, so it is its own colour before transparency.
    const bool transparencyLayer = m_rrTransparencyLayerThisFrame && m_rrColorOverride == &m_rrFogColor;

    if(transparencyLayer)
    {
        m_rrTransparencyLayer.Transition(commandList, input);
        m_rrTransparencyLayerOpacity.Transition(commandList, input);
        m_rrTransparencyLayerMotion.Transition(commandList, input);
    }

    rr.GetDiffuseAlbedo().Transition(commandList, input);
    rr.GetSpecularAlbedo().Transition(commandList, input);
    rr.GetNormalRoughness().Transition(commandList, input);
    rr.GetSpecularMotion().Transition(commandList, input);
    inputs.depth->Transition(commandList, input);
    inputs.dlssMotionVectors->Transition(commandList, input);
    inputs.exposure->Transition(commandList, input);
    m_presentationColor.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    // Stage 3: the evaluation. Jitter converts from Engine's convention exactly as Super Resolution's does (the same NGX
    // convention, Programming Guide 3.7).
    const float signX = m_dlssJitterSignForTesting ? (*m_dlssJitterSignForTesting)[0] : DlssJitterSignX;
    const float signY = m_dlssJitterSignForTesting ? (*m_dlssJitterSignForTesting)[1] : DlssJitterSignY;
    DlssRayReconstructionEvaluation evaluation{};
    evaluation.color = m_rrColorOverride ? m_rrColorOverride->GetResource() : rr.GetColor().GetResource();
    evaluation.colorBeforeTransparency = colorBeforeTransparency ? m_rrColorBeforeTransparency.GetResource() :
        (transparencyLayer ? m_rrFogColor.GetResource() : nullptr);

    if(transparencyLayer)
    {
        evaluation.transparencyLayer = m_rrTransparencyLayer.GetResource();
        evaluation.transparencyLayerOpacity = m_rrTransparencyLayerFourChannel ? nullptr : m_rrTransparencyLayerOpacity.GetResource();
        evaluation.transparencyLayerMotionVectors = m_rrTransparencyLayerMotion.GetResource();
    }
    evaluation.output = m_presentationColor.GetResource();
    evaluation.depth = inputs.depth->GetResource();
    evaluation.motionVectors = inputs.dlssMotionVectors->GetResource();
    evaluation.specularMotionVectors = m_rrSurfaceMotionAsSpecularForTesting ? inputs.dlssMotionVectors->GetResource() :
        rr.GetSpecularMotion().GetResource();
    evaluation.diffuseAlbedo = rr.GetDiffuseAlbedo().GetResource();
    evaluation.specularAlbedo = rr.GetSpecularAlbedo().GetResource();
    evaluation.normalRoughness = rr.GetNormalRoughness().GetResource();
    // RR.1C section 7: raw radiance and no exposure input in production; the other modes are the experiment's.
    evaluation.exposure = m_rrExposureModeForTesting == RayReconstructionExposureMode::ExposureTexture ?
        inputs.exposure->GetResource() : nullptr;
    evaluation.preExposure = m_rrExposureModeForTesting == RayReconstructionExposureMode::PreExposed ?
        m_rrPreExposureForTesting : 0.0f;
    evaluation.jitterOffsetX = signX * inputs.jitterX;
    evaluation.jitterOffsetY = signY * inputs.jitterY;
    evaluation.renderWidth = inputs.renderWidth;
    evaluation.renderHeight = inputs.renderHeight;
    // A history discontinuity or a gap in RR frames restarts RR's history; Evaluate adds a fresh feature and a discarded
    // or unconfirmed earlier evaluation.
    evaluation.reset = inputs.reset || !m_rrEvaluatedLastFrame;

    if(std::exchange(m_rrEvaluationFailureForTesting, false))
    {
        m_dlssBackend.failNextRayReconstructionEvaluationForTesting = true;
    }

    m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::RrEvaluate);
    const bool evaluated = m_dlssBackend.EvaluateRayReconstruction(commandList, evaluation);
    RestoreDlssGraphicsState(commandList);
    m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::RrEvaluate);

    if(!evaluated)
    {
        // The caller overwrites the complete output with the resolve, even if NGX partially wrote it.
        FailRayReconstruction("Evaluation", m_dlssBackend.GetRayReconstructionFeatureStatus().detail);
        return false;
    }

    m_rrInactiveReason = "";
    return true;
}

void Renderer::ApplyDlssInputPreparation(bool requested)
{
    if(requested == m_dlssInputPreparation)
    {
        return;
    }

    m_dlssInputPreparation = requested;
    m_upscalerHistoryResetPending = true;
    m_upscalerInputs = {};

    if(!requested)
    {
        // Only the textures; the pipeline stays for the next time. No frame in flight reads them after the
        // recording that stopped preparing, and Texture::Shutdown defers nothing, so wait for the GPU first.
        if(m_dlssInputPreparationPass.GetMotionVectors().GetResource() && m_commandContext.WaitForGPU())
        {
            m_dlssInputPreparationPass.ReleaseTextures();
        }
    }
}

CameraJitterStatus Renderer::NextCameraJitter(bool applies, std::uint32_t phaseCount)
{
    CameraJitterStatus jitter{};

    if(!applies)
    {
        return jitter;
    }

    if(phaseCount != m_cameraJitterPhaseCount)
    {
        m_cameraJitterPhaseCount = phaseCount;
        m_cameraJitterPhase = 0;
    }

    jitter.active = true;
    jitter.phase = m_cameraJitterPhase;
    jitter.phaseCount = phaseCount;

    if(m_cameraJitterForTesting)
    {
        jitter.x = (*m_cameraJitterForTesting)[0];
        jitter.y = (*m_cameraJitterForTesting)[1];
    }
    else
    {
        // Indices 1..8: index 0 would be the pixel's corner in both bases.
        jitter.x = Halton(jitter.phase + 1u, 2u) - 0.5f;
        jitter.y = Halton(jitter.phase + 1u, 3u) - 0.5f;
    }

    m_cameraJitterPhase = (m_cameraJitterPhase + 1u) % phaseCount;
    return jitter;
}

void Renderer::ApplyPathTraceDenoiserStages(const PathTraceDenoiserStages& stages)
{
    const PathTraceDenoiserStages previous = m_pathTraceDenoiserStages;
    m_pathTraceDenoiserStages = stages;

    // Only a change applies, so diagnostics that set the members directly keep their values.
    if(stages.spatialFilter != previous.spatialFilter)
    {
        m_pathTraceSpatialBypass = stages.spatialFilter == PathTraceSpatialFilter::Off;

        if(!m_pathTraceSpatialBypass)
        {
            m_pathTraceSpatialIterations = stages.spatialFilter == PathTraceSpatialFilter::Atrous1 ? 1u :
                stages.spatialFilter == PathTraceSpatialFilter::Atrous2 ? 2u : 0u;
        }
    }

    if(stages.extendedDiffuseHistory != previous.extendedDiffuseHistory)
    {
        m_pathTraceExtendedDiffuse = stages.extendedDiffuseHistory;
        m_pathTraceExtendedFrames = 0;
    }

    // The spatial pass never writes history, so only the temporal choice and a reset discard it.
    if(stages.temporalHistory != previous.temporalHistory || stages.historyResetRequest != previous.historyResetRequest)
    {
        m_pathTraceTemporalHistoryDisabled = !stages.temporalHistory;
        m_pathTraceTemporalPass.InvalidateHistory();
        // NRD.4B: the explicit history reset (historyResetRequest) restarts REBLUR too, and (NRD.RELAX.3) RELAX.
        m_nrdPathTraceHistoryValid = false;
        m_nrdRelaxHistoryValid = false;
        m_nrdHybridHistoryValid = false;
    }
}

void Renderer::UpdateSharcStatus(unsigned int frameSlot)
{
    m_sharcStatus.active = NvidiaSharcSelected() && m_sharcNvidia.HasResources() && m_sharcRenderedLastFrame;
    m_sharcStatus.trainedFrames = m_sharcNvidia.GetResolvedFrames();
    m_sharcStatus.cacheBytes = m_sharcNvidia.HasResources() ? SharcCache::ResourceBytes(m_sharcNvidia.GetSettings()) : 0;
    std::uint32_t words[SharcCache::StatisticWords]{};
    m_sharcStatus.statisticsValid = m_sharcStatus.active && m_sharcSettings.statistics &&
        m_sharcNvidia.ReadStatistics(frameSlot, words);

    if(m_sharcStatus.statisticsValid)
    {
        std::copy(std::begin(words), std::end(words), std::begin(m_sharcStatus.nvidiaStatistics));
        m_sharcStatus.eligibleQueries = words[SharcCache::StatisticQueryReached];
        m_sharcStatus.lookupHits = words[SharcCache::StatisticQueryHit];
        m_sharcStatus.substitutions = words[SharcCache::StatisticQueryHit];
        m_sharcStatus.occupiedEntries = words[SharcCache::StatisticResolvedOccupied];
    }
}

bool Renderer::RecordPathTraceReference(
    ID3D12GraphicsCommandList* commandList,
    unsigned int frameIndex,
    PathTracePrimary primary,
    const Matrix4& view,
    const Matrix4& projection,
    const Matrix4& cameraProjection,
    const Matrix4& inverseViewProjection,
    const Vector3& cameraPosition,
    const FrameLighting& frameLighting,
    D3D12_GPU_VIRTUAL_ADDRESS sceneLightConstantsAddress,
    const PathTraceReferenceSettings& settings)
{
    m_nrdPathTraceDiagnosticRanLastFrame = false;
    m_pathTraceRawDiffuseHitDistanceLastFrame = false;
    m_nrdRelaxPrepareDiagnosticRanLastFrame = false;

    // Stage 1: decide whether the running mean is still valid for this frame's inputs. The camera is identified by its
    // unjittered projection, so jitter alone never restarts accumulation (UPSCALING.2B).
    PathTraceAccumulationKey key{};
    key.primary = primary;
    key.view = view;
    key.projection = cameraProjection;
    key.width = m_sceneWidth;
    key.height = m_sceneHeight;
    key.settings = settings;
    // PSR.2: whether this frame's G-buffer was replaced, which a diagnostic view can change without the setting.
    key.settings.primarySurfaceReplacementInPlace = m_psrInPlaceReplacedLastFrame;
    key.settings.primarySurfaceReplacementChain = m_psrInPlaceReplacedLastFrame ? m_psrChainThisFrame : 1u;
    key.sun = frameLighting.sun;
    key.lights = frameLighting.table;
    key.topLevelAddress = m_rayTracingScene.GetTopLevel().GetGPUAddress();
    key.topLevelRecording = m_rayTracingScene.GetTLASRecordingIdentity();
    key.materialRevision = m_materialPublication.revision;
    key.sceneResourceLifetime = m_sceneResourceLifetime;
    key.environmentTextureIndex = ActiveEnvironment().GetSourceTexture().GetDescriptorIndex();
    key.environmentConditionalCDFIndex = ActiveEnvironment().GetImportanceConditionalCDF().GetDescriptorIndex();
    key.environmentTotalWeight = ActiveEnvironment().GetImportanceTotalWeight();
    // Physical sky S1: a re-bake keeps the sets' descriptor indices, so its generation restarts accumulation.
    key.skyGeneration = m_frameSkyGeneration;

    // SHARC.4B: this frame's material table, TLAS update and environment are recorded by now.
    LatchSceneLighting(key);
    ApplyNvidiaSharcValidity(key);

    const bool keyChanged = !m_pathTraceAccumulationKey || !SamePathTraceAccumulationKey(*m_pathTraceAccumulationKey, key);

    if(m_pathTraceResetPending || keyChanged)
    {
        m_referenceRayCounts.Invalidate();
        m_pathTraceStatus.accumulatedSamples = 0;
        ++m_pathTraceStatus.accumulationResets;
        m_pathTraceResetPending = false;

        // RTXPT D.1A: each run draws its own sequence. The serial advances only once a frame is submitted, so a
        // recording that fails and is retried latches the same seed again.
        if(m_pathTraceRandomSeed)
        {
            m_pathTraceRunSeed = *m_pathTraceRandomSeed;
        }
        else
        {
            m_pathTraceRunSeed = PathTraceSequenceSeed(m_gpuProfilerFrameSerial - m_pathTraceSequenceOrigin);
        }
    }

    m_pathTraceAccumulationKey = key;

    const std::uint32_t accumulated = m_pathTraceStatus.accumulatedSamples;
    const std::uint32_t remaining = settings.maxAccumulatedSamples > accumulated ?
        settings.maxAccumulatedSamples - accumulated : 0u;
    // UPSCALING.3C: DLSS mode never holds a converged image; it traces every frame. NRD.4B: neither does NRD REBLUR,
    // which needs a fresh sample every frame (a held frame would break its history).
    // NRD.RELAX.4: RELAX, like REBLUR, needs fresh samples every frame (its history, not the progressive mean, converges).
    // HYBRID.5: so does the hybrid.
    // RR.1C: so does Ray Reconstruction (its history converges, not the progressive mean).
    const bool traceEveryFrame = m_dlssModeThisFrame || m_rrModeThisFrame ||
        m_pathTraceDenoiserMode == PathTraceDenoiserMode::NrdReblur ||
        m_pathTraceDenoiserMode == PathTraceDenoiserMode::NrdRelax ||
        m_pathTraceDenoiserMode == PathTraceDenoiserMode::NrdHybrid;
    const std::uint32_t frameSamples = traceEveryFrame ? settings.samplesPerFrame :
        (std::min)(settings.samplesPerFrame, remaining);

    // RTXPT.3 R3.5: a ReSTIR DI frame that traces nothing writes no reservoirs, so the committed ones would no
    // longer belong to the immediately preceding frame. They are dropped.
    if(primary == PathTracePrimary::RasterReSTIRDI && frameSamples == 0)
    {
        m_rtxdiResources.InvalidateHistory();
    }

    m_pathTraceExtractedLastFrame = false;
    m_pathTraceTemporalRanLastFrame = false;
    m_nrdPathTracePresentedLastFrame = false;
    m_nrdRelaxPresentedLastFrame = false;
    m_nrdHybridPresentedLastFrame = false;
    m_pathTraceSpatialRanLastFrame = false;
    m_pathTraceSpatialRequested = false;
    m_pathTraceScalarViewLastFrame = false;
    m_pathTraceSpatialIterationsLastFrame = 0;

    if(primary != PathTracePrimary::Camera || frameSamples == 0 || !m_debugUI.ReferenceRayCountsEnabled())
        m_referenceRayCounts.Invalidate();
    m_debugUI.SetReferenceRayCounts(m_referenceRayCounts.Get());

    // Stage 2: one progressive iteration. A converged image is held without tracing.
    if(frameSamples > 0)
    {
#if PATH_TRACE_SHARC_SPATIAL_DIAGNOSTIC != 0
        // Held converged frames keep the last diagnostic in sceneColor; a new dispatch must prove it wrote one.
        m_sharcDiagnosticPresentedThisFrame = false;
#endif
        constexpr D3D12_RESOURCE_STATES shaderReadState =
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

        ActiveEnvironment().GetSourceTexture().Transition(commandList, shaderReadState);
        m_materialTables.GetMissingEnergyTexture().Transition(commandList, shaderReadState);
        m_materialTables.GetAverageTexture().Transition(commandList, shaderReadState);

        PathTraceReferenceConstants constants{};
        constants.inverseViewProjection = inverseViewProjection;
        constants.resolution[0] = m_sceneWidth;
        constants.resolution[1] = m_sceneHeight;
        constants.accumulatedSamples = accumulated;
        constants.samplesPerFrame = frameSamples;
        constants.maxPathDepth = settings.maxPathDepth;
        constants.russianRouletteDepth = settings.russianRouletteDepth;
        // Forward transparency F0: hits read their material's emission (nits, at the frame's render scale) only while the
        // published table has an emissive one.
        constants.sceneEmissionScale = m_materialPublication.emissive ? m_emissionRenderScale : 0.0f;
        // The reference mode is unclamped ground truth; every other primary keeps the real-time indirect clamp (the default).
        if(primary == PathTracePrimary::Camera && !settings.referenceIndirectLuminanceClamp)
        {
            constants.indirectLuminanceClamp = 0.0f;
        }
        if(primary == PathTracePrimary::Camera && m_debugUI.ReferenceRayCountsEnabled())
        {
            ReferenceRayCountResult metadata{};
            metadata.frame = m_gpuProfilerFrameSerial;
            metadata.width = m_sceneWidth;
            metadata.height = m_sceneHeight;
            metadata.spp = frameSamples;
            metadata.depth = settings.maxPathDepth;
            constants.referenceRayCountIndex = m_referenceRayCounts.Begin(m_graphicsDevice.GetDevice(),
                m_resourceDescriptorHeap, commandList, frameIndex, m_activeRecordingGeneration, metadata);
            m_debugUI.SetReferenceRayCounts(m_referenceRayCounts.Get());
        }

        constants.instanceDataIndex = m_rayTracingScene.GetInstanceDataDescriptorIndex();
        constants.materialBufferIndex = CurrentMaterialBuffer().GetDescriptorIndex();

        // Emissive mesh lights (MeshLights.h): their CDFs are built from this frame's instance data and materials before any
        // path-tracing pass samples them. Without them (not a Path Tracing frame, none prepared, or the build cannot be
        // recorded) the constant is 0, so emissive hits keep their whole emission and light sampling skips the records.
        constants.pathTraceMeshLights = 0;

        const ComputePipeline* meshLightCdfPipeline = &m_restirPtPass.GetMeshLightCdfPipeline();

        // Test only (ENGINE_MESH_LIGHTS=reference): Reference has no ReSTIR PT pass, so the CDF pipeline is created here once.
        if(m_meshLightsInReference && m_frameMeshLights.count != 0 && !meshLightCdfPipeline->GetRootSignature())
        {
            if(!m_referenceMeshLightCdfPipeline.GetRootSignature())
            {
                ComputePipelineDescription description{};
                description.computeShader = m_shaderLibrary.Load({"ReSTIRPT/RestirPtMeshLightCdf.hlsl", "main",
                    ShaderStage::Compute});
                RootParameterDescription parameter{};
                parameter.type = RootParameterType::ConstantBuffer;
                parameter.shaderRegister = 0;
                parameter.visibility = D3D12_SHADER_VISIBILITY_ALL;
                description.rootParameters.push_back(parameter);

                if(!description.computeShader ||
                    !m_referenceMeshLightCdfPipeline.Initialize(m_graphicsDevice.GetDevice(), description))
                {
                    m_referenceMeshLightCdfPipeline.Shutdown();
                }
            }

            meshLightCdfPipeline = &m_referenceMeshLightCdfPipeline;
        }

        if(m_frameMeshLights.count != 0 && (primary != PathTracePrimary::Camera || m_meshLightsInReference) &&
            m_meshLightBuffer.RecordCdf(commandList, m_uploadBuffer, *meshLightCdfPipeline,
            constants.instanceDataIndex, constants.materialBufferIndex))
        {
            constants.pathTraceMeshLights = m_frameMeshLights.packedConstant;
        }
        else if(m_frameMeshLights.count != 0 && !m_meshLightCdfFailureLogged)
        {
            Log::Warning("Emissive mesh lights: the CDF build could not be recorded; this frame renders without them.");
            m_meshLightCdfFailureLogged = true;
        }

        constants.environmentTextureIndex = key.environmentTextureIndex;
        constants.environmentConditionalCDFIndex = key.environmentConditionalCDFIndex;
        constants.environmentMarginalCDFIndex = ActiveEnvironment().GetImportanceMarginalCDF().GetDescriptorIndex();
        constants.environmentWidth = ActiveEnvironment().GetImportanceWidth();
        constants.environmentHeight = ActiveEnvironment().GetImportanceHeight();
        constants.environmentTotalWeight = key.environmentTotalWeight;
        // S5: stars, the moon's disk, the cloud shadow and (delta misses) the published set's clouds.
        constants.skyFrameInfoIndex = m_skyAtmosphere.GetFrameInfoIndex();
        // Camera rays and delta misses: the physical sky's sky-view map, or (S4) the HDRI background slot's equirect.
        if(m_frameHdriBackground)
        {
            m_frameHdriBackground->Transition(commandList, shaderReadState);
            constants.skyBackgroundIndex = m_frameHdriBackground->GetDescriptorIndex();
            constants.skyBackgroundEquirect = 1u;
        }
        else
        {
            constants.skyBackgroundIndex = m_skyEnvironmentThisFrame && m_skyViewBackgroundForTesting &&
                !m_skyAtmosphere.PublishedHdri() ? m_skyAtmosphere.GetPublishedSkyView().GetDescriptorIndex() : 0xFFFFFFFFu;
        }
        constants.materialTableIndex = m_materialTables.GetMissingEnergyTexture().GetDescriptorIndex();
        constants.materialAverageTableIndex = m_materialTables.GetAverageTexture().GetDescriptorIndex();
        constants.materialTableCosineMapping = static_cast<std::uint32_t>(m_materialTables.GetCosineMapping());

        // DirectionalLight::direction is the direction light travels.
        const DirectionalLight& sun = frameLighting.sun;
        const Vector3 directionToSun = sun.direction.Normalized() * -1.0f;
        const Vector3 sunIrradiance = sun.color * sun.intensity;
        constants.sunDirectionToLight[0] = directionToSun.x;
        constants.sunDirectionToLight[1] = directionToSun.y;
        constants.sunDirectionToLight[2] = directionToSun.z;
        constants.sunCosAngularRadius = sun.angularRadius > 0.0f ? std::cos(sun.angularRadius) : 1.0f;
        constants.sunIrradiance[0] = sunIrradiance.x;
        constants.sunIrradiance[1] = sunIrradiance.y;
        constants.sunIrradiance[2] = sunIrradiance.z;
        constants.randomSeed = m_pathTraceRunSeed;

        constants.inverseCameraRelativeViewProjection = CameraRelativeInverseViewProjection(view, projection);
        constants.cameraPosition[0] = cameraPosition.x;
        constants.cameraPosition[1] = cameraPosition.y;
        constants.cameraPosition[2] = cameraPosition.z;
        constants.gBufferDepthIndex = m_gBuffer.GetDepth().GetSRVIndex();
        constants.gBufferMaterialIndex = m_gBuffer.GetMaterial().GetSRVIndex();
        constants.gBufferSurfaceIndex = m_gBuffer.GetSurface().GetSRVIndex();
        constants.gBufferGeometricNormalIndex = m_gBuffer.GetGeometricNormal().GetSRVIndex();

        // EndGeometryPass already left the G-buffer readable; restating it keeps the raster primary's
        // reads independent of that ordering. The motion target's alpha is the material AO the opt-in
        // path-traced AO controls read (OpenPBR report §9.2).
        if(primary == PathTracePrimary::RasterReSTIRDI)
        {
            m_gBuffer.GetDepth().Transition(commandList, shaderReadState);
            m_gBuffer.GetMaterial().Transition(commandList, shaderReadState);
            m_gBuffer.GetSurface().Transition(commandList, shaderReadState);
            m_gBuffer.GetGeometricNormal().Transition(commandList, shaderReadState);
            m_gBuffer.GetMotion().Transition(commandList, shaderReadState);
            constants.gBufferMotionIndex = m_gBuffer.GetMotion().GetSRVIndex();
            constants.gBufferLayerMapUVIndex = LayerMapUVIndex();
            constants.vertexColorPrimaryIndex = m_vertexColorPrimaryThisFrame;
        }

        // Path Tracing (the hybrid): a ReSTIR PT frame records the RTXDI direct pass (direct radiance only) before its
        // kernels, which add it as x1's direct light. The direct radiance is sized for the configured samples per frame
        // (every frame of a configuration records at most that many); nothing is recorded without it. The old ReSTIR DI
        // estimator (its indirect pass and reuse) was retired on 2026-12-02.
        const bool restirPtFrame = m_restirPtFrameThisFrame && primary == PathTracePrimary::RasterReSTIRDI;
        const bool hybridDirect = restirPtFrame;

        if(hybridDirect)
        {
            constants.splitDirectRadianceIndex = m_pathTraceReferencePass.EnsureSplitDirectRadiance(
                m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, settings.samplesPerFrame,
                m_commandContext.GetLastSubmissionFenceValue(), m_commandContext.GetCompletedFenceValue());

            if(constants.splitDirectRadianceIndex == UINT_MAX)
            {
                return false;
            }

            // ReSTIR GI for the hybrid (step 1): the GI samples the ReSTIR PT kernels write. K1 hands x2 to K2 in the same buffer
            // (R-41), so it exists with GI off too.
            constants.hybridGiSampleIndex = m_pathTraceReferencePass.EnsureHybridGiSamples(m_graphicsDevice.GetDevice(),
                m_resourceDescriptorHeap, m_commandContext.GetLastSubmissionFenceValue(),
                m_commandContext.GetCompletedFenceValue());

            if(constants.hybridGiSampleIndex == UINT_MAX)
            {
                return false;
            }
        }

        // RTXPT D.1B.2: diagnostics-requested signal extraction records the extraction exports, which accumulate
        // exactly as the production ones. Anything it cannot create leaves the frame on the production exports.
        bool extract = false;
        // NRD.RELAX.2B: whether this frame records the raw-distance extraction pipelines.
        bool rawExtraction = false;

        if(m_pathTraceSignalExtraction && primary == PathTracePrimary::RasterReSTIRDI)
        {
            std::string extractionFailure;

            // The hybrid's direct pass records its extraction pipeline; its ReSTIR PT kernels write the rest of the outputs.
            extract = m_pathTraceReferencePass.EnsureSignalExtraction(m_graphicsDevice, m_shaderLibrary,
                m_resourceDescriptorHeap, primary, extractionFailure);

            if(extract && hybridDirect)
            {
                constants.splitDirectDiffuseIndex = m_pathTraceReferencePass.EnsureSplitDirectDiffuse(
                    m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, settings.samplesPerFrame,
                    m_commandContext.GetLastSubmissionFenceValue(), m_commandContext.GetCompletedFenceValue());
                extract = constants.splitDirectDiffuseIndex != UINT_MAX;
                extractionFailure = extract ? "" : "The split direct diffuse radiance could not be allocated.";
            }

            if(extract)
            {
                constants.diffuseOutputIndex = m_pathTraceReferencePass.GetDiffuseTexture().GetUAVIndex();
                constants.specularOutputIndex = m_pathTraceReferencePass.GetSpecularTexture().GetUAVIndex();

                // NRD.RELAX.2: the raw diffuse hit distance, beside the unchanged extraction outputs. NRD.RELAX.2B: it
                // comes from the raw-distance extraction pipelines (their own libraries), created here on first use.
                // Without them or the texture the frame records the legacy extraction and the RELAX preparation does
                // not run.
                if(m_nrdHybridDispatchDiagnostic || m_nrdRelaxPrepareDiagnostic || m_nrdRelaxDispatchDiagnostic ||
                    m_pathTraceDenoiserMode == PathTraceDenoiserMode::NrdRelax ||
                    m_pathTraceDenoiserMode == PathTraceDenoiserMode::NrdHybrid)
                {
                    std::string rawFailure;
                    Texture* rawDiffuseHitDistance = nullptr;

                    if(restirPtFrame || m_pathTraceReferencePass.EnsureSignalExtraction(m_graphicsDevice, m_shaderLibrary,
                        m_resourceDescriptorHeap, primary, rawFailure, true))
                    {
                        rawDiffuseHitDistance = m_pathTraceReferencePass.EnsureRawDiffuseHitDistanceTexture(
                            m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap);
                    }
                    else if(rawFailure != m_rawDiffuseHitDistanceFailure)
                    {
                        // NRD.RELAX.4: a sticky failure is reported once per distinct reason, not every frame.
                        Log::Error("Raw diffuse hit distance extraction is unavailable: " + rawFailure);
                        m_rawDiffuseHitDistanceFailure = rawFailure;
                    }

                    if(rawDiffuseHitDistance)
                    {
                        m_rawDiffuseHitDistanceFailure.clear();
                        rawDiffuseHitDistance->Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        constants.rawDiffuseHitDistanceIndex = rawDiffuseHitDistance->GetUAVIndex();
                        rawExtraction = true;
                    }
                }
            }
            else
            {
                Log::Error("Path tracing signal extraction is unavailable: " + extractionFailure);
            }
        }

        m_pathTraceExtractedLastFrame = extract;

        const D3D12_GPU_VIRTUAL_ADDRESS constantsAddress = m_uploadBuffer.Allocate(
            &constants, sizeof(PathTraceReferenceConstants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

        if(constantsAddress == 0)
        {
            Log::Error("Failed to allocate path tracing constants.");
            return false;
        }

        // M5.6 O0: ReSTIR PT's ReGIR window is centred on the same camera as ReSTIR DI's.
        std::memcpy(m_frameCameraPosition, constants.cameraPosition, sizeof(m_frameCameraPosition));

        // RTXPT.3: the ReSTIR DI variant's RTXDI constants and reservoir buffer.
        D3D12_GPU_VIRTUAL_ADDRESS rtxdiConstantsAddress = 0;
        const bool usesRtxdi = hybridDirect;

        // Hybrid: the ReSTIR PT mode's activation creates no RTXDI resources (creation only, safe while recording).
        if(hybridDirect)
        {
            EnsureRtxdiResources();
        }

        if(usesRtxdi && !PrepareRtxdiFrame(commandList, frameLighting, constants, view, rtxdiConstantsAddress))
        {
            return false;
        }

        // The motion vectors are read by the ReSTIR DI variant's reprojection.
        if(usesRtxdi)
        {
            m_gBuffer.GetMotion().Transition(commandList, shaderReadState);
        }

        // NVIDIA SHARC: the cache this frame's ReSTIR PT kernels query (0 without it).
        D3D12_GPU_VIRTUAL_ADDRESS renderCacheAddress = 0;

        // NVIDIA SHARC: [clear] -> update (sparse training) -> resolve -> the image querying the cache, all in this list and
        // ordered by UAV barriers, so the image reads this frame's resolve. PSR.2 frames use the PSR libraries, whose
        // replaced pixels train from their physical mirror and query two vertices past their replaced surface.
        const bool nvidiaPrimary = primary == PathTracePrimary::RasterReSTIRDI;
        std::optional<SharcCache::Constants> nvidiaSharcFrame;

        if(NvidiaSharcSelected() && m_sharcNvidia.HasResources() && nvidiaPrimary && m_sceneLightingEpoch.GetStatus().valid)
        {
            SharcCache::Constants sharcConstants = MakeNvidiaSharcConstants(cameraPosition, settings);

            // ReSTIR PT's estimator is unclamped, so the training deposits of its radiance cache are too.
            if(restirPtFrame)
            {
                sharcConstants.flags |= SharcCache::FlagUnclampedDeposits;

                // Except the rare extreme deposit (2026-12-02, Josh's decision): one very bright training sample (a vertex
                // a few centimetres from a point light) raised a cache cell for several frames, so every path ending in that
                // cell brightened together (square blotches in grazing glossy reflections at depth 3). Each deposit's
                // luminance is capped at SharcReSTIRPTDepositLimit (in render units at reference EV100 10, scaled below to
                // the scene's: before 2026-12-08 it was not, so at EV100 3 it cut ordinary light; ordinary deposits in the
                // test scenes are 0.001-0.01). 0.3 was the mildest cap that kept the bedroom headboard clean (Josh's visual
                // check); Josh chose 0.1 on 2026-12-03 for extra safety against SHARC flicker (0.1 costs the bedroom about
                // 1.95% of its light, 0.64% below 0.3 in the converged ACCUM). ENGINE_SHARC_DEPOSIT_LIMIT=<luminance>
                // overrides it (same units), 0 turns it off.
                static const float depositLimit = []
                {
                    const char* value = std::getenv("ENGINE_SHARC_DEPOSIT_LIMIT");
                    return value && *value ? static_cast<float>(std::atof(value)) : SharcReSTIRPTDepositLimit;
                }();

                // Rendering Settings > Path Tracing "SHARC training clamp" (on by default): off leaves the deposits
                // unclamped, to see the cap's effect live.
                if(sharcConstants.depositLuminanceLimit <= 0.0f && m_debugUI.GetSharcTrainingClamp())
                {
                    sharcConstants.depositLuminanceLimit = depositLimit * m_emissionRenderScale /
                        static_cast<float>(Photometry::RenderScale(SharcReSTIRPTDepositReferenceEV100));
                }
            }

            std::string failure;
            // ReSTIR PT queries the cache from its own kernels: it needs the update library only.
            const bool pipelines = m_pathTraceReferencePass.EnsureRadianceCacheLearning(m_graphicsDevice, m_shaderLibrary,
                failure, PathTraceRadianceCacheLibrary::Training);
            ApplySharcLightingDiscontinuities(frameLighting);

            // ECS phase 9 (9b-2): this frame's ray-traced geometry changes invalidate the cache inside their regions.
            if(m_restirPtGeometryFrame == m_gpuProfilerFrameSerial && !m_restirPtGeometryRegions.empty())
            {
                m_sharcNvidia.RequestInvalidation(m_restirPtGeometryRegions);
            }

            m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::RadianceCacheGeneration);
            const bool usable = pipelines && m_sharcNvidia.RecordFrameBegin(commandList, m_uploadBuffer, sharcConstants);
            m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::RadianceCacheGeneration);
            const D3D12_GPU_VIRTUAL_ADDRESS sharcAddress = usable ? m_uploadBuffer.Allocate(&sharcConstants,
                sizeof(sharcConstants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT) : 0;

            if(!pipelines && !m_radianceCacheLearningFailureLogged)
            {
                Log::Error("NVIDIA SHARC pipelines are unavailable; rendering continues without the cache: " + failure);
                m_radianceCacheLearningFailureLogged = true;
            }

            if(sharcAddress != 0)
            {
                if(!m_sharcSettings.freezeTraining)
                {
                    m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex,
                        GpuTimestampProfiler::Region::RadianceCacheTraining);
                    m_pathTraceReferencePass.ExecuteRadianceCacheTraining(m_commandContext.GetRayTracingCommandList(),
                        m_resourceDescriptorHeap, m_rayTracingScene, constantsAddress, sceneLightConstantsAddress,
                        sharcAddress, sharcConstants.trainingTilesX * sharcConstants.trainingTilesY);
                    m_gpuTimestampProfiler.EndRegion(commandList, frameIndex,
                        GpuTimestampProfiler::Region::RadianceCacheTraining);
                    m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex,
                        GpuTimestampProfiler::Region::RadianceCacheResolve);
                    m_sharcNvidia.RecordResolve(commandList, m_uploadBuffer, sharcConstants, frameIndex);
                    m_gpuTimestampProfiler.EndRegion(commandList, frameIndex,
                        GpuTimestampProfiler::Region::RadianceCacheResolve);
                }
                else
                {
                    m_sharcNvidia.RecordUAVBarrier(commandList);
                }

                renderCacheAddress = sharcAddress;
                nvidiaSharcFrame = sharcConstants;
            }
        }

        bool referenceDispatched = false;
        m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::PathTraceReference);
        m_restirPtSharcConstants = restirPtFrame ? nvidiaSharcFrame : std::nullopt;
        // F3: the forward pass's rays read this frame's cache (resolved above).
        m_forwardSharcConstants = nvidiaSharcFrame;
        m_forwardSharcFrameSerial = m_gpuProfilerFrameSerial;

        if(restirPtFrame)
        {
            // Hybrid: the RTXDI direct pass (non-PSR: ReSTIR PT frames replace primaries only in RR's guides), then the
            // kernels, which read its direct radiance. Without it the frame records nothing (the kernels would read stale
            // direct light).
            // Side fix 3: a denoiser change inside Path Tracing (no activation) can reach a non-extraction frame before the
            // direct pass's own pipeline exists: create it here (its libraries are prepared with the mode; creation only).
            if(hybridDirect && !extract && !m_pathTraceReferencePass.IsReSTIRDISplitReady())
            {
                std::string directFailure;

                if(!m_pathTraceReferencePass.EnsurePrimaryPipeline(m_graphicsDevice, m_shaderLibrary,
                    PathTracePrimary::RasterReSTIRDI, directFailure))
                {
                    static bool loggedDirectFailure = false;

                    if(!loggedDirectFailure)
                    {
                        loggedDirectFailure = true;
                        Log::Warning("ReSTIR PT hybrid: the RTXDI direct pass is unavailable: " + directFailure);
                    }
                }
            }

            if(hybridDirect)
            {
                m_pathTraceReferencePass.ExecuteReSTIRDISplit(m_commandContext.GetRayTracingCommandList(),
                    m_gpuTimestampProfiler, frameIndex, m_resourceDescriptorHeap, m_rayTracingScene, constantsAddress,
                    sceneLightConstantsAddress, m_sceneWidth, m_sceneHeight, rtxdiConstantsAddress, extract);

                if(!m_pathTraceReferencePass.WroteSplitDirectRadiance())
                {
                    static bool logged = false;

                    if(!logged)
                    {
                        logged = true;
                        Log::Warning("ReSTIR PT hybrid: the RTXDI direct pass could not record; the frame is skipped.");
                    }

                    return false;
                }
            }

            RecordReSTIRPTFrame(commandList, frameIndex, constantsAddress, sceneLightConstantsAddress, frameLighting,
                settings, frameSamples, view, projection, extract, rawExtraction);

            // ReSTIR GI for the hybrid (step 1): shade the GI samples the kernels wrote (they left them out of their sums).
            if(hybridDirect && PathTraceReferencePass::HybridGiRequested() &&
                !m_pathTraceReferencePass.ExecuteHybridGiShade(m_commandContext.GetRayTracingCommandList(),
                    m_resourceDescriptorHeap, m_rayTracingScene, constantsAddress, sceneLightConstantsAddress, m_sceneWidth,
                    m_sceneHeight, rtxdiConstantsAddress, extract, m_hybridGiReuseThisFrame, m_gpuTimestampProfiler,
                    frameIndex))
            {
                static bool logged = false;

                if(!logged)
                {
                    logged = true;
                    Log::Warning("Hybrid GI: the GI shading pass could not record; the diffuse first bounce is missing.");
                }
            }

            // Hybrid firefly clamp (extraction frames; off by default, Josh, 2026-12-03: it removed about 3.6% NeonCity / 3.9%
            // bedroom light under RR; ENGINE_RESTIR_PT_HYBRID_FIREFLY=1 turns it on): bounce light above 5.29 x its 8 x 8
            // group's average is trimmed, after the kernel and the GI shading pass.
            if(hybridDirect && extract && PathTraceReferencePass::HybridFireflyRequested() &&
                !m_pathTraceReferencePass.ExecuteHybridFireflyClamp(m_commandContext.GetRayTracingCommandList(),
                    m_resourceDescriptorHeap, m_rayTracingScene, constantsAddress, sceneLightConstantsAddress, m_sceneWidth,
                    m_sceneHeight, rtxdiConstantsAddress))
            {
                static bool logged = false;

                if(!logged)
                {
                    logged = true;
                    Log::Warning("Hybrid firefly clamp: the pass could not record; this frame's bounce light is unclamped.");
                }
            }
        }
        else
        {
            MarkDredStage(commandList, L"Path tracing: path tracer dispatch");
            referenceDispatched = m_pathTraceReferencePass.Execute(primary, m_commandContext.GetRayTracingCommandList(),
                m_resourceDescriptorHeap, m_rayTracingScene, constantsAddress, sceneLightConstantsAddress, m_sceneWidth,
                m_sceneHeight);
        }

        if(primary == PathTracePrimary::Camera && m_debugUI.ReferenceRayCountsEnabled())
        {
            if(referenceDispatched)
                m_referenceRayCounts.Copy(commandList, frameIndex, m_activeRecordingGeneration);
            else
                m_referenceRayCounts.Cancel(commandList, frameIndex, m_activeRecordingGeneration);
        }

        // NRD RELAX R.9B diagnostics: the confidence probes, on raster ReSTIR DI frames under the RELAX denoiser.
        if(m_nrdConfidenceProbesEnabled && usesRtxdi && rtxdiConstantsAddress != 0 &&
            m_pathTraceDenoiserMode == PathTraceDenoiserMode::NrdRelax)
        {
            RecordNrdConfidenceProbes(commandList, constants, frameLighting, settings, primary,
                sceneLightConstantsAddress, rtxdiConstantsAddress);
        }

        // NRD.RELAX.2B: only a dispatch that actually wrote the raw distance lets this frame read it.
#if PATH_TRACE_SHARC_SPATIAL_DIAGNOSTIC != 0
        if(m_pathTraceReferencePass.WroteSharcDiagnostic())
        {
            // Preserve display-only RGB before Engine/NRD resolves overwrite the separate path-trace output.
            // No subsequent path-traced stage writes sceneColor; the final copy is skipped below.
            m_pathTraceReferencePass.CopyToSceneColor(commandList, m_sceneColor);
            m_sharcDiagnosticPresentedThisFrame = true;
        }
#endif
        m_pathTraceRawDiffuseHitDistanceLastFrame = m_pathTraceReferencePass.WroteRawDiffuseHitDistance();

        // NRD.4B: REBLUR denoises this frame's extraction in place of the Engine stages. Everything that can fail is
        // done here, before anything is recorded; a frame it cannot denoise falls back to the Engine stages below.
        const bool nrdFrame = m_pathTraceDenoiserMode == PathTraceDenoiserMode::NrdReblur &&
            m_pathTraceExtractedLastFrame && BeginPathTraceNrdFrame(primary, view, cameraProjection, frameLighting, settings);

        // NRD.RELAX.4: the same for RELAX, which also needs this frame's raw diffuse hit distance. Without it, or when
        // anything fallible fails, the Engine stages present this frame.
        bool relaxFrame = false;

        if(m_pathTraceDenoiserMode == PathTraceDenoiserMode::NrdRelax && m_pathTraceExtractedLastFrame)
        {
            if(!m_pathTraceRawDiffuseHitDistanceLastFrame)
            {
                ReportNrdRelaxUnavailable("the raw diffuse hit distance was not produced");
            }
            else
            {
                relaxFrame = BeginNrdRelaxFrame(primary, view, cameraProjection, frameLighting, settings);
            }
        }

        // HYBRID.5: the same for the hybrid (RELAX diffuse and REBLUR specular from one instance).
        bool hybridFrame = false;

        // RR.1C: never on a Ray Reconstruction frame, which reconstructs the extraction itself (NRD and RR never run on
        // the same frame; the gap restarts the hybrid's history when NRD returns).
        if(m_pathTraceDenoiserMode == PathTraceDenoiserMode::NrdHybrid && m_pathTraceExtractedLastFrame &&
            !m_rrModeThisFrame)
        {
            if(!m_pathTraceRawDiffuseHitDistanceLastFrame)
            {
                ReportNrdHybridUnavailable("the raw diffuse hit distance was not produced");
            }
            else
            {
                hybridFrame = BeginNrdHybridFrame(primary, view, cameraProjection, frameLighting, settings);
            }
        }

        // RTXPT D.2B: temporal reconstruction consumes this frame's extraction outputs, so it runs only on frames
        // that extracted, before the presentation copy below. It is timed inside the path-tracing region, which
        // therefore includes it in temporal frames (diagnostics only; without it the region is unchanged).
        if(m_pathTraceTemporal && m_pathTraceExtractedLastFrame && !nrdFrame && !relaxFrame && !hybridFrame &&
            !m_rrModeThisFrame)
        {
            // RTXPT D.3B: decided first, because the spatial pass replaces the temporal pass's own presentation. A
            // D.3B.0 diagnostic view also runs it, for display only.
            m_pathTraceVisualization = m_requestedPathTraceVisualization;
            const bool diagnosticView = m_pathTraceVisualization.view != PathTraceDenoiserView::Normal;
            m_pathTraceSpatialRequested = ((m_pathTraceSpatial && !m_pathTraceSpatialBypass) || diagnosticView) &&
                m_pathTraceSpatialPass.Initialize(m_graphicsDevice, m_shaderLibrary);
            m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::PathTraceTemporal);
            m_pathTraceTemporalRanLastFrame = RecordPathTraceTemporal(commandList, primary, view, projection,
                cameraPosition, frameLighting, settings);
            m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::PathTraceTemporal);
        }

        m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::PathTraceReference);

        if(nvidiaSharcFrame)
        {
            m_sharcNvidia.RecordStatisticsReadback(commandList, *nvidiaSharcFrame, frameIndex);
        }

        m_sharcRenderedLastFrame = renderCacheAddress != 0;

        if(m_pathTraceSpatialRequested && m_pathTraceTemporalRanLastFrame)
        {
            m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::PathTraceSpatial);
            RecordPathTraceSpatial(commandList, view, projection, m_pathTraceVisualization);
            m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::PathTraceSpatial);
            m_pathTraceSpatialRanLastFrame = true;
            m_pathTraceScalarViewLastFrame = IsScalarPathTraceDenoiserView(m_pathTraceVisualization.view);
        }

        // NRD.4B: REBLUR's denoised radiance replaces the presentation's surface pixels; the background keeps the path
        // tracer's own value.
        if(nrdFrame)
        {
            RecordPathTraceNrd(commandList, frameIndex, view, inverseViewProjection, cameraPosition);
            m_nrdPathTracePresentedLastFrame = true;
        }

        // NRD.RELAX.4: RELAX's denoised radiance replaces the presentation's surface pixels, as REBLUR's does. A dispatch
        // that is not recorded leaves the path tracer's own frame mean presented (never an earlier RELAX output) and
        // commits no history.
        if(relaxFrame)
        {
            m_nrdRelaxPresentedLastFrame = RecordNrdRelax(commandList, frameIndex, view, inverseViewProjection,
                cameraPosition, &m_pathTraceReferencePass.GetOutputTexture());
        }

        // HYBRID.5: the hybrid's denoised radiance replaces the presentation's surface pixels, as RELAX's does. Only a
        // complete pair is resolved; otherwise the path tracer's own frame mean stays presented and no history commits.
        if(hybridFrame)
        {
            MarkDredStage(commandList, L"Path tracing: NRD hybrid");
            m_nrdHybridPresentedLastFrame = RecordNrdHybrid(commandList, frameIndex, view, inverseViewProjection,
                cameraPosition, &m_pathTraceReferencePass.GetOutputTexture());
        }

        // NRD.3 diagnostics: reads this frame's raw extraction and G-buffer and writes only its own textures.
        if(m_nrdPathTraceDiagnostic && m_pathTraceExtractedLastFrame)
        {
            m_nrdPathTraceDiagnosticRanLastFrame = RecordNrdPathTraceDiagnostic(commandList, frameIndex, view,
                inverseViewProjection, cameraPosition);
        }

        // NRD.RELAX.2 diagnostics: the same reads, its own textures; nothing is dispatched to RELAX.
        if(m_nrdRelaxPrepareDiagnostic && m_pathTraceExtractedLastFrame && m_pathTraceRawDiffuseHitDistanceLastFrame)
        {
            m_nrdRelaxPrepareDiagnosticRanLastFrame = RecordNrdRelaxPrepareDiagnostic(commandList, view,
                inverseViewProjection, cameraPosition);
        }

        // NRD.RELAX.3 diagnostics: RELAX on this frame's RELAX inputs, into its own textures only. A frame without a
        // fresh raw diffuse hit distance records nothing, which is a gap for RELAX's history.
        // NRD.RELAX.4: never as well as the selected RELAX, which already resolves into the diagnostic texture.
        if(m_nrdRelaxDispatchDiagnostic && m_pathTraceExtractedLastFrame && m_pathTraceRawDiffuseHitDistanceLastFrame &&
            m_pathTraceDenoiserMode != PathTraceDenoiserMode::NrdRelax)
        {
            RecordNrdRelaxDispatchDiagnostic(commandList, frameIndex, primary, view, cameraProjection,
                inverseViewProjection, cameraPosition, frameLighting, settings);
        }

        // HYBRID.5: never as well as the selected hybrid, which owns the same instance (one NewFrame per frame).
        if(m_nrdHybridDispatchDiagnostic && !m_nrdHybridSkipFrame && m_pathTraceExtractedLastFrame &&
            m_pathTraceRawDiffuseHitDistanceLastFrame && m_pathTraceDenoiserMode != PathTraceDenoiserMode::NrdHybrid)
        {
            RecordNrdHybridDiagnostic(commandList, frameIndex, primary, view, cameraProjection,
                inverseViewProjection, cameraPosition, frameLighting, settings);
        }

        if(usesRtxdi)
        {
            // Orders this frame's reservoir writes before any later access to the buffer.
            D3D12_RESOURCE_BARRIER reservoirBarrier{};
            reservoirBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            reservoirBarrier.UAV.pResource = m_rtxdiResources.GetReservoirBuffer().GetResource();
            commandList->ResourceBarrier(1, &reservoirBarrier);
        }
    }

    // A path-tracing frame without temporal processing (disabled, no extraction, a held converged image or a
    // failure above) breaks the chain of reprojected frames: the next temporal frame starts again.
    if(!m_pathTraceTemporalRanLastFrame)
    {
        m_pathTraceTemporalPass.InvalidateHistory();
    }

    m_pathTracePendingSamples = frameSamples;

    // Stage 3: present the running mean through the unchanged tone-map and overlay path.
#if PATH_TRACE_SHARC_SPATIAL_DIAGNOSTIC != 0
    if(!m_sharcDiagnosticPresentedThisFrame)
#endif
    {
        m_pathTraceReferencePass.CopyToSceneColor(commandList, m_sceneColor);
    }

    return true;
}

Renderer::PathTraceTemporalKey Renderer::MakePathTraceTemporalKey(
    PathTracePrimary primary,
    const FrameLighting& frameLighting,
    const PathTraceReferenceSettings& settings)
{
    PathTraceTemporalKey key;
    key.primary = primary;
    key.samplesPerFrame = settings.samplesPerFrame;
    key.maxPathDepth = settings.maxPathDepth;
    key.russianRouletteDepth = settings.russianRouletteDepth;
    key.sun = frameLighting.sun;
    key.lights = frameLighting.table;
    return key;
}

bool Renderer::SamePathTraceTemporalKey(const PathTraceTemporalKey& previous, const PathTraceTemporalKey& key)
{
    bool sameLights = previous.lights.lightCount == key.lights.lightCount;

    for(std::uint32_t index = 0; sameLights && index < key.lights.lightCount; ++index)
    {
        sameLights = previous.lights.lights[index] == key.lights.lights[index];
    }

    const bool sameSun = std::memcmp(&previous.sun.direction, &key.sun.direction, sizeof(Vector3)) == 0 &&
        std::memcmp(&previous.sun.color, &key.sun.color, sizeof(Vector3)) == 0 &&
        previous.sun.intensity == key.sun.intensity && previous.sun.angularRadius == key.sun.angularRadius;
    return previous.primary == key.primary && previous.samplesPerFrame == key.samplesPerFrame &&
        previous.maxPathDepth == key.maxPathDepth && previous.russianRouletteDepth == key.russianRouletteDepth &&
        sameSun && sameLights;
}

bool Renderer::RecordPathTraceTemporal(
    ID3D12GraphicsCommandList* commandList,
    PathTracePrimary primary,
    const Matrix4& view,
    const Matrix4& projection,
    const Vector3& cameraPosition,
    const FrameLighting& frameLighting,
    const PathTraceReferenceSettings& settings)
{
    if(!m_pathTraceTemporalPass.Initialize(m_graphicsDevice, m_shaderLibrary) ||
        !m_pathTraceTemporalPass.EnsureHistory(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, m_sceneWidth,
            m_sceneHeight))
    {
        return false;
    }

    // History built under other settings or lighting is not this frame's signal.
    const PathTraceTemporalKey key = MakePathTraceTemporalKey(primary, frameLighting, settings);

    if(m_pathTraceTemporalKey && !SamePathTraceTemporalKey(*m_pathTraceTemporalKey, key))
    {
        m_pathTraceTemporalPass.InvalidateHistory();
    }

    m_pathTraceTemporalKey = key;

    // Without the previous frame's surfaces no tap can be validated: this frame starts new history.
    PreviousGBufferView previous;

    // DENOISE.1: without temporal history (diagnostics) every frame starts new history.
    if(!TryGetPreviousGBuffer(previous) || m_pathTraceTemporalHistoryDisabled)
    {
        m_pathTraceTemporalPass.InvalidateHistory();
    }

    constexpr D3D12_RESOURCE_STATES shaderRead =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    Texture& diffuse = m_pathTraceReferencePass.GetDiffuseTexture();
    Texture& specular = m_pathTraceReferencePass.GetSpecularTexture();
    diffuse.Transition(commandList, shaderRead);
    specular.Transition(commandList, shaderRead);
    m_gBuffer.GetDepth().Transition(commandList, shaderRead);
    m_gBuffer.GetSurface().Transition(commandList, shaderRead);
    m_gBuffer.GetGeometricNormal().Transition(commandList, shaderRead);
    m_gBuffer.GetMaterial().Transition(commandList, shaderRead);
    m_gBuffer.GetMotion().Transition(commandList, shaderRead);
    m_pathTraceReferencePass.GetOutputTexture().Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    PathTraceTemporalConstants constants{};
    constants.inverseCameraRelativeViewProjection = CameraRelativeInverseViewProjection(view, projection);
    // Linear depth along each camera's forward axis (row 2 of a left-handed view, as Matrix4::LookAt builds it).
    constants.cameraForward[0] = view.m[2][0];
    constants.cameraForward[1] = view.m[2][1];
    constants.cameraForward[2] = view.m[2][2];
    constants.currentDiffuseIndex = diffuse.GetDescriptorIndex();
    constants.currentSpecularIndex = specular.GetDescriptorIndex();
    constants.depthIndex = m_gBuffer.GetDepth().GetSRVIndex();
    constants.surfaceIndex = m_gBuffer.GetSurface().GetSRVIndex();
    constants.geometricNormalIndex = m_gBuffer.GetGeometricNormal().GetSRVIndex();
    constants.materialIndex = m_gBuffer.GetMaterial().GetSRVIndex();
    constants.motionIndex = m_gBuffer.GetMotion().GetSRVIndex();
    constants.presentationIndex = m_pathTraceReferencePass.GetOutputTexture().GetUAVIndex();
    constants.present = m_pathTraceTemporalPresentation && !m_pathTraceSpatialRequested ? 1u : 0u;

    // With invalid history these are never read; the current frame's own G-buffer stands in.
    const bool havePrevious = m_pathTraceTemporalPass.HasHistory();
    const PreviousGBufferCamera previousCamera = havePrevious ? previous.camera :
        PreviousGBufferCamera{view, projection, constants.inverseCameraRelativeViewProjection, cameraPosition};
    constants.previousInverseCameraRelativeViewProjection = previousCamera.inverseCameraRelativeViewProjection;
    constants.previousCameraForward[0] = previousCamera.view.m[2][0];
    constants.previousCameraForward[1] = previousCamera.view.m[2][1];
    constants.previousCameraForward[2] = previousCamera.view.m[2][2];
    constants.previousCameraOffset[0] = previousCamera.position.x - cameraPosition.x;
    constants.previousCameraOffset[1] = previousCamera.position.y - cameraPosition.y;
    constants.previousCameraOffset[2] = previousCamera.position.z - cameraPosition.z;
    constants.previousDepthIndex = havePrevious ? previous.depthIndex : m_gBuffer.GetDepth().GetSRVIndex();
    constants.previousSurfaceIndex = havePrevious ? previous.surfaceIndex : m_gBuffer.GetSurface().GetSRVIndex();
    constants.previousGeometricNormalIndex = havePrevious ? previous.geometricNormalIndex :
        m_gBuffer.GetGeometricNormal().GetSRVIndex();

    // DENOISE.3B: the extended diffuse history restarts unless this frame continues an unchanged scene and view
    // (accumulation not restarted, temporal history valid, the same valid scene-lighting epoch, the previous frame
    // updated it); it is used only after PathTraceExtendedStableFrames such frames.
    m_pathTraceExtendedUsed = false;
    // UPSCALING.3C: DLSS keeps its own history; the extended accumulator is left out in DLSS mode.
    const bool extended = m_pathTraceExtendedDiffuse && !m_dlssModeThisFrame && !m_rrModeThisFrame &&
        m_pathTraceTemporalPass.EnsureExtended(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap);

    if(extended)
    {
        const SceneLightingEpoch::Status& epoch = m_sceneLightingEpoch.GetStatus();
        const bool restart = m_pathTraceExtendedFrames == 0 || m_pathTraceStatus.accumulatedSamples == 0 ||
            !m_pathTraceTemporalPass.HasHistory() || !epoch.valid || epoch.epoch != m_pathTraceExtendedEpoch;
        m_pathTraceExtendedFrames = restart ? 1u : m_pathTraceExtendedFrames + 1u;
        m_pathTraceExtendedEpoch = epoch.epoch;
        m_pathTraceExtendedUsed = m_pathTraceExtendedFrames > PathTraceExtendedStableFrames;
        constants.extendedRestart = restart ? 1u : 0u;
        constants.extendedMaximum = PathTraceExtendedMaximum;
        constants.extendedPresent = m_pathTraceExtendedUsed ? 1u : 0u;
    }
    else
    {
        m_pathTraceExtendedFrames = 0;
    }

    m_pathTraceTemporalPass.Execute(commandList, m_uploadBuffer, constants, m_sceneWidth, m_sceneHeight, extended);
    return true;
}

NrdPathTracePrepareConstants Renderer::MakeNrdPathTracePrepareConstants(
    ID3D12GraphicsCommandList* commandList,
    const Matrix4& view,
    const Matrix4& inverseViewProjection,
    const Vector3& cameraPosition)
{
    constexpr D3D12_RESOURCE_STATES shaderRead =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    m_gBuffer.GetDepth().Transition(commandList, shaderRead);
    m_gBuffer.GetMaterial().Transition(commandList, shaderRead);
    m_gBuffer.GetSurface().Transition(commandList, shaderRead);
    m_gBuffer.GetGeometricNormal().Transition(commandList, shaderRead);
    m_gBuffer.GetMotion().Transition(commandList, shaderRead);
    Texture& rawDiffuse = m_pathTraceReferencePass.GetDiffuseTexture();
    Texture& rawSpecular = m_pathTraceReferencePass.GetSpecularTexture();
    rawDiffuse.Transition(commandList, shaderRead);
    rawSpecular.Transition(commandList, shaderRead);

    NrdPathTracePrepareConstants constants{};
    constants.inverseViewProjection = inverseViewProjection;
    constants.view = view;
    constants.cameraPosition[0] = cameraPosition.x;
    constants.cameraPosition[1] = cameraPosition.y;
    constants.cameraPosition[2] = cameraPosition.z;
    constants.denoisingRange = PathTraceNrdDenoisingRange;
    constants.radianceScale = m_nrdPathTraceRadianceScale;
    constants.specularHitDistanceMode = m_nrdPathTraceSpecularHitDistanceMode;
    constants.depthIndex = m_gBuffer.GetDepth().GetSRVIndex();
    constants.materialIndex = m_gBuffer.GetMaterial().GetSRVIndex();
    constants.surfaceIndex = m_gBuffer.GetSurface().GetSRVIndex();
    constants.geometricNormalIndex = m_gBuffer.GetGeometricNormal().GetSRVIndex();
    constants.motionIndex = m_gBuffer.GetMotion().GetSRVIndex();
    constants.materialBufferIndex = CurrentMaterialBuffer().GetDescriptorIndex();
    constants.rawDiffuseIndex = rawDiffuse.GetDescriptorIndex();
    constants.rawSpecularIndex = rawSpecular.GetDescriptorIndex();
    constants.layerMapUVIndex = LayerMapUVIndex();
    constants.vertexColorPrimaryIndex = m_vertexColorPrimaryThisFrame;
    return constants;
}

bool Renderer::RecordNrdPathTraceDiagnostic(
    ID3D12GraphicsCommandList* commandList,
    unsigned int frameIndex,
    const Matrix4& view,
    const Matrix4& inverseViewProjection,
    const Vector3& cameraPosition)
{
    if(!m_nrdPathTracePreparePass.Initialize(m_graphicsDevice, m_shaderLibrary) ||
        !m_nrdPathTracePreparePass.EnsureTextures(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, m_sceneWidth,
            m_sceneHeight, true))
    {
        return false;
    }

    const NrdPathTracePrepareConstants constants = MakeNrdPathTracePrepareConstants(commandList, view,
        inverseViewProjection, cameraPosition);
    m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdPathTracePrepare);
    m_nrdPathTracePreparePass.ExecutePrepare(commandList, m_uploadBuffer, constants, m_sceneWidth, m_sceneHeight);
    m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdPathTracePrepare);

    m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdPathTraceResolve);
    m_nrdPathTracePreparePass.ExecuteResolve(commandList, m_uploadBuffer, constants, m_sceneWidth, m_sceneHeight);
    m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdPathTraceResolve);
    return true;
}

bool Renderer::RecordNrdRelaxPrepareDiagnostic(
    ID3D12GraphicsCommandList* commandList,
    const Matrix4& view,
    const Matrix4& inverseViewProjection,
    const Vector3& cameraPosition)
{
    if(!m_nrdRelaxPreparePass.Initialize(m_graphicsDevice, m_shaderLibrary, NrdPathTracePreparePass::Encoding::Relax) ||
        !m_nrdRelaxPreparePass.EnsureTextures(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, m_sceneWidth,
            m_sceneHeight, true))
    {
        return false;
    }

    NrdPathTracePrepareConstants constants = MakeNrdPathTracePrepareConstants(commandList, view, inverseViewProjection,
        cameraPosition);
    Texture& rawDiffuseHitDistance = m_pathTraceReferencePass.GetRawDiffuseHitDistanceTexture();
    rawDiffuseHitDistance.Transition(commandList,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    constants.rawDiffuseHitDistanceIndex = rawDiffuseHitDistance.GetDescriptorIndex();
    m_nrdRelaxPreparePass.ExecutePrepare(commandList, m_uploadBuffer, constants, m_sceneWidth, m_sceneHeight);
    m_nrdRelaxPreparePass.ExecuteResolve(commandList, m_uploadBuffer, constants, m_sceneWidth, m_sceneHeight);
    return true;
}

bool Renderer::EnsureNrdHybridDenoiser()
{
    if(m_nrdHybridDenoiser.IsInitialized())
    {
        return true;
    }

    TransitionTiming::Scope er1Scope("EnsureNrdHybridDenoiser");

    if(m_nrdHybridCreationFailed)
    {
        return false;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::DenoisersUpscaling);

    // Lighting Mode switch hitch: a creation the configuration's preparation started is completed here, waiting for it if it
    // still runs (a resize since then released it, so it is always for this extent).
    if(m_nrdHybridDenoiser.IsCreating())
    {
        return PollNrdHybridCreation(true) == NrdDenoiser::CreationProgress::Initialized;
    }

    NrdDenoiser::Description description = PathTraceHybridDescription();

    if(std::exchange(m_nrdHybridFailCreationForTesting, false) ||
        !m_nrdHybridDenoiser.Initialize(m_graphicsDevice.GetDevice(), m_commandContext.GetCommandQueue(),
            m_resourceDescriptorHeap, m_sceneWidth, m_sceneHeight, description))
    {
        // NrdDenoiser::Initialize leaves nothing behind on failure (NRD.RELAX.1).
        m_nrdHybridCreationFailed = true;
        return false;
    }

    ReportNrdHybridCreated();
    return true;
}

// Completes a creation that NrdDenoiser::BeginInitialize started (without wait: only once it finished). A failure is sticky
// as Initialize's is: the next frame that needs the instance falls back without trying again until the extent changes.
NrdDenoiser::CreationProgress Renderer::PollNrdHybridCreation(bool wait)
{
    if(!m_nrdHybridDenoiser.IsCreating())
    {
        return m_nrdHybridDenoiser.IsInitialized() ? NrdDenoiser::CreationProgress::Initialized :
            NrdDenoiser::CreationProgress::None;
    }

    const NrdDenoiser::CreationProgress progress = m_nrdHybridDenoiser.FinishInitialize(m_resourceDescriptorHeap, wait);

    if(progress == NrdDenoiser::CreationProgress::Initialized)
    {
        ReportNrdHybridCreated();
    }
    else if(progress == NrdDenoiser::CreationProgress::Failed)
    {
        m_nrdHybridCreationFailed = true;
    }

    return progress;
}

void Renderer::ReportNrdHybridCreated()
{
    ++m_nrdHybridCreations;
    m_nrdHybridInstanceNew = true;
    Log::Info("NRD hybrid diagnostic initialized at " + std::to_string(m_nrdHybridDenoiser.GetWidth()) + "x" +
        std::to_string(m_nrdHybridDenoiser.GetHeight()) + ": persistent " +
        std::to_string(m_nrdHybridDenoiser.GetPersistentMemoryUsageInMb()) + " MiB, transient " +
        std::to_string(m_nrdHybridDenoiser.GetAliasableMemoryUsageInMb()) + " MiB.");
}

// Lighting Mode switch hitch: the NRD Hybrid instance of a pending request that renders at the current extent, created
// ahead of its switch: the SDK's part (about 50 ms) on the instance's own creation thread, its outputs here once that has
// finished. A request that resizes the scene is left to its switching frame, since the resize releases the instance (as
// is a test that injects a creation failure). Never a preparation failure: a failed creation is sticky, and the switching
// frame falls back exactly as when it creates the instance itself.
ShaderLibraryPreparation Renderer::PrepareNrdHybridDenoiser(const ConfigurationIdentity& identity)
{
    ShaderLibraryPreparation result{};
    result.state = ShaderLibraryPreparationState::Ready;
    const bool atCurrentExtent = m_renderScale == RenderScale::Native &&
        static_cast<RenderScale>(identity.renderScaleIndex) == RenderScale::Native && m_sceneWidth != 0 &&
        m_sceneHeight != 0;

    if(m_nrdHybridDenoiser.IsInitialized() || m_nrdHybridCreationFailed || m_nrdHybridFailCreationForTesting ||
        !atCurrentExtent)
    {
        return result;
    }

    if(!m_nrdHybridDenoiser.IsCreating())
    {
        const MemoryCategoryScope memoryScope(MemoryCategory::DenoisersUpscaling);

        if(m_nrdHybridDenoiser.BeginInitialize(m_graphicsDevice.GetDevice(), m_commandContext.GetCommandQueue(),
            m_sceneWidth, m_sceneHeight, PathTraceHybridDescription()))
        {
            result.state = ShaderLibraryPreparationState::PreparingPipelines;
        }

        return result;
    }

    if(PollNrdHybridCreation(false) == NrdDenoiser::CreationProgress::Running)
    {
        result.state = ShaderLibraryPreparationState::PreparingPipelines;
    }

    return result;
}

void Renderer::ReleaseNrdHybridDenoiser()
{
    TransitionTiming::Scope er1Scope("ReleaseNrdHybridDenoiser");
    if(!m_nrdHybridDenoiser.IsInitialized() && !m_nrdHybridPreparePass.IsInitialized() && !m_nrdHybridCreationFailed)
    {
        return;
    }

    // Lifecycle-only drain. There is no wait between filters or on steady frames.
    if(!m_commandContext.WaitForGPU())
    {
        Log::Error("Failed to wait before releasing the NRD hybrid denoiser; resources retained.");
        return;
    }

    m_nrdHybridDenoiser.Shutdown();
    m_nrdHybridPreparePass.Shutdown();
    m_nrdHybridCreationFailed = false;
    m_nrdHybridHistoryValid = false;
    m_nrdHybridExecutedLastFrame = false;
    m_nrdHybridDispatchedThisFrame = false;
    m_nrdHybridKey.reset();
}

void Renderer::ReportNrdHybridUnavailable(const std::string& reason)
{
    // HYBRID.5, as RELAX's (NRD.RELAX.4): as the selected denoiser the Engine stages present instead; as the diagnostic
    // nothing is presented. Either way the frame is a gap in the hybrid's history.
    const bool selected = m_pathTraceDenoiserMode == PathTraceDenoiserMode::NrdHybrid;
    m_nrdHybridHistoryValid = false;

    if(reason != m_nrdHybridFailure)
    {
        Log::Warning(selected ? "NRD Hybrid could not denoise this frame (" + reason + "); the Engine denoiser is used." :
            "NRD hybrid diagnostic could not run this frame (" + reason + ").");
    }

    m_nrdHybridFailure = reason;

    if(selected)
    {
        m_debugUI.SetPathTraceNrdStatus("NRD Hybrid unavailable (" + reason + "); using Engine.");
    }
}

bool Renderer::BeginNrdHybridFrame(
    PathTracePrimary primary,
    const Matrix4& view,
    const Matrix4& cameraProjection,
    const FrameLighting& frameLighting,
    const PathTraceReferenceSettings& settings)
{
    if(!EnsureNrdHybridDenoiser())
    {
        ReportNrdHybridUnavailable("the hybrid instance could not be created");
        return false;
    }

    // The NRD inputs only; the hybrid has no bypass reconstructions.
    if(!m_nrdHybridPreparePass.Initialize(m_graphicsDevice, m_shaderLibrary, NrdPathTracePreparePass::Encoding::Hybrid) ||
        !m_nrdHybridPreparePass.EnsureTextures(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, m_sceneWidth,
            m_sceneHeight, false))
    {
        ReportNrdHybridUnavailable("the hybrid input textures could not be created");
        return false;
    }


    // RESTART sources as REBLUR's: the temporal key, a frame gap and a change between PSR and ordinary frames; the shared
    // invalidations clear the flag directly.
    const PathTraceTemporalKey key = MakePathTraceTemporalKey(primary, frameLighting, settings);

    if(!m_nrdHybridKey || !SamePathTraceTemporalKey(*m_nrdHybridKey, key) || !m_nrdHybridExecutedLastFrame)
    {
        m_nrdHybridHistoryValid = false;
    }

    m_nrdHybridKey = key;
    m_nrdHybridAccumulationMode = m_nrdHybridInstanceNew ? nrd::AccumulationMode::CLEAR_AND_RESTART :
        m_nrdHybridHistoryValid ? nrd::AccumulationMode::CONTINUE : nrd::AccumulationMode::RESTART;
    const bool continuing = m_nrdHybridAccumulationMode == nrd::AccumulationMode::CONTINUE;
    const float jitter[2] = {m_cameraJitterStatus.active ? m_cameraJitterStatus.x : 0.0f,
        m_cameraJitterStatus.active ? m_cameraJitterStatus.y : 0.0f};

    // REBLUR's validated conventions (NRD.3 section 8, NRDRelax2.md section 7): unjittered matrices, jitter separately,
    // G-buffer motion scaled by (-1, -1, 1), the preparation's denoising range. Without history the previous frame is
    // this one.
    NrdDenoiser::FrameSettings frameSettings;
    frameSettings.view = view;
    frameSettings.projection = cameraProjection;
    frameSettings.previousView = continuing ? m_nrdHybridPreviousView : view;
    frameSettings.previousProjection = continuing ? m_nrdHybridPreviousProjection : cameraProjection;
    frameSettings.jitter[0] = jitter[0];
    frameSettings.jitter[1] = jitter[1];
    frameSettings.previousJitter[0] = continuing ? m_nrdHybridPreviousJitter[0] : jitter[0];
    frameSettings.previousJitter[1] = continuing ? m_nrdHybridPreviousJitter[1] : jitter[1];
    frameSettings.motionVectorScale[0] = -1.0f;
    frameSettings.motionVectorScale[1] = -1.0f;
    frameSettings.motionVectorScale[2] = 1.0f;
    frameSettings.frameIndex = m_nrdHybridFrameIndex;
    frameSettings.denoisingRange = PathTraceNrdDenoisingRange;
    frameSettings.accumulationMode = m_nrdHybridAccumulationMode;

    m_nrdHybridDenoiser.NewFrame();
    nrd::RelaxSettings diffuseSettings = m_nrdRelaxSettingsOverride ? *m_nrdRelaxSettingsOverride :
        PathTraceRelaxSettings();
    nrd::ReblurSettings specularSettings = PathTraceNrdSettings();

    if(!m_nrdHybridDenoiser.SetCommonSettings(frameSettings) ||
        !m_nrdHybridDenoiser.SetDenoiserSettings(PathTraceHybridDiffuseIdentifier, diffuseSettings) ||
        !m_nrdHybridDenoiser.SetDenoiserSettings(PathTraceHybridSpecularIdentifier, specularSettings))
    {
        ReportNrdHybridUnavailable("NRD rejected the hybrid frame settings");
        return false;
    }

    // Committed only if RecordNrdHybrid records a complete pair and the frame is submitted.
    m_nrdHybridPendingView = view;
    m_nrdHybridPendingProjection = cameraProjection;
    m_nrdHybridPendingJitter[0] = jitter[0];
    m_nrdHybridPendingJitter[1] = jitter[1];
    return true;
}

bool Renderer::RecordNrdHybridDiagnostic(
    ID3D12GraphicsCommandList* commandList,
    unsigned int frameIndex,
    PathTracePrimary primary,
    const Matrix4& view,
    const Matrix4& cameraProjection,
    const Matrix4& inverseViewProjection,
    const Vector3& cameraPosition,
    const FrameLighting& frameLighting,
    const PathTraceReferenceSettings& settings)
{
    // Everything that can fail, before anything is recorded; then preparation and both filters, never presented.
    return BeginNrdHybridFrame(primary, view, cameraProjection, frameLighting, settings) &&
        RecordNrdHybrid(commandList, frameIndex, view, inverseViewProjection, cameraPosition, nullptr);
}

bool Renderer::RecordNrdHybrid(
    ID3D12GraphicsCommandList* commandList,
    unsigned int frameIndex,
    const Matrix4& view,
    const Matrix4& inverseViewProjection,
    const Vector3& cameraPosition,
    Texture* presentation)
{
    // HYBRID.1's validated packing: radiance scale 64 and the raw (not normalized) diffuse hit distance.
    auto constants = MakeNrdPathTracePrepareConstants(commandList, view, inverseViewProjection, cameraPosition);
    constants.radianceScale = 64.0f;
    constants.specularHitDistanceMode = 0;
    constants.resolveComponents = m_nrdHybridResolveComponents;
    auto& rawDistance = m_pathTraceReferencePass.GetRawDiffuseHitDistanceTexture();
    rawDistance.Transition(commandList,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    constants.rawDiffuseHitDistanceIndex = rawDistance.GetDescriptorIndex();

    m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdHybridPrepare);
    m_nrdHybridPreparePass.ExecutePrepare(commandList, m_uploadBuffer, constants, m_sceneWidth, m_sceneHeight);
    m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdHybridPrepare);

    NrdDenoiser::Inputs inputs;
    inputs.motion = m_nrdHybridPreparePass.GetMotion().GetResource();
    inputs.normalRoughness = &m_nrdHybridPreparePass.GetNormalRoughness();
    inputs.viewZ = &m_nrdHybridPreparePass.GetViewZ();
    inputs.diffuseRadianceHitDistance = &m_nrdHybridPreparePass.GetDiffuse();
    inputs.specularRadianceHitDistance = &m_nrdHybridPreparePass.GetSpecular();

    // Each Denoise call constructs a fresh SDK snapshot. Shared scratch is ordered on this command list.
    m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdHybridDiffuse);
    const bool diffuseRecorded = m_nrdHybridDenoiser.Denoise(commandList, PathTraceHybridDiffuseIdentifier, inputs);
    m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdHybridDiffuse);

    m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdHybridSpecular);
    const bool specularRecorded = diffuseRecorded && !std::exchange(m_nrdHybridFailSpecularForTesting, false) &&
        m_nrdHybridDenoiser.Denoise(commandList, PathTraceHybridSpecularIdentifier, inputs);
    m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdHybridSpecular);

    // NRD binds its own descriptor heap and root signature.
    ID3D12DescriptorHeap* heaps[] = {m_resourceDescriptorHeap.GetHeap()};
    commandList->SetDescriptorHeaps(1, heaps);
    m_nrdHybridDispatchedThisFrame = diffuseRecorded && specularRecorded;

    if(!m_nrdHybridDispatchedThisFrame)
    {
        // Even a recorded diffuse half is neither presented nor committed (camera and history stay as they were).
        ReportNrdHybridUnavailable("the hybrid did not record a complete pair");
        return false;
    }

    // HYBRID.5 production resolve: surface pixels of the presentation, as RELAX's and REBLUR's. The path tracer wrote the
    // presentation earlier in this list, so that write is ordered first.
    if(presentation)
    {
        m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdHybridResolve);
        presentation->Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        D3D12_RESOURCE_BARRIER presentationBarrier{};
        presentationBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        presentationBarrier.UAV.pResource = presentation->GetResource();
        commandList->ResourceBarrier(1, &presentationBarrier);
        m_nrdHybridPreparePass.ExecuteDenoisedResolve(commandList, m_uploadBuffer, constants,
            m_nrdHybridDenoiser.GetDiffuseOutput(PathTraceHybridDiffuseIdentifier),
            m_nrdHybridDenoiser.GetSpecularOutput(PathTraceHybridSpecularIdentifier), *presentation, m_sceneWidth,
            m_sceneHeight);
        m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdHybridResolve);
        m_debugUI.SetPathTraceNrdStatus("");
    }

    m_nrdHybridFailure.clear();
    return true;
}

bool Renderer::EnsureNrdRelaxDenoiser()
{
    const MemoryCategoryScope memoryScope(MemoryCategory::DenoisersUpscaling);

    TransitionTiming::Scope er1Scope("EnsureNrdRelaxDenoiser", 0.5);
    // ER.1 Phase 3: a retained instance is reused only while its description still matches; otherwise it is released
    // (after the GPU drains) and created again.
    if(m_nrdRelaxDenoiser.IsInitialized() && m_nrdRelaxCreatedPromoteFloat16To32 != m_nrdRelaxPromoteFloat16To32)
    {
        ReleaseNrdRelaxDenoiser();
    }

    if(m_nrdRelaxDenoiser.IsInitialized())
    {
        return true;
    }

    if(m_nrdRelaxCreationFailed)
    {
        return false;
    }

    NrdDenoiser::Description description = PathTraceRelaxDescription();
    description.promoteFloat16to32 = m_nrdRelaxPromoteFloat16To32;

    if(std::exchange(m_nrdRelaxFailCreationForTesting, false) ||
        !m_nrdRelaxDenoiser.Initialize(m_graphicsDevice.GetDevice(), m_commandContext.GetCommandQueue(),
            m_resourceDescriptorHeap, m_sceneWidth, m_sceneHeight, description))
    {
        // NrdDenoiser::Initialize leaves nothing behind on failure (NRD.RELAX.1).
        m_nrdRelaxCreationFailed = true;
        return false;
    }

    ++m_nrdRelaxCreations;
    m_nrdRelaxCreatedPromoteFloat16To32 = description.promoteFloat16to32;
    m_nrdRelaxInstanceNew = true;
    Log::Info("NRD RELAX diagnostic initialized at " + std::to_string(m_sceneWidth) + "x" +
        std::to_string(m_sceneHeight) + ": persistent " + std::to_string(m_nrdRelaxDenoiser.GetPersistentMemoryUsageInMb()) +
        " MiB, transient " + std::to_string(m_nrdRelaxDenoiser.GetAliasableMemoryUsageInMb()) + " MiB.");
    return true;
}

// Masked materials: the ray tracing scene's instance opacity flags follow the desired material table's masked set
// (RayTracingSceneResources::SetMaskedMaterials). The revision changes only when the set of masked indices does, so
// parameter edits and appended opaque materials leave every instance as it is, and opaque scenes never touch the TLAS.
void Renderer::UpdateMaskedMaterials()
{
    // M5: the opacity micromap cache, once the device and the queue exist (off without NVAPI OMM support).
    if (!m_opacityMicromapsInitialized)
    {
        m_opacityMicromapsInitialized = true;

        if (m_graphicsDevice.SupportsOpacityMicromaps())
        {
            m_opacityMicromaps.Initialize(m_graphicsDevice.GetRayTracingDevice(), m_commandContext.GetCommandQueue(),
                &m_blasMemoryPool);
        }

        m_rayTracingScene.SetOpacityMicromaps(&m_opacityMicromaps);
    }

    // P-03: opted-in glass is undecided in the micromaps while path-traced transparency holds (the latched value).
    const bool pathTracedGlass = ShaderCompiler::PathTracedTransparencyEffective();

    if (m_materialPublication.revision != m_maskedMaterialsPublicationRevision ||
        pathTracedGlass != m_maskedMaterialsPathTracedGlass)
    {
        m_maskedMaterialsPublicationRevision = m_materialPublication.revision;
        m_maskedMaterialsPathTracedGlass = pathTracedGlass;
        const std::vector<GPUMaterial>& materials = m_materialPublication.desired;
        std::vector<std::uint8_t> masked(materials.size(), 0);
        std::vector<OpacityMicromapCache::MaterialInput> micromapMaterials(
            m_opacityMicromaps.IsEnabled() ? materials.size() : 0);

        for (std::size_t index = 0; index < materials.size(); ++index)
        {
            masked[index] = (materials[index].opacityFlags & GpuMaterialOpacityFlags::ModeMask) ==
                static_cast<unsigned int>(MaterialOpacityMode::Masked) ? 1 : 0;

            // Forward transparency F0 (decision D7): forward materials leave the opaque scene through the masked
            // machinery. Their instances are traced as non-opaque, the alpha test rejects every forward candidate
            // (MaterialAlphaTest.hlsli), and their opacity micromaps mark the triangles fully transparent (a uniform
            // submesh with no opacity), so a ready micromap BLAS excludes them without any-hit work. Mixed meshes (a window
            // frame and its glass) keep their other submeshes as before.
            //
            // F4 Cutout shadows (decision N4): a forward material with shadow mode Cutout is 3 (forward: 2). An instance made
            // of forward materials only, at least one of them Cutout, is traced by shadow rays alone (instance mask 0x04,
            // RayTracingSceneResources::Update), and its micromaps bake the Cutout submeshes as a masked material's
            // (OpacityMicromapCache: in a mesh that also has opaque or masked submeshes they stay undecided instead, so the
            // any-hit alpha test tells shadow rays from the others).
            const bool forward = GpuMaterialRendersForward(materials[index]);
            const bool cutout = forward && (materials[index].opacityFlags & GpuMaterialOpacityFlags::ShadowCutout) != 0u;

            if (forward && !cutout)
            {
                masked[index] = MaskedMaterialForward;

                if (index < micromapMaterials.size())
                {
                    OpacityMicromapCache::MaterialInput& input = micromapMaterials[index];
                    input.masked = true;
                    input.forward = true;
                    input.opacityCutoff = 0.5f;
                    input.geometryOpacity = 0.0f;

                    // P-03: path rays of the PATH_TRACE_TRANSMISSION libraries hit opted-in glass and shadow rays are
                    // tinted by it, so a mesh using it has no micromap: every ray runs the any-hit (MaterialAlphaTest.hlsli,
                    // PathTraceVisible).
                    if (pathTracedGlass && (materials[index].opacityFlags & GpuMaterialOpacityFlags::PathTraced) != 0u)
                    {
                        input.forward = false;
                        input.noMicromap = true;
                    }
                }

                continue;
            }

            if (cutout)
            {
                masked[index] = MaskedMaterialForwardCutout;
            }

            // M5: what a bake reads, from the published row (the texture through its material, when it still matches).
            if (masked[index] != 0 && index < micromapMaterials.size())
            {
                OpacityMicromapCache::MaterialInput& input = micromapMaterials[index];
                input.masked = true;
                input.forward = cutout;
                input.cutout = cutout;
                input.opacityCutoff = materials[index].opacityCutoff;
                input.geometryOpacity = materials[index].geometryOpacity;

                if (materials[index].opacityTextureIndex != UINT_MAX)
                {
                    const Material* material = index < m_publishedMaterialIdentities.size() ?
                        m_publishedMaterialIdentities[index] : nullptr;
                    Texture* texture = material ? material->opacityTexture : nullptr;

                    if (texture && texture->GetResource() &&
                        texture->GetDescriptorIndex() == materials[index].opacityTextureIndex)
                    {
                        input.texture = texture->GetResource();
                        input.lease = texture->Retain();
                        input.textureState = texture->GetSubresourceState(0);
                    }

                    input.textureUnresolved = !input.texture || !input.lease;

                    // A tiled or offset texture: the OMM SDK bakes at the mesh's own UVs, so such a material keeps the
                    // exact any-hit test (which applies the transform) instead of a micromap.
                    if ((materials[index].opacityFlags & GpuMaterialOpacityFlags::UvTransform) != 0u)
                    {
                        input.textureUnresolved = true;
                    }
                }

                std::copy(std::begin(materials[index].uvTransform), std::end(materials[index].uvTransform),
                    input.uvTransform);
            }
        }

        if (m_opacityMicromaps.IsEnabled())
        {
            m_opacityMicromaps.SetMaterials(std::move(micromapMaterials));
        }

        const std::size_t compared = (std::max)(masked.size(), m_maskedMaterials.size());
        bool sameSet = true;

        for (std::size_t index = 0; index < compared && sameSet; ++index)
        {
            const std::uint8_t before = index < m_maskedMaterials.size() ? m_maskedMaterials[index] : 0;
            const std::uint8_t after = index < masked.size() ? masked[index] : 0;
            sameSet = before == after;
        }

        if (!sameSet)
        {
            ++m_maskedMaterialRevision;
        }

        m_maskedMaterials = std::move(masked);
    }

    // M5: the cache's steps (its own submissions), then the masked revision follows its answers while anything is masked
    // (opaque scenes never touch the TLAS).
    if (m_opacityMicromaps.IsEnabled())
    {
        m_opacityMicromaps.Advance(m_commandContext.GetLastSubmissionFenceValue(), m_commandContext.GetCompletedFenceValue());

        if (m_opacityMicromaps.GetRevision() != m_opacityMicromapRevisionSeen)
        {
            m_opacityMicromapRevisionSeen = m_opacityMicromaps.GetRevision();

            if (std::any_of(m_maskedMaterials.begin(), m_maskedMaterials.end(), [](std::uint8_t value) { return value != 0; }))
            {
                ++m_maskedMaterialRevision;
            }
        }
    }

    // Also after the ray tracing scene's own state was reset (a scene switch).
    if (m_rayTracingScene.GetMaskedMaterialRevision() != m_maskedMaterialRevision)
    {
        m_rayTracingScene.SetMaskedMaterials(m_maskedMaterials, m_maskedMaterialRevision);
    }
}

void Renderer::RecordNrdConfidenceProbes(
    ID3D12GraphicsCommandList* commandList,
    const PathTraceReferenceConstants& constants,
    const FrameLighting& frameLighting,
    const PathTraceReferenceSettings& settings,
    PathTracePrimary primary,
    D3D12_GPU_VIRTUAL_ADDRESS sceneLightConstants,
    D3D12_GPU_VIRTUAL_ADDRESS rtxdiConstants)
{
    bool recreated = false;

    if(!m_nrdConfidencePass.Initialize(m_graphicsDevice, m_shaderLibrary) ||
        !m_nrdConfidencePass.EnsureResources(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, m_sceneWidth,
            m_sceneHeight, recreated))
    {
        return;
    }

    NrdConfidenceProbeIdentity identity;
    identity.sceneResourceLifetime = m_sceneResourceLifetime;
    identity.lights = MakePathTraceTemporalKey(primary, frameLighting, settings);
    identity.environment[0] = constants.environmentTextureIndex;
    identity.environment[1] = constants.environmentConditionalCDFIndex;
    identity.environment[2] = constants.environmentMarginalCDFIndex;
    identity.environment[3] = constants.environmentWidth;
    identity.environment[4] = constants.environmentHeight;
    identity.environmentTotalWeight = constants.environmentTotalWeight;
    identity.skyGeneration = m_frameSkyGeneration;
    identity.width = m_sceneWidth;
    identity.height = m_sceneHeight;

    const NrdConfidenceProbeIdentity* committed = m_nrdConfidenceCommittedIdentity ?
        &*m_nrdConfidenceCommittedIdentity : nullptr;
    const char* state = "valid";

    if(recreated)
    {
        state = "reset: probe resources (re)created";
    }
    else if(!m_nrdConfidenceExecutedLastFrame || !committed)
    {
        state = "reset: no probe frame immediately before";
    }
    else if(committed->sceneResourceLifetime != identity.sceneResourceLifetime)
    {
        state = "reset: scene resources changed";
    }
    else if(!SamePathTraceTemporalKey(committed->lights, identity.lights))
    {
        state = "reset: lights, sun or path settings changed";
    }
    else if(std::memcmp(committed->environment, identity.environment, sizeof(identity.environment)) != 0 ||
        committed->environmentTotalWeight != identity.environmentTotalWeight ||
        committed->skyGeneration != identity.skyGeneration)
    {
        state = "reset: environment changed";
    }
    else if(committed->width != identity.width || committed->height != identity.height)
    {
        state = "reset: render extent changed";
    }

    const bool previousValid = std::strcmp(state, "valid") == 0;

    // Changes only: a steady state logs once.
    if(m_nrdConfidenceHistoryState != state)
    {
        m_nrdConfidenceHistoryState = state;
        Log::Info("NRD RELAX confidence probes: " + std::to_string(m_nrdConfidencePass.GetProbeWidth()) + "x" +
            std::to_string(m_nrdConfidencePass.GetProbeHeight()) + " probes, record history " + state);
    }

    constexpr D3D12_RESOURCE_STATES shaderRead =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    m_gBuffer.GetDepth().Transition(commandList, shaderRead);
    m_gBuffer.GetSurface().Transition(commandList, shaderRead);
    m_gBuffer.GetGeometricNormal().Transition(commandList, shaderRead);

    NrdHistoryConfidenceProbeConstants probe;
    probe.inverseViewProjection = constants.inverseViewProjection;
    std::memcpy(probe.cameraPosition, constants.cameraPosition, sizeof(probe.cameraPosition));
    probe.depthIndex = m_gBuffer.GetDepth().GetSRVIndex();
    probe.surfaceIndex = m_gBuffer.GetSurface().GetSRVIndex();
    probe.geometricNormalIndex = m_gBuffer.GetGeometricNormal().GetSRVIndex();
    probe.frameIndex = m_nrdConfidenceFrameIndex;
    probe.previousValid = previousValid ? 1u : 0u;
    std::memcpy(probe.sunDirectionToLight, constants.sunDirectionToLight, sizeof(probe.sunDirectionToLight));
    probe.sunCosAngularRadius = constants.sunCosAngularRadius;
    std::memcpy(probe.sunIrradiance, constants.sunIrradiance, sizeof(probe.sunIrradiance));
    probe.environmentTextureIndex = constants.environmentTextureIndex;
    probe.environmentConditionalCDFIndex = constants.environmentConditionalCDFIndex;
    probe.environmentMarginalCDFIndex = constants.environmentMarginalCDFIndex;
    probe.environmentWidth = constants.environmentWidth;
    probe.environmentHeight = constants.environmentHeight;
    probe.environmentTotalWeight = constants.environmentTotalWeight;
    probe.instanceDataIndex = constants.instanceDataIndex;
    probe.materialBufferIndex = constants.materialBufferIndex;

    // The filter measures plane distances from the camera the evaluated records were made with.
    const float* recordCamera = previousValid ? m_nrdConfidenceCommittedCamera : constants.cameraPosition;

    if(!m_nrdConfidencePass.Execute(commandList, m_uploadBuffer, probe, sceneLightConstants, rtxdiConstants,
        m_rayTracingScene.GetTopLevel().GetGPUAddress(), recordCamera, m_nrdRelaxConfidenceStrength))
    {
        return;
    }

    // Committed only once the frame is submitted (CommitSubmittedFrameState's RELAX block).
    m_nrdConfidencePendingIdentity = identity;
    std::memcpy(m_nrdConfidencePendingCamera, constants.cameraPosition, sizeof(m_nrdConfidencePendingCamera));
    m_nrdConfidenceDispatchedThisFrame = true;
}

void Renderer::ReleaseNrdRelaxDenoiser()
{
    TransitionTiming::Scope er1Scope("ReleaseNrdRelaxDenoiser");
    if(!m_nrdRelaxDenoiser.IsInitialized() && !m_nrdRelaxResolvedTexture.GetResource() && !m_nrdRelaxCreationFailed &&
        !m_nrdRelaxConfidenceOne.GetResource())
    {
        return;
    }

    // Submitted frames may still read or write the instance's resources.
    if(!m_commandContext.WaitForGPU())
    {
        Log::Error("Failed to wait for the GPU before releasing the NRD RELAX diagnostic; it is kept.");
        return;
    }

    m_nrdRelaxDenoiser.Shutdown();
    m_nrdRelaxResolvedTexture.Shutdown();
    m_nrdRelaxConfidenceOne.Shutdown();
    m_nrdRelaxConfidenceLow.Shutdown();
    m_nrdConfidencePass.Shutdown();
    m_nrdRelaxCreationFailed = false;
    m_nrdRelaxHistoryValid = false;
    m_nrdRelaxExecutedLastFrame = false;
    m_nrdRelaxFailure.clear();
    Log::Info("NRD RELAX diagnostic released.");
}

void Renderer::ReleaseNrdRelaxDiagnosticTexture()
{
    TransitionTiming::Scope er1Scope("ReleaseNrdRelaxDiagnosticTexture");
    if(!m_nrdRelaxResolvedTexture.GetResource())
    {
        return;
    }

    // Submitted frames may still write it.
    if(!m_commandContext.WaitForGPU())
    {
        Log::Error("Failed to wait for the GPU before releasing the NRD RELAX diagnostic texture; it is kept.");
        return;
    }

    m_nrdRelaxResolvedTexture.Shutdown();
}

void Renderer::ReportNrdRelaxUnavailable(const std::string& reason)
{
    // NRD.RELAX.4: as the selected denoiser the Engine stages present instead; as the diagnostic nothing is recorded.
    const bool selected = m_pathTraceDenoiserMode == PathTraceDenoiserMode::NrdRelax;

    if(reason != m_nrdRelaxFailure)
    {
        Log::Warning(selected ? "NRD RELAX could not denoise this frame (" + reason + "); the Engine denoiser is used." :
            "NRD RELAX diagnostic could not run this frame (" + reason + "); nothing was recorded.");
    }

    m_nrdRelaxFailure = reason;

    if(selected)
    {
        m_debugUI.SetPathTraceNrdStatus("NRD RELAX unavailable (" + reason + "); using Engine.");
    }
}

bool Renderer::BeginNrdRelaxFrame(
    PathTracePrimary primary,
    const Matrix4& view,
    const Matrix4& cameraProjection,
    const FrameLighting& frameLighting,
    const PathTraceReferenceSettings& settings)
{
    TransitionTiming::Scope er1Scope("BeginNrdRelaxFrame", 0.5);
    if(!EnsureNrdRelaxDenoiser())
    {
        ReportNrdRelaxUnavailable("the RELAX instance could not be created");
        return false;
    }

    // The RELAX.2 bypass reconstructions only while that diagnostic runs.
    if(!m_nrdRelaxPreparePass.Initialize(m_graphicsDevice, m_shaderLibrary, NrdPathTracePreparePass::Encoding::Relax) ||
        !m_nrdRelaxPreparePass.EnsureTextures(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, m_sceneWidth,
            m_sceneHeight, m_nrdRelaxPrepareDiagnostic))
    {
        ReportNrdRelaxUnavailable("the RELAX input textures could not be created");
        return false;
    }

    // NRD.RELAX.3: the diagnostic resolved texture only while the dispatch diagnostic is requested.
    if(m_nrdRelaxDispatchDiagnostic && !m_nrdRelaxResolvedTexture.GetResource())
    {
        ID3D12Device* device = m_graphicsDevice.GetDevice();

        if(!m_nrdRelaxResolvedTexture.Initialize(device, m_sceneWidth, m_sceneHeight, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) ||
            !m_nrdRelaxResolvedTexture.CreateSRV(device, m_resourceDescriptorHeap) ||
            !m_nrdRelaxResolvedTexture.CreateUAV(device, m_resourceDescriptorHeap))
        {
            m_nrdRelaxResolvedTexture.Shutdown();
            ReportNrdRelaxUnavailable("the RELAX resolved texture could not be created");
            return false;
        }

        m_nrdRelaxResolvedTexture.GetResource()->SetName(L"NRD RELAX Resolved (diagnostic)");
    }


    // RESTART sources as REBLUR's: the temporal key, a frame gap and a change between PSR and ordinary frames; the shared
    // invalidations clear the flag directly.
    const PathTraceTemporalKey key = MakePathTraceTemporalKey(primary, frameLighting, settings);

    if(!m_nrdRelaxKey || !SamePathTraceTemporalKey(*m_nrdRelaxKey, key) || !m_nrdRelaxExecutedLastFrame)
    {
        m_nrdRelaxHistoryValid = false;
    }

    m_nrdRelaxKey = key;
    m_nrdRelaxAccumulationMode = m_nrdRelaxInstanceNew ? nrd::AccumulationMode::CLEAR_AND_RESTART :
        m_nrdRelaxHistoryValid ? nrd::AccumulationMode::CONTINUE : nrd::AccumulationMode::RESTART;
    const bool continuing = m_nrdRelaxAccumulationMode == nrd::AccumulationMode::CONTINUE;
    const float jitter[2] = {m_cameraJitterStatus.active ? m_cameraJitterStatus.x : 0.0f,
        m_cameraJitterStatus.active ? m_cameraJitterStatus.y : 0.0f};

    // REBLUR's validated conventions (NRD.3 section 8, NRDRelax2.md section 7): unjittered matrices, jitter separately,
    // G-buffer motion scaled by (-1, -1, 1), the preparation's denoising range. Without history the previous frame is
    // this one.
    NrdDenoiser::FrameSettings frameSettings;
    frameSettings.view = view;
    frameSettings.projection = cameraProjection;
    frameSettings.previousView = continuing ? m_nrdRelaxPreviousView : view;
    frameSettings.previousProjection = continuing ? m_nrdRelaxPreviousProjection : cameraProjection;
    frameSettings.jitter[0] = jitter[0];
    frameSettings.jitter[1] = jitter[1];
    frameSettings.previousJitter[0] = continuing ? m_nrdRelaxPreviousJitter[0] : jitter[0];
    frameSettings.previousJitter[1] = continuing ? m_nrdRelaxPreviousJitter[1] : jitter[1];
    frameSettings.motionVectorScale[0] = -1.0f;
    frameSettings.motionVectorScale[1] = -1.0f;
    frameSettings.motionVectorScale[2] = 1.0f;
    frameSettings.frameIndex = m_nrdRelaxFrameIndex;
    frameSettings.denoisingRange = PathTraceNrdDenoisingRange;
    frameSettings.accumulationMode = m_nrdRelaxAccumulationMode;

    // NRD RELAX R.9A: the constant confidence textures, unordered-access capable as every NRD input must be. R.9C uses
    // the 1 for the specular confidence and for frames without probes.
    const bool historyConfidence = m_nrdRelaxHistoryConfidence != 0 || m_nrdRelaxGeneratedConfidence;

    if(historyConfidence && !m_nrdRelaxConfidenceOne.GetResource())
    {
        ID3D12Device* device = m_graphicsDevice.GetDevice();
        const bool created = m_nrdRelaxConfidenceOne.Initialize(device, 1, 1, DXGI_FORMAT_R16_FLOAT, m_rtvDescriptorHeap,
            m_resourceDescriptorHeap, {1.0f, 1.0f, 1.0f, 1.0f}, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
            (m_nrdRelaxGeneratedConfidence ||
            m_nrdRelaxConfidenceLow.Initialize(device, 1, 1, DXGI_FORMAT_R16_FLOAT, m_rtvDescriptorHeap,
            m_resourceDescriptorHeap, {0.1f, 0.1f, 0.1f, 0.1f}, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));

        if(!created)
        {
            m_nrdRelaxConfidenceOne.Shutdown();
            m_nrdRelaxConfidenceLow.Shutdown();
            ReportNrdRelaxUnavailable("the history confidence textures could not be created");
            return false;
        }

        m_nrdRelaxConfidenceOne.GetResource()->SetName(L"NRD RELAX History Confidence 1 (diagnostic)");
        if(m_nrdRelaxConfidenceLow.GetResource())
        {
            m_nrdRelaxConfidenceLow.GetResource()->SetName(L"NRD RELAX History Confidence 0.1 (diagnostic)");
        }
    }

    frameSettings.historyConfidence = historyConfidence;

    m_nrdRelaxDenoiser.NewFrame();
    nrd::RelaxSettings relaxSettings = m_nrdRelaxSettingsOverride ? *m_nrdRelaxSettingsOverride : PathTraceRelaxSettings();

    if(!m_nrdRelaxDenoiser.SetCommonSettings(frameSettings) ||
        !m_nrdRelaxDenoiser.SetDenoiserSettings(PathTraceRelaxIdentifier, relaxSettings))
    {
        ReportNrdRelaxUnavailable("NRD rejected the RELAX frame settings");
        return false;
    }

    // Committed only if RecordNrdRelax records the dispatch and the frame is submitted.
    m_nrdRelaxPendingView = view;
    m_nrdRelaxPendingProjection = cameraProjection;
    m_nrdRelaxPendingJitter[0] = jitter[0];
    m_nrdRelaxPendingJitter[1] = jitter[1];
    return true;
}

bool Renderer::RecordNrdRelax(
    ID3D12GraphicsCommandList* commandList,
    unsigned int frameIndex,
    const Matrix4& view,
    const Matrix4& inverseViewProjection,
    const Vector3& cameraPosition,
    Texture* presentation)
{
    const NrdPathTracePrepareConstants constants = MakeNrdPathTracePrepareConstants(commandList, view,
        inverseViewProjection, cameraPosition);
    NrdPathTracePrepareConstants relaxConstants = constants;
    Texture& rawDiffuseHitDistance = m_pathTraceReferencePass.GetRawDiffuseHitDistanceTexture();
    rawDiffuseHitDistance.Transition(commandList,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    relaxConstants.rawDiffuseHitDistanceIndex = rawDiffuseHitDistance.GetDescriptorIndex();
    m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdRelaxPrepare);
    m_nrdRelaxPreparePass.ExecutePrepare(commandList, m_uploadBuffer, relaxConstants, m_sceneWidth, m_sceneHeight);
    m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdRelaxPrepare);

    NrdDenoiser::Inputs inputs;
    inputs.motion = m_nrdRelaxPreparePass.GetMotion().GetResource();
    inputs.normalRoughness = &m_nrdRelaxPreparePass.GetNormalRoughness();
    inputs.viewZ = &m_nrdRelaxPreparePass.GetViewZ();
    inputs.diffuseRadianceHitDistance = &m_nrdRelaxPreparePass.GetDiffuse();
    inputs.specularRadianceHitDistance = &m_nrdRelaxPreparePass.GetSpecular();

    // NRD RELAX R.9A: refill the 1x1 constants (no reliance on earlier contents) and leave them shader-readable.
    if(m_nrdRelaxHistoryConfidence != 0 || m_nrdRelaxGeneratedConfidence)
    {
        constexpr float one[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        constexpr float low[4] = {0.1f, 0.1f, 0.1f, 0.1f};
        constexpr D3D12_RESOURCE_STATES shaderRead =
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        RenderTarget& diffuseConfidence = m_nrdRelaxHistoryConfidence == 2 ? m_nrdRelaxConfidenceLow :
            m_nrdRelaxConfidenceOne;

        m_nrdRelaxConfidenceOne.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
        commandList->ClearRenderTargetView(m_nrdRelaxConfidenceOne.GetRTV(), one, 0, nullptr);
        m_nrdRelaxConfidenceOne.Transition(commandList, shaderRead);

        // Generated confidence needs only the neutral constant (specular and missing-probe fallback).
        if(!m_nrdRelaxGeneratedConfidence)
        {
            m_nrdRelaxConfidenceLow.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
            commandList->ClearRenderTargetView(m_nrdRelaxConfidenceLow.GetRTV(), low, 0, nullptr);
            m_nrdRelaxConfidenceLow.Transition(commandList, shaderRead);
        }

        inputs.diffuseConfidence = diffuseConfidence.GetResource();
        inputs.specularConfidence = m_nrdRelaxConfidenceOne.GetResource();

        // R.9C: only this frame's probe confidence, which is already in the previous frame's pixel space NRD samples it
        // in (NRD 4.17.3 RELAX_TemporalAccumulation.cs.hlsl: prevUVSMB, bilinear). Reprojecting here would apply motion
        // twice. Without it, 1: no evidence of change.
        const bool generated = m_nrdRelaxGeneratedConfidence && m_nrdConfidenceDispatchedThisFrame;

        if(generated)
        {
            Texture& probeConfidence = m_nrdConfidencePass.GetConfidence();
            probeConfidence.Transition(commandList, shaderRead);
            inputs.diffuseConfidence = probeConfidence.GetResource();
        }
        else if(m_nrdRelaxGeneratedConfidence && !m_nrdRelaxGeneratedConfidenceFallbackReported)
        {
            Log::Warning("NRD RELAX generated confidence: no confidence probes this frame (select Raster ReSTIR DI); "
                "IN_DIFF_CONFIDENCE 1.0 is bound instead.");
            m_nrdRelaxGeneratedConfidenceFallbackReported = true;
        }

        if(!m_nrdRelaxConfidenceReported && (generated || !m_nrdRelaxGeneratedConfidence))
        {
            Log::Info(std::string("NRD RELAX history confidence: first confidence dispatch, isHistoryConfidenceAvailable "
                "1, IN_DIFF_CONFIDENCE ") + (generated ? "generated (" +
                std::to_string(m_nrdConfidencePass.GetProbeWidth()) + "x" +
                std::to_string(m_nrdConfidencePass.GetProbeHeight()) + " R16F)" :
                m_nrdRelaxHistoryConfidence == 1 ? "1.0" : "0.1") + ", IN_SPEC_CONFIDENCE 1.0 (1x1 R16F)");
            m_nrdRelaxConfidenceReported = true;
        }
    }

    m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdRelaxDenoise);
    const bool recorded = m_nrdRelaxDenoiser.Denoise(commandList, PathTraceRelaxIdentifier, inputs);
    m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdRelaxDenoise);

    // NRD binds its own descriptor heap and root signature.
    ID3D12DescriptorHeap* descriptorHeaps[] = {m_resourceDescriptorHeap.GetHeap()};
    commandList->SetDescriptorHeaps(1, descriptorHeaps);

    if(!recorded)
    {
        ReportNrdRelaxUnavailable("the RELAX dispatch was not recorded");
        return false;
    }

    m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdRelaxResolve);
    Texture& diffuseOutput = m_nrdRelaxDenoiser.GetDiffuseOutput(PathTraceRelaxIdentifier);
    Texture& specularOutput = m_nrdRelaxDenoiser.GetSpecularOutput(PathTraceRelaxIdentifier);

    // NRD.RELAX.4 production resolve: surface pixels of the presentation, as REBLUR's. The path tracer wrote the
    // presentation earlier in this list, so that write is ordered first.
    if(presentation)
    {
        presentation->Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        D3D12_RESOURCE_BARRIER presentationBarrier{};
        presentationBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        presentationBarrier.UAV.pResource = presentation->GetResource();
        commandList->ResourceBarrier(1, &presentationBarrier);

        NrdPathTracePrepareConstants presentConstants = relaxConstants;
        presentConstants.relaxDiagnosticResolve = 0;

        // NRD RELAX R.4 diagnostics: one diffuse signal in place of the production resolve. A needs this frame's split
        // direct diffuse buffer (raster ReSTIR DI with extraction); without it, or without the pipeline, the production
        // resolve presents.
        // R.9B: views 4, 5 and 6 need this frame's confidence probes.
        const bool directAvailable = m_pathTraceReferencePass.WroteSplitDirectDiffuse();
        const bool probeView = m_nrdRelaxSignalView >= 4 && m_nrdRelaxSignalView <= 6;
        const bool signalView = m_nrdRelaxSignalView != 0 &&
            (m_nrdRelaxSignalView != 1 || directAvailable) &&
            (!probeView || m_nrdConfidenceDispatchedThisFrame) &&
            m_nrdRelaxPreparePass.EnsureRelaxSignalView(m_graphicsDevice, m_shaderLibrary);

        if(signalView)
        {
            NrdRelaxSignalViewConstants signalViewConstants;
            signalViewConstants.mode = m_nrdRelaxSignalView;
            signalViewConstants.splitDirectDiffuseIndex = directAvailable ?
                m_pathTraceReferencePass.GetSplitDirectDiffuseUAVIndex() : 0;
            signalViewConstants.samplesPerFrame = m_pathTraceReferencePass.GetSplitDirectDiffuseSamples();

            if(probeView)
            {
                signalViewConstants.probeTextureIndex = m_nrdRelaxSignalView == 4 ?
                    m_nrdConfidencePass.GetSignal().GetDescriptorIndex() : m_nrdRelaxSignalView == 5 ?
                    m_nrdConfidencePass.GetConfidence().GetDescriptorIndex() :
                    m_nrdConfidencePass.GetState().GetDescriptorIndex();
            }

            m_nrdRelaxPreparePass.ExecuteRelaxSignalView(commandList, m_uploadBuffer, presentConstants,
                signalViewConstants, diffuseOutput, *presentation, m_sceneWidth, m_sceneHeight);
            // The production resolve leaves both outputs shader-readable; so does this frame.
            specularOutput.Transition(commandList,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        }
        else
        {
            if(m_nrdRelaxSignalView != 0 && !m_nrdRelaxSignalViewFallbackReported)
            {
                const char* reason = m_nrdRelaxSignalView == 1 && !directAvailable ?
                    "no split direct diffuse; select Raster ReSTIR DI" : probeView && !m_nrdConfidenceDispatchedThisFrame ?
                    "no confidence probes this frame; set ENGINE_NRD_RELAX_CONFIDENCE_PROBES=1 and select Raster ReSTIR DI" :
                    "pipeline not created";
                Log::Warning("NRD RELAX signal view unavailable this frame (" + std::string(reason) +
                    "); the production resolve presents.");
                m_nrdRelaxSignalViewFallbackReported = true;
            }

            m_nrdRelaxPreparePass.ExecuteDenoisedResolve(commandList, m_uploadBuffer, presentConstants, diffuseOutput,
                specularOutput, *presentation, m_sceneWidth, m_sceneHeight);
        }
    }

    // NRD.RELAX.3 diagnostic resolve (every pixel, never presented), also on production frames while requested.
    if(m_nrdRelaxDispatchDiagnostic && m_nrdRelaxResolvedTexture.GetResource())
    {
        NrdPathTracePrepareConstants diagnosticConstants = relaxConstants;
        diagnosticConstants.relaxDiagnosticResolve = 1;
        m_nrdRelaxPreparePass.ExecuteDenoisedResolve(commandList, m_uploadBuffer, diagnosticConstants, diffuseOutput,
            specularOutput, m_nrdRelaxResolvedTexture, m_sceneWidth, m_sceneHeight);
    }

    m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdRelaxResolve);

    m_nrdRelaxFailure.clear();
    m_nrdRelaxDispatchedThisFrame = true;

    if(presentation)
    {
        m_debugUI.SetPathTraceNrdStatus("");
    }

    return true;
}

bool Renderer::RecordNrdRelaxDispatchDiagnostic(
    ID3D12GraphicsCommandList* commandList,
    unsigned int frameIndex,
    PathTracePrimary primary,
    const Matrix4& view,
    const Matrix4& cameraProjection,
    const Matrix4& inverseViewProjection,
    const Vector3& cameraPosition,
    const FrameLighting& frameLighting,
    const PathTraceReferenceSettings& settings)
{
    // Everything that can fail, before anything is recorded; then preparation, RELAX and the diagnostic resolve only.
    return BeginNrdRelaxFrame(primary, view, cameraProjection, frameLighting, settings) &&
        RecordNrdRelax(commandList, frameIndex, view, inverseViewProjection, cameraPosition, nullptr);
}

nrd::ReblurSettings Renderer::PathTraceNrdProductionSettings()
{
    return PathTraceNrdSettings();
}

bool Renderer::EnsurePathTraceNrdDenoiser()
{
    const MemoryCategoryScope memoryScope(MemoryCategory::DenoisersUpscaling);

    TransitionTiming::Scope er1Scope("EnsurePathTraceNrdDenoiser", 0.5);
    // ER.1 Phase 3: as RELAX's, a retained instance is reused only with an unchanged description.
    if(m_nrdPathTraceDenoiser.IsInitialized() &&
        m_nrdPathTraceCreatedPromoteFloat16To32 != m_nrdPathTracePromoteFloat16To32)
    {
        ReleasePathTraceNrdDenoiser();
    }

    if(m_nrdPathTraceDenoiser.IsInitialized())
    {
        return true;
    }

    if(m_nrdPathTraceCreationFailed)
    {
        return false;
    }

    NrdDenoiser::Description description = PathTraceNrdDescription();
    description.promoteFloat16to32 = m_nrdPathTracePromoteFloat16To32;

    if(!m_nrdPathTraceDenoiser.Initialize(m_graphicsDevice.GetDevice(), m_commandContext.GetCommandQueue(),
        m_resourceDescriptorHeap, m_sceneWidth, m_sceneHeight, description))
    {
        m_nrdPathTraceCreationFailed = true;
        return false;
    }

    ++m_nrdPathTraceCreations;
    m_nrdPathTraceCreatedPromoteFloat16To32 = description.promoteFloat16to32;
    m_nrdPathTraceInstanceNew = true;
    Log::Info("NRD path-traced REBLUR initialized at " + std::to_string(m_sceneWidth) + "x" +
        std::to_string(m_sceneHeight) + ": persistent " +
        std::to_string(m_nrdPathTraceDenoiser.GetPersistentMemoryUsageInMb()) + " MiB, transient " +
        std::to_string(m_nrdPathTraceDenoiser.GetAliasableMemoryUsageInMb()) + " MiB.");
    return true;
}

void Renderer::ReleasePathTraceNrdDenoiser()
{
    TransitionTiming::Scope er1Scope("ReleasePathTraceNrdDenoiser");
    if(!m_nrdPathTraceDenoiser.IsInitialized() && !m_nrdPathTraceValidationTexture.GetResource())
    {
        return;
    }

    // Submitted frames may still read or write the instance's resources.
    if(!m_commandContext.WaitForGPU())
    {
        Log::Error("Failed to wait for the GPU before releasing NRD path-traced REBLUR; it is kept.");
        return;
    }

    m_nrdPathTraceDenoiser.Shutdown();
    m_nrdPathTraceValidationTexture.Shutdown();
    m_nrdPathTraceHistoryValid = false;
    m_nrdPathTraceExecutedLastFrame = false;
    Log::Info("NRD path-traced REBLUR released.");
}

std::string Renderer::GetPathTraceDenoiserFailure() const
{
    if(m_pathTraceDenoiserMode == PathTraceDenoiserMode::Off)
    {
        return {};
    }

    if(m_pathTraceTemporalPass.HasInitializationFailed() || m_pathTraceSpatialPass.HasInitializationFailed())
    {
        return "the Engine denoiser's compute pipelines could not be created; frames are not denoised";
    }

    switch(m_pathTraceDenoiserMode)
    {
    case PathTraceDenoiserMode::NrdReblur:
        return m_nrdPathTraceFailure;
    case PathTraceDenoiserMode::NrdRelax:
        return m_nrdRelaxFailure;
    case PathTraceDenoiserMode::NrdHybrid:
        return m_nrdHybridFailure;
    default:
        return {};
    }
}

void Renderer::ReportPathTraceNrdUnavailable(const std::string& reason)
{
    if(reason != m_nrdPathTraceFailure)
    {
        Log::Warning("NRD REBLUR could not denoise this frame (" + reason + "); the Engine denoiser is used.");
    }

    m_nrdPathTraceFailure = reason;
    m_debugUI.SetPathTraceNrdStatus("NRD REBLUR unavailable (" + reason + "); using Engine.");
}

bool Renderer::BeginPathTraceNrdFrame(
    PathTracePrimary primary,
    const Matrix4& view,
    const Matrix4& cameraProjection,
    const FrameLighting& frameLighting,
    const PathTraceReferenceSettings& settings)
{
    if(!EnsurePathTraceNrdDenoiser())
    {
        ReportPathTraceNrdUnavailable("the NRD instance could not be created");
        return false;
    }

    // The NRD.3 diagnostic's reconstructions are created only while it runs.
    if(!m_nrdPathTracePreparePass.Initialize(m_graphicsDevice, m_shaderLibrary) ||
        !m_nrdPathTracePreparePass.EnsureTextures(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, m_sceneWidth,
            m_sceneHeight, m_nrdPathTraceDiagnostic))
    {
        ReportPathTraceNrdUnavailable("the NRD input textures could not be created");
        return false;
    }

    if(m_nrdPathTraceValidation && !m_nrdPathTraceValidationTexture.GetResource())
    {
        ID3D12Device* device = m_graphicsDevice.GetDevice();

        if(!m_nrdPathTraceValidationTexture.Initialize(device, m_sceneWidth, m_sceneHeight, 1, 1,
            DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS) || !m_nrdPathTraceValidationTexture.CreateSRV(device,
            m_resourceDescriptorHeap) || !m_nrdPathTraceValidationTexture.CreateUAV(device, m_resourceDescriptorHeap))
        {
            m_nrdPathTraceValidationTexture.Shutdown();
            ReportPathTraceNrdUnavailable("the NRD validation texture could not be created");
            return false;
        }
    }


    // RESTART sources checked here: the temporal key (as the Engine temporal pass), a frame gap, and (PSR.2) a change
    // between PSR and ordinary frames.
    const PathTraceTemporalKey key = MakePathTraceTemporalKey(primary, frameLighting, settings);

    if(!m_nrdPathTraceKey || !SamePathTraceTemporalKey(*m_nrdPathTraceKey, key) || !m_nrdPathTraceExecutedLastFrame)
    {
        m_nrdPathTraceHistoryValid = false;
    }

    m_nrdPathTraceKey = key;
    m_nrdPathTraceAccumulationMode = m_nrdPathTraceInstanceNew ? nrd::AccumulationMode::CLEAR_AND_RESTART :
        m_nrdPathTraceHistoryValid ? nrd::AccumulationMode::CONTINUE : nrd::AccumulationMode::RESTART;
    const bool continuing = m_nrdPathTraceAccumulationMode == nrd::AccumulationMode::CONTINUE;
    const float jitter[2] = {m_cameraJitterStatus.active ? m_cameraJitterStatus.x : 0.0f,
        m_cameraJitterStatus.active ? m_cameraJitterStatus.y : 0.0f};

    // Unjittered matrices; jitter passes unchanged (NRD.3 section 8). Without history the previous frame is this one.
    NrdDenoiser::FrameSettings frameSettings;
    frameSettings.view = view;
    frameSettings.projection = cameraProjection;
    frameSettings.previousView = continuing ? m_nrdPathTracePreviousView : view;
    frameSettings.previousProjection = continuing ? m_nrdPathTracePreviousProjection : cameraProjection;
    frameSettings.jitter[0] = jitter[0];
    frameSettings.jitter[1] = jitter[1];
    frameSettings.previousJitter[0] = continuing ? m_nrdPathTracePreviousJitter[0] : jitter[0];
    frameSettings.previousJitter[1] = continuing ? m_nrdPathTracePreviousJitter[1] : jitter[1];
    // G-buffer motion is current UV - previous UV and previous - current view Z (NRD.3 section 8.2).
    frameSettings.motionVectorScale[0] = -1.0f;
    frameSettings.motionVectorScale[1] = -1.0f;
    frameSettings.motionVectorScale[2] = 1.0f;
    frameSettings.frameIndex = m_nrdPathTraceFrameIndex;
    frameSettings.denoisingRange = PathTraceNrdDenoisingRange;
    frameSettings.accumulationMode = m_nrdPathTraceAccumulationMode;
    frameSettings.enableValidation = m_nrdPathTraceValidation;

    m_nrdPathTraceDenoiser.NewFrame();
    nrd::ReblurSettings reblurSettings = m_nrdPathTraceSettingsOverride ? *m_nrdPathTraceSettingsOverride :
        PathTraceNrdSettings();


    if(!m_nrdPathTraceDenoiser.SetCommonSettings(frameSettings) ||
        !m_nrdPathTraceDenoiser.SetDenoiserSettings(PathTraceNrdIdentifier, reblurSettings))
    {
        ReportPathTraceNrdUnavailable("NRD rejected the frame settings");
        return false;
    }

    m_nrdPathTracePendingView = view;
    m_nrdPathTracePendingProjection = cameraProjection;
    m_nrdPathTracePendingJitter[0] = jitter[0];
    m_nrdPathTracePendingJitter[1] = jitter[1];
    m_nrdPathTraceFailure.clear();
    m_debugUI.SetPathTraceNrdStatus("");
    return true;
}

void Renderer::RecordPathTraceNrd(
    ID3D12GraphicsCommandList* commandList,
    unsigned int frameIndex,
    const Matrix4& view,
    const Matrix4& inverseViewProjection,
    const Vector3& cameraPosition)
{
    const NrdPathTracePrepareConstants constants = MakeNrdPathTracePrepareConstants(commandList, view,
        inverseViewProjection, cameraPosition);
    m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdPathTracePrepare);
    m_nrdPathTracePreparePass.ExecutePrepare(commandList, m_uploadBuffer, constants, m_sceneWidth, m_sceneHeight);
    m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdPathTracePrepare);

    NrdDenoiser::Inputs inputs;
    inputs.motion = m_nrdPathTracePreparePass.GetMotion().GetResource();
    inputs.normalRoughness = &m_nrdPathTracePreparePass.GetNormalRoughness();
    inputs.viewZ = &m_nrdPathTracePreparePass.GetViewZ();
    inputs.diffuseRadianceHitDistance = &m_nrdPathTracePreparePass.GetDiffuse();
    inputs.specularRadianceHitDistance = &m_nrdPathTracePreparePass.GetSpecular();
    inputs.validation = m_nrdPathTraceValidation ? &m_nrdPathTraceValidationTexture : nullptr;

    m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdPathTraceDenoise);
    m_nrdPathTraceDenoiser.Denoise(commandList, PathTraceNrdIdentifier, inputs);
    m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdPathTraceDenoise);

    // NRD binds its own descriptor heap and root signature.
    ID3D12DescriptorHeap* descriptorHeaps[] = {m_resourceDescriptorHeap.GetHeap()};
    commandList->SetDescriptorHeaps(1, descriptorHeaps);

    m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdPathTraceResolve);
    NrdPathTracePrepareConstants resolveConstants = constants;
    resolveConstants.resolveComponents = m_nrdPathTraceResolveComponents;
    m_nrdPathTracePreparePass.ExecuteDenoisedResolve(commandList, m_uploadBuffer, resolveConstants,
        m_nrdPathTraceDenoiser.GetDiffuseOutput(PathTraceNrdIdentifier),
        m_nrdPathTraceDenoiser.GetSpecularOutput(PathTraceNrdIdentifier), m_pathTraceReferencePass.GetOutputTexture(),
        m_sceneWidth, m_sceneHeight);
    m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdPathTraceResolve);

    m_nrdPathTraceDispatchedThisFrame = true;
}

void Renderer::RecordPathTraceSpatial(ID3D12GraphicsCommandList* commandList, const Matrix4& view,
    const Matrix4& projection, const PathTraceDenoiserVisualization& visualization)
{
    // RecordPathTraceTemporal left the G-buffer shader-readable and the presentation an unordered-access view, and
    // the temporal pass left its outputs shader-readable; the transitions below are no-ops that state the contract.
    constexpr D3D12_RESOURCE_STATES shaderRead =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    Texture& diffuse = m_pathTraceTemporalPass.GetDiffuseOutput();
    Texture& specular = m_pathTraceTemporalPass.GetSpecularOutput();
    Texture& moments = m_pathTraceTemporalPass.GetMomentsOutput();
    Texture& presentation = m_pathTraceReferencePass.GetOutputTexture();
    Texture& rawDiffuse = m_pathTraceReferencePass.GetDiffuseTexture();
    Texture& rawSpecular = m_pathTraceReferencePass.GetSpecularTexture();
    diffuse.Transition(commandList, shaderRead);
    rawDiffuse.Transition(commandList, shaderRead);
    rawSpecular.Transition(commandList, shaderRead);
    specular.Transition(commandList, shaderRead);
    moments.Transition(commandList, shaderRead);
    m_gBuffer.GetDepth().Transition(commandList, shaderRead);
    m_gBuffer.GetSurface().Transition(commandList, shaderRead);
    m_gBuffer.GetGeometricNormal().Transition(commandList, shaderRead);
    m_gBuffer.GetMaterial().Transition(commandList, shaderRead);
    presentation.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    // The path tracer wrote this frame's running mean to the presentation texture; order that write first.
    D3D12_RESOURCE_BARRIER presentationBarrier{};
    presentationBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    presentationBarrier.UAV.pResource = presentation.GetResource();
    commandList->ResourceBarrier(1, &presentationBarrier);

    PathTraceSpatialConstants constants{};
    constants.inverseCameraRelativeViewProjection = CameraRelativeInverseViewProjection(view, projection);
    constants.cameraForward[0] = view.m[2][0];
    constants.cameraForward[1] = view.m[2][1];
    constants.cameraForward[2] = view.m[2][2];
    constants.diffuseIndex = diffuse.GetDescriptorIndex();
    constants.specularIndex = specular.GetDescriptorIndex();
    constants.momentsIndex = moments.GetDescriptorIndex();

    // DENOISE.3B: a stable frame filters the extended diffuse history; its length is a plain mean's sample count up to
    // the cap, so the effective count follows it (the moments stay the history's).
    if(m_pathTraceExtendedUsed)
    {
        Texture& extended = m_pathTraceTemporalPass.GetExtendedDiffuse();
        extended.Transition(commandList, shaderRead);
        constants.diffuseIndex = extended.GetDescriptorIndex();
        constants.diffuseMaximumHistory = PathTraceExtendedMaximum;
    }
    constants.depthIndex = m_gBuffer.GetDepth().GetSRVIndex();
    constants.surfaceIndex = m_gBuffer.GetSurface().GetSRVIndex();
    constants.geometricNormalIndex = m_gBuffer.GetGeometricNormal().GetSRVIndex();
    constants.materialIndex = m_gBuffer.GetMaterial().GetSRVIndex();
    constants.outputIndex = presentation.GetUAVIndex();
    constants.visualizationMode = static_cast<std::uint32_t>(visualization.view);
    constants.visualizationSignal = visualization.signal;
    constants.exposureScale = std::exp2(visualization.exposureStops);
    constants.differenceScale = visualization.differenceAmplification;
    constants.uncertaintyFloorLog10 = visualization.uncertaintyFloorLog10;
    constants.rawDiffuseIndex = rawDiffuse.GetDescriptorIndex();
    constants.rawSpecularIndex = rawSpecular.GetDescriptorIndex();

    // RTXPT D.3C.2: the a-trous iterations, for the normal presentation and for the views of the final spatial value
    // (2 and 3); every other view reads temporal inputs only and keeps the 5x5 pass's diagnostic entry point. Without
    // the pipelines or (two iterations) the intermediate, the 5x5 pass runs instead.
    const std::uint32_t iterations = (std::min)(m_pathTraceSpatialIterations, 2u);
    const bool atrousView = visualization.view == PathTraceDenoiserView::Normal ||
        visualization.view == PathTraceDenoiserView::SpatialRadiance ||
        visualization.view == PathTraceDenoiserView::Difference;
    const bool atrous = iterations > 0u && atrousView &&
        m_pathTraceSpatialPass.InitializeAtrous(m_graphicsDevice, m_shaderLibrary) &&
        (iterations < 2u || m_pathTraceSpatialPass.EnsureIntermediate(m_graphicsDevice.GetDevice(),
            m_resourceDescriptorHeap, m_sceneWidth, m_sceneHeight));

    if(atrous)
    {
        m_pathTraceSpatialPass.ExecuteAtrous(commandList, m_uploadBuffer, constants, iterations, m_sceneWidth,
            m_sceneHeight);
        m_pathTraceSpatialIterationsLastFrame = iterations;
        return;
    }

    m_pathTraceSpatialPass.Execute(commandList, m_uploadBuffer, constants, m_sceneWidth, m_sceneHeight);
    m_pathTraceSpatialIterationsLastFrame = 0;
}

// --------------
// Rendering
// --------------

const char* Renderer::GetDisplacementDiagnosticPhase() const
{
    switch (m_pendingDisplacementUpdate.status)
    {
    case DisplacementUpdateStatus::Empty:

        return m_completedDisplacementUpdate.requestRevision != 0 ? "finalized-awaiting-delivery" : "idle";

    case DisplacementUpdateStatus::Prepared:
        return "prepared";

    case DisplacementUpdateStatus::Recording:

        return "recording";
    case DisplacementUpdateStatus::Submitting:
        return "submitting";
    case DisplacementUpdateStatus::Submitted:
        return "submitted";
    case DisplacementUpdateStatus::Finalizing:
        return "finalizing";
    case DisplacementUpdateStatus::Completed:
        return "completed";

    case DisplacementUpdateStatus::Discarded:
        return "discarded";

    case DisplacementUpdateStatus::FailedUncertain:
        return "uncertain";
    }

    return "invalid";
}

Renderer::FrameHitchProbe::FrameHitchProbe(Renderer& renderer, FrameHitchRegion region, bool measure)
{
    if constexpr (kEnableFrameHitchDiagnostics)
    {
        auto& span = renderer.m_frameHitchDiagnostics.current.regions[static_cast<size_t>(region)];

        if (!span)
        {
            span = 0.0;
        }

        // A reached but suppressed phase remains a measured zero, not n/a.

        if (measure)
        {
            m_total = &*span;
            m_start = CpuTiming::Clock::now();
        }
    }
}

Renderer::FrameHitchProbe::~FrameHitchProbe()
{
    if (m_total)
    {
        *m_total += CpuTiming::MillisecondsSince(m_start);
    }
}

void Renderer::RecordFrameHitchRegion(
    FrameHitchRegion region,
    double milliseconds,
    std::uint64_t cameraRevision)
{
    if constexpr (kEnableFrameHitchDiagnostics)
    {
        auto& span = m_frameHitchDiagnostics.current.regions[static_cast<size_t>(region)];
        span = span.value_or(0.0) + milliseconds;
        m_frameHitchDiagnostics.current.cameraLoggingRevision = cameraRevision;
    }
}

void Renderer::BeginFrameHitchDiagnostics(std::uint64_t engineFrameSerial)
{
    if constexpr (kEnableFrameHitchDiagnostics)
    {
        m_commandContext.EnableExecuteCpuTiming(true);
        auto& snapshot = m_frameHitchDiagnostics.current;
        snapshot = {};
        snapshot.engineSerial = engineFrameSerial;
        snapshot.revision = m_pendingDisplacementUpdate.requestRevision != 0

                                ? m_pendingDisplacementUpdate.requestRevision
                                : m_completedDisplacementUpdate.requestRevision;
        snapshot.phaseStart = GetDisplacementDiagnosticPhase();
    }
}

void Renderer::RecordFrameHitchDiagnostics(
    CpuTiming::Clock::time_point frameStart,
    double frameMilliseconds,
    std::optional<FrameRenderResult> outcome)
{
    if constexpr (!kEnableFrameHitchDiagnostics)
    {
        return;
    }

    const auto now = CpuTiming::Clock::now();
    auto& diagnostics = m_frameHitchDiagnostics;

    if (diagnostics.lastReport == CpuTiming::Clock::time_point{})
    {
        diagnostics.lastReport = now;
    }

    auto& snapshot = diagnostics.current;
    snapshot.outcome = outcome;
    snapshot.execution = frameMilliseconds;
    snapshot.phaseEnd = GetDisplacementDiagnosticPhase();

    if (outcome == FrameRenderResult::Rendered)
    {
        snapshot.render = m_cpuFrameTiming; // This Frame() completed this Render.

        if (diagnostics.previousRenderedStart != CpuTiming::Clock::time_point{})
        {
            snapshot.cadence =
                std::chrono::duration<double, std::milli>(frameStart - diagnostics.previousRenderedStart).count();
        }
    }

    diagnostics.CommitFrame(now, frameStart, frameMilliseconds, outcome, m_cpuFrameTiming,
                            kCpuHitchThresholdMilliseconds);
}

void Renderer::ReportFrameHitchDiagnostics(CpuTiming::Clock::time_point now) const
{
    m_frameHitchDiagnostics.Report(now, kCpuHitchThresholdMilliseconds);
}

void Renderer::LogDisplacementWallClockSummary(
    std::uint64_t revision,
    size_t laterSubmissions)
{
    FrameHitchProbe loggingProbe(
        *this,
        FrameHitchRegion::CompletionPhaseLogging,
        !kSuppressDisplacementLifecycleLoggingForDiagnostics);

    if constexpr (kSuppressDisplacementLifecycleLoggingForDiagnostics)
    {
        return;
    }

    const auto& timing = m_displacementWallClock;

    const auto milliseconds = [](CpuTiming::Clock::time_point start, CpuTiming::Clock::time_point end)
    { return std::chrono::duration<double, std::milli>(end - start).count(); };
    const auto sinceAcceptance = [&](CpuTiming::Clock::time_point timestamp)
    { return milliseconds(timing.accepted, timestamp); };

    const double deferredMilliseconds = timing.firstDeferred == CpuTiming::Clock::time_point{}
                                            ? 0.0

                                            : milliseconds(
                                                timing.firstDeferred,
                                                timing.finalized);

    // Offsets share the acceptance origin (0 ms). Submission is CPU call return;
    // completion is first CPU observation. Neither is a GPU execution timestamp.
    Log::Info("Async displacement CPU wall-clock ms, revision " + std::to_string(revision) +
              ": accepted=0, recordStart=" + std::to_string(sinceAcceptance(timing.recordingStart)) +
              ", recordEnd=" + std::to_string(sinceAcceptance(timing.recordingEnd)) +
              ", submitReturn=" + std::to_string(sinceAcceptance(timing.submissionReturned)) + ", originalObserved=" +
              std::to_string(sinceAcceptance(timing.originalCompletionObserved)) + ", firstDeferred=" +
              (timing.firstDeferred == CpuTiming::Clock::time_point{}
                   ? std::string("none")
                   : std::to_string(sinceAcceptance(timing.firstDeferred))) +
              ", finalized=" + std::to_string(sinceAcceptance(timing.finalized)) + "; recordPreparationAndCompute=" +
              std::to_string(milliseconds(timing.recordingStart, timing.computeEnd)) +
              ", recordBLAS_TLAS=" + std::to_string(milliseconds(timing.computeEnd, timing.recordingEnd)) +

              "; deferredInterval=" + std::to_string(deferredMilliseconds) + ", deferredIterations=" +
              std::to_string(m_displacementDeferredFrames) + ", laterSubmissions=" + std::to_string(laterSubmissions) +

              "; slotAcquisitionTotal=" + std::to_string(timing.acquisitionMilliseconds) +

              ", slotFenceWaitTotal=" + std::to_string(timing.fenceWaitMilliseconds) +

              ", slotFenceWaitMax=" + std::to_string(timing.maxFenceWaitMilliseconds) +
              ", acquisitionCalls=" + std::to_string(timing.acquiredFrames) +
              ", blockingSlotWaits=" + std::to_string(timing.blockingSlotWaits) + ".");
}

void Renderer::LogAsyncDisplacementError()
{
    if (kEnableAsyncCameraDisplacementUpdates && !m_displacementTerminalErrorLogged)
    {
        m_displacementTerminalErrorLogged = true;
        Log::Error("Async displacement terminal error; ownership remains fail-closed.");
    }
}

Renderer::DisplacementCompletionStatus Renderer::ProcessDisplacementCompletion()
{
    std::optional<HitchTimingScope> diagnosticCompletion;

    if constexpr (kEnableFrameHitchDiagnostics)
    {
        m_frameHitchDiagnostics.current.completionCalled = true;
        diagnosticCompletion.emplace(m_frameHitchDiagnostics.current.completionMilliseconds);
    }

    auto& pending = m_pendingDisplacementUpdate;
    auto& coverage = m_displacementCoverage;
    const auto fail = [&]()
    {
        m_geometryUpdateFailed = true;
        coverage.failed = true;
        LogAsyncDisplacementError();
        return DisplacementCompletionStatus::Error;
    };

    if (m_activeRecordingGeneration != 0 || m_displacementExitScopeGeneration != 0)
    {
        return fail(); // Never finalize or close admission during a live frame.
    }

    if (pending.status == DisplacementUpdateStatus::Empty)
    {
        if (HasUnresolvedDisplacementUpdate() || m_geometryUpdateFailed)
        {
            return fail();
        }

        return m_completedDisplacementUpdate.requestRevision != 0 ? DisplacementCompletionStatus::Finalized
                                                                  : DisplacementCompletionStatus::NoPendingUpdate;
    }

    if (m_completedDisplacementUpdate.requestRevision != 0)
    {
        return fail(); // Never overwrite an undelivered completion payload.
    }

    if (pending.status == DisplacementUpdateStatus::Prepared)
    {
        if (!ValidatePendingDisplacementReservation() || !ValidateDisplacementHeightmapRegistration())
        {
            return fail();
        }

        return DisplacementCompletionStatus::AwaitingSubmission;
    }

    if (!ValidatePendingDisplacementCoverage() || !ValidateDisplacementHeightmapRegistration() ||
        coverage.current.outcome != DisplacementRecordingOutcome::Submitted ||
        !ValidatePendingDisplacementRetirementCoverage())
    {
        return fail(); // Active, ended, discarded and uncertain frames need exit resolution first.
    }

    // Freeze at the bounded frontier even if the original fence is still
    // pending. Existing submissions can complete without adding another frame.

    if (coverage.submittedCount == coverage.submitted.size())
    {
        coverage.admissionClosed = true;
    }

    const auto observation = ObservePendingDisplacementCompletion();

    if (observation == DisplacementCompletionObservation::Pending)
    {
        return DisplacementCompletionStatus::OriginalSubmissionPending;
    }

    if (observation != DisplacementCompletionObservation::Complete)
    {
        return fail();
    }

    if constexpr (kEnableFrameHitchDiagnostics)
    {
        m_frameHitchDiagnostics.current.revision = pending.requestRevision;
        m_frameHitchDiagnostics.current.completed = true;
    }

    if (!m_displacementCompletionObserved)
    {
        m_displacementWallClock.originalCompletionObserved = CpuTiming::Clock::now();
        m_displacementCompletionObserved = true;
        {
            FrameHitchProbe loggingProbe(
                *this,
                FrameHitchRegion::CompletionPhaseLogging,
                !kSuppressDisplacementLifecycleLoggingForDiagnostics);

            if constexpr (!kSuppressDisplacementLifecycleLoggingForDiagnostics)
            {
                Log::Info("Async displacement original fence completed for revision " +

                          std::to_string(pending.requestRevision) + ".");
            }
        }
    }

    coverage.admissionClosed = true;
    // Close admission while validating/finalizing, not until later fences drain.
    // Invalid or uncertain coverage remains terminal rather than admitting work.
    const size_t laterSubmissions = coverage.submittedCount - 1;
    DisplacementCompletionResult completed{};

    if (!FinalizeCoveredDisplacementUpdate(completed))
    {
        return fail(); // Cleanup succeeded; a remaining finalizer failure is terminal.
    }

    m_displacementWallClock.finalized = CpuTiming::Clock::now();

    if constexpr (kEnableFrameHitchDiagnostics)
    {
        const auto& timing = m_displacementWallClock;
        auto& diagnostics = m_frameHitchDiagnostics;

        diagnostics.current.finalized = true;

        diagnostics.AddCompletedDisplacementSample(
            timing.diagnosticComputeMilliseconds, timing.diagnosticBLASMilliseconds, timing.diagnosticTLASMilliseconds,
            std::chrono::duration<double, std::milli>(timing.originalCompletionObserved - timing.submissionReturned)
                .count(),
            std::chrono::duration<double, std::milli>(timing.finalized - timing.originalCompletionObserved).count());
    }

    completed.acceptedAt = m_displacementWallClock.accepted;
    m_completedDisplacementUpdate = completed;

    LogDisplacementWallClockSummary(completed.requestRevision, laterSubmissions);
    return DisplacementCompletionStatus::Finalized;
}

bool Renderer::RenderUIOnly()
{
    m_dlssActiveLastFrame = false;
    PublishDlssReadout();
    m_referenceRayCounts.Invalidate();
    m_debugUI.SetReferenceRayCounts(m_referenceRayCounts.Get());
    if(m_packagedRuntime || m_resizeFailed || m_applicationWidth == 0 || m_applicationHeight == 0 ||
        m_sceneInitializationAttempt.candidate || !HasPresentationTarget())
    {
        return false;
    }

    // Same allocator/fence and submission association as scene frames. No scene histories,
    // upload regions, thumbnail requests or material publications are touched here.
    RecordingEligibilityScope recordingEligibility{*this};
    const auto slot = m_frameSlot;
    // FG.2: the swap chain's back buffer, or a Frame Generation present composite (acquired before the recording opens, so a
    // stopped present path leaves nothing to abort).
    PresentationTarget presentationTarget;

    if(!AcquirePresentationTarget(presentationTarget))
    {
        return false;
    }

    if(!BeginTrackedRecording(slot))
    {
        return false;
    }

    auto* commands = m_commandContext.GetCommandList();
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = presentationTarget.resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = presentationTarget.idleState;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    commands->ResourceBarrier(1, &barrier);

    const auto target = presentationTarget.rtv;
    constexpr float background[]{0.035f, 0.04f, 0.05f, 1.0f};
    commands->ClearRenderTargetView(target, background, 0, nullptr);
    commands->OMSetRenderTargets(1, &target, FALSE, nullptr);
    const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(m_applicationWidth),
        static_cast<float>(m_applicationHeight), 0, 1};
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(m_applicationWidth), static_cast<LONG>(m_applicationHeight)};
    commands->RSSetViewports(1, &viewport);
    commands->RSSetScissorRects(1, &scissor);
    ID3D12DescriptorHeap* heaps[]{m_resourceDescriptorHeap.GetHeap()};
    commands->SetDescriptorHeaps(1, heaps);
    m_debugUI.EndFrame(commands);

    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = presentationTarget.idleState;
    commands->ResourceBarrier(1, &barrier);

    // Submission failure may follow execution. Keep all owners alive and let the caller
    // fail closed; never retry/reset on an assumed unsubmitted list.
    if(!EndTrackedRecording() || !ExecuteTrackedRecording(slot))
    {
        return false;
    }

    return PresentTarget(presentationTarget);
}

Renderer::FrameRenderResult Renderer::Render(
    const Scene& scene,
    const SceneViewSettings& view,
    const RendererOptions& requestedOptions)
{
    // ECS phase 9 (9h-3): the scene's view settings (were Scene's), for this call.
    struct FrameViewScope
    {
        const SceneViewSettings*& slot;

        ~FrameViewScope()
        {
            slot = nullptr;
        }
    } frameViewScope{m_frameViewSettings};
    m_frameViewSettings = &view;

    // FG.2/FG.3: switches the Frame Generation present path between frames, before anything records, when the Frame
    // Generation request (or the ENGINE_FG_PRESENT_TEST diagnostics) changed.
    ApplyFramePresentationRequest();

    // M0c.5 Stage 5.3: an Editor frame requesting AIR, its views, mist or haze prepares them first (between frames: nothing is
    // recording yet). Until they are ready the frame records without those requests, so the previous presentation (no AIR) stays;
    // before the first lit frame it also stays unlit (RecordRenderFrame), so no frame is lit without its volumetrics.
    std::optional<RendererOptions> withheldOptions;
    m_volumetricHoldThisFrame = false;

    if(!m_packagedRuntime && RequestsVolumetrics(requestedOptions) && !PrepareVolumetrics())
    {
        m_volumetricHoldThisFrame = m_volumetricState == VolumetricState::Preparing && !m_litFramePresented;
        withheldOptions = requestedOptions;
        withheldOptions->air.reset();
        withheldOptions->airMist.reset();
        withheldOptions->airCells.reset();
        withheldOptions->airTemperature.reset();
        withheldOptions->airDivergence.reset();
        withheldOptions->airVisualization.reset();
    }

    const RendererOptions& options = withheldOptions ? *withheldOptions : requestedOptions;
    // M0c.5 Stage 5.5: a finished NGX initialization is adopted here, between frames, without waiting.
    PollDlssBackend();
    // RR.1A: a pending NGX restart (an evaluation was discarded) runs here, before this frame's recording opens.
    RecoverNgxIfRequired();
    m_referenceRayCounts.StartFrame();
    struct RayCountFrameScope
    {
        ReferenceRayCounts& counts;
        DebugUI& ui;
        Renderer& renderer;
        ~RayCountFrameScope()
        {
            counts.FinishFrame();
            ui.SetReferenceRayCounts(counts.Get());
            if(!renderer.m_dlssFrameSubmitted) renderer.m_dlssActiveLastFrame = false;
            renderer.PublishDlssReadout();
        }
    } rayCountFrameScope{m_referenceRayCounts, m_debugUI, *this};
    m_dlssActiveLastFrame = false;
    m_dlssFrameSubmitted = false;
    // M0c.5 Stage 5.6: the DXR preparation report is not reset here. It is reset where the frame's preparation begins
    // (SelectPresentedConfiguration), so what that preparation recorded (M0c.4 polls the workers there, before this call)
    // reaches DxrPreparationTasks::Update together with what this frame's gates record.

    TransitionTiming::Scope er1Scope("Frame Render", 0.0);
    PollPreparedTextureUploads();
    m_textureThumbnails.SetCompletedFence(m_commandContext.GetCompletedFenceValue());

    if(m_materialPreviewRenderer.IsQuarantined())
    {
        return FrameRenderResult::Error;
    }
    // Retain the latest snapshot even if scene admission defers this frame.
    m_materialPreviewRenderer.SetRequest(options.materialPreview);

    if(m_resizeFailed || m_applicationWidth == 0 || m_applicationHeight == 0)
    {
        return FrameRenderResult::Error;
    }

    if(!m_rayTracingScene.ValidateMaterialBindings(scene))
    {
        Log::Error("Scene material-slot bindings changed without a checked scene-resource rebuild.");
        return FrameRenderResult::Error;
    }

    if (m_sceneInitializationAttempt.candidate)
    {
        return FrameRenderResult::Error;
    }

    std::optional<FrameHitchProbe> admissionProbe;

    if constexpr (kEnableFrameHitchDiagnostics)
    {
        admissionProbe.emplace(*this, FrameHitchRegion::Admission);
    }

    if (kEnableFrameIntegratedDisplacement)
    {
        const auto completion = ProcessDisplacementCompletion();

        if (completion == DisplacementCompletionStatus::Error)
        {
            return FrameRenderResult::Error;
        }

        if (completion == DisplacementCompletionStatus::LaterCoveragePending ||
            (completion == DisplacementCompletionStatus::OriginalSubmissionPending &&
             m_displacementCoverage.admissionClosed))
        {
            // No Begin/reset, upload writes, submission or Present on deferral.
            m_hasPreviousRenderExecute = false;
            m_cpuFrameTiming = {};

            if (m_displacementDeferredFrames != UINT64_MAX)
            {
                ++m_displacementDeferredFrames;
            }

            if (m_displacementDeferredFrames == 1)
            {
                m_displacementWallClock.firstDeferred = CpuTiming::Clock::now();

                Log::Info("Async displacement frame admission deferred until covered submissions complete.");
            }

            return FrameRenderResult::Deferred;
        }
    }

    admissionProbe.reset();
    // S0.5: a fully prepared environment replaces the published one before this frame reads it.
    PublishPreparedEnvironment();
    // Physical sky S1: likewise a bake submitted by an earlier frame; then this frame's ActiveEnvironment(). S4: an HDRI sky's
    // preparation is adopted first, and its request resolves once the sky publishes it.
    UpdateSkyHdri();
    m_skyAtmosphere.PublishSubmittedBake();
    ResolveSkyHdriPublication();
    SelectFrameEnvironment(options);
    CollectGeometryUploadRetirements();
    CollectBLASMemory();
    CollectTextureMemory();

    if (!RecordRenderFrame(scene, options))
    {
        // A failed result can follow GPU execution: never continue a running mean whose last
        // iteration may or may not have been written.
        m_pathTraceResetPending = true;
        m_pathTracePendingSamples = 0;
        InvalidatePreviousGBufferHistory();
        m_rtxdiResources.InvalidateHistory();

        if(m_injectedFrameFailureForTesting)
        {
            // R.1 harness: the injected displacement failure; Deferred only when the exit scope confirmed the discard.
            m_injectedFrameFailureForTesting = false;

            if(m_commandRecordingGeneration == 0)
            {
                ++m_abortedFramesForTesting;
                return FrameRenderResult::Deferred;
            }
        }

        if(m_abortedFrameForTesting)
        {
            // The M4.3.5 harness's discarded frame: same resets as a failure, nothing executed or presented.
            m_abortedFrameForTesting = false;
            ++m_abortedFramesForTesting;
            return FrameRenderResult::Deferred;
        }

        LogAsyncDisplacementError();
        return FrameRenderResult::Error;
    }

    m_pathTraceStatus.accumulatedSamples += m_pathTracePendingSamples;
    m_pathTracePendingSamples = 0;
    m_pathTraceStatus.activeLastFrame = m_pathTraceRenderedLastFrame;

    return FrameRenderResult::Rendered;
}

RenderView Renderer::DefaultFlyRenderView(const Camera& camera)
{
    RenderView view;
    view.identity = {RenderViewSource::EditorFly};
    view.view = camera.GetViewMatrix();
    view.projection = camera.GetProjectionMatrix();
    view.position = camera.GetPosition();
    view.verticalFov = camera.GetVerticalFov();
    view.nearPlane = camera.GetNearPlane();
    view.farPlane = camera.GetFarPlane();
    view.aspectRatio = camera.GetAspectRatio();
    return view;
}

CameraConstants Renderer::BuildFrameCameraConstants(
    const Matrix4& currentView,
    const Matrix4& currentViewProjection,
    const Matrix4& previousView,
    const Matrix4& previousViewProjection,
    bool hasPreviousViewProjection)
{
    CameraConstants cameraConstants{};
    cameraConstants.viewProjection = currentViewProjection;
    cameraConstants.previousViewProjection =
        hasPreviousViewProjection ? previousViewProjection : currentViewProjection;
    cameraConstants.view = currentView;
    cameraConstants.previousView = hasPreviousViewProjection ? previousView : currentView;
    return cameraConstants;
}

void Renderer::RecordSceneSelectionMask(
    ID3D12GraphicsCommandList* commandList,
    const Scene& scene,
    const RendererOptions& options,
    D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress)
{
    // BeginTrackedRecording acquired this slot; End has not invalidated it yet.
    const unsigned int frameSlot = m_activeRecordingSlot;

    m_gpuTimestampProfiler.BeginRegion(commandList, frameSlot, GpuTimestampProfiler::Region::SelectionMask);

    m_selectionMask.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);

    const float maskClearColor[] = {0.0f, 0.0f, 0.0f, 1.0f};
    commandList->ClearRenderTargetView(m_selectionMask.GetRTV(), maskClearColor, 0, nullptr);

    const RenderSlotView slots(scene);

    const size_t selectionCount = options.selectedObjects.empty() ? 1 : options.selectedObjects.size();
    for (size_t selection = 0; selection < selectionCount; ++selection)
    {
        const auto index = options.selectedObjects.empty() ? options.selectedObject : options.selectedObjects[selection];
        if (index >= slots.Count())
        {
            continue;
        }

        if (slots.GetMesh(index))
        {
            DepthBuffer& depth = m_gBuffer.GetDepth();

            depth.Transition(commandList, D3D12_RESOURCE_STATE_DEPTH_READ);

            const D3D12_CPU_DESCRIPTOR_HANDLE maskRTV = m_selectionMask.GetRTV();
            const D3D12_CPU_DESCRIPTOR_HANDLE depthDSV = depth.GetReadOnlyDSV();

            commandList->OMSetRenderTargets(1, &maskRTV, FALSE, &depthDSV);

            DrawSelectionMask(commandList, slots, index, cameraConstantsAddress);
        }
    }

    m_selectionMask.Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    m_gpuTimestampProfiler.EndRegion(commandList, frameSlot, GpuTimestampProfiler::Region::SelectionMask);
}

bool Renderer::RecordAmbientOcclusionPasses(
    ID3D12GraphicsCommandList* commandList,
    unsigned int frameSlot,
    const AOConstants& constants,
    const ShadowConstants& shadowConstants,
    unsigned int width,
    unsigned int height)
{
    // Preserve upload failure before any AO history reset or radius mutation.
    const D3D12_GPU_VIRTUAL_ADDRESS aoConstantsAddress =
        m_uploadBuffer.Allocate(&constants, sizeof(AOConstants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if (aoConstantsAddress == 0)
    {
        Log::Error("Failed to allocate ray traced AO constants.");
        return false;
    }

    if (!m_aoExecutedLastFrame || m_previousAORadius != constants.maxDistance)
    {
        m_legacyLighting.aoTemporalPass.ResetHistory();
    }

    m_previousAORadius = constants.maxDistance;

    m_gpuTimestampProfiler.BeginRegion(commandList, frameSlot, GpuTimestampProfiler::Region::RayTracedAO);
    m_legacyLighting.rayTracedAOPass.Execute(m_commandContext.GetRayTracingCommandList(), m_resourceDescriptorHeap,
                              m_rayTracingScene, aoConstantsAddress, width, height);
    m_gpuTimestampProfiler.EndRegion(commandList, frameSlot, GpuTimestampProfiler::Region::RayTracedAO);

    m_gpuTimestampProfiler.BeginRegion(commandList, frameSlot, GpuTimestampProfiler::Region::AOTemporal);
    m_legacyLighting.aoTemporalPass.Execute(commandList, m_legacyLighting.rayTracedAOPass.GetRawAOTexture(), m_gBuffer, m_uploadBuffer,
                             constants.inverseViewProjection, shadowConstants.previousViewProjection,
                             shadowConstants.previousInverseViewProjection, width, height);
    m_gpuTimestampProfiler.EndRegion(commandList, frameSlot, GpuTimestampProfiler::Region::AOTemporal);

    m_gpuTimestampProfiler.BeginRegion(commandList, frameSlot, GpuTimestampProfiler::Region::AODenoise);
    m_legacyLighting.aoDenoisePass.Execute(commandList, m_legacyLighting.aoTemporalPass.GetAccumulatedAOTexture(), m_gBuffer, m_uploadBuffer,
                            constants.inverseViewProjection, width, height);
    m_gpuTimestampProfiler.EndRegion(commandList, frameSlot, GpuTimestampProfiler::Region::AODenoise);

    m_legacyLighting.aoResolvePass.Execute(commandList, m_legacyLighting.aoDenoisePass.GetFilteredAOTexture(), m_gBuffer.GetDepth(),
                            m_gBuffer.GetSurface(), m_uploadBuffer, m_sceneWidth, m_sceneHeight);

    return true;
}

Renderer::PathTraceWorkloadModel Renderer::EstimatePathTraceWorkload(const PathTraceWorkloadInputs& inputs) noexcept
{
    // Exhaustive next-event estimation shades every table Light at every path vertex (M4 replaces it with sampling). Cost
    // model, calibrated on M3's production timings (1080p, one sample per frame, depth 3: 92.5 ms of indirect light at 1,024
    // Lights over two indirect vertices): about 0.022 ms per Light, per megapixel, per sample and vertex. Every vertex is
    // counted, which overestimates the ReSTIR DI mode (its first vertex samples). This is an estimate, not a guarantee: it
    // ignores geometry, ranges and occlusion, and other workloads can still be slow.
    constexpr double MillisecondsPerLightMegapixelVertex = 0.022;
    const double megapixels = static_cast<double>(inputs.width) * static_cast<double>(inputs.height) / 1.0e6;
    const double vertices = static_cast<double>((std::max)(inputs.maxPathDepth, 1u));
    const double samples = static_cast<double>((std::max)(inputs.samplesPerFrame, 1u));
    PathTraceWorkloadModel model;
    model.exhaustiveImageMilliseconds = static_cast<double>(inputs.tableLights) * megapixels * samples * vertices *
        MillisecondsPerLightMegapixelVertex;
    model.imageMilliseconds = model.exhaustiveImageMilliseconds;
    model.totalMilliseconds = model.exhaustiveImageMilliseconds;

    // M4.2C estimator-aware model, only with the experimental sampled-NEE permutations (production keeps the model above).
    // Each part is priced by what it will run: sampled NEE costs a bounded amount per vertex (K candidates, the directional
    // lights and one shadow ray), exhaustive NEE grows with every light, and so does SHARC training's exhaustive selection
    // (which the production model never counted). Sampling is trusted only for a table whose structures are already
    // built and published: the first frame of a new table runs exhaustively, so it is priced so. Calibration (RTX 4080,
    // Debug; Documentation/Rendering/Scalable_Light_Sampling_M4_2C_Unified_Completion.md): the worst measured sampled cost
    // per megapixel and vertex with 50% margin, and the exhaustive training cost per light at 8,192 lights (where the light
    // loop dominates), which overestimates smaller scenes.
    if(!inputs.estimatorAware)
    {
        return model;
    }

    constexpr double SampledMillisecondsPerMegapixelVertex = 2.0;
    constexpr double SampledMillisecondsPerCandidateMegapixelVertex = 0.5;
    constexpr double TrainingMillisecondsPerLightMegapixelVertex = 0.052;
    constexpr double SampledTrainingMillisecondsPerMegapixelVertex = 40.0;
    const bool aboveThreshold = inputs.tableLights > inputs.threshold;
    model.estimatorAware = true;
    model.sampledImage = inputs.sampledRequested && aboveThreshold && inputs.structuresReady && inputs.rayQueryActive;
    model.sampledTraining = inputs.trainingSampledRequested && aboveThreshold && inputs.structuresReady;
    const double candidates = static_cast<double>(std::clamp(inputs.candidates, 2u, 8u)) +
        (inputs.structuresReady ? static_cast<double>(inputs.directionalLights) : 0.0);

    if(model.sampledImage)
    {
        model.imageMilliseconds = megapixels * samples * vertices *
            (SampledMillisecondsPerMegapixelVertex + SampledMillisecondsPerCandidateMegapixelVertex * candidates);
    }

    if(inputs.sharcEnabled)
    {
        const double tile = static_cast<double>((std::max)(inputs.trainingTile, 1u));
        const double trainingMegapixels = megapixels / (tile * tile);
        const double trainingVertices = static_cast<double>((std::max)(inputs.maxPathDepth, inputs.trainingMaxDepth));
        model.exhaustiveTrainingMilliseconds = static_cast<double>(inputs.tableLights) * trainingMegapixels *
            trainingVertices * TrainingMillisecondsPerLightMegapixelVertex;
        model.trainingMilliseconds = model.sampledTraining ?
            trainingMegapixels * trainingVertices * SampledTrainingMillisecondsPerMegapixelVertex :
            model.exhaustiveTrainingMilliseconds;
    }

    model.totalMilliseconds = model.imageMilliseconds + model.trainingMilliseconds;
    return model;
}

bool Renderer::IsPathTraceWorkloadSafe(std::uint32_t tableLights, const PathTraceReferenceSettings& settings,
    const SharcSettings& sharc, std::string& failure)
{
    constexpr double GuardMilliseconds = PathTraceWorkloadGuardMilliseconds;
    constexpr double ReleaseMilliseconds = PathTraceWorkloadReleaseMilliseconds;
    PathTraceWorkloadInputs inputs;
    inputs.tableLights = tableLights;
    inputs.width = m_sceneWidth;
    inputs.height = m_sceneHeight;
    inputs.samplesPerFrame = settings.samplesPerFrame;
    inputs.maxPathDepth = settings.maxPathDepth;
    inputs.estimatorAware = m_sampledNeeReport.librariesRequested;
    inputs.sampledRequested = m_sampledNeeSettings.sampled;
    inputs.trainingSampledRequested = m_sampledNeeSettings.trainingSampled;
    inputs.threshold = m_sampledNeeSettings.threshold;
    inputs.candidates = m_sampledNeeSettings.candidates;
    inputs.structuresReady = SampledLightStructuresTrusted(m_lightSamplingReport.available,
        m_lightSamplingPublishedLightCount, tableLights);
    inputs.directionalLights = inputs.structuresReady ? m_lightSamplingReport.statistics.directionalLights : 0u;
    inputs.rayQueryActive = m_pathTraceReferencePass.IsSecondaryShadowRayQueryActive();
    inputs.sharcEnabled = sharc.enabled;
    inputs.trainingTile = sharc.trainingTile;
    inputs.trainingMaxDepth = m_sharcNvidiaTrainingMaxDepthForTesting;
    m_pathTraceWorkloadModel = EstimatePathTraceWorkload(inputs);
    m_pathTraceWorkloadModel.recordingGeneration = m_commandRecordingGeneration;
    const double estimate = m_pathTraceWorkloadModel.totalMilliseconds;
    const bool guarded = m_pathTraceWorkloadGuarded ? estimate >= ReleaseMilliseconds : estimate > GuardMilliseconds;

    if(guarded != m_pathTraceWorkloadGuarded)
    {
        m_pathTraceWorkloadGuarded = guarded;
        ++m_pathTraceWorkloadGuardChanges;

        if(guarded)
        {
            // Which estimator the estimate priced, and (estimator-aware runs) which condition kept sampling untrusted.
            std::string pricing = m_pathTraceWorkloadModel.sampledImage ? "sampled light sampling" :
                "exhaustive light sampling";

            if(inputs.estimatorAware && inputs.sampledRequested && !m_pathTraceWorkloadModel.sampledImage)
            {
                pricing += std::string(" (sampled not trusted: structures ") + (inputs.structuresReady ? "ready" : "not ready") +
                    ", RayQuery visibility " + (inputs.rayQueryActive ? "active" : "inactive") + ", " +
                    std::to_string(tableLights) + " Lights against threshold " + std::to_string(inputs.threshold) + ")";
            }

            Log::Error("Path Tracing paused for this workload, rendering Legacy: " + std::to_string(tableLights) +
                " Lights at " + std::to_string(m_sceneWidth) + "x" + std::to_string(m_sceneHeight) + ", " +
                std::to_string(settings.samplesPerFrame) + " samples per frame and depth " +
                std::to_string(settings.maxPathDepth) + " are estimated at " + std::to_string(static_cast<int>(estimate)) +
                " ms per frame of " + pricing + " (guard " + std::to_string(static_cast<int>(GuardMilliseconds)) +
                " ms). Every Light is kept; Path Tracing resumes when the estimate falls below " +
                std::to_string(static_cast<int>(ReleaseMilliseconds)) + " ms.");
        }
        else
        {
            Log::Info("Path Tracing workload is within its guard again (" + std::to_string(tableLights) + " Lights, estimated " +
                std::to_string(static_cast<int>(estimate)) + " ms); Path Tracing resumes.");
        }
    }

    m_pathTraceWorkloadEstimateMilliseconds = estimate;

    if(guarded)
    {
        failure = std::string("Path Tracing paused: the estimated ") +
            (m_pathTraceWorkloadModel.sampledImage ? "sampled" : "exhaustive") + " light work (" +
            std::to_string(static_cast<int>(estimate)) +
            " ms per frame for " + std::to_string(tableLights) + " Lights) could approach the GPU timeout; rendering Legacy.";
        return false;
    }

    return true;
}

std::shared_ptr<const FrameLighting> Renderer::AcquireFrameLighting(const DirectionalLight& legacySun,
    const SceneLightingSnapshot* snapshot, const SceneLightingSettings& proceduralSettings, std::uint64_t& revision,
    const SunAtmosphere* atmosphere)
{
    const auto sameAtmosphere = [&]()
    {
        if(!atmosphere || !m_frameLightingCacheAtmosphere)
        {
            return !atmosphere && !m_frameLightingCacheAtmosphere;
        }

        return atmosphere->settings == m_frameLightingCacheAtmosphere->settings &&
            std::abs(atmosphere->cameraAltitudeMeters - m_frameLightingCacheAtmosphere->cameraAltitudeMeters) <=
            SunAltitudeTolerance;
    };

    const auto sameSun = [](const DirectionalLight& left, const DirectionalLight& right)
    {
        return std::memcmp(&left.direction, &right.direction, sizeof(Vector3)) == 0 &&
            std::memcmp(&left.color, &right.color, sizeof(Vector3)) == 0 &&
            std::memcmp(&left.intensity, &right.intensity, sizeof(float)) == 0 &&
            std::memcmp(&left.angularRadius, &right.angularRadius, sizeof(float)) == 0;
    };

    revision = snapshot ? snapshot->revision : 0;
    const bool reusable = revision != 0 && m_frameLightingCache && m_frameLightingCacheRevision == revision &&
        sameSun(m_frameLightingCacheSun, legacySun) && m_frameLightingCacheSettings == proceduralSettings && sameAtmosphere();

    if(reusable)
    {
#ifndef NDEBUG
        // M3.5 diagnostic (ENGINE_DIAG_LIGHT_PUBLICATION_VERIFY): a reused frame lighting must equal a fresh build.
        static const bool verify = std::getenv("ENGINE_DIAG_LIGHT_PUBLICATION_VERIFY") != nullptr;

        if(verify)
        {
            FrameLighting fresh;
            const bool same = BuildFrameLighting(legacySun, snapshot, fresh, nullptr, &proceduralSettings,
                m_frameLightingCacheAtmosphere ? &*m_frameLightingCacheAtmosphere : nullptr) &&
                fresh.table == m_frameLightingCache->table && fresh.tableLightIDs == m_frameLightingCache->tableLightIDs &&
                sameSun(fresh.sun, m_frameLightingCache->sun) && fresh.sunObjectID == m_frameLightingCache->sunObjectID;
            ++m_frameLightingVerifications;

            if(!same)
            {
                ++m_frameLightingMismatches;
                Log::Error("Light publication verification: the reused frame lighting (revision " + std::to_string(revision) +
                    ") differs from a fresh build.");
            }
        }
#endif

        return m_frameLightingCache;
    }

    // ECS phase 6 light extract: a snapshot patched from the cached one (only Point and Spot Lights moved) repacks only those
    // records; the Debug compare checks the result against a whole build.
    if(LightExtractionEnabled() && snapshot && snapshot->patchedFrom != 0 && m_frameLightingCache &&
        m_frameLightingCacheRevision == snapshot->patchedFrom &&
        sameSun(m_frameLightingCacheSun, legacySun) && m_frameLightingCacheSettings == proceduralSettings && sameAtmosphere())
    {
        auto patched = std::make_shared<FrameLighting>();

        if(PatchFrameLighting(*m_frameLightingCache, *snapshot, *patched))
        {
#ifndef NDEBUG
            if(SceneEcsShadow::CheckEnabled())
            {
                FrameLighting fresh;
                const bool same = BuildFrameLighting(legacySun, snapshot, fresh, nullptr, &proceduralSettings, atmosphere) &&
                    fresh.table == patched->table && fresh.tableLightIDs == patched->tableLightIDs &&
                    fresh.sunObjectID == patched->sunObjectID;

                if(!same)
                {
                    SceneEcsShadow::ReportFailure("light extract", "the patched frame lighting differs from a whole build");
                }
            }
#endif

            m_frameLightingCache = patched;
            m_frameLightingCacheRevision = revision;
            return patched;
        }
    }

    auto built = std::make_shared<FrameLighting>();
    std::string lightingError;

    if(!BuildFrameLighting(legacySun, snapshot, *built, &lightingError, &proceduralSettings, atmosphere))
    {
        // Nothing unconverted may reach the GPU: a rejected frame is lit by nothing.
        Log::Error("Scene lighting rejected for this frame: " + lightingError);
        *built = FrameLighting{};
        built->sun = legacySun;
        built->sun.intensity = 0.0f;
        built->sun.color = {0.0f, 0.0f, 0.0f};
        revision = 0;
    }

    built->identity = NextFrameLightingIdentity();

    if(revision != 0)
    {
        m_frameLightingCache = built;
        m_frameLightingCacheRevision = revision;
        m_frameLightingCacheSun = legacySun;
        m_frameLightingCacheSettings = proceduralSettings;
        m_frameLightingCacheAtmosphere = atmosphere ? std::optional<SunAtmosphere>(*atmosphere) : std::nullopt;
    }
    else
    {
        m_frameLightingCache.reset();
    }

    return built;
}

D3D12_GPU_VIRTUAL_ADDRESS Renderer::RecordLightSampling(ID3D12GraphicsCommandList* commandList,
    const FrameLighting& lighting, std::uint64_t lightingRevision, bool regirFrame, bool restirPtFrame)
{
    m_lightSamplingReport.enabled = m_lightSamplingEnabled || restirPtFrame;
    m_lightSamplingReport.available = false;
    // World-level noise fix: the previous frame's structures, to tell whether this frame's camera weighting differs.
    const std::shared_ptr<LightSamplingData> previousFrameData = std::move(m_frameLightSamplingData);
    m_frameLightSamplingData.reset();

    // M4.3.5: with ReGIR the only consumer, nothing is built (or published) on frames that do not use it. M5.1:
    // configuration B's light tiles always need it.
    if(!restirPtFrame && (!m_lightSamplingEnabled || (!m_lightSamplingAlways && !regirFrame)))
    {
        return 0;
    }

    // M4.1.1: a completed background rebuild was built from an older table; brought up to date incrementally, it replaces
    // the structures (binning the lights incremental updates moved to the wide pool). If it cannot be, it is discarded.
    // M4.2C: it is also discarded when, brought up to date, it holds at least as many wide-pool (Dynamic) lights as the
    // current structures: lights that kept moving since its snapshot are demoted again by that update, so adopting it would
    // re-bin nothing and only replace the data (a whole-buffer upload). Either structure samples the current table exactly,
    // so discarding never affects correctness, only which lights are binned.
    if(m_lightSamplingRebuild.valid() &&
        m_lightSamplingRebuild.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
    {
        std::shared_ptr<LightSamplingData> rebuilt = m_lightSamplingRebuild.get();
        std::vector<LightSamplingDirtyRange> unusedRanges;
        const bool sameLights = m_lightSamplingRebuildTable.lights.size() == m_lightSamplingCacheTable.lights.size() &&
            std::memcmp(m_lightSamplingRebuildTable.lights.data(), m_lightSamplingCacheTable.lights.data(),
            m_lightSamplingCacheTable.lights.size() * sizeof(GPULight)) == 0;
        const bool current = rebuilt && m_lightSamplingCache && m_lightSamplingCacheRevision != 0 &&
            (sameLights || UpdateLightSamplingIncremental(m_lightSamplingCacheTable, m_lightSamplingRebuildTable,
            m_lightSamplingSettings, *rebuilt, unusedRanges));
        const bool bins = current && rebuilt->statistics.dynamicLights < m_lightSamplingCache->statistics.dynamicLights;

        if(bins)
        {
            m_lightSamplingCache = std::move(rebuilt);
            ++m_lightSamplingPublication;
            ++m_lightSamplingReport.rebuildsAdopted;
        }
        else
        {
            ++m_lightSamplingReport.rebuildsDiscarded;
        }

        m_lightSamplingRebuildTable = {};
    }

    // Built for a new revision: in place when the change allows it (M4.1.1), else in full. Revision 0 (content not
    // identified) always builds in full and is never kept.
    std::shared_ptr<LightSamplingData> data = m_lightSamplingCache;
    std::vector<LightSamplingDirtyRange> dirty;
    bool incremental = false;
    const std::uint64_t basePublication = m_lightSamplingPublication;
    const bool revisionChanged = lightingRevision == 0 || !data || m_lightSamplingCacheRevision != lightingRevision;

    if(lightingRevision == 0 || !data || m_lightSamplingCacheRevision != lightingRevision)
    {
        incremental = lightingRevision != 0 && data && m_lightSamplingCacheRevision != 0 &&
            UpdateLightSamplingIncremental(lighting.table, m_lightSamplingCacheTable, m_lightSamplingSettings, *data, dirty);

        if(incremental)
        {
            ++m_lightSamplingReport.incrementalUpdates;
            m_lightSamplingReport.lastIncrementalMilliseconds = data->statistics.incrementalMilliseconds;
            m_lightSamplingReport.maximumIncrementalMilliseconds = (std::max)(
                m_lightSamplingReport.maximumIncrementalMilliseconds, data->statistics.incrementalMilliseconds);
        }
        else
        {
            auto built = std::make_shared<LightSamplingData>();
            std::string error;
            const auto started = std::chrono::steady_clock::now();
            const bool success = BuildLightSamplingData(lighting.table, m_lightSamplingSettings, *built, &error);
            const double milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                started).count();
            ++m_lightSamplingReport.builds;
            m_lightSamplingReport.lastBuildMilliseconds = milliseconds;
            m_lightSamplingReport.maximumBuildMilliseconds = (std::max)(m_lightSamplingReport.maximumBuildMilliseconds,
                milliseconds);

            if(!success)
            {
                ++m_lightSamplingReport.failures;
                Log::Error("Light sampling could not be built for this frame: " + error);
                m_lightSamplingCache.reset();
                m_lightSamplingCacheRevision = 0;
                return 0;
            }

            static const bool logBuilds = std::getenv("ENGINE_LIGHT_SAMPLING_STATS") != nullptr;

            if(logBuilds || built->statistics.budgetForcedDemotion)
            {
                Log::Info("Light sampling build (revision " + std::to_string(lightingRevision) + ", " +
                    std::to_string(milliseconds) + " ms): " + DescribeLightSamplingStatistics(*built));
            }

            data = built;
        }

        ++m_lightSamplingPublication;
        m_lightSamplingCache = lightingRevision != 0 ? data : nullptr;
        m_lightSamplingCacheRevision = lightingRevision;
        m_lightSamplingCacheTable = lightingRevision != 0 ? lighting.table : SceneLightTable{};
    }

    // World-level noise fix: the camera-weighted global distribution (LightSamplingSettings::cameraWeighting), in place.
    // A full build this frame is copied whole; otherwise the rewritten words go out as a patch over the previous
    // publication (merged with this frame's incremental ranges).
    {
        // The frame's view (RenderView rows: right, up, forward; Matrix4::Perspective for the field of view and far plane).
        LightSamplingCameraView cameraView;
        const Matrix4& view = m_recordedView;
        const Matrix4& projection = m_recordedProjection;

        for(int axis = 0; axis < 3; ++axis)
        {
            cameraView.position[axis] = m_frameCameraPosition[axis];
            cameraView.right[axis] = view.m[0][axis];
            cameraView.up[axis] = view.m[1][axis];
            cameraView.forward[axis] = view.m[2][axis];
        }

        if(projection.m[1][1] > 0.0f && projection.m[0][0] > 0.0f)
        {
            cameraView.verticalFov = 2.0f * std::atan(1.0f / projection.m[1][1]);
            cameraView.aspectRatio = projection.m[1][1] / projection.m[0][0];
            const float nearPlane = projection.m[2][2] != 0.0f ? -projection.m[2][3] / projection.m[2][2] : 0.0f;
            const float farPlane = projection.m[2][2] != 1.0f ? projection.m[2][2] * nearPlane / (projection.m[2][2] - 1.0f) :
                0.0f;
            cameraView.farPlane = std::isfinite(farPlane) && farPlane > nearPlane ? farPlane : 0.0f;
        }

        const LightSamplingCameraUpdate cameraUpdate = UpdateLightSamplingCameraWeighting(lighting.table,
            m_lightSamplingSettings, cameraView, *data, dirty);

        if(cameraUpdate.rewritten)
        {
            if(!revisionChanged)
            {
                incremental = true;
                ++m_lightSamplingPublication;
            }

            // ReSTIR PT stores 1 / p_1 of a sample's own frame (rcRadiance): with temporal reuse, a changed weighting drops
            // history like a global lighting discontinuity. Only a classification that differs from the previous frame's
            // counts: a full build that reapplies the same classification changes no probability.
            const std::shared_ptr<LightSamplingData>& previous = previousFrameData;
            bool weightsChanged = previous.get() == data.get();

            if(!weightsChanged)
            {
                const auto reachOf = [](const LightSamplingData* source, std::uint32_t light) -> std::uint8_t
                {
                    return source && source->cameraWeighting.applied && light < source->cameraWeighting.reach.size() ?
                        source->cameraWeighting.reach[light] : 1;
                };

                for(std::uint32_t light = 0; light < lighting.table.lightCount && !weightsChanged; ++light)
                {
                    weightsChanged = reachOf(previous.get(), light) != reachOf(data.get(), light);
                }
            }

                    if(weightsChanged)
            {
                Log::Info("Light sampling camera weighting: " + std::to_string(cameraUpdate.farLights) + " of " +
                    std::to_string(data->incremental.globalMembers.size()) + " global lights far, " +
                    std::to_string(cameraUpdate.changedLights) + " reclassified, " +
                    std::to_string(cameraUpdate.milliseconds) + " ms.");
            }
        }
    }

    // M4.1.1: while lights sit in the wide pool after incremental updates, rebuild in full on a worker (one at a time).
    // M4.2C: only when it can bin something: the lighting did not change this frame (every Dynamic light has settled), or
    // some Dynamic light did not move in the latest update. Lights that move every frame start no rebuild, so continuous
    // movement does not rebuild (and replace the data) every frame; a light that stops is binned within a few frames.
    const bool lightingChanged = revisionChanged;
    const bool settledLights = data && (!lightingChanged || data->statistics.settledDynamicLights != 0);

    if(lightingRevision != 0 && data && data->statistics.dynamicLights != 0 && settledLights &&
        !m_lightSamplingRebuild.valid())
    {
        ++m_lightSamplingReport.rebuildsLaunched;
        m_lightSamplingRebuildTable = m_lightSamplingCacheTable;
        m_lightSamplingRebuild = std::async(std::launch::async,
            [table = m_lightSamplingRebuildTable, settings = m_lightSamplingSettings]() -> std::shared_ptr<LightSamplingData>
            {
                auto rebuilt = std::make_shared<LightSamplingData>();
                return BuildLightSamplingData(table, settings, *rebuilt) ? rebuilt : nullptr;
            });
    }

    LightSamplingConstants constants{};
    std::string failure;
    const unsigned int frameIndex = m_frameSlot;
    // An incremental update publishes its changed words on top of the previous publication, if the buffer holds it.
    const LightSamplingPatch patch{basePublication, &dirty};
    m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::LightSamplingUpload);
    const LightSamplingBuffer::RecordResult result = m_lightSamplingBuffer.Record(m_graphicsDevice.GetDevice(),
        m_resourceDescriptorHeap, commandList, *data, m_lightSamplingPublication, m_commandRecordingGeneration,
        m_commandContext.GetLastSubmissionFenceValue(), m_commandContext.GetCompletedFenceValue(), constants, &failure,
        incremental ? &patch : nullptr);
    m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::LightSamplingUpload);

    // M5.6 O0: the structures this frame publishes, also when their revision is unknown (0: never cached).
    if(result != LightSamplingBuffer::RecordResult::Failed)
    {
        m_frameLightSamplingData = data;
    }

    if(result == LightSamplingBuffer::RecordResult::Failed)
    {
        ++m_lightSamplingReport.failures;

        if(!m_lightSamplingFailing)
        {
            Log::Error("Light sampling could not be published (" + failure + "); its consumers fall back until it can be.");
            m_lightSamplingFailing = true;
        }
    }
    else if(m_lightSamplingFailing)
    {
        Log::Info("Light sampling published again.");
        m_lightSamplingFailing = false;
    }

    m_lightSamplingReport.available = constants.valid != 0;
    m_lightSamplingPublishedLightCount = constants.valid != 0 ? lighting.table.lightCount : 0u;
    m_frameLightSamplingBufferIndex = constants.bufferIndex;
    m_lightSamplingReport.revision = lightingRevision;
    m_lightSamplingReport.copies = m_lightSamplingBuffer.GetCopyCount();
    m_lightSamplingReport.lastCopyBytes = m_lightSamplingBuffer.GetLastCopyBytes();
    m_lightSamplingReport.capacityBytes = m_lightSamplingBuffer.GetCapacityBytes();
    m_lightSamplingReport.statistics = data->statistics;
    m_lightSamplingReport.patches = m_lightSamplingBuffer.GetPatchCount();
    m_lightSamplingReport.fullCopies = m_lightSamplingBuffer.GetCopyCount() - m_lightSamplingBuffer.GetPatchCount();
    m_lightSamplingReport.uploadBytes = m_lightSamplingBuffer.GetTotalCopyBytes();
    m_lightSamplingReport.lastCopyWasPatch = m_lightSamplingBuffer.GetLastCopyWasPatch();
    return m_uploadBuffer.Allocate(&constants, sizeof(constants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
}

Renderer::LightSamplingReport Renderer::GetLightSamplingReport() const
{
    return m_lightSamplingReport;
}

void Renderer::ApplySampledIndirectNee(const FrameLighting& lighting, SceneLightConstants& constants)
{
    m_sampledNeeReport.sampledLastFrame = false;
    m_sampledNeeReport.sampledTrainingLastFrame = false;
    // ReSTIR PT's SHARC radiance cache trains with the sampled estimator (its update libraries always carry the
    // permutation); ENGINE_SAMPLED_NEE=1 (M4.2C, experimental) extends sampling to the classic path tracer's paths and SHARC.
    const bool restirPtSharcTraining = m_restirPtFrameThisFrame && NvidiaSharcSelected();

    if(!m_sampledNeeReport.librariesRequested && !restirPtSharcTraining)
    {
        m_pathTraceReferencePass.SelectSampledNee(false, false);
        return;
    }

    // Sampled only for this frame's own published structures (same table and revision) and above the threshold.
    const bool aboveThreshold = lighting.table.lightCount > m_sampledNeeSettings.threshold;
    const bool requested = m_sampledNeeReport.librariesRequested && m_sampledNeeSettings.sampled && aboveThreshold &&
        lighting.table.lightCount != 0;
    const bool available = m_lightSamplingReport.available && m_lightSamplingReport.statistics.tableLights == lighting.table.lightCount;
    const bool sampled = requested && available;

    if(requested && !available)
    {
        ++m_sampledNeeReport.fallbackFrames;

        if(!m_sampledNeeFallbackLogged)
        {
            Log::Warning("M4.2A sampled indirect NEE: no light-sampling structures for this light table; using the "
                "exhaustive estimator until they are published.");
            m_sampledNeeFallbackLogged = true;
        }
    }

    // M4.2C: SHARC training samples under the same conditions (threshold, published structures) when selected.
    const bool sampledTraining = m_sampledNeeSettings.trainingSampled && aboveThreshold && lighting.table.lightCount != 0 &&
        available;
    std::uint32_t mode = std::clamp(m_sampledNeeSettings.candidates, 2u, 8u) << 1;
    mode |= sampled ? 1u : 0u;
    mode |= m_sampledNeeSettings.noNeeClamp ? 1u << 5 : 0u;
    mode |= m_sampledNeeSettings.noClamp ? 1u << 6 : 0u;
    mode |= (std::min)(m_sampledNeeSettings.clampPolicy, 2u) << 7;
    mode |= (std::min)(m_sampledNeeSettings.targetTemper, 2u) << 9;
    mode |= sampledTraining ? 1u << 11 : 0u;
    mode |= (std::min)(m_sampledNeeSettings.trainingClampPolicy, 2u) << 12;
    // ReSTIR DI estimator update: the proposal and per-vertex K apply to ReSTIR DI (and classic) frames only; ReSTIR PT's
    // SHARC training keeps the M4.2 fixed allocation, so ReSTIR PT renders exactly as before.
    if(!m_restirPtFrameThisFrame)
    {
        mode |= (std::min)(m_sampledNeeSettings.proposal, 3u) << 14;
        mode |= m_sampledNeeSettings.vertexCandidates ? 1u << 16 : 0u;
    }
    constants.padding[0] = sampled || sampledTraining ? m_frameLightSamplingBufferIndex : 0u;
    constants.padding[1] = mode;

    // M4.2C: the image paths' sampled permutations are RayQuery twins (with TraceRay visibility selected, the original
    // exhaustive libraries run); SHARC training's are TraceRay update libraries. Selected with the mode bits.
    m_sampledNeeReport.sampledLastFrame = sampled && m_pathTraceReferencePass.IsSecondaryShadowRayQueryActive();
    m_sampledNeeReport.sampledTrainingLastFrame = sampledTraining;

    // M4.2C fail-safe: the workload guard ran before this frame's structures were published and trusted sampling (they were
    // published for this table last frame). If publication failed after all, this frame would run exhaustively; when that
    // exceeds the guard, the frame renders without its table lights (as a frame whose light table cannot be published
    // does) instead of risking the GPU timeout. The next frame's guard sees the structures unavailable and decides again.
    const PathTraceWorkloadModel& model = m_pathTraceWorkloadModel;
    const bool estimatedThisRecording = model.recordingGeneration != 0 &&
        model.recordingGeneration == m_commandRecordingGeneration;
    const bool imageFellBack = model.sampledImage && !m_sampledNeeReport.sampledLastFrame;
    const bool trainingFellBack = model.sampledTraining && !sampledTraining;
    const double fallbackMilliseconds =
        (imageFellBack ? model.exhaustiveImageMilliseconds : model.imageMilliseconds) +
        (trainingFellBack ? model.exhaustiveTrainingMilliseconds : model.trainingMilliseconds);

    if(estimatedThisRecording && (imageFellBack || trainingFellBack) &&
        fallbackMilliseconds > PathTraceWorkloadGuardMilliseconds)
    {
        constants.lightCount = 0;
        // Mesh lights sit after the scene's Lights in the same buffer, so they go too.
        m_frameMeshLights = {};
        ++m_sampledNeeReport.unsafeFallbackFrames;
        Log::Error("Sampled light structures were unavailable for a frame whose exhaustive light work (" +
            std::to_string(static_cast<int>(fallbackMilliseconds)) + " ms estimated) exceeds the workload guard; that frame "
            "renders without its table lights.");
    }
    m_pathTraceReferencePass.SelectSampledNee(m_sampledNeeReport.sampledLastFrame, sampledTraining);
    ++(m_sampledNeeReport.sampledLastFrame ? m_sampledNeeReport.sampledFrames : m_sampledNeeReport.exhaustiveFrames);
    m_sampledNeeReport.sampledTrainingFrames += sampledTraining ? 1u : 0u;
}

bool Renderer::RecordRenderFrame(
    const Scene& scene,
    const RendererOptions& options)
{
    // Read by RecordPathTraceReference, which runs inside this frame's recording.
    m_requestedPathTraceVisualization = options.pathTraceDenoiserVisualization;
    m_frameLightSamplingConstants = 0;
    m_frameMeshLights = {};

    FinalSceneImage finalImage{};
    // FG.2: the swap chain's back buffer, or a Frame Generation present composite (acquired before the recording opens);
    // FG.3: plus the generated frame's composite while DLSS Frame Generation runs.
    PresentationTarget presentationTarget;

    if (!TryGetFinalSceneImage(finalImage) || !AcquirePresentationTarget(presentationTarget, true))
    {
        Log::Error("Scene presentation requires a valid final texture and application backbuffer.");
        return false;
    }

    std::optional<FrameHitchProbe> validationProbe;

    if constexpr (kEnableFrameHitchDiagnostics)
    {
        validationProbe.emplace(*this, FrameHitchRegion::InitialValidation);
    }

    // Eligibility is scoped to recording; invalidation does not discard commands or release owners.
    RecordingEligibilityScope recordingEligibility{*this};
    const bool preparedDisplacement =
        kEnableFrameIntegratedDisplacement && m_pendingDisplacementUpdate.status == DisplacementUpdateStatus::Prepared;
    const bool submittedDisplacement =
        kEnableFrameIntegratedDisplacement && m_pendingDisplacementUpdate.status == DisplacementUpdateStatus::Submitted;
    const bool displacementFrame = preparedDisplacement || submittedDisplacement;

    if (displacementFrame && (!ValidatePendingDisplacementIdentity() || m_pendingDisplacementUpdate.sceneIdentity != scene.GetIdentity() ||
                              !ValidateDisplacementHeightmapRegistration() || m_heightmapRegistration.useUnresolved ||
                              (preparedDisplacement && !ValidatePendingDisplacementReservation()) ||

                              (submittedDisplacement &&
                               (!ValidatePendingDisplacementCoverage() ||
                                ObservePendingDisplacementCompletion() == DisplacementCompletionObservation::Error))))
    {
        Log::Error("Invalid frame-integrated displacement ownership.");
        return false;
    }

    if (HasUnresolvedDisplacementUpdate() && !displacementFrame)
    {
        Log::Error("Rendering disabled while a displacement update remains unresolved.");
        return false;
    }

    if (m_geometryUpdateFailed && !submittedDisplacement)
    {
        Log::Error("Rendering disabled: a geometry update failed and "
                   "ray tracing scene consistency cannot be guaranteed.");

        return false;
    }

    validationProbe.reset();
    std::optional<FrameHitchProbe> preBeginProbe;

    if constexpr (kEnableFrameHitchDiagnostics)
    {
        preBeginProbe.emplace(*this, FrameHitchRegion::PreBegin);
    }

    // Preserve cadence and feature setup before acquiring the selected allocator/upload slot.
    const bool hasPreviousExecute = m_hasPreviousRenderExecute;

    // Any early return breaks the sequence; only a completed frame re-arms it.
    m_hasPreviousRenderExecute = false;
    m_cpuFrameTiming = {};

    m_cpuFrameTiming.frameSerial = m_gpuProfilerFrameSerial;
    CpuTiming::ScopedDuration renderDuration(m_cpuFrameTiming.render);

    const unsigned int frameIndex = m_frameSlot;

    if constexpr (kEnableFrameHitchDiagnostics)
    {
        m_frameHitchDiagnostics.current.slot = frameIndex;
    }

    const ToneMapDebugView debugView = m_debugUI.GetToneMapDebugView();

    // An aborted/skipped frame must not leave CPU history state pointing at unsubmitted writes.
    struct SignedHistoryFrameGuard
    {
        GISignedCorrectionPass& pass;

        bool completed = false;

        ~SignedHistoryFrameGuard()
        {
            if (!completed)
            {
                pass.ResetHistory();
            }
        }
    } signedHistoryFrame{m_giSignedCorrectionPass};

    const bool hasRenderableMeshes = scene.HasRenderableMeshes();
    // M0c.4 Stage 4.3: while the first requested configuration prepares at startup nothing is lit, and nothing only the
    // Legacy lighting records (its textures, the signed GI correction, AO) is created or used. Geometry, uploads,
    // acceleration structures, residency and AIR continue as on any frame.
    // Only a frame whose options are the startup presentation is unlit: SelectPresentedConfiguration arms it for the next
    // recording. Direct Render callers (harnesses, captures) never select, so they are never suppressed.
    const bool lightingSuppressed = std::exchange(m_lightingSuppressedForNextFrame, false) || m_volumetricHoldThisFrame;
    const bool legacyLightingAllowed = hasRenderableMeshes && !lightingSuppressed;

    // Compile-time mode selection is shared with the shader; diagnostics never consume stale corrections.
#if GI_DIAGNOSTIC_MODE == GI_MODE_BASELINE_CORRECTION

    const bool runSignedCorrection = legacyLightingAllowed && options.enableRTGI;
#else

    const bool runSignedCorrection = false;
#endif

    if (runSignedCorrection && !m_giSignedCorrectionInitialized)
    {
        if (!m_giSignedCorrectionPass.Initialize(m_graphicsDevice, m_shaderLibrary, m_resourceDescriptorHeap, m_sceneWidth,
                                                 m_sceneHeight))
        {
            return false;
        }

        m_giSignedCorrectionInitialized = true;
    }

    if (!runSignedCorrection)
    {
        m_giSignedCorrectionPass.ResetHistory();
    }

    const bool runContactAO = options.enableRTGI && options.rtgiContactAOStrength > 0.0f;

    const float aoRadius =
        runContactAO && debugView != ToneMapDebugView::HDRIDiffuseAmbientOnly ? options.rtgiContactAORadius : 1.5f;

    const bool runAO = legacyLightingAllowed && (!options.enableRTGI || runContactAO || debugView == ToneMapDebugView::AORaw ||
                       debugView == ToneMapDebugView::AOTemporal || debugView == ToneMapDebugView::AOFiltered ||

                       debugView == ToneMapDebugView::HDRIDiffuseAmbientOnly);

    preBeginProbe.reset();
    const auto beginStart = CpuTiming::Clock::now();
    // Begin performs the existing slot-fence wait/reset before any per-slot upload writes.
    const bool beganRecording = BeginTrackedRecording(frameIndex);
    m_cpuFrameTiming.begin = CpuTiming::MillisecondsSince(beginStart);
    UpdateSharcStatus(frameIndex);
    m_cpuFrameTiming.fenceWaited = m_commandContext.DidBeginWaitForFence();

    m_cpuFrameTiming.fenceWait = m_commandContext.GetBeginFenceWaitMilliseconds();
    m_cpuFrameTiming.commandReset = m_commandContext.GetBeginResetMilliseconds();

    std::optional<FrameHitchProbe> postBeginProbe;

    if constexpr (kEnableFrameHitchDiagnostics)
    {
        postBeginProbe.emplace(*this, FrameHitchRegion::PostBegin);
    }

    auto& displacementTiming = m_displacementWallClock;

    if (displacementTiming.accepted != CpuTiming::Clock::time_point{} &&
        displacementTiming.finalized == CpuTiming::Clock::time_point{})
    {
        ++displacementTiming.acquiredFrames;

        displacementTiming.acquisitionMilliseconds += m_cpuFrameTiming.begin;
        displacementTiming.fenceWaitMilliseconds += m_cpuFrameTiming.fenceWait;
        displacementTiming.maxFenceWaitMilliseconds =

            (std::max)(displacementTiming.maxFenceWaitMilliseconds, m_cpuFrameTiming.fenceWait);

        if (m_cpuFrameTiming.fenceWaited)
        {
            ++displacementTiming.blockingSlotWaits;
        }
    }

    if (!beganRecording)
    {
        Log::Error("failed to begin command recording.");
        return false;
    }

    if (preparedDisplacement && !ActivatePreparedDisplacementRequest(frameIndex))
    {
        // No displacement commands or AS mutations have been recorded yet.
        // Preserve the prepared request/reservation even after checked abort.

        if (!AbortTrackedRecording())
        {
            m_geometryUpdateFailed = true;
        }

        return false;
    }

    // Recovery must cover every later exit, including execution and Present failure.
    std::optional<DisplacementFrameExitScope> displacementExit;

    if (displacementFrame)
    {
        displacementExit.emplace(*this);

        if (!displacementExit->armed)
        {
            m_geometryUpdateFailed = true;
            m_displacementCoverage.failed = true;
            return false;
        }

        if (submittedDisplacement && !ReserveLaterDisplacementSubmission())
        {
            return false;
        }
    }

    postBeginProbe.reset();
    const auto recordingStart = CpuTiming::Clock::now();

    std::optional<FrameHitchProbe> profilerProbe;

    if constexpr (kEnableFrameHitchDiagnostics)
    {
        profilerProbe.emplace(*this, FrameHitchRegion::Profiler);
    }

    if(!m_debugUI.ReferenceRayCountsEnabled() || options.lightingMode != RendererLightingMode::PathTracedReference)
        m_referenceRayCounts.Invalidate();
    if(m_debugUI.ReferenceRayCountsEnabled()) m_referenceRayCounts.Poll(m_commandContext);
    m_debugUI.SetReferenceRayCounts(m_referenceRayCounts.Get());

    m_autoExposurePass.Poll(m_commandContext.GetCompletedFenceValue());
    {
        const auto& readback = m_autoExposurePass.GetReadback();
        m_debugUI.SetExposureDisplay({readback.valid, readback.effectiveEV100, readback.multiplier, readback.targetEV100,
            readback.meteredEV100, readback.validPixels, readback.invalidPixels});
    }

    if (m_gpuTimestampProfiler.CollectCompleted(m_commandContext.GetCompletedFenceValue()))
    {
        const GpuTimestampProfiler::Results& gpuResults = m_gpuTimestampProfiler.GetResults();
        RecordStreamingGpuGauges(gpuResults);

        m_debugUI.RecordFramePacingGaps(gpuResults);

        for (unsigned int i = 0; i < GpuTimestampProfiler::FrameCount; ++i)
        {
            PendingRendererStatistics& pending = m_pendingStatistics[i];

            if (!pending.valid)
            {
                continue;
            }

            if (pending.statistics.frameSerial != gpuResults.frameSerial)
            {
                continue;
            }

            m_statistics = pending.statistics;
            m_statistics.gpuTimings = gpuResults;

            pending.valid = false;
            break;
        }
    }

    profilerProbe.reset();
    std::optional<FrameHitchProbe> recordingSetupProbe;

    if constexpr (kEnableFrameHitchDiagnostics)
    {
        recordingSetupProbe.emplace(*this, FrameHitchRegion::RecordingSetup);
    }

    ID3D12GraphicsCommandList* commandList = m_commandContext.GetCommandList();
    // SHARC.4C: before the material table and the scene-lighting latch, whose inputs include the cache identity.
    // SHARC and the denoiser option cover both raster-primary path-traced modes (SHARC.5B adds ReSTIR DI).
    const bool rasterPrimaryMode = IsRasterPrimaryReSTIRMode(options.lightingMode);
    // ER.1 Phase 2: the requested denoiser and SHARC become effective only once their DXR libraries are prepared.
    const PathTraceDenoiserMode denoiser = GateDenoiserRequest(options.lightingMode,
        rasterPrimaryMode ? options.pathTraceDenoiserMode : PathTraceDenoiserMode::Off);
    SharcSettings sharc = options.sharc;
    // The SHARC radiance cache at x3: configuration B runs NVIDIA SHARC with multi-bounce feedback while ReSTIR PT's cache is
    // on and paths reach x3, whatever the classic SHARC settings request (their training density, capacity, freezing and
    // reset still apply).
    const bool restirPtSharc = options.lightingMode == RendererLightingMode::PathTracedRasterPrimaryReSTIRPT &&
        m_restirPtSettings.sharc && options.pathTraceReference.maxPathDepth >= 3;

    if(restirPtSharc)
    {
        sharc.enabled = true;
        sharc.nvidiaCacheFeedback = true;
    }

    // NVIDIA SHARC Checkpoint A: the selected library set (with or without cache feedback) is the one SHARC waits for. A
    // switch between sets is a new request (the other set's pipelines may still be compiling) and a different estimator.
    const PathTraceRadianceCacheImplementation cacheImplementation = sharc.nvidiaCacheFeedback ?
        PathTraceRadianceCacheImplementation::Nvidia : PathTraceRadianceCacheImplementation::NvidiaDepthMatched;

    if(cacheImplementation != m_pathTraceReferencePass.GetRadianceCacheImplementation())
    {
        if(m_sharcSettings.enabled)
        {
            m_sharcSettings.enabled = false;
            m_pathTraceResetPending = true;
            m_pathTraceTemporalPass.InvalidateHistory();
            m_nrdPathTraceHistoryValid = false;
            m_nrdRelaxHistoryValid = false;
            m_nrdHybridHistoryValid = false;
        }

        m_pathTraceReferencePass.SetRadianceCacheImplementation(cacheImplementation);
    }

    const bool sharcRequested = sharc.enabled && rasterPrimaryMode;
    const std::string nvidiaFailure = sharcRequested ? NvidiaSharcCapabilityFailure() : std::string{};
    // M5.1: configuration B runs SHARC only as its radiance cache at x3.
    sharc.enabled = nvidiaFailure.empty() &&
        (options.lightingMode != RendererLightingMode::PathTracedRasterPrimaryReSTIRPT || restirPtSharc) &&
        GateSharcRequest(options.lightingMode, denoiser, sharcRequested);
    ApplySharcSettings(sharc, rasterPrimaryMode);
    m_sharcStatus.preparation = nvidiaFailure.empty() ? m_sharcPreparation : "SHARC unavailable: " + nvidiaFailure;

    // PS.5D: cache failures are sticky (UpdateNvidiaSharc); say so rather than leave SHARC silently off once its
    // libraries are prepared.
    if(sharc.enabled && m_sharcStatus.preparation.empty() && m_sharcNvidiaFailed)
    {
        m_sharcStatus.preparation = "SHARC unavailable: NVIDIA SHARC's pipelines or buffers could not be created.";
    }

    m_debugUI.SetPathTraceDenoiserPreparation(m_denoiserPreparation);
    ApplyPathTraceDenoiser(denoiser, rasterPrimaryMode);
    ApplyPathTraceDenoiserStages(options.pathTraceDenoiserStages);
    const bool queryReady = m_pathTraceReferencePass.IsSecondaryShadowRayQueryReady();
    bool queryActive = options.pathTraceReference.secondaryShadowRayQuery && queryReady;

    // Startup work (4.6, decision 3): the Editor built its twinned pipelines from RayQuery only. With the setting turned
    // off, their TraceRay pipelines are prepared on first use; RayQuery keeps rendering until the whole set is ready.
    if(!options.pathTraceReference.secondaryShadowRayQuery && m_pathTraceReferencePass.HasRayQuerySlots())
    {
        const ShaderLibraryPreparation fallback = m_pathTraceReferencePass.PrepareTraceRayFallbacks(m_graphicsDevice,
            m_shaderLibrary, m_shaderCompileWorkerRunning ? m_shaderCompileWorker.get() : nullptr,
            m_pipelineWorkerRunning ? m_pipelineWorker.get() : nullptr);
        queryActive = fallback.state != ShaderLibraryPreparationState::Ready;
    }
    m_pathTraceStatus.secondaryShadowRayQueryReady = queryReady;

    if(queryActive != m_pathTraceStatus.secondaryShadowRayQueryActive)
    {
        // CPU selection only: both state objects and tables stay alive across in-flight submissions.
        // Reset before jitter, G-buffer reuse, NRD and DLSS consume this frame's history flags.
        ResetSceneHistory();
        m_pathTraceStatus.secondaryShadowRayQueryActive = queryActive;
    }

    m_pathTraceReferencePass.SelectSecondaryShadowRayQuery(options.pathTraceReference.secondaryShadowRayQuery && queryReady);

    ApplyCameraJitter(options.pathTraceCameraJitter);
    ApplyDlssInputPreparation(options.dlssInputPreparation);
    UpdateNvidiaSharc(NvidiaSharcSelected());
    // Keep generation/revision evidence through End, which invalidates active eligibility.
    const auto textureUploadGeneration = m_activeRecordingGeneration;
    MarkDredStage(commandList, L"Frame: texture uploads and material table");
    RecordPreparedTextureUploads(commandList); // Copies/transitions precede every material consumer.
    const auto materialRevision = m_materialPublication.revision;

    if (!RecordMaterialTable(frameIndex, commandList))
    {
        Log::Error("Failed to record frame-slot material publication.");
        return false;
    }

    if (materialRevision != m_materialPublication.lastSubmitted)
    {
        InvalidateSceneLighting(SceneLightingInvalidation::Material);
        ResetSceneHistory();
    }

    m_gpuTimestampProfiler.BeginFrame(commandList, frameIndex);

    m_currentFrameStatistics = {};
    m_currentFrameStatistics.frameSerial = m_gpuProfilerFrameSerial;
    m_currentFrameStatistics.renderObjectCount = static_cast<uint64_t>(RenderSlotView(scene).Count());
    m_currentFrameStatistics.tlasInstanceCount = static_cast<uint64_t>(m_rayTracingScene.GetInstanceCount());
    // Occlusion culling: the counters this frame slot recorded two frames ago (its submission has completed).
    m_geometryCulling.ReadStatistics(frameIndex);
    {
        const auto& culling = m_geometryCulling.GetLastStatistics();
        m_currentFrameStatistics.occlusionStatisticsSerial = culling.valid ? culling.frameSerial : 0;
        m_currentFrameStatistics.occlusionCandidates = culling.candidates;
        m_currentFrameStatistics.occlusionFirstPass = culling.firstPass;
        m_currentFrameStatistics.occlusionSecondPass = culling.secondPass;
    }

    // Acquired-slot reset and diagnostic binding are also displacement eligibility evidence.
    m_uploadBuffer.Reset(frameIndex);
    ObserveFrameUploadReset(frameIndex);

    // VX.5: residency copies first, before any pass; the slot's previous submission is complete (Begin waited for it).
    MarkDredStage(commandList, L"Frame: VX.5 residency uploads");
    m_voxelResidency.RecordUploads(commandList, frameIndex, m_commandContext.GetLastSubmissionFenceValue(),
        m_commandContext.GetCompletedFenceValue(), m_commandContext.GetSubmissionLifetime());

    // M0c.6: AIR's window storage (≈240 MiB at the default window) is retired once no frame has requested enabled AIR for the
    // mode-resource grace period (M0c.2/M0c.3). Release moves every storage buffer, with its descriptor, to the field's retired list
    // at the last submitted fence; CollectRetired (every Record) destroys them once the GPU has completed it, so nothing waits.
    // This recording has not touched AIR yet, and a disabled request leaves its bindings invalid for the mist and the views. A
    // paused request is still enabled and keeps its state; AIR enabled again after a retirement allocates fresh storage and starts
    // from a reset field, as a first enable does.
    const bool airRequested = options.air && options.air->enabled;
    const auto airNow = std::chrono::steady_clock::now();

    if(airRequested || !m_airField.IsAllocated())
    {
        m_airLastRequested = airNow;
    }
    else if(airNow - m_airLastRequested >= ModeResourceGracePeriod)
    {
        m_airField.Release(m_commandContext.GetLastSubmissionFenceValue());
        ++m_airStorageRetirements;
        Log::Info("AIR storage retired (AIR unused for " + std::to_string(ModeResourceGracePeriod.count()) +
            " s); released once the GPU completes fence " + std::to_string(m_commandContext.GetLastSubmissionFenceValue()) + ".");
    }

    // M0c.6: the AIR vector view's split list (16 MiB, sized for the largest vector budget) the same way, after the grace period
    // without a vector view. This recording draws no view yet; IdleDivergence/ExecuteDivergence collect it every Editor frame.
    if(!m_packagedRuntime)
    {
        if(options.airVisualization || !m_editorAirPass.HasSplitResources())
        {
            m_airVectorsLastRequested = airNow;
        }
        else if(airNow - m_airVectorsLastRequested >= ModeResourceGracePeriod)
        {
            m_editorAirPass.RetireSplitResources(m_commandContext.GetLastSubmissionFenceValue());
            Log::Info("AIR vector view resources retired (unused for " + std::to_string(ModeResourceGracePeriod.count()) + " s).");
        }
    }

    // AIR.1: after the residency uploads, so its obstacle mask reads this frame's VX.5 binding; before any pass.
    // AIR async compute: on the compute queue when nothing in this frame reads AIR (RecordAirWork).
    MarkDredStage(commandList, L"Frame: AIR");
    RecordAirWork(commandList, options, frameIndex);

    // Camera-selected displacement LODs.
    // Diagnostic only; does not modify geometry.
    const auto& diagnosticPatchLODs = m_frameViewSettings->GetDisplacementPatchLODs();

    const D3D12_GPU_VIRTUAL_ADDRESS diagnosticLODAddress =

        m_uploadBuffer.Allocate(diagnosticPatchLODs.data(), sizeof(diagnosticPatchLODs), 256);

    if (diagnosticLODAddress == 0)
    {
        Log::Error("Failed to allocate displacement LOD diagnostic data.");
        return false;
    }

    unsigned int& diagnosticLODDescriptorIndex = m_displacementLODDescriptorIndices[frameIndex];

    const bool diagnosticDescriptorCreated = diagnosticLODDescriptorIndex == UINT_MAX;

    if (diagnosticLODDescriptorIndex == UINT_MAX)
    {
        if (!m_uploadBuffer.CreateRawSRV(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, diagnosticLODAddress,
                                         sizeof(diagnosticPatchLODs), diagnosticLODDescriptorIndex))
        {
            Log::Error("Failed to create displacement LOD diagnostic SRV.");
            return false;
        }
    }

    ObserveDiagnosticLODBinding(frameIndex, diagnosticLODAddress, sizeof(diagnosticPatchLODs),
                                diagnosticDescriptorCreated);

    recordingSetupProbe.reset();
    MarkDredStage(commandList, L"Frame: displacement and TLAS");

    // Before the TLAS update: ray tracing follows the levels drawn.
    if (hasRenderableMeshes && !SelectMeshLevels(scene, options.view ? *options.view :
        DefaultFlyRenderView(m_frameViewSettings->GetCamera()), options))
    {
        return false;
    }

    if (preparedDisplacement &&

        RecordPendingDisplacementForFrame(frameIndex) != FrameDisplacementRecordingResult::Recorded)
    {
        return false;
    }

    std::optional<FrameHitchProbe> ordinaryProbe;

    if constexpr (kEnableFrameHitchDiagnostics)
    {
        ordinaryProbe.emplace(*this, FrameHitchRegion::OrdinaryPasses);
    }

    // Threads phase 8: one BLAS compaction step; a swap queues its instances for the TLAS update below.
    if (hasRenderableMeshes && !displacementFrame)
    {
        m_rayTracingScene.AdvanceBLASCompaction(m_graphicsDevice.GetRayTracingDevice(), m_commandContext.GetRayTracingCommandList(),
            m_commandContext.GetSubmissionLifetime(), m_commandContext.GetLastSubmissionFenceValue(),
            m_commandContext.GetCompletedFenceValue());
    }

    UpdateMaskedMaterials();

    // Accepted authored/physics presentation updates TLAS; displacement may already have recorded it.
    // ECS phase 9 (9b-3): also while an adopted membership's changed instances wait for their refit.
    const bool tlasNeedsUpdate = hasRenderableMeshes && (!scene.GetChangedTransforms().empty() ||
        !scene.GetChangedPresentationTransforms().empty() || m_rayTracingScene.HasPendingInstanceChanges() ||
        m_rayTracingScene.HasPendingOpacityFlags());

    const bool displacementTLASRecorded = m_frameDisplacementPreparation.mergedTLASRecorded;

    m_debugUI.SetTLASUpdated(hasRenderableMeshes &&
        (displacementTLASRecorded || tlasNeedsUpdate || m_pendingGeometryTLASRefresh[frameIndex]));

    if (hasRenderableMeshes && !displacementTLASRecorded && (tlasNeedsUpdate || m_pendingGeometryTLASRefresh[frameIndex]))
    {
        const auto previousTLASRecording = m_rayTracingScene.GetTLASRecordingIdentity();

        m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::TlasUpdate);
        const bool updated = m_rayTracingScene.Update(m_commandContext.GetRayTracingCommandList(), frameIndex, scene);
        m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::TlasUpdate);

        if (!updated)
        {
            Log::Error("Failed to update ray tracing scene.");
            return false;
        }

        m_frameDisplacementPreparation.ordinaryTLASRecorded = true;
        m_pendingGeometryTLASRefresh[frameIndex] = false;

        if (submittedDisplacement &&
            !CapturePendingDisplacementTLASUse(frameIndex, true, updated, previousTLASRecording))
        {
            return false;
        }
    }
    else if (submittedDisplacement && !CapturePendingDisplacementTLASUse(frameIndex, false, false, 0))
    {
        return false;
    }

    if (displacementFrame)
    {
        DrawGeometryBinding binding{};

        if (!TryResolveDrawGeometryBinding(commandList, *m_pendingDisplacementUpdate.mesh, binding))
        {
            return false; // Never record dependent work with stale published views.
        }
    }

    // Assemble/upload constants in place; later camera/light/sample writes remain stateful.
    // One coherent view feeds every view-dependent consumer below. Without an explicit view the
    // Editor fly camera is used exactly as before CAM.4 (same matrices, no new admission).
    const RenderView frameView = options.view ? *options.view : DefaultFlyRenderView(m_frameViewSettings->GetCamera());
    // The viewing camera's exposure: a scene Camera's own, or the Editor viewport camera's.
    const CameraExposure frameExposure = options.view ? options.view->exposure : m_frameViewSettings->GetViewportExposure();

    // One coherent lighting source per frame: the legacy sun or the component shadow owner, never
    // both, plus the unshadowed Light table. A rejected snapshot publishes no component Lights.
    // ECS phase 9 (9h-6): every scene lights through its Light components (the procedural demos' legacy sun is gone), so the
    // legacy sun is always the empty one file scenes always had.
    DirectionalLight legacySun;
    legacySun.intensity = 0.0f;
    legacySun.color = {};
    legacySun.angularRadius = 0.0f;

    // M3.5: rebuilt only when the snapshot revision, sun or settings change (AcquireFrameLighting). activeLighting is the
    // frame's lighting until the publication decision below; `lightingRevision` (0 = unknown) identifies its table content.
    std::uint64_t lightingRevision = 0;
    // Physical sky S2: the sun owner's light reaches the scene through the frame's physical sky.
    std::optional<SunAtmosphere> sunAtmosphere;

    if(options.physicalSky)
    {
        sunAtmosphere = SunAtmosphere{*options.physicalSky,
            SkyAtmosphereModel::CameraAltitudeMeters(*options.physicalSky, double(frameView.position.y))};
    }

    const std::shared_ptr<const FrameLighting> builtLighting = AcquireFrameLighting(legacySun, options.GetLighting(),
        m_frameViewSettings->GetLightingSettings(), lightingRevision, sunAtmosphere ? &*sunAtmosphere : nullptr);
    const FrameLighting* activeLighting = builtLighting.get();

    const DirectionalLight& light = activeLighting->sun;
    m_recordedSun = activeLighting->sun;
    m_recordedAdditionalLightCount = activeLighting->table.lightCount;

    // A new view identity is a camera cut. Deferred frames return before recording, so a pending
    // cut is consumed only here, with the existing stateful history policy of this recording.
    if(m_renderedViewIdentity && *m_renderedViewIdentity != frameView.identity)
    {
        ResetSceneHistory();
        ++m_cameraCutCount;
    }

    // Physical sky S5B: a lighting jump the histories cannot follow (FrameLighting.h historyCut: the sun or a Directional changing
    // by 2 stops above the sky's irradiance, or turning by more than 5 degrees) is handled as a camera cut.
    if(m_cutLighting && m_cutLighting != builtLighting &&
        DetectLightingDiscontinuities(*m_cutLighting, *activeLighting, 0.2f, 5.0f, 64,
            m_skyEnvironmentThisFrame ? m_skyIrradianceMean.value_or(0.0) : 0.0).historyCut)
    {
        ApplyLightingCut("a light", Photometry::Luminance(m_cutLighting->sun.color) * m_cutLighting->sun.intensity,
            Photometry::Luminance(activeLighting->sun.color) * activeLighting->sun.intensity);
    }

    m_cutLighting = builtLighting;

    m_renderedViewIdentity = frameView.identity;
    m_recordedView = frameView.view;
    m_recordedProjection = frameView.projection;

    // RTXPT.1 mode selection for this recording. An unavailable or invalid request renders Legacy.
    // Legacy temporal histories do not advance while the path tracer renders, so leaving the
    // reference mode invalidates them at this same stateful boundary as a camera cut.
    // RTXPT.2: the raster-primary mode is the same progressive path tracer with its first vertex taken
    // from this frame's G-buffer; it shares the settings, accumulation and resets.
    // RTXPT.3: the raster-primary mode with RTXDI direct light at its first vertex; same settings and resets.
    // M0c.4 Stage 4.5: the meshes are not part of a mode's runnability. A path-traced mode whose scene has no resident
    // geometry yet (a scene opening while its meshes stream in) stays the active mode and records an empty frame, rather
    // than failing over to Legacy and retrying once geometry arrives.
    const bool pathTraceSettingsValid = IsValidPathTraceReferenceSettings(options.pathTraceReference);

    // Evaluates one mode's gates for this recording, creating what it needs on first use. Returns whether
    // it can run, its primary constructor and, when it cannot, why.
    const auto evaluateLightingMode = [&](RendererLightingMode mode, PathTracePrimary& primary, std::string& failure)
    {
        const bool referenceRequested = mode == RendererLightingMode::PathTracedReference;
        // Path Tracing (the hybrid) records the raster primary with the RTXDI direct pass and the ReSTIR PT kernels. The old
        // raster-primary modes were retired on 2026-12-02 (their requests are redirected to it before this point).
        const bool restirPTRequested = mode == RendererLightingMode::PathTracedRasterPrimaryReSTIRPT;

        if(restirPTRequested)
        {
            EvaluatePathTraceReSTIRPT();
        }

        primary = restirPTRequested ? PathTracePrimary::RasterReSTIRDI : m_pathTraceReferencePrimary;

        std::string referenceFailure;
        const auto referenceRunnable = [&]()
        {
            return EnsurePathTraceReference() &&
                m_pathTraceReferencePass.EnsurePrimaryPipeline(m_graphicsDevice, m_shaderLibrary, primary,
                    referenceFailure);
        };
        bool runnable = pathTraceSettingsValid &&
            ((referenceRequested && referenceRunnable()) ||
            (restirPTRequested && m_restirPtAvailability.availability == PathTraceRasterPrimaryAvailability::Available));

        // M3.5: a path-traced mode whose estimated exhaustive light work could approach the GPU timeout is not runnable this
        // frame: the recording renders Legacy and reports why, the request is kept, and it resumes once the workload is safe.
        std::string workloadFailure;
        const bool workloadSafe = mode == RendererLightingMode::Legacy ||
            IsPathTraceWorkloadSafe(activeLighting->table.lightCount, options.pathTraceReference, options.sharc,
            workloadFailure);

        if(runnable && !workloadSafe)
        {
            runnable = false;
            failure = workloadFailure;
            return runnable;
        }

        if(runnable || mode == RendererLightingMode::Legacy)
        {
            failure.clear();
        }
        else if(!pathTraceSettingsValid)
        {
            failure = "The path tracing settings are invalid.";
        }
        else if(referenceRequested)
        {
            failure = !m_pathTraceStatus.unavailableReason.empty() ? m_pathTraceStatus.unavailableReason :
                referenceFailure;
        }
        else if(restirPTRequested)
        {
            failure = m_restirPtAvailability.reason;
        }
        else
        {
            failure = "The lighting mode was retired.";
        }

        return runnable;
    };

    // Async DXR preparation (Gate 2): options.lightingMode is the requested mode. While its DXR libraries
    // compile on the worker, the active mode keeps rendering; the requested one is attempted only once they
    // are accepted, and its pipelines and resources are then created here on the render thread.
    const LightingModeTransition::Clock::time_point transitionTime = LightingModeTransition::Clock::now();
    const RendererLightingMode candidateMode = m_lightingModeTransition.SelectCandidate(
        options.lightingMode,
        m_asynchronousDxrPreparation,
        transitionTime,
        [&]()
        {
            return IsLightingModeReady(options.lightingMode);
        },
        [&]()
        {
            return PrepareLightingModeLibraries(options.lightingMode);
        });

    // A request whose DXR libraries failed to prepare is refused before its gates run, so its reported status is
    // updated here, once per failed attempt (retried at most every FailedRetryInterval). A later activation
    // re-evaluates the gates and restores it. The reference status is the sticky gate itself and is left alone.
    if(m_lightingModeTransition.PreparationFailed())
    {
        const std::string& diagnostic = m_lightingModeTransition.GetStatus().diagnostic;
        const auto publish = [&](PathTraceModeAvailability& status, const char* name)
        {
            const PathTraceModeAvailability failed{PathTraceRasterPrimaryAvailability::Unavailable,
                "DXR library preparation failed: " + diagnostic};

            if(status.availability != failed.availability || status.reason != failed.reason)
            {
                Log::Info(std::string(name) + " unavailable, rendering Legacy: " + failed.reason);
            }

            status = failed;
        };

        if(options.lightingMode == RendererLightingMode::PathTracedRasterPrimaryReSTIRPT)
        {
            publish(m_restirPtAvailability, "Path Tracing");
        }
    }

    if(m_lightingModeTransition.GetStatus().stage == LightingModeTransitionStage::CreatingPipeline)
    {
        CreateLightingModeResources(candidateMode);
    }

    PathTracePrimary pathTracePrimary = m_pathTraceReferencePrimary;
    std::string candidateFailure;
    bool runPathTrace = evaluateLightingMode(candidateMode, pathTracePrimary, candidateFailure);
    const RendererLightingMode recordedMode = m_lightingModeTransition.Resolve(
        candidateMode,
        candidateMode == RendererLightingMode::Legacy || runPathTrace,
        candidateFailure,
        transitionTime,
        [&](RendererLightingMode mode)
        {
            PathTracePrimary ignoredPrimary = m_pathTraceReferencePrimary;
            std::string ignoredFailure;
            return evaluateLightingMode(mode, ignoredPrimary, ignoredFailure);
        });

    // A failed activation falls back to the previous active mode (or Legacy) in this same recording.
    if(recordedMode != candidateMode)
    {
        std::string ignoredFailure;
        runPathTrace = evaluateLightingMode(recordedMode, pathTracePrimary, ignoredFailure);
    }

    // Stage 4.5: a runnable path-traced mode without resident geometry records no path tracing this frame (there is no TLAS
    // content to trace), but stays active, keeps its resources and its render extent, and resumes with the first mesh.
    const bool pathTracedSceneEmpty = runPathTrace && !hasRenderableMeshes;

    if(pathTracedSceneEmpty)
    {
        runPathTrace = false;
    }

    // M5.2: B's reservoir history belongs to the immediately preceding B frame only (set after this frame's mode below).
    // M5.1: this recording's path-traced frame is configuration B (ReSTIR PT Enhanced): the ReSTIR DI mode's primary, its
    // lighting from ReSTIRPTPass in place of RTXDI and the split passes; no PSR and no SHARC.
    m_restirPtFrameThisFrame = runPathTrace && recordedMode == RendererLightingMode::PathTracedRasterPrimaryReSTIRPT;
    // P-03 phase 1: Reference traces opted-in glass when the project's path-traced transparency is compiled in.
    m_pathTracedGlassThisFrame = runPathTrace && recordedMode == RendererLightingMode::PathTracedReference &&
        options.pathTracedTransparency && ShaderCompiler::PathTracedTransparencyEffective();
    m_pathTracedGlassHybridThisFrame = m_restirPtFrameThisFrame && options.pathTracedTransparency &&
        ShaderCompiler::PathTracedTransparencyEffective();

    if(static int loggedPathTracedGlass = -1; loggedPathTracedGlass !=
        static_cast<int>(m_pathTracedGlassThisFrame) + 2 * static_cast<int>(m_pathTracedGlassHybridThisFrame))
    {
        loggedPathTracedGlass = static_cast<int>(m_pathTracedGlassThisFrame) +
            2 * static_cast<int>(m_pathTracedGlassHybridThisFrame);
        Log::Info(std::string("P03|frame path-traced glass=") + (m_pathTracedGlassThisFrame ? "1" : "0") + " hybrid=" +
            (m_pathTracedGlassHybridThisFrame ? "1" : "0") + " option=" +
            (options.pathTracedTransparency ? "1" : "0") + " compiled=" +
            (ShaderCompiler::PathTracedTransparencyEffective() ? "1" : "0") + " runPathTrace=" + (runPathTrace ? "1" : "0") +
            " mode=" + std::to_string(static_cast<int>(recordedMode)));
    }


    // M0c.1/M0c.2: before anything in this recording reads a Legacy pass (constants below, then the Legacy branch), a
    // Legacy recording makes the set resident at the render extent and marks it used; any other recording may retire it.
    // M0c.3: the same for Path Tracing's resources, shared by every path-traced mode.
    BeginModeResourceRecording(m_legacyLighting.retention);
    BeginModeResourceRecording(m_pathTracingResidency);

    // Stage 4.3/4.5: an unlit startup frame and an empty path-traced frame use neither set.
    if(runPathTrace)
    {
        if(!EnsurePathTracingResident())
        {
            return false;
        }

        MarkModeResourceUsed(m_pathTracingResidency);
    }
    else if(!pathTracedSceneEmpty && !lightingSuppressed)
    {
        if(!EnsureLegacyLightingExtent())
        {
            return false;
        }

        MarkModeResourceUsed(m_legacyLighting.retention);
    }

    m_lightingModeTransition.CommitRendered(runPathTrace || pathTracedSceneEmpty ? recordedMode :
        RendererLightingMode::Legacy);

    // After the commit, so a transition counts as pending only while the requested mode has not rendered yet.
    if(runPathTrace || pathTracedSceneEmpty)
    {
        UpdateLegacyLightingRetention();
    }
    else
    {
        UpdatePathTracingRetention();
    }

    if(m_pathTraceRenderedLastFrame && !runPathTrace)
    {
        ResetSceneHistory();
    }

    // Set before recording: a failure later in this frame keeps both invalidations conservative.
    const bool pathTraceEnteredThisFrame = runPathTrace && !m_pathTraceRenderedLastFrame;
    m_pathTraceRenderedLastFrame = runPathTrace;
    m_pathTracePendingSamples = 0;

    if(pathTraceEnteredThisFrame)
    {
        m_pathTraceResetPending = true;
    }

    // A copy left from an earlier, unsubmitted recording never carries over, nor does its temporal history write.
    m_pendingPreviousGBufferCopy.reset();
    m_pathTraceTemporalPass.AbandonPendingHistory();
    m_nrdPathTraceDispatchedThisFrame = false;
    if(m_nrdHybridDispatchedThisFrame)
    {
        m_nrdHybridHistoryValid = false;
    }

    m_nrdHybridDispatchedThisFrame = false;
    m_nrdRelaxDispatchedThisFrame = false;
    m_nrdConfidenceDispatchedThisFrame = false;
    m_previousGBufferAvailableThisFrame = false;
    m_rtxdiResources.AbandonFrame();

    const bool pathTracePrimaryChanged = runPathTrace && m_previousGBufferPrimary &&
        *m_previousGBufferPrimary != pathTracePrimary;

    if(pathTraceEnteredThisFrame || pathTracePrimaryChanged)
    {
        InvalidatePreviousGBufferHistory();
        m_rtxdiResources.InvalidateHistory();
    }

    if(runPathTrace)
    {
        m_previousGBufferPrimary = pathTracePrimary;
        EnsurePreviousGBufferHistory();
    }

    const Matrix4 currentView = frameView.view;
    const Matrix4 currentProjection = frameView.projection;
    const Matrix4 currentViewProjection = currentProjection * currentView;

    // UPSCALING.2B: the unjittered matrices above identify the camera (accumulation key, motion vectors, overlays,
    // previous-frame state); the render matrices rasterize the G-buffer and reconstruct positions from it.
    const bool jitterApplies = runPathTrace &&
        pathTracePrimary == PathTracePrimary::RasterReSTIRDI;
    // UPSCALING.3C: DLSS mode jitters and uses the DLSS phase policy. UPSCALING.3C.4: only while DLSS can evaluate
    // (available, and its feature not failed for these extents); otherwise the frame is the plain diagnostic resolve,
    // unjittered unless the experimental jitter option asks for it.
    const DlssFeatureStatus& dlssFeature = m_dlssBackend.GetFeatureStatus();
    const bool dlssFeatureFailed = dlssFeature.createResult != 0 && !dlssFeature.active &&
        dlssFeature.renderWidth == m_sceneWidth && dlssFeature.renderHeight == m_sceneHeight &&
        dlssFeature.outputWidth == m_outputWidth && dlssFeature.outputHeight == m_outputHeight;
    const bool dlssAvailable = m_dlssBackend.GetStatus().availability == DlssAvailability::Available &&
        !m_dlssBackend.availabilityOverrideForTesting;
    const bool dlssDenoisedColor = m_pathTraceTemporal || m_dlssColorOverrideForTesting;
    m_dlssFallbackReason = "";

    if(!dlssAvailable)
    {
        m_dlssFallbackReason = "DLSS unavailable";
    }
    else if(m_dlssPresetUnsupported)
    {
        m_dlssFallbackReason = "the preset is not supported at this output resolution";
    }
    else if(dlssFeatureFailed)
    {
        m_dlssFallbackReason = "DLSS feature creation failed";
    }
    else if(!dlssDenoisedColor)
    {
        m_dlssFallbackReason = "the path-tracing denoiser is off (no per-frame denoised colour)";
    }

    // RR.1C: an applied Ray Reconstruction replaces Super Resolution on every frame (never both on one frame).
    m_dlssModeThisFrame = jitterApplies && IsDlssRenderScale(m_renderScale) && m_dlssFailure.empty() &&
        m_dlssFallbackReason[0] == '\0' && !m_rayReconstructionEffective;
    // Stage 4.3/4.5: an unlit startup frame or an empty path-traced frame keeps the DLSS render extent it was sized for; it
    // presents through the ordinary resolve, and DLSS evaluates again with the first lit frame.
    const bool dlssHeldForUnlitFrame = lightingSuppressed || pathTracedSceneEmpty;

    if(IsDlssRenderScale(m_renderScale) && !m_dlssModeThisFrame && m_dlssFailure.empty() && !dlssHeldForUnlitFrame &&
        !m_rayReconstructionEffective)
        FailDlss("Frame eligibility", jitterApplies ? m_dlssFallbackReason : "not an active raster-primary frame");

    // RR.1C: an RR frame is a raster-primary path-traced frame of the NRD Hybrid configuration (whose extraction RR reads;
    // NRD itself is not dispatched). Other lighting modes and unlit frames present through the resolve without a failure;
    // a different denoiser, a failed feature or a lost runtime latch the fallback.
    m_rrModeThisFrame = false;
    m_rrInactiveReason = "";

    if(m_rayReconstructionEffective && m_rrFailure.empty())
    {
        const DlssFeatureStatus& rrFeature = m_dlssBackend.GetRayReconstructionFeatureStatus();
        const bool rrFeatureFailed = rrFeature.createResult != 0 && !rrFeature.active &&
            rrFeature.renderWidth == m_sceneWidth && rrFeature.renderHeight == m_sceneHeight &&
            rrFeature.outputWidth == m_outputWidth && rrFeature.outputHeight == m_outputHeight;

        if(!jitterApplies || dlssHeldForUnlitFrame)
        {
            m_rrInactiveReason = "not a lit raster-primary path-traced frame";
        }
        else if(m_dlssBackend.GetStatus().rayReconstruction.availability != DlssRayReconstructionAvailability::Available)
        {
            FailRayReconstruction("Frame eligibility", "Ray Reconstruction is unavailable");
        }
        else if(m_pathTraceDenoiserMode != PathTraceDenoiserMode::NrdHybrid)
        {
            FailRayReconstruction("Frame eligibility", "Ray Reconstruction replaces the NRD Hybrid denoiser, which is not selected");
        }
        else if(rrFeatureFailed)
        {
            FailRayReconstruction("Feature creation", rrFeature.detail);
        }
        else
        {
            m_rrModeThisFrame = true;
        }
    }

    const bool dlssPhases = m_dlssInputPreparation || m_dlssModeThisFrame;
    // RR.1C: RR frames use at least RayReconstructionMinimumJitterPhases (RR guide 3.6); every other frame keeps its count.
    const std::uint32_t jitterPhaseCount = m_rrModeThisFrame ?
        (std::max)(RayReconstructionMinimumJitterPhases,
            DlssJitterPhaseCount(m_sceneWidth, m_sceneHeight, m_outputWidth, m_outputHeight)) :
        dlssPhases ? DlssJitterPhaseCount(m_sceneWidth, m_sceneHeight, m_outputWidth, m_outputHeight) :
        CameraJitterPhaseCount;
    m_cameraJitterStatus = NextCameraJitter(jitterApplies && (m_cameraJitterOption || m_dlssModeThisFrame ||
        m_rrModeThisFrame), jitterPhaseCount);
    m_debugUI.SetPathTraceCameraJitterReadout(m_cameraJitterStatus.active, m_cameraJitterStatus.phase,
        m_cameraJitterStatus.phaseCount, m_cameraJitterStatus.x, m_cameraJitterStatus.y);
    const Matrix4 renderProjection = m_cameraJitterStatus.active ?
        JitterProjection(currentProjection, m_cameraJitterStatus.x, m_cameraJitterStatus.y, m_sceneWidth, m_sceneHeight) :
        currentProjection;
    const Matrix4 renderViewProjection = m_cameraJitterStatus.active ? renderProjection * currentView :
        currentViewProjection;

    CameraConstants cameraConstants = BuildFrameCameraConstants(
        currentView, currentViewProjection, m_previousView, m_previousViewProjection, m_hasPreviousViewProjection);
    cameraConstants.unjitteredViewProjection = currentViewProjection;
    cameraConstants.viewProjection = renderViewProjection;

    // PSR: guide-only on ReSTIR PT frames with RR (below). PSR's mirror lighting (PSR.2 lighting pair, its SHARC libraries and
    // denoiser variants) ran on the old ReSTIR DI frames only and was retired with them on 2026-12-02.
    m_vertexColorPrimaryThisFrame = UINT_MAX;
    m_psrGBufferTransformsAddress = 0;
    m_psrDenoiseConstantsAddress = 0;
    m_psrGuideOnlyThisFrame = false;
    m_psrGuideOnlyLastFrame = false;
    std::string psrLightingUnavailable;
    m_psrChainThisFrame = options.pathTraceReference.primarySurfaceReplacementChain >= 2u &&
        options.pathTraceReference.maxPathDepth >= 3u ? 2u : 1u;
    // M5.5: guide-only PSR on ReSTIR PT frames with RR. Only the replacement pipeline is needed (no ReSTIR DI lighting
    // libraries): B lights the real mirror primary; the replacement runs after lighting, for RR's guides only.
    const bool psrGuideRequested = runPathTrace && m_restirPtFrameThisFrame &&
        options.pathTraceReference.primarySurfaceReplacementInPlace && options.pathTraceReference.maxPathDepth > 0u;

    if(psrGuideRequested)
    {
        if(!m_rrModeThisFrame)
        {
            psrLightingUnavailable = "ReSTIR PT applies PSR guides with Ray Reconstruction only";
        }
        else
        {
            const std::uint64_t resultsTakenBefore = GetDxrResultsTaken();
            const auto auxiliary = PreparePsrAuxiliary();
            RecordDxrPreparation(auxiliary, true, GetDxrResultsTaken() != resultsTakenBefore);

            if(auxiliary.state == ShaderLibraryPreparationState::Ready)
            {
                m_psrGuideOnlyThisFrame = true;
                m_psrChainThisFrame = options.pathTraceReference.primarySurfaceReplacementChain >= 2u &&
                    options.pathTraceReference.maxPathDepth >= 3u && m_psrInPlaceReplacePass.IsChainAvailable() ? 2u : 1u;
            }
            else
            {
                psrLightingUnavailable = "preparing the PSR replacement pipeline";
            }
        }
    }

    m_psrActiveChain = m_psrGuideOnlyThisFrame ? m_psrChainThisFrame : 0u;
    m_debugUI.SetPsrActiveMode(m_psrActiveChain);
    m_debugUI.SetPsrLightingStatus(psrGuideRequested, psrLightingUnavailable);
    m_psrStatus = {false, m_psrActiveChain, psrLightingUnavailable};

    // On a raster-primary frame the geometry pass measures how far each pixel's decoded point will lie under its surface
    // and stores the lift scale that clears it (PathTracePrimaryRasterLiftScale).
    const bool rasterPrimaryFrame = runPathTrace &&
        pathTracePrimary == PathTracePrimary::RasterReSTIRDI;

    // M5.5: guide-only PSR marks eligibility too (the identity flag; B's shaders strip it), replacing after lighting.
    cameraConstants.psrEligibility = m_psrGuideOnlyThisFrame ? 1u : 0u;
    cameraConstants.primarySurfaceLiftScale = rasterPrimaryFrame ? 1u : 0u;
    // Silhouette parallax occlusion mapping: parallax draws find their triangle's silhouette edges through the records.
    cameraConstants.instanceDataIndex = m_rayTracingScene.GetInstanceDataDescriptorIndex();

    // The path tracer's camera, on every frame: a parallax pixel stores its lift scale in every lighting mode
    // (PathTracePrimaryReliefLiftScale), because its depth lies under the mesh for every pass that traces from it.
    cameraConstants.psrResolution[0] = m_sceneWidth;
    cameraConstants.psrResolution[1] = m_sceneHeight;
    cameraConstants.psrInverseCameraRelativeViewProjection =
        CameraRelativeInverseViewProjection(currentView, renderProjection);
    cameraConstants.psrCameraPosition[0] = frameView.position.x;
    cameraConstants.psrCameraPosition[1] = frameView.position.y;
    cameraConstants.psrCameraPosition[2] = frameView.position.z;
    // UPSCALING.3D: DLSS reconstructs output-resolution texture detail from biased render samples.
    cameraConstants.textureMipBias = 0.0f;
    cameraConstants.maskedDistantCutoutOverride = (std::min)(options.maskedDistantCutoutOverride, 3u);

    // RR.1C: RR frames reconstruct output-resolution detail the same way (log2(render / output), 0 at DLAA).
    if(m_dlssModeThisFrame || m_rrModeThisFrame)
    {
        const float offset = m_dlssMipBiasOffsetForTesting ? *m_dlssMipBiasOffsetForTesting : DlssTextureMipBiasOffset;
        cameraConstants.textureMipBias = std::isnan(offset) ? 0.0f :
            std::log2(static_cast<float>(m_sceneWidth) / static_cast<float>(m_outputWidth)) + offset;
    }

    const Matrix4 previousNrdView = m_hasPreviousNrdCamera ? m_previousNrdView : currentView;

    const Matrix4 previousNrdProjection = m_hasPreviousNrdCamera ? m_previousNrdProjection : currentProjection;

    D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress = m_uploadBuffer.Allocate(
        &cameraConstants, sizeof(CameraConstants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if (cameraConstantsAddress == 0)
    {
        Log::Error("Failed to allocate camera constants.");
        return false;
    }

    ReconstructionConstants reconstructionConstants{};
    reconstructionConstants.inverseViewProjection = cameraConstants.viewProjection.Inverse();

    const Vector3& cameraPosition = frameView.position;

    reconstructionConstants.cameraPosition[0] = cameraPosition.x;
    reconstructionConstants.cameraPosition[1] = cameraPosition.y;
    reconstructionConstants.cameraPosition[2] = cameraPosition.z;

    reconstructionConstants.geometricNormalIndex = m_gBuffer.GetGeometricNormal().GetSRVIndex();

    reconstructionConstants.motionIndex = m_gBuffer.GetMotion().GetSRVIndex();
    reconstructionConstants.skyViewIndex = m_skyEnvironmentThisFrame && m_skyViewBackgroundForTesting &&
        !m_skyAtmosphere.PublishedHdri() ? m_skyAtmosphere.GetPublishedSkyView().GetDescriptorIndex() : 0xFFFFFFFFu;
    // S4: an HDRI sky's background from its background slot once complete (else the published set's equirect, as before).
    reconstructionConstants.backgroundEquirectIndex = m_frameHdriBackground ? m_frameHdriBackground->GetDescriptorIndex() :
        0xFFFFFFFFu;
    // S5: stars, the moon's disk and the cloud shadow.
    reconstructionConstants.skyFrameInfoIndex = m_skyAtmosphere.GetFrameInfoIndex();

    D3D12_GPU_VIRTUAL_ADDRESS reconstructionConstantsAddress = m_uploadBuffer.Allocate(
        &reconstructionConstants, sizeof(ReconstructionConstants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if (reconstructionConstantsAddress == 0)
    {
        Log::Error("Failed to allocate reconstruction constants.");
        return false;
    }

    DirectionalLightConstants lightConstants{};

    const Vector3 lightDirection = light.direction.Normalized();
    lightConstants.direction[0] = lightDirection.x;
    lightConstants.direction[1] = lightDirection.y;
    lightConstants.direction[2] = lightDirection.z;

    lightConstants.intensity = light.intensity;

    lightConstants.color[0] = light.color.x;
    lightConstants.color[1] = light.color.y;
    lightConstants.color[2] = light.color.z;
    // Physical sky S2: the visible sun disk's cos(angular radius) for the background; 2 (never reached) draws none.
    lightConstants.padding = m_skyEnvironmentThisFrame && light.angularRadius > 0.0f ? std::cos(light.angularRadius) : 2.0f;

    D3D12_GPU_VIRTUAL_ADDRESS lightConstantsAddress = m_uploadBuffer.Allocate(
        &lightConstants, sizeof(DirectionalLightConstants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if (lightConstantsAddress == 0)
    {
        Log::Error("Failed to allocate directional light constants.");

        return false;
    }

    // Many-light M2: the table goes to the scene light buffer (copied in this command list, before any consumer), and
    // every consumer binds the same small constants: the light count and the buffer's SRV.
    SceneLightConstants sceneLightConstants{};
    std::string lightPublicationError;
    // Emissive mesh lights (MeshLights.h): on Path Tracing frames, one light per visible emissive object, appended after the
    // scene's Lights in the uploaded table. Only the path tracer reads them (its light count adds the mesh lights;
    // SceneLightConstants keeps the scene's), so pathTraceLighting below is the table every path-tracing consumer reads,
    // and frameLighting the scene's own for everything else.
    std::optional<FrameLighting> meshLighting;
    std::uint64_t pathTraceLightingRevision = lightingRevision;

    if(m_meshLightsEnabled && (m_restirPtFrameThisFrame || (m_meshLightsInReference && runPathTrace)) &&
        m_materialPublication.emissive && m_emissionRenderScale > 0.0f)
    {
        std::string meshLightError;

        if(m_meshLightBuffer.Prepare(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, commandList, m_uploadBuffer,
            scene, m_emissionRenderScale, m_commandContext.GetLastSubmissionFenceValue(),
            m_commandContext.GetCompletedFenceValue(), m_frameMeshLights, meshLightError))
        {
            meshLighting = *activeLighting;
            meshLighting->table.lights.insert(meshLighting->table.lights.end(), m_frameMeshLights.lights.begin(),
                m_frameMeshLights.lights.end());
            meshLighting->table.lightCount += m_frameMeshLights.count;
            FrameLighting::SharedStringList::Strings ids = meshLighting->tableLightIDs.Get();
            ids.resize(activeLighting->table.lightCount);
            ids.insert(ids.end(), m_frameMeshLights.ids.begin(), m_frameMeshLights.ids.end());
            meshLighting->tableLightIDs = std::move(ids);
            // The table's content: the scene's revision and the mesh lights' signature (0 stays unknown).
            pathTraceLightingRevision = lightingRevision == 0 ? 0 :
                (lightingRevision * 1099511628211ull) ^ m_frameMeshLights.signature;
            pathTraceLightingRevision = pathTraceLightingRevision == 0 && lightingRevision != 0 ? 1 :
                pathTraceLightingRevision;

            if(m_meshLightsFailing)
            {
                Log::Info("Emissive mesh lights published again (" + std::to_string(m_frameMeshLights.count) + ").");
                m_meshLightsFailing = false;
            }
        }
        else if(!meshLightError.empty() && !m_meshLightsFailing)
        {
            Log::Warning("Emissive mesh lights off: " + meshLightError);
            m_meshLightsFailing = true;
        }
    }

    const FrameLighting* uploadedLighting = meshLighting ? &*meshLighting : activeLighting;
    const SceneLightBuffer::RecordResult lightBufferResult = m_sceneLightBuffer.Record(m_graphicsDevice.GetDevice(),
        m_resourceDescriptorHeap, commandList, m_uploadBuffer, uploadedLighting->table,
        m_commandContext.GetLastSubmissionFenceValue(), m_commandContext.GetCompletedFenceValue(), sceneLightConstants,
        &lightPublicationError, pathTraceLightingRevision);

    if(lightBufferResult == SceneLightBuffer::RecordResult::Failed)
    {
        Log::Error("Failed to record the scene light buffer: " + lightPublicationError);
        return false;
    }

    m_frameSceneLightBufferIndex = sceneLightConstants.lightCount != 0 ? sceneLightConstants.lightBufferIndex : UINT_MAX;

    // Every consumer outside the path tracer reads the scene's Lights only.
    if(meshLighting && lightBufferResult == SceneLightBuffer::RecordResult::Published)
    {
        sceneLightConstants.lightCount = activeLighting->table.lightCount;
    }

    // Many-light M3: RTXDI's light data is grown here too, before any consumer reads the frame's lights. It holds this
    // frame's lights (the table plus at most the sun and HDRI) and, for history, the committed previous frame's.
    bool tablePublished = lightBufferResult == SceneLightBuffer::RecordResult::Published;
    bool rtxdiHistoryDropped = false;

    if(tablePublished && m_rtxdiResources.IsInitialized())
    {
        // The steady state needs room for this frame's lights and a history at least as large, whether or not the previous
        // frame recorded RTXDI (frames that do not, such as Legacy or preparation frames, commit nothing). Reserving for it
        // keeps the decision below stable from frame to frame.
        const std::size_t currentLights = std::size_t{uploadedLighting->table.lightCount} + 2;
        const std::size_t previousLights = (std::max)(m_rtxdiResources.GetCommittedLightCount(), currentLights);
        const auto reserve = [&](std::size_t previous)
        {
            return m_rtxdiResources.ReserveLightData(m_graphicsDevice.GetDevice(), currentLights, previous,
                m_commandContext.GetLastSubmissionFenceValue(), m_commandContext.GetCompletedFenceValue(),
                lightPublicationError);
        };

        if(!reserve(previousLights))
        {
            // Without history the light data holds only this frame's lights: the table still renders, without temporal
            // reuse, rather than alternating between frames with and without lights. Only if even that fails does the
            // frame go without table lights.
            const std::string historyError = lightPublicationError;
            rtxdiHistoryDropped = reserve(0);
            tablePublished = rtxdiHistoryDropped;
            lightPublicationError = historyError;
        }
    }

    // A table that either buffer cannot hold is not published at all: the whole frame renders without table lights. Every
    // later consumer (history keys, RTXDI, path tracing, GI, mist, NRD) reads frameLighting, which then refers to a sun-only
    // copy (the cached lighting itself is shared and never modified), so they stay consistent; the scene light buffer's copy,
    // if recorded, is never read at count 0. The next frame retries.
    std::optional<FrameLighting> unpublishedLighting;

    if(!tablePublished)
    {
        unpublishedLighting.emplace();
        unpublishedLighting->sun = activeLighting->sun;
        unpublishedLighting->atmosphereSun = activeLighting->atmosphereSun;
        unpublishedLighting->sunObjectID = activeLighting->sunObjectID;
        activeLighting = &*unpublishedLighting;
        lightingRevision = 0;
        pathTraceLightingRevision = 0;
        meshLighting.reset();
        m_frameMeshLights = {};
        m_recordedAdditionalLightCount = 0;
        sceneLightConstants.lightCount = 0;
    }

    // Reservoirs refer to the previous frame's lights. Without the table, or without room for the previous lights, they are
    // dropped; RTXDI's light data then needs only this frame's lights, which the reservation above (or, without the table,
    // its initial allocation of the sun and HDRI) holds.
    if(!tablePublished || rtxdiHistoryDropped)
    {
        m_rtxdiResources.InvalidateHistory();

        if(!m_sceneLightPublicationFailing)
        {
            Log::Error("Scene lights could not be published in full (" + lightPublicationError + "); " +
                (tablePublished ? "rendering without RTXDI temporal reuse" : "rendering without scene lights") +
                " until they can be.");
            m_sceneLightPublicationFailing = true;
            ++m_sceneLightPublicationFailureEpisodes;
        }
    }
    else if(m_sceneLightPublicationFailing)
    {
        Log::Info("Scene lights published again (" + std::to_string(activeLighting->table.lightCount) + " lights).");
        m_sceneLightPublicationFailing = false;
    }

    // Every later consumer reads the frame's final lighting.
    const FrameLighting& frameLighting = *activeLighting;
    // The path tracer's: the scene's with this frame's mesh lights appended (MeshLights.h).
    const FrameLighting& pathTraceLighting = meshLighting ? *meshLighting : frameLighting;

    // Physical sky S1: a re-bake when the effective physical sky, the sun or the camera's altitude moved past the thresholds.
    // It writes the inactive set, which nothing in this frame reads; later passes set their own pipeline state.
    MarkDredStage(commandList, L"Frame: physical sky bake");
    m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::PhysicalSkyBake);
    RecordPhysicalSkyBake(commandList, options, frameLighting, frameView.position, frameIndex);
    m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::PhysicalSkyBake);

    // M4.1: the shared light-sampling structures of exactly this table (same revision), published after it. Disabled by
    // default; M4.2A's experimental libraries read them through the scene light constants.
    // M4.3.5: ReGIR frames are path-traced ReSTIR DI frames with ReGIR requested and more local lights than its threshold.
    m_frameReGIRLocalLights = m_regirRequestedForTesting && PathTraceReferencePass::ReGIRLibrariesRequested() ?
        CountReGIRLocalLights(frameLighting.table) : 0u;
    const bool regirFrame = runPathTrace && pathTracePrimary == PathTracePrimary::RasterReSTIRDI &&
        m_frameReGIRLocalLights > m_regirSettings.localLightThreshold;
    // World-level noise fix: the camera the light sampling's global distribution is weighted for (the path-trace recording
    // sets the same position again later in the frame).
    m_frameCameraPosition[0] = frameView.position.x;
    m_frameCameraPosition[1] = frameView.position.y;
    m_frameCameraPosition[2] = frameView.position.z;
    m_frameLightSamplingConstants = RecordLightSampling(commandList, pathTraceLighting, pathTraceLightingRevision, regirFrame,
        m_restirPtFrameThisFrame);
    ApplySampledIndirectNee(pathTraceLighting, sceneLightConstants);

    const D3D12_GPU_VIRTUAL_ADDRESS sceneLightConstantsAddress = m_uploadBuffer.Allocate(
        &sceneLightConstants, sizeof(SceneLightConstants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if (sceneLightConstantsAddress == 0)
    {
        Log::Error("Failed to allocate scene light constants.");
        return false;
    }

    // These history resets/writes intentionally precede later uploads and recording failures.
    const Vector3 currentLightDirection = light.direction.Normalized();
    const bool sameGILightingRevision = m_hasPreviousGILocalLights && lightingRevision != 0 &&
        lightingRevision == m_previousGILightingRevision;
    bool giLightingChanged = m_hasPreviousGILocalLights && !sameGILightingRevision &&
        !SameLocalLightInputs(m_previousGILocalLights, frameLighting.table);

    if(giLightingChanged)
    {
        m_giSignedCorrectionPass.ResetHistory();
    }

    if(!sameGILightingRevision)
    {
        m_previousGILocalLights = frameLighting.table;
    }

    m_previousGILightingRevision = lightingRevision;
    m_hasPreviousGILocalLights = true;

    if (m_hasPreviousShadowLightDirection)
    {
        const float directionDifference = (currentLightDirection - m_previousShadowLightDirection).Length();

        if (directionDifference > 0.0001f || light.angularRadius != m_previousShadowLightAngularRadius)
        {
            m_legacyLighting.rayTracedShadowPass.ResetHistory();
            m_giSignedCorrectionPass.ResetHistory();
            giLightingChanged = true;
        }
    }

    m_previousShadowLightDirection = currentLightDirection;
    m_previousShadowLightAngularRadius = light.angularRadius;

    m_hasPreviousShadowLightDirection = true;

    if (m_hasPreviousGILight)
    {
        const bool intensityChanged = light.intensity != m_previousGILightIntensity;

        const bool colorChanged = light.color.x != m_previousGILightColor.x ||
                                  light.color.y != m_previousGILightColor.y ||
                                  light.color.z != m_previousGILightColor.z;

        if (intensityChanged || colorChanged)
        {
            m_giSignedCorrectionPass.ResetHistory();
            giLightingChanged = true;
        }
    }

    m_previousGILightIntensity = light.intensity;
    m_previousGILightColor = light.color;
    m_hasPreviousGILight = true;

    ShadowConstants shadowConstants{};
    shadowConstants.inverseViewProjection = reconstructionConstants.inverseViewProjection;

    if (m_hasPreviousViewProjection)
    {
        shadowConstants.previousViewProjection = m_previousViewProjection;
        shadowConstants.previousInverseViewProjection = m_previousViewProjection.Inverse();
    }
    else
    {
        shadowConstants.previousViewProjection = cameraConstants.viewProjection;
        shadowConstants.previousInverseViewProjection = reconstructionConstants.inverseViewProjection;
    }

    shadowConstants.lightDirection[0] = lightDirection.x;
    shadowConstants.lightDirection[1] = lightDirection.y;
    shadowConstants.lightDirection[2] = lightDirection.z;
    shadowConstants.depthIndex = m_gBuffer.GetDepth().GetSRVIndex();

    shadowConstants.surfaceIndex = m_gBuffer.GetSurface().GetSRVIndex();

    shadowConstants.geometricNormalIndex = m_gBuffer.GetGeometricNormal().GetSRVIndex();
    shadowConstants.instanceDataIndex = m_rayTracingScene.GetInstanceDataDescriptorIndex();
    shadowConstants.materialBufferIndex = CurrentMaterialBuffer().GetDescriptorIndex();
    shadowConstants.lightAngularRadius = light.angularRadius;

    shadowConstants.frameIndex = m_shadowSampleIndex++;
    shadowConstants.historyIndex = m_legacyLighting.rayTracedShadowPass.GetVisibilityTexture().GetDescriptorIndex();
    shadowConstants.previousDepthIndex = m_legacyLighting.rayTracedShadowPass.GetPreviousDepthIndex();
    shadowConstants.outputDepthIndex = m_legacyLighting.rayTracedShadowPass.GetOutputDepthIndex();

    shadowConstants.previousHistoryLengthIndex = m_legacyLighting.rayTracedShadowPass.GetPreviousHistoryLengthIndex();
    shadowConstants.outputHistoryLengthIndex = m_legacyLighting.rayTracedShadowPass.GetOutputHistoryLengthIndex();
    shadowConstants.accumulatedFrameCount = m_legacyLighting.rayTracedShadowPass.GetAccumulatedFrameCount();

    ReflectionConstants reflectionConstants{};

    reflectionConstants.inverseViewProjection = reconstructionConstants.inverseViewProjection;
    reflectionConstants.cameraPosition[0] = cameraPosition.x;
    reflectionConstants.cameraPosition[1] = cameraPosition.y;
    reflectionConstants.cameraPosition[2] = cameraPosition.z;

    reflectionConstants.depthIndex = m_gBuffer.GetDepth().GetSRVIndex();
    reflectionConstants.surfaceIndex = m_gBuffer.GetSurface().GetSRVIndex();
    reflectionConstants.geometricNormalIndex = m_gBuffer.GetGeometricNormal().GetSRVIndex();
    reflectionConstants.instanceDataIndex = m_rayTracingScene.GetInstanceDataDescriptorIndex();

    reflectionConstants.materialBufferIndex = CurrentMaterialBuffer().GetDescriptorIndex();
    reflectionConstants.environmentIndex = ActiveEnvironment().GetSourceTexture().GetDescriptorIndex();
    reflectionConstants.brdfIntegrationLUTIndex = m_brdfIntegrationLUT.GetDescriptorIndex();

    reflectionConstants.ggxAverageAlbedoLUTIndex = m_ggxAverageAlbedoLUT.GetDescriptorIndex();

    reflectionConstants.frameIndex = m_reflectionSampleIndex++;
    reflectionConstants.environmentCubemapIndex = FrameReflectionCube().GetDescriptorIndex();

    reflectionConstants.diffuseIrradianceIndex = ActiveEnvironment().GetDiffuseIrradiance().GetDescriptorIndex();
    reflectionConstants.ggxMultiscatterIrradianceIndex =

        ActiveEnvironment().GetGGXMultiscatterIrradiance().GetDescriptorIndex();
    reflectionConstants.materialIndex = m_gBuffer.GetMaterial().GetSRVIndex();
    reflectionConstants.importanceConditionalCDFIndex =

        ActiveEnvironment().GetImportanceConditionalCDF().GetDescriptorIndex();

    reflectionConstants.importanceMarginalCDFIndex = ActiveEnvironment().GetImportanceMarginalCDF().GetDescriptorIndex();
    reflectionConstants.importanceWidth = ActiveEnvironment().GetImportanceWidth();
    reflectionConstants.importanceHeight = ActiveEnvironment().GetImportanceHeight();
    reflectionConstants.importanceTotalWeight = ActiveEnvironment().GetImportanceTotalWeight();

    // Unjittered: the next frame's motion vectors exclude jitter.
    m_previousViewProjection = currentViewProjection;
    m_previousView = cameraConstants.view;
    m_hasPreviousViewProjection = true;

    D3D12_GPU_VIRTUAL_ADDRESS shadowConstantsAddress = m_uploadBuffer.Allocate(
        &shadowConstants, sizeof(ShadowConstants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if (shadowConstantsAddress == 0)
    {
        Log::Error("Failed to allocate ray traced shadow constants.");
        return false;
    }

    D3D12_GPU_VIRTUAL_ADDRESS reflectionConstantsAddress = m_uploadBuffer.Allocate(
        &reflectionConstants, sizeof(ReflectionConstants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if (reflectionConstantsAddress == 0)
    {
        Log::Error("Failed to allocate ray traced reflection constants.");
        return false;
    }

    GIConstants giConstants{};
    giConstants.inverseViewProjection = reconstructionConstants.inverseViewProjection;
    giConstants.depthIndex = m_gBuffer.GetDepth().GetSRVIndex();
    giConstants.surfaceIndex = m_gBuffer.GetSurface().GetSRVIndex();

    giConstants.geometricNormalIndex = m_gBuffer.GetGeometricNormal().GetSRVIndex();
    giConstants.fullResolution[0] = m_sceneWidth;
    giConstants.fullResolution[1] = m_sceneHeight;
    giConstants.frameIndex = reflectionConstants.frameIndex;

    giConstants.instanceDataIndex = reflectionConstants.instanceDataIndex;
    giConstants.materialBufferIndex = reflectionConstants.materialBufferIndex;
    giConstants.environmentIndex = reflectionConstants.environmentIndex;
    giConstants.diffuseIrradianceIndex = ActiveEnvironment().GetDiffuseIrradiance().GetDescriptorIndex();

    giConstants.diffuseIrradianceArrayIndex = ActiveEnvironment().GetDiffuseIrradianceArrayIndex();
    giConstants.importanceConditionalCDFIndex = ActiveEnvironment().GetImportanceConditionalCDF().GetDescriptorIndex();
    giConstants.importanceMarginalCDFIndex = ActiveEnvironment().GetImportanceMarginalCDF().GetDescriptorIndex();
    giConstants.importanceWidth = ActiveEnvironment().GetImportanceWidth();
    giConstants.importanceHeight = ActiveEnvironment().GetImportanceHeight();
    giConstants.importanceTotalWeight = ActiveEnvironment().GetImportanceTotalWeight();

    if (runSignedCorrection)
    {
        giConstants.signedCorrectionIndex = m_giSignedCorrectionPass.GetSignedCorrectionTexture().GetUAVIndex();
    }

    const D3D12_GPU_VIRTUAL_ADDRESS giConstantsAddress =
        m_uploadBuffer.Allocate(&giConstants, sizeof(GIConstants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if (giConstantsAddress == 0)
    {
        Log::Error("Failed to allocate ray traced GI constants.");
        return false;
    }

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = presentationTarget.resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;

    barrier.Transition.StateBefore = presentationTarget.idleState;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;

    commandList->ResourceBarrier(1, &barrier);

    ID3D12DescriptorHeap* descriptorHeaps[] = {m_resourceDescriptorHeap.GetHeap()};
    commandList->SetDescriptorHeaps(1, descriptorHeaps);

    commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = presentationTarget.rtv;

    D3D12_VIEWPORT viewport{};
    viewport.TopLeftX = 0.0f;
    viewport.TopLeftY = 0.0f;
    viewport.Width = static_cast<float>(m_sceneWidth);

    viewport.Height = static_cast<float>(m_sceneHeight);
    viewport.MinDepth = 0.0f;
    viewport.MaxDepth = 1.0f;

    commandList->RSSetViewports(1, &viewport);

    D3D12_RECT scissor{};
    scissor.left = 0;
    scissor.top = 0;
    scissor.right = static_cast<LONG>(m_sceneWidth);

    scissor.bottom = static_cast<LONG>(m_sceneHeight);

    commandList->RSSetScissorRects(1, &scissor);

    const float clearColor[] = {0.1f, 0.2f, 0.4f, 1.0f};

    commandList->ClearRenderTargetView(rtvHandle, clearColor, 0, nullptr);

    MarkDredStage(commandList, L"Frame: geometry");
    m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::Geometry);

    // Selection uses geometry depth before EndGeometryPass transitions the G-buffer for consumers.
    BeginGeometryPass(commandList);

    if(m_triangleDensity)
    {
        const auto counters = m_geometryCounters.Begin(m_graphicsDevice.GetDevice(), commandList, frameIndex);
        m_currentFrameStatistics.geometryTrianglesDrawn = counters.IAPrimitives;
        m_currentFrameStatistics.geometryTrianglesInFrame = counters.CPrimitives;
        m_currentFrameStatistics.geometryPixelShaderRuns = counters.PSInvocations;
        m_currentFrameStatistics.renderPixels = std::uint64_t{m_sceneWidth} * m_sceneHeight;
    }
    else
    {
        m_geometryCounters.Skip(frameIndex);
    }

    const RenderSlotView slots(scene);
    // Occlusion culling (C1-C3): frustum culling of every slot, then GPU two-pass Hi-Z occlusion culling of the draws that
    // remain (RecordGeometryDraws). Ray tracing still sees every slot.
    RecordGeometryDraws(commandList, slots, cameraConstants, cameraConstantsAddress);
    RecordPathTracedGlassDraws(commandList, cameraConstantsAddress);

    if(m_triangleDensity)
    {
        m_geometryCounters.End(commandList, frameIndex);
    }

    m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::Geometry);
    MarkDredStage(commandList, L"Frame: selection mask");
    RecordSceneSelectionMask(commandList, scene, options, cameraConstantsAddress);

    EndGeometryPass(commandList);
    ResolveEditorOverlayDepth(commandList, cameraConstants.unjitteredViewProjection,
        !slots.GetChangedTransforms().empty() || !slots.GetChangedPresentationTransforms().empty());
    // Forward transparency F0: the emissive pass, on frames whose lighting adds its target (Legacy, Path Tracing's raster
    // primary); Reference's camera rays add emission at their own hits.
    // Materials author emission in nits; lights and the environment are stored at the reference exposure's render scale.
    m_emissionRenderScale = float(Photometry::RenderScale((options.GetLighting() ? options.GetLighting()->lightingSettings :
        m_frameViewSettings->GetLightingSettings()).referenceEV100));
    m_emissionThisFrame = (runPathTrace ? rasterPrimaryFrame : legacyLightingAllowed) &&
        RecordEmissionPass(commandList, cameraConstantsAddress);
    m_layerMapsThisFrame = runPathTrace && rasterPrimaryFrame && RecordLayerMapPass(commandList, cameraConstantsAddress);
    m_vertexColorPrimaryThisFrame = runPathTrace && rasterPrimaryFrame ?
        RecordVertexColorPass(commandList, cameraConstantsAddress) : UINT_MAX;
    m_psrInPlaceReplacedLastFrame = false;

    constexpr float nrdDenoisingRange = 1000.0f;
    bool runNrd = false;
    bool runNative = false;
    const bool limiterEnabled = options.contributionLimiter;

    Texture* debugTexture = nullptr;
    RenderTarget* debugRenderTarget = nullptr;
#if PATH_TRACE_SHARC_SPATIAL_DIAGNOSTIC != 0
    if(!runPathTrace || !m_sharcSettings.enabled)
    {
        m_sharcDiagnosticPresentedThisFrame = false;
    }
#endif

    // NRD.3: a cleared diagnostic request frees its textures (one GPU wait, before this frame records anything that
    // could reference them). NRD.4B: path-traced REBLUR owns the same preparation textures while it is the denoiser, so
    // they are kept then (released on the first frame of another mode).
    // ER.1 Phase 3: a retained path-traced REBLUR keeps them for its next activation.
    if(!m_nrdPathTraceDiagnostic && m_pathTraceDenoiserMode != PathTraceDenoiserMode::NrdReblur &&
        !m_nrdPathTraceDenoiser.IsInitialized())
    {
        ReleaseNrdPathTraceDiagnostic();
    }

    // HYBRID.3: the same for the hybrid diagnostic's instance and preparation. HYBRID.5: the selected hybrid holds them as
    // well.
    const bool hybridSelected = m_pathTraceDenoiserMode == PathTraceDenoiserMode::NrdHybrid;

    if(!hybridSelected)
    {
        m_nrdHybridPresentedLastFrame = false;
    }

    // M0c.3 Phase B: a deselected hybrid is kept by NRD retention (evicted after the grace period, never waiting) instead of
    // being released here with a GPU wait. Like an inactive RELAX, its next frame starts with CLEAR_AND_RESTART.
    if(!m_nrdHybridDispatchDiagnostic && !hybridSelected && m_nrdHybridDenoiser.IsInitialized())
    {
        m_nrdHybridInstanceNew = true;
        m_nrdHybridHistoryValid = false;
    }

    // NRD.RELAX.2: the same for the RELAX preparation diagnostic. NRD.RELAX.3: the RELAX dispatch diagnostic uses the same
    // preparation and raw distance, and holds its own instance.
    // NRD.RELAX.4: the selected RELAX holds the instance and the preparation as well.
    const bool relaxSelected = m_pathTraceDenoiserMode == PathTraceDenoiserMode::NrdRelax;

    if(!relaxSelected)
    {
        m_nrdRelaxPresentedLastFrame = false;
    }

    // ER.1 Phase 3: an inactive RELAX keeps its instance, preparation and raw-distance producer until resize, an
    // incompatible configuration or shutdown. It is marked new, so its next frame starts with CLEAR_AND_RESTART exactly as
    // a recreated instance did; nothing of its earlier history is reused.
    if(!m_nrdRelaxDispatchDiagnostic && !relaxSelected && m_nrdRelaxDenoiser.IsInitialized())
    {
        m_nrdRelaxInstanceNew = true;
        m_nrdRelaxHistoryValid = false;
    }

    if(!m_nrdRelaxDispatchDiagnostic)
    {
        ReleaseNrdRelaxDiagnosticTexture();
    }

    // NRD.4B, ER.1 Phase 3: an inactive path-traced REBLUR is kept the same way.
    if(m_pathTraceDenoiserMode != PathTraceDenoiserMode::NrdReblur)
    {
        m_nrdPathTracePresentedLastFrame = false;

        if(m_nrdPathTraceDenoiser.IsInitialized())
        {
            m_nrdPathTraceInstanceNew = true;
            m_nrdPathTraceHistoryValid = false;
        }
    }

    // ER.1 Phase 3.1: this recording's NRD groups are marked used; an inactive one may be evicted (never waiting).
    UpdateNrdRetention(runPathTrace);

    if(runPathTrace)
    {
        // The path tracer replaces lighting only; the G-buffer above still feeds selection outlines and
        // overlay depth testing, and is the raster primary's first vertex (EndGeometryPass left it readable).
        // No legacy lighting pass is recorded; legacy histories reset when the mode is left.
        // reconstructionConstants.inverseViewProjection inverts the render (rasterization) view-projection.
        // NRD.2: path tracing never uses the hybrid mode's NRD instances. ER.1 Phase 3: they are kept for the next Legacy
        // frame, which restarts them with CLEAR_AND_RESTART (m_nrdExecutedLastFrame is false after a path-traced frame).

        MarkDredStage(commandList, L"Frame: path tracing");

        if(m_restirPtFrameThisFrame)
        {
            PrepareReSTIRPTTransforms(scene);
        }

        if(!RecordPathTraceReference(commandList, frameIndex, pathTracePrimary, currentView, renderProjection,
            currentProjection, reconstructionConstants.inverseViewProjection, frameView.position, pathTraceLighting,
            sceneLightConstantsAddress, options.pathTraceReference))
        {
            return false;
        }

        if(m_abortFrameAfterReGIRForTesting &&
            (!m_abortFrameRequiresReGIRForTesting || m_pathTraceReferencePass.RecordedReGIR()))
        {
            m_abortFrameAfterReGIRForTesting = false;
            m_abortedFrameForTesting = AbortTrackedRecording();
            return false;
        }

        // The G-buffer is final here; the copy precedes tone mapping and the Editor overlays and restores
        // every G-buffer state it changes. Its camera reconstructs positions from it, so it is the render projection.
        const PreviousGBufferCamera copiedCamera{currentView, renderProjection,
            CameraRelativeInverseViewProjection(currentView, renderProjection), frameView.position};
        m_previousGBufferAvailableThisFrame = m_previousGBufferValid;
        MarkDredStage(commandList, L"Frame: previous G-buffer copy");
        RecordPreviousGBufferCopy(commandList, copiedCamera);

        // M5.5 guide-only PSR (ReSTIR PT + RR): the in-place replacement after lighting and after the history copy, so
        // only RR's guides and the later passes see the virtual surfaces (B's estimator and its history never do).
        if(m_psrGuideOnlyThisFrame && m_restirPtFrameLastFrame)
        {
            MarkDredStage(commandList, L"Frame: PSR guide-only replacement");
            m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::PsrInPlaceReplace);
            m_psrInPlaceReplacedLastFrame = RecordPsrInPlaceReplacement(commandList, scene, currentView, renderProjection,
                frameView.position, cameraConstants);
            m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::PsrInPlaceReplace);
            m_psrGuideOnlyLastFrame = m_psrInPlaceReplacedLastFrame;
        }
    }
    // Preserve the fixed AO -> shadows -> reflections -> GI -> denoise -> lighting order.
    else if (legacyLightingAllowed)
    {
        const uint32_t aoWidth = (m_sceneWidth + 1u) / 2u;
        const uint32_t aoHeight = (m_sceneHeight + 1u) / 2u;

        if (runAO)
        {
            AOConstants aoConstants{};

            aoConstants.inverseViewProjection = reconstructionConstants.inverseViewProjection;
            aoConstants.depthIndex = m_gBuffer.GetDepth().GetSRVIndex();
            aoConstants.surfaceIndex = m_gBuffer.GetSurface().GetSRVIndex();
            aoConstants.geometricNormalIndex = m_gBuffer.GetGeometricNormal().GetSRVIndex();
            aoConstants.frameIndex = reflectionConstants.frameIndex;

            aoConstants.maxDistance = aoRadius;

            aoConstants.originBias = 0.01f;
            aoConstants.rayTMin = 0.001f;
            aoConstants.instanceDataIndex = shadowConstants.instanceDataIndex;
            aoConstants.materialBufferIndex = shadowConstants.materialBufferIndex;

            if (!RecordAmbientOcclusionPasses(commandList, frameIndex, aoConstants, shadowConstants, aoWidth, aoHeight))
            {
                return false;
            }
        }

        m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::RayTracedShadows);

        m_legacyLighting.rayTracedShadowPass.Execute(m_commandContext.GetRayTracingCommandList(), m_resourceDescriptorHeap,
                                      m_rayTracingScene, shadowConstantsAddress, m_sceneWidth, m_sceneHeight);

        m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::RayTracedShadows);

        constexpr D3D12_RESOURCE_STATES shaderReadState =

            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

        ActiveEnvironment().GetSourceTexture().Transition(commandList, shaderReadState);

        ActiveEnvironment().GetCubemap().Transition(commandList, shaderReadState);
        FrameReflectionCube().Transition(commandList, shaderReadState);
        ActiveEnvironment().GetDiffuseIrradiance().Transition(commandList, shaderReadState);
        ActiveEnvironment().GetGGXMultiscatterIrradiance().Transition(commandList, shaderReadState);
        m_brdfIntegrationLUT.Transition(commandList, shaderReadState);
        m_ggxAverageAlbedoLUT.Transition(commandList, shaderReadState);

        m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::RayTracedReflections);

        m_legacyLighting.rayTracedReflectionPass.Execute(m_commandContext.GetRayTracingCommandList(), m_resourceDescriptorHeap,
                                          m_rayTracingScene, reflectionConstantsAddress, lightConstantsAddress, m_sceneWidth,
                                          m_sceneHeight);

        m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::RayTracedReflections);

        const uint32_t giWidth = (m_sceneWidth + 1u) / 2u;
        const uint32_t giHeight = (m_sceneHeight + 1u) / 2u;

        m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::RayTracedGI);

        if (runSignedCorrection)
        {
            m_giSignedCorrectionPass.GetSignedCorrectionTexture().Transition(commandList,
                                                                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }

        m_legacyLighting.rayTracedGIPass.Execute(m_commandContext.GetRayTracingCommandList(), m_resourceDescriptorHeap, m_rayTracingScene,
                                  giConstantsAddress, lightConstantsAddress, sceneLightConstantsAddress, giWidth, giHeight);

        m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::RayTracedGI);

        Texture* giNrdInput = &m_legacyLighting.rayTracedGIPass.GetRawGITexture();

        bool signedGIReconstructed = false;

        if (runSignedCorrection)
        {
            m_giSignedCorrectionPass.GetSignedCorrectionTexture().Transition(
                commandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

            if (!m_giSignedCorrectionPass.Execute(commandList, m_uploadBuffer, m_gBuffer, currentView, currentProjection))
            {
                m_giSignedCorrectionPass.ResetHistory();
                Log::Error("Failed to execute signed GI correction accumulation.");
                return false;
            }

            if (!m_giSignedCorrectionPass.Reconstruct(commandList, m_uploadBuffer, m_gBuffer,
                                                      ActiveEnvironment().GetDiffuseIrradiance(),
                                                      m_legacyLighting.rayTracedGIPass.GetRawGITexture()))
            {
                Log::Error("Failed to reconstruct signed GI irradiance.");
                return false;
            }

            giNrdInput = &m_giSignedCorrectionPass.GetReconstructedTexture();
            signedGIReconstructed = true;
        }

        const ReflectionDenoiserMode reflectionMode = options.reflectionDenoiser;
        runNrd = reflectionMode == ReflectionDenoiserMode::Nrd;

        switch (debugView)
        {
        case ToneMapDebugView::NrdViewZ:
        case ToneMapDebugView::NrdNormal:
        case ToneMapDebugView::NrdRoughness:
        case ToneMapDebugView::NrdMotion:
        case ToneMapDebugView::NrdSpecularRadiance:
        case ToneMapDebugView::NrdHitDistance:
        case ToneMapDebugView::NrdResolvedReflection:
        case ToneMapDebugView::GIDenoised:
            runNrd = true;
            break;
        default:
            break;
        }

        // Native mode can coexist with NRD forced by RTGI or debug output.
        runNrd = runNrd || options.enableRTGI;
        runNative = reflectionMode == ReflectionDenoiserMode::Native;

        const bool resetNrdHistory =
            !m_hasPreviousNrdCamera || !m_nrdExecutedLastFrame || limiterEnabled != m_previousContributionLimiterEnabled;
        // Restart diffuse NRD history when signed production GI resumes after being inactive.
        const bool resetGIHistory = resetNrdHistory || giLightingChanged ||
            runSignedCorrection != m_signedCorrectionExecutedLastFrame;

        if (runNrd)
        {
            if (!EnsureHybridNrdDenoisers())
            {
                return false;
            }

            m_nrdReflectionDenoiser.NewFrame();
            m_nrdGIDenoiser.NewFrame();

            // The hybrid mode never jitters; NRD reads its motion as stored by NrdPreparePass (scale 1, 2.5D).
            NrdDenoiser::FrameSettings nrdSettings;
            nrdSettings.view = currentView;
            nrdSettings.projection = currentProjection;
            nrdSettings.previousView = previousNrdView;
            nrdSettings.previousProjection = previousNrdProjection;
            nrdSettings.frameIndex = m_nrdFrameIndex;
            nrdSettings.denoisingRange = nrdDenoisingRange;
            nrdSettings.accumulationMode =
                resetNrdHistory ? nrd::AccumulationMode::CLEAR_AND_RESTART : nrd::AccumulationMode::CONTINUE;

            if (!m_nrdReflectionDenoiser.SetCommonSettings(nrdSettings))
            {
                return false;
            }

            if (!m_nrdReflectionDenoiser.SetDenoiserSettings(HybridNrdReflectionIdentifier, HybridNrdReflectionSettings()))
            {
                Log::Error("Failed to configure NRD specular REBLUR settings.");
                return false;
            }

            nrdSettings.accumulationMode =
                resetGIHistory ? nrd::AccumulationMode::CLEAR_AND_RESTART : nrd::AccumulationMode::CONTINUE;

            if (!m_nrdGIDenoiser.SetCommonSettings(nrdSettings))
            {
                return false;
            }

            if (!m_nrdGIDenoiser.SetDenoiserSettings(HybridNrdGIIdentifier, HybridNrdGISettings()))
            {
                Log::Error("Failed to configure NRD diffuse REBLUR settings.");
                return false;
            }

            Texture* nrdInput = &m_legacyLighting.rayTracedReflectionPass.GetRawReflectionTexture();

            if (limiterEnabled)
            {
                m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex,
                                                   GpuTimestampProfiler::Region::ReflectionContributionLimiter);

                const bool limited =
                    m_legacyLighting.reflectionContributionLimitPass.Execute(commandList, *nrdInput, m_uploadBuffer, m_sceneWidth, m_sceneHeight);
                m_gpuTimestampProfiler.EndRegion(commandList, frameIndex,
                                                 GpuTimestampProfiler::Region::ReflectionContributionLimiter);

                if (!limited)
                {
                    Log::Error("Failed to execute reflection contribution limiter.");
                    return false;
                }

                nrdInput = &m_legacyLighting.reflectionContributionLimitPass.GetOutputTexture();
            }

            m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdPrepare);

            m_legacyLighting.nrdReflectionPreparePass.ExecuteReflections(
                commandList, m_gBuffer, *nrdInput, m_legacyLighting.rayTracedReflectionPass.GetSpecularTrackingDistanceTexture(),
                m_uploadBuffer, reconstructionConstants.inverseViewProjection, currentView,
                CurrentMaterialBuffer().GetDescriptorIndex(), m_sceneWidth, m_sceneHeight, nrdDenoisingRange);

            m_legacyLighting.nrdGIPreparePass.ExecuteGI(commandList, m_gBuffer, *giNrdInput, m_legacyLighting.rayTracedGIPass.GetHitDistanceTexture(),
                                         m_uploadBuffer, reconstructionConstants.inverseViewProjection, currentView,
                                         CurrentMaterialBuffer().GetDescriptorIndex(), m_sceneWidth, m_sceneHeight, giWidth, giHeight,
                                         nrdDenoisingRange);

            m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdPrepare);

            m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdReblurSpecular);

            NrdDenoiser::Inputs reflectionInputs;
            reflectionInputs.motion = m_legacyLighting.nrdReflectionPreparePass.GetMotionTexture().GetResource();
            reflectionInputs.normalRoughness = &m_legacyLighting.nrdReflectionPreparePass.GetNormalRoughnessTexture();
            reflectionInputs.viewZ = &m_legacyLighting.nrdReflectionPreparePass.GetViewZTexture();
            reflectionInputs.specularRadianceHitDistance = &m_legacyLighting.nrdReflectionPreparePass.GetSpecRadianceHitDistTexture();
            m_nrdReflectionDenoiser.Denoise(commandList, HybridNrdReflectionIdentifier, reflectionInputs);

            m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdReblurSpecular);

            m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdReblurDiffuse);

            NrdDenoiser::Inputs giInputs;
            giInputs.motion = m_legacyLighting.nrdGIPreparePass.GetMotionTexture().GetResource();
            giInputs.normalRoughness = &m_legacyLighting.nrdGIPreparePass.GetNormalRoughnessTexture();
            giInputs.viewZ = &m_legacyLighting.nrdGIPreparePass.GetViewZTexture();
            giInputs.diffuseRadianceHitDistance = &m_legacyLighting.nrdGIPreparePass.GetDiffRadianceHitDistTexture();
            m_nrdGIDenoiser.Denoise(commandList, HybridNrdGIIdentifier, giInputs);

            m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdReblurDiffuse);

            commandList->SetDescriptorHeaps(1, descriptorHeaps);

            m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdResolve);

            m_legacyLighting.nrdReflectionResolvePass.Execute(commandList, m_gBuffer,
                                               m_nrdReflectionDenoiser.GetSpecularOutput(HybridNrdReflectionIdentifier),
                                               m_uploadBuffer, reconstructionConstants.inverseViewProjection, currentView,
                                               CurrentMaterialBuffer().GetDescriptorIndex(), m_sceneWidth, m_sceneHeight);

            m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdResolve);

            m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdDiffuseResolve);
            m_legacyLighting.nrdDiffuseResolvePass.Execute(commandList, m_gBuffer, m_nrdGIDenoiser.GetDiffuseOutput(HybridNrdGIIdentifier),
                                            m_legacyLighting.nrdGIPreparePass.GetViewZTexture(), *giNrdInput, m_uploadBuffer, m_sceneWidth, m_sceneHeight,
                                            nrdDenoisingRange);

            m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::NrdDiffuseResolve);

            m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::GISpatialDenoise);
            m_legacyLighting.giSpatialDenoisePass.Execute(commandList, m_gBuffer, m_legacyLighting.nrdDiffuseResolvePass.GetOutputTexture(),
                                           m_uploadBuffer, m_sceneWidth, m_sceneHeight);
            m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::GISpatialDenoise);
        }

        if (runNative)
        {
            if (!m_nativeReflectionExecutedLastFrame)
            {
                m_legacyLighting.rayTracedReflectionTemporalPass.ResetHistory();
            }

            m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::ReflectionTemporal);
            m_legacyLighting.rayTracedReflectionTemporalPass.Execute(commandList, m_legacyLighting.rayTracedReflectionPass.GetRawReflectionTexture(),
                                                      m_gBuffer, m_uploadBuffer, reflectionConstants.inverseViewProjection,
                                                      shadowConstants.previousViewProjection,
                                                      shadowConstants.previousInverseViewProjection, m_sceneWidth, m_sceneHeight);

            m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::ReflectionTemporal);

            m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::ReflectionDenoise);
            m_legacyLighting.rayTracedReflectionDenoisePass.Execute(commandList, m_legacyLighting.rayTracedReflectionTemporalPass.GetReflectionTexture(),
                                                     m_legacyLighting.rayTracedReflectionPass.GetHitDistanceTexture(), m_gBuffer,
                                                     m_uploadBuffer, reflectionConstants.inverseViewProjection, m_sceneWidth,
                                                     m_sceneHeight);
            m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::ReflectionDenoise);
        }

        Texture& finalReflection = reflectionMode == ReflectionDenoiserMode::Nrd
                                       ? m_legacyLighting.nrdReflectionResolvePass.GetOutputTexture()
                                       : m_legacyLighting.rayTracedReflectionDenoisePass.GetFilteredReflectionTexture();

        m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::ShadowDenoise);

        m_legacyLighting.shadowDenoisePass.Execute(commandList, m_legacyLighting.rayTracedShadowPass.GetVisibilityTexture(), m_gBuffer, m_uploadBuffer,
                                    reconstructionConstants.inverseViewProjection, m_sceneWidth, m_sceneHeight);

        m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::ShadowDenoise);

        m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::DeferredLighting);

        EnvironmentMap& environment = ActiveEnvironment();
        m_deferredLightingPass.Execute(
            commandList, m_gBuffer, CurrentMaterialBuffer(), environment.GetSourceTexture(), FrameReflectionCube(),
            environment.GetDiffuseIrradiance(), m_brdfIntegrationLUT, m_ggxAverageAlbedoLUT,
            environment.GetGGXMultiscatterIrradiance(), m_legacyLighting.shadowDenoisePass.GetFilteredVisibilityTexture(),
            finalReflection, m_legacyLighting.giSpatialDenoisePass.GetOutputTexture(), m_legacyLighting.aoResolvePass.GetOutputTexture(),
            options.enableRTGI, options.rtgiContactAOStrength, m_sceneColor, reconstructionConstantsAddress,
            lightConstantsAddress, sceneLightConstantsAddress, static_cast<unsigned int>(debugView),
            m_debugUI.IsShadingNormalCorrectionEnabled());

        m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::DeferredLighting);

        switch (debugView)
        {
        case ToneMapDebugView::GBufferWorldNormal:
            debugRenderTarget = &m_gBuffer.GetSurface();
            break;
        case ToneMapDebugView::GBufferAlbedo:
            debugRenderTarget = &m_gBuffer.GetMaterial();
            break;
        case ToneMapDebugView::GBufferMotion:
            debugRenderTarget = &m_gBuffer.GetMotion();
            break;
        case ToneMapDebugView::SpecularTrackingDistance:
            debugTexture = &m_legacyLighting.rayTracedReflectionPass.GetSpecularTrackingDistanceTexture();
            break;
        case ToneMapDebugView::NrdViewZ:
            debugTexture = &m_legacyLighting.nrdReflectionPreparePass.GetViewZTexture();
            break;
        case ToneMapDebugView::NrdNormal:
        case ToneMapDebugView::NrdRoughness:
            debugTexture = &m_legacyLighting.nrdReflectionPreparePass.GetNormalRoughnessTexture();
            break;
        case ToneMapDebugView::NrdMotion:
            debugTexture = &m_legacyLighting.nrdReflectionPreparePass.GetMotionTexture();
            break;
        case ToneMapDebugView::NrdSpecularRadiance:
        case ToneMapDebugView::NrdHitDistance:
            debugTexture = &m_legacyLighting.nrdReflectionPreparePass.GetSpecRadianceHitDistTexture();
            break;
        case ToneMapDebugView::NrdResolvedReflection:
            debugTexture = &m_legacyLighting.nrdReflectionResolvePass.GetOutputTexture();
            break;

        case ToneMapDebugView::SelectionMask:
            debugRenderTarget = &m_selectionMask;
            break;
        case ToneMapDebugView::GIRaw:
            debugTexture = &m_legacyLighting.rayTracedGIPass.GetRawGITexture();

            break;
        case ToneMapDebugView::GIHitDistance:
            debugTexture = &m_legacyLighting.rayTracedGIPass.GetHitDistanceTexture();
            break;
        case ToneMapDebugView::GIDenoised:
            debugTexture = &m_legacyLighting.giSpatialDenoisePass.GetOutputTexture();
            break;
        case ToneMapDebugView::GISignedReconstructed:
            // A null debug input safely falls back to normal rendering in ToneMapPass.

            if (runSignedCorrection && signedGIReconstructed)
            {
                debugTexture = &m_giSignedCorrectionPass.GetReconstructedTexture();
            }

            break;
        case ToneMapDebugView::AORaw:
            debugTexture = &m_legacyLighting.rayTracedAOPass.GetRawAOTexture();
            break;
        case ToneMapDebugView::AOTemporal:
            debugTexture = &m_legacyLighting.aoTemporalPass.GetAccumulatedAOTexture();
            break;
        case ToneMapDebugView::AOFiltered:
            debugTexture = &m_legacyLighting.aoDenoisePass.GetFilteredAOTexture();
            break;
        default:
            break;
        }

    }
    else
    {
        // Do not dispatch rays, denoise, light, or sample historical debug outputs
        // without a TLAS. Initialize the only color input consumed by tone mapping.
        m_sceneColor.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
        const float emptyColor[] = {0.0f, 0.0f, 0.0f, 1.0f};
        commandList->ClearRenderTargetView(m_sceneColor.GetRTV(), emptyColor, 0, nullptr);

        // M0c.4: frames without lighting (startup preparation, a scene without resident geometry) still record compute
        // consumers of the environment (the AIR mist's lighting); they need the same shader-read state the lit branches
        // establish, or GPU-based validation reports the texture in a pixel-shader-only layout (#1358).
        constexpr D3D12_RESOURCE_STATES shaderReadState =
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        ActiveEnvironment().GetSourceTexture().Transition(commandList, shaderReadState);
        ActiveEnvironment().GetCubemap().Transition(commandList, shaderReadState);
        FrameReflectionCube().Transition(commandList, shaderReadState);
        ActiveEnvironment().GetDiffuseIrradiance().Transition(commandList, shaderReadState);
        ActiveEnvironment().GetGGXMultiscatterIrradiance().Transition(commandList, shaderReadState);

        if(m_frameHdriBackground)
        {
            m_frameHdriBackground->Transition(commandList, shaderReadState);
        }
        m_brdfIntegrationLUT.Transition(commandList, shaderReadState);
        m_ggxAverageAlbedoLUT.Transition(commandList, shaderReadState);
    }

    // Forward transparency F0: the emissive pass's target into the lit HDR colour (the path tracer's presentation was copied
    // into it above), before exposure metering, fog and DLSS. Ray Reconstruction's noisy colour adds it too (below).
    if(m_emissionThisFrame)
    {
        RecordEmissionComposite(commandList);
    }

    // Physical Lighting C2: meter and adapt the camera exposure from the final HDR scene colour, before DLSS and tone
    // mapping (both read its state). Snaps on the first frame, a camera cut, a scene load or an EV_ref change, whose
    // HDR values are not comparable with the adapted history.
    {
        const SceneLightingSettings& lightingSettings =
            options.GetLighting() ? options.GetLighting()->lightingSettings : m_frameViewSettings->GetLightingSettings();
        AutoExposurePass::Settings exposure;
        exposure.exposure = frameExposure;
        exposure.referenceEV100 = lightingSettings.referenceEV100;
        exposure.deltaSeconds = options.frameDeltaSeconds;
        // Stage 4.3/4.5: the first lit frame after unlit ones (startup preparation, an empty scene) snaps rather than
        // adapting from black.
        const bool litThisFrame = runPathTrace || legacyLightingAllowed;
        const bool snapAfterUnlitFrames = litThisFrame && m_exposureSnapAfterUnlitFrames;
        m_exposureSnapAfterUnlitFrames = !litThisFrame;
        m_litLastFrame = litThisFrame;
        m_litFramePresented = m_litFramePresented || litThisFrame;
        exposure.reset = options.exposureReset || snapAfterUnlitFrames ||
            std::exchange(m_exposureSnapAfterEnvironmentPublication, false) || !m_exposureInitialized || !(frameView.identity == m_exposureViewIdentity) ||
            lightingSettings.referenceEV100 != m_exposureReferenceEV100;

        if(!m_autoExposurePass.Ensure(m_graphicsDevice.GetDevice(), m_shaderLibrary, m_resourceDescriptorHeap) ||
            !m_autoExposurePass.Record(commandList, m_uploadBuffer, m_sceneColor, exposure, frameIndex))
        {
            Log::Error("Camera exposure failed: " + m_autoExposurePass.FailureReason());
            return false;
        }

        m_exposureInitialized = true;
        m_exposureViewIdentity = frameView.identity;
        m_exposureReferenceEV100 = lightingSettings.referenceEV100;
    }

    // UPSCALING.3B: DLSS inputs from the final G-buffer and scene colour, only while preparation is on. Nothing reads
    // them yet (UPSCALING.3C evaluates DLSS here, in place of the diagnostic resolve's colour).
    m_upscalerInputs.prepared = false;

    // RR.1C: Ray Reconstruction frames need the same depth and motion vectors. FG.3: so does DLSS Frame Generation, which
    // prepares them on its own frames too (without Super Resolution or Ray Reconstruction a failure only stops it).
    const bool frameGenerationInputs = presentationTarget.generatedComposite.has_value();
    const auto failInputPreparation = [&](const std::string& reason)
    {
        if(m_rrModeThisFrame)
        {
            FailRayReconstruction("Input preparation", reason);
            m_rrModeThisFrame = false;
            return;
        }

        if(frameGenerationInputs && !m_dlssModeThisFrame && !m_dlssInputPreparation)
        {
            m_frameGenerationInactiveReason = "input preparation failed: " + reason;
            return;
        }

        FailDlss("Input preparation", reason);
        m_dlssModeThisFrame = false;
    };

    if(((m_dlssInputPreparation && m_dlssFailure.empty()) || m_dlssModeThisFrame || m_rrModeThisFrame || frameGenerationInputs)
#if PATH_TRACE_SHARC_SPATIAL_DIAGNOSTIC != 0
        && !m_sharcDiagnosticPresentedThisFrame
#endif
        )
    {
        do
        {
            if(!m_dlssInputPreparationPass.Ensure(m_graphicsDevice.GetDevice(), m_shaderLibrary, m_resourceDescriptorHeap,
                m_sceneWidth, m_sceneHeight))
            {
                failInputPreparation(m_dlssInputPreparationPass.FailureReason());
                break;
            }

            DlssInputPreparationPass::Matrices matrices{};
            matrices.inverseCameraRelativeRenderViewProjection = CameraRelativeInverseViewProjection(currentView, renderProjection);
            matrices.viewProjection = cameraConstants.unjitteredViewProjection;
            matrices.previousViewProjection = cameraConstants.previousViewProjection;

            m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::DlssInputPreparation);
            const bool prepared = m_dlssInputPreparationPass.Record(commandList, m_uploadBuffer, m_gBuffer.GetMotion(),
                m_gBuffer.GetDepth(), matrices, m_autoExposurePass.GetStateSRVIndex());
            m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::DlssInputPreparation);

            if(!prepared)
            {
                failInputPreparation(m_dlssInputPreparationPass.FailureReason());
                break;
            }

            UpscalerFrameInputs& inputs = m_upscalerInputs;
            inputs.prepared = true;
            inputs.renderWidth = m_sceneWidth;
            inputs.renderHeight = m_sceneHeight;
            inputs.outputWidth = m_outputWidth;
            inputs.outputHeight = m_outputHeight;
            inputs.color = &m_sceneColor;
            // NRD.4B: REBLUR's presentation is per-frame denoised colour, as the Engine denoiser's is; NRD.RELAX.4: RELAX's too;
            // HYBRID.5: the hybrid's too.
            inputs.colorIsPerFrameDenoised = runPathTrace && m_pathTracePendingSamples > 0 && ((m_pathTraceTemporalRanLastFrame &&
                (m_pathTraceSpatialRanLastFrame || m_pathTraceTemporalPresentation)) || m_nrdPathTracePresentedLastFrame ||
                m_nrdRelaxPresentedLastFrame || m_nrdHybridPresentedLastFrame);
            inputs.depth = &m_gBuffer.GetDepth();
            inputs.engineMotion = &m_gBuffer.GetMotion();
            inputs.dlssMotionVectors = &m_dlssInputPreparationPass.GetMotionVectors();
            inputs.exposure = &m_dlssInputPreparationPass.GetExposure();
            inputs.jitterX = m_cameraJitterStatus.x;
            inputs.jitterY = m_cameraJitterStatus.y;
            inputs.jitterPhaseCount = m_cameraJitterStatus.phaseCount;
            inputs.reset = m_upscalerHistoryResetPending;
            m_upscalerHistoryResetPending = false;
            // RR.1A: a discarded recording returns the request (DiscardNgxRecordingState).
            m_upscalerResetConsumedInRecording = m_upscalerResetConsumedInRecording || inputs.reset;
        } while(false);
    }

    // RR.1B: the Ray Reconstruction inputs from this frame's extraction, G-buffer and DLSS motion vectors, into the pass's
    // own targets. RR.1C: on RR frames NGX reads them directly (the noisy colour target is RR's colour input, so nothing is
    // copied into sceneColor, which keeps the path tracer's presentation for exposure metering and the fallback resolve).
    // Otherwise only the diagnostic hook prepares them, and nothing reads them.
    m_rrInputsPreparedLastFrame = false;

    if(m_rrModeThisFrame && !(runPathTrace && m_pathTraceExtractedLastFrame && m_upscalerInputs.prepared))
    {
        FailRayReconstruction("Input preparation", "the frame did not extract its signal or prepare the DLSS inputs");
        m_rrModeThisFrame = false;
    }

    if((m_rrInputPreparationForTesting || m_rrModeThisFrame) && runPathTrace && m_pathTraceExtractedLastFrame &&
        m_upscalerInputs.prepared)
    {
        const bool psr = m_psrGuideOnlyLastFrame && m_psrDenoiseConstantsAddress != 0 &&
            m_psrGBufferTransformsAddress != 0;

        if(m_rrInputPreparationPass.Ensure(m_graphicsDevice.GetDevice(), m_shaderLibrary, m_resourceDescriptorHeap,
            m_sceneWidth, m_sceneHeight, psr, m_rrInputDiagnosticsForTesting))
        {
            RrInputPreparationPass::Inputs rrInputs;
            rrInputs.inverseViewProjection = reconstructionConstants.inverseViewProjection;
            rrInputs.viewProjection = cameraConstants.unjitteredViewProjection;
            rrInputs.previousViewProjection = cameraConstants.previousViewProjection;
            rrInputs.cameraPosition = cameraPosition;
            rrInputs.depth = &m_gBuffer.GetDepth();
            rrInputs.material = &m_gBuffer.GetMaterial();
            rrInputs.surface = &m_gBuffer.GetSurface();
            rrInputs.geometricNormal = &m_gBuffer.GetGeometricNormal();
            rrInputs.gBufferMotion = &m_gBuffer.GetMotion();
            rrInputs.diffuseExtraction = &m_pathTraceReferencePass.GetDiffuseTexture();
            rrInputs.specularExtraction = &m_pathTraceReferencePass.GetSpecularTexture();
            rrInputs.presentation = &m_pathTraceReferencePass.GetOutputTexture();
            rrInputs.motionVectors = &m_dlssInputPreparationPass.GetMotionVectors();
            rrInputs.materialBufferIndex = CurrentMaterialBuffer().GetDescriptorIndex();
            rrInputs.psrConstants = psr ? m_psrDenoiseConstantsAddress : 0;
            rrInputs.psrTransforms = psr ? m_psrGBufferTransformsAddress : 0;
            // RR.1C: a two-mirror chain's second mirror is retraced against the frame's TLAS (RrPsrChain.hlsli).
            rrInputs.topLevel = psr ? m_rayTracingScene.GetTopLevel().GetGPUAddress() : 0;
            rrInputs.colorScale = m_rrModeThisFrame && m_rrExposureModeForTesting == RayReconstructionExposureMode::PreExposed ?
                m_rrPreExposureForTesting : 1.0f;
            rrInputs.emission = m_emissionThisFrame ? &m_emissionTarget : nullptr;
            rrInputs.layerMapUV = m_layerMapsThisFrame ? &m_layerMapTarget : nullptr;
            rrInputs.vertexColorPrimaryIndex = m_vertexColorPrimaryThisFrame;
            m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::RrInputPreparation);
            m_rrInputsPreparedLastFrame = m_rrInputPreparationPass.Record(commandList, m_uploadBuffer, rrInputs);
            m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::RrInputPreparation);
        }

        if(!m_rrInputsPreparedLastFrame && m_rrInputPreparationPass.FailureReason() != m_rrInputPreparationFailure)
        {
            m_rrInputPreparationFailure = m_rrInputPreparationPass.FailureReason();
            Log::Error("Ray Reconstruction input preparation: " + m_rrInputPreparationFailure);
        }

        if(!m_rrInputsPreparedLastFrame && m_rrModeThisFrame)
        {
            FailRayReconstruction("Input preparation", m_rrInputPreparationPass.FailureReason());
            m_rrModeThisFrame = false;
        }
    }

#if PATH_TRACE_SHARC_SPATIAL_DIAGNOSTIC != 0
    if(m_sharcDiagnosticPresentedThisFrame)
    {
        // No diagnostic RGB ever enters NGX. The next normal evaluation must restart its color history.
        m_upscalerHistoryResetPending = true;
    }
#endif
    if(!PresentationResolveActive() || !m_dlssModeThisFrame
#if PATH_TRACE_SHARC_SPATIAL_DIAGNOSTIC != 0
        || m_sharcDiagnosticPresentedThisFrame
#endif
        )
    {
        m_dlssActiveLastFrame = false;
        m_dlssEvaluatedLastFrame = false;
        m_dlssInactiveReason = "";

        if(IsDlssRenderScale(m_renderScale) && !m_rayReconstructionEffective)
        {
            m_dlssInactiveReason = jitterApplies ? m_dlssFallbackReason : "not a raster-primary path-traced frame";
#if PATH_TRACE_SHARC_SPATIAL_DIAGNOSTIC != 0
            if(m_sharcDiagnosticPresentedThisFrame)
            {
                m_dlssInactiveReason = "SHARC diagnostic presentation bypasses DLSS";
            }
#endif
        }
    }

    // The depth readers' composites: the aerial perspective (physical sky S3, §4.7), the camera clouds (S5, §14.3) and the lit
    // haze / mist (AIR.4F F4.3), in that order (haze and mist scatter over the sky's). Lit mist scatters the scene's light, so it
    // is scene radiance: composited into HDR colour before tone mapping (and after exposure metering, which therefore does not
    // see it). It reads the sun, the Light table and the TLAS as this frame's deferred lighting and sun shadow do. Unlit mist keeps
    // its place after tone mapping, below. R1.2b: packaged frames draw the haze too (lit or unlit), never the AIR mist or a froxel
    // path.
    // S-17: on frames that DLSS reconstructs, they run here at the render extent against the jittered G-buffer depth, before
    // Super Resolution (into the scene colour, which the fallback resolve presents too) or Ray Reconstruction (into a copy of its
    // noisy colour, which NGX then reads); `pixelViewProjection` is then the jittered camera (the volumes, the cloud trace and
    // history and the froxels keep the unjittered one). Otherwise after reconstruction at the output extent, as before.
    const bool litMist = options.airMist && options.airMist->lighting;
    m_lastAirMistRequestForTesting = options.airMist;
    // AIR.4E.5c.2: this frame's render extent, for the Internal resolution basis.
    std::optional<AirMistRenderRequest> mistRequest = options.airMist;

    if(mistRequest)
    {
        mistRequest->internalWidth = m_sceneWidth;
        mistRequest->internalHeight = m_sceneHeight;

        // R1.2b: a backstop besides the packaged frame's own restriction (no experimental froxel path). R1.5b: and the AIR mist only once
        // packaged AIR was initialized (its pipelines and noise exist only then).
        if(m_packagedRuntime)
        {
            RestrictToPackagedVolumetrics(*mistRequest);
            mistRequest->mistVisible = mistRequest->mistVisible && m_airField.IsInitialized();
        }
    }

    // Forward transparency F1: whether the last depth-fog composite built the aerial-perspective volume (the transparents' fog
    // reads it).
    bool aerialVolumeBuilt = false;

    const auto recordDepthFog = [&](RenderTarget& color, DepthBuffer& depth, const Matrix4* pixelViewProjection,
        std::uint32_t ditherFrame)
    {
        aerialVolumeBuilt = false;

        if(m_skyEnvironmentThisFrame && options.physicalSky && options.physicalSky->atmosphericScattering)
        {
            MarkDredStage(commandList, L"Frame: aerial perspective");
            m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::PhysicalSkyAerialVolume);
            const auto betweenParts = [&](bool volumeDone)
            {
                if(volumeDone)
                {
                    m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::PhysicalSkyAerialVolume);
                    m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex,
                        GpuTimestampProfiler::Region::PhysicalSkyAerialPerspective);
                }
                else
                {
                    m_gpuTimestampProfiler.EndRegion(commandList, frameIndex,
                        GpuTimestampProfiler::Region::PhysicalSkyAerialPerspective);
                }
            };
            aerialVolumeBuilt = m_skyAtmosphere.RecordAerialPerspective(commandList, m_resourceDescriptorHeap, m_uploadBuffer,
                color, depth, currentViewProjection, frameView.position,
                SkyAtmosphereModel::CameraAltitudeMeters(*options.physicalSky, double(frameView.position.y)), betweenParts,
                pixelViewProjection);
        }

        // The clouds' passes are timed by SkyAtmosphere's own queries (ENGINE_DIAG_SKY_PASS_TIMING): the GPU profiler's regions
        // are full.
        if(m_skyEnvironmentThisFrame && options.physicalSky && m_skyAtmosphere.PublishedHasClouds() && m_cloudCompositeForTesting)
        {
            m_skyAtmosphere.RecordClouds(commandList, m_resourceDescriptorHeap, m_uploadBuffer, color, depth,
                currentViewProjection, frameView.position,
                SkyAtmosphereModel::CameraAltitudeMeters(*options.physicalSky, double(frameView.position.y)), m_skyTimeSeconds,
                {}, pixelViewProjection);
        }

        if(!litMist)
        {
            return true;
        }

        // AIR async compute: the mist and the AIR views below are AIR's readers. When AIR went to the compute queue this frame,
        // the recording continues from its first reader on a second direct list that waits for AIR's compute work (RecordAirWork,
        // SplitForAirReaders; later calls change nothing).
        commandList = SplitForAirReaders(commandList, frameIndex);

        if(commandList == nullptr)
        {
            return false;
        }

        AirMistLighting mistLighting;
        mistLighting.sunDirection = light.direction;
        mistLighting.sunRadiance = light.color * light.intensity;
        mistLighting.lightTable = sceneLightConstantsAddress;
        mistLighting.topLevel = m_rayTracingScene.GetTopLevel().GetGPUAddress();
        mistLighting.environmentIrradiance = ActiveEnvironment().GetDiffuseIrradiance().GetDescriptorIndex();
        MarkDredStage(commandList, L"Frame: lit mist");
        m_editorMistPass.Execute(commandList, m_resourceDescriptorHeap, m_uploadBuffer, color, depth,
            pixelViewProjection ? *pixelViewProjection : currentViewProjection, frameView.position, m_airField.GetBinding(),
            m_airField.GetMistBinding(), *mistRequest, m_airField.GetMistSeconds(), m_commandContext.GetLastSubmissionFenceValue(),
            m_commandContext.GetCompletedFenceValue(), nullptr, 0, &mistLighting, pixelViewProjection ? &currentViewProjection : nullptr,
            ditherFrame);
        return true;
    };

    // S-17: whether this frame reconstructs (the same conditions the presentation block below evaluates DLSS under) and so takes
    // its fog here. The packaged output-extent prepass is then needed only for what stays after reconstruction (unlit haze / mist).
    const bool superResolutionThisFrame = m_dlssModeThisFrame && m_upscalerInputs.prepared && PresentationResolveActive();
    const bool rayReconstructionThisFrame = m_rrModeThisFrame && m_rrInputsPreparedLastFrame;
    const bool fogBeforeUpscale = m_fogBeforeUpscale && (superResolutionThisFrame || rayReconstructionThisFrame)
#if PATH_TRACE_SHARC_SPATIAL_DIAGNOSTIC != 0
        && !m_sharcDiagnosticPresentedThisFrame
#endif
        ;
    m_rrColorOverride = nullptr;
    m_rrColorBeforeTransparencyThisFrame = false;
    m_rrTransparencyLayerThisFrame = false;

    // RR's noisy colour is a UAV texture: a render-target copy takes the composites (and F1's transparents), and NGX reads that.
    // Null when the copy cannot be created.
    const auto copyRayReconstructionColor = [&]() -> RenderTarget*
    {
        Texture& noisy = m_rrInputPreparationPass.GetColor();

        if(!m_rrFogColor.GetResource())
        {
            const MemoryCategoryScope memoryScope(MemoryCategory::DenoisersUpscaling);

            if(!m_rrFogColor.Initialize(m_graphicsDevice.GetDevice(), m_sceneWidth, m_sceneHeight,
                DXGI_FORMAT_R16G16B16A16_FLOAT, m_rtvDescriptorHeap, m_resourceDescriptorHeap))
            {
                m_rrFogColor.Shutdown();
            }
        }

        if(!m_rrFogColor.GetResource())
        {
            return nullptr;
        }

        noisy.Transition(commandList, D3D12_RESOURCE_STATE_COPY_SOURCE);
        m_rrFogColor.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
        commandList->CopyResource(m_rrFogColor.GetResource(), noisy.GetResource());
        m_rrColorOverride = &m_rrFogColor;
        return &m_rrFogColor;
    };

    // Forward transparency F1 (decisions D5-D7): the frame's transparents, drawn into `color` (render extent, jittered camera)
    // right after the fog composites. fogTerms: the fog in front of each fragment is applied (the composites already ran into
    // `color`); otherwise the fog comes after, over the opaque depth (frames whose fog follows reconstruction).
    // F2: on a frame that reconstructs, the After upscaling draws wait for DLSS (they are drawn at the output extent below); `set`
    // says which draws a recording takes, and `camera` / `viewProjection` the camera they are drawn with (the jittered render camera
    // before reconstruction, the unjittered one after).
    const bool forwardThisFrame = !m_forwardDraws.empty();
    const bool reconstructsThisFrame = PresentationResolveActive() || m_rayReconstructionEffective;
    const ForwardDrawSet forwardBeforeSet = reconstructsThisFrame ? ForwardDrawSet::BeforeUpscaling : ForwardDrawSet::All;
    const bool forwardBeforeThisFrame = forwardThisFrame && HasForwardDraws(forwardBeforeSet);
    m_forwardDrawsLastFrame = 0;
    const auto recordForward = [&](RenderTarget& color, DepthBuffer& depth, bool fogTerms, ForwardDrawSet set,
        D3D12_GPU_VIRTUAL_ADDRESS camera, const Matrix4& viewProjection)
    {
        ForwardTransparencyConstants forward{};
        forward.inverseViewProjection = viewProjection.Inverse();
        forward.cameraPosition[0] = frameView.position.x;
        forward.cameraPosition[1] = frameView.position.y;
        forward.cameraPosition[2] = frameView.position.z;
        forward.flags = ForwardTransparencyFlags::SunShadow | ForwardTransparencyFlags::Environment;
        const Vector3 sunDirection = light.direction.Normalized();
        const Vector3 sunRadiance = light.color * light.intensity;
        forward.sunDirectionToLight[0] = -sunDirection.x;
        forward.sunDirectionToLight[1] = -sunDirection.y;
        forward.sunDirectionToLight[2] = -sunDirection.z;
        forward.sunRadiance[0] = sunRadiance.x;
        forward.sunRadiance[1] = sunRadiance.y;
        forward.sunRadiance[2] = sunRadiance.z;
        forward.sceneLightCount = sceneLightConstants.lightCount;
        forward.sceneLightBufferIndex = sceneLightConstants.lightCount != 0 ? sceneLightConstants.lightBufferIndex : UINT32_MAX;
        forward.depthIndex = depth.GetSRVIndex();
        forward.emissionScale = m_emissionRenderScale;
        forward.environmentIndex = FrameReflectionCube().GetDescriptorIndex();
        forward.irradianceIndex = ActiveEnvironment().GetDiffuseIrradiance().GetDescriptorIndex();
        forward.brdfLutIndex = m_brdfIntegrationLUT.GetDescriptorIndex();
        forward.renderSize[0] = color.GetWidth();
        forward.renderSize[1] = color.GetHeight();

        if(fogTerms && aerialVolumeBuilt)
        {
            forward.flags |= ForwardTransparencyFlags::Aerial;
            forward.aerialVolumeIndex = m_skyAtmosphere.GetAerialVolumeIndex();
            forward.aerialSlices = SkyAtmosphere::AerialSlices;
            forward.aerialTiles = SkyAtmosphere::AerialTiles;
            forward.aerialMaxDistance = SkyAtmosphere::AerialMaxDistanceKm;
        }

        if(const EditorMistPass::TransparentHaze haze = m_editorMistPass.GetTransparentHaze(); fogTerms && haze.srv != UINT32_MAX)
        {
            forward.flags |= ForwardTransparencyFlags::Haze;
            forward.hazeIndex = haze.srv;
            forward.hazeSize[0] = haze.size[0];
            forward.hazeSize[1] = haze.size[1];
            forward.hazeSize[2] = haze.size[2];
            forward.hazeNear = haze.nearDistance;
            forward.hazeLogPerSlice = haze.logPerSlice;
        }

        // F3 (design §7.1): on frames with this frame's SHARC cache (Path Tracing), the front layer's mirror and diffuse rays read
        // it. Ray Tracing frames keep the environment (no cache: a hit would only have its irradiance-lit base colour).
        // The Debug panel's glass switches (options) and the harness's ENGINE_FORWARD_* switches.
        const bool mirrorOn = m_forwardMirrorEnabled && options.forwardMirror;
        const bool diffuseRayOn = m_forwardDiffuseRayEnabled && options.forwardDiffuseRay;

        if(m_forwardSharcConstants && m_forwardSharcFrameSerial == m_gpuProfilerFrameSerial && (mirrorOn || diffuseRayOn))
        {
            const SharcCache::Constants& sharc = *m_forwardSharcConstants;
            forward.flags |= ForwardTransparencyFlags::Sharc;
            forward.flags |= mirrorOn ? ForwardTransparencyFlags::Mirror : 0u;
            forward.flags |= mirrorOn && m_forwardMirrorAllLights ? ForwardTransparencyFlags::MirrorAllLights : 0u;
            forward.flags |= diffuseRayOn ? ForwardTransparencyFlags::DiffuseRay : 0u;
            forward.sharcHashEntriesIndex = sharc.hashEntriesIndex;
            forward.sharcAccumulationIndex = sharc.accumulationIndex;
            forward.sharcResolvedIndex = sharc.resolvedIndex;
            forward.sharcCapacity = sharc.capacity;
            forward.sharcCameraPosition[0] = sharc.cameraPosition[0];
            forward.sharcCameraPosition[1] = sharc.cameraPosition[1];
            forward.sharcCameraPosition[2] = sharc.cameraPosition[2];
            forward.sharcSceneScale = sharc.sceneScale;
            forward.sharcRadianceScale = sharc.radianceScale;
            forward.sharcStableIndex = sharc.stableIndex;
            forward.flags |= options.forwardStableCache && m_forwardStableCacheAllowed && sharc.stableIndex != 0 ? ForwardTransparencyFlags::StableCache : 0u;
            const std::uint32_t mirrorTerms = options.forwardMirrorCacheLighting ? ForwardTransparencyFlags::MirrorCacheLighting :
                options.forwardMirrorCacheBounce ? 0u : ForwardTransparencyFlags::MirrorDirect;
            forward.flags |= m_forwardMirrorTermsSet ? m_forwardMirrorTermsFlags : mirrorTerms;
            forward.flags |= m_forwardOutlierAllowed ? 0u : ForwardTransparencyFlags::NoOutlier;
            forward.flags |= options.forwardFrostedDiffuseRay || m_forwardFrostedDiffuseRayForced ?
                ForwardTransparencyFlags::FrostedDiffuseRay : 0u;
            forward.flags |= options.forwardMirrorAllTileLights || m_forwardMirrorAllTileLightsForced ? 0u :
                ForwardTransparencyFlags::MirrorStrongLights;
            forward.frameIndex = static_cast<std::uint32_t>(m_gpuProfilerFrameSerial);
        }

        ForwardRecording recording{};
        recording.color = &color;
        recording.depth = &depth;
        recording.set = set;
        // The front-layer depth is created at the render extent; the After upscaling recording (output extent) traces no rays.
        recording.frontDepth = set != ForwardDrawSet::AfterUpscaling &&
            (forward.flags & (ForwardTransparencyFlags::Mirror | ForwardTransparencyFlags::DiffuseRay)) != 0u;

        // F3 (design §7.3): thick and frosted glass refract a copy of the colour; not in the After upscaling recording (drawn over
        // the presentation colour, where the fog and DLSS have already run).
        recording.smoothedRefraction = options.forwardSmoothedRefraction && m_forwardSmoothedRefractionAllowed;
        recording.smoothedDiffuse = options.forwardSmoothedDiffuse && m_forwardSmoothedDiffuseAllowed;
        recording.sceneColorCopyLimit = options.forwardMultipleCopies || m_forwardMultipleCopiesForced ? 4u : 1u;

        if(m_forwardRefractionEnabled && options.forwardRefraction && set != ForwardDrawSet::AfterUpscaling)
        {
            forward.flags |= ForwardTransparencyFlags::Refraction;
            recording.refraction = true;
            recording.thickRefraction = options.forwardThickRefraction || m_forwardThickRefractionForced;
            forward.flags |= recording.thickRefraction ? ForwardTransparencyFlags::ThickRefraction : 0u;
        }
        recording.tileCapacity[0] = (std::max)(m_outputWidth, color.GetWidth());
        recording.tileCapacity[1] = (std::max)(m_outputHeight, color.GetHeight());
        m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::ForwardTransparency);

        // F2, option (a): RR's transparency layer instead of the noisy colour. The layer's colour starts black (the light draws
        // accumulate src0 into it as into the colour, so it holds what they would add), its opacity starts at none, and its motion
        // starts as the frame's DLSS motion (where no transparent covers a pixel, the layer has nothing there).
        RenderTarget* layerColor = nullptr;

        if(&color == &m_rrFogColor && m_rrTransparencyLayerEnabled && m_upscalerInputs.prepared && m_upscalerInputs.dlssMotionVectors)
        {
            if(!m_rrTransparencyLayer.GetResource())
            {
                const MemoryCategoryScope memoryScope(MemoryCategory::DenoisersUpscaling);
                // All clear to 0 in every channel. The colour's alpha gets the coverage (1 - mean T, accumulated): measured
                // (F2), RR blends the layer by that alpha and the separate RGB opacity changes nothing, so tints are lost.
                const std::array<float, 4> none = {0.0f, 0.0f, 0.0f, 0.0f};
                const bool created = m_rrTransparencyLayer.Initialize(m_graphicsDevice.GetDevice(), m_sceneWidth, m_sceneHeight,
                    DXGI_FORMAT_R16G16B16A16_FLOAT, m_rtvDescriptorHeap, m_resourceDescriptorHeap, none) &&
                    m_rrTransparencyLayerOpacity.Initialize(m_graphicsDevice.GetDevice(), m_sceneWidth, m_sceneHeight,
                    DXGI_FORMAT_R16G16B16A16_FLOAT, m_rtvDescriptorHeap, m_resourceDescriptorHeap, none) &&
                    m_rrTransparencyLayerMotion.Initialize(m_graphicsDevice.GetDevice(), m_sceneWidth, m_sceneHeight,
                    ForwardTransparencyPass::MotionFormat, m_rtvDescriptorHeap, m_resourceDescriptorHeap, none);

                if(!created)
                {
                    Log::Error("Failed to create the RR transparency layer; transparents are composited into RR's colour instead.");
                    m_rrTransparencyLayer.Shutdown();
                    m_rrTransparencyLayerOpacity.Shutdown();
                    m_rrTransparencyLayerMotion.Shutdown();
                    m_rrTransparencyLayerEnabled = false;
                }
            }

            if(m_rrTransparencyLayer.GetResource())
            {
                constexpr float black[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                m_rrTransparencyLayer.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
                commandList->ClearRenderTargetView(m_rrTransparencyLayer.GetRTV(), black, 0, nullptr);
                Texture& motion = *m_upscalerInputs.dlssMotionVectors;
                motion.Transition(commandList, D3D12_RESOURCE_STATE_COPY_SOURCE);
                m_rrTransparencyLayerMotion.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
                commandList->CopyResource(m_rrTransparencyLayerMotion.GetResource(), motion.GetResource());
                forward.motionThreshold = 0.5f;
                // F3: the layer starts black, so there is no background to refract (option (a) is a diagnostic).
                forward.flags &= ~ForwardTransparencyFlags::Refraction;
                recording.refraction = false;
                recording.color = &m_rrTransparencyLayer;
                recording.layerOpacity = &m_rrTransparencyLayerOpacity;
                recording.frontMotion = &m_rrTransparencyLayerMotion;
                layerColor = &m_rrTransparencyLayer;
            }
        }

        // F2: a Super Resolution frame's front-layer motion goes into DLSS's motion vectors (which Frame Generation reads too). The
        // motion texture (render extent) has no render-target view, so the draws write a copy of it, copied back afterwards.
        Texture* superResolutionMotion = nullptr;

        if(&color == &m_sceneColor && set == ForwardDrawSet::BeforeUpscaling && superResolutionThisFrame &&
            !rayReconstructionThisFrame && m_upscalerInputs.prepared && m_upscalerInputs.dlssMotionVectors)
        {
            Texture& motion = *m_upscalerInputs.dlssMotionVectors;

            if(!m_forwardFrontMotion.GetResource())
            {
                const MemoryCategoryScope memoryScope(MemoryCategory::DenoisersUpscaling);
                const std::array<float, 4> none = {0.0f, 0.0f, 0.0f, 0.0f};

                if(!m_forwardFrontMotion.Initialize(m_graphicsDevice.GetDevice(), m_sceneWidth, m_sceneHeight,
                    ForwardTransparencyPass::MotionFormat, m_rtvDescriptorHeap, m_resourceDescriptorHeap, none))
                {
                    Log::Error("Failed to create the forward front-layer motion target; Super Resolution keeps the opaque motion.");
                    m_forwardFrontMotion.Shutdown();
                }
            }

            if(m_forwardFrontMotion.GetResource())
            {
                motion.Transition(commandList, D3D12_RESOURCE_STATE_COPY_SOURCE);
                m_forwardFrontMotion.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
                commandList->CopyResource(m_forwardFrontMotion.GetResource(), motion.GetResource());
                superResolutionMotion = &motion;
                forward.motionThreshold = 0.5f;
                recording.frontMotion = &m_forwardFrontMotion;
            }
        }

        // RR's guide: the colour before the transparents (the fog already in it, as in the colour NGX reads).
        if(&color == &m_rrFogColor && !layerColor)
        {
            if(!m_rrColorBeforeTransparency.GetResource())
            {
                const MemoryCategoryScope memoryScope(MemoryCategory::DenoisersUpscaling);

                if(!m_rrColorBeforeTransparency.Initialize(m_graphicsDevice.GetDevice(), m_sceneWidth, m_sceneHeight,
                    DXGI_FORMAT_R16G16B16A16_FLOAT, m_rtvDescriptorHeap, m_resourceDescriptorHeap))
                {
                    m_rrColorBeforeTransparency.Shutdown();
                }
            }

            if(m_rrColorBeforeTransparency.GetResource())
            {
                m_rrFogColor.Transition(commandList, D3D12_RESOURCE_STATE_COPY_SOURCE);
                m_rrColorBeforeTransparency.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
                commandList->CopyResource(m_rrColorBeforeTransparency.GetResource(), m_rrFogColor.GetResource());
                m_rrColorBeforeTransparencyThisFrame = true;
            }
        }

        const bool drawn = RecordForwardTransparency(commandList, recording, forward, camera);
        m_rrTransparencyLayerThisFrame = m_rrTransparencyLayerThisFrame || (drawn && layerColor);

        if(superResolutionMotion)
        {
            m_forwardFrontMotion.Transition(commandList, D3D12_RESOURCE_STATE_COPY_SOURCE);
            superResolutionMotion->Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
            commandList->CopyResource(superResolutionMotion->GetResource(), m_forwardFrontMotion.GetResource());
            superResolutionMotion->Transition(commandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }

        m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::ForwardTransparency);
    };

    if(fogBeforeUpscale)
    {
        RenderTarget* fogColor = &m_sceneColor;

        if(rayReconstructionThisFrame)
        {
            fogColor = copyRayReconstructionColor();
        }

        if(fogColor)
        {
            const D3D12_VIEWPORT renderViewport{0.0f, 0.0f, static_cast<float>(m_sceneWidth), static_cast<float>(m_sceneHeight),
                0.0f, 1.0f};
            const D3D12_RECT renderScissor{0, 0, static_cast<LONG>(m_sceneWidth), static_cast<LONG>(m_sceneHeight)};
            commandList->RSSetViewports(1, &renderViewport);
            commandList->RSSetScissorRects(1, &renderScissor);
            m_fogDitherFrame = m_fogDitherFrame % 1023u + 1u;

            if(forwardThisFrame)
            {
                m_editorMistPass.RequestTransparentHaze();
            }

            // P-03 phase 3: on frames with the hybrid's glass drawn, the depth without it.
            if(!recordDepthFog(*fogColor, m_pathTracedGlassFogDepthThisFrame ? m_pathTracedGlassFogDepth : m_gBuffer.GetDepth(),
                &renderViewProjection, m_fogDitherFrame))
            {
                m_abortedFrameForTesting = AbortTrackedRecording();
                return false;
            }

            if(forwardBeforeThisFrame)
            {
                recordForward(*fogColor, m_gBuffer.GetDepth(), true, forwardBeforeSet, cameraConstantsAddress, renderViewProjection);
            }
        }
    }
    else if(forwardBeforeThisFrame && reconstructsThisFrame)
    {
        // F1: the fog follows reconstruction on this frame, so the transparents go into what is reconstructed (RR's copy, or the
        // scene colour) without fog terms; the fog then covers them as it covers the opaque surface behind.
        RenderTarget* forwardColor = rayReconstructionThisFrame ? copyRayReconstructionColor() : &m_sceneColor;

        if(forwardColor)
        {
            recordForward(*forwardColor, m_gBuffer.GetDepth(), false, forwardBeforeSet, cameraConstantsAddress, renderViewProjection);
        }
    }

    // Whether the composites ran before reconstruction (decided after it: an RR frame whose evaluation failed presents the resolve
    // of the scene colour, which has no fog, so it takes the fog after).
    bool fogComposited = fogBeforeUpscale && !rayReconstructionThisFrame;

    // UPSCALING.2C: at a reduced render extent the diagnostic resolve first brings scene colour, selection mask and
    // depth to the output extent, and everything from tone mapping on runs there as in Native. Debug views that read
    // render-extent textures are not shown then. Native records none of this and keeps its viewport.
    RenderTarget* presentedColor = &m_sceneColor;
    RenderTarget* presentedSelectionMask = &m_selectionMask;
    DepthBuffer* presentedDepth = &m_gBuffer.GetDepth();
    Texture* presentedDebugTexture = debugTexture;
    RenderTarget* presentedDebugRenderTarget = debugRenderTarget;
    // UPSCALING.3C.4 / C-11: the unjittered output-extent depth (and selection mask) of the overlay prepass, on every jittered
    // Editor frame and on every packaged frame that DLSS reconstructs (Super Resolution or Ray Reconstruction). The resolve's
    // depth is the jittered render-extent depth, so the passes after reconstruction that read depth at the output extent
    // (aerial perspective, haze, mist) would follow blocky, jittered render-extent silhouettes instead of the reconstructed
    // ones, which shows on foliage as speckled leaves.
    // Haze depth step 1: a packaged frame runs it only when one of those readers draws this frame (their own gates below and
    // EditorMistPass's mistActive / hazeActive); otherwise the resolve supplies depth and mask as before C-11 (nothing reads
    // the depth then). The packaged prepass writes depth only (no selection in packaged games).
    const bool skyReadsDepth = m_skyEnvironmentThisFrame && options.physicalSky &&
        (options.physicalSky->atmosphericScattering || (m_skyAtmosphere.PublishedHasClouds() && m_cloudCompositeForTesting));
    const bool fogReadsDepth = options.airMist &&
        ((options.airMist->haze && options.airMist->hazeAttenuationDistance > 0.0f) ||
        (options.airMist->mistVisible && (!m_packagedRuntime || m_airField.IsInitialized())));
    // S-17: with the fog before reconstruction, only the unlit haze / mist (after tone mapping) still reads it.
    const bool readsAfterReconstruction = fogBeforeUpscale ? fogReadsDepth && !litMist : skyReadsDepth || fogReadsDepth;
    const bool outputDepthPrepass = m_cameraJitterStatus.active &&
        (!m_packagedRuntime || ((m_dlssModeThisFrame || m_rrModeThisFrame) && readsAfterReconstruction));

    // RR.1C: Ray Reconstruction presents through the output-extent targets at DLAA too.
    if(!m_rrModeThisFrame)
    {
        m_rrEvaluatedLastFrame = false;
    }

    if(PresentationResolveActive() || m_rayReconstructionEffective)
    {
        MarkDredStage(commandList, L"Frame: presentation resolve and DLSS");
        const D3D12_VIEWPORT outputViewport{0.0f, 0.0f, static_cast<float>(m_outputWidth),
            static_cast<float>(m_outputHeight), 0.0f, 1.0f};
        const D3D12_RECT outputScissor{0, 0, static_cast<LONG>(m_outputWidth), static_cast<LONG>(m_outputHeight)};
        commandList->RSSetViewports(1, &outputViewport);
        commandList->RSSetScissorRects(1, &outputScissor);

        // UPSCALING.3D: when the overlay prepass supplies depth and mask (every jittered Editor frame and every packaged DLSS
        // frame, outputDepthPrepass), DLSS is evaluated first and the resolve, whose colour DLSS would overwrite and whose
        // depth and mask nothing would read, runs only if DLSS did not evaluate. Otherwise the resolve runs first for its
        // depth and mask and DLSS replaces its colour. Either way the output is written.
        const bool overlayPrepass = outputDepthPrepass;
        const auto recordResolve = [&]()
        {
            RestoreDlssGraphicsState(commandList);
            m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex,
                GpuTimestampProfiler::Region::PresentationResolve);
            // The G-buffer and mask were rasterized with this frame's jitter; the overlays drawn after use the
            // unjittered camera (UPSCALING.3C.3).
            m_presentationResolvePass.Execute(commandList, m_sceneColor, m_gBuffer.GetDepth(), m_selectionMask,
                m_presentationColor, m_presentationSelectionMask, m_presentationDepth, m_cameraJitterStatus.x,
                m_cameraJitterStatus.y
#if PATH_TRACE_SHARC_SPATIAL_DIAGNOSTIC != 0
                , m_sharcDiagnosticPresentedThisFrame
#endif
                );
            m_gpuTimestampProfiler.EndRegion(commandList, frameIndex,
                GpuTimestampProfiler::Region::PresentationResolve);
        };
        // RR.1C: a Ray Reconstruction frame reconstructs in Super Resolution's place (the same ordering and fallback).
        const bool reconstruction = m_dlssModeThisFrame || m_rrModeThisFrame;
        const bool dlssFirst = reconstruction && overlayPrepass
#if PATH_TRACE_SHARC_SPATIAL_DIAGNOSTIC != 0
            && !m_sharcDiagnosticPresentedThisFrame
#endif
            ;

        if(!dlssFirst)
        {
            recordResolve();
        }

        // UPSCALING.3C: NGX leaves the command list's state undefined, so everything the following passes rely on is
        // set again.
        bool dlssEvaluated = false;

        if(m_rrModeThisFrame)
        {
            dlssEvaluated = RecordRayReconstructionEvaluation(commandList, frameIndex);
            m_rrEvaluatedLastFrame = dlssEvaluated;
        }
        else
        {
            dlssEvaluated = m_dlssModeThisFrame &&
#if PATH_TRACE_SHARC_SPATIAL_DIAGNOSTIC != 0
                !m_sharcDiagnosticPresentedThisFrame &&
#endif
                RecordDlssEvaluation(commandList, frameIndex);
            m_dlssActiveLastFrame = dlssEvaluated;
            m_dlssEvaluatedLastFrame = dlssEvaluated;
        }

        m_presentationResolveSkippedLastFrame = dlssFirst && dlssEvaluated;
        // S-17: an RR frame's fog went into NGX's colour only.
        fogComposited = fogComposited || (fogBeforeUpscale && m_rrModeThisFrame && dlssEvaluated && m_rrColorOverride);

        // RR.1A harness: discard this recording right after an NGX evaluation was recorded in it (as a recording failure).
        if(m_abortFrameAfterDlssEvaluationForTesting && dlssEvaluated &&
            (!m_abortRequiresDlssCreationForTesting || m_dlssFeatureCreatedThisRecording))
        {
            m_abortFrameAfterDlssEvaluationForTesting = false;
            m_abortedFrameForTesting = AbortTrackedRecording();
            return false;
        }

        if(dlssEvaluated)
        {
            ID3D12DescriptorHeap* heaps[] = {m_resourceDescriptorHeap.GetHeap()};
            commandList->SetDescriptorHeaps(1, heaps);
            commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            commandList->RSSetViewports(1, &outputViewport);
            commandList->RSSetScissorRects(1, &outputScissor);
        }

        // DLSS did not evaluate (creation or evaluation failed, or inputs missing): the resolve's colour is presented.
        if(!dlssEvaluated && (dlssFirst || reconstruction))
        {
            recordResolve();
        }

        presentedColor = &m_presentationColor;
        presentedSelectionMask = &m_presentationSelectionMask;
        presentedDepth = &m_presentationDepth;
        presentedDebugTexture = nullptr;
        presentedDebugRenderTarget = nullptr;
    }

    // UPSCALING.3C.4: a jittered Editor frame (and a packaged DLSS frame) gets unjittered overlay depth and selection mask at
    // the output extent.
    bool overlayDepthReused = false;

    if(outputDepthPrepass)
    {
        CameraConstants overlayCamera = cameraConstants;
        overlayCamera.viewProjection = overlayCamera.unjitteredViewProjection;
        overlayCamera.psrEligibility = 0u;
        const D3D12_GPU_VIRTUAL_ADDRESS overlayCameraAddress = m_uploadBuffer.Allocate(&overlayCamera,
            sizeof(CameraConstants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
        // The G-buffer's depth does for the overlays alone; composites that follow reconstruction need the exact edges.
        const bool reuseDepth = m_overlayDepthResolvedThisFrame && !readsAfterReconstruction;
        D3D12_GPU_VIRTUAL_ADDRESS selectionCameraAddress = overlayCameraAddress;

        if(reuseDepth)
        {
            // The selected objects must pass against their own depth, which is now slightly off.
            constexpr float SelectionPull = 0.004f;
            overlayCamera.viewProjection = PullDepthNearer(overlayCamera.viewProjection, SelectionPull);
            selectionCameraAddress = m_uploadBuffer.Allocate(&overlayCamera, sizeof(CameraConstants),
                D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
        }

        MarkDredStage(commandList, L"Frame: Editor overlay prepass");
        m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::EditorOverlayPrepass);
        const bool prepassed = overlayCameraAddress != 0 && selectionCameraAddress != 0 &&
            RecordEditorOverlayPrepass(commandList, scene, options, overlayCameraAddress,
                cameraConstants.unjitteredViewProjection, m_packagedRuntime, reuseDepth, selectionCameraAddress);
        m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::EditorOverlayPrepass);

        if(!prepassed)
        {
            Log::Error("Editor overlay prepass failed.");
            return false;
        }

        presentedSelectionMask = &m_overlaySelectionMask;
        presentedDepth = &m_overlayDepth;
        overlayDepthReused = reuseDepth;
    }

    // The depth readers' composites after reconstruction (at the output extent), unless they ran before it (S-17).
    // F1: a frame without reconstruction draws its transparents after these composites, into the same scene colour.
    const bool forwardAfterFog = forwardThisFrame && !fogComposited && presentedColor == &m_sceneColor &&
        presentedDepth == &m_gBuffer.GetDepth();
    // F2: the After upscaling draws of a reconstructed frame, at the output extent into the reconstructed colour, unjittered,
    // against the output-extent depth (the overlay prepass's or the resolve's), after the fog that follows reconstruction.
    const bool forwardAfterUpscaling = forwardThisFrame && reconstructsThisFrame && presentedColor == &m_presentationColor &&
        HasForwardDraws(ForwardDrawSet::AfterUpscaling);

    if(forwardAfterFog || (forwardAfterUpscaling && !fogComposited))
    {
        m_editorMistPass.RequestTransparentHaze();
    }

    if(!fogComposited && !recordDepthFog(*presentedColor, m_pathTracedGlassFogDepthThisFrame &&
        presentedDepth == &m_gBuffer.GetDepth() ? m_pathTracedGlassFogDepth : *presentedDepth, nullptr, 0u))
    {
        m_abortedFrameForTesting = AbortTrackedRecording();
        return false;
    }

    if(forwardAfterFog)
    {
        recordForward(m_sceneColor, m_gBuffer.GetDepth(), true, ForwardDrawSet::All, cameraConstantsAddress, renderViewProjection);
    }

    if(forwardAfterUpscaling)
    {
        CameraConstants outputCamera = cameraConstants;
        outputCamera.viewProjection = outputCamera.unjitteredViewProjection;
        outputCamera.psrEligibility = 0u;
        const D3D12_GPU_VIRTUAL_ADDRESS outputCameraAddress = m_uploadBuffer.Allocate(&outputCamera, sizeof(CameraConstants),
            D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

        if(outputCameraAddress != 0)
        {
            recordForward(m_presentationColor, *presentedDepth, true, ForwardDrawSet::AfterUpscaling, outputCameraAddress,
                cameraConstants.unjitteredViewProjection);
        }
    }

    // AIR async compute: the unlit mist and the AIR views below are AIR's readers too (no change when the split happened above).
    commandList = SplitForAirReaders(commandList, frameIndex);

    if(commandList == nullptr)
    {
        m_abortedFrameForTesting = AbortTrackedRecording();
        return false;
    }

    // Final composition precedes collider lines and the distinct Editor/packaged presentation paths.
    MarkDredStage(commandList, L"Frame: tone mapping and presentation");
    m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::ToneMap);

    // Legacy diagnostic views describe legacy passes; the reference image is always shown as is, except a D.3B.0 scalar
    // denoiser view, whose colours are already display-encoded.
    const ToneMapDebugView pathTraceDebugView = (m_pathTraceScalarViewLastFrame
#if PATH_TRACE_SHARC_SPATIAL_DIAGNOSTIC != 0
        || m_sharcDiagnosticPresentedThisFrame
#endif
        ) ?
        ToneMapDebugView::PathTraceDenoiserScalar : ToneMapDebugView::None;
    const ToneMapDebugView lightingDebugView = runPathTrace ? pathTraceDebugView : debugView;
    const ToneMapDebugView presentedDebugView = m_triangleDensity ? ToneMapDebugView::TriangleDensity : lightingDebugView;

    // The one tone mapping of the frame: into the Editor's final image, or (PS.5B) straight into the packaged back
    // buffer below with these same arguments.
    const auto toneMap = [&](D3D12_CPU_DESCRIPTOR_HANDLE output)
    {
        m_toneMapPass.Execute(commandList, *presentedColor, output, presentedDebugTexture,
                              hasRenderableMeshes ? presentedDebugView : ToneMapDebugView::None, nrdDenoisingRange,
                              presentedDebugRenderTarget, presentedSelectionMask, options.selectionOutlineColor,
                              presentedDebugView == ToneMapDebugView::None ? options.selectionOutlineThickness : 0,
                              presentedDepth->GetSRVIndex(), options.toneMapOperator, m_autoExposurePass.GetStateSRVIndex(),
                              m_triangleDensity ? &m_gBuffer : nullptr, m_psrInPlaceReplacedLastFrame);
    };

    // Cooked-game port: a packaged frame tone maps into the final scene image too, then copies it to the presentation
    // target, when something reads or draws on the finished image: the unlit mist (drawn after tone mapping) or DLSS Frame
    // Generation. Otherwise it tone maps straight into the target, as before, with no copy. The copy needs the output
    // extent to be the window's, which a packaged game's is (ResizeScene follows the window).
    const bool packagedExtentMatches = m_finalSceneColor.GetWidth() == m_applicationWidth &&
        m_finalSceneColor.GetHeight() == m_applicationHeight;
    const bool packagedDrawsAfterToneMapping = (options.airMist && !litMist) || presentationTarget.generatedComposite;
    const bool packagedOffscreen = m_packagedRuntime && !lightingSuppressed && packagedExtentMatches &&
        packagedDrawsAfterToneMapping;

    if (!m_packagedRuntime)
    {
        m_finalSceneColor.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);

        if(lightingSuppressed)
        {
            RecordPreparationScreen(commandList, m_finalSceneColor.GetRTV(), m_outputWidth, m_outputHeight, false);
        }
        else
        {
            toneMap(m_finalSceneColor.GetRTV());
        }
    }
    else if(packagedOffscreen)
    {
        m_finalSceneColor.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
        toneMap(m_finalSceneColor.GetRTV());
    }

    if(m_meshLevelColors && !m_triangleDensity && !m_packagedRuntime && !lightingSuppressed && hasRenderableMeshes)
    {
        RecordMeshLevelColors(commandList, slots);
    }

    m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::ToneMap);

    // Diagnostics only: the image before the overlays, for overlay-contribution measurements.
    if(m_preOverlayCopyForTesting && m_preOverlayCopyForTesting->GetWidth() == m_finalSceneColor.GetWidth() &&
        m_preOverlayCopyForTesting->GetHeight() == m_finalSceneColor.GetHeight())
    {
        m_finalSceneColor.Transition(commandList, D3D12_RESOURCE_STATE_COPY_SOURCE);
        m_preOverlayCopyForTesting->Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
        commandList->CopyResource(m_preOverlayCopyForTesting->GetResource(), m_finalSceneColor.GetResource());
        m_preOverlayCopyForTesting->Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        m_finalSceneColor.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }

    // FG.3: on a DLSS Frame Generation frame, the HUD-less image (before the overlays below) for its evaluation.
    RecordFrameGenerationHudless(commandList, presentationTarget);

    // Draw only into the final editor image: temporal history and lighting must never see these lines.
    // The grid goes first so collider lines stay on top of it.
    // Editor overlays are composed only into the Editor fly view; a Game Camera frame never shows them.
    const bool editorOverlayFrame = !m_packagedRuntime && frameView.identity.source == RenderViewSource::EditorFly;

    // VX.4C.2: the voxel cubes write the presented depth, so the grid and collider lines after them respect them. This frame's
    // lighting and depth-history copy are already recorded, and the next frame clears or rewrites this depth before reading it.
    m_editorVoxelPass.CollectRetired(m_commandContext.GetCompletedFenceValue());

    if (editorOverlayFrame && options.editorVoxelOverlay)
    {
        m_editorVoxelPass.Execute(commandList, m_finalSceneColor, *presentedDepth, currentViewProjection, *options.editorVoxelOverlay);
    }

    // AIR.4A: velocity vectors from this frame's air field, in Editor and Play frames alike (Play shows the game camera's view).
    // AIR.4F F3: the mist before the air diagnostics and vectors, so they stay readable over it; a frame without mist retires the
    // pass's storage and records nothing.
    if(options.airMist && !litMist)
    {
        m_editorMistPass.Execute(commandList, m_resourceDescriptorHeap, m_uploadBuffer, m_finalSceneColor, *presentedDepth,
            currentViewProjection, frameView.position, m_airField.GetBinding(), m_airField.GetMistBinding(), *mistRequest,
            m_airField.GetMistSeconds(), m_commandContext.GetLastSubmissionFenceValue(), m_commandContext.GetCompletedFenceValue());
    }
    else if(!litMist)
    {
        m_editorMistPass.Idle(m_commandContext.GetLastSubmissionFenceValue(), m_commandContext.GetCompletedFenceValue());
    }

    m_lastAirVectorCount = 0;
    m_lastAirTemperatureCount = 0;
    m_lastAirDivergenceCount = 0;
    m_lastAirCellCount = 0;
    m_lastAirSubcellCount = 0;

    // AIR.4C/AIR.4D: the obstacle mask's cells and the fluid pieces' boundary first, so the vectors draw over them.
    if (!m_packagedRuntime && options.airCells)
    {
        m_lastAirCellCount = m_editorAirPass.ExecuteCells(commandList, m_resourceDescriptorHeap, m_finalSceneColor, *presentedDepth,
            currentViewProjection, m_airField.GetBinding(), *options.airCells);
        m_lastAirSubcellCount = m_editorAirPass.ExecutePieces(commandList, m_resourceDescriptorHeap, m_uploadBuffer, m_finalSceneColor,
            *presentedDepth, currentViewProjection, m_airField.GetBinding(), GetVoxelWorldBinding(), *options.airCells);
    }

    if (!m_packagedRuntime && options.airTemperature)
    {
        m_lastAirTemperatureCount = m_editorAirPass.ExecuteTemperature(commandList, m_resourceDescriptorHeap, m_finalSceneColor, *presentedDepth,
            currentViewProjection, m_airField.GetBinding(), *options.airTemperature);
    }

    // AIR.4E.2: the divergence is computed only on frames that show it; a frame without it retires its buffer.
    if(!m_packagedRuntime && options.airDivergence)
    {
        m_lastAirDivergenceCount = m_editorAirPass.ExecuteDivergence(commandList, m_resourceDescriptorHeap, m_finalSceneColor, *presentedDepth,
            currentViewProjection, m_airField.GetBinding(), m_airField.GetApertureIndex(), m_airField.GetPressureDiagnostics(), *options.airDivergence,
            m_commandContext.GetLastSubmissionFenceValue(), m_commandContext.GetCompletedFenceValue());
    }
    else if(!m_packagedRuntime)
    {
        m_editorAirPass.IdleDivergence(m_commandContext.GetLastSubmissionFenceValue(), m_commandContext.GetCompletedFenceValue());
    }

    if (!m_packagedRuntime && options.airVisualization)
    {
        m_lastAirVectorCount = m_editorAirPass.Execute(commandList, m_resourceDescriptorHeap, m_finalSceneColor, *presentedDepth,
            currentViewProjection, m_airField.GetBinding(), *options.airVisualization);
    }

    // Lines lying on a surface must pass against its depth, which is slightly off when it comes from the G-buffer.
    constexpr float LinePull = 0.002f;
    const float linePull = overlayDepthReused ? LinePull : 0.0f;

    if (editorOverlayFrame && options.editorGrid)
    {
        m_editorGridPass.Execute(commandList, m_finalSceneColor, *presentedDepth, currentView,
            PullDepthNearer(currentProjection, linePull), frameView.position, *options.editorGrid);
    }

    const EditorColliderOverlay* colliderOverlay = options.editorColliderOverlay;
    if (editorOverlayFrame && colliderOverlay)
    {
        if (colliderOverlay->Matches(scene, m_sceneResourceLifetime))
        {
            m_editorColliderPass.Execute(commandList, m_finalSceneColor, *presentedDepth,
                PullDepthNearer(currentViewProjection, linePull), *colliderOverlay);
        }
    }
    m_finalSceneColor.Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    // FG.3: DLSS Frame Generation's generated frame, between the previous real frame and this finished one (overlays
    // included; the HUD-less copy tells it which pixels are overlays). A packaged frame has a finished image to generate
    // from only on the offscreen path.
    if(presentationTarget.generatedComposite && (!m_packagedRuntime || packagedOffscreen))
    {
        presentationTarget.generatedRecorded = RecordFrameGeneration(commandList, frameIndex, frameView,
            cameraConstants.previousViewProjection, presentationTarget);
    }

    m_frameGenerationEvaluatedLastFrame = presentationTarget.generatedRecorded;

    if (m_packagedRuntime)
    {
        const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(m_applicationWidth), static_cast<float>(m_applicationHeight), 0, 1};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(m_applicationWidth), static_cast<LONG>(m_applicationHeight)};
        commandList->RSSetViewports(1, &viewport);
        commandList->RSSetScissorRects(1, &scissor);

        if(lightingSuppressed)
        {
            RecordPreparationScreen(commandList, rtvHandle, m_applicationWidth, m_applicationHeight, true);
        }
        else if(packagedOffscreen)
        {
            RecordPackagedPresentationCopy(commandList, presentationTarget);
        }
        else
        {
            toneMap(rtvHandle);
        }

        if(m_packagedPresentCopyForTesting && m_packagedPresentCopyForTesting->GetWidth() == m_applicationWidth &&
            m_packagedPresentCopyForTesting->GetHeight() == m_applicationHeight)
        {
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            commandList->ResourceBarrier(1, &barrier);
            m_packagedPresentCopyForTesting->Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
            commandList->CopyResource(m_packagedPresentCopyForTesting->GetResource(), presentationTarget.resource);
            m_packagedPresentCopyForTesting->Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
            commandList->ResourceBarrier(1, &barrier);
        }

        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = presentationTarget.idleState;
        commandList->ResourceBarrier(1, &barrier);
    }
    else
    {
        // Preview updates share scene submission; unchanged valid outputs require no draws.
        ID3D12DescriptorHeap* previewHeap = m_resourceDescriptorHeap.GetHeap();
        commandList->SetDescriptorHeaps(1, &previewHeap);

        if (!m_materialPreviewRenderer.Record({commandList, frameIndex,
                m_brdfIntegrationLUT.GetDescriptorIndex(), m_ggxAverageAlbedoLUT.GetDescriptorIndex(),
                m_activeRecordingGeneration}))
        {
            return false;
        }

        if (!m_textureThumbnails.Record(commandList, m_activeRecordingGeneration))
        {
            return false;
        }

        // Uploaded editor previews use the same tracked transitions as material textures.
        for (Texture* texture : options.editorTextures)
        {
            texture->Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        }

        // UI composes the scene image onto a clean application-sized background.
        const D3D12_VIEWPORT uiViewport{
            0.0f, 0.0f, static_cast<float>(m_applicationWidth), static_cast<float>(m_applicationHeight), 0.0f, 1.0f};
        const D3D12_RECT uiScissor{0, 0, static_cast<LONG>(m_applicationWidth), static_cast<LONG>(m_applicationHeight)};
        commandList->RSSetViewports(1, &uiViewport);
        commandList->RSSetScissorRects(1, &uiScissor);
        commandList->ClearRenderTargetView(rtvHandle, clearColor, 0, nullptr);
        commandList->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);

        ordinaryProbe.reset();
        m_gpuTimestampProfiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::DebugUI);
        {
            FrameHitchProbe uiProbe(
                *this,
                FrameHitchRegion::DebugUI);

            if constexpr (kEnableFrameHitchDiagnostics)
            {
                m_frameHitchDiagnostics.current.uiTextureObserved = true;
                m_debugUI.EndFrame(commandList, &m_frameHitchDiagnostics.current.uiTextureUploadRequested);
            }
            else
            {
                m_debugUI.EndFrame(commandList);
            }
        }

        m_gpuTimestampProfiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::DebugUI);

        // FG.3: the generated frame's composite gets the same UI over the generated viewport image.
        RecordGeneratedFrameUi(commandList, presentationTarget, uiViewport, uiScissor, clearColor);

        // Verification only, like m_packagedPresentCopyForTesting: the Editor's finished image, UI included.
        if(m_editorPresentCopyForTesting && m_editorPresentCopyForTesting->GetWidth() == m_applicationWidth &&
            m_editorPresentCopyForTesting->GetHeight() == m_applicationHeight)
        {
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            commandList->ResourceBarrier(1, &barrier);
            m_editorPresentCopyForTesting->Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
            commandList->CopyResource(m_editorPresentCopyForTesting->GetResource(), presentationTarget.resource);
            m_editorPresentCopyForTesting->Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
            commandList->ResourceBarrier(1, &barrier);
        }

        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = presentationTarget.idleState;

        commandList->ResourceBarrier(1, &barrier);

    }

    // R.1 harness: a displacement frame fails after its commands are recorded, as a late pass failure would; the armed
    // displacement exit scope then discards the recording (ResolveDisplacementFrameExit, the production path).
    if(m_failDisplacementFrameAfterRecordingForTesting && displacementExit && displacementExit->armed)
    {
        m_failDisplacementFrameAfterRecordingForTesting = false;
        m_injectedFrameFailureForTesting = true;
        return false;
    }

    // S0.5: a budgeted share of a pending environment's copies and precompute, after everything this frame renders.
    RecordEnvironmentPreparation(commandList);
    // S0.8B: staged geometry copies, ahead of the next recording's BLAS builds on this queue.
    RecordGeometryUploads(commandList);
    m_gpuTimestampProfiler.EndFrameAndResolve(commandList, frameIndex);
    RecordAirFrameEnd(commandList, frameIndex);

    m_cpuFrameTiming.recording = CpuTiming::MillisecondsSince(recordingStart);
    // Close before ordinary/covered execution; keep their failure and provenance policies separate.
    const auto endStart = CpuTiming::Clock::now();
    const bool endedRecording = EndTrackedRecording();
    m_cpuFrameTiming.end = CpuTiming::MillisecondsSince(endStart);

    if (!endedRecording)
    {
        m_referenceRayCounts.Invalidate();
        m_debugUI.SetReferenceRayCounts(m_referenceRayCounts.Get());
        Log::Error("Failed to end command recording.");
        return false;
    }

    const auto executeStart = CpuTiming::Clock::now();
    bool executed = false;

    if (displacementFrame)
    {
        const auto generation = m_displacementCoverage.current.generation;
        const bool armed = !preparedDisplacement || ArmPendingDisplacementSubmission();

        if (!armed)
        {
            return false;
        }

        const auto reservation =
            preparedDisplacement ? m_pendingDisplacementUpdate.reservation : m_displacementCoverage.current.reservation;
        SubmissionFenceToken token{};
        const auto result = ExecuteCoveredDisplacementRecording(frameIndex, reservation, token);

        if (preparedDisplacement)
        {
            const bool resolved = ResolvePendingDisplacementSubmission(result, token);
            executed = result == ReservedSubmissionResult::Submitted && resolved;
        }
        else
        {
            executed = result == ReservedSubmissionResult::Submitted &&
                       AssociatePendingDisplacementTLASSubmission(frameIndex, generation, result, token);
        }
    }
    else
    {
        executed = ExecuteTrackedRecording(frameIndex);
    }

    const auto executeEnd = CpuTiming::Clock::now();
    m_cpuFrameTiming.execute = std::chrono::duration<double, std::milli>(executeEnd - executeStart).count();

    if constexpr (kEnableFrameHitchDiagnostics)
    {
        auto& snapshot = m_frameHitchDiagnostics.current;
        const auto& timing = m_commandContext.GetExecuteCpuTiming();

        if (executed && snapshot.contextStart != CpuTiming::Clock::time_point{} && timing.commandsCalled &&
            timing.signalCalled)
        {
            snapshot.executeValidation =
                timing.validation +
                std::chrono::duration<double, std::milli>(snapshot.contextStart - executeStart).count();
            snapshot.executeCommands = timing.commands;
            snapshot.executeSignal = timing.signal;
            snapshot.executeAssociation =
                timing.bookkeeping +

                std::chrono::duration<double, std::milli>(executeEnd - snapshot.contextEnd).count();
        }
    }

    if (!executed)
    {
        m_referenceRayCounts.Invalidate();
        m_debugUI.SetReferenceRayCounts(m_referenceRayCounts.Get());
        m_materialDependencies.MarkUncertain(frameIndex);
        m_sharcNvidia.MarkSubmissionUncertain();

        for (auto& entry : m_preparedTextureUploads)
        {
            entry.upload->MarkUncertain(textureUploadGeneration);
        }

        m_gpuTimestampProfiler.BreakFrameSequence();
        CommitEnvironmentPreparationSubmission(false);
        m_skyAtmosphere.CommitSubmission(false);
        CommitGeometryUploadSubmission(false);
        m_rayTracingScene.CommitBLASCompactionSubmission(false, 0, 0);

        Log::Error("Failed to submit command list or signal its fence; GPU work may already be in flight.");
        return false;
    }

    CommitEnvironmentPreparationSubmission(true);
    m_skyAtmosphere.CommitSubmission(true, m_commandContext.GetLastSubmissionFenceValue());
    CommitGeometryUploadSubmission(true);
    m_rayTracingScene.CommitBLASCompactionSubmission(true, m_commandContext.GetSubmissionLifetime(),
        m_commandContext.GetLastSubmissionFenceValue());
    m_dlssFrameSubmitted = true;
    m_referenceRayCounts.Commit(frameIndex, textureUploadGeneration, m_commandContext);

    // The copy is now ordered on the queue ahead of every later frame; it becomes the previous frame. So does the
    // temporal history written by this frame (RTXPT D.2B), which is validated against that copy.
    CommitPreviousGBufferCopy();
    m_pathTraceTemporalPass.CommitHistory();
    // ER.1 Phase 3.1: the NRD groups this frame used were last used by this submission.
    CommitNrdRetentionSubmission();
    // M0c.2 / M0c.3: likewise the Legacy and Path Tracing resources, whichever this frame rendered.
    CommitModeResourceSubmission(m_legacyLighting.retention);
    CommitModeResourceSubmission(m_pathTracingResidency);

    // NRD.4B: a submitted REBLUR frame is the previous frame of the next; any other submitted frame is a gap.
    if(m_nrdPathTraceDispatchedThisFrame)
    {
        m_nrdPathTracePreviousView = m_nrdPathTracePendingView;
        m_nrdPathTracePreviousProjection = m_nrdPathTracePendingProjection;
        m_nrdPathTracePreviousJitter[0] = m_nrdPathTracePendingJitter[0];
        m_nrdPathTracePreviousJitter[1] = m_nrdPathTracePendingJitter[1];
        m_nrdPathTraceHistoryValid = true;
        m_nrdPathTraceInstanceNew = false;
        ++m_nrdPathTraceFrameIndex;
    }

    m_nrdPathTraceExecutedLastFrame = m_nrdPathTraceDispatchedThisFrame;
    m_nrdPathTraceDispatchedThisFrame = false;

    // NRD.RELAX.3: the same for the diagnostic RELAX instance.
    if(m_nrdRelaxDispatchedThisFrame)
    {
        m_nrdRelaxPreviousView = m_nrdRelaxPendingView;
        m_nrdRelaxPreviousProjection = m_nrdRelaxPendingProjection;
        m_nrdRelaxPreviousJitter[0] = m_nrdRelaxPendingJitter[0];
        m_nrdRelaxPreviousJitter[1] = m_nrdRelaxPendingJitter[1];
        m_nrdRelaxHistoryValid = true;
        m_nrdRelaxInstanceNew = false;
        ++m_nrdRelaxFrameIndex;
        ++m_nrdRelaxSubmittedDispatches;
    }

    m_nrdRelaxExecutedLastFrame = m_nrdRelaxDispatchedThisFrame;
    m_nrdRelaxDispatchedThisFrame = false;

    // NRD RELAX R.9B: this submitted frame's probe records become the next frame's previous records.
    if(m_nrdConfidenceDispatchedThisFrame)
    {
        m_nrdConfidenceCommittedIdentity = m_nrdConfidencePendingIdentity;
        std::memcpy(m_nrdConfidenceCommittedCamera, m_nrdConfidencePendingCamera, sizeof(m_nrdConfidenceCommittedCamera));
        ++m_nrdConfidenceFrameIndex;
    }

    m_nrdConfidenceExecutedLastFrame = m_nrdConfidenceDispatchedThisFrame;
    m_nrdConfidenceDispatchedThisFrame = false;
    // HYBRID.3: the complete pair commits as one observation after submission.
    if(m_nrdHybridDispatchedThisFrame)
    {
        m_nrdHybridPreviousView = m_nrdHybridPendingView;
        m_nrdHybridPreviousProjection = m_nrdHybridPendingProjection;
        m_nrdHybridPreviousJitter[0] = m_nrdHybridPendingJitter[0];
        m_nrdHybridPreviousJitter[1] = m_nrdHybridPendingJitter[1];
        m_nrdHybridHistoryValid = true;
        m_nrdHybridInstanceNew = false;
        ++m_nrdHybridFrameIndex;
        ++m_nrdHybridSubmittedDispatches;
    }

    m_nrdHybridExecutedLastFrame = m_nrdHybridDispatchedThisFrame;
    m_nrdHybridDispatchedThisFrame = false;
    m_rtxdiResources.CommitFrame();
    // ReSTIR GI for the hybrid: the committed frame recorded the GI reuse passes (the next frame may read their history).
    m_hybridGiReuseLastFrame = m_hybridGiReuseThisFrame;
    m_hybridGiReuseThisFrame = false;


    m_sharcNvidia.CommitSubmission();

    // Capture the successful submission fence now; confirmation retains owners, not completion proof.
    const auto materialSubmissionFence = m_commandContext.GetLastSubmissionFenceValue();
    if (!ConfirmRecordedMaterialSubmission(
            frameIndex, textureUploadGeneration, materialRevision, materialSubmissionFence))
    {
        m_materialDependencies.MarkUncertain(frameIndex);
        Log::Error("Material dependency submission association failed; retaining allocations.");
        return false;
    }

    std::optional<FrameHitchProbe> postSubmissionProbe;

    if constexpr (kEnableFrameHitchDiagnostics)
    {
        postSubmissionProbe.emplace(*this, FrameHitchRegion::PostSubmission);
    }

    // Submitted facts survive a later Present failure; do not move them into successful history.
    m_cpuFrameTiming.submitted = true;
    m_cpuFrameTiming.executeStart = executeStart;

    // CPU call-entry cadence, not GPU execution start or idle time.

    if (hasPreviousExecute)
    {
        m_cpuFrameTiming.executeInterval =
            std::chrono::duration<double, std::milli>(executeStart - m_previousRenderExecuteStart).count();
        m_cpuFrameTiming.executeIntervalValid = true;
    }

    const uint64_t submissionFence = m_commandContext.GetFrameFenceValue(frameIndex);

    m_gpuTimestampProfiler.MarkSubmitted(frameIndex, submissionFence, m_gpuProfilerFrameSerial);
    m_autoExposurePass.MarkSubmitted(frameIndex, submissionFence);
    m_airField.MarkSubmitted(frameIndex, submissionFence);
    m_aoExecutedLastFrame = runAO;

    m_pendingStatistics[frameIndex].statistics = m_currentFrameStatistics;
    m_pendingStatistics[frameIndex].valid = true;

    ++m_gpuProfilerFrameSerial;

    postSubmissionProbe.reset();
    // FG.2: the swap chain presents (as before), or the Frame Generation present thread receives the composite.
    const bool presented = CompletePresentation(presentationTarget);
    m_cpuFrameTiming.presentReturn = CpuTiming::Clock::now();

    m_cpuFrameTiming.presentationReturned = true;

    if (!presented)
    {
        Log::Error("Failed to present swap chain.");
        return false;
    }

    // Only this tail follows successful Present; earlier recording-time histories remain separate.
    FrameHitchProbe postPresentProbe(
        *this,
        FrameHitchRegion::PostPresent);
    m_previousNrdView = currentView;
    m_previousNrdProjection = currentProjection;
    m_hasPreviousNrdCamera = true;
    m_nrdExecutedLastFrame = runNrd;

    m_nativeReflectionExecutedLastFrame = runNative;

    if (runNrd)
    {
        m_previousContributionLimiterEnabled = limiterEnabled;
        m_signedCorrectionExecutedLastFrame = runSignedCorrection;
        ++m_nrdFrameIndex;
    }

    signedHistoryFrame.completed = true;
    m_cpuFrameTiming.valid = true;
    m_previousRenderExecuteStart = executeStart;
    m_hasPreviousRenderExecute = true;

    return true;
}

// --------------
// Shutdown
// --------------

void Renderer::Shutdown()
{
    if (m_sceneInitializationAttempt.candidate)
    {
        Log::Error("Renderer shutdown: failed scene initialization requires checked cleanup; aborting.");
        std::abort();
    }

    if (m_heightmapRegistration.registered)
    {
        Log::Error("Renderer shutdown requires checked scene-resource release before heightmap teardown.");
        std::abort();
    }

    InvalidateRecordingEligibility();

    if (HasUnresolvedDisplacementUpdate())
    {
        Log::Error("Renderer shutdown: unresolved displacement update; aborting without teardown.");
        std::abort();
    }

    m_sceneResourceLifetime = 0;
    m_sceneResourceScene = nullptr;
    m_sceneResourceIdentity = 0;
    Log::Info("Renderer shutdown: waiting for GPU...");

    if (m_commandContextInitialized && !m_commandContext.WaitForGPU())
    {
        Log::Error("Renderer shutdown: GPU completion is unconfirmed; aborting without resource teardown.");

        std::abort();
    }

    Log::Info("Renderer shutdown: GPU drain confirmed; discarding unsubmitted commands.");
    ShutdownEnvironmentPreparation();
    ReleaseGeometryUploads();

    if(m_commandContextInitialized && !m_commandContext.DiscardCommandsAfterGPUDrain())
    {
        Log::Error("Renderer shutdown: unsubmitted commands could not be discarded.");
        std::abort();
    }

    Log::Info("Renderer shutdown: releasing ray tracing scene resources.");
    m_rayTracingScene.Shutdown();
    m_opacityMicromaps.Shutdown();
    m_opacityMicromapsInitialized = false;
    m_blasMemoryPool.Shutdown();
    MeshArena::Shutdown();
    // The final drain is the full-idle point at which texture heaps may go back to the OS.
    TextureMemoryAllocator::Trim();
    Log::Info("Renderer shutdown: ray tracing resources released.");
    m_textureThumbnails.ClearAfterGPUDrain();

    // No DLSS work can be in flight after the drain; NGX must be released before the device.
    m_dlssBackend.Shutdown();
    m_dlssInputPreparationPass.Shutdown();
    m_rrInputPreparationPass.Shutdown();
    m_autoExposurePass.Shutdown();

    Log::Info("Renderer shutdown: GPU finished.");
    ShutdownMaterialTables();

    m_materialPreviewRenderer.Shutdown();
    m_editorResourcesInitialized = false;
    // Every scene-renderer member below is released whether its group never ran, ran partly or completed.
    m_sceneRendererState = SceneRendererState::NotInitialized;
    m_commandRecordingGeneration = 0;
    m_commandSubmissionAttempted = false;

    Log::Info("Renderer shutdown: shutting down DebugUI...");
    if(m_debugUIInitialized) m_debugUI.Shutdown();
    m_debugUIInitialized=false;
    Log::Info("Renderer shutdown: DebugUI finished.");

    Log::Info("Renderer shutdown: releasing renderer resources...");

    // FG.2: the present thread stops (presenting what was submitted; the frame queue is drained) before the swap chain goes.
    m_framePresenter.Shutdown();
    m_frameGenerationPresentation = false;
    m_swapChain.Shutdown();
    m_gpuTimestampProfiler.Shutdown();
    m_commandContext.Shutdown();
    m_commandContextInitialized=false;
    m_resourceUploader.Shutdown();

    m_gBuffer.Shutdown();

    m_deferredLightingPass.Shutdown();
    for(Pipeline& pipeline : m_geometryVariantPipelines)
    {
        pipeline.Shutdown();
    }

    for(Pipeline& pipeline : m_geometryMeshPipelines)
    {
        pipeline.Shutdown();
    }

    m_geometryCulling.Shutdown();
    m_geometryCullingAttempted = false;
    m_overlayCulling.Shutdown();
    m_overlayCullingAttempted = false;
    m_toneMapPass.Shutdown();
    m_editorColliderPass.Shutdown();
    m_editorGridPass.Shutdown();
    m_editorMeshLevelPass.Shutdown();
    // After the GPU drain above: also releases overlay buffers still queued for retirement.
    m_editorVoxelPass.Shutdown();
    m_editorAirPass.Shutdown();
    m_editorMistPass.Shutdown();
    m_voxelResidency.Shutdown();
    m_airField.Shutdown();
    m_psrInPlaceReplacePass.Shutdown();
    m_brdfIntegrationPass.Shutdown();
    m_ggxAverageAlbedoPass.Shutdown();
    m_legacyLighting.rayTracedShadowPass.Shutdown();
    m_legacyLighting.rayTracedReflectionPass.Shutdown();
    m_legacyLighting.rayTracedGIPass.Shutdown();
    m_legacyLighting.rayTracedAOPass.Shutdown();
    m_legacyLighting.aoResolvePass.Shutdown();
    m_legacyLighting.aoDenoisePass.Shutdown();
    m_legacyLighting.aoTemporalPass.Shutdown();

    m_legacyLighting.rayTracedReflectionTemporalPass.Shutdown();
    m_legacyLighting.rayTracedReflectionDenoisePass.Shutdown();
    m_legacyLighting.reflectionContributionLimitPass.Shutdown();
    m_legacyLighting.nrdReflectionPreparePass.Shutdown();
    m_legacyLighting.nrdGIPreparePass.Shutdown();
    m_nrdReflectionDenoiser.Shutdown();
    m_nrdGIDenoiser.Shutdown();
    m_legacyLighting.nrdReflectionResolvePass.Shutdown();
    m_legacyLighting.nrdDiffuseResolvePass.Shutdown();
    m_legacyLighting.giSpatialDenoisePass.Shutdown();
    // The shadow denoise pass, the last of the set, is released below; every pass tolerates never having been created.
    m_legacyLightingInitialized = false;
    m_legacyLightingFailed = false;
    m_giSignedCorrectionPass.Shutdown();
    m_giSignedCorrectionInitialized = false;
    // Joined first: no compilation result may outlive the pass and library it was prepared for.
    if(m_shaderCompileWorker)
    {
        m_shaderCompileWorker->Shutdown();
        m_shaderCompileWorker.reset();
    }

    m_shaderCompileWorkerRunning = false;
    m_asynchronousDxrPreparation = false;

    // ER.1 Phase 4: joined before the pass and the device go; untaken pipelines (never used by the GPU) are destroyed.
    if(m_pipelineWorker)
    {
        m_pipelineWorker->Shutdown();
        m_pipelineWorker.reset();
    }

    m_pipelineWorkerRunning = false;

    // M0c.5 Stage 5.5: the volumetric worker is joined like the pipeline worker (an untaken job is destroyed with it).
    if(m_volumetricWorker)
    {
        m_volumetricWorker->Shutdown();
        m_volumetricWorker.reset();
    }

    // M0c.5 Stage 5.3: after the joins, no job still uses the private library; the objects it prepared are released above.
    if(m_volumetricShaders)
    {
        m_volumetricShaders->Shutdown();
        m_volumetricShaders.reset();
    }

    // ReSTIR PT's pipeline worker is joined the same way; after the join no job uses the prepared set, which is released
    // here when it was never adopted (the pass releases its own references below).
    if(m_restirPtPipelineWorker)
    {
        m_restirPtPipelineWorker->Shutdown();
        m_restirPtPipelineWorker.reset();
    }

    ReleasePreparedReSTIRPTPipelines();
    m_restirPtPipelinePreparation = ReSTIRPTPipelinePreparation::NotSubmitted;
    for(std::size_t index = 1; index < ReSTIRPTMaterialTierCount; ++index)
    {
        ReleasePreparedReSTIRPTTierPipelines(static_cast<ReSTIRPTMaterialTier>(index));
        m_restirPtTierPreparations[index].preparing = false;
        m_restirPtTierPreparations[index].failed = false;
    }

    m_volumetricState = VolumetricState::NotRequested;
    m_volumetricHoldThisFrame = false;
    m_litFramePresented = false;
    m_psrPreparedAuxiliary.reset();
    m_psrAuxiliaryReady = false;
    m_psrAuxiliaryFailed = false;
    m_psrActiveChain = 0;
    m_lightingModeTransition.Reset();
    m_preparedDxrLibraries.clear();
    m_denoiserPreparation.clear();
    m_sharcPreparation.clear();
    m_referenceRayCounts.Shutdown();
    m_restirPtPass.Shutdown();
    m_pathTraceReferencePass.Shutdown();
    m_pathTraceTemporalPass.Shutdown();
    m_pathTraceSpatialPass.Shutdown();
    m_nrdPathTracePreparePass.Shutdown();
    m_nrdRelaxPreparePass.Shutdown();
    m_nrdHybridDenoiser.Shutdown();
    m_nrdHybridPreparePass.Shutdown();
    m_nrdRelaxDenoiser.Shutdown();
    m_nrdRelaxResolvedTexture.Shutdown();
    m_nrdRelaxConfidenceOne.Shutdown();
    m_nrdRelaxConfidenceLow.Shutdown();
    m_nrdConfidencePass.Shutdown();
    m_nrdPathTraceDenoiser.Shutdown();
    m_nrdPathTraceValidationTexture.Shutdown();
    // ER.1 Phase 3.1: everything above was released after the drain; nothing remains to retire.
    m_nrdRetention = {};
    m_nrdRetentionStatus = {};

    if(m_videoMemoryAdapter)
    {
        m_videoMemoryAdapter->Release();
        m_videoMemoryAdapter = nullptr;
    }

    m_videoMemoryAdapterQueried = false;
    m_pathTraceStatus = {};
    InvalidatePreviousGBufferHistory();
    m_previousGBufferHistory.Shutdown();
    m_previousGBufferHistoryFailed = false;
    m_previousGBufferReadSlot = 0;
    m_previousGBufferPrimary.reset();
    m_rtxdiResources.Shutdown();
    m_rtxdiResourcesFailed = false;
    m_sceneLightBuffer.Shutdown();
    m_meshLightBuffer.Shutdown();
    m_referenceMeshLightCdfPipeline.Shutdown();
    m_frameMeshLights = {};
    m_lightSamplingBuffer.Shutdown();
    m_regirSlots.Shutdown();
    m_regirPresamplePipeline.Shutdown();
    m_regirPresampleExactPipeline.Shutdown();
    m_regirPresampleAttempted = false;

    // A background rebuild only reads its own table copy; waiting for it keeps the release from outliving it.
    if(m_lightSamplingRebuild.valid())
    {
        m_lightSamplingRebuild.wait();
        m_lightSamplingRebuild = {};
    }

    m_lightSamplingCache.reset();
    m_lightSamplingCacheRevision = 0;
    m_lightSamplingCacheTable = {};
    m_lightSamplingRebuildTable = {};
    m_frameLightSamplingConstants = 0;
    m_materialTables.Shutdown();
    m_materialTableUnavailableReason.clear();
    m_pathTraceAccumulationKey.reset();
    m_pathTraceResetPending = true;
    m_sceneLightingEpoch.Restart();
    m_sceneLightingInputs.reset();
    // After the drain above: nothing can still use the cache or its retired resources.
    m_sharcNvidia.Shutdown();
    m_sharcNvidiaFailed = false;
    m_sharcNvidiaSemantics.reset();
    m_sharcNvidiaPreviousCamera.reset();
    m_legacyLighting.shadowDenoisePass.Shutdown();
    m_selectionMaskCandidate.reset();
    m_selectionMaskCandidateLifetime = 0;
    m_selectionMaskPass.Shutdown();
    m_displacementIndicesPass.Shutdown();
    m_displacementVerticesPass.Shutdown();

    m_displacementGPUPatchBuffer.Shutdown();

    for (unsigned int& descriptorIndex : m_displacementLODDescriptorIndices)
    {
        if (descriptorIndex != UINT_MAX)
        {
            m_resourceDescriptorHeap.Free(descriptorIndex);
            descriptorIndex = UINT_MAX;
        }
    }

    m_uploadBuffer.Shutdown();
    m_environment.Shutdown();
    m_skyAtmosphere.Shutdown();
    m_sceneColor.Shutdown();
    m_emissionTarget.Shutdown();
    m_emissionThisFrame = false;
    m_layerMapTarget.Shutdown();
    m_layerMapsThisFrame = false;
    m_vertexColorTarget.Shutdown();
    m_vertexColorPrimaryThisFrame = UINT_MAX;

    for(Pipeline& pipeline : m_emissionPipelines)
    {
        pipeline.Shutdown();
    }

    m_emissionCompositePipeline.Shutdown();
    m_emissionPipelinesAttempted = false;

    for(Pipeline& pipeline : m_layerMapPipelines)
    {
        pipeline.Shutdown();
    }

    m_layerMapPipelinesAttempted = false;

    for(Pipeline& pipeline : m_vertexColorPipelines)
    {
        pipeline.Shutdown();
    }

    m_vertexColorPipelinesAttempted = false;
    m_forwardTransparencyPass.Shutdown();
    m_forwardTransparencyAttempted = false;
    m_finalSceneColor.Shutdown();
    // Frame Generation's generated image and HUD-less copy, which outlived the renderer before (26,607,616 bytes in the
    // memory-soak runs, Documentation/Rendering/GPU_Memory_Notes.md §5). After the final drain, as the other targets here.
    m_frameGenerationOutput.Shutdown();
    m_frameGenerationHudless.Shutdown();
    m_frameGenerationImageAttemptWidth = 0;
    m_frameGenerationImageAttemptHeight = 0;
    m_frameGenerationImagesFailed = false;
    m_selectionMask.Shutdown();
    m_presentationColor.Shutdown();
    m_presentationSelectionMask.Shutdown();
    m_presentationDepth.Shutdown();
    // P-03 phase 3: the fog's depth follows the render extent; the next frame with glass creates it again.
    m_pathTracedGlassFogDepth.Shutdown();
    m_presentationResolvePass.Shutdown();
    m_geometryCounters.Shutdown();
    m_overlayDepth.Shutdown();
    m_overlaySelectionMask.Shutdown();
    m_overlayDepthHistory.Shutdown();
    m_rrFogColor.Shutdown();
    m_rrColorBeforeTransparency.Shutdown();
    m_rrTransparencyLayer.Shutdown();
    m_rrTransparencyLayerOpacity.Shutdown();
    m_rrTransparencyLayerMotion.Shutdown();
    m_forwardFrontMotion.Shutdown();
    m_forwardFrontDepth.Shutdown();
    ReleaseForwardSceneColor();

    m_brdfIntegrationLUT.Shutdown();
    m_ggxAverageAlbedoLUT.Shutdown();

    m_resourceDescriptorHeap.Shutdown();
    m_rtvDescriptorHeap.Shutdown();
    m_dsvDescriptorHeap.Shutdown();

    m_shaderLibrary.Shutdown();
    Log::Info("Renderer shutdown: resources released.");

    m_graphicsDevice.Shutdown();
}

bool Renderer::ReplaceMeshGeometry(
    Mesh& mesh,
    const void* vertices,
    size_t vertexCount,
    const unsigned int* indices,
    size_t indexCount)
{
    RecordingEligibilityScope recordingEligibility{*this};

    if (HasUnresolvedDisplacementUpdate())
    {
        Log::Error("Cannot replace geometry with an unresolved displacement update.");
        return false;
    }

    if (m_geometryUpdateFailed)
    {
        return false;
    }

    // No outstanding graphics work may reference the old buffers or BLAS.

    if (!m_commandContext.WaitForGPU())
    {
        m_geometryUpdateFailed = true;
        return false;
    }

    // Failure before this point leaves the existing geometry intact.

    if (!mesh.ReplaceGeometry(m_graphicsDevice.GetDevice(), m_resourceUploader, m_resourceDescriptorHeap, vertices,
                              vertexCount, indices, indexCount))
    {
        // Conservatively stop rendering: a partial replacement must
        // never be followed by ray tracing against stale geometry.
        m_geometryUpdateFailed = true;
        return false;
    }

    // From here onward, the existing BLAS must not be used again
    // until the replacement and TLAS refresh complete.
    m_geometryUpdateFailed = true;

    constexpr unsigned int buildFrameIndex = 0;

    if (!BeginTrackedRecording(buildFrameIndex))
    {
        Log::Error("Failed to begin geometry acceleration structure update.");
        return false;
    }

    ID3D12GraphicsCommandList4* commandList = m_commandContext.GetRayTracingCommandList();

    if (!m_rayTracingScene.RebuildMeshBLAS(m_graphicsDevice.GetRayTracingDevice(), commandList, &mesh))
    {
        AbortTrackedRecording();

        Log::Error("Failed to rebuild mesh BLAS.");
        return false;
    }

    if (!m_rayTracingScene.RefreshTLASReferences(commandList, buildFrameIndex))
    {
        AbortTrackedRecording();
        Log::Error("Failed to refresh TLAS references.");

        return false;
    }

    if (!EndTrackedRecording())
    {
        Log::Error("Failed to close geometry update command list.");
        return false;
    }

    const bool submitted = ExecuteTrackedRecording(buildFrameIndex);

    // Execute() may fail after GPU submission. Always attempt to drain.

    if (!m_commandContext.WaitForGPU())
    {
        Log::Error("GPU completion unconfirmed after geometry update.");
        return false;
    }

    if (!submitted)
    {
        Log::Error("Geometry update submission failed.");

        return false;
    }

    m_rayTracingScene.ReleaseRetiredBLASResources();

    InvalidateSceneLighting(SceneLightingInvalidation::Geometry);
    ResetSceneHistory();

    m_pendingGeometryTLASRefresh[0] = true;
    m_pendingGeometryTLASRefresh[1] = true;
    m_geometryUpdateFailed = false;

    return true;
}

bool Renderer::BuildDisplacementRequestLayout(
    const Mesh& mesh,
    const DisplacementMeshSettings& settings,
    DisplacementGPUIndexLayout& layout,
    RayTracingGeometryCounts& counts) const
{
    return RendererDisplacement::BuildDisplacementRequestLayout(mesh, settings, layout, counts);
}

bool Renderer::GenerateDisplacementMeshGPU(
    Mesh& mesh,
    Texture& heightmap,
    const DisplacementMeshSettings& settings)
{
    if (!ValidateDisplacementHeightmapRegistration() || m_heightmapRegistration.mesh != &mesh ||
        m_heightmapRegistration.texture != &heightmap)
    {
        return false;
    }

    RecordingEligibilityScope recordingEligibility{*this};

    if (HasUnresolvedDisplacementUpdate())
    {
        Log::Error("Cannot generate displacement with an unresolved displacement update.");
        return false;
    }

    using TimingClock = std::chrono::steady_clock;
    const auto timingStart = TimingClock::now();

    if (m_geometryUpdateFailed)
    {
        Log::Error("Cannot generate GPU displacement geometry: "
                   "a previous geometry update failed.");
        return false;
    }

    DisplacementGPUIndexLayout layout{};

    RayTracingGeometryCounts generatedCounts{};

    if (!BuildDisplacementRequestLayout(mesh, settings, layout, generatedCounts))
    {
        return false;
    }

    const auto layoutDone = TimingClock::now();

    const bool reusePatchStorage = m_displacementGPUPatchBuffer.HasReadyPersistentCapacity(layout.patches.size());

    // No-growth: Begin(0) fences allocator/upload-slot CPU reuse. In-place
    // geometry writes follow prior rendering on this same DIRECT queue, with
    // the existing transition barriers; no live descriptors/resources change.
    // Begin(0) also protects slot-zero TLAS instance upload writes. Shared AS
    // GPU accesses follow prior rendering on the same queue; replaced BLAS
    // resources remain retained until the combined completion wait succeeds.
    // Preparation/replacement still requires actual full-queue idle.

    if (!reusePatchStorage && !m_commandContext.WaitForGPU())
    {
        Log::Error("Failed to wait for GPU before displacement generation.");

        m_geometryUpdateFailed = true;
        return false;
    }

    const auto initialWaitDone = TimingClock::now();

    if (!reusePatchStorage && !m_displacementGPUPatchBuffer.PreparePersistentStorage(

                                  m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, layout.patches.size(),
                                  true)) // Only reached after the full WaitForGPU confirmed idle.
    {
        Log::Error("Failed to prepare persistent GPU displacement patch buffer.");

        return false;
    }

    const auto patchPreparationDone = TimingClock::now();

    constexpr unsigned int generationFrameIndex = 0;

    if (!BeginTrackedRecording(generationFrameIndex))
    {
        Log::Error("Failed to begin GPU displacement generation.");
        return false;
    }

    const auto beginDone = TimingClock::now();
    m_uploadBuffer.Reset(generationFrameIndex);
    ObserveFrameUploadReset(generationFrameIndex);

    // Save the states before recording compute transitions.
    // These are needed if the command list is aborted.
    const D3D12_RESOURCE_STATES originalVertexState = mesh.GetVertexBufferState();

    const D3D12_RESOURCE_STATES originalIndexState = mesh.GetIndexBufferState();
    const auto originalHeightmapStates = heightmap.GetSubresourceStates();
    const auto originalPatchState = m_displacementGPUPatchBuffer.GetStateSnapshot();

    const auto restoreAbortedStates = [&]()
    {
        mesh.RestoreBufferStatesAfterAbort(originalVertexState, originalIndexState);
        heightmap.RestoreStatesAfterAbort(originalHeightmapStates);

        m_displacementGPUPatchBuffer.RestoreStateAfterAbort(originalPatchState);
    };

    const auto abortGeneration = [&]()
    {
        if (!AbortTrackedRecording())
        {
            m_geometryUpdateFailed = true;

            Log::Error("Displacement recording discard unconfirmed; resource tracking remains unresolved.");

            return;
        }

        // No Execute() occurred, so none of these barriers reached the GPU.
        // This restores buffer tracking only; an AS mutation failure keeps
        // m_geometryUpdateFailed set and retains all AS ownership changes.
        restoreAbortedStates();
    };

    ID3D12GraphicsCommandList* commandList = m_commandContext.GetCommandList();

    ID3D12DescriptorHeap* descriptorHeaps[] = {m_resourceDescriptorHeap.GetHeap()};

    commandList->SetDescriptorHeaps(1, descriptorHeaps);

    const auto patchRecordingStart = TimingClock::now();

    if (!m_displacementGPUPatchBuffer.RecordUpdate(commandList, m_uploadBuffer, layout))
    {
        Log::Error("Failed to record GPU displacement patch metadata update.");
        abortGeneration();
        return false;
    }

    const auto patchRecordingDone = TimingClock::now();

    if (!m_displacementVerticesPass.Execute(commandList, mesh, heightmap, m_uploadBuffer, settings.patchesPerAxis,
                                            settings.subdivisionsPerPatch, settings.displacementScale,
                                            settings.displacementMidpoint))
    {
        Log::Error("Failed to record GPU displacement vertex generation.");
        abortGeneration();
        return false;
    }

    if (!m_displacementIndicesPass.Execute(commandList, m_uploadBuffer, mesh, settings.patchesPerAxis,
                                           settings.subdivisionsPerPatch,
                                           m_displacementGPUPatchBuffer.GetDescriptorIndex()))
    {
        Log::Error("Failed to record GPU displacement index generation.");

        abortGeneration();
        return false;
    }

    const auto computeRecordingDone = TimingClock::now();

    // AS recording mutates CPU ownership and TLAS instance metadata. From
    // this point an aborted list cannot make the scene renderable again.

    m_geometryUpdateFailed = true;

    // Compute pass read transitions order UAV writes before BLAS input reads
    // in this same list; there is no inter-submission COMMON decay here.
    ID3D12GraphicsCommandList4* buildCommandList = m_commandContext.GetRayTracingCommandList();

    if (!m_rayTracingScene.RebuildMeshBLAS(m_graphicsDevice.GetRayTracingDevice(), buildCommandList, &mesh,
                                           generatedCounts))
    {
        Log::Error("Failed to record GPU displacement BLAS rebuild.");
        abortGeneration();
        return false;
    }

    if (!m_rayTracingScene.RefreshTLASReferences(buildCommandList, generationFrameIndex))
    {
        Log::Error("Failed to refresh TLAS references after GPU displacement generation.");
        abortGeneration();
        return false;
    }

    const auto buildRecordingDone = TimingClock::now();

    if (!EndTrackedRecording())
    {
        Log::Error("Failed to close GPU displacement acceleration structure update.");
        abortGeneration();
        return false;
    }

    const auto recordingDone = TimingClock::now();

    const bool submitted = ExecuteTrackedRecording(generationFrameIndex);

    const auto executeDone = TimingClock::now();

    // Execute() may submit work even if fence signaling fails.
    // Always attempt to confirm GPU completion.

    if (!m_commandContext.WaitForGPU())
    {
        Log::Error("GPU completion unconfirmed after combined displacement/BLAS/TLAS update.");
        return false;
    }

    const auto waitDone = TimingClock::now();

    if (!submitted)
    {
        Log::Error("Failed to submit combined displacement/BLAS/TLAS update.");

        return false;
    }

    // Both submission and completion succeeded. Only now resolve staging and
    // publish the counts used provisionally during BLAS recording.

    if (!m_displacementGPUPatchBuffer.ConfirmUpdateCompletion(true))
    {
        Log::Error("Failed to resolve completed GPU displacement patch update.");
        return false;
    }

    if (!mesh.SetGPUGeneratedGeometryCounts(generatedCounts.vertexCount, generatedCounts.indexCount))
    {
        Log::Error("Failed to register GPU-generated displacement geometry counts.");
        return false;
    }

    const auto countsDone = TimingClock::now();

    // The GPU has finished using the previous BLAS resources.
    m_rayTracingScene.ReleaseRetiredBLASResources();

    // Geometry changed, so temporal rendering history is no longer valid.
    InvalidateSceneLighting(SceneLightingInvalidation::Geometry);
    ResetSceneHistory();

    // Ensure both frame slots refresh their TLAS state.
    m_pendingGeometryTLASRefresh[0] = true;
    m_pendingGeometryTLASRefresh[1] = true;

    // The generated geometry and acceleration structures are ready.
    m_geometryUpdateFailed = false;

    const auto cleanupDone = TimingClock::now();

    const auto milliseconds = [](TimingClock::time_point begin, TimingClock::time_point end)
    { return std::to_string(std::chrono::duration<double, std::milli>(end - begin).count()); };
    // CPU wall-clock only: waits include queued work and CPU blocking. Patch
    // staging records the copy; all GPU work is covered by the combined wait.
    // Total excludes formatting/logging and local teardown.
    Log::Info(std::string("Displacement CPU wall-clock ms (not GPU execution times), path=") +
              (reusePatchStorage ? "no-growth" : "idle-prepare") +
              ": layout/validation=" + milliseconds(timingStart, layoutDone) +
              ", capacity check/conditional full wait=" + milliseconds(layoutDone, initialWaitDone) +

              ", patch preparation=" + milliseconds(initialWaitDone, patchPreparationDone) +
              ", begin (includes slot fence wait)=" + milliseconds(patchPreparationDone, beginDone) +
              ", slot fence blocking wait=" + std::to_string(m_commandContext.GetBeginFenceWaitMilliseconds()) +

              ", recording setup=" + milliseconds(beginDone, patchRecordingStart) +
              ", patch staging/recording=" + milliseconds(patchRecordingStart, patchRecordingDone) +
              ", compute dispatch recording=" + milliseconds(patchRecordingDone, computeRecordingDone) +
              ", BLAS/TLAS recording=" + milliseconds(computeRecordingDone, buildRecordingDone) +
              ", combined close=" + milliseconds(buildRecordingDone, recordingDone) +

              ", combined submission call=" + milliseconds(recordingDone, executeDone) +

              ", combined blocking wait=" + milliseconds(executeDone, waitDone) + ", completion/count registration=" +
              milliseconds(waitDone, countsDone) + ", cleanup/history=" + milliseconds(countsDone, cleanupDone) +
              ", total=" + milliseconds(timingStart, cleanupDone));

    return true;
}

bool Renderer::DrainAndResolveSceneDisplacement(

    const Scene& scene,
    DisplacementCompletionResult& result)
{
    if (m_activeRecordingGeneration != 0 || m_displacementExitScopeGeneration != 0 || m_sceneResourceIdentity != scene.GetIdentity() ||
        m_sceneResourceLifetime == 0)
    {
        Log::Error("Cannot resolve scene displacement during recording or for a different scene lifetime.");
        return false;
    }

    // Replace, rather than supplement, Engine's existing teardown wait.
    // A failed drain authorizes no cancellation, publication or resource release.

    if (!m_commandContext.WaitForGPU())
    {
        return false;
    }

    const auto status = m_pendingDisplacementUpdate.status;

    if (status == DisplacementUpdateStatus::Prepared)
    {
        if (m_pendingDisplacementUpdate.frameRecovery.state != DisplacementFrameExitState::Empty ||

            !ValidateDisplacementHeightmapRegistration() || !CancelPreparedDisplacementRequest())
        {
            Log::Error("Cannot cancel prepared displacement ownership during scene teardown.");
            return false;
        }
    }

    else if (status == DisplacementUpdateStatus::Submitted)
    {
        // Queue idle alone does not resolve patch tracking or attest success.
        // Existing polling validates the original token, every later owner,
        // coverage, replacement identity and selective retirement before commit.

        if (ProcessDisplacementCompletion() != DisplacementCompletionStatus::Finalized)
        {
            Log::Error("Drained displacement submission could not be safely finalized.");

            return false;
        }
    }
    else if (status != DisplacementUpdateStatus::Empty)
    {
        Log::Error("Cannot resolve discarded, recording or uncertain displacement ownership by queue drain.");

        return false;
    }

    if (HasUnresolvedDisplacementUpdate())
    {
        return false; // Includes uncertain synchronous heightmap use and coverage.
    }

    DisplacementCompletionResult completed{};

    if (m_completedDisplacementUpdate.requestRevision != 0)
    {
        // ECS phase 9 (9h-6): owner-aware delivery went with the Mirror Test hook; no registration exists to deliver to.
        (void)scene;
        return false; // Preserve an undeliverable payload and reject release.
    }

    result = completed;
    return true;
}

std::uint64_t Renderer::GetEditorCompletedFence() const
{
    return m_commandContext.GetCompletedFenceValue();
}

std::uint64_t Renderer::GetEditorSubmissionFence() const
{
    return m_commandContext.GetLastSubmissionFenceValue();
}

std::uint64_t Renderer::PublishEditorVoxelOverlay(const EditorVoxelOverlay::Data& data, std::string* error)
{
    m_editorVoxelPass.CollectRetired(m_commandContext.GetCompletedFenceValue());
    return m_editorVoxelPass.Publish(m_graphicsDevice.GetDevice(), m_resourceUploader, data,
        m_commandContext.GetLastSubmissionFenceValue(), error);
}

void Renderer::ClearEditorVoxelOverlay()
{
    m_editorVoxelPass.Clear(m_commandContext.GetLastSubmissionFenceValue());
}

bool Renderer::ConfigureVoxelResidency(std::uint32_t regionBricks, int baseExponent, std::uint32_t window, std::string* error)
{
    return m_voxelResidency.Configure(regionBricks, baseExponent, window, m_commandContext.GetLastSubmissionFenceValue(), error);
}

void Renderer::ReleaseAirField()
{
    m_airField.Release(m_commandContext.GetLastSubmissionFenceValue());
}

bool Renderer::RequestsVolumetrics(const RendererOptions& options) noexcept
{
    return (options.air && options.air->enabled) || options.airMist || options.airCells || options.airTemperature ||
        options.airDivergence || options.airVisualization;
}

// M0c.5 Stage 5.3: the render-thread half, between frames: the same objects the Editor created in InitializeSceneRenderer before
// this stage, from m_shaderLibrary (holding the worker's shaders by now, so these are lookups and pipeline creation).
bool Renderer::InitializeVolumetrics()
{
    const MemoryCategoryScope memoryScope(MemoryCategory::AirVolumetrics);
    const TransitionTiming::Scope initializationTiming("AIR and volumetrics initialization (render thread)", 0.0,
        TransitionTiming::TransitionsAndStartup);
    ID3D12Device* device = m_graphicsDevice.GetDevice();

    if(!m_editorAirPass.Initialize(device, m_shaderLibrary))
    {
        Log::Error("Failed to initialize the editor air visualization pass.");
        return false;
    }

    // AIR.1: allocates nothing until air is first enabled; the uninitialized field records nothing (AirField::Record).
    if(!m_airField.Initialize(device, m_resourceDescriptorHeap, m_shaderLibrary))
    {
        Log::Error("Failed to initialize the air field.");
        return false;
    }

    // Created here rather than by the first projection's frame; a failure is retried there, as before.
    if(!m_airField.GetPressure().PreparePipelines())
    {
        Log::Warning("The AIR pressure solver's pipelines could not be created yet; the first projection retries.");
    }

    // AIR.4F F3: allocates nothing until mist is first drawn, except (F4.1) the noise volumes uploaded here.
    const std::filesystem::path mistTextures = WindowsWindow::GetExecutableDirectory() / "assets" / "Textures" / "Air";

    if(!m_editorMistPass.Initialize(device, m_resourceDescriptorHeap, m_shaderLibrary, m_resourceUploader,
            mistTextures / "MistWorley64.dds", mistTextures / "MistCurl64.dds", mistTextures / "MistFilaments128.dds") ||
        !m_editorMistPass.EnsureMistPipelines())
    {
        Log::Error("Failed to initialize the editor mist pass.");
        return false;
    }

    return true;
}

namespace
{
    // ENGINE_AIR_ASYNC=0: AIR stays on the frame queue for the whole session (A/B measurement).
    bool AirAsyncComputeAllowedByEnvironment()
    {
        static const bool allowed = []
        {
            const char* setting = std::getenv("ENGINE_AIR_ASYNC");
            return setting == nullptr || std::string_view(setting) != "0";
        }();
        return allowed;
    }

    // ENGINE_AIR_ASYNC_SPLIT=0: frames that read AIR keep it on the frame queue instead of splitting their recording (A/B measurement).
    bool AirAsyncSplitAllowedByEnvironment()
    {
        static const bool allowed = []
        {
            const char* setting = std::getenv("ENGINE_AIR_ASYNC_SPLIT");
            return setting == nullptr || std::string_view(setting) != "0";
        }();
        return allowed;
    }
}

ID3D12GraphicsCommandList* Renderer::SplitForAirReaders(ID3D12GraphicsCommandList* commandList, unsigned int frameIndex)
{
    if(!m_airSplitPending)
    {
        return commandList;
    }

    m_airSplitPending = false;
    ID3D12GraphicsCommandList* second = m_commandContext.SplitForAsyncComputeReaders(frameIndex);

    if(second == nullptr)
    {
        Log::Error("AIR async compute: the frame recording could not be split at AIR's first reader; the frame is discarded.");
        return nullptr;
    }

    // A new list starts without state: the frame's shader-visible heap again (each pass sets its own root signature and targets).
    ID3D12DescriptorHeap* heaps[] = {m_resourceDescriptorHeap.GetHeap()};
    second->SetDescriptorHeaps(1, heaps);
    MarkDredStage(second, L"Frame: after AIR's compute work");
    m_airField.PrepareForFrameReaders(second);
    return second;
}

bool Renderer::EnsureAirQueueTiming()
{
    AirQueueTiming& timing = m_airQueueTiming;

    if(timing.ticks != nullptr || timing.attempted)
    {
        return timing.ticks != nullptr;
    }

    timing.attempted = true;
    ID3D12Device* device = m_graphicsDevice.GetDevice();
    // Per slot: AIR's start and end (on AIR's queue), then the direct list's AIR-point and frame-end stamps.
    constexpr UINT Queries = 4 * CommandContext::FrameCount;
    D3D12_QUERY_HEAP_DESC heapDescription{};
    heapDescription.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    heapDescription.Count = Queries;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    description.Width = Queries * sizeof(UINT64);
    description.Height = 1;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.SampleDesc.Count = 1;
    description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* mapped = nullptr;
    void* spanMapped = nullptr;
    UINT64 frequency = 0;

    if(device == nullptr || FAILED(device->CreateQueryHeap(&heapDescription, IID_PPV_ARGS(&timing.heap))) ||
        FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &description, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(&timing.readback))) || FAILED(timing.readback->Map(0, nullptr, &mapped)) ||
        FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &description, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(&timing.spanReadback))) || FAILED(timing.spanReadback->Map(0, nullptr, &spanMapped)) ||
        FAILED(m_commandContext.GetCommandQueue()->GetTimestampFrequency(&frequency)) || frequency == 0)
    {
        Log::Warning("AIR queue timing unavailable (query heap, readback or timestamp frequency).");
        timing.heap.Reset();
        timing.readback.Reset();
        timing.spanReadback.Reset();
        return false;
    }

    timing.heap->SetName(L"AIR queue timing");
    timing.readback->SetName(L"AIR queue timing readback");
    timing.spanReadback->SetName(L"AIR frame span readback");
    timing.ticks = static_cast<const UINT64*>(mapped);
    timing.spanTicks = static_cast<const UINT64*>(spanMapped);
    timing.directTicksPerMillisecond = static_cast<double>(frequency) / 1000.0;
    frequency = 0;

    // The span compares stamps from both queues on CPU time: each queue's clock calibration, taken once here.
    LARGE_INTEGER qpcFrequency{};
    QueryPerformanceFrequency(&qpcFrequency);
    timing.qpcTicksPerMillisecond = static_cast<double>(qpcFrequency.QuadPart) / 1000.0;

    if(FAILED(m_commandContext.GetCommandQueue()->GetClockCalibration(&timing.directCalibrationGpu, &timing.directCalibrationCpu)))
    {
        timing.qpcTicksPerMillisecond = 0.0;
    }

    // Timestamps on a compute queue use that queue's frequency; without one, async frames go untimed.
    if(ID3D12CommandQueue* compute = m_commandContext.GetComputeQueue();
        compute != nullptr && SUCCEEDED(compute->GetTimestampFrequency(&frequency)) && frequency != 0 &&
        SUCCEEDED(compute->GetClockCalibration(&timing.computeCalibrationGpu, &timing.computeCalibrationCpu)))
    {
        timing.computeTicksPerMillisecond = static_cast<double>(frequency) / 1000.0;
    }

    return true;
}

void Renderer::RecordAirFrameEnd(ID3D12GraphicsCommandList* commandList, unsigned int frameIndex)
{
    AirQueueTiming& timing = m_airQueueTiming;

    if(timing.ticks == nullptr || frameIndex >= CommandContext::FrameCount || !timing.directPoint[frameIndex])
    {
        return;
    }

    timing.directPoint[frameIndex] = false;
    commandList->EndQuery(timing.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, frameIndex * 4 + 3);
    commandList->ResolveQueryData(timing.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, frameIndex * 4 + 2, 2, timing.spanReadback.Get(),
        (frameIndex * 4 + 2) * sizeof(UINT64));
    timing.spanPending[frameIndex] = true;
}

void Renderer::RecordAirWork(ID3D12GraphicsCommandList* commandList, const RendererOptions& options, unsigned int frameIndex)
{
    AirQueueStatistics& statistics = m_airQueueStatistics;
    AirQueueTiming& timing = m_airQueueTiming;

    statistics.lastBeginFenceWaitMilliseconds = m_commandContext.GetBeginFenceWaitMilliseconds();

    // This slot's previous AIR timestamps: Begin waited for its fence.
    if(timing.ticks != nullptr && timing.pending[frameIndex])
    {
        const UINT64 start = timing.ticks[frameIndex * 4];
        const UINT64 end = timing.ticks[frameIndex * 4 + 1];
        const bool measuredAsync = timing.async[frameIndex];
        const double ticksPerMillisecond = measuredAsync ? timing.computeTicksPerMillisecond : timing.directTicksPerMillisecond;

        if(end >= start && ticksPerMillisecond > 0.0)
        {
            statistics.lastMilliseconds = static_cast<double>(end - start) / ticksPerMillisecond;
            statistics.lastMeasuredAsync = measuredAsync;
            ++statistics.measuredFrames;
            statistics.lastSpanMilliseconds = -1.0;

            // The GPU frame span from the AIR point on the direct queue, on CPU time: max(AIR end, direct end) - AIR point.
            if(timing.spanPending[frameIndex] && timing.qpcTicksPerMillisecond > 0.0 && timing.directTicksPerMillisecond > 0.0)
            {
                const auto toCpuMilliseconds = [&](UINT64 ticks, bool compute)
                {
                    const UINT64 calibrationGpu = compute ? timing.computeCalibrationGpu : timing.directCalibrationGpu;
                    const UINT64 calibrationCpu = compute ? timing.computeCalibrationCpu : timing.directCalibrationCpu;
                    const double perMillisecond = compute ? timing.computeTicksPerMillisecond : timing.directTicksPerMillisecond;
                    return static_cast<double>(calibrationCpu) / timing.qpcTicksPerMillisecond +
                        static_cast<double>(static_cast<std::int64_t>(ticks - calibrationGpu)) / perMillisecond;
                };
                const double airPoint = toCpuMilliseconds(timing.spanTicks[frameIndex * 4 + 2], false);
                const double directEnd = toCpuMilliseconds(timing.spanTicks[frameIndex * 4 + 3], false);
                const double airEnd = toCpuMilliseconds(end, measuredAsync);
                statistics.lastSpanMilliseconds = (std::max)(airEnd, directEnd) - airPoint;
            }
        }

        timing.pending[frameIndex] = false;
    }

    timing.spanPending[frameIndex] = false;
    timing.directPoint[frameIndex] = false;

    const AirFrameRequest request = options.air.value_or(AirFrameRequest{});

    // Without enabled AIR the field records nothing (AirField::Record), on the frame list as before.
    if(!request.enabled || !m_airField.IsInitialized())
    {
        statistics.lastAsync = false;
        m_airField.Record(commandList, m_resourceDescriptorHeap, m_uploadBuffer, request, m_voxelResidency.GetBinding(), frameIndex,
            m_commandContext.GetLastSubmissionFenceValue(), m_commandContext.GetCompletedFenceValue());
        return;
    }

    // The frame's readers of AIR, all on the frame list after AIR: the mist (only while it is shown: haze alone never reads the
    // field, EditorMistPass mistActive) and the Editor's AIR views. The VX.5 residency's copies this frame are written on the frame
    // list before AIR, which reads the residency. Stage markers record timestamps their owners resolve on the frame list.
    const bool readers = (options.airMist && options.airMist->mistVisible) || options.airCells || options.airTemperature ||
        options.airDivergence || options.airVisualization;
    bool async = false;
    m_airSplitPending = false;

    if(!m_airAsyncCompute || !AirAsyncComputeAllowedByEnvironment() || !m_commandContext.HasAsyncCompute())
    {
        ++statistics.syncDisabled;
    }
    else if(readers && !AirAsyncSplitAllowedByEnvironment())
    {
        ++statistics.syncReaders;
    }
    else if(m_voxelResidency.RecordedWritesLastFrame())
    {
        ++statistics.syncVoxelUploads;
    }
    else if(m_airField.HasStageMarkers())
    {
        ++statistics.syncStageMarkers;
    }
    else
    {
        async = true;
    }

    ID3D12GraphicsCommandList* list = commandList;

    if(async)
    {
        list = m_commandContext.BeginAsyncCompute(frameIndex);

        if(list == nullptr)
        {
            list = commandList;
            async = false;
            ++statistics.syncDisabled;
        }
    }

    ++(async ? statistics.asyncFrames : statistics.syncFrames);
    statistics.lastAsync = async;

    // Readers of AIR in an async frame read it after the split (RecordRenderFrame, SplitForAirReaders).
    if(async && readers)
    {
        m_airSplitPending = true;
        ++statistics.asyncSplitFrames;
    }

    const bool timed = EnsureAirQueueTiming() &&
        (async ? timing.computeTicksPerMillisecond : timing.directTicksPerMillisecond) > 0.0;

    if(timed)
    {
        // The span's start on the direct list, whichever queue AIR uses; RecordAirFrameEnd adds its end and resolves the pair.
        commandList->EndQuery(timing.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, frameIndex * 4 + 2);
        timing.directPoint[frameIndex] = true;
        list->EndQuery(timing.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, frameIndex * 4);
    }

    // A buffer AIR creates while it records (first enable, a new window, mist, pressure or motor storage) is activated and
    // zero-filled on the frame list at once: the compute work then waits for this frame's direct list instead of overlapping it.
    const std::uint64_t activations = TextureMemoryAllocator::GetFrameRecordingActivationCount();
    m_airField.SetComputeQueueRecording(async);
    m_airField.Record(list, m_resourceDescriptorHeap, m_uploadBuffer, request, m_voxelResidency.GetBinding(), frameIndex,
        m_commandContext.GetLastSubmissionFenceValue(), m_commandContext.GetCompletedFenceValue());
    m_airField.SetComputeQueueRecording(false);

    if(async && activations != TextureMemoryAllocator::GetFrameRecordingActivationCount())
    {
        m_commandContext.RequireAsyncComputeAfterFrame();
        ++statistics.afterFrame;
    }

    if(timed)
    {
        list->EndQuery(timing.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, frameIndex * 4 + 1);
        list->ResolveQueryData(timing.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, frameIndex * 4, 2, timing.readback.Get(),
            frameIndex * 4 * sizeof(UINT64));
        timing.pending[frameIndex] = true;
        timing.async[frameIndex] = async;
    }
}

// M0c.5 Stage 5.3: called by an Editor frame that requests AIR, its views, mist or haze, before it records. Returns whether
// they can be recorded this frame.
bool Renderer::PrepareVolumetrics()
{
    if(m_volumetricState == VolumetricState::Ready)
    {
        return true;
    }

    if(m_volumetricState == VolumetricState::Failed)
    {
        return false;
    }

    static constexpr const char* JobKey = "AIR and volumetric shaders";
    const auto milliseconds = [this]()
    {
        return std::to_string(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
            m_volumetricRequested).count());
    };

    if(m_volumetricState == VolumetricState::NotRequested)
    {
        m_volumetricRequested = std::chrono::steady_clock::now();

        // M0c.5 Stage 5.5: on a pipeline worker of its own (the same RayTracingPipelineWorker), created on this first request,
        // so the job runs beside the configuration's DXR pipelines instead of queueing behind them. If it cannot start, the
        // shared pipeline worker takes the job as before.
        if(!m_volumetricWorker)
        {
            auto worker = std::make_unique<RayTracingPipelineWorker>();

            if(worker->Start())
            {
                m_volumetricWorker = std::move(worker);
            }
        }

        RayTracingPipelineWorker* const volumetricWorker = m_volumetricWorker ? m_volumetricWorker.get() :
            (m_pipelineWorkerRunning ? m_pipelineWorker.get() : nullptr);

        // Without any worker: synchronous, as every Editor start was before Stage 5.3.
        if(!volumetricWorker)
        {
            m_volumetricState = InitializeVolumetrics() ? VolumetricState::Ready : VolumetricState::Failed;
            Log::Info("AIR and volumetrics initialized synchronously (no pipeline worker) in " + milliseconds() + " ms.");
            return m_volumetricState == VolumetricState::Ready;
        }

        auto shaders = std::make_shared<ShaderLibrary>();
        const std::filesystem::path root = m_assetRoot / "Shaders";
        // Read only (GetDevice); Shutdown joins the worker before releasing it.
        GraphicsDevice* graphicsDevice = &m_graphicsDevice;
        RayTracingPipelineRequest request{};
        request.key = JobKey;
        request.device = m_graphicsDevice.GetRayTracingDevice();
        // The same Initialize calls as InitializeVolumetrics, on throwaway objects with a private library and private (never
        // initialized) heap and uploader, which these calls only store: they compile exactly the shaders the real objects load,
        // and their pipelines warm the driver's cache. No descriptor, upload or renderer state is touched; only free-threaded
        // device methods are called.
        request.prepareAuxiliary = [shaders, root, graphicsDevice]()
        {
            const MemoryCategoryScope memoryScope(MemoryCategory::AirVolumetrics);

            if(!shaders->Initialize(root))
            {
                return false;
            }

            ID3D12Device* device = graphicsDevice->GetDevice();
            DescriptorHeap unusedHeap;
            ResourceUploader unusedUploader;
            auto views = std::make_unique<EditorAirPass>();
            auto field = std::make_unique<AirField>();
            auto mist = std::make_unique<EditorMistPass>();
            const bool compiled = views->Initialize(device, *shaders) && field->Initialize(device, unusedHeap, *shaders) &&
                field->GetPressure().PreparePipelines() &&
                mist->Initialize(device, unusedHeap, *shaders, unusedUploader, {}, {}, {}) && mist->EnsureMistPipelines();
            mist->Shutdown();
            field->Shutdown();
            views->Shutdown();
            return compiled;
        };

        if(!volumetricWorker->Submit(std::move(request)))
        {
            m_volumetricState = VolumetricState::Failed;
            Log::Error("AIR and volumetrics could not be queued for preparation; they stay off for this session.");
            return false;
        }

        m_volumetricShaders = std::move(shaders);
        m_volumetricState = VolumetricState::Preparing;
        Log::Info("AIR and volumetrics requested: compiling their shaders on the pipeline worker.");
        return false;
    }

    RayTracingPipelineWorker* const volumetricWorker = m_volumetricWorker ? m_volumetricWorker.get() : m_pipelineWorker.get();

    if(volumetricWorker->GetState(JobKey) != RayTracingPipelineJobState::Completed)
    {
        return false;
    }

    const auto outcome = volumetricWorker->TakeCompleted(JobKey);
    const bool compiled = outcome && outcome->succeeded && outcome->device == m_graphicsDevice.GetRayTracingDevice();
    const std::size_t adopted = compiled ? m_shaderLibrary.AdoptShaders(*m_volumetricShaders) : 0;
    m_volumetricShaders->Shutdown();
    m_volumetricShaders.reset();
    m_volumetricState = compiled && InitializeVolumetrics() ? VolumetricState::Ready : VolumetricState::Failed;

    if(m_volumetricState == VolumetricState::Ready)
    {
        Log::Info("AIR and volumetrics ready " + milliseconds() + " ms after the first request (" + std::to_string(adopted) +
            " shaders prepared on the pipeline worker, from the shader cache or DXC).");
    }
    else
    {
        Log::Error("AIR and volumetrics could not be prepared; AIR, mist and haze stay off for this session.");
    }

    return m_volumetricState == VolumetricState::Ready;
}

bool Renderer::InitializePackagedAir(std::span<const std::byte> worley, std::span<const std::byte> curl, std::span<const std::byte> filaments,
    PackagedAirInitialization* report)
{
    if(m_airField.IsInitialized())
    {
        return true;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::AirVolumetrics);

    if(!m_packagedRuntime)
    {
        Log::Error("InitializePackagedAir is for packaged runtimes; the Editor initializes AIR at startup.");
        return false;
    }

    const auto started = std::chrono::steady_clock::now();
    PackagedAirInitialization result;

    // The pipelines come from the cooked bootstrap (Feature::Air): creation only, never compilation. The field's storage waits for its
    // first enabled frame, as in the Editor.
    if(!m_airField.Initialize(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, m_shaderLibrary))
    {
        Log::Error("Packaged AIR: the air field's pipelines could not be created; AIR stays off.");
        return false;
    }

    result.pressurePipelines = m_airField.GetPressure().PreparePipelines();
    result.noiseVolumes = m_editorMistPass.LoadPackagedNoise(m_resourceUploader, worley, curl, filaments);
    result.mistPipelines = m_editorMistPass.EnsureMistPipelines();
    result.milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();

    if(!result.pressurePipelines)
    {
        Log::Warning("Packaged AIR: the pressure solver's pipelines could not be created; the projection is never run.");
    }

    if(!result.mistPipelines)
    {
        Log::Warning("Packaged AIR: the mist's pipelines could not be created; the mist is simulated but never drawn.");
    }

    Log::Info("R1.5b: packaged AIR initialized in " + std::to_string(result.milliseconds) + " ms: air field, pressure solver " +
        (result.pressurePipelines ? "ready" : "unavailable") + ", mist " + (result.mistPipelines ? "ready" : "unavailable") + ", " +
        std::to_string(result.noiseVolumes) + " of 3 noise volumes.");

    if(report)
    {
        *report = result;
    }

    return true;
}

void Renderer::ResetVoxelResidency()
{
    m_voxelResidency.Reset(m_commandContext.GetLastSubmissionFenceValue());
}

std::optional<std::uint32_t> Renderer::AddVoxelResidencyRegion(const Voxel::Residency::PackedRegion& region)
{
    return m_voxelResidency.AddRegion(region, m_commandContext.GetCompletedFenceValue());
}

void Renderer::RemoveVoxelResidencyRegion(std::uint32_t slot)
{
    m_voxelResidency.RemoveRegion(slot);
}

void Renderer::SetVoxelResidencyTable(std::vector<Voxel::Residency::TableEntry> table)
{
    m_voxelResidency.SetTable(std::move(table));
}

std::vector<std::uint32_t> Renderer::TakeUploadedVoxelResidencySlots()
{
    return m_voxelResidency.TakeUploadedSlots();
}

bool Renderer::WaitForGPU()
{
    return m_commandContext.WaitForGPU();
}

bool Renderer::TryGetFinalSceneImage(FinalSceneImage& image) const
{
    image = {};

    if(m_resizeFailed || !m_finalSceneColor.GetResource() || m_finalSceneColor.GetSRVIndex() == UINT_MAX)
    {
        return false;
    }

    // The scene behind the image needs a coherent render extent too.
    if(m_sceneWidth == 0 || m_sceneHeight == 0 || m_outputWidth == 0 || m_outputHeight == 0 ||
       m_finalSceneColor.GetWidth() != m_outputWidth || m_finalSceneColor.GetHeight() != m_outputHeight)
    {
        return false;
    }

    image.srv = m_resourceDescriptorHeap.GetGPUHandle(m_finalSceneColor.GetSRVIndex());
    image.width = m_outputWidth;
    image.height = m_outputHeight;
    return true;
}

ID3D12Device* Renderer::GetDevice()
{
    return m_graphicsDevice.GetDevice();
}

ResourceUploader& Renderer::GetResourceUploader()
{
    return m_resourceUploader;
}

DescriptorHeap& Renderer::GetResourceDescriptorHeap()
{
    return m_resourceDescriptorHeap;
}

ShaderLibrary& Renderer::GetShaderLibrary()
{
    return m_shaderLibrary;
}

DebugUI& Renderer::GetDebugUI()
{
    return m_debugUI;
}

// Runtime environment discovery and preprocessing

bool Renderer::DiscoverEnvironments()
{
    if(m_packagedRuntime) { Log::Error("Loose environment discovery rejected in packaged mode."); return false; }
    m_availableEnvironments.clear();

    const std::filesystem::path environmentDirectory = m_assetRoot / "Textures" / "Environment";

    std::error_code error;

    if (!std::filesystem::exists(environmentDirectory, error) || error)
    {
        Log::Error("Failed to discover environment directory.");
        return false;
    }

    std::filesystem::directory_iterator iterator(
        environmentDirectory,
        error);
    const std::filesystem::directory_iterator end;

    if (error)
    {
        Log::Error("Failed iterating through environment directory.");
        return false;
    }

    for (; iterator != end; iterator.increment(error))
    {
        if (error)
        {
            Log::Error("Error iterating through directory.");
            m_availableEnvironments.clear();
            return false;
        }

        const auto& entry = *iterator;

        if (!entry.is_regular_file(error))
        {
            if (error)
            {
                m_availableEnvironments.clear();
                return false;
            }

            continue;
        }

        std::string extension = entry.path().extension().string();

        std::transform(extension.begin(), extension.end(), extension.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

        if (extension != ".hdr")
        {
            continue;
        }

        EnvironmentAsset asset;
        asset.displayName = entry.path().stem().string();
        asset.relativePath = std::filesystem::relative(entry.path(), m_assetRoot, error);

        if (error)
        {
            m_availableEnvironments.clear();
            return false;
        }

        m_availableEnvironments.push_back(std::move(asset));
    }

    std::sort(m_availableEnvironments.begin(), m_availableEnvironments.end(),
              [](const EnvironmentAsset& a, const EnvironmentAsset& b) { return a.displayName < b.displayName; });

    // Append so existing demo/default HDRI ordering and bootstrap selection are preserved.
    m_availableEnvironments.push_back({"None", {}, SceneDocument::NoneEnvironmentReference});
    return true;
}

std::string Renderer::CalibratedEnvironmentIdentity(const std::string& identity, float radianceScale)
{
    std::uint32_t bits = 0;
    std::memcpy(&bits, &radianceScale, sizeof(bits));
    char suffix[16];
    std::snprintf(suffix, sizeof(suffix), "|scale=%08x", bits);
    return identity + suffix;
}

bool Renderer::SetEnvironment(size_t index, float radianceScale)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::MeshesTextures);

    if(m_packagedRuntime) { Log::Error("Loose environment selection rejected in packaged mode."); return false; }
    // A synchronous selection is newer intent than any asynchronous request in flight.
    CancelEnvironmentPreparation();
    if (index >= m_availableEnvironments.size())
    {
        Log::Error("Invalid environment index.");
        return false;
    }

    if(m_availableEnvironments[index].reference == SceneDocument::NoneEnvironmentReference)
        return SetEnvironmentImage(nullptr,SceneDocument::NoneEnvironmentReference,"None",SceneDocument::NoneEnvironmentReference,
            radianceScale);

    const EnvironmentAsset& requested = m_availableEnvironments[index];
    const std::string calibrated = CalibratedEnvironmentIdentity("loose:" + requested.relativePath.generic_string(), radianceScale);

    if (index == m_currentEnvironmentIndex && calibrated == m_environmentIdentity)
    {
        return true;
    }

    if (!m_commandContext.WaitForGPU())
    {
        Log::Error("Failed to confirm GPU completion before environment switch.");
        return false;
    }

    m_environment.Shutdown();

    const EnvironmentAsset& asset = m_availableEnvironments[index];

    if(m_packagedRuntime) { Log::Error("Loose environment loading rejected in packaged mode."); return false; }
    const std::filesystem::path environmentPath = m_assetRoot / asset.relativePath;

    if (!m_environment.Initialize(m_graphicsDevice.GetDevice(), environmentPath, m_resourceUploader,
                                  m_resourceDescriptorHeap, radianceScale))
    {
        Log::Error("Failed to initialize environment: " + asset.displayName);

        m_environment.Shutdown();
        return false;
    }

    if (!PreprocessEnvironment(m_environment))
    {
        Log::Error("Failed to preprocess environment: " + asset.displayName);

        // Defer resource release to shutdown: preprocessing may have submitted work.
        return false;
    }

    m_currentEnvironmentIndex = index;

    InvalidateSceneLighting(SceneLightingInvalidation::Environment);
    ResetSceneHistory();

    m_environmentIdentity = calibrated;
    Log::Info("Environment changed to: " + asset.displayName);

    return true;
}

bool Renderer::SetEnvironmentImage(const HDRImageData* image,std::string identity,std::string displayName,std::string reference,
    float radianceScale)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::MeshesTextures);

    // The source identity selects the built-in black environment; the calibrated one only detects changes.
    const bool none=!image && identity == SceneDocument::NoneEnvironmentReference;
    CancelEnvironmentPreparation();
    identity=CalibratedEnvironmentIdentity(identity,radianceScale);
    if(identity==m_environmentIdentity) return true;
    if(m_activeRecordingGeneration || !m_commandContext.WaitForGPU() || !m_commandContext.DiscardCommandsAfterGPUDrain())
    { Log::Error("Environment replacement requires a confirmed GPU drain outside recording."); return false; }
    m_environment.Shutdown();
    HDRImageData black;
    if(none)
    {
        black=MakeBlackEnvironmentImage();
        image=&black;
    }
    const bool loaded=image ? m_environment.Initialize(m_graphicsDevice.GetDevice(),*image,m_resourceUploader,m_resourceDescriptorHeap,radianceScale) :
        m_environment.Initialize(m_graphicsDevice.GetDevice(),std::filesystem::path{},m_resourceUploader,m_resourceDescriptorHeap,radianceScale);
    if(!loaded || !PreprocessEnvironment(m_environment)) { Log::Error("Required environment upload/conversion failed."); return false; }
    m_environmentIdentity=std::move(identity);
    auto entry=std::find_if(m_availableEnvironments.begin(),m_availableEnvironments.end(),[&](const auto& e){return e.relativePath.empty() && e.reference==reference && e.displayName==displayName;});
    if(entry==m_availableEnvironments.end()) { m_availableEnvironments.push_back({std::move(displayName),{},std::move(reference)}); m_currentEnvironmentIndex=m_availableEnvironments.size()-1; }
    else m_currentEnvironmentIndex=static_cast<size_t>(entry-m_availableEnvironments.begin());
    InvalidateSceneLighting(SceneLightingInvalidation::Environment);
    ResetSceneHistory(); return true;
}

bool Renderer::PreprocessEnvironment(EnvironmentMap& environment)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::MeshesTextures);

    RecordingEligibilityScope recordingEligibility{*this};

    EnvironmentMipPass environmentMipPass;

    EquirectangularToCubemapPass equirectangularToCubemapPass;

    DiffuseIrradiancePass diffuseIrradiancePass;

    GGXMultiscatterIrradiancePass ggxMultiscatterIrradiancePass;

    auto cleanup = [&]()
    {
        ggxMultiscatterIrradiancePass.Shutdown();
        diffuseIrradiancePass.Shutdown();

        equirectangularToCubemapPass.Shutdown();

        environmentMipPass.Shutdown();
    };

    ID3D12Device* device = m_graphicsDevice.GetDevice();

    if (!environmentMipPass.Initialize(device, m_shaderLibrary, m_rtvDescriptorHeap, environment.GetSourceTexture()))
    {
        Log::Error("Failed to initialize environment mip pass.");
        cleanup();
        return false;
    }

    if (!equirectangularToCubemapPass.Initialize(device, m_shaderLibrary, m_rtvDescriptorHeap,
                                                 environment.GetCubemap()))
    {
        Log::Error("Failed to initialize equirectangular-to-cubemap pass.");
        cleanup();
        return false;
    }

    if (!diffuseIrradiancePass.Initialize(device, m_shaderLibrary, m_rtvDescriptorHeap,
                                          environment.GetDiffuseIrradiance()))
    {
        Log::Error("Failed to initialize diffuse irradiance pass.");
        cleanup();
        return false;
    }

    if (!ggxMultiscatterIrradiancePass.Initialize(device, m_shaderLibrary, m_rtvDescriptorHeap,
                                                  environment.GetGGXMultiscatterIrradiance()))
    {
        Log::Error("Failed to initialize GGX multiscatter irradiance pass.");
        cleanup();
        return false;
    }

    if (!BeginTrackedRecording(0))
    {
        Log::Error("Failed to begin environment preprocessing.");
        cleanup();
        return false;
    }

    ID3D12GraphicsCommandList* commandList = m_commandContext.GetCommandList();

    ID3D12DescriptorHeap* descriptorHeaps[] = {m_resourceDescriptorHeap.GetHeap()};

    commandList->SetDescriptorHeaps(1, descriptorHeaps);

    environmentMipPass.Execute(commandList, environment.GetSourceTexture());

    // Placed cubes start undefined: discard each before its first draw (TextureMemoryAllocator.h). The source and the
    // CDF buffers were activated before their uploads.
    TextureMemoryAllocator::RecordActivation(commandList, environment.GetDiffuseIrradiance().GetResource(),
        environment.GetDiffuseIrradiance().GetSubresourceState(0));
    diffuseIrradiancePass.Execute(commandList, environment.GetSourceTexture(), environment.GetDiffuseIrradiance());

    TextureMemoryAllocator::RecordActivation(commandList, environment.GetCubemap().GetResource(),
        environment.GetCubemap().GetSubresourceState(0));
    equirectangularToCubemapPass.Execute(commandList, environment.GetSourceTexture(), environment.GetCubemap());

    TextureMemoryAllocator::RecordActivation(commandList, environment.GetGGXMultiscatterIrradiance().GetResource(),
        environment.GetGGXMultiscatterIrradiance().GetSubresourceState(0));
    ggxMultiscatterIrradiancePass.Execute(commandList, environment.GetSourceTexture(), m_brdfIntegrationLUT,
                                          environment.GetGGXMultiscatterIrradiance());

    if (!EndTrackedRecording())
    {
        Log::Error("Failed to end environment preprocessing.");
        cleanup();
        return false;
    }

    const bool submitted = ExecuteTrackedRecording(0);

    if (!m_commandContext.WaitForGPU())
    {
        Log::Error("Failed to confirm environment preprocessing completion; retaining temporary GPU resources until process exit.");

        // These passes own raw D3D12 pointers. Do not release them or recycle their
        // descriptors while submitted work may still reference them.
        return false;
    }

    cleanup();

    if (!submitted)
    {
        Log::Error("Failed to execute environment preprocessing.");
        return false;
    }

    return true;
}

const RendererStatistics& Renderer::GetStatistics() const
{
    return m_statistics;
}

StructuredBuffer& Renderer::CurrentMaterialBuffer()
{
    ENGINE_ASSERT(m_activeRecordingSlot < CommandContext::FrameCount);
    return m_materialBuffers[m_activeRecordingSlot];
}

void Renderer::ShutdownMaterialTables()
{
    InvalidateMaterialAdmission();
    for(auto& replacement : m_materialReplacements) replacement.reset();
    m_publishedMaterialIdentities.clear();
    // Same checked completion/discard precondition as the former single scene table.
    for(auto& buffer : m_materialBuffers)
    {
        buffer.Shutdown();
    }

    for(auto& upload : m_materialUpload) upload.Shutdown();
    m_materialPublication = {};
    // Masked materials: a new table restarts its revisions, so the masked set (and M5's micromap inputs) is read again.
    m_maskedMaterialsPublicationRevision = UINT64_MAX;
    m_materialDependencies.ClearAfterGPUDrain();

    for(auto& entry : m_preparedTextureUploads)
    {
        entry.upload->ClearAfterGPUDrain();
    }

    m_preparedTextureUploads.clear();
}

bool Renderer::SubmitMaterialTableSnapshot(std::uint64_t identity, const std::vector<GPUMaterial>& records,
    std::string* errorMessage)
{
    if(errorMessage)
    {
        errorMessage->clear();
    }

    if(identity == 0 || identity != m_sceneResourceLifetime || !m_sceneResourceScene ||
       m_sceneInitializationAttempt.candidate || m_activeRecordingGeneration != 0 ||
       m_displacementExitScopeGeneration != 0 || m_resizeFailed)
    {
        if(errorMessage)
        {
            *errorMessage = "Material publication requires the current initialized scene and no active recording.";
        }

        return false;
    }

    if(!m_materialPublication.SetSnapshot(records))
    {
        if(errorMessage)
        {
            *errorMessage = "Invalid material count, parameters, revision, or changed texture bindings.";
        }

        return false;
    }

    return true;
}

bool Renderer::RecordMaterialTable(unsigned int slot, ID3D12GraphicsCommandList* commandList)
{
    if(!commandList || slot >= CommandContext::FrameCount || m_activeRecordingSlot != slot ||
       m_activeRecordingGeneration == 0 || m_materialPublication.revision == 0)
    {
        return false;
    }

    if(!m_materialDependencies.Acquire(slot, m_commandContext.GetCompletedFenceValue(), m_materialPublication.revision))
    {
        return false;
    }

    if(m_materialPublication.published[slot] == m_materialPublication.revision)
    {
        return true;
    }

    if(auto& replacement = m_materialReplacements[slot])
    {
        // Acquire above proves this slot's last submitted use completed and no
        // unresolved recording owns it. Other slots keep their old generation.
        m_materialBuffers[slot].Swap(replacement->buffer);
        m_materialUpload[slot].Swap(replacement->upload);
        replacement.reset();
    }

    auto& materialUpload = m_materialUpload[slot];
    materialUpload.Reset(0); // BeginTrackedRecording has checked this slot's fence.
    const auto bytes = m_materialPublication.desired.size() * sizeof(GPUMaterial);
    const auto address = materialUpload.Allocate(m_materialPublication.desired.data(), bytes, 4);

    if(address == 0)
    {
        return false;
    }

    auto* upload = materialUpload.GetResource();
    auto* destination = m_materialBuffers[slot].GetResource();
    // Default-heap BUFFER resources decay to COMMON at each ExecuteCommandLists boundary.
    // A discarded recording never executes its transitions. COMMON implicitly promotes to
    // COPY_DEST for the copy, then the explicit barrier orders all raster/compute/DXR reads.
    commandList->CopyBufferRegion(destination, 0, upload, address - upload->GetGPUVirtualAddress(), bytes);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = destination;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    commandList->ResourceBarrier(1, &barrier);
    return true;
}

bool Renderer::CopyMaterialTableSnapshot(std::uint64_t identity, std::vector<GPUMaterial>& records,
    std::string* errorMessage) const
{
    if(errorMessage)
    {
        errorMessage->clear();
    }

    if(identity == 0 || identity != m_sceneResourceLifetime || !m_sceneResourceScene ||
       m_sceneInitializationAttempt.candidate || m_activeRecordingGeneration != 0 ||
       m_displacementExitScopeGeneration != 0 || m_resizeFailed)
    {
        if(errorMessage)
        {
            *errorMessage = "Material snapshot requires the current initialized scene and no active recording.";
        }

        return false;
    }

    auto copy = m_materialPublication.desired;
    records.swap(copy);
    return true;
}

bool Renderer::QueuePreparedTextureUpload(const PreparedProjectTexture& prepared, std::uint64_t& ticket, std::string& error)
{
    try
    {
        return QueuePreparedTextureUpload(std::make_shared<const PreparedProjectTexture>(prepared), ticket, error);
    }
    catch(const std::exception& exception)
    {
        ticket = 0;
        error = std::string("Rejected: cannot retain prepared texture request: ") + exception.what();
        return false;
    }
}

bool Renderer::QueuePreparedTextureUpload(std::shared_ptr<const PreparedProjectTexture> shared, std::uint64_t& ticket,
    std::string& error)
{
    error.clear();
    ticket = 0;

    if(!shared)
    {
        error = "Rejected: prepared texture data or Renderer lifecycle is invalid.";
        return false;
    }

    const PreparedProjectTexture& prepared = *shared;

    if(!m_graphicsDevice.GetDevice() || m_sceneResourceLifetime == 0 || m_sceneInitializationAttempt.candidate ||
       m_activeRecordingGeneration != 0 || m_displacementExitScopeGeneration != 0 ||
       m_resizeFailed || !ValidatePreparedProjectTexture(prepared))
    {
        error = "Rejected: prepared texture data or Renderer lifecycle is invalid.";
        return false;
    }

    if(prepared.pixels.size() > kTextureUploadByteCapacity)
    {
        error = "Rejected: prepared texture exceeds the 64 MiB CPU byte limit.";
        return false;
    }

    PollPreparedTextureUploads();
    size_t bytes = 0;

    for(const auto& entry : m_preparedTextureUploads)
    {
        bytes += entry.upload->CPUBytes();
    }

    if(m_preparedTextureUploads.size() >= kTextureUploadCapacity ||
       prepared.pixels.size() > kTextureUploadByteCapacity - bytes)
    {
        error = "Deferred: prepared texture request/CPU byte capacity unavailable.";
        return false;
    }

    try
    {
        const auto identity = AllocateRendererIdentity();

        if(identity == 0)
        {
            error = "Rejected: upload identities exhausted.";
            return false;
        }

        auto upload = std::make_unique<PreparedTextureUpload>(std::move(shared));
        m_preparedTextureUploads.push_back({identity, std::move(upload), {}});
        ticket = identity;
        return true;
    }
    catch(const std::exception& exception)
    {
        error = std::string("Rejected: cannot retain prepared texture request: ") + exception.what();
        return false;
    }
}

std::optional<PreparedTextureUpload::State> Renderer::GetPreparedTextureUploadState(std::uint64_t ticket, std::string* error) const
{
    if(error)
    {
        error->clear();
    }

    for(const auto& entry : m_preparedTextureUploads)
    {
        if(entry.ticket == ticket)
        {
            if(error)
            {
                *error = entry.error;
            }

            return entry.upload->GetState();
        }
    }

    return std::nullopt;
}

bool Renderer::TakeCompletedPreparedTextureUpload(std::uint64_t ticket, Texture& destination)
{
    if(m_activeRecordingGeneration != 0 || m_sceneInitializationAttempt.candidate)
    {
        return false;
    }

    PollPreparedTextureUploads();

    for(auto& entry : m_preparedTextureUploads)
    {
        if(entry.ticket == ticket)
        {
            return entry.upload->Take(destination);
        }
    }

    return false;
}

void Renderer::CancelPreparedTextureUpload(std::uint64_t ticket)
{
    for(auto& entry : m_preparedTextureUploads)
    {
        if(entry.ticket == ticket)
        {
            entry.upload->Cancel();
        }
    }
}

void Renderer::PollPreparedTextureUploads()
{
    ValidateMaterialAdmissionLifecycle();
    const auto completed = m_commandContext.GetCompletedFenceValue();

    for(auto& entry : m_preparedTextureUploads)
    {
        entry.upload->Poll(completed);
    }

    std::erase_if(m_preparedTextureUploads, [](const TextureUploadEntry& entry) { return entry.upload->CanRetire(); });
}

void Renderer::RecordPreparedTextureUploads(ID3D12GraphicsCommandList* commands)
{
    size_t staging = 0;

    for(const auto& entry : m_preparedTextureUploads)
    {
        staging += entry.upload->StagingBytes();
    }

    for(auto& entry : m_preparedTextureUploads)
    {
        if(entry.upload->GetState() != PreparedTextureUpload::State::Queued)
        {
            continue;
        }

        const auto result = entry.upload->Record(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, commands,
            m_activeRecordingGeneration, m_activeRecordingSlot, kTextureUploadByteCapacity - staging, entry.error);

        if(result == PreparedTextureUpload::RecordResult::Recorded)
        {
            break; // At most one new GPU upload recording per frame.
        }
    }
}

bool Renderer::SubmitMaterialTableRevision(std::uint64_t identity, const std::vector<GPUMaterial>& records,
    std::vector<Texture::Dependency> dependencies, std::string* errorMessage)
{
    const auto fail = [&](const char* message)
    {
        if(errorMessage)
        {
            *errorMessage = message;
        }

        return false;
    };

    if(errorMessage)
    {
        errorMessage->clear();
    }

    if(identity == 0 || identity != m_sceneResourceLifetime || !m_sceneResourceScene ||
       m_sceneInitializationAttempt.candidate || m_activeRecordingGeneration != 0 ||
       m_displacementExitScopeGeneration != 0 || m_resizeFailed)
    {
        return fail("Material revision requires the current scene and no active recording.");
    }

    for(const auto& dependency : dependencies)
    {
        if(!dependency || !dependency->UsesDescriptorHeap(m_resourceDescriptorHeap))
        {
            return fail("Material revision contains an invalid dependency lease or descriptor heap.");
        }
    }

    for(const auto& record : records)
    {
        const unsigned int descriptors[] = {record.textureIndex, record.normalTextureIndex, record.roughnessTextureIndex,
            record.metallicTextureIndex, record.armTextureIndex, record.aoTextureIndex, record.heightTextureIndex,
            record.opacityTextureIndex, record.emissionTextureIndex, record.subsurfaceTextureIndex,
            record.layersTextureIndex, record.specularTextureIndex, record.anisotropyTextureIndex};

        for(auto descriptor : descriptors)
        {
            if(descriptor != UINT_MAX && std::none_of(dependencies.begin(), dependencies.end(),
                [descriptor](const Texture::Dependency& lease) { return lease->GetDescriptorIndex() == descriptor; }))
            {
                return fail("Material revision references a texture without retained ownership.");
            }
        }
    }

    auto candidate = m_materialPublication;

    if(!candidate.SetSnapshot(records, true))
    {
        return fail("Invalid material revision count or parameters.");
    }

    if(!m_materialDependencies.SetDesired(std::move(dependencies)))
    {
        return fail("Deferred: material dependency retention capacity unavailable.");
    }

    static_assert(std::is_nothrow_move_assignable_v<decltype(m_materialPublication)>);
    m_materialPublication = std::move(candidate);
    return true;
}

bool Renderer::ValidateSceneMaterialSlots(const Scene& scene, const std::vector<Material*>& materials) const
{
    // Every slot must belong to the published table, which retains textures
    // for all catalog materials, including overrides unused by the fallback.
    const RenderSlotView slots(scene);

    for(std::size_t index = 0; index < slots.Count(); ++index)
    {
        const Mesh* mesh = slots.GetMesh(index);

        if(!mesh)
        {
            continue;
        }

        const auto& metadata = mesh->GetMetadata();
        const auto count = mesh->IsIndexed() ? mesh->GetIndexCount() : mesh->GetVertexCount();
        std::string error;

        if(!ValidateMeshMetadata(metadata, count, error))
        {
            Log::Error("Invalid scene mesh metadata: " + error);
            return false;
        }

        for(const auto& [slotID, material] : slots.GetSlotMaterials(index))
        {
            const auto slot = std::find_if(metadata.materialSlots.begin(), metadata.materialSlots.end(),
                [&](const MeshMaterialSlot& entry) { return entry.id == slotID; });

            if(slot == metadata.materialSlots.end() || !material)
            {
                Log::Error("Object contains an unknown or unresolved material slot.");
                return false;
            }
        }

        for(const auto& slot : metadata.materialSlots)
        {
            const auto* material = slots.GetSlotMaterial(index, slot.id);

            if(!material || !material->pipeline || !material->texture ||
                std::find(materials.begin(), materials.end(), material) == materials.end() ||
                material->gpuIndex >= m_materialPublication.desired.size())
            {
                Log::Error("Material slot is absent from the retained scene material table: " + slot.id);
                return false;
            }
        }
    }

    return true;
}

bool Renderer::ResolvePreviewAfterGPUDrain()
{
    m_textureThumbnails.ResolveAfterGPUDrain();
    m_textureThumbnails.Discarded(m_commandRecordingGeneration);

    // Call only after DiscardCommandsAfterGPUDrain succeeds. Unknown execution
    // means actual attachment states are unknowable: recreate instead of rollback.
    if(m_materialPreviewRenderer.IsQuarantined())
    {
        m_materialPreviewRenderer.Shutdown();

        if(!m_materialPreviewRenderer.Initialize(m_graphicsDevice.GetDevice(), m_shaderLibrary,
            m_resourceUploader, m_rtvDescriptorHeap, m_dsvDescriptorHeap, m_resourceDescriptorHeap))
        {
            Log::Error("Preview recovery failed after checked GPU drain; Renderer must stop.");
            return false;
        }
    }
    else if(!m_materialPreviewRenderer.DiscardRecording(m_commandRecordingGeneration))
    {
        return false;
    }

    m_commandRecordingGeneration = 0;
    m_commandSubmissionAttempted = false;
    return true;
}

void Renderer::AdoptSelectionMaskCandidate() noexcept
{
    // Future coordinator only: freshly checked layout/source/lifetime, no
    // intervening mutation or recording. Never replace an active pipeline.
    assert(!m_commandRecordingGeneration && !m_activeRecordingGeneration);
    assert(m_selectionMaskCandidateLifetime == m_sceneResourceLifetime);
    assert(m_selectionMaskCandidate && !m_selectionMaskPass.IsInitialized());
    m_selectionMaskPass.AdoptPrepared(*m_selectionMaskCandidate);
}

bool Renderer::HasPublishedMaterial(const Material& material) const noexcept
{
    return m_sceneResourceLifetime && material.gpuIndex < m_publishedMaterialIdentities.size() &&
        material.gpuIndex < m_materialPublication.desired.size() &&
        m_publishedMaterialIdentities[material.gpuIndex] == &material;
}

bool Renderer::CanEditPendingMaterialBindings(const Scene& scene) const noexcept
{
    return m_sceneResourceIdentity == scene.GetIdentity() && m_sceneResourceLifetime && !m_commandRecordingGeneration &&
        !m_activeRecordingGeneration && !m_commandSubmissionAttempted && !m_sceneInitializationAttempt.candidate &&
        !m_sceneInitializationAttempt.failed && !m_resizeFailed && !m_geometryUpdateFailed &&
        !m_displacementExitScopeGeneration && !HasUnresolvedDisplacementUpdate();
}


Renderer::SelectionPublicationIdentity Renderer::GetSelectionPublicationIdentity(const Scene& scene) const noexcept
{
    if(m_sceneResourceIdentity != scene.GetIdentity() || m_sceneResourceLifetime == 0) return {};
    return {m_sceneResourceLifetime, m_rayTracingScene.m_materialBindingEpoch};
}

// M0c.4 Stage 4.3: the preparation screen of an unlit startup frame, in place of tone mapping (the Editor's final image or the
// packaged back buffer, already a render target). Clears only, so it needs no pipeline and cannot fail; the scene is not shown
// until the requested configuration presents it completely. The Editor's final image is cleared to its optimized clear value
// (opaque black; any other value draws a D3D12 performance warning) and the Editor viewport draws status and progress over it;
// the packaged back buffer has no optimized clear value and gets a dark background and the progress bar here.
void Renderer::RecordPreparationScreen(ID3D12GraphicsCommandList* commandList, D3D12_CPU_DESCRIPTOR_HANDLE output,
    unsigned int width, unsigned int height, bool drawProgress) const
{
    if(!drawProgress)
    {
        const float optimizedClear[] = {0.0f, 0.0f, 0.0f, 1.0f};
        commandList->ClearRenderTargetView(output, optimizedClear, 0, nullptr);
        return;
    }

    const float background[] = {0.035f, 0.038f, 0.045f, 1.0f};
    commandList->ClearRenderTargetView(output, background, 0, nullptr);

    if(width < 64 || height < 64)
    {
        return;
    }

    const LONG barWidth = static_cast<LONG>(width) * 2 / 5;
    const LONG barHeight = (std::max)(4L, static_cast<LONG>(height) / 120);
    const LONG left = (static_cast<LONG>(width) - barWidth) / 2;
    const LONG top = static_cast<LONG>(height) * 3 / 5;
    const D3D12_RECT track{left, top, left + barWidth, top + barHeight};
    const float trackColor[] = {0.12f, 0.13f, 0.15f, 1.0f};
    commandList->ClearRenderTargetView(output, trackColor, 1, &track);

    const float progress = std::clamp(m_configurationPreparation.GetStatus().progress, 0.0f, 1.0f);
    const LONG filled = static_cast<LONG>(static_cast<float>(barWidth) * progress);

    if(filled > 0)
    {
        const D3D12_RECT fill{left, top, left + filled, top + barHeight};
        const float fillColor[] = {0.45f, 0.58f, 0.78f, 1.0f};
        commandList->ClearRenderTargetView(output, fillColor, 1, &fill);
    }
}

#ifndef NDEBUG
// M0c.4 diagnostics (GBV #940 investigation): the records this frame's PSR replacement draw reaches through the TLAS, checked on
// the CPU against what was staged and published for this recording; no GPU wait or readback. The material buffer of this
// frame slot must hold exactly the published records (a larger buffer would expose zero-filled entries, whose texture index
// 0 is the 3D Worley texture). Findings are logged, never repaired.
void Renderer::ValidatePsrFrameRecords()
{
    ++m_psrRecordCheckFrames;
    std::string report;
    std::size_t findings = m_rayTracingScene.ValidateStagedRecords(m_materialPublication.desired, 8, report);
    const StructuredBuffer& materials = CurrentMaterialBuffer();
    const std::uint64_t capacity = materials.GetResource() ? materials.GetResource()->GetDesc().Width / sizeof(GPUMaterial) : 0;

    if(capacity != m_materialPublication.desired.size())
    {
        report += "\n    material buffer of slot " + std::to_string(m_activeRecordingSlot) + " holds " + std::to_string(capacity) +
            " records, " + std::to_string(m_materialPublication.desired.size()) + " published";
        ++findings;
    }

    if(findings == 0)
    {
        return;
    }

    m_psrRecordFindings += findings;

    // Logged for the first frames with findings only, so a persistent problem cannot flood the log.
    if(m_psrRecordFindings <= 64)
    {
        Log::Error("PSR record check, frame " + std::to_string(m_psrRecordCheckFrames) + ": " + std::to_string(findings) +
            " findings" + report);
    }
}
#endif

// M0c.4 diagnostics (GBV streaming hang): with ENGINE_DIAG_DRED_MARKERS set in a Debug build, the frame recording names its
// stages with markers, so a DRED report (a hang, or a controlled RemoveDevice capture) attributes breadcrumb operation indices
// to passes. Off by default: each marker is a DRED operation of its own and would shift the indices other runs report.
D3D12_GPU_VIRTUAL_ADDRESS Renderer::UploadSceneLightsForTesting(const GPULight* lights, std::uint32_t count)
{
    SceneLightTable table;
    table.lightCount = count;
    table.lights.assign(lights, lights + count);
    SceneLightConstants constants{};

    if(m_sceneLightBuffer.Record(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, m_commandContext.GetCommandList(),
        m_uploadBuffer, table, m_commandContext.GetLastSubmissionFenceValue(), m_commandContext.GetCompletedFenceValue(),
        constants) != SceneLightBuffer::RecordResult::Published)
    {
        return 0;
    }

    return m_uploadBuffer.Allocate(&constants, sizeof(constants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
}

void Renderer::MarkDredStage([[maybe_unused]] ID3D12GraphicsCommandList* commandList,
    [[maybe_unused]] const wchar_t* stage) const
{
#ifndef NDEBUG
    static const bool markersEnabled = std::getenv("ENGINE_DIAG_DRED_MARKERS") != nullptr;

    if(markersEnabled && commandList && stage)
    {
        // Confirms in the log that the markers are being recorded (once per process).
        static bool announced = false;

        if(!announced)
        {
            announced = true;
            Log::Info("DRED stage markers enabled (ENGINE_DIAG_DRED_MARKERS): first marker recorded in the frame command list.");
        }

        // Metadata 0: a null-terminated wide string (the unversioned PIX marker format), which DRED keeps as the context.
        const UINT bytes = static_cast<UINT>((std::wcslen(stage) + 1) * sizeof(wchar_t));
        commandList->SetMarker(0, stage, bytes);
    }
#endif
}

#ifndef NDEBUG
// M0c.4 (GBV #940): a material table is a 2D texture with a real descriptor (not the UINT_MAX sentinel and not 0, which
// holds the 3D Worley texture). Logged with what was found, so a failing assertion names the cause.
bool Renderer::IsValidMaterialTableDescriptor(Texture& table) const
{
    const unsigned int index = table.GetDescriptorIndex();
    ID3D12Resource* const resource = table.GetResource();
    const bool valid = index != 0u && index != UINT_MAX && resource &&
        resource->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D;

    if(!valid)
    {
        Log::Error("Material table descriptor invalid: index " + std::to_string(index) + ", resource " +
            (resource ? "dimension " + std::to_string(static_cast<int>(resource->GetDesc().Dimension)) : std::string("missing")));
    }

    return valid;
}
#endif
