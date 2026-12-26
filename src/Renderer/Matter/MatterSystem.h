#pragma once

#include "Math/Matrix4.h"
#include "Math/Vector3.h"
#include "Renderer/AirField.h"
#include "Renderer/Buffer.h"
#include "Renderer/ComputePipeline.h"
#include "Renderer/Matter/MatterFrame.h"
#include "Renderer/Matter/MatterReference.h"
#include "Renderer/Pipeline.h"

#include <array>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

class DepthBuffer;
class DescriptorHeap;
class RenderTarget;
class Shader;
class ShaderLibrary;
class UploadBuffer;

// Matter MP0 (build/matter/Matter_Design_MP0_Extract.md): the renderer's particle system. The scene hands it the frame's volumes and
// emitters (SetFrame); it keeps each volume's pool range and each emitter's spawn clock, records the simulation right after AIR (on
// AIR's compute list when AIR runs there, else on the frame list), and on the frame list after AIR's split the depth snapshot, the
// light pass and the sort, then one sprite draw per visible volume inside the forward transparency pass.
//
// Nothing is created and nothing is recorded until a frame has a volume (zero cost when unused); ENGINE_MATTER=0 keeps it off
// entirely (the scene captures nothing, the renderer never calls in).
//
// GPU resource states: the pool's buffers are only ever used as unordered-access views, in every stage, through implicit promotion
// from COMMON (buffers decay to COMMON at the end of every ExecuteCommandLists), so no barrier but UAV barriers names them. The
// arguments buffer is transitioned explicitly, and every block of Matter work leaves it in COMMON. The depth snapshots are
// simultaneous-access textures (written by a copy, read by the next frame's simulation, on either queue).
class MatterSystem
{
public:
    // ENGINE_MATTER=0 turns Matter off (read once).
    static bool EnabledByEnvironment();
    // MP5 (MD9): the ember lights a frame with glowing particles reserves: ENGINE_MATTER_EMBER_LIGHTS (0-128; 0 turns them off), else
    // MatterGpu::Ember::DefaultLights.
    static std::uint32_t EmberLightsByEnvironment();
    // MP3c: the enclosed air's fill light (0-1), shared by the AIR mist (EditorMistPass) and the sprites (ENGINE_MIST_INDOOR_FILL).
    // AIR humidity H0: 0 unless ENGINE_MIST_AMBIENT_LEGACY=1 (MistLightingModel.h).
    static float IndoorFill();

    void SetFrame(MatterFrameInput&& input);
    // MP6 feedback 2: the global pool's size (MatterGpu::MinimumPoolCapacity to MaximumPoolCapacity). A change releases the pool
    // and its particles (the caller has drained the GPU); the next simulated frame allocates the new size.
    void SetPoolCapacity(std::uint32_t capacity);
    std::uint32_t GetPoolCapacity() const noexcept
    {
        return m_poolCapacity;
    }
    bool IsInitialized() const noexcept
    {
        return m_initialized;
    }
    // The frame has a volume to simulate.
    bool HasWork() const noexcept
    {
        return !m_input.volumes.empty();
    }

    // MP3a (MD21): the frame puts something into AIR (aerosols; MP3: a Fold edge or fold distance, an Unfold volume, a two-way or
    // heating emitter), and the descriptor of the AIR source buffer it goes through (UINT32_MAX before Matter's first recorded frame).
    // The Renderer hands it to AIR (AirFrameRequest::matterSources) only then.
    bool UsesAirSources() const noexcept
    {
        return m_usesAirSources && !m_input.volumes.empty();
    }

    // AIR fix A: whether this frame's sources can carry heat into the air (an emitter with air heating, or two-way particles, which
    // exchange heat with it). The Renderer passes it to AIR (AirFrameRequest::matterHeating) so the heated air is buoyant.
    bool HeatsAir() const noexcept
    {
        return UsesAirSources() && m_heatsAir;
    }

