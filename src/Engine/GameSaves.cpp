#include "Engine/GameSaves.h"

#include "Core/Log.h"
#include "DemoContent/FileBackedDemoScene.h"
#include "Engine/Engine.h"
#include "Platform/Windows/WindowsWindow.h"

#include <Windows.h>
#include <ShlObj.h>

#include <chrono>
#include <set>

namespace
{
constexpr std::uint64_t JobBytes = 64ull * 1024ull * 1024ull;

double MillisecondsSince(std::chrono::steady_clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

// Where a built game keeps its slots: Local AppData/<the game's file name>/Saves.
std::filesystem::path PackagedSaveDirectory()
{
    wchar_t module[32768];
    const DWORD length = GetModuleFileNameW(nullptr, module, static_cast<DWORD>(std::size(module)));
    PWSTR local = nullptr;
    const bool found = SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &local));
    const std::filesystem::path directory = found && length != 0 ?
        std::filesystem::path(local) / std::filesystem::path(std::wstring_view(module, length)).stem() / "Saves" : std::filesystem::path();
    CoTaskMemFree(local);
    return directory;
}
}

std::uint32_t GameSaveService::Place(Kind kind, std::string name)
{
    const auto [found, added] = m_placeIndex.try_emplace({kind, name}, static_cast<std::uint32_t>(m_places.size() + 1));

    if(added)
    {
        m_places.emplace_back(kind, std::move(name));
    }

    return found->second;
}

std::uint32_t GameSaveService::GamePlace()
{
    return Place(Kind::Game, {});
}

std::uint32_t GameSaveService::LevelPlace(std::string_view level)
{
    std::string id = level.empty() ? std::string() : m_levels(level);
    return level.empty() || !id.empty() ? Place(Kind::Level, std::move(id)) : 0;
}

std::uint32_t GameSaveService::ObjectPlace(const std::string& reference)
{
    return reference.empty() ? 0 : Place(Kind::Object, reference);
}

SaveGames::Variables* GameSaveService::Find(std::uint32_t place, bool create)
{
    FileSceneRuntime* runtime = m_runtime();

    if(place == 0 || place > m_places.size() || !runtime)
    {
        return nullptr;
    }

    const auto& [kind, name] = m_places[place - 1];

    switch(kind)
    {
    case Kind::Game:
        return &m_game.GameVariables();
    case Kind::Level:
        return m_game.LevelVariables(*runtime, name, create);
    default:
        return m_game.ObjectVariables(*runtime, name, create);
    }
}

bool GameSaveService::Set(std::uint32_t place, std::string_view name, Scripting::SaveValue value)
{
    SaveGames::Variables* variables = Find(place, true);
    std::string error = "there is nothing to keep it with";
    SaveGames::Value kept;

    if(const auto* vector = std::get_if<std::array<float, 3>>(&value))
    {
        kept = Vector3{(*vector)[0], (*vector)[1], (*vector)[2]};
    }
    else if(const auto* flag = std::get_if<bool>(&value))
    {
        kept = *flag;
    }
    else if(const auto* integer = std::get_if<std::int64_t>(&value))
    {
        kept = *integer;
    }
    else if(const auto* number = std::get_if<float>(&value))
    {
        kept = *number;
    }
    else
    {
        kept = std::move(std::get<std::string>(value));
    }

    if(variables && SaveGames::SetVariable(*variables, name, std::move(kept), error))
    {
        return true;
    }

    Log::Warning("Script: the saved variable '" + std::string(name.substr(0, 64)) + "' was not set: " + error + ".");
    return false;
}

std::optional<Scripting::SaveValue> GameSaveService::Get(std::uint32_t place, std::string_view name)
{
    const SaveGames::Variables* variables = Find(place, false);
    const auto found = variables ? variables->find(name) : SaveGames::Variables::const_iterator{};

    if(!variables || found == variables->end())
    {
        return std::nullopt;
    }

    return std::visit([](const auto& value) -> Scripting::SaveValue
    {
        if constexpr(std::is_same_v<std::decay_t<decltype(value)>, Vector3>)
        {
            return std::array<float, 3>{value.x, value.y, value.z};
        }
        else
        {
            return value;
        }
    }, found->second);
}

