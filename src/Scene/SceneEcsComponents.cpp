#include "Scene/SceneEcsComponents.h"

#include "Core/Log.h"
#include "Scene/DescriptorComponentOps.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstddef>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// ECS phase 3: the field tables. Each table lists a component's fields in the order the scene reader reads them (which
// decides which of several faults is reported first); the comments name what the order and the messages reproduce.
// Persistence data versions are scene schema versions (SceneDocument::k*SchemaVersion). Messages and labels are the scene
// reader's exact texts.
namespace SceneEcs
{
    namespace
    {
        using Ecs::EnumName;
        using Ecs::FieldDescriptor;
        using Ecs::FieldDuplication;
        using Ecs::FieldPersistence;
        using Ecs::FieldRange;
        using Ecs::FieldRead;
        using Ecs::FieldType;
        using Ecs::FieldWrite;
        using Ecs::StructDescriptor;
        using Ecs::ValueCheck;
        using Ecs::ValueCheckGroup;
        using Ecs::ValueKind;

        constexpr std::uint32_t SphereSchema = 3;
        constexpr std::uint32_t CapsuleSchema = 4;
        constexpr std::uint32_t CapsuleRotationSchema = 5;
        constexpr std::uint32_t ContactEventsSchema = 6;
        constexpr std::uint32_t PhysicalLightingSchema = 14;
        constexpr std::uint32_t AirMotorEmissionSchema = 21;
        constexpr std::uint32_t AirMotorShapeSchema = 22;
        constexpr std::uint32_t MovingSolidParticipationSchema = 27;

        // A numeric field read with a label ("<label> must be a number.").
        constexpr FieldPersistence Labeled(std::string_view label, std::uint32_t sinceVersion = 0)
        {
            FieldPersistence persistence;
            persistence.sinceVersion = sinceVersion;
            persistence.errorLabel = label;
            return persistence;
        }

        constexpr FieldPersistence OptionalLabeled(std::string_view label)
        {
            FieldPersistence persistence;
            persistence.read = FieldRead::Optional;
            persistence.errorLabel = label;
            return persistence;
        }

        // Written only when it differs from the default; absent on read keeps the default.
        constexpr FieldPersistence OmittedWhenDefault(std::string_view typeMessage = {})
        {
            FieldPersistence persistence;
            persistence.write = FieldWrite::WhenNotDefault;
            persistence.read = FieldRead::Optional;
            persistence.typeMessage = typeMessage;
            return persistence;
        }

        // Area lights: a labeled number written only when not the default (absent keeps the default).
        constexpr FieldPersistence AreaPersistence(std::string_view label)
        {
            FieldPersistence persistence;
            persistence.write = FieldWrite::WhenNotDefault;
            persistence.read = FieldRead::Optional;
            persistence.errorLabel = label;
            return persistence;
        }

        constexpr FieldPersistence Since(std::uint32_t sinceVersion)
        {
            FieldPersistence persistence;
            persistence.sinceVersion = sinceVersion;
            return persistence;
        }

        constexpr FieldPersistence EnumMessages(std::string_view invalidMessage, std::string_view typeMessage = {},
            std::uint32_t sinceVersion = 0)
        {
            FieldPersistence persistence;
            persistence.sinceVersion = sinceVersion;
            persistence.typeMessage = typeMessage;
            persistence.invalidMessage = invalidMessage;
            return persistence;
        }

        constexpr FieldRange Range(double minimum, double maximum)
        {
            return FieldRange{minimum, maximum};
        }

        // ---------------------------------------------------------------------------------------------------------------
        // Enumerations, by the names the scene file uses.

        constexpr EnumName BodyTypeNames[] = {
            {"Static", static_cast<std::uint32_t>(Physics::BodyType::Static)},
            {"Dynamic", static_cast<std::uint32_t>(Physics::BodyType::Dynamic)},
            {"Kinematic", static_cast<std::uint32_t>(Physics::BodyType::Kinematic)},
        };

        // Physics: Sphere from schema 3, Capsule from schema 4.
        constexpr EnumName PhysicsColliderNames[] = {
            {"Box", static_cast<std::uint32_t>(Physics::ColliderType::Box)},
            {"Sphere", static_cast<std::uint32_t>(Physics::ColliderType::Sphere), SphereSchema},
            {"Capsule", static_cast<std::uint32_t>(Physics::ColliderType::Capsule), CapsuleSchema},
            {"Convex Hull", static_cast<std::uint32_t>(Physics::ColliderType::ConvexHull), SceneDocument::kLevelStreamingSchemaVersion},
            {"Mesh", static_cast<std::uint32_t>(Physics::ColliderType::Mesh), SceneDocument::kLevelStreamingSchemaVersion},
        };

        constexpr EnumName TriggerColliderNames[] = {
            {"Box", static_cast<std::uint32_t>(Physics::ColliderType::Box)},
            {"Sphere", static_cast<std::uint32_t>(Physics::ColliderType::Sphere)},
            {"Capsule", static_cast<std::uint32_t>(Physics::ColliderType::Capsule)},
        };

        constexpr EnumName ParticipationNames[] = {
            {"Automatic", static_cast<std::uint32_t>(Physics::MovingSolidParticipation::Automatic)},
            {"Always", static_cast<std::uint32_t>(Physics::MovingSolidParticipation::Always)},
            {"Never", static_cast<std::uint32_t>(Physics::MovingSolidParticipation::Never)},
        };

        // AIR humidity H3: a Matter Surface's thermal mass.
        constexpr EnumName ThermalMassNames[] = {
            {"ThinMetal", static_cast<std::uint32_t>(MatterThermalMass::ThinMetal)},
            {"Glass", static_cast<std::uint32_t>(MatterThermalMass::Glass)},
            {"WoodOrPlaster", static_cast<std::uint32_t>(MatterThermalMass::WoodOrPlaster)},
            {"StoneOrConcrete", static_cast<std::uint32_t>(MatterThermalMass::StoneOrConcrete)},
        };

        constexpr EnumName LightTypeNames[] = {
            {"Point", static_cast<std::uint32_t>(LightType::Point)},
            {"Spot", static_cast<std::uint32_t>(LightType::Spot)},
            {"Directional", static_cast<std::uint32_t>(LightType::Directional)},
            // Area lights (2026-12-23).
            {"Area", static_cast<std::uint32_t>(LightType::Area)},
        };

        constexpr EnumName AreaLightShapeNames[] = {
            {"Rectangle", static_cast<std::uint32_t>(AreaLightShape::Rectangle)},
            {"Disk", static_cast<std::uint32_t>(AreaLightShape::Disk)},
        };

        // Working color space CS10c: ColorInput::mode.
        constexpr EnumName ColorInputNames[] = {
            {"srgb", static_cast<std::uint32_t>(ColorInputMode::Srgb)},
            {"displayP3", static_cast<std::uint32_t>(ColorInputMode::DisplayP3)},
            {"rec2020", static_cast<std::uint32_t>(ColorInputMode::Rec2020)},
            {"kelvin", static_cast<std::uint32_t>(ColorInputMode::Kelvin)},
            {"wavelength", static_cast<std::uint32_t>(ColorInputMode::Wavelength)},
        };

        constexpr EnumName ExposureModeNames[] = {
            {"Manual", static_cast<std::uint32_t>(ExposureMode::Manual)},
            {"Auto", static_cast<std::uint32_t>(ExposureMode::Auto)},
        };

        constexpr EnumName CameraProjectionNames[] = {
            {"Perspective", static_cast<std::uint32_t>(CameraProjection::Perspective)},
        };

        constexpr EnumName AirMotorTypeNames[] = {
            {"Directional", static_cast<std::uint32_t>(AirMotorType::Directional)},
            {"Omni", static_cast<std::uint32_t>(AirMotorType::Omni)},
            {"Vortex", static_cast<std::uint32_t>(AirMotorType::Vortex)},
            {"Moving", static_cast<std::uint32_t>(AirMotorType::Moving)},
            {"Cylinder", static_cast<std::uint32_t>(AirMotorType::Cylinder)},
        };

        constexpr EnumName MistShapeNames[] = {
            {"Sphere", static_cast<std::uint32_t>(MistEmitterShape::Sphere)},
            {"Box", static_cast<std::uint32_t>(MistEmitterShape::Box)},
        };

        constexpr EnumName MistModeNames[] = {
            {"Legacy", static_cast<std::uint32_t>(MistEmitterMode::Legacy)},
            {"Point", static_cast<std::uint32_t>(MistEmitterMode::Point)},
            {"Volume", static_cast<std::uint32_t>(MistEmitterMode::Volume)},
        };

        // AIR humidity H2.
        constexpr EnumName MistWaterNames[] = {
            {"Vapor", static_cast<std::uint32_t>(MistEmitterWater::Vapor)},
            {"Liquid", static_cast<std::uint32_t>(MistEmitterWater::Liquid)},
        };

        constexpr EnumName VoxelParticipationNames[] = {
            {"automatic", static_cast<std::uint32_t>(VoxelParticipation::Automatic)},
            {"static", static_cast<std::uint32_t>(VoxelParticipation::Static)},
            {"excluded", static_cast<std::uint32_t>(VoxelParticipation::Excluded)},
        };

        constexpr EnumName VoxelOrientationNames[] = {
            {"automatic", static_cast<std::uint32_t>(VoxelOrientation::Automatic)},
            {"asAuthored", static_cast<std::uint32_t>(VoxelOrientation::AsAuthored)},
            {"outward", static_cast<std::uint32_t>(VoxelOrientation::Outward)},
        };

        constexpr EnumName ProbePlacementNames[] = {
            {"uniformFloor", static_cast<std::uint32_t>(ProbePlacement::UniformFloor)},
            {"centroid", static_cast<std::uint32_t>(ProbePlacement::Centroid)},
            {"uniform3D", static_cast<std::uint32_t>(ProbePlacement::Uniform3D)},
        };

        // ---------------------------------------------------------------------------------------------------------------
        // Physics, Trigger Collider, Character Controller.

        const FieldDescriptor PhysicsBoxFields[] = {
            {.name = "width", .type = FieldType::Float, .offset = offsetof(Physics::BoxDimensions, width), .units = "m",
                .persistence = Labeled("Physics box width")},
            {.name = "height", .type = FieldType::Float, .offset = offsetof(Physics::BoxDimensions, height), .units = "m",
                .persistence = Labeled("Physics box height")},
            {.name = "depth", .type = FieldType::Float, .offset = offsetof(Physics::BoxDimensions, depth), .units = "m",
                .persistence = Labeled("Physics box depth")},
        };

        const StructDescriptor PhysicsBox = Ecs::DescribeStruct<Physics::BoxDimensions>(PhysicsBoxFields);

        // ReadPhysicsComponent's order: body type, collider type, the schema-gated shape fields, the box, the rest.
        const FieldDescriptor PhysicsFields[] = {
            {.name = "bodyType", .type = FieldType::Enum, .offset = offsetof(Physics::PhysicsComponent, bodyType),
                .enumNames = BodyTypeNames, .enumBytes = sizeof(Physics::BodyType),
                .persistence = EnumMessages("Unsupported physics body type: {name}")},
            {.name = "colliderType", .type = FieldType::Enum, .offset = offsetof(Physics::PhysicsComponent, colliderType),
                .enumNames = PhysicsColliderNames, .enumBytes = sizeof(Physics::ColliderType),
                .persistence = EnumMessages("Unsupported physics collider type.")},
            {.name = "sphereRadius", .type = FieldType::Float, .offset = offsetof(Physics::PhysicsComponent, sphereRadius),
                .units = "m", .persistence = Labeled("Physics sphere radius", SphereSchema)},
            {.name = "capsuleRadius", .type = FieldType::Float, .offset = offsetof(Physics::PhysicsComponent, capsuleRadius),
                .units = "m", .persistence = Labeled("Physics capsule radius", CapsuleSchema)},
            {.name = "capsuleCylinderHeight", .type = FieldType::Float,
                .offset = offsetof(Physics::PhysicsComponent, capsuleCylinderHeight), .units = "m",
                .persistence = Labeled("Physics capsule cylinder height", CapsuleSchema)},
            {.name = "capsuleLocalRotation", .type = FieldType::Float3,
                .offset = offsetof(Physics::PhysicsComponent, capsuleLocalRotation), .units = "rad",
                .persistence = Since(CapsuleRotationSchema)},
            {.name = "generateContactEvents", .type = FieldType::Bool,
                .offset = offsetof(Physics::PhysicsComponent, generateContactEvents),
                .persistence = {.sinceVersion = ContactEventsSchema,
                    .typeMessage = "Physics generateContactEvents must be a boolean."}},
            {.name = "airParticipation", .type = FieldType::Enum, .offset = offsetof(Physics::PhysicsComponent, airParticipation),
                .enumNames = ParticipationNames, .enumBytes = sizeof(Physics::MovingSolidParticipation),
                .persistence = EnumMessages("Physics airParticipation must be Automatic, Always or Never.",
                    "Physics airParticipation must be Automatic, Always or Never.", MovingSolidParticipationSchema)},
            {.name = "collisionLevel", .type = FieldType::Int32, .offset = offsetof(Physics::PhysicsComponent, collisionLevel),
                .persistence = {.sinceVersion = SceneDocument::kLevelStreamingSchemaVersion, .write = FieldWrite::WhenNotDefault,
                    .read = FieldRead::Optional, .typeMessage = "Physics collisionLevel must be a whole number."}},
            {.name = "boxDimensions", .type = FieldType::Struct, .offset = offsetof(Physics::PhysicsComponent, boxDimensions),
                .nested = &PhysicsBox},
            {.name = "colliderLocalPositionOffset", .type = FieldType::Float3,
                .offset = offsetof(Physics::PhysicsComponent, colliderLocalPositionOffset), .units = "m"},
            {.name = "density", .type = FieldType::Float, .offset = offsetof(Physics::PhysicsComponent, density),
                .units = "kg/m3", .persistence = Labeled("Physics density")},
            {.name = "friction", .type = FieldType::Float, .offset = offsetof(Physics::PhysicsComponent, friction),
                .persistence = Labeled("Physics friction")},
            {.name = "restitution", .type = FieldType::Float, .offset = offsetof(Physics::PhysicsComponent, restitution),
                .persistence = Labeled("Physics restitution")},
        };

