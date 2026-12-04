#include "assets/SourceDigestMemo.h"

#include "Renderer/Preview/MaterialThumbnailValidation.h"

#include <cstdint>
#include <map>
#include <mutex>
#include <utility>

#include <Windows.h>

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
        std::lock_guard lock(memo.mutex);

        if (memo.digests.size() >= MaximumEntries)
        {
            memo.digests.clear();
        }

        memo.digests.insert_or_assign(std::pair(path, std::string(identity)), std::move(digest));
    }

    std::string Digest(const std::filesystem::path& path, void* pinned)
    {
        const auto identity = Identity(pinned);

        if (auto remembered = Find(path, identity); !remembered.empty())
        {
            return remembered;
        }

        MaterialThumbnailValidation validation;
        auto digest = validation.Digest(path);
        Store(path, identity, digest);
        return digest;
    }
}
