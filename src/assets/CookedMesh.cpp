#include "assets/CookedMesh.h"

#include <Windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <new>
#include <optional>
#include <stdexcept>

#pragma comment(lib, "bcrypt.lib")

namespace CookedMesh
{
    namespace
    {
        static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);

        struct Outcome
        {
            Status status = Status::Success;
            std::string_view message;

            explicit operator bool() const { return status == Status::Success; }
        };

        Outcome Corrupt(std::string_view message) { return {Status::Corrupt, message}; }
        Outcome Limit() { return {Status::AdmissionLimit, "Cooked mesh exceeds the admission policy."}; }

        bool Add(std::uint64_t a, std::uint64_t b, std::uint64_t& result)
        {
            if(b > UINT64_MAX - a)
            {
                return false;
            }

            result = a + b;
            return true;
        }

        bool Multiply(std::uint64_t a, std::uint64_t b, std::uint64_t& result)
        {
            if(a && b > UINT64_MAX / a)
            {
                return false;
            }

            result = a * b;
            return true;
        }

        // All calls follow header/section range validation. Reads are bytewise,
        // including floats: neither native alignment nor host endianness is used.
        class Reader
        {
        public:
            explicit Reader(std::span<const std::byte> bytes) : m_bytes(bytes) {}

            std::uint32_t U32(size_t offset) const
            {
                std::uint32_t result = 0;

                for(size_t i = 0; i < 4; ++i)
                {
                    result |= std::uint32_t(std::to_integer<std::uint8_t>(m_bytes[offset + i])) << (8 * i);
                }

                return result;
            }

            std::uint16_t U16(size_t offset) const
            {
                return std::uint16_t(std::to_integer<std::uint8_t>(m_bytes[offset])) |
                    std::uint16_t(std::to_integer<std::uint8_t>(m_bytes[offset + 1]) << 8);
            }

            std::uint64_t U64(size_t offset) const
            {
                return std::uint64_t(U32(offset)) | (std::uint64_t(U32(offset + 4)) << 32);
            }

            float F32(size_t offset) const { return std::bit_cast<float>(U32(offset)); }

            Vector3 Vector(size_t offset) const { return {F32(offset), F32(offset + 4), F32(offset + 8)}; }

        private:
            std::span<const std::byte> m_bytes;
        };

        struct LevelHeader
        {
            std::uint32_t vertices = 0;
            std::uint32_t indices = 0;
            std::uint32_t submeshes = 0;
            bool vertexColors = false;
            bool levelMorph = false;
            bool windStream = false;
            float error = 0.0f;

            size_t submeshOffset = 0;
            size_t vertexOffset = 0;
            size_t indexOffset = 0;
            size_t vertexColorOffset = 0;
            size_t levelMorphOffset = 0;
            size_t windStreamOffset = 0;
            Vector3 boundsMin{};
            Vector3 boundsMax{};
        };

        struct Header
        {
            std::uint32_t vertices = 0;
            std::uint32_t indices = 0;
            std::uint32_t submeshes = 0;
            std::uint32_t slots = 0;
            bool vertexColors = false;
            bool levelMorph = false;
            bool windParameters = false;
            bool windStream = false;
            std::uint32_t windSpans = 0;

            size_t submeshOffset = 0;
            size_t slotOffset = 0;
            size_t stringOffset = 0;
            size_t vertexOffset = 0;

            size_t indexOffset = 0;
            size_t vertexColorOffset = 0;
            size_t levelMorphOffset = 0;
            size_t windParameterOffset = 0;
            size_t windStreamOffset = 0;
            size_t windSpanOffset = 0;
            size_t stringBytes = 0;
            Vector3 boundsMin{};
            Vector3 boundsMax{};

            size_t levelTableOffset = 0;
            std::vector<LevelHeader> levels;

            bool adjacency = false;
            size_t weldedVertexOffset = 0;
            size_t directionOffset = 0;
            size_t oppositeHalfEdgeOffset = 0;
        };

        // Lays out the displacement adjacency sections after the levels'; `section(count, stride, alignment, offset)` places
        // one.
        template<typename Section>
        bool PlaceAdjacencySections(Header& header, const Section& section)
        {
            return !header.adjacency ||
                (section(header.vertices, V1::WeldedVertexBytes, V1::SectionAlignment, header.weldedVertexOffset) &&
                section(header.vertices, V1::DirectionBytes, V1::SectionAlignment, header.directionOffset) &&
                section(header.indices, V1::OppositeHalfEdgeBytes, V1::SectionAlignment, header.oppositeHalfEdgeOffset));
        }

        // Lays out the sections of the levels after `header`'s own; `section(count, stride, alignment, offset)` places one.
        template<typename Section>
        bool PlaceLevelSections(LevelHeader& level, const Section& section)
        {
            return section(level.submeshes, V1::LevelSubmeshBytes, V1::SectionAlignment, level.submeshOffset) &&
                section(level.vertices, V1::VertexBytes, V1::VertexAlignment, level.vertexOffset) &&
                section(level.indices, V1::IndexBytes, V1::SectionAlignment, level.indexOffset) &&
                (!level.vertexColors ||
                    section(level.vertices, V1::VertexColorBytes, V1::SectionAlignment, level.vertexColorOffset)) &&
                (!level.levelMorph ||
                    section(level.vertices, V1::LevelMorphBytes, V1::SectionAlignment, level.levelMorphOffset)) &&
                (!level.windStream ||
                    section(level.vertices, V1::WindStreamBytes, V1::SectionAlignment, level.windStreamOffset));
        }

        bool ValidLevelError(float error, float finerError)
        {
            return std::isfinite(error) && error >= finerError;
        }

        bool ValidBounds(const Vector3& low, const Vector3& high)
        {
            return std::isfinite(low.x) && std::isfinite(low.y) && std::isfinite(low.z) &&
                std::isfinite(high.x) && std::isfinite(high.y) && std::isfinite(high.z) &&
                low.x <= high.x && low.y <= high.y && low.z <= high.z;
        }

        // The level record at `record`, without its section offsets.
        Outcome ParseLevel(std::span<const std::byte> bytes, size_t record, float finerError, const Policy& policy,
            LevelHeader& level)
        {
            const Reader reader(bytes);
            using namespace V1::Level;

            if((reader.U32(record + Flags) & ~(V1::HasVertexColors | V1::HasLevelMorph | V1::HasWindStream)) != 0)
            {
                return {Status::Unsupported, "Unsupported cooked mesh level feature."};
            }

            for(size_t i = 0; i < ReservedBytes; ++i)
            {
                if(bytes[record + Reserved + i] != std::byte{0})
                {
                    return Corrupt("Nonzero level reserved field.");
                }
            }

            level.vertices = reader.U32(record + VertexCount);
            level.indices = reader.U32(record + IndexCount);
            level.submeshes = reader.U32(record + SubmeshCount);
            level.vertexColors = (reader.U32(record + Flags) & V1::HasVertexColors) != 0;
            level.levelMorph = (reader.U32(record + Flags) & V1::HasLevelMorph) != 0;
            level.windStream = (reader.U32(record + Flags) & V1::HasWindStream) != 0;
            level.error = reader.F32(record + Error);
            level.boundsMin = reader.Vector(record + BoundsMin);
            level.boundsMax = reader.Vector(record + BoundsMax);

            if(!level.vertices || !level.indices || level.indices % 3 || !level.submeshes ||
                !ValidLevelError(level.error, finerError) || !ValidBounds(level.boundsMin, level.boundsMax))
            {
                return Corrupt("Empty/nontriangle mesh level, or invalid level error or bounds.");
            }

            if(level.submeshes > policy.maxSubmeshes || level.vertices > UINT32_MAX / V1::VertexBytes ||
                level.indices > UINT32_MAX / V1::IndexBytes)
            {
                return Limit();
            }

            return {};
        }