    // AIR humidity H3: the frame's Matter Surface boxes (AIR's surface skin reads their temperatures and thermal masses) and the
    // substance row AIR's skin deposits become (a liquid water substance that changes phase, folds into the air and wets surfaces;
    // MatterGpu::NoRow: none).
    const std::vector<MatterTemperatureBox>& TemperatureBoxes() const noexcept
    {
        return m_input.temperatureBoxes;
    }

    std::uint32_t SkinWaterRow() const noexcept;

    // AIR humidity H4: the accumulation volume (SetAccumulation) for the skin's drying.
    AirSkinWetness SkinWetness() const noexcept;

    std::uint32_t AirSourceIndex() const noexcept
    {
        return m_initialized ? m_sources.GetUAVDescriptorIndex() : UINT32_MAX;
    }

    // MP3a: AIR's mist this frame (its current pieces' SRVs; valid 0 without mist), and whether AIR applies the source buffer (the folds
    // are counted but lost otherwise). Before RecordSimulation.
    void SetAirMist(const AirMistBinding& mist, bool sourcesApplied) noexcept
    {
        m_mist = mist;
        m_sourcesApplied = sourcesApplied;
    }

    void Shutdown();
    // The depth snapshots (render extent): at a resize, while the GPU is idle.
    void ReleaseSizeDependent();

    // After AIR's own work on `list` (AIR's compute list or the frame list). Returns false when nothing was recorded.
    bool RecordSimulation(ID3D12Device* device, ID3D12GraphicsCommandList* list, DescriptorHeap& heap, ShaderLibrary& shaders,
        UploadBuffer& upload, unsigned int frameIndex, const Vector3& camera, const AirFieldBinding& air, bool computeQueue);

    // The volumes to draw this frame (box in the view), with their sort centre (the box's point nearest the camera) and world
    // bounds. Valid after RecordSimulation.
    struct VolumeDraw
    {
        std::uint32_t activeIndex = 0;
        float centre[3] = {};
        float boundsMin[3] = {};
        float boundsMax[3] = {};
        // MP2: a substance drawn in the volume has droplet lenses (the draw reads the glass color copy: it refracts).
        bool lens = false;
    };
    void CollectDraws(const Matrix4& cullViewProjection, std::vector<VolumeDraw>& draws);

    struct PrepareView
    {
        Vector3 camera;
        // Camera-relative (the view's rotation only): unjittered and as the frame rasterizes (jittered).
        Matrix4 viewProjection;
        Matrix4 drawViewProjection;
        Vector3 right;
        Vector3 up;
        float pixelScale = 1.0f;
        std::uint32_t renderSize[2] = {0, 0};
        std::uint32_t environmentIrradiance = UINT32_MAX;
        std::uint32_t hazeVisibility = UINT32_MAX;
        Vector3 sunDirectionToLight{0.0f, 1.0f, 0.0f};
        Vector3 sunRadiance{0.0f, 0.0f, 0.0f};
        // The forward pass's color target.
        DXGI_FORMAT colorFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
        // MP1: the G-buffer's material target (its roughness gives the collisions' receiver class; null: default class) and the
        // scene's TLAS (the hero particles' rays; 0: none traced).
        RenderTarget* material = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS topLevel = 0;
        // MP2: GPU units per cd/m^2 (Photometry::RenderScale: the blackbody glow), the lens's shutter angle (degrees; the streaks),
        // the previous frame's unjittered view projection (world; valid when hasPrevious) for the motion vectors, the Editor's Matter
        // draw mode (MatterGlobalsGpu::drawMode) and whether hero particles trace sun shadow rays.
        float emissionScale = 0.0f;
        float shutterAngle = 360.0f;
        Matrix4 previousViewProjection;
        bool hasPrevious = false;
        std::uint32_t drawMode = 0;
        // The draw modes' colors are display values: divided by the frame's exposure multiplier (the tone mapper's), else a heat
        // color of 0.5 vanishes under a sunlit exposure.
        float drawModeScale = 1.0f;
        bool sunShadows = true;
    };

