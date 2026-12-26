#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

// Editor speed P1 (decision T1, 2026-12-22): a persistent SHA-256 per source file, trusted while the file's size and last-write
// time are unchanged and computed again once either changes (Godot's rule, and the texture thumbnails' own key).
//
// One store per project, saved under %LOCALAPPDATA%\Engine\ContentDigests\<project hash>\ beside the material and texture
// thumbnail caches. OpenProject loads it on a background thread; changes are written back by that thread after a short quiet
// period, through a temporary file renamed into place. Lookups are thread safe. Hashing (Digest on a miss) reads the whole
// file: call it from worker threads only. With no project open, digests are remembered in memory for the session only.
//
// The trade, accepted in T1: a write that keeps both the size and the last-write time identical keeps the old digest. Callers
// that must never trust timestamps alone (cooking, preparation services) reuse a digest only through FindChanged, which also
// requires the file ID and the NTFS change journal, or else the NTFS change time, it was saved with
// (SourceDigestMemo::ChangeIdentity).
namespace ContentDigestCache
{
    // The stat of a file as the store keys it (size, last-write time in file_time_type ticks).
    struct Stat
    {
        std::uintmax_t size = 0;
        std::int64_t modified = 0;
        bool operator==(const Stat&) const = default;
    };

    // Throws std::filesystem::filesystem_error when the file cannot be inspected.
    Stat Inspect(const std::filesystem::path& path);

    // Opens (and starts loading in the background) the store of `projectRoot`, canonicalized by the caller. Opening the
    // project that is already open does nothing; another project first writes and closes the previous store.
    void OpenProject(const std::filesystem::path& projectRoot);

    // Writes any unsaved change now and closes the store (shutdown, tests).
    void Close();

    // The remembered digest of `path` at `stat`, or empty. Never reads the file.
    std::string Find(const std::filesystem::path& path, const Stat& stat);

    // Remembers a digest computed elsewhere (a hasher that already read the whole file at `stat`). `change` is the file's
    // SourceDigestMemo::ChangeIdentity when the hasher read it (file ID + NTFS change journal, or else NTFS change time), else empty.
    void Store(const std::filesystem::path& path, const Stat& stat, std::string digest, std::string change = {});

    // Build Game rule (Josh 2026-12-23): the remembered digest of `path` only when it was saved with exactly this non-empty
    // change identity at `stat`, else empty. Never reads the file.
    std::string FindChanged(const std::filesystem::path& path, const Stat& stat, std::string_view change);

    // The digest of `path`: remembered for its current stat, else hashed now and remembered. Worker threads only. Waits (at
    // most `loadWait`) for an opening store to finish loading before hashing a file it may already know. Throws when the file
    // cannot be read or changes while it is hashed.
    std::string Digest(const std::filesystem::path& path,
        std::chrono::milliseconds loadWait = std::chrono::milliseconds(5000));

    // Waits (at most `timeout`) for an opening store to finish loading; true once loaded or when no store is open.
    bool WaitUntilLoaded(std::chrono::milliseconds timeout);

    // Forgets `path` (a watcher saw it change).
    void Invalidate(const std::filesystem::path& path);

    // Assets in any folder (D7): the last digest known for `path` whatever its stat, including one forgotten or moved away
    // this session; empty when none. Never reads the file.
    std::string FindLatest(const std::filesystem::path& path);

    // A file was renamed or moved (same content, size and last-write time): its entry follows it, no rehash.
    void Move(const std::filesystem::path& from, const std::filesystem::path& to);

    // Diagnostics and tests.
    struct Statistics
    {
        std::uint64_t hits = 0;
        std::uint64_t misses = 0;
        // FindChanged (Build Game rule).
        std::uint64_t changeHits = 0;
        std::uint64_t changeMisses = 0;
        std::uint64_t hashedFiles = 0;
        std::uint64_t hashedBytes = 0;
        std::uint64_t loadedEntries = 0;
        std::uint64_t writes = 0;
        std::size_t entries = 0;
        bool loaded = false;
    };
    Statistics GetStatistics();

    // The file the open store is saved in (empty when none is open or %LOCALAPPDATA% is unusable).
    std::filesystem::path StoreFile();
}
