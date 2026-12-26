#pragma once

#include "Math/Vector3.h"
#include "Ecs/ComponentDescriptor.h"
#include "Scene/SceneDocument.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

// What a running game keeps of its levels and what a saved game holds (world streaming, save state).
//
// Three tiers: the game's own variables, the World, and one record per Local Level by its asset id. A level's record is made when the
// level leaves the simulation and when the game is saved, and applied when the level arrives, before it is active. An object is named
// by its id in its level, so a record never depends on what else is loaded.
//
// The values of an object are components with descriptors (StateDescriptors). Every one is stored with its descriptor version and its
// fields by name: a save written before a field existed reads with that field's default. So add fields and raise the version; never
// rename, remove or change the meaning of one.
namespace SaveGames
{
    using Value = std::variant<bool, std::int64_t, float, std::string, Vector3>;
    using Variables = std::map<std::string, Value, std::less<>>;

    inline constexpr std::size_t MaximumVariableName = 128;
    inline constexpr std::size_t MaximumVariableText = 64 * 1024;
    inline constexpr std::size_t MaximumVariables = 4096;
    // False with a reason: an empty or too long name, too many variables, a text that is too long, a number that is not finite.
    bool SetVariable(Variables& variables, std::string_view name, Value value, std::string& error);

    // Where a Dynamic or Kinematic body is and how it moves.
    struct BodyState
    {
        Vector3 position;
        std::array<float, 3> orientation{};
        float orientationW = 1.0f;
        Vector3 linearVelocity;
        Vector3 angularVelocity;
        bool awake = true;
    };

    struct CharacterState
    {
        Vector3 position;
        float yaw = 0.0f;
        float verticalVelocity = 0.0f;
    };

    // Euler radians, as scripts set it.
    struct RotationState
    {
        Vector3 rotation;
    };

    struct AudioSourceState
    {
        bool enabled = true;
    };

    // What a spawned object was made of besides its components.
    struct SpawnState
    {
        std::string name;
        Vector3 position;
        Vector3 rotation;
        Vector3 scale{1.0f, 1.0f, 1.0f};
        std::string meshReference;
        std::string materialReference;
        std::map<std::string, std::string> materialSlotBindings;
    };

    struct ObjectRecord
    {
        bool destroyed = false;
        // Kept while the game runs; not written.
        bool sessionOnly = false;
        std::optional<BodyState> body;
        std::optional<CharacterState> character;
        std::optional<RotationState> rotation;
        std::optional<AudioSourceState> audio;
        Variables variables;

        bool HasState() const noexcept
        {
            return destroyed || body || character || rotation || audio;
        }
    };

    struct SpawnRecord
    {
        SpawnState spawn;
        std::optional<Physics::PhysicsComponent> physics;
        std::optional<Physics::TriggerColliderComponent> triggerCollider;
        std::optional<Physics::CharacterControllerComponent> characterController;
        std::optional<ScriptComponent> script;
        std::optional<LightComponent> light;
        ObjectRecord state;
    };

    // Decal phase P3: a runtime decal kept in saved games (its material's saveRuntimeDecals): the material reference, the decal's
    // box (row-major world matrix), its look, and what was left of its lifetime (0: none). Written from format version 3.
    struct DecalRecord
    {
        std::string material;
        std::array<float, 16> world = {};
        float opacity = 1.0f;
        std::int32_t priority = 0;
        std::uint8_t receiverMask = 0xFF;
        float lifetime = 0.0f;
        float fadeSeconds = 1.0f;

        bool operator==(const DecalRecord&) const = default;
    };

    struct LevelRecord
    {
        std::map<std::string, ObjectRecord, std::less<>> objects;
        // By the generated id the object had, which it keeps.
        std::map<std::string, SpawnRecord, std::less<>> spawned;
        Variables variables;
        // Decal phase P3: the level's saved runtime decals while it is away (restored, they live in the scene again).
        std::vector<DecalRecord> decals;

        bool Empty() const noexcept
        {
            return objects.empty() && spawned.empty() && variables.empty() && decals.empty();
        }
    };

    struct Data
    {
        // The World or scene the game was in.
        std::string scene;
        Variables game;
        // By level id; the World's own (and a plain scene's) under its scene id.
        std::map<std::string, LevelRecord, std::less<>> levels;
        // The levels that start levels and Streaming Crossings hold loaded, and whether each is active; none in a plain scene and in
        // a save from before version 2.
        std::optional<std::map<std::string, bool>> heldLevels;
        // WeatherSystem::SaveState; empty without weather.
        std::vector<std::byte> weather;
        // Matter MP6 (design 12.2): the live particles of the Matter Volumes whose Save option is on (Engine's encoding,
        // EngineMatterWeather.cpp); empty without them and in a save from before version 4.
        std::vector<std::byte> matter;
    };

    const Ecs::DescriptorRegistry& StateDescriptors();

    // Without the objects that are kept for the session only.
    std::vector<std::byte> Encode(const Data& data);
    // Refuses damaged data and data written by a newer version of the engine. `notes` receives one line per component type that no
    // longer exists and was left out.
    bool Decode(std::span<const std::byte> bytes, Data& data, std::string& error, std::vector<std::string>* notes = nullptr);

    // A slot is a file name the player never sees: letters, digits, '-', '_' and spaces inside it.
    bool IsSlotName(std::string_view slot);
    std::filesystem::path SlotPath(const std::filesystem::path& directory, std::string_view slot);
    // Written beside the old file, which it then replaces whole. Any thread.
    bool WriteSlot(const std::filesystem::path& directory, std::string_view slot, std::span<const std::byte> bytes, std::string& error);
    bool ReadSlot(const std::filesystem::path& directory, std::string_view slot, std::vector<std::byte>& bytes, std::string& error);
}
