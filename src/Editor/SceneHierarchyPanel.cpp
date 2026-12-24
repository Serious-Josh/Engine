#include "SceneHierarchyPanel.h"

#include "Scene/SceneEcsShadow.h"

#include <algorithm>
#include <thread>
#include <utility>
#include <cstring>
#include <limits>

namespace
{
    bool ReadHierarchyPayload(const ImGuiPayload* payload, const HierarchyDragIdentity& identity,
        std::string& objectID)
    {
        if(!payload || !payload->IsDataType(HierarchyDragPayloadType) ||
            payload->DataSize < static_cast<int>(sizeof(HierarchyDragPayload)))
        {
            return false;
        }

        HierarchyDragPayload header;
        std::memcpy(&header, payload->Data, sizeof(header));

        if(header.version != 2 || header.identity != identity || identity.sessionEpoch == 0 ||
            header.objectIDBytes < 2 || sizeof(header) + header.objectIDBytes != static_cast<size_t>(payload->DataSize))
        {
            return false;
        }

        const auto* text = static_cast<const char*>(payload->Data) + sizeof(header);

        if(text[header.objectIDBytes - 1] != '\0' || std::memchr(text, '\0', header.objectIDBytes - 1))
        {
            return false;
        }

        objectID.assign(text, header.objectIDBytes - 1);
        return true;
    }

    void DrawObjectIcon(ImDrawList& draw, ImVec2 origin, float size)
    {
        const ImVec2 top(origin.x + size * 0.5f, origin.y);
        const ImVec2 left(origin.x, origin.y + size * 0.3f);
        const ImVec2 right(origin.x + size, left.y);
        const ImVec2 center(top.x, origin.y + size * 0.6f);
        const ImVec2 bottom(top.x, origin.y + size);
        const ImU32 color = ImGui::GetColorU32(ImGuiCol_TextDisabled);

        draw.AddLine(top, left, color);
        draw.AddLine(top, right, color);
        draw.AddLine(left, center, color);
        draw.AddLine(right, center, color);
        draw.AddLine(center, bottom, color);
        draw.AddLine(left, ImVec2(left.x, origin.y + size * 0.7f), color);
        draw.AddLine(right, ImVec2(right.x, origin.y + size * 0.7f), color);
        draw.AddLine(ImVec2(left.x, origin.y + size * 0.7f), bottom, color);
        draw.AddLine(ImVec2(right.x, origin.y + size * 0.7f), bottom, color);
    }
}

std::optional<HierarchyReorderRequest> SceneHierarchyPanel::TakeReorderRequest()
{
    return std::exchange(m_reorderRequest, std::nullopt);
}

std::optional<HierarchyDropRequest> SceneHierarchyPanel::TakeDropRequest()
{
    return std::exchange(m_dropRequest, std::nullopt);
}

void SceneHierarchyPanel::UpdateTree(const SceneHierarchySnapshot& snapshot, std::uint64_t epoch, std::uint64_t sceneIdentity)
{
    if(epoch != m_expansionEpoch || (epoch == 0 && sceneIdentity != m_expansionScene))
    {
        m_collapsed.clear();
        m_observedSelectionID.clear();
        m_pendingRevealID.clear();
        m_treeSnapshot.entries.clear();
        m_expansionEpoch = epoch;
        m_expansionScene = sceneIdentity;
        m_dropStatus.clear();
        m_rowsDirty = true;
        m_treeGeneration = 0;
    }

    // The tree was built from, or compared with, this exact snapshot.
    if(m_snapshotGeneration != 0 && m_snapshotGeneration == m_treeGeneration && m_tree->objectIDs.size() == snapshot.entries.size())
    {
        if(m_rowsDirty)
        {
            m_rows = VisibleHierarchyRows(*m_tree, m_collapsed);
            m_rowsDirty = false;
        }

        return;
    }

    // ECS phase 6: the same runtime forest object is the same topology.
    const bool sameForest = snapshot.forest && snapshot.forest == m_tree;
    const bool sameTopology = sameForest || (!snapshot.forest && snapshot.entries.size() == m_treeSnapshot.entries.size() &&
        std::equal(snapshot.entries.begin(), snapshot.entries.end(), m_treeSnapshot.entries.begin(),
            [](const auto& left, const auto& right)
            {
                return left.objectID == right.objectID && left.parentID == right.parentID;
            }));

    if(!sameTopology || m_tree->objectIDs.size() != snapshot.entries.size())
    {
        std::string error;

        // ECS phase 6: the runtime's forest of the same entries when it has one (validated when the document was).
        const bool reused = snapshot.forest && snapshot.forest->objectIDs.size() == snapshot.entries.size();

        SceneHierarchy::Forest built;
        bool ready = reused;

        if(reused)
        {
            m_tree = snapshot.forest;
        }
        else if(BuildHierarchyTree(snapshot, built, error))
        {
            m_tree = std::make_shared<const SceneHierarchy::Forest>(std::move(built));
            ready = true;
        }

        if(!ready)
        {
            m_rows.clear();
            m_tree = std::make_shared<const SceneHierarchy::Forest>();
            m_pendingRevealID.clear();
            m_dropStatus = error;
            m_treeGeneration = 0;
            return;
        }

        // Only the fallback (a snapshot without a runtime forest) compares entries next time.
        if(!snapshot.forest)
        {
            m_treeSnapshot = snapshot;
        }
        else
        {
            m_treeSnapshot.entries.clear();
        }

        if(!m_collapsed.empty())
        {
            std::unordered_set<std::string_view> present(m_tree->objectIDs.begin(), m_tree->objectIDs.end());
            std::erase_if(m_collapsed, [&](const auto& id) { return !present.contains(id); });
        }
        m_rowsDirty = true;
    }

    m_treeGeneration = m_snapshotGeneration;

    if(m_rowsDirty)
    {
        m_rows = VisibleHierarchyRows(*m_tree, m_collapsed);
        m_rowsDirty = false;
    }
}