        Outcome ParseHeader(std::span<const std::byte> bytes, const Policy& policy, Header& header)
        {
            if(bytes.size() > policy.maxPayloadBytes)
            {
                return Limit();
            }

            if(bytes.size() < V1::HeaderBytes)
            {
                return Corrupt("Truncated cooked mesh header.");
            }

            for(size_t i = 0; i < V1::Magic.size(); ++i)
            {
                if(std::to_integer<std::uint8_t>(bytes[i]) != V1::Magic[i])
                {
                    return Corrupt("Invalid cooked mesh magic.");
                }
            }

            const Reader reader(bytes);
            using namespace V1::Header;

            if(reader.U16(Version) != V1::Version)
            {
                return {Status::Unsupported, "Unsupported cooked mesh format version."};
            }

            if(reader.U16(HeaderBytes) != V1::HeaderBytes)
            {
                return Corrupt("Invalid v1 header size.");
            }

            if(reader.U32(AssetType) != V1::MeshType || reader.U32(VertexLayout) != V1::VertexLayout ||
                reader.U32(IndexBytes) != V1::IndexBytes || (reader.U32(Flags) & ~V1::SupportedFlags) != 0)
            {
                return {Status::Unsupported, "Unsupported cooked mesh type, layout, index width or feature."};
            }

            if(reader.U32(CookCompatibility) != V1::CookCompatibility)
            {
                return {Status::IncompatibleCook, "Unsupported mesh cook compatibility identity; recook required."};
            }

            const std::uint32_t levelCount = reader.U32(LevelCount);
            const bool hasLevels = (reader.U32(Flags) & V1::HasLevels) != 0;

            if(hasLevels != (levelCount != 0) || levelCount > V1::MaximumCoarserLevels)
            {
                return Corrupt("Invalid mesh level count.");
            }

            if(reader.U64(PayloadBytes) != bytes.size())
            {
                return Corrupt("Declared payload size differs from the bounded input.");
            }

            header.vertices = reader.U32(VertexCount);
            header.indices = reader.U32(IndexCount);
            header.submeshes = reader.U32(SubmeshCount);
            header.slots = reader.U32(MaterialSlotCount);
            header.vertexColors = (reader.U32(Flags) & V1::HasVertexColors) != 0;
            header.levelMorph = (reader.U32(Flags) & V1::HasLevelMorph) != 0;
            header.adjacency = (reader.U32(Flags) & V1::HasDisplacementAdjacency) != 0;
            header.windParameters = (reader.U32(Flags) & V1::HasWindParameters) != 0;
            header.windStream = (reader.U32(Flags) & V1::HasWindStream) != 0;

            if(header.windStream && !header.windParameters)
            {
                return Corrupt("A wind stream without wind parameters.");
            }

            header.stringBytes = reader.U32(StringBytes);
            header.boundsMin = reader.Vector(BoundsMin);
            header.boundsMax = reader.Vector(BoundsMax);

            if(!header.vertices || !header.indices || header.indices % 3 || !header.submeshes || !header.slots ||
                !ValidBounds(header.boundsMin, header.boundsMax))
            {
                return Corrupt("Empty/nontriangle mesh or invalid bounds.");
            }

            if(header.submeshes > policy.maxSubmeshes || header.slots > policy.maxMaterialSlots ||
                header.stringBytes > policy.maxStringTableBytes ||
                header.vertices > UINT32_MAX / V1::VertexBytes || header.indices > UINT32_MAX / V1::IndexBytes)
            {
                return Limit();
            }

            std::uint64_t end = V1::HeaderBytes;

            // `field` is the header field that stores the section's offset; the vertex colours and the levels have none (their
            // offsets follow from the sections before them).
            const auto section = [&](std::optional<size_t> field, std::uint64_t count, std::uint64_t stride,
                std::uint64_t alignment, size_t& offset) -> bool
            {
                std::uint64_t aligned = 0;
                std::uint64_t sectionBytes = 0;
                std::uint64_t next = 0;

                if(!Add(end, alignment - 1, aligned))
                {
                    return false;
                }

                aligned &= ~(alignment - 1);

                if((field && reader.U64(*field) != aligned) || !Multiply(count, stride, sectionBytes) ||
                    !Add(aligned, sectionBytes, next) || next > bytes.size() ||
                    next > (std::numeric_limits<size_t>::max)())
                {
                    return false;
                }

                for(auto i = end; i < aligned; ++i)
                {
                    if(bytes[static_cast<size_t>(i)] != std::byte{0})
                    {
                        return false;
                    }
                }

                offset = static_cast<size_t>(aligned);
                end = next;
                return true;
            };

            // A Thread profile's span count (bytes 8 to 11 of the wind parameter record, placed just before); bounded by the
            // vertices (every span has vertices).
            const auto readWindSpanCount = [&]()
            {
                header.windSpans = header.windParameters ? reader.U32(header.windParameterOffset + 8) : 0u;
                return header.windSpans <= header.vertices;
            };

            if(!section(Submeshes, header.submeshes, V1::SubmeshBytes, V1::SectionAlignment, header.submeshOffset) ||
                !section(MaterialSlots, header.slots, V1::MaterialSlotBytes, V1::SectionAlignment, header.slotOffset) ||
                !section(Strings, header.stringBytes, 1, V1::SectionAlignment, header.stringOffset) ||
                !section(Vertices, header.vertices, V1::VertexBytes, V1::VertexAlignment, header.vertexOffset) ||
                !section(Indices, header.indices, V1::IndexBytes, V1::SectionAlignment, header.indexOffset) ||
                (header.vertexColors && !section(std::nullopt, header.vertices, V1::VertexColorBytes, V1::SectionAlignment,
                    header.vertexColorOffset)) ||
                (header.levelMorph && !section(std::nullopt, header.vertices, V1::LevelMorphBytes, V1::SectionAlignment,
                    header.levelMorphOffset)) ||
                (header.windParameters && !section(std::nullopt, 1, V1::WindParameterBytes, V1::SectionAlignment,
                    header.windParameterOffset)) ||
                (header.windStream && !section(std::nullopt, header.vertices, V1::WindStreamBytes, V1::SectionAlignment,
                    header.windStreamOffset)) ||
                !readWindSpanCount() ||
                (header.windSpans != 0 && !section(std::nullopt, header.windSpans, V1::WindSpanBytes, V1::SectionAlignment,
                    header.windSpanOffset)) ||
                (hasLevels && !section(std::nullopt, levelCount, V1::LevelBytes, V1::SectionAlignment, header.levelTableOffset)))
            {
                return Corrupt("Noncanonical sections, truncation or nonzero padding.");
            }

            const auto levelSection = [&](std::uint64_t count, std::uint64_t stride, std::uint64_t alignment, size_t& offset)
            {
                return section(std::nullopt, count, stride, alignment, offset);
            };

            header.levels.resize(levelCount);
            float finerError = 0.0f;

            for(size_t i = 0; i < header.levels.size(); ++i)
            {
                auto& level = header.levels[i];
                const size_t record = header.levelTableOffset + i * V1::LevelBytes;

                if(const auto result = ParseLevel(bytes, record, finerError, policy, level); !result)
                {
                    return result;
                }

                if(!PlaceLevelSections(level, levelSection))
                {
                    return Corrupt("Mesh level sections are truncated or have nonzero padding.");
                }

                finerError = level.error;
            }

            if(!PlaceAdjacencySections(header, levelSection))
            {
                return Corrupt("Displacement adjacency sections are truncated or have nonzero padding.");
            }

            if(end != bytes.size())
            {
                return Corrupt("Trailing bytes after the cooked mesh.");
            }

            return {};
        }

