#include "Editor/EditorPreferences.h"

#include "assets/ProjectAssetRegistry.h"

#include <algorithm>
#include <cmath>
#include <exception>
#include <system_error>
#include <utility>

namespace
{
    std::filesystem::path PathFromUTF8(const std::string& text)
    {
        return std::filesystem::path(std::u8string(text.begin(), text.end()));
    }

    std::string PathToUTF8(const std::filesystem::path& path)
    {
        const auto utf8 = path.u8string();
        return std::string(utf8.begin(), utf8.end());
    }

    void AppendMessage(std::string& message, const std::string& addition)
    {
        if(!message.empty())
        {
            message += " ";
        }

        message += addition;
    }

    void ReadBool(const nlohmann::json& object, const char* key, bool& value, std::string& message,
        const char* group = "viewport")
    {
        const auto found = object.find(key);

        if(found == object.end())
        {
            return;
        }

        if(!found->is_boolean())
        {
            AppendMessage(message, std::string(group) + "." + key + " is not a boolean; using the default.");
            return;
        }

        value = found->get<bool>();
    }

    // Invalid, zero, negative, NaN or infinite intervals keep the default.
    void ReadInterval(const nlohmann::json& object, const char* key, float& value, std::string& message)
    {
        const auto found = object.find(key);

        if(found == object.end())
        {
            return;
        }

        const bool number = found->is_number();
        const double candidate = number ? found->get<double>() : 0.0;
        const auto asFloat = static_cast<float>(candidate);

        if(!number || !std::isfinite(candidate) || !ViewportGridSnap::IsValidInterval(asFloat))
        {
            AppendMessage(message, std::string("viewport.") + key + " is not a positive finite number; using the default.");
            return;
        }

        value = asFloat;
    }

    bool ReadRecentProject(const nlohmann::json& entry, RecentProject& project)
    {
        if(!entry.is_object())
        {
            return false;
        }

        const auto manifest = entry.find("manifest");

        if(manifest == entry.end() || !manifest->is_string() || manifest->get<std::string>().empty())
        {
            return false;
        }

        project.manifestPath = PathFromUTF8(manifest->get<std::string>());

        if(!project.manifestPath.is_absolute())
        {
            return false;
        }

        const auto readOptional = [&](const char* key, std::string& value)
        {
            const auto found = entry.find(key);

            if(found != entry.end() && found->is_string())
            {
                value = found->get<std::string>();
            }
        };

        readOptional("projectId", project.projectID);
        readOptional("name", project.displayName);
        readOptional("lastOpenedUtc", project.lastOpenedUtc);
        return true;
    }
}

EditorPreferences EditorPreferences::Load(const std::filesystem::path& path, LoadResult& result)
{
    std::string text;
    std::string error;
    result = {};
    result.status = PersonalSettingsFile::Read(path, text, error);

    if(result.status != PersonalSettingsFile::Status::Loaded)
    {
        result.message = error;
        return EditorPreferences();
    }

    return Parse(text, result);
}

