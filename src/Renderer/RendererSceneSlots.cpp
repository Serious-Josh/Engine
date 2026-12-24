#include "Renderer.h"

#include "Core/Log.h"
#include "Renderer/BuiltinEnvironment.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

// Asset editor stage 2 (build/asseteditors/stage2/DESIGN.md sections 2 and 7): the Level and AssetPreview scene slots. Everything
// per scene lives in a SceneSlotResources; m_scene is the slot per-scene code addresses, m_renderedSlot the one whose view the
// per-view state belongs to. The Level slot is created with the Renderer and keeps today's checked, drained lifetime. The
// AssetPreview slot is created by its first initialization and never drains the GPU: its acceleration structure build is
// polled by fence, and its release waits in m_retiredSceneSlots for the last submission that read it (decision D6).

namespace
{
constexpr std::size_t SlotIndex(SceneSlot slot) noexcept
{
    return static_cast<std::size_t>(slot);
}
}

Renderer::SceneSlotResources* Renderer::FindSceneSlot(SceneIdentity identity) noexcept
{
    if(identity == 0)
    {
        return nullptr;
    }

    for(auto& slot : m_sceneSlots)
    {
        if(slot && slot->sceneResourceIdentity == identity && slot->sceneResourceLifetime != 0)
        {
            return slot.get();
        }
    }

    return nullptr;
}

Renderer::SceneSlotResources* Renderer::FindSceneSlotByLifetime(std::uint64_t lifetime) noexcept
{
    if(lifetime == 0)
    {
        return nullptr;
    }

    for(auto& slot : m_sceneSlots)
    {
        if(slot && slot->sceneResourceLifetime == lifetime)
        {
            return slot.get();
        }
    }

    return nullptr;
}

bool Renderer::IsLiveSceneLifetime(std::uint64_t lifetime) const noexcept
{
    if(lifetime == 0)
    {
        return false;
    }

    return std::any_of(m_sceneSlots.begin(), m_sceneSlots.end(),
        [&](const auto& slot) { return slot && slot->sceneResourceLifetime == lifetime; });
}

bool Renderer::SelectSceneSlot(SceneSlot slot) noexcept
{
    SceneSlotResources* const resources = m_sceneSlots[SlotIndex(slot)].get();

    if(!resources || m_activeRecordingGeneration != 0)
    {
        return false;
    }

    m_scene = resources;
    return true;
}

std::optional<SceneSlot> Renderer::GetRenderedSceneSlot() const noexcept
{
    return m_renderedSlot ? std::optional<SceneSlot>(m_renderedSlot->slot) : std::nullopt;
}

Renderer::SceneSlotState Renderer::GetSceneSlotState(SceneSlot slot) const noexcept
{
    if(const SceneSlotResources* resources = m_sceneSlots[SlotIndex(slot)].get())
    {
        if(resources->sceneResourceLifetime == 0)
        {
            return SceneSlotState::Absent;
        }

        if(resources->building && m_commandContext.GetCompletedFenceValue() < resources->buildFence)
        {
            return SceneSlotState::Building;
        }

        return SceneSlotState::Ready;
    }

    const bool retiring = std::any_of(m_retiredSceneSlots.begin(), m_retiredSceneSlots.end(),
        [&](const RetiredSceneSlot& retired) { return retired.slot && retired.slot->slot == slot; });
    return retiring ? SceneSlotState::Retiring : SceneSlotState::Absent;
}

bool Renderer::PrepareSceneSlotObjects(SceneSlotResources& slot)
{
    // The objects Renderer::Initialize prepares for the Level slot (shared pools by pointer; no opacity micromap cache, so the
    // slot's release can never drop the level's micromaps: RayTracingSceneResources::Shutdown releases the cache's entries).
    ID3D12Device* const device = m_graphicsDevice.GetDevice();
    slot.rayTracingScene.SetBLASMemoryPool(&m_blasMemoryPool);
    slot.rayTracingScene.SetPlaceholderSources(&m_resourceUploader, &m_resourceDescriptorHeap);
    slot.rayTracingScene.SetShaderLibrary(&m_shaderLibrary);

    if(!slot.sceneLightBuffer.Initialize(device, m_resourceDescriptorHeap))
    {
        Log::Error("Asset preview: the scene light buffer could not be created.");
        return false;
    }

    const auto tuning = [](const char* name)
    {
        const char* value = std::getenv(name);
        return value && *value ? std::strtof(value, nullptr) : 0.0f;
    };
    slot.meshLightBuffer.SetTuning(tuning("ENGINE_MESH_LIGHT_RANGE"), tuning("ENGINE_MESH_LIGHT_AREA"));
    // No voxel bake: an empty residency (open AIR domain).
    slot.voxelResidency.Initialize(device, m_resourceDescriptorHeap, {});
    return true;
}

