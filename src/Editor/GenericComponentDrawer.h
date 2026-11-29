#pragma once

#include "Ecs/ComponentDescriptor.h"
#include "Editor/InspectorNumericDrag.h"

#include <string>
#include <vector>

// ECS phase 3: the Inspector's generic field drawer, driven by component descriptors.
//
// A component's numeric fields become rows in descriptor order: a Float field is one row, a Float3 field three (X, Y, Z).
// Each row's label is the field's editor label (or name), the axis and the display unit in parentheses; angles stored in
// radians ("rad") are shown and dragged in degrees. Rows use the Inspector's numeric drag control (drag, double-click to
// type, Enter commits, Escape cancels) with the Inspector's speeds: 0.25 per pixel for angles, 0.01 otherwise, and no drag
// limits (authoritative validation refuses invalid values, so typed input is never silently clamped).
//
// Today the Character Controller's fields use it; components with a custom drawer id keep their hand-written drawers.
namespace GenericComponentDrawer
{
    struct NumericRow
    {
        std::string label;
        const Ecs::FieldDescriptor* field = nullptr;
        // -1 for a Float field, 0-2 for the axis of a Float3 field.
        int axis = -1;
        bool degrees = false;
    };

    // The numeric rows of a component (Float and Float3 fields; other field types are not numeric rows).
    std::vector<NumericRow> BuildNumericRows(const Ecs::StructDescriptor& descriptor);

    // The row's value as displayed (degrees for angles), and storing a displayed value back.
    float DisplayedValue(const NumericRow& row, const void* component);
    void StoreDisplayedValue(const NumericRow& row, void* component, float displayed);

    InspectorDragSpec DragSpec(const NumericRow& row);
}
