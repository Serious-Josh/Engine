#include "Editor/GenericComponentDrawer.h"

#include "Math/Math.h"
#include "Math/Vector3.h"
#include "Scene/DescriptorComponentOps.h"

namespace GenericComponentDrawer
{
    namespace
    {
        constexpr const char* AxisNames[] = {"X", "Y", "Z"};

        float& Storage(const NumericRow& row, void* component)
        {
            void* address = DescriptorComponentOps::FieldAddress(*row.field, component);

            if(row.axis < 0)
            {
                return *static_cast<float*>(address);
            }

            Vector3& vector = *static_cast<Vector3*>(address);

            if(row.axis == 0)
            {
                return vector.x;
            }

            return row.axis == 1 ? vector.y : vector.z;
        }

        float StoredValue(const NumericRow& row, const void* component)
        {
            const void* address = DescriptorComponentOps::FieldAddress(*row.field, component);

            if(row.axis < 0)
            {
                return *static_cast<const float*>(address);
            }

            const Vector3& vector = *static_cast<const Vector3*>(address);

            if(row.axis == 0)
            {
                return vector.x;
            }

            return row.axis == 1 ? vector.y : vector.z;
        }
    }

    std::vector<NumericRow> BuildNumericRows(const Ecs::StructDescriptor& descriptor)
    {
        std::vector<NumericRow> rows;

        for(const Ecs::FieldDescriptor& field : descriptor.fields)
        {
            const bool vector = field.type == Ecs::FieldType::Float3;

            if(field.type != Ecs::FieldType::Float && !vector)
            {
                continue;
            }

            const std::string label(field.editorLabel.empty() ? field.name : field.editorLabel);
            const bool degrees = field.units == "rad";
            const std::string units = degrees ? std::string("deg") : std::string(field.units);
            const std::string suffix = units.empty() ? std::string() : " (" + units + ")";

            if(!vector)
            {
                rows.push_back({label + suffix, &field, -1, degrees});
                continue;
            }

            for(int axis = 0; axis < 3; ++axis)
            {
                rows.push_back({label + " " + AxisNames[axis] + suffix, &field, axis, degrees});
            }
        }

        return rows;
    }

    float DisplayedValue(const NumericRow& row, const void* component)
    {
        const float value = StoredValue(row, component);
        return row.degrees ? ToDegrees(value) : value;
    }

    void StoreDisplayedValue(const NumericRow& row, void* component, float displayed)
    {
        Storage(row, component) = row.degrees ? ToRadians(displayed) : displayed;
    }

    InspectorDragSpec DragSpec(const NumericRow& row)
    {
        return InspectorDragSpec{row.degrees ? 0.25f : 0.01f};
    }
}
