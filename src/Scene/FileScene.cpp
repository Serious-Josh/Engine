#include "Scene/FileScene.h"

#include "Scene/SceneDocumentCache.h"
#include "Scene/SceneSerializer.h"

#include <cstdlib>
#include <utility>

namespace
{
    bool Fail(
        std::string* errorMessage,
        const std::string& message)
    {
        if (errorMessage)
        {
            *errorMessage = message;
        }

        return false;
    }
}

bool FileScene::New(
    std::string sceneID,
    std::string sceneName)
{
    SceneDocument document;
    document.id = std::move(sceneID);
    document.name = std::move(sceneName);

    if (!ValidateSceneDocument(document))
    {
        return false;
    }

    m_document = std::move(document);
    ReserveInsertionCapacity();
    m_path.clear();
    // M3.5: a replaced document is new content for every revision-keyed cache.
    ++m_editRevision;

    m_hasDocument = true;
    m_dirty = true;
    m_objectsReleased = false;

    return true;
}

bool FileScene::Open(
    const std::filesystem::path& path,
    std::string* errorMessage)
{
    // W6.0: parsed once per file content (the open request has usually parsed the same bytes); the scene edits its own copy.
    SceneDocumentCache::Parsed loaded;

    if (!SceneDocumentCache::Load(path, loaded, errorMessage, "FileScene open") ||
        !ValidateSceneKindOpenable(*loaded.document, errorMessage))
    {
        return false;
    }

    // T-15: copied straight into a vector with the insertion room (ENGINE_SCENE_COPY_TRIM=0: copied, then grown, as before).
    static const bool reservedCopy = []
    {
        const char* value = std::getenv("ENGINE_SCENE_COPY_TRIM");
        return !value || *value != '0';
    }();

    if(reservedCopy)
    {
        const std::size_t count = loaded.document->objects.size();
        m_document = SceneDocumentCache::Copy(*loaded.document, count + count / 8 + 128);
    }
    else
    {
        m_document = SceneDocumentCache::Copy(*loaded.document);
        ReserveInsertionCapacity();
    }

    m_path = path;
    ++m_editRevision;

    m_hasDocument = true;
    m_dirty = false;
    m_objectsReleased = false;

    return true;
}

bool FileScene::LoadDocument(SceneDocument document, std::string* error)
{
    if(!ValidateSceneDocument(document,error) || !ValidateSceneKindOpenable(document,error)) return false;
    m_document = std::move(document);
    ReserveInsertionCapacity();
    m_path.clear();
    ++m_editRevision;
    m_hasDocument = true;
    m_dirty = false;
    m_objectsReleased = false;
    return true;
}

bool FileScene::Save(std::string* errorMessage)
{
    if (!m_hasDocument)
    {
        return Fail(errorMessage, "No scene document is open.");
    }

    if (m_path.empty())
    {
        return Fail(
            errorMessage,
            "Scene has no file path. Use SaveAs first.");
    }

    // ECS phase 8 (8k-3d): a released document holds no objects; its scene is saved through the runtime's capture.
    if (m_objectsReleased)
    {
        return Fail(errorMessage, "The scene's objects are held by the registry; save through the runtime.");
    }

    if (!SaveSceneDocument(m_document, m_path, errorMessage))
    {
        return false;
    }

    m_dirty = false;
    return true;
}

bool FileScene::SaveAs(
    const std::filesystem::path& path,
    std::string* errorMessage)
{
    if (!m_hasDocument)
    {
        return Fail(errorMessage, "No scene document is open.");
    }

    if (m_objectsReleased)
    {
        return Fail(errorMessage, "The scene's objects are held by the registry; save through the runtime.");
    }

    if (!SaveSceneDocument(m_document, path, errorMessage))
    {
        return false;
    }

    m_path = path;
    m_dirty = false;

    return true;
}

const SceneDocument& FileScene::GetDocument() const noexcept
{
    return m_document;
}

SceneDocument& FileScene::EditDocument() noexcept
{
    if(m_objectsReleased && m_headerEditScopes == 0)
    {
        ++m_unscopedReleasedWrites;
    }

    m_dirty = true;
    ++m_editRevision;
    return m_document;
}

void FileScene::ReplaceDocument(SceneDocument document) noexcept
{
    m_document = std::move(document);
    m_dirty = true;
    ++m_editRevision;
    m_objectsReleased = false;
}

void FileScene::RestoreObjects(std::vector<SceneObjectDocument> objects)
{
    m_document.objects = std::move(objects);
    ReserveInsertionCapacity();
    m_objectsReleased = false;
}

void FileScene::ReleaseObjects() noexcept
{
    std::vector<SceneObjectDocument>().swap(m_document.objects);
    m_objectsReleased = true;
}

std::vector<SceneObjectDocument> FileScene::TakeObjects() noexcept
{
    std::vector<SceneObjectDocument> objects;
    objects.swap(m_document.objects);
    m_objectsReleased = true;
    return objects;
}

void FileScene::MarkEdited() noexcept
{
    m_dirty = true;
    ++m_editRevision;
}

const std::filesystem::path& FileScene::GetPath() const noexcept
{
    return m_path;
}

bool FileScene::HasDocument() const noexcept
{
    return m_hasDocument;
}

bool FileScene::IsDirty() const noexcept
{
    return m_dirty;
}
bool FileScene::SaveCaptured(
    SceneDocument candidate,
    const std::filesystem::path& path,
    std::string* errorMessage,
    bool replaceExisting)
{
    if (!m_hasDocument || path.empty())
    {
        return Fail(errorMessage, "An open document and scene file path are required.");
    }

    // Allocate the new path before replacing the file.
    std::filesystem::path savedPath = path;

    const bool written = replaceExisting ? SaveSceneDocument(candidate, savedPath, errorMessage) :
        CreateSceneDocument(candidate, savedPath, errorMessage) == CreateSceneDocumentResult::Created;

    if(!written)
    {
        return false;
    }

    m_document = std::move(candidate);
    ReserveInsertionCapacity();
    m_path = std::move(savedPath);
    ++m_editRevision;
    m_dirty = false;
    m_objectsReleased = false;
    return true;
}

// ECS phase 6 (6f): in-place insertions grow the objects in place; capacity for an eighth more (at least 128) keeps them from
// moving every object on the first ones.
void FileScene::ReserveInsertionCapacity()
{
    const std::size_t count = m_document.objects.size();
    m_document.objects.reserve(count + count / 8 + 128);
}
