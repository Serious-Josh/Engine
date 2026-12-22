#include "Scene/FileSceneRuntime.h"

#include "Renderer/RenderSlotView.h"

#include <algorithm>
#include <thread>

// Post processing: the scene's Post Volumes for the Engine's per-frame look evaluation (PostProcessSettings::BlendLook).
void FileSceneRuntime::CapturePostVolumes(std::vector<PostProcessSettings::VolumeInstance>& volumes) const
{
    volumes.clear();

    if(std::this_thread::get_id() != m_ownerThread)
    {
        return;
    }

    const RenderSlotView objects(m_scene);
    const MetadataValidationPass::Fingerprint storage = CaptureMetadataFingerprint();
    const std::uint64_t editRevision = m_fileScene.GetEditRevision();
    const std::uint64_t hierarchyRevision = m_scene.GetHierarchyRevision();
    const std::uint64_t structureRevision = m_scene.GetStructureRevision();

    if(!m_postVolumeCache || m_postVolumeCache->storage != storage || m_postVolumeCache->editRevision != editRevision ||
        m_postVolumeCache->hierarchyRevision != hierarchyRevision || m_postVolumeCache->structureRevision != structureRevision)
    {
        PostVolumeCache cache;
        cache.storage = storage;
        cache.editRevision = editRevision;
        cache.hierarchyRevision = hierarchyRevision;
        cache.structureRevision = structureRevision;
        const auto& mapping = m_objectMapping.idToRuntimeIndex;

        ForEachAuthored(&SceneObjectDocument::postVolume, "post volume capture",
            [&](const std::string& objectID, const PostVolumeComponent& volume)
        {
            const auto found = mapping.find(objectID);

            if(volume.enabled && volume.weight > 0.0f && found != mapping.end())
            {
                cache.volumes.emplace_back(found->second, volume);
            }

            return true;
        });

        m_postVolumeCache = std::move(cache);
    }

    volumes.reserve(m_postVolumeCache->volumes.size());

    for(const auto& [slot, volume] : m_postVolumeCache->volumes)
    {
        if(slot >= objects.Count())
        {
            continue;
        }

        PostProcessSettings::VolumeInstance instance;
        instance.volume = volume;
        instance.worldFromObject = objects.GetPresentationModel(slot);
        instance.objectFromWorld = instance.worldFromObject.Inverse();
        volumes.push_back(std::move(instance));
    }
}

const std::vector<std::uint32_t>& FileSceneRuntime::CaptureMotionBlurExclusions() const
{
    static const std::vector<std::uint32_t> none;

    if(std::this_thread::get_id() != m_ownerThread)
    {
        return none;
    }

    const MetadataValidationPass::Fingerprint storage = CaptureMetadataFingerprint();
    const std::uint64_t editRevision = m_fileScene.GetEditRevision();
    const std::uint64_t structureRevision = m_scene.GetStructureRevision();

    if(!m_motionBlurExclusionCache || m_motionBlurExclusionCache->storage != storage ||
        m_motionBlurExclusionCache->editRevision != editRevision || m_motionBlurExclusionCache->structureRevision != structureRevision)
    {
        MotionBlurExclusionCache cache;
        cache.storage = storage;
        cache.editRevision = editRevision;
        cache.structureRevision = structureRevision;
        const auto& mapping = m_objectMapping.idToRuntimeIndex;

        ForEachAuthored(&SceneObjectDocument::renderOptions, "render options capture",
            [&](const std::string& objectID, const RenderOptionsComponent& options)
        {
            const auto found = mapping.find(objectID);

            if(!options.motionBlur && found != mapping.end())
            {
                cache.slots.push_back(static_cast<std::uint32_t>(found->second));
            }

            return true;
        });

        std::sort(cache.slots.begin(), cache.slots.end());
        m_motionBlurExclusionCache = std::move(cache);
    }

    return m_motionBlurExclusionCache->slots;
}
