#include "Scene/FileSceneAssetCatalog.h"
#include "Scene/Scene.h"
#include "Scene/SceneSwitchTiming.h"
#include "Renderer/Renderer.h"
#include "Renderer/MemoryBudget.h"
#include "Renderer/MipFeedback.h"
#include "assets/MaterialAssetSerializer.h"
#include "assets/CookedSurface.h"
#include "assets/TextureImportSettings.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <stdexcept>
#include <type_traits>

namespace
{
    using Clock = std::chrono::steady_clock;
    using TextureMember = Texture* Material::*;
    // The slots follow CookedSurface::References (masked materials add the opacity texture, forward transparency F0
    // the emission texture).
    constexpr std::array<TextureMember, CookedSurface::TextureSlotCount> kTextureMembers = {&Material::texture,
        &Material::normalTexture, &Material::roughnessTexture, &Material::metallicTexture, &Material::armTexture,
        &Material::aoTexture, &Material::heightTexture, &Material::opacityTexture, &Material::emissionTexture,
        &Material::subsurfaceTexture, &Material::layersTexture, &Material::specularTexture, &Material::anisotropyTexture};
    constexpr size_t kHeightTextureSlot = 6;
    constexpr size_t kOpacityTextureSlot = 7;

    std::array<std::optional<std::string>, CookedSurface::TextureSlotCount> TextureReferences(const MaterialAssetData& data)
    {
        return CookedSurface::References(data);
    }

    ProjectTextureInterpretation Interpretation(size_t slot)
    {
        return CookedSurface::Interpretation(slot);
    }
}

void FileSceneAssetCatalog::BeginTextureStreaming()
{
    m_streamingActivated = Clock::now();
    m_streamingReported = false;
}

size_t FileSceneAssetCatalog::StreamingTextureCapacity() const
{
    if(!MemoryBudget::IsBudgetAvailable())
    {
        return kStreamingTextureCapacity;
    }

    const MemoryBudget::Snapshot snapshot = MemoryBudget::GetSnapshot();
    const std::uint64_t budget =
        snapshot.categories[static_cast<std::size_t>(MemoryBudget::Category::Textures)].budgetBytes;
    const size_t byBudget = static_cast<size_t>(budget / kStreamingTextureBytesEstimate);
    size_t capacity = std::clamp(byBudget, kStreamingTextureCapacity, kStreamingTextureCapacityMaximum);

    if(snapshot.pressure != MemoryBudget::Pressure::None)
    {
        capacity = (std::max)(kStreamingTextureCapacity, (std::min)(capacity, m_streamingTextures.size()));
    }

    return capacity;
}

void FileSceneAssetCatalog::QueueMaterialTextures(const MaterialCacheKey& key, const MaterialAssetData& data)
{
    const size_t capacity = StreamingTextureCapacity();

    const auto references = TextureReferences(data);

    // Layered prep (F5): whether the definition names a height texture, before it is resident.
    if(const auto material = m_projectMaterials.find(key); material != m_projectMaterials.end())
    {
        material->second.heightTextureAssigned = references[kHeightTextureSlot].has_value();
    }

    for(size_t slot = 0; slot < references.size(); ++slot)
    {
        if(!references[slot])
        {
            continue;
        }

        const auto id = AssetID::ParseReference(*references[slot]);
        const TextureCacheKey textureKey{key.first, id->ToString(), Interpretation(slot)};
        auto found = m_streamingTextures.find(textureKey);

        if(SceneSwitchTiming::active)
        {
            ++SceneSwitchTiming::active->textureReferences;
        }

        if(found == m_streamingTextures.end())
        {
            if(m_streamingTextures.size() >= capacity)
            {
                ++m_streamingStatistics.failed;

                if(m_streamingStatistics.diagnostics++ < 8)
                {
                    Log::Warning("Scene texture request capacity reached; retaining fallback.");
                }

                continue;
            }

            found = m_streamingTextures.try_emplace(textureKey).first;
            found->second.sequence = ++m_streamingSequence;
        }
        else
        {
            ++m_streamingStatistics.deduplicated;

            if(SceneSwitchTiming::active)
            {
                ++SceneSwitchTiming::active->textureDeduplicated;
            }

            // A newly resolved material can reuse this asset, but publication still
            // rechecks its own binding revision and the source content.
            if(found->second.phase == StreamingTexture::Phase::Resident)
            {
                found->second.phase = StreamingTexture::Phase::Requested;
            }
        }

        found->second.bindings.push_back({key, slot, m_materialBindingRevisions.at(key)});
        m_streamingReported = false;
    }
}