        const FieldDescriptor TriggerBoxFields[] = {
            {.name = "width", .type = FieldType::Float, .offset = offsetof(Physics::BoxDimensions, width), .units = "m",
                .persistence = Labeled("Trigger box width")},
            {.name = "height", .type = FieldType::Float, .offset = offsetof(Physics::BoxDimensions, height), .units = "m",
                .persistence = Labeled("Trigger box height")},
            {.name = "depth", .type = FieldType::Float, .offset = offsetof(Physics::BoxDimensions, depth), .units = "m",
                .persistence = Labeled("Trigger box depth")},
        };

        const StructDescriptor TriggerBox = Ecs::DescribeStruct<Physics::BoxDimensions>(TriggerBoxFields);

        const FieldDescriptor TriggerFields[] = {
            {.name = "colliderType", .type = FieldType::Enum,
                .offset = offsetof(Physics::TriggerColliderComponent, colliderType), .enumNames = TriggerColliderNames,
                .enumBytes = sizeof(Physics::ColliderType), .persistence = EnumMessages("Unsupported trigger collider type: {name}")},
            {.name = "boxDimensions", .type = FieldType::Struct,
                .offset = offsetof(Physics::TriggerColliderComponent, boxDimensions), .nested = &TriggerBox},
            {.name = "sphereRadius", .type = FieldType::Float, .offset = offsetof(Physics::TriggerColliderComponent, sphereRadius),
                .units = "m", .persistence = Labeled("Trigger sphere radius")},
            {.name = "capsuleRadius", .type = FieldType::Float,
                .offset = offsetof(Physics::TriggerColliderComponent, capsuleRadius), .units = "m",
                .persistence = Labeled("Trigger capsule radius")},
            {.name = "capsuleCylinderHeight", .type = FieldType::Float,
                .offset = offsetof(Physics::TriggerColliderComponent, capsuleCylinderHeight), .units = "m",
                .persistence = Labeled("Trigger capsule cylinder height")},
            {.name = "colliderLocalPositionOffset", .type = FieldType::Float3,
                .offset = offsetof(Physics::TriggerColliderComponent, colliderLocalPositionOffset), .units = "m"},
            {.name = "capsuleLocalRotation", .type = FieldType::Float3,
                .offset = offsetof(Physics::TriggerColliderComponent, capsuleLocalRotation), .units = "rad"},
        };

        const FieldDescriptor ControllerFields[] = {
            {.name = "capsuleRadius", .type = FieldType::Float,
                .offset = offsetof(Physics::CharacterControllerComponent, capsuleRadius), .units = "m",
                .persistence = Labeled("Controller capsule radius"), .editorLabel = "Capsule Radius"},
            {.name = "capsuleCylinderHeight", .type = FieldType::Float,
                .offset = offsetof(Physics::CharacterControllerComponent, capsuleCylinderHeight), .units = "m",
                .persistence = Labeled("Controller cylinder height"), .editorLabel = "Cylinder Height"},
            {.name = "localOffset", .type = FieldType::Float3,
                .offset = offsetof(Physics::CharacterControllerComponent, localOffset), .units = "m", .editorLabel = "Local Offset"},
            {.name = "maximumHorizontalSpeed", .type = FieldType::Float,
                .offset = offsetof(Physics::CharacterControllerComponent, maximumHorizontalSpeed), .units = "m/s",
                .persistence = Labeled("Controller horizontal speed"), .editorLabel = "Maximum Horizontal Speed"},
            {.name = "gravityScale", .type = FieldType::Float,
                .offset = offsetof(Physics::CharacterControllerComponent, gravityScale),
                .persistence = Labeled("Controller gravity scale"), .editorLabel = "Gravity Scale"},
            {.name = "jumpSpeed", .type = FieldType::Float, .offset = offsetof(Physics::CharacterControllerComponent, jumpSpeed),
                .units = "m/s", .persistence = Labeled("Controller jump speed"), .editorLabel = "Jump Speed"},
            {.name = "maximumWalkableSlope", .type = FieldType::Float,
                .offset = offsetof(Physics::CharacterControllerComponent, maximumWalkableSlope), .units = "rad",
                .persistence = Labeled("Controller walkable slope"), .editorLabel = "Maximum Walkable Slope"},
            {.name = "groundSnapDistance", .type = FieldType::Float,
                .offset = offsetof(Physics::CharacterControllerComponent, groundSnapDistance), .units = "m",
                .persistence = Labeled("Controller snap distance"), .editorLabel = "Ground Snap Distance"},
            {.name = "collisionClearance", .type = FieldType::Float,
                .offset = offsetof(Physics::CharacterControllerComponent, collisionClearance), .units = "m",
                .persistence = Labeled("Controller clearance"), .editorLabel = "Collision Clearance"},
        };

        // ---------------------------------------------------------------------------------------------------------------
        // Camera and its exposure.

        constexpr std::string_view ExposureModeValues[] = {"Manual", "Auto"};
        const ValueCheck ExposureModeCheck[] = {{.key = "mode", .kind = ValueKind::String, .oneOf = ExposureModeValues}};
        const ValueCheck ExposureLockedCheck[] = {{.key = "locked", .kind = ValueKind::Bool}};
        const ValueCheckGroup ExposureChecks[] = {
            {ExposureModeCheck, "Exposure mode must be Manual or Auto."},
            {ExposureLockedCheck, "Exposure locked must be a boolean."},
        };

        const FieldDescriptor ExposureFields[] = {
            {.name = "mode", .type = FieldType::Enum, .offset = offsetof(CameraExposure, mode), .enumNames = ExposureModeNames,
                .enumBytes = sizeof(ExposureMode)},
            {.name = "aperture", .type = FieldType::Float, .offset = offsetof(CameraExposure, aperture), .units = "f",
                .range = Range(CameraExposure::MinimumAperture, CameraExposure::MaximumAperture),
                .persistence = Labeled("Aperture")},
            {.name = "shutterSeconds", .type = FieldType::Float, .offset = offsetof(CameraExposure, shutterSeconds), .units = "s",
                .range = Range(CameraExposure::MinimumShutter, CameraExposure::MaximumShutter),
                .persistence = Labeled("Shutter speed")},
            {.name = "iso", .type = FieldType::Float, .offset = offsetof(CameraExposure, iso),
                .range = Range(CameraExposure::MinimumIso, CameraExposure::MaximumIso), .persistence = Labeled("ISO")},
            {.name = "compensation", .type = FieldType::Float, .offset = offsetof(CameraExposure, compensation), .units = "EV",
                .range = Range(-CameraExposure::MaximumCompensation, CameraExposure::MaximumCompensation),
                .persistence = Labeled("Exposure compensation")},
            {.name = "meteringMinEV100", .type = FieldType::Float, .offset = offsetof(CameraExposure, meteringMinEV100),
                .units = "EV100", .range = Range(CameraExposure::MinimumMeteringEV, CameraExposure::MaximumMeteringEV),
                .persistence = Labeled("Metering minimum")},
            {.name = "meteringMaxEV100", .type = FieldType::Float, .offset = offsetof(CameraExposure, meteringMaxEV100),
                .units = "EV100", .range = Range(CameraExposure::MinimumMeteringEV, CameraExposure::MaximumMeteringEV),
                .persistence = Labeled("Metering maximum")},
            {.name = "lowPercentile", .type = FieldType::Float, .offset = offsetof(CameraExposure, lowPercentile),
                .range = Range(0.0, 1.0), .persistence = Labeled("Low percentile")},
            {.name = "highPercentile", .type = FieldType::Float, .offset = offsetof(CameraExposure, highPercentile),
                .range = Range(0.0, 1.0), .persistence = Labeled("High percentile")},
            {.name = "brighteningSpeed", .type = FieldType::Float, .offset = offsetof(CameraExposure, brighteningSpeed),
                .units = "EV/s", .range = Range(0.0, CameraExposure::MaximumAdaptationSpeed),
                .persistence = Labeled("Brightening speed")},
            {.name = "darkeningSpeed", .type = FieldType::Float, .offset = offsetof(CameraExposure, darkeningSpeed),
                .units = "EV/s", .range = Range(0.0, CameraExposure::MaximumAdaptationSpeed),
                .persistence = Labeled("Darkening speed")},
            {.name = "locked", .type = FieldType::Bool, .offset = offsetof(CameraExposure, locked)},
        };

        bool ValidateExposure(const void* exposure, std::string& error)
        {
            const char* reason = nullptr;

            if(ValidateCameraExposure(*static_cast<const CameraExposure*>(exposure), &reason))
            {
                return true;
            }

            error = reason != nullptr ? reason : "";
            return false;
        }

        StructDescriptor DescribeExposure()
        {
            StructDescriptor descriptor = Ecs::DescribeStruct<CameraExposure>(ExposureFields);
            descriptor.checks = ExposureChecks;
            descriptor.validate = ValidateExposure;
            return descriptor;
        }

        const StructDescriptor Exposure = DescribeExposure();

        // ---------------------------------------------------------------------------------------------------------------
        // Post processing (PostProcessSettings.h): the camera's lens, the look and Post Volumes. Every field is written only when
        // it differs from its default (all effects off), so files without post processing are unchanged.

        constexpr EnumName LensFocusModeNames[] = {
            {"PhysicalLens", static_cast<std::uint32_t>(LensFocusMode::PhysicalLens)},
            {"ArtistRanges", static_cast<std::uint32_t>(LensFocusMode::ArtistRanges)},
        };

        constexpr EnumName MotionBlurStyleNames[] = {
            {"TrueShutter", static_cast<std::uint32_t>(MotionBlurStyle::TrueShutter)},
            {"Trail", static_cast<std::uint32_t>(MotionBlurStyle::Trail)},
        };

