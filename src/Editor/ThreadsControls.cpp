// Threads (design 3.1, 3.2): the Tools menu's Threads window, its viewport tools (drag, line, edit), the material drop onto a
// thread, the overlay and the Inspector's Thread Set section. Every gesture is one Thread Set component edit, so one undo step;
// the geometry rules live in Scene/ThreadSetEditing (tested without the Editor).

#include "Editor/Editor.h"
#include "Editor/InspectorLayout.h"
#include "Editor/SliderInput.h"
#include "Editor/ScenePrimitiveCreation.h"
#include "Editor/ViewportLineClip.h"
#include "Editor/ViewportPicking.h"
#include "DemoContent/FileBackedDemoScene.h"
#include "Renderer/Geometry/ThreadMath.h"
#include "Scene/ThreadSetEditing.h"
#include "Scene/ThreadSetGenerator.h"
#include "Scene/ThreadSettle.h"
#include "Scene/ThreadStrands.h"
#include "Project/ProjectPaths.h"

#include <imgui.h>
#include "ImGuizmo.h"

#include <algorithm>
#include <chrono>
#include <future>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <limits>

namespace
{
using ViewportPicking::Point;

// How near (pixels) the cursor must be to pick an anchor, a handle or a thread.
constexpr float ThreadsPickPixels = 8.0f;
constexpr std::array<float, 3> AngleSteps{90.0f, 45.0f, 15.0f};

bool FiniteVector(const Vector3& value)
{
    return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

std::optional<double> IntersectPlane(const ViewportPicking::Ray& ray, const Vector3& point, const Vector3& normal)
{
    const double denominator = double(Vector3::Dot(normal, ray.direction));

    if(!std::isfinite(denominator) || std::abs(denominator) < 1e-8)
    {
        return std::nullopt;
    }

    const double distance = double(Vector3::Dot(point - ray.origin, normal)) / denominator;

    if(!std::isfinite(distance) || distance <= 0.0 || distance > double(ray.maxDistance))
    {
        return std::nullopt;
    }

    return distance;
}

Vector3 Along(const ViewportPicking::Ray& ray, double distance)
{
    return ray.origin + ray.direction * static_cast<float>(distance);
}

Vector3 CameraForward(const Camera& camera)
{
    return (camera.GetTarget() - camera.GetPosition()).Normalized();
}

// The point the cursor lands on: the nearest authored mesh (runtime slots, thread cells among them, are skipped so a thread
// never lands on itself), lifted by the thread's radius towards the camera so it sits on the surface; otherwise a plane facing
// the camera through `fallback` (the gesture's start), then the ground, then a plane 10 m ahead.
std::optional<Vector3> SurfacePoint(const IDemoScene& demoScene, const ViewportPicking::Ray& ray, float lift,
    const std::optional<Vector3>& fallback)
{
    const Scene& scene = demoScene.GetScene();
    const auto& slots = scene.GetSlots();
    double nearest = ray.maxDistance;
    bool hit = false;

    for(size_t index = 0; index < slots.size(); ++index)
    {
        if(scene.IsRuntimeSlot(index))
        {
            continue;
        }

        const auto& object = slots[index];
        const auto* mesh = object.GetMesh();
        const ImportedMesh* geometry = mesh ? demoScene.GetMeshGeometry(*mesh) : nullptr;

        if(!geometry || mesh->GetVertexCount() != geometry->vertices.size() || mesh->GetIndexCount() != geometry->indices.size())
        {
            continue;
        }

        if(ViewportPicking::IntersectMesh(ray, object.GetPresentationTransform().currentModel, mesh->GetBounds(), *geometry,
            mesh->IsIndexed(), mesh->GetMetadata().submeshes, nearest))
        {
            hit = true;
        }
    }

    if(hit)
    {
        return Along(ray, (std::max)(nearest - double(lift), 0.0));
    }

    const Camera& camera = demoScene.GetViewSettings().GetCamera();
    const Vector3 forward = CameraForward(camera);

    if(fallback && FiniteVector(forward))
    {
        if(const auto distance = IntersectPlane(ray, *fallback, forward))
        {
            return Along(ray, *distance);
        }
    }

    if(const auto distance = IntersectPlane(ray, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}))
    {
        return Along(ray, (std::max)(*distance - double(lift), 0.0));
    }

    if(FiniteVector(forward))
    {
        if(const auto distance = IntersectPlane(ray, camera.GetPosition() + forward * 10.0f, forward))
        {
            return Along(ray, *distance);
        }
    }

    return std::nullopt;
}

std::optional<ImVec2> ToScreen(const Matrix4& viewProjection, const Vector3& world, ImVec2 origin, ImVec2 size)
{
    const auto clip = ViewportLineClip::ToClip(viewProjection, world);

    if(!std::isfinite(clip[0]) || !std::isfinite(clip[1]) || clip[3] < ViewportLineClip::MinimumW)
    {
        return std::nullopt;
    }

    const auto point = ViewportLineClip::ToScreen(clip, {origin.x, origin.y}, {size.x, size.y});
    return ImVec2(point[0], point[1]);
}

float SegmentDistance(ImVec2 point, ImVec2 a, ImVec2 b)
{
    const float dx = b.x - a.x;
    const float dy = b.y - a.y;
    const float lengthSquared = dx * dx + dy * dy;
    float t = lengthSquared > 1e-6f ? ((point.x - a.x) * dx + (point.y - a.y) * dy) / lengthSquared : 0.0f;
    t = (std::clamp)(t, 0.0f, 1.0f);
    const float px = a.x + dx * t - point.x;
    const float py = a.y + dy * t - point.y;
    return std::sqrt(px * px + py * py);
}

float PixelDistance(ImVec2 a, ImVec2 b)
{
    return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y));
}

const Threads::ThreadStyle& StyleOf(const Threads::ThreadSetData& data, std::uint32_t style)
{
    static const Threads::ThreadStyle fallback;
    return style < data.styles.size() ? data.styles[style] : fallback;
}

// One span of a path sampled on its own (local space), for picking and the sag handle.
std::vector<Vector3> SampleSpan(const Threads::ThreadSetData& data, const Threads::ThreadPath& path, size_t span)
{
    Threads::ThreadPath single;
    single.style = path.style;
    single.radius = path.radius;
    single.anchors = {path.anchors[span], path.anchors[span + 1]};
    single.spans = {path.spans[span]};
    return Threads::SamplePath(single, StyleOf(data, path.style));
}

// Where a span's sag handle sits (local): its lowest point below the chord, or the middle of a taut span.
Vector3 SagHandle(const Threads::ThreadSetData& data, const Threads::ThreadPath& path, size_t span)
{
    const Vector3& a = path.anchors[span].position;
    const Vector3& b = path.anchors[span + 1].position;
    const std::vector<Vector3> points = SampleSpan(data, path, span);
    Vector3 best = (a + b) * 0.5f;
    float deepest = 0.0f;
    const float horizontal = std::sqrt((b.x - a.x) * (b.x - a.x) + (b.z - a.z) * (b.z - a.z));

    for(const Vector3& point : points)
    {
        const float run = std::sqrt((point.x - a.x) * (point.x - a.x) + (point.z - a.z) * (point.z - a.z));
        const float t = horizontal > 1e-5f ? (std::clamp)(run / horizontal, 0.0f, 1.0f) : 0.5f;
        const float drop = a.y + (b.y - a.y) * t - point.y;

        if(drop > deepest)
        {
            deepest = drop;
            best = point;
        }
    }

    return best;
}

// The slack whose catenary sags `sag` metres below the chord: SagBelowChord grows with the slack, so a bisection finds it.
float SlackForSag(const Vector3& a, const Vector3& b, float sag)
{
    if(!(sag > 1e-4f))
    {
        return 0.0f;
    }

    float low = 0.0f;
    float high = 0.05f;

    while(high < 8.0f && Threads::SagBelowChord(Threads::SampleCatenary(a, b, high, 33)) < sag)
    {
        high *= 2.0f;
    }

    for(int iteration = 0; iteration < 24; ++iteration)
    {
        const float middle = 0.5f * (low + high);
        (Threads::SagBelowChord(Threads::SampleCatenary(a, b, middle, 33)) < sag ? low : high) = middle;
    }

    return high;
}

Vector3 SnapToGrid(const Vector3& value, float interval)
{
    if(!ViewportGridSnap::IsValidInterval(interval))
    {
        return value;
    }

    return {std::round(value.x / interval) * interval, std::round(value.y / interval) * interval,
        std::round(value.z / interval) * interval};
}

const char* SpanModeLabel(Threads::SpanMode mode)
{
    switch(mode)
    {
    case Threads::SpanMode::Taut:
        return "Taut";
    case Threads::SpanMode::Hanging:
        return "Hanging";
    case Threads::SpanMode::Curve:
        return "Curve";
    }

    return "?";
}

// A name field over a std::string (the Editor has no std::string InputText).
bool InputName(const char* label, std::string& value)
{
    std::array<char, 96> buffer{};
    std::snprintf(buffer.data(), buffer.size(), "%s", value.c_str());

    if(InspectorLayout::InputText(label, buffer.data(), buffer.size()))
    {
        value = buffer.data();
        return true;
    }

    return false;
}

const char* FillKindLabel(Threads::FillKind kind)
{
    switch(kind)
    {
    case Threads::FillKind::Bundle:
        return "Bundle";
    case Threads::FillKind::Tangle:
        return "Tangle";
    case Threads::FillKind::Run:
        return "Run";
    }

    return "Fill";
}

