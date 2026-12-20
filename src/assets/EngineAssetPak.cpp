#include "assets/EngineAssetPak.h"

#include "Core/StreamingIO.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <bcrypt.h>
#include <zstd.h>
#include <algorithm>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <utility>
#pragma comment(lib, "bcrypt.lib")

// Format (all integers little-endian):
//
// TOC file: 64-byte header, then one 128-byte record per entry, sorted by AssetID text.
//   header: magic "ENGTOC01", u32 version (1 or 2), u32 header size (64), u64 payload file size, u64 entry count,
//           32-byte identity = SHA-256 of the TOC with this field zeroed.
//   record: 36-byte AssetID text, u32 type, u32 payload version, u32 alignment, u64 generation, u64 offset, u64 stored
//           bytes, u64 uncompressed bytes, 32-byte SHA-256 of the decoded bytes, then 16 reserved bytes:
//           byte 112 codec (v2; 0 stored, 1 zstd), byte 113 block shift (v2; 16 for zstd, else 0), the rest zero.
// Payload file: 64-byte header (magic "ENGPAK01", same version, size, count and identity as the TOC), then entries.
//
// v1: entries lie in TOC order, each at the aligned end of the previous one; every entry is stored.
// v2: entries lie in any order. Sorted by offset, each starts at the aligned end of the previous one (no gaps beyond
//     alignment padding, no overlap) and the last ends at the end of the file.
//     A zstd entry of U decoded bytes is N = ceil(U / 64 KiB) blocks. Its stored bytes are a block table of N u64 values
//     (the end of each block, counted from the end of the table) followed by the blocks. Block k decodes to
//     min(64 KiB, U - k * 64 KiB) bytes; a block stored at exactly that size is raw, a shorter one is one zstd frame.
//     The table lives in the payload so the TOC record stays 128 bytes.
//
// An archive in parts: the first part has a Resource entry PartsID of payload version 1, the 32-byte identities of parts 2, 3, ...
// in order. Each of those is an archive of its own in the files PartPath names. No asset is in two parts.
namespace EngineAssetPak
{
namespace
{
constexpr size_t HeaderBytes = 64;
constexpr size_t EntryBytes = 128;
constexpr std::uint32_t FormatV1 = 1;
constexpr std::uint32_t FormatV2 = 2;
constexpr std::uint32_t BlockShift = 16;
static_assert(BlockBytes == (std::uint64_t{1} << BlockShift));
constexpr char TocMagic[] = "ENGTOC01";
constexpr char PakMagic[] = "ENGPAK01";
// Fixed offsets are shared by the TOC reader and writer; no native struct is serialized.
constexpr size_t HeaderVersionOffset = 8;
constexpr size_t HeaderSizeOffset = 12;
constexpr size_t HeaderPayloadBytesOffset = 16;
constexpr size_t HeaderEntryCountOffset = 24;
constexpr size_t HeaderIdentityOffset = 32;
constexpr size_t EntryTypeOffset = 36;
constexpr size_t EntryPayloadVersionOffset = 40;
constexpr size_t EntryAlignmentOffset = 44;
constexpr size_t EntryGenerationOffset = 48;
constexpr size_t EntryPayloadOffset = 56;
constexpr size_t EntryStoredBytesOffset = 64;
constexpr size_t EntryUncompressedBytesOffset = 72;
constexpr size_t EntryDigestOffset = 80;
constexpr size_t EntryCodecOffset = 112;
constexpr size_t EntryBlockShiftOffset = 113;
constexpr size_t EntryReservedOffset = 114;
constexpr size_t EntryEndOffset = 128;

void Require(bool condition, const char* message)
{
    if (!condition)
    {
        throw std::runtime_error(message);
    }
}

struct File
{
    HANDLE handle = INVALID_HANDLE_VALUE;

    File() = default;

