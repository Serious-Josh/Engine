#pragma once

#include <filesystem>
#include <string>
#include <string_view>

// Mesh loading P4 (design §6.4, decision L6): each source file is SHA-256 hashed once per process. The digest is
// remembered under the file's identity (volume serial, file index, size and last-write time) as read from an open handle,
// and any later consumer holding a read pin on the same identity reuses it instead of hashing the bytes again.
//
// The trade, accepted in L6: a write that keeps the size and the last-write time identical would go unnoticed. Every
// consumer still pins the file (no writer can open it meanwhile) and compares its identity. Thread-safe.
namespace SourceDigestMemo
{
    // The identity of the open file `handle` (a Windows HANDLE) as
    // "<volume>:<index high>:<index low>:<size>:<write time high>:<write time low>"; empty when it cannot be read.
    std::string Identity(void* handle);

    // The digest remembered for `path` at `identity`, or empty.
    std::string Find(const std::filesystem::path& path, std::string_view identity);

    void Store(const std::filesystem::path& path, std::string_view identity, std::string digest);

    // The digest of `path`, which the caller holds open as `pinned` with writers excluded: remembered, or hashed now and
    // remembered.
    std::string Digest(const std::filesystem::path& path, void* pinned);
}