bool GameSaveService::Remove(std::uint32_t place, std::string_view name)
{
    SaveGames::Variables* variables = Find(place, false);
    const auto found = variables ? variables->find(name) : SaveGames::Variables::iterator{};

    if(!variables || found == variables->end())
    {
        return false;
    }

    variables->erase(found);
    return true;
}

bool GameSaveService::Begin(std::string_view slot, Stage stage)
{
    if(!SaveGames::IsSlotName(slot))
    {
        Log::Warning("Script: '" + std::string(slot.substr(0, 64)) + "' cannot name a saved game: use letters, digits, '-', '_' and spaces inside it.");
        return false;
    }

    if(IsBusy() || m_directory.empty())
    {
        Log::Warning(m_directory.empty() ? "Script: there is no folder for saved games." : "Script: a game is being saved or loaded already.");
        return false;
    }

    m_slot = slot;
    m_stage = stage;
    return true;
}

bool GameSaveService::Write(std::string_view slot)
{
    return Begin(slot, Stage::Capturing);
}

bool GameSaveService::Load(std::string_view slot)
{
    if(!Begin(slot, Stage::Reading))
    {
        return false;
    }

    m_outcome = std::make_shared<Outcome>();
    m_job = JobPool::Pool::Shared().Submit(JobPool::Priority::Load, JobBytes,
        [outcome = m_outcome, directory = m_directory, slot = m_slot](const JobPool::Context&)
    {
        std::vector<std::byte> bytes;

        if(SaveGames::ReadSlot(directory, slot, bytes, outcome->error))
        {
            outcome->bytes = bytes.size();
            SaveGames::Decode(bytes, outcome->data, outcome->error, &outcome->notes);
        }
    });
    return true;
}

bool GameSaveService::Exists(std::string_view slot) const
{
    std::error_code error;
    return SaveGames::IsSlotName(slot) && !m_directory.empty() && std::filesystem::is_regular_file(SaveGames::SlotPath(m_directory, slot), error);
}

bool GameSaveService::Delete(std::string_view slot)
{
    std::error_code error;
    return !IsBusy() && Exists(slot) && std::filesystem::remove(SaveGames::SlotPath(m_directory, slot), error);
}

void GameSaveService::BeginSession()
{
    m_places.clear();
    m_placeIndex.clear();
}

void GameSaveService::Finish(bool succeeded, const std::string& message)
{
    if(succeeded)
    {
        Log::Info(message);
    }
    else
    {
        Log::Warning(message);
    }

    m_stage = Stage::Idle;
    m_succeeded = succeeded;
    m_data = {};
    m_weatherSave.reset();
    m_matterSave = false;
    m_outcome.reset();
    m_job = {};
}

void GameSaveService::SubmitWrite()
{
    m_stage = Stage::Writing;
    m_outcome = std::make_shared<Outcome>();
    m_outcome->data = std::move(m_data);
    m_job = JobPool::Pool::Shared().Submit(JobPool::Priority::Background, JobBytes,
        [outcome = m_outcome, directory = m_directory, slot = m_slot](const JobPool::Context&)
    {
        const std::vector<std::byte> bytes = SaveGames::Encode(outcome->data);
        outcome->bytes = bytes.size();
        SaveGames::WriteSlot(directory, slot, bytes, outcome->error);
    });
}

void Engine::BeginGameSession(FileSceneRuntime& runtime)
{
    m_gameSaves.BeginSession();
#if defined(ENGINE_HAS_VERIFICATION)

    if(const char* directory = std::getenv("ENGINE_SAVE_DIRECTORY"))
    {
        m_gameSaves.m_directory = directory;
        return;
    }

#endif
    // Neither an archive nor an open project: there is no folder, and saving reports that.
    m_gameSaves.m_directory = runtime.IsArchiveActivation() ? PackagedSaveDirectory() :
        HasActiveProject() ? GetActiveProject().GetRoot() / ".engine" / "Saves" : std::filesystem::path{};
}

