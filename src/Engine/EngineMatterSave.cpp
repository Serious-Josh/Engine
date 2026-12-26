#include "Engine/Engine.h"

#include "Core/Log.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>

// Matter MP6 (build/matter design 12.2): Save State. Volumes are Session by default: their particles live for the session and a
// loaded game starts them empty. A volume whose Save option is on keeps its live particles in saved games: the renderer reads them back
// (a few frames after the save asks; MatterSystem::RequestSaveCapture) and a loaded game puts them back through restore spawns once
// their volume runs. Deposits are not particles: they persist through the accumulation's own saving.
//
// The section (SaveGames::Data::matter), little-endian: "MTR1", version 1, the substance references (count, then length and bytes
// each), the volumes (count; each its key, particle count and particles: position 3, velocity 3, radius, mass, temperature, age, aux
// as floats, then multiplicity, flags, seed, slide normal and the reference index as u32).

namespace
{
    constexpr char SectionMagic[4] = {'M', 'T', 'R', '1'};
    constexpr std::uint32_t SectionVersion = 1;
    constexpr std::size_t ParticleBytes = 16 * 4;
    // Frames a load waits for its substances before it goes on without them.
    constexpr std::uint32_t RestoreWaitFrames = 600;

    void Put(std::vector<std::byte>& bytes, const void* data, std::size_t size)
    {
        const auto* first = static_cast<const std::byte*>(data);
        bytes.insert(bytes.end(), first, first + size);
    }

    template<typename T>
    void Put(std::vector<std::byte>& bytes, T value)
    {
        Put(bytes, &value, sizeof(value));
    }

    struct Reader
    {
        const std::vector<std::byte>& bytes;
        std::size_t position = 0;

        bool Take(void* data, std::size_t size)
        {
            if(size > bytes.size() - position)
            {
                return false;
            }

            std::memcpy(data, bytes.data() + position, size);
            position += size;
            return true;
        }

        template<typename T>
        bool Take(T& value)
        {
            return Take(&value, sizeof(value));
        }
    };
}

bool Engine::BeginMatterSave()
{
    if(!MatterSystem::EnabledByEnvironment() || m_matterSaveKeys.empty())
    {
        return false;
    }

    m_renderer.RequestMatterSave(m_matterSaveKeys);
    return true;
}

bool Engine::TakeMatterSave(const FileSceneRuntime& runtime, std::vector<std::byte>& bytes)
{
    std::vector<MatterSavedVolume> volumes;

    if(!m_renderer.TakeMatterSave(volumes))
    {
        return false;
    }

    bytes.clear();
    std::vector<std::string> references;
    std::map<std::uint32_t, std::uint32_t> referenceByRow;
    std::size_t kept = 0;

    for(MatterSavedVolume& volume : volumes)
    {
        // Particles of rows with no substance asset (glint motes, Engine's weather rows) are not kept.
        std::erase_if(volume.particles, [&](MatterSavedParticle& particle)
        {
            auto found = referenceByRow.find(particle.substance);

            if(found == referenceByRow.end())
            {
                const std::string reference = runtime.MatterSubstanceReference(particle.substance);
                found = referenceByRow.emplace(particle.substance, reference.empty() ? UINT32_MAX :
                    static_cast<std::uint32_t>(references.size())).first;

                if(!reference.empty())
                {
                    references.push_back(reference);
                }
            }

            particle.substance = found->second;
            return found->second == UINT32_MAX;
        });
        kept += volume.particles.size();
    }

    Put(bytes, SectionMagic, sizeof(SectionMagic));
    Put(bytes, SectionVersion);
    Put(bytes, static_cast<std::uint32_t>(references.size()));

    for(const std::string& reference : references)
    {
        Put(bytes, static_cast<std::uint32_t>(reference.size()));
        Put(bytes, reference.data(), reference.size());
    }

    Put(bytes, static_cast<std::uint32_t>(volumes.size()));

    for(const MatterSavedVolume& volume : volumes)
    {
        Put(bytes, volume.key);
        Put(bytes, static_cast<std::uint32_t>(volume.particles.size()));

        for(const MatterSavedParticle& particle : volume.particles)
        {
            const float floats[11] = {particle.position[0], particle.position[1], particle.position[2], particle.velocity[0],
                particle.velocity[1], particle.velocity[2], particle.radius, particle.mass, particle.temperature, particle.age, particle.aux};
            const std::uint32_t words[5] = {particle.multiplicity, particle.flags, particle.seed, particle.slideNormal, particle.substance};
            Put(bytes, floats, sizeof(floats));
            Put(bytes, words, sizeof(words));
        }
    }

    Log::Info("Matter: " + std::to_string(kept) + " particle(s) of " + std::to_string(volumes.size()) + " volume(s) saved.");
    return true;
}