    // On the frame list after AIR's split, before the forward pass binds its targets: the depth and material snapshots (for the next
    // frame's collisions), the hero particles' rays (MP1), the light pass and the sort. Once a frame; false when there is nothing to draw.
    bool RecordPrepare(ID3D12Device* device, ID3D12GraphicsCommandList* list, DescriptorHeap& heap, UploadBuffer& upload,
        DepthBuffer& depth, const PrepareView& view);
    bool IsPreparedThisFrame() const noexcept
    {
        return m_prepared;
    }

    // MP3b (Josh's feedback #3): the sprites drawn after upscaling, at the output extent. DLSS and Ray Reconstruction remove sprites a
    // few pixels across that their guides do not show (grains on the floor vanished even at 2 m), so on reconstructed frames the
    // particles are prepared before upscaling as before (the collisions' depth snapshot stays at the render extent) and drawn over the
    // reconstructed color: these replace the draw constants' view (unjittered), pixel scale and extent. After RecordPrepare, before the
    // After upscaling recording; false when nothing was prepared this frame.
    struct OutputView
    {
        Matrix4 drawViewProjection;
        float pixelScale = 1.0f;
        std::uint32_t renderSize[2] = {0, 0};
    };
    bool SetOutputView(ID3D12GraphicsCommandList* list, UploadBuffer& upload, const OutputView& view);

    // MP2: inside the forward recording, after its Begin built the tile lists and before the first sprite draw: the tile Lights added
    // to the particles' light. Once a frame.
    void RecordTileLights(ID3D12GraphicsCommandList* list, D3D12_GPU_VIRTUAL_ADDRESS forwardConstants);

    enum class DrawKind : std::uint8_t
    {
        Shade,
        // MP2: the motion vectors (the forward pass's motion draws, into its front-layer motion target).
        Motion
    };

    // One volume's sprites, with the forward pass's targets bound; `forwardConstants` the pass constants (b4). MP2: true when the
    // volume drew into the half-resolution soft target instead (its targets and viewport bound): the caller binds its targets and
    // viewport again, then calls RecordComposite.
    // mp3c (glass split): which particles a draw keeps, against the forward pass's front-layer depth (the nearest transparent).
    enum class GlassSide : std::uint8_t
    {
        All,
        // Behind the nearest glass (the recording before upscaling: the glass drawn after refracts them).
        Behind,
        // In front of it, or where there is none (the recording after upscaling).
        Front
    };

    struct GlassSplit
    {
        GlassSide side = GlassSide::All;
        // The front-layer depth's SRV (RG32F, x the nearest transparent's order) and its size; unused with All.
        std::uint32_t frontDepth = UINT32_MAX;
        std::uint32_t size[2] = {0, 0};
    };

    bool RecordDraw(ID3D12GraphicsCommandList* list, std::uint32_t activeIndex, D3D12_GPU_VIRTUAL_ADDRESS forwardConstants,
        DrawKind kind = DrawKind::Shade, const GlassSplit& glass = {});
    // MP2: the soft target composited over the bound color target (a full-screen triangle, in the volume's sort place).
    void RecordComposite(ID3D12GraphicsCommandList* list, D3D12_GPU_VIRTUAL_ADDRESS forwardConstants);
    // MP2: whether any volume drawn this frame writes motion vectors (a Ray Reconstruction frame then takes the front-layer motion).
    bool HasPreparedDraws() const noexcept
    {
        return m_prepared && !m_volumeRows.empty();
    }
    // After the forward pass: the arguments buffer back to COMMON.
    void FinishDraws(ID3D12GraphicsCommandList* list);

    const MatterStatistics& GetStatistics() const noexcept
    {
        return m_statistics;
    }

