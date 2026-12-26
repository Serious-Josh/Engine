// AIR.3: the scene's Air Motors for the frame's air solver, and their Editor wireframes. Both use each object's accepted
// presentation pose: the world the frame's meshes render with, after physics publication. AIR.4F F2: likewise the scene's Mist
// Emitters and their wireframes.

#include "Scene/FileSceneRuntime.h"
#include "Renderer/RenderSlotView.h"
#include "Renderer/AirField.h"
#include "Renderer/EditorColliderOverlay.h"
#include "Renderer/Renderer.h"
#include "Ecs/Registry.h"
#include "Scene/SceneEcsComponents.h"
#include "Scene/SceneEcsShadow.h"
#include <tuple>
#include <cstring>

#include <algorithm>
#include <cmath>
#include <thread>

namespace
{
// A motor's rigid pose: position and orthonormal axes from the presented world, ignoring scale.
struct MotorPose
{
    Vector3 position;
    Vector3 axes[3];
};

std::optional<MotorPose> PoseOf(const Matrix4& world)
{
    MotorPose pose;
    pose.position = {world.m[0][3], world.m[1][3], world.m[2][3]};

    for(int axis = 0; axis < 3; ++axis)
    {
        const Vector3 column{world.m[0][axis], world.m[1][axis], world.m[2][axis]};
        const float length = std::sqrt(column.x * column.x + column.y * column.y + column.z * column.z);

        if(!std::isfinite(length) || length < 1e-6f)
        {
            return std::nullopt;
        }

        pose.axes[axis] = {column.x / length, column.y / length, column.z / length};
    }

    const bool finite = std::isfinite(pose.position.x) && std::isfinite(pose.position.y) && std::isfinite(pose.position.z);
    return finite ? std::optional<MotorPose>(pose) : std::nullopt;
}

// The rigid pose as a matrix (columns: axes, then position).
Matrix4 RigidMatrix(const MotorPose& pose)
{
    Matrix4 matrix = Matrix4::Identity();

    for(int axis = 0; axis < 3; ++axis)
    {
        matrix.m[0][axis] = pose.axes[axis].x;
        matrix.m[1][axis] = pose.axes[axis].y;
        matrix.m[2][axis] = pose.axes[axis].z;
    }

    matrix.m[0][3] = pose.position.x;
    matrix.m[1][3] = pose.position.y;
    matrix.m[2][3] = pose.position.z;
    return matrix;
}

// Rotates local +Y (the capsule overlay's axis) onto local +Z (the motor's axis).
Matrix4 YToZ()
{
    return Matrix4::RotationX(1.57079632679f);
}

// AIR.4D D2 emission gizmos: the origin marker's radius and the emission arrow's width, in metres.
constexpr float EmissionMarkerRadius = 0.08f;
constexpr float EmissionArrowWidth = 0.15f;

// AIR.4D D2: where the motor sits in world space: its emission origin (object-local, rotated by the presented pose, scale ignored),
// or the object's own position for a Moving motor, which has no emission controls.
Vector3 EmissionOrigin(const MotorPose& pose, const AirMotorComponent& motor)
{
    if(motor.type == AirMotorType::Moving)
    {
        return pose.position;
    }

    const Vector3& offset = motor.emissionOrigin;
    return {pose.position.x + pose.axes[0].x * offset.x + pose.axes[1].x * offset.y + pose.axes[2].x * offset.z,
        pose.position.y + pose.axes[0].y * offset.x + pose.axes[1].y * offset.y + pose.axes[2].y * offset.z,
        pose.position.z + pose.axes[0].z * offset.x + pose.axes[1].z * offset.y + pose.axes[2].z * offset.z};
}

// AIR.4D D2.1: the motor's pose in the solver: its emission origin, and for an Omni or Vortex the object's axes turned by the
// emission rotation (object-local, Rz * Ry * Rx, about the centre). Scale is ignored throughout.
MotorPose EmissionPose(const MotorPose& pose, const AirMotorComponent& motor)
{
    MotorPose emission = pose;
    emission.position = EmissionOrigin(pose, motor);

    if(motor.type != AirMotorType::Omni && motor.type != AirMotorType::Vortex)
    {
        return emission;
    }

    const Matrix4 rotation = Matrix4::Rotation(motor.emissionRotation);

    for(int axis = 0; axis < 3; ++axis)
    {
        Vector3 turned{0.0f, 0.0f, 0.0f};

        for(int source = 0; source < 3; ++source)
        {
            const float weight = rotation.m[source][axis];
            turned.x += pose.axes[source].x * weight;
            turned.y += pose.axes[source].y * weight;
            turned.z += pose.axes[source].z * weight;
        }

        emission.axes[axis] = turned;
    }

    return emission;
}

// AIR.4F F2: a Mist Emitter's pose: its emission origin (object-local, rotated with the object, scale ignored), and the object's axes
// turned by its emission rotation (object-local, Rz * Ry * Rx, about the origin).
MotorPose EmitterPose(const MotorPose& pose, const MistEmitterComponent& emitter)
{
    MotorPose emission = pose;
    const Vector3& offset = emitter.emissionOrigin;
    emission.position = {pose.position.x + pose.axes[0].x * offset.x + pose.axes[1].x * offset.y + pose.axes[2].x * offset.z,
        pose.position.y + pose.axes[0].y * offset.x + pose.axes[1].y * offset.y + pose.axes[2].y * offset.z,
        pose.position.z + pose.axes[0].z * offset.x + pose.axes[1].z * offset.y + pose.axes[2].z * offset.z};
    const Matrix4 rotation = Matrix4::Rotation(emitter.emissionRotation);

    for(int axis = 0; axis < 3; ++axis)
    {
        Vector3 turned{0.0f, 0.0f, 0.0f};

        for(int source = 0; source < 3; ++source)
        {
            const float weight = rotation.m[source][axis];
            turned.x += pose.axes[source].x * weight;
            turned.y += pose.axes[source].y * weight;
            turned.z += pose.axes[source].z * weight;
        }

        emission.axes[axis] = turned;
    }

    return emission;
}
}

