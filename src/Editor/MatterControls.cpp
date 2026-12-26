#include "Editor/Editor.h"
#include "Editor/InspectorLayout.h"

#include "DemoContent/FileBackedDemoScene.h"
#include "Editor/AssetPicker.h"
#include "Editor/SliderInput.h"
#include "Editor/ViewportLineClip.h"
#include "Scene/FileSceneRuntime.h"
#include "assets/ProjectAssetRegistry.h"
#include "imgui.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <unordered_map>

// Matter MP0 (build/matter/Matter_Design_MP0_Extract.md §12): the Matter Volume and Matter Emitter Inspector sections, the
// particle counters, and the volume boxes in the viewport.

namespace
{
    // The share of a volume's cap past which its counter turns to a warning.
    constexpr float CapWarningShare = 0.8f;

    const char* const EdgeLabels[] = {"Kill", "Collide", "Fold", "Wrap"};
    const char* const TierLabels[] = {"Auto", "Full", "Reduced", "Minimal"};
    // MP6: MatterPrecipitation's values.
    const char* const PrecipitationLabels[] = {"Weather Field", "Rain", "Snow"};
    const char* const ShapeLabels[] = {"Point", "Box", "Sphere"};

    // A combo of the project's substances (and None); true when the choice changed.
    bool SubstanceCombo(const char* label, const ProjectAssetRegistry& registry, std::string& reference)
    {
        static std::unordered_map<ImGuiID, AssetPicker> pickers;
        std::string current = "None";
        const auto id = reference.empty() ? std::nullopt : AssetID::ParseReference(reference);
        const AssetRecord* record = id ? registry.Find(*id) : nullptr;

        if(record && record->type == AssetType::Substance)
        {
            current = (record->missing ? "Missing: " : "") + record->relativePath.stem().string();
        }
        else if(!reference.empty())
        {
            current = "Unavailable reference";
        }

        bool changed = false;
        AssetPicker& picker = pickers[ImGui::GetID(label)];
        ImGui::SetNextWindowSizeConstraints(ImVec2(360.0f, 0.0f), ImVec2(FLT_MAX, FLT_MAX));

        if(InspectorLayout::BeginCombo(label, current.c_str(), ImGuiComboFlags_HeightLargest))
        {
            if(ImGui::IsWindowAppearing())
            {
                picker.Reset();
            }

            if(ImGui::Selectable("None", reference.empty()))
            {
                changed = !reference.empty();
                reference.clear();
            }

            AssetPicker::Options options;
            options.type = AssetType::Substance;
            options.current = reference;
            options.listHeight = 300.0f;

            if(const auto picked = picker.Draw("Substances", registry, options))
            {
                const std::string pickedReference = picked->id.ToReference();
                changed = reference != pickedReference;
                reference = pickedReference;
                ImGui::CloseCurrentPopup();
            }

            ImGui::EndCombo();
        }

        if(record && ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("%s%s", record->missing ? "Missing: " : "", record->relativePath.generic_string().c_str());
        }

        return changed;
    }

    bool EnumCombo(const char* label, std::uint32_t& value, std::span<const char* const> labels)
    {
        int index = static_cast<int>((std::min)(value, static_cast<std::uint32_t>(labels.size() - 1)));

        if(InspectorLayout::Combo(label, &index, labels.data(), static_cast<int>(labels.size())))
        {
            value = static_cast<std::uint32_t>(index);
            return true;
        }

        return false;
    }

    bool DragUInt(const char* label, std::uint32_t& value, std::uint32_t minimum, std::uint32_t maximum, float speed = 16.0f)
    {
        int shown = static_cast<int>((std::min)(value, static_cast<std::uint32_t>(INT32_MAX)));

        if(InspectorLayout::DragInt(label, &shown, speed, static_cast<int>(minimum), static_cast<int>(maximum), "%d", ImGuiSliderFlags_AlwaysClamp))
        {
            value = static_cast<std::uint32_t>(std::clamp(shown, static_cast<int>(minimum), static_cast<int>(maximum)));
            return true;
        }

        return false;
    }

    // A particle counter: live / cap, a warning color past 80 %.
    void DrawCounter(const char* label, std::uint32_t live, std::uint32_t capacity)
    {
        const float share = capacity > 0 ? static_cast<float>(live) / static_cast<float>(capacity) : 0.0f;
        const bool warning = share >= CapWarningShare;

        if(warning)
        {
            ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ImVec4(0.95f, 0.55f, 0.15f, 1.0f));
        }

        char overlay[96];
        std::snprintf(overlay, sizeof(overlay), "%u / %u%s", live, capacity, warning ? "  (near the cap)" : "");
        ImGui::ProgressBar(std::clamp(share, 0.0f, 1.0f), ImVec2(-FLT_MIN, 0.0f), overlay);

