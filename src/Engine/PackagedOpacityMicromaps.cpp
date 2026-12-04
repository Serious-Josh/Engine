#include "Engine/PackagedOpacityMicromaps.h"

#include <cstring>
#include <stdexcept>

namespace PackagedOpacityMicromaps
{
namespace
{
    constexpr char Magic[4] = {'E', 'O', 'M', 'L'};

    template<typename T>
    void Put(std::vector<std::byte>& bytes, T value)
    {
        const auto* first = reinterpret_cast<const std::byte*>(&value);
        bytes.insert(bytes.end(), first, first + sizeof(T));
    }

    template<typename T>
    T Get(std::span<const std::byte> bytes, std::size_t& offset)
    {
        if(bytes.size() - offset < sizeof(T))
        {
            throw std::runtime_error("the shipped opacity micromap list is truncated");
        }

        T value{};
        std::memcpy(&value, bytes.data() + offset, sizeof(T));
        offset += sizeof(T);
        return value;
    }
}

std::vector<std::byte> Encode(const std::vector<std::vector<std::byte>>& blobs)
{
    std::uint64_t total = sizeof(Magic) + sizeof(std::uint32_t);

    for(const auto& blob : blobs)
    {
        total += sizeof(std::uint64_t) + blob.size();
    }

    if(total > MaximumPayloadBytes || blobs.size() > UINT32_MAX)
    {
        throw std::runtime_error("the opacity micromaps exceed one archive entry");
    }

    std::vector<std::byte> bytes;
    bytes.reserve(static_cast<std::size_t>(total));
    const auto* magic = reinterpret_cast<const std::byte*>(Magic);
    bytes.insert(bytes.end(), magic, magic + sizeof(Magic));
    Put(bytes, static_cast<std::uint32_t>(blobs.size()));

    for(const auto& blob : blobs)
    {
        Put(bytes, static_cast<std::uint64_t>(blob.size()));
        bytes.insert(bytes.end(), blob.begin(), blob.end());
    }

    return bytes;
}

std::vector<std::vector<std::byte>> Decode(std::span<const std::byte> bytes)
{
    if(bytes.size() < sizeof(Magic) || std::memcmp(bytes.data(), Magic, sizeof(Magic)) != 0)
    {
        throw std::runtime_error("the shipped opacity micromap list has no valid header");
    }

    std::size_t offset = sizeof(Magic);
    const auto count = Get<std::uint32_t>(bytes, offset);
    std::vector<std::vector<std::byte>> blobs;

    for(std::uint32_t index = 0; index < count; ++index)
    {
        const auto size = Get<std::uint64_t>(bytes, offset);

        if(size > bytes.size() - offset)
        {
            throw std::runtime_error("the shipped opacity micromap list is truncated");
        }

        const auto first = bytes.begin() + static_cast<std::ptrdiff_t>(offset);
        blobs.emplace_back(first, first + static_cast<std::ptrdiff_t>(size));
        offset += static_cast<std::size_t>(size);
    }

    if(offset != bytes.size())
    {
        throw std::runtime_error("the shipped opacity micromap list has trailing bytes");
    }

    return blobs;
}
}