bool Renderer::InitializeSceneResources(const Scene& scene, const std::vector<Material*>& materials)
{
    return InitializeSceneResources(SceneSlot::Level, scene, materials);
}

bool Renderer::InitializeSceneResources(SceneSlot slot, const Scene& scene, const std::vector<Material*>& materials)
{
    if(slot == SceneSlot::Level)
    {
        const ActiveSlotScope scope(*this, m_sceneSlots[SlotIndex(SceneSlot::Level)].get());
        return InitializeSceneResourcesInSlot(scene, materials);
    }

    if(m_activeRecordingGeneration != 0)
    {
        Log::Error("Asset preview: scene initialization during a recording.");
        return false;
    }

    auto& resources = m_sceneSlots[SlotIndex(slot)];

    if(resources)
    {
        Log::Error("Asset preview: the slot already holds a scene; release it first.");
        return false;
    }

    resources = std::make_unique<SceneSlotResources>(slot);

    if(!PrepareSceneSlotObjects(*resources))
    {
        const ActiveSlotScope scope(*this, resources.get());
        ShutdownSceneSlotObjects(false);
        m_retiredSceneSlots.push_back({std::move(resources), m_commandContext.GetLastSubmissionFenceValue()});
        return false;
    }

    bool initialized = false;
    {
        const ActiveSlotScope scope(*this, resources.get());
        initialized = InitializeSceneResourcesInSlot(scene, materials);
    }

    if(!initialized)
    {
        // A failed attempt is retired like a release: whatever it submitted completes before its objects go.
        Log::Error("Asset preview: scene initialization failed; the slot is released in the background.");
        resources->sceneInitializationAttempt = {};
        resources->sceneResourceLifetime = 0;
        resources->sceneResourceScene = nullptr;
        resources->sceneResourceIdentity = 0;
        m_retiredSceneSlots.push_back({std::move(resources), m_commandContext.GetLastSubmissionFenceValue()});
        return false;
    }

    return true;
}

bool Renderer::ReleaseSceneResources()
{
    const ActiveSlotScope scope(*this, m_sceneSlots[SlotIndex(SceneSlot::Level)].get());
    return ReleaseLevelSceneResources();
}

bool Renderer::ReleaseSceneResources(SceneSlot slot)
{
    if(slot == SceneSlot::Level)
    {
        return ReleaseSceneResources();
    }

    auto& resources = m_sceneSlots[SlotIndex(slot)];

    if(!resources)
    {
        return true;
    }

    if(m_activeRecordingGeneration != 0)
    {
        Log::Error("Asset preview: slot release during a recording.");
        return false;
    }

    if(m_scene == resources.get())
    {
        m_scene = m_sceneSlots[SlotIndex(SceneSlot::Level)].get();
    }

    if(m_renderedSlot == resources.get())
    {
        // The next frame (of any slot) starts the view over.
        m_renderedSlot = nullptr;
    }

    resources->sceneInitializationAttempt = {};
    resources->sceneResourceLifetime = 0;
    resources->sceneResourceScene = nullptr;
    resources->sceneResourceIdentity = 0;
    m_retiredSceneSlots.push_back({std::move(resources), m_commandContext.GetLastSubmissionFenceValue()});
    return true;
}

bool Renderer::UseStudioEnvironment(SceneSlot slot, bool use, float radianceScale)
{
    SceneSlotResources* const resources = m_sceneSlots[SlotIndex(slot)].get();

    if(!resources)
    {
        return false;
    }

    if(!use)
    {
        resources->studioEnvironment = false;
        return true;
    }

    if(!std::isfinite(radianceScale) || radianceScale <= 0.0f || m_activeRecordingGeneration != 0)
    {
        return false;
    }

    // Made once (a 16 x 8 source; its conversion is the one GPU wait of the asset preview, on the first Studio view of a
    // session), and again only if the radiance scale changes (the project's reference exposure).
    if(!m_studioEnvironment || m_studioEnvironmentScale != radianceScale)
    {
        auto environment = std::make_unique<EnvironmentMap>();
        const HDRImageData image = MakeNeutralEnvironmentImage();

        if(!environment->Initialize(m_graphicsDevice.GetDevice(), image, m_resourceUploader, m_resourceDescriptorHeap,
            radianceScale) || !PreprocessEnvironment(*environment))
        {
            environment->Shutdown();
            Log::Error("Asset preview: the Studio environment could not be created.");
            return false;
        }

        if(m_studioEnvironment)
        {
            // Replaced only between frames after the drain above: no recorded frame still reads the old map.
            m_studioEnvironment->Shutdown();
        }

        m_studioEnvironment = std::move(environment);
        m_studioEnvironmentScale = radianceScale;
    }

    resources->studioEnvironment = true;
    return true;
}

