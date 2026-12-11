#include "assets/ModelImporter.h"

#include "assets/CookedMesh.h"
#include "assets/MeshLevels.h"
#include "Renderer/TangentGenerator.h"
#include "Debug/MeshLoadTiming.h"

#include <assimp/Importer.hpp>
#include <assimp/postprocess.h>
#include <assimp/scene.h>
#include <assimp/material.h>

#include <meshoptimizer.h>
#include <ufbx.h>
// Assimp's own polygon triangulator (mapbox earcut, ISC), from Assimp's source tree; the ufbx path splits polygons with it
// exactly as Assimp's TriangulateProcess does.
#include <earcut.hpp>

namespace mapbox::util
{
    // aiVector2D as an earcut point, as Assimp's TriangulateProcess declares it.
    template <>
    struct nth<0, aiVector2D>
    {
        static auto get(const aiVector2D& point) { return point.x; }
    };

    template <>
    struct nth<1, aiVector2D>
    {
        static auto get(const aiVector2D& point) { return point.y; }
    };
}

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace
{
    // Keep buffer byte sizes representable by the existing 32-bit Mesh views.
    constexpr size_t MaxVertices = UINT32_MAX / sizeof(Vertex);
    constexpr size_t MaxIndices = UINT32_MAX / sizeof(uint32_t);

    [[noreturn]] void Fail(const std::string& message)
    {
        throw std::runtime_error(message);
    }

    void Require(bool condition, const char* message)
    {
        if (!condition)
        {
            Fail(message);
        }
    }

    // Per-vertex and per-face checks build their message only on failure (P0: building it up front for every vertex and
    // face was most of the import time).
    void RequireAt(bool condition, const char* subject, size_t index, const char* problem)
    {
        if (!condition)
        {
            Fail(std::string(subject) + " " + std::to_string(index) + " " + problem);
        }
    }

    bool Finite(const aiVector3D& value)
    {
        return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
    }

    aiVector3D Normalize(const aiVector3D& value)
    {
        const double length = std::hypot(double(value.x), double(value.y), double(value.z));
        Require(Finite(value) && std::isfinite(length) && length > 0.0,
            "Normal is nonfinite or has zero length.");

        return {ai_real(value.x / length), ai_real(value.y / length), ai_real(value.z / length)};
    }

    aiMatrix3x3 NormalTransform(const aiMatrix4x4& transform, bool& mirrored)
    {
        for (unsigned int row = 0; row < 4; ++row)
        {
            for (unsigned int column = 0; column < 4; ++column)
            {
                Require(std::isfinite(transform[row][column]), "Node transform is nonfinite.");
            }
        }

        Require(transform.d1 == 0 && transform.d2 == 0 && transform.d3 == 0 && transform.d4 == 1,
            "Node transform must be affine.");

        aiMatrix3x3 normalTransform(transform);
        const ai_real determinant = normalTransform.Determinant();
        Require(std::isfinite(determinant) && determinant != 0,
            "Node transform is singular or its determinant is unrepresentable.");

        mirrored = determinant < 0;
        normalTransform.Inverse().Transpose();

        for (unsigned int row = 0; row < 3; ++row)
        {
            for (unsigned int column = 0; column < 3; ++column)
            {
                Require(std::isfinite(normalTransform[row][column]), "Normal transform is nonfinite.");
            }
        }

        return normalTransform;
    }

    // `Geometry` is an ImportedMesh (its level 0) or an ImportedMeshLevel.
    template <typename Geometry>
    void CalculateBounds(Geometry& mesh)
    {
        const auto& first = mesh.vertices.front();
        mesh.boundsMin = {first.position[0], first.position[1], first.position[2]};
        mesh.boundsMax = mesh.boundsMin;

        for (const Vertex& vertex : mesh.vertices)
        {
            mesh.boundsMin.x = (std::min)(mesh.boundsMin.x, vertex.position[0]);
            mesh.boundsMin.y = (std::min)(mesh.boundsMin.y, vertex.position[1]);
            mesh.boundsMin.z = (std::min)(mesh.boundsMin.z, vertex.position[2]);

            mesh.boundsMax.x = (std::max)(mesh.boundsMax.x, vertex.position[0]);
            mesh.boundsMax.y = (std::max)(mesh.boundsMax.y, vertex.position[1]);
            mesh.boundsMax.z = (std::max)(mesh.boundsMax.z, vertex.position[2]);
        }
    }

    constexpr std::uint32_t WhiteVertexColor = 0xFFFFFFFFu;

    std::uint32_t ColorByte(double value)
    {
        // A nonfinite component reads as "no colour" (1) rather than failing the import.
        return std::isfinite(value) ? static_cast<std::uint32_t>(std::lround((std::clamp)(value, 0.0, 1.0) * 255.0)) : 255u;
    }

    // RGBA8 in sRGB-like display values, R in the low byte (ImportedMesh::vertexColors). Linear sources are encoded; alpha
    // never is.
    std::uint32_t PackVertexColor(double red, double green, double blue, double alpha, bool linear)
    {
        const auto encode = [linear](double value)
        {
            if (!linear || !std::isfinite(value))
            {
                return value;
            }

            const double clamped = (std::clamp)(value, 0.0, 1.0);
            return clamped <= 0.0031308 ? clamped * 12.92 : 1.055 * std::pow(clamped, 1.0 / 2.4) - 0.055;
        };

        return ColorByte(encode(red)) | (ColorByte(encode(green)) << 8) | (ColorByte(encode(blue)) << 16) |
            (ColorByte(alpha) << 24);
    }

    constexpr unsigned int MaximumLevel = CookedMesh::V1::MaximumCoarserLevels;

    // Which authored level of detail a node's geometry is. Nodes of one group are the levels of the same object; geometry
    // without a group belongs to every level.
    struct LevelTag
    {
        std::string group;
        unsigned int level = 0;
    };

    // The level of a name ending in _LOD0 to _LOD7 (any case), as "name" and the number; an empty group otherwise.
    LevelTag NameLevel(std::string_view name)
    {
        constexpr std::string_view Marker = "_LOD";

        if (name.size() <= Marker.size() + 1 || name.back() < '0' || name.back() > '0' + static_cast<int>(MaximumLevel) ||
            _strnicmp(name.data() + name.size() - 1 - Marker.size(), Marker.data(), Marker.size()) != 0)
        {
            return {};
        }

        return {std::string(name.substr(0, name.size() - 1 - Marker.size())), static_cast<unsigned int>(name.back() - '0')};
    }

    // One part of a source: a node occurrence's triangles of one material.
    struct Part
    {
        ImportedMesh mesh;
        LevelTag level;
    };

    // A colour layer left at its default white costs nothing.
    void DropWhiteVertexColors(std::vector<Part>& parts)
    {
        for (const Part& part : parts)
        {
            for (const std::uint32_t color : part.mesh.vertexColors)
            {
                if (color != WhiteVertexColor)
                {
                    return;
                }
            }
        }

        for (Part& part : parts)
        {
            part.mesh.vertexColors = {};
        }
    }

    // Reorders a part's triangles for the GPU's vertex cache, then its vertices by first use. The triangles themselves (their
    // vertices' values and winding) do not change.
    void OptimizeVertexOrder(ImportedMesh& mesh)
    {
        const size_t vertexCount = mesh.vertices.size();
        meshopt_optimizeVertexCache(mesh.indices.data(), mesh.indices.data(), mesh.indices.size(), vertexCount);

        std::vector<unsigned int> remap(vertexCount);
        size_t usedVertexCount = meshopt_optimizeVertexFetchRemap(remap.data(), mesh.indices.data(), mesh.indices.size(),
            vertexCount);

        // Vertices no triangle uses stay, at the end: the bounds include them.
        for (unsigned int& destination : remap)
        {
            if (destination == ~0u)
            {
                destination = static_cast<unsigned int>(usedVertexCount++);
            }
        }

        meshopt_remapIndexBuffer(mesh.indices.data(), mesh.indices.data(), mesh.indices.size(), remap.data());
        meshopt_remapVertexBuffer(mesh.vertices.data(), mesh.vertices.data(), vertexCount, sizeof(Vertex), remap.data());

        if (!mesh.vertexColors.empty())
        {
            meshopt_remapVertexBuffer(mesh.vertexColors.data(), mesh.vertexColors.data(), vertexCount,
                sizeof(std::uint32_t), remap.data());
        }
    }

    // Shared by both parsers once a part's vertices and triangles exist: rejects degenerate triangles, generates tangents,
    // orders the geometry for the GPU and computes bounds. `indices` are already in output winding.
    void FinishMesh(ImportedMesh& result)
    {
        for (size_t triangle = 0; triangle < result.indices.size() / 3; ++triangle)
        {
            const auto& p = result.vertices[result.indices[triangle * 3]].position;
            const auto& q = result.vertices[result.indices[triangle * 3 + 1]].position;
            const auto& r = result.vertices[result.indices[triangle * 3 + 2]].position;

            const double ux = double(q[0]) - p[0];
            const double uy = double(q[1]) - p[1];
            const double uz = double(q[2]) - p[2];

            const double vx = double(r[0]) - p[0];
            const double vy = double(r[1]) - p[1];
            const double vz = double(r[2]) - p[2];
            const double area = std::hypot(uy * vz - uz * vy, uz * vx - ux * vz, ux * vy - uy * vx);
            RequireAt(std::isfinite(area) && area > 0, "Face", triangle, "is degenerate after transform baking.");
        }

        // TangentGenerator may split every vertex once at mirrored UV seams.
        Require(result.vertices.size() <= MaxVertices / 2, "Mesh is too large for safe tangent seam splitting.");
        MeshLoadTiming::CurrentImport().weldedVertices += result.vertices.size();

        {
            const MeshLoadTiming::AddScope tangentTiming(MeshLoadTiming::CurrentImport().tangentMilliseconds);
            std::vector<std::uint32_t> duplicateSources;
            TangentGenerator::GenerateTangents(result.vertices, result.indices,
                result.vertexColors.empty() ? nullptr : &duplicateSources);

            for (const std::uint32_t source : duplicateSources)
            {
                const std::uint32_t color = result.vertexColors[source];
                result.vertexColors.push_back(color);
            }
        }

        for (const Vertex& vertex : result.vertices)
        {
            Require(std::isfinite(vertex.tangent[0]) && std::isfinite(vertex.tangent[1]) &&
                std::isfinite(vertex.tangent[2]) && std::isfinite(vertex.tangent[3]),
                "Tangent generation produced a nonfinite tangent.");
        }

        OptimizeVertexOrder(result);
        CalculateBounds(result);
    }

    // ---- Assimp (every format but .fbx, and .fbx as the parity reference) ----

    ImportedMesh ConvertMesh(const aiMesh* source, const aiMatrix4x4& transform,
        MeshUVOrientation uvOrientation, double unitScale, bool importColors, bool linearColors)
    {
        Require(source != nullptr, "Mesh pointer is null.");
        Require(source->mVertices && source->mNumVertices > 0, "Mesh has no vertices.");
        Require(source->mFaces && source->mNumFaces > 0, "Mesh has no triangle faces.");
        Require(source->mNormals != nullptr, "Normals are absent even after Assimp normal generation.");
        Require(source->mNumVertices <= MaxVertices && source->mNumFaces <= MaxIndices / 3,
            "Mesh exceeds supported vertex/index buffer sizes.");

        bool mirrored = false;
        const aiMatrix3x3 normalTransform = NormalTransform(transform, mirrored);
        ImportedMesh result;
        result.vertices.reserve(source->mNumVertices);
        result.indices.reserve(size_t(source->mNumFaces) * 3);

        for (unsigned int i = 0; i < source->mNumVertices; ++i)
        {
            RequireAt(Finite(source->mVertices[i]), "Vertex", i, "has a nonfinite position.");
            aiVector3D position = transform * source->mVertices[i];
            // Convert after the full node transform: translations and nested occurrences
            // use the same source units. Positive uniform conversion leaves normals intact.
            position.x = static_cast<ai_real>(double(position.x) * unitScale);
            position.y = static_cast<ai_real>(double(position.y) * unitScale);
            position.z = static_cast<ai_real>(double(position.z) * unitScale);
            RequireAt(Finite(position), "Transformed vertex", i, "is nonfinite.");

            Vertex vertex{};
            vertex.position[0] = position.x;
            vertex.position[1] = position.y;
            vertex.position[2] = position.z;

            const aiVector3D normal = Normalize(normalTransform * Normalize(source->mNormals[i]));
            vertex.normal[0] = normal.x;
            vertex.normal[1] = normal.y;
            vertex.normal[2] = normal.z;

            if (source->mTextureCoords[0])
            {
                const aiVector3D uv = source->mTextureCoords[0][i];
                RequireAt(std::isfinite(uv.x) && std::isfinite(uv.y), "Vertex", i, "has nonfinite UV coordinates.");
                vertex.uv[0] = uv.x;
                vertex.uv[1] = uv.y;
            }

            if(uvOrientation == MeshUVOrientation::FlipV)
            {
                vertex.uv[1] = 1.0f - vertex.uv[1];
            }

            result.vertices.push_back(vertex);

            if (importColors && source->mColors[0])
            {
                const aiColor4D& color = source->mColors[0][i];
                result.vertexColors.push_back(PackVertexColor(color.r, color.g, color.b, color.a, linearColors));
            }
        }

        for (unsigned int i = 0; i < source->mNumFaces; ++i)
        {
            const aiFace& face = source->mFaces[i];
            RequireAt(face.mIndices && face.mNumIndices == 3, "Face", i, "is not a triangle after triangulation.");

            for (unsigned int corner = 0; corner < 3; ++corner)
            {
                RequireAt(face.mIndices[corner] < result.vertices.size(), "Face", i, "references an out-of-range vertex.");
            }

            result.indices.push_back(face.mIndices[0]);
            result.indices.push_back(face.mIndices[mirrored ? 2 : 1]);
            result.indices.push_back(face.mIndices[mirrored ? 1 : 2]);
        }

        FinishMesh(result);
        return result;
    }

    double FileUnitScale(const std::filesystem::path& path, const aiScene& scene)
    {
        double centimetres = 0.0;
        float floatCentimetres = 0.0f;
        Require(_wcsicmp(path.extension().c_str(), L".fbx") == 0,
            "File Units are supported only for FBX sources.");
        bool hasUnits = scene.mMetaData && scene.mMetaData->Get("UnitScaleFactor", centimetres);

        // Assimp 6.0.2 publishes FBX's float property as AI_FLOAT, despite the FBX
        // property's "double" spelling. Metadata Get deliberately performs no conversion.
        if(!hasUnits && scene.mMetaData && scene.mMetaData->Get("UnitScaleFactor", floatCentimetres))
        {
            centimetres = floatCentimetres;
            hasUnits = true;
        }

        Require(hasUnits &&
            std::isfinite(centimetres) && centimetres > 0.0,
            "FBX source unit metadata is missing, nonfinite or nonpositive; use an explicit Manual scale or Legacy.");
        const double scale = centimetres * 0.01;
        Require(std::isfinite(scale) && scale > 0.0, "FBX metre conversion is unrepresentable.");
        return scale;
    }

    enum class FbxImporter { UFBX, Assimp, AssimpLegacy };

    // Fallback switch, read once. ENGINE_FBX_IMPORTER=assimp reads .fbx with Assimp (welded); =assimp-legacy reads every
    // model with Assimp without welding, as before P2b (for before/after comparisons only).
    FbxImporter FbxImporterSwitch()
    {
        static const FbxImporter importer = []
        {
            const char* text = std::getenv("ENGINE_FBX_IMPORTER");
            if (text && _stricmp(text, "assimp") == 0)
            {
                return FbxImporter::Assimp;
            }

            return text && _stricmp(text, "assimp-legacy") == 0 ? FbxImporter::AssimpLegacy : FbxImporter::UFBX;
        }();

        return importer;
    }

    std::vector<Part> ImportAssimp(const std::filesystem::path& path, MeshUVOrientation uvOrientation,
        size_t geometryByteLimit, const MeshImportUnits& units)
    {
        Assimp::Importer importer;
        const aiScene* scene = nullptr;

        {
            // Mesh loading P2b: identical vertices are welded before tangent generation (except for the pre-P2b comparison
            // switch, ENGINE_FBX_IMPORTER=assimp-legacy).
            const MeshLoadTiming::AddScope parseTiming(MeshLoadTiming::CurrentImport().parseMilliseconds);
            const unsigned weld = FbxImporterSwitch() == FbxImporter::AssimpLegacy ? 0u : aiProcess_JoinIdenticalVertices;
            scene = importer.ReadFile(path.string(), aiProcess_Triangulate | aiProcess_ValidateDataStructure |
                aiProcess_GenSmoothNormals | weld);
        }

        Require(scene != nullptr, (std::string("Assimp: ") + importer.GetErrorString()).c_str());

        if(MeshLoadTiming::Enabled())
        {
            aiMemoryInfo memory;
            importer.GetMemoryRequirements(memory);
            MeshLoadTiming::CurrentImport().assimpSceneBytes = memory.total;
            MeshLoadTiming::CurrentImport().meshes = scene->mNumMeshes;
        }

        Require(scene->mRootNode && scene->mMeshes && scene->mNumMeshes > 0 &&
            !(scene->mFlags & AI_SCENE_FLAGS_INCOMPLETE), "Scene has no complete mesh hierarchy.");
        const double unitScale = units.mode == MeshImportUnitMode::FileUnits ? FileUnitScale(path, *scene) : units.scale;

        struct PendingNode
        {
            const aiNode* node;
            aiMatrix4x4 parentTransform;
            LevelTag parentLevel;
        };

        std::vector<PendingNode> pending{{scene->mRootNode, aiMatrix4x4{}, {}}};
        std::unordered_set<const aiNode*> visited;
        std::vector<Part> meshes;
        size_t geometryBytes = 0;

        const bool importColors = units.vertexColors == MeshVertexColorImport::Auto;
        // glTF defines COLOR_0 as linear.
        const bool gltf = _wcsicmp(path.extension().c_str(), L".gltf") == 0 || _wcsicmp(path.extension().c_str(), L".glb") == 0;
        const bool linearColors = gltf || units.vertexColorSpace == MeshVertexColorSpace::Linear;

        while (!pending.empty())
        {
            const PendingNode entry = pending.back();
            pending.pop_back();
            const aiNode* node = entry.node;
            Require(node && visited.insert(node).second, "Scene contains a null, repeated, or cyclic node.");

            try
            {
                bool mirrored = false;
                NormalTransform(node->mTransformation, mirrored);
                const aiMatrix4x4 transform = entry.parentTransform * node->mTransformation;
                const LevelTag level = entry.parentLevel.group.empty() ? NameLevel(node->mName.C_Str()) : entry.parentLevel;
                NormalTransform(transform, mirrored);
                Require(node->mNumMeshes == 0 || node->mMeshes, "Node mesh array is null.");
                Require(node->mNumChildren == 0 || node->mChildren, "Node child array is null.");

                for (unsigned int i = 0; i < node->mNumMeshes; ++i)
                {
                    const unsigned int meshIndex = node->mMeshes[i];
                    Require(meshIndex < scene->mNumMeshes, "Mesh reference is out of range.");

                    try
                    {
                        const aiMesh* source = scene->mMeshes[meshIndex];
                        Require(source != nullptr, "Null source mesh.");
                        // Include conservative per-occurrence metadata/name storage
                        // before converting repeated node mesh references.
                        const size_t colorBytes = importColors && source->mColors[0] ? sizeof(std::uint32_t) : 0;
                        const auto required = std::uint64_t(source->mNumVertices) * (sizeof(Vertex) + colorBytes) +
                            std::uint64_t(source->mNumFaces) * 3 * sizeof(uint32_t) + 4096;
                        Require(required <= geometryByteLimit - geometryBytes,
                            "Mesh conversion exceeds the configured geometry budget.");
                        geometryBytes += static_cast<size_t>(required);

                        // Conversion time includes the nested tangent generation; the P0 report subtracts it.
                        ImportedMesh mesh;

                        {
                            const MeshLoadTiming::AddScope convertTiming(MeshLoadTiming::CurrentImport().convertMilliseconds);
                            mesh = ConvertMesh(source, transform, uvOrientation, unitScale, importColors, linearColors);
                        }

                        Require(scene->mMaterials && source->mMaterialIndex < scene->mNumMaterials &&
                            scene->mMaterials[source->mMaterialIndex], "Mesh references an invalid source material.");

                        aiString materialName;
                        scene->mMaterials[source->mMaterialIndex]->Get(AI_MATKEY_NAME, materialName);
                        const std::string slotName = materialName.length ? materialName.C_Str() :
                            "Material " + std::to_string(source->mMaterialIndex);
                        const std::string meshName = source->mName.length ? source->mName.C_Str() :
                            node->mName.length ? node->mName.C_Str() : "Mesh " + std::to_string(meshIndex);

                        mesh.metadata = {{{0, static_cast<uint32_t>(mesh.indices.size()), 0, meshName}},
                            {{"default", slotName, source->mMaterialIndex}}};
                        std::string metadataError;
                        Require(ValidateMeshMetadata(mesh.metadata, mesh.indices.size(), metadataError), metadataError.c_str());
                        meshes.push_back({std::move(mesh), level});
                    }
                    catch (const std::exception& error)
                    {
                        Fail("Mesh " + std::to_string(meshIndex) + ": " + error.what());
                    }
                }

                // Reverse push preserves the legacy depth-first mesh ordering.
                for (unsigned int i = node->mNumChildren; i > 0; --i)
                {
                    pending.push_back({node->mChildren[i - 1], transform, level});
                }
            }
            catch (const std::exception& error)
            {
                Fail("Node '" + std::string(node->mName.C_Str()) + "': " + error.what());
            }
        }

        Require(!meshes.empty(), "Scene contains no usable triangle geometry.");
        return meshes;
    }

    // ---- ufbx (.fbx, mesh loading P2b) ----
    //
    // Produces what the Assimp path produced for the same file, so existing scenes keep their geometry and material slots:
    //   - World transforms include Assimp's root axis correction (UpAxis/FrontAxis/CoordAxis with their signs; Assimp
    //     6.0.2 reads UnitScaleFactor there as a double and so never applies it).
    //   - Parts are split per node occurrence and per material, in Assimp's order: depth-first over nodes, and within a
    //     mesh by the first face of each material.
    //   - Source material indices are numbered by first use in that order, as Assimp's converter numbers them; a mesh
    //     without materials (or with an out-of-range material index) uses one shared "DefaultMaterial".
    //   - Polygons are split as Assimp's triangulation splits them: quads fan from the concave corner (if any), larger
    //     polygons go through the same projection and earcut.
    // Unlike the old Assimp path, identical vertices (position, normal, UV and colour) are welded within each part before
    // tangent generation.

    struct UfbxScene
    {
        ufbx_scene* scene = nullptr;

        UfbxScene() = default;
        UfbxScene(const UfbxScene&) = delete;
        UfbxScene& operator=(const UfbxScene&) = delete;

        ~UfbxScene()
        {
            ufbx_free_scene(scene);
        }
    };

    void LoadUfbx(const std::filesystem::path& path, bool geometry, UfbxScene& result)
    {
        ufbx_load_opts options{};
        options.ignore_geometry = !geometry;
        options.ignore_animation = true;
        options.ignore_embedded = true;
        options.skip_mesh_parts = true;
        options.generate_missing_normals = true;

        const auto utf8 = path.u8string();
        ufbx_error error{};
        result.scene = ufbx_load_file_len(reinterpret_cast<const char*>(utf8.data()), utf8.size(), &options, &error);

        if (!result.scene)
        {
            char message[1024]{};
            ufbx_format_error(message, sizeof(message), &error);
            Fail(std::string("ufbx: ") + message);
        }
    }

    // The FBX GlobalSettings property as Assimp reads it (property default when absent).
    int GlobalInt(const ufbx_scene& scene, const char* name, int fallback)
    {
        return static_cast<int>(ufbx_find_int(&scene.settings.props, name, fallback));
    }

    double UfbxFileUnitScale(const std::filesystem::path& path, const ufbx_scene& scene)
    {
        Require(_wcsicmp(path.extension().c_str(), L".fbx") == 0, "File Units are supported only for FBX sources.");
        // Assimp reads UnitScaleFactor as a float (default 1 centimetre); keep its rounding.
        const double centimetres = static_cast<float>(ufbx_find_real(&scene.settings.props, "UnitScaleFactor", 1.0));
        Require(std::isfinite(centimetres) && centimetres > 0.0,
            "FBX source unit metadata is missing, nonfinite or nonpositive; use an explicit Manual scale or Legacy.");
        const double scale = centimetres * 0.01;
        Require(std::isfinite(scale) && scale > 0.0, "FBX metre conversion is unrepresentable.");
        return scale;
    }

    // Row-major 3x4 affine transform in double precision.
    struct Affine
    {
        double m[3][4]{};

        static Affine From(const ufbx_matrix& matrix)
        {
            Affine result;

            for (int row = 0; row < 3; ++row)
            {
                for (int column = 0; column < 4; ++column)
                {
                    result.m[row][column] = matrix.cols[column].v[row];
                }
            }

            return result;
        }

        Affine operator*(const Affine& other) const
        {
            Affine result;

            for (int row = 0; row < 3; ++row)
            {
                for (int column = 0; column < 4; ++column)
                {
                    double value = column == 3 ? m[row][3] : 0.0;

                    for (int k = 0; k < 3; ++k)
                    {
                        value += m[row][k] * other.m[k][column];
                    }

                    result.m[row][column] = value;
                }
            }

            return result;
        }

        std::array<double, 3> Point(const ufbx_vec3& p) const
        {
            return {m[0][0] * p.x + m[0][1] * p.y + m[0][2] * p.z + m[0][3],
                m[1][0] * p.x + m[1][1] * p.y + m[1][2] * p.z + m[1][3],
                m[2][0] * p.x + m[2][1] * p.y + m[2][2] * p.z + m[2][3]};
        }

        double Determinant() const
        {
            return m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) -
                m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
        }

        // Inverse transpose of the linear part (normals).
        std::array<std::array<double, 3>, 3> NormalMatrix() const
        {
            const double determinant = Determinant();
            std::array<std::array<double, 3>, 3> result{};
            // Cofactor matrix / determinant = (inverse)^T.
            result[0][0] = (m[1][1] * m[2][2] - m[1][2] * m[2][1]) / determinant;
            result[0][1] = -(m[1][0] * m[2][2] - m[1][2] * m[2][0]) / determinant;
            result[0][2] = (m[1][0] * m[2][1] - m[1][1] * m[2][0]) / determinant;
            result[1][0] = -(m[0][1] * m[2][2] - m[0][2] * m[2][1]) / determinant;
            result[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) / determinant;
            result[1][2] = -(m[0][0] * m[2][1] - m[0][1] * m[2][0]) / determinant;
            result[2][0] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) / determinant;
            result[2][1] = -(m[0][0] * m[1][2] - m[0][2] * m[1][0]) / determinant;
            result[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) / determinant;
            return result;
        }
    };

    // Assimp's FBX root correction (correctRootTransform): rows right, up and forward.
    Affine RootAxisTransform(const ufbx_scene& scene)
    {
        const int up = GlobalInt(scene, "UpAxis", 1);
        const int upSign = GlobalInt(scene, "UpAxisSign", 1);
        const int front = GlobalInt(scene, "FrontAxis", 2);
        const int frontSign = GlobalInt(scene, "FrontAxisSign", 1);
        const int coord = GlobalInt(scene, "CoordAxis", 0);
        const int coordSign = GlobalInt(scene, "CoordAxisSign", 1);
        Require(up >= 0 && up < 3 && front >= 0 && front < 3 && coord >= 0 && coord < 3,
            "FBX axis settings are out of range.");

        Affine result;
        result.m[0][coord] = static_cast<float>(coordSign);
        result.m[1][up] = static_cast<float>(upSign);
        result.m[2][front] = static_cast<float>(frontSign);
        return result;
    }

    // Assimp's quad split (TriangulateProcess): fan from the first concave corner, else from corner 0. Positions are the
    // mesh-local ones, in float, as Assimp sees them.
    void TriangulateQuad(const ufbx_mesh& mesh, ufbx_face face, uint32_t* triangles)
    {
        aiVector3D corners[4];

        for (uint32_t corner = 0; corner < 4; ++corner)
        {
            const ufbx_vec3 p = mesh.vertex_position.values.data[mesh.vertex_position.indices.data[face.index_begin + corner]];
            corners[corner] = aiVector3D(static_cast<ai_real>(p.x), static_cast<ai_real>(p.y), static_cast<ai_real>(p.z));
        }

        uint32_t start = 0;

        for (uint32_t i = 0; i < 4; ++i)
        {
            const aiVector3D& v = corners[i];
            aiVector3D left = corners[(i + 3) % 4] - v;
            aiVector3D diagonal = corners[(i + 2) % 4] - v;
            aiVector3D right = corners[(i + 1) % 4] - v;
            left.Normalize();
            diagonal.Normalize();
            right.Normalize();

            const float angle = std::acos(left * diagonal) + std::acos(right * diagonal);

            if (angle > AI_MATH_PI_F)
            {
                start = i;
                break;
            }
        }

        const uint32_t base = face.index_begin;
        triangles[0] = base + start;
        triangles[1] = base + (start + 1) % 4;
        triangles[2] = base + (start + 2) % 4;
        triangles[3] = base + start;
        triangles[4] = base + (start + 2) % 4;
        triangles[5] = base + (start + 3) % 4;
    }

    // Assimp's split of a polygon with more than four corners (TriangulateProcess): Newell normal, projection onto the
    // plane of its two smaller components, then earcut. Returns the triangle count written to `triangles`.
    uint32_t TriangulatePolygon(const ufbx_mesh& mesh, ufbx_face face, std::vector<aiVector3D>& corners3d,
        std::vector<std::vector<aiVector2D>>& polygon, uint32_t* triangles)
    {
        const uint32_t count = face.num_indices;
        corners3d.resize(count + 2);

        for (uint32_t corner = 0; corner < count; ++corner)
        {
            const ufbx_vec3 p = mesh.vertex_position.values.data[mesh.vertex_position.indices.data[face.index_begin + corner]];
            corners3d[corner] = aiVector3D(static_cast<ai_real>(p.x), static_cast<ai_real>(p.y), static_cast<ai_real>(p.z));
        }

        // Assimp's NewellNormal<3, 3, 3> over the corners, with the first two repeated at the end.
        corners3d[count] = corners3d[0];
        corners3d[count + 1] = corners3d[1];
        ai_real sumXY = 0.0, sumYZ = 0.0, sumZX = 0.0;

        for (uint32_t i = 0; i < count; ++i)
        {
            const aiVector3D& low = corners3d[i];
            const aiVector3D& at = corners3d[i + 1];
            const aiVector3D& high = corners3d[i + 2];
            sumXY += at.x * (high.y - low.y);
            sumYZ += at.y * (high.z - low.z);
            sumZX += at.z * (high.x - low.x);
        }

        const aiVector3D normal(sumYZ, sumZX, sumXY);
        const float ax = normal.x > 0 ? normal.x : -normal.x;
        const float ay = normal.y > 0 ? normal.y : -normal.y;
        const float az = normal.z > 0 ? normal.z : -normal.z;

        unsigned int ac = 0, bc = 1;
        float inverse = normal.z;

        if (ax > ay)
        {
            if (ax > az)
            {
                ac = 1;
                bc = 2;
                inverse = normal.x;
            }
        }
        else if (ay > az)
        {
            ac = 2;
            bc = 0;
            inverse = normal.y;
        }

        if (inverse < 0.f)
        {
            std::swap(ac, bc);
        }

        polygon.resize(1);
        auto& projected = polygon[0];
        projected.resize(count);

        for (uint32_t corner = 0; corner < count; ++corner)
        {
            projected[corner].x = corners3d[corner][ac];
            projected[corner].y = corners3d[corner][bc];
        }

        const auto local = mapbox::earcut<uint32_t>(polygon);

        for (size_t i = 0; i < local.size(); ++i)
        {
            triangles[i] = face.index_begin + local[i];
        }

        return static_cast<uint32_t>(local.size() / 3);
    }

    struct WeldKey
    {
        float values[8];
        // Vertices with different colours stay apart (white for a mesh without colours).
        std::uint32_t color;

        bool operator==(const WeldKey& other) const
        {
            return std::memcmp(values, other.values, sizeof(values)) == 0 && color == other.color;
        }
    };

    struct WeldHash
    {
        size_t operator()(const WeldKey& key) const noexcept
        {
            std::uint64_t hash = 1469598103934665603ull;
            std::uint32_t bits[8];
            std::memcpy(bits, key.values, sizeof(bits));

            for (std::uint32_t value : bits)
            {
                hash = (hash ^ value) * 1099511628211ull;
            }

            hash = (hash ^ key.color) * 1099511628211ull;
            return static_cast<size_t>(hash ^ (hash >> 29));
        }
    };

    struct UfbxMaterials
    {
        std::unordered_map<const ufbx_material*, uint32_t> indices;
        std::vector<std::string> names;
        uint32_t defaultIndex = UINT32_MAX;

        uint32_t Index(const ufbx_material* material)
        {
            if (!material)
            {
                if (defaultIndex == UINT32_MAX)
                {
                    defaultIndex = static_cast<uint32_t>(names.size());
                    names.push_back("DefaultMaterial");
                }

                return defaultIndex;
            }

            const auto [entry, inserted] = indices.emplace(material, static_cast<uint32_t>(names.size()));

            if (inserted)
            {
                names.emplace_back(material->name.data, material->name.length);
            }

            return entry->second;
        }
    };

    // One part: `faces` of `mesh` (those of one material), as seen through `transform`. `cornerVertex` has one entry per
    // mesh index (face corner), UINT32_MAX on entry for this part's corners; each corner belongs to one face and so to one
    // part, which lets one array serve every part of a mesh occurrence.
    ImportedMesh ConvertUfbxPart(const ufbx_mesh& mesh, const std::vector<uint32_t>& faces, const Affine& transform,
        MeshUVOrientation uvOrientation, double unitScale, const MeshImportUnits& units,
        std::vector<uint32_t>& triangleScratch, std::vector<uint32_t>& cornerVertex)
    {
        std::vector<aiVector3D> polygonCorners;
        std::vector<std::vector<aiVector2D>> polygon;

        const double determinant = transform.Determinant();
        Require(std::isfinite(determinant) && determinant != 0,
            "Node transform is singular or its determinant is unrepresentable.");
        const bool mirrored = determinant < 0;
        const auto normalMatrix = transform.NormalMatrix();

        for (const auto& row : normalMatrix)
        {
            for (double value : row)
            {
                Require(std::isfinite(value), "Normal transform is nonfinite.");
            }
        }

        Require(mesh.vertex_normal.exists, "Normals are absent even after normal generation.");
        const bool hasUV = mesh.vertex_uv.exists;
        // The first colour layer.
        const bool hasColors = units.vertexColors == MeshVertexColorImport::Auto && mesh.vertex_color.exists;
        const bool linearColors = units.vertexColorSpace == MeshVertexColorSpace::Linear;

        size_t corners = 0;

        for (const uint32_t faceIndex : faces)
        {
            const ufbx_face face = mesh.faces.data[faceIndex];
            RequireAt(face.num_indices >= 3, "Face", faceIndex, "is not a triangle after triangulation.");
            corners += (face.num_indices - 2) * 3;
        }

        Require(corners <= MaxIndices, "Mesh exceeds supported vertex/index buffer sizes.");

        ImportedMesh result;
        result.indices.reserve(corners);
        std::unordered_map<WeldKey, uint32_t, WeldHash> welded;
        welded.reserve(corners / 2 + 1);

        // Each corner is converted and welded once.
        const auto vertexOf = [&](uint32_t index) -> uint32_t
        {
            if (cornerVertex[index] != UINT32_MAX)
            {
                return cornerVertex[index];
            }

            // Welded on the source values as single floats, as Assimp's JoinIdenticalVertices does before the node
            // transform: a transform can round distinct source vertices together, which would weld more than Assimp.
            const ufbx_vec3 local = mesh.vertex_position.values.data[mesh.vertex_position.indices.data[index]];
            const ufbx_vec3 n = mesh.vertex_normal.values.data[mesh.vertex_normal.indices.data[index]];
            const ufbx_vec2 uv = hasUV ? mesh.vertex_uv.values.data[mesh.vertex_uv.indices.data[index]] : ufbx_vec2{};
            std::uint32_t color = WhiteVertexColor;

            if (hasColors)
            {
                const ufbx_vec4 source = mesh.vertex_color.values.data[mesh.vertex_color.indices.data[index]];
                color = PackVertexColor(source.x, source.y, source.z, source.w, linearColors);
            }

            const WeldKey key{{static_cast<float>(local.x), static_cast<float>(local.y), static_cast<float>(local.z),
                static_cast<float>(n.x), static_cast<float>(n.y), static_cast<float>(n.z), static_cast<float>(uv.x),
                static_cast<float>(uv.y)}, color};

            if (const auto existing = welded.find(key); existing != welded.end())
            {
                cornerVertex[index] = existing->second;
                return existing->second;
            }

            RequireAt(std::isfinite(local.x) && std::isfinite(local.y) && std::isfinite(local.z), "Vertex", index,
                "has a nonfinite position.");
            const auto world = transform.Point(local);

            Vertex vertex{};

            for (int axis = 0; axis < 3; ++axis)
            {
                vertex.position[axis] = static_cast<float>(world[axis] * unitScale);
            }

            RequireAt(std::isfinite(vertex.position[0]) && std::isfinite(vertex.position[1]) &&
                std::isfinite(vertex.position[2]), "Transformed vertex", index, "is nonfinite.");

            const double sourceLength = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
            RequireAt(std::isfinite(sourceLength) && sourceLength > 0.0, "Vertex", index, "has a zero or nonfinite normal.");
            double normal[3];

            for (int axis = 0; axis < 3; ++axis)
            {
                normal[axis] = (normalMatrix[axis][0] * n.x + normalMatrix[axis][1] * n.y + normalMatrix[axis][2] * n.z) /
                    sourceLength;
            }

            const double length = std::sqrt(normal[0] * normal[0] + normal[1] * normal[1] + normal[2] * normal[2]);
            RequireAt(std::isfinite(length) && length > 0.0, "Vertex", index, "has a zero or nonfinite normal.");

            for (int axis = 0; axis < 3; ++axis)
            {
                vertex.normal[axis] = static_cast<float>(normal[axis] / length);
            }

            if (hasUV)
            {
                RequireAt(std::isfinite(uv.x) && std::isfinite(uv.y), "Vertex", index, "has nonfinite UV coordinates.");
                vertex.uv[0] = static_cast<float>(uv.x);
                vertex.uv[1] = static_cast<float>(uv.y);
            }

            if (uvOrientation == MeshUVOrientation::FlipV)
            {
                vertex.uv[1] = 1.0f - vertex.uv[1];
            }

            Require(result.vertices.size() < MaxVertices, "Mesh exceeds supported vertex/index buffer sizes.");
            const auto vertexIndex = static_cast<uint32_t>(result.vertices.size());
            result.vertices.push_back(vertex);

            if (hasColors)
            {
                result.vertexColors.push_back(color);
            }

            welded.emplace(key, vertexIndex);
            cornerVertex[index] = vertexIndex;
            return vertexIndex;
        };

        for (const uint32_t faceIndex : faces)
        {
            const ufbx_face face = mesh.faces.data[faceIndex];
            uint32_t triangleCount = 1;

            if (face.num_indices == 3)
            {
                triangleScratch[0] = face.index_begin;
                triangleScratch[1] = face.index_begin + 1;
                triangleScratch[2] = face.index_begin + 2;
            }
            else if (face.num_indices == 4)
            {
                TriangulateQuad(mesh, face, triangleScratch.data());
                triangleCount = 2;
            }
            else
            {
                // Earcut may return fewer triangles for a degenerate polygon, as Assimp does.
                triangleCount = TriangulatePolygon(mesh, face, polygonCorners, polygon, triangleScratch.data());
            }

            for (uint32_t triangle = 0; triangle < triangleCount; ++triangle)
            {
                const uint32_t* corner = triangleScratch.data() + triangle * 3;
                const uint32_t a = vertexOf(corner[0]);
                const uint32_t b = vertexOf(corner[mirrored ? 2 : 1]);
                const uint32_t c = vertexOf(corner[mirrored ? 1 : 2]);
                result.indices.push_back(a);
                result.indices.push_back(b);
                result.indices.push_back(c);
            }
        }

        FinishMesh(result);
        return result;
    }

    std::vector<Part> ImportUfbx(const std::filesystem::path& path, MeshUVOrientation uvOrientation,
        size_t geometryByteLimit, const MeshImportUnits& units)
    {
        UfbxScene loaded;

        {
            const MeshLoadTiming::AddScope parseTiming(MeshLoadTiming::CurrentImport().parseMilliseconds);
            LoadUfbx(path, true, loaded);
        }

        const ufbx_scene& scene = *loaded.scene;
        MeshLoadTiming::CurrentImport().meshes = scene.meshes.count;
        Require(scene.root_node != nullptr, "Scene has no complete mesh hierarchy.");
        const double unitScale = units.mode == MeshImportUnitMode::FileUnits ? UfbxFileUnitScale(path, scene) : units.scale;
        const Affine root = RootAxisTransform(scene);

        UfbxMaterials materials;
        // Assimp converts a shared mesh once, with the materials of its first node; later instances reuse them.
        std::unordered_map<const ufbx_mesh*, const ufbx_node*> firstOwner;
        std::vector<Part> meshes;
        std::vector<uint32_t> triangleScratch;
        size_t geometryBytes = 0;

        struct PendingNode
        {
            const ufbx_node* node;
            LevelTag parentLevel;
        };

        std::vector<PendingNode> pending{{scene.root_node, {}}};
        std::unordered_set<const ufbx_node*> visited;

        while (!pending.empty())
        {
            const PendingNode entry = pending.back();
            const ufbx_node* node = entry.node;
            pending.pop_back();
            Require(node && visited.insert(node).second, "Scene contains a null, repeated, or cyclic node.");

            try
            {
                const ufbx_mesh* mesh = node->mesh;
                LevelTag level = entry.parentLevel;

                if (level.group.empty())
                {
                    level = NameLevel({node->name.data, node->name.length});
                }

                // An LOD group's children are its levels, in order.
                const bool isLevelGroup = level.group.empty() && node->attrib_type == UFBX_ELEMENT_LOD_GROUP;

                if (mesh && mesh->num_faces > 0 && mesh->num_indices > 0)
                {
                    const ufbx_node* owner = firstOwner.emplace(mesh, node).first->second;
                    const Affine transform = root * Affine::From(node->geometry_to_world);

                    // Parts in the order of each material's first face.
                    std::vector<uint32_t> partOrder;
                    std::unordered_map<uint32_t, std::vector<uint32_t>> partFaces;
                    const bool hasMaterials = mesh->face_material.count == mesh->num_faces && owner->materials.count > 0;

                    for (uint32_t face = 0; face < mesh->num_faces; ++face)
                    {
                        const uint32_t local = hasMaterials ? mesh->face_material.data[face] : 0;
                        auto& list = partFaces[local];

                        if (list.empty())
                        {
                            partOrder.push_back(local);
                        }

                        list.push_back(face);
                    }

                    triangleScratch.resize((std::max<size_t>)(mesh->max_face_triangles, 2) * 3);
                    std::vector<uint32_t> cornerVertex(mesh->num_indices, UINT32_MAX);

                    for (const uint32_t local : partOrder)
                    {
                        const auto& faces = partFaces[local];
                        size_t corners = 0;

                        for (const uint32_t face : faces)
                        {
                            corners += mesh->faces.data[face].num_indices;
                        }

                        const bool hasColors = units.vertexColors == MeshVertexColorImport::Auto && mesh->vertex_color.exists;
                        const size_t colorBytes = hasColors ? sizeof(std::uint32_t) : 0;
                        const auto required = std::uint64_t(corners) * (sizeof(Vertex) + colorBytes) +
                            std::uint64_t(corners) * 3 * sizeof(uint32_t) + 4096;
                        Require(required <= geometryByteLimit - geometryBytes,
                            "Mesh conversion exceeds the configured geometry budget.");
                        geometryBytes += static_cast<size_t>(required);

                        const ufbx_material* material = hasMaterials && local < owner->materials.count ?
                            owner->materials.data[local] : nullptr;
                        const uint32_t materialIndex = materials.Index(material);

                        ImportedMesh part;

                        try
                        {
                            const MeshLoadTiming::AddScope convertTiming(MeshLoadTiming::CurrentImport().convertMilliseconds);
                            part = ConvertUfbxPart(*mesh, faces, transform, uvOrientation, unitScale, units, triangleScratch,
                                cornerVertex);
                        }
                        catch (const std::exception& error)
                        {
                            Fail("Mesh '" + std::string(mesh->name.data, mesh->name.length) + "': " + error.what());
                        }

                        const std::string& materialName = materials.names[materialIndex];
                        const std::string slotName = !materialName.empty() ? materialName :
                            "Material " + std::to_string(materialIndex);
                        const std::string meshName = mesh->name.length ? std::string(mesh->name.data, mesh->name.length) :
                            node->name.length ? std::string(node->name.data, node->name.length) :
                            "Mesh " + std::to_string(meshes.size());

                        part.metadata = {{{0, static_cast<uint32_t>(part.indices.size()), 0, meshName}},
                            {{"default", slotName, materialIndex}}};
                        std::string metadataError;
                        Require(ValidateMeshMetadata(part.metadata, part.indices.size(), metadataError), metadataError.c_str());
                        meshes.push_back({std::move(part), level});
                    }
                }

                // Reverse push keeps the depth-first order of the Assimp path.
                for (size_t i = node->children.count; i > 0; --i)
                {
                    LevelTag childLevel = level;

                    if (isLevelGroup)
                    {
                        childLevel = {"group:" + std::to_string(node->element_id),
                            (std::min)(static_cast<unsigned int>(i - 1), MaximumLevel)};
                    }

                    pending.push_back({node->children.data[i - 1], std::move(childLevel)});
                }
            }
            catch (const std::exception& error)
            {
                Fail("Node '" + std::string(node->name.data, node->name.length) + "': " + error.what());
            }
        }

        Require(!meshes.empty(), "Scene contains no usable triangle geometry.");
        return meshes;
    }

    bool UseUfbx(const std::filesystem::path& path, ModelImporter::FBXParser parser)
    {
        if (_wcsicmp(path.extension().c_str(), L".fbx") != 0 || parser == ModelImporter::FBXParser::Assimp)
        {
            return false;
        }

        if (parser == ModelImporter::FBXParser::UFBX)
        {
            return true;
        }

        return FbxImporterSwitch() == FbxImporter::UFBX;
    }

    std::vector<Part> Import(const std::filesystem::path& path, MeshUVOrientation uvOrientation,
        size_t geometryByteLimit, const MeshImportUnits& units, ModelImporter::FBXParser parser)
    {
        Require(uvOrientation == MeshUVOrientation::PreserveSource || uvOrientation == MeshUVOrientation::FlipV,
            "Unsupported mesh UV orientation policy.");
        Require(units.IsValid(), "Invalid mesh import-unit policy.");

        auto meshes = UseUfbx(path, parser) ? ImportUfbx(path, uvOrientation, geometryByteLimit, units) :
            ImportAssimp(path, uvOrientation, geometryByteLimit, units);
        DropWhiteVertexColors(meshes);
        return meshes;
    }

    // The parts drawn at `level`, in source order: per group, its coarsest level up to that one (its finest if it starts
    // later), and everything outside a group.
    std::vector<const ImportedMesh*> PartsOfLevel(const std::vector<Part>& parts, unsigned int level)
    {
        std::map<std::string, unsigned int> chosen;

        for (const Part& part : parts)
        {
            const unsigned int candidate = part.level.level;
            const auto [entry, inserted] = chosen.emplace(part.level.group, candidate);
            const unsigned int current = entry->second;
            const bool better = candidate <= level ? current > level || candidate > current : candidate < current;

            if (!inserted && better)
            {
                entry->second = candidate;
            }
        }

        std::vector<const ImportedMesh*> result;

        for (const Part& part : parts)
        {
            if (part.level.level == chosen.at(part.level.group))
            {
                result.push_back(&part.mesh);
            }
        }

        return result;
    }

    // Concatenates parts into `result` (an ImportedMesh or an ImportedMeshLevel). Their materials become slots of `slots`,
    // found by the source's material index, or by name when they come from a level's own file.
    template <typename Geometry>
    void FlattenParts(const std::vector<const ImportedMesh*>& parts, bool slotsByName, std::vector<MeshMaterialSlot>& slots,
        std::vector<MeshSubmesh>& submeshes, Geometry& result)
    {
        size_t vertexCount = 0;
        size_t indexCount = 0;
        bool hasColors = false;

        for (const ImportedMesh* part : parts)
        {
            Require(part->vertices.size() <= MaxVertices - vertexCount && part->indices.size() <= MaxIndices - indexCount,
                "Flattened mesh exceeds supported buffer sizes.");
            vertexCount += part->vertices.size();
            indexCount += part->indices.size();
            hasColors = hasColors || !part->vertexColors.empty();
        }

        result.vertices.reserve(vertexCount);
        result.indices.reserve(indexCount);
        result.vertexColors.reserve(hasColors ? vertexCount : 0);

        for (const ImportedMesh* part : parts)
        {
            const ImportedMesh& mesh = *part;
            const uint32_t baseVertex = static_cast<uint32_t>(result.vertices.size());
            const uint32_t firstIndex = static_cast<uint32_t>(result.indices.size());
            result.vertices.insert(result.vertices.end(), mesh.vertices.begin(), mesh.vertices.end());

            if (hasColors && mesh.vertexColors.empty())
            {
                result.vertexColors.resize(result.vertices.size(), WhiteVertexColor);
            }
            else if (hasColors)
            {
                result.vertexColors.insert(result.vertexColors.end(), mesh.vertexColors.begin(), mesh.vertexColors.end());
            }

            const auto& sourceSlot = mesh.metadata.materialSlots.front();
            auto slot = std::find_if(slots.begin(), slots.end(), [&](const MeshMaterialSlot& existing)
            {
                return slotsByName ? existing.name == sourceSlot.name :
                    existing.sourceMaterialIndex == sourceSlot.sourceMaterialIndex;
            });

            if (slot == slots.end() && slotsByName)
            {
                // A material index of another file means nothing in this one.
                slots.push_back({"level-material:" + sourceSlot.name, sourceSlot.name, UINT32_MAX});
                slot = slots.end() - 1;
            }
            else if (slot == slots.end())
            {
                slots.push_back({"material:" + std::to_string(sourceSlot.sourceMaterialIndex), sourceSlot.name,
                    sourceSlot.sourceMaterialIndex});
                slot = slots.end() - 1;
            }

            submeshes.push_back({firstIndex, static_cast<uint32_t>(mesh.indices.size()),
                static_cast<uint32_t>(slot - slots.begin()), mesh.metadata.submeshes.front().name});

            for (uint32_t index : mesh.indices)
            {
                Require(index < mesh.vertices.size() && index <= UINT32_MAX - baseVertex,
                    "Flattened mesh index rebasing overflow.");
                result.indices.push_back(baseVertex + index);
            }
        }

        CalculateBounds(result);
    }

    void AddAuthoredLevel(const std::vector<const ImportedMesh*>& parts, bool slotsByName, ImportedMesh& mesh)
    {
        ImportedMeshLevel& level = mesh.coarserLevels.emplace_back();
        FlattenParts(parts, slotsByName, mesh.metadata.materialSlots, level.submeshes, level);

        // As a cooked level reads back: its submeshes are named after their slots.
        for (MeshSubmesh& submesh : level.submeshes)
        {
            submesh.name = mesh.metadata.materialSlots[submesh.materialSlot].name;
        }
    }
}