bool Engine::AdvanceGameSaves(FileSceneRuntime& runtime, const std::function<bool(std::string&)>& start, std::string& error)
{
    using Stage = GameSaveService::Stage;
    GameSaveService& saves = m_gameSaves;

    // The game ended before its request was served. What was captured is still written.
    if(!m_gameRuntime.IsActive() && (saves.m_stage == Stage::Capturing || saves.m_stage == Stage::Reading || saves.m_stage == Stage::Waiting))
    {
        saves.m_job.Cancel();
        saves.Finish(false, "The game ended before '" + saves.m_slot + "' was " + (saves.m_stage == Stage::Capturing ? "saved." : "loaded."));
    }

    switch(saves.m_stage)
    {
    case Stage::Capturing:
    {
        // Everything is of this one moment between two frames.
        if(m_weather.IsRunning() && !m_weather.CanSaveState())
        {
            break;
        }

        const auto begin = std::chrono::steady_clock::now();
        saves.m_data = m_gameRuntime.CaptureSave(runtime);
        saves.m_data.heldLevels = HeldLevels();
        saves.m_weatherSave = m_weather.BeginSaveState();
        // Matter MP6: the Save volumes' particles, read back over the next frames.
        saves.m_matterSave = BeginMatterSave();
        saves.m_matterSaveFrames = 0;
        saves.m_captureMilliseconds = MillisecondsSince(begin);
        saves.m_stage = Stage::SavingWeather;
        [[fallthrough]];
    }
    case Stage::SavingWeather:
        // Matter MP6: the particles' readback comes a few frames after the capture (the game goes on meanwhile: they are of a
        // frame or two later than the rest). Past MatterSaveWaitFrames the game is saved without them.
        if(saves.m_matterSave)
        {
            constexpr std::uint32_t MatterSaveWaitFrames = 30;

            if(!TakeMatterSave(runtime, saves.m_data.matter))
            {
                if(++saves.m_matterSaveFrames < MatterSaveWaitFrames)
                {
                    break;
                }

                Log::Warning("The game '" + saves.m_slot + "' is saved without its Matter particles (they were not read back in time).");
            }

            saves.m_matterSave = false;
        }

        if(saves.m_weatherSave && !Weather::WeatherSystem::IsSaveFinished(*saves.m_weatherSave))
        {
            break;
        }

        if(std::string problem; saves.m_weatherSave && !Weather::WeatherSystem::TakeSave(*saves.m_weatherSave, saves.m_data.weather, problem))
        {
            Log::Warning("The game '" + saves.m_slot + "' is saved without its weather: " + problem);
        }

        saves.SubmitWrite();
        break;
    case Stage::Writing:
        if(saves.m_job.Finished())
        {
            const std::string problem = saves.m_job.GetState() == JobPool::State::Succeeded ? saves.m_outcome->error : saves.m_job.Error();
            saves.Finish(problem.empty(), problem.empty() ? "Game saved as '" + saves.m_slot + "': " + std::to_string(saves.m_outcome->bytes / 1024) +
                " KiB; " + std::to_string(saves.m_captureMilliseconds) + " ms on the main thread." :
                "The game was not saved as '" + saves.m_slot + "': " + problem);
        }

        break;
    case Stage::Reading:
        if(saves.m_job.Finished())
        {
            const bool read = saves.m_job.GetState() == JobPool::State::Succeeded;
            std::string problem = read ? saves.m_outcome->error : saves.m_job.Error();

            if(problem.empty() && saves.m_outcome->data.scene != m_gameRuntime.GetSaveScene(runtime))
            {
                problem = "it was saved in another scene";
            }

            if(!problem.empty())
            {
                saves.Finish(false, "The game '" + saves.m_slot + "' was not loaded: " + problem);
                break;
            }

            for(const std::string& note : saves.m_outcome->notes)
            {
                Log::Warning("The saved game '" + saves.m_slot + "': " + note);
            }

            saves.m_stage = Stage::Waiting;
        }

        break;
    case Stage::Waiting:
        if(runtime.IsLevelStreaming())
        {
            break;
        }

        saves.m_stage = Stage::Restarting;
        m_gameRuntime.Stop(runtime, m_renderer);
        [[fallthrough]];
    case Stage::Restarting:
    {
        // The last frames may still use what the simulation presented.
        if(m_physicsSimulation.GetState() != PhysicsSimulationController::State::Inactive)
        {
            m_physicsSimulation.Stop(runtime, m_renderer);

            if(m_physicsSimulation.GetState() != PhysicsSimulationController::State::Inactive)
            {
                break;
            }
        }

        const std::vector<std::byte> weather = std::move(saves.m_outcome->data.weather);
        const std::vector<std::byte> matter = std::move(saves.m_outcome->data.matter);
        m_savedHeldLevels = std::move(saves.m_outcome->data.heldLevels);
        m_gameRuntime.SetNextSave(std::move(saves.m_outcome->data));
        const bool started = start(error);
        m_savedHeldLevels.reset();

        if(!started)
        {
            saves.Finish(false, "The game '" + saves.m_slot + "' was not loaded: " + error);
            return false;
        }

        if(std::string problem; !weather.empty() && m_weather.IsRunning())
        {
            m_weatherLoaded = m_weather.LoadState(weather, &problem);

            if(!m_weatherLoaded)
            {
                Log::Warning("The game '" + saves.m_slot + "' was loaded without its weather: " + problem);
            }
        }

        // Matter MP6: the Save volumes' particles go back once their substances are loaded and their volumes run.
        LoadMatterSave(matter);
        saves.Finish(true, "Game '" + saves.m_slot + "' loaded.");
        break;
    }
    default:
        break;
    }

    return true;
}