        bool ValidUTF8(std::span<const std::byte> bytes)
        {
            size_t i = 0;

            while(i < bytes.size())
            {
                const auto first = std::to_integer<std::uint8_t>(bytes[i++]);

                if(first == 0)
                {
                    return false;
                }

                if(first < 0x80)
                {
                    continue;
                }

                const size_t following = first >= 0xc2 && first <= 0xdf ? 1 :
                    first >= 0xe0 && first <= 0xef ? 2 : first >= 0xf0 && first <= 0xf4 ? 3 : 0;

                if(!following || following > bytes.size() - i)
                {
                    return false;
                }

                const auto second = std::to_integer<std::uint8_t>(bytes[i]);

                if((first == 0xe0 && second < 0xa0) || (first == 0xed && second >= 0xa0) ||
                    (first == 0xf0 && second < 0x90) || (first == 0xf4 && second >= 0x90))
                {
                    return false;
                }

                for(size_t j = 0; j < following; ++j)
                {
                    if((std::to_integer<std::uint8_t>(bytes[i++]) & 0xc0) != 0x80)
                    {
                        return false;
                    }
                }
            }

            return true;
        }

        // Conservative admission estimate, including allocator/control-block
        // overhead, string capacity growth/SSO and metadata validation scratch.
        // Actual retained capacities are checked separately before publication.
        class Budget
        {
        public:
            explicit Budget(size_t limit) : m_limit(limit) {}

            bool Charge(std::uint64_t count, std::uint64_t stride, std::uint64_t overhead = 32)
            {
                std::uint64_t amount = 0;

                return Multiply(count, stride, amount) && Add(amount, overhead, amount) &&
                    Add(m_bytes, amount, m_bytes) && m_bytes <= m_limit;
            }

        private:
            std::uint64_t m_bytes = 0;
            size_t m_limit;
        };

        Outcome StringReference(std::span<const std::byte> bytes, const Header& header,
            const Reader& reader, size_t field, const Policy& policy, std::string_view& text)
        {
            const auto offset = reader.U32(field);
            const auto length = reader.U32(field + 4);

            if(!length || offset > header.stringBytes || length > header.stringBytes - offset)
            {
                return Corrupt("Invalid or empty metadata string reference.");
            }

            if(length > policy.maxStringBytes)
            {
                return Limit();
            }

            const auto value = bytes.subspan(header.stringOffset + offset, length);

            if(!ValidUTF8(value))
            {
                return Corrupt("Metadata string is invalid UTF-8 or contains NUL.");
            }

            text = {reinterpret_cast<const char*>(value.data()), value.size()};
            return {};
        }

        bool AdmitBase(Budget& budget, const Header& header, bool full)
        {
            if(!budget.Charge(1, sizeof(ImportedMesh) + sizeof(MetadataSnapshot), 256) ||
                !budget.Charge(header.submeshes, sizeof(MeshSubmesh)) ||
                !budget.Charge(header.slots, sizeof(MeshMaterialSlot)) ||
                !budget.Charge(header.slots, 128))
            {
                return false;
            }

            if(full && (!budget.Charge(header.vertices, sizeof(Vertex)) ||
                !budget.Charge(header.indices, sizeof(std::uint32_t))))
            {
                return false;
            }

            if(full && header.vertexColors && !budget.Charge(header.vertices, sizeof(std::uint32_t)))
            {
                return false;
            }

            if(full && header.levelMorph && !budget.Charge(header.vertices, sizeof(MeshLevelMorph)))
            {
                return false;
            }

            if(full && header.windStream && !budget.Charge(header.vertices, sizeof(std::uint32_t)))
            {
                return false;
            }

            if(full && header.windSpans != 0 && !budget.Charge(header.windSpans, V1::WindSpanBytes))
            {
                return false;
            }

            if(full && header.adjacency && (!budget.Charge(header.vertices, sizeof(std::uint32_t) + 4 * sizeof(float)) ||
                !budget.Charge(header.indices, sizeof(std::uint32_t))))
            {
                return false;
            }

            if(!full)
            {
                return true;
            }

            for(const auto& level : header.levels)
            {
                if(!budget.Charge(1, sizeof(ImportedMeshLevel)) || !budget.Charge(level.vertices, sizeof(Vertex)) ||
                    !budget.Charge(level.indices, sizeof(std::uint32_t)) ||
                    // The submeshes' names repeat the material slots'.
                    !budget.Charge(level.submeshes, sizeof(MeshSubmesh) + 64) ||
                    (level.vertexColors && !budget.Charge(level.vertices, sizeof(std::uint32_t))) ||
                    (level.levelMorph && !budget.Charge(level.vertices, sizeof(MeshLevelMorph))) ||
                    (level.windStream && !budget.Charge(level.vertices, sizeof(std::uint32_t))))
                {
                    return false;
                }
            }

            return true;
        }

        Outcome Admit(std::span<const std::byte> bytes, const Header& header, const Policy& policy, bool full)
        {
            Budget budget(policy.maxDecodedBytes);
            const Reader reader(bytes);

            if(!AdmitBase(budget, header, full))
            {
                return Limit();
            }

            const auto string = [&](size_t field, bool slotID) -> Outcome
            {
                std::string_view text;
                const auto result = StringReference(bytes, header, reader, field, policy, text);

                if(!result)
                {
                    return result;
                }

                // Duplicate IDs are copied by ValidateMeshMetadata's set.
                if(!budget.Charge(text.size() + 1, slotID ? 4 : 2, 64))
                {
                    return Limit();
                }

                return {};
            };

            for(size_t i = 0; i < header.submeshes; ++i)
            {
                const auto record = header.submeshOffset + i * V1::SubmeshBytes;

                if(reader.U32(record + 20) != 0)
                {
                    return Corrupt("Nonzero submesh reserved field.");
                }

                if(const auto result = string(record + 12, false); !result)
                {
                    return result;
                }
            }

            for(size_t i = 0; i < header.slots; ++i)
            {
                const auto record = header.slotOffset + i * V1::MaterialSlotBytes;

                if(reader.U32(record + 20) != 0)
                {
                    return Corrupt("Nonzero material-slot reserved field.");
                }

                if(const auto result = string(record, true); !result)
                {
                    return result;
                }

                if(const auto result = string(record + 8, false); !result)
                {
                    return result;
                }
            }

            return {};
        }

        MeshMetadata ReadMetadata(std::span<const std::byte> bytes, const Header& header)
        {
            const Reader reader(bytes);
            MeshMetadata metadata;
            metadata.submeshes.resize(header.submeshes);
            metadata.materialSlots.resize(header.slots);

            const auto string = [&](size_t field)
            {
                return std::string(reinterpret_cast<const char*>(bytes.data() + header.stringOffset + reader.U32(field)),
                    reader.U32(field + 4));
            };

            for(size_t i = 0; i < metadata.submeshes.size(); ++i)
            {
                auto& submesh = metadata.submeshes[i];
                const auto record = header.submeshOffset + i * V1::SubmeshBytes;
                submesh.firstIndex = reader.U32(record);
                submesh.indexCount = reader.U32(record + 4);

                submesh.materialSlot = reader.U32(record + 8);
                submesh.name = string(record + 12);
            }

            for(size_t i = 0; i < metadata.materialSlots.size(); ++i)
            {
                auto& slot = metadata.materialSlots[i];
                const auto record = header.slotOffset + i * V1::MaterialSlotBytes;
                slot.id = string(record);
                slot.name = string(record + 8);

                slot.sourceMaterialIndex = reader.U32(record + 16);
            }

            return metadata;
        }

