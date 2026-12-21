// Memory expansion phase E (decisions MS2, MS3, MS6): texture mip streaming for the scene catalog's streamed textures.
//
// Feedback: material read sites on the GPU (assets/Shaders/MipFeedback.hlsli) leave, per material table row, the finest UV
// footprint the material was read at this frame (log2 of its width in UV; nothing where every read is at or below the 256-texel
// floor). A texture wants the level logFootprint + log2(its smaller side), minus a margin of kept levels, over all its materials.
//
// Residency: each registered texture has a resident top (the full chain's level the live resource starts at), between 0 and its
// maximum (the level that is still at least 256 texels; levels below are always resident). With coarse-first loads
// (FileSceneTextureStreaming.cpp) most textures start at their maximum. Finer levels are loaded at once when
// wanted; levels are dropped once the feedback is half a level coarser for a hold time (at once under pressure). Memory pressure
// adds a bias of dropped levels: hard pressure to every texture, soft pressure (with the Textures category over its share) to
// the least-wanted (unseen, or wanting less than full size); biases decay once pressure is gone.
//
// Swap: a shrink recreates the texture from its own coarser levels, GPU to GPU (Renderer::QueueTextureMipCopy); a grow asks the
// preparation service for the chain again (DDS cache, pak entry) and uploads the levels from the new top through the copy queue
// within the frame's upload budget. The recreated texture is published binding-only: the LiveTexture keeps its address (every
// Material* points at it), the material table rows get its new SRV, and the old resource and descriptor retire through the
// table's leases after the frames that used them (Renderer::SubmitMaterialTableRevision). No descriptor is rewritten in place:
// the bindless heap is read directly by frames in flight.
//
// Not streamed: Opacity (opacity micromap bakes read the texture) and Height (the displacement pyramid is built from it)
// interpretations, single-level textures, textures of at most 256 texels, and block-compressed textures whose reduced top would
// not be a multiple of 4. ENGINE_MIP_STREAMING=0 keeps full chains (and compiles the shaders without feedback).

#include "Scene/FileSceneAssetCatalog.h"
#include "Renderer/Renderer.h"
#include "Renderer/MemoryBudget.h"
#include "Renderer/MipFeedback.h"
#include "Core/Log.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace
{
    using Clock = std::chrono::steady_clock;
    using TextureMember = Texture* Material::*;
    constexpr std::array<TextureMember, 13> kTextureMembers = {&Material::texture, &Material::normalTexture,
        &Material::roughnessTexture, &Material::metallicTexture, &Material::armTexture, &Material::aoTexture,
        &Material::heightTexture, &Material::opacityTexture, &Material::emissionTexture, &Material::subsurfaceTexture,
        &Material::layersTexture, &Material::specularTexture, &Material::anisotropyTexture};

    // In flight at once, and started per frame.
    // Grows: the first views of a coarse-first scene ask for many at once (p1-05); each reads only its own levels. The
    // preparation service takes 16 requests, shared with the textures still on their first load.
    constexpr std::size_t kMaximumGrows = 8;
    constexpr std::size_t kMaximumCopies = 4;
    constexpr std::size_t kMaximumStartsPerFrame = 4;
    constexpr std::size_t kMaximumCopyStartsPerFrame = 2;

    double EnvironmentNumber(const char* name, double fallback)
    {
        const char* value = std::getenv(name);

        if(!value || !*value)
        {
            return fallback;
        }

        char* end = nullptr;
        const double parsed = std::strtod(value, &end);
        return end && *end == '\0' && std::isfinite(parsed) ? parsed : fallback;
    }

    bool MipStreamingEnabled()
    {
        return MipFeedback::Enabled();
    }

    // Levels kept finer than the feedback asks for (quality margin: one level means the next-finer level is already resident
    // when a surface comes closer). ENGINE_MIP_STREAMING_MARGIN (levels) for experiments.
    double MarginLevels()
    {
        static const double margin = std::clamp(EnvironmentNumber("ENGINE_MIP_STREAMING_MARGIN", 1.0), 0.0, 8.0);
        return margin;
    }

    // How long a coarser top must stay wanted before levels are dropped. ENGINE_MIP_STREAMING_HOLD_MS for experiments.
    Clock::duration HoldTime()
    {
        static const auto hold = std::chrono::milliseconds(static_cast<long long>(
            std::clamp(EnvironmentNumber("ENGINE_MIP_STREAMING_HOLD_MS", 3000.0), 0.0, 600000.0)));
        return hold;
    }

    std::uint64_t AllocationBytes(ID3D12Device* device, unsigned int width, unsigned int height, unsigned int mips,
        DXGI_FORMAT format)
    {
        if(!device)
        {
            return 0;
        }

        D3D12_RESOURCE_DESC description{};
        description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        description.Width = width;
        description.Height = height;
        description.DepthOrArraySize = 1;
        description.MipLevels = static_cast<UINT16>(mips);
        description.Format = format;
        description.SampleDesc.Count = 1;
        return device->GetResourceAllocationInfo(0, 1, &description).SizeInBytes;
    }
}

