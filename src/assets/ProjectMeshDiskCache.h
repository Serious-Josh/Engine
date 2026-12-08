#pragma once

#include "assets/ImportedMesh.h"
#include "assets/MeshImportUnits.h"
#include "assets/MeshPreparationPolicy.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string_view>

// Persistent prepared-mesh cache (mesh loading design §6.3, decisions L4/L5): Cache/Meshes under the project root, one
// CookedMesh v1 file per prepared FBX. The folder is disposable; anything missing is imported again and rewritten.
//
// Entries are content-addressed like Cache/Textures: the file name is the source's SHA-256 plus a key over everything
// else the import depends on (importer revision, UV policy, import units, level files, cook compatibility). A changed source or a new
// importer revision therefore never finds an old entry. Safe from any thread; no registry, scene or GPU access.
namespace ProjectMeshDiskCache
{
    // False when the process starts with ENGINE_MESH_DISK_CACHE=0 (measurements of uncached loads) or with the importer
    // comparison switch ENGINE_FBX_IMPORTER set: nothing is read or written.
    bool Enabled();

    std::filesystem::path CacheDirectory(const std::filesystem::path& projectRoot);

    std::filesystem::path EntryPath(const std::filesystem::path& projectRoot, std::string_view sourceDigestHex,
        std::uint32_t importerRevision, MeshUVOrientation uvPolicy, const MeshImportUnits& units,
        std::uint64_t levelFilesDigest);

    // The decoded geometry (without silhouette edges), or nothing when the entry is missing, unreadable or larger than
    // `geometryByteLimit`. An entry that fails to decode is deleted, so the next import replaces it.
    std::optional<ImportedMesh> Read(const std::filesystem::path& entry, std::size_t geometryByteLimit);

    // Encodes `geometry` and writes it through a temporary file renamed into place, so a crash never leaves a partial
    // entry. False (and nothing written) when the geometry cannot be encoded or the file cannot be written.
    bool Write(const std::filesystem::path& entry, const ImportedMesh& geometry, std::size_t geometryByteLimit);

    // The same for a payload already encoded with CookedMesh::Encode (M-14: Build Game cooks a mesh once and writes the
    // same bytes to its archive and to this cache).
    bool WriteEncoded(const std::filesystem::path& entry, std::span<const std::byte> payload);
}