        bool RetainedFits(const MeshMetadata& metadata, size_t vertexCapacity, size_t indexCapacity, size_t colorCapacity,
            const Policy& policy)
        {
            Budget budget(policy.maxDecodedBytes);

            if(!budget.Charge(1, sizeof(ImportedMesh) + sizeof(MetadataSnapshot), 256) ||
                !budget.Charge(vertexCapacity, sizeof(Vertex)) || !budget.Charge(indexCapacity, sizeof(std::uint32_t)) ||
                !budget.Charge(metadata.submeshes.capacity(), sizeof(MeshSubmesh)) ||
                !budget.Charge(metadata.materialSlots.capacity(), sizeof(MeshMaterialSlot)) ||
                !budget.Charge(metadata.materialSlots.size(), 128) ||
                (colorCapacity && !budget.Charge(colorCapacity, sizeof(std::uint32_t))))
            {
                return false;
            }

            for(const auto& submesh : metadata.submeshes)
            {
                if(!budget.Charge(submesh.name.capacity() + 1, 1))
                {
                    return false;
                }
            }

            for(const auto& slot : metadata.materialSlots)
            {
                if(!budget.Charge(slot.id.capacity() + 1, 2) || !budget.Charge(slot.name.capacity() + 1, 1))
                {
                    return false;
                }
            }

            return true;
        }

        Outcome ValidateMetadata(const MeshMetadata& metadata, const Header& header)
        {
            std::string error;

            if(!ValidateMeshMetadata(metadata, header.indices, error))
            {
                return Corrupt("Invalid submesh ranges or material slots.");
            }

            return {};
        }

        bool UnitVector(const float* values)
        {
            const double lengthSquared = double(values[0]) * values[0] + double(values[1]) * values[1] +
                double(values[2]) * values[2];

            return std::abs(lengthSquared - 1.0) <= V1::UnitLengthSquaredTolerance;
        }

        // `Geometry` is an ImportedMesh (its level 0) or an ImportedMeshLevel.
        template<typename Geometry>
        Outcome ValidateStreams(const Geometry& mesh)
        {
            for(const auto& vertex : mesh.vertices)
            {
                const auto finite = [](const auto& values)
                {
                    return std::all_of(std::begin(values), std::end(values), [](float value) { return std::isfinite(value); });
                };

                if(!finite(vertex.position) || !finite(vertex.normal) || !finite(vertex.uv) || !finite(vertex.tangent) ||
                    !UnitVector(vertex.normal) || !UnitVector(vertex.tangent) ||
                    (vertex.tangent[3] != -1.0f && vertex.tangent[3] != 1.0f))
                {
                    return Corrupt("Invalid vertex attributes, normal, tangent or handedness.");
                }

                if(vertex.position[0] < mesh.boundsMin.x || vertex.position[0] > mesh.boundsMax.x ||
                    vertex.position[1] < mesh.boundsMin.y || vertex.position[1] > mesh.boundsMax.y ||
                    vertex.position[2] < mesh.boundsMin.z || vertex.position[2] > mesh.boundsMax.z)
                {
                    return Corrupt("Local bounds do not enclose geometry.");
                }
            }

            for(const MeshLevelMorph& morph : mesh.levelMorph)
            {
                if(!std::isfinite(morph.centre[0]) || !std::isfinite(morph.centre[1]) || !std::isfinite(morph.centre[2]) ||
                    !std::isfinite(morph.scale) || morph.scale < 0.0f)
                {
                    return Corrupt("Invalid mesh level morph.");
                }
            }

            for(size_t i = 0; i < mesh.indices.size(); i += 3)
            {
                const auto a = mesh.indices[i];
                const auto b = mesh.indices[i + 1];
                const auto c = mesh.indices[i + 2];

                if(a >= mesh.vertices.size() || b >= mesh.vertices.size() || c >= mesh.vertices.size())
                {
                    return Corrupt("Index references an out-of-range vertex.");
                }

                const auto& p = mesh.vertices[a].position;
                const auto& q = mesh.vertices[b].position;
                const auto& r = mesh.vertices[c].position;
                const double ux = double(q[0]) - p[0];

                const double uy = double(q[1]) - p[1];
                const double uz = double(q[2]) - p[2];
                const double vx = double(r[0]) - p[0];
                const double vy = double(r[1]) - p[1];

                const double vz = double(r[2]) - p[2];
                const double area = std::hypot(uy * vz - uz * vy, uz * vx - ux * vz, ux * vy - uy * vx);

                // Matches ModelImporter: no epsilon that rejects tiny valid triangles.
                if(!std::isfinite(area) || area <= 0.0)
                {
                    return Corrupt("Degenerate triangle.");
                }
            }

            return {};
        }

        Outcome ValidateLevelMetadata(const ImportedMeshLevel& level, const MeshMetadata& metadata)
        {
            std::string error;

            if(!ValidateMeshMetadata({level.submeshes, metadata.materialSlots}, level.indices.size(), error))
            {
                return Corrupt("Invalid mesh level submesh ranges or material slots.");
            }

            return {};
        }

        Outcome ValidateGeometry(const ImportedMesh& mesh)
        {
            if(const auto result = ValidateStreams(mesh); !result)
            {
                return result;
            }

            for(const auto& level : mesh.coarserLevels)
            {
                if(const auto result = ValidateLevelMetadata(level, mesh.metadata); !result)
                {
                    return result;
                }

                if(const auto result = ValidateStreams(level); !result)
                {
                    return result;
                }
            }

            return {};
        }

        Outcome PlanLevels(const ImportedMesh& mesh, const Policy& policy, Header& header)
        {
            if(mesh.coarserLevels.size() > V1::MaximumCoarserLevels)
            {
                return Limit();
            }

            float finerError = 0.0f;

            for(const auto& source : mesh.coarserLevels)
            {
                if(source.vertices.empty() || source.indices.empty() || source.indices.size() % 3 || source.submeshes.empty() ||
                    (!source.vertexColors.empty() && source.vertexColors.size() != source.vertices.size()) ||
                    (!source.levelMorph.empty() && source.levelMorph.size() != source.vertices.size()) ||
                    (!source.windStream.empty() && source.windStream.size() != source.vertices.size()) ||
                    (!source.windStream.empty() && !MeshWind::Deforms(mesh.wind.profile)) ||
                    !ValidLevelError(source.error, finerError) || !ValidBounds(source.boundsMin, source.boundsMax))
                {
                    return Corrupt("Empty/nontriangle mesh level, or invalid level colours, morph, error or bounds.");
                }

                if(source.vertices.size() > UINT32_MAX / V1::VertexBytes || source.indices.size() > UINT32_MAX / V1::IndexBytes ||
                    source.submeshes.size() > policy.maxSubmeshes)
                {
                    return Limit();
                }

                auto& level = header.levels.emplace_back();
                level.vertices = static_cast<std::uint32_t>(source.vertices.size());
                level.indices = static_cast<std::uint32_t>(source.indices.size());
                level.submeshes = static_cast<std::uint32_t>(source.submeshes.size());
                level.vertexColors = !source.vertexColors.empty();
                level.levelMorph = !source.levelMorph.empty();
                level.windStream = !source.windStream.empty();
                level.error = source.error;
                level.boundsMin = source.boundsMin;
                level.boundsMax = source.boundsMax;
                finerError = source.error;
            }

            return {};
        }

