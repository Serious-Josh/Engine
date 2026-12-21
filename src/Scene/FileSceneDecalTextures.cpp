// Decal phase P3 (build/decals/Decal_System_Design.md §10): decal material textures load as material textures stream. The
// preparation service decodes them on its workers, the copy queue uploads them, and once resident they join mip streaming,
// which follows the decal feedback (MipFeedback::DecalBase + the decal material row; FileSceneMipStreaming.cpp). Nothing here
// waits: a texture still loading is Pending, and the decal material that names it stays out of the frame until all of its
// textures are resident (SceneDecalCapture.cpp), so a level's reveal waits for them (Engine::AdvanceLevelReveals).

#include "Scene/FileSceneAssetCatalog.h"

#include "Core/Log.h"
#include "Project/ProjectPaths.h"
#include "Renderer/Renderer.h"
#include "assets/ProjectAssetRegistry.h"

#include <algorithm>
#include <chrono>
#include <string>

FileSceneAssetCatalog::DecalTextureState FileSceneAssetCatalog::RequestDecalTexture(std::string_view reference,
    ProjectTextureInterpretation interpretation, const ProjectPaths& paths, const ProjectAssetRegistry& registry,
    Texture*& texture, std::string& error)
{
    texture = nullptr;
    error.clear();
    const auto id = AssetID::ParseReference(reference);

    if(!id)
    {
        error = "Texture reference must be a canonical asset:<uuid> reference.";
        return DecalTextureState::Failed;
    }

    // Before the scene's texture streaming has started (its services are bound on its first update): a loose project loads the
    // texture here, as P0-P2 did; a packaged one waits (its textures only stream).
    if(!m_texturePreparation || !m_textureRenderer || m_streamingGeneration == 0)
    {
        if(m_archiveScene)
        {
            return DecalTextureState::Pending;
        }

        texture = ResolveTexture(reference, interpretation, paths, registry, &error);
        return texture ? DecalTextureState::Ready : DecalTextureState::Failed;
    }

    const TextureCacheKey key{m_archiveScene ? std::filesystem::path{} : CanonicalProjectRoot(), id->ToString(), interpretation};
    DecalTextureLoad& entry = m_decalTextureLoads[key];

    if(!entry.live && entry.load.phase != StreamingTexture::Phase::Failed)
    {
        AdvanceDecalTextureLoad(key, entry);
    }

    if(entry.live)
    {
        texture = &entry.live->texture;
        return DecalTextureState::Ready;
    }

    if(entry.load.phase == StreamingTexture::Phase::Failed)
    {
        error = entry.error;
        return DecalTextureState::Failed;
    }

    return DecalTextureState::Pending;
}

void FileSceneAssetCatalog::AdvanceDecalTextureLoad(const TextureCacheKey& key, DecalTextureLoad& entry)
{
    using Phase = StreamingTexture::Phase;
    using Clock = std::chrono::steady_clock;
    StreamingTexture& load = entry.load;

    const auto fail = [&](const std::string& message)
    {
        ResetStreamingTexture(load);
        load.phase = Phase::Failed;
        entry.error = message;
        Log::Warning("Decal texture " + std::get<1>(key) + " failed to load: " + message);
    };

    if(Clock::now() < load.retryAfter)
    {
        return;
    }

    std::string error;

    try
    {
        if(load.phase == Phase::Requested)
        {
            // The same first-load range as a material texture (coarse levels only with ENGINE_COARSE_TEXTURES=1).
            ProjectTexturePreparationService::Options options;
            options.range.fromResidencyFloor = MayLoadCoarse(key, load);

            if(!RequestTexture(*AssetID::Parse(std::get<1>(key)), key, std::move(options), load.cpuTicket, error))
            {
                if(error.starts_with("Deferred:"))
                {
                    load.retryAfter = Clock::now() + std::chrono::milliseconds(1);
                    return;
                }

                fail(error);
                return;
            }

            load.phase = Phase::Preparing;
        }

        if(load.phase == Phase::Preparing)
        {
            auto completion = PollTexture(load.cpuTicket, key);

            if(!completion)
            {
                return;
            }

            load.cpuTicket = 0;

            if(!completion->prepared || !m_texturePreparation->IsCurrent(*completion))
            {
                if(completion->error.starts_with("Deferred:"))
                {
                    ResetStreamingTexture(load);
                    load.retryAfter = Clock::now() + std::chrono::milliseconds(30);
                    return;
                }

                fail(completion->error);
                return;
            }

            load.completion = std::move(completion);
            load.phase = Phase::CPUReady;
        }

        if(load.phase == Phase::CPUReady)
        {
            ValidateStreamingSource(key, load);
            const PreparedProjectTexture& prepared = *load.completion->prepared;
            load.chain = {prepared.width, prepared.height,
                prepared.firstMip + static_cast<unsigned int>(prepared.subresources.size()), prepared.firstMip};

            if(!m_textureRenderer->QueuePreparedTextureUpload(load.completion->prepared, load.gpuTicket, error, load.chain.firstMip))
            {
                if(error.starts_with("Deferred:"))
                {
                    load.retryAfter = Clock::now() + std::chrono::milliseconds(16);
                    return;
                }

                fail(error);
                return;
            }

            load.completion->prepared.reset();
            load.phase = Phase::Uploading;
        }

        if(load.phase == Phase::Uploading)
        {
            const auto state = m_textureRenderer->GetPreparedTextureUploadState(load.gpuTicket, &error);

            if(!state || *state == PreparedTextureUpload::State::Rejected || *state == PreparedTextureUpload::State::Cancelled ||
                *state == PreparedTextureUpload::State::Uncertain)
            {
                fail("GPU upload unavailable or rejected: " + error);
                return;
            }

            if(*state != PreparedTextureUpload::State::Ready)
            {
                return;
            }

            auto uploaded = std::make_unique<LiveTexture>();
            uploaded->assetID = std::get<1>(key);
            uploaded->interpretation = std::get<2>(key);
            uploaded->source = ValidateStreamingSource(key, load);

            if(!m_textureRenderer->TakeCompletedPreparedTextureUpload(load.gpuTicket, uploaded->texture))
            {
                return;
            }

            // Resident: kept with the scene's live textures (pruned once no decal row names it) and mip-streamed from here on.
            load.gpuTicket = 0;
            load.completion.reset();
            load.phase = Phase::Resident;
            m_liveTextures.push_back(std::move(uploaded));
            entry.live = m_liveTextures.back().get();
            RegisterMipStreamingTexture(key, *entry.live, load.chain);
        }
    }
    catch(const std::exception& exception)
    {
        fail(exception.what());
    }
}

bool FileSceneAssetCatalog::IsDecalTexture(const Texture* texture) const
{
    return std::any_of(m_decalMipTextures.begin(), m_decalMipTextures.end(), [&](const std::vector<const Texture*>& row)
    {
        return std::find(row.begin(), row.end(), texture) != row.end();
    });
}
