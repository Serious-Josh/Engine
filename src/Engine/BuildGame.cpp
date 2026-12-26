#include "assets/AcousticMaterial.h"
#include "assets/ProbeBatchAsset.h"
#include "assets/BakedReflectionsAsset.h"
#include "assets/BakedPathingAsset.h"
#include "Engine/BuildGame.h"
#include "Engine/LevelProxyBake.h"
#include "Engine/WorldVoxelBake.h"
#include "Engine/PackagedAudioBanks.h"
#include "Engine/PackagedBootstrap.h"
#include "Engine/RenderingConfigurationResolver.h"
#include "Renderer/Shader/ShaderCompiler.h"
#include "Engine/MeshCollisionLibrary.h"
#include "Engine/PackagedCollision.h"
#include "Engine/PackagedOpacityMicromaps.h"
#include "Engine/PackagedRenderingSettings.h"
#include "Engine/PackagedWeather.h"
#include "Weather/WeatherProfiles.h"
#include "Weather/WeatherSimulated.h"
#include "Engine/VoxelArchiveStore.h"
#include "Engine/VoxelProjectStore.h"
#include "Engine/VoxelScene.h"
#include "assets/ArchiveCookedMeshProvider.h"
#include "assets/CookedMesh.h"
#include "assets/CookedScene.h"
#include "assets/CookedLevel.h"
#include "assets/ImportedMesh.h"
#include "Project/ProjectPaths.h"
#include "Scene/SceneAssetIdentity.h"
#include "Scene/SceneHierarchyTransforms.h"
#include "Voxel/VoxelManifest.h"
#include "Scene/RenderView.h"
#include "Scene/ThreadStrands.h"
#include "Scene/SurfaceUVDocument.h"
#include "assets/CookedEnvironment.h"
#include "assets/CookedSurface.h"
#include "assets/ModelImporter.h"
#include "assets/ProjectAssetResolver.h"
#include "assets/ProjectMeshDiskCache.h"
#include "assets/SourceDigestMemo.h"
#include "Core/JobPoolOrdered.h"
#include "assets/ProjectScriptAssets.h"
#include "assets/AssetReferenceScan.h"
#include "assets/MaterialAssetSerializer.h"
#include "Renderer/RayTracing/OpacityMicromapCache.h"
#include "Renderer/Shader/ShaderLibrary.h"
#include "Voxel/VoxelAssetStore.h"
#include "Core/Log.h"

#include <Windows.h>
#include <psapi.h>
#include "Platform/Windows/WindowsText.h"

#include <algorithm>
#include <deque>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <cctype>
#include <fstream>
#include <functional>
#include <mutex>
#include <set>
#include <stdexcept>

namespace BuildGame
{
namespace fs = std::filesystem;

namespace
{
std::string UTF8Path(const fs::path& path)
{
    const auto utf8Path = path.u8string();
    return {utf8Path.begin(), utf8Path.end()};
}

void Require(bool condition, const std::string& error)
{
    if (!condition)
    {
        throw std::runtime_error(error);
    }
}

// The Agility SDK runtime is the only deployment content outside the top level: D3D12SDKPath names
// this one fixed directory, and only these files are ever owned inside it.
constexpr std::string_view agilityRuntimeDirectory = "D3D12";
constexpr std::string_view agilityRuntimeFiles[] = {"D3D12Core.dll"};

std::string AgilityRuntimeEntry(std::string_view fileName)
{
    return std::string(agilityRuntimeDirectory) + "/" + std::string(fileName);
}

bool IsAgilityRuntimeEntry(std::string_view manifestEntry)
{
    return std::ranges::any_of(agilityRuntimeFiles,
        [&](std::string_view fileName)
        {
            return manifestEntry == AgilityRuntimeEntry(fileName);
        });
}

// Symlinks, junctions and other reparse points are never owned deployment content.
bool IsReparsePoint(const fs::path& path)
{
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

struct Pin
{
    HANDLE handle = INVALID_HANDLE_VALUE;

    explicit Pin(const fs::path& path)
    {
        handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        Require(handle != INVALID_HANDLE_VALUE,
            "Cannot pin build input (missing, locked or permission denied): " + path.string());

        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(handle, &info) ||
            (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)))
        {
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
            throw std::runtime_error("Build inputs must be ordinary files: " + path.string());
        }
    }

    ~Pin()
    {
        if (handle != INVALID_HANDLE_VALUE)
        {
            CloseHandle(handle);
        }
    }
};

void WriteText(const fs::path& path, const std::string& text)
{
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(text.data(), text.size());
    output.close();

    Require(bool(output), "Cannot write deployment file: " + path.string());
}

void CheckDestination(const fs::path& outputDirectory)
{
    if (!fs::exists(outputDirectory))
    {
        return;
    }

    Require(fs::is_directory(outputDirectory) && !fs::is_symlink(outputDirectory),
        "Output must be an ordinary directory.");

    if (fs::is_empty(outputDirectory))
    {
        return;
    }

    const auto manifestPath = outputDirectory / "BuildGame.files";
    Require(fs::exists(manifestPath) && fs::file_size(manifestPath) < 64 * 1024,
        "Output is nonempty and is not an owned Build Game deployment. Choose an empty/new directory.");

    std::ifstream manifest(manifestPath);
    std::string fileName;
    std::set<std::string> ownedFiles{"BuildGame.files"};
    std::set<std::string> ownedRuntimeFiles;
    while (std::getline(manifest, fileName))
    {
        if (IsAgilityRuntimeEntry(fileName))
        {
            ownedRuntimeFiles.insert(fileName);
            continue;
        }

        Require(fs::u8path(fileName).filename() == fs::u8path(fileName) && !fileName.empty(),
            "Invalid deployment ownership list.");
        ownedFiles.insert(fileName);
    }

    const auto unrelatedContent = "Output contains unrelated files; choose a new directory. Nothing was overwritten.";

    for (const auto& entry : fs::directory_iterator(outputDirectory))
    {
        // The owned Agility runtime directory holds only owned, ordinary allowlisted files.
        if (!ownedRuntimeFiles.empty() && entry.path().filename() == fs::u8path(agilityRuntimeDirectory))
        {
            Require(entry.is_directory() && !IsReparsePoint(entry.path()), unrelatedContent);

            for (const auto& runtimeEntry : fs::directory_iterator(entry.path()))
            {
                Require(runtimeEntry.is_regular_file() && !runtimeEntry.is_symlink() &&
                    !IsReparsePoint(runtimeEntry.path()) &&
                    ownedRuntimeFiles.contains(AgilityRuntimeEntry(UTF8Path(runtimeEntry.path().filename()))),
                    unrelatedContent);
            }

            continue;
        }

        // Keep filename conversion behind the existing ordinary-file checks.
        Require(entry.is_regular_file() && !entry.is_symlink() &&
            ownedFiles.contains(UTF8Path(entry.path().filename())),
            unrelatedContent);
    }

    for (const auto& name : ownedFiles)
    {
        if (fs::u8path(name).extension() == ".exe" && fs::exists(outputDirectory / fs::u8path(name)))
        {
            HANDLE executableHandle = CreateFileW((outputDirectory / fs::u8path(name)).c_str(),
                GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            Require(executableHandle != INVALID_HANDLE_VALUE,
                "Previous game executable is locked or not writable. Close it before rebuilding.");
            CloseHandle(executableHandle);
        }
    }
}

// R1.5b: whether the packaged game needs AIR: its startup scene (its only scene) has an AIR block that enables simulation. Decides
// the AIR shader kernels (D3) and the mist noise textures (D5).
bool StartupSceneRequestsAir(const SceneDocument& document)
{
    return document.airSimulation.has_value() && document.airSimulation->enabled;
}

// R1.4a: a scene references a VX.5 bake once it has published one. Settings that were never baked package without voxel assets.
bool RequiresVoxelBake(const SceneDocument& document)
{
    return document.voxelBake.has_value() && !document.voxelBake->manifestReference.empty();
}

// ECS phase 9 (9g-4): the documents the build packages: the startup scene, then (a World build) each Local Level.
std::vector<const SceneDocument*> LevelDocuments(const Request& request)
{
    std::vector<const SceneDocument*> documents{&request.document};

    for(const LevelSource& local : request.locals)
    {
        documents.push_back(&local.document);
    }

    return documents;
}

// The distant stand-ins of a World's levels that have one.
std::vector<LevelProxyAsset> LevelStandIns(const Request& request)
{
    std::vector<LevelProxyAsset> standIns;

    for(const SceneMembership& member : request.document.members)
    {
        if(member.streaming.proxy)
        {
            standIns.push_back(member.streaming.proxy);
        }
    }

    return standIns;
}

LevelFiles::Project ProjectFiles(const Request& request)
{
    return {ProjectPaths(request.project).GetRoot(), std::make_shared<const ProjectAssetRegistry>(request.registry)};
}

// References point only into the shared Service state retained by the worker capture.
// A concrete reporter avoids allocating a type-erased callback at each stage boundary.
struct BuildProgress
{
    std::mutex& mutex;
    const bool& cancelled;
    Status& status;

    void Report(float value, const std::string& message) const
    {
        std::lock_guard lock(mutex);
        Require(!cancelled, "Build canceled; previous output preserved.");
        status.progress = value;
        status.message = message;
    }

    // A new message at the current progress value (M-14: per-asset progress with the bytes written).
    void Detail(const std::string& message) const
    {
        std::lock_guard lock(mutex);
        Require(!cancelled, "Build canceled; previous output preserved.");
        status.message = message;
    }
};

// Sizes in cook messages, in MiB rounded up, so a size just over a cap never reads as equal to it.
std::string Mebibytes(std::uint64_t bytes)
{
    const std::uint64_t mebibyte = 1024 * 1024;
    return std::to_string((bytes + mebibyte - 1) / mebibyte) + " MiB";
}

std::string RecordName(const AssetRecord& record)
{
    return UTF8Path(record.relativePath);
}

const char* TypeName(EngineAssetPak::Type type)
{
    switch(type)
    {
    case EngineAssetPak::Type::Mesh: return "mesh";
    case EngineAssetPak::Type::Texture: return "texture";
    case EngineAssetPak::Type::Material: return "material";
    case EngineAssetPak::Type::Scene: return "scene";
    case EngineAssetPak::Type::Shader: return "shaders";
    case EngineAssetPak::Type::Resource: return "resource";
    }

    return "asset";
}

std::uint64_t PrivateBytes()
{
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    return GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters))
        ? counters.PrivateUsage : 0;
}

std::uint64_t FreeBytes(const fs::path& directory)
{
    ULARGE_INTEGER available{};
    return GetDiskFreeSpaceExW(directory.c_str(), &available, nullptr, nullptr) ? available.QuadPart : UINT64_MAX;
}

// M-14 (decision C6): meshes and textures cook as JobPool jobs. ENGINE_BUILD_GAME_JOBS=0 cooks them one at a time on the
// build thread instead (with zstd on the appending thread), for measurements against the pool.
bool CookOnPool()
{
    static const bool pool = []
    {
        const char* value = std::getenv("ENGINE_BUILD_GAME_JOBS");
        return !value || std::string_view(value) != "0";
    }();

    return pool;
}