// The Inspector's fill and tie rows (design 3.3 to 3.5): edits go into `data` (the draft) and set `commit`.
void FillAndTieRows(Threads::ThreadSetData& data, bool& commit, std::uint32_t& rerollAsk)
{
    const auto edited = [&commit](bool changedNow)
    {
        if(changedNow || ImGui::IsItemDeactivatedAfterEdit())
        {
            commit = true;
        }
    };
    const auto dragCount = [&](const char* label, std::uint32_t& value, int maximum)
    {
        int count = static_cast<int>(value);
        InspectorLayout::DragInt(label, &count, 0.25f, 0, maximum);
        value = static_cast<std::uint32_t>((std::clamp)(count, 0, maximum));
        edited(false);
    };
    const auto drag = [&](const char* label, float& value, float speed, float minimum, float maximum, const char* format = "%.3f")
    {
        InspectorLayout::DragFloat(label, &value, speed, minimum, maximum, format);
        edited(false);
    };
    const auto slider = [&](const char* label, float& value)
    {
        SliderInput::SliderFloat(label, &value, 0.0f, 1.0f, "%.2f");
        edited(false);
    };

    if(!data.fills.empty() && InspectorLayout::TreeNode("Fills"))
    {
        std::optional<std::uint32_t> removeFill;
        std::optional<std::uint32_t> bakeFill;

        for(Threads::ThreadFill& fill : data.fills)
        {
            ImGui::PushID(static_cast<int>(fill.id));

            if(InspectorLayout::TreeNode("##Fill", "%s %u (%u threads)", FillKindLabel(fill.kind), fill.id, fill.count))
            {
                const Threads::ThreadStyle& style = StyleOf(data, fill.style);

                if(InspectorLayout::BeginCombo("Style", style.name.c_str()))
                {
                    for(std::uint32_t index = 0; index < data.styles.size(); ++index)
                    {
                        ImGui::PushID(static_cast<int>(index));

                        if(ImGui::Selectable(data.styles[index].name.c_str(), index == fill.style))
                        {
                            fill.style = index;
                            commit = true;
                        }

                        ImGui::PopID();
                    }

                    ImGui::EndCombo();
                }

                dragCount("Count", fill.count, 5000);
                drag("Slack min", fill.slackMin, 0.002f, 0.0f, 2.0f);
                drag("Slack max", fill.slackMax, 0.002f, 0.0f, 2.0f);
                fill.slackMax = (std::max)(fill.slackMax, fill.slackMin);

                if(fill.kind == Threads::FillKind::Bundle)
                {
                    drag("Spread (m)", fill.bandWidth, 0.005f, 0.0f, 10.0f);
                }
                else
                {
                    slider("Crossing", fill.crossing);
                    bool styleWaviness = fill.waviness < 0.0f;

                    if(InspectorLayout::Checkbox("Style waviness", &styleWaviness))
                    {
                        fill.waviness = styleWaviness ? -1.0f : style.waviness;
                        commit = true;
                    }

                    if(!styleWaviness)
                    {
                        drag("Waviness", fill.waviness, 0.001f, 0.0f, 1.0f);
                    }

                    slider("Free ends", fill.freeEnds);
                }

                if(fill.kind == Threads::FillKind::Tangle)
                {
                    dragCount("Attachment clusters", fill.clusters, 64);
                }

                if(fill.kind == Threads::FillKind::Run)
                {
                    drag("Band width (m)", fill.bandWidth, 0.01f, 0.0f, 20.0f);
                    drag("Band depth (m)", fill.bandDepth, 0.01f, 0.0f, 10.0f);
                    slider("Branch-offs", fill.branches);
                    slider("Joins", fill.joins);
                    ImGui::SeparatorText("Supports");
                    drag("Spacing min (m)", fill.supportSpacingMin, 0.05f, 0.25f, 100.0f, "%.2f");
                    drag("Spacing max (m)", fill.supportSpacingMax, 0.05f, 0.25f, 100.0f, "%.2f");
                    fill.supportSpacingMax = (std::max)(fill.supportSpacingMax, fill.supportSpacingMin);
                    slider("Gather", fill.gather);
                    drag("Hanger drop min (m)", fill.hangerDropMin, 0.005f, 0.0f, 10.0f);
                    drag("Hanger drop max (m)", fill.hangerDropMax, 0.005f, 0.0f, 10.0f);
                    fill.hangerDropMax = (std::max)(fill.hangerDropMax, fill.hangerDropMin);
                    std::optional<size_t> removeType;

                    for(size_t index = 0; index < fill.supportMix.size(); ++index)
                    {
                        Threads::WeightedSupport& entry = fill.supportMix[index];
                        ImGui::PushID(static_cast<int>(index));
                        int type = static_cast<int>(entry.type);
                        ImGui::SetNextItemWidth(130.0f);
                        edited(InspectorLayout::Combo("##Type", &type, "Scene geometry\0Ceiling hanger\0Wall bracket\0Tray\0Free\0"));
                        entry.type = static_cast<Threads::SupportType>(type);
                        ImGui::SameLine();
                        ImGui::SetNextItemWidth(80.0f);
                        InspectorLayout::DragFloat("##Weight", &entry.weight, 0.01f, 0.0f, 100.0f, "weight %.2f");
                        edited(false);
                        ImGui::SameLine();

                        if(InspectorLayout::SmallButton("x"))
                        {
                            removeType = index;
                        }

                        ImGui::PopID();
                    }

                    if(removeType)
                    {
                        fill.supportMix.erase(fill.supportMix.begin() + static_cast<std::ptrdiff_t>(*removeType));
                        commit = true;
                    }

                    if(InspectorLayout::SmallButton("Add support type"))
                    {
                        fill.supportMix.push_back({Threads::SupportType::WallBracket, 1.0f});
                        commit = true;
                    }

                    if(!fill.supportEdits.empty())
                    {
                        InspectorLayout::Text("%zu hand edits", fill.supportEdits.size());
                        ImGui::SameLine();

                        if(InspectorLayout::SmallButton("Clear edits"))
                        {
                            fill.supportEdits.clear();
                            commit = true;
                        }
                    }
                }

                ImGui::SeparatorText("Mix");
                std::optional<size_t> removeRadius;

                for(size_t index = 0; index < fill.radiusMix.size(); ++index)
                {
                    ImGui::PushID(static_cast<int>(index));
                    ImGui::SetNextItemWidth(110.0f);
                    InspectorLayout::DragFloat("##Radius", &fill.radiusMix[index].radius, 0.0005f, 0.0005f, 2.0f, "r %.4f m");
                    edited(false);
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(90.0f);
                    InspectorLayout::DragFloat("##Weight", &fill.radiusMix[index].weight, 0.01f, 0.0f, 100.0f, "weight %.2f");
                    edited(false);
                    ImGui::SameLine();

                    if(InspectorLayout::SmallButton("x"))
                    {
                        removeRadius = index;
                    }

                    ImGui::PopID();
                }

                if(removeRadius)
                {
                    fill.radiusMix.erase(fill.radiusMix.begin() + static_cast<std::ptrdiff_t>(*removeRadius));
                    commit = true;
                }

                if(InspectorLayout::SmallButton("Add radius"))
                {
                    fill.radiusMix.push_back({style.radius, 1.0f});
                    commit = true;
                }

                std::optional<size_t> removeMaterial;

                for(size_t index = 0; index < fill.materialMix.size(); ++index)
                {
                    ImGui::PushID(static_cast<int>(1000 + index));
                    ImGui::SetNextItemWidth(90.0f);
                    InspectorLayout::DragFloat("##Weight", &fill.materialMix[index].weight, 0.01f, 0.0f, 100.0f, "weight %.2f");
                    edited(false);
                    ImGui::SameLine();
                    InspectorLayout::TextUnformatted(fill.materialMix[index].material.c_str());
                    ImGui::SameLine();

                    if(InspectorLayout::SmallButton("x"))
                    {
                        removeMaterial = index;
                    }

                    ImGui::PopID();
                }

                if(removeMaterial)
                {
                    fill.materialMix.erase(fill.materialMix.begin() + static_cast<std::ptrdiff_t>(*removeMaterial));
                    commit = true;
                }

                InspectorLayout::TextDisabled("Alt-drop a material on a fill thread to add it to the mix.");

                if(!fill.threadOverrides.empty())
                {
                    InspectorLayout::Text("%zu per-thread overrides", fill.threadOverrides.size());
                    ImGui::SameLine();

                    if(InspectorLayout::SmallButton("Clear overrides"))
                    {
                        fill.threadOverrides.clear();
                        commit = true;
                    }
                }

                ImGui::Separator();
                InspectorLayout::Text("Seed %llu", static_cast<unsigned long long>(fill.seed));
                ImGui::SameLine();

                if(InspectorLayout::SmallButton("Reroll"))
                {
                    if(Threads::FillHasTies(data, fill.id))
                    {
                        rerollAsk = fill.id;
                        ImGui::OpenPopup("RerollTied");
                    }
                    else
                    {
                        Threads::RerollFill(data, fill.id);
                        commit = true;
                    }
                }

                if(ImGui::BeginPopup("RerollTied"))
                {
                    InspectorLayout::TextUnformatted("This fill has ties. A reroll keeps them, but they may gather other threads.");

                    if(InspectorLayout::Button("Reroll"))
                    {
                        Threads::RerollFill(data, rerollAsk);
                        rerollAsk = 0;
                        commit = true;
                        ImGui::CloseCurrentPopup();
                    }

                    ImGui::SameLine();

                    if(InspectorLayout::Button("Cancel"))
                    {
                        rerollAsk = 0;
                        ImGui::CloseCurrentPopup();
                    }

                    ImGui::EndPopup();
                }

                if(fill.kind != Threads::FillKind::Run)
                {
                    ImGui::SameLine();

                    if(InspectorLayout::SmallButton("Bake to paths"))
                    {
                        bakeFill = fill.id;
                    }
                }

                ImGui::SameLine();

                if(InspectorLayout::SmallButton("Remove Fill"))
                {
                    removeFill = fill.id;
                }

                ImGui::TreePop();
            }

            ImGui::PopID();
        }

        if(bakeFill)
        {
            commit = !Threads::BakeFill(data, *bakeFill).empty() || commit;
        }

        if(removeFill)
        {
            Threads::RemoveFill(data, *removeFill);
            commit = true;
        }

        ImGui::TreePop();
    }

    if(!data.ties.empty() && InspectorLayout::TreeNode("Ties"))
    {
        std::optional<std::uint32_t> untie;

        for(Threads::Tie& tie : data.ties)
        {
            ImGui::PushID(static_cast<int>(tie.id));

            if(InspectorLayout::TreeNode("##Tie", "Tie %u (%zu threads)", tie.id, tie.members.size()))
            {
                slider("Tightness", tie.tightness);
                drag("Wrap length (m)", tie.wrapLength, 0.005f, 0.0f, 5.0f);
                drag("Fan-out (m)", tie.fanOut, 0.005f, 0.0f, 5.0f);
                InspectorLayout::Checkbox("Ends here", &tie.endsHere);
                edited(ImGui::IsItemEdited());
                InspectorLayout::Checkbox("Tie mesh", &tie.showMesh);
                edited(ImGui::IsItemEdited());

                if(InspectorLayout::SmallButton("Untie"))
                {
                    untie = tie.id;
                }

                ImGui::TreePop();
            }

            ImGui::PopID();
        }

        if(untie)
        {
            Threads::RemoveTie(data, *untie);
            commit = true;
        }

        ImGui::TreePop();
    }
}
} // namespace

const std::vector<std::pair<Threads::ThreadRef, std::vector<Vector3>>>& Editor::ThreadsFillThreads(const Threads::ThreadSetData& data) const
{
    if(!m_threadsFillData || *m_threadsFillData != data)
    {
        m_threadsFillThreads.clear();

        if(!data.fills.empty())
        {
            for(Threads::GeneratedThread& generated : Threads::GenerateThreads(data))
            {
                if(generated.kind == Threads::GeneratedKind::FillThread)
                {
                    m_threadsFillThreads.emplace_back(generated.ref, std::move(generated.smooth));
                }
            }
        }

        m_threadsFillData = data;
    }

    return m_threadsFillThreads;
}

namespace
{
// The data with what Settle itself writes cleared: a settle result applies only while the rest is unchanged.
Threads::ThreadSetData WithoutSettle(Threads::ThreadSetData data)
{
    data.strandsFile.clear();
    data.settleStale = false;
    return data;
}
} // namespace

struct Editor::ThreadSettleJob
{
    std::string objectID;
    std::string objectName;
    Threads::ThreadSetData expected;
    std::uint64_t key = 0;
    std::size_t total = 0;
    std::size_t triangles = 0;
    std::shared_ptr<Threads::SettleProgress> progress = std::make_shared<Threads::SettleProgress>();
    std::future<std::vector<std::vector<Vector3>>> result;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    double seconds = 0.0;
    // Finished and waiting for its set to be selected.
    std::optional<std::vector<std::vector<Vector3>>> shapes;

    ~ThreadSettleJob()
    {
        // The future's destructor waits for the worker; cancelling first keeps that wait short.
        progress->cancel = true;
    }
};

const std::string& Editor::ThreadsSettleState(const Threads::ThreadSetData& data) const
{
    if(!m_threadsSettleData || *m_threadsSettleData != data)
    {
        if(data.strandsFile.empty())
        {
            m_threadsSettleState = "Not settled.";
        }
        else
        {
            const std::vector<Threads::GeneratedThread> threads = Threads::GenerateThreads(data);
            std::string why;
            const bool current = !Threads::LoadMatchingStrands(m_threadsProjectRoot, data.strandsFile, threads, &why).empty() ||
                threads.empty();
            m_threadsSettleState = current ? std::string() : "Settled shapes not used: " + why + ".";
        }

        m_threadsSettleData = data;
    }

    return m_threadsSettleState;
}