bool SceneHierarchyPanel::ApplySnapshotPatch(const SceneHierarchySnapshot& snapshot, std::uint64_t previousGeneration,
    std::uint64_t generation)
{
    const SceneHierarchySnapshot::Patch& patch = snapshot.lastPatch;
    const std::size_t before = snapshot.entries.size() + patch.removedPositions.size() - patch.insertedPositions.size();

    if(previousGeneration == 0 || m_treeGeneration != previousGeneration || m_rowsDirty || !snapshot.forest ||
        m_tree->objectIDs.size() != before || snapshot.forest->objectIDs.size() != snapshot.entries.size())
    {
        return false;
    }

    const auto& removed = patch.removedPositions;

    // ECS phase 8 (incremental reorder): one object moved (the same id removed at one position, inserted at another).
    if(removed.size() == 1 && patch.insertedPositions.size() == 1 && before == snapshot.entries.size() &&
        removed.front() < before && patch.insertedPositions.front() < snapshot.entries.size() &&
        m_tree->objectIDs[removed.front()] == snapshot.forest->objectIDs[patch.insertedPositions.front()])
    {
        return ApplyRootMovePatch(snapshot, removed.front(), patch.insertedPositions.front(), generation);
    }

    constexpr std::size_t gone = (std::numeric_limits<std::size_t>::max)();
    // Old position -> new position (gone for a removed one), in one pass: removals first, then insertions shift what follows.
    const auto& inserted = patch.insertedPositions;
    std::vector<std::size_t> remap(before);
    std::size_t* const next = remap.data();
    const std::size_t* const removedData = removed.data();
    std::size_t nextRemoved = 0;
    std::size_t kept = 0;
    std::size_t shifted = 0;

    for(std::size_t position = 0; position < before; ++position)
    {
        if(nextRemoved < removed.size() && removedData[nextRemoved] == position)
        {
            next[position] = gone;
            ++nextRemoved;
            continue;
        }

        while(shifted < inserted.size() && inserted[shifted] <= kept + shifted)
        {
            ++shifted;
        }

        next[position] = kept + shifted;
        ++kept;
    }

    std::vector<HierarchyTreeRow> rows(m_rows.size() + inserted.size());
    HierarchyTreeRow* const output = rows.data();
    const HierarchyTreeRow* const input = m_rows.data();
    std::size_t written = 0;

    for(std::size_t index = 0; index < m_rows.size(); ++index)
    {
        const std::size_t position = input[index].documentIndex < before ? next[input[index].documentIndex] : gone;

        if(position != gone)
        {
            output[written++] = {position, input[index].depth};
        }
    }

    rows.resize(written);

    // Inserted objects, each after its parent when that is inserted too. A root's row goes before the first root row that follows
    // it in document order (a root's subtree rows follow the root), or last. ECS phase 7 (7g-3): a child's row goes among its
    // parent's child rows in document order, when the parent's row is visible and expanded (children stay in document order).
    const SceneHierarchy::Forest& forest = *snapshot.forest;
    std::vector<std::uint8_t> isInserted(snapshot.entries.size(), 0);
    std::vector<std::uint8_t> placed(snapshot.entries.size(), 0);

    for(const std::size_t position : inserted)
    {
        if(position >= snapshot.entries.size())
        {
            return false;
        }

        isInserted[position] = 1;
    }

    for(std::size_t round = 0, remaining = inserted.size(); remaining > 0; ++round)
    {
        if(round > inserted.size())
        {
            return false;
        }

        for(const std::size_t position : inserted)
        {
            const auto parent = forest.parents[position];

            if(placed[position] || (parent && isInserted[*parent] && !placed[*parent]))
            {
                continue;
            }

            placed[position] = 1;
            --remaining;

            if(!parent)
            {
                auto at = rows.begin();

                while(at != rows.end() && !(at->depth == 0 && at->documentIndex > position))
                {
                    ++at;
                }

                rows.insert(at, HierarchyTreeRow{position, 0});
                continue;
            }

            const auto parentRow = std::find_if(rows.begin(), rows.end(),
                [&](const HierarchyTreeRow& row) { return row.documentIndex == *parent; });

            if(parentRow == rows.end() || m_collapsed.contains(forest.objectIDs[*parent]))
            {
                continue;
            }

            const std::size_t depth = parentRow->depth + 1;
            auto at = parentRow + 1;

            while(at != rows.end() && at->depth >= depth && !(at->depth == depth && at->documentIndex > position))
            {
                ++at;
            }

            rows.insert(at, HierarchyTreeRow{position, depth});
        }
    }

    if(!m_collapsed.empty())
    {
        for(const std::size_t position : removed)
        {
            m_collapsed.erase(m_tree->objectIDs[position]);
        }
    }

    AdoptPatchedRows(snapshot, std::move(rows), generation);
    return true;
}

