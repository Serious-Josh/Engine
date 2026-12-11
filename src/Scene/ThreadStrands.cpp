#include "Scene/ThreadStrands.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <system_error>

namespace Threads
{
namespace
{
constexpr std::array<char, 8> Magic{'E', 'N', 'G', 'S', 'T', 'R', 'N', 'D'};
constexpr std::uint32_t Version = 1;
// A sanity cap on one file: far above any real set (10k spans), so a corrupt count never allocates gigabytes.
constexpr std::uint64_t MaximumPoints = 64ull * 1024 * 1024;

struct Hash
{
    std::uint64_t value = 1469598103934665603ull;

    void Bytes(const void* data, std::size_t size) noexcept
    {
        const auto* bytes = static_cast<const unsigned char*>(data);

        for(std::size_t index = 0; index < size; ++index)
        {
            value = (value ^ bytes[index]) * 1099511628211ull;
        }
    }

    template<typename T>
    void Value(const T& item) noexcept
    {
        Bytes(&item, sizeof(item));
    }
};

template<typename T>
void Put(std::ofstream& out, const T& value)
{
    out.write(reinterpret_cast<const char*>(&value), sizeof(value));
}

template<typename T>
bool Get(std::ifstream& in, T& value)
{
    return static_cast<bool>(in.read(reinterpret_cast<char*>(&value), sizeof(value)));
}
} // namespace

std::uint64_t StrandsKey(std::span<const GeneratedThread> threads) noexcept
{
    Hash hash;
    hash.Value(static_cast<std::uint64_t>(threads.size()));

    for(const GeneratedThread& thread : threads)
    {
        hash.Value(static_cast<std::uint8_t>(thread.kind));
        hash.Value(thread.ref.fromFill);
        hash.Value(thread.ref.id);
        hash.Value(thread.ref.index);
        hash.Value(static_cast<std::uint64_t>(thread.smooth.size()));

        for(const Vector3& point : thread.smooth)
        {
            hash.Value(point.x);
            hash.Value(point.y);
            hash.Value(point.z);
        }
    }

    return hash.value;
}

std::string StrandsReference(std::string_view objectID, std::uint64_t key)
{
    char hex[17] = {};
    std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(key));
    return "Threads/" + std::string(objectID) + "-" + hex + ".strands";
}

std::optional<std::uint64_t> StrandsReferenceKey(std::string_view reference) noexcept
{
    constexpr std::string_view suffix = ".strands";

    if(reference.size() < suffix.size() + 17 || reference.substr(reference.size() - suffix.size()) != suffix ||
        reference[reference.size() - suffix.size() - 17] != '-')
    {
        return std::nullopt;
    }

    std::uint64_t key = 0;

    for(const char c : reference.substr(reference.size() - suffix.size() - 16, 16))
    {
        const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;

        if(digit < 0)
        {
            return std::nullopt;
        }

        key = (key << 4) | static_cast<std::uint64_t>(digit);
    }

    return key;
}

std::optional<std::filesystem::path> ResolveStrands(const std::filesystem::path& projectRoot, std::string_view reference)
{
    const std::filesystem::path relative = std::filesystem::path(std::string(reference)).lexically_normal();

    // A root name (C:) or root directory (/p, which is not is_absolute() on Windows) leaves the project.
    if(reference.empty() || relative.is_absolute() || relative.has_root_name() || relative.has_root_directory() || relative.empty() ||
        *relative.begin() == "..")
    {
        return std::nullopt;
    }

    return projectRoot / relative;
}

bool WriteStrands(const std::filesystem::path& path, const Strands& strands, std::string& error)
{
    std::error_code code;
    std::filesystem::create_directories(path.parent_path(), code);

    if(code)
    {
        error = "Could not create " + path.parent_path().string() + ": " + code.message();
        return false;
    }

    // Written beside the target and renamed over it, so a failed write never leaves half a file under the real name.
    const std::filesystem::path temporary = path.string() + ".tmp";
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);

        if(!out)
        {
            error = "Could not write " + temporary.string();
            return false;
        }

        out.write(Magic.data(), static_cast<std::streamsize>(Magic.size()));
        Put(out, Version);
        Put(out, strands.key);
        Put(out, static_cast<std::uint64_t>(strands.shapes.size()));

        for(const std::vector<Vector3>& shape : strands.shapes)
        {
            Put(out, static_cast<std::uint64_t>(shape.size()));

            for(const Vector3& point : shape)
            {
                const float xyz[3] = {point.x, point.y, point.z};
                out.write(reinterpret_cast<const char*>(xyz), sizeof(xyz));
            }
        }

        if(!out.flush())
        {
            error = "Could not finish writing " + temporary.string();
            return false;
        }
    }

    std::filesystem::rename(temporary, path, code);

    if(code)
    {
        error = "Could not store " + path.string() + ": " + code.message();
        return false;
    }

    return true;
}

