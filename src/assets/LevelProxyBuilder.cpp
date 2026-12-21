#include "assets/LevelProxyBuilder.h"

#include "Renderer/TangentGenerator.h"

#include <meshoptimizer.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <optional>
#include <queue>
#include <thread>
#include <unordered_map>

namespace LevelProxy
{
namespace
{
    constexpr float Infinite = (std::numeric_limits<float>::max)();
    constexpr std::uint32_t None = (std::numeric_limits<std::uint32_t>::max)();
    // Empty texels around each chart, so neighbouring charts do not bleed into the first mips.
    constexpr std::uint32_t ChartPadding = 2;
    constexpr std::uint32_t MinimumTextureSize = 64;
    // Triangles turned further than this (cosine) from their chart's first triangle start another chart.
    constexpr float ChartSpread = 0.7f;

    struct Color
    {
        float r = 0.0f;
        float g = 0.0f;
        float b = 0.0f;
        float a = 1.0f;
    };

    float ToLinear(float value)
    {
        return value <= 0.04045f ? value / 12.92f : std::pow((value + 0.055f) / 1.055f, 2.4f);
    }

    float ToSRGB(float value)
    {
        value = std::clamp(value, 0.0f, 1.0f);
        return value <= 0.0031308f ? value * 12.92f : 1.055f * std::pow(value, 1.0f / 2.4f) - 0.055f;
    }

    std::uint8_t ToByte(float value)
    {
        return static_cast<std::uint8_t>(std::lround(std::clamp(value, 0.0f, 1.0f) * 255.0f));
    }

    Vector3 Minimum(const Vector3& a, const Vector3& b)
    {
        return {(std::min)(a.x, b.x), (std::min)(a.y, b.y), (std::min)(a.z, b.z)};
    }

    Vector3 Maximum(const Vector3& a, const Vector3& b)
    {
        return {(std::max)(a.x, b.x), (std::max)(a.y, b.y), (std::max)(a.z, b.z)};
    }

    float Axis(const Vector3& v, int axis)
    {
        return axis == 0 ? v.x : axis == 1 ? v.y : v.z;
    }

    // The replaced surfaces in level space: what the textures are baked from.
    struct Source
    {
        struct Corner
        {
            Vector3 normal;
            float uv[2]{};
            std::uint32_t color = 0xFFFFFFFFu;
        };

        struct Triangle
        {
            std::array<std::uint32_t, 3> corners{};
            const Material* material = nullptr;
            // Square root of (UV area / surface area): how many times the texture repeats per metre.
            float uvPerMetre = 0.0f;
            // Part of a plant: separate flat pieces up to this many metres across are leaves. 0 for anything else.
            float leafDiameter = 0.0f;
        };

        std::vector<Vector3> positions;
        std::vector<Corner> corners;
        std::vector<Triangle> triangles;
    };

    Vector3 TransformPoint(const Matrix4& m, const float* p)
    {
        return {m.m[0][0] * p[0] + m.m[0][1] * p[1] + m.m[0][2] * p[2] + m.m[0][3],
            m.m[1][0] * p[0] + m.m[1][1] * p[1] + m.m[1][2] * p[2] + m.m[1][3],
            m.m[2][0] * p[0] + m.m[2][1] * p[1] + m.m[2][2] * p[2] + m.m[2][3]};
    }

    // The columns' cross products: the inverse transpose without dividing, so a mirroring matrix flips the normal with the winding.
    std::array<Vector3, 3> NormalRows(const Matrix4& m, float& determinant)
    {
        const Vector3 x{m.m[0][0], m.m[1][0], m.m[2][0]};
        const Vector3 y{m.m[0][1], m.m[1][1], m.m[2][1]};
        const Vector3 z{m.m[0][2], m.m[1][2], m.m[2][2]};
        determinant = Vector3::Dot(x, Vector3::Cross(y, z));
        return {Vector3::Cross(y, z), Vector3::Cross(z, x), Vector3::Cross(x, y)};
    }

    float LargestScale(const Matrix4& m)
    {
        float largest = 0.0f;

        for(int column = 0; column < 3; ++column)
        {
            largest = (std::max)(largest, Vector3(m.m[0][column], m.m[1][column], m.m[2][column]).Length());
        }

        return largest;
    }

    // Leaves are thinned out by the mesh's coarser levels, which only plants have done to them.
    bool IsPlant(const ImportedMesh& mesh)
    {
        return !mesh.levelMorph.empty() ||
            std::ranges::any_of(mesh.coarserLevels, [](const ImportedMeshLevel& level) { return !level.levelMorph.empty(); });
    }

    void Append(Source& source, const Object& object, float tolerance)
    {
        constexpr float MaximumLeafShare = 0.25f;
        const ImportedMesh& mesh = *object.mesh;
        const std::vector<Vertex>* vertices = &mesh.vertices;
        const std::vector<std::uint32_t>* indices = &mesh.indices;
        const std::vector<std::uint32_t>* colors = &mesh.vertexColors;
        const std::vector<MeshSubmesh>* submeshes = &mesh.metadata.submeshes;
        const float scale = LargestScale(object.world);

        // The coarsest of its levels that stays well inside the tolerance.
        for(const ImportedMeshLevel& level : mesh.coarserLevels)
        {
            if(level.error * scale > tolerance * 0.5f)
            {
                break;
            }

            vertices = &level.vertices;
            indices = &level.indices;
            colors = &level.vertexColors;
            submeshes = &level.submeshes;
        }

        float determinant = 0.0f;
        const std::array<Vector3, 3> normalColumns = NormalRows(object.world, determinant);

        if(!std::isfinite(determinant) || determinant == 0.0f)
        {
            return;
        }

        const bool mirrored = determinant < 0.0f;
        const auto base = static_cast<std::uint32_t>(source.positions.size());
        const bool plant = IsPlant(mesh);
        Vector3 low{Infinite, Infinite, Infinite};
        Vector3 high{-Infinite, -Infinite, -Infinite};

        for(std::size_t index = 0; index < vertices->size(); ++index)
        {
            const Vertex& vertex = (*vertices)[index];
            Source::Corner corner;
            const Vector3 normal = normalColumns[0] * vertex.normal[0] + normalColumns[1] * vertex.normal[1] +
                normalColumns[2] * vertex.normal[2];
            corner.normal = (mirrored ? normal * -1.0f : normal).Normalized();
            corner.uv[0] = vertex.uv[0];
            corner.uv[1] = vertex.uv[1];
            corner.color = index < colors->size() ? (*colors)[index] : 0xFFFFFFFFu;
            source.positions.push_back(TransformPoint(object.world, vertex.position));
            source.corners.push_back(corner);
            low = Minimum(low, source.positions.back());
            high = Maximum(high, source.positions.back());
        }

        const float leafDiameter = vertices->empty() ? 0.0f : (high - low).Length() * MaximumLeafShare;

        for(const MeshSubmesh& submesh : *submeshes)
        {
            const Material* material = submesh.materialSlot < object.materials.size() ? object.materials[submesh.materialSlot].get() : nullptr;

            if(!material)
            {
                continue;
            }

            for(std::uint32_t index = submesh.firstIndex; index + 2 < submesh.firstIndex + submesh.indexCount; index += 3)
            {
                Source::Triangle triangle;
                triangle.corners = {base + (*indices)[index], base + (*indices)[index + (mirrored ? 2 : 1)],
                    base + (*indices)[index + (mirrored ? 1 : 2)]};
                triangle.material = material;
                const Vector3& a = source.positions[triangle.corners[0]];
                const float area = Vector3::Cross(source.positions[triangle.corners[1]] - a, source.positions[triangle.corners[2]] - a).Length();

                if(!(area > 0.0f) || !std::isfinite(area))
                {
                    continue;
                }

                const float* u = source.corners[triangle.corners[0]].uv;
                const float* v = source.corners[triangle.corners[1]].uv;
                const float* w = source.corners[triangle.corners[2]].uv;
                const float uvArea = std::fabs((v[0] - u[0]) * (w[1] - u[1]) - (w[0] - u[0]) * (v[1] - u[1])) *
                    std::fabs(material->uvTiling[0] * material->uvTiling[1]);
                triangle.leafDiameter = plant || material->opacityCutoff > 0.0f ? leafDiameter : 0.0f;
                triangle.uvPerMetre = std::isfinite(uvArea) ? std::sqrt(uvArea / area) : 0.0f;
                source.triangles.push_back(triangle);
            }
        }
    }

    // A box tree over the source triangles.
    class Tree
    {
    public:
        explicit Tree(const Source& source) : m_source(source)
        {
            const std::size_t count = source.triangles.size();
            m_order.resize(count);
            std::iota(m_order.begin(), m_order.end(), 0u);
            m_centres.resize(count);

            for(std::size_t index = 0; index < count; ++index)
            {
                const auto& corners = source.triangles[index].corners;
                m_centres[index] = (source.positions[corners[0]] + source.positions[corners[1]] + source.positions[corners[2]]) * (1.0f / 3.0f);
            }

            m_nodes.reserve(count / 2 + 1);
            m_nodes.emplace_back();
            Split(0, 0, static_cast<std::uint32_t>(count));
            m_centres.clear();
            m_centres.shrink_to_fit();
        }