void Engine::LoadMatterSave(const std::vector<std::byte>& bytes)
{
    m_matterRestore.reset();

    if(bytes.empty() || !MatterSystem::EnabledByEnvironment())
    {
        return;
    }

    Reader reader{bytes};
    MatterRestoreState state;
    char magic[4] = {};
    std::uint32_t version = 0;
    std::uint32_t referenceCount = 0;
    bool valid = reader.Take(magic, sizeof(magic)) && std::memcmp(magic, SectionMagic, sizeof(magic)) == 0 && reader.Take(version) &&
        version == SectionVersion && reader.Take(referenceCount) && referenceCount <= 256;

    for(std::uint32_t index = 0; valid && index < referenceCount; ++index)
    {
        std::uint32_t length = 0;
        valid = reader.Take(length) && length <= 1024;
        std::string reference(valid ? length : 0, '\0');
        valid = valid && reader.Take(reference.data(), length);
        state.references.push_back(std::move(reference));
    }

    std::uint32_t volumeCount = 0;
    valid = valid && reader.Take(volumeCount) && volumeCount <= MatterGpu::MaximumVolumes;

    for(std::uint32_t index = 0; valid && index < volumeCount; ++index)
    {
        MatterSavedVolume volume;
        std::uint32_t count = 0;
        valid = reader.Take(volume.key) && reader.Take(count) && count <= MatterGpu::MaximumPoolCapacity &&
            std::size_t(count) * ParticleBytes <= bytes.size() - reader.position;
        volume.particles.resize(valid ? count : 0);

        for(MatterSavedParticle& particle : volume.particles)
        {
            float floats[11] = {};
            std::uint32_t words[5] = {};
            reader.Take(floats, sizeof(floats));
            reader.Take(words, sizeof(words));
            std::copy(floats, floats + 3, particle.position);
            std::copy(floats + 3, floats + 6, particle.velocity);
            particle.radius = floats[6];
            particle.mass = floats[7];
            particle.temperature = floats[8];
            particle.age = floats[9];
            particle.aux = floats[10];
            particle.multiplicity = words[0];
            particle.flags = words[1];
            particle.seed = words[2];
            particle.slideNormal = words[3];
            particle.substance = words[4];
        }

        std::erase_if(volume.particles, [&](const MatterSavedParticle& particle)
        {
            return particle.substance >= state.references.size() || !std::isfinite(particle.position[0]) ||
                !std::isfinite(particle.position[1]) || !std::isfinite(particle.position[2]) || !(particle.radius > 0.0f);
        });
        state.volumes.push_back(std::move(volume));
    }

    if(!valid || reader.position != bytes.size())
    {
        Log::Warning("Matter: the saved game's particles cannot be read; its volumes start empty.");
        return;
    }

    m_matterRestore = std::move(state);
}

void Engine::ApplyMatterRestore(const FileSceneRuntime* runtime)
{
    if(!m_matterRestore || !runtime)
    {
        return;
    }

    // Each reference to its row once the captures have loaded every one (or the wait is over: the rest go without theirs).
    std::vector<std::uint32_t> rows(m_matterRestore->references.size(), UINT32_MAX);
    bool all = true;

    for(std::size_t index = 0; index < rows.size(); ++index)
    {
        const std::optional<std::uint32_t> row = runtime->MatterSubstanceRowOf(m_matterRestore->references[index]);
        rows[index] = row.value_or(UINT32_MAX);
        all = all && row.has_value();
    }

    if(!all && ++m_matterRestore->frames < RestoreWaitFrames)
    {
        return;
    }

    std::size_t restored = 0;

    for(MatterSavedVolume& volume : m_matterRestore->volumes)
    {
        std::erase_if(volume.particles, [&](MatterSavedParticle& particle)
        {
            particle.substance = rows[particle.substance];
            return particle.substance == UINT32_MAX;
        });
        restored += volume.particles.size();
    }

    Log::Info("Matter: " + std::to_string(restored) + " saved particle(s) go back into " + std::to_string(m_matterRestore->volumes.size()) +
        " volume(s).");
    m_renderer.QueueMatterRestore(std::move(m_matterRestore->volumes));
    m_matterRestore.reset();
}
