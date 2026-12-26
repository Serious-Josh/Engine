#include "Engine/Engine.h"
#include "Engine/PackagedBootstrap.h"
#include "Core/Log.h"
#include "Platform/Windows/CommandLineArguments.h"
#include "Platform/Windows/WindowsText.h"
#include "Project/EditorCommandLine.h"
#include "Project/ProjectLoader.h"

#include <Windows.h>

#include <crtdbg.h>
#include <cstdlib>
#include <string_view>
#include <filesystem>
#include <exception>

// Verification diagnostics live in Git-ignored tests folders. CMake defines
// ENGINE_HAS_VERIFICATION only with explicit diagnostics opt-in; Debug builds alone still
// do not imply that the --verify-* entry points exist.
#if !defined(NDEBUG) && defined(ENGINE_HAS_VERIFICATION)
#define ENGINE_VERIFICATION_ENABLED 1
#else
#define ENGINE_VERIFICATION_ENABLED 0
#endif

#ifndef NDEBUG
int CookProjectMeshes(const std::filesystem::path& projectRoot);
#endif

#if ENGINE_VERIFICATION_ENABLED
int VerifySceneHierarchy();
int VerifyProjectIndependentStartup();
int VerifyEditorPreferences();
int VerifyProjectBrowser();
int VerifySceneLifecycle();
int VerifyAssetBrowserScenes();
int VerifyStartupScene(const std::filesystem::path& outputRoot);
int VerifySceneMembershipEditor(const std::filesystem::path& outputRoot);
int VerifyCompositeWorldEditor(const std::filesystem::path& outputRoot);
int VerifyDemoWorldEditor(const std::filesystem::path& outputRoot);
int VerifyEditorCpu(const std::filesystem::path& projectDirectory);
int VerifyEditorSpeed(const std::filesystem::path& projectDirectory);
int VerifyResidencyBoundary(const std::filesystem::path& outputRoot);
int VerifyCookedLevels(const std::filesystem::path& outputRoot);
int VerifyLevelEditModes(const std::filesystem::path& outputRoot);
int VerifySceneDocumentCache(const std::filesystem::path& outputRoot);
int VerifyRendering(const std::filesystem::path& project, const std::filesystem::path& out);
int VerifyGamePlayGPU(const std::filesystem::path& projectDirectory, const std::filesystem::path& scene);
int VerifyMemoryRegistry(const std::filesystem::path& projectDirectory, const std::filesystem::path& scene);
int VerifyMemorySoak(const std::filesystem::path& projectDirectory, const std::filesystem::path& scene, int cycles);
int VerifyPhysicsPerformance(const std::filesystem::path& projectDirectory, const std::filesystem::path& scene);
int VerifyScriptWorkflow(const std::filesystem::path& projectDirectory, const std::filesystem::path& scene,
    const std::vector<std::string>& objectNames);
int VerifyGameplayAudio(const std::filesystem::path& projectDirectory, const std::filesystem::path& scene,
    const std::filesystem::path& buildOutput);
int VerifySceneAudio(const std::filesystem::path& projectDirectory, const std::filesystem::path& baseScene,
    const std::filesystem::path& buildOutput);
int VerifyAcousticPlay(const std::filesystem::path& projectDirectory, const std::filesystem::path& baseScene);
int VerifyEditorAudio(const std::filesystem::path& projectDirectory, const std::filesystem::path& scene,
    const std::filesystem::path& buildOutput);
int VerifyScriptAudio(const std::filesystem::path& projectDirectory, const std::filesystem::path& scene,
    const std::filesystem::path& buildOutput);
int VerifyProjectSystemWorkflow(const std::string& stage, const std::filesystem::path& workRoot);
int VerifyProjectRelaunch(const std::filesystem::path& source, const std::filesystem::path& target, const std::string& mode);
int VerifyProjectWorkflowRegressions();
int VerifyMeshImportUnits(const std::filesystem::path& root);
int VerifyFbxImportParity(const std::filesystem::path& report, const std::vector<std::filesystem::path>& roots);
int VerifyMeshDiskCache(const std::filesystem::path& work, const std::filesystem::path& sourceA,
    const std::filesystem::path& sourceB);
int VerifySilhouetteEdges(const std::vector<std::filesystem::path>& roots);
int VerifyCookedMesh();
int VerifyScenePhysicsData();
int VerifyPrimitiveCreation();
int VerifyColliderVisualization();
int VerifyViewportMarquee();
int VerifyScenePhysicsPersistence();
int VerifyColliderScaleMigration();
int VerifyVoxelEditor(const std::filesystem::path& work);
int VerifyVoxelOverlay(const std::filesystem::path& work);
int VerifyVoxelResidency();
int VerifyVoxelQueries();
int VerifyVoxelStreaming(const std::filesystem::path& work);
int VerifyVoxelResidencyParity(const std::filesystem::path& scene, const std::filesystem::path& toc, const std::filesystem::path& pak,
    const AssetID& sceneID, const std::filesystem::path& digest);
int VerifyVoxelResidencyLifecycle(int argc, char** argv);
int VerifyAirParity(const std::filesystem::path& toc, const std::filesystem::path& pak, const AssetID& sceneID,
    const std::filesystem::path& out);
int VerifyAirLifecycle(const std::filesystem::path& packages, const AssetID& sceneID);
int VerifyAirField();
int VerifyAirSolver();
int VerifyAirMotors();
int VerifyAirMotorEditor(const std::filesystem::path& work);
int VerifyAirVisualization();
int VerifyAirObstacles(const std::filesystem::path& work);
int VerifyAirPieces();
int VerifyAirPressure();
int VerifyAirProjection();
int VerifyAirBuoyancy();
int VerifyAirHumidity();
int VerifyAirPointEmitters();
int VerifyAirVolumeEmitters();
int VerifyAirProfile();
int VerifyAirPressureExperiments();
int VerifyAirFogExperiments();
int VerifyAirFogDlss();
int VerifyAirMovingSolids();
int VerifyAirPieceSolver();
int VerifyAirMist();
int VerifyPresentationTransforms();
int VerifyPhysicsSimulationController();
int VerifyEditorPhysicsIntegration();
int VerifyPackagedPhysicsScheduling();
int VerifyPackagedPhysicsStartupFailure(const std::filesystem::path& game);
int VerifyDevelopmentCookedMeshProvider(const std::filesystem::path& projectRoot);
int VerifyCookedMeshPreparation(const std::filesystem::path& projectRoot);
#endif