        // Calls `hit(triangle, distance, b1, b2)` for every triangle the segment crosses.
        template<typename Hit>
        void Trace(const Vector3& origin, const Vector3& direction, float length, const Hit& hit) const
        {
            const Vector3 inverse{1.0f / NonZero(direction.x), 1.0f / NonZero(direction.y), 1.0f / NonZero(direction.z)};

            Visit([&](const Node& node)
            {
                float nearest = 0.0f;
                float furthest = length;

                for(int axis = 0; axis < 3; ++axis)
                {
                    const float a = (Axis(node.minimum, axis) - Axis(origin, axis)) * Axis(inverse, axis);
                    const float b = (Axis(node.maximum, axis) - Axis(origin, axis)) * Axis(inverse, axis);
                    nearest = (std::max)(nearest, (std::min)(a, b));
                    furthest = (std::min)(furthest, (std::max)(a, b));
                }

                return nearest <= furthest * 1.00001f;
            }, [&](std::uint32_t triangle)
            {
                const auto& corners = m_source.triangles[triangle].corners;
                const Vector3& a = m_source.positions[corners[0]];
                const Vector3 e1 = m_source.positions[corners[1]] - a;
                const Vector3 e2 = m_source.positions[corners[2]] - a;
                const Vector3 p = Vector3::Cross(direction, e2);
                const float determinant = Vector3::Dot(e1, p);

                if(determinant == 0.0f)
                {
                    return;
                }

                const Vector3 t = origin - a;
                const float b1 = Vector3::Dot(t, p) / determinant;
                const Vector3 q = Vector3::Cross(t, e1);
                const float b2 = Vector3::Dot(direction, q) / determinant;
                const float distance = Vector3::Dot(e2, q) / determinant;

                if(b1 >= 0.0f && b2 >= 0.0f && b1 + b2 <= 1.0f && distance >= 0.0f && distance <= length)
                {
                    hit(triangle, distance, b1, b2);
                }
            });
        }

        // Calls `found(triangle, squared distance, b1, b2)` with the nearest point of every triangle within `radius`.
        template<typename Found>
        void Near(const Vector3& point, float radius, const Found& found) const
        {
            Visit([&](const Node& node)
            {
                float squared = 0.0f;

                for(int axis = 0; axis < 3; ++axis)
                {
                    const float outside = (std::max)({Axis(node.minimum, axis) - Axis(point, axis), 0.0f, Axis(point, axis) - Axis(node.maximum, axis)});
                    squared += outside * outside;
                }

                return squared <= radius * radius;
            }, [&](std::uint32_t triangle)
            {
                float b1 = 0.0f;
                float b2 = 0.0f;
                const auto& corners = m_source.triangles[triangle].corners;
                const Vector3 closest = Closest(point, m_source.positions[corners[0]], m_source.positions[corners[1]],
                    m_source.positions[corners[2]], b1, b2);
                const Vector3 offset = closest - point;
                const float squared = Vector3::Dot(offset, offset);

                if(squared <= radius * radius)
                {
                    found(triangle, squared, b1, b2);
                }
            });
        }

    private:
        struct Node
        {
            Vector3 minimum{Infinite, Infinite, Infinite};
            Vector3 maximum{-Infinite, -Infinite, -Infinite};
            // Leaf: triangles m_order[first, first + count). Otherwise (count 0) the children are first and first + 1.
            std::uint32_t first = 0;
            std::uint32_t count = 0;
        };

        static constexpr std::uint32_t LeafTriangles = 4;

        static float NonZero(float value)
        {
            return std::fabs(value) < 1e-20f ? std::copysign(1e-20f, value) : value;
        }

        // Ericson, Real-Time Collision Detection, 5.1.5.
        static Vector3 Closest(const Vector3& p, const Vector3& a, const Vector3& b, const Vector3& c, float& b1, float& b2)
        {
            const Vector3 ab = b - a;
            const Vector3 ac = c - a;
            const Vector3 ap = p - a;
            const float d1 = Vector3::Dot(ab, ap);
            const float d2 = Vector3::Dot(ac, ap);
            const Vector3 bp = p - b;
            const float d3 = Vector3::Dot(ab, bp);
            const float d4 = Vector3::Dot(ac, bp);
            const Vector3 cp = p - c;
            const float d5 = Vector3::Dot(ab, cp);
            const float d6 = Vector3::Dot(ac, cp);
            const float va = d3 * d6 - d5 * d4;
            const float vb = d5 * d2 - d1 * d6;
            const float vc = d1 * d4 - d3 * d2;

            if(d1 <= 0.0f && d2 <= 0.0f)
            {
                b1 = b2 = 0.0f;
            }
            else if(d3 >= 0.0f && d4 <= d3)
            {
                b1 = 1.0f;
                b2 = 0.0f;
            }
            else if(vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f)
            {
                b1 = d1 / (d1 - d3);
                b2 = 0.0f;
            }
            else if(d6 >= 0.0f && d5 <= d6)
            {
                b1 = 0.0f;
                b2 = 1.0f;
            }
            else if(vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f)
            {
                b1 = 0.0f;
                b2 = d2 / (d2 - d6);
            }
            else if(va <= 0.0f && d4 - d3 >= 0.0f && d5 - d6 >= 0.0f)
            {
                b2 = (d4 - d3) / ((d4 - d3) + (d5 - d6));
                b1 = 1.0f - b2;
            }
            else
            {
                const float inverse = 1.0f / (va + vb + vc);
                b1 = vb * inverse;
                b2 = vc * inverse;
            }

            return a + ab * b1 + ac * b2;
        }

        template<typename Enter, typename Leaf>
        void Visit(const Enter& enter, const Leaf& leaf) const
        {
            std::array<std::uint32_t, 64> stack{};
            std::size_t depth = 0;
            stack[depth++] = 0;

            while(depth > 0)
            {
                const Node& node = m_nodes[stack[--depth]];

                if(!enter(node))
                {
                    continue;
                }

                if(node.count > 0)
                {
                    for(std::uint32_t index = 0; index < node.count; ++index)
                    {
                        leaf(m_order[node.first + index]);
                    }
                }
                else if(node.first > 0)
                {
                    stack[depth++] = node.first;
                    stack[depth++] = node.first + 1;
                }
            }
        }

        // Halves by count along the longest axis, so the depth stays below 32.
        void Split(std::uint32_t nodeIndex, std::uint32_t first, std::uint32_t count)
        {
            Node node;
            Vector3 low{Infinite, Infinite, Infinite};
            Vector3 high{-Infinite, -Infinite, -Infinite};

            for(std::uint32_t index = first; index < first + count; ++index)
            {
                for(const std::uint32_t corner : m_source.triangles[m_order[index]].corners)
                {
                    node.minimum = Minimum(node.minimum, m_source.positions[corner]);
                    node.maximum = Maximum(node.maximum, m_source.positions[corner]);
                }

                low = Minimum(low, m_centres[m_order[index]]);
                high = Maximum(high, m_centres[m_order[index]]);
            }

            if(count <= LeafTriangles)
            {
                node.first = first;
                node.count = count;
                m_nodes[nodeIndex] = node;
                return;
            }

            const Vector3 extent = high - low;
            const int axis = extent.x >= extent.y && extent.x >= extent.z ? 0 : extent.y >= extent.z ? 1 : 2;
            const std::uint32_t half = count / 2;
            std::nth_element(m_order.begin() + first, m_order.begin() + first + half, m_order.begin() + first + count,
                [this, axis](std::uint32_t a, std::uint32_t b)
                {
                    const float left = Axis(m_centres[a], axis);
                    const float right = Axis(m_centres[b], axis);
                    return left != right ? left < right : a < b;
                });
            node.first = static_cast<std::uint32_t>(m_nodes.size());
            m_nodes[nodeIndex] = node;
            m_nodes.emplace_back();
            m_nodes.emplace_back();
            Split(node.first, first, half);
            Split(node.first + 1, first + half, count - half);
        }

        const Source& m_source;
        std::vector<Node> m_nodes;
        std::vector<std::uint32_t> m_order;
        std::vector<Vector3> m_centres;
    };

    Color Texel(const Image& image, const Image::Level& level, std::int64_t x, std::int64_t y)
    {
        const std::int64_t width = level.width;
        const std::int64_t height = level.height;
        const std::size_t offset = static_cast<std::size_t>((((y % height) + height) % height) * width + ((x % width) + width) % width) * 4;
        const std::uint8_t* pixel = level.pixels.data() + offset;
        Color color{pixel[0] / 255.0f, pixel[1] / 255.0f, pixel[2] / 255.0f, pixel[3] / 255.0f};

        if(image.srgb)
        {
            color.r = ToLinear(color.r);
            color.g = ToLinear(color.g);
            color.b = ToLinear(color.b);
        }

        return color;
    }

    // Linear values of the level whose texels are about `footprint` (in UV) wide, interpolated between its four nearest texels.
    Color Sample(const Image* image, float u, float v, float footprint)
    {
        if(!image || image->levels.empty() || !std::isfinite(u) || !std::isfinite(v))
        {
            return {1.0f, 1.0f, 1.0f, 1.0f};
        }

        std::size_t selected = 0;

        while(selected + 1 < image->levels.size() &&
            footprint * static_cast<float>((std::max)(image->levels[selected].width, image->levels[selected].height)) > 1.5f)
        {
            ++selected;
        }

        const Image::Level& level = image->levels[selected];
        const float x = (u - std::floor(u)) * static_cast<float>(level.width) - 0.5f;
        const float y = (v - std::floor(v)) * static_cast<float>(level.height) - 0.5f;
        const float fx = x - std::floor(x);
        const float fy = y - std::floor(y);
        const auto ix = static_cast<std::int64_t>(std::floor(x));
        const auto iy = static_cast<std::int64_t>(std::floor(y));
        Color result{0.0f, 0.0f, 0.0f, 0.0f};

        for(int corner = 0; corner < 4; ++corner)
        {
            const Color texel = Texel(*image, level, ix + (corner & 1), iy + (corner >> 1));
            const float weight = ((corner & 1) ? fx : 1.0f - fx) * ((corner >> 1) ? fy : 1.0f - fy);
            result.r += texel.r * weight;
            result.g += texel.g * weight;
            result.b += texel.b * weight;
            result.a += texel.a * weight;
        }

        return result;
    }

