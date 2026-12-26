#include "assets/SurfaceUV.h"

#include "assets/ImportedMesh.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <numbers>
#include <unordered_map>

namespace SurfaceUV
{
    namespace
    {
        bool ReadPair(const nlohmann::json& value, std::array<float, 2>& pair, const char* name, std::string& error)
        {
            if(!value.is_array() || value.size() != 2 || !value[0].is_number() || !value[1].is_number())
            {
                error = std::string(name) + " must be an array of two numbers.";
                return false;
            }

            pair = {value[0].get<float>(), value[1].get<float>()};
            return true;
        }

        nlohmann::json ToJson(const UVTransform& transform)
        {
            nlohmann::json value = nlohmann::json::object();

            if(transform.tiling != std::array<float, 2>{1.0f, 1.0f})
            {
                value["tiling"] = transform.tiling;
            }

            if(transform.offset != std::array<float, 2>{0.0f, 0.0f})
            {
                value["offset"] = transform.offset;
            }

            return value;
        }

        bool FromJson(const nlohmann::json& value, UVTransform& transform, std::string& error)
        {
            if(!value.is_object())
            {
                error = "A UV transform must be an object.";
                return false;
            }

            for(auto member = value.begin(); member != value.end(); ++member)
            {
                if(member.key() != "tiling" && member.key() != "offset")
                {
                    error = "Unknown UV transform member: " + member.key();
                    return false;
                }
            }

            UVTransform read;

            if(value.contains("tiling") && !ReadPair(value.at("tiling"), read.tiling, "UV tiling", error))
            {
                return false;
            }

            if(value.contains("offset") && !ReadPair(value.at("offset"), read.offset, "UV offset", error))
            {
                return false;
            }

            if(!IsValid(read))
            {
                error = "UV tiling must be positive and UV values finite.";
                return false;
            }

            transform = read;
            return true;
        }

        void Apply(float uv[2], const UVTransform& transform) noexcept
        {
            uv[0] = uv[0] * transform.tiling[0] + transform.offset[0];
            uv[1] = uv[1] * transform.tiling[1] + transform.offset[1];
        }

        // Real-size factors for one vertex of a primitive (shape None: identity).
        std::array<float, 2> PrimitiveFactors(const PrimitiveScale& primitive, const Vertex& vertex) noexcept
        {
            switch(primitive.shape)
            {
            case PrimitiveUVShape::Cube: return CubeFaceFactors(primitive, vertex.normal);
            case PrimitiveUVShape::Sphere: return SphereFactors(primitive);
            case PrimitiveUVShape::None: break;
            }

            return {1.0f, 1.0f};
        }

        // One level's vertices, indices, per-vertex streams and submeshes, so level 0 and the coarser levels share the code.
        struct LevelView
        {
            std::vector<Vertex>& vertices;
            std::vector<std::uint32_t>& indices;
            std::vector<std::uint32_t>& vertexColors;
            std::vector<MeshLevelMorph>& levelMorph;
            std::vector<std::uint32_t>& windStream;
            const std::vector<MeshSubmesh>& submeshes;
        };