std::optional<Strands> ReadStrands(const std::filesystem::path& path, std::string& error)
{
    std::ifstream in(path, std::ios::binary);

    if(!in)
    {
        error = "missing " + path.string();
        return std::nullopt;
    }

    std::array<char, 8> magic{};
    std::uint32_t version = 0;
    Strands strands;
    std::uint64_t count = 0;

    if(!in.read(magic.data(), static_cast<std::streamsize>(magic.size())) || magic != Magic || !Get(in, version) ||
        version != Version || !Get(in, strands.key) || !Get(in, count) || count > MaximumPoints)
    {
        error = "not a version 1 strands file: " + path.string();
        return std::nullopt;
    }

    std::uint64_t total = 0;
    strands.shapes.resize(static_cast<std::size_t>(count));

    for(std::vector<Vector3>& shape : strands.shapes)
    {
        std::uint64_t points = 0;

        if(!Get(in, points) || (total += points) > MaximumPoints)
        {
            error = "truncated strands file: " + path.string();
            return std::nullopt;
        }

        shape.resize(static_cast<std::size_t>(points));

        for(Vector3& point : shape)
        {
            float xyz[3] = {};

            if(!in.read(reinterpret_cast<char*>(xyz), sizeof(xyz)) || !std::isfinite(xyz[0]) || !std::isfinite(xyz[1]) ||
                !std::isfinite(xyz[2]))
            {
                error = "truncated or invalid strands file: " + path.string();
                return std::nullopt;
            }

            point = {xyz[0], xyz[1], xyz[2]};
        }
    }

    return strands;
}

std::vector<std::vector<Vector3>> LoadMatchingStrands(const std::filesystem::path& projectRoot, std::string_view reference,
    std::span<const GeneratedThread> threads, std::string* why)
{
    const auto fail = [why](std::string reason)
    {
        if(why)
        {
            *why = std::move(reason);
        }

        return std::vector<std::vector<Vector3>>{};
    };

    if(reference.empty())
    {
        return fail("not settled");
    }

    const std::uint64_t key = StrandsKey(threads);
    const std::optional<std::uint64_t> named = StrandsReferenceKey(reference);

    if(named && *named != key)
    {
        return fail("settled shapes are out of date");
    }

    const auto path = ResolveStrands(projectRoot, reference);

    if(!path)
    {
        return fail("strands reference leaves the project");
    }

    std::string error;
    std::optional<Strands> strands = ReadStrands(*path, error);

    if(!strands)
    {
        return fail(error);
    }

    if(strands->key != key || strands->shapes.size() != threads.size())
    {
        return fail("settled shapes are out of date");
    }

    for(std::size_t index = 0; index < threads.size(); ++index)
    {
        if(!strands->shapes[index].empty() && strands->shapes[index].size() != threads[index].smooth.size())
        {
            return fail("settled shapes do not match the threads");
        }
    }

    return std::move(strands->shapes);
}

std::vector<CellMesh> BuildSetCells(const ThreadSetData& data, const std::filesystem::path& projectRoot, std::vector<std::string>& materials,
    std::size_t* threadCount, std::string* unsettled)
{
    const std::vector<GeneratedThread> threads = GenerateThreads(data);

    if(threadCount)
    {
        *threadCount = threads.size();
    }

    std::string why;
    const std::vector<std::vector<Vector3>> settled = data.strandsFile.empty() ? std::vector<std::vector<Vector3>>{} :
        LoadMatchingStrands(projectRoot, data.strandsFile, threads, &why);

    if(unsettled)
    {
        *unsettled = !data.strandsFile.empty() && settled.empty() ? why : std::string();
    }

    materials.clear();
    const std::vector<ThreadGeometryInput> inputs = BuildTubeInputs(threads, materials, settled);
    std::vector<std::string> names;

    for(std::size_t i = 0; i < materials.size(); ++i)
    {
        names.push_back("Thread Material " + std::to_string(i + 1));
    }

    return BuildCells(inputs, names);
}

void AttachCellWind(const CellMesh& cell, ImportedMesh& geometry)
{
    if(cell.windSpans.empty() || cell.windStream.size() != geometry.vertices.size())
    {
        return;
    }

    geometry.wind.profile = MeshWindProfile::Thread;
    geometry.windStream = cell.windStream;
    geometry.threadWindSpans.resize(cell.windSpans.size() * WindSpanFloats);

    for(std::size_t span = 0; span < cell.windSpans.size(); ++span)
    {
        PackWindSpan(cell.windSpans[span], &geometry.threadWindSpans[span * WindSpanFloats]);
    }
}
} // namespace Threads
