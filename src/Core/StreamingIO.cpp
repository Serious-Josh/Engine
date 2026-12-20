#include "Core/StreamingIO.h"

#include "Core/Log.h"

#include <windows.h>
#include <dstorage.h>
#include <wrl/client.h>
#include <zstd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace
{
    using StreamingIO::Priority;

    // Below this a batch is read with ReadFile: one small read is done before DirectStorage has been asked.
    constexpr std::uint64_t MinimumBatchBytes = 256ull << 10;
    constexpr std::uint64_t RequestBytes = 4ull << 20;
    constexpr UINT32 StagingBytes = 64u << 20;
    // zstd to memory is decoded on DirectStorage's own threads: few, so they never crowd out the frame's.
    constexpr INT32 DecodeThreads = 4;
    constexpr std::size_t PriorityCount = static_cast<std::size_t>(Priority::Count);

    std::atomic_bool g_disabled{false};
    std::atomic_uint64_t g_batches{0};
    std::atomic_uint64_t g_storedBytes{0};
    std::atomic_uint64_t g_fileBatches{0};
    std::atomic_uint64_t g_fallbacks{0};
    thread_local Priority t_priority = Priority::Visible;

    struct Queue
    {
        // One batch's requests, status and event are enqueued together: a status entry covers the requests since the last one.
        std::mutex mutex;
        ComPtr<IDStorageQueue1> queue;
    };

    struct Backend
    {
        ComPtr<IDStorageFactory1> factory;
        std::array<Queue, PriorityCount> queues;
    };

    // Never released: the process's readers may outlive static destruction.
    Backend* CreateBackend()
    {
        if(const char* value = std::getenv("ENGINE_DIRECTSTORAGE"); value && std::strcmp(value, "0") == 0)
        {
            Log::Info("Streaming reads: DirectStorage is off (ENGINE_DIRECTSTORAGE=0).");
            return nullptr;
        }

        const HMODULE library = LoadLibraryExW(L"dstorage.dll", nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR);

        if(!library)
        {
            Log::Info("Streaming reads: dstorage.dll is not beside the executable; using ReadFile.");
            return nullptr;
        }

        const auto configure = reinterpret_cast<decltype(&DStorageSetConfiguration2)>(
            GetProcAddress(library, "DStorageSetConfiguration2"));
        const auto getFactory = reinterpret_cast<decltype(&DStorageGetFactory)>(GetProcAddress(library, "DStorageGetFactory"));
        auto backend = std::make_unique<Backend>();
        DSTORAGE_CONFIGURATION2 configuration{};
        configuration.NumBuiltInCpuDecompressionThreads = DecodeThreads;
        configuration.DisableTelemetry = TRUE;
        HRESULT result = configure && getFactory ? configure(&configuration) : E_NOINTERFACE;

        if(SUCCEEDED(result))
        {
            result = getFactory(IID_PPV_ARGS(&backend->factory));
        }

        if(SUCCEEDED(result))
        {
            result = backend->factory->SetStagingBufferSize(StagingBytes);
        }

        constexpr std::array<DSTORAGE_PRIORITY, PriorityCount> priorities{
            DSTORAGE_PRIORITY_HIGH, DSTORAGE_PRIORITY_NORMAL, DSTORAGE_PRIORITY_LOW};
        constexpr std::array<const char*, PriorityCount> names{"Engine blocking", "Engine visible", "Engine prefetch"};

        for(std::size_t index = 0; index < PriorityCount && SUCCEEDED(result); ++index)
        {
            DSTORAGE_QUEUE_DESC1 description{};
            description.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
            description.Capacity = DSTORAGE_MAX_QUEUE_CAPACITY;
            description.Priority = priorities[index];
            description.Name = names[index];
            description.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_ZSTD; // Uncompressed requests are taken too.
            result = backend->factory->CreateQueue1(&description, IID_PPV_ARGS(&backend->queues[index].queue));
        }

        if(FAILED(result))
        {
            Log::Warning("Streaming reads: DirectStorage could not start (HRESULT " + std::to_string(result) + "); using ReadFile.");
            return nullptr;
        }

#ifndef NDEBUG
        backend->factory->SetDebugFlags(DSTORAGE_DEBUG_SHOW_ERRORS);
#endif
        Log::Info("Streaming reads: DirectStorage 1.4.");
        return backend.release();
    }

    Backend* GetBackend()
    {
        static Backend* const backend = CreateBackend();
        return backend;
    }

    struct BatchEvent
    {
        HANDLE handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ~BatchEvent()
        {
            if(handle)
            {
                CloseHandle(handle);
            }
        }
    };

    struct DecompressContext
    {
        ZSTD_DCtx* context = ZSTD_createDCtx();
        ~DecompressContext()
        {
            ZSTD_freeDCtx(context);
        }
    };

    void ReadBytes(HANDLE file, std::uint64_t offset, std::span<std::byte> out)
    {
        while(!out.empty())
        {
            OVERLAPPED position{};
            position.Offset = static_cast<DWORD>(offset);
            position.OffsetHigh = static_cast<DWORD>(offset >> 32);
            DWORD done = 0;
            const DWORD count = static_cast<DWORD>((std::min<std::size_t>)(out.size(), 8u << 20));

            if(!ReadFile(file, out.data(), count, &done, &position) || done != count)
            {
                throw std::runtime_error("A streamed file could not be read.");
            }

            out = out.subspan(done);
            offset += done;
        }
    }

    // Neighbouring zstd ranges share one ReadFile.
    void ReadWithFile(HANDLE file, std::span<const StreamingIO::Range> ranges)
    {
        g_fileBatches.fetch_add(1, std::memory_order_relaxed);
        std::vector<std::byte> stored;
        std::unique_ptr<DecompressContext> decoder;

        for(std::size_t first = 0; first < ranges.size();)
        {
            if(ranges[first].storedBytes == ranges[first].out.size())
            {
                ReadBytes(file, ranges[first].offset, ranges[first].out);
                ++first;
                continue;
            }

            std::size_t last = first + 1;
            std::uint64_t end = ranges[first].offset + ranges[first].storedBytes;

            while(last < ranges.size() && ranges[last].offset == end && end - ranges[first].offset < (8ull << 20))
            {
                end += ranges[last++].storedBytes;
            }

            stored.resize(static_cast<std::size_t>(end - ranges[first].offset));
            ReadBytes(file, ranges[first].offset, stored);

            if(!decoder)
            {
                decoder = std::make_unique<DecompressContext>();
            }

            for(const std::uint64_t start = ranges[first].offset; first < last; ++first)
            {
                const StreamingIO::Range& range = ranges[first];
                const std::byte* const source = stored.data() + (range.offset - start);

                if(range.storedBytes == range.out.size())
                {
                    std::memcpy(range.out.data(), source, range.out.size());
                    continue;
                }

                const std::size_t decoded = ZSTD_decompressDCtx(decoder->context, range.out.data(), range.out.size(), source,
                    static_cast<std::size_t>(range.storedBytes));

                if(ZSTD_isError(decoded) || decoded != range.out.size())
                {
                    throw std::runtime_error("Corrupt compressed archive block.");
                }
            }
        }
    }

    bool ReadWithDirectStorage(Backend& backend, IDStorageFile* file, std::span<const StreamingIO::Range> ranges)
    {
        thread_local const BatchEvent event;
        ComPtr<IDStorageStatusArray> status;

        if(!event.handle || FAILED(backend.factory->CreateStatusArray(1, "Engine read", IID_PPV_ARGS(&status))))
        {
            return false;
        }

        Queue& queue = backend.queues[static_cast<std::size_t>(t_priority)];
        {
            const std::lock_guard lock(queue.mutex);

            for(const StreamingIO::Range& range : ranges)
            {
                const bool compressed = range.storedBytes != range.out.size();

                for(std::uint64_t done = 0; done < range.storedBytes;)
                {
                    const std::uint64_t bytes = compressed ? range.storedBytes : (std::min)(RequestBytes, range.storedBytes - done);
                    DSTORAGE_REQUEST request{};
                    request.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
                    request.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_MEMORY;
                    request.Options.CompressionFormat = compressed ? DSTORAGE_COMPRESSION_FORMAT_ZSTD :
                        DSTORAGE_COMPRESSION_FORMAT_NONE;
                    request.Source.File = {file, range.offset + done, static_cast<UINT32>(bytes)};
                    const UINT32 size = static_cast<UINT32>(compressed ? range.out.size() : bytes);
                    request.Destination.Memory = {range.out.data() + done, size};
                    request.UncompressedSize = compressed ? size : 0;
                    queue.queue->EnqueueRequest(&request);
                    done += bytes;
                }
            }

            queue.queue->EnqueueStatus(status.Get(), 0);
            queue.queue->EnqueueSetEvent(event.handle);
            queue.queue->Submit();
        }

        // The outputs are the caller's memory: never left before the batch is over.
        WaitForSingleObject(event.handle, INFINITE);
        return status->IsComplete(0) && SUCCEEDED(status->GetHResult(0));
    }
}

