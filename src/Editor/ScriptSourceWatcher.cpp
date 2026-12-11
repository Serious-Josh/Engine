#include "Editor/ScriptSourceWatcher.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <vector>
#include <cstddef>
#include <cwctype>

namespace
{
constexpr wchar_t ScriptFolder[] = L"Content\\Scripts";
constexpr char ScriptSectionPrefix[] = "Content/Scripts/";

bool IsScriptFile(const std::wstring& name)
{
    if(name.size() < 3)
    {
        return false;
    }

    const auto extension = name.substr(name.size() - 3);
    return extension[0] == L'.' && std::towlower(extension[1]) == L'a' && std::towlower(extension[2]) == L's';
}

std::string SectionName(const std::wstring& relative)
{
    const auto utf8 = std::filesystem::path(relative).u8string();
    std::string section(ScriptSectionPrefix);
    section.append(utf8.begin(), utf8.end());
    std::replace(section.begin(), section.end(), '\\', '/');
    return section;
}
}

ScriptSourceWatcher::~ScriptSourceWatcher()
{
    Stop();
}

bool ScriptSourceWatcher::Start(const std::filesystem::path& projectRoot, std::string& error)
{
    Stop();
    const auto folder = projectRoot / ScriptFolder;
    HANDLE directory = CreateFileW(folder.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);

    if(directory == INVALID_HANDLE_VALUE)
    {
        error = "cannot open " + folder.string() + " (error " + std::to_string(GetLastError()) + ")";
        return false;
    }

    HANDLE stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    if(!stopEvent)
    {
        CloseHandle(directory);
        error = "cannot create the watcher's stop event";
        return false;
    }

    m_root = projectRoot;
    m_directory = directory;
    m_stopEvent = stopEvent;

    try
    {
        m_thread = std::thread([this, directory, stopEvent] { Run(directory, stopEvent); });
    }
    catch(const std::exception& exception)
    {
        error = exception.what();
        Stop();
        return false;
    }

    return true;
}

void ScriptSourceWatcher::Stop() noexcept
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
    std::lock_guard lock(m_mutex);
    m_pending.clear();
    m_overflow = false;
}

bool ScriptSourceWatcher::IsWatching(const std::filesystem::path& projectRoot) const
{
    return m_directory && m_root == projectRoot;
}

std::vector<std::string> ScriptSourceWatcher::TakeSettledChanges(std::chrono::milliseconds quiet, bool& overflow)
{
    std::vector<std::string> settled;
    overflow = false;
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard lock(m_mutex);

    for(auto entry = m_pending.begin(); entry != m_pending.end();)
    {
        if(now - entry->second >= quiet)
        {
            settled.push_back(entry->first);
            entry = m_pending.erase(entry);
        }
        else
        {
            ++entry;
        }
    }

    if(m_overflow && now - m_overflowTime >= quiet)
    {
        overflow = true;
        m_overflow = false;
    }

    return settled;
}

void ScriptSourceWatcher::Run(void* directoryHandle, void* stopHandle)
{
    HANDLE directory = static_cast<HANDLE>(directoryHandle);
    HANDLE stopEvent = static_cast<HANDLE>(stopHandle);
    OVERLAPPED overlapped{};
    overlapped.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    if(!overlapped.hEvent)
    {
        return;
    }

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
            m_overflow = true;
            m_overflowTime = now;
            continue;
        }

        const auto* entry = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(buffer.data());

        for(;;)
        {
            const std::wstring name(entry->FileName, entry->FileNameLength / sizeof(WCHAR));

            if(IsScriptFile(name))
            {
                m_pending[SectionName(name)] = now;
            }
            else if((entry->Action == FILE_ACTION_RENAMED_OLD_NAME || entry->Action == FILE_ACTION_RENAMED_NEW_NAME ||
                entry->Action == FILE_ACTION_REMOVED) && name.find(L'.') == std::wstring::npos)
            {
                // A renamed or removed folder may hold scripts: rebuild everything.
                m_overflow = true;
                m_overflowTime = now;
            }

            if(entry->NextEntryOffset == 0)
            {
                break;
            }

            entry = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(reinterpret_cast<const std::byte*>(entry) +
                entry->NextEntryOffset);
        }
    }

    CloseHandle(overlapped.hEvent);
}
