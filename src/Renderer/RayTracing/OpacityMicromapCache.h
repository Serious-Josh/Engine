#pragma once

#include "Core/JobPool.h"
#include "Renderer/RayTracing/OpacityMicromapBaker.h"
#include "Renderer/RayTracing/RayTracingAccelerationStructure.h"
#include "Renderer/Texture.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <future>
#include <map>
#include <optional>
#include <memory>
#include <span>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

class BLASMemoryAllocation;
class BLASMemoryPool;
class BottomLevelAccelerationStructure;
class Mesh;

// M5 (opacity micromaps): one opacity-micromap BLAS per (mesh, masked-material signature), baked on first need.
//
// The ray tracing scene asks for an instance's OMM BLAS while it applies opacity flags (Acquire). An entry that is not
// ready yet answers null, and the instance keeps the exact path (its shared BLAS with FORCE_NON_OPAQUE, every candidate
// runs the alpha test): the image is the same, only slower, until the entry is ready. That is also the fallback during
// edits: a cutoff, texture or slot change is another signature, so the instance falls back to the exact test until the new
// entry lands (the role DISABLE_OMMS plays in the design, without keeping the stale BLAS).
//
// An entry's way, each step one submission of the cache's own command list on the direct queue, polled per frame:
//   1. Key: the mesh's vertex and index buffers and each opacity texture's mip 0 are read back, and a SHA-256 key is formed
//      from them with the cutoffs, the format and the bake settings.
//   2. Bake (disk cache miss): the OMM SDK's GPU baker runs once per masked submesh; the results are read back, merged into
//      one micromap array and per-triangle index buffer (non-masked submeshes fully opaque), and written to
//      <cache directory>/<key>.omm. A hit skips the bake and the baker.
//   3. Build: the merged data is uploaded, the OMM array built (NVAPI) into BLAS pool memory, and the BLAS built with the
//      micromaps linked, then compacted. The entry is ready when the compacted copy completed; the cache's revision then
//      changes so the scene asks again.
// The scene budget (64 MiB of micromap data, a warning at 32 MiB) lowers an entry's maximum subdivision level when it does
// not fit (9, 7, 5, 3, 1); an entry that still does not fit keeps the exact test.
//
// Entries the scene no longer asks for are retired, and destroyed only after the frame queue completed every submission
// that could reference them. Not thread safe: the render thread only.
class OpacityMicromapCache
{
public:
    // One material table entry as the bake sees it (published GPU values).
    struct MaterialInput
    {
        bool masked = false;
        // Forward transparency: the material renders forward (F0: uniform opacity 0, so no ray hits it), and F4 Cutout
        // shadows: a forward material with shadow mode Cutout, baked with its real opacity where every submesh of the slot
        // list is forward (the instance is traced by shadow rays only) and left undecided otherwise (-3, the any-hit alpha
        // test tells shadow rays from the others).
        bool forward = false;
        bool cutout = false;
        // P-03 path-traced glass: no micromap for a mesh using it (the exact any-hit test for every ray: a 2-state micromap,
        // forced by some libraries, has no undecided state, so it would drop the glass for path rays or for shadow rays).
        bool noMicromap = false;
        // The opacity texture (null: uniform opacity), its lease and its tracked state at publication.
        ID3D12Resource* texture = nullptr;
        // A texture index the renderer could not resolve to its Texture: the material keeps the exact test.
        bool textureUnresolved = false;
        Texture::Dependency lease;
        D3D12_RESOURCE_STATES textureState = D3D12_RESOURCE_STATE_COMMON;
        float opacityCutoff = 0.5f;
        float geometryOpacity = 1.0f;
        // The material's texture coordinate transform (GPUMaterial::uvTransform), part of the entry identity. A textured
        // material with a non-identity transform is never baked (the renderer marks it textureUnresolved).
        float uvTransform[4] = {1.0f, 1.0f, 0.0f, 0.0f};
    };

    struct Statistics
    {
        std::size_t entries = 0;
        std::size_t ready = 0;
        std::size_t failed = 0;
        std::uint64_t dataBytes = 0;
        std::uint64_t arrayBytes = 0;
        std::uint64_t blasBytes = 0;
        std::uint64_t bakes = 0;
        std::uint64_t diskHits = 0;
    };