        // Returns whether vertices were added (index-dependent caches must then be rebuilt).
        bool BakeLevel(LevelView level, const MeshMetadata& metadata, const BakeSpec& spec, std::string* error, bool& ok)
        {
            ok = true;
            const std::size_t original = level.vertices.size();
            // For each original vertex: the slot transform it got (index into `transforms`), and its copies by transform.
            std::vector<int> assigned(original, -1);
            std::unordered_map<std::uint64_t, std::uint32_t> copies;
            std::vector<const UVTransform*> transforms;
            static const UVTransform Identity{};

            const auto transformIndex = [&](const UVTransform* transform)
            {
                const auto found = std::find_if(transforms.begin(), transforms.end(),
                    [&](const UVTransform* known) { return *known == *transform; });

                if(found != transforms.end())
                {
                    return static_cast<int>(found - transforms.begin());
                }

                transforms.push_back(transform);
                return static_cast<int>(transforms.size() - 1);
            };

            for(const MeshSubmesh& submesh : level.submeshes)
            {
                if(submesh.materialSlot >= metadata.materialSlots.size() ||
                    static_cast<std::size_t>(submesh.firstIndex) + submesh.indexCount > level.indices.size())
                {
                    if(error)
                    {
                        *error = "The mesh's submeshes do not match its material slots or indices.";
                    }

                    ok = false;
                    return false;
                }

                const auto slot = spec.slots.find(metadata.materialSlots[submesh.materialSlot].id);
                const UVTransform* transform = slot == spec.slots.end() ? &Identity : &slot->second;
                const int wanted = transformIndex(transform);

                for(std::uint32_t corner = 0; corner < submesh.indexCount; ++corner)
                {
                    std::uint32_t& index = level.indices[submesh.firstIndex + corner];

                    if(index >= original)
                    {
                        if(error)
                        {
                            *error = "The mesh has an index past its vertices.";
                        }

                        ok = false;
                        return false;
                    }

                    if(assigned[index] < 0)
                    {
                        assigned[index] = wanted;
                        continue;
                    }

                    if(assigned[index] == wanted)
                    {
                        continue;
                    }

                    // Shared by a slot with another transform: this submesh gets its own copy of the vertex.
                    const std::uint64_t key = (static_cast<std::uint64_t>(index) << 20) | static_cast<std::uint64_t>(wanted);
                    const auto copy = copies.find(key);

                    if(copy != copies.end())
                    {
                        index = copy->second;
                        continue;
                    }

                    const auto added = static_cast<std::uint32_t>(level.vertices.size());
                    level.vertices.push_back(level.vertices[index]);

                    if(level.vertexColors.size() == added)
                    {
                        level.vertexColors.push_back(level.vertexColors[index]);
                    }

                    if(level.levelMorph.size() == added)
                    {
                        level.levelMorph.push_back(level.levelMorph[index]);
                    }

                    if(level.windStream.size() == added)
                    {
                        level.windStream.push_back(level.windStream[index]);
                    }

                    assigned.push_back(wanted);
                    copies.emplace(key, added);
                    index = added;
                }
            }

            for(std::size_t vertex = 0; vertex < level.vertices.size(); ++vertex)
            {
                Vertex& value = level.vertices[vertex];
                const std::array<float, 2> factors = PrimitiveFactors(spec.primitive, value);
                value.uv[0] *= factors[0];
                value.uv[1] *= factors[1];

                if(vertex < assigned.size() && assigned[vertex] >= 0)
                {
                    Apply(value.uv, *transforms[static_cast<std::size_t>(assigned[vertex])]);
                }
            }

            return level.vertices.size() != original;
        }
    }

    UVTransform Compose(const UVTransform& first, const UVTransform& then) noexcept
    {
        UVTransform result;

        for(int axis = 0; axis < 2; ++axis)
        {
            result.tiling[axis] = first.tiling[axis] * then.tiling[axis];
            result.offset[axis] = first.offset[axis] * then.tiling[axis] + then.offset[axis];
        }

        return result;
    }

    UVTransform Relative(const UVTransform& wanted, const UVTransform& applied) noexcept
    {
        UVTransform result;

        for(int axis = 0; axis < 2; ++axis)
        {
            // (uv * t + o) * a.t + a.o == uv * w.t + w.o  =>  t = w.t / a.t, o = (w.o - a.o) / a.t.
            result.tiling[axis] = wanted.tiling[axis] / applied.tiling[axis];
            result.offset[axis] = (wanted.offset[axis] - applied.offset[axis]) / applied.tiling[axis];
        }

        return result;
    }

    UVTransform Effective(const UVTransform* objectOverride, const UVTransform* meshDefault,
        const UVTransform* legacyMaterial) noexcept
    {
        if(objectOverride)
        {
            return *objectOverride;
        }

        if(meshDefault)
        {
            return *meshDefault;
        }

        return legacyMaterial ? *legacyMaterial : UVTransform{};
    }

    BakeSpec ResolveBake(const ResolveInput& input)
    {
        BakeSpec spec;

        if(input.primitive != PrimitiveUVShape::None && input.followObjectSize)
        {
            spec.primitive.shape = input.primitive;
            spec.primitive.scale = input.worldSize;
            spec.primitive.textureSize = std::clamp(std::isfinite(input.textureSize) ? input.textureSize : 1.0f,
                MinimumTextureSize, MaximumTextureSize);

            if(input.primitive == PrimitiveUVShape::Cube)
            {
                static constexpr float axes[3][3] = {{1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}};
                bool unit = true;

                for(const auto& axis : axes)
                {
                    const auto factors = CubeFaceFactors(spec.primitive, axis);
                    unit = unit && factors[0] == 1.0f && factors[1] == 1.0f;
                }

                if(unit)
                {
                    spec.primitive = {};
                }
            }

            if(spec.primitive.shape != PrimitiveUVShape::None)
            {
                // The key and the bake use the quantised size only: equal factors, one copy.
                for(float& value : spec.primitive.scale)
                {
                    value = QuantiseFactor(std::fabs(value));
                }
            }
        }

        static const std::vector<MeshSlotUVTransform> none;
        const auto& overrides = input.overrides ? *input.overrides : none;
        const auto& defaults = input.meshDefaults ? *input.meshDefaults : none;

        for(const auto& [slot, legacy] : input.slots)
        {
            const UVTransform* own = FindSlot(overrides, slot);
            const UVTransform* fallback = FindSlot(defaults, slot);

            if(!own && !fallback)
            {
                continue; // The material's own (legacy) transform, unchanged.
            }

            const UVTransform applied = IsValid(legacy) ? legacy : UVTransform{};
            const UVTransform bake = Relative(Effective(own, fallback, &applied), applied);

            if(!bake.IsIdentity() && IsValid(bake))
            {
                spec.slots.emplace(slot, bake);
            }
        }

        return spec;
    }

