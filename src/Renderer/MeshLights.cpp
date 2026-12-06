#include "Renderer/MeshLights.h"

#include "Core/Log.h"
#include "Debug/MemoryRegistry.h"
#include "Renderer/ComputePipeline.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/Material.h"
#include "Renderer/Mesh.h"
#include "Renderer/RenderSlotView.h"
#include "Renderer/UploadBuffer.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>

namespace
{
    constexpr std::uint64_t HeaderBytes = 16;
    constexpr std::uint64_t RecordBytes = 64;

    // The record RestirPtMeshLightCdf.hlsl and PathTraceSampleMeshLight read (MeshLights.h).
    struct MeshLightRecord
    {
        float rows[3][4];
        std::uint32_t instanceIndex;
        std::uint32_t cdfOffset;
        std::uint32_t triangleCount;
        std::uint32_t triangleOffset;
    };

    static_assert(sizeof(MeshLightRecord) == RecordBytes);

    struct MeshLightCdfConstants
    {
        std::uint32_t meshLightBufferIndex;
        std::uint32_t instanceDataIndex;
        std::uint32_t materialBufferIndex;
        std::uint32_t meshLightCount;
    };

    double Luminance(const float emission[3])
    {
        return 0.2126 * emission[0] + 0.7152 * emission[1] + 0.0722 * emission[2];
    }

    // The emission (nits) of a material whose surfaces light sampling can pick: emissive and hit by rays (forward materials
    // are not; RestirPtMeshLightCdf.hlsl gives their triangles no area). 0 otherwise.
    double SampledEmissionLuminance(const Material* material)
    {
        if(!material || !material->IsEmissive() || material->IsForward())
        {
            return 0.0;
        }

        float emission[3];

        for(std::size_t component = 0; component < 3; ++component)
        {
            emission[component] = material->emissionLuminance * material->emissionColor[component];
        }

        return (std::max)(Luminance(emission), 0.0);
    }

    std::uint64_t HashBytes(std::uint64_t hash, const void* data, std::size_t size)
    {
        const auto* bytes = static_cast<const unsigned char*>(data);

        for(std::size_t i = 0; i < size; ++i)
        {
            hash ^= bytes[i];
            hash *= 1099511628211ull;
        }

        return hash;
    }
}

bool MeshLightBuffer::Grow(ID3D12Device* device, DescriptorHeap& descriptorHeap, std::uint64_t bytes,
    std::uint64_t lastSubmittedFence, std::string& error)
{
    std::uint64_t capacity = (std::max)(std::uint64_t{4096}, m_capacity);

    while(capacity < bytes)
    {
        capacity *= 2;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::CoreRenderer);
    Buffer buffer;

    if(capacity > UINT32_MAX || !buffer.InitializeGPUWritable(device, static_cast<size_t>(capacity)) ||
        !buffer.CreateRawSRV(device, descriptorHeap) || !buffer.CreateRawUAV(device, descriptorHeap))
    {
        buffer.Shutdown();
        error = "Failed to allocate the mesh light buffer (" + std::to_string(capacity) + " bytes).";
        return false;
    }

    buffer.GetResource()->SetName(L"Mesh Lights");

    // Submitted frames may still read the current buffer through its descriptors.
    if(m_buffer.GetResource())
    {
        m_retired.push_back(RetiredBuffer{std::move(m_buffer), lastSubmittedFence});
    }

    m_buffer = std::move(buffer);
    m_capacity = capacity;
    m_builtSignature = 0;
    return true;
}

