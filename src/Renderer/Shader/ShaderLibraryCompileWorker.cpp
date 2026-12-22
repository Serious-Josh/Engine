#include "ShaderLibraryCompileWorker.h"
#include "Debug/TransitionTiming.h"

#include "Core/Log.h"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <system_error>

namespace
{
    // A compilation that failed before DXC read its source records nothing. Recording the source as it is
    // now lets IsCurrent tell a later fix (the file appears or changes) from an unchanged failure.
    void RecordUnreadSource(ShaderLibraryCompileOutcome& outcome, const std::filesystem::path& sourcePath)
    {
        if(!outcome.library.dependencies.empty())
        {
            return;
        }

        ShaderSourceDependency dependency{};
        dependency.path = sourcePath;
        std::ifstream file(sourcePath, std::ios::binary);
        dependency.exists = file.is_open();

        if(dependency.exists)
        {
            dependency.contents.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        }

        outcome.library.dependencies.push_back(std::move(dependency));
    }
}

ShaderLibraryCompileWorker::~ShaderLibraryCompileWorker()
{
    Shutdown();
}

bool ShaderLibraryCompileWorker::Start(unsigned int threadCount)
{
    std::lock_guard lock(m_mutex);

    if(!m_threads.empty())
    {
        return false;
    }

    m_running = true;
    m_stopRequested = false;

    for(unsigned int index = 0; index < (std::max)(threadCount, 1u); ++index)
    {
        try
        {
            m_threads.emplace_back([this]
            {
                Run();
            });
        }
        catch(const std::system_error&)
        {
            break;
        }
    }

    m_running = !m_threads.empty();
    return m_running;
}

void ShaderLibraryCompileWorker::Shutdown()
{
    bool compilationInFlight = false;

    {
        std::lock_guard lock(m_mutex);

        if(m_threads.empty())
        {
            return;
        }

        m_stopRequested = true;
        m_running = false;

        // Queued jobs never start; only the compilation in flight is waited for.
        for(const std::filesystem::path& queuedLibrary : m_queue)
        {
            m_jobs.erase(queuedLibrary);
        }

        m_activity.dropped += m_queue.size();
        m_activity.queued = 0;
        m_queue.clear();

        for(const auto& [libraryPath, job] : m_jobs)
        {
            if(job.state == ShaderLibraryCompileState::Compiling)
            {
                compilationInFlight = true;
            }
        }
    }

    m_wake.notify_all();

    if(compilationInFlight)
    {
        Log::Info("Waiting for an in-flight DXR shader library compilation to finish before shutdown.");
    }

    // Never detached: the workers use dxcompiler.dll and this object, so they must end before either goes.
    for(std::thread& thread : m_threads)
    {
        thread.join();
    }

    m_threads.clear();

    std::lock_guard lock(m_mutex);
    // Only completed jobs remain after the joins: queued ones were erased above and those in flight have finished.
    m_activity.discarded += m_jobs.size();
    m_activity.untaken = 0;
    m_jobs.clear();
    m_stopRequested = false;
}

bool ShaderLibraryCompileWorker::Submit(const ShaderLibraryCompileRequest& request)
{
    {
        std::lock_guard lock(m_mutex);

        if(!m_running || m_jobs.contains(request.libraryPath))
        {
            return false;
        }

        Job job{};
        job.request = request;
        job.outcome.libraryPath = request.libraryPath;
        m_jobs.emplace(request.libraryPath, std::move(job));
        m_queue.push_back(request.libraryPath);
        ++m_activity.submitted;
        ++m_activity.queued;
    }

    m_wake.notify_one();
    return true;
}

ShaderLibraryCompileState ShaderLibraryCompileWorker::GetState(const std::filesystem::path& libraryPath) const
{
    std::lock_guard lock(m_mutex);
    const auto found = m_jobs.find(libraryPath);

    if(found == m_jobs.end())
    {
        return ShaderLibraryCompileState::None;
    }

    return found->second.state;
}