std::filesystem::path ModelImporter::LevelFile(const std::filesystem::path& path, unsigned int level)
{
    auto stem = path.stem().wstring();
    constexpr std::wstring_view LevelZero = L"_LOD0";

    if (stem.size() > LevelZero.size() && _wcsicmp(stem.c_str() + stem.size() - LevelZero.size(), LevelZero.data()) == 0)
    {
        stem.resize(stem.size() - LevelZero.size());
    }

    return path.parent_path() / (stem + L"_LOD" + std::to_wstring(level) + path.extension().wstring());
}

std::vector<std::filesystem::path> ModelImporter::LevelFiles(const std::filesystem::path& path)
{
    std::vector<std::filesystem::path> result;

    for (unsigned int level = 1; level <= MaximumLevel; ++level)
    {
        auto file = LevelFile(path, level);
        std::error_code error;

        if (!std::filesystem::is_regular_file(file, error))
        {
            break;
        }

        result.push_back(std::move(file));
    }

    return result;
}

std::uint64_t ModelImporter::LevelFilesDigest(const std::filesystem::path& path)
{
    const auto files = LevelFiles(path);

    if (files.empty())
    {
        return 0;
    }

    std::uint64_t hash = 1469598103934665603ull;
    const auto mix = [&hash](std::uint32_t value)
    {
        hash = (hash ^ value) * 1099511628211ull;
    };

    std::vector<char> buffer(1024 * 1024);

    for (const auto& level : files)
    {
        std::ifstream file(level, std::ios::binary);

        while (file.read(buffer.data(), static_cast<std::streamsize>(buffer.size())) || file.gcount() > 0)
        {
            std::for_each_n(buffer.begin(), file.gcount(), [&](char byte) { mix(static_cast<unsigned char>(byte)); });
        }

        // The boundary between files.
        mix(0x100u);
    }

    return hash;
}