bool MeshLightBuffer::Prepare(ID3D12Device* device, DescriptorHeap& descriptorHeap, ID3D12GraphicsCommandList* commandList,
    UploadBuffer& upload, const Scene& scene, float renderUnitsPerNit, std::uint64_t lastSubmittedFence,
    std::uint64_t completedFence, MeshLightFrame& frame, std::string& error)
{
    frame = {};
    m_pendingCount = 0;

    std::erase_if(m_retired,
        [&](RetiredBuffer& retired)
        {
            if(retired.submissionFence > completedFence)
            {
                return false;
            }

            retired.buffer.Shutdown();
            return true;
        });

    if(!device || !commandList || !(renderUnitsPerNit > 0.0f) || !std::isfinite(renderUnitsPerNit))
    {
        return false;
    }

    const RenderSlotView slots(scene);
    std::vector<MeshLightRecord> records;
    std::uint64_t cdfBytes = 0;
    std::uint64_t triangles = 0;

    for(RenderObjectID slot = 0; slot < slots.Count(); ++slot)
    {
        const Mesh* mesh = slots.GetMesh(slot);

        if(!mesh || !slots.IsRendered(slot) || !slots.IsLive(slot))
        {
            continue;
        }

        // The brightest material the object's triangles can use (the CDF pass resolves each triangle's own).
        double luminance = SampledEmissionLuminance(slots.GetMaterial(slot));

        for(const auto& [name, material] : slots.GetSlotMaterials(slot))
        {
            luminance = (std::max)(luminance, SampledEmissionLuminance(material));
        }

        if(!(luminance > 0.0) || !std::isfinite(luminance))
        {
            continue;
        }

        const std::uint32_t triangleCount = (mesh->IsIndexed() ? mesh->GetIndexCount() : mesh->GetVertexCount()) / 3u;
        const MeshBounds bounds = mesh->GetBounds();

        if(triangleCount == 0 || !bounds.valid)
        {
            continue;
        }

        triangles += triangleCount;

        // All or nothing: an emissive surface rays can hit but light sampling cannot pick would lose the share of its
        // emission MIS hands to light sampling.
        if(records.size() >= MaximumLights || triangles > MaximumTriangles)
        {
            error = "The scene's emissive objects exceed the mesh light limits (" + std::to_string(MaximumLights) +
                " objects, " + std::to_string(MaximumTriangles) + " triangles).";
            return false;
        }

        // The TLAS instance's object-to-world transform (rows 0-2 of the presented model, translation in column 3).
        const Matrix4 model = slots.GetPresentationTransform(slot).currentModel;
        MeshLightRecord record{};

        for(std::size_t row = 0; row < 3; ++row)
        {
            for(std::size_t column = 0; column < 4; ++column)
            {
                record.rows[row][column] = model.m[row][column];
            }
        }

        record.instanceIndex = slot;
        record.cdfOffset = 0; // Set once every record is known (the CDFs follow the records).
        record.triangleCount = triangleCount;
        record.triangleOffset = 0; // With cdfOffset.

        // Bounding sphere: the transformed box centre, and the box's half diagonal scaled by the largest axis scale.
        const double centre[3] = {0.5 * (bounds.min.x + bounds.max.x), 0.5 * (bounds.min.y + bounds.max.y),
            0.5 * (bounds.min.z + bounds.max.z)};
        const double half[3] = {0.5 * (bounds.max.x - bounds.min.x), 0.5 * (bounds.max.y - bounds.min.y),
            0.5 * (bounds.max.z - bounds.min.z)};
        double axisScale[3];
        double worldCentre[3];

        for(std::size_t row = 0; row < 3; ++row)
        {
            worldCentre[row] = model.m[row][0] * centre[0] + model.m[row][1] * centre[1] + model.m[row][2] * centre[2] +
                model.m[row][3];
        }

        for(std::size_t column = 0; column < 3; ++column)
        {
            axisScale[column] = std::sqrt(double{model.m[0][column]} * model.m[0][column] +
                double{model.m[1][column]} * model.m[1][column] + double{model.m[2][column]} * model.m[2][column]);
        }

        const double maximumScale = (std::max)({axisScale[0], axisScale[1], axisScale[2]});
        const double radius = maximumScale * std::sqrt(half[0] * half[0] + half[1] * half[1] + half[2] * half[2]);
        // Area scales by |det|^(2/3) for a uniform scale (an estimate otherwise: the area feeds only the power proxy).
        const double determinant = std::abs(
            double{model.m[0][0]} * (double{model.m[1][1]} * model.m[2][2] - double{model.m[1][2]} * model.m[2][1]) -
            double{model.m[0][1]} * (double{model.m[1][0]} * model.m[2][2] - double{model.m[1][2]} * model.m[2][0]) +
            double{model.m[0][2]} * (double{model.m[1][0]} * model.m[2][1] - double{model.m[1][1]} * model.m[2][0]));
        const double area = mesh->GetSurfaceArea() * std::cbrt(determinant * determinant);
        const double range = radius + double{m_rangeScale} * std::sqrt(luminance);
        const double power = (std::max)(
            CandidatePowerScale * luminance * renderUnitsPerNit * (std::max)(area, 1.0e-6) * 0.5, 1.0e-12);

        if(!std::isfinite(radius) || !std::isfinite(range) || !std::isfinite(power))
        {
            continue;
        }

        GPULight light{};
        light.position[0] = static_cast<float>(worldCentre[0]);
        light.position[1] = static_cast<float>(worldCentre[1]);
        light.position[2] = static_cast<float>(worldCentre[2]);
        light.type = 5u; // SCENE_LIGHT_MESH
        light.direction[1] = -1.0f;
        light.range = static_cast<float>(range);
        light.radiance[0] = light.radiance[1] = light.radiance[2] = static_cast<float>(power);
        light.cosOuterCone = std::bit_cast<float>(static_cast<std::uint32_t>(records.size()));
        light.cosInnerCone = static_cast<float>(radius);
        frame.lights.push_back(light);
        frame.ids.push_back("mesh-light:" + std::to_string(slot));
        records.push_back(record);
    }

    if(records.empty())
    {
        return false;
    }

    // Per light after the records: its CDF (one float per triangle), its guide table, then its triangles (16-byte aligned).
    std::uint64_t offset = HeaderBytes + records.size() * RecordBytes;

    for(MeshLightRecord& record : records)
    {
        record.cdfOffset = static_cast<std::uint32_t>(offset);
        offset += std::uint64_t{record.triangleCount} * 4u + (std::uint64_t{GuideEntries} + 1u) * 4u;
        offset = (offset + 15u) & ~std::uint64_t{15};
        record.triangleOffset = static_cast<std::uint32_t>(offset);
        offset += std::uint64_t{record.triangleCount} * TriangleBytes;
    }

    cdfBytes = offset;

    if(cdfBytes > m_capacity && !Grow(device, descriptorHeap, cdfBytes, lastSubmittedFence, error))
    {
        frame = {};
        return false;
    }

    const std::uint32_t srv = m_buffer.GetDescriptorIndex();

    if(srv > 0xFFFFu)
    {
        error = "The mesh light buffer's descriptor index does not fit the 16-bit constant.";
        frame = {};
        return false;
    }

    for(GPULight& light : frame.lights)
    {
        light.padding[2] = std::bit_cast<float>(srv);
    }

    // Header (count) and records in one upload.
    std::vector<unsigned char> data(HeaderBytes + records.size() * RecordBytes, 0);
    const std::uint32_t count = static_cast<std::uint32_t>(records.size());
    std::memcpy(data.data(), &count, sizeof(count));
    std::memcpy(data.data() + 4, &m_rangeScale, sizeof(m_rangeScale));
    std::memcpy(data.data() + 8, &m_referenceArea, sizeof(m_referenceArea));
    std::memcpy(data.data() + HeaderBytes, records.data(), records.size() * RecordBytes);

    std::uint64_t signature = HashBytes(14695981039346656037ull, data.data(), data.size());
    signature = HashBytes(signature, frame.lights.data(), frame.lights.size() * sizeof(GPULight));
    signature = signature == 0 ? 1 : signature;

    // The buffer already holds these records and their CDFs (same signature, no growth since): nothing to copy or build.
    if(signature != m_builtSignature)
    {
        UploadLocation source;

        if(upload.Allocate(data.data(), data.size(), 16, source) == 0)
        {
            error = "Failed to allocate the mesh light upload (" + std::to_string(data.size()) + " bytes).";
            frame = {};
            return false;
        }

        m_buffer.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
        commandList->CopyBufferRegion(m_buffer.GetResource(), 0, source.resource, source.offset, data.size());
        m_pendingCount = count;
        m_pendingSignature = signature;
        // Until RecordCdf builds the CDFs, the buffer holds no complete set.
        m_builtSignature = 0;
    }

    if(count != m_loggedCount || triangles != m_loggedTriangles)
    {
        m_loggedCount = count;
        m_loggedTriangles = triangles;
        Log::Info("Emissive mesh lights: " + std::to_string(count) + " objects, " + std::to_string(triangles) +
            " triangles.");
    }

    frame.count = count;
    frame.signature = signature;
    frame.packedConstant = (count << 16) | srv;
    return true;
}