bool FileSceneAssetCatalog::IsOpenStreamingBinding(const StreamingBinding& binding, const TextureCacheKey& texture) const
{
    const auto material = m_projectMaterials.find(binding.material);
    const auto baseline = m_materialSources.find(binding.material);
    const auto revision = m_materialBindingRevisions.find(binding.material);
    const auto id = AssetID::Parse(binding.material.second);
    const auto* record = id && m_registry ? m_registry->Find(*id) : nullptr;
    const bool registered = m_archiveScene ? id.has_value() : record && record->type == AssetType::Material;

    if(material == m_projectMaterials.end() || baseline == m_materialSources.end() ||
        revision == m_materialBindingRevisions.end() || revision->second != binding.revision ||
        !registered || binding.material.first != std::get<0>(texture))
    {
        return false;
    }

    const auto references = TextureReferences(baseline->second);
    const auto requested = references[binding.slot] ? AssetID::ParseReference(*references[binding.slot]) : std::nullopt;
    const auto* fallback = binding.slot == 0 ? &m_whiteTexture : nullptr;

    return requested && requested->ToString() == std::get<1>(texture) &&
        Interpretation(binding.slot) == std::get<2>(texture) && material->second.*kTextureMembers[binding.slot] == fallback;
}

bool FileSceneAssetCatalog::HasOpenPublishedBinding(const TextureCacheKey& key, const StreamingTexture& texture) const
{
    return m_textureRenderer && std::any_of(texture.bindings.begin(), texture.bindings.end(), [&](const StreamingBinding& binding)
    {
        // The table lookup first: most bindings that stay open belong to materials outside the table, and this runs every frame.
        const auto material = m_projectMaterials.find(binding.material);
        return material != m_projectMaterials.end() && m_textureRenderer->HasPublishedMaterial(material->second) &&
            IsOpenStreamingBinding(binding, key);
    });
}

FileSceneAssetCatalog::LiveTexture* FileSceneAssetCatalog::FindShareableTexture(const TextureCacheKey& key,
    const StreamingTexture& texture) const
{
    const auto live = std::find_if(m_liveTextures.rbegin(), m_liveTextures.rend(), [&](const auto& candidate)
    {
        return candidate->assetID == std::get<1>(key) && candidate->interpretation == std::get<2>(key);
    });

    if(live == m_liveTextures.rend())
    {
        return nullptr;
    }

    // Height and opacity bakes read the whole chain; a live texture that mip streaming has reduced does not hold it.
    const auto streamed = m_mipStreaming.find(live->get());
    const bool reduced = streamed != m_mipStreaming.end() &&
        (streamed->second.residentTop != 0 || streamed->second.job != MipStreamingTexture::Job::None);

    if(reduced && std::any_of(texture.bindings.begin(), texture.bindings.end(), [](const StreamingBinding& binding)
        {
            return binding.slot == kHeightTextureSlot || binding.slot == kOpacityTextureSlot;
        }))
    {
        return nullptr;
    }

    const auto id = AssetID::Parse(std::get<1>(key));

    if(m_archiveScene)
    {
        return id && (*live)->source.digest == CookedSurface::Identity(*m_archiveScene->provider, *id) ? live->get() : nullptr;
    }

    const auto* record = id ? m_registry->Find(*id) : nullptr;

    if(!record || record->type != AssetType::Texture)
    {
        return nullptr;
    }

    const auto resolved = ProjectAssetResolver::Resolve(ProjectPaths(std::get<0>(key)), *m_registry, *id);
    const TextureSource& source = (*live)->source;
    std::error_code error;

    if(resolved.status != AssetAvailability::Available || resolved.resolvedPath != source.path ||
        std::filesystem::file_size(source.path, error) != source.size || error ||
        std::filesystem::last_write_time(source.path, error) != source.modified || error ||
        TextureImport::KeyFor(source.path, std::get<2>(key)) != source.importKey)
    {
        return nullptr;
    }

    return live->get();
}

bool FileSceneAssetCatalog::IsCurrentStreamingBinding(const StreamingBinding& binding,
    const TextureCacheKey& texture, const Scene& scene) const
{
    if(!IsOpenStreamingBinding(binding, texture))
    {
        return false;
    }

    // Catalog versions are retained for transactions/history. Only current scene
    // assignments authorize residency publication; no runtime index is retained.
    if(!m_streamingUsedMaterials)
    {
        auto& used = m_streamingUsedMaterials.emplace();

        for(const auto& object : scene.GetSlots())
        {
            used.insert(object.GetMaterial());

            for(const auto& [slot, assigned] : object.GetSlotMaterials())
            {
                used.insert(assigned);
            }
        }
    }

    return m_streamingUsedMaterials->contains(&m_projectMaterials.at(binding.material));
}