void Renderer::DropGeometryUploads(std::uint64_t lifetime) noexcept
{
    // Queued, unrecorded copies of one slot. Submitted copies retire by their fences (CollectGeometryUploadRetirements).
    std::erase_if(m_geometryUploads, [&](const auto& batch)
    {
        if(batch.lifetime != lifetime || batch.recordedUncommitted)
        {
            return false;
        }

        m_geometryUploadStates.erase(batch.ticket);
        return true;
    });
}

void Renderer::ShutdownSceneSlotObjects(bool afterGPUDrain)
{
    SceneSlotResources& slot = *m_scene;
    DropGeometryUploads(slot.sceneResourceLifetime);
    slot.rayTracingScene.Shutdown();
    ShutdownMaterialTables(afterGPUDrain);
    slot.windPass.Shutdown();
    slot.windAirSampler.Shutdown();
    slot.voxelResidency.Shutdown();
    slot.airField.Shutdown();
    slot.sceneLightBuffer.Shutdown();
    slot.meshLightBuffer.Shutdown();
    slot.frameMeshLights = {};
    slot.lightSamplingBuffer.Shutdown();

    if(slot.lightSamplingRebuild.valid())
    {
        slot.lightSamplingRebuild.wait();
        slot.lightSamplingRebuild = {};
    }

    slot.lightSamplingCache.reset();
    slot.frameLightSamplingData.reset();
    slot.retiredPsrTransformBuffers.clear();
}

void Renderer::CollectRetiredSceneSlots()
{
    if(m_activeRecordingGeneration != 0)
    {
        return;
    }

    const std::uint64_t completed = m_commandContext.GetCompletedFenceValue();
    const std::uint64_t copyCompleted = m_commandContext.GetCopyCompletedFenceValue();

    // A built preview slot leaves Building once its acceleration structures completed.
    for(auto& slot : m_sceneSlots)
    {
        if(slot && slot->building && completed >= slot->buildFence)
        {
            slot->building = false;
        }
    }

    for(auto retired = m_retiredSceneSlots.begin(); retired != m_retiredSceneSlots.end();)
    {
        SceneSlotResources& slot = *retired->slot;
        const std::uint64_t fence = (std::max)({retired->fence, slot.lastUsedFence, slot.buildFence});

        // Texture uploads on the copy queue: every copy submitted so far has completed too (the slot's prepared uploads).
        if(completed < fence || (!slot.preparedTextureUploads.empty() && copyCompleted < m_commandContext.GetCopySubmittedFenceValue()))
        {
            ++retired;
            continue;
        }

        {
            const ActiveSlotScope scope(*this, &slot);
            ShutdownSceneSlotObjects(false);
        }

        retired = m_retiredSceneSlots.erase(retired);
    }
}

void Renderer::ShutdownNonLevelSceneSlots()
{
    // Renderer::Shutdown, after its drain and discard: every slot but the Level one.
    m_scene = m_sceneSlots[SlotIndex(SceneSlot::Level)].get();

    for(std::size_t index = 0; index < m_sceneSlots.size(); ++index)
    {
        if(index != SlotIndex(SceneSlot::Level) && m_sceneSlots[index])
        {
            m_retiredSceneSlots.push_back({std::move(m_sceneSlots[index]), 0});
        }
    }

    for(auto& retired : m_retiredSceneSlots)
    {
        const ActiveSlotScope scope(*this, retired.slot.get());
        ShutdownSceneSlotObjects(true);
    }

    m_retiredSceneSlots.clear();
    m_renderedSlot = m_scene;
}

