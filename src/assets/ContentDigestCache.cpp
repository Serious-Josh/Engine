#include "assets/ContentDigestCache.h"

#include "Renderer/Preview/MaterialThumbnailValidation.h"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cwctype>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>

#include <Windows.h>

namespace
{
    // Entries are small (a path, a stat and 64 hex digits); a project that somehow exceeds this keeps the newest.
    constexpr std::size_t MaximumEntries = 65'536;
    constexpr char FileHeader[] = "engine-content-digests v2";
    // Read too: the same lines without the change identity field.
    constexpr char FileHeaderV1[] = "engine-content-digests v1";
    // Changes are written once they have been quiet this long (a folder of new thumbnails hashes many files at once).
    constexpr std::chrono::milliseconds WriteDelay{2000};

    std::uint64_t Fnv1a(const unsigned char* data, std::size_t size)
    {
        std::uint64_t hash = 14695981039346656037ull;

        for(std::size_t index = 0; index < size; ++index)
        {
            hash = (hash ^ data[index]) * 1099511628211ull;
        }

        return hash;
    }

    // The same rule as the thumbnail disk caches: never follow a directory alias or a reparse point on the way to the store.
    bool SafePath(const std::filesystem::path& path)
    {
        std::filesystem::path prefix;

        for(const auto& component : path)
        {
            prefix /= component;

            if(!prefix.has_root_directory())
            {
                continue;
            }

            const DWORD attributes = GetFileAttributesW(prefix.c_str());

            if(attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
            {
                return false;
            }
        }

        return true;
    }

    // Windows paths compare without case; the key is the normalized, lower-cased generic form.
    std::wstring Key(const std::filesystem::path& path)
    {
        std::wstring key = path.lexically_normal().generic_wstring();
        std::transform(key.begin(), key.end(), key.begin(), [](wchar_t character)
        {
            return static_cast<wchar_t>(std::towlower(character));
        });
        return key;
    }

    struct Entry
    {
        std::filesystem::path path;
        ContentDigestCache::Stat stat;
        std::string digest;
        // SourceDigestMemo::ChangeIdentity at the time of hashing, or empty (only stat-trusted lookups may use the entry).
        std::string change;
        std::uint64_t serial = 0;
    };

    class Store
    {
    public:
        ~Store()
        {
            // Engine::Shutdown closes the store explicitly; this only covers early exits.
            Close();
        }

        void OpenProject(const std::filesystem::path& projectRoot)
        {
            // Several workers may open the same project at once; opening and closing never interleave.
            std::lock_guard openLock(m_openMutex);
            const std::wstring rootKey = Key(projectRoot);

            {
                std::lock_guard lock(m_mutex);

                if(m_rootKey == rootKey && !rootKey.empty())
                {
                    return;
                }
            }

            CloseLocked();
            const std::filesystem::path file = ResolveStoreFile(projectRoot);
            std::lock_guard lock(m_mutex);
            m_rootKey = rootKey;
            m_file = file;
            m_entries.clear();
            m_forgotten.clear();
            m_dirty = false;
            m_loaded = file.empty();
            m_stop = false;

            if(!file.empty())
            {
                m_thread = std::thread([this]
                {
                    Run();
                });
            }
        }

        void Close()
        {
            std::lock_guard openLock(m_openMutex);
            CloseLocked();
        }

        void CloseLocked()
        {
            {
                std::lock_guard lock(m_mutex);
                m_stop = true;
            }

            m_wake.notify_all();

            if(m_thread.joinable())
            {
                m_thread.join();
            }

            std::lock_guard lock(m_mutex);
            m_rootKey.clear();
            m_file.clear();
            m_loaded = true;
            m_stop = false;
        }

        std::string Find(const std::filesystem::path& path, const ContentDigestCache::Stat& stat)
        {
            std::lock_guard lock(m_mutex);
            const auto found = m_entries.find(Key(path));

            if(found == m_entries.end() || found->second.stat != stat)
            {
                ++m_statistics.misses;
                return {};
            }

            ++m_statistics.hits;
            return found->second.digest;
        }

        void Remember(const std::filesystem::path& path, const ContentDigestCache::Stat& stat, std::string digest,
            std::string change = {})
        {
            if(digest.empty())
            {
                return;
            }

            std::lock_guard lock(m_mutex);

            if(change.empty())
            {
                // The same content hashed again by a stat-trusted reader keeps the change identity it was saved with; it is
                // only ever matched against the file's current counter.
                const auto found = m_entries.find(Key(path));

                if(found != m_entries.end() && found->second.stat == stat && found->second.digest == digest)
                {
                    change = found->second.change;
                }
            }

            Insert(path, stat, std::move(digest), std::move(change));
            MarkDirty();
        }

        std::string FindChanged(const std::filesystem::path& path, const ContentDigestCache::Stat& stat, std::string_view change)
        {
            std::lock_guard lock(m_mutex);
            const auto found = m_entries.find(Key(path));

            if(change.empty() || found == m_entries.end() || found->second.stat != stat || found->second.change != change)
            {
                ++m_statistics.changeMisses;
                return {};
            }

            ++m_statistics.changeHits;
            return found->second.digest;
        }

        void Forget(const std::wstring& key, const std::string& digest)
        {
            if(m_forgotten.size() >= 16384)
            {
                m_forgotten.clear();
            }

            m_forgotten.insert_or_assign(key, digest);
        }

        void Invalidate(const std::filesystem::path& path)
        {
            std::lock_guard lock(m_mutex);
            const auto found = m_entries.find(Key(path));

            if(found != m_entries.end())
            {
                Forget(found->first, found->second.digest);
                m_entries.erase(found);
                MarkDirty();
            }
        }

        std::string FindLatest(const std::filesystem::path& path)
        {
            std::lock_guard lock(m_mutex);
            const auto key = Key(path);
            const auto found = m_entries.find(key);

            if(found != m_entries.end())
            {
                return found->second.digest;
            }

            const auto forgotten = m_forgotten.find(key);
            return forgotten == m_forgotten.end() ? std::string() : forgotten->second;
        }

        void Move(const std::filesystem::path& from, const std::filesystem::path& to)
        {
            std::lock_guard lock(m_mutex);
            const auto found = m_entries.find(Key(from));

            if(found == m_entries.end())
            {
                return;
            }

            Entry entry = found->second;
            Forget(found->first, entry.digest);
            m_entries.erase(found);
            m_entries.insert_or_assign(Key(to), std::move(entry));
            MarkDirty();
        }

        bool WaitUntilLoaded(std::chrono::milliseconds timeout)
        {
            std::unique_lock lock(m_mutex);
            return m_loadedSignal.wait_for(lock, timeout, [this]
            {
                return m_loaded;
            });
        }

        void CountHash(std::uintmax_t bytes)
        {
            std::lock_guard lock(m_mutex);
            ++m_statistics.hashedFiles;
            m_statistics.hashedBytes += bytes;
        }

        ContentDigestCache::Statistics Statistics()
        {
            std::lock_guard lock(m_mutex);
            auto statistics = m_statistics;
            statistics.entries = m_entries.size();
            statistics.loaded = m_loaded;
            return statistics;
        }

        std::filesystem::path File()
        {
            std::lock_guard lock(m_mutex);
            return m_file;
        }

    private:
        static std::filesystem::path ResolveStoreFile(const std::filesystem::path& projectRoot)
        {
            try
            {
                std::array<wchar_t, 32768> local{};
                const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", local.data(), static_cast<DWORD>(local.size()));

                if(projectRoot.empty() || length == 0 || length >= local.size())
                {
                    return {};
                }

                const std::filesystem::path base(local.data());

                if(!base.is_absolute() || !SafePath(base))
                {
                    return {};
                }

                // Keyed like MaterialThumbnails/<hash>: the FNV-1a of the canonical project root's generic UTF-8 form.
                const auto project = projectRoot.generic_u8string();
                const auto hash = Fnv1a(reinterpret_cast<const unsigned char*>(project.data()), project.size());
                return base / "Engine" / "ContentDigests" / std::to_string(hash) / "digests.txt";
            }
            catch(...)
            {
                return {};
            }
        }

        void Insert(const std::filesystem::path& path, const ContentDigestCache::Stat& stat, std::string digest,
            std::string change = {})
        {
            auto& entry = m_entries[Key(path)];
            entry.path = path;
            entry.stat = stat;
            entry.digest = std::move(digest);
            entry.change = std::move(change);
            entry.serial = ++m_serial;

            if(m_entries.size() > MaximumEntries)
            {
                // Keep the newest half rather than evicting one by one.
                std::vector<std::uint64_t> serials;
                serials.reserve(m_entries.size());

                for(const auto& [key, existing] : m_entries)
                {
                    serials.push_back(existing.serial);
                }

                std::nth_element(serials.begin(), serials.begin() + serials.size() / 2, serials.end());
                const std::uint64_t median = serials[serials.size() / 2];
                std::erase_if(m_entries, [median](const auto& item)
                {
                    return item.second.serial < median;
                });
            }
        }

        void MarkDirty()
        {
            if(m_file.empty())
            {
                return;
            }

            m_dirty = true;
            m_lastChange = std::chrono::steady_clock::now();
            m_wake.notify_all();
        }

        // Background thread: load once, then write changes after a quiet period, and once more when closing.
        void Run()
        {
            std::filesystem::path file;

            {
                std::lock_guard lock(m_mutex);
                file = m_file;
            }

            std::vector<Entry> loaded = Load(file);

            {
                std::lock_guard lock(m_mutex);

                for(auto& entry : loaded)
                {
                    // An entry computed this session (before the load finished) is newer than the saved one.
                    if(!m_entries.contains(Key(entry.path)))
                    {
                        Insert(entry.path, entry.stat, std::move(entry.digest), std::move(entry.change));
                    }
                }

                m_statistics.loadedEntries += loaded.size();
                m_loaded = true;
            }

            m_loadedSignal.notify_all();

            for(;;)
            {
                std::unique_lock lock(m_mutex);
                m_wake.wait(lock, [this]
                {
                    return m_stop || m_dirty;
                });

                if(!m_stop)
                {
                    // Debounce: wait until no change arrived for WriteDelay (or until closing).
                    while(!m_stop && std::chrono::steady_clock::now() - m_lastChange < WriteDelay)
                    {
                        m_wake.wait_until(lock, m_lastChange + WriteDelay);
                    }
                }

                const bool stop = m_stop;

                if(m_dirty)
                {
                    std::vector<Entry> snapshot;
                    snapshot.reserve(m_entries.size());

                    for(const auto& [key, entry] : m_entries)
                    {
                        snapshot.push_back(entry);
                    }

                    m_dirty = false;
                    lock.unlock();
                    const bool written = Save(file, snapshot);
                    lock.lock();

                    if(written)
                    {
                        ++m_statistics.writes;
                    }
                }

                if(stop)
                {
                    return;
                }
            }
        }

        static std::vector<Entry> Load(const std::filesystem::path& file)
        {
            std::vector<Entry> entries;

            try
            {
                if(file.empty() || !SafePath(file.parent_path()) || !std::filesystem::is_regular_file(file))
                {
                    return entries;
                }

                std::ifstream input(file, std::ios::binary);
                std::string line;

                if(!std::getline(input, line) || (line != FileHeader && line != FileHeaderV1))
                {
                    return entries;
                }

                const bool withChange = line == FileHeader;

                // One entry per line: size, last-write ticks, 64 hex digits, change identity (v2, may be empty), UTF-8 path
                // (paths cannot hold tabs or newlines).
                while(std::getline(input, line) && entries.size() < MaximumEntries)
                {
                    std::istringstream fields(line);
                    std::string size;
                    std::string modified;
                    std::string digest;
                    std::string change;
                    std::string path;

                    if(!std::getline(fields, size, '\t') || !std::getline(fields, modified, '\t') ||
                       !std::getline(fields, digest, '\t') || (withChange && !std::getline(fields, change, '\t')) ||
                       !std::getline(fields, path) || digest.size() != 64 || path.empty())
                    {
                        continue;
                    }

                    Entry entry;
                    entry.change = std::move(change);
                    entry.stat.size = std::stoull(size);
                    entry.stat.modified = std::stoll(modified);
                    entry.digest = std::move(digest);
                    entry.path = std::filesystem::path(std::u8string(path.begin(), path.end()));
                    entries.push_back(std::move(entry));
                }
            }
            catch(...)
            {
                // A damaged store only costs hashing again; it is rewritten at the next change.
                entries.clear();
            }

            return entries;
        }

        static bool Save(const std::filesystem::path& file, const std::vector<Entry>& entries)
        {
            std::filesystem::path temporary;

            try
            {
                std::error_code ignored;
                std::filesystem::create_directories(file.parent_path(), ignored);

                if(!SafePath(file.parent_path()))
                {
                    return false;
                }

                temporary = file;
                temporary += L".tmp" + std::to_wstring(GetCurrentProcessId());

                {
                    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
                    output << FileHeader << '\n';

                    for(const auto& entry : entries)
                    {
                        const auto path = entry.path.generic_u8string();
                        output << entry.stat.size << '\t' << entry.stat.modified << '\t' << entry.digest << '\t' << entry.change << '\t';
                        output.write(reinterpret_cast<const char*>(path.data()), static_cast<std::streamsize>(path.size()));
                        output << '\n';
                    }

                    output.flush();

                    if(!output)
                    {
                        std::filesystem::remove(temporary, ignored);
                        return false;
                    }
                }

                if(!MoveFileExW(temporary.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
                {
                    std::filesystem::remove(temporary, ignored);
                    return false;
                }

                return true;
            }
            catch(...)
            {
                std::error_code ignored;

                if(!temporary.empty())
                {
                    std::filesystem::remove(temporary, ignored);
                }

                return false;
            }
        }

        std::mutex m_openMutex;
        std::mutex m_mutex;
        std::condition_variable m_wake;
        std::condition_variable m_loadedSignal;
        std::thread m_thread;
        std::unordered_map<std::wstring, Entry> m_entries;
        // Assets in any folder (D7): digests of paths invalidated or moved away this session, so a file that went missing can
        // still be matched by its last content. Memory only, bounded.
        std::unordered_map<std::wstring, std::string> m_forgotten;
        std::wstring m_rootKey;
        std::filesystem::path m_file;
        std::chrono::steady_clock::time_point m_lastChange{};
        std::uint64_t m_serial = 0;
        ContentDigestCache::Statistics m_statistics;
        bool m_loaded = true;
        bool m_dirty = false;
        bool m_stop = false;
    };

    Store& Shared()
    {
        static Store store;
        return store;
    }
}

namespace ContentDigestCache
{
    Stat Inspect(const std::filesystem::path& path)
    {
        return {std::filesystem::file_size(path), std::filesystem::last_write_time(path).time_since_epoch().count()};
    }

    void OpenProject(const std::filesystem::path& projectRoot)
    {
        Shared().OpenProject(projectRoot);
    }

    void Close()
    {
        Shared().Close();
    }

    std::string Find(const std::filesystem::path& path, const Stat& stat)
    {
        return Shared().Find(path, stat);
    }

    void Store(const std::filesystem::path& path, const Stat& stat, std::string digest, std::string change)
    {
        Shared().Remember(path, stat, std::move(digest), std::move(change));
    }

    std::string FindChanged(const std::filesystem::path& path, const Stat& stat, std::string_view change)
    {
        return Shared().FindChanged(path, stat, change);
    }

    std::string Digest(const std::filesystem::path& path, std::chrono::milliseconds loadWait)
    {
        auto& store = Shared();
        const Stat before = Inspect(path);

        if(auto remembered = store.Find(path, before); !remembered.empty())
        {
            return remembered;
        }

        // Startup: the saved store may still be loading; it very likely knows this file.
        if(store.WaitUntilLoaded(loadWait))
        {
            if(auto remembered = store.Find(path, before); !remembered.empty())
            {
                return remembered;
            }
        }

        // A fresh hasher reads the whole file and fails if its stat changes meanwhile (never remember an unstable read).
        MaterialThumbnailValidation hasher;
        std::string digest = hasher.Digest(path);
        const Stat after = Inspect(path);

        if(after != before)
        {
            throw std::runtime_error("Source changed while its digest was computed; retry: " + path.string());
        }

        store.CountHash(after.size);
        store.Remember(path, after, digest);
        return digest;
    }

    bool WaitUntilLoaded(std::chrono::milliseconds timeout)
    {
        return Shared().WaitUntilLoaded(timeout);
    }

    void Invalidate(const std::filesystem::path& path)
    {
        Shared().Invalidate(path);
    }

    std::string FindLatest(const std::filesystem::path& path)
    {
        return Shared().FindLatest(path);
    }

    void Move(const std::filesystem::path& from, const std::filesystem::path& to)
    {
        Shared().Move(from, to);
    }

    Statistics GetStatistics()
    {
        return Shared().Statistics();
    }

    std::filesystem::path StoreFile()
    {
        return Shared().File();
    }
}