        if(warning)
        {
            ImGui::PopStyleColor();
        }

        ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
        InspectorLayout::TextUnformatted(label);
    }

    // MP6 (design 12.3): every Matter budget against its cap (all volumes, the last frame read back), each warning past 80 %.
    void DrawMatterBudgets(const MatterStatistics& statistics)
    {
        if(!InspectorLayout::TreeNode("Budgets (all volumes)"))
        {
            return;
        }

        DrawCounter("Pool", statistics.live, statistics.capacity);
        ImGui::SetItemTooltip("Live particles of every volume against the shared pool (volumes reserve %u of it).", statistics.reserved);
        DrawCounter("Volumes", statistics.activeVolumes, MatterGpu::MaximumVolumes);
        DrawCounter("Emitter slots", statistics.emitterSlots, MatterGpu::MaximumEmitters);
        ImGui::SetItemTooltip("Emitters, and each volume's companion emitters (glints, unfolds, mist drops, weather, restores).");
        DrawCounter("Spawns", statistics.spawnThreads, MatterGpu::MaximumSpawnsPerFrame);
        ImGui::SetItemTooltip("Particles asked for in the last simulated frame (a frame spawns at most 65,536).");

        // MP6 feedback 3: spawns refused last frame (an emitter or volume at its cap, or a full volume range).
        std::uint32_t refused = 0;

        for(const MatterVolumeStatistics& volume : statistics.volumes)
        {
            refused += volume.dropped;
        }

        if(refused > 0)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.55f, 0.15f, 1.0f));
            InspectorLayout::Text("Refused spawns: %u last frame", refused);
            ImGui::PopStyleColor();
            ImGui::SetItemTooltip("New particles refused because an emitter or a volume was at its cap. The volume's counters show "
                "where. Raise that Cap, or tick \"Evict oldest at cap\" on the emitter so it keeps emitting.");
        }
        else
        {
            InspectorLayout::TextDisabled("Refused spawns: none last frame");
        }
        DrawCounter("Hero rays", statistics.rays, MatterGpu::RayBudget);
        DrawCounter("Sun shadow rays", statistics.sunShadows, MatterGpu::SunShadowBudget);

        if(statistics.emberLights > 0)
        {
            DrawCounter("Ember clusters", statistics.emberClusters, MatterGpu::Ember::ClusterSlots);
            DrawCounter("Ember lights", statistics.emberSelected, statistics.emberLights);
        }

        if(statistics.audioLive)
        {
            DrawCounter("Audio cells", statistics.audioEntries, MatterGpu::Audio::Entries);
            DrawCounter("Audio heroes", statistics.audioHeroes, MatterGpu::Audio::Heroes);
        }

        if(statistics.weatherKind != 0)
        {
            DrawCounter(statistics.weatherKind == 2 ? "Snow flakes" : "Rain drops", statistics.weatherLive, statistics.weatherTarget);
            ImGui::SetItemTooltip("The weather volume's particles against the count its rate aims for (%.1f mm/h; a drop near the camera "
                "stands for %.0f real ones).", statistics.weatherMmPerHour, statistics.weatherRealPerDrop);
        }

        InspectorLayout::TextDisabled("GPU memory %.1f MiB; %u dispatches last frame.", static_cast<double>(statistics.gpuBytes) /
            (1024.0 * 1024.0), statistics.dispatchesLastFrame);
        ImGui::TreePop();
    }

    Vector3 TransformPoint(const Matrix4& model, float x, float y, float z)
    {
        return {model.m[0][0] * x + model.m[0][1] * y + model.m[0][2] * z + model.m[0][3],
            model.m[1][0] * x + model.m[1][1] * y + model.m[1][2] * z + model.m[1][3],
            model.m[2][0] * x + model.m[2][1] * y + model.m[2][2] * z + model.m[2][3]};
    }

    void DrawUnitBox(ImDrawList& draw, const Matrix4& viewProjection, const Matrix4& model, ImVec2 origin, ImVec2 size, ImU32 color,
        float thickness)
    {
        const ViewportLineClip::ScreenPoint screenOrigin{origin.x, origin.y};
        const ViewportLineClip::ScreenPoint screenSize{size.x, size.y};
        std::array<Vector3, 8> corners;

        for(std::size_t index = 0; index < corners.size(); ++index)
        {
            corners[index] = TransformPoint(model, (index & 1) ? 0.5f : -0.5f, (index & 2) ? 0.5f : -0.5f, (index & 4) ? 0.5f : -0.5f);
        }

        for(std::size_t index = 0; index < corners.size(); ++index)
        {
            for(const std::size_t bit : {std::size_t{1}, std::size_t{2}, std::size_t{4}})
            {
                if((index & bit) == 0)
                {
                    if(const auto segment = ViewportLineClip::Project(viewProjection, corners[index], corners[index | bit], screenOrigin,
                        screenSize))
                    {
                        draw.AddLine(ImVec2(segment->start[0], segment->start[1]), ImVec2(segment->end[0], segment->end[1]), color, thickness);
                    }
                }
            }
        }
    }
}

bool Editor::CommitObjectMatter(IDemoScene& scene, const SceneObjectMetadata& selection, const SceneEcs::ComponentValue& before,
    const SceneEcs::ComponentValue& after)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);

    if(IsSceneEditingLocked() || !owner || !m_historySession || !RenameSessionMatches(scene, *m_historySession) ||
        HasPendingSceneHistoryOperation() || m_sceneOperationPending || HasBlockingObjectCreation())
    {
        m_matterEditStatus = "Matter authoring requires a stopped scene without pending edits.";
        return false;
    }

    if(before == after)
    {
        return true;
    }

    try
    {
        auto command = MakeComponentChange({{selection.objectID, before, after}});
        const size_t bytes = ComponentChangePayloadBytes(*command);
        SceneHistoryEntry entry{std::move(command), m_historyEpoch, bytes};
        // Reserve before mutation; appending the accepted command is noexcept.
        m_sceneHistory.reserve(kSceneHistoryCapacity);

        if(!owner->SetObjectMatter(selection, before, after, &m_matterEditStatus))
        {
            return false;
        }

        AppendSceneHistoryEntry(std::move(entry));
        m_matterEditStatus.clear();
        return true;
    }
    catch(const std::exception& exception)
    {
        m_matterEditStatus = exception.what();
        return false;
    }
}

void Editor::SetMatterStatus(const MatterStatistics& statistics, std::vector<std::string> orphanEmitters)
{
    m_matterStatistics = statistics;
    m_matterOrphanEmitters = std::move(orphanEmitters);
}

bool Editor::DrawSubstanceCombo(const char* label, const ProjectAssetRegistry& registry, std::string& reference)
{
    return SubstanceCombo(label, registry, reference);
}