        constexpr EnumName PostVolumeShapeNames[] = {
            {"Box", static_cast<std::uint32_t>(PostVolumeShape::Box)},
            {"Sphere", static_cast<std::uint32_t>(PostVolumeShape::Sphere)},
        };

#define POST_FIELD(Type, Struct, member, kind) \
            {.name = #member, .type = FieldType::kind, .offset = offsetof(Struct, member), .persistence = OmittedWhenDefault()}

        const FieldDescriptor LensFields[] = {
            POST_FIELD(CameraLens, CameraLens, sensorWidth, Float),
            POST_FIELD(CameraLens, CameraLens, sensorHeight, Float),
            POST_FIELD(CameraLens, CameraLens, bladeCount, UInt32),
            POST_FIELD(CameraLens, CameraLens, bladeRotation, Float),
            POST_FIELD(CameraLens, CameraLens, depthOfField, Bool),
            {.name = "focusMode", .type = FieldType::Enum, .offset = offsetof(CameraLens, focusMode), .enumNames = LensFocusModeNames,
                .enumBytes = sizeof(LensFocusMode), .persistence = OmittedWhenDefault()},
            POST_FIELD(CameraLens, CameraLens, focusDistance, Float),
            POST_FIELD(CameraLens, CameraLens, autofocus, Bool),
            POST_FIELD(CameraLens, CameraLens, autofocusSpeed, Float),
            POST_FIELD(CameraLens, CameraLens, nearBlurEnd, Float),
            POST_FIELD(CameraLens, CameraLens, nearSharpStart, Float),
            POST_FIELD(CameraLens, CameraLens, farSharpEnd, Float),
            POST_FIELD(CameraLens, CameraLens, farBlurStart, Float),
            POST_FIELD(CameraLens, CameraLens, maximumBlur, Float),
            POST_FIELD(CameraLens, CameraLens, motionBlur, Bool),
            POST_FIELD(CameraLens, CameraLens, shutterAngle, Float),
            {.name = "motionBlurStyle", .type = FieldType::Enum, .offset = offsetof(CameraLens, motionBlurStyle),
                .enumNames = MotionBlurStyleNames, .enumBytes = sizeof(MotionBlurStyle), .persistence = OmittedWhenDefault()},
            POST_FIELD(CameraLens, CameraLens, chromaticAberration, Bool),
            POST_FIELD(CameraLens, CameraLens, chromaticAberrationAmount, Float),
            POST_FIELD(CameraLens, CameraLens, vignette, Bool),
            POST_FIELD(CameraLens, CameraLens, vignetteAmount, Float),
            POST_FIELD(CameraLens, CameraLens, distortion, Bool),
            POST_FIELD(CameraLens, CameraLens, distortionAmount, Float),
            POST_FIELD(CameraLens, CameraLens, grain, Bool),
            POST_FIELD(CameraLens, CameraLens, grainAmount, Float),
            POST_FIELD(CameraLens, CameraLens, grainSize, Float),
            POST_FIELD(CameraLens, CameraLens, grainIsoLink, Bool),
            POST_FIELD(CameraLens, CameraLens, lensDirt, Bool),
            {.name = "lensDirtTexture", .type = FieldType::AssetReference, .offset = offsetof(CameraLens, lensDirtTexture),
                .persistence = OmittedWhenDefault()},
            POST_FIELD(CameraLens, CameraLens, lensDirtIntensity, Float),
        };

        bool ValidateLensValue(const void* value, std::string& error)
        {
            return PostProcessSettings::ValidateLens(*static_cast<const CameraLens*>(value), &error);
        }

        StructDescriptor DescribeLens()
        {
            StructDescriptor descriptor = Ecs::DescribeStruct<CameraLens>(LensFields);
            descriptor.validate = ValidateLensValue;
            return descriptor;
        }

        const StructDescriptor Lens = DescribeLens();

        const FieldDescriptor GradeFields[] = {
            POST_FIELD(PostGrade, PostGrade, temperature, Float),
            POST_FIELD(PostGrade, PostGrade, tint, Float),
            POST_FIELD(PostGrade, PostGrade, exposure, Float),
            POST_FIELD(PostGrade, PostGrade, contrast, Float),
            POST_FIELD(PostGrade, PostGrade, saturation, Float),
            POST_FIELD(PostGrade, PostGrade, vibrance, Float),
            POST_FIELD(PostGrade, PostGrade, lift, FloatArray3),
            POST_FIELD(PostGrade, PostGrade, gamma, FloatArray3),
            POST_FIELD(PostGrade, PostGrade, gain, FloatArray3),
            POST_FIELD(PostGrade, PostGrade, mixRed, FloatArray3),
            POST_FIELD(PostGrade, PostGrade, mixGreen, FloatArray3),
            POST_FIELD(PostGrade, PostGrade, mixBlue, FloatArray3),
            POST_FIELD(PostGrade, PostGrade, lut, String),
            POST_FIELD(PostGrade, PostGrade, lutStrength, Float),
        };

        const StructDescriptor Grade = Ecs::DescribeStruct<PostGrade>(GradeFields);

        const FieldDescriptor LookFields[] = {
            POST_FIELD(PostLook, PostLook, bloom, Bool),
            POST_FIELD(PostLook, PostLook, bloomStrength, Float),
            POST_FIELD(PostLook, PostLook, bloomSpread, Float),
            POST_FIELD(PostLook, PostLook, glare, Bool),
            POST_FIELD(PostLook, PostLook, glareStrength, Float),
            POST_FIELD(PostLook, PostLook, halation, Bool),
            POST_FIELD(PostLook, PostLook, halationAmount, Float),
            POST_FIELD(PostLook, PostLook, halationTint, FloatArray3),
            POST_FIELD(PostLook, PostLook, ghosts, Bool),
            POST_FIELD(PostLook, PostLook, ghostStrength, Float),
            POST_FIELD(PostLook, PostLook, grading, Bool),
            {.name = "grade", .type = FieldType::Struct, .offset = offsetof(PostLook, grade), .nested = &Grade,
                .persistence = OmittedWhenDefault()},
        };

        bool ValidateLookValue(const void* value, std::string& error)
        {
            return PostProcessSettings::ValidateLook(*static_cast<const PostLook*>(value), &error);
        }

        StructDescriptor DescribeLook()
        {
            StructDescriptor descriptor = Ecs::DescribeStruct<PostLook>(LookFields);
            descriptor.validate = ValidateLookValue;
            return descriptor;
        }

        const StructDescriptor Look = DescribeLook();

        const FieldDescriptor PostVolumeFields[] = {
            {.name = "enabled", .type = FieldType::Bool, .offset = offsetof(PostVolumeComponent, enabled)},
            {.name = "shape", .type = FieldType::Enum, .offset = offsetof(PostVolumeComponent, shape), .enumNames = PostVolumeShapeNames,
                .enumBytes = sizeof(PostVolumeShape), .persistence = EnumMessages("Post Volume shape must be Box or Sphere.")},
            {.name = "blendDistance", .type = FieldType::Float, .offset = offsetof(PostVolumeComponent, blendDistance), .units = "m",
                .range = Range(0.0, PostVolumeComponent::MaximumBlendDistance)},
            {.name = "priority", .type = FieldType::Int32, .offset = offsetof(PostVolumeComponent, priority)},
            {.name = "weight", .type = FieldType::Float, .offset = offsetof(PostVolumeComponent, weight), .range = Range(0.0, 1.0)},
            POST_FIELD(PostVolumeComponent, PostVolumeComponent, overrideBloom, Bool),
            POST_FIELD(PostVolumeComponent, PostVolumeComponent, overrideGlare, Bool),
            POST_FIELD(PostVolumeComponent, PostVolumeComponent, overrideHalation, Bool),
            POST_FIELD(PostVolumeComponent, PostVolumeComponent, overrideGhosts, Bool),
            POST_FIELD(PostVolumeComponent, PostVolumeComponent, overrideGrading, Bool),
            {.name = "look", .type = FieldType::Struct, .offset = offsetof(PostVolumeComponent, look), .nested = &Look,
                .persistence = OmittedWhenDefault()},
        };

#undef POST_FIELD

        const FieldDescriptor RenderOptionsFields[] = {
            {.name = "motionBlur", .type = FieldType::Bool, .offset = offsetof(RenderOptionsComponent, motionBlur)},
        };

        // UV tiling per mesh and object (U2/U3): the per-slot overrides are a variable-size list, persisted through their own
        // codec as {"<slot>": {"tiling": [u, v], "offset": [u, v]}} (sorted, so the bytes are deterministic).
        const Ecs::CustomFieldCodec SurfaceUVSlotsCodec{
            .equal = [](const void* left, const void* right)
            {
                using Slots = std::vector<MeshSlotUVTransform>;
                return *static_cast<const Slots*>(left) == *static_cast<const Slots*>(right);
            },
            .copy = [](void* target, const void* source)
            {
                using Slots = std::vector<MeshSlotUVTransform>;
                *static_cast<Slots*>(target) = *static_cast<const Slots*>(source);
            },
            .toJson = [](const void* value)
            {
                return SurfaceUV::SlotsToJsonText(*static_cast<const std::vector<MeshSlotUVTransform>*>(value));
            },
            .fromJson = [](void* value, std::string_view json, std::string& error)
            {
                return SurfaceUV::SlotsFromJsonText(json, *static_cast<std::vector<MeshSlotUVTransform>*>(value), error);
            },
            .toBytes = [](const void* value)
            {
                const std::string text = SurfaceUV::SlotsToJsonText(*static_cast<const std::vector<MeshSlotUVTransform>*>(value));
                std::vector<std::byte> bytes(text.size());
                std::transform(text.begin(), text.end(), bytes.begin(), [](char c) { return static_cast<std::byte>(c); });
                return bytes;
            },
            .fromBytes = [](void* value, std::span<const std::byte> bytes, std::string& error)
            {
                std::string text(bytes.size(), '\0');
                std::transform(bytes.begin(), bytes.end(), text.begin(), [](std::byte b) { return static_cast<char>(b); });
                return SurfaceUV::SlotsFromJsonText(text, *static_cast<std::vector<MeshSlotUVTransform>*>(value), error);
            },
        };

        const FieldDescriptor SurfaceUVFields[] = {
            {.name = "followObjectSize", .type = FieldType::Bool, .offset = offsetof(SurfaceUVComponent, followObjectSize),
                .persistence = OmittedWhenDefault(), .editorLabel = "UVs Follow Object Size"},
            {.name = "textureSize", .type = FieldType::Float, .offset = offsetof(SurfaceUVComponent, textureSize), .units = "m",
                .range = Range(SurfaceUVComponent::MinimumTextureSize, SurfaceUVComponent::MaximumTextureSize),
                .persistence = OmittedWhenDefault(), .editorLabel = "Texture Size"},
            {.name = "slots", .type = FieldType::Custom, .offset = offsetof(SurfaceUVComponent, slots),
                .custom = &SurfaceUVSlotsCodec, .persistence = OmittedWhenDefault()},
        };

        bool ValidateSurfaceUVValue(const void* value, std::string& error)
        {
            return ValidateSurfaceUVComponent(*static_cast<const SurfaceUVComponent*>(value), &error);
        }

        bool ValidatePostVolumeValue(const void* value, std::string& error)
        {
            return PostProcessSettings::ValidateVolume(*static_cast<const PostVolumeComponent*>(value), &error);
        }

        const ValueCheck CameraFlagChecks[] = {{.key = "enabled", .kind = ValueKind::Bool}, {.key = "main", .kind = ValueKind::Bool}};
        constexpr std::string_view PerspectiveOnly[] = {"Perspective"};
        const ValueCheck CameraProjectionCheck[] = {{.key = "projection", .kind = ValueKind::String, .oneOf = PerspectiveOnly}};
        const ValueCheckGroup CameraChecks[] = {
            {CameraFlagChecks, "Camera enabled and main must be booleans."},
            {CameraProjectionCheck, "Camera projection must be Perspective."},
        };

        const FieldDescriptor CameraFields[] = {
            {.name = "enabled", .type = FieldType::Bool, .offset = offsetof(CameraComponent, enabled)},
            // A duplicate never takes the Main Camera designation.
            {.name = "main", .type = FieldType::Bool, .offset = offsetof(CameraComponent, main),
                .duplication = FieldDuplication::Reset},
            {.name = "verticalFov", .type = FieldType::Float, .offset = offsetof(CameraComponent, verticalFov), .units = "rad",
                .range = Range(CameraComponent::MinimumVerticalFov, CameraComponent::MaximumVerticalFov),
                .persistence = Labeled("Camera vertical FOV")},
            {.name = "nearPlane", .type = FieldType::Float, .offset = offsetof(CameraComponent, nearPlane), .units = "m",
                .persistence = Labeled("Camera near plane")},
            {.name = "farPlane", .type = FieldType::Float, .offset = offsetof(CameraComponent, farPlane), .units = "m",
                .persistence = Labeled("Camera far plane")},
            // Absent in scenes from before exposure existed: the reader's legacy hook gives those the reference exposure.
            {.name = "exposure", .type = FieldType::Struct, .offset = offsetof(CameraComponent, exposure), .nested = &Exposure,
                .persistence = {.read = FieldRead::Optional}},
            // Only perspective cameras exist; the file states it (the value check above refuses anything else).
            {.name = "projection", .type = FieldType::Enum, .offset = offsetof(CameraComponent, projection),
                .enumNames = CameraProjectionNames, .enumBytes = sizeof(CameraProjection)},
            // Post processing: absent in files from before it and whenever every lens field has its default.
            {.name = "lens", .type = FieldType::Struct, .offset = offsetof(CameraComponent, lens), .nested = &Lens,
                .persistence = OmittedWhenDefault()},
        };

        // ---------------------------------------------------------------------------------------------------------------
        // Light.

        const ValueCheck LightEnabledCheck[] = {{.key = "enabled", .kind = ValueKind::Bool}};
        const ValueCheck LightTypeCheck[] = {{.key = "type", .kind = ValueKind::String}};
        const ValueCheckGroup LightChecks[] = {
            {LightEnabledCheck, "Light enabled must be a boolean."},
            {LightTypeCheck, "Light type must be Point, Spot, Directional or Area."},
        };

        // ReadLightComponent's order. Before schema 14 (legacy light units) rangeAttenuation and affectsAtmosphere are not
        // stored; the legacy hook keeps the range for MigrateLegacyLightUnits.
        const FieldDescriptor LightFields[] = {
            {.name = "type", .type = FieldType::Enum, .offset = offsetof(LightComponent, type), .enumNames = LightTypeNames,
                .enumBytes = sizeof(LightType), .persistence = EnumMessages("Light type must be Point, Spot, Directional or Area.")},
            {.name = "enabled", .type = FieldType::Bool, .offset = offsetof(LightComponent, enabled)},
            {.name = "color", .type = FieldType::ColorRgb, .offset = offsetof(LightComponent, color),
                .range = Range(0.0, LightComponent::MaximumColorChannel)},
            {.name = "intensity", .type = FieldType::Float, .offset = offsetof(LightComponent, intensity), .units = "lm",
                .range = Range(0.0, LightComponent::MaximumIntensity), .persistence = Labeled("Light intensity")},
            {.name = "range", .type = FieldType::Float, .offset = offsetof(LightComponent, range), .units = "m",
                .range = Range(LightComponent::MinimumRange, LightComponent::MaximumRange), .persistence = Labeled("Light range")},
            {.name = "innerConeAngle", .type = FieldType::Float, .offset = offsetof(LightComponent, innerConeAngle), .units = "rad",
                .persistence = Labeled("Light inner cone angle")},
            {.name = "outerConeAngle", .type = FieldType::Float, .offset = offsetof(LightComponent, outerConeAngle), .units = "rad",
                .range = Range(LightComponent::MinimumOuterConeAngle, LightComponent::MaximumOuterConeAngle),
                .persistence = Labeled("Light outer cone angle")},
            {.name = "angularRadius", .type = FieldType::Float, .offset = offsetof(LightComponent, angularRadius), .units = "rad",
                .persistence = OptionalLabeled("Angular radius")},
            // Light radius plan (2026-12-02): absent in older scenes, which read the default (2.5 cm).
            {.name = "sourceRadius", .type = FieldType::Float, .offset = offsetof(LightComponent, sourceRadius), .units = "m",
                .range = Range(0.0, LightComponent::MaximumSourceRadius), .persistence = OptionalLabeled("Light source radius")},
            {.name = "rangeAttenuation", .type = FieldType::Bool, .offset = offsetof(LightComponent, rangeAttenuation),
                .persistence = {.sinceVersion = PhysicalLightingSchema, .typeMessage = "Light rangeAttenuation must be a boolean."}},
            // Physical sky S2: written only when false.
            {.name = "affectsAtmosphere", .type = FieldType::Bool, .offset = offsetof(LightComponent, affectsAtmosphere),
                .persistence = {.sinceVersion = PhysicalLightingSchema, .write = FieldWrite::WhenNotDefault,
                    .read = FieldRead::Optional, .typeMessage = "Light affectsAtmosphere must be a boolean."}},
            // Working color space CS10/CS10c: written only when not the default (sRGB values, purity 0, 6500 K, 589 nm).
            {.name = "colorInput", .type = FieldType::Enum, .offset = offsetof(LightComponent, colorInput) + offsetof(ColorInput, mode),
                .enumNames = ColorInputNames, .enumBytes = sizeof(ColorInputMode),
                .persistence = {.write = FieldWrite::WhenNotDefault, .read = FieldRead::Optional,
                    .invalidMessage = "Light colorInput must be srgb, displayP3, rec2020, kelvin or wavelength."}},
            {.name = "colorKelvin", .type = FieldType::Float, .offset = offsetof(LightComponent, colorInput) + offsetof(ColorInput, kelvin),
                .units = "K", .range = Range(ColorInput::MinimumKelvin, ColorInput::MaximumKelvin),
                .persistence = {.write = FieldWrite::WhenNotDefault, .read = FieldRead::Optional, .errorLabel = "Light colorKelvin"}},
            {.name = "colorWavelength", .type = FieldType::Float,
                .offset = offsetof(LightComponent, colorInput) + offsetof(ColorInput, wavelength), .units = "nm",
                .range = Range(ColorInput::MinimumWavelength, ColorInput::MaximumWavelength),
                .persistence = {.write = FieldWrite::WhenNotDefault, .read = FieldRead::Optional, .errorLabel = "Light colorWavelength"}},
            {.name = "colorPurity", .type = FieldType::Float, .offset = offsetof(LightComponent, colorInput) + offsetof(ColorInput, purity),
                .range = Range(0.0, ColorSpace::MaximumPurity),
                .persistence = {.write = FieldWrite::WhenNotDefault, .read = FieldRead::Optional, .errorLabel = "Light colorPurity"}},
            // Area lights (2026-12-23): written only when not the default, so scenes without Area Lights are byte-identical and
            // older scenes read the defaults.
            {.name = "areaShape", .type = FieldType::Enum, .offset = offsetof(LightComponent, areaShape),
                .enumNames = AreaLightShapeNames, .enumBytes = sizeof(AreaLightShape),
                .persistence = {.write = FieldWrite::WhenNotDefault, .read = FieldRead::Optional,
                    .invalidMessage = "Area light shape must be Rectangle or Disk."}, .editorLabel = "Shape"},
            {.name = "areaWidth", .type = FieldType::Float, .offset = offsetof(LightComponent, areaWidth), .units = "m",
                .range = Range(LightComponent::MinimumAreaSize, LightComponent::MaximumAreaSize),
                .persistence = AreaPersistence("Area light width"), .editorLabel = "Width"},
            {.name = "areaHeight", .type = FieldType::Float, .offset = offsetof(LightComponent, areaHeight), .units = "m",
                .range = Range(LightComponent::MinimumAreaSize, LightComponent::MaximumAreaSize),
                .persistence = AreaPersistence("Area light height"), .editorLabel = "Height"},
            {.name = "areaDiameter", .type = FieldType::Float, .offset = offsetof(LightComponent, areaDiameter), .units = "m",
                .range = Range(LightComponent::MinimumAreaSize, LightComponent::MaximumAreaSize),
                .persistence = AreaPersistence("Area light diameter"), .editorLabel = "Diameter"},
            {.name = "areaTwoSided", .type = FieldType::Bool, .offset = offsetof(LightComponent, areaTwoSided),
                .persistence = OmittedWhenDefault("Light areaTwoSided must be a boolean."), .editorLabel = "Two Sided"},
            {.name = "areaSpread", .type = FieldType::Float, .offset = offsetof(LightComponent, areaSpread), .units = "rad",
                .range = Range(LightComponent::MinimumAreaSpread, LightComponent::MaximumAreaSpread),
                .persistence = AreaPersistence("Area light spread"), .editorLabel = "Spread"},
            {.name = "barnDoorAngleRight", .type = FieldType::Float,
                .offset = offsetof(LightComponent, barnDoorAngles) + AreaLightFlapRight * sizeof(float), .units = "rad",
                .range = Range(0.0, LightComponent::MaximumBarnDoorAngle), .persistence = AreaPersistence("Barn door angle")},
            {.name = "barnDoorAngleLeft", .type = FieldType::Float,
                .offset = offsetof(LightComponent, barnDoorAngles) + AreaLightFlapLeft * sizeof(float), .units = "rad",
                .range = Range(0.0, LightComponent::MaximumBarnDoorAngle), .persistence = AreaPersistence("Barn door angle")},
            {.name = "barnDoorAngleTop", .type = FieldType::Float,
                .offset = offsetof(LightComponent, barnDoorAngles) + AreaLightFlapTop * sizeof(float), .units = "rad",
                .range = Range(0.0, LightComponent::MaximumBarnDoorAngle), .persistence = AreaPersistence("Barn door angle")},
            {.name = "barnDoorAngleBottom", .type = FieldType::Float,
                .offset = offsetof(LightComponent, barnDoorAngles) + AreaLightFlapBottom * sizeof(float), .units = "rad",
                .range = Range(0.0, LightComponent::MaximumBarnDoorAngle), .persistence = AreaPersistence("Barn door angle")},
            {.name = "barnDoorLengthRight", .type = FieldType::Float,
                .offset = offsetof(LightComponent, barnDoorLengths) + AreaLightFlapRight * sizeof(float), .units = "m",
                .range = Range(0.0, LightComponent::MaximumBarnDoorLength), .persistence = AreaPersistence("Barn door length")},
            {.name = "barnDoorLengthLeft", .type = FieldType::Float,
                .offset = offsetof(LightComponent, barnDoorLengths) + AreaLightFlapLeft * sizeof(float), .units = "m",
                .range = Range(0.0, LightComponent::MaximumBarnDoorLength), .persistence = AreaPersistence("Barn door length")},
            {.name = "barnDoorLengthTop", .type = FieldType::Float,
                .offset = offsetof(LightComponent, barnDoorLengths) + AreaLightFlapTop * sizeof(float), .units = "m",
                .range = Range(0.0, LightComponent::MaximumBarnDoorLength), .persistence = AreaPersistence("Barn door length")},
            {.name = "barnDoorLengthBottom", .type = FieldType::Float,
                .offset = offsetof(LightComponent, barnDoorLengths) + AreaLightFlapBottom * sizeof(float), .units = "m",
                .range = Range(0.0, LightComponent::MaximumBarnDoorLength), .persistence = AreaPersistence("Barn door length")},
            {.name = "areaSourceTexture", .type = FieldType::AssetReference, .offset = offsetof(LightComponent, areaSourceTexture),
                .persistence = OmittedWhenDefault("Light areaSourceTexture must be a string."), .editorLabel = "Source Texture"},
            // Celestial body (custom sky SK-1/SK-2, 2026-12-26): written only when not the default, so older scenes are
            // byte-identical and read the defaults (today's disk, no glow).
            {.name = "surfaceTexture", .type = FieldType::AssetReference, .offset = offsetof(LightComponent, surfaceTexture),
                .persistence = OmittedWhenDefault("Light surfaceTexture must be a string."), .editorLabel = "Surface Texture"},
            {.name = "limbDarkening", .type = FieldType::Float, .offset = offsetof(LightComponent, limbDarkening),
                .range = Range(0.0, 1.0), .persistence = AreaPersistence("Light limb darkening"), .editorLabel = "Limb Darkening"},
            {.name = "surfaceRotation", .type = FieldType::Float, .offset = offsetof(LightComponent, surfaceRotation), .units = "rad",
                .persistence = AreaPersistence("Light surface rotation"), .editorLabel = "Rotation"},
            {.name = "surfaceSpin", .type = FieldType::Float, .offset = offsetof(LightComponent, surfaceSpin), .units = "rad/s",
                .range = Range(-LightComponent::MaximumSurfaceSpin, LightComponent::MaximumSurfaceSpin),
                .persistence = AreaPersistence("Light surface spin"), .editorLabel = "Spin"},
            {.name = "flipbookColumns", .type = FieldType::UInt32, .offset = offsetof(LightComponent, flipbookColumns),
                .range = Range(1.0, LightComponent::MaximumFlipbookCells), .persistence = AreaPersistence("Light flipbook columns"),
                .editorLabel = "Flipbook Columns"},
            {.name = "flipbookRows", .type = FieldType::UInt32, .offset = offsetof(LightComponent, flipbookRows),
                .range = Range(1.0, LightComponent::MaximumFlipbookCells), .persistence = AreaPersistence("Light flipbook rows"),
                .editorLabel = "Flipbook Rows"},
            {.name = "flipbookFramesPerSecond", .type = FieldType::Float, .offset = offsetof(LightComponent, flipbookFramesPerSecond),
                .range = Range(0.0, LightComponent::MaximumFlipbookFramesPerSecond),
                .persistence = AreaPersistence("Light flipbook frames per second"), .editorLabel = "Flipbook FPS"},
            {.name = "glowIntensity", .type = FieldType::Float, .offset = offsetof(LightComponent, glowIntensity),
                .range = Range(0.0, 1.0), .persistence = AreaPersistence("Light glow intensity"), .editorLabel = "Glow Intensity"},
            {.name = "glowRadius", .type = FieldType::Float, .offset = offsetof(LightComponent, glowRadius), .units = "rad",
                .persistence = AreaPersistence("Light glow radius"), .editorLabel = "Glow Radius"},
            {.name = "glowFalloff", .type = FieldType::Float, .offset = offsetof(LightComponent, glowFalloff),
                .range = Range(LightComponent::MinimumGlowFalloff, LightComponent::MaximumGlowFalloff),
                .persistence = AreaPersistence("Light glow falloff"), .editorLabel = "Glow Falloff"},
            {.name = "glowTexture", .type = FieldType::AssetReference, .offset = offsetof(LightComponent, glowTexture),
                .persistence = OmittedWhenDefault("Light glowTexture must be a string."), .editorLabel = "Glow Texture"},
        };

        // ---------------------------------------------------------------------------------------------------------------
        // Script, Audio Source, Audio Listener, Acoustics.

        const ValueCheck ScriptTypeChecks[] = {{.key = "enabled", .kind = ValueKind::Bool},
            {.key = "scriptReference", .kind = ValueKind::String}, {.key = "className", .kind = ValueKind::String}};
        const ValueCheckGroup ScriptChecks[] = {{ScriptTypeChecks, "Invalid Script field types for object {id}."}};

        const FieldDescriptor ScriptFields[] = {
            {.name = "enabled", .type = FieldType::Bool, .offset = offsetof(ScriptComponent, enabled)},
            {.name = "scriptReference", .type = FieldType::AssetReference, .offset = offsetof(ScriptComponent, scriptReference)},
            {.name = "className", .type = FieldType::String, .offset = offsetof(ScriptComponent, className)},
        };

        constexpr std::string_view AudioSourceTypeMessage = "Invalid Audio Source field types for object {id}.";
        const ValueCheck AudioSourceTypeChecks[] = {{.key = "enabled", .kind = ValueKind::Bool},
            {.key = "eventGuid", .kind = ValueKind::String}, {.key = "eventPath", .kind = ValueKind::String},
            {.key = "autoplay", .kind = ValueKind::Bool}};
        const ValueCheckGroup AudioSourceChecks[] = {{AudioSourceTypeChecks, AudioSourceTypeMessage}};

        const FieldDescriptor AudioSourceFields[] = {
            {.name = "enabled", .type = FieldType::Bool, .offset = offsetof(AudioSourceComponent, enabled)},
            {.name = "eventGuid", .type = FieldType::String, .offset = offsetof(AudioSourceComponent, eventGuid)},
            {.name = "eventPath", .type = FieldType::String, .offset = offsetof(AudioSourceComponent, eventPath)},
            {.name = "autoplay", .type = FieldType::Bool, .offset = offsetof(AudioSourceComponent, autoplay)},
            // Written only when set, so scenes that do not use them stay byte-identical.
            {.name = "sourceCentricReflections", .type = FieldType::Bool,
                .offset = offsetof(AudioSourceComponent, sourceCentricReflections),
                .persistence = OmittedWhenDefault(AudioSourceTypeMessage)},
            {.name = "bakedReflections", .type = FieldType::Bool, .offset = offsetof(AudioSourceComponent, bakedReflections),
                .persistence = OmittedWhenDefault(AudioSourceTypeMessage)},
            {.name = "pathing", .type = FieldType::Bool, .offset = offsetof(AudioSourceComponent, pathing),
                .persistence = OmittedWhenDefault(AudioSourceTypeMessage)},
        };

        const ValueCheck AudioListenerTypeChecks[] = {{.key = "enabled", .kind = ValueKind::Bool},
            {.key = "bakedReflections", .kind = ValueKind::Bool, .optional = true}};
        const ValueCheckGroup AudioListenerChecks[] = {{AudioListenerTypeChecks, "Invalid Audio Listener field types for object {id}."}};

        const FieldDescriptor AudioListenerFields[] = {
            {.name = "enabled", .type = FieldType::Bool, .offset = offsetof(AudioListenerComponent, enabled)},
            {.name = "bakedReflections", .type = FieldType::Bool, .offset = offsetof(AudioListenerComponent, bakedReflections),
                .persistence = OmittedWhenDefault()},
        };

        const FieldDescriptor AcousticsFields[] = {
            {.name = "enabled", .type = FieldType::Bool, .offset = offsetof(AcousticSettings, enabled)},
            {.name = "submeshMaterials", .type = FieldType::StringMap, .offset = offsetof(AcousticSettings, submeshMaterials)},
        };

        // ---------------------------------------------------------------------------------------------------------------
        // Steam Audio Probe Volume.

        const FieldDescriptor ReflectionBakeFields[] = {
            {.name = "rays", .type = FieldType::UInt32, .offset = offsetof(ReflectionBakeSettings, rays),
                .range = Range(ReflectionBakeSettings::MinimumRays, ReflectionBakeSettings::MaximumRays)},
            {.name = "diffuseSamples", .type = FieldType::UInt32, .offset = offsetof(ReflectionBakeSettings, diffuseSamples),
                .range = Range(ReflectionBakeSettings::MinimumDiffuseSamples, ReflectionBakeSettings::MaximumDiffuseSamples)},
            {.name = "bounces", .type = FieldType::UInt32, .offset = offsetof(ReflectionBakeSettings, bounces),
                .range = Range(ReflectionBakeSettings::MinimumBounces, ReflectionBakeSettings::MaximumBounces)},
            {.name = "irradianceMinimumDistance", .type = FieldType::Float,
                .offset = offsetof(ReflectionBakeSettings, irradianceMinimumDistance), .units = "m",
                .range = Range(ReflectionBakeSettings::MinimumIrradianceDistance, ReflectionBakeSettings::MaximumIrradianceDistance)},
        };

        const StructDescriptor ReflectionBake = Ecs::DescribeStruct<ReflectionBakeSettings>(ReflectionBakeFields);

        const FieldDescriptor PathingBakeFields[] = {
            {.name = "samples", .type = FieldType::UInt32, .offset = offsetof(PathingBakeSettings, samples),
                .range = Range(PathingBakeSettings::MinimumSamples, PathingBakeSettings::MaximumSamples)},
            {.name = "radius", .type = FieldType::Float, .offset = offsetof(PathingBakeSettings, radius), .units = "m",
                .range = Range(PathingBakeSettings::MinimumRadius, PathingBakeSettings::MaximumRadius)},
            {.name = "threshold", .type = FieldType::Float, .offset = offsetof(PathingBakeSettings, threshold),
                .range = Range(0.0, 1.0)},
            {.name = "visibilityRange", .type = FieldType::Float, .offset = offsetof(PathingBakeSettings, visibilityRange),
                .units = "m", .range = Range(PathingBakeSettings::MinimumRadius, PathingBakeSettings::MaximumRange)},
            {.name = "pathRange", .type = FieldType::Float, .offset = offsetof(PathingBakeSettings, pathRange), .units = "m",
                .range = Range(PathingBakeSettings::MinimumRadius, PathingBakeSettings::MaximumRange)},
        };

        const StructDescriptor PathingBake = Ecs::DescribeStruct<PathingBakeSettings>(PathingBakeFields);

        // The generated references (probe batch, baked reflections, baked pathing) are absent until generated, and a
        // duplicate starts without them.
        const FieldDescriptor ProbeVolumeFields[] = {
            {.name = "enabled", .type = FieldType::Bool, .offset = offsetof(ProbeVolumeComponent, enabled)},
            {.name = "placement", .type = FieldType::Enum, .offset = offsetof(ProbeVolumeComponent, placement),
                .enumNames = ProbePlacementNames, .enumBytes = sizeof(ProbePlacement),
                .persistence = EnumMessages("Unknown probe placement '{name}'.")},
            {.name = "size", .type = FieldType::FloatArray3, .offset = offsetof(ProbeVolumeComponent, size), .units = "m"},
            {.name = "probeSpacing", .type = FieldType::Float, .offset = offsetof(ProbeVolumeComponent, probeSpacing), .units = "m"},
            {.name = "heightAboveFloor", .type = FieldType::Float, .offset = offsetof(ProbeVolumeComponent, heightAboveFloor),
                .units = "m"},
            {.name = "manualProbes", .type = FieldType::Float3List, .offset = offsetof(ProbeVolumeComponent, manualProbes),
                .units = "m"},
            {.name = "probeBatch", .type = FieldType::AssetReference, .offset = offsetof(ProbeVolumeComponent, probeBatch),
                .persistence = {.read = FieldRead::Optional}, .duplication = FieldDuplication::Reset},
            {.name = "filterInsideSolids", .type = FieldType::Bool, .offset = offsetof(ProbeVolumeComponent, filterInsideSolids),
                .persistence = OmittedWhenDefault()},
            {.name = "bakeSettings", .type = FieldType::Struct, .offset = offsetof(ProbeVolumeComponent, bakeSettings),
                .nested = &ReflectionBake, .persistence = OmittedWhenDefault()},
            {.name = "bakedReflections", .type = FieldType::AssetReference,
                .offset = offsetof(ProbeVolumeComponent, bakedReflections), .persistence = OmittedWhenDefault(),
                .duplication = FieldDuplication::Reset},
            {.name = "pathingEnabled", .type = FieldType::Bool, .offset = offsetof(ProbeVolumeComponent, pathingEnabled),
                .persistence = OmittedWhenDefault()},
            {.name = "pathingSettings", .type = FieldType::Struct, .offset = offsetof(ProbeVolumeComponent, pathingSettings),
                .nested = &PathingBake, .persistence = OmittedWhenDefault()},
            {.name = "bakedPathing", .type = FieldType::AssetReference, .offset = offsetof(ProbeVolumeComponent, bakedPathing),
                .persistence = OmittedWhenDefault(), .duplication = FieldDuplication::Reset},
        };

        // ---------------------------------------------------------------------------------------------------------------
        // Voxel, Air Motor, Mist Emitter.

        const FieldDescriptor VoxelFields[] = {
            {.name = "participation", .type = FieldType::Enum, .offset = offsetof(VoxelSettings, participation),
                .enumNames = VoxelParticipationNames, .enumBytes = sizeof(VoxelParticipation),
                .persistence = EnumMessages("Invalid voxel settings.")},
            {.name = "orientation", .type = FieldType::Enum, .offset = offsetof(VoxelSettings, orientation),
                .enumNames = VoxelOrientationNames, .enumBytes = sizeof(VoxelOrientation),
                .persistence = EnumMessages("Invalid voxel settings.")},
        };

        const ValueCheck AirMotorTypeChecks[] = {{.key = "enabled", .kind = ValueKind::Bool}, {.key = "type", .kind = ValueKind::String}};
        const ValueCheckGroup AirMotorChecks[] = {{AirMotorTypeChecks, "Air Motor enabled must be a boolean and type a name."}};

        // Schema 21 adds the emission origin (and an emission radius, replaced in schema 22 by the shape fields; the legacy
        // hook reads and migrates it).
        const FieldDescriptor AirMotorFields[] = {
            {.name = "enabled", .type = FieldType::Bool, .offset = offsetof(AirMotorComponent, enabled)},
            {.name = "type", .type = FieldType::Enum, .offset = offsetof(AirMotorComponent, type), .enumNames = AirMotorTypeNames,
                .enumBytes = sizeof(AirMotorType),
                .persistence = EnumMessages("Air Motor type must be Directional, Omni, Vortex, Moving or Cylinder.")},
            {.name = "strength", .type = FieldType::Float, .offset = offsetof(AirMotorComponent, strength), .units = "m/s2",
                .range = Range(0.0, AirMotorComponent::MaximumStrength), .persistence = Labeled("Air Motor strength")},
            {.name = "falloff", .type = FieldType::Float, .offset = offsetof(AirMotorComponent, falloff), .range = Range(0.0, 1.0),
                .persistence = Labeled("Air Motor falloff")},
            {.name = "halfExtents", .type = FieldType::Float3, .offset = offsetof(AirMotorComponent, halfExtents), .units = "m",
                .range = Range(AirMotorComponent::MinimumSize, AirMotorComponent::MaximumSize)},
            {.name = "radius", .type = FieldType::Float, .offset = offsetof(AirMotorComponent, radius), .units = "m",
                .range = Range(AirMotorComponent::MinimumSize, AirMotorComponent::MaximumSize),
                .persistence = Labeled("Air Motor radius")},
            {.name = "length", .type = FieldType::Float, .offset = offsetof(AirMotorComponent, length), .units = "m",
                .range = Range(AirMotorComponent::MinimumSize, AirMotorComponent::MaximumSize),
                .persistence = Labeled("Air Motor length")},
            {.name = "inwardPull", .type = FieldType::Float, .offset = offsetof(AirMotorComponent, inwardPull), .units = "m/s2",
                .range = Range(0.0, AirMotorComponent::MaximumInwardPull), .persistence = Labeled("Air Motor inward pull")},
            {.name = "coupling", .type = FieldType::Float, .offset = offsetof(AirMotorComponent, coupling), .units = "1/s",
                .range = Range(0.0, AirMotorComponent::MaximumCoupling), .persistence = Labeled("Air Motor coupling")},
            {.name = "emissionOrigin", .type = FieldType::Float3, .offset = offsetof(AirMotorComponent, emissionOrigin),
                .units = "m", .range = Range(-AirMotorComponent::MaximumEmissionOffset, AirMotorComponent::MaximumEmissionOffset),
                .persistence = Since(AirMotorEmissionSchema)},
            {.name = "emissionSemiAxes", .type = FieldType::Float3, .offset = offsetof(AirMotorComponent, emissionSemiAxes),
                .units = "m", .persistence = Since(AirMotorShapeSchema)},
            {.name = "emissionRotation", .type = FieldType::Float3, .offset = offsetof(AirMotorComponent, emissionRotation),
                .units = "rad", .range = Range(-AirMotorComponent::MaximumEmissionRotation, AirMotorComponent::MaximumEmissionRotation),
                .persistence = Since(AirMotorShapeSchema)},
        };

        const ValueCheck MistTypeChecks[] = {{.key = "enabled", .kind = ValueKind::Bool}, {.key = "shape", .kind = ValueKind::String}};
        const ValueCheckGroup MistChecks[] = {{MistTypeChecks, "Mist Emitter enabled must be a boolean and shape a name."}};

        // Every key is accepted by every schema from 23 on; the mode fields (schema 25) are refused by older scenes in the
        // reader's hook, with their own message, before any field is read.
        const FieldDescriptor MistFields[] = {
            {.name = "enabled", .type = FieldType::Bool, .offset = offsetof(MistEmitterComponent, enabled)},
            {.name = "shape", .type = FieldType::Enum, .offset = offsetof(MistEmitterComponent, shape), .enumNames = MistShapeNames,
                .enumBytes = sizeof(MistEmitterShape), .persistence = EnumMessages("Mist Emitter shape must be Sphere or Box.")},
            {.name = "emissionOrigin", .type = FieldType::Float3, .offset = offsetof(MistEmitterComponent, emissionOrigin),
                .units = "m"},
            {.name = "emissionRotation", .type = FieldType::Float3, .offset = offsetof(MistEmitterComponent, emissionRotation),
                .units = "rad"},
            {.name = "radius", .type = FieldType::Float, .offset = offsetof(MistEmitterComponent, radius), .units = "m",
                .range = Range(MistEmitterComponent::MinimumSize, MistEmitterComponent::MaximumSize),
                .persistence = Labeled("Mist Emitter radius")},
            {.name = "halfExtents", .type = FieldType::Float3, .offset = offsetof(MistEmitterComponent, halfExtents), .units = "m"},
            {.name = "rate", .type = FieldType::Float, .offset = offsetof(MistEmitterComponent, rate),
                .range = Range(0.0, MistEmitterComponent::MaximumRate), .persistence = Labeled("Mist Emitter rate")},
            {.name = "color", .type = FieldType::ColorRgb, .offset = offsetof(MistEmitterComponent, color)},
            {.name = "density", .type = FieldType::Float, .offset = offsetof(MistEmitterComponent, density),
                .range = Range(0.0, MistEmitterComponent::MaximumDensity), .persistence = Labeled("Mist Emitter density")},
            {.name = "temperature", .type = FieldType::Float, .offset = offsetof(MistEmitterComponent, temperature),
                .units = "degC", .range = Range(MistEmitterComponent::MinimumTemperature, MistEmitterComponent::MaximumTemperature),
                .persistence = OptionalLabeled("Mist Emitter temperature")},
            {.name = "mode", .type = FieldType::Enum, .offset = offsetof(MistEmitterComponent, mode), .enumNames = MistModeNames,
                .enumBytes = sizeof(MistEmitterMode),
                .persistence = {.read = FieldRead::Optional, .typeMessage = "Mist Emitter mode must be Legacy, Point or Volume.",
                    .invalidMessage = "Mist Emitter mode must be Legacy, Point or Volume."}},
            {.name = "emissionRate", .type = FieldType::Float, .offset = offsetof(MistEmitterComponent, emissionRate),
                .range = Range(0.0, MistEmitterComponent::MaximumEmissionRate),
                .persistence = OptionalLabeled("Mist Emitter emission rate")},
            {.name = "jetSpeed", .type = FieldType::Float, .offset = offsetof(MistEmitterComponent, jetSpeed), .units = "m/s",
                .range = Range(0.0, MistEmitterComponent::MaximumJetSpeed), .persistence = OptionalLabeled("Mist Emitter jet speed")},
            {.name = "temperatureResponseRate", .type = FieldType::Float,
                .offset = offsetof(MistEmitterComponent, temperatureResponseRate), .units = "1/s",
                .range = Range(MistEmitterComponent::MinimumTemperatureResponseRate, MistEmitterComponent::MaximumTemperatureResponseRate),
                .persistence = OptionalLabeled("Mist Emitter temperature response rate")},
            // The Volume fields: the reader names each "Mist Emitter <key>".
            {.name = "targetDensity", .type = FieldType::Float, .offset = offsetof(MistEmitterComponent, targetDensity),
                .range = Range(0.0, MistEmitterComponent::MaximumTargetDensity), .persistence = OptionalLabeled("Mist Emitter targetDensity")},
            {.name = "replenishmentRate", .type = FieldType::Float, .offset = offsetof(MistEmitterComponent, replenishmentRate),
                .units = "1/s", .range = Range(0.0, MistEmitterComponent::MaximumReplenishmentRate),
                .persistence = OptionalLabeled("Mist Emitter replenishmentRate")},
            {.name = "fillHeight", .type = FieldType::Float, .offset = offsetof(MistEmitterComponent, fillHeight), .units = "m",
                .range = Range(MistEmitterComponent::MinimumFillHeight, MistEmitterComponent::MaximumFillHeight),
                .persistence = OptionalLabeled("Mist Emitter fillHeight")},
            {.name = "edgeSoftness", .type = FieldType::Float, .offset = offsetof(MistEmitterComponent, edgeSoftness), .units = "m",
                .range = Range(0.0, MistEmitterComponent::MaximumEdgeSoftness), .persistence = OptionalLabeled("Mist Emitter edgeSoftness")},
            {.name = "volumeTemperatureRate", .type = FieldType::Float,
                .offset = offsetof(MistEmitterComponent, volumeTemperatureRate), .units = "1/s",
                .range = Range(0.0, MistEmitterComponent::MaximumVolumeTemperatureRate),
                .persistence = OptionalLabeled("Mist Emitter volumeTemperatureRate")},
            // AIR humidity H2: omitted at their defaults, so scenes without them save as before.
            {.name = "substance", .type = FieldType::AssetReference, .offset = offsetof(MistEmitterComponent, substance),
                .persistence = OmittedWhenDefault("Mist Emitter substance must be a string.")},
            {.name = "water", .type = FieldType::Enum, .offset = offsetof(MistEmitterComponent, water), .enumNames = MistWaterNames,
                .enumBytes = sizeof(MistEmitterWater), .persistence = OmittedWhenDefault("Mist Emitter water must be Vapor or Liquid.")},
        };

        // ---------------------------------------------------------------------------------------------------------------
        // Identity and structure (persisted by the scene's object-level code, not as component blocks).

        const FieldDescriptor EntityGuidFields[] = {{.name = "id", .type = FieldType::String, .offset = offsetof(EntityGuid, id)}};
        const FieldDescriptor NameFields[] = {{.name = "value", .type = FieldType::String, .offset = offsetof(Name, value)}};
        const FieldDescriptor LevelOwnerFields[] = {
            {.name = "levelIndex", .type = FieldType::UInt32, .offset = offsetof(LevelOwner, levelIndex)}};
        const FieldDescriptor ParentFields[] = {
            {.name = "entity", .type = FieldType::EntityReference, .offset = offsetof(Parent, entity)},
            {.name = "levelNode", .type = FieldType::Bool, .offset = offsetof(Parent, levelNode)},
        };

        const FieldDescriptor TransformFields[] = {
            {.name = "position", .type = FieldType::Float3, .offset = offsetof(Transform, position), .units = "m"},
            {.name = "rotation", .type = FieldType::Float3, .offset = offsetof(Transform, rotation), .units = "rad"},
            {.name = "scale", .type = FieldType::Float3, .offset = offsetof(Transform, scale)},
        };

        const StructDescriptor TransformStruct = Ecs::DescribeStruct<Transform>(TransformFields);

        const FieldDescriptor LocalTransformFields[] = {
            {.name = "value", .type = FieldType::Struct, .offset = offsetof(LocalTransform, value), .nested = &TransformStruct}};

        const FieldDescriptor MeshRendererFields[] = {
            {.name = "meshReference", .type = FieldType::AssetReference, .offset = offsetof(MeshRenderer, meshReference)},
            {.name = "materialReference", .type = FieldType::AssetReference, .offset = offsetof(MeshRenderer, materialReference)},
            // materialSlotBindings (a list of slot id / material reference pairs) has no generic field type yet: the
            // object-level scene code persists and edits it, as before.
        };

        // ---------------------------------------------------------------------------------------------------------------

        struct ComponentSpec
        {
            std::string_view key;
            std::string_view persistedKey;
            std::string_view displayName;
            std::string_view addMenuPath;
            std::string_view customDrawerId;
            // Keys of components an object with this one must not have (Physics and Character Controller exclude each other).
            std::span<const std::string_view> exclusiveWith;
        };

        template<typename Component>
        void Register(Ecs::DescriptorRegistry& registry, const ComponentSpec& spec, std::span<const FieldDescriptor> fields,
            std::span<const ValueCheckGroup> checks = {}, Ecs::ComponentValidator validate = nullptr,
            std::string_view validateMessage = "{error}", Ecs::ComponentPersistence persistence = Ecs::ComponentPersistence::Authored,
            Ecs::ComponentTypeId storedTypeId = Ecs::InvalidComponentTypeId, const void* (*unbox)(const void*) = nullptr)
        {
            Ecs::ComponentDescriptor descriptor = Ecs::DescribeComponent<Component>(spec.key, 1, persistence);
            descriptor.storedTypeId = storedTypeId;
            descriptor.unbox = unbox;
            descriptor.persistedKey = spec.persistedKey;
            descriptor.fields = fields;
            descriptor.checks = checks;
            descriptor.validate = validate;
            descriptor.validateMessage = validateMessage;
            descriptor.editor.displayName = spec.displayName;
            descriptor.editor.addMenuPath = spec.addMenuPath;
            descriptor.editor.customDrawerId = spec.customDrawerId;
            descriptor.rules.exclusiveWith = spec.exclusiveWith;

            std::string error;

            if(!registry.Register(descriptor, error))
            {
                Log::Error("Scene ECS descriptor registration failed: " + error);
            }
        }

        // Validators with the codecs' exact messages.
        bool ValidatePhysics(const void* value, std::string& error)
        {
            return Physics::ValidatePhysicsComponent(*static_cast<const Physics::PhysicsComponent*>(value), &error);
        }

        bool ValidateTrigger(const void* value, std::string& error)
        {
            return Physics::ValidateTriggerColliderComponent(*static_cast<const Physics::TriggerColliderComponent*>(value), &error);
        }

        bool ValidateController(const void* value, std::string& error)
        {
            return Physics::ValidateCharacterControllerComponent(
                *static_cast<const Physics::CharacterControllerComponent*>(value), &error);
        }

        bool ValidateCamera(const void* value, std::string& error)
        {
            return ValidateCameraComponent(*static_cast<const CameraComponent*>(value), &error);
        }

        bool ValidateLight(const void* value, std::string& error)
        {
            return ValidateLightComponent(*static_cast<const LightComponent*>(value), &error);
        }

        bool ValidateScript(const void* value, std::string& error)
        {
            return ValidateScriptComponent(*static_cast<const ScriptComponent*>(value), &error);
        }

        bool ValidateAudioSource(const void* value, std::string& error)
        {
            return ValidateAudioSourceComponent(*static_cast<const AudioSourceComponent*>(value), &error);
        }

        bool ValidateAcoustics(const void* value, std::string& error)
        {
            return ValidateAcousticSettings(*static_cast<const AcousticSettings*>(value), &error);
        }

        bool ValidateProbe(const void* value, std::string& error)
        {
            return ValidateProbeVolume(*static_cast<const ProbeVolumeComponent*>(value), &error);
        }

        bool ValidateAirMotor(const void* value, std::string& error)
        {
            return ValidateAirMotorComponent(*static_cast<const AirMotorComponent*>(value), &error);
        }

        bool ValidateMist(const void* value, std::string& error)
        {
            return ValidateMistEmitterComponent(*static_cast<const MistEmitterComponent*>(value), &error);
        }

        bool ValidateThreadSet(const void* value, std::string& error)
        {
            return Threads::ValidateThreadSetData(static_cast<const ThreadSetComponent*>(value)->data, error);
        }

        // Threads: the set's paths, fills and ties are nested, variable-size data, persisted through its own codec.
        const Ecs::CustomFieldCodec ThreadSetDataCodec{
            .equal = [](const void* left, const void* right)
            {
                return *static_cast<const Threads::ThreadSetData*>(left) == *static_cast<const Threads::ThreadSetData*>(right);
            },
            .copy = [](void* target, const void* source)
            {
                *static_cast<Threads::ThreadSetData*>(target) = *static_cast<const Threads::ThreadSetData*>(source);
            },
            .toJson = [](const void* value) { return Threads::ThreadSetDataToJson(*static_cast<const Threads::ThreadSetData*>(value)); },
            .fromJson = [](void* value, std::string_view json, std::string& error)
            {
                return Threads::ThreadSetDataFromJson(json, *static_cast<Threads::ThreadSetData*>(value), error);
            },
            .toBytes = [](const void* value) { return Threads::ThreadSetDataToBytes(*static_cast<const Threads::ThreadSetData*>(value)); },
            .fromBytes = [](void* value, std::span<const std::byte> bytes, std::string& error)
            {
                return Threads::ThreadSetDataFromBytes(bytes, *static_cast<Threads::ThreadSetData*>(value), error);
            }};

        const FieldDescriptor ThreadSetFields[] = {
            {.name = "enabled", .type = FieldType::Bool, .offset = offsetof(ThreadSetComponent, enabled)},
            {.name = "data", .type = FieldType::Custom, .offset = offsetof(ThreadSetComponent, data), .custom = &ThreadSetDataCodec},
        };

        const std::vector<std::string>& LevelList(const void* value)
        {
            return *static_cast<const std::vector<std::string>*>(value);
        }

        // World streaming.
        const FieldDescriptor StreamingSourceFields[] = {
            {.name = "enabled", .type = FieldType::Bool, .offset = offsetof(StreamingSourceComponent, enabled)},
            {.name = "distanceScale", .type = FieldType::Float, .offset = offsetof(StreamingSourceComponent, distanceScale),
                .range = Range(0.0, StreamingSourceComponent::MaximumDistanceScale),
                .persistence = Labeled("Streaming Source distance scale")},
            {.name = "predictSeconds", .type = FieldType::Float, .offset = offsetof(StreamingSourceComponent, predictSeconds),
                .units = "s", .range = Range(0.0, StreamingSourceComponent::MaximumPredictSeconds),
                .persistence = Labeled("Streaming Source look-ahead")},
            {.name = "priority", .type = FieldType::Int32, .offset = offsetof(StreamingSourceComponent, priority)},
            {.name = "drivesCrossings", .type = FieldType::Bool, .offset = offsetof(StreamingSourceComponent, drivesCrossings)},
            {.name = "drivesEnvironment", .type = FieldType::Bool, .offset = offsetof(StreamingSourceComponent, drivesEnvironment)},
        };

        constexpr EnumName CrossingWantedNames[] = {
            {"Loaded", static_cast<std::uint32_t>(StreamingCrossingComponent::Wanted::Loaded)},
            {"Active", static_cast<std::uint32_t>(StreamingCrossingComponent::Wanted::Active)},
        };

        // A list of asset IDs.
        const Ecs::CustomFieldCodec LevelListCodec{
            .equal = [](const void* left, const void* right) { return LevelList(left) == LevelList(right); },
            .copy = [](void* target, const void* source) { *static_cast<std::vector<std::string>*>(target) = LevelList(source); },
            .toJson = [](const void* value)
            {
                // Asset IDs need no escaping; validation refuses anything else.
                std::string json = "[";

                for(const std::string& level : LevelList(value))
                {
                    json += (json.size() > 1 ? ",\"" : "\"") + level + "\"";
                }

                return json + "]";
            },
            .fromJson = [](void* value, std::string_view json, std::string& error)
            {
                const nlohmann::json parsed = nlohmann::json::parse(json, nullptr, false);

                if(!parsed.is_array() || !std::ranges::all_of(parsed, [](const auto& entry) { return entry.is_string(); }))
                {
                    error = "expected a list of Local Levels";
                    return false;
                }

                *static_cast<std::vector<std::string>*>(value) = parsed.get<std::vector<std::string>>();
                return true;
            },
            .toBytes = [](const void* value)
            {
                std::string text;

                for(const std::string& level : LevelList(value))
                {
                    text += level + '\n';
                }

                const auto bytes = std::as_bytes(std::span(text));
                return std::vector<std::byte>(bytes.begin(), bytes.end());
            },
            .fromBytes = [](void* value, std::span<const std::byte> bytes, std::string& error)
            {
                auto& levels = *static_cast<std::vector<std::string>*>(value);
                std::string level;
                levels.clear();

                for(const std::byte byte : bytes)
                {
                    if(byte != std::byte{'\n'})
                    {
                        level += static_cast<char>(byte);
                        continue;
                    }

                    levels.push_back(std::exchange(level, {}));
                }

                error = level.empty() ? "" : "the list of Local Levels is cut short";
                return level.empty();
            }};

        const FieldDescriptor StreamingCrossingFields[] = {
            {.name = "enabled", .type = FieldType::Bool, .offset = offsetof(StreamingCrossingComponent, enabled)},
            {.name = "load", .type = FieldType::Custom, .offset = offsetof(StreamingCrossingComponent, load), .custom = &LevelListCodec},
            {.name = "unload", .type = FieldType::Custom, .offset = offsetof(StreamingCrossingComponent, unload), .custom = &LevelListCodec},
            {.name = "size", .type = FieldType::FloatArray3, .offset = offsetof(StreamingCrossingComponent, size), .units = "m"},
            {.name = "wanted", .type = FieldType::Enum, .offset = offsetof(StreamingCrossingComponent, wanted),
                .enumNames = CrossingWantedNames, .enumBytes = sizeof(StreamingCrossingComponent::Wanted),
                .persistence = EnumMessages("A Streaming Crossing's levels must become Loaded or Active.")},
        };

        constexpr EnumName SavePolicyNames[] = {
            {"Save", static_cast<std::uint32_t>(SaveStateComponent::Policy::Save)},
            {"Session", static_cast<std::uint32_t>(SaveStateComponent::Policy::Session)},
            {"Reset", static_cast<std::uint32_t>(SaveStateComponent::Policy::Reset)},
        };

        const FieldDescriptor SaveStateFields[] = {
            {.name = "policy", .type = FieldType::Enum, .offset = offsetof(SaveStateComponent, policy), .enumNames = SavePolicyNames,
                .enumBytes = sizeof(SaveStateComponent::Policy),
                .persistence = EnumMessages("A Save State's policy must be Save, Session or Reset.")},
        };

        const FieldDescriptor DecalFields[] = {
            {.name = "material", .type = FieldType::AssetReference, .offset = offsetof(DecalComponent, material)},
            {.name = "priority", .type = FieldType::Int32, .offset = offsetof(DecalComponent, priority),
                .persistence = OmittedWhenDefault()},
            {.name = "receiverMask", .type = FieldType::UInt32, .offset = offsetof(DecalComponent, receiverMask),
                .range = Range(0.0, 255.0), .persistence = OmittedWhenDefault()},
            {.name = "angleFadeStart", .type = FieldType::Float, .offset = offsetof(DecalComponent, angleFadeStartDegrees),
                .units = "deg", .range = Range(0.0, DecalComponent::MaximumAngleDegrees), .persistence = OmittedWhenDefault()},
            {.name = "angleFadeEnd", .type = FieldType::Float, .offset = offsetof(DecalComponent, angleFadeEndDegrees),
                .units = "deg", .range = Range(0.0, DecalComponent::MaximumAngleDegrees), .persistence = OmittedWhenDefault()},
            {.name = "depthFade", .type = FieldType::Float, .offset = offsetof(DecalComponent, depthFade), .range = Range(0.0, 0.5),
                .persistence = OmittedWhenDefault()},
            {.name = "opacity", .type = FieldType::Float, .offset = offsetof(DecalComponent, opacity), .range = Range(0.0, 1.0),
                .persistence = OmittedWhenDefault()},
            {.name = "parent", .type = FieldType::EntityRef, .offset = offsetof(DecalComponent, parent),
                .persistence = OmittedWhenDefault()},
        };

        bool ValidateDecalValue(const void* value, std::string& error)
        {
            return ValidateDecal(*static_cast<const DecalComponent*>(value), &error);
        }

        // Matter MP0: the Matter Volume and Matter Emitter (Scene/Matter/MatterComponents.h).
        constexpr EnumName MatterEdgeNames[] = {
            {"Kill", static_cast<std::uint32_t>(MatterEdge::Kill)},
            {"Collide", static_cast<std::uint32_t>(MatterEdge::Collide)},
            {"Fold", static_cast<std::uint32_t>(MatterEdge::Fold)},
            {"Wrap", static_cast<std::uint32_t>(MatterEdge::Wrap)},
        };

        constexpr EnumName MatterTierNames[] = {
            {"Auto", static_cast<std::uint32_t>(MatterTier::Auto)},
            {"Full", static_cast<std::uint32_t>(MatterTier::Full)},
            {"Reduced", static_cast<std::uint32_t>(MatterTier::Reduced)},
            {"Minimal", static_cast<std::uint32_t>(MatterTier::Minimal)},
        };

        constexpr FieldPersistence WeatherEnumPersistence()
        {
            FieldPersistence persistence = EnumMessages("A Matter Volume's precipitation must be Field, Rain or Snow.");
            persistence.write = FieldWrite::WhenNotDefault;
            persistence.read = FieldRead::Optional;
            return persistence;
        }

        constexpr EnumName MatterPrecipitationNames[] = {
            {"Field", static_cast<std::uint32_t>(MatterPrecipitation::Field)},
            {"Rain", static_cast<std::uint32_t>(MatterPrecipitation::Rain)},
            {"Snow", static_cast<std::uint32_t>(MatterPrecipitation::Snow)},
        };

        constexpr EnumName MatterEmitterShapeNames[] = {
            {"Point", static_cast<std::uint32_t>(MatterEmitterShape::Point)},
            {"Box", static_cast<std::uint32_t>(MatterEmitterShape::Box)},
            {"Sphere", static_cast<std::uint32_t>(MatterEmitterShape::Sphere)},
        };

        const FieldDescriptor MatterVolumeFields[] = {
            {.name = "enabled", .type = FieldType::Bool, .offset = offsetof(MatterVolumeComponent, enabled)},
            {.name = "edge", .type = FieldType::Enum, .offset = offsetof(MatterVolumeComponent, edge), .enumNames = MatterEdgeNames,
                .enumBytes = sizeof(MatterEdge), .persistence = EnumMessages("A Matter Volume's edge must be Kill, Collide, Fold or Wrap.")},
            {.name = "capacity", .type = FieldType::UInt32, .offset = offsetof(MatterVolumeComponent, capacity),
                .range = Range(MatterVolumeComponent::MinimumCapacity, MatterVolumeComponent::MaximumCapacity), .editorLabel = "Cap"},
            {.name = "importanceBias", .type = FieldType::Float, .offset = offsetof(MatterVolumeComponent, importanceBias),
                .range = Range(-MatterVolumeComponent::MaximumImportanceBias, MatterVolumeComponent::MaximumImportanceBias)},
            {.name = "tier", .type = FieldType::Enum, .offset = offsetof(MatterVolumeComponent, tier), .enumNames = MatterTierNames,
                .enumBytes = sizeof(MatterTier),
                .persistence = EnumMessages("A Matter Volume's tier must be Auto, Full, Reduced or Minimal.")},
            {.name = "airCoupling", .type = FieldType::Bool, .offset = offsetof(MatterVolumeComponent, airCoupling)},
            // MP2: optional and written only when on, so scenes saved before it load and stay byte-identical.
            {.name = "halfResolution", .type = FieldType::Bool, .offset = offsetof(MatterVolumeComponent, halfResolution),
                .persistence = {.write = FieldWrite::WhenNotDefault, .read = FieldRead::Optional}},
            {.name = "weather", .type = FieldType::Bool, .offset = offsetof(MatterVolumeComponent, weather)},
            {.name = "save", .type = FieldType::Bool, .offset = offsetof(MatterVolumeComponent, save)},
            // MP6 (design §11): optional and written only when set, so older scenes load and stay byte-identical.
            {.name = "weatherPrecipitation", .type = FieldType::Enum, .offset = offsetof(MatterVolumeComponent, weatherPrecipitation),
                .enumNames = MatterPrecipitationNames, .enumBytes = sizeof(MatterPrecipitation),
                .persistence = WeatherEnumPersistence()},
            {.name = "weatherRate", .type = FieldType::Float, .offset = offsetof(MatterVolumeComponent, weatherRate),
                .range = Range(0.0, MatterVolumeComponent::MaximumWeatherRate), .persistence = OmittedWhenDefault(),
                .editorLabel = "Rate (mm/h)"},
            // MP3 (design 8.2): optional and written only when set, so older scenes load and stay byte-identical.
            {.name = "unfold", .type = FieldType::Bool, .offset = offsetof(MatterVolumeComponent, unfold),
                .persistence = OmittedWhenDefault()},
            {.name = "unfoldSubstance", .type = FieldType::AssetReference, .offset = offsetof(MatterVolumeComponent, unfoldSubstance),
                .persistence = OmittedWhenDefault()},
            {.name = "unfoldThreshold", .type = FieldType::Float, .offset = offsetof(MatterVolumeComponent, unfoldThreshold),
                .range = Range(0.0, MatterVolumeComponent::MaximumUnfoldThreshold), .persistence = OmittedWhenDefault()},
            // MP4: optional and written only when set, so older scenes load and stay byte-identical.
            {.name = "mistDeposit", .type = FieldType::Bool, .offset = offsetof(MatterVolumeComponent, mistDeposit),
                .persistence = OmittedWhenDefault()},
            {.name = "mistDepositSubstance", .type = FieldType::AssetReference,
                .offset = offsetof(MatterVolumeComponent, mistDepositSubstance), .persistence = OmittedWhenDefault()},
        };

        bool ValidateMatterVolumeValue(const void* value, std::string& error)
        {
            return ValidateMatterVolume(*static_cast<const MatterVolumeComponent*>(value), &error);
        }

        // The emitter's module stack: stored now (MP2 runs it), persisted through its own codec.
        const Ecs::CustomFieldCodec MatterModulesCodec{
            .equal = [](const void* left, const void* right)
            {
                return *static_cast<const std::vector<MatterEmitterModule>*>(left) ==
                    *static_cast<const std::vector<MatterEmitterModule>*>(right);
            },
            .copy = [](void* target, const void* source)
            {
                *static_cast<std::vector<MatterEmitterModule>*>(target) = *static_cast<const std::vector<MatterEmitterModule>*>(source);
            },
            .toJson = [](const void* value) { return MatterModulesToJson(*static_cast<const std::vector<MatterEmitterModule>*>(value)); },
            .fromJson = [](void* value, std::string_view json, std::string& error)
            {
                return MatterModulesFromJson(json, *static_cast<std::vector<MatterEmitterModule>*>(value), error);
            },
            .toBytes = [](const void* value)
            {
                return MatterModulesToBytes(*static_cast<const std::vector<MatterEmitterModule>*>(value));
            },
            .fromBytes = [](void* value, std::span<const std::byte> bytes, std::string& error)
            {
                return MatterModulesFromBytes(bytes, *static_cast<std::vector<MatterEmitterModule>*>(value), error);
            }};

        const FieldDescriptor MatterEmitterFields[] = {
            {.name = "enabled", .type = FieldType::Bool, .offset = offsetof(MatterEmitterComponent, enabled)},
            {.name = "substance", .type = FieldType::AssetReference, .offset = offsetof(MatterEmitterComponent, substance)},
            {.name = "shape", .type = FieldType::Enum, .offset = offsetof(MatterEmitterComponent, shape),
                .enumNames = MatterEmitterShapeNames, .enumBytes = sizeof(MatterEmitterShape),
                .persistence = EnumMessages("A Matter Emitter's shape must be Point, Box or Sphere.")},
            {.name = "halfExtents", .type = FieldType::Float3, .offset = offsetof(MatterEmitterComponent, halfExtents), .units = "m"},
            {.name = "radius", .type = FieldType::Float, .offset = offsetof(MatterEmitterComponent, radius), .units = "m",
                .range = Range(0.0, MatterEmitterComponent::MaximumExtent)},
            {.name = "rate", .type = FieldType::Float, .offset = offsetof(MatterEmitterComponent, rate), .units = "/s",
                .range = Range(0.0, MatterEmitterComponent::MaximumRate)},
            {.name = "burstCount", .type = FieldType::UInt32, .offset = offsetof(MatterEmitterComponent, burstCount),
                .range = Range(0.0, MatterEmitterComponent::MaximumBurst)},
            {.name = "burstInterval", .type = FieldType::Float, .offset = offsetof(MatterEmitterComponent, burstInterval), .units = "s",
                .range = Range(0.0, 3600.0)},
            {.name = "capacity", .type = FieldType::UInt32, .offset = offsetof(MatterEmitterComponent, capacity),
                .range = Range(1.0, MatterVolumeComponent::MaximumCapacity), .editorLabel = "Cap"},
            {.name = "rateCap", .type = FieldType::Float, .offset = offsetof(MatterEmitterComponent, rateCap), .units = "/s",
                .range = Range(0.0, MatterEmitterComponent::MaximumRate), .editorLabel = "Spawn Rate Cap"},
            // MP6 feedback 3: omitted when off, so older files stay unchanged.
            {.name = "evictOldestAtCap", .type = FieldType::Bool, .offset = offsetof(MatterEmitterComponent, evictOldestAtCap),
                .persistence = OmittedWhenDefault(), .editorLabel = "Evict Oldest At Cap"},
            {.name = "direction", .type = FieldType::Float3, .offset = offsetof(MatterEmitterComponent, direction)},
            {.name = "speedMinimum", .type = FieldType::Float, .offset = offsetof(MatterEmitterComponent, speedMinimum), .units = "m/s",
                .range = Range(0.0, MatterEmitterComponent::MaximumSpeed)},
            {.name = "speedMaximum", .type = FieldType::Float, .offset = offsetof(MatterEmitterComponent, speedMaximum), .units = "m/s",
                .range = Range(0.0, MatterEmitterComponent::MaximumSpeed)},
            {.name = "spreadDegrees", .type = FieldType::Float, .offset = offsetof(MatterEmitterComponent, spreadDegrees), .units = "deg",
                .range = Range(0.0, 180.0), .editorLabel = "Spread"},
            {.name = "temperatureMinimum", .type = FieldType::Float, .offset = offsetof(MatterEmitterComponent, temperatureMinimum),
                .units = "K", .range = Range(MatterEmitterComponent::MinimumTemperature, MatterEmitterComponent::MaximumTemperature)},
            {.name = "temperatureMaximum", .type = FieldType::Float, .offset = offsetof(MatterEmitterComponent, temperatureMaximum),
                .units = "K", .range = Range(MatterEmitterComponent::MinimumTemperature, MatterEmitterComponent::MaximumTemperature)},
            {.name = "radiusMinimum", .type = FieldType::Float, .offset = offsetof(MatterEmitterComponent, radiusMinimum), .units = "m",
                .range = Range(MatterEmitterComponent::MinimumRadius, MatterEmitterComponent::MaximumRadius)},
            {.name = "radiusMaximum", .type = FieldType::Float, .offset = offsetof(MatterEmitterComponent, radiusMaximum), .units = "m",
                .range = Range(MatterEmitterComponent::MinimumRadius, MatterEmitterComponent::MaximumRadius)},
            // MP3c (MD22): omitted at 0, so older files and emitters without it stay unchanged.
            {.name = "aerosolMassRate", .type = FieldType::Float, .offset = offsetof(MatterEmitterComponent, aerosolMassRate),
                .units = "kg/s", .range = Range(0.0, MatterEmitterComponent::MaximumAerosolMassRate), .persistence = OmittedWhenDefault(),
                .editorLabel = "Aerosol Mass Rate"},
            // MP6 feedback: omitted at 0 (no limit), so older files stay unchanged.
            {.name = "aerosolDensityLimit", .type = FieldType::Float, .offset = offsetof(MatterEmitterComponent, aerosolDensityLimit),
                .range = Range(0.0, MatterEmitterComponent::MaximumAerosolDensityLimit), .persistence = OmittedWhenDefault(),
                .editorLabel = "Cloud Density Limit"},
            // MP3: omitted at their defaults, so older files stay unchanged.
            {.name = "twoWay", .type = FieldType::Bool, .offset = offsetof(MatterEmitterComponent, twoWay),
                .persistence = OmittedWhenDefault(), .editorLabel = "Two-Way"},
            {.name = "airHeating", .type = FieldType::Float, .offset = offsetof(MatterEmitterComponent, airHeating), .units = "K",
                .range = Range(0.0, MatterEmitterComponent::MaximumAirHeating), .persistence = OmittedWhenDefault()},
            {.name = "foldDistance", .type = FieldType::Float, .offset = offsetof(MatterEmitterComponent, foldDistance), .units = "m",
                .range = Range(0.0, MatterEmitterComponent::MaximumDistance), .persistence = OmittedWhenDefault()},
            {.name = "parcelFoldSpeed", .type = FieldType::Float, .offset = offsetof(MatterEmitterComponent, parcelFoldSpeed),
                .units = "m/s", .range = Range(0.0, MatterEmitterComponent::MaximumParcelFoldSpeed), .persistence = OmittedWhenDefault()},
            {.name = "fadeDistance", .type = FieldType::Float, .offset = offsetof(MatterEmitterComponent, fadeDistance), .units = "m",
                .range = Range(0.0, MatterEmitterComponent::MaximumDistance), .persistence = OmittedWhenDefault()},
            // MP4.
            {.name = "liftFromSurfaces", .type = FieldType::Bool, .offset = offsetof(MatterEmitterComponent, liftFromSurfaces),
                .persistence = OmittedWhenDefault()},
            {.name = "modules", .type = FieldType::Custom, .offset = offsetof(MatterEmitterComponent, modules),
                .custom = &MatterModulesCodec, .persistence = OmittedWhenDefault()},
        };

        // MP4 (MD17): a Matter Surface.
        const FieldDescriptor MatterSurfaceFields[] = {
            {.name = "enabled", .type = FieldType::Bool, .offset = offsetof(MatterSurfaceComponent, enabled)},
            {.name = "temperature", .type = FieldType::Float, .offset = offsetof(MatterSurfaceComponent, temperature), .units = "C",
                .range = Range(MatterSurfaceComponent::MinimumTemperature, MatterSurfaceComponent::MaximumTemperature),
                .editorLabel = "Surface temperature"},
            // AIR humidity H3: written only when not the default (Stone or concrete), so earlier scenes are unchanged.
            {.name = "thermalMass", .type = FieldType::Enum, .offset = offsetof(MatterSurfaceComponent, thermalMass),
                .enumNames = ThermalMassNames, .enumBytes = sizeof(MatterThermalMass),
                .persistence = {.write = FieldWrite::WhenNotDefault, .read = FieldRead::Optional,
                    .invalidMessage = "Matter Surface thermalMass must be ThinMetal, Glass, WoodOrPlaster or StoneOrConcrete."},
                .editorLabel = "Thermal mass"},
        };

        bool ValidateMatterSurfaceValue(const void* value, std::string& error)
        {
            return ValidateMatterSurface(*static_cast<const MatterSurfaceComponent*>(value), &error);
        }

        bool ValidateMatterEmitterValue(const void* value, std::string& error)
        {
            return ValidateMatterEmitter(*static_cast<const MatterEmitterComponent*>(value), &error);
        }

        bool ValidateSaveStateValue(const void* value, std::string& error)
        {
            return ValidateSaveState(*static_cast<const SaveStateComponent*>(value), &error);
        }

        bool ValidateStreamingSourceValue(const void* value, std::string& error)
        {
            return ValidateStreamingSource(*static_cast<const StreamingSourceComponent*>(value), &error);
        }

        bool ValidateStreamingCrossingValue(const void* value, std::string& error)
        {
            return ValidateStreamingCrossing(*static_cast<const StreamingCrossingComponent*>(value), &error);
        }

        constexpr std::string_view ExcludesController[] = {"character_controller"};
        constexpr std::string_view ExcludesPhysics[] = {"physics"};

        Ecs::DescriptorRegistry BuildDescriptors()
        {
            Ecs::DescriptorRegistry registry;

            // Identity and structure.
            Register<EntityGuid>(registry, {"entity_guid", {}, "Entity GUID"}, EntityGuidFields);
            Register<Name>(registry, {"name", {}, "Name"}, NameFields);
            Register<LevelOwner>(registry, {"level_owner", {}, "Level Owner"}, LevelOwnerFields);
            Register<Parent>(registry, {"parent", {}, "Parent"}, ParentFields);
            Register<LocalTransform>(registry, {"local_transform", {}, "Transform", {}, "transform"}, LocalTransformFields);
            Register<MeshRenderer>(registry, {"mesh_renderer", {}, "Mesh Renderer", {}, "mesh_renderer"}, MeshRendererFields);

            // ECS phase 5: the transform system's runtime state (never saved; no fields are persisted or edited generically).
            constexpr auto runtime = Ecs::ComponentPersistence::Runtime;
            Register<Children>(registry, {"children", {}, "Children"}, {}, {}, nullptr, "{error}", runtime);
            Register<RuntimeLocalTransform>(registry, {"runtime_local_transform", {}, "Runtime Local Transform"}, {}, {}, nullptr,
                "{error}", runtime);
            Register<SimulationPose>(registry, {"simulation_pose", {}, "Simulation Pose"}, {}, {}, nullptr, "{error}", runtime);
            Register<WorldTransform>(registry, {"world_transform", {}, "World Transform"}, {}, {}, nullptr, "{error}", runtime);
            Register<LevelRoot>(registry, {"level_root", {}, "Level Root"}, {}, {}, nullptr, "{error}", runtime);
            Register<RenderSlot>(registry, {"render_slot", {}, "Render Slot"}, {}, {}, nullptr, "{error}", runtime);
            Register<DocumentOrder>(registry, {"document_order", {}, "Document Order"}, {}, {}, nullptr, "{error}", runtime);
            Register<RuntimeEntity>(registry, {"runtime_entity", {}, "Runtime Entity"}, {}, {}, nullptr, "{error}", runtime);

            // One per optional SceneObjectDocument field. The custom drawer ids name the Inspector sections that keep their
            // hand-written drawers.
            Register<Physics::PhysicsComponent>(registry, {"physics", "physics", "Physics", {}, "physics", ExcludesController}, PhysicsFields, {},
                ValidatePhysics);
            Register<Physics::TriggerColliderComponent>(registry,
                {"trigger_collider", "triggerCollider", "Trigger Collider", "Trigger Collider", "trigger_collider"},
                TriggerFields, {}, ValidateTrigger);
            Register<Physics::CharacterControllerComponent>(registry,
                {"character_controller", "characterController", "Character Controller", "Character Controller", {},
                    ExcludesPhysics},
                ControllerFields, {}, ValidateController);
            Register<CameraComponent>(registry, {"camera", "camera", "Camera", "Camera", "camera"}, CameraFields, CameraChecks,
                ValidateCamera);
            Register<LightComponent>(registry, {"light", "light", "Light", "Light", "light"}, LightFields, LightChecks,
                ValidateLight);
            Register<ScriptComponent>(registry, {"script", "script", "Script", "Script", "script"}, ScriptFields, ScriptChecks,
                ValidateScript, "Invalid Script for object {id}: {error}");
            Register<AudioSourceComponent>(registry, {"audio_source", "audioSource", "Audio Source", "Audio Source", "audio"},
                AudioSourceFields, AudioSourceChecks, ValidateAudioSource, "Invalid Audio Source for object {id}: {error}");
            Register<AudioListenerComponent>(registry,
                {"audio_listener", "audioListener", "Audio Listener", "Audio Listener", "audio"}, AudioListenerFields,
                AudioListenerChecks);
            // The document's AcousticSettings (the shadow registry stores it boxed as SceneEcs::Acoustics).
            // 8f: stored as the boxed SceneEcs::Acoustics (descriptor-driven readers unbox it).
            Register<AcousticSettings>(registry, {"acoustics", "acoustics", "Acoustics", {}, "acoustics"}, AcousticsFields, {},
                ValidateAcoustics, "Invalid acoustics: {error}", Ecs::ComponentPersistence::Authored,
                Ecs::ComponentTypeIdOf<Acoustics>(), [](const void* stored) -> const void*
                {
                    return static_cast<const Acoustics*>(stored)->value.get();
                });
            Register<ProbeVolumeComponent>(registry,
                {"probe_volume", "probeVolume", "Steam Audio Probe Volume", "Steam Audio Probe Volume", "probe_volume"},
                ProbeVolumeFields, {}, ValidateProbe, "Invalid Probe Volume: {error}");
            Register<VoxelSettings>(registry, {"voxel", "voxel", "Voxel", {}, "voxel"}, VoxelFields);
            Register<AirMotorComponent>(registry, {"air_motor", "airMotor", "Air Motor", "Air Motor", "air_motor"},
                AirMotorFields, AirMotorChecks, ValidateAirMotor, "Invalid Air Motor: {error}");
            Register<MistEmitterComponent>(registry, {"mist_emitter", "mistEmitter", "Mist Emitter", "Mist Emitter", "mist_emitter"},
                MistFields, MistChecks, ValidateMist, "Invalid Mist Emitter: {error}");
            Register<ThreadSetComponent>(registry, {"thread_set", "threadSet", "Thread Set", "Thread Set", "thread_set"},
                ThreadSetFields, {}, ValidateThreadSet, "Invalid Thread Set: {error}");
            Register<StreamingSourceComponent>(registry,
                {"streaming_source", "streamingSource", "Streaming Source", "Streaming Source", "streaming_source"},
                StreamingSourceFields, {}, ValidateStreamingSourceValue, "Invalid Streaming Source: {error}");
            Register<StreamingCrossingComponent>(registry,
                {"streaming_crossing", "streamingCrossing", "Streaming Crossing", "Streaming Crossing", "streaming_crossing"},
                StreamingCrossingFields, {}, ValidateStreamingCrossingValue, "Invalid Streaming Crossing: {error}");
            Register<SaveStateComponent>(registry, {"save_state", "saveState", "Save State", "Save State", "save_state"},
                SaveStateFields, {}, ValidateSaveStateValue, "Invalid Save State: {error}");
            Register<DecalComponent>(registry, {"decal", "decal", "Decal", "Rendering/Decal", "decal"}, DecalFields, {},
                ValidateDecalValue, "Invalid Decal: {error}");
            Register<PostVolumeComponent>(registry,
                {"post_volume", "postVolume", "Post Volume", "Rendering/Post Volume", "post_volume"}, PostVolumeFields, {},
                ValidatePostVolumeValue, "Invalid Post Volume: {error}");
            Register<RenderOptionsComponent>(registry,
                {"render_options", "renderOptions", "Render Options", "Rendering/Render Options", "render_options"}, RenderOptionsFields,
                {}, nullptr, "Invalid Render Options: {error}");
            Register<MatterVolumeComponent>(registry,
                {"matter_volume", "matterVolume", "Matter Volume", "Effects/Matter Volume", "matter_volume"}, MatterVolumeFields, {},
                ValidateMatterVolumeValue, "Invalid Matter Volume: {error}");
            Register<MatterEmitterComponent>(registry,
                {"matter_emitter", "matterEmitter", "Matter Emitter", "Effects/Matter Emitter", "matter_emitter"}, MatterEmitterFields,
                {}, ValidateMatterEmitterValue, "Invalid Matter Emitter: {error}");
            Register<SurfaceUVComponent>(registry,
                {"surface_uv", "surfaceUV", "UV Tiling", "", "surface_uv"}, SurfaceUVFields, {},
                ValidateSurfaceUVValue, "Invalid Surface UV: {error}");
            Register<MatterSurfaceComponent>(registry,
                {"matter_surface", "matterSurface", "Matter Surface", "Effects/Matter Surface", "matter_surface"}, MatterSurfaceFields,
                {}, ValidateMatterSurfaceValue, "Invalid Matter Surface: {error}");
            return registry;
        }
    }