    struct SurfacePoint
    {
        // Decal phase P3: where it is (the decals there change it).
        Vector3 position;
        Vector3 normal;
        float u = 0.0f;
        float v = 0.0f;
        float footprint = 0.0f;
        Color vertexColor{1.0f, 1.0f, 1.0f, 1.0f};
        const Material* material = nullptr;
    };

    SurfacePoint PointAt(const Source& source, const Source::Triangle& triangle, float b1, float b2, float texelSize)
    {
        const Source::Corner& a = source.corners[triangle.corners[0]];
        const Source::Corner& b = source.corners[triangle.corners[1]];
        const Source::Corner& c = source.corners[triangle.corners[2]];
        const float b0 = 1.0f - b1 - b2;
        const Material& material = *triangle.material;
        SurfacePoint point;
        point.material = &material;
        const auto& corners = triangle.corners;
        point.position = source.positions[corners[0]] * b0 + source.positions[corners[1]] * b1 + source.positions[corners[2]] * b2;
        point.normal = (a.normal * b0 + b.normal * b1 + c.normal * b2).Normalized();
        point.u = (a.uv[0] * b0 + b.uv[0] * b1 + c.uv[0] * b2) * material.uvTiling[0] + material.uvOffset[0];
        point.v = (a.uv[1] * b0 + b.uv[1] * b1 + c.uv[1] * b2) * material.uvTiling[1] + material.uvOffset[1];
        point.footprint = triangle.uvPerMetre * texelSize;

        if(material.vertexColorTint)
        {
            const auto channel = [&](int shift)
            {
                const auto value = [shift](std::uint32_t color) { return static_cast<float>((color >> shift) & 0xFFu) / 255.0f; };
                return ToLinear(value(a.color) * b0 + value(b.color) * b1 + value(c.color) * b2);
            };
            point.vertexColor = {channel(0), channel(8), channel(16), 1.0f};
        }

        return point;
    }

    bool IsHole(const SurfacePoint& point)
    {
        const Material& material = *point.material;

        if(material.opacityCutoff <= 0.0f)
        {
            return false;
        }

        // The full-detail shape of the hole: averaged opacity would fill thin leaves or drop them.
        const Image* map = material.opacityMap ? material.opacityMap.get() : material.baseColorMap.get();
        const Color sample = Sample(map, point.u, point.v, 0.0f);
        const float opacity = !map ? 1.0f : material.opacityMap && !material.opacityFromAlpha ? sample.r : sample.a;
        return opacity * material.opacity < material.opacityCutoff;
    }

    // Decal phase P3: the level's decals, ready to test points against, and a coarse grid of them (only the decals whose boxes
    // reach a point's cell are tested there).
    struct PreparedDecal
    {
        const Decal* decal = nullptr;
        Matrix4 toLocal = Matrix4::Identity();
        // The direction the decal projects from (its box's +Z).
        Vector3 projection;
        float angleFadeCosStart = 0.0f;
        float angleFadeCosEnd = 0.0f;
        // Metres across (the geometric mean of its width and height), for its textures' footprint.
        float size = 1.0f;
    };

    class DecalSet
    {
    public:
        static constexpr float CellSize = 2.0f;
        // A decal over more cells than this is tested everywhere (rare: a huge decal).
        static constexpr std::int64_t MaximumCells = 4096;

        explicit DecalSet(std::span<const Decal> decals)
        {
            std::vector<std::uint32_t> order(decals.size());
            std::iota(order.begin(), order.end(), 0u);
            std::ranges::stable_sort(order, [&](std::uint32_t a, std::uint32_t b) { return decals[a].priority < decals[b].priority; });

            for(const std::uint32_t index : order)
            {
                Prepare(decals[index]);
            }
        }

        bool Empty() const noexcept
        {
            return m_decals.empty();
        }

        // The decals that may cover a point, lowest priority first.
        void Gather(const Vector3& point, std::vector<std::uint32_t>& found) const
        {
            found.clear();
            const auto cell = m_cells.find(Key(Cell(point.x), Cell(point.y), Cell(point.z)));

            if(cell != m_cells.end())
            {
                found = cell->second;
            }

            if(!m_everywhere.empty())
            {
                found.insert(found.end(), m_everywhere.begin(), m_everywhere.end());
                std::ranges::sort(found);
            }
        }

        const PreparedDecal& operator[](std::uint32_t slot) const
        {
            return m_decals[slot];
        }

    private:
        void Prepare(const Decal& decal)
        {
            const Matrix4& m = decal.world;
            const Vector3 axisX(m.m[0][0], m.m[1][0], m.m[2][0]);
            const Vector3 axisY(m.m[0][1], m.m[1][1], m.m[2][1]);
            const Vector3 axisZ(m.m[0][2], m.m[1][2], m.m[2][2]);
            const Vector3 centre(m.m[0][3], m.m[1][3], m.m[2][3]);
            // Half the box's extent along each world axis.
            const Vector3 reach(std::fabs(axisX.x) + std::fabs(axisY.x) + std::fabs(axisZ.x), std::fabs(axisX.y) + std::fabs(axisY.y) +
                std::fabs(axisZ.y), std::fabs(axisX.z) + std::fabs(axisY.z) + std::fabs(axisZ.z));
            const Vector3 half = reach * 0.5f;

            if(!decal.material || !(axisZ.Length() > 0.0f) || !std::isfinite(half.x + half.y + half.z + centre.x + centre.y + centre.z))
            {
                return;
            }

            PreparedDecal prepared;
            prepared.decal = &decal;
            prepared.toLocal = m.Inverse();
            prepared.projection = axisZ.Normalized();
            prepared.angleFadeCosStart = std::cos(decal.angleFadeStartDegrees * 0.0174532925f);
            prepared.angleFadeCosEnd = std::cos(decal.angleFadeEndDegrees * 0.0174532925f);
            prepared.size = std::sqrt((std::max)(axisX.Length() * axisY.Length(), 1e-8f));
            const auto slot = static_cast<std::uint32_t>(m_decals.size());
            m_decals.push_back(prepared);

            const Vector3 low = centre - half;
            const Vector3 high = centre + half;
            const std::array<std::int64_t, 3> first{Cell(low.x), Cell(low.y), Cell(low.z)};
            const std::array<std::int64_t, 3> last{Cell(high.x), Cell(high.y), Cell(high.z)};
            const std::int64_t cells = (last[0] - first[0] + 1) * (last[1] - first[1] + 1) * (last[2] - first[2] + 1);

            if(cells > MaximumCells)
            {
                m_everywhere.push_back(slot);
                return;
            }

            for(std::int64_t x = first[0]; x <= last[0]; ++x)
            {
                for(std::int64_t y = first[1]; y <= last[1]; ++y)
                {
                    for(std::int64_t z = first[2]; z <= last[2]; ++z)
                    {
                        m_cells[Key(x, y, z)].push_back(slot);
                    }
                }
            }
        }

        static std::int64_t Cell(float value)
        {
            return static_cast<std::int64_t>(std::floor(value / CellSize));
        }

        static std::uint64_t Key(std::int64_t x, std::int64_t y, std::int64_t z)
        {
            const auto lane = [](std::int64_t value) { return static_cast<std::uint64_t>(value) & 0x1FFFFFull; };
            return lane(x) | (lane(y) << 21) | (lane(z) << 42);
        }

        std::vector<PreparedDecal> m_decals;
        std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> m_cells;
        std::vector<std::uint32_t> m_everywhere;
    };

    // The surface values decals change at a point; colours linear.
    struct DecalledSurface
    {
        Vector3 baseColor;
        float roughness = 0.0f;
        float metallic = 0.0f;
        Vector3 emission;
    };

