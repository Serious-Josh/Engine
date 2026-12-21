#pragma once

#include "Core/Log.h"

#include <d3d12.h>
#include <d3dcommon.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

// Diagnostics for GPU hangs, both off by default. Off, each call reads one cached flag and returns.
//
// ENGINE_DIAG_RELEASE_LOG=1: keeps the latest GPU memory events in memory and prints them once when the device is lost
// (GraphicsDevice::ReportDeviceRemovedData). Events that reach Windows (committed resources destroyed, heaps created, heap
// priorities changed) and events inside Engine's own heaps have a ring each, so the frequent second kind cannot push out the first.
//
// ENGINE_DIAG_KEEP_UPLOADS=1: every registered upload buffer stays alive until the process ends, up to 4096 MiB (a larger value is
// the limit in MiB), to test whether returning them to Windows sets off a hang. Memory grows while it is on.
namespace MemoryReleaseLog
{
    enum class Event : std::uint8_t
    {
        // Reach Windows.
        CommittedDestroyed,
        HeapCreated,
        HeapReleased,
        PriorityChanged,
        // Inside Engine's heaps.
        RangePlaced,
        RangeReleased,
        RangeReusable,
        PoolRangeReleased,
        Count
    };

    struct Entry
    {
        std::uint64_t frame = 0;
        std::uint64_t submittedFence = 0;
        double milliseconds = 0.0;
        std::uint64_t bytes = 0;
        // What it is about: the range or heap (an identifier, or the new priority).
        std::uint64_t value = 0;
        Event event = Event::CommittedDestroyed;
        // Committed resources: how they were made. A literal.
        const char* text = "";
        std::uint32_t width = 0;
        std::uint32_t height = 0;
    };

    struct Ring
    {
        std::array<Entry, 4096> entries{};
        std::uint64_t written = 0;
    };

    struct State
    {
        std::mutex mutex;
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        std::uint64_t frame = 0;
        std::uint64_t submittedFence = 0;
        std::uint64_t completedFence = 0;
        Ring windows;
        Ring engine;
        std::array<std::uint64_t, static_cast<std::size_t>(Event::Count)> counts{};
        std::array<std::uint64_t, static_cast<std::size_t>(Event::Count)> bytes{};
        std::uint64_t watched = 0;
        bool printed = false;
        std::uint64_t keptUploads = 0;
        std::uint64_t keptUploadBytes = 0;
        std::uint64_t uploadsNotKept = 0;
    };

    // Never destroyed: resources may be released during static destruction.
    inline State& GetState()
    {
        static State* const state = new State();
        return *state;
    }

    inline bool Enabled()
    {
        static const bool enabled = []
        {
            const char* value = std::getenv("ENGINE_DIAG_RELEASE_LOG");
            return value && std::atoi(value) != 0;
        }();
        return enabled;
    }

    // The most upload memory to keep alive; 0: the switch is off.
    inline std::uint64_t KeepUploadLimit()
    {
        static const std::uint64_t limit = []
        {
            const char* value = std::getenv("ENGINE_DIAG_KEEP_UPLOADS");
            const long long number = value ? std::atoll(value) : 0;
            return number <= 0 ? 0ull : (number == 1 ? 4096ull : static_cast<std::uint64_t>(number)) * 1024ull * 1024ull;
        }();
        return limit;
    }

