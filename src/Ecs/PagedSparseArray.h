#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

// ECS phase 1: entity index -> dense slot.
//
// The index range is split into fixed pages that are allocated on first use, so memory follows the index ranges a pool
// actually uses rather than the highest index alive in the registry. Each page counts its occupied entries; EndFrame
// releases pages that became empty (never during a frame, so a page cannot be freed and re-allocated repeatedly by
// add/remove pairs within one frame).
namespace Ecs
{
    class PagedSparseArray
    {
        public:
        static constexpr std::uint32_t InvalidSlot = UINT32_MAX;
        static constexpr std::uint32_t PageShift = 12;
        static constexpr std::uint32_t PageEntries = 1u << PageShift;

        std::uint32_t Find(std::uint32_t index) const noexcept
        {
            const std::size_t pageIndex = index >> PageShift;

            if(pageIndex >= m_pages.size() || !m_pages[pageIndex])
            {
                return InvalidSlot;
            }

            return m_pages[pageIndex]->slots[index & (PageEntries - 1)];
        }

        // Allocates the page holding `index` if it does not exist yet. Afterwards Set/Clear on that index cannot fail.
        void EnsurePage(std::uint32_t index)
        {
            const std::size_t pageIndex = index >> PageShift;

            if(pageIndex >= m_pages.size())
            {
                m_pages.resize(pageIndex + 1);
            }

            if(!m_pages[pageIndex])
            {
                m_pages[pageIndex] = std::make_unique<Page>();
                m_pages[pageIndex]->slots.fill(InvalidSlot);
                ++m_allocatedPages;
            }
        }

        // Requires EnsurePage(index). Assigns a slot to an unoccupied index, or moves an occupied index to a new slot.
        void Set(std::uint32_t index, std::uint32_t slot) noexcept
        {
            Page& page = *m_pages[index >> PageShift];
            std::uint32_t& entry = page.slots[index & (PageEntries - 1)];

            if(entry == InvalidSlot)
            {
                ++page.occupied;
            }

            entry = slot;
        }

        // Requires an occupied index.
        void Clear(std::uint32_t index) noexcept
        {
            Page& page = *m_pages[index >> PageShift];
            page.slots[index & (PageEntries - 1)] = InvalidSlot;
            --page.occupied;
        }

        // Frame boundary only: frees pages with no occupied entry and trailing empty page pointers.
        void ReleaseEmptyPages() noexcept
        {
            for(std::unique_ptr<Page>& page : m_pages)
            {
                if(page && page->occupied == 0)
                {
                    page.reset();
                    --m_allocatedPages;
                }
            }

            while(!m_pages.empty() && !m_pages.back())
            {
                m_pages.pop_back();
            }

            if(m_pages.empty())
            {
                // Return the page table itself so an emptied pool reports zero bytes.
                std::vector<std::unique_ptr<Page>>().swap(m_pages);
            }
        }

        std::size_t MemoryBytes() const noexcept
        {
            return m_pages.capacity() * sizeof(std::unique_ptr<Page>) + m_allocatedPages * sizeof(Page);
        }

        private:
        struct Page
        {
            std::array<std::uint32_t, PageEntries> slots;
            std::uint32_t occupied = 0;
        };

        std::vector<std::unique_ptr<Page>> m_pages;
        std::size_t m_allocatedPages = 0;
    };
}