    OpacityMicromapCache();
    ~OpacityMicromapCache();
    OpacityMicromapCache(const OpacityMicromapCache&) = delete;
    OpacityMicromapCache& operator=(const OpacityMicromapCache&) = delete;

    // Enabled when the device honours OMMs (GraphicsDevice::SupportsOpacityMicromaps) and ENGINE_OMM is not "0". The baker
    // is optional: without it only cached .omm files are used.
    bool Initialize(ID3D12Device5* device, ID3D12CommandQueue* queue, BLASMemoryPool* pool);
    // After the final GPU drain.
    void Shutdown();
    bool IsEnabled() const noexcept { return m_enabled; }

    // Empty: no disk cache.
    void SetCacheDirectory(std::filesystem::path directory);
    // Cooked games: the .omm blobs the cooker shipped (the files of the project's cache), looked up by key before the disk
    // cache. Invalid blobs are skipped with a warning.
    void AddShippedBlobs(std::vector<std::vector<std::byte>> blobs);
    // The cooker's check of a cache file: structure, sizes, indices and its SHA-256.
    static bool IsValidBlob(std::span<const std::byte> bytes);
    // The content key, shared by the GPU path (inputs read back from the GPU) and the cooker (inputs from the cooked mesh and
    // texture payloads), so a cooked game ships exactly the blobs its scenes look up.
    using Digest = std::array<unsigned char, 32>;

    // How a submesh enters the micromaps.
    enum class SubmeshKind : std::uint32_t
    {
        Opaque = 0,   // not masked: special index -2
        Uniform = 1,  // masked without a texture (or a cutoff or opacity that decides alone): -2 or -1
        Textured = 2, // baked
    };

    // A masked submesh's way from its material's published values (MaterialAlphaTest.hlsli's test).
    struct SubmeshRule
    {
        SubmeshKind kind = SubmeshKind::Uniform;
        std::int32_t uniformIndex = -2;
        // Textured only: the SDK's cutoff ("texel > cutoff is opaque") for opacity * texel >= cutoff.
        float sdkCutoff = 0.0f;
    };
    static SubmeshRule MaskedSubmeshRule(float opacityCutoff, float geometryOpacity, bool hasTexture);

    struct KeySubmesh
    {
        std::uint32_t firstIndex = 0;
        std::uint32_t indexCount = 0;
        SubmeshRule rule{SubmeshKind::Opaque, -2, 0.0f};
        // Textured only: the index into KeyInputs::textures (first-use order).
        std::uint32_t texture = 0;
    };

    // An opacity texture's mip 0 as the GPU holds it: rowCount rows of rowBytes, rowPitch apart.
    struct KeyTexture
    {
        std::uint32_t format = 0;
        std::uint64_t width = 0;
        std::uint32_t height = 0;
        std::uint32_t mipLevels = 0;
        const std::uint8_t* rows = nullptr;
        std::uint64_t rowPitch = 0;
        std::uint64_t rowBytes = 0;
        std::uint32_t rowCount = 0;
    };

    struct KeyInputs
    {
        std::uint32_t vertexCount = 0;
        std::uint32_t indexCount = 0;
        // Vertex v's texture coordinate (two floats) at uvs + v * uvStride.
        const std::uint8_t* uvs = nullptr;
        std::uint64_t uvStride = 0;
        // indexCount 32-bit indices.
        const std::uint8_t* indices = nullptr;
        std::span<const KeySubmesh> submeshes;
        std::span<const KeyTexture> textures;
    };

    // The digest of every input (false: SHA-256 unavailable). `summary` (optional) gets per-input digests for the log.
    static bool DigestInputs(const KeyInputs& inputs, Digest& digest, std::string* summary = nullptr);
    // The key of the bake at a maximum subdivision level, and its cache file name (<key>.omm).
    static Digest KeyAtLevel(const Digest& inputDigest, std::uint32_t level);
    static std::string FileName(const Digest& key);
    // The cache file names an instance with these inputs can look up: one per level the scene budget may choose (9, 7, 5,
    // 3, 1). Empty when SHA-256 is unavailable.
    static std::vector<std::string> CandidateFileNames(const KeyInputs& inputs);

    // The published material table. Changes the revision when a masked material's signature changed.
    void SetMaterials(std::vector<MaterialInput> materials);