bool Editor::StartThreadSettle(IDemoScene& scene)
{
    if(m_threadSettle)
    {
        m_threads.status = "A settle is already running.";
        return false;
    }

    const auto target = ResolveThreadsTarget(scene);

    if(!target || IsSceneEditingLocked())
    {
        m_threads.status = "Settle needs a selected Thread Set in a stopped scene.";
        return false;
    }

    try
    {
        auto job = std::make_shared<ThreadSettleJob>();
        job->objectID = target->selection.objectID;
        job->objectName = target->selection.name;
        job->expected = WithoutSettle(target->component.data);
        std::vector<Threads::GeneratedThread> threads = Threads::GenerateThreads(target->component.data);

        if(threads.empty())
        {
            m_threads.status = "The Thread Set has no threads to settle.";
            return false;
        }

        job->key = Threads::StrandsKey(threads);
        job->total = threads.size();

        // The world near the threads (their bounds plus 1.5 m), as triangles in the set's local space: every authored mesh with
        // CPU geometry; runtime slots (cells, spawns) are left out.
        Vector3 low{1e30f, 1e30f, 1e30f};
        Vector3 high{-1e30f, -1e30f, -1e30f};

        for(const Threads::GeneratedThread& thread : threads)
        {
            for(const Vector3& point : thread.smooth)
            {
                low = {(std::min)(low.x, point.x), (std::min)(low.y, point.y), (std::min)(low.z, point.z)};
                high = {(std::max)(high.x, point.x), (std::max)(high.y, point.y), (std::max)(high.z, point.z)};
            }
        }

        const Vector3 margin{1.5f, 1.5f, 1.5f};
        low = low - margin;
        high = high + margin;
        const auto overlaps = [&](const Vector3& a, const Vector3& b)
        {
            return a.x <= high.x && b.x >= low.x && a.y <= high.y && b.y >= low.y && a.z <= high.z && b.z >= low.z;
        };
        const Matrix4 inverse = target->model.Inverse();
        const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);
        const Scene& world = scene.GetScene();
        const auto& slots = world.GetSlots();
        std::vector<Threads::SettleTriangle> triangles;
        constexpr std::size_t MaximumTriangles = 4u * 1024u * 1024u;

        for(size_t index = 0; index < slots.size(); ++index)
        {
            if(world.IsRuntimeSlot(index) || index == target->selection.runtimeIndex)
            {
                continue;
            }

            // T17: objects the set's Settle ignores.
            if(!target->component.data.settleIgnore.empty() && owner)
            {
                const auto metadata = owner->GetObjectMetadata(static_cast<RenderObjectID>(index));
                const auto& ignored = target->component.data.settleIgnore;

                if(metadata && std::find(ignored.begin(), ignored.end(), metadata->objectID) != ignored.end())
                {
                    continue;
                }
            }

            const auto& object = slots[index];
            const auto* mesh = object.GetMesh();
            const ImportedMesh* geometry = mesh ? scene.GetMeshGeometry(*mesh) : nullptr;

            if(!geometry || geometry->vertices.empty())
            {
                continue;
            }

            const Matrix4 toLocal = inverse * object.GetPresentationTransform().currentModel;
            const auto vertex = [&](std::uint32_t at)
            {
                const float* p = geometry->vertices[at].position;
                return Point(toLocal, Vector3{p[0], p[1], p[2]});
            };
            const bool indexed = mesh->IsIndexed() && !geometry->indices.empty();
            const size_t count = indexed ? geometry->indices.size() : geometry->vertices.size();

            for(size_t corner = 0; corner + 2 < count; corner += 3)
            {
                const std::uint32_t i0 = indexed ? geometry->indices[corner] : static_cast<std::uint32_t>(corner);
                const std::uint32_t i1 = indexed ? geometry->indices[corner + 1] : static_cast<std::uint32_t>(corner + 1);
                const std::uint32_t i2 = indexed ? geometry->indices[corner + 2] : static_cast<std::uint32_t>(corner + 2);

                if(i0 >= geometry->vertices.size() || i1 >= geometry->vertices.size() || i2 >= geometry->vertices.size())
                {
                    continue;
                }

                const Threads::SettleTriangle triangle{vertex(i0), vertex(i1), vertex(i2)};
                const Vector3 a{(std::min)({triangle.a.x, triangle.b.x, triangle.c.x}), (std::min)({triangle.a.y, triangle.b.y, triangle.c.y}),
                    (std::min)({triangle.a.z, triangle.b.z, triangle.c.z})};
                const Vector3 b{(std::max)({triangle.a.x, triangle.b.x, triangle.c.x}), (std::max)({triangle.a.y, triangle.b.y, triangle.c.y}),
                    (std::max)({triangle.a.z, triangle.b.z, triangle.c.z})};

                if(overlaps(a, b))
                {
                    triangles.push_back(triangle);
                }
            }

            if(triangles.size() > MaximumTriangles)
            {
                m_threads.status = "Too many scene triangles near the threads to settle (over 4 million).";
                return false;
            }
        }

        job->triangles = triangles.size();
        Threads::SettleSettings settings;
        settings.mode = target->component.data.settleMode;
        std::shared_ptr<Threads::SettleProgress> progress = job->progress;
        job->result = std::async(std::launch::async,
            [threads = std::move(threads), triangles = std::move(triangles), settings, progress]() mutable
        {
            const Threads::TriangleBvh bvh(std::move(triangles));
            return Threads::SettleThreads(threads, bvh, settings, progress.get());
        });
        m_threadSettle = std::move(job);
        m_threads.status.clear();
        return true;
    }
    catch(const std::exception& exception)
    {
        m_threads.status = std::string("Settle could not start: ") + exception.what();
        return false;
    }
}

void Editor::PollThreadSettle(IDemoScene& scene, const ProjectPaths& paths)
{
    m_threadsProjectRoot = paths.GetRoot();

    if(!m_threadSettle)
    {
        return;
    }

    ThreadSettleJob& job = *m_threadSettle;

    if(!job.shapes)
    {
        if(job.result.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        {
            return;
        }

        job.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - job.start).count();

        try
        {
            job.shapes = job.result.get();
        }
        catch(const std::exception& exception)
        {
            m_threads.status = std::string("Settle failed: ") + exception.what();
            m_threadSettle.reset();
            return;
        }

        if(job.progress->cancel)
        {
            m_threads.status = "Settle cancelled; the Thread Set is unchanged.";
            m_threadSettle.reset();
            return;
        }
    }

    // Applied as an edit of the set, so it waits until the set is selected and the scene is editable.
    const auto target = ResolveThreadsTarget(scene);

    if(!target || target->selection.objectID != job.objectID || IsSceneEditingLocked() || HasPendingSceneHistoryOperation() ||
        m_sceneOperationPending)
    {
        m_threads.status = "Settle of " + job.objectName + " finished; select it to apply the result.";
        return;
    }

    if(WithoutSettle(target->component.data) != job.expected)
    {
        m_threads.status = "The threads changed while Settle ran, so its result was dropped. Settle again.";
        m_threadSettle.reset();
        return;
    }

    std::string error;
    const std::string reference = Threads::StrandsReference(job.objectID, job.key);
    const auto path = Threads::ResolveStrands(paths.GetRoot(), reference);

    if(!path || !Threads::WriteStrands(*path, {job.key, *job.shapes}, error))
    {
        m_threads.status = "Settle could not store its result: " + (path ? error : std::string("bad path")) + ".";
        m_threadSettle.reset();
        return;
    }

    ThreadSetComponent after = target->component;
    after.data.strandsFile = reference;
    after.data.settleStale = false;
    const double seconds = job.seconds;
    const std::size_t total = job.total;
    const std::size_t triangles = job.triangles;
    m_threadSettle.reset();

    if(CommitObjectThreadSet(scene, target->selection, target->component, after))
    {
        char text[160];
        std::snprintf(text, sizeof(text), "Settled %zu threads against %zu triangles in %.1f s.", total, triangles, seconds);
        m_threads.status = text;
    }
}

std::optional<Editor::ThreadsTarget> Editor::ResolveThreadsTarget(const IDemoScene& scene) const
{
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);

    if(!owner || !owner->m_runtime || m_selectedObject == InvalidObjectSelection)
    {
        return std::nullopt;
    }

    ThreadsTarget target;
    SceneObjectDocument object;

    if(!InspectSelection(*owner, target.selection, object) || !object.threadSet)
    {
        return std::nullopt;
    }

    const auto& slots = owner->m_runtime->GetScene().GetSlots();

    if(target.selection.runtimeIndex >= slots.size())
    {
        return std::nullopt;
    }

    target.component = *object.threadSet;
    target.model = slots[target.selection.runtimeIndex].GetPresentationTransform().currentModel;
    return target;
}

bool Editor::CommitObjectThreadSet(IDemoScene& scene, const SceneObjectMetadata& selection,
    const std::optional<ThreadSetComponent>& before, const std::optional<ThreadSetComponent>& after)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);

    if(IsSceneEditingLocked() || !owner || !m_historySession || !RenameSessionMatches(scene, *m_historySession) ||
        HasPendingSceneHistoryOperation() || m_sceneOperationPending || HasBlockingObjectCreation())
    {
        m_threads.status = "Thread editing requires a stopped scene without pending edits.";
        return false;
    }

    if(after && !Threads::ValidateThreadSetData(after->data, m_threads.status))
    {
        return false;
    }

    const auto current = ResolveComponentEditTarget(scene);

    if(!current || current->objectID != selection.objectID || current->sceneID != selection.sceneID ||
        current->runtimeIdentity != selection.runtimeIdentity || current->structureRevision != selection.structureRevision ||
        current->runtimeIndex != selection.runtimeIndex)
    {
        m_threads.status = "The Thread Set changed or is blocked; the edit was not applied.";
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

        if(bytes > kSceneHistoryPayloadBytes)
        {
            m_threads.status = "Thread Set edit exceeds the scene history payload limit.";
            return false;
        }

        SceneHistoryEntry entry{std::move(command), m_historyEpoch, bytes};
        // Reserve before mutation; appending the accepted command is noexcept.
        m_sceneHistory.reserve(kSceneHistoryCapacity);

        if(!owner->SetObjectThreadSet(selection, before, after, &m_threads.status))
        {
            return false;
        }

        AppendSceneHistoryEntry(std::move(entry));
        m_threadSetDraft.reset();
        m_threads.status.clear();
        return true;
    }
    catch(const std::exception& exception)
    {
        m_threads.status = exception.what();
        return false;
    }
}

bool Editor::CreateThreadSetObject(IDemoScene& scene, const Vector3& origin, Threads::ThreadSetData data)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);

    if(IsSceneEditingLocked() || !owner || !owner->m_runtime || HasBlockingObjectCreation() || m_sceneOperationPending ||
        HasPendingSceneHistoryOperation())
    {
        m_threads.status = "A new Thread Set needs a stopped scene without pending edits.";
        return false;
    }

    try
    {
        SceneDocument document;
        std::string error;

        if(!owner->m_runtime->CaptureLiveDocument(document, &error))
        {
            m_threads.status = error;
            return false;
        }

        if(!Threads::ValidateThreadSetData(data, error))
        {
            m_threads.status = error;
            return false;
        }

        SceneObjectDocument object = PrepareEmptyObject(document);
        object.name = "Thread Set";
        object.transform.position = origin;
        ThreadSetComponent component;
        component.data = std::move(data);
        object.threadSet = std::move(component);
        const std::string id = object.id;

        if(!QueueHierarchyCreation(scene, std::move(object), "", error))
        {
            m_threads.status = error;
            return false;
        }

        m_threads.chainObject = id;
        m_threads.status = "Created a Thread Set; it is selected, so the next threads go into it.";
        return true;
    }
    catch(const std::exception& exception)
    {
        m_threads.status = exception.what();
        return false;
    }
}