        Outcome PlanEncoding(const ImportedMesh& mesh, const Policy& policy, Header& header, size_t& total)
        {
            if(!mesh.vertexColors.empty() && mesh.vertexColors.size() != mesh.vertices.size())
            {
                return Corrupt("Vertex colours do not match the vertices.");
            }

            if(!mesh.levelMorph.empty() && mesh.levelMorph.size() != mesh.vertices.size())
            {
                return Corrupt("The level morph does not match the vertices.");
            }

            // Auto is an import option only: the import resolves it (MeshWind::Resolve).
            if(!mesh.wind.IsValid() || mesh.wind.profile == MeshWindProfile::Auto || (!mesh.windStream.empty() && (mesh.windStream.size() != mesh.vertices.size() ||
                !MeshWind::Deforms(mesh.wind.profile))))
            {
                return Corrupt("Invalid wind parameters, or a wind stream that does not match the vertices or profile.");
            }

            // Thread spans: whole records, only on a Thread profile mesh with a stream, no more than its vertices.
            if(mesh.threadWindSpans.size() % (V1::WindSpanBytes / sizeof(float)) != 0 ||
                (!mesh.threadWindSpans.empty() && (mesh.wind.profile != MeshWindProfile::Thread || mesh.windStream.empty())) ||
                mesh.threadWindSpans.size() / (V1::WindSpanBytes / sizeof(float)) > mesh.vertices.size())
            {
                return Corrupt("Thread wind spans without a Thread profile stream, or not whole records.");
            }

            if(mesh.vertices.empty() || mesh.indices.empty() || mesh.indices.size() % 3 ||
                mesh.metadata.submeshes.empty() || mesh.metadata.materialSlots.empty() ||
                !ValidBounds(mesh.boundsMin, mesh.boundsMax))
            {
                return Corrupt("Empty/nontriangle mesh or invalid bounds.");
            }

            if(mesh.vertices.size() > UINT32_MAX / V1::VertexBytes || mesh.indices.size() > UINT32_MAX / V1::IndexBytes ||
                mesh.metadata.submeshes.size() > UINT32_MAX || mesh.metadata.materialSlots.size() > UINT32_MAX ||
                mesh.metadata.submeshes.size() > policy.maxSubmeshes || mesh.metadata.materialSlots.size() > policy.maxMaterialSlots)
            {
                return Limit();
            }

            header.vertices = static_cast<std::uint32_t>(mesh.vertices.size());
            header.indices = static_cast<std::uint32_t>(mesh.indices.size());
            header.submeshes = static_cast<std::uint32_t>(mesh.metadata.submeshes.size());
            header.slots = static_cast<std::uint32_t>(mesh.metadata.materialSlots.size());
            header.vertexColors = !mesh.vertexColors.empty();
            header.levelMorph = !mesh.levelMorph.empty();
            header.windParameters = mesh.wind.profile != MeshWindProfile::None;
            header.windStream = !mesh.windStream.empty();
            header.windSpans = static_cast<std::uint32_t>(mesh.threadWindSpans.size() / (V1::WindSpanBytes / sizeof(float)));
            header.adjacency = !mesh.displacementAdjacency.Empty();

            if(header.adjacency && !mesh.displacementAdjacency.Matches(mesh.vertices.size(), mesh.indices.size()))
            {
                return Corrupt("The displacement adjacency does not match the mesh.");
            }

            if(const auto result = PlanLevels(mesh, policy, header); !result)
            {
                return result;
            }

            Budget budget(policy.maxDecodedBytes);

            if(!AdmitBase(budget, header, true))
            {
                return Limit();
            }

            std::uint64_t stringBytes = 0;

            const auto string = [&](const std::string& value, bool slotID) -> Outcome
            {
                if(value.empty())
                {
                    return Corrupt("Empty metadata string.");
                }

                if(value.size() > policy.maxStringBytes || !Add(stringBytes, value.size(), stringBytes) ||
                    stringBytes > UINT32_MAX || stringBytes > policy.maxStringTableBytes ||
                    !budget.Charge(value.size() + 1, slotID ? 4 : 2, 64))
                {
                    return Limit();
                }

                if(!ValidUTF8(std::as_bytes(std::span(value.data(), value.size()))))
                {
                    return Corrupt("Metadata string is invalid UTF-8 or contains NUL.");
                }

                return {};
            };

            for(const auto& submesh : mesh.metadata.submeshes)
            {
                if(const auto result = string(submesh.name, false); !result)
                {
                    return result;
                }
            }

            for(const auto& slot : mesh.metadata.materialSlots)
            {
                if(const auto result = string(slot.id, true); !result)
                {
                    return result;
                }

                if(const auto result = string(slot.name, false); !result)
                {
                    return result;
                }
            }

            header.stringBytes = static_cast<size_t>(stringBytes);
            std::uint64_t end = V1::HeaderBytes;

            const auto section = [&](std::uint64_t count, std::uint64_t stride, std::uint64_t alignment, size_t& offset)
            {
                std::uint64_t aligned = 0;
                std::uint64_t size = 0;

                if(!Add(end, alignment - 1, aligned))
                {
                    return false;
                }

                aligned &= ~(alignment - 1);

                if(!Multiply(count, stride, size) || !Add(aligned, size, end) || end > policy.maxPayloadBytes ||
                    end > (std::numeric_limits<size_t>::max)())
                {
                    return false;
                }

                offset = static_cast<size_t>(aligned);
                return true;
            };

            if(!section(header.submeshes, V1::SubmeshBytes, V1::SectionAlignment, header.submeshOffset) ||
                !section(header.slots, V1::MaterialSlotBytes, V1::SectionAlignment, header.slotOffset) ||
                !section(stringBytes, 1, V1::SectionAlignment, header.stringOffset) ||
                !section(header.vertices, V1::VertexBytes, V1::VertexAlignment, header.vertexOffset) ||
                !section(header.indices, V1::IndexBytes, V1::SectionAlignment, header.indexOffset) ||
                (header.vertexColors && !section(header.vertices, V1::VertexColorBytes, V1::SectionAlignment,
                    header.vertexColorOffset)) ||
                (header.levelMorph && !section(header.vertices, V1::LevelMorphBytes, V1::SectionAlignment,
                    header.levelMorphOffset)) ||
                (header.windParameters && !section(1, V1::WindParameterBytes, V1::SectionAlignment,
                    header.windParameterOffset)) ||
                (header.windStream && !section(header.vertices, V1::WindStreamBytes, V1::SectionAlignment,
                    header.windStreamOffset)) ||
                (header.windSpans != 0 && !section(header.windSpans, V1::WindSpanBytes, V1::SectionAlignment,
                    header.windSpanOffset)) ||
                (!header.levels.empty() && !section(header.levels.size(), V1::LevelBytes, V1::SectionAlignment,
                    header.levelTableOffset)))
            {
                return Limit();
            }

            for(auto& level : header.levels)
            {
                if(!PlaceLevelSections(level, section))
                {
                    return Limit();
                }
            }

            if(!PlaceAdjacencySections(header, section))
            {
                return Limit();
            }

            total = static_cast<size_t>(end);
            return ValidateMetadata(mesh.metadata, header);
        }

        class Writer
        {
        public:
            explicit Writer(std::span<std::byte> bytes) : m_bytes(bytes) {}

            void Integer(size_t offset, std::uint64_t value, size_t width)
            {
                for(size_t i = 0; i < width; ++i)
                {
                    m_bytes[offset + i] = std::byte((value >> (8 * i)) & 0xff);
                }
            }

            void U32(size_t offset, std::uint32_t value) { Integer(offset, value, 4); }
            void F32(size_t offset, float value) { U32(offset, std::bit_cast<std::uint32_t>(value)); }

            void Vector(size_t offset, const Vector3& value)
            {
                F32(offset, value.x);
                F32(offset + 4, value.y);
                F32(offset + 8, value.z);
            }

            void String(size_t field, const std::string& value, const Header& header, size_t& cursor)
            {
                U32(field, static_cast<std::uint32_t>(cursor));
                U32(field + 4, static_cast<std::uint32_t>(value.size()));

                for(char byte : value)
                {
                    m_bytes[header.stringOffset + cursor++] = std::byte(static_cast<unsigned char>(byte));
                }
            }

        private:
            std::span<std::byte> m_bytes;
        };