    File(const std::filesystem::path& path, bool write = false)
    {
        handle = CreateFileW(path.c_str(), write ? GENERIC_WRITE : GENERIC_READ, FILE_SHARE_READ, nullptr,
                             write ? CREATE_NEW : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        Require(handle != INVALID_HANDLE_VALUE,
                "Archive file open failed (missing, locked or temporary file already exists).");
    }

    ~File()
    {
        Close();
    }

    File(const File&) = delete;
    File& operator=(const File&) = delete;

    File& operator=(File&& other) noexcept
    {
        if (this != &other)
        {
            Close();
            handle = std::exchange(other.handle, INVALID_HANDLE_VALUE);
        }

        return *this;
    }

    void Close() noexcept
    {
        if (handle != INVALID_HANDLE_VALUE)
        {
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
        }
    }

    std::uint64_t Size() const
    {
        LARGE_INTEGER size{};
        Require(GetFileSizeEx(handle, &size) && size.QuadPart >= 0, "Archive size query failed.");
        return static_cast<std::uint64_t>(size.QuadPart);
    }

    // Positional IO: each call names its own offset, so concurrent readers of one handle need no lock.
    void Transfer(std::uint64_t offset, std::span<std::byte> bytes, bool write = false) const
    {
        while (!bytes.empty())
        {
            Require(offset <= INT64_MAX, "Archive offset overflow.");
            OVERLAPPED position{};
            position.Offset = static_cast<DWORD>(offset);
            position.OffsetHigh = static_cast<DWORD>(offset >> 32);
            DWORD done = 0;
            const DWORD count = static_cast<DWORD>(std::min<size_t>(bytes.size(), 8 * 1024 * 1024));
            Require(write ? WriteFile(handle, bytes.data(), count, &done, &position)
                          : ReadFile(handle, bytes.data(), count, &done, &position),
                    "Archive IO failed.");
            Require(done == count, "Truncated archive IO.");
            bytes = bytes.subspan(done);
            offset += done;
        }
    }

    void WriteAt(std::uint64_t offset, std::span<const std::byte> bytes) const
    {
        Transfer(offset, {const_cast<std::byte*>(bytes.data()), bytes.size()}, true);
    }
};

// Incremental SHA-256, so entries of any size hash without a ULONG-sized single call.
class Sha256
{
public:
    Sha256()
    {
        Require(BCryptOpenAlgorithmProvider(&m_algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 &&
                    BCryptCreateHash(m_algorithm, &m_hash, nullptr, 0, nullptr, 0, 0) >= 0,
                "SHA-256 unavailable.");
    }

    ~Sha256()
    {
        if (m_hash)
        {
            BCryptDestroyHash(m_hash);
        }

        if (m_algorithm)
        {
            BCryptCloseAlgorithmProvider(m_algorithm, 0);
        }
    }

    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;

    void Update(std::span<const std::byte> bytes)
    {
        while (!bytes.empty())
        {
            const ULONG count = static_cast<ULONG>(std::min<size_t>(bytes.size(), 1u << 30));
            Require(BCryptHashData(m_hash, reinterpret_cast<PUCHAR>(const_cast<std::byte*>(bytes.data())), count, 0) >= 0,
                    "SHA-256 failed.");
            bytes = bytes.subspan(count);
        }
    }

    Digest Finish()
    {
        Digest result{};
        Require(BCryptFinishHash(m_hash, reinterpret_cast<PUCHAR>(result.data()), 32, 0) >= 0, "SHA-256 failed.");
        return result;
    }

private:
    BCRYPT_ALG_HANDLE m_algorithm = nullptr;
    BCRYPT_HASH_HANDLE m_hash = nullptr;
};

Digest ComputeDigest(std::span<const std::byte> bytes)
{
    Sha256 hash;
    hash.Update(bytes);
    return hash.Finish();
}

void WriteUnsigned(std::span<std::byte> bytes, size_t offset, std::uint64_t value, size_t width)
{
    for (size_t byteIndex = 0; byteIndex < width; ++byteIndex)
    {
        bytes[offset + byteIndex] = std::byte((value >> (byteIndex * 8)) & 255);
    }
}

std::uint64_t ReadUnsigned(std::span<const std::byte> bytes, size_t offset, size_t width)
{
    std::uint64_t value = 0;
    for (size_t byteIndex = 0; byteIndex < width; ++byteIndex)
    {
        value |= std::uint64_t(std::to_integer<unsigned char>(bytes[offset + byteIndex])) << (byteIndex * 8);
    }
    return value;
}

bool IsValidAlignment(std::uint64_t alignment)
{
    return alignment && alignment <= 4096 && !(alignment & (alignment - 1));
}

bool IsSupportedType(std::uint64_t type)
{
    return type >= 1 && type <= 6;
}

std::uint64_t AlignOffset(std::uint64_t offset, std::uint64_t alignment)
{
    Require(offset <= UINT64_MAX - (alignment - 1), "Archive offset overflow.");
    return (offset + alignment - 1) & ~(alignment - 1);
}

std::uint32_t CheckHeader(std::span<const std::byte> bytes, const char* magic)
{
    Require(std::equal(bytes.begin(), bytes.begin() + 8, reinterpret_cast<const std::byte*>(magic)),
            "Invalid archive magic.");
    const auto version = static_cast<std::uint32_t>(ReadUnsigned(bytes, HeaderVersionOffset, 4));
    Require(version == FormatV1 || version == FormatV2, "Unsupported archive format version.");
    Require(ReadUnsigned(bytes, HeaderSizeOffset, 4) == HeaderBytes, "Invalid archive header size.");
    return version;
}

void InitializeHeader(std::span<std::byte> bytes, const char* magic, std::uint64_t size, std::uint64_t count)
{
    std::copy_n(reinterpret_cast<const std::byte*>(magic), 8, bytes.begin());
    WriteUnsigned(bytes, HeaderVersionOffset, FormatV2, 4);
    WriteUnsigned(bytes, HeaderSizeOffset, HeaderBytes, 4);
    WriteUnsigned(bytes, HeaderPayloadBytesOffset, size, 8);
    WriteUnsigned(bytes, HeaderEntryCountOffset, count, 8);
}

std::uint64_t BlockCount(std::uint64_t decodedBytes)
{
    return decodedBytes / BlockBytes + (decodedBytes % BlockBytes ? 1 : 0);
}

std::uint64_t BlockDecodedBytes(std::uint64_t decodedBytes, std::uint64_t block)
{
    return std::min<std::uint64_t>(BlockBytes, decodedBytes - block * BlockBytes);
}

constexpr std::uint32_t PartsPayloadVersion = 1;
// Kept free in the first archive for the list of parts.
constexpr std::uint64_t PartsReserveBytes = 64 * 1024;
static_assert(MaximumParts * sizeof(Digest) < PartsReserveBytes);

void CheckTableEnd(std::uint64_t previousEnd, std::uint64_t end, std::uint64_t decodedBlockBytes)
{
    Require(end > previousEnd && end - previousEnd <= decodedBlockBytes, "Invalid archive block table.");
}
} // namespace

AssetID PartsID()
{
    return *AssetID::Parse("00000000-0000-0000-0000-000000000041");
}

std::filesystem::path PartPath(const std::filesystem::path& archive, std::uint32_t part)
{
    if (part == 0)
    {
        return archive;
    }

    std::filesystem::path path = archive;
    path.replace_extension(L"." + std::to_wstring(part + 1) + archive.extension().wstring());
    return path;
}

EncodedEntry Encode(std::span<const std::byte> bytes, const WriteOptions& options)
{
    EncodedEntry encoded;
    encoded.decodedBytes = bytes.size();
    encoded.sha256 = ComputeDigest(bytes);

    if (!options.compress || bytes.empty())
    {
        return encoded;
    }

    Require(options.minimumSaving >= 0 && options.minimumSaving < 1, "Invalid archive compression saving threshold.");
    Require(options.level >= ZSTD_minCLevel() && options.level <= ZSTD_maxCLevel(), "Invalid zstd compression level.");
    // Kept compressed only if stored bytes (table and blocks) are at most this; otherwise stored as is.
    const auto budget = static_cast<std::uint64_t>(static_cast<double>(bytes.size()) * (1.0 - options.minimumSaving));
    const std::uint64_t blocks = BlockCount(bytes.size());
    const std::uint64_t tableBytes = blocks * 8;

    if (tableBytes >= budget)
    {
        return encoded;
    }

    std::unique_ptr<ZSTD_CCtx, size_t (*)(ZSTD_CCtx*)> context(ZSTD_createCCtx(), ZSTD_freeCCtx);
    Require(context != nullptr, "zstd encoder unavailable.");
    Require(!ZSTD_isError(ZSTD_CCtx_setParameter(context.get(), ZSTD_c_compressionLevel, options.level)) &&
                !ZSTD_isError(ZSTD_CCtx_setParameter(context.get(), ZSTD_c_checksumFlag, 0)) &&
                !ZSTD_isError(ZSTD_CCtx_setParameter(context.get(), ZSTD_c_contentSizeFlag, 1)),
            "zstd encoder parameters rejected.");

    std::vector<std::byte>& out = encoded.compressed;
    out.resize(static_cast<size_t>(tableBytes));
    std::vector<std::byte> frame(ZSTD_compressBound(BlockBytes));
    std::uint64_t end = 0;

    for (std::uint64_t block = 0; block < blocks; ++block)
    {
        const auto source = bytes.subspan(static_cast<size_t>(block * BlockBytes),
                                          static_cast<size_t>(BlockDecodedBytes(bytes.size(), block)));
        const size_t written = ZSTD_compress2(context.get(), frame.data(), frame.size(), source.data(), source.size());
        // A block that does not shrink is kept raw: the reader tells them apart by size.
        const bool raw = ZSTD_isError(written) || written >= source.size();
        const auto stored = raw ? source : std::span<const std::byte>(frame.data(), written);
        end += stored.size();

        if (tableBytes + end > budget)
        {
            encoded.compressed = {};
            return encoded;
        }

        out.insert(out.end(), stored.begin(), stored.end());
        WriteUnsigned(out, static_cast<size_t>(block * 8), end, 8);
    }

    encoded.codec = Codec::Zstd;
    return encoded;
}

struct Writer::State
{
    std::filesystem::path tocPath, payloadPath, tocTemp, payloadTemp;
    Limits limits;
    WriteOptions options;
    File payload;
    File toc;
    bool ownPayload = false;
    bool ownToc = false;
    std::vector<Entry> entries;
    std::unordered_set<std::string> identities;
    std::uint64_t end = HeaderBytes;
    std::uint32_t part = 0;

