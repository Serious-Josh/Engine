#include "assets/SourceDigestMemo.h"

#include "assets/ContentDigestCache.h"
#include "Renderer/Preview/MaterialThumbnailValidation.h"

#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <string_view>
#include <utility>

#include <Windows.h>
#include <winioctl.h>

namespace
{
    // Entries are small (a path, an identity and a digest); a session that somehow exceeds this starts over.
    constexpr size_t MaximumEntries = 65'536;

    struct Memo
    {
        std::mutex mutex;
        std::map<std::pair<std::filesystem::path, std::string>, std::string, std::less<>> digests;
    };

    Memo& Shared()
    {
        static Memo memo;
        return memo;
    }
}

namespace
{
    // The change journal id of the volume holding `handle`, remembered per volume serial; empty when it cannot be read (the
    // query may need rights this process lacks). It guards against a journal deleted and recreated, which restarts the
    // counters.
    std::string JournalID(HANDLE handle, DWORD volumeSerial)
    {
        static std::mutex mutex;
        static std::map<DWORD, std::string> journals;

        {
            std::lock_guard lock(mutex);

            if(const auto found = journals.find(volumeSerial); found != journals.end())
            {
                return found->second;
            }
        }

        std::string journal;
        std::wstring name(1024, L'\0');
        const DWORD length = GetFinalPathNameByHandleW(handle, name.data(), static_cast<DWORD>(name.size()), VOLUME_NAME_GUID);

        if(length > 0 && length < name.size())
        {
            name.resize(length);
            // "\\?\Volume{GUID}\rest" -> "\\?\Volume{GUID}" (no trailing separator opens the volume itself).
            const auto end = name.find(L'\\', 4);

            if(name.rfind(L"\\\\?\\Volume{", 0) == 0 && end != std::wstring::npos)
            {
                const std::wstring volume = name.substr(0, end);
                const HANDLE device = CreateFileW(volume.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                    OPEN_EXISTING, 0, nullptr);

                if(device != INVALID_HANDLE_VALUE)
                {
                    USN_JOURNAL_DATA_V0 data{};
                    DWORD returned = 0;

                    if(DeviceIoControl(device, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &data, sizeof(data), &returned, nullptr) &&
                       returned >= sizeof(data))
                    {
                        journal = std::to_string(data.UsnJournalID);
                    }

                    CloseHandle(device);
                }
            }
        }

        std::lock_guard lock(mutex);
        journals.emplace(volumeSerial, journal);
        return journal;
    }

    // The NTFS change journal form: `identity`, the file reference number, the file's USN and the volume's journal id. Empty when
    // the volume keeps no journal (it is off by default on many data drives) or has never recorded this file.
    std::string JournalChangeIdentity(HANDLE file, const BY_HANDLE_FILE_INFORMATION& info, const std::string& identity)
    {
        READ_FILE_USN_DATA request{};
        request.MinMajorVersion = 2;
        request.MaxMajorVersion = 3;
        alignas(8) unsigned char buffer[1024]{};
        DWORD returned = 0;

        if(!DeviceIoControl(file, FSCTL_READ_FILE_USN_DATA, &request, sizeof(request), buffer, sizeof(buffer), &returned, nullptr) ||
           returned < sizeof(USN_RECORD_COMMON_HEADER))
        {
            return {};
        }

        const auto* header = reinterpret_cast<const USN_RECORD_COMMON_HEADER*>(buffer);
        USN usn = 0;
        std::string fileID;

        if(header->MajorVersion == 2 && returned >= offsetof(USN_RECORD_V2, FileName))
        {
            const auto* record = reinterpret_cast<const USN_RECORD_V2*>(buffer);
            usn = record->Usn;
            fileID = std::to_string(record->FileReferenceNumber);
        }
        else if(header->MajorVersion == 3 && returned >= offsetof(USN_RECORD_V3, FileName))
        {
            const auto* record = reinterpret_cast<const USN_RECORD_V3*>(buffer);
            usn = record->Usn;

            for(const BYTE byte : record->FileReferenceNumber.Identifier)
            {
                fileID += "0123456789abcdef"[byte >> 4];
                fileID += "0123456789abcdef"[byte & 15];
            }
        }

        // A zero counter means no change journal has ever recorded this file: nothing proves it unchanged.
        if(usn <= 0 || fileID.empty())
        {
            return {};
        }

        return identity + ":" + fileID + ":usn" + std::to_string(usn) + ":j" + JournalID(file, info.dwVolumeSerialNumber);
    }

