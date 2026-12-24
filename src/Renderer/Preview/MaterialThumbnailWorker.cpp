#include "Renderer/Preview/MaterialThumbnailWorker.h"

#include "Renderer/ColorSpace.h"
#include "Renderer/Material.h"
#include "Renderer/Preview/MaterialThumbnailValidation.h"
#include "Project/ProjectPaths.h"
#include "Scene/MaterialParameterPropagation.h"
#include "assets/ContentDigestCache.h"
#include "assets/CookedSurface.h"
#include "assets/ProjectAssetResolver.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <stdexcept>

#include <Windows.h>
#include <objbase.h>

namespace
{
    // DirectXTex (BC encode, WIC decode) may create COM objects on this thread.
    struct WorkerCOM
    {
        WorkerCOM()
        {
            initialized = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        }

        ~WorkerCOM()
        {
            if(initialized)
            {
                CoUninitialize();
            }
        }

        bool initialized = false;
    };

    const char* InterpretationName(size_t slot)
    {
        if(slot == 0 || slot == CookedSurface::EmissionTextureSlot || slot == CookedSurface::SubsurfaceTextureSlot)
        {
            return "srgb";
        }

        if(slot == 1)
        {
            return "normal";
        }

        return slot == CookedSurface::OpacityTextureSlot ? "opacity" : "linear";
    }
}

MaterialThumbnailWorker::~MaterialThumbnailWorker()
{
    Stop();
}

std::string MaterialThumbnailWorker::Fingerprint(const ProjectPaths& paths, const ProjectAssetRegistry& registry,
    const MaterialPreviewRequest& request)
{
    const auto id = AssetID::ParseReference(request.materialIdentity);
    const auto material = id ? ProjectAssetResolver::Resolve(paths, registry, *id) : AssetResolution{};

    if(material.status != AssetAvailability::Available)
    {
        throw std::runtime_error("Saved thumbnail material is no longer available.");
    }

    nlohmann::json key = {
        {"project", std::filesystem::canonical(paths.GetRoot()).generic_string()},
        {"material", request.materialIdentity}, {"path", material.resolvedPath.generic_string()},
        {"content", ContentDigestCache::Digest(material.resolvedPath)},
        {"renderVersion", kRenderVersion},
        {"extent", 256}, {"format", "R8G8B8A8_UNORM-display-encoded"}, {"textures", nlohmann::json::array()}
    };

    // Working color space: Rec.2020 renders keep their own thumbnails (Rec.709 keys are unchanged).
    if(ColorSpace::WorkingIsRec2020())
    {
        key["workingColorSpace"] = ColorSpace::Name(ColorSpace::Working());
    }

    // Forward transparency F1: forward materials composite over a checker (their thumbnails before F1 were opaque).
    if(GpuMaterialRendersForward(request.material))
    {
        key["forwardPreview"] = "f1-checker-coverage-transmission";
    }

    // Wall texture walk (2026-12-10): parallax materials' walls changed; other thumbnails keep their fingerprints.
    if(request.material.surfaceDetailMode != 0u && request.material.heightScale != 0.0f)
    {
        key["wallTexture"] = "w1-" + std::to_string(
            (request.material.layerFlags & GpuMaterialLayerFlags::WallTextureMask) >> GpuMaterialLayerFlags::WallTextureShift);
    }

    for(size_t slot = 0; slot < request.textures.size(); ++slot)
    {
        // Opaque materials have no opacity texture and most have no emission or subsurface texture: leaving those empty
        // slots out keeps their saved fingerprints.
        if((slot == CookedSurface::OpacityTextureSlot || slot == CookedSurface::EmissionTextureSlot ||
            slot == CookedSurface::SubsurfaceTextureSlot) && !request.textures[slot])
        {
            continue;
        }

        nlohmann::json texture{{"slot", slot}, {"reference", request.textures[slot]},
            {"interpretation", InterpretationName(slot)}};
        const auto textureID = request.textures[slot] ? AssetID::ParseReference(*request.textures[slot]) : std::nullopt;
        const auto resolved = textureID ? ProjectAssetResolver::Resolve(paths, registry, *textureID) : AssetResolution{};
        texture["status"] = static_cast<int>(resolved.status);
        const auto* record = textureID ? registry.Find(*textureID) : nullptr;

        if(record)
        {
            texture["registeredPath"] = record->relativePath.generic_string();
            texture["type"] = static_cast<int>(record->type);
        }

        if(resolved.status == AssetAvailability::Available)
        {
            texture["path"] = resolved.resolvedPath.generic_string();
            texture["size"] = std::filesystem::file_size(resolved.resolvedPath);
            texture["mtime"] = std::filesystem::last_write_time(resolved.resolvedPath).time_since_epoch().count();
            texture["content"] = ContentDigestCache::Digest(resolved.resolvedPath);
        }

        key["textures"].push_back(std::move(texture));
    }

    return key.dump();
}