    const Ecs::StructDescriptor& PostLookDescriptor()
    {
        return Look;
    }

    const Ecs::DescriptorRegistry& Descriptors()
    {
        static const Ecs::DescriptorRegistry registry = BuildDescriptors();
        return registry;
    }

    const Ecs::ComponentDescriptor& DescriptorFor(std::string_view key)
    {
        const Ecs::ComponentDescriptor* descriptor = Descriptors().Find(key);

        if(descriptor == nullptr)
        {
            throw std::logic_error("Scene component descriptor '" + std::string(key) + "' is not registered.");
        }

        return *descriptor;
    }

    namespace
    {
        template<auto Member>
        const void* GetComponent(const SceneObjectDocument& object)
        {
            const auto& member = object.*Member;
            return member ? &*member : nullptr;
        }

        template<auto Member>
        void* GetMutableComponent(SceneObjectDocument& object)
        {
            auto& member = object.*Member;
            return member ? &*member : nullptr;
        }

        template<auto Member>
        void* EmplaceComponent(SceneObjectDocument& object)
        {
            return &(object.*Member).emplace();
        }

        template<auto Member>
        constexpr DocumentComponentSlot Slot(std::string_view key)
        {
            return DocumentComponentSlot{key, GetComponent<Member>, GetMutableComponent<Member>, EmplaceComponent<Member>};
        }

