#pragma once

#include "assets/ProjectMissingAssetCleanup.h"

#include "imgui.h"

#include <optional>
#include <vector>

// Assets in any folder follow-up F2: the Asset Browser's "Clean up missing assets" confirmation. A modal listing every Missing
// record and stray .meta file with a tick box each (all ticked when it opens); nothing happens until "Clean up" is pressed,
// which hands back the ticked entries. Draw it every frame; it shows only while open.
class MissingAssetCleanupDialog
{
public:
    void Open(ProjectMissingAssetCleanup::Candidates candidates);
    bool IsOpen() const noexcept { return m_open || m_openRequested; }

    // `blocked` (pending edits, Play): the list shows but "Clean up" is disabled. Returns the ticked entries on the press.
    std::optional<ProjectMissingAssetCleanup::Request> Draw(bool blocked);

    // Tests: screen centres from the last frame of the "Clean up" button and of each row's tick box (Missing records first,
    // then stray .meta files, in list order).
    struct Layout
    {
        ImVec2 confirm{};
        std::vector<ImVec2> rows;
    };
    const Layout& GetLayout() const noexcept { return m_layout; }

private:
    ProjectMissingAssetCleanup::Candidates m_candidates;
    // One per row, Missing records first.
    std::vector<bool> m_ticked;
    bool m_open = false;
    bool m_openRequested = false;
    Layout m_layout;
};