void MaterialThumbnailWorker::Submit(Request request)
{
    {
        std::lock_guard lock(m_mutex);

        if(!m_thread.joinable())
        {
            m_stop = false;
            m_thread = std::thread([this]
            {
                Run();
            });
        }

        ++m_outstanding[static_cast<size_t>(request.lane)];
        (request.lane == Lane::Generation ? m_generation : m_revalidation).push_back(std::move(request));
    }

    m_wake.notify_one();
}

void MaterialThumbnailWorker::SubmitStore(StoreRequest request)
{
    {
        std::lock_guard lock(m_mutex);

        if(!m_thread.joinable())
        {
            m_stop = false;
            m_thread = std::thread([this]
            {
                Run();
            });
        }

        ++m_outstandingStores;
        m_stores.push_back(std::move(request));
    }

    m_wake.notify_one();
}

void MaterialThumbnailWorker::StartLocked()
{
    if(!m_thread.joinable())
    {
        m_stop = false;
        m_thread = std::thread([this]
        {
            Run();
        });
    }
}

void MaterialThumbnailWorker::SubmitTexture(TextureRequest request)
{
    {
        std::lock_guard lock(m_mutex);
        StartLocked();
        m_textures.push_back(std::move(request));
    }

    m_wake.notify_one();
}

std::vector<std::uint64_t> MaterialThumbnailWorker::DropQueuedTextures(const std::vector<std::uint64_t>& keep)
{
    std::vector<std::uint64_t> dropped;
    std::lock_guard lock(m_mutex);

    for(auto request = m_textures.begin(); request != m_textures.end();)
    {
        if(std::find(keep.begin(), keep.end(), request->ticket) != keep.end())
        {
            ++request;
            continue;
        }

        dropped.push_back(request->ticket);
        request = m_textures.erase(request);
    }

    return dropped;
}

std::vector<MaterialThumbnailWorker::TextureResult> MaterialThumbnailWorker::TakeTextureResults()
{
    std::lock_guard lock(m_mutex);
    std::vector<TextureResult> taken(std::make_move_iterator(m_textureResults.begin()),
        std::make_move_iterator(m_textureResults.end()));
    m_textureResults.clear();
    return taken;
}

MaterialThumbnailWorker::TextureResult MaterialThumbnailWorker::PrepareTexture(const TextureRequest& request)
{
    TextureResult result;
    result.ticket = request.ticket;

    try
    {
        // No project root: decoded as the Inspector always loaded preview textures (uncompressed, no import cache or .meta
        // writes), only from the requested level down instead of the whole chain.
        ProjectTextureImportContext import;
        import.persistAutoAssignment = false;
        import.range.minimumTopExtent = request.minimumTopExtent;
        auto prepared = std::make_shared<PreparedProjectTexture>();

        if(!PrepareProjectTexture(request.path, request.interpretation, import, *prepared, &result.error))
        {
            return result;
        }

        result.image = std::move(prepared);
    }
    catch(const std::exception& exception)
    {
        result.image.reset();
        result.error = exception.what();
    }

    return result;
}

std::size_t MaterialThumbnailWorker::Outstanding(Lane lane) const
{
    std::lock_guard lock(m_mutex);
    return m_outstanding[static_cast<size_t>(lane)];
}

std::size_t MaterialThumbnailWorker::OutstandingStores() const
{
    std::lock_guard lock(m_mutex);
    return m_outstandingStores;
}

std::vector<MaterialThumbnailWorker::Result> MaterialThumbnailWorker::TakeResults(std::size_t maximum)
{
    std::vector<Result> taken;

    {
        std::lock_guard lock(m_mutex);

        while(!m_results.empty() && taken.size() < maximum)
        {
            Result& result = m_results.front();

            if(result.fromStore)
            {
                --m_outstandingStores;
            }
            else
            {
                --m_outstanding[static_cast<size_t>(result.lane)];
            }

            taken.push_back(std::move(result));
            m_results.pop_front();
        }
    }

    // Room for another prepared result.
    m_wake.notify_one();
    return taken;
}