void Editor::DrawObjectMatterControls(IDemoScene& scene, const ProjectAssetRegistry& registry)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);
    SceneObjectMetadata selection;
    SceneObjectDocument object;

    if(!owner || !InspectSelection(*owner, selection, object) || (!object.matterVolume && !object.matterEmitter && !object.matterSurface))
    {
        m_matterVolumeDraft.reset();
        m_matterEmitterDraft.reset();
        m_matterSurfaceDraft.reset();
        return;
    }

    if(m_matterDraftObject != selection.objectID)
    {
        m_matterVolumeDraft.reset();
        m_matterEmitterDraft.reset();
        m_matterSurfaceDraft.reset();
        m_matterDraftObject = selection.objectID;
        m_matterEditStatus.clear();
    }

    const bool blocked = !ResolveComponentEditTarget(scene, selection);
    const std::uint64_t key = MatterObjectKey(selection.objectID);
    ImGui::PushID("Matter");
    ImGui::PushID(selection.objectID.c_str());

    if(object.matterVolume)
    {
        // Each panel has its own ID scope: both have a "Cap", and a shared ID dragged both.
        ImGui::PushID("Volume");
        const MatterVolumeComponent& current = *object.matterVolume;
        MatterVolumeComponent edited = m_matterVolumeDraft.value_or(current);
        bool changed = false;
        bool finished = false;
        const auto add = [&](bool itemChanged)
        {
            changed |= itemChanged;
            finished |= ImGui::IsItemDeactivatedAfterEdit();
        };
        const auto addInstant = [&](bool itemChanged)
        {
            changed |= itemChanged;
            finished |= itemChanged;
        };

        ImGui::Separator();
        InspectorLayout::TextUnformatted("Matter Volume");
        ImGui::SameLine();
        ImGui::BeginDisabled(blocked);
        const bool remove = InspectorLayout::SmallButton("Remove##Volume");
        addInstant(InspectorLayout::Checkbox("Enabled##Volume", &edited.enabled));
        std::uint32_t edge = static_cast<std::uint32_t>(edited.edge);

        if(EnumCombo("Edge", edge, EdgeLabels))
        {
            edited.edge = static_cast<MatterEdge>(edge);
            addInstant(true);
        }

        ImGui::SetItemTooltip("What a particle leaving the box does: dies, bounces off the box's faces, folds into AIR's mist (its mass "
            "carries on as fog; substances without a fold density die), or comes back in on the opposite face.\nIn a Fold volume, "
            "particles evicted at the cap fold too.");
        add(DragUInt("Cap", edited.capacity, MatterVolumeComponent::MinimumCapacity, MatterVolumeComponent::MaximumCapacity));
        ImGui::SetItemTooltip("The most particles this volume holds: its share of the project's particle pool (Project Settings, "
            "Matter; a cap larger than the pool holds the whole pool). Past it, the least important particles make room for new ones.");
        add(SliderInput::SliderFloat("Importance bias", &edited.importanceBias, -MatterVolumeComponent::MaximumImportanceBias,
            MatterVolumeComponent::MaximumImportanceBias, "%.2f"));
        ImGui::SetItemTooltip("Raises (or lowers) this volume's particles in the importance order eviction uses (powers of two).");
        std::uint32_t tier = static_cast<std::uint32_t>(edited.tier);

        if(EnumCombo("Tier", tier, TierLabels))
        {
            edited.tier = static_cast<MatterTier>(tier);
            addInstant(true);
        }

        ImGui::SetItemTooltip("The simulation tier for this volume (Auto follows the project; MP0 simulates every tier the same).");
        addInstant(InspectorLayout::Checkbox("AIR coupling", &edited.airCoupling));
        ImGui::SetItemTooltip("Particles take AIR's wind and temperature inside its window (else the ambient wind).");
        addInstant(InspectorLayout::Checkbox("Half resolution (soft)", &edited.halfResolution));
        ImGui::SetItemTooltip("Draw this volume's particles at half the render resolution, composited with a depth-aware upsample: "
            "cheaper for large soft volumes (smoke, dust, steam). Soft volumes write no motion vectors.");
        // MP3 (design 8.2): mist near the camera beads into particles of a substance, taking their mass from the mist.
        addInstant(InspectorLayout::Checkbox("Unfold mist", &edited.unfold));
        ImGui::SetItemTooltip("Within 10 m of the camera, AIR mist denser than the threshold beads into a few particles of the unfold "
            "substance (a steam plume beads), and their mass leaves the mist. Full tier only; at most 1,024 tries a frame.");

        if(edited.unfold)
        {
            addInstant(SubstanceCombo("Unfold substance", registry, edited.unfoldSubstance));
            ImGui::SetItemTooltip("The substance the mist beads into (it needs a fold density: water, dust, soot).");
            add(InspectorLayout::DragFloat("Unfold threshold", &edited.unfoldThreshold, 0.01f, 0.0f,
                MatterVolumeComponent::MaximumUnfoldThreshold, "%.2f", ImGuiSliderFlags_AlwaysClamp));
            ImGui::SetItemTooltip("The AIR mist density above which mist beads; more beads the further above it.");
        }

        // MP4 (MD17, MD21): the box's mist settles as dust and condenses on colder surfaces (beading into drops).
        addInstant(InspectorLayout::Checkbox("Mist settles and condenses", &edited.mistDeposit));
        ImGui::SetItemTooltip("In Play, AIR mist in this box leaves it as a deposit of the substance below: a dry one (dust, soot, ash) "
            "settles onto floors; a liquid one (water) condenses where the mist is warmer than a surface (a Matter Surface sets one's "
            "temperature), and wet sloped surfaces drip drops. The mass leaves the mist. At most 4,096 cells a frame.");

        if(edited.mistDeposit)
        {
            addInstant(SubstanceCombo("Mist substance", registry, edited.mistDepositSubstance));
            ImGui::SetItemTooltip("What this box's mist is (water for steam, dust for a dusty room); it needs a fold density.");
        }

        addInstant(InspectorLayout::Checkbox("Weather volume", &edited.weather));
        ImGui::SetItemTooltip("This volume rains or snows: it follows the camera (48 x 24 x 48 m around it; its own box and edge are not "
            "used) and spawns the precipitation at its roof, where the sky is open. One a World. Without one, a weather volume is made "
            "while the Weather Field precipitates at the camera.");

        if(edited.weather)
        {
            std::uint32_t precipitation = static_cast<std::uint32_t>(edited.weatherPrecipitation);

            if(EnumCombo("Precipitation", precipitation, PrecipitationLabels))
            {
                edited.weatherPrecipitation = static_cast<MatterPrecipitation>(precipitation);
                addInstant(true);
            }

            ImGui::SetItemTooltip("What falls: the Weather Field's rain or snow at the camera (none while it is off), or rain or snow "
                "at the rate below.");

            if(edited.weatherPrecipitation != MatterPrecipitation::Field)
            {
                add(InspectorLayout::DragFloat("Rate (mm/h)", &edited.weatherRate, 0.1f, 0.0f, MatterVolumeComponent::MaximumWeatherRate,
                    "%.1f", ImGuiSliderFlags_AlwaysClamp));
                ImGui::SetItemTooltip("Water reaching the ground an hour (snow as its melted water): 1 light, 4 moderate, 16 heavy, 50+ "
                    "a downpour.");
            }
        }

        addInstant(InspectorLayout::Checkbox("Save particles", &edited.save));
        ImGui::SetItemTooltip("Saved games keep this volume's live particles (off: Session, they start over when a game loads). "
            "Deposits on surfaces are kept by the accumulation either way.");
        ImGui::EndDisabled();
        // MP6 (design 12.3): Matter runs in Edit mode too; this pauses every volume's clock.
        InspectorLayout::Checkbox("Pause Matter", &m_matterPaused);
        ImGui::SetItemTooltip("Stops every Matter volume's clock (Edit mode and Play): particles hold where they are and nothing spawns.");

        // The counters (the renderer's, two frames late).
        const auto found = std::find_if(m_matterStatistics.volumes.begin(), m_matterStatistics.volumes.end(),
            [key](const MatterVolumeStatistics& volume) { return volume.key == key; });

        if(!current.enabled)
        {
            InspectorLayout::TextDisabled("Disabled: no particles.");
        }
        else if(found != m_matterStatistics.volumes.end())
        {
            DrawCounter("Live", found->live, found->capacity > 0 ? found->capacity : current.capacity);
            InspectorLayout::TextDisabled("Spawned %u, died %u, evicted %u, dropped %u (last frame)", found->spawned, found->killed, found->evicted,
                found->dropped);
            // MP1: the tier it ran at and this frame's physics events.
            constexpr const char* tierNames[4] = {"Full", "Half", "Coast", "Frozen"};
            InspectorLayout::TextDisabled("Tier %s; collided %u, resting %u, rays %u, splashes %u", tierNames[(std::min)(found->tier, 3u)],
                found->collided, found->resting, found->rays, found->splashes);
            InspectorLayout::TextDisabled("Phase changes %u, burned %u, evaporated %.3f mg", found->phaseChanges, found->burned,
                static_cast<double>(found->evaporatedNanograms) * 1.0e-6);
            // MP3: mass exchanged with AIR's mist, and the particles pushing the air.
            InspectorLayout::TextDisabled("Folded %u, unfolded %u, two-way %u", found->folded, found->unfolded, found->coupled);
            // MP4: the scene's surface writes (deposits, marks, lifts, mist deposits), a frame or two late.
            const MatterSurfaceCounters& surfaces = m_matterStatistics.surfaces;

            if(!m_matterStatistics.surfacesLive)
            {
                InspectorLayout::TextDisabled("Surfaces: in Play only.");
                ImGui::SetItemTooltip("Deposits, marks, lifting, condensation and drips change surfaces only while the game runs (Play "
                    "or a packaged game); the scene's saved accumulation is never changed.");
            }
            else
            {
                InspectorLayout::TextDisabled("Surfaces: deposits %u, marks %u, lifted %u, settled %u, condensed %u, drips %u...",
                    surfaces.deposits, surfaces.marks, surfaces.lifted, surfaces.settled, surfaces.condensed, surfaces.beads);
                ImGui::SetItemTooltip("All volumes, last frame read back: voxels given a deposit %u (dropped %u), impact marks %u "
                    "(skipped %u), surface points lifted %u, mist settled %u and condensed %u, drips %u, canvas dabs %u.\nRecords %u "
                    "(dropped %u). Canvas tiles Matter owns: %u of 64; dabs sent to the volume instead: %llu.", surfaces.deposits,
                    surfaces.depositsDropped, surfaces.marks, surfaces.marksSkipped, surfaces.lifted, surfaces.settled, surfaces.condensed,
                    surfaces.beads, surfaces.canvasDabs, surfaces.records, surfaces.recordsDropped, surfaces.canvasTilesOwned,
                    static_cast<unsigned long long>(surfaces.canvasToVolume));
            }

            // MP5 (MD9): the glowing particles' lights in the scene light table; (MD12) their impact sounds in a game session.
            if(m_matterStatistics.emberLights > 0)
            {
                InspectorLayout::TextDisabled("Ember lights: %u of %u, clusters %u...", m_matterStatistics.emberSelected,
                    m_matterStatistics.emberLights, m_matterStatistics.emberClusters);
                ImGui::SetItemTooltip("All volumes, last frame read back: glowing particles grouped into %u clusters of 1 m (particles "
                    "dropped from a full table: %u); the brightest %u light the scene as sphere lights (the scene light table reserves "
                    "%u; ENGINE_MATTER_EMBER_LIGHTS sets how many, 0 turns them off).", m_matterStatistics.emberClusters,
                    m_matterStatistics.emberDropped, m_matterStatistics.emberSelected, m_matterStatistics.emberLights);
            }

            if(m_matterStatistics.audioLive)
            {
                InspectorLayout::TextDisabled("Impact audio: %u impacts, %u cells, %u heroes, %u loops...",
                    m_matterStatistics.audioImpacts, m_matterStatistics.audioEntries, m_matterStatistics.audioHeroes,
                    m_matterStatistics.audioLoops);
                ImGui::SetItemTooltip("All volumes, last frame read back: impacts summed into %u audio cells of 2 m around the camera "
                    "(dropped: %u), %u hard impacts listed for their own sound; %u looping sounds play.\nThe sounds are the project's "
                    "event:/Matter/Impacts/* and event:/Matter/Hero/* events (see the Matter README).",
                    m_matterStatistics.audioEntries, m_matterStatistics.audioDropped, m_matterStatistics.audioHeroes,
                    m_matterStatistics.audioLoops);
            }
        }
        else
        {
            InspectorLayout::TextDisabled(MatterSystem::EnabledByEnvironment() ? "No particles yet (not shown, or the pool is full)." :
                "Matter is off (ENGINE_MATTER=0).");
        }

        if(MatterSystem::EnabledByEnvironment() && m_matterStatistics.frames > 0)
        {
            DrawMatterBudgets(m_matterStatistics);
        }

        // MP3 (design 8.4): folds and unfolds go through AIR's mist; without it, folded mass is lost and nothing unfolds.
        if(current.enabled && (current.edge == MatterEdge::Fold || current.unfold) && MatterSystem::EnabledByEnvironment() &&
            m_matterStatistics.frames > 0 && !m_matterStatistics.airSources)
        {
            InspectorLayout::TextColored(ImVec4(1.0f, 0.7f, 0.2f, 1.0f), "AIR mist is off: folds are lost and nothing unfolds.");
            ImGui::SetItemTooltip("Fold and Unfold exchange mass with AIR's mist. Turn on AIR in this scene's settings, and make sure this "
                "volume is inside AIR's window.");
        }

        if(remove)
        {
            CommitObjectMatter(scene, selection, std::optional<MatterVolumeComponent>(current), std::optional<MatterVolumeComponent>());
            m_matterVolumeDraft.reset();
        }
        else
        {
            // A drag keeps its value in the draft while it moves; it is committed when the edit finishes, which is the frame the mouse
            // is released (the widget reports no change that frame), so commit a pending draft, not only a changed frame.
            if(changed)
            {
                m_matterVolumeDraft = edited;
            }

            if(finished && m_matterVolumeDraft && ValidateMatterVolume(*m_matterVolumeDraft, &m_matterEditStatus))
            {
                CommitObjectMatter(scene, selection, std::optional<MatterVolumeComponent>(current),
                    std::optional<MatterVolumeComponent>(*m_matterVolumeDraft));
                m_matterVolumeDraft.reset();
            }
        }

        ImGui::PopID();
    }

    if(object.matterEmitter)
    {
        ImGui::PushID("Emitter");
        const MatterEmitterComponent& current = *object.matterEmitter;
        MatterEmitterComponent edited = m_matterEmitterDraft.value_or(current);
        bool changed = false;
        bool finished = false;
        const auto add = [&](bool itemChanged)
        {
            changed |= itemChanged;
            finished |= ImGui::IsItemDeactivatedAfterEdit();
        };
        const auto addInstant = [&](bool itemChanged)
        {
            changed |= itemChanged;
            finished |= itemChanged;
        };

        ImGui::Separator();
        InspectorLayout::TextUnformatted("Matter Emitter");
        ImGui::SameLine();
        ImGui::BeginDisabled(blocked);
        const bool remove = InspectorLayout::SmallButton("Remove##Emitter");
        addInstant(InspectorLayout::Checkbox("Enabled##Emitter", &edited.enabled));
        addInstant(SubstanceCombo("Substance", registry, edited.substance));
        std::uint32_t shape = static_cast<std::uint32_t>(edited.shape);

        if(EnumCombo("Shape", shape, ShapeLabels))
        {
            edited.shape = static_cast<MatterEmitterShape>(shape);
            addInstant(true);
        }

        if(edited.shape == MatterEmitterShape::Box)
        {
            add(InspectorLayout::DragFloat3("Half extents (m)", &edited.halfExtents.x, 0.01f, 0.0f, MatterEmitterComponent::MaximumExtent, "%.3f",
                ImGuiSliderFlags_AlwaysClamp));
        }
        else if(edited.shape == MatterEmitterShape::Sphere)
        {
            add(InspectorLayout::DragFloat("Radius (m)", &edited.radius, 0.01f, 0.0f, MatterEmitterComponent::MaximumExtent, "%.3f",
                ImGuiSliderFlags_AlwaysClamp));
        }

        add(InspectorLayout::DragFloat("Rate (/s)", &edited.rate, 1.0f, 0.0f, MatterEmitterComponent::MaximumRate, "%.1f", ImGuiSliderFlags_AlwaysClamp));
        add(DragUInt("Burst", edited.burstCount, 0, MatterEmitterComponent::MaximumBurst, 1.0f));
        ImGui::SetItemTooltip("Particles emitted at once as the emitter starts, then every burst interval (0: once).");
        add(InspectorLayout::DragFloat("Burst interval (s)", &edited.burstInterval, 0.05f, 0.0f, 3600.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp));
        add(DragUInt("Cap", edited.capacity, 1, MatterVolumeComponent::MaximumCapacity));
        ImGui::SetItemTooltip("The most live particles from this emitter (its own; splash pieces of its drops do not count). Its "
            "volume's cap still limits it.");
        addInstant(InspectorLayout::Checkbox("Evict oldest at cap", &edited.evictOldestAtCap));
        ImGui::SetItemTooltip("At its cap the emitter ends its oldest particles to make room, so it keeps emitting. Off: new particles "
            "past the cap are refused until enough of its particles die (a stream can pause, then come back).");
        add(InspectorLayout::DragFloat("Spawn rate cap (/s)", &edited.rateCap, 10.0f, 0.0f, MatterEmitterComponent::MaximumRate, "%.0f",
            ImGuiSliderFlags_AlwaysClamp));
        add(InspectorLayout::DragFloat3("Direction", &edited.direction.x, 0.01f, -1.0f, 1.0f, "%.2f"));
        ImGui::SetItemTooltip("Object-local; normalized when used.");
        add(InspectorLayout::DragFloatRange2("Speed (m/s)", &edited.speedMinimum, &edited.speedMaximum, 0.02f, 0.0f, MatterEmitterComponent::MaximumSpeed,
            "%.2f", "%.2f", ImGuiSliderFlags_AlwaysClamp));
        add(SliderInput::SliderFloat("Spread (deg)", &edited.spreadDegrees, 0.0f, 180.0f, "%.1f"));
        add(InspectorLayout::DragFloatRange2("Temperature (K)", &edited.temperatureMinimum, &edited.temperatureMaximum, 1.0f,
            MatterEmitterComponent::MinimumTemperature, MatterEmitterComponent::MaximumTemperature, "%.1f", "%.1f", ImGuiSliderFlags_AlwaysClamp));
        float sizeMillimetres[2] = {edited.radiusMinimum * 1000.0f, edited.radiusMaximum * 1000.0f};

        // MP6 feedback: significant digits, not decimals, and no rounding of the stored value to the shown digits (micron sizes).
        if(InspectorLayout::DragFloatRange2("Radius (mm)", &sizeMillimetres[0], &sizeMillimetres[1], 0.005f, MatterEmitterComponent::MinimumRadius * 1000.0f,
            MatterEmitterComponent::MaximumRadius * 1000.0f, "%.4g", "%.4g",
            ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_NoRoundToFormat))
        {
            edited.radiusMinimum = sizeMillimetres[0] / 1000.0f;
            edited.radiusMaximum = sizeMillimetres[1] / 1000.0f;
            changed = true;
        }

        finished |= ImGui::IsItemDeactivatedAfterEdit();
        ImGui::SetItemTooltip("The particles' physical radius (log-uniform between the two); sprites draw it times the substance's "
            "draw scale, at least about a pixel.\nParticles under the substance's \"Aerosol below (radius)\" become cloud (AIR mist), not grains.");

        // MP3c (MD22): the cloud's thickness, set directly (stored in kg/s). MP6 feedback (Josh: "0.001 seems to be the lowest"): shown
        // in mg/s with significant digits; "%.3f" g/s rounded the stored value, so anything under 0.0005 g/s became 0.
        float aerosolMilligrams = edited.aerosolMassRate * 1.0e6f;

        if(InspectorLayout::DragFloat("Aerosol mass rate (mg/s)", &aerosolMilligrams, 0.05f, 0.0f, MatterEmitterComponent::MaximumAerosolMassRate * 1.0e6f,
            "%.4g", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_NoRoundToFormat))
        {
            edited.aerosolMassRate = aerosolMilligrams * 1.0e-6f;
            changed = true;
        }

        finished |= ImGui::IsItemDeactivatedAfterEdit();
        ImGui::SetItemTooltip("How thick this emitter's cloud is: milligrams per second its aerosols put into AIR's mist (0: their physical mass,\n"
            "a thin cloud for micron particles). Needs aerosols (sizes under the substance's aerosol size) and AIR with mist on.");

        // MP6 feedback (Josh: "there should be an option for density since general stagnant dust shouldn't be this dense").
        add(InspectorLayout::DragFloat("Cloud density limit", &edited.aerosolDensityLimit, 0.01f, 0.0f,
            MatterEmitterComponent::MaximumAerosolDensityLimit, "%.4g",
            ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_NoRoundToFormat));
        ImGui::SetItemTooltip("The thickest this emitter's cloud gets (AIR mist density; 0: no limit). Its aerosols add less the denser the "
            "air at the emitter already is,\nso still air holds a steady haze instead of piling up. At Mist opacity 1: 1 hides things "
            "about 3 m away, 0.1 about 30 m, 0.03 a faint haze.");

        // MP3: the particles' effect on AIR, and how they leave at a distance.
        addInstant(InspectorLayout::Checkbox("Two-way (pushes the air)", &edited.twoWay));
        ImGui::SetItemTooltip("The particles push AIR back (their drag) and give it their heat, inside AIR's window: jets, explosions, "
            "spark showers.\nIts aerosols stay particles (parcels: soft puffs, each standing for many droplets) until they slow down, "
            "then fold into mist. Off: the air moves the particles only.");

        if(edited.twoWay)
        {
            add(InspectorLayout::DragFloat("Parcel fold speed (m/s)", &edited.parcelFoldSpeed, 0.05f, 0.0f,
                MatterEmitterComponent::MaximumParcelFoldSpeed, "%.2f", ImGuiSliderFlags_AlwaysClamp));
            ImGui::SetItemTooltip("A parcel folds into AIR's mist once slower than this against the air (or after 2 s).");
        }

        add(InspectorLayout::DragFloat("Air heating (K)", &edited.airHeating, 1.0f, 0.0f, MatterEmitterComponent::MaximumAirHeating, "%.0f",
            ImGuiSliderFlags_AlwaysClamp));
        ImGui::SetItemTooltip("Heats the AIR cells at the emitter toward this many kelvin above the surrounding air, so its smoke rises on "
            "AIR's buoyancy (a brazier, a vent). 0: none.");
        add(InspectorLayout::DragFloat("Fold distance (m)", &edited.foldDistance, 0.5f, 0.0f, MatterEmitterComponent::MaximumDistance, "%.1f",
            ImGuiSliderFlags_AlwaysClamp));
        ImGui::SetItemTooltip("Past this distance from the camera the particles fold into AIR's mist (a cloud past about 20 m). "
            "Substances without a fold density are kept. 0: never.");
        add(InspectorLayout::DragFloat("Fade distance (m)", &edited.fadeDistance, 0.5f, 0.0f, MatterEmitterComponent::MaximumDistance, "%.1f",
            ImGuiSliderFlags_AlwaysClamp));
        ImGui::SetItemTooltip("The particles fade out over the last fifth of this distance from the camera. 0: never.");
        // MP4 (design 9 Lift).
        addInstant(InspectorLayout::Checkbox("Lift from surfaces", &edited.liftFromSurfaces));
        ImGui::SetItemTooltip("In Play, instead of emitting, this emitter's shape picks up its substance's settled deposit (dust, ash, "
            "snow) wherever AIR's wind over a surface beats the substance's lift threshold: a draught or a running player lifts shelf "
            "dust. The deposit there goes down by the mass lifted. Needs AIR.");

        if(!edited.modules.empty())
        {
            InspectorLayout::TextDisabled("%zu module(s) stored (they run from MP1).", edited.modules.size());
        }

        ImGui::EndDisabled();

        if(std::binary_search(m_matterOrphanEmitters.begin(), m_matterOrphanEmitters.end(), selection.objectID))
        {
            InspectorLayout::TextColored(ImVec4(1.0f, 0.7f, 0.2f, 1.0f), "Outside every Matter Volume: this emitter emits nothing.");
            ImGui::SetItemTooltip("Add a Matter Volume to this object or a parent, or move the emitter into a volume's box.");
        }
        else if(edited.substance.empty())
        {
            InspectorLayout::TextColored(ImVec4(1.0f, 0.7f, 0.2f, 1.0f), "No substance: this emitter emits nothing.");
        }

        // MP3a (MD21): aerosols (particles below their substance's aerosol size) become AIR mist; without it they vanish.
        if((m_matterStatistics.aerosols > 0 || current.twoWay || current.airHeating > 0.0f || current.foldDistance > 0.0f) &&
            m_matterStatistics.frames > 0 && !m_matterStatistics.airSources)
        {
            InspectorLayout::TextColored(ImVec4(1.0f, 0.7f, 0.2f, 1.0f), "AIR is off: aerosols, folds, push and heat are lost.");
            ImGui::SetItemTooltip("Particles smaller than their substance's aerosol size are not drawn as grains: their mass goes into AIR's "
                "mist as a cloud. Two-way push, air heating and folds go into AIR too. With AIR or its mist off, they are lost.\nSet "
                "Aerosol below to 0 in the substance to keep grains.");
        }

        if(remove)
        {
            CommitObjectMatter(scene, selection, std::optional<MatterEmitterComponent>(current), std::optional<MatterEmitterComponent>());
            m_matterEmitterDraft.reset();
        }
        else
        {
            // A drag keeps its value in the draft while it moves; it is committed when the edit finishes, which is the frame the mouse
            // is released (the widget reports no change that frame), so commit a pending draft, not only a changed frame.
            if(changed)
            {
                m_matterEmitterDraft = edited;
            }

            if(finished && m_matterEmitterDraft && ValidateMatterEmitter(*m_matterEmitterDraft, &m_matterEditStatus))
            {
                CommitObjectMatter(scene, selection, std::optional<MatterEmitterComponent>(current),
                    std::optional<MatterEmitterComponent>(*m_matterEmitterDraft));
                m_matterEmitterDraft.reset();
            }
        }

        ImGui::PopID();
    }

    // MP4 (MD17): a Matter Surface.
    if(object.matterSurface)
    {
        ImGui::PushID("Surface");
        const MatterSurfaceComponent& current = *object.matterSurface;
        MatterSurfaceComponent edited = m_matterSurfaceDraft.value_or(current);
        bool changed = false;
        bool finished = false;

        ImGui::Separator();
        InspectorLayout::TextUnformatted("Matter Surface");
        ImGui::SameLine();
        ImGui::BeginDisabled(blocked);
        const bool remove = InspectorLayout::SmallButton("Remove##Surface");

        if(InspectorLayout::Checkbox("Enabled##Surface", &edited.enabled))
        {
            changed = true;
            finished = true;
        }

        changed |= InspectorLayout::DragFloat("Surface temperature (C)", &edited.temperature, 0.5f,
            MatterSurfaceComponent::MinimumTemperature, MatterSurfaceComponent::MaximumTemperature, "%.1f", ImGuiSliderFlags_AlwaysClamp);
        finished |= ImGui::IsItemDeactivatedAfterEdit();
        ImGui::SetItemTooltip("This object's surfaces are held at this temperature: warmer mist condenses on them (a cold pipe, a "
            "window in winter) in a Matter Volume whose mist settles and condenses. Its box is the object's bounds.");

        // AIR humidity H3: how fast the surfaces warm or cool with the air beside them (AIR's surface skin).
        static constexpr const char* ThermalMassNames[] = {"Thin metal", "Glass", "Wood or plaster", "Stone or concrete"};
        int thermalMass = static_cast<int>((std::min)(static_cast<std::uint32_t>(edited.thermalMass), 3u));

        if(InspectorLayout::Combo("Thermal mass", &thermalMass, ThermalMassNames, IM_ARRAYSIZE(ThermalMassNames)))
        {
            edited.thermalMass = static_cast<MatterThermalMass>(thermalMass);
            changed = true;
            finished = true;
        }

        ImGui::SetItemTooltip("How much heat the surfaces hold per area. With AIR humidity, steam warms thin metal and glass quickly "
            "(they stop fogging sooner once the air is warm), stone and concrete slowly. The surfaces still return to the temperature "
            "above.");
        ImGui::EndDisabled();

        if(remove)
        {
            CommitObjectMatter(scene, selection, std::optional<MatterSurfaceComponent>(current), std::optional<MatterSurfaceComponent>());
            m_matterSurfaceDraft.reset();
        }
        else
        {
            if(changed)
            {
                m_matterSurfaceDraft = edited;
            }

            if(finished && m_matterSurfaceDraft && ValidateMatterSurface(*m_matterSurfaceDraft, &m_matterEditStatus))
            {
                CommitObjectMatter(scene, selection, std::optional<MatterSurfaceComponent>(current),
                    std::optional<MatterSurfaceComponent>(*m_matterSurfaceDraft));
                m_matterSurfaceDraft.reset();
            }
        }

        ImGui::PopID();
    }

    if(!m_matterEditStatus.empty())
    {
        InspectorLayout::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "%s", m_matterEditStatus.c_str());
    }

    // The scene's totals.
    if(m_matterStatistics.activeVolumes > 0)
    {
        InspectorLayout::TextDisabled("All volumes: %u live of %u reserved (pool %u), %u volume(s), %u emitter(s)", m_matterStatistics.live,
            m_matterStatistics.reserved, m_matterStatistics.capacity, m_matterStatistics.activeVolumes, m_matterStatistics.activeEmitters);

        if(m_matterStatistics.aerosols > 0 || m_matterStatistics.glints > 0)
        {
            InspectorLayout::TextDisabled("Aerosols: %u a frame into AIR mist (%u cells), %u glint mote(s) spawned", m_matterStatistics.aerosols,
                m_matterStatistics.sourceCells, m_matterStatistics.glints);
        }
    }

    ImGui::PopID();
    ImGui::PopID();
}

