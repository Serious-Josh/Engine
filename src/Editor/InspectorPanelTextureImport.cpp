// M-13 Texture Import section of the Inspector: per-texture import settings (assets/TextureImportSettings.h) for one
// texture, or several Ctrl-clicked in the Asset Browser. Settings are edited, then written by Save (a re-encode costs
// CPU, so nothing applies while editing). Save re-publishes every material in the open scene that uses the textures
// through the saved-material-revision path, which prepares the textures again with the new settings and swaps them in.
#include "InspectorPanel.h"

#include "Project/ProjectPaths.h"
#include "assets/CookedSurface.h"
#include "assets/MaterialAssetSerializer.h"
#include "assets/ProjectAssetRegistry.h"
#include "assets/ProjectAssetResolver.h"
#include "Renderer/TextureCompression.h"
#include "imgui.h"
#include "stb_image.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <cstdio>
#include <iterator>

namespace
{
    constexpr std::array<const char*, CookedSurface::TextureSlotCount> SlotNames = {
        "Base colour", "Normal", "Roughness", "Metallic", "ARM", "AO", "Height", "Opacity", "Emission", "Subsurface",
        "Layers", "Specular", "Anisotropy"};

    constexpr std::array<TextureCompression, 6> CompressionChoices = {
        TextureCompression::Uncompressed, TextureCompression::BC1, TextureCompression::BC4, TextureCompression::BC5,
        TextureCompression::BC7, TextureCompression::R16};

    constexpr std::array<const char*, 6> CompressionHints = {
        "RGBA8, 4 bytes per texel",
        "RGB, 0.5 bytes per texel (base colour, ARM)",
        "One channel, 0.5 bytes per texel (roughness, metallic, AO, height)",
        "Two channels, 1 byte per texel (normal maps)",
        "RGB (RGBA for layer maps), 1 byte per texel, best quality (slower to encode)",
        "16-bit height, 2 bytes per texel: 65536 levels for displaced geometry and parallax (needs a 16-bit source\n"
        "image; height slots only, other slots use their automatic choice)"};

    constexpr std::array<unsigned, 7> MaxSizeChoices = {0, 8192, 4096, 2048, 1024, 512, 256};

    // Field indices for m_textureImportTouched.
    constexpr size_t CompressionField = 0;
    constexpr size_t SRGBField = 1;
    constexpr size_t MaxSizeField = 2;
    constexpr size_t MipmapsField = 3;
    constexpr size_t FlipGreenField = 4;

    constexpr size_t MaterialScanLimit = 4096;

    // The compression the Inspector shows: T3 keeps a texture Uncompressed until its first material slot assigns one.
    TextureCompression ShownCompression(const TextureImportSettings& settings)
    {
        return settings.compressionAssigned ? settings.compression : TextureCompression::Uncompressed;
    }

    const char* SRGBName(TextureSRGBMode mode)
    {
        switch(mode)
        {
        case TextureSRGBMode::On:
            return "On";
        case TextureSRGBMode::Off:
            return "Off";
        default:
            return "Auto (from the material slot)";
        }
    }

    std::string MaxSizeName(unsigned maxSize)
    {
        return maxSize == 0 ? std::string("Full size") : std::to_string(maxSize);
    }

