#include "Scene/LevelStaging.h"

#include "Core/StreamingIO.h"
#include "Debug/StreamingTelemetry.h"
#include "Scene/ResidencyPacing.h"
#include "Scene/SceneDocumentCache.h"
#include "Scene/SceneSerializer.h"
#include "assets/CookedLevel.h"

#include <algorithm>
#include <set>
#include <span>
#include <stdexcept>

std::uint64_t LevelDigest(std::string_view bytes, std::uint64_t seed) noexcept
{
    std::uint64_t hash = seed;

    for(const unsigned char byte : bytes)
    {
        hash = (hash ^ byte) * 0x100000001B3ull;
    }

    return hash;
}

StagedLevel StageLevel(const LevelStageRequest& request)
{
    // p1-06: a level's own payload passes the textures and meshes other levels are reading.
    const StreamingIO::PriorityScope priority(StreamingIO::Priority::Blocking);
    StagedLevel staged;
    staged.sequence = request.sequence;
    staged.levelIndex = request.levelIndex;
    staged.levelID = request.levelID;
    StreamingTelemetry::PhaseClock phases;

    try
    {
        std::string error;

        if(request.archive)
        {
            // ECS phase 9 (9g-6): the cooked Local payload, decoded here on the worker. A packaged game never saves, so there is no
            // save baseline to keep (ENGINE_STREAM_PREPARED=0: the canonical serialization stands in for it, as before).
            const auto id = AssetID::Parse(request.levelID);

            if(!id)
            {
                staged.error = "Local Level " + request.levelID + " has no asset identity.";
                return staged;
            }

            const auto entry = request.archive->ReadEntry(*id, EngineAssetPak::Type::Scene, CookedLevel::PayloadVersion,
                CookedScene::Policy{}.maxBytes);
            phases.Mark(StreamingTelemetry::Sample::StageRead);
            const CookedLevel::Payload payload = CookedLevel::Decode(entry);
            phases.Mark(StreamingTelemetry::Sample::StageDecode);

            if(payload.metadata.document.kind != SceneKind::Local)
            {
                staged.error = "The archive entry of Local Level " + request.levelID + " is not a Local Level.";
                return staged;
            }

            staged.source.document = payload.metadata.document;

            if(ResidencyPacing::PreparedRecordsEnabled())
            {
                staged.contentHash = LevelDigest({reinterpret_cast<const char*>(entry.data()), entry.size()});
            }
            else if(!SerializeSceneDocument(staged.source.document, staged.source.bytes, &error))
            {
                staged.error = "Cannot serialize the cooked Local Level " + request.levelID + ": " + error;
                return staged;
            }
        }
        else
        {
            // The exact bytes (the level's new save baseline), then the parse (shared with any reader of the same bytes).
            const std::filesystem::path path = request.projectRoot / request.relativePath;

            try
            {
                const StreamingIO::File input(path);
                staged.source.bytes.resize(static_cast<std::size_t>(input.Size()));
                StreamingIO::Read(input, 0, std::as_writable_bytes(std::span(staged.source.bytes)));
            }
            catch(const std::runtime_error&)
            {
                staged.error = "Cannot read " + request.relativePath.generic_string() + ".";
                return staged;
            }

            phases.Mark(StreamingTelemetry::Sample::StageRead);
            SceneDocumentCache::Parsed parsed;

            if(!SceneDocumentCache::Parse(path, staged.source.bytes, parsed, &error, "LevelStaging"))
            {
                staged.error = "Cannot read " + request.relativePath.generic_string() + ": " + error;
                return staged;
            }

            staged.source.document = SceneDocumentCache::Copy(*parsed.document);
            phases.Mark(StreamingTelemetry::Sample::StageDecode);
        }

        staged.source.relativePath = request.relativePath;

        if(!staged.source.bytes.empty())
        {
            staged.contentHash = LevelDigest(staged.source.bytes);
        }

        phases.Mark(StreamingTelemetry::Sample::StageBaseline);

        if(staged.source.document.id != request.levelID)
        {
            staged.error = request.relativePath.generic_string() + " is no longer Local Level " + request.levelID + ".";
            return staged;
        }

        CompositeWorldPolicies policies;
        const auto role = [](const std::optional<SceneLevels::WorldRole>& value) -> std::optional<CompositeWorld::LightReference>
        {
            return value ? std::optional<CompositeWorld::LightReference>(CompositeWorld::LightReference{value->levelID, value->objectID}) :
                std::nullopt;
        };
        policies.sun = role(request.policies.sun);
        policies.mainCamera = role(request.policies.mainCamera);

        if(!ComposeMemberSlice(request.worldID, request.placement, staged.source, policies, staged.slice, error))
        {
            staged.error = error;
            return staged;
        }

        phases.Mark(StreamingTelemetry::Sample::StageCompose);
        std::set<std::string> meshes;
        std::set<std::string> materials;
        std::set<std::string> scripts;

        for(const SceneObjectDocument& object : staged.source.document.objects)
        {
            staged.guids.push_back(object.id);

            if(!object.meshReference.empty())
            {
                meshes.insert(object.meshReference);
            }

            if(!object.materialReference.empty())
            {
                materials.insert(object.materialReference);
            }

            for(const auto& [slot, reference] : object.materialSlotBindings)
            {
                materials.insert(reference);
            }

            if(object.script && !object.script->scriptReference.empty())
            {
                scripts.insert(object.script->scriptReference);
            }
        }

        staged.meshReferences.assign(meshes.begin(), meshes.end());
        staged.materialReferences.assign(materials.begin(), materials.end());
        staged.scriptReferences.assign(scripts.begin(), scripts.end());
        staged.manifest = LevelManifest::FromObjects(staged.slice);
        phases.Mark(StreamingTelemetry::Sample::StageReferences);
        // An invalid object is left to the commit, which names it.
        staged.componentsValidated = std::ranges::all_of(staged.slice, [](const SceneObjectDocument& object)
        {
            return ValidateSceneObjectComponents(object);
        });
        phases.Mark(StreamingTelemetry::Sample::StageChecks);
        staged.succeeded = true;
    }
    catch(const std::exception& exception)
    {
        staged.error = std::string("Staging failed: ") + exception.what();
        staged.succeeded = false;
    }

    return staged;
}