template<typename Component>
bool FileSceneRuntime::CollectComponentSources(std::vector<ComponentSource<Component>>& sources) const
{
    sources.clear();

    // ECS phase 7 (7e): the entities with the component, levels in membership order then document order, each with its id and
    // its presented world (WorldTransform); false (nothing collected) when the registry is not current or gameplay ECS is off.
    if(!IsEcsRegistryCurrent())
    {
        CountDocumentFallback("AIR and mist capture");
        return false;
    }

    Ecs::Registry& registry = m_ecsShadow->MutableRegistry();
    std::vector<std::tuple<std::uint32_t, std::uint64_t, Ecs::Entity>> ordered;
    registry.Each<Component>([&](Ecs::Entity entity, const Component&)
    {
        const auto* owner = registry.TryGet<SceneEcs::LevelOwner>(entity);
        const auto* order = registry.TryGet<SceneEcs::DocumentOrder>(entity);

        if(owner && order && !IsObjectRemoved(entity))
        {
            ordered.emplace_back(owner->levelIndex, order->key, entity);
        }
    });
    std::sort(ordered.begin(), ordered.end(), [](const auto& left, const auto& right)
    {
        return std::tie(std::get<0>(left), std::get<1>(left)) < std::tie(std::get<0>(right), std::get<1>(right));
    });

    for(const auto& [level, key, entity] : ordered)
    {
        const auto* world = registry.TryGet<SceneEcs::WorldTransform>(entity);

        if(!world)
        {
            sources.clear();
            return false;
        }

        sources.push_back({m_ecsShadow->EntityRuntimeID(entity), &registry.Get<Component>(entity), world->current, world->previous});
    }

    SceneEcsShadow::CountRegistryRead();
    return true;
}

template<typename Component>
void FileSceneRuntime::CollectDocumentSources(const std::optional<Component> SceneObjectDocument::* member,
    std::vector<ComponentSource<Component>>& sources) const
{
    sources.clear();
    const RenderSlotView objects(m_scene);
    const auto& mapping = m_objectMapping.idToRuntimeIndex;

    for(const SceneObjectDocument& object : m_fileScene.GetDocument().objects)
    {
        const auto& component = object.*member;

        if(!component)
        {
            continue;
        }

        const auto found = mapping.find(object.id);

        if(found == mapping.end() || found->second >= objects.Count())
        {
            continue;
        }

        const PresentationTransform& presented = objects.GetPresentationTransform(found->second);
        sources.push_back({object.id, &*component, presented.currentModel, presented.previousModel});
    }
}