void Editor::ResetThreadsTool()
{
    m_threads.linePoints.clear();
    m_threads.dragging = false;
    m_threads.chainFrom.reset();
    m_threads.chainObject.clear();
    m_threads.chainPath = 0;
    m_threads.cursor.reset();
    m_threads.editObject.clear();
    m_threads.editPath = 0;
    m_threads.editAnchor.reset();
    m_threads.sagSpan.reset();
    m_threads.editHandle = 0;
    m_threads.editFill.reset();
    m_threads.editAlong = 0.0f;
    m_threads.editTie.reset();
    m_threads.selectedThreads.clear();
    m_threads.rerollAsk = 0;
    m_threads.editDragging = false;
    m_threads.editBefore.reset();
    m_threads.editDraft.reset();
}

bool Editor::HandleThreadsViewportInput(IDemoScene& scene)
{
    ThreadsToolState& tool = m_threads;

    if(!tool.windowOpen || tool.tool == ThreadsTool::Select || IsSceneEditingLocked())
    {
        tool.cursor.reset();
        return false;
    }

    const ImGuiIO& io = ImGui::GetIO();
    const float width = m_viewportImage.size.x;
    const float height = m_viewportImage.size.y;
    const ImVec2 mouse(io.MousePos.x - m_viewportImage.position.x, io.MousePos.y - m_viewportImage.position.y);
    const bool inside = width > 0.0f && height > 0.0f && mouse.x >= 0.0f && mouse.y >= 0.0f && mouse.x < width && mouse.y < height;
    const bool busy = !m_viewportHovered || m_sceneOperationPending || m_cameraLooking || m_panLeftHeld ||
        ImGui::IsMouseDown(ImGuiMouseButton_Right) || ImGui::IsMouseDown(ImGuiMouseButton_Middle) ||
        ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) || ImGuizmo::IsUsing() ||
        (m_viewportGizmoInteractive && m_selectedObject != InvalidObjectSelection && ImGuizmo::IsOver());
    const std::optional<ThreadsTarget> target = ResolveThreadsTarget(scene);
    const std::string targetID = target ? target->selection.objectID : std::string();
    const Threads::ThreadSetData defaults;
    const Threads::ThreadSetData& data = target ? target->component.data : defaults;
    tool.style = (std::min)(tool.style, static_cast<std::uint32_t>(data.styles.size() - 1));
    const Threads::ThreadStyle& style = StyleOf(data, tool.style);
    const Camera& camera = scene.GetViewSettings().GetCamera();
    const Matrix4 viewProjection = camera.GetProjectionMatrix() * camera.GetViewMatrix();

    // A selection change ends an edit gesture and a chain into another set.
    if(tool.editObject != targetID)
    {
        tool.editObject.clear();
        tool.editAnchor.reset();
        tool.sagSpan.reset();
        tool.editFill.reset();
        tool.editTie.reset();
        tool.selectedThreads.clear();
        tool.editDragging = false;
        tool.editBefore.reset();
        tool.editDraft.reset();
    }

    if(m_viewportFocused && ImGui::IsKeyPressed(ImGuiKey_Escape, false))
    {
        const bool open = tool.windowOpen;
        ResetThreadsTool();
        tool.windowOpen = open;
        tool.status.clear();
        return true;
    }

    ViewportPicking::Ray ray;
    const bool rayValid = inside && ViewportPicking::BuildPickingRay(camera, mouse.x, mouse.y, width, height, ray);
    std::optional<Vector3> fallback;

    if(tool.tool == ThreadsTool::Drag && tool.dragging)
    {
        fallback = tool.dragStart;
    }
    else if(tool.tool == ThreadsTool::Drag && tool.chainFrom)
    {
        fallback = tool.chainFrom;
    }
    else if(tool.tool == ThreadsTool::Line && !tool.linePoints.empty())
    {
        fallback = tool.linePoints.back();
    }

    tool.cursor = rayValid ? SurfacePoint(scene, ray, style.radius, fallback) : std::nullopt;

    // Line tool: the next point after Ctrl grid snap, then Shift's horizontal/vertical constraint or the angle snap.
    const auto snapLinePoint = [&](Vector3 point)
    {
        if(io.KeyCtrl)
        {
            point = SnapToGrid(point, m_translationSnapInterval);
        }

        if(!tool.linePoints.empty())
        {
            const Vector3& last = tool.linePoints.back();

            if(io.KeyShift)
            {
                point = Threads::ConstrainSegment(last, point);
            }
            else if(tool.angleSnap)
            {
                const size_t step = (std::min)(static_cast<size_t>((std::max)(tool.angleStep, 0)), AngleSteps.size() - 1);
                point = Threads::SnapSegment(last, point, AngleSteps[step]);
            }
        }

        return point;
    };

    if(tool.tool == ThreadsTool::Line && tool.cursor)
    {
        tool.cursor = snapLinePoint(*tool.cursor);
    }

    // Applies an edit given world points: into the selected set (converted to its local space) as one undo step, or into a new
    // Thread Set placed at the first point.
    const auto apply = [&](const std::vector<Vector3>& world, const auto& edit) -> bool
    {
        if(world.empty())
        {
            return false;
        }

        if(target)
        {
            const Matrix4 inverse = target->model.Inverse();
            std::vector<Vector3> local;
            local.reserve(world.size());

            for(const Vector3& point : world)
            {
                local.push_back(Point(inverse, point));
            }

            ThreadSetComponent after = target->component;

            if(!edit(after.data, local))
            {
                return false;
            }

            return CommitObjectThreadSet(scene, target->selection, target->component, after);
        }

        const Vector3 origin = world.front();
        std::vector<Vector3> local;
        local.reserve(world.size());

        for(const Vector3& point : world)
        {
            local.push_back(point - origin);
        }

        Threads::ThreadSetData created;

        if(!edit(created, local))
        {
            return false;
        }

        return CreateThreadSetObject(scene, origin, std::move(created));
    };

    const bool clicked = inside && !busy && ImGui::IsMouseClicked(ImGuiMouseButton_Left);

    if(tool.tool == ThreadsTool::Drag)
    {
        if(clicked && tool.cursor)
        {
            tool.dragging = true;
            tool.dragStart = tool.chainFrom ? *tool.chainFrom : *tool.cursor;
        }

        if(tool.dragging && io.MouseWheel != 0.0f)
        {
            // The wheel adjusts the tautness while dragging (design 3.1).
            tool.tautness = (std::clamp)(tool.tautness + io.MouseWheel * 0.05f, 0.0f, 1.0f);
        }

        if(tool.dragging && ImGui::IsMouseReleased(ImGuiMouseButton_Left))
        {
            tool.dragging = false;

            if(!tool.cursor || (*tool.cursor - tool.dragStart).Length() < 0.01f)
            {
                tool.status = "Drag further to draw a thread.";
                return true;
            }

            const Vector3 end = *tool.cursor;
            const bool extend = tool.chainFrom && target && tool.chainObject == targetID && tool.chainPath != 0;
            std::uint32_t pathId = tool.chainPath;
            const float tautness = style.rigid ? 1.0f : tool.tautness;
            const std::uint32_t styleIndex = tool.style;
            const bool applied = apply({tool.dragStart, end}, [&](Threads::ThreadSetData& edited, const std::vector<Vector3>& local)
            {
                if(extend)
                {
                    return Threads::ExtendPath(edited, pathId, local[1], tautness);
                }

                pathId = Threads::AddDraggedThread(edited, styleIndex, local[0], local[1], tautness);
                return pathId != 0;
            });

            if(applied && io.KeyShift)
            {
                // Shift-release: the next drag continues this thread from its end.
                tool.chainFrom = end;
                tool.chainPath = pathId;

                if(target)
                {
                    tool.chainObject = targetID;
                }
            }
            else
            {
                tool.chainFrom.reset();
                tool.chainPath = 0;
                tool.chainObject.clear();
            }
        }

        return inside && !busy;
    }

    if(tool.tool == ThreadsTool::Line)
    {
        const bool finish = (inside && !busy && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) ||
            (m_viewportFocused && (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false)));

        if(m_viewportFocused && ImGui::IsKeyPressed(ImGuiKey_Backspace) && !tool.linePoints.empty())
        {
            tool.linePoints.pop_back();
        }

        if(finish)
        {
            if(tool.linePoints.size() >= 2)
            {
                const std::uint32_t styleIndex = tool.style;
                const bool guide = tool.guide;
                apply(tool.linePoints, [&](Threads::ThreadSetData& edited, const std::vector<Vector3>& local)
                {
                    return Threads::AddLinePath(edited, styleIndex, local, guide).has_value();
                });
            }
            else
            {
                tool.status = "A line needs at least two points.";
            }

            tool.linePoints.clear();
            return true;
        }

        if(clicked && tool.cursor)
        {
            const Vector3 point = *tool.cursor;

            if(tool.orthogonal && !tool.linePoints.empty())
            {
                for(const Vector3& corner : Threads::OrthogonalRoute(tool.linePoints.back(), point))
                {
                    tool.linePoints.push_back(corner);
                }
            }
            else if(tool.linePoints.empty() || (point - tool.linePoints.back()).Length() > 1e-4f)
            {
                tool.linePoints.push_back(point);
            }
        }

        return inside && !busy;
    }

    // Edit mode: anchors, sag handles and curve handles of the selected set.
    if(!target)
    {
        if(clicked)
        {
            tool.status = "Select a Thread Set to edit its threads.";
        }

        return false;
    }

    const Matrix4& model = target->model;
    const ImVec2 screenMouse = io.MousePos;

    if(tool.editDragging && tool.editDraft)
    {
        if(ImGui::IsMouseDown(ImGuiMouseButton_Left))
        {
            const auto distance = rayValid ? IntersectPlane(ray, tool.dragPlanePoint, tool.dragPlaneNormal) : std::nullopt;

            if(distance)
            {
                Vector3 world = Along(ray, *distance);

                if(io.KeyCtrl)
                {
                    world = SnapToGrid(world, m_translationSnapInterval);
                }

                const Vector3 local = Point(model.Inverse(), world);
                Threads::ThreadPath* path = Threads::FindEditablePath(tool.editDraft->data, tool.editPath);

                if(tool.editFill)
                {
                    Threads::MoveSupport(tool.editDraft->data, *tool.editFill, tool.editAlong, local);
                }
                else if(tool.editTie)
                {
                    Threads::MoveTie(tool.editDraft->data, *tool.editTie, local);
                }
                else if(path && tool.editAnchor)
                {
                    Threads::MoveAnchor(tool.editDraft->data, tool.editPath, *tool.editAnchor, local);
                }
                else if(path && tool.sagSpan && *tool.sagSpan < path->spans.size())
                {
                    Threads::Span& span = path->spans[*tool.sagSpan];
                    const Vector3& a = path->anchors[*tool.sagSpan].position;
                    const Vector3& b = path->anchors[*tool.sagSpan + 1].position;

                    if(tool.editHandle == 1)
                    {
                        span.handle0 = local - a;
                    }
                    else if(tool.editHandle == 2)
                    {
                        span.handle1 = local - b;
                    }
                    else
                    {
                        // The sag handle: the drop below the chord at the cursor's place along it sets the slack.
                        const float dx = b.x - a.x;
                        const float dz = b.z - a.z;
                        const float run = dx * dx + dz * dz;
                        const float t = run > 1e-8f ? (std::clamp)(((local.x - a.x) * dx + (local.z - a.z) * dz) / run, 0.0f, 1.0f) : 0.5f;
                        const float sag = a.y + (b.y - a.y) * t - local.y;
                        const float slack = SlackForSag(a, b, sag);
                        span.mode = slack > 1e-4f ? Threads::SpanMode::Hanging : Threads::SpanMode::Taut;
                        span.slack = slack;
                    }
                }
            }

            return true;
        }

        // Release: the whole drag is one edit.
        tool.editDragging = false;

        if(tool.editBefore && *tool.editDraft != *tool.editBefore)
        {
            CommitObjectThreadSet(scene, target->selection, tool.editBefore, tool.editDraft);
        }

        tool.editBefore.reset();
        tool.editDraft.reset();
        return true;
    }

    if(!clicked)
    {
        return false;
    }

    const auto screen = [&](const Vector3& local)
    {
        return ToScreen(viewProjection, Point(model, local), m_viewportImage.position, m_viewportImage.size);
    };

    // Ctrl-click on a span inserts an anchor there.
    if(io.KeyCtrl)
    {
        float best = ThreadsPickPixels;
        std::optional<std::pair<std::uint32_t, size_t>> hit;
        Vector3 position;

        for(const Threads::ThreadPath& path : data.paths)
        {
            for(size_t span = 0; span + 1 < path.anchors.size() && span < path.spans.size(); ++span)
            {
                const std::vector<Vector3> points = SampleSpan(data, path, span);

                for(size_t index = 0; index + 1 < points.size(); ++index)
                {
                    const auto a = screen(points[index]);
                    const auto b = screen(points[index + 1]);

                    if(a && b)
                    {
                        const float distance = SegmentDistance(screenMouse, *a, *b);

                        if(distance < best)
                        {
                            best = distance;
                            hit = std::make_pair(path.id, span);
                            position = PixelDistance(screenMouse, *a) < PixelDistance(screenMouse, *b) ? points[index] : points[index + 1];
                        }
                    }
                }
            }
        }

        if(hit)
        {
            ThreadSetComponent after = target->component;

            if(Threads::InsertAnchor(after.data, hit->first, hit->second, position))
            {
                CommitObjectThreadSet(scene, target->selection, target->component, after);
            }

            return true;
        }

        return false;
    }

    // Plain click: the nearest anchor, else the nearest sag or curve handle.
    float best = ThreadsPickPixels;
    std::uint32_t pickedPath = 0;
    std::optional<size_t> pickedAnchor;
    std::optional<size_t> pickedSpan;
    int pickedHandle = 0;
    Vector3 pickedLocal;

    for(const Threads::ThreadPath& path : data.paths)
    {
        for(size_t index = 0; index < path.anchors.size(); ++index)
        {
            const auto point = screen(path.anchors[index].position);

            if(point && PixelDistance(*point, screenMouse) < best)
            {
                best = PixelDistance(*point, screenMouse);
                pickedPath = path.id;
                pickedAnchor = index;
                pickedSpan.reset();
                pickedLocal = path.anchors[index].position;
            }
        }
    }

    if(!pickedAnchor)
    {
        for(const Threads::ThreadPath& path : data.paths)
        {
            for(size_t span = 0; span + 1 < path.anchors.size() && span < path.spans.size(); ++span)
            {
                std::array<std::pair<int, Vector3>, 2> handles{};
                size_t count = 0;

                if(path.spans[span].mode == Threads::SpanMode::Curve)
                {
                    handles[count++] = {1, path.anchors[span].position + path.spans[span].handle0};
                    handles[count++] = {2, path.anchors[span + 1].position + path.spans[span].handle1};
                }
                else if(!StyleOf(data, path.style).rigid)
                {
                    handles[count++] = {0, SagHandle(data, path, span)};
                }

                for(size_t index = 0; index < count; ++index)
                {
                    const auto point = screen(handles[index].second);

                    if(point && PixelDistance(*point, screenMouse) < best)
                    {
                        best = PixelDistance(*point, screenMouse);
                        pickedPath = path.id;
                        pickedSpan = span;
                        pickedHandle = handles[index].first;
                        pickedLocal = handles[index].second;
                    }
                }
            }
        }
    }

    // Run fill supports and ties are handles too (design 3.4, 3.5).
    std::optional<std::uint32_t> pickedFill;
    float pickedAlong = 0.0f;
    std::optional<std::uint32_t> pickedTie;

    for(const Threads::Tie& tie : data.ties)
    {
        const auto point = screen(tie.position);

        if(point && PixelDistance(*point, screenMouse) < best)
        {
            best = PixelDistance(*point, screenMouse);
            pickedTie = tie.id;
            pickedAnchor.reset();
            pickedSpan.reset();
            pickedLocal = tie.position;
        }
    }

    for(const Threads::ThreadFill& fill : data.fills)
    {
        for(const Threads::RunSupport& support : Threads::RunSupports(data, fill))
        {
            if(support.type == Threads::SupportType::Free)
            {
                continue;
            }

            const auto point = screen(support.point);

            if(point && PixelDistance(*point, screenMouse) < best)
            {
                best = PixelDistance(*point, screenMouse);
                pickedFill = fill.id;
                pickedAlong = support.along;
                pickedTie.reset();
                pickedAnchor.reset();
                pickedSpan.reset();
                pickedLocal = support.point;
            }
        }
    }

    if(!pickedAnchor && !pickedSpan && !pickedFill && !pickedTie)
    {
        tool.editAnchor.reset();
        tool.sagSpan.reset();
        tool.editFill.reset();
        tool.editTie.reset();

        // A click on a thread selects it (Shift adds or removes): fill threads by their index, paths and guides by id.
        float nearest = ThreadsPickPixels;
        std::optional<Threads::ThreadRef> thread;

        for(const Threads::ThreadPath& path : data.paths)
        {
            const std::vector<Vector3> points = Threads::SamplePath(path, StyleOf(data, path.style));

            for(size_t index = 0; index + 1 < points.size(); ++index)
            {
                const auto a = screen(points[index]);
                const auto b = screen(points[index + 1]);

                if(a && b && SegmentDistance(screenMouse, *a, *b) < nearest)
                {
                    nearest = SegmentDistance(screenMouse, *a, *b);
                    thread = Threads::ThreadRef{false, path.id, 0};
                }
            }
        }

        for(const auto& [ref, points] : ThreadsFillThreads(data))
        {
            for(size_t index = 0; index + 1 < points.size(); ++index)
            {
                const auto a = screen(points[index]);
                const auto b = screen(points[index + 1]);

                if(a && b && SegmentDistance(screenMouse, *a, *b) < nearest)
                {
                    nearest = SegmentDistance(screenMouse, *a, *b);
                    thread = ref;
                }
            }
        }

        if(!thread)
        {
            // Nothing of the set under the cursor: the click selects objects as usual.
            if(!io.KeyShift)
            {
                tool.selectedThreads.clear();
            }

            return false;
        }

        tool.editObject = targetID;
        auto& selected = tool.selectedThreads;
        const auto found = std::find(selected.begin(), selected.end(), *thread);

        if(!io.KeyShift)
        {
            selected = {*thread};
        }
        else if(found != selected.end())
        {
            selected.erase(found);
        }
        else
        {
            selected.push_back(*thread);
        }

        return true;
    }

    tool.editObject = targetID;
    tool.editPath = pickedPath;
    tool.editAnchor = pickedAnchor;
    tool.sagSpan = pickedSpan;
    tool.editHandle = pickedHandle;
    tool.editFill = pickedFill;
    tool.editAlong = pickedAlong;
    tool.editTie = pickedTie;
    tool.editDragging = true;
    tool.editBefore = target->component;
    tool.editDraft = target->component;
    tool.dragPlanePoint = Point(model, pickedLocal);
    Vector3 normal = CameraForward(camera);

    if(pickedSpan && pickedHandle == 0)
    {
        // The sag moves vertically: a vertical plane facing the camera.
        normal = Vector3{normal.x, 0.0f, normal.z}.Normalized();

        if(!FiniteVector(normal) || normal.Length() < 0.5f)
        {
            normal = {0.0f, 0.0f, 1.0f};
        }
    }

    tool.dragPlaneNormal = normal;
    return true;
}