    // MP4 (design §9): the accumulation volume the surface kernels read (lift, beads, the dust and snow ceilings): its pool and hash
    // SRVs, longest probe and hash slot mask (UINT32_MAX pool: nothing resident). Before RecordSimulation.
    void SetAccumulation(std::uint32_t pool, std::uint32_t hash, std::uint32_t probe, std::uint32_t mask) noexcept
    {
        m_accumulationPool = pool;
        m_accumulationHash = hash;
        m_accumulationProbe = probe;
        m_accumulationMask = mask;
    }

    // MP4: the frame's surface writes are live (a game session): only then do the kernels read the accumulation.
    bool SurfacesLive() const noexcept
    {
        return m_input.surfacesLive && !m_input.volumes.empty();
    }

    // MP4: a substance of the frame leaves impact marks (the decal spawn queue is then needed), and the queue's UAV (UINT32_MAX: none).
    bool WantsDecalQueue() const noexcept;
    void SetDecalQueue(std::uint32_t uav) noexcept
    {
        m_decalQueue = uav;
    }

    // MP4: the surface records read back since the last call (splats and canvas dabs, oldest frame first).
    void TakeSurfaceRecords(std::vector<MatterSurfaceRecordGpu>& records)
    {
        records.swap(m_surfaceRecords);
        m_surfaceRecords.clear();
    }

    // MP5 (design 10.7, MD9): the frame's volumes can make glowing particles (an emitter's hottest spawn temperature reaches
    // MatterGpu::Ember::GlowKelvin, or its substance burns): the light table then reserves the ember block.
    bool EmberLightsWanted() const noexcept;

    // MP5: the ember lights this frame's simulation selects (0: none; at most MatterGpu::Ember::MaximumLights), the GPU units per cd
    // (Photometry::RenderScale, the glow's scale) and the renderer's recording serial. Before RecordSimulation.
    void SetEmberLights(std::uint32_t lights, float emissionScale, std::uint64_t recordingSerial) noexcept
    {
        m_emberLights = (std::min)(lights, MatterGpu::Ember::MaximumLights);
        m_emberEmissionScale = emissionScale;
        m_emberSerial = recordingSerial;
    }

    // MP5: the record set (MatterGpu::Ember::RecordSetBytes, `lights` records from offset 0) the light table publication copies into
    // its ember block: the newest set an earlier recording wrote with the same light count (never this recording's, which another
    // queue may still be writing), or null (the block keeps the placeholders). Copy-source use on the frame list is promoted from COMMON.
    ID3D12Resource* EmberRecordsForPublication(std::uint32_t lights, std::uint64_t recordingSerial) const noexcept;

    // MP5 (design 12.1, MD12): the impact audio frames read back since the last call (oldest first; at most a few kept).
    // MP6 (design 12.2, Save State): reads these volumes' live particles back (on the next simulated frame's list); TakeSaveCapture
    // hands them over once the GPU is done (false until then, or with none asked for). A volume not running then gives no entry.
    void RequestSaveCapture(std::vector<std::uint64_t> keys);
    bool IsSaveCapturePending() const noexcept
    {
        return !m_saveRequest.empty() || m_saveCapture.recorded;
    }
    bool TakeSaveCapture(std::vector<MatterSavedVolume>& volumes);
    // Saved particles to put back (substance: this frame's row), each into its volume as soon as that volume runs (a few thousand a
    // frame). Replaces anything still queued.
    void QueueRestore(std::vector<MatterSavedVolume> volumes);