    static std::unique_ptr<State> Begin(const std::filesystem::path& toc, const std::filesystem::path& payload, const Limits& limits,
                                        const WriteOptions& options);
    // Whether an entry of this size still fits, with `reserve` entries and their bytes left free.
    bool Fits(std::uint64_t storedBytes, std::uint32_t alignment, bool reserve) const;
    const Entry& Append(const PreparedAsset& asset, const EncodedEntry& encoded);
    // Publishes this part and returns its identity.
    Digest Commit();

    // Deletes only the temporary files this writer created.
    void Discard() noexcept
    {
        payload.Close();
        toc.Close();

        if (ownToc)
        {
            DeleteFileW(tocTemp.c_str());
            ownToc = false;
        }

        if (ownPayload)
        {
            DeleteFileW(payloadTemp.c_str());
            ownPayload = false;
        }
    }
};

Writer::Writer() = default;

Writer::~Writer()
{
    if (m_state)
    {
        m_state->Discard();
    }

    for (const auto& part : m_parts)
    {
        part->Discard();
    }
}

Writer::Writer(Writer&&) noexcept = default;

Writer& Writer::operator=(Writer&& other) noexcept
{
    if (this != &other)
    {
        if (m_state)
        {
            m_state->Discard();
        }

        for (const auto& part : m_parts)
        {
            part->Discard();
        }

        m_state = std::move(other.m_state);
        m_parts = std::move(other.m_parts);
    }

    return *this;
}

std::unique_ptr<Writer::State> Writer::State::Begin(const std::filesystem::path& tocPath, const std::filesystem::path& payloadPath,
                                                    const Limits& limits, const WriteOptions& options)
{
    auto owned = std::make_unique<State>();
    State& state = *owned;
    state.tocPath = tocPath;
    state.payloadPath = payloadPath;
    state.tocTemp = tocPath;
    state.tocTemp += L".writing";
    state.payloadTemp = payloadPath;
    state.payloadTemp += L".writing";
    state.limits = limits;
    state.options = options;

    try
    {
        // CREATE_NEW refuses concurrent/stale temporary outputs. Never delete files we did not create.
        state.payload = File(state.payloadTemp, true);
        state.ownPayload = true;
        state.toc = File(state.tocTemp, true);
        state.ownToc = true;

        // Placeholder header: the identity is only known at Commit.
        const std::array<std::byte, HeaderBytes> placeholder{};
        state.payload.WriteAt(0, placeholder);
    }
    catch (...)
    {
        state.Discard();
        throw;
    }

    return owned;
}

bool Writer::State::Fits(std::uint64_t storedBytes, std::uint32_t alignment, bool reserve) const
{
    const std::uint64_t entryLimit = std::min(limits.entries, (limits.tocBytes - HeaderBytes) / EntryBytes);
    const std::uint64_t byteLimit = std::min<std::uint64_t>(limits.archiveBytes, INT64_MAX);
    const std::uint64_t reservedBytes = reserve ? PartsReserveBytes : 0;
    const std::uint64_t offset = AlignOffset(end, alignment);
    return entries.size() + (reserve ? 1 : 0) < entryLimit && offset <= byteLimit && byteLimit - offset >= reservedBytes &&
           storedBytes <= byteLimit - offset - reservedBytes;
}

const Entry& Writer::State::Append(const PreparedAsset& asset, const EncodedEntry& encoded)
{
    const std::span<const std::byte> stored =
        encoded.codec == Codec::Stored ? asset.bytes : std::span<const std::byte>(encoded.compressed);
    Require(entries.size() < limits.entries && entries.size() < (limits.tocBytes - HeaderBytes) / EntryBytes, "TOC admission limit.");
    Require(Fits(stored.size(), asset.alignment, false), "Archive size limit.");
    const std::uint64_t offset = AlignOffset(end, asset.alignment);

    static const std::array<std::byte, 4096> zeros{};
    payload.WriteAt(end, std::span<const std::byte>(zeros).first(static_cast<size_t>(offset - end)));
    payload.WriteAt(offset, stored);
    end = offset + stored.size();

    entries.push_back(Entry{asset.id, asset.type, asset.payloadVersion, asset.generation, offset, stored.size(), encoded.decodedBytes,
                            asset.alignment, encoded.sha256, encoded.codec, part});
    return entries.back();
}

Writer Writer::Begin(const std::filesystem::path& tocPath, const std::filesystem::path& payloadPath, const Limits& limits,
                     const WriteOptions& options)
{
    Require(std::filesystem::absolute(tocPath).lexically_normal() !=
                std::filesystem::absolute(payloadPath).lexically_normal(),
            "Archive paths must differ.");
    Require(limits.tocBytes >= HeaderBytes, "TOC admission limit.");

    Writer writer;
    writer.m_state = State::Begin(tocPath, payloadPath, limits, options);
    return writer;
}

const Entry& Writer::Append(const PreparedAsset& asset)
{
    Require(m_state != nullptr, "Archive writer is not open.");
    return Append(asset, Encode(asset.bytes, m_state->options));
}

const Entry& Writer::Append(const PreparedAsset& asset, const EncodedEntry& encoded)
{
    Require(m_state != nullptr && m_state->payload.handle != INVALID_HANDLE_VALUE, "Archive writer is not open.");
    Require(IsSupportedType(static_cast<std::uint32_t>(asset.type)) && asset.payloadVersion && asset.generation &&
                IsValidAlignment(asset.alignment),
            "Invalid prepared asset metadata.");
    Require(encoded.decodedBytes == asset.bytes.size() &&
                (encoded.codec == Codec::Stored) == encoded.compressed.empty(),
            "Encoded entry does not belong to the prepared asset.");
    Require(!m_state->options.parts || asset.id != PartsID(), "Reserved asset identity.");

    // The first part knows the identities of all of them.
    Require(m_state->identities.insert(asset.id.ToString()).second, "Duplicate asset identity.");

    State* state = m_parts.empty() ? m_state.get() : m_parts.back().get();
    const std::uint64_t storedBytes = encoded.codec == Codec::Stored ? asset.bytes.size() : encoded.compressed.size();

    if (m_state->options.parts && !state->entries.empty() && !state->Fits(storedBytes, asset.alignment, m_parts.empty()))
    {
        const auto part = static_cast<std::uint32_t>(m_parts.size() + 1);
        Require(part < MaximumParts, "Archive part limit.");
        m_parts.push_back(State::Begin(PartPath(m_state->tocPath, part), PartPath(m_state->payloadPath, part), m_state->limits,
                                       m_state->options));
        state = m_parts.back().get();
        state->part = part;
    }

    return state->Append(asset, encoded);
}

std::size_t Writer::EntryCount() const noexcept
{
    std::size_t count = m_state ? m_state->entries.size() : 0;

    for (const auto& part : m_parts)
    {
        count += part->entries.size();
    }

    return count;
}

std::uint64_t Writer::PayloadBytes() const noexcept
{
    std::uint64_t bytes = m_state ? m_state->end : 0;

    for (const auto& part : m_parts)
    {
        bytes += part->end;
    }

    return bytes;
}

std::uint32_t Writer::PartCount() const noexcept
{
    return m_state ? static_cast<std::uint32_t>(m_parts.size() + 1) : 0;
}

void Writer::Commit()
{
    Require(m_state != nullptr && m_state->payload.handle != INVALID_HANDLE_VALUE, "Archive writer is not open.");

    try
    {
        // The first part last: it names the others, so a reader never sees a list without its parts.
        std::vector<std::byte> parts;

        for (const auto& part : m_parts)
        {
            const Digest identity = part->Commit();
            parts.insert(parts.end(), identity.begin(), identity.end());
        }

        if (!parts.empty())
        {
            m_state->Append({PartsID(), Type::Resource, PartsPayloadVersion, 1, parts, 16}, Encode(parts, {}));
        }

        m_state->Commit();
    }
    catch (...)
    {
        m_state->Discard();

        for (const auto& part : m_parts)
        {
            part->Discard();
        }

        throw;
    }

    m_parts.clear();
    m_state.reset();
}

Digest Writer::State::Commit()
{
    std::vector<const Entry*> sorted;
    sorted.reserve(entries.size());

    for (const Entry& entry : entries)
    {
        sorted.push_back(&entry);
    }

    std::sort(sorted.begin(), sorted.end(),
              [](const Entry* left, const Entry* right)
              {
                  return left->id.ToString() < right->id.ToString();
              });

    std::vector<std::byte> records(HeaderBytes + sorted.size() * EntryBytes);

    for (size_t index = 0; index < sorted.size(); ++index)
    {
        const Entry& entry = *sorted[index];
        const size_t recordOffset = HeaderBytes + index * EntryBytes;
        std::copy_n(reinterpret_cast<const std::byte*>(entry.id.ToString().data()), 36, records.begin() + recordOffset);
        WriteUnsigned(records, recordOffset + EntryTypeOffset, static_cast<std::uint32_t>(entry.type), 4);
        WriteUnsigned(records, recordOffset + EntryPayloadVersionOffset, entry.payloadVersion, 4);
        WriteUnsigned(records, recordOffset + EntryAlignmentOffset, entry.alignment, 4);
        WriteUnsigned(records, recordOffset + EntryGenerationOffset, entry.generation, 8);
        WriteUnsigned(records, recordOffset + EntryPayloadOffset, entry.offset, 8);
        WriteUnsigned(records, recordOffset + EntryStoredBytesOffset, entry.storedBytes, 8);
        WriteUnsigned(records, recordOffset + EntryUncompressedBytesOffset, entry.uncompressedBytes, 8);
        std::copy(entry.sha256.begin(), entry.sha256.end(), records.begin() + recordOffset + EntryDigestOffset);
        WriteUnsigned(records, recordOffset + EntryCodecOffset, static_cast<std::uint8_t>(entry.codec), 1);
        WriteUnsigned(records, recordOffset + EntryBlockShiftOffset, entry.codec == Codec::Zstd ? BlockShift : 0, 1);
    }

    // Zero-initialized TOC reserved/identity bytes participate in this digest.
    InitializeHeader(records, TocMagic, end, sorted.size());
    const auto identity = ComputeDigest(records);
    std::copy(identity.begin(), identity.end(), records.begin() + HeaderIdentityOffset);
    std::array<std::byte, HeaderBytes> header{};
    InitializeHeader(header, PakMagic, end, sorted.size());
    std::copy(identity.begin(), identity.end(), header.begin() + HeaderIdentityOffset);

    payload.WriteAt(0, header);
    toc.WriteAt(0, records);
    Require(FlushFileBuffers(payload.handle) && FlushFileBuffers(toc.handle), "Archive flush failed.");
    payload.Close();
    toc.Close();

    // Payload first, then the TOC that names it: a reader never sees a TOC without its payload.
    Require(MoveFileExW(payloadTemp.c_str(), payloadPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH),
            "Payload publication failed.");
    ownPayload = false;
    Require(MoveFileExW(tocTemp.c_str(), tocPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH),
            "TOC publication failed; pair unavailable until retry.");
    ownToc = false;
    return identity;
}

void Write(const std::filesystem::path& tocPath, const std::filesystem::path& payloadPath,
           std::span<const PreparedAsset> assets, const Limits& limits, const WriteOptions& options)
{
    // AssetID order on disk too, so equal inputs in any order give identical files.
    std::vector<const PreparedAsset*> sorted;
    sorted.reserve(assets.size());

    for (const auto& asset : assets)
    {
        sorted.push_back(&asset);
    }

    std::sort(sorted.begin(), sorted.end(),
              [](auto leftAsset, auto rightAsset)
              {
                  return leftAsset->id.ToString() < rightAsset->id.ToString();
              });

    auto writer = Writer::Begin(tocPath, payloadPath, limits, options);

    for (const PreparedAsset* asset : sorted)
    {
        writer.Append(*asset);
    }

    writer.Commit();
}

struct Reader::State
{
    explicit State(const std::filesystem::path& path) : payload(path), stream(path)
    {
    }
    File payload;
    // The same file for entry reads (p1-06: through DirectStorage where it is available).
    StreamingIO::File stream;
    Limits limits;
    Digest identity;
    std::uint32_t version = FormatV1;
    // Of every part.
    std::vector<Entry> entries;
    std::vector<std::shared_ptr<const State>> parts;