namespace
{
    // Startup failures go to the log (console). When Explorer launched the Editor, the console
    // is owned by this process alone and vanishes on exit, so the error is also shown in a
    // message box. A shell launch shares its console and gets only the log line.
    void ReportStartupFailure(const std::string& message)
    {
        Log::Error(message);

        DWORD consoleProcesses[2]{};
        const DWORD attachedProcesses = GetConsoleProcessList(consoleProcesses, 2);

        if(attachedProcesses != 1)
        {
            return;
        }

        std::wstring text;

        try
        {
            text = WindowsText::FromUTF8(message);
        }
        catch(...)
        {
            text = L"The Engine Editor could not open the requested project. See the console log for details.";
        }

        MessageBoxW(nullptr, text.c_str(), L"Engine Editor", MB_OK | MB_ICONERROR | MB_TASKMODAL);
    }

    // Classified from UTF-16 before any option dispatch. Developer options keep using the
    // narrow argv below exactly as before; only a project path needs the UTF-16 form.
    bool ReadEditorCommandLine(EditorCommandLine& commandLine)
    {
        try
        {
            commandLine = EditorCommandLine::Parse(CommandLineArguments::Read());
        }
        catch(const std::exception& error)
        {
            ReportStartupFailure(error.what());
            return false;
        }

        if(commandLine.kind == EditorCommandLine::Kind::Invalid)
        {
            ReportStartupFailure(commandLine.errorMessage);
            return false;
        }

        return true;
    }
}

