#pragma once

#include <cstdint>

#include "Scene/SceneDocument.h"

#include <filesystem>
#include <string>
#include <utility>

class FileScene
{
public:
    bool New(
        std::string sceneID,
        std::string sceneName = "Untitled Scene");

    bool Open(
        const std::filesystem::path& path,
        std::string* errorMessage = nullptr);

    // In-memory source: no disk read and no fabricated path.
    bool LoadDocument(SceneDocument document, std::string* errorMessage = nullptr);
    bool Save(std::string* errorMessage = nullptr);

    // Publishes the candidate in memory only after transactional disk replacement.
    bool SaveCaptured(
        SceneDocument candidate,
        const std::filesystem::path& path,
        std::string* errorMessage = nullptr,
        bool replaceExisting = true);

    bool SaveAs(
        const std::filesystem::path& path,
        std::string* errorMessage = nullptr);

    const SceneDocument& GetDocument() const noexcept;
    SceneDocument& EditDocument() noexcept;

    // ECS phase 8 (8k-3d): once the runtime's registry holds the scene, the document keeps only its scene-level settings (the
    // header): its objects are released. A new document (New, Open, LoadDocument, a save) holds objects again until released.
    void ReleaseObjects() noexcept;
    // H1: the same release, handing the objects to the caller (the saved-bytes serialization on a worker).
    std::vector<SceneObjectDocument> TakeObjects() noexcept;
    bool ObjectsReleased() const noexcept { return m_objectsReleased; }
    // An edit made in the registry: the document is marked edited (dirty, a new edit revision) without being touched.
    void MarkEdited() noexcept;
    // A whole new document (a candidate scene's): edited, and holding its objects again.
    void ReplaceDocument(SceneDocument document) noexcept;
    // The registry's objects given back to a released document for a whole-scene operation (scene preparation and commit), without
    // an edit: the content is the same scene.
    void RestoreObjects(std::vector<SceneObjectDocument> objects);

    // Debug (8k-3d): once the objects are released, the document is written only for its header, and only inside a
    // HeaderEditScope (FileSceneRuntime::EditSceneSettings). Other writes are counted for the runtime to report.
    class HeaderEditScope
    {
    public:
        explicit HeaderEditScope(FileScene& scene) noexcept : m_scene(scene) { ++m_scene.m_headerEditScopes; }
        ~HeaderEditScope() { --m_scene.m_headerEditScopes; }
        HeaderEditScope(const HeaderEditScope&) = delete;
        HeaderEditScope& operator=(const HeaderEditScope&) = delete;

    private:
        FileScene& m_scene;
    };

    std::uint64_t TakeUnscopedReleasedWrites() noexcept { return std::exchange(m_unscopedReleasedWrites, 0); }
    std::uint64_t GetEditRevision() const noexcept { return m_editRevision; }

    const std::filesystem::path& GetPath() const noexcept;

    bool HasDocument() const noexcept;
    bool IsDirty() const noexcept;

private:
    void ReserveInsertionCapacity();
    SceneDocument m_document;
    std::filesystem::path m_path;

    bool m_hasDocument = false;
    bool m_dirty = false;
    bool m_objectsReleased = false;
    int m_headerEditScopes = 0;
    std::uint64_t m_unscopedReleasedWrites = 0;
    // Incremented by every EditDocument call (the only writable access to the document) and, since M3.5, by every document
    // replacement (New, Open, LoadDocument, Save As): the content half of the persistent validated object index's and the
    // lighting snapshot cache's invalidation (FileSceneRuntime, revised S0.3).
    std::uint64_t m_editRevision = 0;
};
