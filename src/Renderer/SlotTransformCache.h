#pragma once

#include "Renderer/RenderSlotView.h"

#include <cstring>
#include <vector>

// Each slot's presented model and its normal matrix, kept between frames: several passes read every slot's each frame, and
// composing one takes trigonometry. A slot is recomposed when the transform it presents differs, so nothing marks it dirty.
// The results are exactly RenderSlotView::GetPresentationTransform's. Render thread only.
class SlotTransformCache
{
    public:
    struct Matrices
    {
        Matrix4 model;
        // The inverse transpose of the model.
        Matrix4 normalMatrix;
    };

    // Valid until a call for a slot beyond the ones seen so far.
    const Matrices& Get(const RenderSlotView& slots, RenderObjectID slot)
    {
        if(slot >= m_entries.size())
        {
            m_entries.resize(slots.Count() > slot ? slots.Count() : slot + 1);
        }

        Entry& entry = m_entries[slot];
        const Transform* const local = slots.GetPresentedLocal(slot);

        if(local)
        {
            if(!entry.hasLocal || !Same(entry.local, *local))
            {
                entry.hasLocal = true;
                entry.local = *local;
                SetModel(entry, local->GetModelMatrix());
            }

            return entry.matrices;
        }

        const Matrix4 model = slots.GetPresentationModel(slot);

        if(entry.hasLocal || !entry.filled || std::memcmp(entry.matrices.model.m, model.m, sizeof(model.m)) != 0)
        {
            entry.hasLocal = false;
            SetModel(entry, model);
        }

        return entry.matrices;
    }

    // The presented model at the last frame boundary.
    Matrix4 GetPrevious(const RenderSlotView& slots, RenderObjectID slot)
    {
        const Transform* const local = slots.GetPresentedLocal(slot);
        const Transform* const previous = slots.GetPreviousPresentedLocal(slot);

        if(local && previous && Same(*local, *previous))
        {
            return Get(slots, slot).model;
        }

        return slots.GetPresentationTransform(slot).previousModel;
    }

    private:
    struct Entry
    {
        Transform local;
        Matrices matrices;
        bool hasLocal = false;
        bool filled = false;
    };

    static bool Same(const Transform& left, const Transform& right) noexcept
    {
        static_assert(sizeof(Transform) == 9 * sizeof(float));
        return std::memcmp(&left, &right, sizeof(Transform)) == 0;
    }

    static void SetModel(Entry& entry, const Matrix4& model)
    {
        entry.matrices.model = model;
        entry.matrices.normalMatrix = model.Inverse().Transpose();
        entry.filled = true;
    }

    std::vector<Entry> m_entries;
};