    // The renderer's decal step (SurfaceAccumulationApplyDecal) for what a stand-in keeps: colour, roughness, metalness and emission.
    void ApplyDecals(const DecalSet& decals, const SurfacePoint& point, float texelSize, DecalledSurface& surface)
    {
        constexpr std::uint8_t NormalOnly = 2;
        constexpr std::uint8_t Emissive = 3;
        constexpr std::uint8_t Accumulation = 4;
        thread_local std::vector<std::uint32_t> found;
        decals.Gather(point.position, found);

        for(const std::uint32_t slot : found)
        {
            const PreparedDecal& prepared = decals[slot];
            const Decal& decal = *prepared.decal;
            const DecalMaterial& material = *decal.material;
            const float position[3] = {point.position.x, point.position.y, point.position.z};
            const Vector3 local = TransformPoint(prepared.toLocal, position);
            const bool inside = std::fabs(local.x) <= 0.5f && std::fabs(local.y) <= 0.5f && std::fabs(local.z) <= 0.5f;

            if(!inside || (decal.receiverMask & point.material->decalGroups) == 0 || material.blendMode == Accumulation)
            {
                continue;
            }

            // Angle and depth fades, as on the GPU.
            const float facing = Vector3::Dot(point.normal, prepared.projection);
            const float angleRange = (std::max)(prepared.angleFadeCosStart - prepared.angleFadeCosEnd, 1e-4f);
            const float angleFade = std::clamp((facing - prepared.angleFadeCosEnd) / angleRange, 0.0f, 1.0f);
            const float depthFade = decal.depthFade > 0.0f ? std::clamp((0.5f - std::fabs(local.z)) / decal.depthFade, 0.0f, 1.0f) : 1.0f;
            const float weight = std::clamp(decal.opacity, 0.0f, 1.0f) * angleFade * depthFade;

            if(!(weight > 0.0f))
            {
                continue;
            }

            const float u = local.x + 0.5f;
            const float v = 0.5f - local.y;
            const float footprint = texelSize / prepared.size;
            const Color color = Sample(material.colorMap.get(), u, v, footprint);
            const float coverage = std::clamp(color.a, 0.0f, 1.0f) * weight;

            if(!(coverage > 0.0f))
            {
                continue;
            }

            const Color emission = Sample(material.emissionMap.get(), u, v, footprint);
            const float emitted = coverage * std::clamp(material.emissionOpacity, 0.0f, 1.0f);
            surface.emission = surface.emission + Vector3(material.emission[0] * emission.r, material.emission[1] * emission.g,
                material.emission[2] * emission.b) * emitted;

            if(material.blendMode == Emissive || material.blendMode == NormalOnly)
            {
                continue;
            }

            // The ARM texture as regular materials' (Add): G roughness and B metallic scaling the constants.
            const Color arm = Sample(material.maskMap.get(), u, v, footprint);
            const float decalRoughness = material.maskMap ? std::clamp(material.roughness * arm.g, 0.0f, 1.0f) : material.roughness;
            const float decalMetalness = material.maskMap ? std::clamp(material.metalness * arm.b, 0.0f, 1.0f) : material.metalness;
            const Vector3 decalColor(color.r * material.color[0], color.g * material.color[1], color.b * material.color[2]);
            const float colorAmount = coverage * std::clamp(material.colorOpacity, 0.0f, 1.0f);
            const float roughnessAmount = coverage * std::clamp(material.roughnessOpacity, 0.0f, 1.0f);
            const float metalnessAmount = coverage * std::clamp(material.metalnessOpacity, 0.0f, 1.0f);

            if(material.blendMode == 0)
            {
                // Paint replaces what it covers.
                surface.baseColor = surface.baseColor * (1.0f - colorAmount) + decalColor * colorAmount;
                surface.roughness += (decalRoughness - surface.roughness) * roughnessAmount;
                surface.metallic += (decalMetalness - surface.metallic) * metalnessAmount;
            }
            else
            {
                // Multiply darkens and roughens; it never makes a surface shinier.
                surface.baseColor = Vector3(surface.baseColor.x * (1.0f + (decalColor.x - 1.0f) * colorAmount),
                    surface.baseColor.y * (1.0f + (decalColor.y - 1.0f) * colorAmount),
                    surface.baseColor.z * (1.0f + (decalColor.z - 1.0f) * colorAmount));
                surface.roughness += ((std::max)(surface.roughness, decalRoughness) - surface.roughness) * roughnessAmount;
                surface.metallic += (surface.metallic * decalMetalness - surface.metallic) * metalnessAmount;
            }
        }
    }

    // One texel's surface, averaged over its samples.
    struct Baked
    {
        Vector3 baseColor;
        Vector3 emission;
        Vector3 normal;
        float roughness = 0.0f;
        float metallic = 0.0f;
        float weight = 0.0f;
    };

    void Add(Baked& baked, const SurfacePoint& point, const DecalSet& decals, float texelSize)
    {
        const Material& material = *point.material;
        const Color base = Sample(material.baseColorMap.get(), point.u, point.v, point.footprint);
        const Color arm = Sample(material.armMap.get(), point.u, point.v, point.footprint);
        const float roughness = material.armMap ? arm.g : Sample(material.roughnessMap.get(), point.u, point.v, point.footprint).r;
        const float metallic = material.armMap ? arm.b : Sample(material.metallicMap.get(), point.u, point.v, point.footprint).r;
        const Color emission = Sample(material.emissionMap.get(), point.u, point.v, point.footprint);
        DecalledSurface surface;
        surface.baseColor = Vector3(base.r * material.baseColor[0] * point.vertexColor.r,
            base.g * material.baseColor[1] * point.vertexColor.g, base.b * material.baseColor[2] * point.vertexColor.b);
        surface.roughness = roughness * material.roughness;
        surface.metallic = metallic * material.metallic;
        surface.emission = Vector3(emission.r * material.emission[0], emission.g * material.emission[1],
            emission.b * material.emission[2]);

        // Decal phase P3: the decals on it, as the renderer draws them up close.
        if(!decals.Empty())
        {
            ApplyDecals(decals, point, texelSize, surface);
        }

        baked.baseColor = baked.baseColor + surface.baseColor;
        baked.emission = baked.emission + surface.emission;
        baked.normal = baked.normal + point.normal;
        baked.roughness += surface.roughness;
        baked.metallic += surface.metallic;
        baked.weight += 1.0f;
    }

    // The surface the stand-in replaces at `position`: the nearest one along its normal, or else the nearest one around it.
    std::optional<SurfacePoint> FindSurface(const Source& source, const Tree& tree, const Vector3& position, const Vector3& normal, float reach,
        float texelSize)
    {
        struct Candidate
        {
            float distance = 0.0f;
            std::uint32_t triangle = 0;
            float b1 = 0.0f;
            float b2 = 0.0f;
        };

        thread_local std::vector<Candidate> candidates;

        const auto nearestSolid = [&]() -> std::optional<SurfacePoint>
        {
            std::ranges::sort(candidates, [](const Candidate& a, const Candidate& b)
            {
                return a.distance != b.distance ? a.distance < b.distance : a.triangle < b.triangle;
            });

            for(const Candidate& candidate : candidates)
            {
                const SurfacePoint point = PointAt(source, source.triangles[candidate.triangle], candidate.b1, candidate.b2, texelSize);

                if(!IsHole(point))
                {
                    return point;
                }
            }

            return std::nullopt;
        };

        // A surface facing the other way (the far side of a wall) counts as further away.
        const auto facing = [&](std::uint32_t triangle)
        {
            const auto& corners = source.triangles[triangle].corners;
            const Vector3& a = source.positions[corners[0]];
            return Vector3::Dot(Vector3::Cross(source.positions[corners[1]] - a, source.positions[corners[2]] - a), normal) > 0.0f;
        };

        candidates.clear();
        tree.Trace(position + normal * reach, normal * -1.0f, reach * 2.0f, [&](std::uint32_t triangle, float distance, float b1, float b2)
        {
            candidates.push_back({std::fabs(distance - reach) + (facing(triangle) ? 0.0f : reach * 2.0f), triangle, b1, b2});
        });

        if(auto point = nearestSolid())
        {
            return point;
        }

        candidates.clear();
        tree.Near(position, reach, [&](std::uint32_t triangle, float squared, float b1, float b2)
        {
            candidates.push_back({std::sqrt(squared) + (facing(triangle) ? 0.0f : reach), triangle, b1, b2});
        });
        return nearestSolid();
    }

    // A connected piece of the stand-in that lies flat in the textures.
    struct Chart
    {
        Vector3 axisU;
        Vector3 axisV;
        float minimumU = Infinite;
        float minimumV = Infinite;
        float maximumU = -Infinite;
        float maximumV = -Infinite;
        std::uint32_t firstIndex = 0;
        std::uint32_t indexCount = 0;
        std::uint32_t x = 0;
        std::uint32_t y = 0;
        // Texels across instead, for a chart of one colour.
        std::uint32_t fixedSize = 0;
    };

    struct Flat
    {
        std::vector<Vector3> positions;
        std::vector<Vector3> normals;
        std::vector<std::uint32_t> indices;
        std::vector<Chart> charts;
    };