void FileSceneAssetCatalog::RegisterMipStreamingTexture(const TextureCacheKey& key, LiveTexture& live, const TextureChain& chain)
{
    const auto interpretation = std::get<2>(key);
    ID3D12Resource* resource = live.texture.GetResource();

    // Opacity textures feed opacity micromap bakes. Height textures are ScalarData like roughness, so a texture that any
    // material uses as its height (or opacity) map is excluded when the materials are checked (AdvanceMipStreaming).
    if(!MipStreamingEnabled() || !resource || interpretation == ProjectTextureInterpretation::Opacity)
    {
        return;
    }

    const D3D12_RESOURCE_DESC description = resource->GetDesc();
    const unsigned int width = chain.width;
    const unsigned int height = chain.height;

    if(description.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || description.DepthOrArraySize != 1 ||
        description.MipLevels + chain.firstMip != chain.mips || chain.mips <= 1)
    {
        return;
    }

    const unsigned int maximumTop = TextureResidencyFloor(width, height, chain.mips, description.Format);

    if(maximumTop == 0 || live.texture.GetSRVFormat() == DXGI_FORMAT_UNKNOWN)
    {
        return;
    }

    auto [entry, inserted] = m_mipStreaming.try_emplace(&live);
    MipStreamingTexture& state = entry->second;

    if(!inserted)
    {
        CancelMipStreamingJob(state);
    }

    state.key = key;
    state.fullWidth = width;
    state.fullHeight = height;
    state.fullMips = chain.mips;
    state.resourceFormat = description.Format;
    state.srvFormat = live.texture.GetSRVFormat();
    state.maximumTop = maximumTop;
    state.residentTop = chain.firstMip;
    state.fullBytes = AllocationBytes(m_device, width, height, chain.mips, description.Format);
    state.residentBytes = chain.firstMip == 0 ? state.fullBytes : AllocationBytes(m_device,
        static_cast<unsigned int>(description.Width), description.Height, description.MipLevels, description.Format);
    state.coarserSince = {};
    state.lastSeen = Clock::now();
    state.bias = 0;
}

void FileSceneAssetCatalog::CancelMipStreamingJob(MipStreamingTexture& state)
{
    if(state.cpuTicket && m_texturePreparation)
    {
        m_texturePreparation->Cancel(state.cpuTicket);
    }

    if(state.gpuTicket && m_textureRenderer)
    {
        // The renderer retains submitted work until its checked retirement.
        m_textureRenderer->CancelPreparedTextureUpload(state.gpuTicket);
    }

    state.cpuTicket = 0;
    state.gpuTicket = 0;
    state.prepared.reset();
    state.ready.Shutdown(); // Complete on the GPU (Ready) and never published.
    state.job = MipStreamingTexture::Job::None;
}

void FileSceneAssetCatalog::CancelMipStreaming()
{
    m_mipFeedbackHistory.clear();
    m_mipFeedbackNext = 0;
    m_mipFeedbackCombined.clear();

    // Jobs end; resident ranges stay as they are (a reduced texture keeps working and resumes with the next update).
    for(auto& [live, state] : m_mipStreaming)
    {
        CancelMipStreamingJob(state);
    }
}