        // `Geometry` is an ImportedMesh (its level 0) or an ImportedMeshLevel, `Layout` its Header or LevelHeader.
        template<typename Geometry, typename Layout>
        void WriteStreams(Writer& writer, const Geometry& mesh, const Layout& layout)
        {
            for(size_t i = 0; i < mesh.vertices.size(); ++i)
            {
                const auto& vertex = mesh.vertices[i];
                const auto record = layout.vertexOffset + i * V1::VertexBytes;

                for(size_t j = 0; j < 3; ++j)
                {
                    writer.F32(record + j * 4, vertex.position[j]);
                    writer.F32(record + 12 + j * 4, vertex.normal[j]);
                }

                for(size_t j = 0; j < 2; ++j)
                {
                    writer.F32(record + 24 + j * 4, vertex.uv[j]);
                }

                for(size_t j = 0; j < 4; ++j)
                {
                    writer.F32(record + 32 + j * 4, vertex.tangent[j]);
                }
            }

            for(size_t i = 0; i < mesh.indices.size(); ++i)
            {
                writer.U32(layout.indexOffset + i * V1::IndexBytes, mesh.indices[i]);
            }

            for(size_t i = 0; i < mesh.vertexColors.size(); ++i)
            {
                writer.U32(layout.vertexColorOffset + i * V1::VertexColorBytes, mesh.vertexColors[i]);
            }

            for(size_t i = 0; i < mesh.levelMorph.size(); ++i)
            {
                const auto record = layout.levelMorphOffset + i * V1::LevelMorphBytes;

                for(size_t j = 0; j < 3; ++j)
                {
                    writer.F32(record + j * 4, mesh.levelMorph[i].centre[j]);
                }

                writer.F32(record + 12, mesh.levelMorph[i].scale);
            }

            for(size_t i = 0; i < mesh.windStream.size(); ++i)
            {
                writer.U32(layout.windStreamOffset + i * V1::WindStreamBytes, mesh.windStream[i]);
            }
        }

        // The vectors already have their decoded sizes.
        template<typename Geometry, typename Layout>
        void ReadStreams(const Reader& reader, const Layout& layout, Geometry& mesh)
        {
            for(size_t i = 0; i < mesh.vertices.size(); ++i)
            {
                auto& vertex = mesh.vertices[i];
                const auto record = layout.vertexOffset + i * V1::VertexBytes;

                for(size_t j = 0; j < 3; ++j)
                {
                    vertex.position[j] = reader.F32(record + j * 4);
                    vertex.normal[j] = reader.F32(record + 12 + j * 4);
                }

                for(size_t j = 0; j < 2; ++j)
                {
                    vertex.uv[j] = reader.F32(record + 24 + j * 4);
                }

                for(size_t j = 0; j < 4; ++j)
                {
                    vertex.tangent[j] = reader.F32(record + 32 + j * 4);
                }
            }

            for(size_t i = 0; i < mesh.indices.size(); ++i)
            {
                mesh.indices[i] = reader.U32(layout.indexOffset + i * V1::IndexBytes);
            }

            for(size_t i = 0; i < mesh.vertexColors.size(); ++i)
            {
                mesh.vertexColors[i] = reader.U32(layout.vertexColorOffset + i * V1::VertexColorBytes);
            }

            for(size_t i = 0; i < mesh.levelMorph.size(); ++i)
            {
                const auto record = layout.levelMorphOffset + i * V1::LevelMorphBytes;

                for(size_t j = 0; j < 3; ++j)
                {
                    mesh.levelMorph[i].centre[j] = reader.F32(record + j * 4);
                }

                mesh.levelMorph[i].scale = reader.F32(record + 12);
            }

            for(size_t i = 0; i < mesh.windStream.size(); ++i)
            {
                mesh.windStream[i] = reader.U32(layout.windStreamOffset + i * V1::WindStreamBytes);
            }
        }

        void WriteLevels(Writer& writer, const ImportedMesh& mesh, const Header& header)
        {
            for(size_t i = 0; i < header.levels.size(); ++i)
            {
                const auto& source = mesh.coarserLevels[i];
                const auto& level = header.levels[i];
                const size_t record = header.levelTableOffset + i * V1::LevelBytes;
                writer.U32(record + V1::Level::VertexCount, level.vertices);
                writer.U32(record + V1::Level::IndexCount, level.indices);
                writer.U32(record + V1::Level::SubmeshCount, level.submeshes);
                writer.U32(record + V1::Level::Flags, (level.vertexColors ? V1::HasVertexColors : 0u) |
                    (level.levelMorph ? V1::HasLevelMorph : 0u) | (level.windStream ? V1::HasWindStream : 0u));
                writer.F32(record + V1::Level::Error, level.error);
                writer.Vector(record + V1::Level::BoundsMin, level.boundsMin);
                writer.Vector(record + V1::Level::BoundsMax, level.boundsMax);

                for(size_t j = 0; j < source.submeshes.size(); ++j)
                {
                    const auto& submesh = source.submeshes[j];
                    const size_t range = level.submeshOffset + j * V1::LevelSubmeshBytes;
                    writer.U32(range, submesh.firstIndex);
                    writer.U32(range + 4, submesh.indexCount);
                    writer.U32(range + 8, submesh.materialSlot);
                }

                WriteStreams(writer, source, level);
            }
        }

        // Validated by ValidateGeometry afterwards, except the reserved fields and the slots the names come from.
        Outcome ReadLevels(const Reader& reader, const Header& header, ImportedMesh& mesh)
        {
            mesh.coarserLevels.resize(header.levels.size());

            for(size_t i = 0; i < header.levels.size(); ++i)
            {
                const auto& layout = header.levels[i];
                auto& level = mesh.coarserLevels[i];
                level.error = layout.error;
                level.boundsMin = layout.boundsMin;
                level.boundsMax = layout.boundsMax;
                level.submeshes.resize(layout.submeshes);

                for(size_t j = 0; j < level.submeshes.size(); ++j)
                {
                    auto& submesh = level.submeshes[j];
                    const size_t range = layout.submeshOffset + j * V1::LevelSubmeshBytes;
                    submesh.firstIndex = reader.U32(range);
                    submesh.indexCount = reader.U32(range + 4);
                    submesh.materialSlot = reader.U32(range + 8);

                    if(reader.U32(range + 12) != 0 || submesh.materialSlot >= mesh.metadata.materialSlots.size())
                    {
                        return Corrupt("Invalid mesh level submesh.");
                    }

                    submesh.name = mesh.metadata.materialSlots[submesh.materialSlot].name;
                }

                level.vertices.resize(layout.vertices);
                level.indices.resize(layout.indices);
                level.vertexColors.resize(layout.vertexColors ? layout.vertices : 0);
                level.levelMorph.resize(layout.levelMorph ? layout.vertices : 0);
                level.windStream.resize(layout.windStream ? layout.vertices : 0);

                if(!level.windStream.empty() && !MeshWind::Deforms(mesh.wind.profile))
                {
                    return Corrupt("A mesh level wind stream on a mesh whose profile does not deform.");
                }

                ReadStreams(reader, layout, level);
            }

            return {};
        }

        Outcome ReadWindParameters(std::span<const std::byte> bytes, const Header& header, MeshWindParameters& wind)
        {
            wind = {};

            if(!header.windParameters)
            {
                return {};
            }

            const Reader reader(bytes);
            const size_t record = header.windParameterOffset;
            const auto profile = std::to_integer<std::uint8_t>(bytes[record]);
            const auto anchor = std::to_integer<std::uint8_t>(bytes[record + 1]);
            const auto flags = std::to_integer<std::uint8_t>(bytes[record + 2]);
            wind.profile = static_cast<MeshWindProfile>(profile);
            wind.anchor = static_cast<MeshWindAnchor>(anchor);
            wind.fromVertexColors = (flags & V1::WindFromVertexColors) != 0;
            wind.kind = static_cast<MeshWindKind>(std::to_integer<std::uint8_t>(bytes[record + 3]));
            wind.stiffness = reader.F32(record + 4);
            const auto strength = [&](size_t offset)
            { return static_cast<float>(std::to_integer<std::uint8_t>(bytes[record + offset])) / MeshWindParameters::StrengthSteps; };
            wind.bend = strength(12);
            wind.branches = strength(13);
            wind.flutter = strength(14);

            if(bytes[record + 15] != std::byte{0})
            {
                return Corrupt("Nonzero wind parameter reserved field.");
            }

            // Spans only on a Thread profile mesh with a stream.
            if(header.windSpans != 0 && (wind.profile != MeshWindProfile::Thread || !header.windStream))
            {
                return Corrupt("Thread wind spans on a mesh that is not a Thread profile stream.");
            }

            if(profile > static_cast<std::uint8_t>(MeshWindProfile::Thread) || wind.profile == MeshWindProfile::None ||
                anchor > static_cast<std::uint8_t>(MeshWindAnchor::Right) || (flags & ~V1::WindFromVertexColors) != 0 ||
                !wind.IsValid() ||
                (header.windStream && !MeshWind::Deforms(wind.profile)))
            {
                return Corrupt("Invalid wind parameters.");
            }

            return {};
        }