double MillisecondsSince(std::chrono::steady_clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

// WriteAndVerifyArchives' Commit time (TOC, header, publish) for the stage log; the rest of that stage is the read-back
// checks. One build runs at a time (Service refuses overlap).
struct
{
    double commit = 0.0;
} stageMilliseconds;

// Kept free on the output drive while the archive is written, so the build fails with a clear message instead of an IO
// error, and the PC keeps some room.
constexpr std::uint64_t outputDriveReserveBytes = 256ull * 1024 * 1024;

// The worker's cook state, grouped for stage calls. Construct inside the worker try scope so pins and the archive's
// temporary files are released before failure cleanup.
//
// M-14 (decision C1): every cooked payload goes straight into the archive writer (Game.toc/Game.eap in staging) and is
// freed; only small records stay. Memory during a build therefore depends on what is in flight, not on the size of the game,
// and the former 512 MiB whole-game and per-scene batch limits are gone.
struct BuildAssets
{
    BuildAssets(const fs::path& stagingDirectory, const BuildProgress& buildProgress) :
        progress(buildProgress), staging(stagingDirectory), privateBytesAtStart(PrivateBytes())
    {
        writeOptions.compress = true;
        writeOptions.level = 3;
        writeOptions.parts = true;
        EngineAssetPak::Limits limits;

        // For tests of games in several archives: fewer entries in each.
        if(const char* entries = std::getenv("ENGINE_BUILD_GAME_ARCHIVE_ENTRIES"); entries && std::atoi(entries) > 1)
        {
            limits.entries = static_cast<std::uint64_t>(std::atoi(entries));
        }

        writer = EngineAssetPak::Writer::Begin(staging / "Game.toc", staging / "Game.eap", limits, writeOptions);
        privateBytesPeak = privateBytesAtStart;
    }

    const BuildProgress& progress;
    const fs::path staging;
    // zstd level 3 where it saves 10% or more (M-14 K1 measurements: level 9 saved under 1% more at a third of the speed).
    // Cook jobs encode with the same options (CookedSurface::Asset::encoded), so the writer only writes.
    EngineAssetPak::WriteOptions writeOptions;
    EngineAssetPak::Writer writer;
    std::set<std::string> identities;
    std::vector<std::unique_ptr<Pin>> sourcePins;

    // What the scene cook needs of each cooked mesh (CookedLevel reads only its evidence and material slots), by asset ID.
    struct MeshRecord
    {
        std::uint64_t generation = 0;
        std::shared_ptr<const CookedMesh::MetadataSnapshot> metadata;
    };
    std::map<std::string, MeshRecord> meshes;
    // Cooked HDRIs, by asset ID: kept until the scene payloads that bind them are cooked (one or two per game).
    std::map<std::string, std::vector<std::byte>> environments;

    // Totals by type for the build log: entries, zstd entries, decoded and stored bytes.
    struct Totals
    {
        std::size_t entries = 0, compressed = 0;
        std::uint64_t decodedBytes = 0, storedBytes = 0;
    };
    std::map<EngineAssetPak::Type, Totals> totals;
    std::uint64_t privateBytesAtStart = 0, privateBytesPeak = 0;
    std::uint64_t nextSpaceCheck = 0;
    // Build log timings (M-14): time on the build thread inside Append (encoding unless a job did, and writing), and inside
    // material/texture cooks (CookDependencies, including the Appends it makes).
    double appendMilliseconds = 0.0, surfaceMilliseconds = 0.0;

    // R1.4a: the decoded geometry of every mesh a voxel participant uses, kept from mesh cooking (only for a scene with a bake) so
    // the bake check captures exactly what was cooked. Keyed by mesh asset ID.
    std::map<std::string, std::shared_ptr<const ImportedMesh>> voxelMeshes;
    // The checked voxel bake, once cooked: what the written archive must read back as.
    std::string voxelManifest;
    std::function<VoxelScene::BakeStatus(const Voxel::AssetStore&)> voxelStatus;
    std::uint64_t voxelContentHash = 0;
    // A World as it was saved, before its threads became meshes: what its voxels were baked from.
    std::shared_ptr<const SceneDocument> savedWorld;
    std::size_t voxelEntries = 0;

    // The collision data the mesh cook made, held until after the scene cook, which takes every earlier asset for a mesh.
    std::vector<std::pair<AssetID, std::vector<std::byte>>> collisions;

    // Threads (T5): the cooked meshes BakeThreadSets made from Thread Set cells, by asset ID (not registered assets).
    std::set<std::string> bakedThreadMeshes;

    // UV tiling per mesh and object (U1-U3): the cooked copies BakeSurfaceUV made of tiled objects' meshes, by asset ID (not
    // registered assets), with their baked geometry for the mesh cook's micromap, voxel and collision inputs.
    std::map<std::string, std::shared_ptr<const ImportedMesh>> bakedSurfaceMeshes;

    // M6 (opacity micromap pruning): what CookOpacityMicromaps needs to form the content key of every masked instance, so
    // only the cache files the cooked scenes look up are shipped. Kept from the mesh and surface cooks, for masked use only.
    struct MicromapMesh
    {
        std::uint32_t vertexCount = 0;
        std::vector<float> uvs; // two per vertex, as cooked
        std::vector<std::uint32_t> indices;
        MeshMetadata metadata;
        // Levels of detail 1 and up (of their metadata, only the submeshes).
        std::vector<MicromapMesh> coarserLevels;
    };
    struct MicromapMaterial
    {
        float opacityCutoff = 0.5f;
        float geometryOpacity = 1.0f;
        std::string texture; // asset ID of the opacity texture; empty: none
        // A non-identity texture coordinate transform: the game never bakes a micromap for its textured submeshes (the
        // exact any-hit test applies the transform), so there is no cache file to ship.
        bool uvTransformed = false;
    };
    struct MicromapTexture
    {
        std::uint32_t format = 0;
        std::uint32_t width = 0, height = 0, mipLevels = 0;
        std::uint64_t rowPitch = 0;
        std::uint32_t rows = 0;
        std::vector<std::uint8_t> mip0;
    };
    // Meshes of objects that use a masked material, and those materials' opacity textures (from the source materials).
    std::set<std::string> micromapMeshIDs, micromapTextureIDs;
    // By asset ID, as cooked.
    std::map<std::string, std::shared_ptr<const MicromapMesh>> micromapMeshes;
    std::map<std::string, MicromapMaterial> micromapMaterials;
    std::map<std::string, MicromapTexture> micromapTextures;

    std::size_t EntryCount() const noexcept
    {
        return identities.size();
    }

    bool Contains(const AssetID& id) const
    {
        return identities.contains(id.ToString());
    }

    // Encodes (zstd where it saves 10% or more; unless a cook job already did, asset.encoded) and appends one payload, then
    // frees it. `name` says what it is in messages (the project file for registered assets).
    void Append(CookedSurface::Asset asset, const std::string& name = {})
    {
        const std::string label = std::string(TypeName(asset.type)) + " " + (name.empty() ? asset.id.ToString() : name);
        Require(!identities.contains(asset.id.ToString()), "The " + label + " is packaged twice under the same asset identity.");

        // The output drive keeps outputDriveReserveBytes free while the archive grows (checked every 64 MiB written).
        if(writer.PayloadBytes() + asset.bytes.size() >= nextSpaceCheck)
        {
            const std::uint64_t free = FreeBytes(staging);
            Require(free >= asset.bytes.size() + outputDriveReserveBytes, "The output drive is almost full: " + Mebibytes(free) +
                " free with the game archive at " + Mebibytes(writer.PayloadBytes()) + " and the " + label + " (" +
                Mebibytes(asset.bytes.size()) + ") still to write. Free space on that drive or choose another output folder.");
            nextSpaceCheck = writer.PayloadBytes() + 64ull * 1024 * 1024;
        }

        if(asset.type == EngineAssetPak::Type::Mesh)
        {
            auto metadata = CookedMesh::DecodeMetadata(asset.bytes, {});
            Require(metadata.status == CookedMesh::Status::Success, "The cooked " + label + " does not decode: " + std::string(metadata.message));
            meshes[asset.id.ToString()] = {asset.generation, std::move(metadata.snapshot)};
        }

        const auto appendStart = std::chrono::steady_clock::now();
        const EngineAssetPak::PreparedAsset prepared{asset.id, asset.type, asset.payloadVersion, asset.generation, asset.bytes, 16};
        const EngineAssetPak::Entry& entry = asset.encoded ? writer.Append(prepared, *asset.encoded) : writer.Append(prepared);
        appendMilliseconds += MillisecondsSince(appendStart);
        identities.insert(asset.id.ToString());
        Totals& total = totals[asset.type];
        ++total.entries;
        total.compressed += entry.codec == EngineAssetPak::Codec::Zstd;
        total.decodedBytes += entry.uncompressedBytes;
        total.storedBytes += entry.storedBytes;
        privateBytesPeak = (std::max)(privateBytesPeak, PrivateBytes());
        progress.Detail("Packaged " + label + ": " + Mebibytes(entry.uncompressedBytes) +
            (entry.codec == EngineAssetPak::Codec::Zstd ? " (" + Mebibytes(entry.storedBytes) + " compressed)" : std::string()) +
            "; archive " + Mebibytes(writer.PayloadBytes()) + " so far.");
    }

    // The build log's archive summary: stored against decoded bytes by asset type.
    void LogTotals() const
    {
        std::uint64_t decoded = 0, stored = 0;
        std::string lines;

        for(const auto& [type, total] : totals)
        {
            decoded += total.decodedBytes;
            stored += total.storedBytes;
            char line[256];
            std::snprintf(line, sizeof(line), "\n  %-9s %6zu entries (%zu zstd): %10.1f MiB decoded, %10.1f MiB stored (%.1f%%)",
                TypeName(type), total.entries, total.compressed, total.decodedBytes / 1048576.0, total.storedBytes / 1048576.0,
                total.decodedBytes ? 100.0 * total.storedBytes / total.decodedBytes : 100.0);
            lines += line;
        }

        char summary[256];
        std::snprintf(summary, sizeof(summary), "Build Game archive: %zu entries, %.1f MiB decoded, %.1f MiB stored (%.1f%%), "
            "Game.eap %.1f MiB in %u part(s). Editor private memory %.0f MiB at the start, peak %.0f MiB.", EntryCount(), decoded / 1048576.0,
            stored / 1048576.0, decoded ? 100.0 * stored / decoded : 100.0, writer.PayloadBytes() / 1048576.0, writer.PartCount(),
            privateBytesAtStart / 1048576.0, privateBytesPeak / 1048576.0);
        Log::Info(summary + lines);
    }
};

// M-14: a rough size of the game before cooking, from its sources (welded meshes cook to about 1.7x their FBX; textures
// are taken at twice their source size), plus the shaders. The output drive must have that much free plus a reserve; the
// archive writer also checks as it goes (BuildAssets::Append).
std::uint64_t EstimateOutputBytes(const Request& request)
{
    const ProjectPaths paths(request.project);
    std::uint64_t total = 64ull * 1024 * 1024;
    std::set<std::string> counted;
    const auto add = [&](const std::string& reference, std::uint64_t factor)
    {
        const auto id = AssetID::ParseReference(reference);

        if(!id || !counted.insert(id->ToString()).second)
        {
            return;
        }

        const auto resolved = ProjectAssetResolver::Resolve(paths, request.registry, *id);
        std::error_code error;
        const auto size = resolved.status == AssetAvailability::Available ? fs::file_size(resolved.resolvedPath, error) : 0;
        total += error ? 0 : size * factor;

        // A material's textures.
        if(const auto* record = request.registry.Find(*id); record && record->type == AssetType::Material && !error)
        {
            try
            {
                std::ifstream stream(resolved.resolvedPath, std::ios::binary);
                MaterialAssetData material;
                std::string ignored;

                if(MaterialAssetSerializer::Deserialize(nlohmann::json::parse(stream), material, &ignored))
                {
                    for(const auto& texture : CookedSurface::References(material))
                    {
                        if(texture && !counted.contains(*texture))
                        {
                            const auto textureID = AssetID::ParseReference(*texture);
                            const auto textureResolved = textureID ? ProjectAssetResolver::Resolve(paths, request.registry, *textureID) :
                                decltype(resolved){};
                            std::error_code textureError;

                            if(textureID && counted.insert(textureID->ToString()).second && textureResolved.status == AssetAvailability::Available)
                            {
                                total += 2 * fs::file_size(textureResolved.resolvedPath, textureError);
                            }
                        }
                    }
                }
            }
            catch(const std::exception&)
            {
                // The cook reports a bad material by name; the estimate just skips it.
            }
        }
    };

    for(const SceneDocument* document : LevelDocuments(request))
    {
        for(const auto& object : document->objects)
        {
            add(object.meshReference, 2);
            add(object.materialReference, 1);

            for(const auto& [slot, reference] : object.materialSlotBindings)
            {
                add(reference, 1);
            }
        }
    }

    for(const LevelProxyAsset& standIn : LevelStandIns(request))
    {
        add(standIn.mesh, 2);
        add(standIn.material, 1);
    }

    return total;
}

fs::path PrepareOutputDirectory(const Request& request)
{
    auto outputDirectory = fs::absolute(request.settings.output).lexically_normal();
    Require(outputDirectory.has_filename() && outputDirectory != outputDirectory.root_path(),
        "Choose a named output directory, not a drive root.");

    // Never stage/publish over project/source trees, including an ancestor of the project.
    const auto projectDirectory = fs::weakly_canonical(request.project);
    const auto canonicalOutputDirectory = fs::weakly_canonical(outputDirectory);
    const auto isWithinDirectory = [](const fs::path& child, const fs::path& parent)
    {
        const auto relativePath = child.lexically_relative(parent);
        return !relativePath.empty() && *relativePath.begin() != "..";
    };
    Require(!isWithinDirectory(projectDirectory, canonicalOutputDirectory) &&
        !isWithinDirectory(canonicalOutputDirectory, projectDirectory),
        "Output cannot be inside or contain the development project.");
    CheckDestination(outputDirectory);
    fs::create_directories(outputDirectory.parent_path());
    return outputDirectory;
}

// With Steam Audio on, every project material a scene names, so the game never needs the project's files. A built-in travels in the code. A material
// that cannot be read refuses the build, because the game would otherwise simulate a different surface than was authored.
void CookAcousticMaterials(const Request& request, BuildAssets& build)
{
    if(!request.projectSettings.audio.steamAudio)
    {
        return;
    }

    const ProjectPaths paths(request.project);
    std::set<std::string> references;

    for(const auto& object : request.Content().objects)
    {
        if(object.acoustics && object.acoustics->enabled)
        {
            for(const auto& [submesh, reference] : object.acoustics->submeshMaterials)
            {
                if(!reference.starts_with(AcousticMaterials::BuiltinPrefix))
                {
                    references.insert(reference);
                }
            }
        }
    }

    for(const std::string& reference : references)
    {
        std::string error;
        const auto material = AcousticMaterials::Resolve(reference, &paths, &request.registry, &error);
        Require(material.has_value(), "Acoustic material " + reference + " cannot be packaged: " + error);
        build.Append({*AssetID::ParseReference(reference), EngineAssetPak::Type::Resource, 1,
            AcousticMaterials::EncodePackaged(*material), AcousticMaterials::PackagedPayloadVersion});
    }
}

// M7: staleness is reported at Play. A file that is present but fails validation stops the build, because it would ship broken.
void CookProbeBatches(const Request& request, BuildAssets& build)
{
    if(!request.projectSettings.audio.steamAudio)
    {
        return;
    }

    const ProjectPaths paths(request.project);
    std::set<std::string> references;

    for(const auto& object : request.Content().objects)
    {
        if(object.probeVolume && object.probeVolume->enabled && !object.probeVolume->probeBatch.empty())
        {
            references.insert(object.probeVolume->probeBatch);
        }
    }

    for(const std::string& reference : references)
    {
        std::string error;
        const auto data = ProbeBatchAssets::Resolve(reference, paths, request.registry, &error);
        Require(data.has_value(), "Probe batch " + reference + " cannot be packaged: " + error);
        build.Append({*AssetID::ParseReference(reference), EngineAssetPak::Type::Resource, 1,
            ProbeBatchAssets::Encode(*data), ProbeBatchAssets::PackagedPayloadVersion});
    }
}

// M8.6: as probe batches. A referenced file that is missing or fails validation stops the build; a stale bake is packaged, and Play's
// validity check refuses it.
void CookBakedReflections(const Request& request, BuildAssets& build)
{
    if(!request.projectSettings.audio.steamAudio)
    {
        return;
    }

    const ProjectPaths paths(request.project);
    std::set<std::string> references;

    for(const auto& object : request.Content().objects)
    {
        if(object.probeVolume && object.probeVolume->enabled && !object.probeVolume->bakedReflections.empty())
        {
            references.insert(object.probeVolume->bakedReflections);
        }
    }

    for(const std::string& reference : references)
    {
        const BakedReflectionsAssets::Resolution resolved = BakedReflectionsAssets::Resolve(reference, paths, request.registry);

        Require(!resolved.missing, "Baked reflections " + reference + " cannot be packaged: the file is missing.");
        Require(resolved.data.has_value(), "Baked reflections " + reference + " cannot be packaged: " + resolved.decode.message);
        build.Append({*AssetID::ParseReference(reference), EngineAssetPak::Type::Resource, 1,
            BakedReflectionsAssets::Encode(*resolved.data), BakedReflectionsAssets::PackagedPayloadVersion});
    }
}

// M9.7: as baked reflections, for volumes whose pathing Play would use (enabled, pathing enabled). A referenced file that is missing or fails
// validation stops the build; a stale bake is packaged, and Play's validity check refuses it. A scene without pathing packages nothing here.
void CookBakedPathing(const Request& request, BuildAssets& build)
{
    if(!request.projectSettings.audio.steamAudio)
    {
        return;
    }

    const ProjectPaths paths(request.project);
    std::set<std::string> references;

    for(const auto& object : request.Content().objects)
    {
        if(object.probeVolume && object.probeVolume->enabled && object.probeVolume->pathingEnabled && !object.probeVolume->bakedPathing.empty())
        {
            references.insert(object.probeVolume->bakedPathing);
        }
    }

    for(const std::string& reference : references)
    {
        const BakedPathingAssets::Resolution resolved = BakedPathingAssets::Resolve(reference, paths, request.registry);

        Require(!resolved.missing, "Baked pathing " + reference + " cannot be packaged: the file is missing.");
        Require(resolved.data.has_value(), "Baked pathing " + reference + " cannot be packaged: " + resolved.decode.message);
        std::vector<std::byte> encoded = BakedPathingAssets::Encode(*resolved.data);
        // M9.8, M-14: the archive has no entry cap; the packaged game reads baked pathing up to BakedPathingAssets::MaximumBytes. Said
        // here, with the asset and its size. Pathing data grows with the square of the probe count (about 5.25 bytes per probe pair).
        const std::uint64_t limit = BakedPathingAssets::MaximumBytes;
        Require(encoded.size() <= limit, "Baked pathing " + reference + " cannot be packaged: it is " + Mebibytes(encoded.size()) + " (" +
            std::to_string(encoded.size()) + " bytes), and the game reads at most " + Mebibytes(limit) +
            " of baked pathing. Use a larger probe spacing or split the Probe Volume, then bake again.");
        build.Append({*AssetID::ParseReference(reference), EngineAssetPak::Type::Resource, 1, std::move(encoded),
            BakedPathingAssets::PackagedPayloadVersion});
    }
}

// How the bake check reads the saved scene, as VoxelSceneAccess reads the Editor's live one: authored worlds (roots are their local
// transform, children compose through the shared hierarchy rule, which is Scene::ComputeAuthoredWorlds without poses or overrides)
// and the meshes kept from mesh cooking. Borrows `document` and `build` for the Capture call.
VoxelScene::SceneAccess MakeDocumentVoxelAccess(const SceneDocument& document, const BuildAssets& build)
{
    SceneHierarchy::Forest forest;
    std::string hierarchyError;
    Require(SceneHierarchy::Build(document.objects, forest, &hierarchyError), "The scene hierarchy is invalid: " + hierarchyError);

    std::vector<Matrix4> worlds(document.objects.size());

    for(const std::size_t index : forest.parentBeforeChild)
    {
        const SceneObjectDocument& object = document.objects[index];
        const std::optional<std::size_t> parent = forest.parents[index];

        if(!parent)
        {
            worlds[index] = object.transform.GetModelMatrix();
            continue;
        }

        const char* failure = SceneHierarchy::EvaluateChildWorld(worlds[*parent], object.transform, worlds[index]);
        Require(failure == nullptr, "The world transform of object " + object.id + " is invalid: " + (failure ? failure : ""));
    }

    std::map<const SceneObjectDocument*, std::size_t> indices;

    for(std::size_t index = 0; index < document.objects.size(); ++index)
    {
        indices[&document.objects[index]] = index;
    }

    VoxelScene::SceneAccess access;

    access.world = [worlds = std::move(worlds), indices](const SceneObjectDocument& object) -> std::optional<Matrix4>
    {
        const auto found = indices.find(&object);
        return found != indices.end() ? std::optional<Matrix4>(worlds[found->second]) : std::nullopt;
    };

    access.mesh = [&build](const SceneObjectDocument& object) -> const ImportedMesh*
    {
        const std::optional<AssetID> id = AssetID::ParseReference(object.meshReference);

        if(!id)
        {
            return nullptr;
        }

        const auto found = build.voxelMeshes.find(id->ToString());
        return found != build.voxelMeshes.end() ? found->second.get() : nullptr;
    };

    return access;
}

// Reads through the project store and keeps every asset it returned, so the bytes cooked are exactly the bytes the bake check
// validated, read once. Single-threaded use (EvaluateBakeStatus on the build worker).
class RetainingVoxelStore final : public Voxel::AssetStore
{
public:
    explicit RetainingVoxelStore(const Voxel::AssetStore& source) :
        m_source(source)
    {
    }

    std::optional<std::string> GetCurrentManifest() const override
    {
        return m_source.GetCurrentManifest();
    }

    std::expected<std::vector<std::byte>, std::string> Read(std::string_view reference) const override
    {
        auto bytes = m_source.Read(reference);

        if(bytes)
        {
            m_retained[std::string(reference)] = *bytes;
        }

        return bytes;
    }

    std::expected<std::string, std::string> Stage(std::span<const std::byte>) override
    {
        return std::unexpected(std::string("The build's voxel store is read-only."));
    }

    std::expected<void, std::string> Publish(std::span<const std::string>, std::string_view) override
    {
        return std::unexpected(std::string("The build's voxel store is read-only."));
    }

    void Discard(std::span<const std::string>) noexcept override
    {
    }

    std::vector<std::byte> Take(const std::string& reference)
    {
        const auto found = m_retained.find(reference);
        Require(found != m_retained.end(), "Voxel asset " + reference + " was not read by the bake check.");
        return std::move(found->second);
    }

private:
    const Voxel::AssetStore& m_source;
    mutable std::map<std::string, std::vector<std::byte>> m_retained;
};

std::string VoxelRebakeAdvice(const SceneDocument& document)
{
    return " Open the scene \"" + document.name + "\" in the Editor, bake its voxels again (Build > Bake Voxels), save it, and build again.";
}

// R1.4a: a scene that references a VX.5 bake packages it only when the Editor's bake check (EvaluateBakeStatus, on the same
// capture) reports it up to date. A missing, incomplete, stale, differently configured or corrupt bake refuses the build: the game
// would otherwise answer voxel queries with geometry the scene no longer has. Nothing is rebaked here. The manifest and every
// populated region are cooked unchanged as Resource entries under their own asset IDs; Uniform Inside regions have no asset.
// After the scene: scene cooking treats every earlier asset as a mesh input.
void CookVoxelBake(const Request& request, BuildAssets& build, const BuildProgress& progress)
{
    // A World has one bake over all its levels; what a level baked for itself is only used when it is a game of its own.
    if(!RequiresVoxelBake(request.document))
    {
        return;
    }

    progress.Report(.5f, "Checking the scene's voxel bake...");
    const std::string& manifestReference = request.document.voxelBake->manifestReference;
    const std::string advice = VoxelRebakeAdvice(request.document);
    const ProjectPaths paths(request.project);
    const VoxelScene::ProjectAssetStore projectStore(paths, request.registry, manifestReference);

    std::function<VoxelScene::BakeStatus(const Voxel::AssetStore&)> check;

    if(request.composite)
    {
        WorldVoxelBake::World world;
        world.project = ProjectFiles(request);
        world.document = build.savedWorld;

        for(std::size_t index = 0; index < request.locals.size(); ++index)
        {
            const LevelSource& local = request.locals[index];
            world.levels.push_back({local.document.name, local.relativePath, world.document->members[index].placement});
        }

        const Voxel::BakeSettings settings = VoxelScene::BakeSettingsFor(*world.document);
        auto plan = WorldVoxelBake::Plan(world, settings, std::size_t{1} << 20, nullptr);
        Require(plan.has_value(), "The World's voxel bake cannot be checked: " + (plan ? std::string{} : plan.error()) + advice);
        check = [settings, manifestReference, plan = std::move(*plan)](const Voxel::AssetStore& assets)
        {
            return VoxelScene::EvaluateBakeStatus(settings, manifestReference,
                [&plan](const std::atomic<bool>*) -> std::expected<Voxel::WorldPlan, std::string> { return plan; }, assets, nullptr);
        };
    }
    else
    {
        // The Editor's bake check, on the saved scene's capture.
        auto captured = VoxelScene::Capture(request.document, MakeDocumentVoxelAccess(request.document, build));
        Require(captured.has_value(), "The scene's voxel bake cannot be checked: " + (captured ? std::string{} : captured.error()) + advice);
        check = [scene = std::make_shared<const VoxelScene::CapturedScene>(std::move(*captured))](const Voxel::AssetStore& assets)
        {
            return VoxelScene::EvaluateBakeStatus(*scene, assets);
        };
    }

    RetainingVoxelStore store(projectStore);
    const VoxelScene::BakeStatus status = check(store);

    Require(status.state == VoxelScene::BakeState::UpToDate, "The scene's voxel bake " + manifestReference + " is " +
        VoxelScene::BakeStateToString(status.state) + ": " + status.detail + advice);

    // The manifest decoded and validated in the check; cook it, then each populated region once.
    Voxel::ManifestData manifest;
    std::vector<std::byte> manifestBytes = store.Take(manifestReference);
    Require(bool(Voxel::DecodeManifest(manifestBytes, manifest)), "The scene's voxel manifest no longer decodes." + advice);

    static_assert(VoxelScene::ArchivedAssetPayloadVersion == 1, "Non-scene archive payloads are written as version 1.");
    // M-14: the archive has no entry cap; the packaged game reads a voxel asset up to Voxel::AssetStore::MaximumAssetBytes.
    const std::uint64_t entryPayloadLimit = Voxel::AssetStore::MaximumAssetBytes;
    std::set<std::string> cooked;

    const auto cook = [&](const std::string& reference, std::vector<std::byte> bytes)
    {
        cooked.insert(reference);
        Require(bytes.size() <= entryPayloadLimit, "Voxel asset " + reference + " cannot be packaged: it is " + Mebibytes(bytes.size()) +
            ", and the game reads at most " + Mebibytes(entryPayloadLimit) + " per voxel asset. Use fewer bricks per region, then bake again.");
        build.Append({*AssetID::ParseReference(reference), EngineAssetPak::Type::Resource, VoxelScene::ArchivedAssetPayloadVersion, std::move(bytes)},
            "voxel " + reference);
        ++build.voxelEntries;
    };

    cook(manifestReference, std::move(manifestBytes));

    for(const Voxel::ManifestEntry& entry : manifest.entries)
    {
        // A region listed twice is one asset, cooked once.
        if(entry.kind == Voxel::RegionKind::Populated && !cooked.contains(entry.reference))
        {
            cook(entry.reference, store.Take(entry.reference));
        }
    }

    build.voxelContentHash = *status.contentHash;
    build.voxelManifest = manifestReference;
    build.voxelStatus = std::move(check);
    Log::Info("Build Game voxel bake: " + manifestReference + ", " + std::to_string(status.populated) + " populated and " +
        std::to_string(status.uniformInside) + " Uniform Inside regions, " + std::to_string(cooked.size()) + " archive entries.");
}

// Threads: a canonical lower-case UUID from a 128-bit hash, for the baked cells' mesh and object identities. The same input gives the
// same identity on every build, so a World's levels and its composite name the same cells.
std::string HashedUUID(std::string_view text)
{
    std::uint64_t a = 1469598103934665603ull;
    std::uint64_t b = 0x9E3779B97F4A7C15ull;

    for(const char c : text)
    {
        a = (a ^ static_cast<unsigned char>(c)) * 1099511628211ull;
        b = (b ^ static_cast<unsigned char>(c)) * 0xBF58476D1CE4E5B9ull;
        b ^= b >> 31;
    }

    char out[37] = {};
    std::snprintf(out, sizeof(out), "%08x-%04x-4%03x-%04x-%012llx", static_cast<unsigned>(a >> 32), static_cast<unsigned>((a >> 16) & 0xFFFF),
        static_cast<unsigned>(a & 0x0FFF), static_cast<unsigned>(0x8000 | ((b >> 48) & 0x3FFF)),
        static_cast<unsigned long long>(b & 0xFFFFFFFFFFFFull));
    return out;
}

// Threads (T5, design 10): every enabled Thread Set's cells are baked into cooked meshes, drawn by child objects of the set at its
// origin, so a packaged game generates nothing at load and shows exactly the Editor's cells (settled shapes included, through the
// shared Threads::BuildSetCells). The Thread Set component itself is not packaged. Runs before mesh cooking; the documents it
// changes are this build's copies.
void BakeThreadSets(Request& request, BuildAssets& build, const BuildProgress& progress)
{
    std::size_t cellCount = 0;
    const auto bake = [&](SceneDocument& document)
    {
        std::vector<SceneObjectDocument> cells;

        for(SceneObjectDocument& object : document.objects)
        {
            if(!object.threadSet)
            {
                continue;
            }

            const ThreadSetComponent component = std::move(*object.threadSet);
            object.threadSet.reset();
            std::string error;

            if(!component.enabled)
            {
                continue;
            }

            Require(Threads::ValidateThreadSetData(component.data, error), "Thread Set " + object.name + " cannot be packaged: " + error);
            progress.Report(.05f, "Baking the threads of " + object.name + "...");
            std::vector<std::string> materials;
            std::string unsettled;
            std::vector<Threads::CellMesh> meshes = Threads::BuildSetCells(component.data, request.project, materials, nullptr, &unsettled);

            if(!unsettled.empty())
            {
                Log::Warning("Build Game: Thread Set " + object.name + " is packaged unsettled (" + unsettled + ").");
            }

            for(std::size_t index = 0; index < meshes.size(); ++index)
            {
                Threads::CellMesh& mesh = meshes[index];
                // The mesh identity follows its exact bytes, so identical cells (or an unchanged rebuild) share one entry.
                std::string content(reinterpret_cast<const char*>(mesh.vertices.data()), mesh.vertices.size() * sizeof(Vertex));
                content.append(reinterpret_cast<const char*>(mesh.indices.data()), mesh.indices.size() * sizeof(std::uint32_t));

                for(const MeshMaterialSlot& slot : mesh.metadata.materialSlots)
                {
                    content += slot.id + '\n';
                }

                // Foliage wind: the cell's span stream and spans are part of what it is.
                content.append(reinterpret_cast<const char*>(mesh.windStream.data()), mesh.windStream.size() * sizeof(std::uint32_t));

                for(const Threads::WindSpan& span : mesh.windSpans)
                {
                    float record[Threads::WindSpanFloats] = {};
                    Threads::PackWindSpan(span, record);
                    content.append(reinterpret_cast<const char*>(record), sizeof(record));
                }

                const AssetID meshID = *AssetID::Parse(HashedUUID("thread-cell-mesh:" + content));
                SceneObjectDocument cell;
                cell.id = HashedUUID("thread-cell-object:" + object.id + ":" + std::to_string(index));
                cell.name = object.name + " (threads " + std::to_string(index + 1) + ")";
                cell.parentID = object.id;
                cell.meshReference = meshID.ToReference();
                cell.materialReference = "builtin:default";

                for(std::size_t slot = 0; slot < mesh.materials.size() && slot < mesh.metadata.materialSlots.size(); ++slot)
                {
                    const std::string& material = materials[mesh.materials[slot]];

                    if(!material.empty())
                    {
                        cell.materialSlotBindings[mesh.metadata.materialSlots[slot].id] = material;
                    }
                }

                if(build.bakedThreadMeshes.insert(meshID.ToString()).second)
                {
                    ImportedMesh geometry;
                    geometry.vertices = std::move(mesh.vertices);
                    geometry.indices = std::move(mesh.indices);
                    geometry.metadata = mesh.metadata;
                    geometry.boundsMin = mesh.boundsMin;
                    geometry.boundsMax = mesh.boundsMax;
                    Threads::AttachCellWind(mesh, geometry);
                    auto encoded = CookedMesh::Encode(geometry, CookedMesh::Policy{});
                    Require(encoded.status == CookedMesh::Status::Success,
                        "A Thread Set cell of " + object.name + " cannot be packaged: " + std::string(encoded.message));
                    build.Append({meshID, EngineAssetPak::Type::Mesh, 1, std::move(encoded.payload)});
                }

                cells.push_back(std::move(cell));
            }
        }

        cellCount += cells.size();
        document.objects.insert(document.objects.end(), std::make_move_iterator(cells.begin()), std::make_move_iterator(cells.end()));
    };

    bake(request.document);

    for(LevelSource& local : request.locals)
    {
        bake(local.document);
    }

    if(request.composite)
    {
        bake(*request.composite);
    }

    if(cellCount > 0)
    {
        Log::Info("Build Game: baked " + std::to_string(build.bakedThreadMeshes.size()) + " Thread Set cell meshes.");
    }
}

// UV tiling per mesh and object (decisions U1-U3, Josh 2026-12-24): an object whose effective UV transform is not the identity
// (its Inspector override, its mesh's slot default, an engine primitive's real size) draws a cooked copy of its mesh with the
// transform baked into its texture coordinates, levels of detail included: the editor's derived copies (SurfaceUVPresenter),
// resolved from the documents (SurfaceUV::ResolveDocumentObject). Objects with the same mesh and the same bake share one copy.
// The Surface UV component itself is not packaged. Runs before mesh cooking; the documents it changes are this build's copies.
void BakeSurfaceUV(Request& request, BuildAssets& build, const BuildProgress& progress)
{
    const ProjectPaths paths(request.project);
    const CookedMesh::Policy meshPolicy;
    std::map<std::string, std::shared_ptr<const ImportedMesh>> bases;
    std::map<std::string, UVTransform> legacies;
    std::size_t tiledObjects = 0;

    const SurfaceUV::LegacyLookup legacy = [&](const std::string& reference) -> UVTransform
    {
        const auto id = AssetID::ParseReference(reference);

        if(!id)
        {
            return {};
        }

        const auto [found, inserted] = legacies.try_emplace(id->ToString(), UVTransform{});

        if(!inserted)
        {
            return found->second;
        }

        try
        {
            const auto* record = request.registry.Find(*id);
            const auto resolved = ProjectAssetResolver::Resolve(paths, request.registry, *id);

            if(record && record->type == AssetType::Material && resolved.status == AssetAvailability::Available)
            {
                std::ifstream stream(resolved.resolvedPath, std::ios::binary);
                const std::string source((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
                const MaterialAssetData material = CookedSurface::ReadSourceMaterial(source, RecordName(*record));
                found->second.tiling = material.legacyUvTiling;
                found->second.offset = material.legacyUvOffset;

                if(!SurfaceUV::IsValid(found->second))
                {
                    found->second = {};
                }
            }
        }
        catch(const std::exception&)
        {
            // The surface cook reports a material that cannot be read; here it only means no legacy tiling.
        }

        return found->second;
    };

    const auto bake = [&](SceneDocument& document)
    {
        for(SceneObjectDocument& object : document.objects)
        {
            const auto baseID = AssetID::ParseReference(object.meshReference);
            const AssetRecord* record = baseID ? request.registry.Find(*baseID) : nullptr;
            record = record && record->type == AssetType::Mesh ? record : nullptr;

            if(!record || !SurfaceUV::MayNeedCopy(object, record))
            {
                object.surfaceUV.reset();
                continue;
            }

            auto& base = bases[baseID->ToString()];

            if(!base)
            {
                const auto resolved = ProjectAssetResolver::Resolve(paths, request.registry, *baseID);
                Require(resolved.status == AssetAvailability::Available,
                    "Referenced mesh " + RecordName(*record) + " is missing or invalid; restore it or remove it from the scene.");
                progress.Report(.05f, "Baking the UV tiling of " + RecordName(*record) + "...");

                try
                {
                    base = std::make_shared<const ImportedMesh>(ModelImporter::LoadFlattened(resolved.resolvedPath,
                        MeshUVOrientation::FlipV, meshPolicy.maxDecodedBytes, record->meshImportUnits));
                }
                catch(const std::exception& exception)
                {
                    throw std::runtime_error("Mesh " + RecordName(*record) + " cannot be packaged: " + exception.what());
                }
            }

            const SurfaceUV::BakeSpec spec = SurfaceUV::ResolveDocumentObject(document, object, record, *base, legacy);
            object.surfaceUV.reset();

            if(spec.Empty())
            {
                continue;
            }

            const AssetID copyID = *AssetID::Parse(HashedUUID("surface-uv-mesh:" + baseID->ToString() + "\n" + spec.Key()));
            const std::string copyText = copyID.ToString();

            if(!build.bakedSurfaceMeshes.contains(copyText))
            {
                auto geometry = std::make_shared<ImportedMesh>(*base);
                std::string error;
                Require(SurfaceUV::Bake(*geometry, spec, &error),
                    "The UV tiling of " + object.name + " cannot be packaged: " + error);
                auto encoded = CookedMesh::Encode(*geometry, meshPolicy);
                Require(encoded.status == CookedMesh::Status::Success,
                    "The UV tiled copy of mesh " + RecordName(*record) + " cannot be packaged: " + std::string(encoded.message));
                build.Append({copyID, EngineAssetPak::Type::Mesh, 1, std::move(encoded.payload)});
                build.bakedSurfaceMeshes.emplace(copyText, std::move(geometry));
            }

            object.meshReference = copyID.ToReference();
            ++tiledObjects;
        }
    };

    bake(request.document);

    for(LevelSource& local : request.locals)
    {
        bake(local.document);
    }

    if(request.composite)
    {
        bake(*request.composite);
    }

    if(tiledObjects > 0)
    {
        Log::Info("Build Game: " + std::to_string(tiledObjects) + " objects draw " + std::to_string(build.bakedSurfaceMeshes.size()) +
            " UV tiled mesh copies.");
    }
}

// UV tiling: a mesh's texture coordinates and indices for the opacity micromap keys (as the mesh cook keeps them).
std::shared_ptr<const BuildAssets::MicromapMesh> MicromapMeshFrom(const ImportedMesh& geometry)
{
    const auto copy = [](const auto& source, BuildAssets::MicromapMesh& target)
    {
        target.vertexCount = static_cast<std::uint32_t>(source.vertices.size());
        target.uvs.reserve(source.vertices.size() * 2);

        for (const Vertex& vertex : source.vertices)
        {
            target.uvs.push_back(vertex.uv[0]);
            target.uvs.push_back(vertex.uv[1]);
        }

        target.indices = source.indices;
    };

    auto micromaps = std::make_shared<BuildAssets::MicromapMesh>();
    copy(geometry, *micromaps);
    micromaps->metadata = geometry.metadata;

    for (const ImportedMeshLevel& level : geometry.coarserLevels)
    {
        BuildAssets::MicromapMesh& target = micromaps->coarserLevels.emplace_back();
        copy(level, target);
        target.metadata.submeshes = level.submeshes;
    }

    return micromaps;
}

// M6 (opacity micromap pruning): before the mesh cook, which meshes have masked use and which opacity textures those
// materials read, from the source materials (the surface cook reads the same files later and reports any that fail; here a
// material that cannot be read only means no micromap key for it). Over-inclusion is harmless: the keys are formed from the
// cooked materials and slot bindings in CookOpacityMicromaps.
void CollectMicromapUse(const Request& request, BuildAssets& build)
{
    std::map<std::string, bool> masked;
    const ProjectPaths paths(request.project);

    const auto isMasked = [&](const std::string& reference)
    {
        const auto id = AssetID::ParseReference(reference);

        if(reference.empty() || reference == "builtin:default" || !id)
        {
            return false;
        }

        const auto [found, inserted] = masked.try_emplace(id->ToString(), false);

        if(!inserted)
        {
            return found->second;
        }

        try
        {
            const auto* record = request.registry.Find(*id);
            const auto resolved = ProjectAssetResolver::Resolve(paths, request.registry, *id);

            if(!record || record->type != AssetType::Material || resolved.status != AssetAvailability::Available)
            {
                return false;
            }

            std::ifstream stream(resolved.resolvedPath, std::ios::binary);
            const std::string source((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
            const MaterialAssetData material = CookedSurface::ReadSourceMaterial(source, RecordName(*record));

            if(material.opacityMode == MaterialOpacityMode::Masked)
            {
                found->second = true;

                if(const auto texture = MaterialOpacityTexture(material))
                {
                    if(const auto textureID = AssetID::ParseReference(*texture))
                    {
                        build.micromapTextureIDs.insert(textureID->ToString());
                    }
                }
            }
        }
        catch(const std::exception&)
        {
        }

        return found->second;
    };

    for(const auto& object : request.Content().objects)
    {
        if(object.meshReference.empty())
        {
            continue;
        }

        bool any = isMasked(object.materialReference);

        for(const auto& [slot, reference] : object.materialSlotBindings)
        {
            any = isMasked(reference) || any;
        }

        if(any)
        {
            if(const auto meshID = AssetID::ParseReference(object.meshReference))
            {
                build.micromapMeshIDs.insert(meshID->ToString());
            }
        }
    }
}

// M6: a cooked surface asset on its way to the archive. A masked material's cooked values, and the mip 0 of each opacity
// texture CollectMicromapUse found, as the game will publish them.
void NoteMicromapSurface(const CookedSurface::Asset& asset, BuildAssets& build)
{
    const std::string id = asset.id.ToString();

    try
    {
        if(asset.type == EngineAssetPak::Type::Material)
        {
            const CookedSurface::Material material = CookedSurface::DecodeMaterial(asset.bytes);

            if(material.parameters.opacityMode == MaterialOpacityMode::Masked)
            {
                BuildAssets::MicromapMaterial& entry = build.micromapMaterials[id];
                entry.opacityCutoff = material.parameters.opacityCutoff;
                entry.geometryOpacity = material.parameters.geometryOpacity;
                const auto texture = MaterialOpacityTexture(material.parameters);
                const auto textureID = texture ? AssetID::ParseReference(*texture) : std::nullopt;
                entry.texture = textureID ? textureID->ToString() : std::string();
                entry.uvTransformed = material.parameters.legacyUvTiling != std::array<float, 2>{1.0f, 1.0f} ||
                    material.parameters.legacyUvOffset != std::array<float, 2>{0.0f, 0.0f};
            }
        }
        else if(build.micromapTextureIDs.contains(id))
        {
            const PreparedProjectTexture texture = CookedSurface::DecodeTexture(asset.bytes, asset.id, asset.generation,
                ProjectTextureInterpretation::Opacity);
            const PreparedProjectTexture::Subresource& mip = texture.subresources.at(0);

            if(mip.rowPitch > 0 && mip.slicePitch % mip.rowPitch == 0 && mip.offset + mip.slicePitch <= texture.pixels.size())
            {
                BuildAssets::MicromapTexture& entry = build.micromapTextures[id];
                entry.format = static_cast<std::uint32_t>(texture.resourceFormat);
                entry.width = texture.width;
                entry.height = texture.height;
                entry.mipLevels = static_cast<std::uint32_t>(texture.subresources.size());
                entry.rowPitch = mip.rowPitch;
                entry.rows = static_cast<std::uint32_t>(mip.slicePitch / mip.rowPitch);
                entry.mip0.assign(texture.pixels.begin() + static_cast<std::ptrdiff_t>(mip.offset),
                    texture.pixels.begin() + static_cast<std::ptrdiff_t>(mip.offset + mip.slicePitch));
            }
        }
    }
    catch(const std::exception&)
    {
        // No key for its users: their cache files are not shipped, and they keep the exact alpha test.
    }
}

// What a World's author should know before shipping it. Nothing here stops the game from working.
void CheckLevels(const Request& request)
{
    const LevelFiles::Project project = ProjectFiles(request);
    std::string missing, outdated;
    std::unordered_set<std::string> named;
    const auto collect = [&named](const SceneDocument& document)
    {
        const CompositeWorldSource::Summary summary = CompositeWorldSource{document}.Summarize();
        named.insert(summary.crossingLevels.begin(), summary.crossingLevels.end());
    };
    collect(request.document);

    for(const LevelSource& local : request.locals)
    {
        collect(local.document);
    }

    for(std::size_t index = 0; index < request.locals.size(); ++index)
    {
        const LevelSource& local = request.locals[index];
        const LevelStreamingSettings& streaming = request.document.members[index].streaming;

        if(streaming.alwaysLoaded)
        {
            continue;
        }

        if(std::ranges::any_of(local.document.objects, [](const SceneObjectDocument& object) { return object.camera && object.camera->main; }))
        {
            Log::Warning("Build Game: the Main Camera is in the Local Level '" + local.document.name + "', and is gone when that level unloads. "
                "Keep the camera and the player in the World itself.");
        }

        if(streaming.proxy.inputHash.empty())
        {
            missing += (missing.empty() ? "'" : ", '") + local.document.name + "'";
            continue;
        }

        const auto current = LevelProxyBake::InputHash(project, {local.id.ToString(), local.document.name, local.relativePath, streaming,
            request.document.levelStreaming.byDistance && !named.contains(local.id.ToString())});

        if(!current || *current != streaming.proxy.inputHash)
        {
            outdated += (outdated.empty() ? "'" : ", '") + local.document.name + "'";
        }
    }

    if(!missing.empty())
    {
        Log::Warning("Build Game: these Local Levels have no distant stand-in and are not seen while unloaded: " + missing + ".");
    }

    if(!outdated.empty())
    {
        Log::Warning("Build Game: these Local Levels changed after their distant stand-in was baked: " + outdated + ". Bake them again in the "
            "World window.");
    }
}

void CookMeshAssets(const Request& request, BuildAssets& build, const BuildProgress& progress)
{
    std::set<std::string> meshIDs;

    for (const LevelProxyAsset& standIn : LevelStandIns(request))
    {
        const auto assetID = AssetID::ParseReference(standIn.mesh);
        Require(bool(assetID), "A Local Level's distant stand-in names no registered mesh.");
        meshIDs.insert(assetID->ToString());
    }

    for (const auto& object : request.Content().objects)
    {
        const std::string meshIDText = object.meshReference.substr(
            (std::min)(object.meshReference.size(), std::string_view("asset:").size()));

        if (!object.meshReference.empty() && !build.bakedThreadMeshes.contains(meshIDText) &&
            !build.bakedSurfaceMeshes.contains(meshIDText))
        {
            auto assetID = AssetID::ParseReference(object.meshReference);
            Require(bool(assetID),
                "Only registered mesh assets can be packaged; procedural/builtin mesh references are unsupported.");
            meshIDs.insert(assetID->ToString());
        }
    }

    CollectMicromapUse(request, build);

    // Meshes the voxel bake check needs: those of participating objects, when the scene references a bake.
    std::set<std::string> voxelMeshIDs;

    if(!request.composite && RequiresVoxelBake(request.document))
    {
        for(const auto& object : request.Content().objects)
        {
            if(!object.meshReference.empty() && VoxelScene::ResolveParticipation(object).participates)
            {
                voxelMeshIDs.insert(AssetID::ParseReference(object.meshReference)->ToString());
            }
        }
    }

    // What the game's Mesh and Convex Hull colliders ask for, by mesh: the collider type and its level of detail.
    std::map<std::string, std::set<std::pair<Physics::ColliderType, std::int32_t>>> collisionUses;

    for (const auto& object : request.Content().objects)
    {
        if (object.physics && Physics::UsesCollisionGeometry(object.physics->colliderType))
        {
            if (const auto assetID = AssetID::ParseReference(object.meshReference))
            {
                const bool hull = object.physics->colliderType == Physics::ColliderType::ConvexHull;
                collisionUses[assetID->ToString()].emplace(object.physics->colliderType, hull ? 0 : object.physics->collisionLevel);
            }
        }
    }

    const CookedMesh::Policy meshPolicy;
    const std::string meshBudget = "A cooked mesh holds at most " + Mebibytes(meshPolicy.maxDecodedBytes) + " of geometry (" +
        Mebibytes(meshPolicy.maxPayloadBytes) + " per payload): split it into smaller meshes in your modelling tool, then build again.";

    // M-14 (decision C6): registry and path checks here; each mesh then cooks as a JobPool job and the results are appended
    // in AssetID order from this thread (the archive does not depend on job timing). A job copies the Editor's prepared mesh
    // (Cache/Meshes, written by mesh preparation or an earlier build) when its entry decodes in full under the cook policy,
    // and otherwise imports the source and writes that entry. Both give the same bytes: the entry is CookedMesh::Encode of the
    // same import (flattened, V flipped, the record's units, the same importer revision), keyed by the source's digest.
    struct MeshItem
    {
        AssetID id;
        std::string name, source;
        fs::path path;
        HANDLE pinned = INVALID_HANDLE_VALUE;
        MeshImportUnits units;
        bool keepGeometry = false;
        bool voxel = false;
        bool micromaps = false;
        std::uint64_t estimate = 0;
        std::set<std::pair<Physics::ColliderType, std::int32_t>> collisions;
    };
    struct CookedMeshItem
    {
        CookedSurface::Asset asset;
        // The decoded geometry, kept only for a voxel participant: the same import the Editor's scene catalog performs, so the
        // bake check sees the Editor's triangles.
        std::shared_ptr<const ImportedMesh> geometry;
        // M6: the texture coordinates and indices of a mesh with masked use (opacity micromap keys).
        std::shared_ptr<const BuildAssets::MicromapMesh> micromaps;
        std::vector<std::pair<AssetID, std::vector<std::byte>>> collisions;
        std::vector<std::string> collisionErrors;
        bool cacheHit = false;
    };

    JobPool::Pool& pool = JobPool::Pool::Shared();
    const fs::path projectRoot = ProjectPaths(request.project).GetRoot();
    std::vector<MeshItem> items;

    // Level by level in the archive, so that loading one reads mostly in order. What several levels use comes with the first of them.
    std::vector<std::string> ordered;
    {
        std::set<std::string> remaining = meshIDs;

        for (const SceneDocument* document : LevelDocuments(request))
        {
            std::set<std::string> own;

            for (const auto& object : document->objects)
            {
                if (const auto assetID = AssetID::ParseReference(object.meshReference); assetID && remaining.erase(assetID->ToString()))
                {
                    own.insert(assetID->ToString());
                }
            }

            ordered.insert(ordered.end(), own.begin(), own.end());
        }

        ordered.insert(ordered.end(), remaining.begin(), remaining.end());
    }

    for (const auto& meshIDText : ordered)
    {
        const auto assetID = *AssetID::Parse(meshIDText);
        const auto* assetRecord = request.registry.Find(assetID);
        const auto resolvedAsset = ProjectAssetResolver::Resolve(
            ProjectPaths(request.project), request.registry, assetID);
        Require(assetRecord && assetRecord->type == AssetType::Mesh &&
            resolvedAsset.status == AssetAvailability::Available,
            "Referenced mesh " + (assetRecord ? RecordName(*assetRecord) : meshIDText) + " is missing or invalid; restore it or remove it from the scene.");
        // M-14 (decision C5): no source size check here; the decoded-geometry budget below is the real guard.
        const std::uint64_t sourceBytes = fs::file_size(resolvedAsset.resolvedPath);
        build.sourcePins.push_back(std::make_unique<Pin>(resolvedAsset.resolvedPath));
        // Import peak, as mesh preparation estimates it (12 bytes per source byte plus 8 MiB), within the pool's budget.
        const bool voxel = voxelMeshIDs.contains(meshIDText);
        const bool micromaps = build.micromapMeshIDs.contains(meshIDText);
        const auto collisions = collisionUses.find(meshIDText);
        const bool collides = collisions != collisionUses.end();
        items.push_back({assetID, RecordName(*assetRecord), " (" + Mebibytes(sourceBytes) + " source)", resolvedAsset.resolvedPath,
            build.sourcePins.back()->handle, assetRecord->meshImportUnits, voxel || micromaps || collides, voxel,
            micromaps, (std::min)(sourceBytes * 12 + 8ull * 1024 * 1024, pool.MemoryBudget()),
            collides ? collisions->second : decltype(MeshItem::collisions){}});
    }

    const auto cook = [&](std::size_t index, const JobPool::Context&)
    {
        const MeshItem& item = items[index];
        CookedMeshItem result{{item.id, EngineAssetPak::Type::Mesh, 1, {}}};
        const std::string digest = SourceDigestMemo::Digest(item.path, item.pinned,
            request.settings.checkEveryFile ? SourceDigestMemo::Reuse::None : SourceDigestMemo::Reuse::Saved);
        const bool useCache = ProjectMeshDiskCache::Enabled() && !digest.empty();
        const fs::path entry = useCache ? ProjectMeshDiskCache::EntryPath(projectRoot, digest, ModelImporter::kImportRevision,
            MeshUVOrientation::FlipV, item.units, ModelImporter::LevelFilesDigest(item.path)) : fs::path();

        if (useCache)
        {
            std::error_code error;
            const std::uint64_t bytes = fs::file_size(entry, error);

            if (!error && bytes > 0 && bytes <= meshPolicy.maxPayloadBytes)
            {
                std::vector<std::byte> payload(static_cast<std::size_t>(bytes));
                std::ifstream file(entry, std::ios::binary);

                if (file.read(reinterpret_cast<char*>(payload.data()), static_cast<std::streamsize>(payload.size())))
                {
                    auto decoded = CookedMesh::Decode(payload, meshPolicy);

                    if (decoded.status == CookedMesh::Status::Success && decoded.geometry)
                    {
                        result.asset.bytes = std::move(payload);
                        result.geometry = item.keepGeometry ? decoded.geometry : nullptr;
                        result.cacheHit = true;
                    }
                }
            }
        }

        if (!result.cacheHit)
        {
            ImportedMesh geometry;

            try
            {
                geometry = ModelImporter::LoadFlattened(item.path, MeshUVOrientation::FlipV, meshPolicy.maxDecodedBytes, item.units);
            }
            catch (const std::exception& exception)
            {
                throw std::runtime_error("Mesh " + item.name + item.source + " cannot be packaged: " + exception.what() +
                    " If it is too large: " + meshBudget);
            }

            auto encodedMesh = CookedMesh::Encode(geometry, meshPolicy);
            const std::uint64_t geometryBytes = geometry.vertices.size() * sizeof(Vertex) + geometry.indices.size() * sizeof(std::uint32_t);
            Require(encodedMesh.status == CookedMesh::Status::Success, "Mesh " + item.name + item.source + " cannot be packaged: " +
                std::string(encodedMesh.message) + " Its geometry is " + Mebibytes(geometryBytes) + " (" + std::to_string(geometry.vertices.size()) +
                " vertices, " + std::to_string(geometry.indices.size() / 3) + " triangles). " + meshBudget);
            result.asset.bytes = std::move(encodedMesh.payload);

            if (useCache)
            {
                // A failed write only costs a later import.
                ProjectMeshDiskCache::WriteEncoded(entry, result.asset.bytes);
            }

            if (item.keepGeometry)
            {
                result.geometry = std::make_shared<const ImportedMesh>(std::move(geometry));
            }
        }

        if (item.micromaps && result.geometry)
        {
            const auto copy = [](const auto& source, BuildAssets::MicromapMesh& target)
            {
                target.vertexCount = static_cast<std::uint32_t>(source.vertices.size());
                target.uvs.reserve(source.vertices.size() * 2);

                for (const Vertex& vertex : source.vertices)
                {
                    target.uvs.push_back(vertex.uv[0]);
                    target.uvs.push_back(vertex.uv[1]);
                }

                target.indices = source.indices;
            };

            auto micromaps = std::make_shared<BuildAssets::MicromapMesh>();
            copy(*result.geometry, *micromaps);
            micromaps->metadata = result.geometry->metadata;

            for (const ImportedMeshLevel& level : result.geometry->coarserLevels)
            {
                BuildAssets::MicromapMesh& target = micromaps->coarserLevels.emplace_back();
                copy(level, target);
                target.metadata.submeshes = level.submeshes;
            }

            result.micromaps = std::move(micromaps);
        }

        // Through the Editor's cache: what Play already cooked is only read here.
        for (const auto& [type, level] : item.collisions)
        {
            const MeshCollisionLibrary::Cooked cooked =
                MeshCollisionLibrary::Prepare(*result.geometry, type, level, projectRoot / "Cache" / "Collision");

            if (cooked.geometry)
            {
                result.collisions.emplace_back(PackagedCollision::ID(item.id, type, level), cooked.geometry->Payload());
            }
            else
            {
                // The collider is left out in Play too; the game says so for each object.
                result.collisionErrors.push_back(cooked.error);
            }
        }

        if (!item.voxel)
        {
            result.geometry.reset();
        }

        if (CookOnPool())
        {
            result.asset.encoded = EngineAssetPak::Encode(result.asset.bytes, build.writeOptions);
        }

        return result;
    };

    std::size_t cacheHits = 0;
    progress.Report(.1f, "Cooking " + std::to_string(items.size()) + " meshes...");
    const auto append = [&](std::size_t index, CookedMeshItem&& cooked)
    {
        cacheHits += cooked.cacheHit;
        build.Append(std::move(cooked.asset), items[index].name + items[index].source);

        if (cooked.geometry)
        {
            build.voxelMeshes[items[index].id.ToString()] = std::move(cooked.geometry);
        }

        std::ranges::move(cooked.collisions, std::back_inserter(build.collisions));

        for (const std::string& error : cooked.collisionErrors)
        {
            Log::Warning("Build Game: mesh " + items[index].name + " has no collision: " + error);
        }

        if (cooked.micromaps)
        {
            build.micromapMeshes[items[index].id.ToString()] = std::move(cooked.micromaps);
        }
    };

    if (CookOnPool())
    {
        JobPool::RunOrdered<CookedMeshItem>(pool, JobPool::Priority::Load, items.size(), 1024ull * 1024 * 1024,
            [&](std::size_t index) { return items[index].estimate; }, cook, append);
    }
    else
    {
        for (std::size_t index = 0; index < items.size(); ++index)
        {
            append(index, cook(index, JobPool::Context{}));
        }
    }
    Log::Info("Build Game meshes: " + std::to_string(items.size()) + " cooked, " + std::to_string(cacheHits) +
        " from the project's mesh cache, " + std::to_string(items.size() - cacheHits) + " imported.");

    // UV tiling: the cooked copies (already in the archive) give the same inputs as a cooked mesh from their baked geometry.
    for (const auto& [copyID, geometry] : build.bakedSurfaceMeshes)
    {
        if (voxelMeshIDs.contains(copyID))
        {
            build.voxelMeshes[copyID] = geometry;
        }

        if (build.micromapMeshIDs.contains(copyID))
        {
            build.micromapMeshes[copyID] = MicromapMeshFrom(*geometry);
        }

        if (const auto uses = collisionUses.find(copyID); uses != collisionUses.end())
        {
            for (const auto& [type, level] : uses->second)
            {
                const MeshCollisionLibrary::Cooked cooked = MeshCollisionLibrary::Prepare(*geometry, type, level,
                    projectRoot / "Cache" / "Collision");

                if (cooked.geometry)
                {
                    build.collisions.emplace_back(PackagedCollision::ID(*AssetID::Parse(copyID), type, level), cooked.geometry->Payload());
                }
                else
                {
                    Log::Warning("Build Game: a UV tiled mesh copy has no collision: " + cooked.error);
                }
            }
        }
    }
}

void AppendMeshCollisions(BuildAssets& build)
{
    std::uint64_t bytes = 0;

    for (auto& [id, payload] : build.collisions)
    {
        bytes += payload.size();
        build.Append({id, EngineAssetPak::Type::Resource, PackagedCollision::PayloadVersion, std::move(payload)}, "mesh collision");
    }

    if (!build.collisions.empty())
    {
        Log::Info("Build Game collision: " + std::to_string(build.collisions.size()) + " meshes and hulls, " + Mebibytes(bytes) + ".");
    }

    build.collisions.clear();
}

// ECS phase 9 (9g-4): the scene payloads, cooked v2 (CookedLevel). A standalone scene is one Local payload under its identity; a
// World build is the World's payload (with the level list) plus one per Local Level under its asset ID (F2). Every HDRI a level's
// own sky uses is cooked once, so each payload's environment binding is valid; the packaged World renders the World's (A1).
// Material and texture dependencies come from each payload's decoded metadata, merged by asset ID.
// Atmosphere A5: whether any cooked document has a Weather block (Local Levels of a World included).
bool RequestHasWeather(const Request& request)
{
    if (request.document.weather)
    {
        return true;
    }

    return std::any_of(request.locals.begin(), request.locals.end(), [](const LevelSource& local)
    {
        return local.document.weather.has_value();
    });
}

// Atmosphere A5: a packaged game has no development assets, so the built-in profiles a cooked Weather block names travel inside
// the block (EmbedBuiltinProfiles). Documents without weather are cooked as they are (no copy).
const SceneDocument& WithEmbeddedWeatherProfiles(const SceneDocument& document, const Weather::ProfileLibrary& library,
    std::deque<SceneDocument>& copies)
{
    if (!document.weather)
    {
        return document;
    }

    SceneDocument& cooked = copies.emplace_back(document);
    std::string error;
    const bool embedded = Weather::EmbedBuiltinProfiles(*cooked.weather, library, &error);
    Require(embedded, "Scene '" + document.name + "' weather: " + error);
    return cooked;
}

std::vector<std::byte> ReadPinned(const Pin& pin, const fs::path& path, std::size_t limit, const std::string& what);

// Atmosphere A5: the planet and climate bakes the runtime's assets hold, for a game with weather (fixed-ID Resource entries).
// The Editor's own assets (the shader root's parent): the packaged runtime's folder has no development assets.
fs::path EditorAssetsDirectory(const Request& request)
{
    return request.shaderRoot.parent_path();
}

// Simulated weather needs a while to settle before its first state. The build does that once, or takes it from the project's cache
// where the Editor has left it, and the game starts from there.
std::vector<std::byte> CookWeatherStart(const Request& request, const BuildProgress& progress)
{
    Weather::SimulatedOptions options;
    options.provisionalStart = false;
    const Weather::FileReader files = Weather::DirectoryFiles(EditorAssetsDirectory(request));
    const std::string key = Weather::SimulatedSource::StartCacheKey(*request.document.weather, options, files);

    if (key.empty())
    {
        return {};
    }

    const fs::path directory = ProjectPaths(request.project).GetRoot() / "Cache" / "Weather";
    const fs::path path = directory / (key + ".ewstart");

    if (!fs::is_regular_file(path))
    {
        progress.Report(.53f, "Letting the World's weather settle...");
        Weather::SimulatedSource source(*request.document.weather, nullptr, std::make_shared<Weather::SceneSun>(), options);
        source.SetFiles(files);
        source.SetStartCache(directory);
        auto library = std::make_shared<Weather::ProfileLibrary>();
        Weather::LoadProfileLibrary(EditorAssetsDirectory(request), *library);
        source.SetLibrary(std::move(library));
        source.Produce(0.0);
    }

    if (!fs::is_regular_file(path))
    {
        return {};
    }

    Pin pin(path);
    return ReadPinned(pin, path, PackagedWeather::MaximumBytes, "the weather start");
}

void CookWeatherData(const Request& request, BuildAssets& build, const BuildProgress& progress)
{
    if (!RequestHasWeather(request))
    {
        return;
    }

    for (const PackagedWeather::File& file : PackagedWeather::Files)
    {
        const fs::path source = EditorAssetsDirectory(request) / fs::u8path(std::string(file.relativePath));

        if (!fs::is_regular_file(source))
        {
            continue;
        }

        const AssetID id = PackagedWeather::ID(file);
        Require(!build.Contains(id), "Asset " + id.ToString() + " collides with a reserved packaged weather identity.");
        Pin pin(source);
        auto bytes = ReadPinned(pin, source, PackagedWeather::MaximumBytes, "the weather file " + std::string(file.relativePath));
        build.Append({id, EngineAssetPak::Type::Resource, PackagedWeather::PayloadVersion, std::move(bytes)},
            "weather " + std::string(file.relativePath));
    }

    if (request.document.weather && request.document.weather->mode == WeatherMode::Simulated)
    {
        std::vector<std::byte> start = CookWeatherStart(request, progress);

        if (start.empty())
        {
            Log::Warning("Build Game: the World's weather could not be started in advance; the game settles it while it runs.");
        }
        else
        {
            build.Append({PackagedWeather::ID(PackagedWeather::Files.back()), EngineAssetPak::Type::Resource, PackagedWeather::PayloadVersion,
                std::move(start)}, "weather start");
        }
    }
}

// Custom sky SK-1 (2026-12-26): the surface and glow textures the cooked scenes' Directional Lights name, their project files'
// bytes unchanged under PackagedBootstrap::CelestialTextureID. A missing or unreadable file is left out with a warning: the game then
// draws the plain disk (or the glow without its texture), as the Editor does.
void CookCelestialTextures(const Request& request, BuildAssets& build)
{
    std::set<std::string> paths;
    const auto collect = [&paths](const SceneDocument& document)
    {
        for (const SceneObjectDocument& object : document.objects)
        {
            if (object.light && object.light->type == LightType::Directional)
            {
                for (const std::string* path : {&object.light->surfaceTexture, &object.light->glowTexture})
                {
                    if (!path->empty())
                    {
                        paths.insert(*path);
                    }
                }
            }
        }
    };
    collect(request.document);

    for (const LevelSource& local : request.locals)
    {
        collect(local.document);
    }

    const fs::path root = ProjectPaths(request.project).GetRoot();

    for (const std::string& path : paths)
    {
        const AssetID id = PackagedBootstrap::CelestialTextureID(path);

        if (build.Contains(id))
        {
            continue;
        }

        const fs::path source = root / fs::u8path(path);

        try
        {
            Require(fs::is_regular_file(source), "the file does not exist");
            Pin pin(source);
            auto bytes = ReadPinned(pin, source, PackagedBootstrap::MaximumCelestialTextureBytes, "the celestial texture " + path);
            build.Append({id, EngineAssetPak::Type::Resource, PackagedBootstrap::CelestialTexturePayloadVersion, std::move(bytes)},
                "celestial texture " + path);
        }
        catch (const std::exception& exception)
        {
            Log::Warning("Build Game: the celestial texture " + path + " was not packaged (" + exception.what() +
                "); the game draws the plain disk.");
        }
    }
}

void CookSceneAssets(const Request& request, const AssetID& sceneAssetID,
    BuildAssets& build, const BuildProgress& progress)
{
    progress.Report(.35f, "Cooking scene metadata, materials and textures...");
    // Atmosphere A5: the built-in weather profiles (the runtime's assets) for documents with weather.
    Weather::ProfileLibrary weatherLibrary;

    if (RequestHasWeather(request))
    {
        std::string error;
        const bool loaded = Weather::LoadProfileLibrary(EditorAssetsDirectory(request), weatherLibrary, &error);
        Require(loaded, "The built-in weather profiles could not be loaded: " + error);
    }

    std::deque<SceneDocument> weatherCopies;
    // M-14: the meshes' payloads are already in the archive; the scene cook reads only their metadata.
    std::vector<CookedScene::MeshInput> meshInputs;
    for (const auto& [id, mesh] : build.meshes)
    {
        meshInputs.push_back({*AssetID::Parse(id), mesh.generation, {}, mesh.metadata});
    }

    auto& environments = build.environments;
    const auto environmentFor = [&](const SceneDocument& document) -> std::optional<CookedScene::EnvironmentInput>
    {
        // Physical sky S0: only an Hdri sky reads an HDRI asset. A physical (or neutral) sky has nothing to cook, pin or validate
        // beyond its settings block, which the scene payload carries.
        if (!SceneSkyUsesEnvironmentAsset(document))
        {
            return std::nullopt;
        }

        const auto assetID = *AssetID::ParseReference(document.environmentReference);
        auto found = environments.find(assetID.ToString());

        if (found == environments.end())
        {
            progress.Report(.3f, "Cooking assigned HDR environment...");
            const auto* assetRecord = request.registry.Find(assetID);
            const auto resolvedAsset = ProjectAssetResolver::Resolve(
                ProjectPaths(request.project), request.registry, assetID);
            Require(assetRecord && assetRecord->type == AssetType::Texture &&
                resolvedAsset.status == AssetAvailability::Available,
                "Required scene HDR environment is missing or invalid.");
            auto environmentPayload = CookedEnvironment::Cook(resolvedAsset.resolvedPath, assetID, 1);
            // The archive gets a copy; the bytes stay until the scene payloads that bind them are cooked.
            build.Append({assetID, EngineAssetPak::Type::Resource, 1, environmentPayload}, RecordName(*assetRecord));
            found = environments.emplace(assetID.ToString(), std::move(environmentPayload)).first;
        }

        return CookedScene::EnvironmentInput{assetID, 1, found->second};
    };

    struct ScenePayload
    {
        AssetID id;
        std::vector<std::byte> bytes;
    };
    std::vector<ScenePayload> payloads;

    if (!request.composite)
    {
        const auto environment = environmentFor(request.document);
        payloads.push_back({sceneAssetID, CookedLevel::Cook(WithEmbeddedWeatherProfiles(request.document, weatherLibrary, weatherCopies),
            meshInputs, request.registry, {}, environment ? &*environment : nullptr)});
    }
    else
    {
        Require(request.locals.size() == request.document.members.size(), "The World's Local Level sources do not match its members.");
        std::vector<CookedLevel::LevelEntry> levels;

        for (const LevelSource& local : request.locals)
        {
            levels.push_back({local.relativePath, LevelManifest::FromObjects(local.document.objects)});
        }

        const auto worldEnvironment = environmentFor(request.document);
        payloads.push_back({sceneAssetID, CookedLevel::Cook(WithEmbeddedWeatherProfiles(request.document, weatherLibrary, weatherCopies),
            meshInputs, request.registry, {}, worldEnvironment ? &*worldEnvironment : nullptr, levels)});

        for (const LevelSource& local : request.locals)
        {
            progress.Report(.36f, "Cooking Local Level " + local.document.name + "...");
            const auto environment = environmentFor(local.document);
            payloads.push_back({local.id, CookedLevel::Cook(WithEmbeddedWeatherProfiles(local.document, weatherLibrary, weatherCopies),
                meshInputs, request.registry, {}, environment ? &*environment : nullptr)});
        }
    }

    build.environments.clear();
    std::set<std::string> dependencies;

    // Each texture and material goes to the archive as soon as it is encoded (M-14: no per-scene surface batch). A World's
    // levels share surfaces; each is packaged once.
    const auto cookSurfaces = [&](const CookedScene::Metadata& metadata)
    {
        // M-14 (decision C6): textures cook on the JobPool and arrive here in AssetID order, already encoded.
        CookedSurface::CookOptions options;
        options.reuseSavedDigests = !request.settings.checkEveryFile;

        if (CookOnPool())
        {
            options.pool = &JobPool::Pool::Shared();
            options.encode = &build.writeOptions;
        }

        const auto surfaceStart = std::chrono::steady_clock::now();
        CookedSurface::CookDependencies(metadata, ProjectPaths(request.project), request.registry,
            [&](CookedSurface::Asset&& asset)
            {
                if (dependencies.insert(asset.id.ToString()).second)
                {
                    NoteMicromapSurface(asset, build);
                    const auto* record = request.registry.Find(asset.id);
                    build.Append(std::move(asset), record ? RecordName(*record) : std::string());
                }
            }, 1, options);
        build.surfaceMilliseconds += MillisecondsSince(surfaceStart);
    };

    for (const ScenePayload& payload : payloads)
    {
        cookSurfaces(CookedLevel::Decode(payload.bytes).metadata);
    }

    if (const std::vector<LevelProxyAsset> standIns = LevelStandIns(request); !standIns.empty())
    {
        // As if one scene showed them all.
        CookedScene::Metadata metadata;
        metadata.document.id = request.document.id;
        metadata.document.name = "Distant stand-ins";

        for (const LevelProxyAsset& standIn : standIns)
        {
            SceneObjectDocument object;
            object.id = HashedUUID("level-stand-in:" + standIn.mesh + standIn.material + std::to_string(metadata.document.objects.size()));
            object.name = "Stand-in";
            object.meshReference = standIn.mesh;
            object.materialReference = standIn.material;
            metadata.document.objects.push_back(std::move(object));
        }

        cookSurfaces(metadata);
    }

    for (ScenePayload& payload : payloads)
    {
        build.Append({payload.id, EngineAssetPak::Type::Scene, 1, std::move(payload.bytes), CookedScene::LevelPayloadVersion});
    }
}

// Decal follow-up (cook rule): every decal material that a cooked asset's source names is cooked, with its textures, even when
// no placed decal uses it: scripts spawn decals by path (Decals::Spawn), and other assets may name decal materials by
// reference. The sources of everything cooked so far are scanned generically (AssetReferenceScan), and again for what this adds,
// until nothing new is found. Runs after every other asset cook.
void CookReferencedDecalMaterials(const Request& request, BuildAssets& build, const BuildProgress& progress)
{
    progress.Report(.45f, "Finding referenced decal materials...");
    std::set<std::string> scanned;

    for(int round = 0; round < 8; ++round)
    {
        // Stage 1: the sources not scanned yet, in identity order.
        std::set<std::string> referenced;

        for(const std::string& identity : std::set<std::string>(build.identities.begin(), build.identities.end()))
        {
            const std::optional<AssetID> id = AssetID::Parse(identity);
            const AssetRecord* record = id ? request.registry.Find(*id) : nullptr;

            if(!record || !scanned.insert(identity).second || !AssetReferenceScan::ScansSource(record->type))
            {
                continue;
            }

            const fs::path path = ProjectPaths(request.project).GetRoot() / record->relativePath;
            std::error_code error;
            const std::uintmax_t size = fs::file_size(path, error);

            if(error || size > AssetReferenceScan::SourceLimit)
            {
                continue;
            }

            std::ifstream file(path, std::ios::binary);
            const std::string source((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

            for(const std::string& decal : AssetReferenceScan::FindReferences(source, request.registry, AssetType::DecalMaterial))
            {
                if(!build.identities.contains(decal))
                {
                    referenced.insert(decal);
                }
            }
        }

        if(referenced.empty())
        {
            return;
        }

        // Stage 2: cook them as one scene of decals that name them would be (the scene cook's decal path, textures first).
        CookedScene::Metadata metadata;
        metadata.document.id = HashedUUID("referenced-decal-materials:" + request.document.id + ":" + std::to_string(round));
        metadata.document.name = "Referenced decal materials";

        for(const std::string& decal : referenced)
        {
            SceneObjectDocument object;
            object.id = HashedUUID("referenced-decal-material:" + decal);
            object.name = "Referenced decal";
            object.decal = DecalComponent{};
            object.decal->material = AssetID::Parse(decal)->ToReference();
            metadata.document.objects.push_back(std::move(object));
        }

        CookedSurface::CookDependencies(metadata, ProjectPaths(request.project), request.registry,
            [&](CookedSurface::Asset&& asset)
            {
                if(!build.identities.contains(asset.id.ToString()))
                {
                    const auto* record = request.registry.Find(asset.id);
                    build.Append(std::move(asset), record ? RecordName(*record) : std::string());
                }
            }, 1, [&]
            {
                CookedSurface::CookOptions options;
                options.reuseSavedDigests = !request.settings.checkEveryFile;
                return options;
            }());
        Log::Info("Build Game: " + std::to_string(referenced.size()) + " decal material(s) cooked because cooked assets name them.");
    }
}

// AS.5: every Script asset an enabled component uses is validated exactly as Play validates it
// and packaged as its immutable source closure. Invalid scripts or classes fail the build.
void CookScriptAssets(const Request& request, BuildAssets& build, const BuildProgress& progress)
{
    static_assert(Scripting::PackagedSnapshotVersion == 1, "Non-scene archive payloads are written as version 1.");
    std::map<std::string, std::set<std::string>> classesByScript;

    for(const auto& object : request.Content().objects)
    {
        if(!object.script || !object.script->enabled)
        {
            continue;
        }

        Require(AssetID::ParseReference(object.script->scriptReference).has_value(),
            "Object '" + object.name + "' has a Script component without a script asset.");
        Require(!object.script->className.empty(),
            "Object '" + object.name + "' has a Script component without a selected class.");
        classesByScript[object.script->scriptReference].insert(object.script->className);
    }

    if(classesByScript.empty())
    {
        return;
    }

    progress.Report(.4f, "Validating and packaging scripts...");
    Scripting::ScriptHost host;
    Require(host.Initialize().status == Scripting::Status::Ready, "Cannot initialize script validation.");

    for(const auto& [reference, classes] : classesByScript)
    {
        const auto assetID = *AssetID::ParseReference(reference);
        const auto result = ProjectScriptAssets::Validate(host, ProjectPaths(request.project), request.registry, assetID);
        const std::string asset = result.snapshot ? result.snapshot->rootSection : reference;

        if(result.status != Scripting::Status::Compiled || !result.snapshot)
        {
            std::string detail = "unknown error";

            if(!result.diagnostics.empty())
            {
                // The first error, not AngelScript's preceding informational "Compiling ..." line.
                const auto error = std::find_if(result.diagnostics.begin(), result.diagnostics.end(),
                    [](const Scripting::Diagnostic& diagnostic) { return diagnostic.severity == "Error"; });
                const auto& first = error != result.diagnostics.end() ? *error : result.diagnostics.front();
                detail = first.section + "(" + std::to_string(first.line) + "," + std::to_string(first.column) + "): " +
                    first.text;
            }

            Require(false, "Script " + asset + " failed to compile: " + detail);
        }

        for(const auto& className : classes)
        {
            Require(std::find(result.classes.begin(), result.classes.end(), className) != result.classes.end(),
                "Script " + asset + " defines no EAScript class '" + className + "'.");
        }

        build.Append({assetID, EngineAssetPak::Type::Resource, 1, Scripting::EncodeSnapshot(*result.snapshot)});
    }
}

// Reads a whole pinned build input through its pinned handle, so the cooked bytes are exactly the pinned file's.
std::vector<std::byte> ReadPinned(const Pin& pin, const fs::path& path, std::size_t limit, const std::string& what)
{
    LARGE_INTEGER size{};
    Require(GetFileSizeEx(pin.handle, &size) && size.QuadPart >= 0, "Cannot read the size of " + what + ".");
    Require(static_cast<unsigned long long>(size.QuadPart) <= limit,
        what + " is " + std::to_string(size.QuadPart) + " bytes; the limit is " + std::to_string(limit) +
        " bytes. Split it into smaller banks in FMOD Studio.");

    std::vector<std::byte> bytes(static_cast<std::size_t>(size.QuadPart));
    DWORD read = 0;
    Require(ReadFile(pin.handle, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) && read == bytes.size(),
        "Cannot read " + what + ": " + path.string());
    return bytes;
}

// Audio.1D: every available AudioBank of the project is packaged unchanged as its own Resource entry, plus the bank
// list entry naming them in load order. Registered banks whose file is gone (identities FMOD Studio renames leave
// behind, Audio.1B) are skipped with a warning; an available bank that cannot be read, is too large or is not an FMOD
// Studio bank fails the build.
void CookAudioBanks(const Request& request, BuildAssets& build, const BuildProgress& progress)
{
    const std::vector<AssetRecord> registered = PackagedAudioBanks::LoadOrder(request.registry.GetAssets(AssetType::AudioBank));

    if(registered.empty())
    {
        return;
    }

    progress.Report(.5f, "Packaging FMOD Studio banks...");
    const ProjectPaths paths(request.project);
    std::vector<AssetRecord> packaged;
    std::uint64_t packagedBytes = 0;

    for(const AssetRecord& bank : registered)
    {
        const std::string name = bank.relativePath.generic_string();
        Require(bank.id != PackagedAudioBanks::ListID() && !build.Contains(bank.id),
            "Audio bank " + name + " collides with another packaged asset identity.");

        const auto resolution = ProjectAssetResolver::Resolve(paths, request.registry, bank.id);

        if(resolution.status == AssetAvailability::Missing)
        {
            Log::Warning("Build Game: audio bank " + name + " is registered but missing; it is not packaged "
                "(rebuild it in FMOD Studio if the game needs it).");
            continue;
        }

        Require(resolution.status == AssetAvailability::Available,
            "Audio bank " + name + " is unreadable or outside Content/Audio/Banks; fix or remove it.");

        const Pin pin(resolution.resolvedPath);
        const std::string what = "audio bank " + name;
        std::vector<std::byte> bytes = ReadPinned(pin, resolution.resolvedPath, PackagedAudioBanks::MaximumBankBytes, what);
        std::string error;
        const bool isBank = PackagedAudioBanks::IsBank(bytes, error);
        Require(isBank, "Audio bank " + name + " is invalid: " + error + ". Rebuild the banks in FMOD Studio.");

        packagedBytes += bytes.size();
        build.Append({bank.id, EngineAssetPak::Type::Resource, 1, std::move(bytes)}, name);
        packaged.push_back(bank);
    }

    if(packaged.empty())
    {
        return;
    }

    build.Append({PackagedAudioBanks::ListID(), EngineAssetPak::Type::Resource, 1,
        PackagedAudioBanks::EncodeList(packaged)});
    Log::Info("Build Game: packaged " + std::to_string(packaged.size()) + " FMOD Studio banks (" +
        std::to_string(packagedBytes) + " bytes).");
}

// M6: the cache file names the cooked scenes can look up. Every masked instance's content key is formed as the game forms
// it (OpacityMicromapCache::CandidateFileNames: the cooked texture coordinates and indices, each slot's cooked masked
// material, and its opacity texture's cooked mip 0), once per distinct (mesh, slot materials) and level of detail.
// `signatures` counts them.
std::set<std::string> ReferencedMicromapFiles(const Request& request, const BuildAssets& build, std::vector<std::vector<std::string>>& signatures)
{
    std::set<std::string> names;
    std::set<std::string> seen;

    for(const auto& object : request.Content().objects)
    {
        const auto meshID = object.meshReference.empty() ? std::nullopt : AssetID::ParseReference(object.meshReference);
        const auto mesh = meshID ? build.micromapMeshes.find(meshID->ToString()) : build.micromapMeshes.end();

        if(mesh == build.micromapMeshes.end())
        {
            continue;
        }

        const BuildAssets::MicromapMesh& geometry = *mesh->second;
        // Each slot's masked material (the object's material unless a binding overrides the slot), as the game binds them.
        std::vector<const BuildAssets::MicromapMaterial*> slots;
        std::string signature = mesh->first;

        for(const MeshMaterialSlot& slot : geometry.metadata.materialSlots)
        {
            const auto binding = object.materialSlotBindings.find(slot.id);
            const std::string& reference = binding == object.materialSlotBindings.end() ? object.materialReference : binding->second;
            const auto materialID = AssetID::ParseReference(reference);
            const auto material = materialID ? build.micromapMaterials.find(materialID->ToString()) : build.micromapMaterials.end();
            slots.push_back(material == build.micromapMaterials.end() ? nullptr : &material->second);
            signature += "|" + (material == build.micromapMaterials.end() ? std::string() : material->first);
        }

        if(!seen.insert(signature).second)
        {
            continue;
        }

        const auto add = [&](const BuildAssets::MicromapMesh& geometry)
        {
            std::vector<OpacityMicromapCache::KeySubmesh> submeshes;
            std::vector<OpacityMicromapCache::KeyTexture> textures;
            std::vector<std::string> textureIDs;
            bool anyMasked = false;
            bool anyNonSolid = false;
            bool complete = true;

            for(const MeshSubmesh& source : geometry.metadata.submeshes)
            {
                OpacityMicromapCache::KeySubmesh submesh;
                submesh.firstIndex = source.firstIndex;
                submesh.indexCount = source.indexCount;
                const BuildAssets::MicromapMaterial* material = source.materialSlot < slots.size() ? slots[source.materialSlot] : nullptr;

                if(material)
                {
                    anyMasked = true;
                    const auto texture = material->texture.empty() ? build.micromapTextures.end() :
                        build.micromapTextures.find(material->texture);
                    // A masked material whose opacity texture has no cooked mip 0 here cannot be keyed (the game keys it with the
                    // texture it publishes).
                    complete = complete && (material->texture.empty() || texture != build.micromapTextures.end()) &&
                        (material->texture.empty() || !material->uvTransformed);
                    submesh.rule = OpacityMicromapCache::MaskedSubmeshRule(material->opacityCutoff, material->geometryOpacity,
                        !material->texture.empty());

                    if(submesh.rule.kind == OpacityMicromapCache::SubmeshKind::Textured && texture != build.micromapTextures.end())
                    {
                        const auto existing = std::find(textureIDs.begin(), textureIDs.end(), texture->first);
                        submesh.texture = static_cast<std::uint32_t>(existing - textureIDs.begin());

                        if(existing == textureIDs.end())
                        {
                            const BuildAssets::MicromapTexture& data = texture->second;
                            textureIDs.push_back(texture->first);
                            textures.push_back({data.format, data.width, data.height, data.mipLevels, data.mip0.data(), data.rowPitch,
                                data.rowPitch, data.rows});
                        }
                    }

                    anyNonSolid = anyNonSolid || submesh.rule.kind == OpacityMicromapCache::SubmeshKind::Textured ||
                        submesh.rule.uniformIndex != -2;
                }

                submeshes.push_back(submesh);
            }

            // Uniformly solid instances need no micromaps (the shared BLAS without FORCE_NON_OPAQUE).
            if(!anyMasked || !anyNonSolid || !complete || geometry.indices.empty() || geometry.indices.size() % 3 != 0)
            {
                return;
            }

            OpacityMicromapCache::KeyInputs inputs;
            inputs.vertexCount = geometry.vertexCount;
            inputs.indexCount = static_cast<std::uint32_t>(geometry.indices.size());
            inputs.uvs = reinterpret_cast<const std::uint8_t*>(geometry.uvs.data());
            inputs.uvStride = 2 * sizeof(float);
            inputs.indices = reinterpret_cast<const std::uint8_t*>(geometry.indices.data());
            inputs.submeshes = submeshes;
            inputs.textures = textures;
            std::vector<std::string> candidates = OpacityMicromapCache::CandidateFileNames(inputs);
            names.insert(candidates.begin(), candidates.end());
            signatures.push_back(std::move(candidates));
        };

        add(geometry);

        for(const BuildAssets::MicromapMesh& level : geometry.coarserLevels)
        {
            add(level);
        }
    }

    return names;
}

// M5: the project's baked opacity micromaps (Cache/OpacityMicromaps, written by the Editor when masked instances first needed
// them) in one Resource entry. The game looks each blob up by its content key, so a blob only serves a mesh whose UVs,
// indices, opacity texture and cutoffs match what was baked; a mesh without one keeps the exact alpha test (correct,
// slower). M6: only the files the cooked scenes can look up are shipped (ReferencedMicromapFiles), in name order; stale
// files from earlier edits stay behind. Files that fail their check are skipped; blobs beyond one entry's limit are left
// out with a warning.
void CookOpacityMicromaps(const Request& request, BuildAssets& build, const BuildProgress& progress)
{
    std::vector<std::vector<std::string>> signatures;
    const std::set<std::string> referenced = ReferencedMicromapFiles(request, build, signatures);
    build.micromapMeshes.clear();
    build.micromapTextures.clear();

    if(signatures.empty())
    {
        return;
    }

    const fs::path directory = ProjectPaths(request.project).GetRoot() / "Cache" / "OpacityMicromaps";
    std::error_code error;
    progress.Report(.54f, "Packaging opacity micromaps...");
    std::vector<fs::path> files;
    std::size_t stale = 0;

    for(const auto& item : fs::directory_iterator(directory, error))
    {
        if(item.is_regular_file(error) && item.path().extension() == ".omm")
        {
            if(referenced.contains(item.path().filename().string()))
            {
                files.push_back(item.path());
            }
            else
            {
                ++stale;
            }
        }
    }

    // Signatures without any cached file: the Editor never baked them (the scene was not shown with them since the last
    // edit); the game keeps the exact alpha test for those instances.
    std::size_t unbaked = 0;

    for(const std::vector<std::string>& candidates : signatures)
    {
        unbaked += std::none_of(candidates.begin(), candidates.end(), [&](const std::string& name)
        {
            return std::any_of(files.begin(), files.end(), [&](const fs::path& file) { return file.filename().string() == name; });
        });
    }

    Log::Info("Build Game: opacity micromaps: " + std::to_string(signatures.size()) + " masked mesh signature(s), " +
        std::to_string(files.size()) + " cache file(s) referenced, " + std::to_string(stale) + " unreferenced file(s) left out, " +
        std::to_string(unbaked) + " signature(s) not baked yet (exact alpha test in the game; show the scene in the Editor to "
        "bake them).");

    std::sort(files.begin(), files.end());
    std::vector<std::vector<std::byte>> blobs;
    std::uint64_t bytes = 4 + 4;
    std::size_t invalid = 0;
    std::size_t omitted = 0;

    for(const fs::path& file : files)
    {
        std::ifstream stream(file, std::ios::binary | std::ios::ate);
        const std::streamoff size = stream ? static_cast<std::streamoff>(stream.tellg()) : -1;

        if(size <= 0 || size > (std::streamoff{1} << 31))
        {
            ++invalid;
            continue;
        }

        std::vector<std::byte> blob(static_cast<std::size_t>(size));
        stream.seekg(0);

        if(!stream.read(reinterpret_cast<char*>(blob.data()), size) || !OpacityMicromapCache::IsValidBlob(blob))
        {
            ++invalid;
            continue;
        }

        if(bytes + 8 + blob.size() > PackagedOpacityMicromaps::MaximumPayloadBytes)
        {
            ++omitted;
            continue;
        }

        bytes += 8 + blob.size();
        blobs.push_back(std::move(blob));
    }

    if(invalid > 0)
    {
        Log::Warning("Build Game: " + std::to_string(invalid) + " opacity micromap cache file(s) failed their check and were "
            "not packaged.");
    }

    if(omitted > 0)
    {
        Log::Warning("Build Game: " + std::to_string(omitted) + " opacity micromap blob(s) exceed the archive entry limit and "
            "were not packaged; those meshes use the exact alpha test.");
    }

    if(blobs.empty())
    {
        return;
    }

    const AssetID id = PackagedOpacityMicromaps::ID();
    Require(!build.Contains(id), "Asset " + id.ToString() + " collides with the reserved opacity micromap identity.");
    const std::size_t count = blobs.size();
    build.Append({id, EngineAssetPak::Type::Resource, PackagedOpacityMicromaps::PayloadVersion,
        PackagedOpacityMicromaps::Encode(blobs)}, "opacity micromaps");
    Log::Info("Build Game: packaged " + std::to_string(count) + " opacity micromap blobs (" + std::to_string(bytes) +
        " bytes).");
}

void CompilePackagedShaders(const Request& request, BuildAssets& build, const BuildProgress& progress)
{
    progress.Report(.55f, "Compiling packaged shaders offline...");
    // PS.5B: the renderer's packaged inventory; CookBootstrap enforces the bootstrap limits. R1.5b (decision D3): the AIR simulation and
    // mist kernels only when the startup scene, the game's one scene, requests AIR.
    const bool air = StartupSceneRequestsAir(request.document);
    const std::vector<PackagedShaderEntry> shaders = SelectPackagedShaderInventory(air);
    ShaderBootstrapStatistics statistics;
    // The game's shaders compile for the working color space it is cooked with (its saved Project Settings), whatever this
    // Editor run latched; the game latches the same setting at startup.
    ShaderCompiler::SetCookWorkingColorSpace(ToWorkingColorSpace(request.projectSettings.rendering.workingColorSpace));
    struct ResetCookColorSpace { ~ResetCookColorSpace() { ShaderCompiler::SetCookWorkingColorSpace(std::nullopt); } } resetCookColorSpace;
    auto shaderPayload = ShaderLibrary::CookBootstrap(request.shaderRoot, shaders, GetPackagedLibraryInventory(), &statistics);
    Log::Info(std::string("Packaged shaders (AIR ") + (air ? "included" : "not requested") + "): " + std::to_string(statistics.shaders) +
        " graphics/compute (" + std::to_string(statistics.shaderCacheHits) + " from the DXIL cache) and " +
        std::to_string(statistics.libraries) + " DXR libraries (" + std::to_string(statistics.optionalLibraries) +
        " optional RayQuery variants; " + std::to_string(statistics.libraryCacheHits) + " from the DXIL cache), " +
        std::to_string(statistics.bytes) + " bytes, largest record " + std::to_string(statistics.largestRecordBytes) +
        " bytes, cooked in " + std::to_string(statistics.seconds) + " s on " + std::to_string(statistics.threads) + " threads.");
    build.Append({PackagedBootstrap::ShaderID(), EngineAssetPak::Type::Shader, 1, std::move(shaderPayload)}, "bootstrap");

    // R1.5b (decision D5): with AIR, the mist's three noise volumes, unchanged, under their fixed IDs. A missing file refuses the build:
    // the game would otherwise draw mist without its detail.
    if(air)
    {
        static_assert(PackagedBootstrap::MistNoisePayloadVersion == 1, "Non-scene archive payloads are written as version 1.");

        for(const PackagedBootstrap::MistNoise noise : PackagedBootstrap::MistNoiseVolumes)
        {
            build.Append({PackagedBootstrap::MistNoiseID(noise), EngineAssetPak::Type::Resource, PackagedBootstrap::MistNoisePayloadVersion,
                PackagedBootstrap::ReadBundledMistNoise(request.shaderRoot, noise)});
        }
    }

    // The path tracer's material tables travel verbatim; their SHA-256 pin is checked here and again at startup.
    auto materialTables = PackagedBootstrap::ReadBundledMaterialTables(request.shaderRoot);
    build.Append({PackagedBootstrap::MaterialTablesID(), EngineAssetPak::Type::Resource,
        PackagedBootstrap::MaterialTablesPayloadVersion, std::move(materialTables)});

    // PS.4: the saved Project Settings, checked to decode back to exactly what was cooked.
    const AssetID settingsID = PackagedRenderingSettings::ID();
    Require(!build.Contains(settingsID),
        "Asset " + settingsID.ToString() + " collides with the reserved packaged rendering settings identity.");
    auto settingsPayload = PackagedRenderingSettings::Encode(request.projectSettings);
    const auto decoded = PackagedRenderingSettings::Decode(settingsPayload);
    Require(decoded.source == PackagedRenderingSettings::Source::Cooked &&
        decoded.rendering == request.projectSettings.rendering && decoded.audio == request.projectSettings.audio,
        "Packaged rendering settings do not round-trip; the saved Project Settings may need to be saved again.");
    build.Append({settingsID, EngineAssetPak::Type::Resource, 1, std::move(settingsPayload)}, "rendering settings");
}

void WriteAndVerifyArchives(const Request& request, const AssetID& sceneAssetID,
    const fs::path& stagingDirectory, BuildAssets& build, const BuildProgress& progress)
{
    progress.Report(.75f, "Writing and validating matching game archives...");
    // The payloads are already in Game.eap.writing; this writes the TOC and publishes both (M-14).
    build.LogTotals();
    const auto commitStart = std::chrono::steady_clock::now();
    build.writer.Commit();
    stageMilliseconds.commit = MillisecondsSince(commitStart);
    {
        auto archiveReader = EngineAssetPak::Reader::Open(
            stagingDirectory / "Game.toc", stagingDirectory / "Game.eap");
        for (const auto& entry : archiveReader.Entries())
        {
            archiveReader.Read(entry.id);
        }

        // Admitted exactly as packaged preflight admits it.
        const auto settings = PackagedRenderingSettings::Admit(archiveReader.Lookup(PackagedRenderingSettings::ID()),
            [&]() { return archiveReader.Read(PackagedRenderingSettings::ID()); });
        Require(settings.source == PackagedRenderingSettings::Source::Cooked &&
            settings.rendering == request.projectSettings.rendering,
            "Packaged rendering settings differ from the saved Project Settings.");

        // Audio.1D: the bank list decodes, and every bank it names is in the archive and still a bank.
        if(archiveReader.Lookup(PackagedAudioBanks::ListID()))
        {
            for(const AssetRecord& bank : PackagedAudioBanks::DecodeList(archiveReader.Read(PackagedAudioBanks::ListID())))
            {
                const auto* entry = archiveReader.Lookup(bank.id);
                Require(entry && entry->type == EngineAssetPak::Type::Resource,
                    "Packaged audio bank " + bank.relativePath.generic_string() + " is missing from the archive.");
                std::string error;
                const bool isBank = PackagedAudioBanks::IsBank(archiveReader.Read(bank.id), error);
                Require(isBank, "Packaged audio bank " + bank.relativePath.generic_string() + " is invalid: " + error);
            }
        }
    }
    {
        auto verifiedScene = CookedScene::OpenArchive(
            stagingDirectory / "Game.toc", stagingDirectory / "Game.eap", sceneAssetID);
        Require(verifiedScene->metadata.document.id == request.document.id,
            "Packaged startup scene identity differs.");

        // R1.4a: the archived bake is the bake that was checked. Read back through the archive store, as the game will read it,
        // it must still be up to date for the same capture and have the same content hash (every region's bytes).
        if(build.voxelStatus)
        {
            const auto& cookedBake = verifiedScene->metadata.document.voxelBake;
            Require(cookedBake && cookedBake->manifestReference == build.voxelManifest,
                "The packaged scene does not reference the cooked voxel bake.");
            const VoxelScene::ArchiveAssetStore archiveStore(verifiedScene->provider, cookedBake->manifestReference);
            const VoxelScene::BakeStatus archived = build.voxelStatus(archiveStore);
            Require(archived.state == VoxelScene::BakeState::UpToDate && archived.contentHash == build.voxelContentHash,
                "The packaged voxel bake does not read back as the checked bake: " + archived.detail);
        }
    }
}

void DeployRuntimeFiles(const Request& request, const AssetID& sceneAssetID,
    const fs::path& stagingDirectory, const BuildProgress& progress)
{
    progress.Report(.9f, "Assembling standalone executable and runtime dependencies...");
    std::vector<std::string> deploymentFiles{
        "Game.toc", "Game.eap", "Game.startup", request.settings.title + ".exe"};
    const auto copyRuntimeFile = [&](const fs::path& source, const std::string& fileName)
    {
        Pin pin(source);
        fs::copy_file(source, stagingDirectory / fs::u8path(fileName));
    };
    copyRuntimeFile(request.runtimeDirectory / "EngineRuntime.exe", request.settings.title + ".exe");
    copyRuntimeFile(request.runtimeDirectory / "AngelScriptNotices.txt", "AngelScriptNotices.txt");
    std::set<std::string> requiredDLLs{"NRD.dll", "NRI.dll", "dxcompiler.dll", "dxil.dll",
        "dstorage.dll", "dstoragecore.dll"};
    unsigned int assimpDLLCount = 0;
    unsigned int textureDLLCount = 0;
    for (const auto& entry : fs::directory_iterator(request.runtimeDirectory))
    {
        const auto fileName = entry.path().filename().string();
        if (entry.path().extension() == ".dll" &&
            (fileName == "NRD.dll" || fileName == "NRI.dll" || fileName == "dxcompiler.dll" ||
             fileName == "dxil.dll" || fileName == "dstorage.dll" || fileName == "dstoragecore.dll" ||
             fileName.starts_with("assimp-") || fileName.starts_with("DirectXTex")))
        {
            copyRuntimeFile(entry.path(), fileName);
            deploymentFiles.push_back(fileName);
            requiredDLLs.erase(fileName);
            if (fileName.starts_with("assimp-"))
            {
                ++assimpDLLCount;
            }
            if (fileName.starts_with("DirectXTex"))
            {
                ++textureDLLCount;
            }
        }
    }
    Require(deploymentFiles.size() == 12 && requiredDLLs.empty() &&
        assimpDLLCount == 1 && textureDLLCount == 1,
        "Runtime directory is missing required DLLs or has ambiguous dependency versions; build EngineRuntime first.");

    for(std::uint32_t part = 1; fs::exists(EngineAssetPak::PartPath(stagingDirectory / "Game.toc", part)); ++part)
    {
        deploymentFiles.push_back(UTF8Path(EngineAssetPak::PartPath("Game.toc", part)));
        deploymentFiles.push_back(UTF8Path(EngineAssetPak::PartPath("Game.eap", part)));
    }

    // dxcompiler.dll and dxil.dll never ship without the license texts of the DXC package they came from.
    for(const auto* fileName : {"DXC-LICENSE-MS.txt", "DXC-LICENSE-MIT.txt", "DXC-LICENSE-LLVM.txt"})
    {
        Require(fs::is_regular_file(request.runtimeDirectory / fileName),
            std::string("Runtime directory is missing the DirectX Shader Compiler notice ") + fileName +
            "; build EngineRuntime first.");

        copyRuntimeFile(request.runtimeDirectory / fileName, fileName);
        deploymentFiles.emplace_back(fileName);
    }

    // The executable's D3D12SDKPath requires the Agility runtime in D3D12/ beside it. Only the
    // allowlisted redistributable is deployed; debug layers and SDK tools are never shipped.
    const fs::path runtimeSourceDirectory = request.runtimeDirectory / fs::u8path(agilityRuntimeDirectory);
    Require(fs::is_directory(runtimeSourceDirectory) && !IsReparsePoint(runtimeSourceDirectory),
        "Runtime directory is missing the D3D12 Agility SDK runtime folder; build EngineRuntime first.");
    Require(fs::create_directory(stagingDirectory / fs::u8path(agilityRuntimeDirectory)),
        "Cannot create the staged D3D12 runtime folder.");

    for (const std::string_view runtimeFile : agilityRuntimeFiles)
    {
        const fs::path runtimeSource = runtimeSourceDirectory / fs::u8path(runtimeFile);
        Require(fs::is_regular_file(runtimeSource),
            "Runtime directory is missing D3D12/" + std::string(runtimeFile) + "; build EngineRuntime first.");

        const std::string runtimeEntry = AgilityRuntimeEntry(runtimeFile);
        copyRuntimeFile(runtimeSource, runtimeEntry);
        deploymentFiles.push_back(runtimeEntry);
    }

    deploymentFiles.emplace_back("AngelScriptNotices.txt");

    // PS.5E: DLSS Super Resolution's runtime, only for saved settings that can use it (Path Tracing with DLSS on). NGX
    // loads nvngx_dlss.dll from beside the executable. The runtime directory holds the SDK's production
    // lib/Windows_x86_64/rel copy (engine_deploy_dlss(EngineRuntime)); the watermarked development DLL is never deployed
    // there. A game that requests DLSS is never built without its runtime.
    // Cooked-game port: Ray Reconstruction (nvngx_dlssd.dll) and Frame Generation (nvngx_dlssg.dll) ship the same way,
    // each only when the saved settings select it (user decision 2026-11-26). NGX initializes only with the Super
    // Resolution runtime beside the executable, so either one also ships nvngx_dlss.dll.
    const RenderingSettings& rendering = request.projectSettings.rendering;
    const bool pathTracing = rendering.lightingMode == ProjectLightingMode::PathTracing;
    // R-45: Path Tracing is denoised by Ray Reconstruction only, so a Path Tracing game ships it whenever the runtime
    // directory has it. It is not required: a game without it renders Ray Tracing, as on a PC without Ray Reconstruction.
    const bool rayReconstructionAvailable = fs::is_regular_file(request.runtimeDirectory / "nvngx_dlssd.dll") &&
        fs::is_regular_file(request.runtimeDirectory / "nvngx_dlss.dll");
    const bool rayReconstructionSelected = pathTracing && rayReconstructionAvailable;
    const bool frameGenerationSelected = rendering.frameGeneration.enabled;
    const bool superResolutionSelected = pathTracing && rendering.pathTracing.dlss;
    const bool dlssUsable = superResolutionSelected || rayReconstructionSelected || frameGenerationSelected;

    if(pathTracing && !rayReconstructionAvailable)
    {
        Log::Warning("Build Game: the runtime directory has no DLSS Ray Reconstruction runtime (nvngx_dlssd.dll and "
            "nvngx_dlss.dll), so Path Tracing is unavailable in this game and it renders Ray Tracing. Build EngineRuntime "
            "with the NVIDIA DLSS SDK to ship it.");
    }

    // One NGX runtime: required when a selected feature needs it, named in the failure, and deployed beside the game.
    const auto deployDlssRuntime = [&](const char* fileName, const std::string& feature)
    {
        const fs::path runtime = request.runtimeDirectory / fileName;
        Require(fs::is_regular_file(runtime) && !IsReparsePoint(runtime),
            "Project Settings enable " + feature + ", but the runtime directory has no " + fileName + " (EngineRuntime "
            "was built without it from the NVIDIA DLSS SDK). Turn " + feature + " off in Project Settings, or build "
            "EngineRuntime with the SDK.");

        copyRuntimeFile(runtime, fileName);
        deploymentFiles.emplace_back(fileName);
    };

    if(dlssUsable)
    {
        deployDlssRuntime("nvngx_dlss.dll", superResolutionSelected ? "DLSS" :
            rayReconstructionSelected ? "DLSS Ray Reconstruction" : "DLSS Frame Generation");
        std::string deployed = "NVIDIA DLSS Super Resolution (nvngx_dlss.dll)";

        if(rayReconstructionSelected)
        {
            deployDlssRuntime("nvngx_dlssd.dll", "DLSS Ray Reconstruction");
            deployed += ", Ray Reconstruction (nvngx_dlssd.dll)";
        }

        if(frameGenerationSelected)
        {
            deployDlssRuntime("nvngx_dlssg.dll", "DLSS Frame Generation");
            deployed += ", Frame Generation (nvngx_dlssg.dll)";
        }

        // NVIDIA RTX supplement 7.1(b) and 4 (../DLSS/LICENSE.txt) bind the game's author, not the build.
        Log::Info("Build Game: deployed " + deployed + ". Its license requires the game to attribute the DLSS SDK with "
            "the NVIDIA Marks (splash screen, about box, credits) and NVIDIA to be notified before commercial release.");
    }

    // Audio.1D: FMOD's production runtime (EngineRuntime delay-loads fmod.dll and fmodstudio.dll in every
    // configuration; the Editor's Debug logging variants fmodL/fmodstudioL are never deployed). Both or neither: a
    // runtime directory with one of them is inconsistent. A project with audio banks needs them.
    const bool fmodCore = fs::is_regular_file(request.runtimeDirectory / "fmod.dll");
    const bool fmodStudio = fs::is_regular_file(request.runtimeDirectory / "fmodstudio.dll");
    const bool projectHasBanks = !request.registry.GetAssets(AssetType::AudioBank).empty();
    Require(fmodCore == fmodStudio, "The runtime directory has only one of fmod.dll and fmodstudio.dll; rebuild "
        "EngineRuntime.");
    Require(fmodCore || !projectHasBanks, "The project has FMOD Studio banks, but the runtime directory has no FMOD "
        "runtime (EngineRuntime was built with ENGINE_ENABLE_FMOD=OFF or without the FMOD SDK).");

    if(fmodCore)
    {
        for(const auto* fileName : {"fmod.dll", "fmodstudio.dll"})
        {
            const fs::path source = request.runtimeDirectory / fileName;
            Require(!IsReparsePoint(source), std::string("The FMOD runtime ") + fileName + " must be an ordinary file.");
            copyRuntimeFile(source, fileName);
            deploymentFiles.emplace_back(fileName);
        }

        // Not a legal statement: the obligations are the game author's, under the FMOD license they hold.
        Log::Info("Build Game: deployed the FMOD runtime (fmod.dll, fmodstudio.dll). Firelight's FMOD license governs "
            "redistributing them; check its attribution and title-registration requirements before release.");
    }

    // Steam Audio's runtime, only for saved settings that enable it, and never without FMOD or its notices. Embree is linked into phonon.dll.
    if(request.projectSettings.audio.steamAudio)
    {
        Require(fmodCore, "Project Settings enable Steam Audio, but the runtime directory has no FMOD runtime.");

        for(const auto* fileName : {"phonon.dll", "phonon_fmod.dll", "SteamAudio-THIRDPARTY.md"})
        {
            const fs::path source = request.runtimeDirectory / fileName;
            Require(fs::is_regular_file(source) && !IsReparsePoint(source), std::string("Project Settings enable Steam Audio, but the runtime "
                "directory has no ") + fileName + " (EngineRuntime was built without the Steam Audio SDK). Turn Steam Audio off in Project Settings, "
                "or build EngineRuntime with the SDK.");
            copyRuntimeFile(source, fileName);
            deploymentFiles.emplace_back(fileName);
        }

        Log::Info("Build Game: deployed Steam Audio (phonon.dll, phonon_fmod.dll, SteamAudio-THIRDPARTY.md). Keep its Apache-2.0 notices with the game.");
    }

    // EngineRuntime's build writes RuntimeNotices.txt, plus the app-local MSVC redistributables for Release.
    // Keep this list explicit: arbitrary DLLs/files in a runtime directory are never deployed.
    for(const auto* fileName : {
        "msvcp140.dll", "msvcp140_1.dll", "msvcp140_2.dll", "msvcp140_atomic_wait.dll",
        "msvcp140_codecvt_ids.dll", "vcruntime140.dll", "vcruntime140_1.dll", "concrt140.dll", "vcomp140.dll",
        "RuntimeNotices.txt"})
    {
        if(fs::exists(request.runtimeDirectory / fileName))
        {
            copyRuntimeFile(request.runtimeDirectory / fileName, fileName);
            deploymentFiles.emplace_back(fileName);
        }
    }

    PackagedBootstrap::WriteStartup(stagingDirectory / "Game.startup", sceneAssetID, request.settings.title);
    const auto startupConfiguration = PackagedBootstrap::ReadStartupConfiguration(
        stagingDirectory / "Game.startup");
    Require(startupConfiguration.scene == sceneAssetID && startupConfiguration.title == request.settings.title,
        "Packaged startup configuration differs from build settings.");
    std::string ownershipManifest;
    for (const auto& file : deploymentFiles)
    {
        ownershipManifest += file + "\n";
    }
    WriteText(stagingDirectory / "BuildGame.files", ownershipManifest);
}

}

bool ValidateTitle(std::string_view title, std::string& error)
{
    error.clear();

    try
    {
        WindowsText::FromUTF8(title);
    }
    catch (const std::exception& exception)
    {
        error = exception.what();
        return false;
    }

    if (title.empty() || title.size() > 100 || title.front() == ' ' ||
        title.back() == ' ' || title.back() == '.')
    {
        error = "Title must contain 1..100 characters and cannot start/end with spaces or end with a dot.";
    }

    for (unsigned char character : title)
    {
        if (character < 32 || character == 127 ||
            std::string_view("<>:\"/\\|?*").find(char(character)) != std::string_view::npos)
        {
            error = "Title must be a safe UTF-8 Windows filename (no path separators or reserved characters).";
        }
    }

    std::string baseName(title.substr(0, title.find('.')));
    for (auto& character : baseName)
    {
        character = char(std::toupper(static_cast<unsigned char>(character)));
    }

    while (!baseName.empty() && (baseName.back() == ' ' || baseName.back() == '.'))
    {
        baseName.pop_back();
    }

    if (baseName == "CON" || baseName == "PRN" || baseName == "AUX" || baseName == "NUL" ||
        baseName == "CLOCK$" || baseName == "CONIN$" || baseName == "CONOUT$" ||
        (baseName.size() == 4 && (baseName.starts_with("COM") || baseName.starts_with("LPT")) &&
         baseName[3] >= '1' && baseName[3] <= '9'))
    {
        error = "Title is a reserved Windows device name.";
    }

    if (title.size() >= 4)
    {
        std::string extension(title.substr(title.size() - 4));
        for (auto& character : extension)
        {
            character = char(std::tolower(static_cast<unsigned char>(character)));
        }

        if (extension == ".exe")
        {
            error = "Enter the title without the .exe extension.";
        }
    }

    return error.empty();
}

AssetID SceneIdentity(std::string_view persistentID)
{
    // W1.3: the mapping lives in SceneAssetIdentity, shared with scene migration; the packaged identity is unchanged.
    return SceneAssetIdentity(persistentID);
}

struct Service::State
{
    mutable std::mutex mutex;
    Status status;
    bool cancel = false;
};

Service::Service() : m_state(std::make_shared<State>())
{
}

Service::~Service()
{
    Cancel();
} // jthread joins; no scene/renderer/UI borrows exist on the worker.

void Service::Cancel()
{
    std::lock_guard lock(m_state->mutex);
    m_state->cancel = true;
}

Status Service::Poll() const
{
    std::lock_guard lock(m_state->mutex);
    return m_state->status;
}

bool Service::Start(Request request, std::string& error)
{
    if (!ValidateTitle(request.settings.title, error))
    {
        return false;
    }
    if (request.settings.output.empty())
    {
        error = "Select an output directory.";
        return false;
    }
    // CAM.4 readiness: a new game renders from one enabled, valid Main Camera. Checked before
    // any staging, so a camera-free scene leaves existing outputs untouched.
    if (std::string cameraError; !ValidateGameplayMainCamera(request.Content(), &cameraError))
    {
        error = "Build Game requires a Main Camera: " + cameraError;
        return false;
    }
    {
        std::lock_guard lock(m_state->mutex);
        if (m_state->status.busy)
        {
            error = "A game build is already running.";
            return false;
        }
    }
    if (m_worker.joinable())
    {
        m_worker.join();
    }
    {
        std::lock_guard lock(m_state->mutex);
        m_state->cancel = false;
        m_state->status = {true, false, 0, "Starting game build..."};
    }

    try
    {
        // The non-mutable lambda owns the complete request snapshot, not live editor state.
        m_worker = std::jthread([state = m_state, request = std::move(request)]() mutable
        {
            fs::path stagingDirectory;
            bool ownsStagingDirectory = false;
            const BuildProgress progress{state->mutex, state->cancel, state->status};

            try
            {
                progress.Report(.02f, "Validating output and current scene snapshot...");
                std::string validationError;
                Require(ValidateSceneDocumentPersistence(request.document, &validationError), validationError);
                const auto sceneAssetID = SceneIdentity(request.document.id);
                const auto outputDirectory = PrepareOutputDirectory(request);

                const auto stagingID = AssetID::Generate();
                Require(bool(stagingID), "Cannot generate staging identity.");
                stagingDirectory = outputDirectory.parent_path() /
                    (outputDirectory.filename().string() + ".building-" + stagingID->ToString());
                Require(fs::create_directory(stagingDirectory), "Cannot create private staging directory.");
                ownsStagingDirectory = true;

                const std::uint64_t estimate = EstimateOutputBytes(request);
                const std::uint64_t free = FreeBytes(stagingDirectory);
                Require(free >= estimate + outputDriveReserveBytes, "The output drive has " + Mebibytes(free) +
                    " free, and this game needs about " + Mebibytes(estimate) + " (estimated from its sources) plus " +
                    Mebibytes(outputDriveReserveBytes) + " to spare. Free space on that drive or choose another output folder.");

                // M-14: per-stage wall times for the build log.
                const auto buildStart = std::chrono::steady_clock::now();
                auto stageStart = buildStart;
                const auto stage = [&stageStart]
                {
                    const double milliseconds = MillisecondsSince(stageStart);
                    stageStart = std::chrono::steady_clock::now();
                    return milliseconds;
                };
                BuildAssets build(stagingDirectory, progress);

                if(request.composite)
                {
                    build.savedWorld = std::make_shared<const SceneDocument>(request.document);
                    CheckLevels(request);
                }

                BakeThreadSets(request, build, progress);
                BakeSurfaceUV(request, build, progress);
                const double threadsMilliseconds = stage();
                CookMeshAssets(request, build, progress);
                const double meshMilliseconds = stage();
                CookSceneAssets(request, sceneAssetID, build, progress);
                const double sceneMilliseconds = stage();
                // After the scene: scene cooking treats every earlier asset as a mesh input.
                AppendMeshCollisions(build);
                CookScriptAssets(request, build, progress);
                CookAudioBanks(request, build, progress);
                CookAcousticMaterials(request, build);
                CookProbeBatches(request, build);
                CookBakedReflections(request, build);
                CookBakedPathing(request, build);
                CookVoxelBake(request, build, progress);
                CookOpacityMicromaps(request, build, progress);
                CookWeatherData(request, build, progress);
                CookCelestialTextures(request, build);
                CookReferencedDecalMaterials(request, build, progress);
                const double otherMilliseconds = stage();
                CompilePackagedShaders(request, build, progress);
                const double shaderMilliseconds = stage();
                WriteAndVerifyArchives(request, sceneAssetID, stagingDirectory, build, progress);
                const double archiveMilliseconds = stage();
                DeployRuntimeFiles(request, sceneAssetID, stagingDirectory, progress);
                const double deployMilliseconds = stage();
                char stages[512];
                std::snprintf(stages, sizeof(stages), "Build Game stages (ms, %s): threads %.0f, meshes %.0f, scene %.0f (materials "
                    "and textures %.0f of it), scripts/audio/bakes/voxels %.0f, shaders %.0f, archive commit %.0f, verification "
                    "read-back %.0f, deploy %.0f; total %.0f. Archive appends on the build thread %.0f (inside the stages above).",
                    CookOnPool() ? "pool" : "serial", threadsMilliseconds, meshMilliseconds, sceneMilliseconds,
                    build.surfaceMilliseconds, otherMilliseconds, shaderMilliseconds, stageMilliseconds.commit,
                    archiveMilliseconds - stageMilliseconds.commit, deployMilliseconds, MillisecondsSince(buildStart), build.appendMilliseconds);
                Log::Info(stages);

                progress.Report(.98f, "Publishing validated deployment...");
                // Keep cancellation, destination revalidation, both renames and success reporting
                // under the same lock. No new cancellation window opens after publication.
                std::lock_guard lock(state->mutex);
                Require(!state->cancel, "Build canceled before publication; previous output preserved.");
                CheckDestination(outputDirectory);
                fs::path previousOutput;
                if (fs::exists(outputDirectory))
                {
                    previousOutput = outputDirectory.parent_path() /
                        (outputDirectory.filename().string() + ".previous-" + stagingID->ToString());
                    fs::rename(outputDirectory, previousOutput);
                }
                try
                {
                    fs::rename(stagingDirectory, outputDirectory);
                    stagingDirectory.clear();
                }
                catch (...)
                {
                    if (!previousOutput.empty())
                    {
                        fs::rename(previousOutput, outputDirectory);
                    }
                    throw;
                }
                state->status = {false, true, 1,
                    "Build succeeded: " + UTF8Path(outputDirectory / fs::u8path(request.settings.title + ".exe")) +
                    (previousOutput.empty() ? "" : "; previous output retained at " + previousOutput.string())};
            }
            catch (const std::exception& exception)
            {
                // Only this worker's successfully claimed staging directory may be removed.
                if (ownsStagingDirectory && !stagingDirectory.empty())
                {
                    std::error_code ignored;
                    fs::remove_all(stagingDirectory, ignored);
                }
                std::lock_guard lock(state->mutex);
                state->status = {false, false, 0, exception.what()};
            }
        });
    }
    catch (const std::exception& exception)
    {
        std::lock_guard lock(m_state->mutex);
        m_state->status = {false, false, 0, exception.what()};
        error = exception.what();
        return false;
    }
    return true;
}
}