struct StreamingIO::File::State
{
    HANDLE handle = INVALID_HANDLE_VALUE;
    std::uint64_t size = 0;
    std::filesystem::path path;
    // DirectStorage's own handle, opened at the first batch it takes.
    std::once_flag opened;
    ComPtr<IDStorageFile> storage;

    ~State()
    {
        if(handle != INVALID_HANDLE_VALUE)
        {
            CloseHandle(handle);
        }
    }
};

StreamingIO::PriorityScope::PriorityScope(Priority priority) noexcept
    : m_previous(t_priority)
{
    t_priority = priority;
}

StreamingIO::PriorityScope::~PriorityScope()
{
    t_priority = m_previous;
}

StreamingIO::File::File(const std::filesystem::path& path)
    : m_state(std::make_shared<State>())
{
    m_state->path = path;
    m_state->handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    LARGE_INTEGER size{};

    if(m_state->handle == INVALID_HANDLE_VALUE || !GetFileSizeEx(m_state->handle, &size) || size.QuadPart < 0)
    {
        throw std::runtime_error("A streamed file could not be opened.");
    }

    m_state->size = static_cast<std::uint64_t>(size.QuadPart);
}

std::uint64_t StreamingIO::File::Size() const noexcept
{
    return m_state->size;
}

void StreamingIO::Read(const File& file, std::span<const Range> ranges)
{
    File::State& state = *file.m_state;
    std::uint64_t stored = 0;
    std::uint64_t decoded = 0;
    bool representable = true;

    for(const Range& range : ranges)
    {
        if(range.offset > state.size || range.storedBytes > state.size - range.offset || range.storedBytes > range.out.size() ||
            (range.storedBytes == 0) != range.out.empty())
        {
            throw std::runtime_error("A streamed read lies outside its file.");
        }

        stored += range.storedBytes;
        decoded += range.out.size();
        // A frame is one request and must fit DirectStorage's staging memory.
        representable = representable && (range.storedBytes == range.out.size() || range.out.size() <= StagingBytes / 2);
    }

    if(decoded >= MinimumBatchBytes && representable && !g_disabled.load(std::memory_order_relaxed))
    {
        if(Backend* const backend = GetBackend())
        {
            std::call_once(state.opened, [&] { backend->factory->OpenFile(state.path.c_str(), IID_PPV_ARGS(&state.storage)); });

            if(state.storage && ReadWithDirectStorage(*backend, state.storage.Get(), ranges))
            {
                g_batches.fetch_add(1, std::memory_order_relaxed);
                g_storedBytes.fetch_add(stored, std::memory_order_relaxed);
                return;
            }

            g_fallbacks.fetch_add(1, std::memory_order_relaxed);
        }
    }

    ReadWithFile(state.handle, ranges);
}

void StreamingIO::Read(const File& file, std::uint64_t offset, std::span<std::byte> out)
{
    const Range range{offset, out.size(), out};
    Read(file, std::span<const Range>(&range, 1));
}

StreamingIO::Statistics StreamingIO::GetStatistics() noexcept
{
    Statistics statistics;
    statistics.available = !g_disabled.load(std::memory_order_relaxed) && GetBackend() != nullptr;
    statistics.batches = g_batches.load(std::memory_order_relaxed);
    statistics.storedBytes = g_storedBytes.load(std::memory_order_relaxed);
    statistics.fileBatches = g_fileBatches.load(std::memory_order_relaxed);
    statistics.fallbacks = g_fallbacks.load(std::memory_order_relaxed);
    return statistics;
}

void StreamingIO::SetDisabledForTesting(bool disabled) noexcept
{
    g_disabled.store(disabled, std::memory_order_relaxed);
}