bool SceneHierarchyPanel::ApplyRootMovePatch(const SceneHierarchySnapshot& snapshot, std::size_t from, std::size_t to,
    std::uint64_t generation)
{
    const SceneHierarchy::Forest& forest = *snapshot.forest;

    // A moved child's rows move among its parent's children: the tree is rebuilt then (rare: the Editor moves roots).
    if(forest.parents[to])
    {
        return false;
    }

    const auto remap = [&](std::size_t index) -> std::size_t
    {
        if(index == from)
        {
            return to;
        }

        if(from < to && index > from && index <= to)
        {
            return index - 1;
        }

        if(to < from && index >= to && index < from)
        {
            return index + 1;
        }

        return index;
    };

    // The moved root's row and its visible subtree rows (every row after it deeper than a root), then everything else.
    const auto root = std::find_if(m_rows.begin(), m_rows.end(), [&](const HierarchyTreeRow& row) { return row.documentIndex == from; });

    if(root == m_rows.end() || root->depth != 0)
    {
        return false;
    }

    auto end = root + 1;

    while(end != m_rows.end() && end->depth > 0)
    {
        ++end;
    }

    std::vector<HierarchyTreeRow> block(root, end);
    std::vector<HierarchyTreeRow> rows;
    rows.reserve(m_rows.size());
    rows.insert(rows.end(), m_rows.begin(), root);
    rows.insert(rows.end(), end, m_rows.end());

    for(HierarchyTreeRow& row : block)
    {
        row.documentIndex = remap(row.documentIndex);
    }

    for(HierarchyTreeRow& row : rows)
    {
        row.documentIndex = remap(row.documentIndex);
    }

    // The block goes before the first root row that follows it in document order, or last.
    auto at = rows.begin();

    while(at != rows.end() && !(at->depth == 0 && at->documentIndex > to))
    {
        ++at;
    }

    rows.insert(at, block.begin(), block.end());
    AdoptPatchedRows(snapshot, std::move(rows), generation);
    return true;
}

void SceneHierarchyPanel::AdoptPatchedRows(const SceneHierarchySnapshot& snapshot, std::vector<HierarchyTreeRow> rows,
    std::uint64_t generation)
{
    // The previous forest is usually the last copy of the pre-edit document's ids: it is freed off the Editor thread.
    std::shared_ptr<const SceneHierarchy::Forest> previous = std::exchange(m_tree, snapshot.forest);

    if(previous.use_count() == 1)
    {
        try
        {
            std::thread([released = std::move(previous)]() mutable { released.reset(); }).detach();
        }
        catch(...)
        {
        }
    }

    m_rows = std::move(rows);
    m_treeSnapshot.entries.clear();
    m_treeGeneration = generation;
    m_rowsDirty = false;

#ifndef NDEBUG
    // ECS phase 6 Debug compare: the patched rows equal a whole rebuild.
    if(SceneEcsShadow::CheckEnabled())
    {
        const auto rebuilt = VisibleHierarchyRows(*m_tree, m_collapsed);
        const bool same = rebuilt.size() == m_rows.size() && std::equal(rebuilt.begin(), rebuilt.end(), m_rows.begin(),
            [](const HierarchyTreeRow& left, const HierarchyTreeRow& right)
            {
                return left.documentIndex == right.documentIndex && left.depth == right.depth;
            });

        if(!same)
        {
            SceneEcsShadow::ReportFailure("SceneHierarchyPanel::ApplySnapshotPatch", "the patched rows differ from a rebuild");
            m_rows = rebuilt;
        }
    }
#endif
}

void SceneHierarchyPanel::ObserveSelection(const SceneHierarchySnapshot& snapshot,
    std::optional<size_t> selectedObject, std::uint64_t epoch, std::uint64_t sceneIdentity)
{
    UpdateTree(snapshot, epoch, sceneIdentity);
    std::string selectedID;
    const bool lookupCurrent = m_snapshotGeneration != 0 && m_selectionLookup.generation == m_snapshotGeneration &&
        m_selectionLookup.selectedObject == selectedObject && m_selectionLookup.epoch == epoch &&
        m_selectionLookup.sceneIdentity == sceneIdentity;

    if(lookupCurrent)
    {
        selectedID = m_selectionLookup.objectID;
    }
    else if(selectedObject)
    {
        for(const auto& entry : snapshot.entries)
        {
            if(entry.runtimeIndex == selectedObject)
            {
                selectedID = entry.objectID;
                break;
            }
        }
    }

    if(!lookupCurrent)
    {
        m_selectionLookup = {m_snapshotGeneration, selectedObject, epoch, sceneIdentity, selectedID};
    }

    if(selectedID != m_observedSelectionID)
    {
        m_observedSelectionID = selectedID;
        m_pendingRevealID = std::move(selectedID);
    }
}

void SceneHierarchyPanel::ExpandPendingSelection()
{
    if(m_pendingRevealID.empty())
    {
        return;
    }

    const auto selected = std::find(m_tree->objectIDs.begin(), m_tree->objectIDs.end(), m_pendingRevealID);

    if(selected == m_tree->objectIDs.end())
    {
        m_pendingRevealID.clear();
        return;
    }

    size_t index = static_cast<size_t>(selected - m_tree->objectIDs.begin());
    bool expanded = false;

    // Forests are validated; retain a bound and index checks for unexpected stale data.
    for(size_t visited = 0; visited < m_tree->parents.size(); ++visited)
    {
        if(index >= m_tree->parents.size() || !m_tree->parents[index])
        {
            break;
        }

        index = *m_tree->parents[index];

        if(index >= m_tree->objectIDs.size())
        {
            m_pendingRevealID.clear();
            return;
        }

        expanded = m_collapsed.erase(m_tree->objectIDs[index]) != 0 || expanded;
    }

    // ECS phase 6 (6f): the rows change only when an ancestor was collapsed.
    if(expanded || m_rowsDirty)
    {
        m_rows = VisibleHierarchyRows(*m_tree, m_collapsed);
        m_rowsDirty = false;
    }
}