    Flat MakeCharts(const std::vector<Vector3>& positions, const std::vector<std::uint32_t>& indices)
    {
        const std::size_t count = indices.size() / 3;
        std::vector<Vector3> normals(count);
        std::vector<float> areas(count);
        std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> edges;
        edges.reserve(indices.size());
        const auto edgeKey = [](std::uint32_t a, std::uint32_t b)
        {
            return (static_cast<std::uint64_t>((std::min)(a, b)) << 32) | (std::max)(a, b);
        };

        for(std::size_t triangle = 0; triangle < count; ++triangle)
        {
            const std::uint32_t* corner = indices.data() + triangle * 3;
            const Vector3 cross = Vector3::Cross(positions[corner[1]] - positions[corner[0]], positions[corner[2]] - positions[corner[0]]);
            areas[triangle] = cross.Length();
            normals[triangle] = cross.Normalized();

            for(int edge = 0; edge < 3; ++edge)
            {
                edges[edgeKey(corner[edge], corner[(edge + 1) % 3])].push_back(static_cast<std::uint32_t>(triangle));
            }
        }

        std::vector<std::uint32_t> seeds(count);
        std::iota(seeds.begin(), seeds.end(), 0u);
        std::ranges::stable_sort(seeds, [&](std::uint32_t a, std::uint32_t b) { return areas[a] > areas[b]; });

        Flat flat;
        std::vector<bool> taken(count);
        // Of the chart being built: a position's vertex.
        std::unordered_map<std::uint32_t, std::uint32_t> local;

        for(const std::uint32_t seed : seeds)
        {
            if(taken[seed] || areas[seed] <= 0.0f)
            {
                continue;
            }

            const Vector3 axis = normals[seed];
            Chart chart;
            const std::size_t firstVertex = flat.positions.size();
            chart.firstIndex = static_cast<std::uint32_t>(flat.indices.size());
            local.clear();
            std::queue<std::uint32_t> open;
            open.push(seed);
            taken[seed] = true;

            while(!open.empty())
            {
                const std::uint32_t triangle = open.front();
                open.pop();

                for(int corner = 0; corner < 3; ++corner)
                {
                    const std::uint32_t position = indices[triangle * 3 + corner];
                    const auto [found, added] = local.try_emplace(position, static_cast<std::uint32_t>(flat.positions.size()));

                    if(added)
                    {
                        flat.positions.push_back(positions[position]);
                        flat.normals.emplace_back();
                    }

                    flat.indices.push_back(found->second);
                    flat.normals[found->second] = flat.normals[found->second] + normals[triangle] * areas[triangle];
                }

                for(int edge = 0; edge < 3; ++edge)
                {
                    for(const std::uint32_t neighbour : edges[edgeKey(indices[triangle * 3 + edge], indices[triangle * 3 + (edge + 1) % 3])])
                    {
                        if(!taken[neighbour] && areas[neighbour] > 0.0f && Vector3::Dot(normals[neighbour], axis) > ChartSpread)
                        {
                            taken[neighbour] = true;
                            open.push(neighbour);
                        }
                    }
                }
            }

            // Along the edge of the first triangle that gives the smallest rectangle, so walls lie straight.
            float smallest = Infinite;

            for(int edge = 0; edge < 3; ++edge)
            {
                const Vector3 along = positions[indices[seed * 3 + (edge + 1) % 3]] - positions[indices[seed * 3 + edge]];
                Chart turned = chart;
                turned.axisU = (along - axis * Vector3::Dot(along, axis)).Normalized();
                turned.axisV = Vector3::Cross(axis, turned.axisU);

                for(std::size_t vertex = firstVertex; vertex < flat.positions.size(); ++vertex)
                {
                    const float u = Vector3::Dot(flat.positions[vertex], turned.axisU);
                    const float v = Vector3::Dot(flat.positions[vertex], turned.axisV);
                    turned.minimumU = (std::min)(turned.minimumU, u);
                    turned.minimumV = (std::min)(turned.minimumV, v);
                    turned.maximumU = (std::max)(turned.maximumU, u);
                    turned.maximumV = (std::max)(turned.maximumV, v);
                }

                const float area = (turned.maximumU - turned.minimumU) * (turned.maximumV - turned.minimumV);

                if(area < smallest)
                {
                    smallest = area;
                    chart = turned;
                }
            }

            chart.indexCount = static_cast<std::uint32_t>(flat.indices.size()) - chart.firstIndex;
            flat.charts.push_back(chart);
        }

        for(Vector3& normal : flat.normals)
        {
            normal = normal.Normalized();
        }

        return flat;
    }

    std::uint32_t ChartTexels(float metres, float texelSize)
    {
        // Both ends land on texel centres.
        return static_cast<std::uint32_t>(std::ceil(metres / texelSize)) + 1 + ChartPadding * 2;
    }

    // Rows of charts, tallest first.
    bool Pack(std::vector<Chart>& charts, const std::vector<std::uint32_t>& order, std::uint32_t size, float texelSize)
    {
        std::uint32_t x = 0;
        std::uint32_t y = 0;
        std::uint32_t row = 0;

        for(const std::uint32_t index : order)
        {
            Chart& chart = charts[index];
            const std::uint32_t width = chart.fixedSize ? chart.fixedSize : ChartTexels(chart.maximumU - chart.minimumU, texelSize);
            const std::uint32_t height = chart.fixedSize ? chart.fixedSize : ChartTexels(chart.maximumV - chart.minimumV, texelSize);

            if(x + width > size)
            {
                x = 0;
                y += row;
                row = 0;
            }

            if(width > size || y + height > size)
            {
                return false;
            }

            chart.x = x;
            chart.y = y;
            x += width;
            row = (std::max)(row, height);
        }

        return true;
    }

    std::uint32_t FitTexture(std::vector<Chart>& charts, const Settings& settings, float& texelSize)
    {
        // Wide charts stand upright, so rows waste less.
        for(Chart& chart : charts)
        {
            if(chart.maximumU - chart.minimumU > chart.maximumV - chart.minimumV)
            {
                const Chart before = chart;
                chart.axisU = before.axisV;
                chart.axisV = before.axisU * -1.0f;
                chart.minimumU = before.minimumV;
                chart.maximumU = before.maximumV;
                chart.minimumV = -before.maximumU;
                chart.maximumV = -before.minimumU;
            }
        }

        std::vector<std::uint32_t> order(charts.size());
        std::iota(order.begin(), order.end(), 0u);
        std::ranges::stable_sort(order, [&](std::uint32_t a, std::uint32_t b)
        {
            return charts[a].maximumV - charts[a].minimumV > charts[b].maximumV - charts[b].minimumV;
        });

        texelSize = settings.tolerance;

        for(std::uint32_t size = MinimumTextureSize; size <= settings.maximumTextureSize; size *= 2)
        {
            if(Pack(charts, order, size, texelSize))
            {
                return size;
            }
        }

        // Coarser texels, until it fits the largest texture. Every chart keeps at least its padding, so too many charts never fit.
        for(int attempt = 0; attempt < 64; ++attempt)
        {
            texelSize *= 1.15f;

            if(Pack(charts, order, settings.maximumTextureSize, texelSize))
            {
                return settings.maximumTextureSize;
            }
        }

        return 0;
    }

    // A texel, and the point of the stand-in at its centre.
    struct Covered
    {
        std::uint32_t texel = 0;
        std::uint32_t triangle = 0;
        float b1 = 0.0f;
        float b2 = 0.0f;
    };

    std::vector<Covered> CoverTexels(const Flat& flat, const std::vector<std::array<float, 2>>& texels, std::uint32_t size)
    {
        struct Best
        {
            std::uint32_t triangle = None;
            float b1 = 0.0f;
            float b2 = 0.0f;
            float outside = Infinite;
        };

        std::vector<Best> best(static_cast<std::size_t>(size) * size);

        for(std::uint32_t triangle = 0; triangle < flat.indices.size() / 3; ++triangle)
        {
            const std::array<float, 2>& a = texels[flat.indices[triangle * 3]];
            const std::array<float, 2>& b = texels[flat.indices[triangle * 3 + 1]];
            const std::array<float, 2>& c = texels[flat.indices[triangle * 3 + 2]];
            const float area = (b[0] - a[0]) * (c[1] - a[1]) - (c[0] - a[0]) * (b[1] - a[1]);

            if(area == 0.0f)
            {
                continue;
            }

            const auto range = [size](float low, float high, std::uint32_t& first, std::uint32_t& last)
            {
                // One texel further than the triangle: what bilinear filtering reads at its edge.
                first = static_cast<std::uint32_t>((std::max)(0.0f, std::floor(low - 1.0f)));
                last = (std::min)(size - 1, static_cast<std::uint32_t>((std::max)(0.0f, std::ceil(high + 1.0f))));
            };
            std::uint32_t firstX = 0;
            std::uint32_t lastX = 0;
            std::uint32_t firstY = 0;
            std::uint32_t lastY = 0;
            range((std::min)({a[0], b[0], c[0]}), (std::max)({a[0], b[0], c[0]}), firstX, lastX);
            range((std::min)({a[1], b[1], c[1]}), (std::max)({a[1], b[1], c[1]}), firstY, lastY);

            for(std::uint32_t y = firstY; y <= lastY; ++y)
            {
                for(std::uint32_t x = firstX; x <= lastX; ++x)
                {
                    const float px = static_cast<float>(x) + 0.5f;
                    const float py = static_cast<float>(y) + 0.5f;
                    float b1 = ((px - a[0]) * (c[1] - a[1]) - (c[0] - a[0]) * (py - a[1])) / area;
                    float b2 = ((b[0] - a[0]) * (py - a[1]) - (px - a[0]) * (b[1] - a[1])) / area;
                    float outside = 0.0f;

                    if(b1 < 0.0f || b2 < 0.0f || b1 + b2 > 1.0f)
                    {
                        b1 = (std::max)(b1, 0.0f);
                        b2 = (std::max)(b2, 0.0f);
                        const float sum = (std::max)(b1 + b2, 1.0f);
                        b1 /= sum;
                        b2 /= sum;
                        const float dx = a[0] + (b[0] - a[0]) * b1 + (c[0] - a[0]) * b2 - px;
                        const float dy = a[1] + (b[1] - a[1]) * b1 + (c[1] - a[1]) * b2 - py;
                        outside = std::sqrt(dx * dx + dy * dy);

                        if(outside > 1.5f)
                        {
                            continue;
                        }
                    }

                    Best& texel = best[static_cast<std::size_t>(y) * size + x];

                    if(outside < texel.outside)
                    {
                        texel = {triangle, b1, b2, outside};
                    }
                }
            }
        }

        std::vector<Covered> covered;

        for(std::size_t texel = 0; texel < best.size(); ++texel)
        {
            if(best[texel].triangle != None)
            {
                covered.push_back({static_cast<std::uint32_t>(texel), best[texel].triangle, best[texel].b1, best[texel].b2});
            }
        }

        return covered;
    }

