#include "Engine/WorldBakes.h"

#include "assets/LevelProxyBuilder.h"

#include <algorithm>
#include <format>
#include <iterator>
#include <utility>

namespace WorldBakes
{
namespace
{
    std::string Describe(const LevelProxyBake::Files& files)
    {
        std::string text = files.empty ? std::string("Nothing to show from far away.") :
            std::format("{} objects, {} triangles as {}, textures {} x {}.", files.objects, files.sourceTriangles, files.triangles,
                files.textureSize, files.textureSize);

        for(const std::string& note : files.notes)
        {
            text += "\n" + note;
        }

        return text;
    }
}

const char* StateName(State state) noexcept
{
    switch(state)
    {
    case State::Unknown: return "Not checked";
    case State::Outdated: return "Needs a bake";
    case State::Baking: return "Baking";
    case State::UpToDate: return "Up to date";
    case State::Failed: return "Failed";
    }

    return "?";
}

Job::Job(LevelProxyBake::Project project, std::vector<LevelProxyBake::Level> levels, Mode mode, unsigned threads, BackgroundTaskManager* tasks) :
    m_project(std::move(project)), m_levels(std::move(levels)), m_mode(mode), m_threads((std::max)(threads, 1u))
{
    if(tasks && mode != Mode::Check)
    {
        m_task = tasks->Begin({.name = "World bake", .cancellable = true});
        m_task.Start();
    }

    m_thread = std::thread([this] { Run(); });
}

Job::~Job()
{
    Cancel();
    m_thread.join();
}

void Job::Cancel() noexcept
{
    m_cancel = true;
    m_taken.notify_all();
}

std::vector<Job::Result> Job::Take()
{
    if(m_task.IsCancelRequested())
    {
        Cancel();
    }

    std::vector<Result> results;
    {
        const std::lock_guard lock(m_mutex);
        std::ranges::move(m_results, std::back_inserter(results));
        m_results.clear();
    }
    m_taken.notify_all();
    return results;
}

bool Job::IsFinished() const
{
    const std::lock_guard lock(m_mutex);
    return m_done && m_results.empty();
}

void Job::Add(Result result)
{
    std::unique_lock lock(m_mutex);
    m_taken.wait(lock, [this] { return m_results.size() < MostWaiting || m_cancel; });
    m_results.push_back(std::move(result));
}

void Job::Run()
{
    std::size_t failed = 0;
    std::size_t baked = 0;

    for(std::size_t index = 0; index < m_levels.size() && !m_cancel; ++index)
    {
        const LevelProxyBake::Level& level = m_levels[index];
        m_task.SetStatus(level.name);
        m_task.SetProgress(index, m_levels.size());
        LevelStatus status{level.id, State::UpToDate, {}};
        const auto input = LevelProxyBake::InputHash(m_project, level);

        if(!input)
        {
            ++failed;
            status.state = State::Failed;
            status.detail = input.error();
            Add({std::move(status), std::nullopt});
            continue;
        }

        const bool outdated = *input != level.streaming.proxy.inputHash;

        if(m_mode == Mode::Check || (m_mode == Mode::BakeOutdated && !outdated))
        {
            status.state = outdated ? State::Outdated : State::UpToDate;
            Add({std::move(status), std::nullopt});
            continue;
        }

        Add({{level.id, State::Baking, {}}, std::nullopt});
        auto files = LevelProxyBake::Bake(m_project, level, m_threads, m_cancel);

        if(m_cancel)
        {
            Add({{level.id, outdated ? State::Outdated : State::UpToDate, {}}, std::nullopt});
            break;
        }

        if(!files)
        {
            ++failed;
            status.state = State::Failed;
            status.detail = files.error();
            Add({std::move(status), std::nullopt});
            continue;
        }

        ++baked;
        status.detail = Describe(*files);
        Add({std::move(status), std::move(*files)});
    }

    if(m_cancel)
    {
        m_task.MarkCancelled();
    }
    else if(failed != 0)
    {
        m_task.Fail(std::format("{} baked, {} failed.", baked, failed));
    }
    else
    {
        m_task.Complete(std::format("{} baked, {} already up to date.", baked, m_levels.size() - baked));
    }

    const std::lock_guard lock(m_mutex);
    m_done = true;
}
}
