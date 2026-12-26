#include "Engine/ProjectFileWatcher.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <cstddef>
#include <cwctype>
#include <utility>

namespace
{
    std::string GenericUtf8(const std::wstring& relative)
    {
        const auto utf8 = std::filesystem::path(relative).generic_u8string();
        return std::string(utf8.begin(), utf8.end());
    }

    std::wstring Lowered(std::wstring text)
    {
        std::transform(text.begin(), text.end(), text.begin(), [](wchar_t character)
        {
            return static_cast<wchar_t>(std::towlower(character));
        });
        return text;
    }
}

ProjectFileWatcher::~ProjectFileWatcher()
{
    Stop();
}

bool ProjectFileWatcher::Start(const std::filesystem::path& projectRoot, std::string& error)
{
    Stop();
    HANDLE directory = CreateFileW(projectRoot.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);

    if(directory == INVALID_HANDLE_VALUE)
    {
        error = "cannot open " + projectRoot.string() + " (error " + std::to_string(GetLastError()) + ")";
        m_failedRoot = projectRoot;
        return false;
    }

    HANDLE stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    if(!stopEvent)
    {
        CloseHandle(directory);
        error = "cannot create the watcher's stop event";
        m_failedRoot = projectRoot;
        return false;
    }

    m_root = projectRoot;
    m_failedRoot.clear();
    m_directory = directory;
    m_stopEvent = stopEvent;

    try
    {
        m_thread = std::thread([this, directory, stopEvent]
        {
            Run(directory, stopEvent);
        });
    }
    catch(const std::exception& exception)
    {
        error = exception.what();
        Stop();
        m_failedRoot = projectRoot;
        return false;
    }

    return true;
}

void ProjectFileWatcher::Stop() noexcept
{
    if(m_stopEvent)
    {
        SetEvent(static_cast<HANDLE>(m_stopEvent));
    }

    if(m_thread.joinable())
    {
        m_thread.join();
    }

    if(m_directory)
    {
        CloseHandle(static_cast<HANDLE>(m_directory));
    }

    if(m_stopEvent)
    {
        CloseHandle(static_cast<HANDLE>(m_stopEvent));
    }

    m_directory = nullptr;
    m_stopEvent = nullptr;
    m_root.clear();

    {
        std::lock_guard lock(m_mutex);
        m_events.clear();
        m_suppressed.clear();
    }

    // Changes from the old root mean nothing for the next one.
    for(auto& [id, subscription] : m_subscriptions)
    {
        subscription.pending.clear();
        subscription.rescan = false;
    }
}

bool ProjectFileWatcher::IsWatching(const std::filesystem::path& projectRoot) const
{
    return m_directory && m_root == projectRoot;
}

bool ProjectFileWatcher::HasFailed(const std::filesystem::path& projectRoot) const
{
    return !m_failedRoot.empty() && m_failedRoot == projectRoot;
}

ProjectFileWatcher::SubscriptionID ProjectFileWatcher::Subscribe(Callback callback, std::chrono::milliseconds settle)
{
    const SubscriptionID id = m_nextSubscription++;
    m_subscriptions[id] = Subscription{std::move(callback), settle};
    return id;
}

void ProjectFileWatcher::Unsubscribe(SubscriptionID subscription) noexcept
{
    m_subscriptions.erase(subscription);
}

void ProjectFileWatcher::Suppress(const std::filesystem::path& path, std::chrono::milliseconds duration)
{
    const auto key = Key(path.lexically_normal().wstring());
    std::lock_guard lock(m_mutex);
    m_suppressed[key] = std::chrono::steady_clock::now() + duration;
}

std::wstring ProjectFileWatcher::Key(const std::wstring& path)
{
    std::wstring key = Lowered(path);
    std::replace(key.begin(), key.end(), L'/', L'\\');
    return key;
}

bool ProjectFileWatcher::IsFiltered(const std::wstring& relative)
{
    const auto separator = relative.find(L'\\');
    const auto first = Lowered(relative.substr(0, separator));
    return first == L"cache" || first == L".engine";
}

ProjectFileWatcher::Change ProjectFileWatcher::Describe(ChangeKind kind, const std::wstring& relative,
    const std::wstring& oldRelative) const
{
    Change change;
    change.kind = kind;

    if(!relative.empty())
    {
        change.path = m_root / relative;
        change.relativePath = GenericUtf8(relative);
    }

    if(!oldRelative.empty())
    {
        change.oldPath = m_root / oldRelative;
        change.oldRelativePath = GenericUtf8(oldRelative);
    }

    return change;
}

