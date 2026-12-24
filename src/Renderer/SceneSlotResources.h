#pragma once

#include <cstddef>
#include <cstdint>

// Asset editor stage 2: the renderer's two scene slots (build/asseteditors/stage2/DESIGN.md section 2). Level holds the open level;
// AssetPreview holds the asset editor's preview Scene while an asset tab shows its Full view.
enum class SceneSlot : std::uint8_t
{
    Level,
    AssetPreview
};

inline constexpr std::size_t SceneSlotCount = 2;