    const UVTransform* FindSlot(const std::vector<MeshSlotUVTransform>& defaults, std::string_view slot) noexcept
    {
        const auto found = std::find_if(defaults.begin(), defaults.end(),
            [&](const MeshSlotUVTransform& entry) { return entry.slot == slot; });
        return found == defaults.end() ? nullptr : &found->transform;
    }

    std::string ToJsonText(const UVTransform& transform)
    {
        return ToJson(transform).dump();
    }

    bool FromJsonText(std::string_view text, UVTransform& transform, std::string& error)
    {
        const nlohmann::json value = nlohmann::json::parse(text.begin(), text.end(), nullptr, false);

        if(value.is_discarded())
        {
            error = "A UV transform is not valid JSON.";
            return false;
        }

        return FromJson(value, transform, error);
    }

    void SetSlot(std::vector<MeshSlotUVTransform>& slots, std::string_view slot, const UVTransform& transform)
    {
        const auto at = std::lower_bound(slots.begin(), slots.end(), slot,
            [](const MeshSlotUVTransform& entry, std::string_view key) { return entry.slot < key; });

        if(at != slots.end() && at->slot == slot)
        {
            at->transform = transform;
            return;
        }

        slots.insert(at, MeshSlotUVTransform{std::string(slot), transform});
    }

    bool EraseSlot(std::vector<MeshSlotUVTransform>& slots, std::string_view slot)
    {
        const auto at = std::find_if(slots.begin(), slots.end(),
            [&](const MeshSlotUVTransform& entry) { return entry.slot == slot; });

        if(at == slots.end())
        {
            return false;
        }

        slots.erase(at);
        return true;
    }

    std::string SlotsToJsonText(const std::vector<MeshSlotUVTransform>& slots)
    {
        nlohmann::json value = nlohmann::json::object();

        for(const auto& entry : slots)
        {
            value[entry.slot] = ToJson(entry.transform);
        }

        return value.dump();
    }

    bool SlotsFromJsonText(std::string_view text, std::vector<MeshSlotUVTransform>& slots, std::string& error)
    {
        const nlohmann::json value = nlohmann::json::parse(text.begin(), text.end(), nullptr, false);

        if(value.is_discarded() || !value.is_object())
        {
            error = "Per-slot UV transforms must be a JSON object.";
            return false;
        }

        // nlohmann::json objects iterate in key order, so the list comes out sorted and without duplicates.
        std::vector<MeshSlotUVTransform> read;

        for(auto member = value.begin(); member != value.end(); ++member)
        {
            if(member.key().empty())
            {
                error = "A per-slot UV transform needs a slot id.";
                return false;
            }

            MeshSlotUVTransform entry{member.key(), {}};

            if(!FromJson(member.value(), entry.transform, error))
            {
                return false;
            }

            read.push_back(std::move(entry));
        }

        slots = std::move(read);
        return true;
    }

    PrimitiveUVShape PrimitiveShapeForPath(std::string_view relativePath) noexcept
    {
        std::string path(relativePath);
        std::replace(path.begin(), path.end(), '\\', '/');
        std::transform(path.begin(), path.end(), path.begin(), [](char c) { return static_cast<char>(std::tolower(
            static_cast<unsigned char>(c))); });

        if(path == "meshes/engineprimitive_cube_v1.fbx")
        {
            return PrimitiveUVShape::Cube;
        }

        if(path == "meshes/engineprimitive_sphere_v1.fbx")
        {
            return PrimitiveUVShape::Sphere;
        }

        return PrimitiveUVShape::None;
    }

    float QuantiseFactor(float factor) noexcept
    {
        const float quantised = std::round(factor * 1024.0f) / 1024.0f;
        return quantised > 0.0f ? quantised : 1.0f / 1024.0f;
    }