    // GPU bytes of the texture after Max size and Mipmaps, as the loader prepares it. BC needs a top level whose sides
    // are multiples of 4; otherwise the loader falls back to RGBA8 and so does this estimate.
    std::uint64_t EstimateGPUBytes(unsigned width, unsigned height, TextureCompression compression, unsigned maxSize,
        bool mipmaps)
    {
        if(width == 0 || height == 0)
        {
            return 0;
        }

        while(maxSize != 0 && (std::max)(width, height) > maxSize && (width > 1 || height > 1))
        {
            width = (std::max)(1u, width / 2);
            height = (std::max)(1u, height / 2);
        }

        if(compression != TextureCompression::Uncompressed && compression != TextureCompression::R16 &&
           !TextureCompressionEncoder::CanCompress(width, height))
        {
            compression = TextureCompression::Uncompressed;
        }

        const bool eightByteBlocks = compression == TextureCompression::BC1 || compression == TextureCompression::BC4;
        std::uint64_t total = 0;

        while(true)
        {
            if(compression == TextureCompression::Uncompressed || compression == TextureCompression::R16)
            {
                total += std::uint64_t(width) * height * (compression == TextureCompression::R16 ? 2 : 4);
            }
            else
            {
                const std::uint64_t blocks = std::uint64_t((width + 3) / 4) * ((height + 3) / 4);
                total += blocks * (eightByteBlocks ? 8 : 16);
            }

            if(!mipmaps || (width == 1 && height == 1))
            {
                break;
            }

            width = (std::max)(1u, width / 2);
            height = (std::max)(1u, height / 2);
        }

        return total;
    }

    std::string FormatMiB(std::uint64_t bytes)
    {
        char text[32]{};
        std::snprintf(text, sizeof(text), "%.1f MiB", double(bytes) / (1024.0 * 1024.0));
        return text;
    }