    // Gives every empty texel the average of the nearest filled ones, so mips and filtering never mix in black.
    void FillEmpty(std::vector<Baked>& texels, std::uint32_t size)
    {
        if(size <= 1)
        {
            return;
        }

        const std::uint32_t half = size / 2;
        std::vector<Baked> coarse(static_cast<std::size_t>(half) * half);

        for(std::uint32_t y = 0; y < half; ++y)
        {
            for(std::uint32_t x = 0; x < half; ++x)
            {
                Baked& sum = coarse[static_cast<std::size_t>(y) * half + x];

                for(int corner = 0; corner < 4; ++corner)
                {
                    const Baked& texel = texels[static_cast<std::size_t>(y * 2 + (corner >> 1)) * size + x * 2 + (corner & 1)];

                    if(texel.weight > 0.0f)
                    {
                        sum.baseColor = sum.baseColor + texel.baseColor;
                        sum.emission = sum.emission + texel.emission;
                        sum.normal = sum.normal + texel.normal;
                        sum.roughness += texel.roughness;
                        sum.metallic += texel.metallic;
                        sum.weight += 1.0f;
                    }
                }

                if(sum.weight > 0.0f)
                {
                    const float scale = 1.0f / sum.weight;
                    sum.baseColor = sum.baseColor * scale;
                    sum.emission = sum.emission * scale;
                    sum.normal = sum.normal * scale;
                    sum.roughness *= scale;
                    sum.metallic *= scale;
                    sum.weight = 1.0f;
                }
            }
        }

        FillEmpty(coarse, half);

        for(std::uint32_t y = 0; y < size; ++y)
        {
            for(std::uint32_t x = 0; x < size; ++x)
            {
                Baked& texel = texels[static_cast<std::size_t>(y) * size + x];

                if(texel.weight <= 0.0f)
                {
                    texel = coarse[static_cast<std::size_t>(y / 2) * half + x / 2];
                }
            }
        }
    }

    template<typename Function>
    void InParallel(std::size_t count, unsigned threads, const std::atomic<bool>* cancel, const Function& function)
    {
        constexpr std::size_t Batch = 256;
        std::atomic<std::size_t> next{0};
        const auto work = [&]
        {
            for(std::size_t first = next.fetch_add(Batch); first < count; first = next.fetch_add(Batch))
            {
                if(cancel && cancel->load(std::memory_order_relaxed))
                {
                    return;
                }

                for(std::size_t index = first; index < (std::min)(first + Batch, count); ++index)
                {
                    function(index);
                }
            }
        };
        std::vector<std::jthread> workers;

        for(unsigned thread = 1; thread < threads; ++thread)
        {
            workers.emplace_back(work);
        }

        work();
    }

    // One shared vertex per position.
    struct Welded
    {
        std::vector<Vector3> positions;
        // Of each source vertex.
        std::vector<std::uint32_t> vertices;
    };

    Welded Weld(const Source& source)
    {
        Welded welded;
        welded.vertices.resize(source.positions.size());
        const std::size_t unique = meshopt_generateVertexRemap(welded.vertices.data(), static_cast<const std::uint32_t*>(nullptr),
            source.positions.size(), source.positions.data(), source.positions.size(), sizeof(Vector3));
        welded.positions.resize(unique);
        meshopt_remapVertexBuffer(welded.positions.data(), source.positions.data(), source.positions.size(), sizeof(Vector3),
            welded.vertices.data());
        return welded;
    }

    // The triangles of plants, or of everything else; those without area are left out.
    std::vector<std::uint32_t> WeldedTriangles(const Source& source, const Welded& welded, bool plants)
    {
        std::vector<std::uint32_t> indices;

        for(const Source::Triangle& triangle : source.triangles)
        {
            const std::uint32_t a = welded.vertices[triangle.corners[0]];
            const std::uint32_t b = welded.vertices[triangle.corners[1]];
            const std::uint32_t c = welded.vertices[triangle.corners[2]];

            if((triangle.leafDiameter > 0.0f) == plants && a != b && b != c && c != a)
            {
                indices.insert(indices.end(), {a, b, c});
            }
        }

        return indices;
    }

    std::uint32_t Root(std::vector<std::uint32_t>& parents, std::uint32_t vertex)
    {
        while(parents[vertex] != vertex)
        {
            parents[vertex] = parents[parents[vertex]];
            vertex = parents[vertex];
        }

        return vertex;
    }

    // One flat leaf that stands for its neighbours too.
    struct Leaf
    {
        Vector3 centre;
        Vector3 normal;
        // Towards its furthest corner.
        Vector3 along;
        // Square metres: its own, and with the neighbours it stands for.
        float area = 0.0f;
        float covered = 0.0f;
        std::uint32_t code = 0;
        const Material* material = nullptr;
        Baked surface;
    };

    std::uint32_t MortonCode(const Vector3& point, const Vector3& low, float size)
    {
        std::uint32_t code = 0;

        for(int axis = 0; axis < 3; ++axis)
        {
            const auto cell = static_cast<std::uint32_t>(std::clamp((Axis(point, axis) - Axis(low, axis)) / size, 0.0f, 1.0f) * 1023.0f);

            for(std::uint32_t bit = 0; bit < 10; ++bit)
            {
                code |= ((cell >> bit) & 1u) << (bit * 3 + axis);
            }
        }

        return code;
    }

    // Takes the leaves out of the source. Each is smaller than the tolerance, so simplifying would drop them all and leave bare
    // branches; instead neighbours are joined into at most `settings.maximumLeaves` larger ones that cover the same area.
    std::vector<Leaf> TakeLeaves(Source& source, const Welded& welded, const Settings& settings)
    {
        constexpr std::uint32_t MaximumLeafTriangles = 256;
        // Crossed cards are less flat, but have too few triangles to be anything else.
        constexpr std::uint32_t MaximumCardTriangles = 8;
        constexpr float MinimumLeafFlatness = 0.6f;

        struct Piece
        {
            Vector3 low{Infinite, Infinite, Infinite};
            Vector3 high{-Infinite, -Infinite, -Infinite};
            // Normals turned to the first one's side, weighted by area.
            Vector3 normal;
            float area = 0.0f;
            float visible = 0.0f;
            float leafDiameter = 0.0f;
            std::uint32_t triangles = 0;
            std::uint32_t leaf = None;
        };

        std::vector<std::uint32_t> parents(welded.positions.size());
        std::iota(parents.begin(), parents.end(), 0u);

        for(const Source::Triangle& triangle : source.triangles)
        {
            if(triangle.leafDiameter > 0.0f)
            {
                const std::uint32_t first = Root(parents, welded.vertices[triangle.corners[0]]);
                parents[Root(parents, welded.vertices[triangle.corners[1]])] = first;
                parents[Root(parents, welded.vertices[triangle.corners[2]])] = first;
            }
        }

        std::vector<Piece> pieces;
        std::vector<std::uint32_t> pieceOfRoot(welded.positions.size(), None);
        const auto pieceOf = [&](const Source::Triangle& triangle) -> std::uint32_t&
        {
            return pieceOfRoot[Root(parents, welded.vertices[triangle.corners[0]])];
        };

        for(const Source::Triangle& triangle : source.triangles)
        {
            if(triangle.leafDiameter <= 0.0f)
            {
                continue;
            }

            std::uint32_t& index = pieceOf(triangle);

            if(index == None)
            {
                index = static_cast<std::uint32_t>(pieces.size());
                pieces.emplace_back().leafDiameter = triangle.leafDiameter;
            }

            Piece& piece = pieces[index];
            ++piece.triangles;

            for(const std::uint32_t corner : triangle.corners)
            {
                piece.low = Minimum(piece.low, source.positions[corner]);
                piece.high = Maximum(piece.high, source.positions[corner]);
            }

            const Vector3& a = source.positions[triangle.corners[0]];
            const Vector3 cross = Vector3::Cross(source.positions[triangle.corners[1]] - a, source.positions[triangle.corners[2]] - a) * 0.5f;
            piece.normal = piece.normal + (Vector3::Dot(cross, piece.normal) < 0.0f ? cross * -1.0f : cross);
            piece.area += cross.Length();
        }

        std::vector<Leaf> leaves;
        Vector3 low{Infinite, Infinite, Infinite};
        Vector3 high{-Infinite, -Infinite, -Infinite};

        for(Piece& piece : pieces)
        {
            if(piece.triangles <= MaximumLeafTriangles && piece.area > 0.0f && (piece.high - piece.low).Length() <= piece.leafDiameter &&
                (piece.triangles <= MaximumCardTriangles || piece.normal.Length() >= MinimumLeafFlatness * piece.area))
            {
                piece.leaf = static_cast<std::uint32_t>(leaves.size());
                Leaf& leaf = leaves.emplace_back();
                leaf.centre = (piece.low + piece.high) * 0.5f;
                leaf.normal = piece.normal.Normalized();
                low = Minimum(low, leaf.centre);
                high = Maximum(high, leaf.centre);
            }
        }

        if(leaves.empty())
        {
            return leaves;
        }

        // What shows of each leaf, and its colour; its triangles leave the source.
        std::erase_if(source.triangles, [&](const Source::Triangle& triangle)
        {
            if(triangle.leafDiameter <= 0.0f)
            {
                return false;
            }

            const Piece& piece = pieces[pieceOf(triangle)];

            if(piece.leaf == None)
            {
                return false;
            }

            Leaf& leaf = leaves[piece.leaf];
            const Vector3& a = source.positions[triangle.corners[0]];
            const float area = Vector3::Cross(source.positions[triangle.corners[1]] - a, source.positions[triangle.corners[2]] - a).Length() * 0.5f;
            constexpr std::array<std::array<float, 2>, 4> Places{{{1.0f / 3.0f, 1.0f / 3.0f}, {1.0f / 6.0f, 1.0f / 6.0f},
                {2.0f / 3.0f, 1.0f / 6.0f}, {1.0f / 6.0f, 2.0f / 3.0f}}};
            const std::size_t places = triangle.material->opacityCutoff > 0.0f ? Places.size() : 1;

            for(std::size_t place = 0; place < places; ++place)
            {
                const SurfacePoint point = PointAt(source, triangle, Places[place][0], Places[place][1], std::sqrt(area));

                if(!IsHole(point))
                {
                    // Leaves take no decals (decals leave Foliage out by default).
                    static const DecalSet noDecals(std::span<const Decal>{});
                    Add(leaf.surface, point, noDecals, 0.0f);
                    leaf.area += area / static_cast<float>(places);
                }
            }

            for(const std::uint32_t corner : triangle.corners)
            {
                const Vector3 offset = source.positions[corner] - leaf.centre;
                const Vector3 along = offset - leaf.normal * Vector3::Dot(offset, leaf.normal);
                leaf.along = Vector3::Dot(along, along) > Vector3::Dot(leaf.along, leaf.along) ? along : leaf.along;
            }

            leaf.material = triangle.material;
            return true;
        });

        const Vector3 extent = high - low;
        const float size = (std::max)({extent.x, extent.y, extent.z, 1e-3f});
        double total = 0.0;

        std::erase_if(leaves, [](const Leaf& leaf)
        {
            return leaf.area <= 0.0f || Vector3::Dot(leaf.along, leaf.along) <= 0.0f || Vector3::Dot(leaf.normal, leaf.normal) <= 0.0f;
        });

        for(Leaf& leaf : leaves)
        {
            leaf.code = MortonCode(leaf.centre, low, size);
            total += leaf.area;
        }

        std::ranges::stable_sort(leaves, {}, &Leaf::code);
        // At least about two pixels across from where the stand-in is first seen.
        const double wanted = (std::max)(total / (std::max)(settings.maximumLeaves, 1u), 4.0 * settings.tolerance * settings.tolerance);
        std::vector<Leaf> joined;
        Leaf largest;
        double covered = 0.0;

        for(const Leaf& leaf : leaves)
        {
            largest = leaf.area > largest.area ? leaf : largest;
            covered += leaf.area;

            if(covered >= wanted)
            {
                largest.covered = static_cast<float>(covered);
                joined.push_back(largest);
                largest = {};
                covered = 0.0;
            }
        }

        // What is left over is less than one leaf's worth.
        return joined;
    }