bool FileSceneAssetCatalog::PublishMipSwaps()
{
    std::vector<std::pair<LiveTexture*, MipStreamingTexture*>> swaps;

    for(auto& [live, state] : m_mipStreaming)
    {
        if(state.job == MipStreamingTexture::Job::Ready && state.ready.GetResource())
        {
            swaps.emplace_back(live, &state);
        }
    }

    if(swaps.empty() || !m_textureRenderer || m_streamingTable == 0)
    {
        return false;
    }

    std::vector<GPUMaterial> table;
    std::string error;

    if(!m_textureRenderer->CopyMaterialTableSnapshot(m_streamingTable, table, &error))
    {
        return false;
    }

    // The new textures take the live textures' place (the old ones wait in `ready` until the revision is accepted).
    for(auto& [live, state] : swaps)
    {
        std::swap(live->texture, state->ready);
    }

    std::unordered_set<const Texture*> swapped;

    for(auto& [live, state] : swaps)
    {
        swapped.insert(&live->texture);
    }

    std::vector<Texture::Dependency> leases;
    bool valid = true;

    for(Material* material : GetMaterials())
    {
        bool usesSwapped = false;

        for(auto member : kTextureMembers)
        {
            if(Texture* texture = material->*member)
            {
                leases.push_back(texture->Retain());
                usesSwapped = usesSwapped || swapped.contains(texture);
            }
        }

        if(!usesSwapped)
        {
            continue;
        }

        if(material->gpuIndex >= table.size())
        {
            valid = false;
            break;
        }

        // Only the texture descriptors change (a binding-only revision).
        const GPUMaterial fresh = material->GetGPUData();
        GPUMaterial& row = table[material->gpuIndex];
        row.textureIndex = fresh.textureIndex;
        row.normalTextureIndex = fresh.normalTextureIndex;
        row.roughnessTextureIndex = fresh.roughnessTextureIndex;
        row.metallicTextureIndex = fresh.metallicTextureIndex;
        row.armTextureIndex = fresh.armTextureIndex;
        row.aoTextureIndex = fresh.aoTextureIndex;
        row.heightTextureIndex = fresh.heightTextureIndex;
        row.opacityTextureIndex = fresh.opacityTextureIndex;
        row.emissionTextureIndex = fresh.emissionTextureIndex;
        row.subsurfaceTextureIndex = fresh.subsurfaceTextureIndex;
        row.layersTextureIndex = fresh.layersTextureIndex;
        row.specularTextureIndex = fresh.specularTextureIndex;
        row.anisotropyTextureIndex = fresh.anisotropyTextureIndex;
    }

    if(!valid || !m_textureRenderer->SubmitMaterialTableRevision(m_streamingTable, table, std::move(leases), &error,
        MaterialRevisionKind::BindingOnly))
    {
        // Back as they were; retried next frame (a deferred dependency capacity), or the swaps are dropped on a hard error.
        for(auto& [live, state] : swaps)
        {
            std::swap(live->texture, state->ready);
        }

        if(!valid || !error.starts_with("Deferred:"))
        {
            Log::Warning("Mip streaming: binding-only material revision refused (" + (valid ? error :
                std::string("material outside the table")) + "); dropping " + std::to_string(swaps.size()) + " swap(s).");

            for(auto& [live, state] : swaps)
            {
                state->ready.Shutdown();
                state->job = MipStreamingTexture::Job::None;
                state->retryAfter = Clock::now() + std::chrono::seconds(5);
            }
        }

        return false;
    }

    // Accepted: the old textures' leases live on in the earlier revisions until their frames complete.
    for(auto& [live, state] : swaps)
    {
        state->ready.Shutdown();
        (state->jobTop < state->residentTop ? m_mipCounters.grows : m_mipCounters.shrinks) += 1;
        state->residentTop = state->jobTop;
        state->residentBytes = AllocationBytes(m_device, (std::max)(1u, state->fullWidth >> state->residentTop),
            (std::max)(1u, state->fullHeight >> state->residentTop), state->fullMips - state->residentTop,
            state->resourceFormat);
        state->job = MipStreamingTexture::Job::None;
    }

    m_mipCounters.swapsLastFrame = swaps.size();

    // Decal phase P2: decal material rows hold texture descriptors themselves (no Material points at their textures).
    for(const std::vector<const Texture*>& row : m_decalMipTextures)
    {
        if(std::any_of(row.begin(), row.end(), [&](const Texture* texture) { return swapped.contains(texture); }))
        {
            ++m_decalTextureSwapSerial;
            break;
        }
    }

    return true;
}

