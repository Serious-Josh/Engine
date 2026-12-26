#include "assets/ProjectTexturePreparationService.h"
#include "Renderer/MaterialTextureInterpretations.h"
#include "assets/CookedSurface.h"
#include "assets/DecalMaterialAsset.h"
#include "assets/MaterialAssetSerializer.h"
#include "assets/ProjectAssetResolver.h"
#include "assets/SourceDigestMemo.h"
#include "assets/SubstanceAsset.h"
#include "assets/TextureImportSettings.h"
#include "Core/JobPoolOrdered.h"
#include "Scene/Accumulation/AccumulationBricks.h"
#include "Scene/Accumulation/AccumulationFiles.h"
#include "Scene/Accumulation/PaintCanvas.h"
#include <cstring>
#include <iterator>
#include <memory>
#include <optional>
#include <Windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <map>
#include <set>
#include <fstream>
#include <stdexcept>
#pragma comment(lib,"bcrypt.lib")
namespace CookedSurface
{
namespace
{
    void Check(bool ok,const char* why) { if(!ok) throw std::runtime_error(why); }
    void Check(bool ok,const std::string& why) { if(!ok) throw std::runtime_error(why); }
    // For cook messages: the asset's project-relative file, and sizes in MiB rounded up (a size just over a cap never reads
    // as equal to it).
    std::string SourceName(const AssetRecord& record) { const auto text=record.relativePath.generic_u8string(); return std::string(text.begin(),text.end()); }
    std::string Mebibytes(std::uint64_t bytes) { return std::to_string((bytes+1024*1024-1)/(1024*1024))+" MiB"; }

