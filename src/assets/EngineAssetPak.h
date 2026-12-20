#pragma once
#include "assets/AssetID.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <vector>

// The game archive: a TOC file (header + one 128-byte record per entry, sorted by AssetID) and a payload file (header + entry
// bytes). Format v2 (M-14): entries may lie in any order on disk, have no per-entry size cap, and are stored either as is
// (codec 0) or as independent 64 KiB zstd blocks behind a block table (codec 1). Archives written as v1 still read.
// The format is described in full at the top of EngineAssetPak.cpp.
namespace EngineAssetPak
{
    enum class Type : std::uint32_t { Mesh = 1, Texture = 2, Material = 3, Scene = 4, Shader = 5, Resource = 6 };
    enum class Codec : std::uint8_t { Stored = 0, Zstd = 1 };
    using Digest = std::array<std::byte, 32>;
    inline constexpr std::uint64_t BlockBytes = 64 * 1024;

    // Archive-wide sanity limits. The format has no per-entry cap: how large an entry a loader accepts is the loader's own
    // budget (CookedMesh::Policy, CookedSurface::TextureLimit, ...), checked against Entry::uncompressedBytes before reading.
    struct Limits
    {
        std::uint64_t entries = 65536, tocBytes = 16 * 1024 * 1024;
        std::uint64_t archiveBytes = 64ull * 1024 * 1024 * 1024;
    };
    struct PreparedAsset
    {
        AssetID id;
        Type type;
        std::uint32_t payloadVersion;
        std::uint64_t generation;
        std::span<const std::byte> bytes;
        std::uint32_t alignment = 16;
    };
    struct Entry
    {
        AssetID id;
        Type type;
        std::uint32_t payloadVersion;
        // storedBytes: on disk (block table and blocks for zstd); uncompressedBytes: what Read returns.
        std::uint64_t generation, offset, storedBytes, uncompressedBytes;
        std::uint32_t alignment;
        // SHA-256 of the decoded bytes, whatever the codec.
        Digest sha256;
        Codec codec = Codec::Stored;
        // Which of the archive's parts holds it (0: the archive itself).
        std::uint32_t part = 0;
    };

    // A game too large for one archive goes on in further ones beside it: Game.toc is followed by Game.2.toc, Game.3.toc and so on
    // (PartPath), each a complete archive. The first lists the others by identity in the entry PartsID. Reader::Open opens them all.
    inline constexpr std::uint32_t MaximumParts = 256;
    AssetID PartsID();
    // `part` counts from 0, the archive itself.
    std::filesystem::path PartPath(const std::filesystem::path& archive, std::uint32_t part);

    struct WriteOptions
    {
        // Compress with zstd where it saves at least minimumSaving of the entry; otherwise the entry is stored.
        bool compress = false;
        int level = 9;
        double minimumSaving = 0.10;
        // Past the limits, go on in a further part instead of failing.
        bool parts = false;
    };

    // An entry's on-disk form, made by Encode. Encoding is independent of the archive, so several threads may encode while
    // one thread appends. compressed is empty when the entry is stored: the writer then writes the asset's own bytes.
    struct EncodedEntry
    {
        Codec codec = Codec::Stored;
        Digest sha256{};
        std::uint64_t decodedBytes = 0;
        std::vector<std::byte> compressed;
    };
    EncodedEntry Encode(std::span<const std::byte> bytes, const WriteOptions& options);

    // Streaming writer. Begin creates <toc>.writing and <payload>.writing (refusing stale ones), Append writes each entry's
    // bytes as it comes and keeps only its record, Commit sorts the records, writes the TOC, patches the payload header and
    // publishes payload then TOC. A writer destroyed before Commit, or whose Commit fails, deletes its own .writing files.
    // Not thread-safe: one thread appends. Throws std::runtime_error on invalid input, limits or IO failure.
    class Writer
    {
    public:
        Writer();
        ~Writer();
        Writer(Writer&&) noexcept;
        Writer& operator=(Writer&&) noexcept;
        Writer(const Writer&) = delete;
        Writer& operator=(const Writer&) = delete;

        static Writer Begin(const std::filesystem::path& toc, const std::filesystem::path& payload, const Limits& limits = {},
            const WriteOptions& options = {});
        // Encodes (per the writer's options) and appends.
        const Entry& Append(const PreparedAsset& asset);
        // Appends an entry already encoded from asset.bytes (asset.bytes are still the decoded bytes; they are written only
        // when the entry is stored).
        const Entry& Append(const PreparedAsset& asset, const EncodedEntry& encoded);
        void Commit();

        // Over all parts.
        std::size_t EntryCount() const noexcept;
        std::uint64_t PayloadBytes() const noexcept;
        std::uint32_t PartCount() const noexcept;

    private:
        struct State;
        std::unique_ptr<State> m_state;
        // The further parts, in order.
        std::vector<std::unique_ptr<State>> m_parts;
    };

    // Writes a whole archive from in-memory payloads in AssetID order (tests and small tools). Inputs must remain stable
    // during Write. Explicit paths: no filename extension participates in format identity.
    void Write(const std::filesystem::path& toc, const std::filesystem::path& payload,
        std::span<const PreparedAsset> assets, const Limits& limits = {}, const WriteOptions& options = {});

    class Reader
    {
    public:
        static Reader Open(const std::filesystem::path& toc, const std::filesystem::path& payload, const Limits& limits = {});
        std::span<const Entry> Entries() const noexcept;
        const Entry* Lookup(const AssetID& id) const noexcept;
        const Digest& Identity() const noexcept;
        std::uint32_t FormatVersion() const noexcept;
        std::uint32_t PartCount() const noexcept;
        // The whole decoded entry, checked against its SHA-256. Allocates Entry::uncompressedBytes: callers admit that
        // size against their own budget first. Safe to call from several threads.
        std::vector<std::byte> Read(const AssetID& id) const;
        // Decoded bytes [offset, offset + out.size()) of an entry into the caller's buffer, decoding only the blocks that
        // range touches. Checks the block table and each block's decoded size, but not the entry's SHA-256 (that needs every
        // byte; Read checks it). Safe to call from several threads.
        void ReadRange(const AssetID& id, std::uint64_t offset, std::span<std::byte> out) const;
    private:
        struct State;
        explicit Reader(std::shared_ptr<State> state) : m_state(std::move(state)) {}
        std::shared_ptr<State> m_state;
    };
}