    std::array<float, 2> CubeFaceFactors(const PrimitiveScale& primitive, const float normal[3]) noexcept
    {
        const float size = std::clamp(primitive.textureSize, MinimumTextureSize, MaximumTextureSize);
        const float x = std::fabs(primitive.scale[0]) / size;
        const float y = std::fabs(primitive.scale[1]) / size;
        const float z = std::fabs(primitive.scale[2]) / size;
        const float nx = std::fabs(normal[0]), ny = std::fabs(normal[1]), nz = std::fabs(normal[2]);

        // PrimitiveMeshAssets::Generate: X faces run U along Z and V along Y; Y faces U along X, V along Z; Z faces U along
        // X, V along Y.
        if(nx >= ny && nx >= nz)
        {
            return {QuantiseFactor(z), QuantiseFactor(y)};
        }

        if(ny >= nz)
        {
            return {QuantiseFactor(x), QuantiseFactor(z)};
        }

        return {QuantiseFactor(x), QuantiseFactor(y)};
    }

    std::array<float, 2> SphereFactors(const PrimitiveScale& primitive) noexcept
    {
        const float size = std::clamp(primitive.textureSize, MinimumTextureSize, MaximumTextureSize);
        const float average = (std::fabs(primitive.scale[0]) + std::fabs(primitive.scale[1]) + std::fabs(primitive.scale[2])) / 3.0f;
        // A unit sphere has diameter 1: the circumference is pi * diameter, a meridian from pole to pole half of it.
        const float circumference = std::numbers::pi_v<float> * average;
        return {QuantiseFactor(circumference / size), QuantiseFactor(0.5f * circumference / size)};
    }

    bool BakeSpec::Empty() const noexcept
    {
        return primitive.shape == PrimitiveUVShape::None &&
            std::all_of(slots.begin(), slots.end(), [](const auto& entry) { return entry.second.IsIdentity(); });
    }

    std::string BakeSpec::Key() const
    {
        std::string key;
        char buffer[160];

        if(primitive.shape != PrimitiveUVShape::None)
        {
            // The factors, not the raw scale, decide the geometry: two objects with the same factors share a mesh.
            const float up[3] = {0.0f, 1.0f, 0.0f}, side[3] = {1.0f, 0.0f, 0.0f}, front[3] = {0.0f, 0.0f, 1.0f};
            const auto a = primitive.shape == PrimitiveUVShape::Cube ? CubeFaceFactors(primitive, side) : SphereFactors(primitive);
            const auto b = primitive.shape == PrimitiveUVShape::Cube ? CubeFaceFactors(primitive, up) : a;
            const auto c = primitive.shape == PrimitiveUVShape::Cube ? CubeFaceFactors(primitive, front) : a;
            std::snprintf(buffer, sizeof(buffer), "p%d:%.9g,%.9g,%.9g,%.9g,%.9g,%.9g;", static_cast<int>(primitive.shape),
                a[0], a[1], b[0], b[1], c[0], c[1]);
            key += buffer;
        }

        for(const auto& [slot, transform] : slots)
        {
            if(transform.IsIdentity())
            {
                continue;
            }

            std::snprintf(buffer, sizeof(buffer), "=%.9g,%.9g,%.9g,%.9g;", transform.tiling[0], transform.tiling[1],
                transform.offset[0], transform.offset[1]);
            key += std::to_string(slot.size()) + ":" + slot + buffer;
        }

        return key;
    }

    bool Bake(ImportedMesh& geometry, const BakeSpec& spec, std::string* error)
    {
        bool ok = true;
        const bool grew = BakeLevel({geometry.vertices, geometry.indices, geometry.vertexColors, geometry.levelMorph,
            geometry.windStream, geometry.metadata.submeshes}, geometry.metadata, spec, error, ok);

        if(!ok)
        {
            return false;
        }

        if(grew)
        {
            // Index-dependent data no longer matches; the upload and the preparation job rebuild it.
            geometry.silhouetteEdges.reset();
            geometry.clusters.reset();
            geometry.rayClusters.reset();
            geometry.displacementAdjacency = {};
        }

        for(ImportedMeshLevel& level : geometry.coarserLevels)
        {
            const bool levelGrew = BakeLevel({level.vertices, level.indices, level.vertexColors, level.levelMorph,
                level.windStream, level.submeshes}, geometry.metadata, spec, error, ok);

            if(!ok)
            {
                return false;
            }

            if(levelGrew)
            {
                level.silhouetteEdges.reset();
                level.clusters.reset();
                level.rayClusters.reset();
            }
        }

        return true;
    }
}