    void TakeAudioFrames(std::vector<MatterAudioFrame>& frames)
    {
        frames.swap(m_audioFrames);
        m_audioFrames.clear();
    }

private:
    bool Initialize(ID3D12Device* device, DescriptorHeap& heap, ShaderLibrary& shaders);
    bool EnsureSnapshots(ID3D12Device* device, DescriptorHeap& heap, std::uint32_t width, std::uint32_t height);
    void CollectStatistics(unsigned int frameIndex);
    void TransitionArguments(ID3D12GraphicsCommandList* list, D3D12_RESOURCE_STATES state);
    MatterGlobalsGpu BaseGlobals() const;
    // MP2: one pipeline per (kind, color format): the sprites, their motion, the soft target's light and transmittance passes, the
    // soft target's composite.
    enum class PipelineKind : std::uint8_t
    {
        Shade,
        Motion,
        SoftLight,
        SoftTransmittance,
        Composite
    };
    const Pipeline* DrawPipelineFor(ID3D12Device* device, PipelineKind kind, DXGI_FORMAT format);
    bool EnsureSoftTargets(ID3D12Device* device, DescriptorHeap& heap, std::uint32_t width, std::uint32_t height);
    void UploadBlackbody(ID3D12GraphicsCommandList* list, UploadBuffer& upload);

    struct VolumeSlot
    {
        std::uint64_t key = 0;
        std::uint32_t base = 0;
        std::uint32_t capacity = 0;
        bool used = false;
        bool placed = false;
        bool resetPending = false;
        std::uint64_t seenFrame = 0;
        // MP1: which live list holds the particles, the camera their positions are relative to, the seconds not yet simulated (a
        // tier that skips frames sums them), this frame's tier, and the last live count read back (shown while frozen).
        std::uint32_t parity = 0;
        Vector3 camera;
        bool cameraValid = false;
        float pendingSeconds = 0.0f;
        MatterReference::Tier tier = MatterReference::Tier::Full;
        std::uint32_t lastLive = 0;
        // MP6 (design 12.2): the volume as last given (a Fold volume whose level unloads runs once more as it was, folding every
        // particle into AIR's mist, before its range goes), and whether that last run happened.
        MatterVolumeInput last;
        bool retired = false;
    };

    struct EmitterState
    {
        std::uint32_t slot = 0;
        MatterReference::SpawnClock clock;
        std::uint64_t seenFrame = 0;
        // MP1: real particles spawned but not yet emitted as a whole cluster.
        std::uint32_t clusterCarry = 0;
    };

    MatterFrameInput m_input;
    MatterStatistics m_statistics;
    // MP3a: the frame uses the AIR source buffer (UsesAirSources), AIR's mist, and the buffer (MatterReference::AerosolSource*).
    bool m_usesAirSources = false;
    // AIR fix A: HeatsAir.
    bool m_heatsAir = false;
    AirMistBinding m_mist;
    bool m_sourcesApplied = false;
    Buffer m_sources;