std::optional<ShaderLibraryCompileOutcome> ShaderLibraryCompileWorker::TakeCompleted(
    const std::filesystem::path& libraryPath)
{
    std::lock_guard lock(m_mutex);
    const auto found = m_jobs.find(libraryPath);

    if(found == m_jobs.end() || found->second.state != ShaderLibraryCompileState::Completed)
    {
        return std::nullopt;
    }

    ShaderLibraryCompileOutcome outcome = std::move(found->second.outcome);
    m_jobs.erase(found);
    ++m_activity.taken;
    --m_activity.untaken;
    return outcome;
}

void ShaderLibraryCompileWorker::GetActivity(AsyncWorkerActivity& activity) const
{
    std::lock_guard lock(m_mutex);
    activity = m_activity;
}

std::uint64_t ShaderLibraryCompileWorker::GetTakenCount() const
{
    std::lock_guard lock(m_mutex);
    return m_activity.taken;
}

bool ShaderLibraryCompileWorker::IsCurrent(const ShaderLibraryCompileOutcome& outcome)
{
    return outcome.library.profile == ShaderCompiler::GetLibraryProfile(outcome.libraryPath) &&
        outcome.library.workingColorSpace == ShaderCompiler::CompileWorkingColorSpace() &&
        ShaderCompiler::DependenciesUnchanged(outcome.library.dependencies);
}

void ShaderLibraryCompileWorker::Run()
{
    // Startup work (4.8): below normal priority, so a cold batch on several threads never takes CPU from the render thread.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    // Created, used and released on this thread only; the owner's compilers are never shared with it.
    ShaderCompiler compiler;
    std::string compilerDiagnostics;
    const bool compilerAvailable = compiler.Initialize(compilerDiagnostics);

    std::unique_lock lock(m_mutex);

    while(true)
    {
        m_wake.wait(lock, [this]
        {
            return m_stopRequested || !m_queue.empty();
        });

        if(m_stopRequested)
        {
            break;
        }

        const std::filesystem::path libraryPath = m_queue.front();
        m_queue.pop_front();
        Job& job = m_jobs.at(libraryPath);
        job.state = ShaderLibraryCompileState::Compiling;
        --m_activity.queued;
        ++m_activity.activeCount;
        m_activity.active = true;
        m_activity.activeJob = libraryPath.generic_string();
        const std::wstring sourcePath = job.request.sourcePath.wstring();
        const std::wstring includeDirectory = job.request.includeDirectory.wstring();

        // Compile without the lock so the owner can poll; only this thread touches a compiling job's outcome.
        lock.unlock();

        ShaderLibraryCompileOutcome outcome{};
        outcome.libraryPath = libraryPath;

        if(compilerAvailable)
        {
            ShaderLibraryCompileDescription description{};
            description.path = sourcePath.c_str();
            description.profile = ShaderCompiler::GetLibraryProfile(libraryPath);
            description.includeDirectory = includeDirectory.empty() ? nullptr : includeDirectory.c_str();
            description.usePersistentCache = true;
            TransitionTiming::Scope er1Scope("Worker CompileLibrary", 0.1, TransitionTiming::TransitionsAndStartup);
            outcome.succeeded = compiler.CompileLibrary(description, outcome.library, outcome.diagnostics);
        }
        else
        {
            outcome.diagnostics = "The worker's DXC compiler could not be created. " + compilerDiagnostics;
        }

        if(!outcome.succeeded)
        {
            RecordUnreadSource(outcome, sourcePath);
        }

        lock.lock();
        // Shutdown never erases a compiling job, so the reference is still valid.
        job.outcome = std::move(outcome);
        job.state = ShaderLibraryCompileState::Completed;
        --m_activity.activeCount;
        m_activity.active = m_activity.activeCount > 0;

        if(!m_activity.active)
        {
            m_activity.activeJob.clear();
        }
        else if(m_activity.activeJob == libraryPath.generic_string())
        {
            // Name another job still compiling.
            for(const auto& [otherPath, other] : m_jobs)
            {
                if(other.state == ShaderLibraryCompileState::Compiling)
                {
                    m_activity.activeJob = otherPath.generic_string();
                    break;
                }
            }
        }
        ++m_activity.finished;
        ++m_activity.untaken;
    }

    lock.unlock();
    compiler.Shutdown();
}