    // Leaves share a few small charts of one colour each.
    constexpr std::uint32_t LeafChartSize = 8;
    constexpr std::uint32_t LeafColors = 8;

    struct LeafChart
    {
        std::size_t chart = 0;
        Baked surface;
    };

    // The leaves' charts, added to `charts`; `chartOfLeaf` names each leaf's.
    std::vector<LeafChart> MakeLeafCharts(const std::vector<Leaf>& leaves, std::vector<Chart>& charts, std::vector<std::uint32_t>& chartOfLeaf)
    {
        std::vector<LeafChart> result;
        std::unordered_map<const Material*, std::uint32_t> firstOfMaterial;

        for(std::size_t index = 0; index < leaves.size(); ++index)
        {
            const Leaf& leaf = leaves[index];
            const auto [found, added] = firstOfMaterial.try_emplace(leaf.material, static_cast<std::uint32_t>(result.size()));

            if(added)
            {
                for(std::uint32_t color = 0; color < LeafColors; ++color)
                {
                    result.push_back({charts.size(), {}});
                    Chart& chart = charts.emplace_back();
                    chart.minimumU = chart.minimumV = chart.maximumU = chart.maximumV = 0.0f;
                    chart.fixedSize = LeafChartSize;
                }
            }

            const std::uint32_t chart = found->second + static_cast<std::uint32_t>(index % LeafColors);
            chartOfLeaf.push_back(chart);
            Baked& sum = result[chart].surface;
            const float scale = 1.0f / leaf.surface.weight;
            sum.baseColor = sum.baseColor + leaf.surface.baseColor * scale;
            sum.emission = sum.emission + leaf.surface.emission * scale;
            sum.roughness += leaf.surface.roughness * scale;
            sum.metallic += leaf.surface.metallic * scale;
            sum.weight += 1.0f;
        }

        for(LeafChart& chart : result)
        {
            Baked& sum = chart.surface;

            if(sum.weight > 0.0f)
            {
                const float scale = 1.0f / sum.weight;
                sum = {sum.baseColor * scale, sum.emission * scale, Vector3(0.0f, 0.0f, 1.0f), sum.roughness * scale, sum.metallic * scale, 1.0f};
            }
        }

        return result;
    }

    // Each leaf as a diamond of the area it covers.
    void AppendLeaves(Result& result, const std::vector<Leaf>& leaves, const std::vector<LeafChart>& leafCharts,
        const std::vector<std::uint32_t>& chartOfLeaf, const std::vector<Chart>& charts)
    {
        constexpr float Slenderness = 1.6f;
        constexpr float Middle = 0.5f * LeafChartSize;

        for(std::size_t index = 0; index < leaves.size(); ++index)
        {
            const Leaf& leaf = leaves[index];
            const Chart& chart = charts[leafCharts[chartOfLeaf[index]].chart];
            const float halfWidth = std::sqrt(leaf.covered / (2.0f * Slenderness));
            const Vector3 along = leaf.along.Normalized();
            const Vector3 across = Vector3::Cross(leaf.normal, along);
            const auto first = static_cast<std::uint32_t>(result.vertices.size());

            for(int corner = 0; corner < 4; ++corner)
            {
                const float u = corner == 0 ? 1.0f : corner == 2 ? -1.0f : 0.0f;
                const float v = corner == 1 ? 1.0f : corner == 3 ? -1.0f : 0.0f;
                const Vector3 position = leaf.centre + along * (u * halfWidth * Slenderness) + across * (v * halfWidth);
                Vertex& vertex = result.vertices.emplace_back();
                vertex.position[0] = position.x;
                vertex.position[1] = position.y;
                vertex.position[2] = position.z;
                vertex.normal[0] = leaf.normal.x;
                vertex.normal[1] = leaf.normal.y;
                vertex.normal[2] = leaf.normal.z;
                vertex.uv[0] = (static_cast<float>(chart.x) + Middle + u) / static_cast<float>(result.textureSize);
                vertex.uv[1] = (static_cast<float>(chart.y) + Middle + v) / static_cast<float>(result.textureSize);
            }

            result.indices.insert(result.indices.end(), {first, first + 1, first + 2, first, first + 2, first + 3});
        }
    }

    // Removes the smallest connected pieces until at most `limit` indices are left.
    void KeepLargestPieces(const std::vector<Vector3>& positions, std::vector<std::uint32_t>& indices, std::size_t limit)
    {
        std::vector<std::uint32_t> parents(positions.size());
        std::iota(parents.begin(), parents.end(), 0u);
        const auto find = [&parents](std::uint32_t vertex) { return Root(parents, vertex); };

        for(std::size_t index = 0; index < indices.size(); index += 3)
        {
            parents[find(indices[index + 1])] = find(indices[index]);
            parents[find(indices[index + 2])] = find(indices[index]);
        }

        struct Piece
        {
            std::uint32_t root = 0;
            std::size_t indices = 0;
            double area = 0.0;
        };

        std::vector<Piece> pieces;
        std::unordered_map<std::uint32_t, std::size_t> byRoot;

        for(std::size_t index = 0; index < indices.size(); index += 3)
        {
            const std::uint32_t root = find(indices[index]);
            const auto [found, added] = byRoot.try_emplace(root, pieces.size());

            if(added)
            {
                pieces.push_back({root});
            }

            Piece& piece = pieces[found->second];
            const Vector3& a = positions[indices[index]];
            piece.indices += 3;
            piece.area += Vector3::Cross(positions[indices[index + 1]] - a, positions[indices[index + 2]] - a).Length();
        }

        std::ranges::stable_sort(pieces, [](const Piece& a, const Piece& b) { return a.area > b.area; });
        std::vector<bool> kept(positions.size());
        std::size_t total = 0;

        for(const Piece& piece : pieces)
        {
            if(total + piece.indices <= limit)
            {
                total += piece.indices;
                kept[piece.root] = true;
            }
        }

        std::vector<std::uint32_t> result;
        result.reserve(total);

        for(std::size_t index = 0; index < indices.size(); index += 3)
        {
            if(kept[find(indices[index])])
            {
                result.insert(result.end(), indices.begin() + static_cast<std::ptrdiff_t>(index),
                    indices.begin() + static_cast<std::ptrdiff_t>(index + 3));
            }
        }

        indices = std::move(result);
    }