void FileSceneAssetCatalog::ResetStreamingTexture(StreamingTexture& texture)
{
    if(m_texturePreparation && texture.cpuTicket)
    {
        m_texturePreparation->Cancel(texture.cpuTicket);
    }

    if(m_textureRenderer && texture.gpuTicket)
    {
        // Renderer retains submitted/uncertain uploads until checked retirement.
        m_textureRenderer->CancelPreparedTextureUpload(texture.gpuTicket);
    }

    texture.completion.reset();
    texture.uploaded.reset(); // Only upload-complete, unpublished textures live here.
    texture.cpuTicket = 0;
    texture.gpuTicket = 0;

    texture.phase = StreamingTexture::Phase::Requested;
    texture.retryAfter = {};
}

void FileSceneAssetCatalog::CancelTextureStreaming()
{
    CancelMipStreaming(); // Phase E: while the preparation service and renderer are still known.

    for(auto& [key, texture] : m_streamingTextures)
    {
        if(texture.phase != StreamingTexture::Phase::Resident && texture.phase != StreamingTexture::Phase::Failed)
        {
            ResetStreamingTexture(texture);
        }
    }

    // Decal phase P3: decal textures in flight start over with the new services.
    for(auto& [key, decal] : m_decalTextureLoads)
    {
        if(!decal.live && decal.load.phase != StreamingTexture::Phase::Failed)
        {
            ResetStreamingTexture(decal.load);
        }
    }

    m_texturePreparation = nullptr;
    m_textureRenderer = nullptr;
    m_streamingRuntime = 0;
    m_streamingTable = 0;
    m_streamingGeneration = 0;
}

void FileSceneAssetCatalog::FailStreamingTexture(StreamingTexture& texture, const std::string& error)
{
    ResetStreamingTexture(texture);
    texture.phase = StreamingTexture::Phase::Failed;
    ++m_streamingStatistics.failed;

    if(m_streamingStatistics.diagnostics++ < 8)
    {
        Log::Warning("Scene texture retained fallback: " + error);
    }
}

FileSceneAssetCatalog::TextureSource FileSceneAssetCatalog::ValidateStreamingSource(
    const TextureCacheKey& key, const StreamingTexture& texture) const
{
    if(!texture.completion || !m_texturePreparation->IsCurrent(*texture.completion) ||
        texture.completion->identity.project != std::get<0>(key) ||
        texture.completion->identity.assetID != std::get<1>(key) ||
        texture.completion->identity.interpretation != std::get<2>(key))
    {
        throw std::runtime_error("Texture completion scene generation or request identity changed.");
    }

    std::string error;

    if(m_archiveScene)
    {
        if(!m_texturePreparation->ValidateArchive(*texture.completion, error))
        {
            throw std::runtime_error("Texture archive evidence became stale: " + error);
        }

        return {{}, texture.completion->sourceBytes, texture.completion->sourceModified, texture.completion->identity.digest,
            texture.completion->identity.options.importKey};
    }

    const auto id = AssetID::Parse(std::get<1>(key));
    const auto* record = id ? m_registry->Find(*id) : nullptr;
    const auto resolved = id ? ProjectAssetResolver::Resolve(ProjectPaths(std::get<0>(key)), *m_registry, *id) : AssetResolution{};

    if(!record || record->type != AssetType::Texture || resolved.status != AssetAvailability::Available ||
        resolved.resolvedPath != texture.completion->identity.path)
    {
        throw std::runtime_error("Texture registration or contained source path changed.");
    }

    if(!m_texturePreparation->ValidateSource(*texture.completion, ProjectPaths(std::get<0>(key)), *m_registry, error))
    {
        throw std::runtime_error("Texture source evidence became stale: " + error);
    }
    return {texture.completion->identity.path, texture.completion->sourceBytes,
        texture.completion->sourceModified, texture.completion->identity.digest,
        texture.completion->identity.options.importKey};
}

