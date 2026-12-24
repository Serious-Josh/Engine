#pragma once

#include <filesystem>
#include <string>
#include <string_view>

// Mesh loading P4 (design §6.4, decision L6): each source file is SHA-256 hashed once per process. The digest is
// remembered under the file's identity (volume serial, file index, size and last-write time) as read from an open handle,
// and any later consumer holding a read pin on the same identity reuses it instead of hashing the bytes again.
//
// The trade, accepted in L6: a write that keeps the size and the last-write time identical would go unnoticed within one
// process. Every consumer still pins the file (no writer can open it meanwhile) and compares its identity. Across sessions a
// digest is reused only through ChangeIdentity (file ID + the NTFS change journal, or else the NTFS change time). Thread-safe.
namespace SourceDigestMemo
{
    // The identity of the open file `handle` (a Windows HANDLE) as
    // "<volume>:<index high>:<index low>:<size>:<write time high>:<write time low>"; empty when it cannot be read.
    std::string Identity(void* handle);

    // The digest remembered for `path` at `identity`, or empty.
    std::string Find(const std::filesystem::path& path, std::string_view identity);

    void Store(const std::filesystem::path& path, std::string_view identity, std::string digest);

    // Josh 2026-12-23 (Build Game reuse rule): the identity above plus proof of the file's last change, from the NTFS change
    // journal, or else the NTFS change time. Journal form: the file's USN (NTFS advances it on every write whatever happens to
    // the last-write time) and, when readable, the volume's journal id. Fallback where the journal is off (common on data
    // drives): the 64-bit volume serial, 128-bit file ID, size and change time (":ctime"), which NTFS sets itself on every write
    // and which copy tools do not restore. Empty on other file systems (FAT, exFAT, network shares): such a file is always hashed.
    std::string ChangeIdentity(void* handle);

    enum class Reuse
    {
        // This process's memo, then the project's saved digest when its change identity matches.
        Saved,
        // Hash the whole file now (Build Game "Check every file"); the result still refreshes both stores.
        None
    };

    // The digest of `path`, which the caller holds open as `pinned` with writers excluded: remembered (per `reuse`), or hashed
    // now and remembered in this process and in the project's saved store (ContentDigestCache) with its change identity.
    std::string Digest(const std::filesystem::path& path, void* pinned, Reuse reuse = Reuse::Saved);
}