template<typename Component>
void FileSceneRuntime::CollectSources(const std::optional<Component> SceneObjectDocument::* member,
    std::vector<ComponentSource<Component>>& sources) const
{
    if(!CollectComponentSources(sources))
    {
        CollectDocumentSources(member, sources);
        return;
    }
}

template<typename Component>
void FileSceneRuntime::DropInactiveLevels(std::vector<ComponentSource<Component>>& sources) const
{
    if(!m_ecsShadow)
    {
        return;
    }

    std::erase_if(sources, [this](const ComponentSource<Component>& source)
    {
        const Ecs::Entity entity = m_ecsShadow->FindEntityOrSpawned(source.id);
        const auto* owner = entity == Ecs::NullEntity ? nullptr : m_ecsShadow->Registry().TryGet<SceneEcs::LevelOwner>(entity);
        const SceneLevels::LevelRow* row = owner ? m_levelTable.Find(owner->levelIndex) : nullptr;
        return row && !row->active;
    });
}

void FileSceneRuntime::CaptureStreamingSources(std::vector<StreamingInstance<StreamingSourceComponent>>& sources) const
{
    sources.clear();

    if(std::this_thread::get_id() != m_ownerThread)
    {
        return;
    }

    std::vector<ComponentSource<StreamingSourceComponent>> found;
    CollectSources(&SceneObjectDocument::streamingSource, found);

    // One that is off is listed too: a script may switch it on.
    for(const ComponentSource<StreamingSourceComponent>& source : found)
    {
        sources.push_back({source.id, *source.component, source.current});
    }
}

void FileSceneRuntime::CaptureStreamingCrossings(std::vector<StreamingInstance<const StreamingCrossingComponent*>>& crossings) const
{
    crossings.clear();

    if(std::this_thread::get_id() != m_ownerThread)
    {
        return;
    }

    std::vector<ComponentSource<StreamingCrossingComponent>> found;
    CollectSources(&SceneObjectDocument::streamingCrossing, found);

    for(const ComponentSource<StreamingCrossingComponent>& source : found)
    {
        if(source.component->enabled)
        {
            crossings.push_back({source.id, source.component, source.current});
        }
    }
}

void FileSceneRuntime::CaptureMistEmitters(std::vector<MistEmitterInstance>& emitters, bool activeLevelsOnly) const
{
    emitters.clear();

    if(std::this_thread::get_id() != m_ownerThread)
    {
        return;
    }

    std::vector<ComponentSource<MistEmitterComponent>> sources;
    CollectSources(&SceneObjectDocument::mistEmitter, sources);

    if(activeLevelsOnly)
    {
        DropInactiveLevels(sources);
    }

    for(const ComponentSource<MistEmitterComponent>& source : sources)
    {
        if(!source.component->enabled || !ValidateMistEmitterComponent(*source.component))
        {
            continue;
        }

        const auto pose = PoseOf(source.current);

        if(!pose)
        {
            continue;
        }

        const MistEmitterComponent& component = *source.component;
        const MotorPose emission = EmitterPose(*pose, component);
        MistEmitterInstance emitter;
        emitter.mode = component.mode;
        emitter.shape = component.shape;
        emitter.position = emission.position;
        emitter.axisX = emission.axes[0];
        emitter.axisY = emission.axes[1];
        emitter.axisZ = emission.axes[2];
        emitter.halfExtents = component.halfExtents;

        // AIR.4F.2b: a Point emitter's radius is its footprint's, and its rate a quantity (the density multiplier is Legacy-only).
        // AIR.4F.2c: a Volume's box and maintenance settings.
        if(component.mode == MistEmitterMode::Volume)
        {
            emitter.shape = MistEmitterShape::Box;
            emitter.targetDensity = component.targetDensity;
            emitter.replenishmentRate = component.replenishmentRate;
            emitter.fillHeight = component.fillHeight;
            emitter.edgeSoftness = component.edgeSoftness;
            emitter.temperatureRate = component.volumeTemperatureRate;
        }
        else if(component.mode == MistEmitterMode::Point)
        {
            emitter.radius = MistEmitterPointFootprint(component);
            emitter.massRate = component.emissionRate;
            emitter.temperatureRate = component.temperatureResponseRate;
        }
        else
        {
            emitter.radius = component.radius;
            emitter.densityRate = component.rate * component.density;
        }

        emitter.color = component.color;
        emitter.temperature = component.temperature;

        // AIR humidity H2 (decision HD5 a): a substance's emitter. Water emits vapour or droplets (its rates in water: a Legacy rate in
        // g/s spread over the shape's volume); any other substance emits mist in its own color. A substance not resolved yet (or
        // unusable) emits the component's mist as before.
        if(!component.substance.empty())
        {
            if(const auto kind = m_mistSubstanceKinds.find(component.substance); kind != m_mistSubstanceKinds.end())
            {
                if(kind->second.water)
                {
                    emitter.target = component.water == MistEmitterWater::Liquid ? MistEmitterTarget::Liquid : MistEmitterTarget::Vapor;

                    if(component.mode == MistEmitterMode::Legacy)
                    {
                        const double volume = component.shape == MistEmitterShape::Sphere ?
                            4.18879020478639 * double(component.radius) * component.radius * component.radius :
                            8.0 * double(component.halfExtents.x) * component.halfExtents.y * component.halfExtents.z;
                        emitter.densityRate = volume > 0.0 ? static_cast<float>(double(component.rate) / volume) : 0.0f;
                    }
                }
                else
                {
                    emitter.color = Vector3{kind->second.color[0], kind->second.color[1], kind->second.color[2]};
                    emitter.colorWorking = true;
                }
            }
        }

        emitter.tag = MistEmitterTag(source.id);
        emitters.push_back(emitter);
    }
}