std::vector<ImportedMesh> ModelImporter::Load(const std::filesystem::path& path, MeshUVOrientation uvOrientation,
    MeshImportUnits units, FBXParser parser)
{
    try
    {
        const auto parts = Import(path, uvOrientation, (std::numeric_limits<size_t>::max)(), units, parser);
        std::vector<ImportedMesh> result;

        for (const ImportedMesh* part : PartsOfLevel(parts, 0))
        {
            result.push_back(*part);
        }

        return result;
    }
    catch (const std::exception& error)
    {
        throw std::runtime_error("Failed to import model '" + path.string() + "': " + error.what());
    }
}

ImportedMesh ModelImporter::LoadFlattened(const std::filesystem::path& path, MeshUVOrientation uvOrientation,
    size_t geometryByteLimit, MeshImportUnits units, FBXParser parser)
{
    try
    {
        const auto parts = Import(path, uvOrientation, geometryByteLimit, units, parser);
        const MeshLoadTiming::AddScope flattenTiming(MeshLoadTiming::CurrentImport().flattenMilliseconds);
        ImportedMesh result;
        auto drawn = PartsOfLevel(parts, 0);
        FlattenParts(drawn, false, result.metadata.materialSlots, result.metadata.submeshes, result);

        for (unsigned int level = 1; level <= MaximumLevel; ++level)
        {
            auto coarser = PartsOfLevel(parts, level);

            if (coarser != drawn)
            {
                AddAuthoredLevel(coarser, false, result);
                drawn = std::move(coarser);
            }
        }

        // Levels inside the file win over files beside it.
        if (result.coarserLevels.empty())
        {
            for (const auto& file : LevelFiles(path))
            {
                const auto levelParts = Import(file, uvOrientation, geometryByteLimit, units, parser);
                AddAuthoredLevel(PartsOfLevel(levelParts, 0), true, result);
            }
        }

        if (result.metadata.materialSlots.size() == 1)
        {
            result.metadata.materialSlots.front().id = "default";
        }

        std::string metadataError;
        Require(ValidateMeshMetadata(result.metadata, result.indices.size(), metadataError), metadataError.c_str());

        if (units.levels == MeshLevelMode::Off)
        {
            result.coarserLevels.clear();
            OrderForMeshClusters(result.vertices, result.indices, result.metadata.submeshes);
            result.displacementAdjacency = BuildMeshDisplacementAdjacency(result.vertices, result.indices);
            MeshWind::AnalyzeMesh(units.wind, result);
            return result;
        }

        MeshLevels::MeasureErrors(result);
        MeshLevels::Generate(result, units.levels, geometryByteLimit);

        for (ImportedMeshLevel& level : result.coarserLevels)
        {
            level.error *= std::exp2(-units.levelBias);
            OrderForMeshClusters(level.vertices, level.indices, level.submeshes);
        }

        OrderForMeshClusters(result.vertices, result.indices, result.metadata.submeshes);
        result.displacementAdjacency = BuildMeshDisplacementAdjacency(result.vertices, result.indices);
        // Foliage wind: after the final vertex order of every level.
        MeshWind::AnalyzeMesh(units.wind, result);

        return result;
    }
    catch (const std::exception& error)
    {
        throw std::runtime_error("Failed to flatten model '" + path.string() + "': " + error.what());
    }
}

double ModelImporter::InspectFBXUnitScale(const std::filesystem::path& path, FBXParser parser)
{
    if (UseUfbx(path, parser))
    {
        UfbxScene loaded;
        LoadUfbx(path, false, loaded);
        return UfbxFileUnitScale(path, *loaded.scene);
    }

    Assimp::Importer importer;
    const auto* scene = importer.ReadFile(path.string(), aiProcess_ValidateDataStructure);
    Require(scene != nullptr, (std::string("Assimp: ") + importer.GetErrorString()).c_str());
    return FileUnitScale(path, *scene);
}