EditorPreferences EditorPreferences::Parse(std::string_view text, LoadResult& result)
{
    EditorPreferences preferences;
    result.status = PersonalSettingsFile::Status::Loaded;
    result.message.clear();
    nlohmann::json document;

    try
    {
        document = nlohmann::json::parse(text);
    }
    catch(const std::exception& exception)
    {
        result.status = PersonalSettingsFile::Status::Malformed;
        result.message = std::string("Preferences are not valid JSON: ") + exception.what();
        return EditorPreferences();
    }

    const auto format = document.is_object() ? document.find("format") : document.end();
    const auto version = document.is_object() ? document.find("formatVersion") : document.end();

    const bool formatValid = format != document.end() && format->is_string() && format->get<std::string>() == kFormatName;

    if(!document.is_object() || !formatValid ||
        version == document.end() || !version->is_number_integer())
    {
        result.status = PersonalSettingsFile::Status::Malformed;
        result.message = "Preferences lack a valid format and formatVersion.";
        return EditorPreferences();
    }

    if(version->get<long long>() != kCurrentFormatVersion)
    {
        const bool newer = version->get<long long>() > kCurrentFormatVersion;
        result.status = newer ? PersonalSettingsFile::Status::UnsupportedVersion : PersonalSettingsFile::Status::Malformed;
        result.message = "Preferences format version " + std::to_string(version->get<long long>()) + " is not supported.";
        return EditorPreferences();
    }

    preferences.m_document = document;
    const auto viewport = document.find("viewport");

    if(viewport != document.end() && viewport->is_object())
    {
        ReadBool(*viewport, "snapEnabled", preferences.m_viewport.snapEnabled, result.message);
        ReadInterval(*viewport, "translationSnapInterval", preferences.m_viewport.translationSnapInterval, result.message);
        ReadInterval(*viewport, "rotationSnapIntervalDegrees", preferences.m_viewport.rotationSnapIntervalDegrees,
            result.message);
        ReadBool(*viewport, "gridVisible", preferences.m_viewport.gridVisible, result.message);
        const auto drawMode = viewport->find("drawMode");

        if(drawMode != viewport->end() && drawMode->is_string())
        {
            for(std::uint8_t mode = 0; mode < static_cast<std::uint8_t>(EditorViewMode::Count); ++mode)
            {
                if(drawMode->get<std::string>() == EditorViewModeName(static_cast<EditorViewMode>(mode)))
                {
                    preferences.m_viewport.drawMode = static_cast<EditorViewMode>(mode);
                }
            }
        }
    }

    const auto windows = document.find("windows");

    if(windows != document.end() && windows->is_object())
    {
        // "sky", its earlier name, is no longer read: it was stored open for people who had not asked for it.
        ReadBool(*windows, "skyOpen", preferences.m_windows.skyWindowVisible, result.message, "windows");
        ReadBool(*windows, "worldOpen", preferences.m_windows.worldWindowVisible, result.message, "windows");
    }

    const auto scripts = document.find("scripts");

    if(scripts != document.end() && scripts->is_object())
    {
        const auto mode = scripts->find("changesWhilePlaying");

        if(mode != scripts->end())
        {
            bool known = false;

            for(std::uint8_t index = 0; index < static_cast<std::uint8_t>(ScriptChangesWhilePlaying::Count); ++index)
            {
                const auto candidate = static_cast<ScriptChangesWhilePlaying>(index);

                if(mode->is_string() && mode->get<std::string>() == ScriptChangesWhilePlayingName(candidate))
                {
                    preferences.m_scripts.changesWhilePlaying = candidate;
                    known = true;
                }
            }

            if(!known)
            {
                AppendMessage(result.message, "scripts.changesWhilePlaying is not a known mode; using the default.");
            }
        }
    }

    const auto assetEditors = document.find("assetEditors");

    if(assetEditors != document.end() && assetEditors->is_object())
    {
        // Malformed entries are skipped one by one; nothing here is worth a message.
        const auto openTabs = assetEditors->find("openTabs");

        if(openTabs != assetEditors->end() && openTabs->is_object())
        {
            for(const auto& [project, tabs] : openTabs->items())
            {
                if(!tabs.is_array())
                {
                    continue;
                }

                auto& entries = preferences.m_assetEditors.openTabs[project];

                for(const auto& tab : tabs)
                {
                    const auto type = tab.is_object() ? tab.find("type") : tab.end();
                    const auto asset = tab.is_object() ? tab.find("asset") : tab.end();

                    if(type != tab.end() && type->is_string() && asset != tab.end() && asset->is_string())
                    {
                        entries.push_back({type->get<std::string>(), asset->get<std::string>()});
                    }
                }
            }
        }

        const auto activeTab = assetEditors->find("activeTab");

        if(activeTab != assetEditors->end() && activeTab->is_object())
        {
            for(const auto& [project, index] : activeTab->items())
            {
                if(index.is_number_integer())
                {
                    preferences.m_assetEditors.activeTab[project] = index.get<int>();
                }
            }
        }

        const auto categories = assetEditors->find("detailsCategories");

        if(categories != assetEditors->end() && categories->is_object())
        {
            for(const auto& [name, open] : categories->items())
            {
                if(open.is_boolean())
                {
                    preferences.m_assetEditors.detailsCategories[name] = open.get<bool>();
                }
            }
        }
    }

    const auto recent = document.find("recentProjects");

    if(recent != document.end() && recent->is_array())
    {
        for(const auto& entry : *recent)
        {
            RecentProject project;

            if(!ReadRecentProject(entry, project))
            {
                AppendMessage(result.message, "Skipped an invalid recent-project entry.");
                continue;
            }

            const bool duplicate = std::any_of(preferences.m_recentProjects.begin(), preferences.m_recentProjects.end(),
                [&](const RecentProject& existing)
                {
                    return SameManifest(existing.manifestPath, project.manifestPath);
                });

            if(!duplicate && preferences.m_recentProjects.size() < kMaximumRecentProjects)
            {
                preferences.m_recentProjects.push_back(std::move(project));
            }
        }
    }

    return preferences;
}