void SceneHierarchyPanel::DrawDropInteraction(const SceneHierarchyEntry* entry,
    const HierarchyDragIdentity& identity, const DropValidator& validateDrop)
{
    const ImVec2 rowMin = ImGui::GetItemRectMin();
    const ImVec2 rowMax = ImGui::GetItemRectMax();

    if(entry && ImGui::BeginDragDropSource())
    {
        if(entry->objectID.size() < static_cast<size_t>((std::numeric_limits<int>::max)()) - sizeof(HierarchyDragPayload) - 1)
        {
            HierarchyDragPayload header;
            header.identity = identity;
            header.objectIDBytes = static_cast<std::uint32_t>(entry->objectID.size() + 1);
            m_dragBytes.resize(sizeof(header) + header.objectIDBytes);
            std::memcpy(m_dragBytes.data(), &header, sizeof(header));
            std::memcpy(m_dragBytes.data() + sizeof(header), entry->objectID.c_str(), header.objectIDBytes);
            ImGui::SetDragDropPayload(HierarchyDragPayloadType, m_dragBytes.data(), m_dragBytes.size(), ImGuiCond_Once);
            ImGui::TextUnformatted(entry->name.c_str());
            ImGui::TextUnformatted(ImGui::GetIO().KeyAlt ? "Keep Local" : "Keep World (Alt: Keep Local)");
        }

        ImGui::EndDragDropSource();
    }

    if(!ImGui::BeginDragDropTarget())
    {
        return;
    }

    std::string sourceID;

    if(!ReadHierarchyPayload(ImGui::GetDragDropPayload(), identity, sourceID))
    {
        ImGui::EndDragDropTarget();
        return;
    }

    HierarchyDropRequest request{identity, std::move(sourceID), entry ? entry->objectID : std::string{},
        entry ? HierarchyDropZone::Parent : HierarchyDropZone::Root, !ImGui::GetIO().KeyAlt};

    if(entry)
    {
        const float fraction = (ImGui::GetIO().MousePos.y - rowMin.y) / (rowMax.y - rowMin.y);
        request.zone = fraction < 0.25f ? HierarchyDropZone::Before :
            fraction > 0.75f ? HierarchyDropZone::After : HierarchyDropZone::Parent;
    }

    std::string error;
    const bool valid = validateDrop && validateDrop(request, error);
    const auto* payload = ImGui::AcceptDragDropPayload(HierarchyDragPayloadType,
        ImGuiDragDropFlags_AcceptBeforeDelivery | ImGuiDragDropFlags_AcceptNoDrawDefaultRect);

    if(payload)
    {
        const ImU32 color = valid ? ImGui::GetColorU32(ImGuiCol_DragDropTarget) : IM_COL32(235, 85, 75, 255);
        auto* draw = ImGui::GetWindowDrawList();

        if(request.zone == HierarchyDropZone::Before || request.zone == HierarchyDropZone::After)
        {
            const float y = request.zone == HierarchyDropZone::Before ? rowMin.y : rowMax.y;
            draw->AddLine(ImVec2(rowMin.x, y), ImVec2(rowMax.x, y), color, 3.0f);
        }
        else
        {
            draw->AddRect(rowMin, rowMax, color, 2.0f, 0, 2.0f);
        }

        ImGui::SetTooltip("%s%s", valid ? (request.keepWorld ? "Keep World" : "Keep Local") : error.c_str(),
            valid ? " - row center: parent; edges: order; Alt: Keep Local" : "");

        if(payload->IsDelivery())
        {
            m_dropStatus = valid ? std::string{} : error;

            if(valid)
            {
                m_dropRequest = std::move(request);
            }
        }
    }

    ImGui::EndDragDropTarget();
}

void SceneHierarchyPanel::AutoScrollDrag(const HierarchyDragIdentity& identity, float listTop)
{
    std::string sourceID;

    if(!ReadHierarchyPayload(ImGui::GetDragDropPayload(), identity, sourceID) ||
        !ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem))
    {
        return;
    }

    const float top = (std::max)(listTop, ImGui::GetWindowPos().y + ImGui::GetFrameHeight());
    const float bottom = ImGui::GetWindowPos().y + ImGui::GetWindowSize().y - ImGui::GetStyle().WindowPadding.y;
    const float mouseY = ImGui::GetIO().MousePos.y;
    const float edge = ImGui::GetFrameHeight();
    float direction = 0.0f;

    if(mouseY < top + edge)
    {
        direction = -1.0f;
    }
    else if(mouseY > bottom - edge)
    {
        direction = 1.0f;
    }

    ImGui::SetScrollY(ImGui::GetScrollY() + direction * 300.0f * ImGui::GetIO().DeltaTime);
}

void SceneHierarchyPanel::BeginRename(const std::string& objectID, const std::string& name)
{
    std::vector<char> buffer((std::max)(size_t{256}, name.size() + 1), '\0');
    std::copy(name.begin(), name.end(), buffer.begin());
    m_renameBuffer = std::move(buffer);
    m_renameObjectID = objectID;

    m_renameCommit.reset();
    m_focusRename = true;
}

