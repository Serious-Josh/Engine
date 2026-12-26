#pragma once

#include "Core/JobPool.h"
#include "Scene/SaveGame.h"
#include "Scripting/ScriptHost.h"
#include "Weather/WeatherSystem.h"

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

class FileSceneRuntime;
class GameRuntime;

// Saved games (namespace Save in scripts): the variables scripts keep, and the slots. Engine::AdvanceGameSaves does what was asked for
// between frames; files are read and written on a worker.
class GameSaveService final : public Scripting::SaveService
{
public:
    // `runtime`: the scene played now (null: none). `levels`: finds a level's id from its id or name (empty: none).
    GameSaveService(GameRuntime& game, std::function<FileSceneRuntime*()> runtime, std::function<std::string(std::string_view)> levels) :
        m_game(game), m_runtime(std::move(runtime)), m_levels(std::move(levels))
    {
    }

    std::uint32_t GamePlace() override;
    std::uint32_t LevelPlace(std::string_view level) override;
    std::uint32_t ObjectPlace(const std::string& reference) override;
    bool Set(std::uint32_t place, std::string_view name, Scripting::SaveValue value) override;
    std::optional<Scripting::SaveValue> Get(std::uint32_t place, std::string_view name) override;
    bool Remove(std::uint32_t place, std::string_view name) override;
    bool Write(std::string_view slot) override;
    bool Load(std::string_view slot) override;
    bool Exists(std::string_view slot) const override;
    bool Delete(std::string_view slot) override;

    bool IsBusy() const override
    {
        return m_stage != Stage::Idle;
    }

    bool Succeeded() const override
    {
        return m_succeeded;
    }

    // The game stopped to start again from a save: nothing may treat it as over.
    bool IsRestarting() const noexcept
    {
        return m_stage == Stage::Restarting;
    }

private:
    friend class Engine;

    enum class Stage
    {
        Idle,
        // A save was asked for; the weather's worker may still be busy.
        Capturing,
        SavingWeather,
        Writing,
        Reading,
        // Read; a level is joining or leaving the scene.
        Waiting,
        Restarting
    };

    enum class Kind
    {
        Game,
        Level,
        Object
    };

    // What a worker job gives back.
    struct Outcome
    {
        SaveGames::Data data;
        std::vector<std::string> notes;
        std::string error;
        std::size_t bytes = 0;
    };

    std::uint32_t Place(Kind kind, std::string name);
    SaveGames::Variables* Find(std::uint32_t place, bool create);
    // A game starts: the places of the last one mean nothing any more.
    void BeginSession();
    bool Begin(std::string_view slot, Stage stage);
    void Finish(bool succeeded, const std::string& message);
    void SubmitWrite();

    GameRuntime& m_game;
    std::function<FileSceneRuntime*()> m_runtime;
    std::function<std::string(std::string_view)> m_levels;
    std::filesystem::path m_directory;
    std::vector<std::pair<Kind, std::string>> m_places;
    std::map<std::pair<Kind, std::string>, std::uint32_t> m_placeIndex;
    Stage m_stage = Stage::Idle;
    std::string m_slot;
    bool m_succeeded = false;
    SaveGames::Data m_data;
    std::shared_ptr<const Weather::WeatherSystem::Save> m_weatherSave;
    // Matter MP6 (design 12.2): the saved volumes' particles are being read back (and for how many frames so far).
    bool m_matterSave = false;
    std::uint32_t m_matterSaveFrames = 0;
    JobPool::Handle m_job;
    std::shared_ptr<Outcome> m_outcome;
    double m_captureMilliseconds = 0.0;
};