void MaterialThumbnailWorker::Stop()
{
    {
        std::lock_guard lock(m_mutex);
        m_stop = true;
    }

    m_wake.notify_all();

    if(m_thread.joinable())
    {
        m_thread.join();
    }

    std::lock_guard lock(m_mutex);
    m_generation.clear();
    m_revalidation.clear();
    m_stores.clear();
    m_results.clear();
    m_textures.clear();
    m_textureResults.clear();
    m_outstanding.fill(0);
    m_outstandingStores = 0;
    m_stop = false;
}

void MaterialThumbnailWorker::Run()
{
    WorkerCOM com;

    for(;;)
    {
        std::optional<Request> request;
        std::optional<StoreRequest> store;
        std::optional<TextureRequest> texture;

        {
            std::unique_lock lock(m_mutex);
            m_wake.wait(lock, [this]
            {
                const bool room = m_results.size() < kMaximumPending;
                return m_stop || !m_stores.empty() || !m_textures.empty() ||
                    (room && (!m_generation.empty() || !m_revalidation.empty()));
            });

            if(m_stop)
            {
                return;
            }

            // Captures first (they free GPU readback slots and are cheap), then new thumbnails; revalidation only when no new
            // thumbnail waits, so it never delays one.
            if(!m_textures.empty())
            {
                // Preview textures first: an open Inspector or asset tab is waiting for them.
                texture = std::move(m_textures.front());
                m_textures.pop_front();
            }
            else if(!m_stores.empty())
            {
                store = std::move(m_stores.front());
                m_stores.pop_front();
            }
            else if(!m_generation.empty())
            {
                request = std::move(m_generation.front());
                m_generation.pop_front();
            }
            else
            {
                request = std::move(m_revalidation.front());
                m_revalidation.pop_front();
            }
        }

        if(texture)
        {
            TextureResult prepared = PrepareTexture(*texture);
            std::lock_guard lock(m_mutex);
            m_textureResults.push_back(std::move(prepared));
            continue;
        }

        Result result = store ? Store(std::move(*store)) : Prepare(*request);

        {
            std::lock_guard lock(m_mutex);
            m_results.push_back(std::move(result));
        }
    }
}