void FileSceneAssetCatalog::AdvanceTextureStreaming(ProjectTexturePreparationService& preparation, Renderer& renderer,
    std::uint64_t runtimeIdentity, const Scene& scene,
    const std::function<bool(const AssetID&, const MaterialAssetData&)>& mayPublish, TextureStreamingPass pass,
    double expensiveBudget, bool forceExpensive)
{
    m_streamingExpensiveAdvanced = false;
    m_streamingUsedMaterials.reset();
    m_streamingRequestsFull = false;

    if(!m_textureStreamingEnabled || !m_initialized || (!m_registry && !m_archiveStreaming) || !runtimeIdentity ||
        renderer.GetMaterialTableIdentity() == 0 || m_streamingTextures.empty())
    {
        return;
    }

    if(m_streamingActivated == Clock::time_point{})
    {
        BeginTextureStreaming();
    }

    if(m_streamingRuntime != runtimeIdentity || m_streamingTable != renderer.GetMaterialTableIdentity() ||
        m_streamingGeneration != preparation.Generation())
    {
        CancelTextureStreaming();
        m_streamingRuntime = runtimeIdentity;
        m_streamingTable = renderer.GetMaterialTableIdentity();
        m_streamingGeneration = preparation.Generation();
    }

    m_texturePreparation = &preparation;
    m_textureRenderer = &renderer;

    // S0.8A: every texture advances at most one phase per update. The cheap pass advances every texture's cheap phase
    // (request issue, completion poll, upload state), so the workers never wait on issue or collection. The expensive
    // pass (upload queueing and material publication) runs in priority order, so a material's textures complete
    // together, and stops at its budget; the Engine gives it the frame's remaining streaming time and forces a step when
    // it has been starved, so every texture is serviced in turn.
    using Phase = StreamingTexture::Phase;
    std::vector<std::pair<const TextureCacheKey*, StreamingTexture*>> order;
    order.reserve(m_streamingTextures.size());

    for(auto& [key, texture] : m_streamingTextures)
    {
        order.emplace_back(&key, &texture);
    }

    std::sort(order.begin(), order.end(), [](const auto& left, const auto& right)
    {
        return left.second->sequence < right.second->sequence;
    });

    const auto started = Clock::now();
    bool expensiveAdvanced = false;

    for(auto& [key, texture] : order)
    {
        // A material joined the table after this texture was published (a level's materials arrive before its objects).
        if(texture->phase == Phase::Resident && texture->incomplete && pass != TextureStreamingPass::Expensive &&
            HasOpenPublishedBinding(*key, *texture))
        {
            texture->phase = Phase::Requested;
            texture->incomplete = false;
            m_streamingReported = false;
        }

        const auto phase = texture->phase;

        if(phase == Phase::Resident || phase == Phase::Failed || Clock::now() < texture->retryAfter)
        {
            continue;
        }

        if(phase == Phase::Requested && m_streamingRequestsFull)
        {
            continue;
        }

        const bool expensive = phase == Phase::CPUReady || phase == Phase::Ready || phase == Phase::Shared;

        if(pass != TextureStreamingPass::All && expensive != (pass == TextureStreamingPass::Expensive))
        {
            continue;
        }

        const double spent = std::chrono::duration<double, std::milli>(Clock::now() - started).count();

        if(expensive && spent >= expensiveBudget && !(forceExpensive && !expensiveAdvanced))
        {
            continue;
        }

        try
        {
            AdvanceStreamingTexture(*key, *texture, scene, mayPublish);
        }
        catch(const std::exception& error)
        {
            FailStreamingTexture(*texture, error.what());
        }

        expensiveAdvanced = expensiveAdvanced || (expensive && texture->phase != phase);
        m_streamingExpensiveAdvanced = expensiveAdvanced;
    }

    ReportTextureStreaming();

    // Phase E: mip streaming once per frame (the cheap pass runs every frame), after the streaming that publishes textures.
    if(pass != TextureStreamingPass::Expensive)
    {
        AdvanceMipStreaming();
    }
}

bool FileSceneAssetCatalog::RequestTexture(const AssetID& id, const TextureCacheKey& key, ProjectTexturePreparationService::Options options,
    std::uint64_t& ticket, std::string& error)
{
    if(m_archiveScene)
    {
        return m_texturePreparation->RequestArchive(m_archiveScene->provider, id, std::get<2>(key), m_streamingGeneration, ticket, error,
            options.range);
    }

    return m_texturePreparation->Request(ProjectPaths(std::get<0>(key)), *m_registry, id, std::get<2>(key), std::move(options),
        m_streamingGeneration, ticket, error);
}

std::optional<ProjectTexturePreparationService::Completion> FileSceneAssetCatalog::PollTexture(std::uint64_t ticket,
    const TextureCacheKey& key)
{
    return m_archiveScene ? m_texturePreparation->PollArchive(ticket) :
        m_texturePreparation->Poll(ticket, ProjectPaths(std::get<0>(key)), *m_registry);
}