void FileSceneAssetCatalog::AdvanceMipStreaming()
{
    m_mipCounters.swapsLastFrame = 0;

    if(!MipStreamingEnabled() || !m_textureRenderer || !m_texturePreparation || (!m_registry && !m_archiveStreaming))
    {
        MemoryBudget::SetTextureStreamingActivity({});
        return;
    }

    using Job = MipStreamingTexture::Job;
    const auto now = Clock::now();

    // A texture pruned without the prune hook (defensive): drop its state without touching it.
    {
        std::unordered_set<const LiveTexture*> live;

        for(const auto& texture : m_liveTextures)
        {
            live.insert(texture.get());
        }

        for(auto entry = m_mipStreaming.begin(); entry != m_mipStreaming.end();)
        {
            if(!live.contains(entry->first) || entry->first->assetID != std::get<1>(entry->second.key))
            {
                CancelMipStreamingJob(entry->second);
                entry = m_mipStreaming.erase(entry);
            }
            else
            {
                ++entry;
            }
        }
    }

    if(m_mipStreaming.empty())
    {
        MemoryBudget::SetTextureStreamingActivity({});
        return;
    }

    // Jobs in flight.
    for(auto& [live, state] : m_mipStreaming)
    {
        std::string error;

        if(state.job == Job::Preparing && !state.prepared && state.cpuTicket)
        {
            auto completion = PollTexture(state.cpuTicket, state.key);

            if(!completion)
            {
                continue;
            }

            state.cpuTicket = 0;

            if(!completion->prepared || !m_texturePreparation->IsCurrent(*completion))
            {
                const bool deferred = completion->error.starts_with("Deferred:");
                state.job = Job::None;
                state.retryAfter = now + (deferred ? std::chrono::milliseconds(30) : std::chrono::milliseconds(5000));

                if(!deferred)
                {
                    Log::Warning("Mip streaming: preparing " + live->assetID + " failed: " + completion->error);
                }

                continue;
            }

            const PreparedProjectTexture& prepared = *completion->prepared;

            if(prepared.width != state.fullWidth || prepared.height != state.fullHeight ||
                prepared.firstMip + prepared.subresources.size() != state.fullMips || prepared.firstMip > state.jobTop ||
                prepared.resourceFormat != state.resourceFormat || completion->identity.digest != live->source.digest)
            {
                // The source changed under the texture (a saved revision republishes it): no more grows from this one.
                Log::Warning("Mip streaming: " + live->assetID + " no longer matches its source; streaming stops for it.");
                state.job = Job::None;
                state.maximumTop = state.residentTop;
                continue;
            }

            state.prepared = completion->prepared;
            m_mipCounters.reloadBytesRead += completion->read.bytesRead;
            m_mipCounters.reloadBytesWhole += completion->read.wholeBytes;
        }

        if(state.job == Job::Preparing && state.prepared)
        {
            if(m_textureRenderer->QueuePreparedTextureUpload(state.prepared, state.gpuTicket, error, state.jobTop))
            {
                state.prepared.reset();
                state.job = Job::Uploading;
            }
            else if(!error.starts_with("Deferred:"))
            {
                Log::Warning("Mip streaming: upload of " + live->assetID + " refused: " + error);
                state.prepared.reset();
                state.job = Job::None;
                state.retryAfter = now + std::chrono::seconds(5);
            }

            continue;
        }

        if(state.job == Job::Copying || state.job == Job::Uploading)
        {
            const auto upload = m_textureRenderer->GetPreparedTextureUploadState(state.gpuTicket, &error);

            if(!upload || *upload == PreparedTextureUpload::State::Rejected ||
                *upload == PreparedTextureUpload::State::Cancelled || *upload == PreparedTextureUpload::State::Uncertain)
            {
                Log::Warning("Mip streaming: GPU work for " + live->assetID + " failed: " + error);
                m_textureRenderer->CancelPreparedTextureUpload(state.gpuTicket);
                state.gpuTicket = 0;
                state.job = Job::None;
                state.retryAfter = now + std::chrono::seconds(5);
                continue;
            }

            if(*upload == PreparedTextureUpload::State::Ready &&
                m_textureRenderer->TakeCompletedPreparedTextureUpload(state.gpuTicket, state.ready))
            {
                state.gpuTicket = 0;
                state.job = Job::Ready;
            }
        }
    }

    PublishMipSwaps();

    // Pressure bias: hard pressure drops levels from every texture (one more level a second); soft pressure only while the
    // Textures category is over its share, from the least-wanted. Engine's heaps never shrink, so dropped levels make room for
    // later allocations rather than lowering the local usage: a pressure level that stays keeps the bias until it clears.
    const MemoryBudget::Snapshot budget = MemoryBudget::GetSnapshot();
    const int pressure = static_cast<int>(budget.pressure);

    if(pressure != m_mipCounters.pressure)
    {
        m_mipCounters.pressure = pressure;
        m_mipCounters.pressureChanged = now;
    }

    const auto& textures = budget.categories[static_cast<std::size_t>(MemoryBudget::Category::Textures)];
    const bool texturesOver = budget.budgetAvailable && textures.budgetBytes != 0 && textures.usedBytes > textures.budgetBytes;
    const bool hard = budget.pressure == MemoryBudget::Pressure::Hard;
    const bool soft = budget.pressure == MemoryBudget::Pressure::Soft;
    bool raiseHard = false;
    bool raiseSoft = false;
    bool decay = false;

    if(hard && now - m_mipCounters.biasStep >= std::chrono::seconds(1))
    {
        raiseHard = true;
    }
    else if(soft && texturesOver && now - m_mipCounters.biasStep >= std::chrono::seconds(2))
    {
        raiseSoft = true;
    }
    else if(budget.pressure == MemoryBudget::Pressure::None && now - m_mipCounters.pressureChanged >= std::chrono::seconds(2) &&
        now - m_mipCounters.biasStep >= std::chrono::seconds(1))
    {
        decay = true;
    }

    if(raiseHard || raiseSoft || decay)
    {
        m_mipCounters.biasStep = now;
    }

    // Feedback: the finest footprint per texture over its materials.
    std::uint64_t serial = 0;
    const std::vector<std::uint32_t>& latest = m_textureRenderer->GetMipFeedback(serial);
    const bool fresh = serial != 0 && serial != m_mipCounters.lastFeedbackSerial;

    // Decisions use the minimum over the last eight readbacks: a material at the edge of the view or behind jittered
    // foliage counts as seen if any of them saw it.
    if(fresh)
    {
        constexpr std::size_t kHistory = 8;

        if(m_mipFeedbackHistory.size() < kHistory)
        {
            m_mipFeedbackHistory.push_back(latest);
        }
        else
        {
            m_mipFeedbackHistory[m_mipFeedbackNext] = latest;
            m_mipFeedbackNext = (m_mipFeedbackNext + 1) % kHistory;
        }

        m_mipFeedbackCombined.assign(latest.size(), MipFeedback::Unseen);

        for(const auto& readback : m_mipFeedbackHistory)
        {
            for(std::size_t row = 0; row < (std::min)(readback.size(), m_mipFeedbackCombined.size()); ++row)
            {
                m_mipFeedbackCombined[row] = (std::min)(m_mipFeedbackCombined[row], readback[row]);
            }
        }
    }

    const std::vector<std::uint32_t>& feedback = m_mipFeedbackCombined;
    std::unordered_map<const Texture*, LiveTexture*> byTexture;
    std::unordered_map<const LiveTexture*, float> finest;
    std::unordered_set<const LiveTexture*> excluded;

    for(auto& [live, state] : m_mipStreaming)
    {
        byTexture.emplace(&live->texture, live);
    }

    for(Material* material : GetMaterials())
    {
        for(std::size_t slot = 0; slot < kTextureMembers.size(); ++slot)
        {
            const auto found = byTexture.find(material->*kTextureMembers[slot]);

            if(found == byTexture.end())
            {
                continue;
            }

            // Height and opacity reads feed bakes (displacement pyramid, opacity micromaps): such a texture keeps its chain.
            if(kTextureMembers[slot] == &Material::heightTexture || kTextureMembers[slot] == &Material::opacityTexture)
            {
                excluded.insert(found->second);
                continue;
            }

            if(material->gpuIndex >= (std::min<std::size_t>)(feedback.size(), MipFeedback::MaterialRows) ||
                feedback[material->gpuIndex] == MipFeedback::Unseen)
            {
                continue;
            }

            const float footprint = MipFeedback::Decode(feedback[material->gpuIndex]);
            auto [entry, inserted] = finest.try_emplace(found->second, footprint);
            entry->second = (std::min)(entry->second, footprint);
        }
    }

    // Decal phase P2: decal material rows, from their own feedback slots (the decal's box UV).
    for(std::size_t row = 0; row < (std::min<std::size_t>)(m_decalMipTextures.size(), MipFeedback::DecalRows); ++row)
    {
        const std::size_t slot = MipFeedback::DecalBase + row;

        if(slot >= feedback.size() || feedback[slot] == MipFeedback::Unseen)
        {
            continue;
        }

        const float footprint = MipFeedback::Decode(feedback[slot]);

        for(const Texture* texture : m_decalMipTextures[row])
        {
            const auto found = byTexture.find(texture);

            if(found != byTexture.end())
            {
                auto [entry, inserted] = finest.try_emplace(found->second, footprint);
                entry->second = (std::min)(entry->second, footprint);
            }
        }
    }

    if(fresh)
    {
        m_mipCounters.lastFeedbackSerial = serial;
    }

    // Copies to coarser levels only once the scene's textures have settled (initial streaming keeps the upload capacity, and
    // warm-cache eviction waits on settled textures). Finer levels also while the last first loads are on the GPU or wait for
    // their publication, but never ahead of a texture that still has none (p1-05).
    const bool settled = IsTextureStreamingSettled();
    const bool firstLoads = !settled && std::any_of(m_streamingTextures.begin(), m_streamingTextures.end(), [](const auto& entry)
    {
        return entry.second.phase == StreamingTexture::Phase::Requested || entry.second.phase == StreamingTexture::Phase::Preparing;
    });
    const bool mayStart = fresh && !firstLoads;
    std::size_t grows = 0;
    std::size_t copies = 0;
    std::size_t copiesStarted = 0;
    std::size_t refining = 0;

    struct Grow
    {
        LiveTexture* live;
        MipStreamingTexture* state;
        unsigned int target;
    };

    std::vector<Grow> wantedGrows;

    for(const auto& [live, state] : m_mipStreaming)
    {
        grows += state.job == Job::Preparing || state.job == Job::Uploading;
        copies += state.job == Job::Copying;
    }

    for(auto& [live, state] : m_mipStreaming)
    {
        const auto seen = finest.find(live);
        const bool unseen = seen == finest.end();
        // Hysteresis band: a level is loaded as soon as the feedback asks for it (wanted), but dropped only once the feedback
        // is half a level coarser (wantedCoarser), so a footprint at a level boundary (jitter, small camera moves) does not
        // swap back and forth.
        unsigned int wanted = state.maximumTop;
        unsigned int wantedCoarser = state.maximumTop;

        if(excluded.contains(live))
        {
            wanted = 0;
            wantedCoarser = 0;
            state.bias = 0;
        }
        else if(!unseen)
        {
            state.lastSeen = now;
            const double level = static_cast<double>(seen->second) +
                std::log2(static_cast<double>((std::min)(state.fullWidth, state.fullHeight))) - MarginLevels();
            const auto toLevel = [&](double value)
            {
                return value <= 0.0 ? 0u : (std::min)(state.maximumTop, static_cast<unsigned int>(std::floor(value)));
            };
            wanted = toLevel(level);
            wantedCoarser = toLevel(level - 0.5);
        }

        if(!excluded.contains(live))
        {
            if(raiseHard || (raiseSoft && (unseen || wanted >= 1)))
            {
                state.bias = (std::min)(state.bias + 1, raiseHard ? state.maximumTop : 2u);
            }
            else if(decay && state.bias > 0)
            {
                --state.bias;
            }
        }

        const unsigned int target = (std::min)(state.maximumTop, wanted + state.bias);
        const unsigned int coarserTarget = (std::min)(state.maximumTop, wantedCoarser + state.bias);

        if(target < state.residentTop || state.job == Job::Preparing || state.job == Job::Uploading ||
            (state.job == Job::Ready && state.jobTop < state.residentTop))
        {
            ++refining;
        }

        if(!fresh || state.job != Job::None)
        {
            continue;
        }

        if(coarserTarget > state.residentTop)
        {
            if(state.coarserSince == Clock::time_point{})
            {
                state.coarserSince = now;
                state.coarserFinest = coarserTarget;
            }
            else
            {
                state.coarserFinest = (std::min)(state.coarserFinest, coarserTarget);
            }
        }
        else
        {
            state.coarserSince = {};
        }

        if(!mayStart || now < state.retryAfter)
        {
            continue;
        }

        std::string error;

        if(target < state.residentTop)
        {
            wantedGrows.push_back({live, &state, target});
            continue;
        }

        if(!settled || copiesStarted >= kMaximumCopyStartsPerFrame)
        {
            continue;
        }

        const bool immediate = hard || (soft && unseen) || raiseHard || raiseSoft;

        if(state.coarserSince != Clock::time_point{} && (immediate || now - state.coarserSince >= HoldTime()))
        {
            if(copies >= kMaximumCopies)
            {
                continue;
            }

            const unsigned int top = state.coarserFinest;
            const unsigned int firstMip = top - state.residentTop;
            PreparedTextureUpload::GpuMipCopy copy;
            copy.source = live->texture.Retain();
            copy.sourceState = live->texture.GetSubresourceState(firstMip);
            copy.firstMip = firstMip;
            copy.width = (std::max)(1u, state.fullWidth >> top);
            copy.height = (std::max)(1u, state.fullHeight >> top);
            copy.mips = state.fullMips - top;
            copy.resourceFormat = state.resourceFormat;
            copy.srvFormat = state.srvFormat;

            if(!m_textureRenderer->QueueTextureMipCopy(std::move(copy), state.gpuTicket, error))
            {
                state.retryAfter = now + (error.starts_with("Deferred:") ? std::chrono::milliseconds(30) :
                    std::chrono::milliseconds(5000));
                continue;
            }

            state.jobTop = top;
            state.job = Job::Copying;
            state.coarserSince = {};
            ++copies;
            ++copiesStarted;
        }
    }

    // The blurriest first: most levels missing, then the smaller load.
    std::sort(wantedGrows.begin(), wantedGrows.end(), [](const Grow& left, const Grow& right)
    {
        const unsigned int leftMissing = left.state->residentTop - left.target;
        const unsigned int rightMissing = right.state->residentTop - right.target;
        return leftMissing != rightMissing ? leftMissing > rightMissing : left.state->fullBytes < right.state->fullBytes;
    });
    std::size_t growsStarted = 0;

    for(const Grow& grow : wantedGrows)
    {
        if(grows >= kMaximumGrows || growsStarted >= kMaximumStartsPerFrame)
        {
            break;
        }

        MipStreamingTexture& state = *grow.state;
        const TextureSource& source = grow.live->source;
        const auto id = AssetID::Parse(std::get<1>(state.key));
        // Streaming phase 1 (p1-04): only the levels the new texture has, from the source the resident one was made of.
        ProjectTexturePreparationService::Options options;
        options.range.firstMip = grow.target;
        options.known = ProjectTexturePreparationService::KnownSource{source.size, source.modified, source.digest};
        std::string error;

        if(!id || !RequestTexture(*id, state.key, std::move(options), state.cpuTicket, error))
        {
            state.retryAfter = now + (error.starts_with("Deferred:") ? std::chrono::milliseconds(30) :
                std::chrono::milliseconds(5000));
            continue;
        }

        state.jobTop = grow.target;
        state.job = Job::Preparing;
        ++grows;
        ++growsStarted;
    }

    // One log line per spell of loading finer levels (a scene's opening, a level's arrival): ended once nothing on screen has
    // wanted a finer level for half a second.
    if(refining != 0)
    {
        if(m_mipCounters.refiningPeak == 0)
        {
            m_mipCounters.refiningSince = now;
        }

        m_mipCounters.refiningPeak = (std::max)(m_mipCounters.refiningPeak, refining);
        m_mipCounters.refinedSince = now;
    }
    else if(m_mipCounters.refiningPeak != 0 && fresh && now - m_mipCounters.refinedSince >= std::chrono::milliseconds(500))
    {
        const auto milliseconds = [](Clock::duration duration)
        {
            return std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(duration).count());
        };
        Log::Info("Mip streaming: finer levels settled, up to " + std::to_string(m_mipCounters.refiningPeak) +
            " textures at once, spell ms=" + milliseconds(m_mipCounters.refinedSince - m_mipCounters.refiningSince) +
            ", activation-to-refined ms=" + milliseconds(m_mipCounters.refinedSince - m_streamingActivated));
        m_mipCounters.refiningPeak = 0;
    }

    m_mipCounters.refining = refining;
    ReportMipStreaming(false);
}