MaterialThumbnailWorker::Result MaterialThumbnailWorker::Prepare(const Request& queued)
{
    Result result;
    result.lane = queued.lane;
    result.ticket = queued.ticket;
    result.projectRoot = queued.projectRoot;
    result.id = queued.id;
    result.registry = queued.registry;

    // One parser memo per worker: an unchanged .material is parsed once per session.
    static thread_local MaterialThumbnailValidation validation;

    try
    {
        if(!queued.registry)
        {
            throw std::runtime_error("Thumbnail request has no registry snapshot.");
        }

        ContentDigestCache::OpenProject(queued.projectRoot);
        const ProjectPaths paths(queued.projectRoot);
        const ProjectAssetRegistry& registry = *queued.registry;
        const auto* record = registry.Find(queued.id);
        const auto resolved = ProjectAssetResolver::Resolve(paths, registry, queued.id);

        if(!record || record->type != AssetType::Material || resolved.status != AssetAvailability::Available ||
           _wcsicmp(resolved.resolvedPath.extension().c_str(), L".material") != 0)
        {
            throw std::runtime_error("Thumbnail requires an available registered .material asset: " + queued.id.ToReference());
        }

        // Parse, then fingerprint (digests of the material and of every texture it references).
        const auto snapshot = validation.LoadMaterial(resolved.resolvedPath);
        const auto& saved = snapshot.material;
        Material material;
        MaterialParameterPropagation::Apply(material, saved);

        MaterialPreviewRequest request{queued.projectRoot, queued.id.ToReference(), 0, material.GetGPUData(), 0.0f, 0.0f};
        request.textures = {saved.baseColorTexture, saved.normalTexture, saved.roughnessTexture,
            saved.metallicTexture, saved.armTexture, saved.aoTexture, saved.heightTexture,
            MaterialOpacityTexture(saved), saved.emissionTexture, saved.subsurfaceTexture};
        const auto fingerprint = Fingerprint(paths, registry, request);

        if(ContentDigestCache::Digest(resolved.resolvedPath) != snapshot.digest)
        {
            throw std::runtime_error("Saved material changed during thumbnail preparation; retry.");
        }

        result.fingerprint = fingerprint;
        result.request = request;

        if(!queued.currentFingerprint.empty() && queued.currentFingerprint == fingerprint)
        {
            result.kind = Result::Kind::Unchanged;
            return result;
        }

        // Disk cache: a hit is a finished 256x256 image.
        result.diskSource = MaterialThumbnailDiskCache::Describe(paths, *record, resolved.resolvedPath, fingerprint);

        if(MaterialThumbnailDiskCache::Load(result.diskSource, result.pixels) && result.pixels.width == 256 &&
           result.pixels.height == 256)
        {
            result.kind = Result::Kind::DiskHit;
            return result;
        }

        result.pixels = {};

        // A miss renders: prepare each referenced texture as the scene imports it, from its smallest level of >= 512 texels.
        for(size_t slot = 0; slot < request.textures.size(); ++slot)
        {
            if(!request.textures[slot])
            {
                continue;
            }

            const auto textureID = AssetID::ParseReference(*request.textures[slot]);
            const auto* textureRecord = textureID ? registry.Find(*textureID) : nullptr;

            if(!textureRecord || textureRecord->type != AssetType::Texture)
            {
                // Existing missing registrations use the established scalar fallback (and the image may be cached).
                if(textureID && !textureRecord)
                {
                    continue;
                }

                throw std::runtime_error("Thumbnail texture reference is invalid or registered with a non-Texture type.");
            }

            const auto textureResolution = ProjectAssetResolver::Resolve(paths, registry, *textureID);

            if(textureResolution.status == AssetAvailability::Missing)
            {
                continue;
            }

            if(textureResolution.status != AssetAvailability::Available)
            {
                throw std::runtime_error("Thumbnail texture is inaccessible or has an unsafe path: " + textureID->ToReference());
            }

            PreparedTexture texture;
            texture.assetID = textureID->ToString();
            texture.interpretation = CookedSurface::Interpretation(slot);
            texture.path = textureResolution.resolvedPath;
            texture.modified = std::filesystem::last_write_time(texture.path);
            texture.size = std::filesystem::file_size(texture.path);
            texture.digest = ContentDigestCache::Digest(texture.path);

            ProjectTextureImportContext import;
            import.projectRoot = queued.projectRoot;
            import.sourceDigest = texture.digest;
            // Thumbnails never record a first-use compression choice in the texture's .meta sidecar.
            import.persistAutoAssignment = false;
            import.range.minimumTopExtent = kTextureExtent;
            auto prepared = std::make_shared<PreparedProjectTexture>();
            std::string error;

            if(!PrepareProjectTexture(texture.path, texture.interpretation, import, *prepared, &error))
            {
                throw std::runtime_error("Thumbnail texture preparation failed; no fallback thumbnail was published: " + error);
            }

            texture.image = std::move(prepared);
            result.textures[slot] = std::move(texture);
        }

        // Fingerprint re-check: a dependency that changed while it was read is never published under the old key.
        if(Fingerprint(paths, registry, request) != fingerprint)
        {
            throw std::runtime_error("Thumbnail dependencies changed during preparation; retry.");
        }

        result.kind = Result::Kind::Render;
        return result;
    }
    catch(const std::exception& exception)
    {
        result = Result{};
        result.kind = Result::Kind::Failed;
        result.lane = queued.lane;
        result.ticket = queued.ticket;
        result.projectRoot = queued.projectRoot;
        result.id = queued.id;
        result.error = exception.what();
        return result;
    }
}

MaterialThumbnailWorker::Result MaterialThumbnailWorker::Store(StoreRequest store)
{
    Result result;
    result.fromStore = true;
    result.ticket = store.ticket;
    result.projectRoot = store.projectRoot;
    result.fingerprint = store.fingerprint;
    result.kind = Result::Kind::StoreStale;

    try
    {
        // The same rule as before the worker: store only while every dependency still has the captured fingerprint.
        const ProjectPaths paths(store.projectRoot);

        if(store.registry && Fingerprint(paths, *store.registry, store.request) == store.fingerprint)
        {
            MaterialThumbnailDiskCache::Store(store.diskSource, store.pixels);
            result.kind = Result::Kind::Stored;
        }
    }
    catch(const std::exception& exception)
    {
        // An optional cache write that failed: the displayed image stays valid.
        result.kind = Result::Kind::Failed;
        result.error = exception.what();
    }

    return result;
}