void FileSceneAssetCatalog::AdvanceStreamingTexture(const TextureCacheKey& key, StreamingTexture& texture,
    const Scene& scene, const std::function<bool(const AssetID&, const MaterialAssetData&)>& mayPublish)
{
    using Phase = StreamingTexture::Phase;

    if(texture.phase == Phase::Resident || texture.phase == Phase::Failed)
    {
        return;
    }

    if(texture.phase == Phase::Requested && HasOpenPublishedBinding(key, texture) && FindShareableTexture(key, texture))
    {
        texture.phase = Phase::Shared;
        return;
    }

    if(texture.phase == Phase::Shared)
    {
        LiveTexture* shared = FindShareableTexture(key, texture);

        if(!shared)
        {
            texture.phase = Phase::Requested; // Pruned or changed meanwhile.
        }
        else if(!PublishStreamingTexture(key, texture, scene, mayPublish, shared))
        {
            ++m_streamingStatistics.deferred;
            texture.retryAfter = Clock::now() + std::chrono::milliseconds(16);
        }

        return;
    }

    const bool wanted = std::any_of(texture.bindings.begin(), texture.bindings.end(), [&](const auto& binding)
    {
        return IsCurrentStreamingBinding(binding, key, scene);
    });

    if(!wanted)
    {
        ResetStreamingTexture(texture);
        texture.phase = Phase::Superseded;
        return;
    }

    if(texture.phase == Phase::Superseded)
    {
        texture.phase = Phase::Requested;
        m_streamingReported = false;
    }

    if(Clock::now() < texture.retryAfter)
    {
        return;
    }

    const auto defer = [&]()
    {
        ++m_streamingStatistics.deferred;
        texture.retryAfter = Clock::now() + std::chrono::milliseconds(250);
    };

    std::string error;

    if(texture.phase == Phase::Requested)
    {
        const auto id = AssetID::Parse(std::get<1>(key));
        ProjectTexturePreparationService::Options options;
        options.range.fromResidencyFloor = MayLoadCoarse(key, texture);

        if(!RequestTexture(*id, key, std::move(options), texture.cpuTicket, error))
        {
            if(error.starts_with("Deferred:"))
            {
                // S0.8A: request capacity frees as completions are collected (every update): retry next update rather
                // than after the general deferral interval.
                ++m_streamingStatistics.deferred;
                m_streamingRequestsFull = true;
                texture.retryAfter = Clock::now() + std::chrono::milliseconds(1);
                return;
            }

            ++m_streamingStatistics.cpuFailed;
            FailStreamingTexture(texture, error);
            return;
        }

        ++m_streamingStatistics.submitted;
        texture.phase = Phase::Preparing;
        return;
    }

    if(texture.phase == Phase::Preparing)
    {
        auto completion = PollTexture(texture.cpuTicket, key);

        if(!completion)
        {
            return;
        }

        if(!completion->prepared || !m_texturePreparation->IsCurrent(*completion))
        {
            if(completion->error.starts_with("Deferred:"))
            {
                // S0.8A: the workers' memory budget frees within frames as uploads take their copies (several decode in
                // parallel now), so retry after a short interval rather than the general deferral interval.
                ResetStreamingTexture(texture);
                ++m_streamingStatistics.deferred;
                texture.retryAfter = Clock::now() + std::chrono::milliseconds(30);
                return;
            }

            ++m_streamingStatistics.cpuFailed;
            FailStreamingTexture(texture, completion->error);
            return;
        }

        texture.completion = std::move(completion);
        texture.phase = Phase::CPUReady;
        ++m_streamingStatistics.cpuCompleted;
        return;
    }

    if(texture.phase == Phase::CPUReady)
    {
        ValidateStreamingSource(key, texture);
        const PreparedProjectTexture& prepared = *texture.completion->prepared;
        texture.chain = {prepared.width, prepared.height,
            prepared.firstMip + static_cast<unsigned int>(prepared.subresources.size()), prepared.firstMip};

        if(!m_textureRenderer->QueuePreparedTextureUpload(texture.completion->prepared, texture.gpuTicket, error,
            texture.chain.firstMip))
        {
            if(error.starts_with("Deferred:"))
            {
                defer();
                return;
            }

            FailStreamingTexture(texture, error);
            return;
        }

        // S0.8A: the upload shares the service's immutable pixels (no copy) and releases them once its staging is written.
        // Keep identity/revocation here but drop this reference.
        texture.completion->prepared.reset();
        texture.phase = Phase::Uploading;
        return;
    }

    if(texture.phase == Phase::Uploading)
    {
        const auto state = m_textureRenderer->GetPreparedTextureUploadState(texture.gpuTicket, &error);

        if(!state || *state == PreparedTextureUpload::State::Rejected ||
            *state == PreparedTextureUpload::State::Cancelled || *state == PreparedTextureUpload::State::Uncertain)
        {
            FailStreamingTexture(texture, "GPU upload unavailable or rejected: " + error);
            return;
        }

        if(*state != PreparedTextureUpload::State::Ready)
        {
            return;
        }

        auto uploaded = std::make_unique<LiveTexture>();
        uploaded->assetID = std::get<1>(key);
        uploaded->interpretation = std::get<2>(key);
        uploaded->source = ValidateStreamingSource(key, texture);

        if(!m_textureRenderer->TakeCompletedPreparedTextureUpload(texture.gpuTicket, uploaded->texture))
        {
            return;
        }

        texture.gpuTicket = 0;
        texture.uploaded = std::move(uploaded);
        texture.phase = Phase::Ready;
        ++m_streamingStatistics.gpuCompleted;
        return;
    }

    if(texture.phase == Phase::Ready && texture.chain.firstMip != 0 && !MayLoadCoarse(key, texture))
    {
        ResetStreamingTexture(texture); // A material that needs the whole chain joined meanwhile.
        return;
    }

    if(texture.phase == Phase::Ready && !PublishStreamingTexture(key, texture, scene, mayPublish))
    {
        defer();
    }
}