#if ENGINE_VERIFICATION_ENABLED
// An unattended run reports a failed assertion or abort in its log and exits; it never opens a dialog on the desktop.
static void ReportFailuresWithoutDialogs()
{
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _set_error_mode(_OUT_TO_STDERR);

    for(const int report : {_CRT_WARN, _CRT_ERROR, _CRT_ASSERT})
    {
        _CrtSetReportMode(report, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(report, _CRTDBG_FILE_STDERR);
    }
}
#endif

int main(int argc, char** argv)
{
#if ENGINE_VERIFICATION_ENABLED
    if((argc > 1 && std::string_view(argv[1]).starts_with("--")) || std::getenv("ENGINE_S0_DRIVER_LOADS") ||
        std::getenv("ENGINE_NO_ERROR_DIALOGS"))
    {
        ReportFailuresWithoutDialogs();
    }
#endif

    EditorCommandLine commandLine;

    if(!ReadEditorCommandLine(commandLine))
    {
        return 1;
    }

#if ENGINE_VERIFICATION_ENABLED
    if(argc == 2 && std::string_view(argv[1]) == "--verify-normal-maps")
    {
        auto engine = std::make_unique<Engine>();
        bool success = false;

        try
        {
            success = engine->Initialize() && engine->VerifyNormalMaps();
        }
        catch(const std::exception& error)
        {
            Log::Error(std::string("B.4 normal diagnostic: ") + error.what());
        }

        engine->Shutdown();
        return success ? 0 : 1;
    }

    // Mesh loading P2b: ufbx against Assimp on every .fbx under the given roots; writes a CSV report.
    if(argc >= 4 && std::string_view(argv[1]) == "--verify-fbx-parity")
    {
        return VerifyFbxImportParity(std::filesystem::absolute(argv[2]),
            std::vector<std::filesystem::path>(argv + 3, argv + argc));
    }

    if(argc == 5 && std::string_view(argv[1]) == "--verify-mesh-disk-cache")
    {
        return VerifyMeshDiskCache(argv[2], argv[3], argv[4]);
    }

    if(argc >= 3 && std::string_view(argv[1]) == "--verify-silhouette-edges")
    {
        return VerifySilhouetteEdges(std::vector<std::filesystem::path>(argv + 2, argv + argc));
    }

    if(argc == 3 && std::string_view(argv[1]) == "--verify-mesh-import-units")
    {
        return VerifyMeshImportUnits(std::filesystem::absolute(argv[2]));
    }

    if(argc == 3 && std::string_view(argv[1]) == "--verify-mesh-import-units-gpu")
    {
        auto engine = std::make_unique<Engine>();
        bool success = false;

        try
        {
            success = engine->Initialize() && engine->VerifyMeshImportUnitsGPU(argv[2]);
        }
        catch(const std::exception& error)
        {
            Log::Error(std::string("B.3 GPU diagnostic: ") + error.what());
        }

        engine->Shutdown();
        return success ? 0 : 1;
    }

    if(argc == 2 && std::string_view(argv[1]) == "--verify-scene-hierarchy")
    {
        return VerifySceneHierarchy();
    }
#endif
#if !ENGINE_VERIFICATION_ENABLED
    if(argc >= 2 && (std::string_view(argv[1]).starts_with("--verify-") ||
        std::string_view(argv[1]) == "--activate-scene-archive"))
    {
        Log::Error("Verification requires a Debug build with ENGINE_BUILD_DIAGNOSTICS=ON and local test sources.");
        return 1;
    }
#endif
#if ENGINE_VERIFICATION_ENABLED
    if(argc == 3 && std::string_view(argv[1]) == "--verify-packaged-physics-startup-failure")
    {
        return VerifyPackagedPhysicsStartupFailure(std::filesystem::absolute(argv[2]));
    }
    if(argc == 2 && std::string_view(argv[1]) == "--verify-packaged-physics")
    {
        return VerifyPackagedPhysicsScheduling();
    }
    if (argc == 2 && std::string_view(argv[1]) == "--verify-viewport-marquee")
    {
        return VerifyViewportMarquee();
    }
    if (argc == 2 && std::string_view(argv[1]) == "--verify-collider-visualization")
    {
        return VerifyColliderVisualization();
    }
    if (argc == 2 && std::string_view(argv[1]) == "--verify-primitive-creation")
    {
        return VerifyPrimitiveCreation();
    }
    if (argc == 2 && std::string_view(argv[1]) == "--verify-editor-physics")
    {
        return VerifyEditorPhysicsIntegration();
    }
    if (argc == 2 && std::string_view(argv[1]) == "--verify-physics-simulation")
    {
        return VerifyPhysicsSimulationController();
    }
    if (argc == 2 && std::string_view(argv[1]) == "--verify-presentation-transforms")
    {
        return VerifyPresentationTransforms();
    }
    if (argc == 2 && std::string_view(argv[1]) == "--verify-scene-physics-persistence")
    {
        return VerifyScenePhysicsPersistence();
    }
    if (argc == 2 && std::string_view(argv[1]) == "--verify-scene-physics-data")
    {
        return VerifyScenePhysicsData();
    }
    if(argc == 2 && std::string_view(argv[1]) == "--verify-collider-scale-migration")
    {
        return VerifyColliderScaleMigration();
    }
    // VX.4C.1: <empty work directory>; creates a scratch project there.
    if(argc == 3 && std::string_view(argv[1]) == "--verify-voxel-editor")
    {
        return VerifyVoxelEditor(std::filesystem::absolute(argv[2]));
    }
    // AIR.4A: the velocity-vector geometry against a CPU reference.
    if(argc == 2 && std::string_view(argv[1]) == "--verify-air-visualization")
    {
        return VerifyAirVisualization();
    }

    if(argc == 2 && std::string_view(argv[1]) == "--verify-air-pieces")
    {
        return VerifyAirPieces();
    }

    // AIR.4E.3: the pressure solver's components, operator, hierarchy and convergence against the AIR.4E.0 CPU reference.
    if(argc == 2 && std::string_view(argv[1]) == "--verify-air-pressure")
    {
        return VerifyAirPressure();
    }

    // AIR.4E.4: the experimental pressure projection in the air step.
    if(argc == 2 && std::string_view(argv[1]) == "--verify-air-projection")
    {
        return VerifyAirProjection();
    }

    // AIR humidity H2: the AIR field's water against the CPU reference.
    if(argc == 2 && std::string_view(argv[1]) == "--verify-air-humidity")
    {
        return VerifyAirHumidity();
    }

    // AIR.4F.1b: temperature-driven buoyancy in the pressure projection.
    if(argc == 2 && std::string_view(argv[1]) == "--verify-air-buoyancy")
    {
        return VerifyAirBuoyancy();
    }

    // AIR.4F.2b: Point Mist Emitters: deposition against the CPU reference, geometry, temperature, jets and cost.
    if(argc == 2 && std::string_view(argv[1]) == "--verify-air-point-emitters")
    {
        return VerifyAirPointEmitters();
    }

    // AIR.4F.2c: Volume Mist Emitters: maintenance against the CPU reference, overlap, geometry, temperature and cost.
    if(argc == 2 && std::string_view(argv[1]) == "--verify-air-volume-emitters")
    {
        return VerifyAirVolumeEmitters();
    }

    // AIR.4E.5a: AIR and volumetric fog performance investigation (measurement only).
    if(argc == 2 && std::string_view(argv[1]) == "--verify-air-profile")
    {
        return VerifyAirProfile();
    }

    // AIR.4E.5b: pressure optimization experiments (measurement).
    if(argc == 2 && std::string_view(argv[1]) == "--verify-air-pressure-experiments")
    {
        return VerifyAirPressureExperiments();
    }

    // AIR.4E.5c: volumetric fog optimization experiments (measurement and image comparison).
    if(argc == 2 && std::string_view(argv[1]) == "--verify-air-fog-experiments")
    {
        return VerifyAirFogExperiments();
    }

    if(argc == 2 && std::string_view(argv[1]) == "--verify-air-fog-dlss")
    {
        return VerifyAirFogDlss();
    }

    // AIR.4F.3 F1a: the moving-solid geometry overlay against its CPU reference.
    if(argc == 2 && std::string_view(argv[1]) == "--verify-air-moving-solids")
    {
        return VerifyAirMovingSolids();
    }

    // AIR.4D D2: the piece-aware solver against its CPU reference, rebuild remapping and cost.
    if(argc == 2 && std::string_view(argv[1]) == "--verify-air-piece-solver")
    {
        return VerifyAirPieceSolver();
    }
    // AIR.4F F1: passive mist transport against its CPU reference, isolation, window behaviour and cost.
    if(argc == 2 && std::string_view(argv[1]) == "--verify-air-mist")
    {
        return VerifyAirMist();
    }
    // AIR.3: Air Motors through the Editor and Engine frames; <empty work directory>, a scratch project is created there.
    if(argc == 3 && std::string_view(argv[1]) == "--verify-air-motor-editor")
    {
        return VerifyAirMotorEditor(std::filesystem::absolute(argv[2]));
    }

    if(argc == 3 && std::string_view(argv[1]) == "--verify-air-obstacles")
    {
        return VerifyAirObstacles(std::filesystem::absolute(argv[2]));
    }
    // AIR.3: Air Motors in the solver against a CPU reference.
    if(argc == 2 && std::string_view(argv[1]) == "--verify-air-motors")
    {
        return VerifyAirMotors();
    }
    // AIR.2: the velocity solver against a CPU fp32 reference.
    if(argc == 2 && std::string_view(argv[1]) == "--verify-air-solver")
    {
        return VerifyAirSolver();
    }
    // AIR.1: the air field's grid, recentring and obstacle mask against CPU references.
    if(argc == 2 && std::string_view(argv[1]) == "--verify-air-field")
    {
        return VerifyAirField();
    }
    // VX.5: camera-centred residency through Engine frames; <empty work directory>, a scratch project is created there.
    if(argc == 3 && std::string_view(argv[1]) == "--verify-voxel-streaming")
    {
        return VerifyVoxelStreaming(std::filesystem::absolute(argv[2]));
    }
    // VX.5: Voxel.hlsli queries on the GPU against CPU references.
    if(argc == 2 && std::string_view(argv[1]) == "--verify-voxel-queries")
    {
        return VerifyVoxelQueries();
    }
    // R1.5b: the Editor's measurement of a package's AIR (archive activation); writes the digest the packaged run compares against.
    if(argc == 6 && std::string_view(argv[1]) == "--verify-air-parity" && AssetID::Parse(argv[4]))
    {
        return VerifyAirParity(argv[2], argv[3], *AssetID::Parse(argv[4]), argv[5]);
    }
    // R1.5b: AIR across activation, replacement, a failed activation, AIR off and shutdown (<packages> holds the R1.5b fixtures).
    if(argc == 4 && std::string_view(argv[1]) == "--verify-air-lifecycle" && AssetID::Parse(argv[3]))
    {
        return VerifyAirLifecycle(argv[2], *AssetID::Parse(argv[3]));
    }
    // R1.4c: residency lifecycle transitions, the eviction route (writes its digest), and shutdown with work in flight.
    if(argc >= 2 && (std::string_view(argv[1]) == "--verify-voxel-residency-lifecycle" ||
        std::string_view(argv[1]) == "--verify-voxel-residency-route" || std::string_view(argv[1]) == "--verify-voxel-residency-shutdown"))
    {
        return VerifyVoxelResidencyLifecycle(argc, argv);
    }
    // R1.4b: Editor file/archive residency parity; writes the digest the packaged run compares against.
    if(argc == 7 && std::string_view(argv[1]) == "--verify-voxel-residency-parity" && AssetID::Parse(argv[5]))
    {
        return VerifyVoxelResidencyParity(argv[2], argv[3], argv[4], *AssetID::Parse(argv[5]), argv[6]);
    }
    // VX.5: GPU voxel residency resources against GPU readback.
    if(argc == 2 && std::string_view(argv[1]) == "--verify-voxel-residency")
    {
        return VerifyVoxelResidency();
    }
    // VX.4C.2: <empty work directory>; creates a scratch project there.
    if(argc == 3 && std::string_view(argv[1]) == "--verify-voxel-overlay")
    {
        return VerifyVoxelOverlay(std::filesystem::absolute(argv[2]));
    }
#endif

    if(argc>=2 && std::string_view(argv[1])=="--package-bootstrap")
    {
        if(argc!=7) { Log::Error("Usage: --package-bootstrap <input.toc> <input.eap> <output.toc> <output.eap> <authoring-shader-root>"); return 1; }
        try { PackagedBootstrap::Cook(argv[2],argv[3],argv[4],argv[5],argv[6]); return 0; }
        catch(const std::exception& e) { Log::Error(std::string("Offline bootstrap cook: ")+e.what()); return 1; }
    }
    const bool packaged=argc>=2 && (std::string_view(argv[1])=="--packaged-runtime" || std::string_view(argv[1])=="--verify-packaged-bootstrap");
    if(packaged)
    {
        if(argc!=5 || !AssetID::Parse(argv[4])) { Log::Error("Usage: --packaged-runtime|--verify-packaged-bootstrap <toc> <eap> <scene-uuid>"); return 1; }
        auto packagedEngine=std::make_unique<Engine>();
        auto& engine=*packagedEngine; EngineStartup startup; startup.mode=EngineStartup::Mode::PackagedRuntime;
        startup.toc=argv[2]; startup.pak=argv[3]; startup.sceneID=AssetID::Parse(argv[4]);
        bool success=false;
        try
        {
            success=engine.Initialize(startup);
            if(success)
            {
#if ENGINE_VERIFICATION_ENABLED
                if(std::string_view(argv[1]) == "--verify-packaged-bootstrap")
                {
                    // R1.4b/R1.4c: the residency override's parity (or eviction route) check runs first: the bootstrap's own
                    // checks end with its window-close loop, after which packaged frames no longer update residency.
                    if(std::getenv("ENGINE_DIAG_PACKAGED_VOXEL_RESIDENCY"))
                    {
                        engine.VerifyPackagedVoxelResidency();
                    }

                    // R1.5b: packaged AIR parity, likewise before the bootstrap's window-close loop.
                    if(std::getenv("ENGINE_DIAG_PACKAGED_AIR"))
                    {
                        engine.VerifyPackagedAirParity();
                    }

                    engine.VerifyPackagedBootstrap();
                }
                else if(std::getenv("ENGINE_DIAG_PACKAGED_PROBES"))
                {
                    engine.VerifyPackagedProbes();
                }
                else if(std::getenv("ENGINE_DIAG_PACKAGED_PATHING"))
                {
                    engine.VerifyPackagedPathing();
                }
                else if(std::getenv("ENGINE_DIAG_PACKAGED_REFLECTIONS"))
                {
                    engine.VerifyPackagedReflections();
                }
                else
#endif
                {
                    engine.Run();
                }
            }
        }
        catch(const std::exception& e) { Log::Error(std::string("Packaged bootstrap: ")+e.what()); success=false; }
        engine.Shutdown(); return success ? 0 : 1;
    }
#if ENGINE_VERIFICATION_ENABLED
    if(argc>=2 && std::string_view(argv[1])=="--verify-scene-hdri")
    {
        if(argc!=4) { Log::Error("Usage: --verify-scene-hdri <private-scene-copy> <output-directory>"); return 1; }
        auto owned=std::make_unique<Engine>(); bool success=false;
        try { success=owned->Initialize(); if(success) success=owned->VerifySceneHDRI(std::filesystem::absolute(argv[2]),std::filesystem::absolute(argv[3])); }
        catch(const std::exception& e) { Log::Error(std::string("Scene HDRI diagnostic: ")+e.what()); success=false; }
        owned->Shutdown(); return success ? 0 : 1;
    }
    if(argc==2 && std::string_view(argv[1])=="--verify-viewport-pan")
    {
        auto engine=std::make_unique<Engine>(); bool success=false;
        try { success=engine->Initialize(); if(success) success=engine->VerifyViewportPan(); }
        catch(const std::exception& e) { Log::Error(std::string("Viewport pan diagnostic: ")+e.what()); success=false; }
        engine->Shutdown(); return success ? 0 : 1;
    }
    if(argc==2 && std::string_view(argv[1])=="--verify-editor-preferences")
    {
        return VerifyEditorPreferences();
    }
    if(argc == 2 && std::string_view(argv[1]) == "--verify-project-browser")
    {
        return VerifyProjectBrowser();
    }
    if(argc == 2 && std::string_view(argv[1]) == "--verify-scene-lifecycle")
    {
        return VerifySceneLifecycle();
    }
    if(argc == 2 && std::string_view(argv[1]) == "--verify-asset-browser-scenes")
    {
        return VerifyAssetBrowserScenes();
    }
    if(argc == 4 && std::string_view(argv[1]) == "--verify-project-system-workflow")
    {
        return VerifyProjectSystemWorkflow(argv[2], CommandLineArguments::Read()[3]);
    }
    if(argc == 5 && std::string_view(argv[1]) == "--verify-project-relaunch")
    {
        const auto arguments = CommandLineArguments::Read();
        return VerifyProjectRelaunch(arguments[2], arguments[3], argv[4]);
    }
    if(argc == 4 && std::string_view(argv[1]) == "--verify-rendering")
    {
        return VerifyRendering(std::filesystem::absolute(argv[2]), std::filesystem::absolute(argv[3]));
    }
    if(argc == 4 && std::string_view(argv[1]) == "--verify-physics-performance")
    {
        return VerifyPhysicsPerformance(std::filesystem::absolute(argv[2]), std::filesystem::absolute(argv[3]));
    }
    if(argc == 5 && std::string_view(argv[1]) == "--verify-memory-soak")
    {
        return VerifyMemorySoak(std::filesystem::absolute(argv[2]), std::filesystem::absolute(argv[3]), std::atoi(argv[4]));
    }
    if(argc == 4 && std::string_view(argv[1]) == "--verify-memory-registry")
    {
        return VerifyMemoryRegistry(std::filesystem::absolute(argv[2]), std::filesystem::absolute(argv[3]));
    }
    if(argc == 4 && std::string_view(argv[1]) == "--verify-game-play-gpu")
    {
        return VerifyGamePlayGPU(std::filesystem::absolute(argv[2]), std::filesystem::absolute(argv[3]));
    }
    if(argc >= 5 && std::string_view(argv[1]) == "--verify-script-workflow")
    {
        return VerifyScriptWorkflow(std::filesystem::absolute(argv[2]), std::filesystem::absolute(argv[3]),
            std::vector<std::string>(argv + 4, argv + argc));
    }
    if((argc == 4 || argc == 5) && std::string_view(argv[1]) == "--verify-gameplay-audio")
    {
        // Optional fifth argument (Audio.1D): Build Game output directory for the packaged acceptance run.
        return VerifyGameplayAudio(std::filesystem::absolute(argv[2]), std::filesystem::absolute(argv[3]),
            argc == 5 ? std::filesystem::absolute(argv[4]) : std::filesystem::path{});
    }
    if(argc == 4 && std::string_view(argv[1]) == "--verify-acoustic-play")
    {
        // M4: <project with Steam Audio enabled and its banks> <base scene with a Main Camera>.
        return VerifyAcousticPlay(std::filesystem::absolute(argv[2]), std::filesystem::absolute(argv[3]));
    }
    if((argc == 4 || argc == 5) && std::string_view(argv[1]) == "--verify-scene-audio")
    {
        // Audio.2A: <project> <base scene with a Main Camera> [Build Game output].
        return VerifySceneAudio(std::filesystem::absolute(argv[2]), std::filesystem::absolute(argv[3]),
            argc == 5 ? std::filesystem::absolute(argv[4]) : std::filesystem::path{});
    }
    if((argc == 4 || argc == 5) && std::string_view(argv[1]) == "--verify-editor-audio")
    {
        // Audio.2B: <project with banks and Scenes/Flat.scene> <scene to author> [Build Game output].
        return VerifyEditorAudio(std::filesystem::absolute(argv[2]), std::filesystem::absolute(argv[3]),
            argc == 5 ? std::filesystem::absolute(argv[4]) : std::filesystem::path{});
    }
    if((argc == 4 || argc == 5) && std::string_view(argv[1]) == "--verify-script-audio")
    {
        // Audio.2C: <project with banks, Scenes/Flat.scene and Content/Scripts/AudioDirector.as> <scene to author>
        // [Build Game output].
        return VerifyScriptAudio(std::filesystem::absolute(argv[2]), std::filesystem::absolute(argv[3]),
            argc == 5 ? std::filesystem::absolute(argv[4]) : std::filesystem::path{});
    }
    if(argc == 3 && std::string_view(argv[1]) == "--verify-startup-scene")
    {
        return VerifyStartupScene(std::filesystem::absolute(argv[2]));
    }
    if(argc == 3 && std::string_view(argv[1]) == "--verify-editor-cpu")
    {
        return VerifyEditorCpu(std::filesystem::absolute(argv[2]));
    }
    if(argc == 3 && std::string_view(argv[1]) == "--verify-editor-speed")
    {
        return VerifyEditorSpeed(std::filesystem::absolute(argv[2]));
    }
    if(argc == 3 && std::string_view(argv[1]) == "--verify-level-edit-modes")
    {
        return VerifyLevelEditModes(std::filesystem::absolute(argv[2]));
    }
    if(argc == 3 && std::string_view(argv[1]) == "--verify-scene-document-cache")
    {
        return VerifySceneDocumentCache(std::filesystem::absolute(argv[2]));
    }
    if(argc == 3 && std::string_view(argv[1]) == "--verify-cooked-levels")
    {
        return VerifyCookedLevels(std::filesystem::absolute(argv[2]));
    }
    if(argc == 3 && std::string_view(argv[1]) == "--verify-residency-boundary")
    {
        return VerifyResidencyBoundary(std::filesystem::absolute(argv[2]));
    }
    if(argc == 3 && std::string_view(argv[1]) == "--verify-demo-world-editor")
    {
        return VerifyDemoWorldEditor(std::filesystem::absolute(argv[2]));
    }
    if(argc == 3 && std::string_view(argv[1]) == "--verify-composite-world-editor")
    {
        return VerifyCompositeWorldEditor(std::filesystem::absolute(argv[2]));
    }
    if(argc == 3 && std::string_view(argv[1]) == "--verify-scene-membership-editor")
    {
        return VerifySceneMembershipEditor(std::filesystem::absolute(argv[2]));
    }
    if(argc == 2 && std::string_view(argv[1]) == "--verify-project-workflow-regressions")
    {
        return VerifyProjectWorkflowRegressions();
    }
    if(argc==2 && std::string_view(argv[1])=="--verify-project-independent-startup")
    {
        return VerifyProjectIndependentStartup();
    }
    if(argc==2 && std::string_view(argv[1])=="--verify-editor-grid")
    {
        auto engine=std::make_unique<Engine>(); bool success=false;
        try { success=engine->Initialize(); if(success) success=engine->VerifyEditorGrid(); }
        catch(const std::exception& e) { Log::Error(std::string("Editor grid diagnostic: ")+e.what()); success=false; }
        engine->Shutdown(); return success ? 0 : 1;
    }
    // M0c.5 Stage 5.6: the DXR drivers take an optional project directory, whose manifest is opened as the startup project. Their checks need a
    // starting configuration with nothing path-traced prepared (a Ray Tracing project); the default project's saved Path
    // Tracing configuration is prepared during startup since M0c.4, which leaves those checks nothing to observe.
    const bool dxrDriver = argc >= 2 && (std::string_view(argv[1])=="--verify-dxr-background-tasks" ||
        std::string_view(argv[1])=="--verify-dxr-background-tasks-failure");
    if((argc==2 && (std::string_view(argv[1])=="--verify-background-tasks" || std::string_view(argv[1])=="--background-tasks-demo" ||
        dxrDriver)) || (argc==3 && dxrDriver))
    {
        const bool demo = std::string_view(argv[1]) == "--background-tasks-demo";
        const bool dxr = std::string_view(argv[1]) == "--verify-dxr-background-tasks";
        const bool dxrFailure = std::string_view(argv[1]) == "--verify-dxr-background-tasks-failure";
        auto engine = std::make_unique<Engine>();
        bool success = false;

        if(argc == 3)
        {
            // The project's directory (EditorCommandLine refuses a project file beside an option); its manifest is opened.
            std::filesystem::path manifest;

            for(const auto& entry : std::filesystem::directory_iterator(std::filesystem::absolute(argv[2])))
            {
                if(entry.path().extension() == ".engineproj")
                {
                    manifest = entry.path();
                }
            }

            std::string projectError;
            auto project = ProjectLoader::Open(manifest, projectError);

            if(!project)
            {
                Log::Error("Background tasks diagnostic: cannot open the project: " + projectError);
                return 1;
            }

            engine->SetStartupProject(std::move(*project));
        }

        try
        {
            success = engine->Initialize();

            if(success)
            {
                success = demo ? engine->RunBackgroundTasksDemo() :
                    dxr ? engine->VerifyDxrBackgroundTasks() :
                    dxrFailure ? engine->VerifyDxrBackgroundTaskFailure() : engine->VerifyBackgroundTasks();
            }
        }
        catch(const std::exception& e)
        {
            Log::Error(std::string("Background tasks diagnostic: ") + e.what());
            success = false;
        }

        engine->Shutdown();
        return success ? 0 : 1;
    }
    if(argc==2 && std::string_view(argv[1])=="--verify-viewport-grid-snap")
    {
        auto engine=std::make_unique<Engine>(); bool success=false;
        try { success=engine->Initialize(); if(success) success=engine->VerifyViewportGridSnap(); }
        catch(const std::exception& e) { Log::Error(std::string("Viewport grid snap diagnostic: ")+e.what()); success=false; }
        engine->Shutdown(); return success ? 0 : 1;
    }
    if(argc==2 && std::string_view(argv[1])=="--verify-asset-editor-tabs")
    {
        auto engine=std::make_unique<Engine>(); bool success=false;
        try { success=engine->Initialize(); if(success) success=engine->VerifyAssetEditorTabs(); }
        catch(const std::exception& e) { Log::Error(std::string("Asset editor tabs diagnostic: ")+e.what()); success=false; }
        engine->Shutdown(); return success ? 0 : 1;
    }
    if(argc==2 && std::string_view(argv[1])=="--verify-scene-slots")
    {
        auto engine=std::make_unique<Engine>(); bool success=false;
        try { success=engine->Initialize(); if(success) success=engine->VerifySceneSlots(); }
        catch(const std::exception& e) { Log::Error(std::string("Scene slots diagnostic: ")+e.what()); success=false; }
        engine->Shutdown(); return success ? 0 : 1;
    }
    if(argc==2 && std::string_view(argv[1])=="--verify-material-locate")
    {
        auto engine=std::make_unique<Engine>(); bool success=false;
        try { success=engine->Initialize(); if(success) success=engine->VerifyMaterialLocate(); }
        catch(const std::exception& e) { Log::Error(std::string("Material locate diagnostic: ")+e.what()); success=false; }
        engine->Shutdown(); return success ? 0 : 1;
    }
    if(argc>=2 && std::string_view(argv[1])=="--verify-scene-duplication")
    {
        if(argc!=3) { Log::Error("Usage: --verify-scene-duplication <private-fixture.scene>"); return 1; }
        auto engine=std::make_unique<Engine>(); bool success=false;
        try { success=engine->Initialize(); if(success) success=engine->VerifySceneDuplication(argv[2]); }
        catch(const std::exception& e) { Log::Error(std::string("Duplication diagnostic: ")+e.what()); success=false; }
        engine->Shutdown(); return success ? 0 : 1;
    }
    if(argc>=2 && std::string_view(argv[1])=="--verify-scene-membership")
    {
        if(argc!=3) { Log::Error("Usage: --verify-scene-membership <private-fixture-scene>"); return 1; }
        auto engine=std::make_unique<Engine>(); bool success=false;
        try { success=engine->Initialize(); if(success) success=engine->VerifySceneMembership(argv[2]); }
        catch(const std::exception& e) { Log::Error(std::string("Membership diagnostic: ")+e.what()); success=false; }
        engine->Shutdown(); return success ? 0 : 1;
    }
    if(argc == 2 && std::string_view(argv[1]) == "--verify-residency-batches")
    {
        auto engine = std::make_unique<Engine>();
        bool success = false;

        try
        {
            success = engine->Initialize() && engine->VerifyResidencyBatches();
        }
        catch(const std::exception& exception)
        {
            Log::Error(std::string("Residency batch diagnostic: ") + exception.what());
            success = false;
        }

        engine->Shutdown();
        return success ? 0 : 1;
    }
    if(argc >= 2 && std::string_view(argv[1]) == "--verify-thumbnail-scheduling")
    {
        if(argc != 3)
        {
            Log::Error("Usage: --verify-thumbnail-scheduling <isolated-fixture-project>");
            return 1;
        }

        auto engine = std::make_unique<Engine>();
        bool success = false;

        try
        {
            success = engine->Initialize() && engine->VerifyThumbnailScheduling(argv[2]);
        }
        catch(const std::exception& exception)
        {
            Log::Error(std::string("Thumbnail scheduling diagnostic: ") + exception.what());
            success = false;
        }

        engine->Shutdown();
        return success ? 0 : 1;
    }
    if(argc >= 2 && std::string_view(argv[1]) == "--verify-descriptor-recovery")
    {
        if(argc != 3)
        {
            Log::Error("Usage: --verify-descriptor-recovery <isolated-fixture-project>");
            return 1;
        }

        auto engine = std::make_unique<Engine>();
        bool success = false;

        try
        {
            success = engine->Initialize() && engine->VerifyDescriptorRecovery(argv[2]);
        }
        catch(const std::exception& exception)
        {
            Log::Error(std::string("Descriptor recovery diagnostic: ") + exception.what());
            success = false;
        }

        engine->Shutdown();
        return success ? 0 : 1;
    }
    if(argc >= 2 && std::string_view(argv[1]) == "--verify-scene-hierarchy-gpu")
    {
        if(argc != 3 && argc != 4)
        {
            Log::Error("Usage: --verify-scene-hierarchy-gpu <schema-9-project-scene> [<project directory>]");
            return 1;
        }

        auto engine = std::make_unique<Engine>();
        bool success = false;

        // M0c.5 Stage 5.6: an optional startup project (by directory: EditorCommandLine refuses a project file beside an
        // option). ER.1 Y's pending-work step needs a start whose saved configuration prepares nothing path-traced; the default
        // project's saved Path Tracing configuration is prepared during startup since M0c.4.
        if(argc == 4)
        {
            std::filesystem::path manifest;

            for(const auto& entry : std::filesystem::directory_iterator(std::filesystem::absolute(argv[3])))
            {
                if(entry.path().extension() == ".engineproj")
                {
                    manifest = entry.path();
                }
            }

            std::string projectError;
            auto project = ProjectLoader::Open(manifest, projectError);

            if(!project)
            {
                Log::Error("Scene hierarchy GPU diagnostic: cannot open the project: " + projectError);
                return 1;
            }

            engine->SetStartupProject(std::move(*project));
        }

        try
        {
            success = engine->Initialize() && engine->VerifySceneHierarchyGPU(argv[2]);
        }
        catch(const std::exception& exception)
        {
            Log::Error(std::string("Scene hierarchy GPU diagnostic: ") + exception.what());
            success = false;
        }

        engine->Shutdown();
        return success ? 0 : 1;
    }
    if(argc>=2 && std::string_view(argv[1])=="--verify-build-game")
    {
        if(argc!=4) { Log::Error("Usage: --verify-build-game <current-scene> <output-directory>"); return 1; }
        auto diagnosticEngine=std::make_unique<Engine>();
        auto& engine=*diagnosticEngine; bool success=false;
        try { success=engine.Initialize(); if(success) success=engine.VerifyBuildGame(argv[2],std::filesystem::absolute(argv[3])); }
        catch(const std::exception& e) { Log::Error(std::string("Build Game diagnostic: ")+e.what()); success=false; }
        engine.Shutdown(); return success ? 0 : 1;
    }
#endif
    const bool surfaces = argc >= 2 && std::string_view(argv[1]) == "--verify-archive-materials";
    if(surfaces && argc!=3) { Log::Error("Usage: --verify-archive-materials <authoring-scene>"); return 1; }
    const bool cookedScene = argc >= 2 && std::string_view(argv[1]) == "--verify-cooked-scene-archive";
    const bool activateArchive = argc >= 2 && std::string_view(argv[1]) == "--activate-scene-archive";
    if((cookedScene && argc != 3) || (activateArchive && (argc != 5 || !AssetID::Parse(argv[4]))))
    {
        Log::Error("Usage: --verify-cooked-scene-archive <authoring-scene> | --activate-scene-archive <toc> <eap> <scene-uuid>");
        return 1;
    }
    const bool archiveGPU = argc >= 2 && std::string_view(argv[1]) == "--verify-archive-cooked-publication";
    const bool cookedGPU = argc >= 2 && (std::string_view(argv[1]) == "--verify-cooked-gpu-preparation" ||
        std::string_view(argv[1]) == "--verify-cooked-publication" || archiveGPU);
    const bool visualReview = argc == 4 && std::string_view(argv[1]) == "--verify-cooked-publication" &&
        std::string_view(argv[3]) == "--visual";
    if(cookedGPU && argc != 3 && !visualReview)
    {
        Log::Error("Usage: Engine.exe --verify-cooked-gpu-preparation|--verify-cooked-publication|--verify-archive-cooked-publication <absolute-scene-path> [--visual (publication only)]");
        return 1;
    }
#if ENGINE_VERIFICATION_ENABLED
    if(argc >= 2 && std::string_view(argv[1]) == "--verify-cooked-preparation")
    {
        if(argc > 3)
        {
            Log::Error("Usage: Engine.exe --verify-cooked-preparation [project-root]");
            return 1;
        }

        return VerifyCookedMeshPreparation(argc == 3 ? std::filesystem::path(argv[2]) : std::filesystem::path{});
    }

    if(argc >= 2 && std::string_view(argv[1]) == "--verify-cooked-provider")
    {
        if(argc > 3)
        {
            Log::Error("Usage: Engine.exe --verify-cooked-provider [project-root]");
            return 1;
        }

        return VerifyDevelopmentCookedMeshProvider(argc == 3 ? std::filesystem::path(argv[2]) : std::filesystem::path{});
    }

    if(argc == 2 && std::string_view(argv[1]) == "--verify-cooked-mesh")
    {
        return VerifyCookedMesh();
    }
#endif

#ifndef NDEBUG
    if(argc >= 2 && std::string_view(argv[1]) == "--cook-meshes")
    {
        if(argc > 3)
        {
            Log::Error("Usage: Engine.exe --cook-meshes [project-root]");
            return 1;
        }

        return CookProjectMeshes(argc == 3 ? std::filesystem::path(argv[2]) : std::filesystem::path{});
    }
#else
    if(argc >= 2 && std::string_view(argv[1]) == "--cook-meshes")
    {
        Log::Error("Mesh development diagnostics require the Debug executable.");
        return 1;
    }
#endif

    // An explicit project is validated and locked before the Engine exists, so a failure creates
    // no window, GPU or project state and never falls back to the default project.
    std::optional<OpenedProject> explicitProject;

    if(commandLine.kind == EditorCommandLine::Kind::ExplicitProject)
    {
        std::string projectError;
        explicitProject = ProjectLoader::Open(commandLine.projectManifest, projectError);

        if(!explicitProject)
        {
            ReportStartupFailure("Cannot open project: " + projectError);
            return 1;
        }
    }

    auto editorEngine=std::make_unique<Engine>();
    auto& engine=*editorEngine;

    if(explicitProject)
    {
        engine.SetStartupProject(std::move(*explicitProject));
        explicitProject.reset();
    }

    // Only the ordinary interactive Editor reads and writes personal settings; the archive
    // diagnostics that share this path do not.
    const bool archiveDiagnostic = cookedScene || activateArchive || surfaces;
    EngineStartup startup;
    startup.mode = archiveDiagnostic ? EngineStartup::Mode::ArchiveDiagnostic : EngineStartup::Mode::Editor;
    startup.persistPersonalSettings = !archiveDiagnostic;
    startup.projectBrowserWorkflow = !archiveDiagnostic &&
        commandLine.kind != EditorCommandLine::Kind::DeveloperOption;

    if (!engine.Initialize(startup))
    {
        Log::Error("Engine initialization failed; aborting without automatic resource teardown because GPU completion may be unconfirmed.");
        std::abort();
    }

#if ENGINE_VERIFICATION_ENABLED
    if(argc == 2 && (std::string_view(argv[1]) == "--verify-material-bindings" ||
        std::string_view(argv[1]) == "--verify-viewport-material-drops"))
    {
        bool verified = false;
        try { verified = engine.VerifyMaterialBindingPublication(); }
        catch(const std::exception& error) { Log::Error("Material binding diagnostic: " + std::string(error.what())); }
        engine.Shutdown();
        return verified ? 0 : 1;
    }
    if(cookedScene || activateArchive || surfaces)
    {
        bool verified = false;
        try
        {
            verified = surfaces ? engine.VerifyArchiveMaterials(argv[2]) : cookedScene ? engine.VerifyCookedSceneArchive(argv[2]) :
                engine.ActivateCookedSceneArchive(argv[2],argv[3],*AssetID::Parse(argv[4]));
        }
        catch(const std::exception& error) { Log::Error("Cooked scene archive diagnostic: " + std::string(error.what())); }
        engine.Shutdown(); return verified ? 0 : 1;
    }
    if(cookedGPU)
    {
        bool verified = false;
        try
        {
            verified = archiveGPU ? engine.VerifyArchiveCookedMeshPublication(std::filesystem::path(argv[2])) :
                std::string_view(argv[1]) == "--verify-cooked-gpu-preparation" ?
                engine.VerifyCookedMeshGPUPreparation(std::filesystem::path(argv[2])) :
                engine.VerifyCookedMeshPublication(std::filesystem::path(argv[2]), visualReview);
        }
        catch(const std::exception& error) { Log::Error("Cooked GPU diagnostic exception: " + std::string(error.what())); }
        catch(...) { Log::Error("Unknown cooked GPU diagnostic exception."); }

        // Checked shutdown aborts rather than tearing down uncertain GPU owners.
        engine.Shutdown();
        return verified ? 0 : 1;
    }
#endif

    engine.Run();

    engine.Shutdown();

    return 0;
}