void Renderer::ActivateRenderedSceneSlot(SceneSlotResources& next)
{
    // The switch policy (DESIGN.md section 2.3, decisions D3/D4): the view state of the outgoing slot is dropped and every
    // world-space cache starts over; per-scene state (AIR field, light caches, materials) stays with each slot.
    ++m_sceneSlotActivations;

    // Exposure memory: the state buffer still holds the outgoing slot's exposure until the next exposure pass, so a switch
    // that has not been applied yet keeps its source. A slot rendering again after its own release (a new level) is no switch.
    const std::size_t incoming = SlotIndex(next.slot);

    if(m_exposureOwner && *m_exposureOwner != incoming)
    {
        const std::size_t from = m_exposureSlotSwitch ? m_exposureSlotSwitch->first : *m_exposureOwner;
        m_exposureSlotSwitch.reset();

        if(from != incoming)
        {
            m_exposureSlotSwitch = std::make_pair(from, incoming);
        }
    }

    m_exposureOwner = incoming;

    m_renderedSlot = &next;
    ResetSceneHistory();
    InvalidateSceneLighting(SceneLightingInvalidation::SceneLifetime);
    m_sharcNvidia.RequestClear();
    m_legacyLighting.probeVolume.RestartProbes();
    m_editorMistPass.InvalidateFroxelHistory();
    m_hazeVisibilityPass.InvalidateHistory();
    m_frameGenerationResetPending = true;
    m_sharcSkyInputs.reset();
    m_skyIrradianceMean.reset();
    m_cutLighting.reset();
    m_previousGILightingRevision = UINT64_MAX;
}

bool Renderer::SwitchExposureMemory(ID3D12GraphicsCommandList* commandList)
{
    const auto [from, to] = *m_exposureSlotSwitch;
    m_exposureSlotSwitch.reset();
    ID3D12Device* device = m_graphicsDevice.GetDevice();

    if(!m_autoExposurePass.Ensure(device, m_shaderLibrary, m_resourceDescriptorHeap))
    {
        return false;
    }

    Buffer& live = m_autoExposurePass.GetStateBuffer();
    const D3D12_RESOURCE_STATES liveState = live.GetResourceState();

    for(SlotExposureMemory& memory : m_slotExposure)
    {
        if(!memory.state.GetResource() && !memory.state.InitializeGPUWritable(device, AutoExposurePass::StateBytes))
        {
            Log::Warning("Exposure memory: a state buffer could not be created; the view snaps.");
            return false;
        }
    }

    // Save the outgoing slot's exposure (when it ever ran).
    if(m_exposureInitialized)
    {
        SlotExposureMemory& saved = m_slotExposure[from];
        live.Transition(commandList, D3D12_RESOURCE_STATE_COPY_SOURCE);
        saved.state.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
        commandList->CopyBufferRegion(saved.state.GetResource(), 0, live.GetResource(), 0, AutoExposurePass::StateBytes);
        saved.valid = true;
        saved.identity = m_exposureViewIdentity;
        saved.referenceEV100 = m_exposureReferenceEV100;
    }

    // Put back the incoming slot's.
    const SlotExposureMemory& restored = m_slotExposure[to];
    const bool restore = restored.valid;

    if(restore)
    {
        m_slotExposure[to].state.Transition(commandList, D3D12_RESOURCE_STATE_COPY_SOURCE);
        live.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
        commandList->CopyBufferRegion(live.GetResource(), 0, restored.state.GetResource(), 0, AutoExposurePass::StateBytes);
        m_exposureViewIdentity = restored.identity;
        m_exposureReferenceEV100 = restored.referenceEV100;
    }

    if(live.GetResourceState() != liveState)
    {
        live.Transition(commandList, liveState);
    }

    return restore;
}

bool Renderer::PrepareSceneSlotAir(SceneSlot slot)
{
    SceneSlotResources* const resources = m_sceneSlots[SlotIndex(slot)].get();
    const SceneSlotResources* const level = m_sceneSlots[SlotIndex(SceneSlot::Level)].get();

    if(!resources || !level || !level->airField.IsInitialized() || m_activeRecordingGeneration != 0)
    {
        return false;
    }

    if(resources->airField.IsInitialized())
    {
        return true;
    }

    // Pipeline creation from the shader library the level's field already uses (no compilation); the storage waits for the
    // first enabled frame, as for the level.
    const MemoryCategoryScope memoryScope(MemoryCategory::AirVolumetrics);

    if(!resources->airField.Initialize(m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap, m_shaderLibrary))
    {
        Log::Warning("Asset preview: the preview's air field could not be created; volumetrics stay off.");
        return false;
    }

    resources->airField.GetPressure().PreparePipelines();
    return true;
}