    // As coarse as the tolerance allows; coarser still while there are too many triangles. Returns the deviation.
    float Simplify(const std::vector<Vector3>& positions, std::vector<std::uint32_t>& indices, float tolerance, std::size_t limit)
    {
        constexpr float CoarserStep = 1.5f;
        constexpr int MaximumSteps = 12;
        float deviation = 0.0f;

        for(int step = 0; step <= MaximumSteps; ++step)
        {
            std::vector<std::uint32_t> simplified(indices.size());
            float error = 0.0f;
            simplified.resize(meshopt_simplify(simplified.data(), indices.data(), indices.size(), &positions[0].x, positions.size(),
                sizeof(Vector3), 0, tolerance, meshopt_SimplifyErrorAbsolute | meshopt_SimplifyPrune, &error));

            // Many small separate parts vanish all at once; some of them are better than none.
            if(step > 0 && simplified.size() < limit / 4)
            {
                break;
            }

            indices = std::move(simplified);
            deviation = (std::max)(deviation, error);

            if(indices.size() <= limit)
            {
                break;
            }

            tolerance *= CoarserStep;
        }

        if(indices.size() > limit)
        {
            KeepLargestPieces(positions, indices, limit);
        }

        return deviation;
    }
}

std::expected<Result, std::string> Build(std::span<const Object> objects, const Settings& settings, std::span<const Decal> decals)
{
    if(!(settings.tolerance > 0.0f) || settings.maximumTriangles == 0 || settings.maximumTextureSize < MinimumTextureSize)
    {
        return std::unexpected("The distant stand-in's settings are invalid.");
    }

    const auto cancelled = [&settings] { return settings.cancel && settings.cancel->load(std::memory_order_relaxed); };
    Source source;

    for(const Object& object : objects)
    {
        if(object.mesh)
        {
            Append(source, object, settings.tolerance);
        }
    }

    Result result;
    result.sourceTriangles = source.triangles.size();

    if(source.triangles.empty())
    {
        return result;
    }

    if(source.positions.size() >= None)
    {
        return std::unexpected("The level has too many vertices for a distant stand-in.");
    }

    const Welded welded = Weld(source);
    const std::vector<Vector3>& positions = welded.positions;
    const std::vector<Leaf> leaves = TakeLeaves(source, welded, settings);
    std::vector<std::uint32_t> indices = WeldedTriangles(source, welded, false);
    std::vector<std::uint32_t> wood = WeldedTriangles(source, welded, true);

    if(cancelled())
    {
        return std::unexpected(Cancelled);
    }

    // Trunks and branches get what the rest leaves over, and at least half: too many of them must not make walls coarser.
    const std::size_t limit = static_cast<std::size_t>(settings.maximumTriangles) * 3;

    if(!wood.empty())
    {
        std::vector<std::uint32_t> fine = indices;
        const float fineError = fine.empty() ? 0.0f : Simplify(positions, fine, settings.tolerance, limit);
        const std::size_t half = limit / 6 * 3;
        result.error = Simplify(positions, wood, settings.tolerance, (std::max)(limit - fine.size(), half));

        if(fine.size() + wood.size() <= limit)
        {
            indices = std::move(fine);
            result.error = (std::max)(result.error, fineError);
        }
        else
        {
            result.error = (std::max)(result.error, Simplify(positions, indices, settings.tolerance, limit - wood.size()));
        }

        indices.insert(indices.end(), wood.begin(), wood.end());
    }
    else if(!indices.empty())
    {
        result.error = Simplify(positions, indices, settings.tolerance, limit);
    }

    if(!indices.empty())
    {
        meshopt_optimizeVertexCache(indices.data(), indices.data(), indices.size(), positions.size());
    }

    if(cancelled())
    {
        return std::unexpected(Cancelled);
    }

    Flat flat = MakeCharts(positions, indices);
    std::vector<std::uint32_t> chartOfLeaf;
    const std::vector<LeafChart> leafCharts = MakeLeafCharts(leaves, flat.charts, chartOfLeaf);

    if(flat.charts.empty())
    {
        return result;
    }

    // Charts may have been turned upright: a vertex's place in the plane follows its chart's axes.
    result.textureSize = FitTexture(flat.charts, settings, result.texelSize);

    if(result.textureSize == 0)
    {
        return std::unexpected("The distant stand-in has too many separate surfaces for its textures.");
    }

    const std::uint32_t size = result.textureSize;
    std::vector<std::array<float, 2>> texels(flat.positions.size());

    for(const Chart& chart : flat.charts)
    {
        for(std::uint32_t index = chart.firstIndex; index < chart.firstIndex + chart.indexCount; ++index)
        {
            const std::uint32_t vertex = flat.indices[index];
            texels[vertex] = {
                static_cast<float>(chart.x + ChartPadding) + 0.5f +
                    (Vector3::Dot(flat.positions[vertex], chart.axisU) - chart.minimumU) / result.texelSize,
                static_cast<float>(chart.y + ChartPadding) + 0.5f +
                    (Vector3::Dot(flat.positions[vertex], chart.axisV) - chart.minimumV) / result.texelSize};
        }
    }

    result.indices = std::move(flat.indices);
    result.vertices.resize(flat.positions.size());

    for(std::size_t index = 0; index < result.vertices.size(); ++index)
    {
        Vertex& vertex = result.vertices[index];
        const Vector3& position = flat.positions[index];
        const Vector3& normal = flat.normals[index];
        vertex.position[0] = position.x;
        vertex.position[1] = position.y;
        vertex.position[2] = position.z;
        vertex.normal[0] = normal.x;
        vertex.normal[1] = normal.y;
        vertex.normal[2] = normal.z;
        vertex.uv[0] = texels[index][0] / static_cast<float>(size);
        vertex.uv[1] = texels[index][1] / static_cast<float>(size);
    }

    const std::size_t surfaceIndices = result.indices.size();
    AppendLeaves(result, leaves, leafCharts, chartOfLeaf, flat.charts);

    // The tangents the importer will compute (no chart is mirrored, so it adds no vertex).
    TangentGenerator::GenerateTangents(result.vertices, result.indices);
    flat.indices.assign(result.indices.begin(), result.indices.begin() + static_cast<std::ptrdiff_t>(surfaceIndices));

    const std::vector<Covered> covered = CoverTexels(flat, texels, size);
    const Tree tree(source);
    const DecalSet decalSet(decals);
    const float reach = (std::max)(result.error * 1.5f, settings.tolerance * 2.0f);
    std::vector<Baked> baked(static_cast<std::size_t>(size) * size);

    InParallel(covered.size(), (std::max)(settings.threads, 1u), settings.cancel, [&](std::size_t index)
    {
        const Covered& texel = covered[index];
        const std::uint32_t* corners = result.indices.data() + static_cast<std::size_t>(texel.triangle) * 3;
        const Vertex& a = result.vertices[corners[0]];
        const Vertex& b = result.vertices[corners[1]];
        const Vertex& c = result.vertices[corners[2]];
        const float b0 = 1.0f - texel.b1 - texel.b2;
        const auto blend = [&](const float* x, const float* y, const float* z)
        {
            return Vector3(x[0] * b0 + y[0] * texel.b1 + z[0] * texel.b2, x[1] * b0 + y[1] * texel.b1 + z[1] * texel.b2,
                x[2] * b0 + y[2] * texel.b1 + z[2] * texel.b2);
        };
        const Vector3 position = blend(a.position, b.position, c.position);
        const Vector3 normal = blend(a.normal, b.normal, c.normal).Normalized();
        const Vector3 tangentSum = blend(a.tangent, b.tangent, c.tangent);
        const Vector3 tangent = (tangentSum - normal * Vector3::Dot(tangentSum, normal)).Normalized();
        const Vector3 bitangent = Vector3::Cross(normal, tangent) * a.tangent[3];
        Baked& value = baked[texel.texel];

        for(int sample = 0; sample < 4; ++sample)
        {
            const float quarter = result.texelSize * 0.25f;
            const Vector3 point = position + tangent * ((sample & 1) ? quarter : -quarter) + bitangent * ((sample >> 1) ? quarter : -quarter);

            if(const auto surface = FindSurface(source, tree, point, normal, reach, result.texelSize))
            {
                Add(value, *surface, decalSet, result.texelSize);
            }
        }

        if(value.weight > 0.0f)
        {
            const float scale = 1.0f / value.weight;
            value.baseColor = value.baseColor * scale;
            value.emission = value.emission * scale;
            value.roughness *= scale;
            value.metallic *= scale;
            value.weight = 1.0f;
            const Vector3 world = value.normal.Normalized();
            const Vector3 local(Vector3::Dot(world, tangent), Vector3::Dot(world, bitangent), Vector3::Dot(world, normal));
            // Never from behind: the far side of a thin part keeps the stand-in's own normal.
            value.normal = local.z > 0.05f ? local : Vector3(0.0f, 0.0f, 1.0f);
        }
    });

    if(cancelled())
    {
        return std::unexpected(Cancelled);
    }

    for(const LeafChart& leafChart : leafCharts)
    {
        const Chart& chart = flat.charts[leafChart.chart];

        for(std::uint32_t texel = 0; texel < LeafChartSize * LeafChartSize; ++texel)
        {
            baked[static_cast<std::size_t>(chart.y + texel / LeafChartSize) * size + chart.x + texel % LeafChartSize] = leafChart.surface;
        }
    }

    FillEmpty(baked, size);

    for(const Baked& texel : baked)
    {
        result.emissionNits = (std::max)({result.emissionNits, texel.emission.x, texel.emission.y, texel.emission.z});
    }

    const std::size_t bytes = baked.size() * 4;
    result.baseColor.resize(bytes);
    result.normal.resize(bytes);
    result.arm.resize(bytes);
    result.emission.resize(result.emissionNits > 0.0f ? bytes : 0);

    for(std::size_t index = 0; index < baked.size(); ++index)
    {
        const Baked& texel = baked[index];
        const Vector3 normal = texel.weight > 0.0f ? texel.normal.Normalized() : Vector3(0.0f, 0.0f, 1.0f);
        const auto write = [index](std::vector<std::uint8_t>& image, float r, float g, float b)
        {
            image[index * 4] = ToByte(r);
            image[index * 4 + 1] = ToByte(g);
            image[index * 4 + 2] = ToByte(b);
            image[index * 4 + 3] = 255;
        };
        write(result.baseColor, ToSRGB(texel.baseColor.x), ToSRGB(texel.baseColor.y), ToSRGB(texel.baseColor.z));
        write(result.normal, normal.x * 0.5f + 0.5f, normal.y * 0.5f + 0.5f, normal.z * 0.5f + 0.5f);
        write(result.arm, 1.0f, texel.roughness, texel.metallic);

        if(result.emissionNits > 0.0f)
        {
            const float scale = 1.0f / result.emissionNits;
            write(result.emission, ToSRGB(texel.emission.x * scale), ToSRGB(texel.emission.y * scale), ToSRGB(texel.emission.z * scale));
        }
    }

    return result;
}
}