        void WriteAdjacency(Writer& writer, const MeshDisplacementAdjacency& adjacency, const Header& header)
        {
            if(!header.adjacency)
            {
                return;
            }

            for(size_t i = 0; i < adjacency.weldedVertex.size(); ++i)
            {
                writer.U32(header.weldedVertexOffset + i * V1::WeldedVertexBytes, adjacency.weldedVertex[i]);
            }

            // The fourth float of each direction holds flag bits: copied as bits, never as a value.
            for(size_t i = 0; i < adjacency.directions.size(); ++i)
            {
                writer.U32(header.directionOffset + i * 4, std::bit_cast<std::uint32_t>(adjacency.directions[i]));
            }

            for(size_t i = 0; i < adjacency.oppositeHalfEdge.size(); ++i)
            {
                writer.U32(header.oppositeHalfEdgeOffset + i * V1::OppositeHalfEdgeBytes, adjacency.oppositeHalfEdge[i]);
            }
        }

        Outcome ReadAdjacency(const Reader& reader, const Header& header, MeshDisplacementAdjacency& adjacency)
        {
            if(!header.adjacency)
            {
                return {};
            }

            adjacency.weldedVertex.resize(header.vertices);
            adjacency.directions.resize(size_t(header.vertices) * 4);
            adjacency.oppositeHalfEdge.resize(header.indices);

            for(size_t i = 0; i < adjacency.weldedVertex.size(); ++i)
            {
                const std::uint32_t welded = reader.U32(header.weldedVertexOffset + i * V1::WeldedVertexBytes);

                // A representative stands for itself and comes first in its group.
                if(welded > i)
                {
                    return Corrupt("Invalid welded vertex.");
                }

                adjacency.weldedVertex[i] = welded;
            }

            for(size_t i = 0; i < adjacency.weldedVertex.size(); ++i)
            {
                if(adjacency.weldedVertex[adjacency.weldedVertex[i]] != adjacency.weldedVertex[i])
                {
                    return Corrupt("Invalid welded vertex.");
                }
            }

            for(size_t i = 0; i < adjacency.directions.size(); ++i)
            {
                const std::uint32_t bits = reader.U32(header.directionOffset + i * 4);
                adjacency.directions[i] = std::bit_cast<float>(bits);

                if(i % 4 == 3)
                {
                    if((bits & ~(MeshDisplacementAdjacency::VertexOnOpenEdge | MeshDisplacementAdjacency::VertexOnSeamEdge)) != 0)
                    {
                        return Corrupt("Invalid displacement vertex flags.");
                    }
                }
                else if(!std::isfinite(adjacency.directions[i]) ||
                    std::abs(adjacency.directions[i]) > MeshDisplacementAdjacency::MaximumDirectionLength + 0.001f)
                {
                    return Corrupt("Invalid displacement direction.");
                }
            }

            for(size_t i = 0; i < adjacency.oppositeHalfEdge.size(); ++i)
            {
                const std::uint32_t opposite = reader.U32(header.oppositeHalfEdgeOffset + i * V1::OppositeHalfEdgeBytes);

                if(opposite != MeshDisplacementAdjacency::NoOpposite && (opposite >= header.indices || opposite == i))
                {
                    return Corrupt("Invalid opposite half-edge.");
                }

                adjacency.oppositeHalfEdge[i] = opposite;
            }

            // Pairs point at each other.
            for(size_t i = 0; i < adjacency.oppositeHalfEdge.size(); ++i)
            {
                const std::uint32_t opposite = adjacency.oppositeHalfEdge[i];

                if(opposite != MeshDisplacementAdjacency::NoOpposite && adjacency.oppositeHalfEdge[opposite] != i)
                {
                    return Corrupt("Unpaired opposite half-edge.");
                }
            }

            return {};
        }

        void WritePayload(std::span<std::byte> bytes, const ImportedMesh& mesh, const Header& header)
        {
            Writer writer(bytes);
            using namespace V1::Header;

            for(size_t i = 0; i < V1::Magic.size(); ++i)
            {
                bytes[i] = std::byte(V1::Magic[i]);
            }

            writer.Integer(Version, V1::Version, 2);
            writer.Integer(HeaderBytes, V1::HeaderBytes, 2);
            writer.U32(AssetType, V1::MeshType);
            writer.Integer(PayloadBytes, bytes.size(), 8);

            writer.U32(Flags, (header.vertexColors ? V1::HasVertexColors : 0u) | (header.levels.empty() ? 0u : V1::HasLevels) |
                (header.levelMorph ? V1::HasLevelMorph : 0u) | (header.adjacency ? V1::HasDisplacementAdjacency : 0u) |
                (header.windParameters ? V1::HasWindParameters : 0u) | (header.windStream ? V1::HasWindStream : 0u));
            writer.U32(VertexLayout, V1::VertexLayout);
            writer.U32(VertexCount, header.vertices);
            writer.U32(IndexCount, header.indices);

            writer.U32(SubmeshCount, header.submeshes);
            writer.U32(MaterialSlotCount, header.slots);
            writer.U32(IndexBytes, V1::IndexBytes);
            writer.U32(CookCompatibility, V1::CookCompatibility);

            writer.Vector(BoundsMin, mesh.boundsMin);
            writer.Vector(BoundsMax, mesh.boundsMax);
            writer.Integer(Submeshes, header.submeshOffset, 8);
            writer.Integer(MaterialSlots, header.slotOffset, 8);

            writer.Integer(Strings, header.stringOffset, 8);
            writer.Integer(Vertices, header.vertexOffset, 8);
            writer.Integer(Indices, header.indexOffset, 8);
            writer.U32(StringBytes, static_cast<std::uint32_t>(header.stringBytes));

            writer.U32(LevelCount, static_cast<std::uint32_t>(header.levels.size()));
            size_t cursor = 0;

            for(size_t i = 0; i < mesh.metadata.submeshes.size(); ++i)
            {
                const auto& submesh = mesh.metadata.submeshes[i];
                const auto record = header.submeshOffset + i * V1::SubmeshBytes;
                writer.U32(record, submesh.firstIndex);
                writer.U32(record + 4, submesh.indexCount);

                writer.U32(record + 8, submesh.materialSlot);
                writer.String(record + 12, submesh.name, header, cursor);
                writer.U32(record + 20, 0);
            }

            for(size_t i = 0; i < mesh.metadata.materialSlots.size(); ++i)
            {
                const auto& slot = mesh.metadata.materialSlots[i];
                const auto record = header.slotOffset + i * V1::MaterialSlotBytes;
                writer.String(record, slot.id, header, cursor);
                writer.String(record + 8, slot.name, header, cursor);

                writer.U32(record + 16, slot.sourceMaterialIndex);
                writer.U32(record + 20, 0);
            }

            if(header.windParameters)
            {
                const size_t record = header.windParameterOffset;
                bytes[record] = std::byte(static_cast<std::uint8_t>(mesh.wind.profile));
                bytes[record + 1] = std::byte(static_cast<std::uint8_t>(mesh.wind.anchor));
                bytes[record + 2] = std::byte(mesh.wind.fromVertexColors ? V1::WindFromVertexColors : 0u);
                bytes[record + 3] = std::byte(static_cast<std::uint8_t>(mesh.wind.kind));
                writer.F32(record + 4, mesh.wind.stiffness);
                writer.U32(record + 8, header.windSpans);
                bytes[record + 12] = std::byte(static_cast<std::uint8_t>(std::lround(mesh.wind.bend * MeshWindParameters::StrengthSteps)));
                bytes[record + 13] = std::byte(static_cast<std::uint8_t>(std::lround(mesh.wind.branches * MeshWindParameters::StrengthSteps)));
                bytes[record + 14] = std::byte(static_cast<std::uint8_t>(std::lround(mesh.wind.flutter * MeshWindParameters::StrengthSteps)));
            }

            for(size_t i = 0; i < mesh.threadWindSpans.size(); ++i)
            {
                writer.F32(header.windSpanOffset + i * sizeof(float), mesh.threadWindSpans[i]);
            }

            WriteStreams(writer, mesh, header);
            WriteLevels(writer, mesh, header);
            WriteAdjacency(writer, mesh.displacementAdjacency, header);
        }

