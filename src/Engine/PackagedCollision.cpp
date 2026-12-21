#include "Engine/PackagedCollision.h"

#include <array>
#include <cstdio>
#include <string>

AssetID PackagedCollision::ID(const AssetID& mesh, Physics::ColliderType type, std::int32_t level)
{
    const bool hull = type == Physics::ColliderType::ConvexHull;
    const std::string name = "collision|" + mesh.ToString() + (hull ? "|hull" : "|mesh|" + std::to_string(level));
    // FNV-1a from two starting values: one 128-bit identity.
    std::array<std::uint64_t, 2> hash{0xCBF29CE484222325ull, 0x9AE16A3B2F90404Full};

    for(std::uint64_t& part : hash)
    {
        for(const char character : name)
        {
            part = (part ^ static_cast<unsigned char>(character)) * 0x100000001B3ull;
        }

        part ^= part >> 32;
    }

    char text[37];
    std::snprintf(text, sizeof(text), "%08llx-%04llx-%04llx-%04llx-%012llx", hash[0] >> 32, (hash[0] >> 16) & 0xFFFFull,
        hash[0] & 0xFFFFull, hash[1] >> 48, hash[1] & 0xFFFFFFFFFFFFull);
    return *AssetID::Parse(text);
}