void FileSceneAssetCatalog::ReportMipStreaming(bool force)
{
    using Job = MipStreamingTexture::Job;
    MemoryBudget::TextureStreamingActivity activity;
    activity.enabled = true;
    activity.streamed = m_mipStreaming.size();
    activity.grows = m_mipCounters.grows;
    activity.shrinks = m_mipCounters.shrinks;
    activity.swapsLastFrame = m_mipCounters.swapsLastFrame;
    activity.feedbackSerial = m_mipCounters.lastFeedbackSerial;
    activity.refining = m_mipCounters.refining;

    for(const auto& [live, state] : m_mipStreaming)
    {
        activity.reduced += state.residentTop != 0;
        activity.residentBytes += state.residentBytes;
        activity.fullBytes += state.fullBytes;
        activity.pendingGrows += state.job == Job::Preparing || state.job == Job::Uploading;
        activity.pendingShrinks += state.job == Job::Copying;
        activity.awaitingPublication += state.job == Job::Ready;
        activity.biased += state.bias != 0;
        activity.maximumBias = (std::max)(activity.maximumBias, state.bias);
    }

    MemoryBudget::SetTextureStreamingActivity(activity);

    // A log line every 10 s while anything changed (harnesses read residency from it).
    const auto now = Clock::now();

    if(!force && (now - m_mipCounters.lastReport < std::chrono::seconds(10) ||
        activity.grows + activity.shrinks == m_mipCounters.reportedSwaps))
    {
        return;
    }

    m_mipCounters.lastReport = now;
    m_mipCounters.reportedSwaps = activity.grows + activity.shrinks;
    constexpr double MiB = 1024.0 * 1024.0;
    char line[512];
    std::snprintf(line, sizeof(line), "Mip streaming: %zu streamed, %zu reduced, resident %.1f of %.1f MiB (saved %.1f MiB), "
        "swaps %llu finer / %llu coarser, pending %zu loads / %zu copies, bias %zu textures (max %u), reloads read %.1f of %.1f MiB",
        activity.streamed,
        activity.reduced, activity.residentBytes / MiB, activity.fullBytes / MiB,
        (activity.fullBytes - activity.residentBytes) / MiB, static_cast<unsigned long long>(activity.grows),
        static_cast<unsigned long long>(activity.shrinks), activity.pendingGrows, activity.pendingShrinks, activity.biased,
        activity.maximumBias, m_mipCounters.reloadBytesRead / MiB, m_mipCounters.reloadBytesWhole / MiB);
    Log::Info(line);
}