    inline void Record(Event event, std::uint64_t bytes, std::uint64_t value, const char* text = "", std::uint32_t width = 0,
        std::uint32_t height = 0)
    {
        if(!Enabled())
        {
            return;
        }

        State& state = GetState();
        const std::lock_guard lock(state.mutex);
        Ring& ring = event <= Event::PriorityChanged ? state.windows : state.engine;
        const double milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - state.start).count();
        ring.entries[ring.written++ % ring.entries.size()] = {state.frame, state.submittedFence, milliseconds, bytes, value, event,
            text, width, height};
        ++state.counts[static_cast<std::size_t>(event)];
        state.bytes[static_cast<std::size_t>(event)] += bytes;
    }

    // {1F0C7D52-93AB-4C1E-A7D4-5B60E2C98F31}
    inline constexpr GUID WatchedGuid{0x1f0c7d52, 0x93ab, 0x4c1e, {0xa7, 0xd4, 0x5b, 0x60, 0xe2, 0xc9, 0x8f, 0x31}};

    // A new resource (MemoryRegistry::TrackResource). Does nothing for one already watched, or marked as placed.
    inline void Watch(ID3D12Resource* resource, const char* category)
    {
        const std::uint64_t keepLimit = KeepUploadLimit();

        if((!Enabled() && keepLimit == 0) || !resource)
        {
            return;
        }

        std::uint8_t mark = 0;
        UINT markBytes = sizeof(mark);

        if(SUCCEEDED(resource->GetPrivateData(WatchedGuid, &markBytes, &mark)))
        {
            return;
        }

        mark = 1;
        resource->SetPrivateData(WatchedGuid, sizeof(mark), &mark);
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        D3D12_HEAP_PROPERTIES heap{};
        const D3D12_RESOURCE_DESC description = resource->GetDesc();

        if(FAILED(resource->GetHeapProperties(&heap, nullptr)) || FAILED(resource->GetDevice(IID_PPV_ARGS(&device))))
        {
            return;
        }

        std::uint64_t bytes = device->GetResourceAllocationInfo(0, 1, &description).SizeInBytes;
        bytes = bytes == UINT64_MAX ? 0 : bytes;
        State& state = GetState();

        if(keepLimit != 0 && heap.Type == D3D12_HEAP_TYPE_UPLOAD)
        {
            const std::lock_guard lock(state.mutex);

            if(state.keptUploadBytes + bytes <= keepLimit)
            {
                // Never released: the process's end returns it.
                resource->AddRef();
                ++state.keptUploads;
                state.keptUploadBytes += bytes;
                return;
            }

            ++state.uploadsNotKept;
        }

        Microsoft::WRL::ComPtr<ID3DDestructionNotifier> notifier;

        if(!Enabled() || FAILED(resource->QueryInterface(IID_PPV_ARGS(&notifier))))
        {
            return;
        }

        struct Watched
        {
            std::uint64_t bytes;
            const char* text;
            std::uint32_t width;
            std::uint32_t height;
            std::uint64_t heapType;
        };
        auto* watched = new Watched{bytes, category, static_cast<std::uint32_t>((std::min)(description.Width, UINT64{UINT32_MAX})),
            description.Height, static_cast<std::uint64_t>(heap.Type)};
        UINT cookie = 0;

        if(FAILED(notifier->RegisterDestructionCallback([](void* data)
        {
            const auto* entry = static_cast<Watched*>(data);
            Record(Event::CommittedDestroyed, entry->bytes, entry->heapType, entry->text, entry->width, entry->height);
            delete entry;
        }, watched, &cookie)))
        {
            delete watched;
            return;
        }

        const std::lock_guard lock(state.mutex);
        ++state.watched;
    }

    // Placed resources are the allocator's: their destruction returns nothing to Windows.
    inline void MarkPlaced(ID3D12Resource* resource)
    {
        if((Enabled() || KeepUploadLimit() != 0) && resource)
        {
            const std::uint8_t mark = 1;
            resource->SetPrivateData(WatchedGuid, sizeof(mark), &mark);
        }
    }

    inline std::string Mebibytes(std::uint64_t bytes)
    {
        char text[32];
        std::snprintf(text, sizeof(text), "%.2f MiB", static_cast<double>(bytes) / (1024.0 * 1024.0));
        return text;
    }

    inline const char* EventName(Event event)
    {
        constexpr std::array<const char*, static_cast<std::size_t>(Event::Count)> names{"committed resource destroyed",
            "heap created", "heap released", "heap priority changed", "range placed", "range released", "range reusable",
            "geometry or structure range released"};
        return names[static_cast<std::size_t>(event)];
    }

    // The caller holds the mutex.
    inline std::string Totals(const State& state)
    {
        std::string text = "frame " + std::to_string(state.frame) + ", submitted fence " + std::to_string(state.submittedFence) +
            ", completed " + std::to_string(state.completedFence) + ", " + std::to_string(state.watched) + " committed resources watched";

        for(std::size_t index = 0; index < state.counts.size(); ++index)
        {
            text += "; " + std::string(EventName(static_cast<Event>(index))) + " " + std::to_string(state.counts[index]) + " (" +
                Mebibytes(state.bytes[index]) + ")";
        }

        return text + "; upload buffers kept " + std::to_string(state.keptUploads) + " (" + Mebibytes(state.keptUploadBytes) +
            "), over the limit " + std::to_string(state.uploadsNotKept) + ".";
    }

    // Once per frame, by the owner of the frame queue.
    inline void BeginFrame(std::uint64_t submittedFence, std::uint64_t completedFence)
    {
        if(!Enabled() && KeepUploadLimit() == 0)
        {
            return;
        }

        std::string totals;
        {
            State& state = GetState();
            const std::lock_guard lock(state.mutex);
            ++state.frame;
            state.submittedFence = submittedFence;
            state.completedFence = completedFence;

            if(state.frame % 1200 == 1)
            {
                totals = Totals(state);
            }
        }

        if(!totals.empty())
        {
            Log::Info("Memory release log: " + totals);
        }
    }

    // Device removal: the latest events, oldest first, once.
    inline void Print()
    {
        if(!Enabled() && KeepUploadLimit() == 0)
        {
            return;
        }

        std::vector<std::string> lines;
        {
            State& state = GetState();
            const std::lock_guard lock(state.mutex);

            if(std::exchange(state.printed, true))
            {
                return;
            }

            const double now = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - state.start).count();
            lines.push_back("at device loss: " + Totals(state));
            const auto print = [&](const Ring& ring, const char* title, std::uint64_t most)
            {
                const std::uint64_t count = (std::min)({ring.written, most, static_cast<std::uint64_t>(ring.entries.size())});
                lines.push_back(std::string(title) + ": the latest " + std::to_string(count) + " of " + std::to_string(ring.written));

                for(std::uint64_t index = ring.written - count; index < ring.written; ++index)
                {
                    const Entry& entry = ring.entries[index % ring.entries.size()];
                    char age[48];
                    std::snprintf(age, sizeof(age), "%.1f ms before", now - entry.milliseconds);
                    std::string line = "  frame " + std::to_string(entry.frame) + " (" + age + ", submitted fence " +
                        std::to_string(entry.submittedFence) + "): " + EventName(entry.event) + ", " + std::to_string(entry.bytes) + " bytes";

                    if(entry.event == Event::CommittedDestroyed)
                    {
                        line += entry.value == D3D12_HEAP_TYPE_UPLOAD ? ", upload" : entry.value == D3D12_HEAP_TYPE_READBACK ?
                            ", readback" : entry.value == D3D12_HEAP_TYPE_DEFAULT ? ", video memory" : ", other heap";
                        line += std::string(", ") + entry.text + ", " + std::to_string(entry.width) + " x " + std::to_string(entry.height);
                    }
                    else
                    {
                        line += ", " + std::to_string(entry.value) + (entry.text[0] ? std::string(", ") + entry.text : std::string());
                    }

                    lines.push_back(std::move(line));
                }
            };
            print(state.windows, "Reaching Windows", 300);
            print(state.engine, "Inside Engine's heaps", 400);
        }

        for(const std::string& line : lines)
        {
            Log::Info("Memory release log: " + line);
        }
    }
}
