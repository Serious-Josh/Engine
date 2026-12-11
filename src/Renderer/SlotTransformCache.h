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
            if(!entry.hasLocal || entry.swayed || !Same(entry.local, *local))
            {
                entry.hasLocal = true;
                entry.swayed = false;
                entry.local = *local;
                SetModel(entry, local->GetModelMatrix());
            }

            return entry.matrices;
        }

        // Foliage wind: a swaying slot's local and sway (as GetPresentationModel composes them), kept while both are the same.
        if(const Transform* const swayedLocal = slots.GetSwayedLocal(slot))
        {
            const Matrix4* const sway = slots.GetCurrentWindSway(slot);
            const Matrix4& wanted = sway ? *sway : Identity();

            if(!entry.swayed || !Same(entry.local, *swayedLocal) ||
                std::memcmp(entry.sway.m, wanted.m, sizeof(wanted.m)) != 0 || entry.hasSway != (sway != nullptr))
            {
                entry.hasLocal = false;
                entry.swayed = true;
                entry.hasSway = sway != nullptr;
                entry.local = *swayedLocal;
                entry.sway = wanted;
                const Matrix4 model = swayedLocal->GetModelMatrix();
                SetModel(entry, sway ? *sway * model : model);
            }

            return entry.matrices;
        }

        const Matrix4 model = slots.GetPresentationModel(slot);

        if(entry.hasLocal || entry.swayed || !entry.filled ||
            std::memcmp(entry.matrices.model.m, model.m, sizeof(model.m)) != 0)
        {
            entry.hasLocal = false;
            entry.swayed = false;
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

        // Foliage wind: a swaying slot's previous local and sway (as GetPresentationTransform composes them), kept while both
        // are the same.
        if(const Transform* const swayedPrevious = slots.GetPreviousSwayedLocal(slot))
        {
            if(slot >= m_entries.size())
            {
                m_entries.resize(slots.Count() > slot ? slots.Count() : slot + 1);
            }

            Entry& entry = m_entries[slot];
            const Matrix4* const sway = slots.GetPreviousWindSway(slot);
            const Matrix4& wanted = sway ? *sway : Identity();

            if(!entry.previousFilled || !Same(entry.previousLocal, *swayedPrevious) ||
                std::memcmp(entry.previousSway.m, wanted.m, sizeof(wanted.m)) != 0 || entry.hasPreviousSway != (sway != nullptr))
            {
                entry.previousFilled = true;
                entry.hasPreviousSway = sway != nullptr;
                entry.previousLocal = *swayedPrevious;
                entry.previousSway = wanted;
                const Matrix4 model = swayedPrevious->GetModelMatrix();
                entry.previousModel = sway ? *sway * model : model;
            }

            return entry.previousModel;
        }

        return slots.GetPresentationTransform(slot).previousModel;
    }

    private:
    struct Entry
    {
        Transform local;
        Matrices matrices;
        // Foliage wind: the sway composed with `local` (swayed: a swaying slot's entry; hasSway: a current sway).
        Matrix4 sway;
        bool hasLocal = false;
        bool swayed = false;
        bool hasSway = false;
        bool filled = false;
        // Foliage wind: a swaying slot's previous model, from previousLocal and previousSway (GetPrevious).
        Transform previousLocal;
        Matrix4 previousSway;
        Matrix4 previousModel;
        bool hasPreviousSway = false;
        bool previousFilled = false;
    };

    static const Matrix4& Identity() noexcept
    {
        static const Matrix4 identity = Matrix4::Identity();
        return identity;
    }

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