    // Changes whenever Acquire may answer differently (an entry became ready or failed, materials or meshes changed).
    std::uint64_t GetRevision() const noexcept { return m_revision; }
    // P-17: changes with the revision except when only entries became ready or failed (MarkReady, Fail) or only some
    // materials' signatures changed (SetMaterials): then only the meshes TakeChangedMeshes names, and the meshes drawn with
    // the materials TakeChangedMaterials names, answer differently, so the scene revisits only their instances.
    std::uint64_t GetFullRevision() const noexcept { return m_fullRevision; }
    // The meshes whose entries became ready or failed since the last call (duplicates possible), cleared by the call.
    std::vector<const Mesh*> TakeChangedMeshes() { return std::exchange(m_changedMeshes, {}); }
    // The material table indices whose signatures changed since the last call (duplicates possible), cleared by the call.
    std::vector<unsigned int> TakeChangedMaterials() { return std::exchange(m_changedMaterials, {}); }

    // One opacity-flag pass of the scene: entries not acquired between Begin and End are retired.
    void BeginAcquire();
    // How an instance's masked submeshes reach the rays.
    struct Answer
    {
        // The ready OMM BLAS that replaces the shared one (its geometry non-opaque; the instance needs no flag).
        const BottomLevelAccelerationStructure* bottomLevel = nullptr;
        // Every masked submesh is uniformly solid (no opacity texture, geometry opacity at or above the cutoff): the shared
        // BLAS (opaque geometry) without FORCE_NON_OPAQUE is exact, and no OMM BLAS is built.
        bool opaque = false;
        // Every submesh is uniformly transparent (glass drawn forward): no ray hits the mesh, so its instances are hidden from rays
        // and no OMM BLAS is built.
        bool transparent = false;
        // With bottomLevel: its micromap array (M6: a registry BLAS that adopts bottomLevel's result keeps it alive).
        std::shared_ptr<const BLASMemoryAllocation> array;
        // Foliage wind: with bottomLevel, the micromaps' linkage (array and per-triangle index buffer) and that index buffer,
        // for a BLAS of the same triangles in other positions (a wind pose) to link the same micromaps (they live in UV space).
        RayTracingOpacityMicromapAttachment attachment;
        Microsoft::WRL::ComPtr<ID3D12Resource> micromapIndices;
    };

    // Neither set: not ready, not eligible, or disabled (the exact test); queued when it can become ready.
    // sharedBottomLevel is the mesh's registry BLAS (identity check across mesh replacement).
    // bakeOnly: no answer and no BLAS, only the cache file, once nothing else is left to do (a level of detail nothing uses
    // yet: Build Game ships the files of every level).
    Answer Acquire(const Mesh& mesh, const BottomLevelAccelerationStructure* sharedBottomLevel,
        std::span<const unsigned int> slotMaterials, bool bakeOnly = false);
    // Whether a bakeOnly entry can be made (the Editor, with the baker).
    bool CanBakeToDisk() const;
    void EndAcquire();
    // P-17: a pass over only some meshes' instances (RayTracingSceneResources' partial opacity pass). Their entries that
    // were not acquired between Begin and End are retired, as a full pass retires them; every other entry is left as it is.
    void BeginPartialAcquire() noexcept { ++m_partialPass; }
    void EndPartialAcquire(const std::unordered_set<const Mesh*>& meshes);

    // A mesh's geometry changed (BLAS rebuild): its entries are retired.
    void InvalidateMesh(const Mesh* mesh);
    // The scene adopted another membership: meshes may have left it, so no entry's step is recorded (no mesh is read)
    // until the next opacity pass acquired it again.
    void NoteMembershipReplaced() noexcept { ++m_acquirePass; }

    // Once per frame on the render thread, before the scene's opacity flags are applied: completes finished steps, records
    // and submits the next ones, and destroys retired entries the frame queue no longer references.
    void Advance(std::uint64_t lastSubmittedFrameFence, std::uint64_t completedFrameFence);

    // Scene teardown (the caller drained the GPU): every entry is destroyed.
    void ReleaseEntries();

    Statistics GetStatistics() const;

private:
    struct Entry;

