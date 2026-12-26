#include "Editor/MissingAssetCleanupDialog.h"
#include "assets/AssetRegistrySerializer.h"

#include <algorithm>
#include <string>

namespace
{
    constexpr const char* PopupName = "Clean up missing assets";

    std::string Generic(const std::filesystem::path& path)
    {
        const auto text = path.generic_u8string();
        return std::string(text.begin(), text.end());
    }

    ImVec2 Centre(ImVec2 minimum, ImVec2 maximum)
    {
        return ImVec2((minimum.x + maximum.x) * 0.5f, (minimum.y + maximum.y) * 0.5f);
    }
}

void MissingAssetCleanupDialog::Open(ProjectMissingAssetCleanup::Candidates candidates)
{
    m_candidates = std::move(candidates);
    m_ticked.assign(m_candidates.missing.size() + m_candidates.strayMeta.size(), true);
    m_openRequested = true;
}

std::optional<ProjectMissingAssetCleanup::Request> MissingAssetCleanupDialog::Draw(bool blocked)
{
    if(m_openRequested)
    {
        ImGui::OpenPopup(PopupName);
        m_openRequested = false;
        m_open = true;
    }

    m_layout.rows.clear();

    if(!ImGui::BeginPopupModal(PopupName, nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    {
        m_open = false;
        return std::nullopt;
    }

    std::optional<ProjectMissingAssetCleanup::Request> request;
    const std::size_t missing = m_candidates.missing.size();
    const std::size_t rows = m_ticked.size();

    if(rows == 0)
    {
        ImGui::TextUnformatted("Nothing to clean up: no Missing assets and no stray .meta files.");

        if(ImGui::Button("Close") || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
        {
            ImGui::CloseCurrentPopup();
            m_open = false;
        }

        ImGui::EndPopup();
        return std::nullopt;
    }

    ImGui::Text("%zu Missing asset%s and %zu stray .meta file%s.", missing, missing == 1 ? "" : "s",
        m_candidates.strayMeta.size(), m_candidates.strayMeta.size() == 1 ? "" : "s");
    ImGui::TextUnformatted("Ticked Missing assets are unregistered and their references in materials and scenes are cleared.");
    ImGui::TextUnformatted("Ticked .meta files are deleted. Every changed or deleted file is copied first to");
    ImGui::TextUnformatted("Cache/AssetMeta/cleanup-<time>/ with a log (undo: copy them back with the project closed).");

    if(ImGui::SmallButton("Tick all"))
    {
        std::fill(m_ticked.begin(), m_ticked.end(), true);
    }

    ImGui::SameLine();

    if(ImGui::SmallButton("Untick all"))
    {
        std::fill(m_ticked.begin(), m_ticked.end(), false);
    }

    const float rowHeight = ImGui::GetFrameHeightWithSpacing();
    const float height = (std::min)(static_cast<float>(rows) * rowHeight + ImGui::GetStyle().WindowPadding.y * 2.0f, 320.0f);

    if(ImGui::BeginChild("##CleanupRows", ImVec2(640.0f, height), ImGuiChildFlags_Borders))
    {
        for(std::size_t row = 0; row < rows; ++row)
        {
            std::string label;

            if(row < missing)
            {
                const auto& record = m_candidates.missing[row];
                const char* type = AssetRegistrySerializer::TypeName(record.type);
                label = "Missing " + std::string(type ? type : "asset") + ": " + Generic(record.relativePath);
            }
            else
            {
                label = "Stray .meta: " + Generic(m_candidates.strayMeta[row - missing]);
            }

            ImGui::PushID(static_cast<int>(row));
            bool ticked = m_ticked[row];

            if(ImGui::Checkbox(label.c_str(), &ticked))
            {
                m_ticked[row] = ticked;
            }

            // The tick box itself (the square at the row's start).
            const ImVec2 minimum = ImGui::GetItemRectMin();
            const float box = ImGui::GetFrameHeight();
            m_layout.rows.push_back(Centre(minimum, ImVec2(minimum.x + box, minimum.y + box)));
            ImGui::PopID();
        }
    }

    ImGui::EndChild();

    const auto count = static_cast<std::size_t>(std::count(m_ticked.begin(), m_ticked.end(), true));

    if(blocked)
    {
        ImGui::TextWrapped("Save or discard pending edits and stop Play before cleaning up.");
    }

    ImGui::BeginDisabled(blocked || count == 0);
    const std::string confirmLabel = "Clean up " + std::to_string(count) + " item" + (count == 1 ? "" : "s");
    const bool confirm = ImGui::Button(confirmLabel.c_str());
    m_layout.confirm = Centre(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
    ImGui::EndDisabled();

    if(confirm && !blocked && count > 0)
    {
        ProjectMissingAssetCleanup::Request chosen;

        for(std::size_t row = 0; row < rows; ++row)
        {
            if(!m_ticked[row])
            {
                continue;
            }

            if(row < missing)
            {
                chosen.records.push_back(m_candidates.missing[row].id);
            }
            else
            {
                chosen.strayMeta.push_back(m_candidates.strayMeta[row - missing]);
            }
        }

        request = std::move(chosen);
        ImGui::CloseCurrentPopup();
        m_open = false;
    }

    ImGui::SameLine();

    if(!request && (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
    {
        ImGui::CloseCurrentPopup();
        m_open = false;
    }

    ImGui::EndPopup();
    return request;
}