bool Editor::HandleThreadsDelete(IDemoScene& scene)
{
    if(!m_threads.windowOpen || m_threads.tool != ThreadsTool::Edit || m_threads.editDragging ||
        (!m_threads.editAnchor && !m_threads.editFill && !m_threads.editTie))
    {
        return false;
    }

    const auto target = ResolveThreadsTarget(scene);

    if(!target || target->selection.objectID != m_threads.editObject)
    {
        return false;
    }

    ThreadSetComponent after = target->component;

    // Delete removes the picked anchor, support (kept removed across rerolls) or tie (untie).
    const bool changed = m_threads.editAnchor ? Threads::RemoveAnchor(after.data, m_threads.editPath, *m_threads.editAnchor) :
        m_threads.editFill ? Threads::RemoveSupport(after.data, *m_threads.editFill, m_threads.editAlong) :
        Threads::RemoveTie(after.data, *m_threads.editTie);

    if(changed)
    {
        CommitObjectThreadSet(scene, target->selection, target->component, after);
    }

    m_threads.editAnchor.reset();
    m_threads.editFill.reset();
    m_threads.editTie.reset();
    return true;
}

std::optional<std::pair<SceneObjectMetadata, std::uint32_t>> Editor::PickThreadPath(const IDemoScene& scene, ImVec2 mouse,
    float maxPixels) const
{
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);

    if(!owner || !owner->m_runtime || !owner->m_runtime->GetFileScene().HasDocument())
    {
        return std::nullopt;
    }

    const auto& mapping = owner->m_runtime->GetObjectMapping().idToRuntimeIndex;
    const auto& slots = owner->m_runtime->GetScene().GetSlots();
    const Camera& camera = scene.GetViewSettings().GetCamera();
    const Matrix4 viewProjection = camera.GetProjectionMatrix() * camera.GetViewMatrix();
    float best = maxPixels;
    std::string bestObject;
    std::uint32_t bestPath = 0;

    owner->m_runtime->ForEachAuthored(&SceneObjectDocument::threadSet, "thread pick",
        [&](const std::string& objectID, const ThreadSetComponent& component)
    {
        const auto found = mapping.find(objectID);

        if(!component.enabled || found == mapping.end() || found->second >= slots.size())
        {
            return true;
        }

        const Matrix4 model = slots[found->second].GetPresentationTransform().currentModel;

        for(const Threads::ThreadPath& path : component.data.paths)
        {
            if(path.guide)
            {
                continue;
            }

            const std::vector<Vector3> points = Threads::SamplePath(path, StyleOf(component.data, path.style));
            std::optional<ImVec2> previous;

            for(const Vector3& point : points)
            {
                const auto current = ToScreen(viewProjection, Point(model, point), m_viewportImage.position, m_viewportImage.size);

                if(previous && current)
                {
                    const float distance = SegmentDistance(mouse, *previous, *current);

                    if(distance < best)
                    {
                        best = distance;
                        bestObject = objectID;
                        bestPath = path.id;
                    }
                }

                previous = current;
            }
        }

        return true;
    });

    if(bestObject.empty())
    {
        return std::nullopt;
    }

    auto metadata = owner->GetObjectMetadata(std::string_view(bestObject));

    if(!metadata)
    {
        return std::nullopt;
    }

    return std::make_pair(std::move(*metadata), bestPath);
}