void FileSceneRuntime::CaptureAirMotors(double frameSeconds, std::vector<AirMotorInstance>& motors, bool activeLevelsOnly) const
{
    motors.clear();

    if(std::this_thread::get_id() != m_ownerThread)
    {
        return;
    }

    std::vector<ComponentSource<AirMotorComponent>> motorSources;
    CollectSources(&SceneObjectDocument::airMotor, motorSources);

    if(activeLevelsOnly)
    {
        DropInactiveLevels(motorSources);
    }

    for(const ComponentSource<AirMotorComponent>& source : motorSources)
    {
        if(!source.component->enabled || !ValidateAirMotorComponent(*source.component))
        {
            continue;
        }

        const auto pose = PoseOf(source.current);

        if(!pose)
        {
            continue;
        }

        const AirMotorComponent& component = *source.component;
        const MotorPose emission = EmissionPose(*pose, component);
        AirMotorInstance motor;
        motor.type = component.type;
        motor.position = emission.position;
        motor.axisX = emission.axes[0];
        motor.axisY = emission.axes[1];
        motor.axisZ = emission.axes[2];
        motor.strength = component.strength;
        motor.falloff = component.falloff;
        motor.halfExtents = component.halfExtents;
        motor.radius = component.radius;
        motor.halfLength = component.length * 0.5f;
        motor.inwardPull = component.inwardPull;
        motor.coupling = component.coupling;
        motor.emissionSemiAxes = component.emissionSemiAxes;
        motor.tag = AirMotorTag(source.id);

        // Moving: the presented motion over the frame. A jump faster than any real motion is a teleport and moves no air.
        if(component.type == AirMotorType::Moving && frameSeconds > 0.0)
        {
            const Vector3 previous{source.previous.m[0][3], source.previous.m[1][3], source.previous.m[2][3]};
            const double inverse = 1.0 / frameSeconds;
            const Vector3 velocity{static_cast<float>((pose->position.x - previous.x) * inverse), static_cast<float>((pose->position.y - previous.y) * inverse),
                static_cast<float>((pose->position.z - previous.z) * inverse)};
            const float speed = std::sqrt(velocity.x * velocity.x + velocity.y * velocity.y + velocity.z * velocity.z);
            const bool teleport = !std::isfinite(speed) || speed > AirMotorTeleportSpeed;
            motor.velocity = teleport ? Vector3{0.0f, 0.0f, 0.0f} : velocity;
        }

        motors.push_back(motor);
    }

    // AIR.4F.2b: each enabled Point Mist Emitter with a jet, as a Moving motor just downstream of its emission origin pulling air toward
    // jetSpeed along its emission +Z (MistEmitterComponent::JetCentreOffset). Appended after every Air Motor component, so when the motor slots run out a jet is the one left without
    // (AirField reports it) and no Air Motor is ever displaced. The jet's tag is the emitter's, which names it in that report.
    std::vector<ComponentSource<MistEmitterComponent>> jetSources;
    CollectSources(&SceneObjectDocument::mistEmitter, jetSources);

    if(activeLevelsOnly)
    {
        DropInactiveLevels(jetSources);
    }

    for(const ComponentSource<MistEmitterComponent>& source : jetSources)
    {
        const bool jet = source.component->enabled && source.component->mode == MistEmitterMode::Point &&
            source.component->jetSpeed > 0.0f;

        if(!jet || !ValidateMistEmitterComponent(*source.component))
        {
            continue;
        }

        const auto pose = PoseOf(source.current);

        if(!pose)
        {
            continue;
        }

        const MistEmitterComponent& component = *source.component;
        const MotorPose emission = EmitterPose(*pose, component);
        const Vector3& direction = emission.axes[2];
        const float reach = MistEmitterJetReach(component);
        const float ahead = reach * MistEmitterComponent::JetCentreOffset;
        AirMotorInstance motor;
        motor.type = AirMotorType::Moving;
        motor.position = {emission.position.x + direction.x * ahead, emission.position.y + direction.y * ahead,
            emission.position.z + direction.z * ahead};
        motor.axisX = emission.axes[0];
        motor.axisY = emission.axes[1];
        motor.axisZ = direction;
        motor.radius = reach;
        motor.falloff = MistEmitterComponent::JetFalloff;
        motor.coupling = MistEmitterComponent::JetCoupling;
        motor.velocity = {direction.x * component.jetSpeed, direction.y * component.jetSpeed, direction.z * component.jetSpeed};
        motor.tag = MistEmitterTag(source.id);
        motors.push_back(motor);
    }
}

