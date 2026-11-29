#pragma once

#include <algorithm>
#include <optional>
#include <span>
#include <string>
#include <vector>

// ECS phase 8 (8h): a hierarchy reorder as one move (an object and the object it follows), so its history record holds three ids
// whatever the scene's size; the whole orders are rebuilt from the scene when the move is applied.
namespace SceneOrderMove
{
    // The id `id` follows in `order` (empty when it is first); nullopt when `order` does not hold it.
    inline std::optional<std::string> Predecessor(std::span<const std::string> order, const std::string& id)
    {
        const auto found = std::ranges::find(order, id);

        if(found == order.end())
        {
            return std::nullopt;
        }

        return found == order.begin() ? std::string() : *(found - 1);
    }

    // `order` with `id` moved to follow `anchor` (empty: to the front). False, `order` unchanged, when `id` is absent, `anchor` is
    // absent or is `id` itself.
    inline bool Move(std::vector<std::string>& order, const std::string& id, const std::string& anchor)
    {
        if(anchor == id || std::ranges::find(order, id) == order.end() ||
            (!anchor.empty() && std::ranges::find(order, anchor) == order.end()))
        {
            return false;
        }

        order.erase(std::ranges::find(order, id));
        const auto position = anchor.empty() ? order.begin() : std::ranges::find(order, anchor) + 1;
        order.insert(position, id);
        return true;
    }
}
