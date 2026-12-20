#pragma once
// Material table slot bookkeeping (memory expansion phase C, streaming phase 1 p1-01). CPU only, no D3D12.
//
// A retired slot joins the free list only after every frame recorded before its retirement has completed, so no frame in
// flight reads the next occupant's record through an index it had for the old material. Each retirement and each reuse raises
// the slot's generation: a Material holding an older generation no longer names the slot.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

class MaterialSlotTable
{
public:
    enum class PlanStatus
    {
        Ready,
        // The table is full, but retired slots are waiting for their frames.
        Wait,
        Full
    };

    struct Slot
    {
        unsigned int index = 0;
        std::uint32_t generation = 0;
    };

    // Slots for a batch of new materials; nothing changes until Commit.
    struct Plan
    {
        PlanStatus status = PlanStatus::Full;
        // Free slots first, then appended ones in ascending order.
        std::vector<Slot> slots;
        std::size_t reused = 0;
        std::size_t appended = 0;
    };

    void Reset(std::size_t count)
    {
        m_generations.assign(count, 1u);
        m_free.clear();
        m_pending.clear();
    }

    std::size_t Size() const noexcept { return m_generations.size(); }
    std::size_t FreeCount() const noexcept { return m_free.size(); }
    std::size_t PendingCount() const noexcept { return m_pending.size(); }
    std::uint64_t RetiredTotal() const noexcept { return m_retired; }
    std::uint64_t ReusedTotal() const noexcept { return m_reused; }

    bool IsCurrent(unsigned int index, std::uint32_t generation) const noexcept
    {
        return index < m_generations.size() && m_generations[index] == generation;
    }

    std::uint32_t Generation(unsigned int index) const noexcept
    {
        return index < m_generations.size() ? m_generations[index] : 0;
    }

    Plan PlanSlots(std::size_t count, std::size_t limit) const
    {
        Plan plan;
        plan.reused = (std::min)(count, m_free.size());
        plan.appended = count - plan.reused;

        if(plan.appended > limit - (std::min)(limit, m_generations.size()))
        {
            plan.status = m_pending.empty() ? PlanStatus::Full : PlanStatus::Wait;
            return plan;
        }

        plan.slots.reserve(count);

        for(std::size_t index = 0; index < plan.reused; ++index)
        {
            const unsigned int slot = m_free[m_free.size() - 1 - index];
            plan.slots.push_back({slot, m_generations[slot] + 1});
        }

        for(std::size_t index = 0; index < plan.appended; ++index)
        {
            plan.slots.push_back({static_cast<unsigned int>(m_generations.size() + index), 1u});
        }

        plan.status = PlanStatus::Ready;
        return plan;
    }

    // Commit does not allocate after this.
    void Reserve(const Plan& plan)
    {
        m_generations.reserve(m_generations.size() + plan.appended);
    }

    // `plan` must be the last PlanSlots result, with no retirement or collection in between.
    void Commit(const Plan& plan)
    {
        for(std::size_t index = 0; index < plan.reused; ++index)
        {
            m_generations[plan.slots[index].index] = plan.slots[index].generation;
        }

        m_free.resize(m_free.size() - plan.reused);
        m_generations.resize(m_generations.size() + plan.appended, 1u);
        m_reused += plan.reused;
    }

    void Retire(unsigned int index)
    {
        m_pending.push_back({index});
        ++m_generations[index];
        ++m_retired;
    }

    // Once a frame: stamps new retirements with the last submitted frame and frees those whose frames have completed.
    void Collect(std::uint64_t lifetime, std::uint64_t lastSubmitted, std::uint64_t completed)
    {
        std::erase_if(m_pending, [&](Pending& slot)
        {
            if(!slot.stamped)
            {
                slot.stamped = true;
                slot.submissionLifetime = lifetime;
                slot.reusableAfterFence = lastSubmitted;
            }

            const bool reusable = slot.submissionLifetime != lifetime ||
                (completed != UINT64_MAX && completed >= slot.reusableAfterFence);

            if(reusable)
            {
                m_free.push_back(slot.index);
            }

            return reusable;
        });
    }

private:
    struct Pending
    {
        unsigned int index = 0;
        bool stamped = false;
        std::uint64_t submissionLifetime = 0;
        std::uint64_t reusableAfterFence = 0;
    };

    std::vector<std::uint32_t> m_generations;
    std::vector<unsigned int> m_free;
    std::vector<Pending> m_pending;
    std::uint64_t m_retired = 0;
    std::uint64_t m_reused = 0;
};