LevelLoader::LevelLoader(Mode mode, std::size_t workers)
    : m_mode(mode)
{
    if(m_mode == Mode::Threaded)
    {
        const std::size_t count = std::clamp<std::size_t>(workers, 1, 2);

        for(std::size_t index = 0; index < count; ++index)
        {
            m_threads.emplace_back([this] { Work(); });
        }
    }
}

LevelLoader::~LevelLoader()
{
    {
        std::lock_guard lock(m_mutex);
        m_stop = true;
        m_queue.clear();
    }

    m_wake.notify_all();

    for(std::thread& thread : m_threads)
    {
        thread.join();
    }
}

std::uint64_t LevelLoader::Submit(LevelStageRequest request)
{
    std::uint64_t sequence = 0;

    {
        std::lock_guard lock(m_mutex);
        sequence = m_nextSequence++;
        request.sequence = sequence;
        m_queue.push_back(std::move(request));
    }

    m_wake.notify_one();
    return sequence;
}

void LevelLoader::Work()
{
    for(;;)
    {
        LevelStageRequest request;

        {
            std::unique_lock lock(m_mutex);
            m_wake.wait(lock, [&] { return m_stop || !m_queue.empty(); });

            if(m_stop)
            {
                return;
            }

            request = std::move(m_queue.front());
            m_queue.pop_front();
        }

        // Outside the lock: plain buffers only.
        StagedLevel staged = StageLevel(request);

        {
            std::lock_guard lock(m_mutex);

            if(staged.sequence > m_canceledBelow && staged.sequence >= m_nextHandOut && !m_canceled.contains(staged.sequence))
            {
                m_done.emplace(staged.sequence, std::move(staged));
            }
        }
    }
}

void LevelLoader::Poll(std::vector<StagedLevel>& completed)
{
    if(m_mode == Mode::Deterministic)
    {
        // One stage per call, the oldest first, on this thread.
        std::optional<LevelStageRequest> request;

        {
            std::lock_guard lock(m_mutex);

            if(!m_queue.empty())
            {
                request = std::move(m_queue.front());
                m_queue.pop_front();
            }
        }

        if(request)
        {
            StagedLevel staged = StageLevel(*request);
            std::lock_guard lock(m_mutex);
            m_done.emplace(staged.sequence, std::move(staged));
        }
    }

    std::lock_guard lock(m_mutex);

    // In request order only: a later completion waits for every earlier one.
    for(auto next = m_done.find(m_nextHandOut); next != m_done.end() || m_canceled.contains(m_nextHandOut);
        next = m_done.find(m_nextHandOut))
    {
        if(next == m_done.end())
        {
            m_canceled.erase(m_nextHandOut++);
            continue;
        }

        completed.push_back(std::move(next->second));
        m_done.erase(next);
        ++m_nextHandOut;
    }
}

std::size_t LevelLoader::Outstanding() const
{
    std::lock_guard lock(m_mutex);
    return static_cast<std::size_t>(m_nextSequence - m_nextHandOut);
}

void LevelLoader::CancelAll()
{
    std::lock_guard lock(m_mutex);
    m_queue.clear();
    m_done.clear();
    m_canceled.clear();
    m_canceledBelow = m_nextSequence - 1;
    m_nextHandOut = m_nextSequence;
}

void LevelLoader::Cancel(std::uint64_t sequence)
{
    std::lock_guard lock(m_mutex);

    if(sequence < m_nextHandOut || sequence >= m_nextSequence)
    {
        return;
    }

    std::erase_if(m_queue, [&](const LevelStageRequest& request) { return request.sequence == sequence; });
    m_done.erase(sequence);
    m_canceled.insert(sequence);
}

LevelManifest LevelManifest::FromObjects(std::span<const SceneObjectDocument> objects)
{
    LevelManifest manifest;

    for(const SceneObjectDocument& object : objects)
    {
        // The registry's MeshRenderer rule (an object with any mesh or material reference).
        if(!object.meshReference.empty() || !object.materialReference.empty() || !object.materialSlotBindings.empty())
        {
            if(!object.meshReference.empty())
            {
                ++manifest.meshes[object.meshReference];
            }

            if(!object.materialReference.empty())
            {
                ++manifest.materials[object.materialReference];
            }

            for(const auto& [slot, reference] : object.materialSlotBindings)
            {
                ++manifest.materials[reference];
            }
        }

        if(object.script && !object.script->scriptReference.empty())
        {
            ++manifest.scripts[object.script->scriptReference];
        }
    }

    return manifest;
}

void LevelManifest::AddTo(std::map<std::string, std::uint32_t>& aggregate) const
{
    for(const auto* counts : {&meshes, &materials, &scripts})
    {
        for(const auto& [reference, count] : *counts)
        {
            aggregate[reference] += count;
        }
    }
}

void LevelManifest::SubtractFrom(std::map<std::string, std::uint32_t>& aggregate) const
{
    for(const auto* counts : {&meshes, &materials, &scripts})
    {
        for(const auto& [reference, count] : *counts)
        {
            const auto found = aggregate.find(reference);

            if(found == aggregate.end())
            {
                continue;
            }

            found->second -= (std::min)(found->second, count);

            if(found->second == 0)
            {
                aggregate.erase(found);
            }
        }
    }
}