    bool ReadFileBytes(const std::filesystem::path& path, std::string& bytes)
    {
        std::ifstream file(path, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        return !file.bad();
    }
}

void InspectorPanel::LoadTextureImportSelection(const std::vector<std::filesystem::path>& selection,
    const ProjectPaths& paths, const ProjectAssetRegistry& registry)
{
    m_textureImportTargets.clear();
    m_textureImportTouched = {};
    m_textureImportStatus.clear();
    m_textureImportSelection = selection;

    // Registration and source facts for each selected texture.
    for(const auto& path : selection)
    {
        const auto relative = path.lexically_relative(paths.GetRoot()).lexically_normal();

        for(const auto& record : registry.GetAssets(AssetType::Texture))
        {
            if(record.relativePath.lexically_normal() != relative)
            {
                continue;
            }

            const auto resolved = ProjectAssetResolver::Resolve(paths, registry, record.id);

            if(resolved.status != AssetAvailability::Available)
            {
                m_textureImportStatus = "Skipped " + relative.generic_string() + ": the file is missing or unreadable.";
                break;
            }

            TextureImportTarget target{record}; // AssetRecord has no default constructor (AssetID).
            target.path = resolved.resolvedPath;
            target.editable = TextureImport::IsCompressibleSource(target.path);

            if(target.editable && !TextureImport::Load(target.path, target.saved, &target.settingsError))
            {
                target.settingsError += " Saving replaces it.";
            }

            if(!stbi_info(target.path.string().c_str(), &target.sourceWidth, &target.sourceHeight, &target.sourceChannels))
            {
                target.sourceWidth = 0;
                target.sourceHeight = 0;
                target.sourceChannels = 0;
            }

            m_textureImportTargets.push_back(std::move(target));
            break;
        }
    }

    // Which material slots use the textures: explains the automatic choice and lists the materials a Save re-publishes.
    const auto materials = registry.GetAssets(AssetType::Material);

    if(materials.size() > MaterialScanLimit)
    {
        m_textureImportStatus = "More than " + std::to_string(MaterialScanLimit) +
            " materials: uses are not listed and Save does not refresh open materials.";
        return;
    }

    for(const auto& material : materials)
    {
        const auto resolved = ProjectAssetResolver::Resolve(paths, registry, material.id);
        MaterialAssetData data;

        if(resolved.status != AssetAvailability::Available ||
           !MaterialAssetSerializer::LoadFromFile(resolved.resolvedPath, data))
        {
            continue;
        }

        const auto references = CookedSurface::References(data);

        for(size_t slot = 0; slot < references.size(); ++slot)
        {
            const auto id = references[slot] ? AssetID::ParseReference(*references[slot]) : std::nullopt;

            if(!id)
            {
                continue;
            }

            for(auto& target : m_textureImportTargets)
            {
                if(target.record.id != *id)
                {
                    continue;
                }

                target.uses.push_back(material.relativePath.stem().string() + " (" + SlotNames[slot] + ")");

                if(std::find(target.usingMaterials.begin(), target.usingMaterials.end(), material.id) ==
                   target.usingMaterials.end())
                {
                    target.usingMaterials.push_back(material.id);
                }
            }
        }
    }
}

bool InspectorPanel::HasUnsavedTextureImport() const
{
    return std::find(m_textureImportTouched.begin(), m_textureImportTouched.end(), true) != m_textureImportTouched.end();
}

void InspectorPanel::RevertTextureImport()
{
    m_textureImportTouched = {};
    m_textureImportStatus = "Reverted to the saved settings.";
}

void InspectorPanel::DrawTextureImport(const ProjectPaths& paths, const ProjectAssetRegistry& registry,
    bool protectedAction)
{
    std::vector<TextureImportTarget*> editable;

    for(auto& target : m_textureImportTargets)
    {
        if(target.editable)
        {
            editable.push_back(&target);
        }
    }

    // Header: what is selected.
    if(m_textureImportTargets.size() == 1)
    {
        const auto& target = m_textureImportTargets.front();
        ImGui::TextWrapped("Texture: %s", target.record.relativePath.filename().string().c_str());
        ImGui::TextWrapped("Path: %s", target.record.relativePath.generic_string().c_str());

        if(target.sourceWidth > 0)
        {
            ImGui::Text("Source: %d x %d, %d channel%s", target.sourceWidth, target.sourceHeight, target.sourceChannels,
                target.sourceChannels == 1 ? "" : "s");
        }
    }
    else
    {
        ImGui::Text("%zu textures selected", m_textureImportTargets.size());
        ImGui::TextDisabled("Ctrl-click textures in the Asset Browser to add or remove them.");
    }

    ImGui::SeparatorText("Texture Import");

    if(editable.empty())
    {
        ImGui::TextWrapped("DDS and HDR textures load as authored; they have no import settings.");
        ImGui::TextWrapped("%s", m_textureImportStatus.c_str());
        return;
    }

    if(editable.size() != m_textureImportTargets.size())
    {
        ImGui::TextWrapped("%zu DDS/HDR textures in the selection load as authored and are left unchanged.",
            m_textureImportTargets.size() - editable.size());
    }

    for(const auto* target : editable)
    {
        if(!target->settingsError.empty())
        {
            ImGui::TextColored(ImVec4(1.0f, 0.65f, 0.3f, 1.0f), "%s", target->settingsError.c_str());
        }
    }

    // A field shows the shared saved value, "(mixed)" when the selection differs, or the pending edit once touched.
    const auto mixed = [&](auto value)
    {
        return std::any_of(editable.begin(), editable.end(), [&](const TextureImportTarget* target)
        {
            return value(target->saved) != value(editable.front()->saved);
        });
    };
    const auto& first = editable.front()->saved;

    if(!m_textureImportTouched[CompressionField])
    {
        m_textureImportEdit.compression = ShownCompression(first);
    }

    if(!m_textureImportTouched[SRGBField])
    {
        m_textureImportEdit.srgb = first.srgb;
    }

    if(!m_textureImportTouched[MaxSizeField])
    {
        m_textureImportEdit.maxSize = first.maxSize;
    }

    if(!m_textureImportTouched[MipmapsField])
    {
        m_textureImportEdit.mipmaps = first.mipmaps;
    }

    if(!m_textureImportTouched[FlipGreenField])
    {
        m_textureImportEdit.flipGreen = first.flipGreen;
    }

    const bool compressionMixed = !m_textureImportTouched[CompressionField] &&
        mixed([](const TextureImportSettings& settings) { return ShownCompression(settings); });
    const bool srgbMixed = !m_textureImportTouched[SRGBField] &&
        mixed([](const TextureImportSettings& settings) { return settings.srgb; });
    const bool maxSizeMixed = !m_textureImportTouched[MaxSizeField] &&
        mixed([](const TextureImportSettings& settings) { return settings.maxSize; });
    const bool mipmapsMixed = !m_textureImportTouched[MipmapsField] &&
        mixed([](const TextureImportSettings& settings) { return settings.mipmaps; });
    const bool flipGreenMixed = !m_textureImportTouched[FlipGreenField] &&
        mixed([](const TextureImportSettings& settings) { return settings.flipGreen; });

    ImGui::BeginDisabled(protectedAction);

    // Compression (T3, T6).
    const char* compressionPreview = compressionMixed ? "(mixed)" : TextureImport::Name(m_textureImportEdit.compression);

    if(ImGui::BeginCombo("Compression", compressionPreview))
    {
        for(size_t index = 0; index < CompressionChoices.size(); ++index)
        {
            const auto choice = CompressionChoices[index];

            if(ImGui::Selectable(TextureImport::Name(choice), !compressionMixed && choice == m_textureImportEdit.compression))
            {
                m_textureImportEdit.compression = choice;
                m_textureImportTouched[CompressionField] = true;
            }

            if(ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("%s", CompressionHints[index]);
            }
        }

        ImGui::EndCombo();
    }

    if(m_textureImportTargets.size() == 1 && !first.compressionAssigned && !m_textureImportTouched[CompressionField])
    {
        ImGui::TextDisabled("Chosen automatically the first time a material slot uses this texture.");
    }

    // sRGB.
    if(ImGui::BeginCombo("sRGB", srgbMixed ? "(mixed)" : SRGBName(m_textureImportEdit.srgb)))
    {
        for(auto mode : {TextureSRGBMode::Auto, TextureSRGBMode::On, TextureSRGBMode::Off})
        {
            if(ImGui::Selectable(SRGBName(mode), !srgbMixed && mode == m_textureImportEdit.srgb))
            {
                m_textureImportEdit.srgb = mode;
                m_textureImportTouched[SRGBField] = true;
            }
        }

        ImGui::EndCombo();
    }

    if(ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Applies to base colour and ARM slots. Normal and single-channel maps are always linear.");
    }

    // Max size.
    const std::string maxSizePreview = maxSizeMixed ? "(mixed)" : MaxSizeName(m_textureImportEdit.maxSize);

    if(ImGui::BeginCombo("Max size", maxSizePreview.c_str()))
    {
        for(const unsigned size : MaxSizeChoices)
        {
            if(ImGui::Selectable(MaxSizeName(size).c_str(), !maxSizeMixed && size == m_textureImportEdit.maxSize))
            {
                m_textureImportEdit.maxSize = size;
                m_textureImportTouched[MaxSizeField] = true;
            }
        }

        ImGui::EndCombo();
    }

    // Mipmaps and Flip green. A mixed checkbox shows ImGui's mixed-value mark until it is clicked.
    const auto checkbox = [&](const char* label, bool& value, bool isMixed, size_t field, const char* tooltip)
    {
        if(isMixed)
        {
            ImGui::PushItemFlag(ImGuiItemFlags_MixedValue, true);
        }

        if(ImGui::Checkbox(label, &value))
        {
            m_textureImportTouched[field] = true;
        }

        if(isMixed)
        {
            ImGui::PopItemFlag();
        }

        if(ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("%s", tooltip);
        }
    };
    checkbox("Mipmaps", m_textureImportEdit.mipmaps, mipmapsMixed, MipmapsField,
        "Off keeps only the top level; use for UI-like textures seen at one size.");
    checkbox("Flip green", m_textureImportEdit.flipGreen, flipGreenMixed, FlipGreenField,
        "For OpenGL-convention normal maps (for example Poly Haven _nor_gl).");

    ImGui::EndDisabled();

    // GPU memory now and after Save, summed over the selection.
    std::uint64_t savedBytes = 0;
    std::uint64_t pendingBytes = 0;
    bool pendingFallsBack = false;

    for(const auto* target : editable)
    {
        const auto& saved = target->saved;
        const auto width = static_cast<unsigned>((std::max)(0, target->sourceWidth));
        const auto height = static_cast<unsigned>((std::max)(0, target->sourceHeight));
        const auto pendingCompression = m_textureImportTouched[CompressionField] ?
            m_textureImportEdit.compression : ShownCompression(saved);
        const auto pendingMaxSize = m_textureImportTouched[MaxSizeField] ? m_textureImportEdit.maxSize : saved.maxSize;
        const bool pendingMipmaps = m_textureImportTouched[MipmapsField] ? m_textureImportEdit.mipmaps : saved.mipmaps;
        savedBytes += EstimateGPUBytes(width, height, ShownCompression(saved), saved.maxSize, saved.mipmaps);
        pendingBytes += EstimateGPUBytes(width, height, pendingCompression, pendingMaxSize, pendingMipmaps);
        pendingFallsBack = pendingFallsBack || (pendingCompression != TextureCompression::Uncompressed &&
            pendingCompression != TextureCompression::R16 && !TextureCompressionEncoder::CanCompress(width, height));
    }

    if(HasUnsavedTextureImport())
    {
        ImGui::Text("GPU memory: %s now, %s after Save", FormatMiB(savedBytes).c_str(), FormatMiB(pendingBytes).c_str());
    }
    else
    {
        ImGui::Text("GPU memory: %s", FormatMiB(savedBytes).c_str());
    }

    if(pendingFallsBack)
    {
        ImGui::TextWrapped("Sizes that are not a multiple of 4 load uncompressed.");
    }

    // Uses.
    if(m_textureImportTargets.size() == 1)
    {
        const auto& uses = m_textureImportTargets.front().uses;

        if(uses.empty())
        {
            ImGui::TextDisabled("Not used by any material.");
        }
        else if(ImGui::TreeNodeEx("Used by", ImGuiTreeNodeFlags_DefaultOpen, "Used by %zu material slot%s", uses.size(),
            uses.size() == 1 ? "" : "s"))
        {
            for(const auto& use : uses)
            {
                ImGui::BulletText("%s", use.c_str());
            }

            ImGui::TreePop();
        }
    }

    // Save and Revert.
    ImGui::BeginDisabled(protectedAction || !HasUnsavedTextureImport());

    if(ImGui::Button("Save"))
    {
        SaveTextureImport(paths, registry);
    }

    ImGui::SameLine();

    if(ImGui::Button("Revert"))
    {
        RevertTextureImport();
    }

    ImGui::EndDisabled();

    if(HasUnsavedTextureImport())
    {
        ImGui::TextDisabled("Unsaved changes are discarded when the selection changes.");
    }

    if(!m_textureImportStatus.empty())
    {
        ImGui::TextWrapped("%s", m_textureImportStatus.c_str());
    }
}

bool InspectorPanel::SaveTextureImport(const ProjectPaths& paths, const ProjectAssetRegistry& registry)
{
    std::vector<AssetID> materials;
    size_t saved = 0;
    std::string failures;

    for(auto& target : m_textureImportTargets)
    {
        if(!target.editable)
        {
            continue;
        }

        TextureImportSettings settings = target.saved;

        if(m_textureImportTouched[CompressionField])
        {
            settings.compression = m_textureImportEdit.compression;
            settings.compressionAssigned = true; // An Inspector choice is never replaced by the automatic one.
        }

        if(m_textureImportTouched[SRGBField])
        {
            settings.srgb = m_textureImportEdit.srgb;
        }

        if(m_textureImportTouched[MaxSizeField])
        {
            settings.maxSize = m_textureImportEdit.maxSize;
        }

        if(m_textureImportTouched[MipmapsField])
        {
            settings.mipmaps = m_textureImportEdit.mipmaps;
        }

        if(m_textureImportTouched[FlipGreenField])
        {
            settings.flipGreen = m_textureImportEdit.flipGreen;
        }

        std::string error;

        if(!TextureImport::Save(target.path, settings, &error))
        {
            failures += "\n" + error;
            continue;
        }

        ++saved;

        for(const auto& material : target.usingMaterials)
        {
            if(std::find(materials.begin(), materials.end(), material) == materials.end())
            {
                materials.push_back(material);
            }
        }
    }

    // Swap-in: re-publish each material that uses a saved texture. The texture's import key is part of its source
    // evidence, so the revision prepares it again with the new settings instead of reusing the live texture.
    std::error_code rootError;
    const auto root = std::filesystem::canonical(paths.GetRoot(), rootError);
    size_t refreshed = 0;

    for(const auto& id : materials)
    {
        const auto* record = registry.Find(id);
        const auto resolved = record ? ProjectAssetResolver::Resolve(paths, registry, id) : AssetResolution{};
        std::string bytes;

        if(rootError || !record || resolved.status != AssetAvailability::Available ||
           !ReadFileBytes(resolved.resolvedPath, bytes))
        {
            continue;
        }

        ++m_saveSequence;
        CoalesceMaterialSavedRevision(m_savedMaterialRevisions,
            MaterialSavedRevision{root, id, record->relativePath, std::move(bytes), m_saveSequence});
        ++refreshed;
    }

    const auto selection = m_textureImportSelection;
    LoadTextureImportSelection(selection, paths, registry);
    m_textureImportStatus = "Saved import settings for " + std::to_string(saved) + " texture" + (saved == 1 ? "" : "s") +
        (refreshed ? "; refreshing " + std::to_string(refreshed) + " material" + (refreshed == 1 ? "" : "s") + "." : ".") +
        failures;
    return failures.empty();
}

InspectorPanel::HeightPrecision InspectorPanel::QueryHeightPrecision(const std::string& reference, const ProjectPaths& paths,
    const ProjectAssetRegistry& registry)
{
    if(m_heightPrecision.reference == reference && m_heightPrecision.generation == m_heightPrecisionGeneration)
    {
        return m_heightPrecision;
    }

    HeightPrecision precision;
    precision.reference = reference;
    precision.generation = m_heightPrecisionGeneration;
    const auto id = AssetID::ParseReference(reference);
    const auto resolved = id ? ProjectAssetResolver::Resolve(paths, registry, *id) : AssetResolution{};

    if(resolved.status == AssetAvailability::Available && TextureImport::IsCompressibleSource(resolved.resolvedPath))
    {
        TextureImportSettings settings;
        precision.known = TextureImport::Load(resolved.resolvedPath, settings);
        precision.path = resolved.resolvedPath;
        precision.sixteenBit = settings.compressionAssigned && settings.compression == TextureCompression::R16;
        precision.sixteenBitSource = stbi_is_16_bit(resolved.resolvedPath.string().c_str()) != 0;
    }

    m_heightPrecision = precision;
    return precision;
}

bool InspectorPanel::SwitchHeightTo16Bit(const std::filesystem::path& texture, const ProjectPaths& paths,
    const ProjectAssetRegistry& registry)
{
    // Through the Texture Import save, which re-publishes every material using the texture; the selection comes back after.
    const auto previous = m_textureImportSelection;
    LoadTextureImportSelection({texture}, paths, registry);
    m_textureImportEdit.compression = TextureCompression::R16;
    m_textureImportTouched = {};
    m_textureImportTouched[CompressionField] = true;
    const bool saved = !m_textureImportTargets.empty() && SaveTextureImport(paths, registry);
    const std::string status = m_textureImportStatus;
    LoadTextureImportSelection(previous, paths, registry);
    m_textureImportStatus = status;
    ++m_heightPrecisionGeneration;
    return saved;
}
