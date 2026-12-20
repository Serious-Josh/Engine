#include "assets/ProjectMeshDiskCache.h"

#include "Core/StreamingIO.h"
#include "assets/CookedMesh.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#include <Windows.h>

namespace
{
    // Encoded entries carry a header, metadata and alignment beyond the geometry itself.
    constexpr std::size_t EncodingOverheadBytes = 32 * 1024 * 1024;

    CookedMesh::Policy PolicyFor(std::size_t geometryByteLimit)
    {
        CookedMesh::Policy policy;
        policy.maxDecodedBytes = geometryByteLimit;
        policy.maxPayloadBytes = geometryByteLimit + EncodingOverheadBytes;
        return policy;
    }

    // FNV-1a over the import inputs other than the source content.
    std::uint64_t ImportKey(std::uint32_t importerRevision, MeshUVOrientation uvPolicy, const MeshImportUnits& units,
        std::uint64_t levelFilesDigest)
    {
        std::uint64_t hash = 1469598103934665603ull;
        const auto mix = [&hash](const void* data, std::size_t bytes)
        {
            const auto* values = static_cast<const unsigned char*>(data);

            for (std::size_t i = 0; i < bytes; ++i)
            {
                hash = (hash ^ values[i]) * 1099511628211ull;
            }
        };

        const std::uint32_t uv = static_cast<std::uint32_t>(uvPolicy);
        const std::uint32_t unitMode = static_cast<std::uint32_t>(units.mode);
        const std::uint32_t cookCompatibility = CookedMesh::V1::CookCompatibility;
        mix(&importerRevision, sizeof(importerRevision));
        mix(&uv, sizeof(uv));
        mix(&unitMode, sizeof(unitMode));
        mix(&units.scale, sizeof(units.scale));
        mix(&cookCompatibility, sizeof(cookCompatibility));
        mix(&units.vertexColors, sizeof(units.vertexColors));
        mix(&units.vertexColorSpace, sizeof(units.vertexColorSpace));
        mix(&units.levels, sizeof(units.levels));
        mix(&units.levelBias, sizeof(units.levelBias));
        // Foliage wind: the import analysis reads the profile and its options.
        const std::uint32_t windProfile = static_cast<std::uint32_t>(units.wind.profile);
        const std::uint32_t windAnchor = static_cast<std::uint32_t>(units.wind.anchor);
        const std::uint32_t windFromColors = units.wind.fromVertexColors ? 1u : 0u;
        mix(&windProfile, sizeof(windProfile));
        mix(&windAnchor, sizeof(windAnchor));
        mix(&units.wind.stiffness, sizeof(units.wind.stiffness));
        mix(&windFromColors, sizeof(windFromColors));
        const std::uint32_t windKind = static_cast<std::uint32_t>(units.wind.kind);
        mix(&windKind, sizeof(windKind));
        mix(&units.wind.bend, sizeof(units.wind.bend));
        mix(&units.wind.branches, sizeof(units.wind.branches));
        mix(&units.wind.flutter, sizeof(units.wind.flutter));
        mix(&levelFilesDigest, sizeof(levelFilesDigest));

        // Entries from before the cook carried displacement adjacency import again (rather than build it on every load).
        const std::uint32_t contentRevision = 1;
        mix(&contentRevision, sizeof(contentRevision));
        return hash;
    }

    void RemoveQuietly(const std::filesystem::path& path)
    {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
    }
}

namespace ProjectMeshDiskCache
{
    bool Enabled()
    {
        static const bool enabled = []
        {
            // The importer comparison switch (ENGINE_FBX_IMPORTER) produces other geometry under the same key.
            const char* value = std::getenv("ENGINE_MESH_DISK_CACHE");
            return (!value || std::strcmp(value, "0") != 0) && !std::getenv("ENGINE_FBX_IMPORTER");
        }();

        return enabled;
    }

    std::filesystem::path CacheDirectory(const std::filesystem::path& projectRoot)
    {
        return projectRoot / "Cache" / "Meshes";
    }

    std::filesystem::path EntryPath(const std::filesystem::path& projectRoot, std::string_view sourceDigestHex,
        std::uint32_t importerRevision, MeshUVOrientation uvPolicy, const MeshImportUnits& units,
        std::uint64_t levelFilesDigest)
    {
        char key[17]{};
        std::snprintf(key, sizeof(key), "%016llx",
            static_cast<unsigned long long>(ImportKey(importerRevision, uvPolicy, units, levelFilesDigest)));
        return CacheDirectory(projectRoot) / (std::string(sourceDigestHex) + "-" + key + ".emesh");
    }

    std::optional<ImportedMesh> Read(const std::filesystem::path& entry, std::size_t geometryByteLimit)
    {
        const CookedMesh::Policy policy = PolicyFor(geometryByteLimit);
        std::vector<std::byte> payload;

        // The file is closed again before a damaged entry is removed below.
        try
        {
            const StreamingIO::File file(entry);

            if (file.Size() == 0 || file.Size() > policy.maxPayloadBytes)
            {
                return std::nullopt;
            }

            payload.resize(static_cast<std::size_t>(file.Size()));
            StreamingIO::Read(file, 0, payload);
        }
        catch (const std::runtime_error&)
        {
            return std::nullopt;
        }

        auto decoded = CookedMesh::Decode(payload, policy);

        if (decoded.status != CookedMesh::Status::Success || !decoded.geometry)
        {
            // Over the limit is not corruption: a later run with a larger limit can still use the entry.
            if (decoded.status != CookedMesh::Status::AdmissionLimit && decoded.status != CookedMesh::Status::AllocationFailure)
            {
                RemoveQuietly(entry);
            }

            return std::nullopt;
        }

        // Decode allocated a non-const ImportedMesh and `decoded` holds the only reference, so its buffers can be moved out
        // instead of copied.
        return std::move(const_cast<ImportedMesh&>(*decoded.geometry));
    }

    bool Write(const std::filesystem::path& entry, const ImportedMesh& geometry, std::size_t geometryByteLimit)
    {
        const auto encoded = CookedMesh::Encode(geometry, PolicyFor(geometryByteLimit));

        if (encoded.status != CookedMesh::Status::Success)
        {
            return false;
        }

        return WriteEncoded(entry, encoded.payload);
    }

    bool WriteEncoded(const std::filesystem::path& entry, std::span<const std::byte> payload)
    {
        std::error_code error;
        std::filesystem::create_directories(entry.parent_path(), error);

        if (error)
        {
            return false;
        }

        // Unique per writer: two jobs preparing the same source write separate temporaries; the last rename wins with
        // identical bytes.
        static std::atomic<std::uint64_t> sequence{0};
        auto temporary = entry;
        temporary += ".tmp" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(sequence.fetch_add(1));

        {
            std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
            file.write(reinterpret_cast<const char*>(payload.data()), static_cast<std::streamsize>(payload.size()));

            if (!file.flush())
            {
                file.close();
                RemoveQuietly(temporary);
                return false;
            }
        }

        std::filesystem::rename(temporary, entry, error);

        if (error)
        {
            // Typically the entry is open for reading by another job; it already holds the same bytes.
            RemoveQuietly(temporary);
            return false;
        }

        return true;
    }
}