        const DocumentComponentSlot Slots[] = {
            Slot<&SceneObjectDocument::physics>("physics"),
            Slot<&SceneObjectDocument::triggerCollider>("trigger_collider"),
            Slot<&SceneObjectDocument::characterController>("character_controller"),
            Slot<&SceneObjectDocument::camera>("camera"),
            Slot<&SceneObjectDocument::light>("light"),
            Slot<&SceneObjectDocument::script>("script"),
            Slot<&SceneObjectDocument::audioSource>("audio_source"),
            Slot<&SceneObjectDocument::audioListener>("audio_listener"),
            Slot<&SceneObjectDocument::acoustics>("acoustics"),
            Slot<&SceneObjectDocument::probeVolume>("probe_volume"),
            Slot<&SceneObjectDocument::voxel>("voxel"),
            Slot<&SceneObjectDocument::airMotor>("air_motor"),
            Slot<&SceneObjectDocument::mistEmitter>("mist_emitter"),
            Slot<&SceneObjectDocument::threadSet>("thread_set"),
            Slot<&SceneObjectDocument::streamingSource>("streaming_source"),
            Slot<&SceneObjectDocument::streamingCrossing>("streaming_crossing"),
            Slot<&SceneObjectDocument::saveState>("save_state"),
            Slot<&SceneObjectDocument::decal>("decal"),
            Slot<&SceneObjectDocument::postVolume>("post_volume"),
            Slot<&SceneObjectDocument::renderOptions>("render_options"),
            Slot<&SceneObjectDocument::matterVolume>("matter_volume"),
            Slot<&SceneObjectDocument::matterEmitter>("matter_emitter"),
            Slot<&SceneObjectDocument::surfaceUV>("surface_uv"),
            Slot<&SceneObjectDocument::matterSurface>("matter_surface"),
        };
    }

    std::span<const DocumentComponentSlot> DocumentComponentSlots()
    {
        return Slots;
    }

    const DocumentComponentSlot* FindDocumentComponentSlot(std::string_view key)
    {
        for(const DocumentComponentSlot& slot : Slots)
        {
            if(slot.key == key)
            {
                return &slot;
            }
        }

        return nullptr;
    }

    bool DocumentComponentsEqual(const SceneObjectDocument& left, const SceneObjectDocument& right)
    {
        for(const DocumentComponentSlot& slot : Slots)
        {
            const void* leftValue = slot.get(left);
            const void* rightValue = slot.get(right);

            if((leftValue == nullptr) != (rightValue == nullptr))
            {
                return false;
            }

            if(leftValue != nullptr && !DescriptorComponentOps::StructEqual(DescriptorFor(slot.key).AsStruct(), leftValue, rightValue))
            {
                return false;
            }
        }

        return true;
    }

    void PrepareComponentsForDuplicate(SceneObjectDocument& object)
    {
        for(const DocumentComponentSlot& slot : Slots)
        {
            if(void* value = slot.getMutable(object))
            {
                DescriptorComponentOps::ApplyDuplication(DescriptorFor(slot.key).AsStruct(), value);
            }
        }
    }
}