    // Josh 2026-12-23 (fallback where the journal is off): on NTFS only, `identity`, the 64-bit volume serial, the 128-bit file
    // ID, the size and the file's change time. NTFS sets the change time itself on every write, attribute or time change
    // (restoring the last-write time with SetFileTime moves it too), and copy or restore tools do not carry it over, unlike the
    // last-write time. Empty on other file systems (FAT, exFAT, network shares) or when any part cannot be read.
    std::string ChangeTimeIdentity(HANDLE file, const std::string& identity)
    {
        wchar_t fileSystem[MAX_PATH + 1]{};

        if(!GetVolumeInformationByHandleW(file, nullptr, 0, nullptr, nullptr, nullptr, fileSystem, MAX_PATH + 1) ||
           std::wstring_view(fileSystem) != L"NTFS")
        {
            return {};
        }

        FILE_ID_INFO id{};
        FILE_STANDARD_INFO standard{};
        FILE_BASIC_INFO basic{};

        if(!GetFileInformationByHandleEx(file, FileIdInfo, &id, sizeof(id)) ||
           !GetFileInformationByHandleEx(file, FileStandardInfo, &standard, sizeof(standard)) ||
           !GetFileInformationByHandleEx(file, FileBasicInfo, &basic, sizeof(basic)) || basic.ChangeTime.QuadPart == 0)
        {
            return {};
        }

        std::string fileID;

        for(const BYTE byte : id.FileId.Identifier)
        {
            fileID += "0123456789abcdef"[byte >> 4];
            fileID += "0123456789abcdef"[byte & 15];
        }

        return identity + ":" + std::to_string(id.VolumeSerialNumber) + ":" + fileID + ":" +
            std::to_string(standard.EndOfFile.QuadPart) + ":ctime" + std::to_string(basic.ChangeTime.QuadPart);
    }
}

namespace SourceDigestMemo
{
    std::string Identity(void* handle)
    {
        BY_HANDLE_FILE_INFORMATION info{};

        if (!GetFileInformationByHandle(static_cast<HANDLE>(handle), &info))
        {
            return {};
        }

        const auto size = (std::uint64_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
        return std::to_string(info.dwVolumeSerialNumber) + ":" + std::to_string(info.nFileIndexHigh) + ":" +
            std::to_string(info.nFileIndexLow) + ":" + std::to_string(size) + ":" +
            std::to_string(info.ftLastWriteTime.dwHighDateTime) + ":" + std::to_string(info.ftLastWriteTime.dwLowDateTime);
    }

    std::string ChangeIdentity(void* handle)
    {
        const HANDLE file = static_cast<HANDLE>(handle);
        BY_HANDLE_FILE_INFORMATION info{};
        const std::string identity = Identity(handle);

        if(identity.empty() || !GetFileInformationByHandle(file, &info))
        {
            return {};
        }

        if(auto journal = JournalChangeIdentity(file, info, identity); !journal.empty())
        {
            return journal;
        }

        return ChangeTimeIdentity(file, identity);
    }

    std::string Find(const std::filesystem::path& path, std::string_view identity)
    {
        if (identity.empty())
        {
            return {};
        }

        auto& memo = Shared();
        std::lock_guard lock(memo.mutex);
        const auto entry = memo.digests.find(std::pair(path, std::string(identity)));
        return entry != memo.digests.end() ? entry->second : std::string{};
    }

    void Store(const std::filesystem::path& path, std::string_view identity, std::string digest)
    {
        if (identity.empty() || digest.empty())
        {
            return;
        }

        auto& memo = Shared();
        std::unique_lock lock(memo.mutex);

        if (memo.digests.size() >= MaximumEntries)
        {
            memo.digests.clear();
        }

        memo.digests.insert_or_assign(std::pair(path, std::string(identity)), digest);
        lock.unlock();

        // Editor speed P1: a digest hashed here (scene loading, Build Game) also warms the thumbnails' persistent store. Callers
        // hold the file pinned with writers excluded, so its stat still describes the hashed bytes. The change identity is saved
        // with it so later sessions may reuse it (Digest below).
        try
        {
            HANDLE file = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, OPEN_EXISTING, 0, nullptr);
            std::string change;

            if(file != INVALID_HANDLE_VALUE)
            {
                // Saved only when it names the same file at the same size and time as the memo's identity.
                change = ChangeIdentity(file);
                CloseHandle(file);

                if(change.rfind(std::string(identity) + ":", 0) != 0)
                {
                    change.clear();
                }
            }

            ContentDigestCache::Store(path, ContentDigestCache::Inspect(path), std::move(digest), std::move(change));
        }
        catch (const std::exception&)
        {
        }
    }

    std::string Digest(const std::filesystem::path& path, void* pinned, Reuse reuse)
    {
        const auto identity = Identity(pinned);

        if (reuse == Reuse::Saved)
        {
            // Build Game rule (Josh 2026-12-23): where NTFS proves the last change (change journal, or else change time), a
            // digest is reused only for the same file at the same change, from this session or an earlier one (the project's
            // saved store). The pin keeps writers out, so the change cannot move while the caller uses the digest.
            if (const auto change = ChangeIdentity(pinned); !change.empty())
            {
                try
                {
                    ContentDigestCache::WaitUntilLoaded(std::chrono::milliseconds(5000));

                    if (auto saved = ContentDigestCache::FindChanged(path, ContentDigestCache::Inspect(path), change); !saved.empty())
                    {
                        return saved;
                    }
                }
                catch (const std::exception&)
                {
                }
            }
            // Not NTFS (FAT, exFAT, network shares): this process's memo only (L6), never a saved digest.
            else if (auto remembered = Find(path, identity); !remembered.empty())
            {
                return remembered;
            }
        }

        MaterialThumbnailValidation validation;
        auto digest = validation.Digest(path);
        Store(path, identity, digest);

        return digest;
    }
}