bool MeshLightBuffer::RecordCdf(ID3D12GraphicsCommandList* commandList, UploadBuffer& upload,
    const ComputePipeline& pipeline, std::uint32_t instanceDataIndex, std::uint32_t materialBufferIndex)
{
    if(!m_buffer.GetResource())
    {
        return false;
    }

    if(m_pendingCount != 0)
    {
        if(!pipeline.GetRootSignature())
        {
            return false;
        }

        const MeshLightCdfConstants constants{m_buffer.GetUAVDescriptorIndex(), instanceDataIndex, materialBufferIndex,
            m_pendingCount};
        const D3D12_GPU_VIRTUAL_ADDRESS address = upload.Allocate(&constants, sizeof(constants), 256);

        if(address == 0)
        {
            return false;
        }

        m_buffer.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        pipeline.Bind(commandList);
        commandList->SetComputeRootConstantBufferView(0, address);
        commandList->Dispatch(m_pendingCount, 1, 1);
        m_builtSignature = m_pendingSignature;
        m_pendingCount = 0;
    }

    m_buffer.Transition(commandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    return true;
}

void MeshLightBuffer::SetTuning(float rangeScale, float referenceArea)
{
    m_rangeScale = rangeScale > 0.0f && std::isfinite(rangeScale) ? rangeScale : DefaultRangeScale;
    m_referenceArea = referenceArea > 0.0f && std::isfinite(referenceArea) ? referenceArea : DefaultReferenceArea;
    m_builtSignature = 0;
}

void MeshLightBuffer::Shutdown()
{
    for(RetiredBuffer& retired : m_retired)
    {
        retired.buffer.Shutdown();
    }

    m_retired.clear();
    m_buffer.Shutdown();
    m_capacity = 0;
    m_pendingCount = 0;
    m_builtSignature = 0;
    m_pendingSignature = 0;
}
