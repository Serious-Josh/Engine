#include "Editor/AssetPicker.h"

#include "assets/ProjectAssetRegistry.h"

#include <algorithm>
#include <cctype>

namespace
{
    std::string Lowercase(std::string text)
    {
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char character)
        {
            return static_cast<char>(std::tolower(character));
        });
        return text;
    }

    std::string UTF8(const std::filesystem::path& path)
    {
        const auto text = path.generic_u8string();
        return std::string(text.begin(), text.end());
    }

    const char* FolderLabel(const std::string& folder)
    {
        return folder.empty() ? "(project root)" : folder.c_str();
    }
}

void AssetPicker::Reset()
{
    m_search.fill(0);
    m_folder.reset();
}

void AssetPicker::Refresh(const ProjectAssetRegistry& registry, const Options& options)
{
    if(m_built && m_revision == registry.GetRevision() && m_type == options.type)
    {
        return;
    }

    m_built = true;
    m_revision = registry.GetRevision();
    m_type = options.type;
    m_rows.clear();
    m_folders.clear();

    for(const auto& record : registry.GetRecords())
    {
        if(record.type != options.type)
        {
            continue;
        }

        m_rows.push_back(Row{record, UTF8(record.relativePath.stem()), UTF8(record.relativePath.parent_path()),
            Lowercase(UTF8(record.relativePath))});
        m_folders.push_back(m_rows.back().folder);
    }

    // Available assets first, then by name, then by folder (same-named assets in different folders stay apart).
    std::sort(m_rows.begin(), m_rows.end(), [](const Row& left, const Row& right)
    {
        if(left.record.missing != right.record.missing)
        {
            return !left.record.missing;
        }

        const auto leftName = Lowercase(left.name);
        const auto rightName = Lowercase(right.name);

        if(leftName != rightName)
        {
            return leftName < rightName;
        }

        return left.folder < right.folder;
    });

    std::sort(m_folders.begin(), m_folders.end());
    m_folders.erase(std::unique(m_folders.begin(), m_folders.end()), m_folders.end());

    if(m_folder && !std::binary_search(m_folders.begin(), m_folders.end(), *m_folder))
    {
        m_folder.reset();
    }
}

std::optional<AssetRecord> AssetPicker::Draw(const char* id, const ProjectAssetRegistry& registry, const Options& options)
{
    ImGui::PushID(id);
    Refresh(registry, options);

    if(!options.externalSearch)
    {
        if(ImGui::IsWindowAppearing())
        {
            ImGui::SetKeyboardFocusHere();
        }

        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputTextWithHint("##Search", options.searchHint, m_search.data(), m_search.size());
    }

    // Narrow to one folder (folders that hold an asset of this type).
    ImGui::SetNextItemWidth(-1.0f);

    if(ImGui::BeginCombo("##Folder", m_folder ? FolderLabel(*m_folder) : "All folders"))
    {
        if(ImGui::Selectable("All folders", !m_folder))
        {
            m_folder.reset();
        }

        for(const auto& folder : m_folders)
        {
            if(ImGui::Selectable(FolderLabel(folder), m_folder && *m_folder == folder))
            {
                m_folder = folder;
            }
        }

        ImGui::EndCombo();
    }

    const std::string search = Lowercase(options.externalSearch ? options.externalSearch : m_search.data());
    m_shown.clear();

    for(std::size_t index = 0; index < m_rows.size(); ++index)
    {
        const Row& row = m_rows[index];
        const bool listed = (!m_folder || row.folder == *m_folder) &&
            (search.empty() || row.searchKey.find(search) != std::string::npos) &&
            (!options.accept || options.accept(row.record));

        if(listed)
        {
            m_shown.push_back(index);
        }
    }

    std::optional<AssetRecord> picked;
    const float rowHeight = options.drawThumbnail ? (std::max)(options.thumbnailSize, ImGui::GetTextLineHeight()) :
        ImGui::GetTextLineHeight();

    if(ImGui::BeginChild("##List", ImVec2(0.0f, options.listHeight)))
    {
        if(m_shown.empty())
        {
            ImGui::TextDisabled("%s", options.emptyText);
        }
        else if(ImGui::BeginTable("##Assets", 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg))
        {
            ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 0.6f);
            ImGui::TableSetupColumn("Folder", ImGuiTableColumnFlags_WidthStretch, 0.4f);
            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(m_shown.size()), rowHeight + ImGui::GetStyle().CellPadding.y * 2.0f);

            while(clipper.Step())
            {
                for(int position = clipper.DisplayStart; position < clipper.DisplayEnd; ++position)
                {
                    const Row& row = m_rows[m_shown[static_cast<std::size_t>(position)]];
                    const std::string reference = row.record.id.ToReference();
                    ImGui::PushID(reference.c_str());
                    ImGui::TableNextRow(ImGuiTableRowFlags_None, rowHeight);
                    ImGui::TableNextColumn();
                    const ImVec2 start = ImGui::GetCursorScreenPos();

                    if(row.record.missing)
                    {
                        // Kept for its references; it cannot be picked while its file is gone.
                        const std::string label = "Missing: " + row.name;
                        ImGui::TextDisabled("%s", label.c_str());
                        ImGui::SetItemTooltip("Missing: %s\nIts file is gone; it reconnects when the file comes back.",
                            UTF8(row.record.relativePath).c_str());
                    }
                    else
                    {
                        const float indent = options.drawThumbnail ? rowHeight + ImGui::GetStyle().ItemInnerSpacing.x : 0.0f;
                        const bool selected = !options.current.empty() && options.current == reference;

                        if(ImGui::Selectable("##Row", selected,
                            ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_DontClosePopups, ImVec2(0.0f, rowHeight)))
                        {
                            picked = row.record;
                        }

                        ImGui::SetItemTooltip("%s", UTF8(row.record.relativePath).c_str());

                        if(options.drawThumbnail && ImGui::IsItemVisible())
                        {
                            options.drawThumbnail(row.record, start, ImVec2(start.x + rowHeight, start.y + rowHeight));
                        }

                        const float textTop = start.y + (rowHeight - ImGui::GetTextLineHeight()) * 0.5f;
                        ImGui::GetWindowDrawList()->AddText(ImVec2(start.x + indent, textTop), ImGui::GetColorU32(ImGuiCol_Text),
                            row.name.c_str());
                    }

                    ImGui::TableNextColumn();

                    if(options.drawThumbnail)
                    {
                        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (rowHeight - ImGui::GetTextLineHeight()) * 0.5f);
                    }

                    ImGui::TextDisabled("%s", FolderLabel(row.folder));
                    ImGui::PopID();
                }
            }

            ImGui::EndTable();
        }
    }

    ImGui::EndChild();
    ImGui::PopID();
    return picked;
}
