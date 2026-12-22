#pragma once

#include "Shader.h"
#include "ShaderCompiler.h"
#include "ShaderLibraryCompileWorker.h"
#include "Renderer/PackagedShaderInventory.h"

#include <memory>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <span>
#include <map>

struct ShaderKey
{
    std::string path;
    std::string entryPoint;

    ShaderStage stage = ShaderStage::Vertex;

    bool operator==(const ShaderKey& other) const
    {
        return path == other.path && entryPoint == other.entryPoint && stage == other.stage;
    }
};

struct ShaderKeyHash
{
    size_t operator()(const ShaderKey& key) const
    {
        size_t pathHash = std::hash<std::string>()(key.path);
        size_t entryPointHash = std::hash<std::string>()(key.entryPoint);
        size_t stageHash = std::hash<int>()(static_cast<int>(key.stage));

        return pathHash ^ (entryPointHash << 1) ^ (stageHash << 2);
    }
};

// What one CookBootstrap produced.
struct ShaderBootstrapStatistics
{
    std::size_t shaders = 0;
    std::size_t libraries = 0;
    std::size_t optionalLibraries = 0;
    std::size_t libraryCacheHits = 0;
    // Startup work (4.4): graphics and compute shaders served by the persistent DXIL cache, and the cook's thread count.
    std::size_t shaderCacheHits = 0;
    unsigned int threads = 0;
    std::uint64_t bytes = 0;
    std::uint64_t largestRecordBytes = 0;
    double seconds = 0.0;
};

class ShaderLibrary
{
    public:
    ShaderLibrary() = default;
    ShaderLibrary(const ShaderLibrary&) = delete;
    ShaderLibrary& operator=(const ShaderLibrary&) = delete;

    bool Initialize(const std::filesystem::path& shaderRoot);
    void Shutdown();

    // The loose shader directory (empty for a packaged bootstrap, which has no shader sources).
    const std::filesystem::path& GetShaderRoot() const noexcept
    {
        return m_shaderRoot;
    }
    bool InitializePackaged(std::span<const std::byte> payload);

    // The shader bootstrap limits InitializePackaged admits. Cooked-game port: raised from 256 records and 64 MiB for
    // ReSTIR PT Enhanced's kernels, their SHARC twins and OpenPBR's larger DXR libraries. 256 MiB was the archive's
    // largest entry before M-14 and stays the bootstrap loader's budget.
    static constexpr std::size_t MaximumBootstrapRecords = 512;
    static constexpr std::size_t MaximumBootstrapRecordBytes = 16 * 1024 * 1024;
    static constexpr std::size_t MaximumBootstrapBytes = 256 * 1024 * 1024;

    // Offline authoring only. Compiles the renderer's packaged inventory (PackagedShaderInventory) with the arguments
    // the runtime uses, libraries through the persistent DXIL cache. Throws when any entry fails or a limit is exceeded.
    static std::vector<std::byte> CookBootstrap(
        const std::filesystem::path& root,
        std::span<const PackagedShaderEntry> shaders,
        std::span<const PackagedLibraryEntry> libraries,
        ShaderBootstrapStatistics* statistics = nullptr);

    bool IsPackaged() const
    {
        return m_packaged;
    }

    // Whether the packaged bootstrap holds the library at path (its runtime key). Always false outside packaged games.
    bool HasPackagedLibrary(const std::filesystem::path& path) const
    {
        return m_packaged && m_packagedBytecode.contains(path.generic_string() + ":library");
    }

    // Whether the packaged bootstrap holds the shader (its runtime key, as Load looks it up). Always false outside packaged
    // games. Lets a pass pick a variant Build Game may have left out (SHARC's twins without SHARC's headers).
    bool HasPackagedShader(const std::string& path, const std::string& entryPoint, ShaderStage stage) const
    {
        return m_packaged &&
            m_packagedBytecode.contains(path + ":" + entryPoint + ":" + std::to_string(static_cast<int>(stage)));
    }

    // PS.5B.1: the cooked library at path, the packaged counterpart of compiling it. On failure problem says whether it
    // "is not in this game's shaders", "is corrupt (...)" or "is incompatible (...)". Never logs.
    bool AcquirePackagedLibrary(const std::filesystem::path& path, ShaderLibraryCompileResult& output,
        std::string& problem) const;

    // "path:entry:stage" of every graphics or compute shader loaded this session (inventory verification).
    std::vector<std::string> GetLoadedShaderKeys() const;
    // M0c.5 Stage 5.3: moves another library's compiled shaders into this one (render thread only, with the other library no
    // longer used elsewhere). Keys this library already holds keep its own shader; Shader pointers into either stay valid.
    std::size_t AdoptShaders(ShaderLibrary& other);

    Shader* Load(const ShaderDescription& description);

    // p2b live working color space switch: compiles every shader this library holds again with the current arguments (the
    // working color space's define) and replaces its bytecode in place, so Shader pointers held anywhere stay valid and
    // pipelines created from them later get the new code. Returns how many failed (those keep their old bytecode).
    std::size_t RecompileShaders();
    std::size_t GetShaderCount() const
    {
        return m_shaders.size();
    }

    bool CompileLibrary(
        const std::filesystem::path& path,
        ShaderLibraryCompileResult& output);

    // Resolves a library for the async compile worker and counts it as a DXC library compilation. False
    // for packaged bytecode, which never compiles.
    bool CreateLibraryCompileRequest(
        const std::filesystem::path& path,
        ShaderLibraryCompileRequest& request);

    // True when compiling the library at path again would read identical inputs with the same profile, so
    // its bytecode can be reused. Packaged bytecode is immutable for the session.
    bool IsLibraryCurrent(
        const std::filesystem::path& path,
        const ShaderLibraryCompileResult& library) const;

    // DXC library compilations this session (packaged lookups excluded).
    // M0c.5 Stage 5.4: raster/compute loads answered by the persistent cache, and those compiled by DXC.
    unsigned int GetShaderCacheHitCount() const
    {
        return m_cacheHits;
    }
    unsigned int GetShaderCompileCount() const
    {
        return m_compiles;
    }
    unsigned int GetLibraryCompileCount() const
    {
        return m_libraryCompileCount;
    }

    private:
    unsigned int m_libraryCompileCount = 0;
    unsigned int m_cacheHits = 0;
    unsigned int m_compiles = 0;
    bool m_packaged = false;
    std::map<std::string, std::vector<char>> m_packagedBytecode;
    ShaderCompiler m_compiler;

    std::filesystem::path m_shaderRoot;

    std::unordered_map<ShaderKey, std::unique_ptr<Shader>, ShaderKeyHash> m_shaders;
};