void SceneHierarchyPanel::CancelRename()
{
    m_renameObjectID.clear();
    m_renameCommit.reset();
    m_focusRename = false;
}

std::optional<std::string> SceneHierarchyPanel::TakeRenameCommit()
{
    return std::exchange(m_renameCommit, std::nullopt);
}

int SceneHierarchyPanel::ResizeRenameBuffer(ImGuiInputTextCallbackData* data)
{
    auto& buffer = *static_cast<std::vector<char>*>(data->UserData);
    buffer.resize((std::max)(buffer.size() * 2, static_cast<size_t>(data->BufTextLen) + 1));
    data->Buf = buffer.data();
    return 0;
}

std::optional<std::string> SceneHierarchyPanel::TakeContextRequest()
{
    return std::exchange(m_contextRequest, std::nullopt);
}

void SceneHierarchyPanel::DrawRenameInput()
{
    const bool focusRequested = m_focusRename;

    if(focusRequested)
    {
        ImGui::SetKeyboardFocusHere();
        m_focusRename = false;
    }

    ImGui::SetNextItemWidth(-1.0f);
    const bool commit = ImGui::InputText("##Rename", m_renameBuffer.data(), m_renameBuffer.size(),
        ImGuiInputTextFlags_AutoSelectAll | ImGuiInputTextFlags_EnterReturnsTrue |
        ImGuiInputTextFlags_CallbackResize, ResizeRenameBuffer, &m_renameBuffer);

    if(focusRequested)
    {
        ImGui::SetScrollHereY(0.5f);
    }

    const bool active = ImGui::IsItemActive();
    const bool mouseClicked = ImGui::IsMouseClicked(ImGuiMouseButton_Left) ||
        ImGui::IsMouseClicked(ImGuiMouseButton_Right) || ImGui::IsMouseClicked(ImGuiMouseButton_Middle);
    const bool clickedElsewhere = mouseClicked && !ImGui::IsItemHovered();
    const bool cancel = ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::GetIO().AppFocusLost ||
        clickedElsewhere || (!focusRequested && !active && !commit);

    if(cancel)
    {
        CancelRename();
        return;
    }

    if(commit)
    {
        m_renameCommit = std::string(m_renameBuffer.data());
        m_renameObjectID.clear();
    }
}

// Object Edit shows a box (entities edited individually); Level Edit a four-way move glyph (the Local moves as one placement).
// The button sits over the row's right end; the row's Selectable allows the overlap, so a click toggles without selecting.
// The button is the row's last item, on the row's own line and of the row's height, so after it the layout cursor is where the
// next row begins, as it was after the Selectable (no cursor restore: ImGui refuses a cursor move without a following item).
void SceneHierarchyPanel::DrawLevelModeToggle(const std::string& levelID, bool levelEdit, ImVec2 rowPosition)
{
    const float size = ImGui::GetFrameHeight();
    const float right = rowPosition.x + ImGui::GetContentRegionAvail().x;
    ImGui::SetCursorScreenPos(ImVec2(right - size, rowPosition.y));

    if(ImGui::InvisibleButton("##LevelEditMode", ImVec2(size, size)))
    {
        m_levelModeToggle = levelID;
    }

    const bool hovered = ImGui::IsItemHovered();

    if(hovered)
    {
        ImGui::SetTooltip(levelEdit ?
            "Level Edit: selecting this Local selects its placement; the gizmo moves and rotates the whole Local.\nClick for Object Edit." :
            "Object Edit: this Local's entities are selected and edited individually.\nClick for Level Edit.");
    }

    auto* draw = ImGui::GetWindowDrawList();
    const ImU32 color = ImGui::GetColorU32(hovered ? ImGuiCol_ButtonHovered : ImGuiCol_Text);
    const ImVec2 centre(right - size * 0.5f, rowPosition.y + size * 0.5f);
    const float half = size * 0.32f;

    if(levelEdit)
    {
        const float arm = half;
        const float head = size * 0.12f;
        draw->AddLine(ImVec2(centre.x - arm, centre.y), ImVec2(centre.x + arm, centre.y), color, 1.5f);
        draw->AddLine(ImVec2(centre.x, centre.y - arm), ImVec2(centre.x, centre.y + arm), color, 1.5f);
        draw->AddTriangleFilled(ImVec2(centre.x + arm + head, centre.y), ImVec2(centre.x + arm - head, centre.y - head),
            ImVec2(centre.x + arm - head, centre.y + head), color);
        draw->AddTriangleFilled(ImVec2(centre.x - arm - head, centre.y), ImVec2(centre.x - arm + head, centre.y + head),
            ImVec2(centre.x - arm + head, centre.y - head), color);
        draw->AddTriangleFilled(ImVec2(centre.x, centre.y - arm - head), ImVec2(centre.x + head, centre.y - arm + head),
            ImVec2(centre.x - head, centre.y - arm + head), color);
        draw->AddTriangleFilled(ImVec2(centre.x, centre.y + arm + head), ImVec2(centre.x - head, centre.y + arm - head),
            ImVec2(centre.x + head, centre.y + arm - head), color);
    }
    else if(m_icons)
    {
        m_icons->Draw(*draw, EditorIcon::Box, ImVec2(centre.x - half, centre.y - half), ImVec2(half * 2.0f, half * 2.0f), color);
    }
    else
    {
        draw->AddRect(ImVec2(centre.x - half, centre.y - half), ImVec2(centre.x + half, centre.y + half), color);
    }
}