    // One .omm file's contents.
    struct Blob
    {
        Digest key{};
        std::vector<OpacityMicromapBaker::MicromapDesc> descs;
        std::vector<std::int32_t> indices;
        std::vector<std::uint8_t> data;
        std::uint64_t unknownMicroTriangles = 0;
        std::uint64_t knownMicroTriangles = 0;
    };

    static bool ParseBlob(std::span<const std::uint8_t> bytes, Blob& blob);

    // H1 (load hitches): the key step's CPU half, off the render thread: the inputs' digest (SHA-256 over the read-back UVs,
    // indices and texture texels), the key at the entry's initial level and that key's cache file, read and parsed.
    struct KeyHash
    {
        bool digested = false;
        Digest inputDigest{};
        std::string summary;
        Digest key{};
        // Set when the cache directory was read: the parsed file, or empty when there is none or it does not parse.
        bool diskConsulted = false;
        std::optional<Blob> diskBlob;
    };

    static Answer AnswerOf(const Entry& entry);
    // The key readback's layout; returns its size. PrepareKey also creates it, on a worker.
    std::uint64_t LayOutKey(Entry& entry);
    void PrepareKey(Entry& entry);
    void RecordKey(Entry& entry, ID3D12GraphicsCommandList4* list);
    void CompleteKey(Entry& entry);
    void FinishKey(Entry& entry);
    bool RecordBakes(Entry& entry, ID3D12GraphicsCommandList4* list);
    void CompleteBakes(Entry& entry);
    // A loaded entry's usage counts and upload buffers, on a worker; RecordBuild records the build once they are ready.
    void StartBuildInputs(Entry& entry);
    bool RecordBuild(Entry& entry, ID3D12GraphicsCommandList4* list);
    void CompleteBuild(Entry& entry);
    void RecordCompaction(Entry& entry, ID3D12GraphicsCommandList4* list);
    void CompleteCompaction(Entry& entry);
    void MarkReady(Entry& entry);
    void Fail(Entry& entry, const std::string& reason);
    void Retire(std::unique_ptr<Entry> entry);
    void ComputeKey(Entry& entry);
    // diskBlob: the cache file a worker already read for the entry's key (KeyHash), used in place of reading it here.
    bool LoadFromDisk(Entry& entry, std::optional<Blob>* diskBlob = nullptr);
    // The file is hashed, written and flushed on a worker: a flush can take 100 ms. Until it is there, another entry with its key
    // bakes again.
    void StoreToDisk(const Entry& entry);
    void FinishWrites();
    // Releases resources no list uses any more on a worker: the driver can take milliseconds to free one.
    void ReleaseOnWorker(std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> resources);
    std::uint64_t UsedBytes() const;
    void ReleaseGarbage();

    bool m_enabled = false;
    Microsoft::WRL::ComPtr<ID3D12Device5> m_device;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> m_queue;
    BLASMemoryPool* m_pool = nullptr;
    OpacityMicromapBaker m_baker;
    std::filesystem::path m_cacheDirectory;
    std::vector<JobPool::Handle> m_writes;
    std::map<Digest, std::vector<std::byte>> m_shippedBlobs;

    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> m_allocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList4> m_list;
    Microsoft::WRL::ComPtr<ID3D12Fence> m_fence;
    std::uint64_t m_fenceValue = 0;
    bool m_listInFlight = false;

    std::vector<MaterialInput> m_materials;
    std::map<std::vector<std::uint64_t>, std::unique_ptr<Entry>> m_entries;
    std::vector<std::unique_ptr<Entry>> m_retired;
    std::uint64_t m_revision = 1;
    std::uint64_t m_fullRevision = 1;
    std::vector<const Mesh*> m_changedMeshes;
    std::vector<unsigned int> m_changedMaterials;
    std::uint64_t m_acquirePass = 0;
    std::uint64_t m_partialPass = 0;
    bool m_budgetWarned = false;
    // Resources of failed steps that a recorded or in-flight list may still reference (released at its completion).
    std::vector<std::unique_ptr<OpacityMicromapBaker::Job>> m_garbageJobs;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> m_garbage;
    std::vector<std::unique_ptr<BottomLevelAccelerationStructure>> m_garbageBottomLevels;
    std::vector<std::shared_ptr<const BLASMemoryAllocation>> m_garbageArrays;
    Statistics m_totals{};
};