void Engine::CancelGameRestart()
{
    if(m_gameSaves.IsRestarting())
    {
        m_gameSaves.Finish(false, "The game ended before '" + m_gameSaves.m_slot + "' was loaded.");
    }
}

void Engine::FinishGameSaves()
{
    using Stage = GameSaveService::Stage;

    if(m_gameSaves.m_stage == Stage::Reading || m_gameSaves.m_stage == Stage::Waiting || m_gameSaves.m_stage == Stage::Restarting)
    {
        m_gameSaves.m_job.Cancel();
        return;
    }

    // A game may save and quit in one go.
    auto* owner = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if(m_gameSaves.m_stage == Stage::Capturing && owner && m_gameRuntime.IsActive())
    {
        m_gameSaves.m_data = m_gameRuntime.CaptureSave(*owner->m_runtime);
        m_gameSaves.m_data.heldLevels = HeldLevels();

        if(std::string problem; m_weather.IsRunning() && !m_weather.SaveState(m_gameSaves.m_data.weather, &problem))
        {
            Log::Warning("The game '" + m_gameSaves.m_slot + "' is saved without its weather: " + problem);
        }

        m_gameSaves.SubmitWrite();
    }
    else if(m_gameSaves.m_stage == Stage::SavingWeather)
    {
        std::string problem;

        if(m_gameSaves.m_weatherSave)
        {
            Weather::WeatherSystem::WaitForSave(*m_gameSaves.m_weatherSave);
            Weather::WeatherSystem::TakeSave(*m_gameSaves.m_weatherSave, m_gameSaves.m_data.weather, problem);
        }

        m_gameSaves.SubmitWrite();
    }

    if(m_gameSaves.m_stage == Stage::Writing)
    {
        m_gameSaves.m_job.Wait();
        const std::string& problem = m_gameSaves.m_outcome->error;
        m_gameSaves.Finish(problem.empty(), problem.empty() ? "Game saved as '" + m_gameSaves.m_slot + "' on the way out." :
            "The game was not saved as '" + m_gameSaves.m_slot + "': " + problem);
    }
}

FileSceneRuntime* Engine::PlayedScene()
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
    return owner && m_gameRuntime.IsRunning() ? owner->m_runtime.get() : nullptr;
}