bool Editor::DropMaterialOnThread(IDemoScene& scene, ImVec2 mouse, const std::string& materialReference, bool deliver,
    std::string& error)
{
    const auto picked = PickThreadPath(scene, mouse, ThreadsPickPixels);
    const auto target = ResolveThreadsTarget(scene);

    if(!picked && target && !target->component.data.fills.empty())
    {
        // A fill thread of the selected set: its own override, or with Alt a new entry in the fill's material mix.
        const Camera& camera = scene.GetViewSettings().GetCamera();
        const Matrix4 viewProjection = camera.GetProjectionMatrix() * camera.GetViewMatrix();
        float best = ThreadsPickPixels;
        std::optional<Threads::ThreadRef> thread;

        for(const auto& [ref, points] : ThreadsFillThreads(target->component.data))
        {
            std::optional<ImVec2> previous;

            for(const Vector3& point : points)
            {
                const auto current = ToScreen(viewProjection, Point(target->model, point), m_viewportImage.position, m_viewportImage.size);

                if(previous && current && SegmentDistance(mouse, *previous, *current) < best)
                {
                    best = SegmentDistance(mouse, *previous, *current);
                    thread = ref;
                }

                previous = current;
            }
        }

        if(!thread)
        {
            return false;
        }

        const bool toMix = ImGui::GetIO().KeyAlt;
        ImGui::SetTooltip(toMix ? "Add this material to the fill's material mix" : "Set this fill thread's material (Alt: add to the fill's mix)");

        if(!deliver)
        {
            return true;
        }

        ThreadSetComponent after = target->component;
        Threads::ThreadFill* fill = Threads::FindFill(after.data, thread->id);

        if(!fill)
        {
            error = "The fill is gone.";
            return true;
        }

        if(toMix)
        {
            fill->materialMix.push_back({materialReference, 1.0f});
        }
        else
        {
            auto entry = std::find_if(fill->threadOverrides.begin(), fill->threadOverrides.end(),
                [&](const Threads::FillThreadOverride& value) { return value.index == thread->index; });

            if(entry == fill->threadOverrides.end())
            {
                fill->threadOverrides.push_back({thread->index, materialReference, false});
            }
            else
            {
                entry->material = materialReference;
            }
        }

        if(!CommitObjectThreadSet(scene, target->selection, target->component, after))
        {
            error = m_threads.status;
        }

        return true;
    }

    if(!picked)
    {
        return false;
    }

    if(!target || target->selection.objectID != picked->first.objectID)
    {
        error = "Select this Thread Set to drop a material on its threads.";
        return true;
    }

    const bool wholeStyle = ImGui::GetIO().KeyAlt;
    ImGui::SetTooltip(wholeStyle ? "Set the material of this thread's style" : "Set this thread's material (Alt: its style's)");

    if(!deliver)
    {
        return true;
    }

    ThreadSetComponent after = target->component;
    Threads::ThreadPath* path = Threads::FindEditablePath(after.data, picked->second);

    if(!path)
    {
        error = "The thread is gone.";
        return true;
    }

    if(wholeStyle && path->style < after.data.styles.size())
    {
        after.data.styles[path->style].material = materialReference;
    }
    else
    {
        path->material = materialReference;
    }

    if(!CommitObjectThreadSet(scene, target->selection, target->component, after))
    {
        error = m_threads.status;
    }

    return true;
}

void Editor::DrawThreadsOverlay(const IDemoScene& scene, ImDrawList& draw, const Matrix4& viewProjection, ImVec2 origin,
    ImVec2 size) const
{
    if(!m_threads.windowOpen)
    {
        return;
    }

    const auto screen = [&](const Vector3& world)
    {
        return ToScreen(viewProjection, world, origin, size);
    };
    const auto line = [&](const Vector3& a, const Vector3& b, ImU32 color, float thickness)
    {
        const auto segment = ViewportLineClip::Project(viewProjection, a, b, {origin.x, origin.y}, {size.x, size.y});

        if(segment)
        {
            draw.AddLine(ImVec2(segment->start[0], segment->start[1]), ImVec2(segment->end[0], segment->end[1]), color, thickness);
        }
    };

    const auto target = ResolveThreadsTarget(scene);

    if(target)
    {
        // During an edit drag the draft is drawn: the meshes follow when the drag is committed.
        const ThreadSetComponent& shown =
            m_threads.editDragging && m_threads.editDraft && m_threads.editObject == target->selection.objectID ?
            *m_threads.editDraft : target->component;
        const Threads::ThreadSetData& data = shown.data;
        const bool editing = m_threads.tool == ThreadsTool::Edit;

        for(const Threads::ThreadPath& path : data.paths)
        {
            const bool active = editing && m_threads.editObject == target->selection.objectID && m_threads.editPath == path.id;
            const ImU32 color = path.guide ? IM_COL32(255, 200, 80, 200) : active ? IM_COL32(255, 205, 90, 240) :
                IM_COL32(90, 210, 255, 170);
            const std::vector<Vector3> points = Threads::SamplePath(path, StyleOf(data, path.style));

            for(size_t index = 0; index + 1 < points.size(); ++index)
            {
                line(Point(target->model, points[index]), Point(target->model, points[index + 1]), color, path.guide ? 2.0f : 1.0f);
            }

            if(!editing)
            {
                continue;
            }

            for(size_t index = 0; index < path.anchors.size(); ++index)
            {
                if(const auto point = screen(Point(target->model, path.anchors[index].position)))
                {
                    const bool selected = active && m_threads.editAnchor == index;
                    draw.AddCircleFilled(*point, selected ? 5.0f : 4.0f, selected ? IM_COL32(255, 205, 90, 255) : IM_COL32(240, 240, 240, 230), 10);
                    draw.AddCircle(*point, selected ? 5.0f : 4.0f, IM_COL32(10, 10, 10, 220), 10, 1.0f);
                }
            }

            for(size_t span = 0; span + 1 < path.anchors.size() && span < path.spans.size(); ++span)
            {
                const Threads::Span& value = path.spans[span];

                if(value.mode == Threads::SpanMode::Curve)
                {
                    const Vector3 a = Point(target->model, path.anchors[span].position);
                    const Vector3 b = Point(target->model, path.anchors[span + 1].position);
                    const Vector3 h0 = Point(target->model, path.anchors[span].position + value.handle0);
                    const Vector3 h1 = Point(target->model, path.anchors[span + 1].position + value.handle1);
                    line(a, h0, IM_COL32(200, 200, 200, 160), 1.0f);
                    line(b, h1, IM_COL32(200, 200, 200, 160), 1.0f);

                    for(const Vector3& handle : {h0, h1})
                    {
                        if(const auto point = screen(handle))
                        {
                            draw.AddRectFilled(ImVec2(point->x - 3.5f, point->y - 3.5f), ImVec2(point->x + 3.5f, point->y + 3.5f),
                                IM_COL32(200, 200, 255, 230));
                        }
                    }
                }
                else if(!StyleOf(data, path.style).rigid)
                {
                    if(const auto point = screen(Point(target->model, SagHandle(data, path, span))))
                    {
                        const ImVec2 top(point->x, point->y - 5.0f), right(point->x + 5.0f, point->y);
                        const ImVec2 bottom(point->x, point->y + 5.0f), left(point->x - 5.0f, point->y);
                        draw.AddQuadFilled(top, right, bottom, left, IM_COL32(140, 255, 160, 220));
                    }
                }
            }
        }
    }

    if(target && m_threads.tool == ThreadsTool::Edit)
    {
        const ThreadSetComponent& shown =
            m_threads.editDragging && m_threads.editDraft && m_threads.editObject == target->selection.objectID ?
            *m_threads.editDraft : target->component;
        const Threads::ThreadSetData& data = shown.data;
        const auto isSelected = [&](const Threads::ThreadRef& ref)
        {
            return m_threads.editObject == target->selection.objectID &&
                std::find(m_threads.selectedThreads.begin(), m_threads.selectedThreads.end(), ref) != m_threads.selectedThreads.end();
        };

        // Selected threads drawn over in the selection color.
        for(const Threads::ThreadPath& path : data.paths)
        {
            if(isSelected({false, path.id, 0}))
            {
                const std::vector<Vector3> points = Threads::SamplePath(path, StyleOf(data, path.style));

                for(size_t index = 0; index + 1 < points.size(); ++index)
                {
                    line(Point(target->model, points[index]), Point(target->model, points[index + 1]), IM_COL32(255, 120, 220, 255), 2.5f);
                }
            }
        }

        if(!m_threads.selectedThreads.empty())
        {
            for(const auto& [ref, points] : ThreadsFillThreads(data))
            {
                if(isSelected(ref))
                {
                    for(size_t index = 0; index + 1 < points.size(); ++index)
                    {
                        line(Point(target->model, points[index]), Point(target->model, points[index + 1]), IM_COL32(255, 120, 220, 255), 2.5f);
                    }
                }
            }
        }

        // Run fill supports: orange squares; ties: yellow rings.
        for(const Threads::ThreadFill& fill : data.fills)
        {
            for(const Threads::RunSupport& support : Threads::RunSupports(data, fill))
            {
                if(support.type == Threads::SupportType::Free)
                {
                    continue;
                }

                if(const auto point = screen(Point(target->model, support.point)))
                {
                    const bool picked = m_threads.editFill == fill.id && std::fabs(m_threads.editAlong - support.along) < 1e-4f;
                    const float half = picked ? 5.0f : 4.0f;
                    draw.AddRectFilled(ImVec2(point->x - half, point->y - half), ImVec2(point->x + half, point->y + half),
                        picked ? IM_COL32(255, 205, 90, 255) : IM_COL32(255, 150, 60, 230));
                    draw.AddRect(ImVec2(point->x - half, point->y - half), ImVec2(point->x + half, point->y + half), IM_COL32(10, 10, 10, 220));
                }
            }
        }

        for(const Threads::Tie& tie : data.ties)
        {
            if(const auto point = screen(Point(target->model, tie.position)))
            {
                const bool picked = m_threads.editTie == tie.id;
                draw.AddCircle(*point, picked ? 7.0f : 6.0f, IM_COL32(10, 10, 10, 220), 14, 4.0f);
                draw.AddCircle(*point, picked ? 7.0f : 6.0f, picked ? IM_COL32(255, 205, 90, 255) : IM_COL32(255, 240, 80, 240), 14, 2.0f);
            }
        }
    }

    // Previews of the gesture in progress.
    const ImU32 preview = IM_COL32(255, 255, 255, 220);

    if(m_threads.tool == ThreadsTool::Drag && m_threads.cursor)
    {
        const Vector3 start = m_threads.dragging ? m_threads.dragStart : m_threads.chainFrom.value_or(*m_threads.cursor);

        if(m_threads.dragging || m_threads.chainFrom)
        {
            const float tautness = m_threads.tautness;
            const auto sampled = Threads::SampleCatenary(start, *m_threads.cursor, Threads::TautnessToSlack(tautness), 24);

            for(size_t index = 0; index + 1 < sampled.size(); ++index)
            {
                line(sampled[index], sampled[index + 1], preview, 1.5f);
            }
        }
    }

    if(m_threads.tool == ThreadsTool::Line)
    {
        for(size_t index = 0; index + 1 < m_threads.linePoints.size(); ++index)
        {
            line(m_threads.linePoints[index], m_threads.linePoints[index + 1], preview, 1.5f);
        }

        if(m_threads.cursor && !m_threads.linePoints.empty())
        {
            if(m_threads.orthogonal)
            {
                Vector3 from = m_threads.linePoints.back();

                for(const Vector3& corner : Threads::OrthogonalRoute(from, *m_threads.cursor))
                {
                    line(from, corner, IM_COL32(255, 255, 255, 140), 1.0f);
                    from = corner;
                }
            }
            else
            {
                line(m_threads.linePoints.back(), *m_threads.cursor, IM_COL32(255, 255, 255, 140), 1.0f);
            }
        }

        for(const Vector3& point : m_threads.linePoints)
        {
            if(const auto at = screen(point))
            {
                draw.AddCircleFilled(*at, 3.5f, preview, 8);
            }
        }
    }

    if(m_threads.tool != ThreadsTool::Select && m_threads.tool != ThreadsTool::Edit && m_threads.cursor)
    {
        if(const auto at = screen(*m_threads.cursor))
        {
            draw.AddCircle(*at, 5.0f, IM_COL32(255, 255, 255, 230), 12, 1.5f);
        }
    }
}