void Editor::DrawMatterOverlay(const IDemoScene& scene, ImDrawList& draw, const Matrix4& viewProjection, ImVec2 origin, ImVec2 size) const
{
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);

    if(!owner || !owner->m_runtime || !owner->m_runtime->GetFileScene().HasDocument())
    {
        return;
    }

    const auto selected = owner->GetObjectMetadata(static_cast<RenderObjectID>(m_selectedObject));
    const std::string selectedID = m_selectedObject != InvalidObjectSelection && selected ? selected->objectID : std::string();
    const auto& mapping = owner->m_runtime->GetObjectMapping().idToRuntimeIndex;
    const auto& objects = owner->m_runtime->GetScene().GetSlots();

    // Every Matter Volume's box (a pass over the authored volumes): the selected one bright, the rest faint.
    owner->m_runtime->ForEachAuthored(&SceneObjectDocument::matterVolume, "matter overlay",
        [&](const std::string& objectID, const MatterVolumeComponent& volume)
    {
        const auto found = mapping.find(objectID);

        if(found == mapping.end() || found->second >= objects.size())
        {
            return true;
        }

        const bool isSelected = objectID == selectedID;
        const Matrix4 model = objects[found->second].GetPresentationTransform().currentModel;
        const ImU32 color = !volume.enabled ? IM_COL32(150, 150, 150, 90) : isSelected ? IM_COL32(120, 230, 160, 240) :
            IM_COL32(120, 200, 150, 110);
        DrawUnitBox(draw, viewProjection, model, origin, size, color, isSelected ? 2.0f : 1.0f);
        return true;
    });

    // MP2: the selected Matter Emitter's spawn shape (its box, sphere or point, along the object's axes; scale ignored as the
    // emitter ignores it) and an arrow 1 m along its initial direction.
    if(selectedID.empty())
    {
        return;
    }

    const auto found = mapping.find(selectedID);

    if(found == mapping.end() || found->second >= objects.size())
    {
        return;
    }

    owner->m_runtime->ForEachAuthored(&SceneObjectDocument::matterEmitter, "matter emitter overlay",
        [&](const std::string& objectID, const MatterEmitterComponent& emitter)
    {
        if(objectID != selectedID)
        {
            return true;
        }

        const Matrix4 model = objects[found->second].GetPresentationTransform().currentModel;
        const Vector3 position{model.m[0][3], model.m[1][3], model.m[2][3]};
        Vector3 axes[3];

        for(int axis = 0; axis < 3; ++axis)
        {
            const Vector3 column{model.m[0][axis], model.m[1][axis], model.m[2][axis]};
            const float length = column.Length();
            axes[axis] = std::isfinite(length) && length > 1.0e-6f ? column * (1.0f / length) :
                Vector3{axis == 0 ? 1.0f : 0.0f, axis == 1 ? 1.0f : 0.0f, axis == 2 ? 1.0f : 0.0f};
        }

        const ViewportLineClip::ScreenPoint screenOrigin{origin.x, origin.y};
        const ViewportLineClip::ScreenPoint screenSize{size.x, size.y};
        const ImU32 color = emitter.enabled ? IM_COL32(255, 190, 90, 230) : IM_COL32(150, 150, 150, 160);
        const auto line = [&](const Vector3& start, const Vector3& end, float thickness)
        {
            if(const auto segment = ViewportLineClip::Project(viewProjection, start, end, screenOrigin, screenSize))
            {
                draw.AddLine(ImVec2(segment->start[0], segment->start[1]), ImVec2(segment->end[0], segment->end[1]), color, thickness);
            }
        };

        if(emitter.shape == MatterEmitterShape::Box)
        {
            const Vector3 half[3] = {axes[0] * emitter.halfExtents.x, axes[1] * emitter.halfExtents.y, axes[2] * emitter.halfExtents.z};
            const auto corner = [&](std::size_t index)
            {
                return position + half[0] * ((index & 1) ? 1.0f : -1.0f) + half[1] * ((index & 2) ? 1.0f : -1.0f) +
                    half[2] * ((index & 4) ? 1.0f : -1.0f);
            };

            for(std::size_t index = 0; index < 8; ++index)
            {
                for(const std::size_t bit : {std::size_t{1}, std::size_t{2}, std::size_t{4}})
                {
                    if((index & bit) == 0)
                    {
                        line(corner(index), corner(index | bit), 1.5f);
                    }
                }
            }
        }
        else if(emitter.shape == MatterEmitterShape::Sphere)
        {
            constexpr int Segments = 32;

            for(int plane = 0; plane < 3; ++plane)
            {
                const Vector3& u = axes[plane];
                const Vector3& v = axes[(plane + 1) % 3];

                for(int segment = 0; segment < Segments; ++segment)
                {
                    const float a = 6.2831853f * static_cast<float>(segment) / Segments;
                    const float b = 6.2831853f * static_cast<float>(segment + 1) / Segments;
                    line(position + (u * std::cos(a) + v * std::sin(a)) * emitter.radius,
                        position + (u * std::cos(b) + v * std::sin(b)) * emitter.radius, 1.5f);
                }
            }
        }
        else
        {
            constexpr float Cross = 0.05f;

            for(const Vector3& axis : axes)
            {
                line(position - axis * Cross, position + axis * Cross, 1.5f);
            }
        }

        // The initial direction, in the object's frame (normalized as the emitter uses it).
        const Vector3 direction = axes[0] * emitter.direction.x + axes[1] * emitter.direction.y + axes[2] * emitter.direction.z;
        const float length = direction.Length();

        if(std::isfinite(length) && length > 1.0e-6f)
        {
            const Vector3 along = direction * (1.0f / length);
            const Vector3 tip = position + along;
            // The head: two short barbs back from the tip, in the plane of the arrow and an axis not along it.
            const Vector3 side = std::abs(along.y) < 0.9f ? Vector3::Cross(along, Vector3{0.0f, 1.0f, 0.0f}).Normalized() :
                Vector3::Cross(along, Vector3{1.0f, 0.0f, 0.0f}).Normalized();
            line(position, tip, 2.0f);
            line(tip, tip - along * 0.15f + side * 0.07f, 2.0f);
            line(tip, tip - along * 0.15f - side * 0.07f, 2.0f);
        }

        return false;
    });
}