        Outcome Identify(std::span<const std::byte> bytes, Evidence& evidence)
        {
            BCRYPT_HASH_HANDLE hash = nullptr;

            if(BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash, nullptr, 0, nullptr, 0, 0) < 0)
            {
                return {Status::IdentityFailure, "Cannot create cooked payload SHA-256 hash."};
            }

            size_t offset = 0;
            bool success = true;

            while(offset < bytes.size() && success)
            {
                const auto count = static_cast<ULONG>((std::min)(bytes.size() - offset, size_t(1024 * 1024)));
                success = BCryptHashData(hash, const_cast<PUCHAR>(reinterpret_cast<const UCHAR*>(bytes.data() + offset)), count, 0) >= 0;
                offset += count;
            }

            success = success && BCryptFinishHash(hash, evidence.payloadSHA256.data(),
                static_cast<ULONG>(evidence.payloadSHA256.size()), 0) >= 0;
            BCryptDestroyHash(hash);

            if(!success)
            {
                return {Status::IdentityFailure, "Cannot hash cooked payload."};
            }

            evidence.payloadBytes = bytes.size();
            evidence.cookCompatibility = V1::CookCompatibility;
            evidence.formatVersion = V1::Version;
            return {};
        }
    }

    EncodeResult Encode(const ImportedMesh& geometry, const Policy& policy)
    {
        try
        {
            Header header;
            size_t total = 0;

            if(const auto result = PlanEncoding(geometry, policy, header, total); !result)
            {
                return {result.status, result.message};
            }

            if(const auto result = ValidateGeometry(geometry); !result)
            {
                return {result.status, result.message};
            }

            // Value-initialization covers every reserved field and alignment byte.
            std::vector<std::byte> payload(total, std::byte{0});
            WritePayload(payload, geometry, header);
            Evidence evidence;

            if(const auto result = Identify(payload, evidence); !result)
            {
                return {result.status, result.message};
            }

            return {Status::Success, {}, std::move(payload), evidence};
        }
        catch(const std::bad_alloc&)
        {
            return {Status::AllocationFailure, "Cooked mesh encoding allocation failed."};
        }
        catch(const std::length_error&)
        {
            return {Status::AdmissionLimit, "Cooked mesh encoding exceeds container capacity."};
        }
    }

    DecodeResult Decode(std::span<const std::byte> payload, const Policy& policy)
    {
        try
        {
            Header header;

            if(const auto result = ParseHeader(payload, policy, header); !result)
            {
                return {result.status, result.message};
            }

            if(const auto result = Admit(payload, header, policy, true); !result)
            {
                return {result.status, result.message};
            }

            auto geometry = std::make_shared<ImportedMesh>();
            geometry->metadata = ReadMetadata(payload, header);

            const size_t colorCount = header.vertexColors ? header.vertices : 0;

            if(!RetainedFits(geometry->metadata, header.vertices, header.indices, colorCount, policy))
            {
                return {Status::AdmissionLimit, "Decoded metadata exceeds the allocation budget."};
            }

            if(const auto result = ValidateMetadata(geometry->metadata, header); !result)
            {
                return {result.status, result.message};
            }

            geometry->vertices.resize(header.vertices);
            geometry->indices.resize(header.indices);
            geometry->vertexColors.resize(colorCount);

            if(!RetainedFits(geometry->metadata, geometry->vertices.capacity(), geometry->indices.capacity(),
                geometry->vertexColors.capacity(), policy))
            {
                return {Status::AdmissionLimit, "Decoded vector capacities exceed the allocation budget."};
            }

            geometry->boundsMin = header.boundsMin;
            geometry->boundsMax = header.boundsMax;
            const Reader reader(payload);

            if(const auto result = ReadWindParameters(payload, header, geometry->wind); !result)
            {
                return {result.status, result.message};
            }

            geometry->windStream.resize(header.windStream ? header.vertices : 0);
            ReadStreams(reader, header, *geometry);
            geometry->threadWindSpans.resize(static_cast<size_t>(header.windSpans) * (V1::WindSpanBytes / sizeof(float)));

            for(size_t i = 0; i < geometry->threadWindSpans.size(); ++i)
            {
                geometry->threadWindSpans[i] = reader.F32(header.windSpanOffset + i * sizeof(float));
            }

            if(const auto result = ReadLevels(reader, header, *geometry); !result)
            {
                return {result.status, result.message};
            }

            if(const auto result = ReadAdjacency(reader, header, geometry->displacementAdjacency); !result)
            {
                return {result.status, result.message};
            }

            if(const auto result = ValidateGeometry(*geometry); !result)
            {
                return {result.status, result.message};
            }

            Evidence evidence;

            if(const auto result = Identify(payload, evidence); !result)
            {
                return {result.status, result.message};
            }

            return {Status::Success, {}, std::move(geometry), evidence};
        }
        catch(const std::bad_alloc&)
        {
            return {Status::AllocationFailure, "Cooked mesh allocation failed."};
        }
        catch(const std::length_error&)
        {
            return {Status::AdmissionLimit, "Cooked mesh exceeds container capacity."};
        }
    }

    MetadataResult DecodeMetadata(std::span<const std::byte> payload, const Policy& policy)
    {
        try
        {
            Header header;

            if(const auto result = ParseHeader(payload, policy, header); !result)
            {
                return {result.status, result.message};
            }

            if(const auto result = Admit(payload, header, policy, false); !result)
            {
                return {result.status, result.message};
            }

            auto snapshot = std::make_shared<MetadataSnapshot>();
            snapshot->metadata = ReadMetadata(payload, header);

            if(!RetainedFits(snapshot->metadata, 0, 0, 0, policy))
            {
                return {Status::AdmissionLimit, "Decoded metadata capacities exceed the allocation budget."};
            }

            if(const auto result = ValidateMetadata(snapshot->metadata, header); !result)
            {
                return {result.status, result.message};
            }

            snapshot->boundsMin = header.boundsMin;
            snapshot->boundsMax = header.boundsMax;
            snapshot->vertexCount = header.vertices;
            snapshot->indexCount = header.indices;

            if(const auto result = Identify(payload, snapshot->evidence); !result)
            {
                return {result.status, result.message};
            }

            return {Status::Success, {}, std::move(snapshot)};
        }
        catch(const std::bad_alloc&)
        {
            return {Status::AllocationFailure, "Cooked metadata allocation failed."};
        }
        catch(const std::length_error&)
        {
            return {Status::AdmissionLimit, "Cooked metadata exceeds container capacity."};
        }
    }
}