    // M-14: the serializer omits some fields at their default (masked materials: opacityCutoff 0.5, twoSided false), but a
    // source written by another tool may store them. Such a key is accepted when the reader consumes it (a different value
    // changes the material or is refused) and the stored value re-serializes to exactly the material without it. A key the
    // reader ignores, or a value the cooker would drop, still fails.
    bool StoredAtOmittedDefault(const nlohmann::json& serialized,const std::string& key,const nlohmann::json& value)
    {
        const auto read=[&](const nlohmann::json& stored)->std::optional<nlohmann::json>
        {
            auto document=serialized; document[key]=stored; MaterialAssetData material; std::string ignored;
            if(!MaterialAssetSerializer::Deserialize(document,material,&ignored)) return std::nullopt;
            return MaterialAssetSerializer::Serialize(material);
        };
        nlohmann::json different;
        if(value.is_boolean()) different=!value.get<bool>();
        else if(value.is_number()) different=value.get<double>()==0.0 ? 0.5 : value.get<double>()*0.5;
        else if(value.is_string()) different=value.get<std::string>()+"~";
        // A color (a number array, e.g. emission_color at its default): its first component changed.
        else if(value.is_array() && !value.empty() && value.front().is_number())
        {
            different=value; const double first=value.front().get<double>(); different.front()=first==0.0 ? 0.5 : first*0.5;
        }
        else return false;
        const auto stored=read(value);
        if(!stored || *stored!=serialized) return false;
        const auto changed=read(different);
        return !changed || *changed!=serialized;
    }
    struct SourcePin
    {
        HANDLE handle=INVALID_HANDLE_VALUE;
        explicit SourcePin(const std::filesystem::path& path)
        {
            handle=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
            BY_HANDLE_FILE_INFORMATION info{};
            if(handle==INVALID_HANDLE_VALUE || !GetFileInformationByHandle(handle,&info) || (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)))
            { if(handle!=INVALID_HANDLE_VALUE) CloseHandle(handle); handle=INVALID_HANDLE_VALUE; throw std::runtime_error("Cannot pin regular surface cook input."); }
        }
        ~SourcePin() { if(handle!=INVALID_HANDLE_VALUE) CloseHandle(handle); }
        SourcePin(const SourcePin&)=delete;
    };
    struct Write
    {
        size_t limit; std::vector<std::byte> bytes;
        void U(std::uint64_t n,size_t width) { Check(bytes.size()<=limit && width<=limit-bytes.size(),"Cooked surface byte limit."); for(size_t i=0;i<width;++i) bytes.push_back(std::byte((n>>(i*8))&255)); }
        void Raw(std::span<const std::byte> b) { Check(bytes.size()<=limit && b.size()<=limit-bytes.size(),"Cooked surface byte limit."); bytes.insert(bytes.end(),b.begin(),b.end()); }
        void Header(const char* magic,const AssetID& id,std::uint64_t generation)
        { Raw({reinterpret_cast<const std::byte*>(magic),8}); U(Version,4); U(generation,8); Raw({reinterpret_cast<const std::byte*>(id.ToString().data()),36}); }
    };
    struct Read
    {
        std::span<const std::byte> bytes; size_t cursor=0;
        std::span<const std::byte> Raw(size_t n) { Check(n<=bytes.size()-cursor,"Truncated cooked surface."); auto b=bytes.subspan(cursor,n); cursor+=n; return b; }
        std::uint64_t U(size_t width) { auto b=Raw(width); std::uint64_t n=0; for(size_t i=0;i<width;++i) n|=std::uint64_t(std::to_integer<unsigned char>(b[i]))<<(i*8); return n; }
        std::pair<AssetID,std::uint64_t> Header(const char* magic)
        {
            auto b=Raw(8); Check(std::equal(b.begin(),b.end(),reinterpret_cast<const std::byte*>(magic)),"Invalid cooked surface magic.");
            Check(U(4)==Version,"Unsupported cooked surface version."); const auto generation=U(8); b=Raw(36);
            auto id=AssetID::Parse({reinterpret_cast<const char*>(b.data()),b.size()}); Check(id && generation,"Invalid cooked surface identity/generation."); return {*id,generation};
        }
    };
    std::string Hex(const EngineAssetPak::Digest& hash)
    { std::string s; constexpr char digits[]="0123456789abcdef"; for(auto b:hash) { const auto n=std::to_integer<unsigned char>(b); s+=digits[n>>4]; s+=digits[n&15]; } return s; }
}
std::array<std::optional<std::string>,TextureSlotCount> References(const MaterialAssetData& m)
{
    return {m.baseColorTexture,m.normalTexture,m.roughnessTexture,m.metallicTexture,m.armTexture,m.aoTexture,m.heightTexture,
        MaterialOpacityTexture(m),m.emissionTexture,m.subsurfaceTexture,m.layersTexture,m.specularTexture,m.anisotropyTexture};
}
ProjectTextureInterpretation Interpretation(size_t slot)
{
    if(slot==OpacityTextureSlot)
    {
        return ProjectTextureInterpretation::Opacity;
    }

    // M-13: roughness (2), metallic (3), AO (5) and height (6) are single-channel ScalarData; ARM (4) stays LinearData.
    // The emission texture (8) and the subsurface color texture (9) are sRGB color like the base color (BC1). The layer
    // maps use their alpha or need exact channels (BC7).
    switch(slot)
    {
    case 0: return MaterialTextureInterpretations::BaseColor;
    case EmissionTextureSlot: return MaterialTextureInterpretations::Emission;
    case SubsurfaceTextureSlot: return ProjectTextureInterpretation::SRGBColor;
    case 1: return MaterialTextureInterpretations::Normal;
    case 4: return MaterialTextureInterpretations::Arm;
    case 2: case 3: case 5: case 6: return ProjectTextureInterpretation::ScalarData;
    case LayersTextureSlot: case AnisotropyTextureSlot: return ProjectTextureInterpretation::PackedData;
    case SpecularTextureSlot: return ProjectTextureInterpretation::SRGBColorAlpha;
    default: return ProjectTextureInterpretation::LinearData;
    }
}
EngineAssetPak::Digest Hash(std::span<const std::byte> bytes)
{
    Check(bytes.size()<=ULONG_MAX,"Surface hash limit."); BCRYPT_ALG_HANDLE h{}; Check(BCryptOpenAlgorithmProvider(&h,BCRYPT_SHA256_ALGORITHM,nullptr,0)>=0,"SHA256 unavailable.");
    EngineAssetPak::Digest d{}; const auto status=BCryptHash(h,nullptr,0,reinterpret_cast<PUCHAR>(const_cast<std::byte*>(bytes.data())),static_cast<ULONG>(bytes.size()),reinterpret_cast<PUCHAR>(d.data()),32);
    BCryptCloseAlgorithmProvider(h,0); Check(status>=0,"Surface SHA256 failed."); return d;
}
std::string Identity(const CookedMeshSource::ArchiveProvider& source,const AssetID& id)
{ auto* e=source.ArchiveEntry(id); Check(e!=nullptr,"Missing archive surface."); return source.Mapping().manifestSHA256+":"+Hex(e->sha256); }
bool Matches(const CookedMeshSource::ArchiveProvider& source,const AssetID& id,EngineAssetPak::Type type,std::uint64_t generation,std::string_view identity)
{ const auto* e=source.ArchiveEntry(id); return e && e->type==type && e->payloadVersion==Version && e->generation==generation && Identity(source,id)==identity; }
std::vector<std::byte> EncodeMaterial(const Material& m)
{
    std::string error; MaterialAssetData validated;
    const auto json=MaterialAssetSerializer::Serialize(m.parameters);
    Check(m.generation && MaterialAssetSerializer::Deserialize(json,validated,&error),"Invalid cooked material parameters.");
    Write w{MaterialLimit,{}}; w.Header("ENGMAT01",m.id,m.generation); const auto text=json.dump(); w.U(text.size(),4); w.Raw({reinterpret_cast<const std::byte*>(text.data()),text.size()});
    const auto refs=References(m.parameters);
    for(size_t i=0;i<TextureSlotCount;++i)
    {
        // The optional slots (opacity, emission) are written only when present (they follow from the material JSON),
        // keeping older blobs exact.
        if(OptionalTextureSlot(i) && !refs[i])
        {
            Check(!m.dependencies[i],"Optional texture dependency without its texture.");
            continue;
        }

        Check(bool(refs[i])==bool(m.dependencies[i]),"Missing cooked material dependency evidence."); w.U(m.dependencies[i]?1:0,4);
        if(m.dependencies[i]) { Check(AssetID::ParseReference(*refs[i]) && m.dependencies[i]->generation && m.dependencies[i]->sha256!=EngineAssetPak::Digest{},"Invalid cooked texture dependency."); w.U(m.dependencies[i]->generation,8); w.Raw(m.dependencies[i]->sha256); }
    }
    return std::move(w.bytes);
}
Material DecodeMaterial(std::span<const std::byte> bytes)
{
    Check(bytes.size()<=MaterialLimit,"Cooked material byte limit."); Read r{bytes}; const auto [id,generation]=r.Header("ENGMAT01");
    const auto n=r.U(4); auto raw=r.Raw(static_cast<size_t>(n));
    const auto json=nlohmann::json::parse(reinterpret_cast<const char*>(raw.data()),reinterpret_cast<const char*>(raw.data())+raw.size()); Material m{id,generation,{},{}}; std::string error;
    Check(json.dump()==std::string(reinterpret_cast<const char*>(raw.data()),raw.size()),"Noncanonical material JSON/duplicate keys.");
    // ECS phase 9 (final review): a material JSON the serializer still reads loads, even when today's serializer writes it differently
    // (a game built by an older Engine: fields added since keep their defaults, as for a source material). The entry's SHA-256
    // and the dependency identities already pin its bytes; the parse/dump check above still refuses duplicate keys.
    Check(MaterialAssetSerializer::Deserialize(json,m.parameters,&error),
        "A cooked material cannot be read by this Engine; the game was probably built by an older Engine. Rebuild the game (" +
        error + ").");
    const auto refs=References(m.parameters);
    for(size_t i=0;i<TextureSlotCount;++i)
    {
        if(OptionalTextureSlot(i) && !refs[i])
        {
            continue;
        }

        auto present=r.U(4); Check(present<=1 && bool(present)==bool(refs[i]),"Invalid cooked dependency flag.");
        if(present) { Dependency d{r.U(8),{}}; auto b=r.Raw(32); std::copy(b.begin(),b.end(),d.sha256.begin()); Check(d.generation && d.sha256!=EngineAssetPak::Digest{} && AssetID::ParseReference(*refs[i]),"Invalid dependency identity/generation."); m.dependencies[i]=d; }
    }
    Check(r.cursor==bytes.size(),"Trailing cooked material data."); return m;
}
std::vector<std::byte> EncodeTexture(const AssetID& id,std::uint64_t generation,std::span<const PreparedProjectTexture> variants)
{
    Check(generation && !variants.empty() && variants.size()<=7,"Invalid texture generation/variant count."); Write w{TextureLimit,{}}; w.Header("ENGTEX01",id,generation); w.U(variants.size(),4);
    int previous=-1;
    for(const auto& v:variants)
    {
        Check(ValidatePreparedProjectTexture(v) && static_cast<int>(v.interpretation)>previous,"Invalid or unsorted prepared texture variant."); previous=static_cast<int>(v.interpretation);
        w.U(static_cast<unsigned>(v.interpretation),4); w.U(v.width,4); w.U(v.height,4); w.U(v.resourceFormat,4); w.U(v.srvFormat,4); w.U(v.subresources.size(),4); w.U(v.pixels.size(),8);
        size_t end=0; for(const auto& mip:v.subresources) { Check(mip.offset==end,"Noncanonical texture offsets."); w.U(mip.offset,8); w.U(mip.rowPitch,8); w.U(mip.slicePitch,8); end+=mip.slicePitch; } Check(end==v.pixels.size(),"Trailing prepared texture pixels.");
        w.Raw({reinterpret_cast<const std::byte*>(v.pixels.data()),v.pixels.size()});
    }
    return std::move(w.bytes);
}
PreparedProjectTexture DecodeTexture(std::span<const std::byte> bytes,const AssetID& expected,std::uint64_t generation,ProjectTextureInterpretation interpretation)
{
    Check(bytes.size()<=TextureLimit,"Cooked texture byte limit."); Read r{bytes}; const auto [id,gen]=r.Header("ENGTEX01"); Check(id==expected && gen==generation,"Texture identity/generation mismatch.");
    const auto count=r.U(4); Check(count && count<=7,"Invalid texture variant count."); std::optional<PreparedProjectTexture> selected; int previous=-1;
    for(size_t i=0;i<count;++i)
    {
        PreparedProjectTexture v; const auto kind=r.U(4); Check(kind<=static_cast<unsigned>(ProjectTextureInterpretation::SRGBColorAlpha) && static_cast<int>(kind)>previous,"Invalid texture interpretation/order."); previous=static_cast<int>(kind); v.interpretation=static_cast<ProjectTextureInterpretation>(kind);
        v.width=static_cast<unsigned>(r.U(4)); v.height=static_cast<unsigned>(r.U(4)); v.resourceFormat=static_cast<DXGI_FORMAT>(r.U(4)); v.srvFormat=static_cast<DXGI_FORMAT>(r.U(4));
        const auto mips=r.U(4),n=r.U(8); Check(mips && mips<=15 && n<=TextureLimit,"Invalid mip/pixel count.");
        size_t end=0;
        for(size_t j=0;j<mips;++j) { auto offset=r.U(8),row=r.U(8),slice=r.U(8); Check(offset==end && offset<=n && slice<=n-offset && row<=SIZE_MAX,"Invalid mip range."); v.subresources.push_back({static_cast<size_t>(offset),static_cast<size_t>(row),static_cast<size_t>(slice)}); end+=static_cast<size_t>(slice); }
        Check(end==n,"Invalid mip total."); auto pixels=r.Raw(static_cast<size_t>(n)); v.pixels.resize(static_cast<size_t>(n)); std::copy(pixels.begin(),pixels.end(),reinterpret_cast<std::byte*>(v.pixels.data()));
        Check(ValidatePreparedProjectTexture(v),"Unsupported cooked texture format/layout."); if(v.interpretation==interpretation) selected=std::move(v);
    }
    Check(r.cursor==bytes.size() && selected.has_value(),"Missing texture interpretation or trailing bytes."); return std::move(*selected);
}
PreparedProjectTexture ReadTextureRange(const CookedMeshSource::ArchiveProvider& provider,const AssetID& expected,std::uint64_t generation,
    ProjectTextureInterpretation interpretation,const TextureMipRange& range,TextureReadReport* report)
{
    const auto* entry=provider.ArchiveEntry(expected);
    Check(entry && entry->uncompressedBytes<=TextureLimit,"Cooked texture byte limit.");
    const std::uint64_t total=entry->uncompressedBytes;
    const auto fetch=[&](std::uint64_t offset,std::span<std::byte> out)
    {
        Check(offset<=total && out.size()<=total-offset,"Truncated cooked surface.");
        provider.ReadEntryRange(expected,EngineAssetPak::Type::Texture,Version,offset,out);
        if(report) report->bytesRead+=out.size();
    };
    // Header sizes as EncodeTexture writes them; a variant has at most 15 levels.
    constexpr size_t EntryHeader=8+4+8+36+4,VariantHeader=6*4+8,Level=3*8,Window=EntryHeader+VariantHeader+15*Level;
    std::vector<std::byte> window(static_cast<size_t>((std::min)(std::uint64_t(Window),total)));
    fetch(0,window); Read first{window}; const auto [id,gen]=first.Header("ENGTEX01");
    Check(id==expected && gen==generation,"Texture identity/generation mismatch.");
    const auto count=first.U(4); Check(count && count<=7,"Invalid texture variant count.");
    std::uint64_t position=first.cursor; int previous=-1;
    for(size_t i=0;i<count;++i)
    {
        if(i) { Check(position<=total,"Truncated cooked surface."); window.resize(static_cast<size_t>((std::min)(std::uint64_t(VariantHeader+15*Level),total-position))); fetch(position,window); }
        Read r{window}; if(!i) r.Raw(EntryHeader);
        const size_t start=r.cursor; PreparedProjectTexture v; const auto kind=r.U(4);
        Check(kind<=static_cast<unsigned>(ProjectTextureInterpretation::SRGBColorAlpha) && static_cast<int>(kind)>previous,"Invalid texture interpretation/order.");
        previous=static_cast<int>(kind); v.interpretation=static_cast<ProjectTextureInterpretation>(kind);
        v.width=static_cast<unsigned>(r.U(4)); v.height=static_cast<unsigned>(r.U(4)); v.resourceFormat=static_cast<DXGI_FORMAT>(r.U(4)); v.srvFormat=static_cast<DXGI_FORMAT>(r.U(4));
        const auto mips=r.U(4),n=r.U(8); Check(mips && mips<=15 && n<=TextureLimit,"Invalid mip/pixel count.");
        std::uint64_t end=0;
        for(size_t j=0;j<mips;++j)
        {
            const auto offset=r.U(8),row=r.U(8),slice=r.U(8); Check(offset==end && offset<=n && slice<=n-offset && row<=SIZE_MAX,"Invalid mip range.");
            v.subresources.push_back({static_cast<size_t>(offset),static_cast<size_t>(row),static_cast<size_t>(slice)}); end+=slice;
        }
        Check(end==n,"Invalid mip total.");
        const std::uint64_t pixels=position+(r.cursor-start); Check(pixels<=total && n<=total-pixels,"Truncated cooked surface.");
        if(v.interpretation!=interpretation) { position=pixels+n; continue; }
        const unsigned levels=static_cast<unsigned>(mips); const unsigned top=range.fromResidencyFloor ? TextureResidencyFloor(v.width,v.height,levels,v.resourceFormat) : range.firstMip;
        Check(top<levels,"The cooked texture has no level at the requested first mip.");
        const size_t skipped=v.subresources[top].offset; v.subresources.erase(v.subresources.begin(),v.subresources.begin()+top);
        for(auto& level:v.subresources) level.offset-=skipped;
        v.firstMip=top; v.pixels.resize(static_cast<size_t>(n-skipped));
        fetch(pixels+skipped,std::as_writable_bytes(std::span(v.pixels)));
        Check(ValidatePreparedProjectTexture(v),"Unsupported cooked texture format/layout.");
        if(report) report->wholeBytes+=total;
        return v;
    }
    throw std::runtime_error("Missing texture interpretation.");
}
MaterialAssetData ReadSourceMaterial(std::string_view text,const std::string& sourceName)
{
    const auto json=nlohmann::json::parse(text);
    MaterialAssetData m; std::string error; Check(MaterialAssetSerializer::Deserialize(json,m,&error),"Invalid source material.");

    // A source field the cooker would silently drop fails the cook. A schema 2 source must match its re-serialization.
    // OpenPBR's writer emits schema 2 only while schema 1 files still load (migrated), so a schema 1 source is held to
    // the keys the schema 1 reader consumes instead; its re-serialization has none of them.
    const auto schema=MaterialAssetSerializer::Serialize(m);
    const bool schemaOne=json.at("schemaVersion").get<int>()==1;
    const auto accepted=[&](const nlohmann::json& serialized,std::span<const std::string_view> schemaOneKeys,const std::string& key)
    {
        return schemaOne ? std::find(schemaOneKeys.begin(),schemaOneKeys.end(),key)!=schemaOneKeys.end() : serialized.contains(key);
    };

    for(auto field=json.begin();field!=json.end();++field)
    {
        if(!accepted(schema,MaterialAssetSerializer::SchemaOneDocumentKeys(),field.key()) &&
            (schemaOne || !StoredAtOmittedDefault(schema,field.key(),field.value())))
        {
            throw std::runtime_error("Unsupported source material field '"+field.key()+"' in "+sourceName+".");
        }
    }

    // A schema 2 texture slot stored as null (no texture) where the serializer omits it is accepted when the reader
    // consumes that slot: a reference there reaches the re-serialization.
    const auto consumedTextureSlot=[&](const std::string& key)
    {
        auto document=schema; document["textures"][key]="asset:00000000-0000-4000-8000-000000000001";
        MaterialAssetData probe; std::string ignored;
        return MaterialAssetSerializer::Deserialize(document,probe,&ignored) && MaterialAssetSerializer::Serialize(probe).at("textures").contains(key);
    };

    for(auto field=json.at("textures").begin();field!=json.at("textures").end();++field)
    {
        if(!accepted(schema.at("textures"),MaterialAssetSerializer::SchemaOneTextureKeys(),field.key()) &&
            (schemaOne || !field.value().is_null() || !consumedTextureSlot(field.key())))
        {
            throw std::runtime_error("Unsupported source texture dependency '"+field.key()+"' in "+sourceName+".");
        }
    }

    return m;
}