void Editor::DrawThreadsWindow(IDemoScene& scene)
{
    if(!m_threads.windowOpen)
    {
        return;
    }

    ImGui::SetNextWindowSize(ImVec2(340.0f, 460.0f), ImGuiCond_FirstUseEver);

    if(!ImGui::Begin("Threads", &m_threads.windowOpen))
    {
        ImGui::End();
        return;
    }

    if(!m_threads.windowOpen)
    {
        ResetThreadsTool();
    }

    const auto target = ResolveThreadsTarget(scene);

    if(target)
    {
        InspectorLayout::Text("Thread Set: %s", target->selection.name.c_str());
    }
    else
    {
        ImGui::TextWrapped("No Thread Set selected: the first thread you draw creates one.");
    }

    ImGui::Separator();
    int toolIndex = static_cast<int>(m_threads.tool);
    const ThreadsTool before = m_threads.tool;
    ImGui::RadioButton("Select", &toolIndex, static_cast<int>(ThreadsTool::Select));
    ImGui::SameLine();
    ImGui::RadioButton("Drag", &toolIndex, static_cast<int>(ThreadsTool::Drag));
    ImGui::SameLine();
    ImGui::RadioButton("Line", &toolIndex, static_cast<int>(ThreadsTool::Line));
    ImGui::SameLine();
    ImGui::RadioButton("Edit", &toolIndex, static_cast<int>(ThreadsTool::Edit));
    m_threads.tool = static_cast<ThreadsTool>(toolIndex);

    if(m_threads.tool != before)
    {
        const bool open = m_threads.windowOpen;
        const ThreadsTool chosen = m_threads.tool;
        ResetThreadsTool();
        m_threads.windowOpen = open;
        m_threads.tool = chosen;
    }

    const Threads::ThreadSetData defaults;
    const Threads::ThreadSetData& data = target ? target->component.data : defaults;
    m_threads.style = (std::min)(m_threads.style, static_cast<std::uint32_t>(data.styles.size() - 1));

    if(InspectorLayout::BeginCombo("Style", data.styles[m_threads.style].name.c_str()))
    {
        for(std::uint32_t index = 0; index < data.styles.size(); ++index)
        {
            ImGui::PushID(static_cast<int>(index));

            if(ImGui::Selectable(data.styles[index].name.c_str(), index == m_threads.style))
            {
                m_threads.style = index;
            }

            ImGui::PopID();
        }

        ImGui::EndCombo();
    }

    const Threads::ThreadStyle& style = data.styles[m_threads.style];

    switch(m_threads.tool)
    {
    case ThreadsTool::Select:
        ImGui::TextWrapped("Pick a tool to draw or edit threads. Select leaves the viewport to normal picking.");
        break;
    case ThreadsTool::Drag:
        ImGui::BeginDisabled(style.rigid);
        SliderInput::SliderFloat("Tautness", &m_threads.tautness, 0.0f, 1.0f, "%.2f");
        ImGui::EndDisabled();
        ImGui::TextWrapped("Drag from surface to surface to hang a thread. Mouse wheel while dragging: tautness. "
            "Hold Shift on release to continue the thread from its end. Esc ends the chain.");
        break;
    case ThreadsTool::Line:
        InspectorLayout::Checkbox("Guide (rail or route, not drawn)", &m_threads.guide);
        InspectorLayout::Checkbox("Angle snap", &m_threads.angleSnap);

        if(m_threads.angleSnap)
        {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(80.0f);
            InspectorLayout::Combo("##Step", &m_threads.angleStep, "90\xC2\xB0\00045\xC2\xB0\00015\xC2\xB0\0");
        }

        InspectorLayout::Checkbox("Orthogonal routing", &m_threads.orthogonal);
        ImGui::TextWrapped("Click to place points; double-click or Enter finishes, Backspace removes the last point, Esc cancels. "
            "Ctrl snaps to the grid, Shift keeps a segment horizontal or vertical.");
        InspectorLayout::Text("Points: %zu", m_threads.linePoints.size());
        break;
    case ThreadsTool::Edit:
        ImGui::TextWrapped("Drag an anchor to move it, a green diamond to change the sag, a square to shape a curve. "
            "Ctrl-click a thread to add an anchor; Delete removes the selected anchor, support or tie. Ctrl snaps moves to the grid. "
            "Click threads to select them (Shift adds) for the fill and tie buttons below.");

        if(target)
        {
            const bool mine = m_threads.editObject == target->selection.objectID;
            std::vector<std::uint32_t> paths;
            size_t threads = 0;

            for(const Threads::ThreadRef& ref : m_threads.selectedThreads)
            {
                if(mine && !ref.fromFill)
                {
                    paths.push_back(ref.id);
                }

                threads += mine ? 1 : 0;
            }

            InspectorLayout::Text("Selected: %zu threads (%zu drawn paths)", threads, paths.size());
            const auto run = [&](const char* label, bool enabled, const char* tooltip, const auto& edit)
            {
                ImGui::BeginDisabled(!enabled);
                const bool pressed = InspectorLayout::Button(label);
                ImGui::EndDisabled();

                if(ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                {
                    ImGui::SetTooltip("%s", tooltip);
                }

                if(pressed)
                {
                    ThreadSetComponent after = target->component;

                    if(edit(after.data) && CommitObjectThreadSet(scene, target->selection, target->component, after))
                    {
                        m_threads.selectedThreads.clear();
                    }
                }
            };
            const std::uint32_t style = m_threads.style;
            run("Bundle", paths.size() == 1, "Many threads around the selected path (it becomes the bundle's guide).",
                [&](Threads::ThreadSetData& edited) { return Threads::AddFill(edited, Threads::FillKind::Bundle, style, paths[0]).has_value(); });
            ImGui::SameLine();
            run("Tangle", paths.size() == 2, "Threads between the two selected rails (drawn paths become rails).",
                [&](Threads::ThreadSetData& edited)
            {
                return Threads::AddFill(edited, Threads::FillKind::Tangle, style, paths[0], paths[1]).has_value();
            });
            ImGui::SameLine();
            run("Run", paths.size() == 1, "A canopy of threads along the selected route, held by supports.",
                [&](Threads::ThreadSetData& edited) { return Threads::AddFill(edited, Threads::FillKind::Run, style, paths[0]).has_value(); });
            ImGui::SameLine();
            const std::vector<Threads::ThreadRef> members = mine ? m_threads.selectedThreads : std::vector<Threads::ThreadRef>{};
            run("Tie", members.size() >= 2, "Ties the selected threads where they come closest; drag the yellow ring to move it.",
                [&](Threads::ThreadSetData& edited) { return Threads::TieThreads(edited, members).has_value(); });
        }
        break;
    }

    ImGui::TextWrapped("Drop a material from the Asset Browser onto a thread of the selected set to override its material "
        "(hold Alt for the whole style).");
    ImGui::Separator();
    InspectorLayout::Text("Sets %zu, cells %zu, threads %zu", m_threadsStatistics.sets, m_threadsStatistics.cells, m_threadsStatistics.threads);
    InspectorLayout::Text("Triangles %zu, last generation %.1f ms", m_threadsStatistics.triangles, m_threadsStatistics.lastGenerationMs);

    if(!m_threads.status.empty())
    {
        ImGui::Separator();
        InspectorLayout::TextLine("%s", m_threads.status.c_str());
    }

    ImGui::End();
}

void Editor::DrawObjectThreadSetControls(IDemoScene& scene)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);

    if(!owner)
    {
        return;
    }

    SceneObjectMetadata selection;
    SceneObjectDocument object;

    if(!InspectSelection(*owner, selection, object) || !object.threadSet)
    {
        return;
    }

    const ThreadSetComponent& current = *object.threadSet;

    // The draft holds edits in progress; a new target or an outside change (undo, a tool) starts it again.
    if(!m_threadSetDraft || m_threadSetDraftObject != selection.objectID || m_threadSetDraftBase != current)
    {
        m_threadSetDraft = current;
        m_threadSetDraftBase = current;
        m_threadSetDraftObject = selection.objectID;
    }

    ThreadSetComponent& draft = *m_threadSetDraft;
    Threads::ThreadSetData& data = draft.data;
    const bool blocked = !ResolveComponentEditTarget(scene, selection);
    bool commit = false;
    const auto edited = [&commit](bool changedNow)
    {
        // Drags and fields commit when released; checkboxes, combos and buttons at once.
        if(changedNow || ImGui::IsItemDeactivatedAfterEdit())
        {
            commit = true;
        }
    };

    ImGui::PushID(static_cast<int>(m_historyEpoch));
    ImGui::PushID(selection.objectID.c_str());
    ImGui::PushID("ThreadSet");
    ImGui::Separator();
    InspectorLayout::TextUnformatted("Thread Set");
    ImGui::SameLine();
    ImGui::BeginDisabled(blocked);

    if(InspectorLayout::SmallButton("..."))
    {
        ImGui::OpenPopup("ThreadSetManagement");
    }

    ImGui::EndDisabled();

    if(ImGui::BeginPopup("ThreadSetManagement"))
    {
        if(ImGui::MenuItem("Remove Component") && CommitObjectThreadSet(scene, selection, current, std::nullopt))
        {
            ImGui::EndPopup();
            ImGui::PopID();
            ImGui::PopID();
            ImGui::PopID();
            return;
        }

        ImGui::EndPopup();
    }

    ImGui::BeginDisabled(blocked);
    InspectorLayout::Checkbox("Enabled", &draft.enabled);
    edited(ImGui::IsItemEdited());
    ImGui::SameLine();

    if(InspectorLayout::Button("Edit Threads..."))
    {
        m_threads.windowOpen = true;
        m_threads.tool = ThreadsTool::Edit;
    }

    size_t hidden = 0;

    for(const Threads::ThreadPath& path : data.paths)
    {
        hidden += path.guide ? 1 : 0;
    }

    InspectorLayout::Text("%zu threads, %zu guides, %zu fills, %zu ties", data.paths.size() - hidden, hidden, data.fills.size(), data.ties.size());

    if(InspectorLayout::TreeNode("Styles"))
    {
        std::optional<size_t> removeStyle;

        for(size_t index = 0; index < data.styles.size(); ++index)
        {
            Threads::ThreadStyle& style = data.styles[index];
            ImGui::PushID(static_cast<int>(index));

            if(InspectorLayout::TreeNode("##Style", "%s", style.name.c_str()))
            {
                InputName("Name", style.name);
                edited(false);
                InspectorLayout::DragFloat("Radius (m)", &style.radius, 0.0005f, 0.0005f, 2.0f, "%.4f");
                edited(false);
                InspectorLayout::TextLine("Material: %s", style.material.empty() ? "(default)" : style.material.c_str());

                if(!style.material.empty())
                {
                    ImGui::SameLine();

                    if(InspectorLayout::SmallButton("Clear"))
                    {
                        style.material.clear();
                        commit = true;
                    }
                }

                InspectorLayout::Checkbox("Rigid (pipe, conduit)", &style.rigid);
                edited(ImGui::IsItemEdited());

                if(style.rigid)
                {
                    InspectorLayout::DragFloat("Bend radius (m)", &style.bendRadius, 0.005f, 0.0f, 10.0f, "%.3f");
                    edited(false);
                }
                else
                {
                    int mode = static_cast<int>(style.defaultSpanMode);
                    edited(InspectorLayout::Combo("Default span", &mode, "Taut\0Hanging\0Curve\0"));
                    style.defaultSpanMode = static_cast<Threads::SpanMode>(mode);
                    float tautness = Threads::SlackToTautness(style.defaultSlack);

                    if(SliderInput::SliderFloat("Default tautness", &tautness, 0.0f, 1.0f, "%.2f"))
                    {
                        style.defaultSlack = Threads::TautnessToSlack(tautness);
                    }

                    edited(false);
                    InspectorLayout::DragFloat("Waviness", &style.waviness, 0.001f, 0.0f, 1.0f, "%.3f");
                    edited(false);
                }

                int detail = static_cast<int>(style.detail.preset);
                edited(InspectorLayout::Combo("Detail", &detail, "Low\0Medium\0High\0Custom\0"));
                style.detail.preset = static_cast<Threads::DetailPreset>(detail);
                InspectorLayout::Checkbox("Cast shadows", &style.castShadows);
                edited(ImGui::IsItemEdited());
                InspectorLayout::Checkbox("Visible in reflections", &style.visibleInReflections);
                edited(ImGui::IsItemEdited());
                const bool used = std::any_of(data.paths.begin(), data.paths.end(),
                    [index](const Threads::ThreadPath& path) { return path.style == index; }) ||
                    std::any_of(data.fills.begin(), data.fills.end(),
                    [index](const Threads::ThreadFill& fill) { return fill.style == index; });
                ImGui::BeginDisabled(used || data.styles.size() == 1);

                if(InspectorLayout::SmallButton("Remove Style"))
                {
                    removeStyle = index;
                }

                ImGui::EndDisabled();
                ImGui::TreePop();
            }

            ImGui::PopID();
        }

        if(removeStyle)
        {
            const auto removed = static_cast<std::uint32_t>(*removeStyle);
            data.styles.erase(data.styles.begin() + static_cast<std::ptrdiff_t>(*removeStyle));

            for(Threads::ThreadPath& path : data.paths)
            {
                path.style -= path.style > removed ? 1 : 0;
            }

            for(Threads::ThreadFill& fill : data.fills)
            {
                fill.style -= fill.style > removed ? 1 : 0;
            }

            commit = true;
        }

        if(InspectorLayout::SmallButton("Add Style"))
        {
            Threads::ThreadStyle style;
            style.name = "Style " + std::to_string(data.styles.size() + 1);
            data.styles.push_back(style);
            commit = true;
        }

        ImGui::TreePop();
    }

    if(InspectorLayout::TreeNode("Threads"))
    {
        std::optional<std::uint32_t> removePath;

        for(Threads::ThreadPath& path : data.paths)
        {
            ImGui::PushID(static_cast<int>(path.id));
            const Threads::ThreadStyle& style = StyleOf(data, path.style);

            if(InspectorLayout::TreeNode("##Path", "%s %u (%s, %zu anchors)", path.guide ? "Guide" : "Thread", path.id, style.name.c_str(),
                path.anchors.size()))
            {
                if(InspectorLayout::BeginCombo("Style", style.name.c_str()))
                {
                    for(std::uint32_t index = 0; index < data.styles.size(); ++index)
                    {
                        ImGui::PushID(static_cast<int>(index));

                        if(ImGui::Selectable(data.styles[index].name.c_str(), index == path.style))
                        {
                            path.style = index;
                            commit = true;
                        }

                        ImGui::PopID();
                    }

                    ImGui::EndCombo();
                }

                InspectorLayout::DragFloat("Radius override (m)", &path.radius, 0.0005f, 0.0f, 2.0f, path.radius > 0.0f ? "%.4f" : "style");
                edited(false);
                InspectorLayout::TextLine("Material: %s", path.material.empty() ? "(style)" : path.material.c_str());

                if(!path.material.empty())
                {
                    ImGui::SameLine();

                    if(InspectorLayout::SmallButton("Clear"))
                    {
                        path.material.clear();
                        commit = true;
                    }
                }

                InspectorLayout::Checkbox("Guide", &path.guide);
                edited(ImGui::IsItemEdited());

                for(size_t span = 0; span < path.spans.size(); ++span)
                {
                    Threads::Span& value = path.spans[span];
                    ImGui::PushID(static_cast<int>(span));
                    int mode = static_cast<int>(value.mode);
                    ImGui::SetNextItemWidth(90.0f);

                    if(InspectorLayout::Combo("##Mode", &mode, "Taut\0Hanging\0Curve\0"))
                    {
                        const auto chosen = static_cast<Threads::SpanMode>(mode);

                        if(chosen == Threads::SpanMode::Curve && value.mode != Threads::SpanMode::Curve && span + 1 < path.anchors.size())
                        {
                            // Handles start a third of the way along, so the curve begins straight.
                            const Vector3 chord = path.anchors[span + 1].position - path.anchors[span].position;
                            value.handle0 = chord * (1.0f / 3.0f);
                            value.handle1 = chord * (-1.0f / 3.0f);
                        }

                        value.mode = chosen;
                        commit = true;
                    }

                    if(value.mode == Threads::SpanMode::Hanging)
                    {
                        ImGui::SameLine();
                        float tautness = Threads::SlackToTautness(value.slack);
                        ImGui::SetNextItemWidth(-1.0f);

                        if(SliderInput::SliderFloat("##Tautness", &tautness, 0.0f, 1.0f, "tautness %.2f"))
                        {
                            value.slack = Threads::TautnessToSlack(tautness);
                        }

                        edited(false);
                    }
                    else
                    {
                        ImGui::SameLine();
                        InspectorLayout::TextUnformatted(SpanModeLabel(value.mode));
                    }

                    ImGui::PopID();
                }

                if(InspectorLayout::SmallButton(path.guide ? "Remove Guide" : "Remove Thread"))
                {
                    removePath = path.id;
                }

                ImGui::TreePop();
            }

            ImGui::PopID();
        }

        if(removePath)
        {
            Threads::RemovePath(data, *removePath);
            commit = true;
        }

        ImGui::TreePop();
    }

    FillAndTieRows(data, commit, m_threads.rerollAsk);

    // Settle (design 3.7): drapes the threads on the scene and each other in the background; the result goes to a .strands file.
    ImGui::SeparatorText("Settle");
    int settleMode = static_cast<int>(data.settleMode);
    ImGui::SetNextItemWidth(140.0f);
    edited(InspectorLayout::Combo("Mode", &settleMode, "Sequential\0Full\0"));
    data.settleMode = static_cast<Threads::SettleMode>(settleMode);

    // T17: objects whose triangles Settle ignores.
    if(InspectorLayout::TreeNode("Ignored by Settle", "Ignored by Settle (%zu)", data.settleIgnore.size()))
    {
        std::optional<size_t> removeIgnore;

        for(size_t index = 0; index < data.settleIgnore.size(); ++index)
        {
            ImGui::PushID(static_cast<int>(index));
            const auto metadata = owner->GetObjectMetadata(std::string_view(data.settleIgnore[index]));
            InspectorLayout::TextUnformatted(metadata ? metadata->name.c_str() : "(missing object)");
            ImGui::SameLine();

            if(InspectorLayout::SmallButton("x"))
            {
                removeIgnore = index;
            }

            ImGui::PopID();
        }

        if(removeIgnore)
        {
            data.settleIgnore.erase(data.settleIgnore.begin() + static_cast<std::ptrdiff_t>(*removeIgnore));
            commit = true;
        }

        if(InspectorLayout::BeginCombo("Add", "Pick an object..."))
        {
            const auto& slots = scene.GetScene().GetSlots();

            for(size_t index = 0; index < slots.size(); ++index)
            {
                if(scene.GetScene().IsRuntimeSlot(index) || !slots[index].GetMesh() || index == selection.runtimeIndex)
                {
                    continue;
                }

                const auto metadata = owner->GetObjectMetadata(static_cast<RenderObjectID>(index));

                if(!metadata || std::find(data.settleIgnore.begin(), data.settleIgnore.end(), metadata->objectID) != data.settleIgnore.end())
                {
                    continue;
                }

                ImGui::PushID(static_cast<int>(index));

                if(ImGui::Selectable(metadata->name.c_str()))
                {
                    data.settleIgnore.push_back(metadata->objectID);
                    commit = true;
                }

                ImGui::PopID();
            }

            ImGui::EndCombo();
        }

        ImGui::TreePop();
    }

    if(m_threadSettle && !m_threadSettle->shapes)
    {
        const float done = m_threadSettle->total ? static_cast<float>(m_threadSettle->progress->threadsDone.load()) /
            static_cast<float>(m_threadSettle->total) : 0.0f;
        char overlay[96];
        std::snprintf(overlay, sizeof(overlay), "Settling %s: %u of %zu", m_threadSettle->objectName.c_str(),
            m_threadSettle->progress->threadsDone.load(), m_threadSettle->total);
        ImGui::ProgressBar((std::min)(done, 1.0f), ImVec2(-1.0f, 0.0f), overlay);

        if(InspectorLayout::SmallButton("Cancel Settle"))
        {
            m_threadSettle->progress->cancel = true;
        }
    }
    else
    {
        ImGui::BeginDisabled(m_threadSettle != nullptr || (data.paths.empty() && data.fills.empty()));

        if(InspectorLayout::Button("Settle"))
        {
            StartThreadSettle(scene);
        }

        ImGui::EndDisabled();

        if(!data.strandsFile.empty())
        {
            ImGui::SameLine();

            if(InspectorLayout::SmallButton("Clear Settle"))
            {
                data.strandsFile.clear();
                data.settleStale = false;
                commit = true;
            }
        }
    }

    const std::string& settleState = ThreadsSettleState(current.data);
    InspectorLayout::TextLine("%s", settleState.empty() ? "Settled; the shapes match the threads." : settleState.c_str());

    ImGui::EndDisabled();

    if(commit && !blocked && draft != current)
    {
        const ThreadSetComponent after = draft;

        if(!CommitObjectThreadSet(scene, selection, current, after))
        {
            // A rejected edit drops the draft back to the scene's value.
            m_threadSetDraft = current;
        }
    }

    if(!m_threads.status.empty() && !m_threads.windowOpen)
    {
        InspectorLayout::TextLine("%s", m_threads.status.c_str());
    }

    ImGui::PopID();
    ImGui::PopID();
    ImGui::PopID();
}
