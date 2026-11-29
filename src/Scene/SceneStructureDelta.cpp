#include "Scene/SceneStructureDelta.h"

#include "Scene/SceneDocumentAdapter.h"

#include <algorithm>
#include <unordered_map>

namespace
{
    // Which common objects keep their relative order: a longest increasing run of their after positions, taken in before order.
    // Every other common object moved and is recorded as removed and added.
    std::vector<bool> StayingObjects(const std::vector<std::size_t>& afterPositions)
    {
        std::vector<std::size_t> tails;
        std::vector<std::size_t> tailIndex;
        std::vector<std::size_t> previous(afterPositions.size(), afterPositions.size());

        for(std::size_t index = 0; index < afterPositions.size(); ++index)
        {
            const auto slot = static_cast<std::size_t>(
                std::lower_bound(tails.begin(), tails.end(), afterPositions[index]) - tails.begin());

            if(slot == tails.size())
            {
                tails.push_back(afterPositions[index]);
                tailIndex.push_back(index);
            }
            else
            {
                tails[slot] = afterPositions[index];
                tailIndex[slot] = index;
            }

            previous[index] = slot > 0 ? tailIndex[slot - 1] : afterPositions.size();
        }

        std::vector<bool> staying(afterPositions.size(), false);

        for(std::size_t index = tailIndex.empty() ? afterPositions.size() : tailIndex.back(); index < afterPositions.size();
            index = previous[index])
        {
            staying[index] = true;
        }

        return staying;
    }

    std::size_t TextBytes(const std::string& text)
    {
        return text.capacity() + 1;
    }

    std::size_t ObjectBytes(const SceneObjectDocument& object)
    {
        // Inline component values are covered by sizeof(SceneObjectDocument); strings and maps are added.
        std::size_t bytes = TextBytes(object.id) + TextBytes(object.name) + TextBytes(object.parentID) +
            TextBytes(object.meshReference) + TextBytes(object.materialReference);

        for(const auto& [slot, reference] : object.materialSlotBindings)
        {
            bytes += sizeof(std::pair<const std::string, std::string>) + 4 * sizeof(void*) + TextBytes(slot) + TextBytes(reference);
        }

        if(object.script)
        {
            bytes += TextBytes(object.script->scriptReference) + TextBytes(object.script->className);
        }

        if(object.audioSource)
        {
            bytes += TextBytes(object.audioSource->eventGuid) + TextBytes(object.audioSource->eventPath);
        }

        if(object.acoustics)
        {
            for(const auto& [key, reference] : object.acoustics->submeshMaterials)
            {
                bytes += key.capacity() + reference.capacity() + 64;
            }
        }

        if(object.probeVolume)
        {
            bytes += object.probeVolume->manualProbes.capacity() * sizeof(object.probeVolume->manualProbes[0]) +
                TextBytes(object.probeVolume->probeBatch) + TextBytes(object.probeVolume->bakedReflections) +
                TextBytes(object.probeVolume->bakedPathing);
        }

        return bytes;
    }
}

bool MakeSceneStructureDelta(const SceneDocument& before, const SceneDocument& after, SceneStructureDelta& delta,
    std::string& error)
{
    if(!SceneDocumentHeadersEqual(before, after))
    {
        error = "A structural edit changed scene settings outside its objects.";
        return false;
    }

    SceneStructureDelta built;
    built.beforeCount = before.objects.size();
    built.afterCount = after.objects.size();

    std::unordered_map<std::string_view, std::size_t> afterIndex;
    afterIndex.reserve(after.objects.size());

    for(std::size_t index = 0; index < after.objects.size(); ++index)
    {
        afterIndex.emplace(after.objects[index].id, index);
    }

    // 1. The objects both documents hold, in before order, and which of them keep their place.
    std::vector<std::size_t> commonBefore;
    std::vector<std::size_t> commonAfter;

    for(std::size_t index = 0; index < before.objects.size(); ++index)
    {
        const auto found = afterIndex.find(before.objects[index].id);

        if(found != afterIndex.end())
        {
            commonBefore.push_back(index);
            commonAfter.push_back(found->second);
        }
    }

    const std::vector<bool> staying = StayingObjects(commonAfter);
    std::vector<bool> beforeStays(before.objects.size(), false);
    std::vector<bool> afterStays(after.objects.size(), false);

    for(std::size_t common = 0; common < commonBefore.size(); ++common)
    {
        if(!staying[common])
        {
            continue;
        }

        beforeStays[commonBefore[common]] = true;
        afterStays[commonAfter[common]] = true;
        const SceneObjectDocument& previous = before.objects[commonBefore[common]];
        const SceneObjectDocument& next = after.objects[commonAfter[common]];

        if(!SceneObjectDocumentsEqual(previous, next) || previous.parentIsLevelNode != next.parentIsLevelNode)
        {
            built.changed.push_back({previous, next});
        }
    }

    // 2. Everything else is removed from before and added to after.
    for(std::size_t index = 0; index < before.objects.size(); ++index)
    {
        if(!beforeStays[index])
        {
            built.removed.push_back({index, before.objects[index]});
        }
    }

    for(std::size_t index = 0; index < after.objects.size(); ++index)
    {
        if(!afterStays[index])
        {
            built.added.push_back({index, after.objects[index]});
        }
    }

    delta = std::move(built);
    return true;
}