std::optional<std::size_t> SceneHierarchyPanel::Draw(const EditorWorkspaceRect& rectangle,
    const SceneHierarchySnapshot& snapshot, std::optional<std::size_t> selectedObject,
    std::uint64_t sceneIdentity, const std::string& error,
    const HierarchyDragIdentity& dragIdentity, bool allowReorder, bool allowCreation, std::span<const std::size_t> selectedObjects,
    const DropValidator& validateDrop, const std::function<EditorIcon(const SceneHierarchyEntry&)>& iconForObject,
    const std::function<const char*(std::string_view)>& warningForObject)
{
    ObserveSelection(snapshot, selectedObject, dragIdentity.sessionEpoch, sceneIdentity);
    m_focused = false;
#if defined(ENGINE_HAS_VERIFICATION)
    m_verificationRows.clear();
#endif
    if(rectangle.size.x <= 0.0f || rectangle.size.y <= 0.0f)
    {
        return std::nullopt;
    }

    ImGui::SetNextWindowPos(rectangle.position, ImGuiCond_Always);
    ImGui::SetNextWindowSize(rectangle.size, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1.0f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoFocusOnAppearing;

    if(rectangle.size.y < ImGui::GetFrameHeight())
    {
        flags |= ImGuiWindowFlags_NoTitleBar;
    }

    std::optional<std::size_t> clickedObject;
    if(ImGui::Begin("Hierarchy", nullptr, flags))
    {
        m_focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
        EditorWorkspace::KeepCurrentWindowBehindFloatingUI();
        // Keep the button on the right of the content header; title bar, scrolling and row menus stay standard ImGui.
        const float buttonWidth = ImGui::GetFrameHeight();
        const auto headerStart = ImGui::GetCursorPos();
        const float available = ImGui::GetContentRegionAvail().x;
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + (std::max)(1.0f, available - buttonWidth - ImGui::GetStyle().ItemSpacing.x));
        ImGui::TextUnformatted(snapshot.sceneName.c_str());
        ImGui::PopTextWrapPos();
        const float afterTitle = ImGui::GetCursorPosY();
        ImGui::SetCursorPos(ImVec2(headerStart.x + (std::max)(0.0f, available - buttonWidth), headerStart.y));
        ImGui::BeginDisabled(!allowCreation);

        if(ImGui::Button("+", ImVec2(buttonWidth, buttonWidth)))
        {
            ImGui::OpenPopup("HierarchyCreate");
        }

        if(ImGui::BeginPopup("HierarchyCreate"))
        {
            // Top level, not a primitive: a Transform-only object with no mesh or material.
            if(ImGui::MenuItem("Empty Object"))
            {
                m_emptyObjectRequest = true;
            }

            // Top level: a meshless object carrying only a Camera component.
            if(ImGui::MenuItem("Camera"))
            {
                m_cameraObjectRequest = true;
            }

            // Top level: meshless objects carrying only a Light component of the chosen type.
            if(ImGui::BeginMenu("Light"))
            {
                if(ImGui::MenuItem("Point Light"))
                {
                    m_lightObjectRequest = LightType::Point;
                }

                if(ImGui::MenuItem("Spot Light"))
                {
                    m_lightObjectRequest = LightType::Spot;
                }

                if(ImGui::MenuItem("Directional Light"))
                {
                    m_lightObjectRequest = LightType::Directional;
                }

                // Area lights (2026-12-23): a Rectangle panel (Shape switches it to a Disk).
                if(ImGui::MenuItem("Area Light"))
                {
                    m_lightObjectRequest = LightType::Area;
                }

                ImGui::EndMenu();
            }

            // Top level: a meshless object carrying only a Decal, placed with a click on a surface.
            if(ImGui::MenuItem("Decal"))
            {
                m_decalObjectRequest = true;
            }

            // Top level: meshless objects carrying only a Steam Audio component.
            if(ImGui::BeginMenu("Steam Audio"))
            {
                if(ImGui::MenuItem("Probe Volume"))
                {
                    m_probeVolumeObjectRequest = true;
                }

                ImGui::EndMenu();
            }

            if(ImGui::BeginMenu("Create Primitive"))
            {
                if(ImGui::MenuItem("Cube"))
                {
                    m_primitiveRequest = ScenePrimitive::Cube;
                }

                if(ImGui::MenuItem("Sphere"))
                {
                    m_primitiveRequest = ScenePrimitive::Sphere;
                }

                ImGui::EndMenu();
            }

            ImGui::EndPopup();
        }

        ImGui::EndDisabled();
        ImGui::SetCursorPosY((std::max)(afterTitle, headerStart.y + buttonWidth + ImGui::GetStyle().ItemSpacing.y));
        ImGui::Separator();

        if(!error.empty())
        {
            ImGui::TextWrapped("%s", error.c_str());
        }

        if(!m_dropStatus.empty())
        {
            ImGui::TextWrapped("%s", m_dropStatus.c_str());
        }

        const float listTop = ImGui::GetCursorScreenPos().y;
        ExpandPendingSelection();
        ImGui::PushID(sceneIdentity);
        ImGui::Selectable("Scene Root (drop to unparent)", false, ImGuiSelectableFlags_None,
            ImVec2(0, ImGui::GetFrameHeight()));

#if defined(ENGINE_HAS_VERIFICATION)
        m_verificationRoot = {ImGui::GetItemRectMin(), ImGui::GetItemRectMax()};
#endif
        if(allowReorder)
        {
            DrawDropInteraction(nullptr, dragIdentity, validateDrop);
        }

        if(allowCreation && ImGui::BeginPopupContextItem("HierarchyRootContext"))
        {
            if(ImGui::MenuItem("Create Empty Object"))
            {
                m_emptyObjectRequest = true;
            }

            ImGui::EndPopup();
        }

        const auto& style = ImGui::GetStyle();
        const auto& background = style.Colors[ImGuiCol_WindowBg];
        const float luminance = background.x * 0.2126f + background.y * 0.7152f + background.z * 0.0722f;
        const float stripeTone = luminance > 0.5f ? 0.0f : 1.0f;
        const ImU32 stripeColor = ImGui::GetColorU32(ImVec4(stripeTone, stripeTone, stripeTone, 0.09f));
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(m_rows.size()), ImGui::GetFrameHeightWithSpacing());

        if(!m_pendingRevealID.empty())
        {
            const auto row = std::find_if(m_rows.begin(), m_rows.end(), [&](const auto& candidate)
            {
                return snapshot.entries[candidate.documentIndex].objectID == m_pendingRevealID;
            });

            if(row != m_rows.end())
            {
                // Submit the row even outside the clip range before asking ImGui to scroll.
                clipper.IncludeItemByIndex(static_cast<int>(row - m_rows.begin()));
            }
            else
            {
                m_pendingRevealID.clear();
            }
        }

        if(IsRenaming())
        {
            const auto row = std::find_if(m_rows.begin(), m_rows.end(), [&](const auto& candidate)
            {
                return snapshot.entries[candidate.documentIndex].objectID == m_renameObjectID;
            });

            if(row == m_rows.end())
            {
                CancelRename();
            }
            else
            {
                clipper.IncludeItemByIndex(static_cast<int>(row - m_rows.begin()));
            }
        }

        while(clipper.Step())
        {
            for(int index = clipper.DisplayStart; index < clipper.DisplayEnd; ++index)
            {
                const auto row = m_rows[index];
                const auto& entry = snapshot.entries[row.documentIndex];
                ImGui::PushID(entry.objectID.empty() ? std::to_string(row.documentIndex).c_str() : entry.objectID.c_str());
                const auto rowPosition = ImGui::GetCursorScreenPos();
                const float desiredIndent = static_cast<float>((std::min)(row.depth, size_t{32})) * ImGui::GetStyle().IndentSpacing;
                const float indent = (std::min)(desiredIndent, (std::max)(0.0f, ImGui::GetContentRegionAvail().x - 140.0f));
                const bool hasChildren = !m_tree->children[row.documentIndex].empty();
                const bool collapsed = m_collapsed.contains(m_tree->objectIDs[row.documentIndex]);
                const float arrowWidth = ImGui::GetFrameHeight();
                const bool selected = entry.runtimeIndex && (entry.runtimeIndex == selectedObject ||
                    std::binary_search(selectedObjects.begin(), selectedObjects.end(), *entry.runtimeIndex));

                // m_rows is the flattened expanded tree: collapsed children consume no
                // indices, and clipper skips do not reset parity. Draw beneath all widgets.
                if((index & 1) != 0 && !selected)
                {
                    const ImVec2 minimum(rowPosition.x - style.ItemSpacing.x * 0.5f,
                        rowPosition.y - style.ItemSpacing.y * 0.5f);
                    const ImVec2 maximum(rowPosition.x + ImGui::GetContentRegionAvail().x + style.ItemSpacing.x * 0.5f,
                        minimum.y + ImGui::GetFrameHeightWithSpacing());
                    ImGui::GetWindowDrawList()->AddRectFilled(minimum, maximum, stripeColor);
                }

                ImGui::BeginDisabled(!entry.runtimeIndex);

                if(entry.objectID == m_renameObjectID && IsRenaming())
                {
                    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + indent + arrowWidth);
                    DrawRenameInput();
                }
                else
                {
                    // W5 refinement: a Local Level row has a mode toggle drawn over its right end.
                    const std::optional<bool> levelEditMode = m_levelEditModeQuery && !entry.objectID.empty() ?
                        m_levelEditModeQuery(entry.objectID) : std::nullopt;

                    if(ImGui::Selectable("##Object", selected, levelEditMode ? ImGuiSelectableFlags_AllowOverlap : ImGuiSelectableFlags_None,
                        ImVec2(0, ImGui::GetFrameHeight())))
                    {
                        if(hasChildren && ImGui::GetIO().MousePos.x >= rowPosition.x + indent &&
                            ImGui::GetIO().MousePos.x < rowPosition.x + indent + arrowWidth)
                        {
                            if(collapsed)
                            {
                                m_collapsed.erase(entry.objectID);
                            }
                            else
                            {
                                m_collapsed.insert(entry.objectID);
                            }

                            m_rowsDirty = true;
                        }
                        else
                        {
                            clickedObject = entry.runtimeIndex;
                        }
                    }

#if defined(ENGINE_HAS_VERIFICATION)
                    m_verificationRows[entry.objectID] = {ImGui::GetItemRectMin(), ImGui::GetItemRectMax()};
#endif
                    const auto& io = ImGui::GetIO();

                    if(ImGui::IsItemHovered() && ImGui::IsMouseReleased(ImGuiMouseButton_Right) &&
                        io.MouseDragMaxDistanceSqr[ImGuiMouseButton_Right] < io.MouseDragThreshold * io.MouseDragThreshold)
                    {
                        clickedObject = entry.runtimeIndex;

                        if(!entry.objectID.empty())
                        {
                            m_contextRequest = entry.objectID;
                        }
                    }

                    const char* warning = warningForObject && !entry.objectID.empty() ? warningForObject(entry.objectID) : nullptr;

                    if(ImGui::IsItemHovered() && !ImGui::GetDragDropPayload())
                    {
                        if(warning)
                        {
                            ImGui::SetTooltip("%s\nDepth: %zu\n%s\n%s", entry.name.c_str(), row.depth, entry.objectID.c_str(), warning);
                        }
                        else
                        {
                            ImGui::SetTooltip("%s\nDepth: %zu\n%s", entry.name.c_str(), row.depth, entry.objectID.c_str());
                        }
                    }

                    if(allowReorder && !IsRenaming() && !entry.objectID.empty())
                    {
                        DrawDropInteraction(&entry, dragIdentity, validateDrop);
                    }

                    auto* draw = ImGui::GetWindowDrawList();
                    const auto color = ImGui::GetColorU32(ImGuiCol_Text);

                    if(hasChildren)
                    {
                        const float x = rowPosition.x + indent + arrowWidth * 0.3f;
                        const float y = rowPosition.y + arrowWidth * 0.35f;
                        const float size = arrowWidth * 0.3f;

                        if(collapsed)
                        {
                            draw->AddTriangleFilled(ImVec2(x, y), ImVec2(x, y + size), ImVec2(x + size, y + size * 0.5f), color);
                        }
                        else
                        {
                            draw->AddTriangleFilled(ImVec2(x, y), ImVec2(x + size, y), ImVec2(x + size * 0.5f, y + size), color);
                        }
                    }

                    const float iconSize = ImGui::GetFontSize();
                    const ImVec2 iconOrigin(rowPosition.x + indent + arrowWidth,
                        rowPosition.y + (ImGui::GetFrameHeight() - iconSize) * 0.5f);
                    if(m_icons)
                    {
                        m_icons->Draw(*draw, iconForObject ? iconForObject(entry) : EditorIcon::Box,
                            iconOrigin, ImVec2(iconSize, iconSize), color);
                    }
                    else
                    {
                        DrawObjectIcon(*draw, iconOrigin, iconSize);
                    }

                    const char* label = entry.name.empty() ? "(Unnamed Object)" : entry.name.c_str();
                    const float textX = rowPosition.x + indent + arrowWidth + iconSize + ImGui::GetStyle().ItemInnerSpacing.x;
                    draw->AddText(ImVec2(textX, rowPosition.y), color, label);

                    // Decoration only, after the name: it adds no item, so selection, dragging and renaming are unchanged.
                    if(warning)
                    {
                        const ImVec2 warningOrigin(textX + ImGui::CalcTextSize(label).x + ImGui::GetStyle().ItemInnerSpacing.x, iconOrigin.y);
                        const ImU32 warningColor = IM_COL32(255, 200, 40, 255);

                        if(m_icons)
                        {
                            m_icons->Draw(*draw, EditorIcon::Warning, warningOrigin, ImVec2(iconSize, iconSize), warningColor);
                        }
                        else
                        {
                            draw->AddText(warningOrigin, warningColor, "!");
                        }
                    }

                    if(levelEditMode)
                    {
                        DrawLevelModeToggle(entry.objectID, *levelEditMode, rowPosition);
                    }
                }

                if(entry.objectID == m_pendingRevealID && !m_pendingRevealID.empty())
                {
                    const auto* draw = ImGui::GetWindowDrawList();
                    const float top = ImGui::GetItemRectMin().y;
                    const float bottom = ImGui::GetItemRectMax().y;

                    if(top < draw->GetClipRectMin().y)
                    {
                        ImGui::SetScrollHereY(0.0f);
                    }
                    else if(bottom > draw->GetClipRectMax().y)
                    {
                        ImGui::SetScrollHereY(1.0f);
                    }

                    m_pendingRevealID.clear();
                }

                ImGui::EndDisabled();
                ImGui::PopID();
            }
        }

        ImGui::PopID();

        if(allowReorder)
        {
            AutoScrollDrag(dragIdentity, listTop);
        }
    }

    ImGui::End();
    ImGui::PopStyleVar(2);
    return clickedObject;
}

std::optional<ScenePrimitive> SceneHierarchyPanel::TakePrimitiveRequest()
{
    return std::exchange(m_primitiveRequest, std::nullopt);
}

bool SceneHierarchyPanel::TakeEmptyObjectRequest()
{
    return std::exchange(m_emptyObjectRequest, false);
}

bool SceneHierarchyPanel::TakeCameraObjectRequest()
{
    return std::exchange(m_cameraObjectRequest, false);
}

std::optional<LightType> SceneHierarchyPanel::TakeLightObjectRequest()
{
    return std::exchange(m_lightObjectRequest, std::nullopt);
}

bool SceneHierarchyPanel::TakeProbeVolumeObjectRequest()
{
    return std::exchange(m_probeVolumeObjectRequest, false);
}

bool SceneHierarchyPanel::TakeDecalObjectRequest()
{
    return std::exchange(m_decalObjectRequest, false);
}