void ProjectFileWatcher::Merge(Subscription& subscription, const Event& event) const
{
    const auto key = Key(event.relative);
    auto existing = subscription.pending.find(key);

    if(event.kind == ChangeKind::Renamed)
    {
        // A file created and then renamed is simply added under its new name.
        const auto old = subscription.pending.find(Key(event.oldRelative));
        const bool created = old != subscription.pending.end() && old->second.change.kind == ChangeKind::Added;

        if(old != subscription.pending.end())
        {
            subscription.pending.erase(old);
        }

        const ChangeKind kind = created ? ChangeKind::Added : ChangeKind::Renamed;
        subscription.pending[key] = Pending{Describe(kind, event.relative, created ? std::wstring() : event.oldRelative),
            event.time};
        return;
    }

    if(existing == subscription.pending.end())
    {
        subscription.pending[key] = Pending{Describe(event.kind, event.relative, {}), event.time};
        return;
    }

    Pending& pending = existing->second;
    const ChangeKind before = pending.change.kind;
    pending.last = event.time;

    if(before == ChangeKind::Added && event.kind == ChangeKind::Removed)
    {
        subscription.pending.erase(existing); // Created and deleted between two dispatches: nothing happened.
        return;
    }

    if(before == ChangeKind::Removed && event.kind == ChangeKind::Added)
    {
        pending.change.kind = ChangeKind::Modified; // Replaced.
        return;
    }

    if(before == ChangeKind::Renamed && event.kind == ChangeKind::Removed)
    {
        // Renamed and then deleted: the old name is gone.
        const auto oldRelative = pending.change.oldRelativePath;
        const auto oldPath = pending.change.oldPath;
        subscription.pending.erase(existing);
        Change removed;
        removed.kind = ChangeKind::Removed;
        removed.path = oldPath;
        removed.relativePath = oldRelative;
        subscription.pending[Key(oldPath.lexically_relative(m_root).wstring())] = Pending{std::move(removed), event.time};
        return;
    }

    if((before == ChangeKind::Added || before == ChangeKind::Renamed) && event.kind == ChangeKind::Modified)
    {
        return; // Still added (or renamed); the subscriber reads the new content anyway.
    }

    pending.change.kind = event.kind;
}

bool ProjectFileWatcher::HasPendingChanges(SubscriptionID subscription)
{
    {
        std::lock_guard lock(m_mutex);

        if(!m_events.empty())
        {
            return true;
        }
    }

    const auto found = m_subscriptions.find(subscription);
    return found != m_subscriptions.end() && (found->second.rescan || !found->second.pending.empty());
}

void ProjectFileWatcher::Dispatch()
{
    std::vector<Event> events;

    {
        std::lock_guard lock(m_mutex);
        events.swap(m_events);
    }

    const bool waiting = std::any_of(m_subscriptions.begin(), m_subscriptions.end(), [](const auto& entry)
    {
        return entry.second.rescan || !entry.second.pending.empty();
    });

    if(events.empty() && !waiting)
    {
        return;
    }

    for(auto& [id, subscription] : m_subscriptions)
    {
        for(const auto& event : events)
        {
            if(event.kind == ChangeKind::Rescan)
            {
                subscription.rescan = true;
                subscription.rescanTime = event.time;
            }
            else
            {
                Merge(subscription, event);
            }
        }
    }

    const auto now = std::chrono::steady_clock::now();
    std::vector<std::pair<SubscriptionID, std::vector<Change>>> batches;

    for(auto& [id, subscription] : m_subscriptions)
    {
        std::vector<Change> batch;

        if(subscription.rescan)
        {
            if(now - subscription.rescanTime >= subscription.settle)
            {
                // Everything is treated as changed: the individual changes add nothing.
                batch.push_back(Change{ChangeKind::Rescan});
                subscription.pending.clear();
                subscription.rescan = false;
            }
        }
        else
        {
            for(auto entry = subscription.pending.begin(); entry != subscription.pending.end();)
            {
                if(now - entry->second.last >= subscription.settle)
                {
                    batch.push_back(std::move(entry->second.change));
                    entry = subscription.pending.erase(entry);
                }
                else
                {
                    ++entry;
                }
            }
        }

        if(!batch.empty())
        {
            batches.emplace_back(id, std::move(batch));
        }
    }

    // Callbacks may subscribe or unsubscribe: each is looked up again before it runs.
    for(auto& [id, batch] : batches)
    {
        const auto subscription = m_subscriptions.find(id);

        if(subscription != m_subscriptions.end() && subscription->second.callback)
        {
            const Callback callback = subscription->second.callback;
            callback(batch);
        }
    }
}