std::string EditorPreferences::Serialize() const
{
    nlohmann::json document = m_document;
    document["format"] = kFormatName;
    document["formatVersion"] = kCurrentFormatVersion;

    auto& viewport = document["viewport"];

    if(!viewport.is_object())
    {
        viewport = nlohmann::json::object();
    }

    viewport["snapEnabled"] = m_viewport.snapEnabled;
    viewport["translationSnapInterval"] = m_viewport.translationSnapInterval;
    viewport["rotationSnapIntervalDegrees"] = m_viewport.rotationSnapIntervalDegrees;
    viewport["gridVisible"] = m_viewport.gridVisible;
    viewport["drawMode"] = EditorViewModeName(m_viewport.drawMode);

    auto& windows = document["windows"];

    if(!windows.is_object())
    {
        windows = nlohmann::json::object();
    }

    windows.erase("sky");
    windows["skyOpen"] = m_windows.skyWindowVisible;
    windows["worldOpen"] = m_windows.worldWindowVisible;

    auto& scripts = document["scripts"];

    if(!scripts.is_object())
    {
        scripts = nlohmann::json::object();
    }

    scripts["changesWhilePlaying"] = ScriptChangesWhilePlayingName(m_scripts.changesWhilePlaying);

    // Written only once there is something to remember, so older preference files stay byte-identical.
    if(!m_assetEditors.openTabs.empty() || !m_assetEditors.activeTab.empty() ||
       !m_assetEditors.detailsCategories.empty() || document.contains("assetEditors"))
    {
        nlohmann::json openTabs = nlohmann::json::object();

        for(const auto& [project, tabs] : m_assetEditors.openTabs)
        {
            nlohmann::json entries = nlohmann::json::array();

            for(const auto& tab : tabs)
            {
                entries.push_back({{"type", tab.type}, {"asset", tab.asset}});
            }

            openTabs[project] = std::move(entries);
        }

        nlohmann::json activeTab = nlohmann::json::object();

        for(const auto& [project, index] : m_assetEditors.activeTab)
        {
            activeTab[project] = index;
        }

        nlohmann::json categories = nlohmann::json::object();

        for(const auto& [name, open] : m_assetEditors.detailsCategories)
        {
            categories[name] = open;
        }

        document["assetEditors"] = {{"openTabs", std::move(openTabs)}, {"activeTab", std::move(activeTab)},
            {"detailsCategories", std::move(categories)}};
    }

    nlohmann::json recent = nlohmann::json::array();

    for(const auto& project : m_recentProjects)
    {
        recent.push_back({
            {"manifest", PathToUTF8(project.manifestPath)},
            {"projectId", project.projectID},
            {"name", project.displayName},
            {"lastOpenedUtc", project.lastOpenedUtc}
        });
    }

    document["recentProjects"] = std::move(recent);
    return document.dump(4) + "\n";
}

const ViewportPreferences& EditorPreferences::GetViewport() const noexcept
{
    return m_viewport;
}

void EditorPreferences::SetViewport(const ViewportPreferences& viewport)
{
    m_viewport = viewport;
}

const EditorWindowPreferences& EditorPreferences::GetWindows() const noexcept
{
    return m_windows;
}

void EditorPreferences::SetWindows(const EditorWindowPreferences& windows)
{
    m_windows = windows;
}

const char* ScriptChangesWhilePlayingName(ScriptChangesWhilePlaying mode)
{
    switch(mode)
    {
    case ScriptChangesWhilePlaying::ApplyAfterStop:
        return "Apply after Stop";
    case ScriptChangesWhilePlaying::StopPlaying:
        return "Stop Game Play";
    default:
        return "Reload and continue";
    }
}

const ScriptPreferences& EditorPreferences::GetScripts() const noexcept
{
    return m_scripts;
}

void EditorPreferences::SetScripts(const ScriptPreferences& scripts)
{
    m_scripts = scripts;
}

const AssetEditorPreferences& EditorPreferences::GetAssetEditors() const noexcept
{
    return m_assetEditors;
}

void EditorPreferences::SetAssetEditors(const AssetEditorPreferences& assetEditors)
{
    m_assetEditors = assetEditors;
}

const std::vector<RecentProject>& EditorPreferences::GetRecentProjects() const noexcept
{
    return m_recentProjects;
}

void EditorPreferences::RemoveRecentProject(const std::filesystem::path& manifest)
{
    std::erase_if(m_recentProjects, [&](const RecentProject& recent)
    {
        return SameManifest(recent.manifestPath, manifest);
    });
}

void EditorPreferences::RecordRecentProject(RecentProject project)
{
    std::erase_if(m_recentProjects, [&](const RecentProject& existing)
    {
        return SameManifest(existing.manifestPath, project.manifestPath);
    });

    m_recentProjects.insert(m_recentProjects.begin(), std::move(project));

    if(m_recentProjects.size() > kMaximumRecentProjects)
    {
        m_recentProjects.resize(kMaximumRecentProjects);
    }
}

bool EditorPreferences::SameManifest(const std::filesystem::path& left, const std::filesystem::path& right)
{
    const auto identity = [](const std::filesystem::path& path)
    {
        std::error_code error;
        auto resolved = std::filesystem::canonical(path, error);

        if(error)
        {
            resolved = std::filesystem::absolute(path, error).lexically_normal();
        }

        return resolved;
    };

    return ProjectAssetRegistry::PathsEqual(identity(left), identity(right));
}
