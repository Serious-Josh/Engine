#pragma once

// Threads: the `.strands` sidecar (design 3.7, T16), which holds a Thread Set's settled shapes. The shapes belong to exactly the
// threads they were settled from: the file carries a key (a hash of those threads' smooth paths) and is used only while the set
// still generates the same threads, so any edit that changes a thread falls back to the unsettled shapes until Settle runs again.
// The key is also in the file name, so every settle writes a new file and undo returns to the previous one.

#include "Math/Vector3.h"
#include "Renderer/Geometry/ThreadMeshGenerator.h"
#include "assets/ImportedMesh.h"
#include "Scene/ThreadSetGenerator.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Threads
{
struct Strands
{
    std::uint64_t key = 0;
    // One shape per generated thread, in GenerateThreads order (same point count as its smooth path).
    std::vector<std::vector<Vector3>> shapes;
};

// Hash of the generated threads (kind, reference, smooth points): what settled shapes must match.
std::uint64_t StrandsKey(std::span<const GeneratedThread> threads) noexcept;

// Project-relative reference of a set's sidecar for `key`: Threads/<object id>-<key in hex>.strands.
std::string StrandsReference(std::string_view objectID, std::uint64_t key);
// The key written into a reference by StrandsReference, or none.
std::optional<std::uint64_t> StrandsReferenceKey(std::string_view reference) noexcept;
// The sidecar's path under the project root, or none when the reference is absolute or leaves the project.
std::optional<std::filesystem::path> ResolveStrands(const std::filesystem::path& projectRoot, std::string_view reference);

bool WriteStrands(const std::filesystem::path& path, const Strands& strands, std::string& error);
std::optional<Strands> ReadStrands(const std::filesystem::path& path, std::string& error);

// The settled shapes for `threads` from the set's sidecar when it exists and matches them (otherwise empty, with the reason in
// `why` when given): what BuildTubeInputs takes as `settled`.
std::vector<std::vector<Vector3>> LoadMatchingStrands(const std::filesystem::path& projectRoot, std::string_view reference,
    std::span<const GeneratedThread> threads, std::string* why = nullptr);
// Everything a Thread Set draws, as cell meshes: its threads, settled from the sidecar when it matches, as tubes merged into cells.
// `materials` receives the material ids the cells' slots index. The Editor's cell presenter and Build Game's bake share this, so a
// packaged game shows exactly the Editor's cells. `unsettled` receives why a set with a sidecar reference draws unsettled.
std::vector<CellMesh> BuildSetCells(const ThreadSetData& data, const std::filesystem::path& projectRoot, std::vector<std::string>& materials,
    std::size_t* threadCount = nullptr, std::string* unsettled = nullptr);

// Foliage wind (Threads sway): a cell's wind on the geometry made from it, when any thread of the cell moves: the Thread profile,
// its per-vertex span stream and its spans' GPU records. The presenter and Build Game's bake both use it.
void AttachCellWind(const CellMesh& cell, ImportedMesh& geometry);
} // namespace Threads