    static std::shared_ptr<State> Open(const std::filesystem::path& toc, const std::filesystem::path& payload, const Limits& limits);

    const State& Part(const Entry& entry) const
    {
        return entry.part == 0 ? *this : *parts[entry.part - 1];
    }
};

Reader Reader::Open(const std::filesystem::path& tocPath, const std::filesystem::path& payloadPath, const Limits& limits)
{
    Reader reader(State::Open(tocPath, payloadPath, limits));
    const Entry* list = reader.Lookup(PartsID());

    if (!list)
    {
        return reader;
    }

    Require(list->type == Type::Resource && list->payloadVersion == PartsPayloadVersion && list->uncompressedBytes &&
                list->uncompressedBytes % sizeof(Digest) == 0 && list->uncompressedBytes / sizeof(Digest) < MaximumParts,
            "Invalid archive part list.");
    const std::vector<std::byte> identities = reader.Read(PartsID());
    State& state = *reader.m_state;

    for (std::uint32_t part = 1; part <= identities.size() / sizeof(Digest); ++part)
    {
        std::shared_ptr<State> opened = State::Open(PartPath(tocPath, part), PartPath(payloadPath, part), limits);
        Require(std::equal(opened->identity.begin(), opened->identity.end(), identities.begin() + (part - 1) * sizeof(Digest)),
                "An archive part belongs to another archive.");

        for (Entry& entry : opened->entries)
        {
            entry.part = part;
            state.entries.push_back(entry);
        }

        opened->entries = {};
        state.parts.push_back(std::move(opened));
    }

    std::sort(state.entries.begin(), state.entries.end(),
              [](const Entry& left, const Entry& right)
              {
                  return left.id.ToString() < right.id.ToString();
              });
    Require(std::adjacent_find(state.entries.begin(), state.entries.end(),
                               [](const Entry& left, const Entry& right)
                               {
                                   return left.id == right.id;
                               }) == state.entries.end(),
            "An asset is in two archive parts.");
    return reader;
}

std::uint32_t Reader::PartCount() const noexcept
{
    return static_cast<std::uint32_t>(m_state->parts.size() + 1);
}

std::shared_ptr<Reader::State> Reader::State::Open(const std::filesystem::path& tocPath, const std::filesystem::path& payloadPath,
                                                   const Limits& limits)
{
    File toc(tocPath);
    auto state = std::make_shared<State>(payloadPath);
    state->limits = limits;
    auto tocBytes = toc.Size();
    auto payloadBytes = state->payload.Size();
    Require(tocBytes >= HeaderBytes && tocBytes <= limits.tocBytes && tocBytes <= SIZE_MAX &&
                tocBytes <= ULONG_MAX,
            "TOC size limit or truncation.");
    Require(payloadBytes >= HeaderBytes && payloadBytes <= limits.archiveBytes && payloadBytes <= INT64_MAX,
            "Payload archive size limit.");

    // Admit both file sizes before allocating and reading the TOC.
    std::vector<std::byte> bytes(static_cast<size_t>(tocBytes));
    toc.Transfer(0, bytes);
    state->version = CheckHeader(bytes, TocMagic);
    const auto entryCount = ReadUnsigned(bytes, HeaderEntryCountOffset, 8);
    Require(entryCount <= limits.entries && entryCount <= (tocBytes - HeaderBytes) / EntryBytes &&
                tocBytes == HeaderBytes + entryCount * EntryBytes,
            "Invalid TOC entry count or length.");
    Require(ReadUnsigned(bytes, HeaderPayloadBytesOffset, 8) == payloadBytes, "Archive length mismatch.");

    // The identity hashes the TOC with its identity field zeroed.
    std::copy_n(bytes.begin() + HeaderIdentityOffset, 32, state->identity.begin());
    Require(state->identity != Digest{}, "Invalid archive identity.");
    std::fill_n(bytes.begin() + HeaderIdentityOffset, 32, std::byte{});
    Require(ComputeDigest(bytes) == state->identity, "TOC integrity mismatch.");

    // Only after TOC integrity succeeds, verify the payload belongs to this pair.
    std::array<std::byte, HeaderBytes> header{};
    state->payload.Transfer(0, header);
    Require(CheckHeader(header, PakMagic) == state->version, "TOC/payload pair mismatch.");
    Require(
        ReadUnsigned(header, HeaderPayloadBytesOffset, 8) == payloadBytes &&
            ReadUnsigned(header, HeaderEntryCountOffset, 8) == entryCount &&
            std::equal(state->identity.begin(), state->identity.end(), header.begin() + HeaderIdentityOffset),
        "TOC/payload pair mismatch.");

    const bool v1 = state->version == FormatV1;
    std::uint64_t payloadEnd = HeaderBytes;
    for (size_t index = 0; index < entryCount; ++index)
    {
        const size_t recordOffset = HeaderBytes + index * EntryBytes;
        auto id = AssetID::Parse(std::string(reinterpret_cast<const char*>(bytes.data() + recordOffset), 36));
        Require(id.has_value(), "Invalid asset identity.");
        Require(state->entries.empty() || state->entries.back().id.ToString() < id->ToString(),
                "Duplicate or unsorted asset identity.");
        Require(IsSupportedType(ReadUnsigned(bytes, recordOffset + EntryTypeOffset, 4)),
                "Unsupported archive asset type.");

        Entry entry{
            *id,
            static_cast<Type>(ReadUnsigned(bytes, recordOffset + EntryTypeOffset, 4)),
            static_cast<std::uint32_t>(ReadUnsigned(bytes, recordOffset + EntryPayloadVersionOffset, 4)),
            ReadUnsigned(bytes, recordOffset + EntryGenerationOffset, 8),
            ReadUnsigned(bytes, recordOffset + EntryPayloadOffset, 8),
            ReadUnsigned(bytes, recordOffset + EntryStoredBytesOffset, 8),
            ReadUnsigned(bytes, recordOffset + EntryUncompressedBytesOffset, 8),
            static_cast<std::uint32_t>(ReadUnsigned(bytes, recordOffset + EntryAlignmentOffset, 4)),
            {},
            Codec::Stored};
        std::copy_n(bytes.begin() + recordOffset + EntryDigestOffset, 32, entry.sha256.begin());
        Require(entry.payloadVersion && entry.generation && entry.sha256 != Digest{},
                "Invalid payload version, generation or digest.");

        // v1 has no codec: every reserved byte is zero.
        const auto codec = ReadUnsigned(bytes, recordOffset + EntryCodecOffset, 1);
        const auto blockShift = ReadUnsigned(bytes, recordOffset + EntryBlockShiftOffset, 1);
        Require(std::all_of(bytes.begin() + recordOffset + EntryReservedOffset,
                            bytes.begin() + recordOffset + EntryEndOffset,
                            [](auto byte)
                            {
                                return byte == std::byte{};
                            }) &&
                    (!v1 || (codec == 0 && blockShift == 0)),
                "Unsupported entry flags/reserved bytes.");
        Require(codec <= static_cast<std::uint8_t>(Codec::Zstd), "Unsupported archive entry codec.");
        entry.codec = static_cast<Codec>(codec);

        if (entry.codec == Codec::Stored)
        {
            Require(blockShift == 0 && entry.storedBytes == entry.uncompressedBytes, "Invalid payload range or size.");
        }
        else
        {
            // Table (8 bytes per block) plus at least one byte and at most the decoded size per block.
            const std::uint64_t blocks = BlockCount(entry.uncompressedBytes);
            Require(blockShift == BlockShift && blocks && entry.storedBytes / 9 >= blocks &&
                        entry.storedBytes - blocks * 8 <= entry.uncompressedBytes,
                    "Invalid compressed entry size or block table.");
        }

        Require(IsValidAlignment(entry.alignment) && entry.offset % entry.alignment == 0 && entry.offset >= HeaderBytes,
                "Invalid alignment, overlap or noncanonical offset.");
        Require(entry.offset <= payloadBytes && entry.storedBytes <= payloadBytes - entry.offset,
                "Invalid payload range or size.");

        if (v1)
        {
            // v1: each range starts at the canonical aligned end of the previous entry in TOC order.
            Require(entry.offset == AlignOffset(payloadEnd, entry.alignment),
                    "Invalid alignment, overlap or noncanonical offset.");
            payloadEnd = entry.offset + entry.storedBytes;
        }

        state->entries.push_back(std::move(entry));
    }

    if (!v1)
    {
        // v2: any disk order, but sorted by offset the ranges tile the file: each starts at the aligned end of the previous
        // one (no gap beyond padding, no overlap) and the last ends at the end of the file.
        std::vector<const Entry*> byOffset;
        byOffset.reserve(state->entries.size());

        for (const Entry& entry : state->entries)
        {
            byOffset.push_back(&entry);
        }

        std::sort(byOffset.begin(), byOffset.end(),
                  [](const Entry* left, const Entry* right)
                  {
                      return left->offset != right->offset ? left->offset < right->offset
                                                           : left->storedBytes < right->storedBytes;
                  });

        for (const Entry* entry : byOffset)
        {
            Require(entry->offset == AlignOffset(payloadEnd, entry->alignment),
                    "Invalid alignment, overlap or gap between archive entries.");
            payloadEnd = entry->offset + entry->storedBytes;
        }
    }

    Require(payloadEnd == payloadBytes, "Invalid archive trailing size.");
    return state;
}

std::span<const Entry> Reader::Entries() const noexcept
{
    return m_state->entries;
}

const Digest& Reader::Identity() const noexcept
{
    return m_state->identity;
}

std::uint32_t Reader::FormatVersion() const noexcept
{
    return m_state->version;
}

const Entry* Reader::Lookup(const AssetID& id) const noexcept
{
    const auto& entries = m_state->entries;
    auto entryPosition = std::lower_bound(entries.begin(), entries.end(), id.ToString(),
                                          [](const Entry& entry, const std::string& identityText)
                                          {
                                              return entry.id.ToString() < identityText;
                                          });
    return entryPosition != entries.end() && entryPosition->id == id ? &*entryPosition : nullptr;
}

std::vector<std::byte> Reader::Read(const AssetID& id) const
{
    const auto* entry = Lookup(id);
    Require(entry != nullptr, "Asset is absent from archive.");
    const State& part = m_state->Part(*entry);
    Require(entry->uncompressedBytes <= SIZE_MAX && entry->storedBytes <= SIZE_MAX, "Payload read allocation limit.");
    std::vector<std::byte> bytes(static_cast<size_t>(entry->uncompressedBytes));

    if (entry->codec == Codec::Stored)
    {
        StreamingIO::Read(part.stream, entry->offset, bytes);
    }
    else
    {
        const std::uint64_t blocks = BlockCount(entry->uncompressedBytes);
        const std::uint64_t tableBytes = blocks * 8;
        Require(entry->storedBytes > tableBytes, "Invalid archive block table.");
        const std::uint64_t dataBytes = entry->storedBytes - tableBytes;
        std::vector<std::byte> table(static_cast<size_t>(tableBytes));
        part.payload.Transfer(entry->offset, table);
        std::vector<StreamingIO::Range> ranges;
        ranges.reserve(static_cast<size_t>(blocks));
        std::uint64_t previousEnd = 0;

        for (std::uint64_t block = 0; block < blocks; ++block)
        {
            const std::uint64_t end = ReadUnsigned(table, static_cast<size_t>(block * 8), 8);
            const std::uint64_t decoded = BlockDecodedBytes(entry->uncompressedBytes, block);
            CheckTableEnd(previousEnd, end, decoded);
            Require(end <= dataBytes, "Invalid archive block table.");
            ranges.push_back({entry->offset + tableBytes + previousEnd, end - previousEnd,
                              std::span<std::byte>(bytes).subspan(static_cast<size_t>(block * BlockBytes), static_cast<size_t>(decoded))});
            previousEnd = end;
        }

        Require(previousEnd == dataBytes, "Invalid archive block table.");
        StreamingIO::Read(part.stream, ranges);
    }

    Require(ComputeDigest(bytes) == entry->sha256, "Payload SHA-256 mismatch.");
    return bytes;
}

void Reader::ReadRange(const AssetID& id, std::uint64_t offset, std::span<std::byte> out) const
{
    const auto* entry = Lookup(id);
    Require(entry != nullptr, "Asset is absent from archive.");
    Require(offset <= entry->uncompressedBytes && out.size() <= entry->uncompressedBytes - offset,
            "Archive range read outside the entry.");
    const State& part = m_state->Part(*entry);

    if (out.empty())
    {
        return;
    }

    if (entry->codec == Codec::Stored)
    {
        StreamingIO::Read(part.stream, entry->offset + offset, out);
        return;
    }

    const std::uint64_t blocks = BlockCount(entry->uncompressedBytes);
    const std::uint64_t tableBytes = blocks * 8;
    const std::uint64_t dataBytes = entry->storedBytes - tableBytes;
    const std::uint64_t first = offset / BlockBytes;
    const std::uint64_t last = (offset + out.size() - 1) / BlockBytes;

    // The table entries for blocks first..last, plus the end of the block before first.
    const std::uint64_t tableFirst = first ? first - 1 : 0;
    std::vector<std::byte> table(static_cast<size_t>((last - tableFirst + 1) * 8));
    part.payload.Transfer(entry->offset + tableFirst * 8, table);
    const auto tableEnd = [&](std::uint64_t block)
    {
        return ReadUnsigned(table, static_cast<size_t>((block - tableFirst) * 8), 8);
    };

    const std::uint64_t dataStart = first ? tableEnd(first - 1) : 0;
    std::uint64_t previousEnd = dataStart;

    for (std::uint64_t block = first; block <= last; ++block)
    {
        CheckTableEnd(previousEnd, tableEnd(block), BlockDecodedBytes(entry->uncompressedBytes, block));
        previousEnd = tableEnd(block);
    }

    Require(previousEnd <= dataBytes && (last + 1 < blocks || previousEnd == dataBytes), "Invalid archive block table.");
    // Whole blocks decode into the caller's buffer, the partly wanted first and last ones into their own.
    struct PartialBlock
    {
        std::vector<std::byte> decoded;
        size_t skip = 0;
        std::span<std::byte> target;
    };
    std::vector<StreamingIO::Range> ranges;
    ranges.reserve(static_cast<size_t>(last - first + 1));
    std::array<PartialBlock, 2> partials;
    size_t partialCount = 0;
    std::uint64_t blockStart = dataStart;

    for (std::uint64_t block = first; block <= last; ++block)
    {
        const std::uint64_t blockEnd = tableEnd(block);
        const std::uint64_t decodedBytes = BlockDecodedBytes(entry->uncompressedBytes, block);
        const std::uint64_t blockOffset = block * BlockBytes;
        // The part of this block the caller asked for, in block and output coordinates.
        const std::uint64_t from = std::max(offset, blockOffset);
        const std::uint64_t to = std::min(offset + out.size(), blockOffset + decodedBytes);
        const auto target = out.subspan(static_cast<size_t>(from - offset), static_cast<size_t>(to - from));

        std::span<std::byte> decoded = target;

        if (from != blockOffset || to != blockOffset + decodedBytes)
        {
            PartialBlock& partial = partials[partialCount++];
            partial.decoded.resize(static_cast<size_t>(decodedBytes));
            partial.skip = static_cast<size_t>(from - blockOffset);
            partial.target = target;
            decoded = partial.decoded;
        }

        ranges.push_back({entry->offset + tableBytes + blockStart, blockEnd - blockStart, decoded});
        blockStart = blockEnd;
    }

    StreamingIO::Read(part.stream, ranges);

    for (size_t index = 0; index < partialCount; ++index)
    {
        const PartialBlock& partial = partials[index];
        std::copy_n(partial.decoded.begin() + static_cast<std::ptrdiff_t>(partial.skip), partial.target.size(),
                    partial.target.begin());
    }
}
} // namespace EngineAssetPak