    bool m_initialized = false;
    bool m_failed = false;
    ComputePipeline m_resetPipeline;
    ComputePipeline m_argumentsPipeline;
    ComputePipeline m_updatePipeline;
    ComputePipeline m_emitPipeline;
    ComputePipeline m_postPipeline;
    ComputePipeline m_clearBinsPipeline;
    ComputePipeline m_lightPipeline;
    ComputePipeline m_prefixPipeline;
    ComputePipeline m_scatterPipeline;
    ComputePipeline m_countersPipeline;
    ComputePipeline m_splashPipeline;
    ComputePipeline m_rayPipeline;
    ComputePipeline m_tileLightsPipeline;
    // MP4: the surface buffer's clear and the deposit hash's merge.
    ComputePipeline m_surfaceClearPipeline;
    ComputePipeline m_surfaceMergePipeline;
    // AIR humidity H3: CSMatterSkinDeposit, and this frame's water row for it (MatterGpu::NoRow: AIR lists nothing this frame).
    ComputePipeline m_skinDepositPipeline;
    std::uint32_t m_skinWaterRow = 0xFFFFFFFFu;
    static constexpr std::uint32_t SkinListCapacity = 4096;
    // MP5: the ember clusters' clear, binning and light selection, and the impact audio buffer's clear.
    ComputePipeline m_emberClearPipeline;
    ComputePipeline m_emberBinPipeline;
    ComputePipeline m_emberSelectPipeline;
    ComputePipeline m_audioClearPipeline;
    // MP6 (design §11): the weather volume's shelter grids, written in turn on the frame list (MatterCollide.hlsl).
    ComputePipeline m_shelterPipeline;
    std::array<Buffer, 2> m_shelter;
    std::uint32_t m_shelterNext = 0;
    // The grid the next simulation reads (written by the last prepare) and the one this frame's prepare writes.
    struct WeatherGrid
    {
        bool valid = false;
        std::uint32_t buffer = 0;
        float origin[2] = {0.0f, 0.0f};
        float fall[3] = {0.0f, -1.0f, 0.0f};
        float top = 0.0f;
    };
    WeatherGrid m_weatherRead;
    WeatherGrid m_weatherWrite;
    // The spawn threads carried to the next frame, and the weather volume key primed (filled whole when it first runs).
    double m_weatherCarry = 0.0;
    std::uint64_t m_weatherPrimedKey = 0;
    // This frame's weather volume (0: none) and the direction its drops fall (the wind plus the mean fall speed; the shelter rays).
    std::uint64_t m_weatherKey = 0;
    Vector3 m_weatherFall{0.0f, -1.0f, 0.0f};
    void ApplyWeatherGlobals(MatterGlobalsGpu& globals, const WeatherGrid& grid) const;
    // MP6 (design 12.2): a Fold volume simulated last frame is no longer given (it runs once more, folding its particles).
    bool FoldRetirementPending() const;
    // MP6 (design 12.2, Save State): the volumes asked for, the capture recorded (its readback, frame and layout), saved particles
    // waiting for their volume.
    std::vector<std::uint64_t> m_saveRequest;
    struct SaveCapture
    {
        bool recorded = false;
        std::uint64_t frame = 0;
        unsigned int frameIndex = 0;
        Microsoft::WRL::ComPtr<ID3D12Resource> readback;
        struct Volume
        {
            std::uint64_t key = 0;
            std::uint32_t capacity = 0;
            std::uint64_t offset = 0;
            Vector3 camera;
        };
        std::vector<Volume> volumes;
    };
    SaveCapture m_saveCapture;
    std::vector<MatterSavedVolume> m_saveResult;
    bool m_saveReady = false;
    std::vector<MatterSavedVolume> m_restoreQueue;
    void RecordSaveCapture(ID3D12Device* device, ID3D12GraphicsCommandList* list, unsigned int frameIndex);
    void ReadSaveCapture(unsigned int frameIndex);
    struct DrawPipeline
    {
        Pipeline pipeline;
        PipelineKind kind = PipelineKind::Shade;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        bool failed = false;
    };
    std::vector<std::unique_ptr<DrawPipeline>> m_drawPipelines;
    const Shader* m_drawVertex = nullptr;
    const Shader* m_drawPixel = nullptr;
    const Shader* m_motionPixel = nullptr;
    const Shader* m_compositeVertex = nullptr;
    const Shader* m_compositePixel = nullptr;
    ID3D12Device* m_device = nullptr;
    DXGI_FORMAT m_drawFormat = DXGI_FORMAT_UNKNOWN;
    Microsoft::WRL::ComPtr<ID3D12CommandSignature> m_dispatchSignature;
    Microsoft::WRL::ComPtr<ID3D12CommandSignature> m_drawSignature;