bool FileSceneRuntime::CaptureEditorAirMotorWireframes(const Renderer& renderer, EditorColliderOverlay& overlay,
    std::span<const size_t> selectedRuntimeIndices, std::vector<std::string>& rejected, std::string& error) const
{
    rejected.clear();
    error.clear();

    // Editor-only, owner-thread, current-renderer capture, as for Light wireframes.
    const bool ownsActiveRendererScene = renderer.m_scene->sceneResourceIdentity == m_scene.GetIdentity() && renderer.m_scene->sceneResourceLifetime != 0;

    if(m_archiveScene || std::this_thread::get_id() != m_ownerThread || !ownsActiveRendererScene)
    {
        error = "Air Motor wireframes require the active editable scene.";
        return false;
    }

    if(overlay.scene != 0 && !overlay.Matches(m_scene, renderer.m_scene->sceneResourceLifetime))
    {
        error = "Air Motor wireframes cannot join an overlay captured for another scene.";
        return false;
    }

    const RenderSlotView objects(m_scene);
    const auto& mapping = m_objectMapping.idToRuntimeIndex;
    std::vector<ColliderOverlayMarker> wireframes;
    // Selected wireframes draw last, so with equal depth they stay on top.
    std::vector<ColliderOverlayMarker> selectedWireframes;

    // ECS phase 8 (8i-2): the registry's components, every frame the overlay is drawn.
    ForEachAuthored(&SceneObjectDocument::airMotor, "air motor overlay", [&](const std::string& objectID, const AirMotorComponent& motor)
    {
        if(!IsLevelDrawn(objectID))
        {
            return true;
        }

        const auto found = mapping.find(objectID);
        const auto pose = found != mapping.end() && found->second < objects.Count() ?
            PoseOf(objects.GetPresentationTransform(found->second).currentModel) : std::nullopt;

        if(!pose || !ValidateAirMotorComponent(motor))
        {
            rejected.push_back(GetAuthoredName(objectID));
            return true;
        }

        const bool selected = std::find(selectedRuntimeIndices.begin(), selectedRuntimeIndices.end(), found->second) !=
            selectedRuntimeIndices.end();
        const ColliderOverlayRole role = !motor.enabled ? ColliderOverlayRole::AirMotorDisabled :
            (selected ? ColliderOverlayRole::AirMotorSelected : ColliderOverlayRole::AirMotor);
        auto& target = selected ? selectedWireframes : wireframes;
        // The region is centred on the emission origin (AIR.4D D2), and an Omni's or Vortex's turned by its emission rotation
        // (D2.1); a Moving motor's is on its object.
        const Matrix4 rigid = RigidMatrix(EmissionPose(*pose, motor));

        const auto add = [&](const Matrix4& local, ColliderOverlayShape shape, float halfCylinderHeightInRadii = 0.0f)
        {
            target.push_back({rigid * local, shape, role, halfCylinderHeightInRadii});
        };

        // The emission geometry, in its own color (dimmed with the region when the motor is disabled): a small marker at the
        // origin, and the type's emitter. An Omni ellipsoid's or Vortex ring's centre emits nothing (AIR.4D D2.1), so its marker
        // is drawn in the region's color, as a reference only.
        const ColliderOverlayRole emissionRole = motor.enabled ? ColliderOverlayRole::AirMotorEmission : ColliderOverlayRole::AirMotorDisabled;
        const bool shaped = motor.type == AirMotorType::Vortex || (motor.type == AirMotorType::Omni && !IsPointOmni(motor));
        const Vector3& semiAxes = motor.emissionSemiAxes;

        const auto addEmission = [&](const Matrix4& local, ColliderOverlayShape shape, float halfCylinderHeightInRadii = 0.0f)
        {
            target.push_back({rigid * local, shape, emissionRole, halfCylinderHeightInRadii});
        };

        // A ring in the local XY plane with semi-axes (x, y) at height z: the Cylinder overlay (along +Y, rings in its XZ plane)
        // turned onto +Z with no height. RotationX(90 degrees) maps the overlay's X to X and its Z to -Y, so the scale's Z is the
        // ring's Y semi-axis.
        const auto ring = [](float x, float y, float z)
        {
            return Matrix4::Translation(0.0f, 0.0f, z) * YToZ() * Matrix4::Scale(x, 1.0f, y);
        };

        if(motor.type != AirMotorType::Moving)
        {
            const Matrix4 marker = Matrix4::Scale(EmissionMarkerRadius, EmissionMarkerRadius, EmissionMarkerRadius);

            if(shaped)
            {
                add(marker, ColliderOverlayShape::Sphere);
            }
            else
            {
                addEmission(marker, ColliderOverlayShape::Sphere);
            }
        }

        switch(motor.type)
        {
        case AirMotorType::Directional:
            // The emission ray: one arrow from the origin to the box's +Z face.
            addEmission(Matrix4::Scale(EmissionArrowWidth, EmissionArrowWidth, motor.halfExtents.z), ColliderOverlayShape::Arrows);
            break;
        case AirMotorType::Cylinder:
            // The emitting disc (a cylinder of no height) and its direction.
            addEmission(YToZ() * Matrix4::Scale(motor.radius, motor.radius, motor.radius), ColliderOverlayShape::Cylinder, 0.0f);
            addEmission(Matrix4::Scale(EmissionArrowWidth, EmissionArrowWidth, motor.length * 0.5f), ColliderOverlayShape::Arrows);
            break;
        case AirMotorType::Omni:
            // The emitting ellipsoid (a point Omni has only its origin marker).
            if(shaped)
            {
                addEmission(Matrix4::Scale(semiAxes.x, semiAxes.y, semiAxes.z), ColliderOverlayShape::Sphere);
            }

            break;
        case AirMotorType::Vortex:
            // The emitting ring.
            addEmission(ring(semiAxes.x, semiAxes.y, 0.0f), ColliderOverlayShape::Cylinder);
            break;
        case AirMotorType::Moving:
            break;
        }

        switch(motor.type)
        {
        case AirMotorType::Directional:
            // The box, and arrows through it along +Z.
            add(Matrix4::Scale(motor.halfExtents.x * 2.0f, motor.halfExtents.y * 2.0f, motor.halfExtents.z * 2.0f), ColliderOverlayShape::Box);
            add(Matrix4::Translation(0.0f, 0.0f, -motor.halfExtents.z) * Matrix4::Scale(motor.halfExtents.x, motor.halfExtents.y,
                motor.halfExtents.z * 2.0f), ColliderOverlayShape::Arrows);
            break;
        case AirMotorType::Omni:
        {
            // The influence region's outer bound: exact for a sphere or a point; for an ellipsoid, the ellipsoid with the influence
            // distance added to each semi-axis, which approximates the true offset surface (not itself an ellipsoid).
            const float reach = motor.radius;
            // A point Omni's semi-axes are 0, so this is its sphere of the influence distance.
            add(Matrix4::Scale(semiAxes.x + reach, semiAxes.y + reach, semiAxes.z + reach), ColliderOverlayShape::Sphere);
            break;
        }
        case AirMotorType::Moving:
            add(Matrix4::Scale(motor.radius, motor.radius, motor.radius), ColliderOverlayShape::Sphere);
            break;
        case AirMotorType::Vortex:
        {
            // The influence tube around the ring, outlined: its outer and (where it exists) inner in-plane edges, and the ring's
            // copies at the tube's top and bottom. Approximate for an ellipse, whose offset curves are not ellipses.
            const float reach = motor.radius;
            add(ring(semiAxes.x + reach, semiAxes.y + reach, 0.0f), ColliderOverlayShape::Cylinder);

            if(semiAxes.x > reach && semiAxes.y > reach)
            {
                add(ring(semiAxes.x - reach, semiAxes.y - reach, 0.0f), ColliderOverlayShape::Cylinder);
            }

            add(ring(semiAxes.x, semiAxes.y, reach), ColliderOverlayShape::Cylinder);
            add(ring(semiAxes.x, semiAxes.y, -reach), ColliderOverlayShape::Cylinder);
            break;
        }
        case AirMotorType::Cylinder:
        {
            const float halfLength = motor.length * 0.5f;
            add(YToZ() * Matrix4::Scale(motor.radius, motor.radius, motor.radius), ColliderOverlayShape::Cylinder, halfLength / motor.radius);
            // A Cylinder motor pushes along its axis: arrows through it.
            add(Matrix4::Translation(0.0f, 0.0f, -halfLength) * Matrix4::Scale(motor.radius, motor.radius, motor.length),
                ColliderOverlayShape::Arrows);
            break;
        }
        }
        return true;
    });

    // AIR.4F F2: each Mist Emitter's shape in the emission color (the region color when selected, dim when disabled), and a marker
    // at its origin.
    // ECS phase 8 (8i-2): the registry's components, every frame the overlay is drawn.
    ForEachAuthored(&SceneObjectDocument::mistEmitter, "mist emitter overlay", [&](const std::string& objectID, const MistEmitterComponent& emitter)
    {
        if(!IsLevelDrawn(objectID))
        {
            return true;
        }

        const auto found = mapping.find(objectID);
        const auto pose = found != mapping.end() && found->second < objects.Count() ?
            PoseOf(objects.GetPresentationTransform(found->second).currentModel) : std::nullopt;

        if(!pose || !ValidateMistEmitterComponent(emitter))
        {
            rejected.push_back(GetAuthoredName(objectID));
            return true;
        }

        const bool selected = std::find(selectedRuntimeIndices.begin(), selectedRuntimeIndices.end(), found->second) !=
            selectedRuntimeIndices.end();
        const ColliderOverlayRole role = !emitter.enabled ? ColliderOverlayRole::AirMotorDisabled :
            (selected ? ColliderOverlayRole::AirMotorSelected : ColliderOverlayRole::AirMotorEmission);
        auto& target = selected ? selectedWireframes : wireframes;
        const Matrix4 rigid = RigidMatrix(EmitterPose(*pose, emitter));
        const Matrix4 marker = rigid * Matrix4::Scale(EmissionMarkerRadius, EmissionMarkerRadius, EmissionMarkerRadius);

        // AIR.4F.2c: a Volume is its box, and inside it a box from the bottom to the fill height (when lower than the top).
        if(emitter.mode == MistEmitterMode::Volume)
        {
            const Vector3& half = emitter.halfExtents;
            target.push_back({rigid * Matrix4::Scale(half.x * 2.0f, half.y * 2.0f, half.z * 2.0f), ColliderOverlayShape::Box, role, 0.0f});

            if(emitter.fillHeight < half.y * 2.0f)
            {
                const float fill = emitter.fillHeight;
                target.push_back({rigid * Matrix4::Translation(0.0f, -half.y + fill * 0.5f, 0.0f) * Matrix4::Scale(half.x * 2.0f, fill, half.z * 2.0f),
                    ColliderOverlayShape::Box, role, 0.0f});
            }

            target.push_back({marker, ColliderOverlayShape::Sphere, role, 0.0f});
            return true;
        }

        // AIR.4F.2b: a Point emitter is its footprint's sphere, and with a jet an arrow along its emission +Z to the far edge of the jet's
        // region.
        if(emitter.mode == MistEmitterMode::Point)
        {
            const float footprint = MistEmitterPointFootprint(emitter);
            target.push_back({rigid * Matrix4::Scale(footprint, footprint, footprint), ColliderOverlayShape::Sphere, role, 0.0f});
            target.push_back({marker, ColliderOverlayShape::Sphere, role, 0.0f});

            if(emitter.jetSpeed > 0.0f)
            {
                const float length = MistEmitterJetReach(emitter) * (1.0f + MistEmitterComponent::JetCentreOffset);
                target.push_back({rigid * Matrix4::Scale(EmissionArrowWidth, EmissionArrowWidth, length), ColliderOverlayShape::Arrows, role, 0.0f});
            }

            return true;
        }

        const Matrix4 shape = emitter.shape == MistEmitterShape::Sphere ? Matrix4::Scale(emitter.radius, emitter.radius, emitter.radius) :
            Matrix4::Scale(emitter.halfExtents.x * 2.0f, emitter.halfExtents.y * 2.0f, emitter.halfExtents.z * 2.0f);
        const ColliderOverlayShape outline = emitter.shape == MistEmitterShape::Sphere ? ColliderOverlayShape::Sphere : ColliderOverlayShape::Box;
        target.push_back({rigid * shape, outline, role, 0.0f});
        target.push_back({marker, ColliderOverlayShape::Sphere, role, 0.0f});
        return true;
    });

    if(wireframes.empty() && selectedWireframes.empty())
    {
        return true;
    }

    if(overlay.scene == 0)
    {
        overlay.scene = m_scene.GetIdentity();
        overlay.structureRevision = m_scene.GetStructureRevision();
        overlay.rendererLifetime = renderer.m_scene->sceneResourceLifetime;
    }

    if(wireframes.size() + selectedWireframes.size() > EditorColliderOverlay::MaxColliders - (std::min)(overlay.GetColliderCount(),
        EditorColliderOverlay::MaxColliders))
    {
        error = "Air Motor wireframes exceed the Editor overlay capacity.";
        return false;
    }

    overlay.airMotorWireframes.insert(overlay.airMotorWireframes.end(), wireframes.begin(), wireframes.end());
    overlay.airMotorWireframes.insert(overlay.airMotorWireframes.end(), selectedWireframes.begin(), selectedWireframes.end());
    return true;
}

// Matter MP0 (SceneMatterCapture.cpp): the capture templates for the Matter components.
template void FileSceneRuntime::CollectSources<MatterVolumeComponent>(const std::optional<MatterVolumeComponent> SceneObjectDocument::*,
    std::vector<ComponentSource<MatterVolumeComponent>>&) const;
template void FileSceneRuntime::CollectSources<MatterEmitterComponent>(const std::optional<MatterEmitterComponent> SceneObjectDocument::*,
    std::vector<ComponentSource<MatterEmitterComponent>>&) const;
template void FileSceneRuntime::DropInactiveLevels<MatterVolumeComponent>(std::vector<ComponentSource<MatterVolumeComponent>>&) const;
template void FileSceneRuntime::DropInactiveLevels<MatterEmitterComponent>(std::vector<ComponentSource<MatterEmitterComponent>>&) const;
// Matter MP4.
template void FileSceneRuntime::CollectSources<MatterSurfaceComponent>(const std::optional<MatterSurfaceComponent> SceneObjectDocument::*,
    std::vector<ComponentSource<MatterSurfaceComponent>>&) const;