void CookDependencies(const CookedScene::Metadata& scene,const ProjectPaths& paths,const ProjectAssetRegistry& registry,const AssetSink& sink,std::uint64_t generation,
    const CookOptions& options)
{
    Check(generation,"Invalid surface cook generation."); std::set<std::string> required;
    Check(scene.document.objects.size()<=CookedScene::Policy{}.maxObjects && ValidateSceneDocument(scene.document),"Invalid surface cook scene.");
    for(const auto& o:scene.document.objects)
    {
        if(!o.materialReference.empty() && o.materialReference!="builtin:default")
        { auto id=AssetID::ParseReference(o.materialReference); Check(bool(id),"Unsupported material identity."); required.insert(id->ToString()); }
        for(const auto& [slot,ref]:o.materialSlotBindings) { auto id=AssetID::ParseReference(ref); Check(bool(id),"Invalid material identity."); required.insert(id->ToString()); }
    }
    Check(required.size()<=4096,"Material cook count limit."); std::map<std::string,MaterialAssetData> materials; std::map<std::string,std::set<ProjectTextureInterpretation>> textures; std::string error;

    // Decal phase P3: the decal materials the scene's decals name, and their textures (each read as the runtime reads it:
    // MaterialTextureInterpretations::Decal: color sRGB with alpha, normal, ARM and emission as regular materials read them).
    std::set<std::string> requiredDecals;

    for(const auto& o:scene.document.objects)
    {
        if(o.decal && !o.decal->material.empty())
        {
            const auto id=AssetID::ParseReference(o.decal->material);
            Check(bool(id),"Unsupported decal material identity.");
            requiredDecals.insert(id->ToString());
        }
    }

    // Matter MP0: the substances the scene's Matter Emitters name, the substances those name in turn (phase-change targets and
    // combustion products), and the decal materials they leave on impact. Each ships as an archive Resource entry (its JSON).
    std::map<std::string,SubstanceData> substances;
    {
        std::vector<std::string> pending;

        for(const auto& o:scene.document.objects)
        {
            if(o.matterEmitter && !o.matterEmitter->substance.empty())
            {
                pending.push_back(o.matterEmitter->substance);
            }

            // AIR humidity H2: a Mist Emitter's substance (water or a colored mist).
            if(o.mistEmitter && !o.mistEmitter->substance.empty())
            {
                pending.push_back(o.mistEmitter->substance);
            }
        }

        while(!pending.empty())
        {
            const std::string reference=pending.back();
            pending.pop_back();
            const auto id=AssetID::ParseReference(reference);
            Check(bool(id),"Unsupported substance identity.");

            if(substances.contains(id->ToString()))
            {
                continue;
            }

            Check(substances.size()<4096,"Substance cook count limit.");
            const auto* record=registry.Find(*id);
            const auto resolved=ProjectAssetResolver::Resolve(paths,registry,*id);
            const std::string name=record ? SourceName(*record) : id->ToString();
            Check(record && record->type==AssetType::Substance && resolved.status==AssetAvailability::Available,
                "Substance "+name+" is missing or unreadable; restore it or remove it from its Matter Emitters.");
            SourcePin pin(resolved.resolvedPath);
            SubstanceData substance;
            std::string substanceError;
            Check(Substances::LoadFromFile(resolved.resolvedPath,substance,&substanceError),"Substance "+name+": "+substanceError);

            for(const std::string& named:Substances::ReferencedAssets(substance))
            {
                const auto namedID=AssetID::ParseReference(named);
                const auto* namedRecord=namedID ? registry.Find(*namedID) : nullptr;

                if(namedRecord && namedRecord->type==AssetType::Substance)
                {
                    pending.push_back(named);
                }
                else if(namedRecord && namedRecord->type==AssetType::DecalMaterial)
                {
                    requiredDecals.insert(namedID->ToString());
                }
                // MP0 draws procedural sprite shapes: a sprite texture is not cooked yet (MP2 sprite atlases).
            }

            substances.emplace(id->ToString(),std::move(substance));
        }
    }

    Check(requiredDecals.size()<=4096,"Decal material cook count limit.");
    std::map<std::string,DecalMaterialData> decalMaterials;

    for(const auto& text:requiredDecals)
    {
        const auto id=*AssetID::Parse(text);
        const auto* record=registry.Find(id);
        const auto resolved=ProjectAssetResolver::Resolve(paths,registry,id);
        const std::string name=record ? SourceName(*record) : text;
        Check(record && record->type==AssetType::DecalMaterial && resolved.status==AssetAvailability::Available,
            "Decal material "+name+" is missing or unreadable; restore it or remove it from its decals.");
        SourcePin pin(resolved.resolvedPath);
        DecalMaterialData decal;
        std::string decalError;
        Check(DecalMaterials::LoadFromFile(resolved.resolvedPath,decal,&decalError),"Decal material "+name+": "+decalError);
        const std::array<const std::optional<std::string>*,4> decalTextures={&decal.colorTexture,&decal.normalTexture,&decal.maskTexture,
            &decal.emissionTexture};

        for(std::size_t slot=0;slot<decalTextures.size();++slot)
        {
            if(*decalTextures[slot])
            {
                const auto texture=AssetID::ParseReference(**decalTextures[slot]);
                Check(bool(texture),"Unsupported decal texture reference in "+name+".");
                textures[texture->ToString()].insert(MaterialTextureInterpretations::Decal[slot]);
            }
        }

        decalMaterials.emplace(text,std::move(decal));
    }

    for(const auto& text:required)
    {
        const auto id=*AssetID::Parse(text); const auto* record=registry.Find(id); const auto resolved=ProjectAssetResolver::Resolve(paths,registry,id);
        Check(record && record->type==AssetType::Material && resolved.status==AssetAvailability::Available,
            "Material "+(record ? SourceName(*record) : text)+" is missing or unreadable; restore it or remove it from the scene.");
        SourcePin pin(resolved.resolvedPath); Check(std::filesystem::file_size(resolved.resolvedPath)<=MaterialLimit,"Oversized material source.");
        std::ifstream stream(resolved.resolvedPath,std::ios::binary);
        const std::string source((std::istreambuf_iterator<char>(stream)),std::istreambuf_iterator<char>());
        MaterialAssetData m=ReadSourceMaterial(source,SourceName(*record));

        auto refs=References(m);
        for(size_t i=0;i<TextureSlotCount;++i) if(refs[i]) { auto texture=AssetID::ParseReference(*refs[i]); Check(bool(texture),"Unsupported texture source reference."); textures[texture->ToString()].insert(Interpretation(i)); }
        materials.emplace(text,std::move(m));
    }
    Check(textures.size()<=16384,"A scene uses "+std::to_string(textures.size())+" textures and a cook holds at most 16384; split the scene.");
    std::map<std::string,Dependency> dependencies;

    // Registry and path checks on this thread; each texture's source stays pinned until the cook is done.
    struct TextureItem
    {
        std::string text, name;
        AssetID id;
        std::filesystem::path path;
        std::vector<ProjectTextureInterpretation> kinds;
        std::uint64_t estimate = 0;
        std::unique_ptr<SourcePin> pin;
    };
    std::vector<TextureItem> items;
    items.reserve(textures.size());

    for(const auto& [text,kinds]:textures)
    {
        const auto id=*AssetID::Parse(text); const auto* record=registry.Find(id); const auto resolved=ProjectAssetResolver::Resolve(paths,registry,id);
        const std::string name=record ? SourceName(*record) : text;
        Check(record && record->type==AssetType::Texture && resolved.status==AssetAvailability::Available,
            "Texture "+name+" is missing or unreadable; restore it or remove it from its materials.");
        TextureItem item{text,name,id,resolved.resolvedPath,{kinds.begin(),kinds.end()}};
        item.pin=std::make_unique<SourcePin>(resolved.resolvedPath);

        try
        {
            item.estimate=ProjectTexturePreparationService::EstimateForCooking(resolved.resolvedPath);
        }
        catch(const std::exception& exception)
        {
            throw std::runtime_error("Texture "+name+" ("+Mebibytes(std::filesystem::file_size(resolved.resolvedPath))+" source) cannot be packaged: "+
                exception.what()+" Reduce its resolution or bit depth, then build again.");
        }

        items.push_back(std::move(item));
    }

    // One texture: its variants prepared (M-13: Best effort through the project's texture cache), then encoded. Pure: it
    // reads only its item, so it may run as a pool job.
    const std::filesystem::path projectRoot=paths.GetRoot();
    const auto cook=[&](size_t index)
    {
        const TextureItem& item=items[index];
        std::vector<PreparedProjectTexture> variants; size_t pixels=0; std::string why;
        // Only compressible sources look up the compressed texture cache by digest (PrepareDecodedTexture).
        const std::string digest=TextureImport::IsCompressibleSource(item.path) ? SourceDigestMemo::Digest(item.path,item.pin->handle,
            options.reuseSavedDigests ? SourceDigestMemo::Reuse::Saved : SourceDigestMemo::Reuse::None) : std::string{};

        for(auto kind:item.kinds)
        {
            ProjectTextureImportContext import;
            import.projectRoot = projectRoot;
            import.effort = TextureEncodeEffort::Best;
            // One digest per texture for every slot kind (each kind used to hash the whole source again), under the pin.
            import.sourceDigest = digest;
            PreparedProjectTexture image;
            Check(PrepareProjectTexture(item.path,kind,import,image,&why),"Texture "+item.name+" cannot be packaged: "+why);
            pixels+=image.pixels.size();
            Check(pixels<=TextureLimit,"Texture "+item.name+" cannot be packaged: its cooked variants need "+Mebibytes(pixels)+
                " and a cooked texture holds at most "+Mebibytes(TextureLimit)+". Reduce its resolution, then build again.");
            variants.push_back(std::move(image));
        }

        Asset asset{item.id,EngineAssetPak::Type::Texture,generation,EncodeTexture(item.id,generation,variants),Version};
        variants.clear();

        if(options.encode)
        {
            asset.encoded=EngineAssetPak::Encode(asset.bytes,*options.encode);
        }

        return asset;
    };

    // M-14: each texture goes to the sink as soon as it is encoded (no per-scene batch); only its digest stays for the
    // materials that reference it.
    const auto consume=[&](size_t index,Asset&& asset)
    {
        dependencies.emplace(items[index].text,Dependency{generation,asset.encoded ? asset.encoded->sha256 : Hash(asset.bytes)});
        sink(std::move(asset));
    };

    if(options.pool)
    {
        JobPool::RunOrdered<Asset>(*options.pool,JobPool::Priority::Load,items.size(),options.inFlightBytes,
            [&](size_t index) { return items[index].estimate; },
            [&](size_t index,const JobPool::Context&) { return cook(index); },
            consume);
    }
    else
    {
        for(size_t index=0;index<items.size();++index)
        {
            consume(index,cook(index));
        }
    }
    for(const auto& [text,parameters]:materials)
    {
        Material m{*AssetID::Parse(text),generation,parameters,{}}; auto refs=References(parameters);
        for(size_t i=0;i<TextureSlotCount;++i) if(refs[i]) m.dependencies[i]=dependencies.at(AssetID::ParseReference(*refs[i])->ToString());
        sink({m.id,EngineAssetPak::Type::Material,generation,EncodeMaterial(m),Version});
    }

    // After their textures, as surface materials are.
    for(const auto& [text,decal]:decalMaterials)
    {
        Asset asset{*AssetID::Parse(text),EngineAssetPak::Type::Resource,generation,DecalMaterials::EncodePackaged(decal),
            DecalMaterials::PackagedPayloadVersion};
        sink(std::move(asset));
    }

    for(const auto& [text,substance]:substances)
    {
        Asset asset{*AssetID::Parse(text),EngineAssetPak::Type::Resource,generation,Substances::EncodePackaged(substance),
            Substances::PackagedPayloadVersion};
        sink(std::move(asset));
    }

    // Decal phase P4: the scene's accumulation bricks (the file beside it), checked, under the id derived from the scene's.
    const std::optional<AssetID> sceneID=AssetID::Parse(scene.document.id);
    const AssetRecord* sceneRecord=sceneID ? registry.Find(*sceneID) : nullptr;

    if(sceneRecord)
    {
        const std::filesystem::path path=Accumulation::SidecarPath(paths.GetRoot()/sceneRecord->relativePath);
        std::error_code exists;

        if(std::filesystem::is_regular_file(path,exists))
        {
            std::ifstream file(path,std::ios::binary);
            const std::vector<char> characters((std::istreambuf_iterator<char>(file)),std::istreambuf_iterator<char>());
            std::vector<std::byte> bytes(characters.size());
            std::memcpy(bytes.data(),characters.data(),characters.size());
            Accumulation::BrickSet bricks;
            std::string decodeError;
            std::span<const std::byte> canvasSection;
            Check(Accumulation::Store::Decode(bytes,bricks,&decodeError,&canvasSection),"Invalid accumulation file "+path.string()+": "+decodeError);
            // Paint canvases (2026-12-23): the tiles after the bricks ship as they are (compressed), checked here.
            Accumulation::CanvasLevel canvases;
            Check(canvasSection.empty() || Accumulation::CanvasStore::Decode(canvasSection,canvases,&decodeError),
                "Invalid paint canvases in "+path.string()+": "+decodeError);
            Check(bytes.size()<=Accumulation::PackagedLimit,"Accumulation file too large: "+path.string());
            sink({*Accumulation::PackagedID(*sceneID),EngineAssetPak::Type::Resource,generation,std::move(bytes),
                Accumulation::PackagedPayloadVersion});
        }
    }
}

std::vector<Asset> CookDependencies(const CookedScene::Metadata& scene,const ProjectPaths& paths,const ProjectAssetRegistry& registry,std::uint64_t generation)
{
    std::vector<Asset> result;
    CookDependencies(scene,paths,registry,[&](Asset&& asset) { result.push_back(std::move(asset)); },generation);
    return result;
}
}
