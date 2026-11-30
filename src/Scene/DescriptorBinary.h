#pragma once

#include "Ecs/ComponentDescriptor.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// ECS phase 9 (9g-1): the binary codec for descriptor-described component values, one section per component type. It is the
// component layer of the cooked level format (CookedLevel, F3/F4/F7) and knows nothing else of it: it reads and writes bytes and
// names its strings through a caller's string table.
//
// Section layout (little-endian; every column starts at a 16-byte boundary of the buffer; padding bytes are zero):
//   u32 key (string index), u32 descriptor version, u32 record count, u32 reserved (0)
//   schema: u32 field count, then per field: u32 persisted key (string index), u8 FieldType, u8 enum bytes, u16 reserved (0),
//           and for a Struct field its nested schema
//   [align 16] entity indices: u32 per record
//   [align 16] records: fixed size each, the schema's fields in order, packed:
//           Bool u8; UInt32 and Enum u32; Float f32; Float3, ColorRgb and FloatArray3 3 x f32; String and AssetReference u32
//           (string index); EntityRef 2 x u32 (level, id); Float3List, StringMap and Custom u32 offset + u32 count (Custom: bytes) into the side column;
//           Struct its nested fields inline
//   [align 16] u32 side byte count, u32 reserved (0), u64 reserved (0); side column: Float3List 3 x f32 per element,
//           StringMap 2 x u32 (key, value) per pair, Custom its codec's bytes zero-padded to a multiple of 4, in record order
//   [align 16]
//
// Reading maps the data's fields to the descriptor's by persisted key. A field the data lacks keeps the component's default; a
// field the descriptor does not know, a different type, an enum value the descriptor does not name, a non-finite float, a
// version newer than the descriptor, truncated or misaligned data all refuse the section (std::runtime_error). The descriptor's
// validators (nested structs first) run on every record.
//
// Determinism: the same values in the same order give the same bytes (the string table interns in first-use order, and every
// padding and reserved byte is zero).
namespace DescriptorBinary
{
    class ByteWriter
    {
    public:
        void U8(std::uint8_t value);
        void U16(std::uint16_t value);
        void U32(std::uint32_t value);
        void U64(std::uint64_t value);
        void F32(float value);
        // Zero bytes up to the next multiple of 16 of the buffer size.
        void Align16();
        void Append(std::span<const std::byte> bytes);
        // Overwrites four bytes at `offset` (a value known only after later writes).
        void PatchU32(std::size_t offset, std::uint32_t value);

        std::size_t Size() const noexcept { return m_bytes.size(); }
        const std::vector<std::byte>& Bytes() const noexcept { return m_bytes; }
        std::vector<std::byte> Take() noexcept { return std::move(m_bytes); }

    private:
        std::vector<std::byte> m_bytes;
    };

    class ByteReader
    {
    public:
        explicit ByteReader(std::span<const std::byte> bytes, std::size_t position = 0) noexcept
            : m_bytes(bytes), m_position(position)
        {
        }

        std::uint8_t U8();
        std::uint16_t U16();
        std::uint32_t U32();
        std::uint64_t U64();
        float F32();
        // Skips to the next multiple of 16 of the buffer offset; the skipped bytes must be zero.
        void Align16();
        // Refuses unless the position is a multiple of 16.
        void RequireAligned(std::string_view what) const;
        std::span<const std::byte> Take(std::size_t count);

        std::size_t Position() const noexcept { return m_position; }
        std::size_t Remaining() const noexcept { return m_bytes.size() - m_position; }

    private:
        void Need(std::size_t count) const;

        std::span<const std::byte> m_bytes;
        std::size_t m_position = 0;
    };

    // Writer side: each distinct string gets the next index, in first-use order.
    class StringTable
    {
    public:
        std::uint32_t Intern(std::string_view text);
        const std::vector<std::string>& Strings() const noexcept { return m_strings; }

    private:
        std::vector<std::string> m_strings;
        std::unordered_map<std::string, std::uint32_t> m_indices;
    };

    // Test-only alterations of a written section, so the reader's refusals and its tolerance of missing fields can be checked
    // without hand-built bytes. Empty: none. They apply to top-level fields only.
    struct WriteAlterations
    {
        // The field is left out of the schema and the records.
        std::string_view omitField;
        // A Float field of this key is appended to the schema and the records (0.0f).
        std::string_view unknownField;
        // The field's schema entry declares this type instead (the record bytes are unchanged).
        std::string_view retypeField;
        Ecs::FieldType retypeTo = Ecs::FieldType::Bool;
        // The Enum field's records carry 0xFFFFFFFF.
        std::string_view badEnumField;
    };

    // Writes one section: `values[index]` is the component (the descriptor's type) of the entity `entities[index]`.
    void WriteSection(ByteWriter& writer, StringTable& strings, const Ecs::ComponentDescriptor& descriptor,
        std::span<const std::uint32_t> entities, std::span<const void* const> values, const WriteAlterations& alterations = {});

    // Reads the key of the section at the reader's position (which must be 16-byte aligned) without consuming it (the caller
    // picks the descriptor).
    std::string_view PeekSectionKey(const ByteReader& reader, std::span<const std::string> strings);

    // Reads one section into components `emplace(entity)` creates (a default value of the descriptor's type, or null to refuse
    // the entity: an index the caller does not have). Returns the record count.
    std::size_t ReadSection(ByteReader& reader, std::span<const std::string> strings, const Ecs::ComponentDescriptor& descriptor,
        const std::function<void*(std::uint32_t entity)>& emplace);
}
