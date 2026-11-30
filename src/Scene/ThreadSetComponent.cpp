#include "Scene/ThreadSetComponent.h"

#include <nlohmann/json.hpp>

#include <cmath>
#include <stdexcept>

namespace Threads
{
namespace
{
using Json = nlohmann::json;

Json Vec(const Vector3& v)
{
    return Json::array({v.x, v.y, v.z});
}

Vector3 ReadVec(const Json& j, const char* what)
{
    if(!j.is_array() || j.size() != 3 || !j[0].is_number() || !j[1].is_number() || !j[2].is_number())
    {
        throw std::runtime_error(std::string(what) + " must be a 3-element number array.");
    }

    return {j[0].get<float>(), j[1].get<float>(), j[2].get<float>()};
}

template<typename Value>
void Read(const Json& object, const char* key, Value& value)
{
    // Absent keeps the default (older data); present must have the right kind.
    if(const auto found = object.find(key); found != object.end())
    {
        try
        {
            value = found->get<Value>();
        }
        catch(const Json::exception&)
        {
            throw std::runtime_error(std::string("'") + key + "' has the wrong type.");
        }
    }
}

void ReadVecKey(const Json& object, const char* key, Vector3& value)
{
    if(const auto found = object.find(key); found != object.end())
    {
        value = ReadVec(*found, key);
    }
}

template<typename Enum, std::size_t Count>
const char* NameOf(Enum value, const char* const (&names)[Count]) noexcept
{
    const auto index = static_cast<std::size_t>(value);
    return index < Count ? names[index] : "";
}

template<typename Enum, std::size_t Count>
void ReadEnum(const Json& object, const char* key, Enum& value, const char* const (&names)[Count])
{
    const auto found = object.find(key);

    if(found == object.end())
    {
        return;
    }

    if(!found->is_string())
    {
        throw std::runtime_error(std::string("'") + key + "' must be a name.");
    }

    const std::string name = found->get<std::string>();

    for(std::size_t index = 0; index < Count; ++index)
    {
        if(name == names[index])
        {
            value = static_cast<Enum>(index);
            return;
        }
    }

    throw std::runtime_error(std::string("'") + key + "' has an unknown value '" + name + "'.");
}

const char* const SpanModeNames[] = {"Taut", "Hanging", "Curve"};
const char* const FillKindNames[] = {"Bundle", "Tangle", "Run"};
const char* const SupportTypeNames[] = {"SceneGeometry", "CeilingHanger", "WallBracket", "Tray", "Free"};
const char* const DetailPresetNames[] = {"Low", "Medium", "High", "Custom"};
const char* const SettleModeNames[] = {"Sequential", "Full"};

template<typename Item, typename Writer>
Json WriteList(const std::vector<Item>& items, Writer write)
{
    Json list = Json::array();

    for(const Item& item : items)
    {
        list.push_back(write(item));
    }

    return list;
}

template<typename Item, typename Reader>
void ReadList(const Json& object, const char* key, std::vector<Item>& items, Reader read)
{
    const auto found = object.find(key);

    if(found == object.end())
    {
        return;
    }

    if(!found->is_array())
    {
        throw std::runtime_error(std::string("'") + key + "' must be an array.");
    }

    items.clear();

    for(const Json& element : *found)
    {
        if(!element.is_object())
        {
            throw std::runtime_error(std::string("'") + key + "' entries must be objects.");
        }

        Item item{};
        read(element, item);
        items.push_back(std::move(item));
    }
}

Json WriteDetail(const Detail& d)
{
    return {{"preset", NameOf(d.preset, DetailPresetNames)}, {"sides", d.sides}, {"smoothness", d.smoothness},
        {"cornerSegments", d.cornerSegments}};
}

void ReadDetail(const Json& j, Detail& d)
{
    ReadEnum(j, "preset", d.preset, DetailPresetNames);
    Read(j, "sides", d.sides);
    Read(j, "smoothness", d.smoothness);
    Read(j, "cornerSegments", d.cornerSegments);
}

Json WriteRadius(const WeightedRadius& r)
{
    return {{"radius", r.radius}, {"weight", r.weight}};
}

void ReadRadius(const Json& j, WeightedRadius& r)
{
    Read(j, "radius", r.radius);
    Read(j, "weight", r.weight);
}

Json WriteMaterial(const WeightedMaterial& m)
{
    return {{"material", m.material}, {"weight", m.weight}};
}

void ReadMaterial(const Json& j, WeightedMaterial& m)
{
    Read(j, "material", m.material);
    Read(j, "weight", m.weight);
}

Json WriteStyle(const ThreadStyle& s)
{
    return {{"name", s.name}, {"radius", s.radius}, {"radiusMix", WriteList(s.radiusMix, WriteRadius)}, {"material", s.material},
        {"defaultSpanMode", NameOf(s.defaultSpanMode, SpanModeNames)}, {"defaultSlack", s.defaultSlack}, {"waviness", s.waviness},
        {"detail", WriteDetail(s.detail)}, {"rigid", s.rigid}, {"bendRadius", s.bendRadius}, {"twistRate", s.twistRate},
        {"wrapOnce", s.wrapOnce}, {"castShadows", s.castShadows}, {"visibleInReflections", s.visibleInReflections}};
}

void ReadStyle(const Json& j, ThreadStyle& s)
{
    Read(j, "name", s.name);
    Read(j, "radius", s.radius);
    ReadList(j, "radiusMix", s.radiusMix, ReadRadius);
    Read(j, "material", s.material);
    ReadEnum(j, "defaultSpanMode", s.defaultSpanMode, SpanModeNames);
    Read(j, "defaultSlack", s.defaultSlack);
    Read(j, "waviness", s.waviness);

    if(const auto found = j.find("detail"); found != j.end() && found->is_object())
    {
        ReadDetail(*found, s.detail);
    }

    Read(j, "rigid", s.rigid);
    Read(j, "bendRadius", s.bendRadius);
    Read(j, "twistRate", s.twistRate);
    Read(j, "wrapOnce", s.wrapOnce);
    Read(j, "castShadows", s.castShadows);
    Read(j, "visibleInReflections", s.visibleInReflections);
}

Json WritePath(const ThreadPath& p)
{
    Json anchors = WriteList(p.anchors, [](const Anchor& a)
    {
        Json j = {{"position", Vec(a.position)}};

        if(!a.attachedObject.empty())
        {
            j["attachedObject"] = a.attachedObject;
        }

        return j;
    });
    Json spans = WriteList(p.spans, [](const Span& s)
    {
        Json j = {{"mode", NameOf(s.mode, SpanModeNames)}, {"slack", s.slack}};

        if(s.mode == SpanMode::Curve)
        {
            j["handle0"] = Vec(s.handle0);
            j["handle1"] = Vec(s.handle1);
        }

        return j;
    });
    Json j = {{"id", p.id}, {"style", p.style}, {"anchors", anchors}, {"spans", spans}, {"radius", p.radius},
        {"material", p.material}, {"guide", p.guide}, {"freeEnd", p.freeEnd}, {"freeLength", p.freeLength}, {"seed", p.seed}};

    if(p.overrideDetail)
    {
        j["detail"] = WriteDetail(p.detail);
    }

    return j;
}

void ReadPath(const Json& j, ThreadPath& p)
{
    Read(j, "id", p.id);
    Read(j, "style", p.style);
    ReadList(j, "anchors", p.anchors, [](const Json& a, Anchor& anchor)
    {
        anchor.position = ReadVec(a.at("position"), "Anchor position");
        Read(a, "attachedObject", anchor.attachedObject);
    });
    ReadList(j, "spans", p.spans, [](const Json& s, Span& span)
    {
        ReadEnum(s, "mode", span.mode, SpanModeNames);
        Read(s, "slack", span.slack);
        ReadVecKey(s, "handle0", span.handle0);
        ReadVecKey(s, "handle1", span.handle1);
    });
    Read(j, "radius", p.radius);
    Read(j, "material", p.material);

    if(const auto found = j.find("detail"); found != j.end() && found->is_object())
    {
        p.overrideDetail = true;
        ReadDetail(*found, p.detail);
    }

    Read(j, "guide", p.guide);
    Read(j, "freeEnd", p.freeEnd);
    Read(j, "freeLength", p.freeLength);
    Read(j, "seed", p.seed);
}

Json WriteFill(const ThreadFill& f)
{
    return {{"id", f.id}, {"kind", NameOf(f.kind, FillKindNames)}, {"style", f.style}, {"pathA", f.pathA}, {"pathB", f.pathB},
        {"count", f.count}, {"slackMin", f.slackMin}, {"slackMax", f.slackMax}, {"crossing", f.crossing}, {"clusters", f.clusters},
        {"radiusMix", WriteList(f.radiusMix, WriteRadius)}, {"materialMix", WriteList(f.materialMix, WriteMaterial)},
        {"waviness", f.waviness}, {"freeEnds", f.freeEnds}, {"branches", f.branches}, {"joins", f.joins},
        {"bandWidth", f.bandWidth}, {"bandDepth", f.bandDepth},
        {"supportMix", WriteList(f.supportMix, [](const WeightedSupport& s)
            {
                return Json{{"type", NameOf(s.type, SupportTypeNames)}, {"weight", s.weight}};
            })},
        {"supportSpacingMin", f.supportSpacingMin}, {"supportSpacingMax", f.supportSpacingMax}, {"gather", f.gather},
        {"hangerDropMin", f.hangerDropMin}, {"hangerDropMax", f.hangerDropMax},
        {"supportEdits", WriteList(f.supportEdits, [](const SupportEdit& e)
            {
                return Json{{"along", e.along}, {"removed", e.removed}, {"position", Vec(e.position)},
                    {"type", NameOf(e.type, SupportTypeNames)}};
            })},
        {"threadOverrides", WriteList(f.threadOverrides, [](const FillThreadOverride& o)
            {
                return Json{{"index", o.index}, {"material", o.material}, {"hidden", o.hidden}};
            })},
        {"seed", f.seed}};
}

void ReadFill(const Json& j, ThreadFill& f)
{
    Read(j, "id", f.id);
    ReadEnum(j, "kind", f.kind, FillKindNames);
    Read(j, "style", f.style);
    Read(j, "pathA", f.pathA);
    Read(j, "pathB", f.pathB);
    Read(j, "count", f.count);
    Read(j, "slackMin", f.slackMin);
    Read(j, "slackMax", f.slackMax);
    Read(j, "crossing", f.crossing);
    Read(j, "clusters", f.clusters);
    ReadList(j, "radiusMix", f.radiusMix, ReadRadius);
    ReadList(j, "materialMix", f.materialMix, ReadMaterial);
    Read(j, "waviness", f.waviness);
    Read(j, "freeEnds", f.freeEnds);
    Read(j, "branches", f.branches);
    Read(j, "joins", f.joins);
    Read(j, "bandWidth", f.bandWidth);
    Read(j, "bandDepth", f.bandDepth);
    ReadList(j, "supportMix", f.supportMix, [](const Json& s, WeightedSupport& support)
    {
        ReadEnum(s, "type", support.type, SupportTypeNames);
        Read(s, "weight", support.weight);
    });
    Read(j, "supportSpacingMin", f.supportSpacingMin);
    Read(j, "supportSpacingMax", f.supportSpacingMax);
    Read(j, "gather", f.gather);
    Read(j, "hangerDropMin", f.hangerDropMin);
    Read(j, "hangerDropMax", f.hangerDropMax);
    ReadList(j, "supportEdits", f.supportEdits, [](const Json& e, SupportEdit& edit)
    {
        Read(e, "along", edit.along);
        Read(e, "removed", edit.removed);
        ReadVecKey(e, "position", edit.position);
        ReadEnum(e, "type", edit.type, SupportTypeNames);
    });
    ReadList(j, "threadOverrides", f.threadOverrides, [](const Json& o, FillThreadOverride& entry)
    {
        Read(o, "index", entry.index);
        Read(o, "material", entry.material);
        Read(o, "hidden", entry.hidden);
    });
    Read(j, "seed", f.seed);
}

Json WriteTie(const Tie& t)
{
    return {{"id", t.id}, {"position", Vec(t.position)},
        {"members", WriteList(t.members, [](const ThreadRef& r)
            {
                return Json{{"fromFill", r.fromFill}, {"id", r.id}, {"index", r.index}};
            })},
        {"tightness", t.tightness}, {"wrapLength", t.wrapLength}, {"fanOut", t.fanOut}, {"endsHere", t.endsHere},
        {"showMesh", t.showMesh}};
}

void ReadTie(const Json& j, Tie& t)
{
    Read(j, "id", t.id);
    ReadVecKey(j, "position", t.position);
    ReadList(j, "members", t.members, [](const Json& r, ThreadRef& ref)
    {
        Read(r, "fromFill", ref.fromFill);
        Read(r, "id", ref.id);
        Read(r, "index", ref.index);
    });
    Read(j, "tightness", t.tightness);
    Read(j, "wrapLength", t.wrapLength);
    Read(j, "fanOut", t.fanOut);
    Read(j, "endsHere", t.endsHere);
    Read(j, "showMesh", t.showMesh);
}

Json WriteData(const ThreadSetData& d)
{
    return {{"styles", WriteList(d.styles, WriteStyle)}, {"paths", WriteList(d.paths, WritePath)},
        {"fills", WriteList(d.fills, WriteFill)}, {"ties", WriteList(d.ties, WriteTie)}, {"nextId", d.nextId},
        {"settleMode", NameOf(d.settleMode, SettleModeNames)}, {"strandsFile", d.strandsFile}, {"settleStale", d.settleStale},
        {"settleIgnore", d.settleIgnore}};
}

void ReadData(const Json& j, ThreadSetData& d)
{
    if(!j.is_object())
    {
        throw std::runtime_error("Thread Set data must be an object.");
    }

    d = ThreadSetData{};
    ReadList(j, "styles", d.styles, ReadStyle);
    ReadList(j, "paths", d.paths, ReadPath);
    ReadList(j, "fills", d.fills, ReadFill);
    ReadList(j, "ties", d.ties, ReadTie);
    Read(j, "nextId", d.nextId);
    ReadEnum(j, "settleMode", d.settleMode, SettleModeNames);
    Read(j, "strandsFile", d.strandsFile);
    Read(j, "settleStale", d.settleStale);
    Read(j, "settleIgnore", d.settleIgnore);
}

bool Finite(const Vector3& v) noexcept
{
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

bool FindPath(const ThreadSetData& data, std::uint32_t id) noexcept
{
    for(const ThreadPath& path : data.paths)
    {
        if(path.id == id)
        {
            return true;
        }
    }

    return false;
}
} // namespace

bool ValidateThreadSetData(const ThreadSetData& data, std::string& error)
{
    if(data.styles.empty())
    {
        error = "A Thread Set needs at least one style.";
        return false;
    }

    for(const ThreadStyle& style : data.styles)
    {
        if(!(style.radius > 0.0f) || style.radius > 2.0f || style.defaultSlack < 0.0f || style.waviness < 0.0f || style.bendRadius < 0.0f)
        {
            error = "Style '" + style.name + "' has a radius outside 0 to 2 m, or a negative slack, waviness or bend radius.";
            return false;
        }
    }

    for(const ThreadPath& path : data.paths)
    {
        const std::string name = "Path " + std::to_string(path.id);

        if(path.id == 0 || path.id >= data.nextId)
        {
            error = name + " has an id outside the set's range.";
            return false;
        }

        if(path.style >= data.styles.size())
        {
            error = name + " uses a style that does not exist.";
            return false;
        }

        if(path.anchors.size() < 2 || path.spans.size() != path.anchors.size() - 1)
        {
            error = name + " needs at least two anchors and one span between each pair.";
            return false;
        }

        for(const Anchor& anchor : path.anchors)
        {
            if(!Finite(anchor.position))
            {
                error = name + " has an anchor that is not a finite position.";
                return false;
            }
        }

        for(const Span& span : path.spans)
        {
            if(span.slack < 0.0f || !Finite(span.handle0) || !Finite(span.handle1))
            {
                error = name + " has a span with a negative slack or a non-finite handle.";
                return false;
            }
        }

        if(path.radius > 2.0f || path.freeLength < 0.0f)
        {
            error = name + " has a radius above 2 m or a negative free length.";
            return false;
        }
    }

    for(const ThreadFill& fill : data.fills)
    {
        const std::string name = "Fill " + std::to_string(fill.id);

        if(fill.style >= data.styles.size() || !FindPath(data, fill.pathA) ||
            (fill.kind == FillKind::Tangle && !FindPath(data, fill.pathB)))
        {
            error = name + " refers to a style or path that does not exist.";
            return false;
        }

        if(fill.count > 100000 || fill.slackMin < 0.0f || fill.slackMax < fill.slackMin || fill.supportSpacingMin <= 0.0f ||
            fill.supportSpacingMax < fill.supportSpacingMin || fill.hangerDropMax < fill.hangerDropMin || fill.bandWidth < 0.0f ||
            fill.bandDepth < 0.0f)
        {
            error = name + " has a count above 100,000 or an inverted or negative range.";
            return false;
        }
    }

    for(const Tie& tie : data.ties)
    {
        if(!Finite(tie.position) || tie.members.empty())
        {
            error = "Tie " + std::to_string(tie.id) + " has no members or a non-finite position.";
            return false;
        }
    }

    return true;
}

std::string ThreadSetDataToJson(const ThreadSetData& data)
{
    return WriteData(data).dump();
}

bool ThreadSetDataFromJson(std::string_view json, ThreadSetData& data, std::string& error)
{
    try
    {
        ReadData(Json::parse(json), data);
    }
    catch(const std::exception& exception)
    {
        error = exception.what();
        return false;
    }

    return ValidateThreadSetData(data, error);
}

std::vector<std::byte> ThreadSetDataToBytes(const ThreadSetData& data)
{
    const std::vector<std::uint8_t> cbor = Json::to_cbor(WriteData(data));
    std::vector<std::byte> bytes(cbor.size());

    for(std::size_t i = 0; i < cbor.size(); ++i)
    {
        bytes[i] = static_cast<std::byte>(cbor[i]);
    }

    return bytes;
}

bool ThreadSetDataFromBytes(std::span<const std::byte> bytes, ThreadSetData& data, std::string& error)
{
    try
    {
        const auto* begin = reinterpret_cast<const std::uint8_t*>(bytes.data());
        ReadData(Json::from_cbor(begin, begin + bytes.size()), data);
    }
    catch(const std::exception& exception)
    {
        error = exception.what();
        return false;
    }

    return ValidateThreadSetData(data, error);
}

const char* SpanModeName(SpanMode mode) noexcept
{
    return NameOf(mode, SpanModeNames);
}

const char* FillKindName(FillKind kind) noexcept
{
    return NameOf(kind, FillKindNames);
}

const char* SupportTypeName(SupportType type) noexcept
{
    return NameOf(type, SupportTypeNames);
}
} // namespace Threads