// Coarse-first (p1-05): a texture's first load takes the levels that always stay resident, and mip streaming loads finer ones
// once the material is seen on screen, so a newly revealed level never waits on whole chains. Height and opacity textures
// feed bakes (displacement pyramid, opacity micromaps) that read the whole chain. Off unless ENGINE_COARSE_TEXTURES=1: opening a
// scene got no faster with it (NeonCity, Foliage, Foliage_DenseForest), while its finest levels arrived later.
bool FileSceneAssetCatalog::MayLoadCoarse(const TextureCacheKey& key, const StreamingTexture& texture)
{
    static const bool enabled = []
    {
        const char* value = std::getenv("ENGINE_COARSE_TEXTURES");
        return value && value[0] == '1' && value[1] == '\0';
    }();

    return enabled && MipFeedback::Enabled() && std::get<2>(key) != ProjectTextureInterpretation::Opacity &&
        std::none_of(texture.bindings.begin(), texture.bindings.end(), [](const StreamingBinding& binding)
        {
            return binding.slot == kHeightTextureSlot || binding.slot == kOpacityTextureSlot;
        });
}

bool FileSceneAssetCatalog::PublishStreamingTexture(const TextureCacheKey& key, StreamingTexture& texture,
    const Scene& scene, const std::function<bool(const AssetID&, const MaterialAssetData&)>& mayPublish, LiveTexture* shared)
{
    Texture& published = shared ? shared->texture : texture.uploaded->texture;
    bool incomplete = false;
    struct Candidate
    {
        Material* target;
        Material value;
    };

    std::vector<Candidate> candidates;
    std::map<MaterialCacheKey, MaterialAssetData> checkedMaterials;

    for(auto& binding : texture.bindings)
    {
        if(!IsOpenStreamingBinding(binding, key))
        {
            continue;
        }

        // Every material in the table gets the texture, used by an object yet or not: a level's materials are admitted before
        // its objects are drawn. One outside the table gets it when it is admitted (incomplete).
        const bool used = IsCurrentStreamingBinding(binding, key, scene);

        if(!used && !m_textureRenderer->HasPublishedMaterial(m_projectMaterials.at(binding.material)))
        {
            incomplete = true;
            continue;
        }

        const auto asset = AssetID::Parse(binding.material.second);
        const auto& baseline = m_materialSources.at(binding.material);

        if(!mayPublish(*asset, baseline) ||
            (m_savedRevisionJob && m_savedRevisionJob->expected.assetID == *asset))
        {
            return false; // An editor texture edit owns the next binding revision.
        }

        auto checked = checkedMaterials.find(binding.material);

        if(checked == checkedMaterials.end() && m_archiveScene)
        {
            checked = checkedMaterials.emplace(binding.material, baseline).first; // An archived material never changes.
        }

        if(checked == checkedMaterials.end())
        {
            const auto resolved = ProjectAssetResolver::Resolve(ProjectPaths(std::get<0>(key)), *m_registry, *asset);
            MaterialAssetData data;
            std::string error;

            if(resolved.status != AssetAvailability::Available ||
                !MaterialAssetSerializer::LoadFromFile(resolved.resolvedPath, data, &error))
            {
                binding.revision = 0;
                continue;
            }

            checked = checkedMaterials.emplace(binding.material, std::move(data)).first;
        }

        if(TextureReferences(checked->second)[binding.slot] != TextureReferences(baseline)[binding.slot])
        {
            binding.revision = 0; // Superseded binding cannot authorize this completion.
            continue;
        }

        auto* target = &m_projectMaterials.at(binding.material);

        // Streaming phase 1 (p1-01): a material outside the table has no row of its own to write.
        if(!m_textureRenderer->HasPublishedMaterial(*target))
        {
            return false;
        }

        auto candidate = std::find_if(candidates.begin(), candidates.end(), [target](const Candidate& value)
        {
            return value.target == target;
        });

        if(candidate == candidates.end())
        {
            candidates.push_back({target, *target});
            candidate = std::prev(candidates.end());
        }

        candidate->value.*kTextureMembers[binding.slot] = &published;
    }

    if(candidates.empty())
    {
        ResetStreamingTexture(texture);
        texture.phase = StreamingTexture::Phase::Superseded;
        return true;
    }

    if(!shared)
    {
        ValidateStreamingSource(key, texture);
    }

    std::vector<GPUMaterial> table;
    std::string error;

    if(!m_textureRenderer->CopyMaterialTableSnapshot(m_streamingTable, table, &error))
    {
        throw std::runtime_error(error);
    }

    for(const auto& candidate : candidates)
    {
        if(candidate.target->gpuIndex >= table.size())
        {
            throw std::runtime_error("Texture publication material-table index changed.");
        }

        table[candidate.target->gpuIndex] = candidate.value.GetGPUData();
    }

    // Retain the complete resulting table, including materials unused by current
    // objects but still owned for editor transactions and undo/redo.
    std::vector<Texture::Dependency> leases;

    for(auto* material : GetMaterials())
    {
        const auto candidate = std::find_if(candidates.begin(), candidates.end(), [material](const Candidate& value)
        {
            return value.target == material;
        });
        const auto& value = candidate == candidates.end() ? *material : candidate->value;

        for(auto member : kTextureMembers)
        {
            if(auto* dependency = value.*member)
            {
                leases.push_back(dependency->Retain());
            }
        }
    }

    // Allocate all ownership bookkeeping before Renderer accepts the new revision.
    m_liveTextures.reserve(m_liveTextures.size() + 1);

    if(!m_textureRenderer->SubmitMaterialTableRevision(m_streamingTable, table, std::move(leases), &error,
        HasLevelReferences() ? MaterialRevisionKind::StreamedTextures : MaterialRevisionKind::Edit))
    {
        if(error.starts_with("Deferred:"))
        {
            return false;
        }

        throw std::runtime_error(error);
    }

    static_assert(std::is_nothrow_copy_assignable_v<Material>);

    for(const auto& candidate : candidates)
    {
        *candidate.target = candidate.value;
    }

    if(shared)
    {
        ++m_streamingStatistics.shared;
    }
    else
    {
        m_liveTextures.push_back(std::move(texture.uploaded));
        RegisterMipStreamingTexture(key, *m_liveTextures.back(), texture.chain); // Phase E: its mip range follows its materials' feedback.
    }

    ResetStreamingTexture(texture);
    texture.phase = StreamingTexture::Phase::Resident;
    texture.incomplete = incomplete;
    ++m_streamingStatistics.publications;
    return true;
}

