#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>

// Streaming phase 1 (p1-06): reads of streamed files, through DirectStorage 1.4 where it is available.
//
// A caller opens a File and reads a batch of ranges into its own memory; Read returns when every range is there. The ranges of
// a batch are read at once (and zstd ones decoded on DirectStorage's threads), where ReadFile takes them one after another.
// Batches wait in one queue per Priority, so a level the player waits for passes prefetched work.
//
// ReadFile takes the batch instead when it is small, when DirectStorage is unavailable (no DLL beside the executable), when
// ENGINE_DIRECTSTORAGE=0, or when DirectStorage fails a batch. Both ways give the same bytes or throw.
//
// Destinations are memory only: decoding straight into GPU textures needs archive entries laid out to D3D12's copy alignment.
//
// Threads: everything here is free-threaded. DirectStorage's telemetry is off.
namespace StreamingIO
{
    enum class Priority : std::uint8_t
    {
        Blocking, // The load of something the player waits for.
        Visible,  // Content on screen that sharpens or appears.
        Prefetch,
        Count
    };

    // The priority of reads made on this thread while one is alive. Scopes nest; Visible outside any.
    class PriorityScope
    {
    public:
        explicit PriorityScope(Priority priority) noexcept;
        ~PriorityScope();
        PriorityScope(const PriorityScope&) = delete;
        PriorityScope& operator=(const PriorityScope&) = delete;

    private:
        Priority m_previous;
    };

    struct Range;

    // A file open for reading (writers are refused meanwhile). Throws std::runtime_error when it cannot be opened.
    class File
    {
    public:
        explicit File(const std::filesystem::path& path);
        std::uint64_t Size() const noexcept;

    private:
        struct State;
        friend void Read(const File& file, std::span<const Range> ranges);
        std::shared_ptr<State> m_state;
    };

    // storedBytes at `offset` in the file become out.size() bytes: the same bytes when the sizes are equal, else exactly one
    // zstd frame.
    struct Range
    {
        std::uint64_t offset = 0;
        std::uint64_t storedBytes = 0;
        std::span<std::byte> out;
    };

    // Throws std::runtime_error when any range cannot be read or decoded; the outputs are then undefined.
    void Read(const File& file, std::span<const Range> ranges);
    void Read(const File& file, std::uint64_t offset, std::span<std::byte> out);

    struct Statistics
    {
        bool available = false;
        std::uint64_t batches = 0;      // Through DirectStorage.
        std::uint64_t storedBytes = 0;  // Read from the file by them.
        std::uint64_t fileBatches = 0;  // Through ReadFile.
        std::uint64_t fallbacks = 0;    // DirectStorage batches that failed and were read again with ReadFile.
    };
    Statistics GetStatistics() noexcept;

    // Testing: use ReadFile for everything (true) or the environment's choice.
    void SetDisabledForTesting(bool disabled) noexcept;
}