    Buffer m_particleA;
    Buffer m_particleB;
    Buffer m_particleC;
    Buffer m_particleD;
    Buffer m_rayRequests;
    Buffer m_splashRequests;
    Buffer m_radiance;
    Buffer m_freeStack;
    Buffer m_liveA;
    Buffer m_liveB;
    Buffer m_sorted;
    Buffer m_keys;
    Buffer m_volumeState;
    Buffer m_histogram;
    Buffer m_emitterCounts;
    Buffer m_arguments;
    Buffer m_sortBins;
    Buffer m_offsets;
    // MP2: the blackbody table (MatterGpu::BlackbodyEntries float4) and the working space it was built for.
    Buffer m_blackbody;
    int m_blackbodySpace = -1;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_statisticsReadback;
    const std::uint8_t* m_statisticsMapped = nullptr;
    std::uint64_t m_gpuBytes = 0;
    // MP4: the surface buffer (MatterGpu::Surface), its readback (a MatterGpu::Surface::ReadbackBytes slot per frame index), whether
    // it still needs its first clear, the accumulation binding, the decal queue and the records read back.
    Buffer m_surfaces;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_surfaceReadback;
    const std::uint8_t* m_surfaceMapped = nullptr;
    bool m_surfacesCleared = false;
    std::uint32_t m_accumulationPool = UINT32_MAX;
    std::uint32_t m_accumulationHash = UINT32_MAX;
    std::uint32_t m_accumulationProbe = 0;
    std::uint32_t m_accumulationMask = 0;
    std::uint32_t m_decalQueue = UINT32_MAX;
    std::vector<MatterSurfaceRecordGpu> m_surfaceRecords;

    // MP5: the ember cluster buffer (MatterGpu::Ember), the two record sets (each written by one simulation, read by a later frame's
    // light table publication), the recording serial and light count each was written with, and this frame's request.
    Buffer m_embers;
    std::array<Buffer, 2> m_emberRecords;
    std::array<std::uint64_t, 2> m_emberRecordSerial{0, 0};
    std::array<std::uint32_t, 2> m_emberRecordLights{0, 0};
    std::array<bool, 2> m_emberRecordWritten{false, false};
    std::uint32_t m_emberLights = 0;
    float m_emberEmissionScale = 0.0f;
    std::uint64_t m_emberSerial = 0;
    // MP5: the impact audio buffer (MatterGpu::Audio), whether it still needs its first clear, the readback of each frame's ember header
    // (16 bytes) and audio buffer, and the audio frames read back.
    Buffer m_audio;
    bool m_audioCleared = false;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_eventReadback;
    const std::uint8_t* m_eventMapped = nullptr;
    std::vector<MatterAudioFrame> m_audioFrames;

    // The depth snapshots, by frame parity (R32_TYPELESS, simultaneous access), and the camera each was taken with.
    struct Snapshot
    {
        Microsoft::WRL::ComPtr<ID3D12Resource> texture;
        std::uint32_t srv = UINT32_MAX;
        // MP1: the G-buffer material copy (R8G8B8A8_TYPELESS; its alpha the roughness), and whether this frame's copy was taken.
        Microsoft::WRL::ComPtr<ID3D12Resource> material;
        std::uint32_t materialSrv = UINT32_MAX;
        bool materialValid = false;
        Matrix4 drawViewProjection;
        Vector3 camera;
        std::uint64_t frame = 0;
    };
    std::array<Snapshot, 2> m_snapshots;
    std::uint32_t m_snapshotWidth = 0;
    std::uint32_t m_snapshotHeight = 0;
    DescriptorHeap* m_snapshotHeap = nullptr;

    // MP2: the half-resolution soft target (light RGBA16F, transmittance R16F; half the render extent, rounded up), its render-target
    // views and its state (both kept in the same state).
    Microsoft::WRL::ComPtr<ID3D12Resource> m_softLight;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_softTransmittance;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_softRtvHeap;
    std::uint32_t m_softLightSrv = UINT32_MAX;
    std::uint32_t m_softTransmittanceSrv = UINT32_MAX;
    std::uint32_t m_softWidth = 0;
    std::uint32_t m_softHeight = 0;
    D3D12_RESOURCE_STATES m_softState = D3D12_RESOURCE_STATE_RENDER_TARGET;
    bool m_softFailed = false;
    std::uint32_t m_compositeVolume = UINT32_MAX;