bool FileSceneAssetCatalog::IsTextureStreamingSettled() const
{
    using Phase = StreamingTexture::Phase;
    return std::all_of(m_streamingTextures.begin(), m_streamingTextures.end(), [](const auto& entry)
    {
        const auto phase = entry.second.phase;
        return phase == Phase::Resident || phase == Phase::Failed || phase == Phase::Superseded;
    });
}

bool FileSceneAssetCatalog::AreMaterialTexturesReady(std::string_view reference) const
{
    if(!m_textureStreamingEnabled)
    {
        return true;
    }

    const auto id = AssetID::ParseReference(reference);
    const auto material = id ? m_projectMaterials.find(MaterialCacheKey{CanonicalProjectRoot(), id->ToString()}) : m_projectMaterials.end();

    if(material == m_projectMaterials.end())
    {
        return !id; // Built-in materials have no streamed textures.
    }

    const auto source = m_materialSources.find(material->first);

    if(source == m_materialSources.end())
    {
        return true;
    }

    const auto references = TextureReferences(source->second);

    for(std::size_t slot = 0; slot < references.size(); ++slot)
    {
        const Texture* fallback = slot == 0 ? &m_whiteTexture : nullptr;

        if(!references[slot] || material->second.*kTextureMembers[slot] != fallback)
        {
            continue;
        }

        const auto texture = AssetID::ParseReference(*references[slot]);
        const auto found = texture ? m_streamingTextures.find(TextureCacheKey{material->first.first, texture->ToString(), Interpretation(slot)}) :
            m_streamingTextures.end();

        if(found != m_streamingTextures.end() && found->second.phase != StreamingTexture::Phase::Failed)
        {
            return false;
        }
    }

    return true;
}