bool ApplySceneStructureDelta(const SceneDocument& current, const SceneStructureDelta& delta, bool forward,
    SceneDocument& result, std::string& error)
{
    const auto& leaving = forward ? delta.removed : delta.added;
    const auto& arriving = forward ? delta.added : delta.removed;
    const std::size_t fromCount = forward ? delta.beforeCount : delta.afterCount;
    const std::size_t toCount = forward ? delta.afterCount : delta.beforeCount;
    const auto mismatch = [&]
    {
        error = "The scene no longer matches this hierarchy edit; history preserved.";
        return false;
    };

    if(current.objects.size() != fromCount)
    {
        return mismatch();
    }

    // 1. The objects that leave must be exactly where and what the edit recorded.
    std::vector<bool> leaves(current.objects.size(), false);

    for(const SceneStructureDelta::PlacedObject& placed : leaving)
    {
        if(placed.index >= current.objects.size() || !SceneObjectDocumentsEqual(current.objects[placed.index], placed.object))
        {
            return mismatch();
        }

        leaves[placed.index] = true;
    }

    // 2. The staying objects in their order, with the arriving ones inserted at their recorded positions.
    SceneDocument built = current;
    std::vector<SceneObjectDocument> source = std::move(built.objects);
    built.objects.clear();
    built.objects.reserve(toCount);
    std::size_t next = 0;
    auto arrival = arriving.begin();

    for(std::size_t position = 0; position < toCount; ++position)
    {
        if(arrival != arriving.end() && arrival->index == position)
        {
            built.objects.push_back(arrival->object);
            ++arrival;
            continue;
        }

        while(next < source.size() && leaves[next])
        {
            ++next;
        }

        if(next >= source.size())
        {
            return mismatch();
        }

        built.objects.push_back(std::move(source[next++]));
    }

    while(next < source.size() && leaves[next])
    {
        ++next;
    }

    if(arrival != arriving.end() || next != source.size())
    {
        return mismatch();
    }

    // 3. Objects changed in place: each must hold the side the edit left, and takes the other.
    if(!delta.changed.empty())
    {
        std::unordered_map<std::string_view, std::size_t> index;
        index.reserve(built.objects.size());

        for(std::size_t position = 0; position < built.objects.size(); ++position)
        {
            index.emplace(built.objects[position].id, position);
        }

        for(const SceneStructureDelta::ChangedObject& changed : delta.changed)
        {
            const SceneObjectDocument& expected = forward ? changed.before : changed.after;
            const SceneObjectDocument& replacement = forward ? changed.after : changed.before;
            const auto found = index.find(expected.id);

            if(found == index.end() || !SceneObjectDocumentsEqual(built.objects[found->second], expected))
            {
                return mismatch();
            }

            built.objects[found->second] = replacement;
        }
    }

    result = std::move(built);
    return true;
}

std::size_t SceneStructureDeltaPayloadBytes(const SceneStructureDelta& delta)
{
    std::size_t bytes = sizeof(SceneStructureDelta) +
        (delta.removed.capacity() + delta.added.capacity()) * sizeof(SceneStructureDelta::PlacedObject) +
        delta.changed.capacity() * sizeof(SceneStructureDelta::ChangedObject);

    for(const auto* placedList : {&delta.removed, &delta.added})
    {
        for(const SceneStructureDelta::PlacedObject& placed : *placedList)
        {
            bytes += ObjectBytes(placed.object);
        }
    }

    for(const SceneStructureDelta::ChangedObject& changed : delta.changed)
    {
        bytes += ObjectBytes(changed.before) + ObjectBytes(changed.after);
    }

    for(const auto& [duplicate, source] : delta.bindingSources)
    {
        bytes += sizeof(std::pair<const std::string, std::string>) + 4 * sizeof(void*) + TextBytes(duplicate) + TextBytes(source);
    }

    return bytes;
}