    std::uint32_t m_poolCapacity = MatterGpu::PoolCapacity;
    MatterReference::RangeAllocator m_ranges{MatterGpu::PoolCapacity};
    std::array<VolumeSlot, MatterGpu::MaximumVolumes> m_slots{};
    std::unordered_map<std::uint64_t, std::uint32_t> m_slotByKey;
    std::unordered_map<std::uint64_t, EmitterState> m_emitters;
    // MP6 feedback 3: the spawn clocks of emitters gone from the frame (a level streamed out), resumed where they stopped when the
    // emitter comes back (a burst schedule continues instead of starting over). Paused while parked; at most MaximumParkedClocks,
    // the oldest parked dropped first.
    struct ParkedClock
    {
        MatterReference::SpawnClock clock;
        std::uint32_t clusterCarry = 0;
        std::uint64_t parkedFrame = 0;
    };
    static constexpr std::size_t MaximumParkedClocks = 4 * MatterGpu::MaximumEmitters;
    std::unordered_map<std::uint64_t, ParkedClock> m_parkedClocks;
    void ParkEmitterClock(std::uint64_t key, const EmitterState& state);
    std::vector<std::uint32_t> m_freeEmitterSlots;
    std::uint32_t m_emitterSlotsUsed = 0;
    // MP3: the emitter table (a row per slot in [0, m_emitterSlotsUsed), at least one), rebuilt each simulated frame, uploaded each
    // recorded frame.
    std::vector<MatterEmitterParamsGpu> m_emitterParams;
    D3D12_GPU_VIRTUAL_ADDRESS m_emitterParamsAddress = 0;

    // This frame's simulation: the active volumes (slot per active index), their rows, the uploaded rows and constants.
    std::vector<std::uint32_t> m_activeSlots;
    std::vector<MatterVolumeGpu> m_volumeRows;
    std::vector<std::uint8_t> m_volumeBlend;
    D3D12_GPU_VIRTUAL_ADDRESS m_volumeAddress = 0;
    D3D12_GPU_VIRTUAL_ADDRESS m_substanceAddress = 0;
    D3D12_GPU_VIRTUAL_ADDRESS m_drawGlobals = 0;
    // MP3b: the draw constants RecordPrepare uploaded (SetOutputView uploads a copy with the output view).
    MatterGlobalsGpu m_preparedGlobals{};
    std::uint32_t m_parity = 0;
    std::uint32_t m_simulatedParity = 0;
    bool m_simulated = false;
    bool m_prepared = false;
    std::uint64_t m_frame = 0;
    Vector3 m_previousCamera;
    bool m_previousCameraValid = false;
    Vector3 m_camera;
    // MP2: whether the tile Lights were added this frame, the last prepared camera and frame (the streaks' camera move), the render
    // extent and the descriptor heap of this frame's prepare.
    bool m_tileLit = false;
    Vector3 m_lastPrepareCamera;
    std::uint64_t m_lastPrepareFrame = 0;
    std::uint32_t m_renderSize[2] = {0, 0};
    float m_drawModeScale = 1.0f;
    DescriptorHeap* m_heap = nullptr;
    // MP1: the last frame's cull view-projection and pixel scale (the tiers' visibility), the turbulence's clock, whether any
    // substance of the frame can shatter.
    Matrix4 m_lastCull;
    float m_lastPixelScale = 0.0f;
    bool m_lastCullValid = false;
    float m_time = 0.0f;
    bool m_shatter = false;

    // The slots (and keys) each readback slot's statistics belong to.
    struct ReadbackSlot
    {
        bool pending = false;
        std::vector<std::pair<std::uint32_t, std::uint64_t>> slots;
        std::vector<std::uint32_t> tiers;
        // MP4: the surface header was copied, and the record ring with it (a live frame).
        bool surfaces = false;
        bool surfaceRecords = false;
        // MP5: the ember header and the impact audio buffer were copied; the seconds the frame simulated and its camera's audio cell.
        bool embers = false;
        bool audio = false;
        float seconds = 0.0f;
        std::int32_t cameraCell[3] = {0, 0, 0};
    };
    std::array<ReadbackSlot, 2> m_readbacks;
};