bool FileSceneAssetCatalog::HasFullyStreamedMaterial() const
{
    std::map<MaterialCacheKey, bool> complete;

    for(const auto& [key, texture] : m_streamingTextures)
    {
        for(const auto& binding : texture.bindings)
        {
            auto [entry, inserted] = complete.emplace(binding.material, true);
            entry->second = entry->second && texture.phase == StreamingTexture::Phase::Resident;
        }
    }

    return std::any_of(complete.begin(), complete.end(), [](const auto& entry) { return entry.second; });
}

bool FileSceneAssetCatalog::HasFullyTexturedResidentMesh(const Scene& scene) const
{
    // Per material key: true while every streamed texture is resident.
    std::map<MaterialCacheKey, bool> complete;

    for(const auto& [key, texture] : m_streamingTextures)
    {
        for(const auto& binding : texture.bindings)
        {
            auto [entry, inserted] = complete.emplace(binding.material, true);
            entry->second = entry->second && texture.phase == StreamingTexture::Phase::Resident;
        }
    }

    // The catalog's materials are the ones render objects point to.
    std::map<const Material*, bool> streamed;

    for(const auto& [key, state] : complete)
    {
        const auto found = m_projectMaterials.find(key);

        if(found != m_projectMaterials.end())
        {
            streamed.emplace(&found->second, state);
        }
    }

    for(const auto& object : scene.GetSlots())
    {
        if(!object.GetMesh())
        {
            continue;
        }

        bool anyStreamed = false;
        bool allResident = true;

        for(const auto& slot : object.GetMesh()->GetMetadata().materialSlots)
        {
            const auto found = streamed.find(object.GetSlotMaterial(slot.id));

            if(found != streamed.end())
            {
                anyStreamed = true;
                allResident = allResident && found->second;
            }
        }

        if(object.GetMesh()->GetMetadata().materialSlots.empty())
        {
            const auto found = streamed.find(object.GetMaterial());
            anyStreamed = found != streamed.end();
            allResident = anyStreamed && found->second;
        }

        if(anyStreamed && allResident)
        {
            return true;
        }
    }

    return false;
}

void FileSceneAssetCatalog::ReportTextureStreaming()
{
    using Phase = StreamingTexture::Phase;
    const bool settled = IsTextureStreamingSettled();

    if(!settled || m_streamingReported)
    {
        return;
    }

    const auto resident = std::count_if(m_streamingTextures.begin(), m_streamingTextures.end(), [](const auto& entry)
    {
        return entry.second.phase == Phase::Resident;
    });
    const auto superseded = std::count_if(m_streamingTextures.begin(), m_streamingTextures.end(), [](const auto& entry)
    {
        return entry.second.phase == Phase::Superseded;
    });
    const auto elapsed = std::chrono::duration<double, std::milli>(Clock::now() - m_streamingActivated).count();
    const auto& counts = m_streamingStatistics;
    Log::Info("File scene texture residency settled: submitted=" + std::to_string(counts.submitted) +
        ", deduplicated=" + std::to_string(counts.deduplicated) + ", shared=" + std::to_string(counts.shared) + ", deferred/retried=" + std::to_string(counts.deferred) +
        ", CPU completed=" + std::to_string(counts.cpuCompleted) + ", CPU failed=" + std::to_string(counts.cpuFailed) +
        ", GPU completed=" + std::to_string(counts.gpuCompleted) + ", publications=" + std::to_string(counts.publications) +
        ", resident=" + std::to_string(resident) + ", failed=" + std::to_string(counts.failed) +
        ", superseded=" + std::to_string(superseded) + ", activation-to-settled ms=" + std::to_string(elapsed));
    m_streamingReported = true;
}
