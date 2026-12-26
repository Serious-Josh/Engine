#pragma once

#include "assets/AssetRecord.h"

#include "imgui.h"

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

class ProjectAssetRegistry;

// Assets in any folder (decision D5): the one picker for registered assets of a type, wherever they live. A flat list of every
// asset of the type (name, then its folder), a search over name and folder, and an optional narrow-to-folder. Missing assets
// (their file is gone; references are kept) are listed greyed as "Missing: <last path>" and cannot be picked.
//
// Draws into the current window, popup or combo. Keep one AssetPicker per picker site (it holds the search text and a list
// rebuilt only when the registry changes); call Reset when the picker opens.
class AssetPicker final
{
public:
    struct Options
    {
        AssetType type = AssetType::Texture;
        // Reference ("asset:<guid>") of the asset in use, highlighted; empty for none.
        std::string current;
        // Optional thumbnail per row (texture and material pickers): draws inside [minimum, maximum]. Rows are
        // `thumbnailSize` high while it is set.
        std::function<void(const AssetRecord& record, ImVec2 minimum, ImVec2 maximum)> drawThumbnail;
        float thumbnailSize = 0.0f;
        // Optional extra rule: a record is listed only when it returns true.
        std::function<bool(const AssetRecord& record)> accept;
        // Height of the list; 0 fills the space left in the window.
        float listHeight = 0.0f;
        const char* searchHint = "Search name or folder...";
        // A search box the caller draws (shared with its own entries); the picker then draws none of its own.
        const char* externalSearch = nullptr;
        const char* emptyText = "No matching assets.";
    };

    void Reset();

    // The record picked this frame (a copy), else nothing.
    std::optional<AssetRecord> Draw(const char* id, const ProjectAssetRegistry& registry, const Options& options);

private:
    struct Row
    {
        AssetRecord record;
        std::string name;
        std::string folder;
        // Lower-case "folder/name" for the search.
        std::string searchKey;
    };

    void Refresh(const ProjectAssetRegistry& registry, const Options& options);

    std::array<char, 128> m_search{};
    // The folder narrowed to, as Row::folder spells it; nothing for every folder.
    std::optional<std::string> m_folder;
    std::uint64_t m_revision = 0;
    AssetType m_type = AssetType::Texture;
    bool m_built = false;
    std::vector<Row> m_rows;
    std::vector<std::string> m_folders;
    std::vector<std::size_t> m_shown;
};
