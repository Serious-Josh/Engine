#include "Editor/ScriptSourceWatcher.h"

#include "assets/AssetRecord.h"

#include <algorithm>
#include <cctype>

namespace
{
bool IsScriptFile(const std::string& relative)
{
    if(relative.size() < 3)
    {
        return false;
    }

    const auto extension = relative.substr(relative.size() - 3);
    return extension[0] == '.' && std::tolower(static_cast<unsigned char>(extension[1])) == 'a' &&
        std::tolower(static_cast<unsigned char>(extension[2])) == 's';
}

// Assets in any folder: scripts may live in any project folder except the ones the Engine generates (the watcher already
// drops Cache/ and .engine/).
bool InScriptFolder(const std::string& relative)
{
    return !relative.empty() && !IsReservedAssetFolder(std::filesystem::path(std::u8string(relative.begin(), relative.end())));
}
}

ScriptSourceWatcher::~ScriptSourceWatcher()
{
    Stop();
}

bool ScriptSourceWatcher::Start(ProjectFileWatcher& watcher, const std::filesystem::path& projectRoot,
    std::chrono::milliseconds quiet, std::string& error)
{
    Stop();

    if(!watcher.IsWatching(projectRoot))
    {
        error = "the project folder " + projectRoot.string() + " is not being watched";
        return false;
    }

    m_watcher = &watcher;
    m_root = projectRoot;
    m_subscription = watcher.Subscribe([this](std::span<const ProjectFileWatcher::Change> changes)
    {
        OnChanges(changes);
    }, quiet);
    return true;
}

void ScriptSourceWatcher::Stop() noexcept
{
    if(m_watcher && m_subscription != 0)
    {
        m_watcher->Unsubscribe(m_subscription);
    }

    m_watcher = nullptr;
    m_subscription = 0;
    m_root.clear();
    m_settled.clear();
    m_overflow = false;
}

bool ScriptSourceWatcher::IsWatching(const std::filesystem::path& projectRoot) const
{
    return m_watcher && m_watcher->IsWatching(projectRoot) && m_root == projectRoot;
}

std::vector<std::string> ScriptSourceWatcher::TakeSettledChanges(bool& overflow)
{
    overflow = m_overflow;
    m_overflow = false;
    std::vector<std::string> settled;
    settled.swap(m_settled);
    return settled;
}

void ScriptSourceWatcher::OnChanges(std::span<const ProjectFileWatcher::Change> changes)
{
    const auto report = [this](const std::string& relative, bool folderGone)
    {
        if(!InScriptFolder(relative))
        {
            return;
        }

        const auto slash = relative.find_last_of('/');
        const std::string name = slash == std::string::npos ? relative : relative.substr(slash + 1);

        if(IsScriptFile(name))
        {
            // The section name is the project-relative path.
            const std::string& section = relative;

            if(std::find(m_settled.begin(), m_settled.end(), section) == m_settled.end())
            {
                m_settled.push_back(section);
            }
        }
        else if(folderGone && name.find('.') == std::string::npos)
        {
            // A renamed or removed folder may hold scripts: rebuild everything.
            m_overflow = true;
        }
    };

    for(const auto& change : changes)
    {
        switch(change.kind)
        {
        case ProjectFileWatcher::ChangeKind::Rescan:
            m_overflow = true;
            break;
        case ProjectFileWatcher::ChangeKind::Renamed:
            report(change.oldRelativePath, true);
            report(change.relativePath, true);
            break;
        case ProjectFileWatcher::ChangeKind::Removed:
            report(change.relativePath, true);
            break;
        default:
            report(change.relativePath, false);
            break;
        }
    }
}
