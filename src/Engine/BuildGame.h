#pragma once
#include "Scene/SceneDocument.h"
#include "assets/ProjectAssetRegistry.h"
#include "Project/ProjectSettings.h"
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>
#include <thread>
namespace BuildGame
{
struct Settings { std::string title="MyGame"; std::filesystem::path output; bool advanced=false; };
// projectSettings: the last successfully saved Project Settings (PackagedRenderingSettings::SelectBuildSource).
// ECS phase 9 (9g-4): a Local Level of a World build, from its saved file.
struct LevelSource
{
    AssetID id;
    SceneDocument document;
    std::filesystem::path relativePath;
};
// document: the startup scene (a World or a standalone Local Level). locals and composite: a World build only, one source per
// member in the World's members order, and the composed document of every level (CompositeWorld), which the dependency passes
// and the Main Camera check read.
struct Request
{
    Settings settings;
    SceneDocument document;
    ProjectAssetRegistry registry;
    std::filesystem::path project, shaderRoot, runtimeDirectory;
    ProjectSettings projectSettings;
    std::vector<LevelSource> locals;
    std::optional<SceneDocument> composite;

    // What the game contains: the composite for a World build, else the startup scene.
    const SceneDocument& Content() const noexcept { return composite ? *composite : document; }
};
struct Status { bool busy=false, success=false; float progress=0; std::string message="Ready."; };
bool ValidateTitle(std::string_view title, std::string& error);
AssetID SceneIdentity(std::string_view persistentID);
class Service
{
public:
    Service(); ~Service();
    bool Start(Request request,std::string& error);
    void Cancel();
    Status Poll() const;
private:
    struct State;
    std::shared_ptr<State> m_state;
    std::jthread m_worker;
};
}