void ProjectFileWatcher::Run(void* directoryHandle, void* stopHandle)
{
    HANDLE directory = static_cast<HANDLE>(directoryHandle);
    HANDLE stopEvent = static_cast<HANDLE>(stopHandle);
    OVERLAPPED overlapped{};
    overlapped.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    if(!overlapped.hEvent)
    {
        return;
    }

    const std::wstring root = m_root.wstring();

    // DWORD-aligned, as ReadDirectoryChangesW requires; 64 KiB is its limit for network shares.
    std::vector<DWORD> buffer(16 * 1024);

    for(;;)
    {
        ResetEvent(overlapped.hEvent);

        if(!ReadDirectoryChangesW(directory, buffer.data(), static_cast<DWORD>(buffer.size() * sizeof(DWORD)), TRUE,
            FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE,
            nullptr, &overlapped, nullptr))
        {
            break;
        }

        const HANDLE handles[2] = {stopEvent, overlapped.hEvent};
        const DWORD signalled = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        DWORD bytes = 0;

        if(signalled != WAIT_OBJECT_0 + 1)
        {
            CancelIoEx(directory, &overlapped);
            GetOverlappedResult(directory, &overlapped, &bytes, TRUE);
            break;
        }

        if(!GetOverlappedResult(directory, &overlapped, &bytes, FALSE))
        {
            break;
        }

        const auto now = std::chrono::steady_clock::now();
        std::lock_guard lock(m_mutex);

        if(bytes == 0)
        {
            // The system's buffer overflowed: individual changes are lost.
            m_events.push_back(Event{ChangeKind::Rescan, {}, {}, now});
            continue;
        }

        std::erase_if(m_suppressed, [now](const auto& entry)
        {
            return entry.second <= now;
        });

        const auto suppressed = [&](const std::wstring& relative)
        {
            if(m_suppressed.empty())
            {
                return false;
            }

            const auto absolute = (std::filesystem::path(root) / relative).lexically_normal();
            return m_suppressed.contains(Key(absolute.wstring()));
        };

        std::wstring renamedFrom;
        const auto* entry = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(buffer.data());

        for(;;)
        {
            const std::wstring name(entry->FileName, entry->FileNameLength / sizeof(WCHAR));
            const bool dropped = IsFiltered(name) || suppressed(name);

            switch(entry->Action)
            {
            case FILE_ACTION_RENAMED_OLD_NAME:
                if(!renamedFrom.empty() && !IsFiltered(renamedFrom) && !suppressed(renamedFrom))
                {
                    m_events.push_back(Event{ChangeKind::Removed, renamedFrom, {}, now}); // Moved out of the project.
                }

                renamedFrom = name;
                break;
            case FILE_ACTION_RENAMED_NEW_NAME:
            {
                const bool fromKept = !renamedFrom.empty() && !IsFiltered(renamedFrom) && !suppressed(renamedFrom);

                if(!dropped && fromKept)
                {
                    m_events.push_back(Event{ChangeKind::Renamed, name, renamedFrom, now});
                }
                else if(!dropped)
                {
                    m_events.push_back(Event{ChangeKind::Added, name, {}, now}); // Moved in from a filtered place.
                }
                else if(fromKept)
                {
                    m_events.push_back(Event{ChangeKind::Removed, renamedFrom, {}, now}); // Moved into a filtered place.
                }

                renamedFrom.clear();
                break;
            }
            case FILE_ACTION_ADDED:
                if(!dropped)
                {
                    m_events.push_back(Event{ChangeKind::Added, name, {}, now});
                }

                break;
            case FILE_ACTION_REMOVED:
                if(!dropped)
                {
                    m_events.push_back(Event{ChangeKind::Removed, name, {}, now});
                }

                break;
            default:
                if(!dropped)
                {
                    m_events.push_back(Event{ChangeKind::Modified, name, {}, now});
                }

                break;
            }

            if(entry->NextEntryOffset == 0)
            {
                break;
            }

            entry = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(reinterpret_cast<const std::byte*>(entry) +
                entry->NextEntryOffset);
        }

        if(!renamedFrom.empty() && !IsFiltered(renamedFrom) && !suppressed(renamedFrom))
        {
            m_events.push_back(Event{ChangeKind::Removed, renamedFrom, {}, now});
        }
    }

    CloseHandle(overlapped.hEvent);
}
