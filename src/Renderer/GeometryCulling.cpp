#include "Renderer/GeometryCulling.h"

#include "Core/Log.h"
#include "Renderer/DepthBuffer.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/Pipeline.h"
#include "Renderer/Shader/ShaderLibrary.h"
#include "Renderer/UploadBuffer.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <string>

namespace
{
    constexpr std::uint32_t TestGroup = 64;
    constexpr std::uint32_t HiZGroup = 8;
    constexpr D3D12_RESOURCE_STATES IndirectState = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    constexpr D3D12_RESOURCE_STATES DepthReadState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    std::uint32_t DivideUp(std::uint32_t value, std::uint32_t divisor)
    {
        return (value + divisor - 1u) / divisor;
    }
}

bool GeometryCulling::Initialize(ID3D12Device* device, ShaderLibrary& shaders, DescriptorHeap& resourceHeap)
{
    (void)resourceHeap;
    Shutdown();

    if(!device)
    {
        return false;
    }

    ComputePipelineDescription description{};
    RootParameterDescription constants{};
    constants.type = RootParameterType::ConstantBuffer;
    constants.shaderRegister = 0;
    description.rootParameters.push_back(constants);
    RootParameterDescription candidateBuffer{};
    candidateBuffer.type = RootParameterType::ShaderResource;
    candidateBuffer.shaderRegister = 0;
    description.rootParameters.push_back(candidateBuffer);
    description.persistentCache = true;

    const std::pair<ComputePipeline*, const char*> entries[] = {{&m_testFirst, "TestFirst"},
        {&m_testSecond, "TestSecond"}, {&m_compact, "Compact"}, {&m_hizFirst, "HiZFirst"}, {&m_hizDown, "HiZDown"}};

    for(const auto& [pipeline, entry] : entries)
    {
        description.computeShader = shaders.Load({"GeometryCulling.hlsl", entry, ShaderStage::Compute});

        if(!description.computeShader || !pipeline->Initialize(device, description))
        {
            Log::Warning(std::string("Occlusion culling unavailable (GeometryCulling.hlsl ") + entry +
                "); the G-buffer keeps CPU draws with frustum culling.");
            Shutdown();
            return false;
        }
    }

    m_initialized = true;
    return true;
}

void GeometryCulling::Shutdown()
{
    m_testFirst.Shutdown();
    m_testSecond.Shutdown();
    m_compact.Shutdown();
    m_hizFirst.Shutdown();
    m_hizDown.Shutdown();
    m_commands.Shutdown();
    m_counts.Shutdown();
    m_flags.Shutdown();
    m_history.Shutdown();
    m_hiz.Shutdown();
    m_previousHiz.Shutdown();
    m_previousHizValid = false;

    for(Buffer& retired : m_retired)
    {
        retired.Shutdown();
    }

    m_retired.clear();
    m_retiredSerials.clear();

    for(auto& readback : m_readback)
    {
        readback.Reset();
    }

    m_pending = {};
    m_lastStatistics = {};
    m_signatures.clear();
    m_candidateCapacity = 0;
    m_slotCapacity = 0;
    m_hizWidth = 0;
    m_hizHeight = 0;
    m_hizLevelCount = 0;
    m_hizFloats = 0;
    m_initialized = false;
}

void GeometryCulling::ReadStatistics(unsigned int frameSlot)
{
    if(frameSlot >= ReadbackSlots || !m_readback[frameSlot] || !m_pending[frameSlot].valid)
    {
        return;
    }

    Statistics statistics = m_pending[frameSlot];
    void* mapped = nullptr;
    const D3D12_RANGE range{0, sizeof(std::uint32_t) * 2 * MaximumBuckets};

    if(SUCCEEDED(m_readback[frameSlot]->Map(0, &range, &mapped)))
    {
        const auto* counts = static_cast<const std::uint32_t*>(mapped);
        statistics.firstPass = 0;
        statistics.secondPass = 0;

        for(std::uint32_t bucket = 0; bucket < statistics.buckets; ++bucket)
        {
            statistics.firstPass += counts[bucket];
            statistics.secondPass += counts[MaximumBuckets + bucket];
        }

        const D3D12_RANGE noWrites{0, 0};
        m_readback[frameSlot]->Unmap(0, &noWrites);
        m_lastStatistics = statistics;
    }

    m_pending[frameSlot].valid = false;
}

void GeometryCulling::UavBarrier(ID3D12GraphicsCommandList* commandList, ID3D12Resource* resource)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.UAV.pResource = resource;
    commandList->ResourceBarrier(1, &barrier);
}

bool GeometryCulling::EnsureCapacity(ID3D12Device* device, DescriptorHeap& resourceHeap, std::uint32_t candidates,
    std::uint32_t slots, std::uint32_t width, std::uint32_t height, std::uint64_t frameSerial)
{
    const auto retire = [&](Buffer& buffer)
    {
        if(buffer.GetResource())
        {
            m_retired.push_back(std::move(buffer));
            m_retiredSerials.push_back(frameSerial);
        }
    };

    // A buffer replaced while earlier frames may still read it is kept until those frames have completed.
    for(std::size_t index = 0; index < m_retired.size();)
    {
        if(frameSerial >= m_retiredSerials[index] + 4)
        {
            m_retired[index].Shutdown();
            m_retired.erase(m_retired.begin() + static_cast<std::ptrdiff_t>(index));
            m_retiredSerials.erase(m_retiredSerials.begin() + static_cast<std::ptrdiff_t>(index));
        }
        else
        {
            ++index;
        }
    }

    const auto create = [&](Buffer& buffer, std::size_t bytes)
    {
        return buffer.InitializeGPUWritable(device, bytes) && buffer.CreateRawUAV(device, resourceHeap);
    };

    if(candidates > m_candidateCapacity)
    {
        const std::uint32_t capacity = (std::max)(1024u, std::bit_ceil(candidates));
        retire(m_commands);
        retire(m_flags);

        if(!create(m_commands, std::size_t(capacity) * 2 * CommandStride) ||
            !create(m_flags, std::size_t(capacity) * 2 * sizeof(std::uint32_t)))
        {
            Log::Error("Occlusion culling: command buffers could not be allocated.");
            m_candidateCapacity = 0;
            return false;
        }

        m_candidateCapacity = capacity;
    }

    if(!m_counts.GetResource() && !create(m_counts, std::size_t(2) * MaximumBuckets * sizeof(std::uint32_t)))
    {
        Log::Error("Occlusion culling: count buffer could not be allocated.");
        return false;
    }

    if(slots > m_slotCapacity)
    {
        const std::uint32_t capacity = (std::max)(4096u, std::bit_ceil(slots));
        retire(m_history);

        if(!create(m_history, std::size_t(capacity) * sizeof(std::uint32_t)))
        {
            Log::Error("Occlusion culling: visibility history could not be allocated.");
            m_slotCapacity = 0;
            return false;
        }

        m_slotCapacity = capacity;
        // A new history holds nothing of the previous frames: skip past any stamp it might contain by chance.
        m_frameStamp += 2;
    }

    if(width != m_hizWidth || height != m_hizHeight || !m_hiz.GetResource())
    {
        std::uint32_t levelWidth = DivideUp(width, 2);
        std::uint32_t levelHeight = DivideUp(height, 2);
        std::uint32_t floats = 0;
        std::uint32_t levels = 0;

        while(levels < MaximumHiZLevels)
        {
            m_hizLevels[levels][0] = floats;
            m_hizLevels[levels][1] = levelWidth;
            m_hizLevels[levels][2] = levelHeight;
            m_hizLevels[levels][3] = 0;
            floats += levelWidth * levelHeight;
            ++levels;

            if(levelWidth == 1 && levelHeight == 1)
            {
                break;
            }

            levelWidth = DivideUp(levelWidth, 2);
            levelHeight = DivideUp(levelHeight, 2);
        }

        retire(m_hiz);
        retire(m_previousHiz);
        m_previousHizValid = false;

        if(!create(m_hiz, std::size_t(floats) * sizeof(float)) || !create(m_previousHiz, std::size_t(floats) * sizeof(float)))
        {
            Log::Error("Occlusion culling: depth pyramid could not be allocated.");
            m_hizWidth = m_hizHeight = 0;
            return false;
        }

        m_hizWidth = width;
        m_hizHeight = height;
        m_hizLevelCount = levels;
        m_hizFloats = floats;
    }

    for(auto& readback : m_readback)
    {
        if(readback)
        {
            continue;
        }

        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC description{};
        description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        description.Width = sizeof(std::uint32_t) * 2 * MaximumBuckets;
        description.Height = 1;
        description.DepthOrArraySize = 1;
        description.MipLevels = 1;
        description.SampleDesc.Count = 1;
        description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        if(FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &description,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))))
        {
            readback.Reset();
        }
    }

    return true;
}

void GeometryCulling::SetDepthCommand(Candidate& candidate, const D3D12_VERTEX_BUFFER_VIEW& vertexBuffer,
    const D3D12_INDEX_BUFFER_VIEW& indexBuffer, D3D12_GPU_VIRTUAL_ADDRESS objectConstants,
    const std::uint32_t* materialConstants, const D3D12_DRAW_INDEXED_ARGUMENTS& draw)
{
    DepthCommand command{};
    command.vertexBuffer = vertexBuffer;
    command.indexBuffer = indexBuffer;
    command.objectConstants[0] = static_cast<std::uint32_t>(objectConstants);
    command.objectConstants[1] = static_cast<std::uint32_t>(objectConstants >> 32);
    std::uint32_t* arguments = command.arguments;

    if(materialConstants)
    {
        *arguments++ = materialConstants[0];
        *arguments++ = materialConstants[1];
    }

    std::memcpy(arguments, &draw, sizeof(draw));
    std::memcpy(&candidate.command, &command, sizeof(command));
}

ID3D12CommandSignature* GeometryCulling::SignatureFor(ID3D12Device* device, ID3D12RootSignature* rootSignature,
    CommandLayout layout, std::uint64_t frameSerial)
{
    for(SignatureEntry& entry : m_signatures)
    {
        if(entry.rootSignature.Get() == rootSignature && entry.layout == layout)
        {
            entry.lastUsedSerial = frameSerial;
            return entry.signature.Get();
        }
    }

    // Root signatures of replaced pipelines: their command signatures are dropped once no frame in flight can use them.
    // The entry holds a reference to its root signature, so a released pipeline's address is never reused meanwhile.
    m_signatures.erase(std::remove_if(m_signatures.begin(), m_signatures.end(), [&](const SignatureEntry& entry)
    {
        return frameSerial > entry.lastUsedSerial + 8;
    }), m_signatures.end());

    D3D12_INDIRECT_ARGUMENT_DESC arguments[5]{};
    UINT argumentCount = 0;
    const bool mesh = layout == CommandLayout::Mesh;
    const bool geometry = mesh || layout == CommandLayout::Geometry;

    if(!mesh)
    {
        arguments[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW;
        arguments[0].VertexBuffer.Slot = 0;
        arguments[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW;
        argumentCount = 2;
    }

    if(geometry)
    {
        arguments[argumentCount].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
        arguments[argumentCount].Constant.RootParameterIndex = 0;
        arguments[argumentCount].Constant.DestOffsetIn32BitValues = 0;
        arguments[argumentCount].Constant.Num32BitValuesToSet = MaterialRootConstants + (mesh ? 1 : 0);
        ++argumentCount;
    }

    arguments[argumentCount].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW;
    arguments[argumentCount].ConstantBufferView.RootParameterIndex = geometry ? 2 : 1;
    ++argumentCount;

    if(layout == CommandLayout::DepthMasked)
    {
        arguments[argumentCount].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
        arguments[argumentCount].Constant.RootParameterIndex = 2;
        arguments[argumentCount].Constant.DestOffsetIn32BitValues = 0;
        arguments[argumentCount].Constant.Num32BitValuesToSet = 2;
        ++argumentCount;
    }

    arguments[argumentCount].Type = mesh ? D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH : D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
    ++argumentCount;

    D3D12_COMMAND_SIGNATURE_DESC description{};
    description.ByteStride = CommandStride;
    description.NumArgumentDescs = argumentCount;
    description.pArgumentDescs = arguments;

    SignatureEntry entry;
    entry.layout = layout;
    entry.rootSignature = rootSignature;
    entry.lastUsedSerial = frameSerial;

    if(FAILED(device->CreateCommandSignature(&description, rootSignature, IID_PPV_ARGS(&entry.signature))))
    {
        // Logged once: occlusion culling stays off for the session (the G-buffer keeps frustum-culled CPU draws).
        Log::Error("Occlusion culling: the command signature could not be created; occlusion culling is off.");
        m_initialized = false;
        return nullptr;
    }

    m_signatures.push_back(entry);
    return m_signatures.back().signature.Get();
}

bool GeometryCulling::Record(ID3D12GraphicsCommandList* commandList, ID3D12Device* device, UploadBuffer& upload,
    DescriptorHeap& resourceHeap, DepthBuffer& depth, const FrameInput& input)
{
    if(!m_initialized || !commandList || !device || !input.candidates || !input.buckets || input.candidates->empty() ||
        input.buckets->size() > MaximumBuckets || input.cameraConstants == 0)
    {
        return false;
    }

    const auto& candidates = *input.candidates;
    const auto& buckets = *input.buckets;
    const auto candidateCount = static_cast<std::uint32_t>(candidates.size());

    if(!EnsureCapacity(device, resourceHeap, candidateCount, input.slotCount, depth.GetWidth(), depth.GetHeight(),
        input.frameSerial))
    {
        return false;
    }

    // Every command signature first, so a failure records nothing.
    std::vector<ID3D12CommandSignature*> signatures(buckets.size(), nullptr);

    for(std::size_t bucket = 0; bucket < buckets.size(); ++bucket)
    {
        if(!buckets[bucket].pipeline || !buckets[bucket].pipeline->IsInitialized() ||
            !(signatures[bucket] = SignatureFor(device, buckets[bucket].pipeline->GetRootSignature(), buckets[bucket].layout,
                input.frameSerial)))
        {
            return false;
        }
    }

    const D3D12_GPU_VIRTUAL_ADDRESS candidateAddress =
        upload.Allocate(candidates.data(), candidates.size() * sizeof(Candidate), 256);

    if(candidateAddress == 0)
    {
        Log::Error("Occlusion culling: candidate upload failed.");
        return false;
    }

    CullConstants constants{};
    constants.viewProjection = input.viewProjection;
    constants.candidateCount = candidateCount;
    constants.frameStamp = m_frameStamp;
    constants.bucketCount = static_cast<std::uint32_t>(buckets.size());
    constants.capacity = m_candidateCapacity;
    constants.hizLevelCount = m_hizLevelCount;
    constants.depthWidth = depth.GetWidth();
    constants.depthHeight = depth.GetHeight();
    constants.commandBufferIndex = m_commands.GetUAVDescriptorIndex();
    constants.countBufferIndex = m_counts.GetUAVDescriptorIndex();
    constants.flagBufferIndex = m_flags.GetUAVDescriptorIndex();
    constants.historyBufferIndex = m_history.GetUAVDescriptorIndex();
    constants.hizBufferIndex = m_hiz.GetUAVDescriptorIndex();
    constants.depthIndex = depth.GetSRVIndex();
    std::memcpy(constants.hizLevels, m_hizLevels, sizeof(m_hizLevels));

    for(std::size_t bucket = 0; bucket < buckets.size(); ++bucket)
    {
        constants.buckets[bucket][0] = buckets[bucket].first;
        constants.buckets[bucket][1] = buckets[bucket].count;
    }

    const auto allocateConstants = [&](std::uint32_t pass, std::uint32_t level)
    {
        constants.cullPass = pass;
        constants.hizLevel = level;
        return upload.Allocate(&constants, sizeof(constants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    };

    const D3D12_GPU_VIRTUAL_ADDRESS firstConstants = allocateConstants(0, 0);
    const D3D12_GPU_VIRTUAL_ADDRESS secondConstants = allocateConstants(1, 0);
    std::vector<D3D12_GPU_VIRTUAL_ADDRESS> levelConstants(m_hizLevelCount, 0);

    for(std::uint32_t level = 1; level < m_hizLevelCount; ++level)
    {
        levelConstants[level] = allocateConstants(1, level);
    }

    if(firstConstants == 0 || secondConstants == 0 ||
        std::any_of(levelConstants.begin() + 1, levelConstants.end(), [](auto address) { return address == 0; }))
    {
        Log::Error("Occlusion culling: constant upload failed.");
        return false;
    }

    MeshCullConstants meshConstants{};
    meshConstants.viewProjection = input.viewProjection;
    meshConstants.previousViewProjection = m_previousHizViewProjection;
    meshConstants.hizIndex = m_hiz.GetUAVDescriptorIndex();
    meshConstants.previousHizIndex = m_previousHiz.GetUAVDescriptorIndex();
    meshConstants.hizLevelCount = m_hizLevelCount;
    meshConstants.hizSize[0] = depth.GetWidth();
    meshConstants.hizSize[1] = depth.GetHeight();
    meshConstants.previousHizValid = m_previousHizValid && input.frameSerial == m_previousHizSerial + 1 ? 1u : 0u;
    std::memcpy(meshConstants.hizLevels, m_hizLevels, sizeof(m_hizLevels));
    D3D12_GPU_VIRTUAL_ADDRESS meshConstantsAddresses[2] = {};

    for(std::uint32_t pass = 0; pass < 2; ++pass)
    {
        meshConstants.secondPass = pass;
        meshConstantsAddresses[pass] = upload.Allocate(&meshConstants, sizeof(meshConstants),
            D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

        if(meshConstantsAddresses[pass] == 0)
        {
            Log::Error("Occlusion culling: constant upload failed.");
            return false;
        }
    }

    const auto bindCompute = [&](const ComputePipeline& pipeline, D3D12_GPU_VIRTUAL_ADDRESS constantAddress)
    {
        pipeline.Bind(commandList);
        commandList->SetComputeRootConstantBufferView(0, constantAddress);
        commandList->SetComputeRootShaderResourceView(1, candidateAddress);
    };

    const auto toUav = [&]()
    {
        m_commands.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m_counts.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m_flags.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m_history.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m_hiz.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m_previousHiz.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    };

    const auto drawPass = [&](std::uint32_t pass)
    {
        m_commands.Transition(commandList, IndirectState);
        m_counts.Transition(commandList, IndirectState);

        for(std::size_t bucket = 0; bucket < buckets.size(); ++bucket)
        {
            buckets[bucket].pipeline->Bind(commandList, buckets[bucket].mirrored);
            commandList->SetGraphicsRootConstantBufferView(input.cameraRootParameter, input.cameraConstants);

            if(buckets[bucket].layout == CommandLayout::Mesh)
            {
                commandList->SetGraphicsRootConstantBufferView(MeshCullRootParameter, meshConstantsAddresses[pass]);
            }

            commandList->ExecuteIndirect(signatures[bucket], buckets[bucket].count, m_commands.GetResource(),
                (std::uint64_t(pass) * m_candidateCapacity + buckets[bucket].first) * CommandStride,
                m_counts.GetResource(), (std::uint64_t(pass) * MaximumBuckets + bucket) * sizeof(std::uint32_t));
        }
    };

    const auto compact = [&](D3D12_GPU_VIRTUAL_ADDRESS constantAddress)
    {
        UavBarrier(commandList, m_flags.GetResource());
        bindCompute(m_compact, constantAddress);
        commandList->Dispatch(static_cast<UINT>(buckets.size()), 1, 1);
        UavBarrier(commandList, m_commands.GetResource());
        UavBarrier(commandList, m_counts.GetResource());
    };

    // 1. First pass: what was visible last frame.
    toUav();
    bindCompute(m_testFirst, firstConstants);
    commandList->Dispatch(DivideUp(candidateCount, TestGroup), 1, 1);
    compact(firstConstants);
    drawPass(0);

    // 2. The depth pyramid from what the first pass drew.
    depth.Transition(commandList, DepthReadState);
    m_hiz.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    bindCompute(m_hizFirst, secondConstants);
    commandList->Dispatch(DivideUp(m_hizLevels[0][1], HiZGroup), DivideUp(m_hizLevels[0][2], HiZGroup), 1);

    for(std::uint32_t level = 1; level < m_hizLevelCount; ++level)
    {
        UavBarrier(commandList, m_hiz.GetResource());
        bindCompute(m_hizDown, levelConstants[level]);
        commandList->Dispatch(DivideUp(m_hizLevels[level][1], HiZGroup), DivideUp(m_hizLevels[level][2], HiZGroup), 1);
    }

    UavBarrier(commandList, m_hiz.GetResource());
    depth.Transition(commandList, D3D12_RESOURCE_STATE_DEPTH_WRITE);

    // 3. Second pass: everything now visible that the first pass did not draw.
    toUav();
    bindCompute(m_testSecond, secondConstants);
    commandList->Dispatch(DivideUp(candidateCount, TestGroup), 1, 1);
    compact(secondConstants);
    drawPass(1);

    // Counters for the statistics, read when this frame slot is recorded next.
    if(input.frameSlot < ReadbackSlots && m_readback[input.frameSlot])
    {
        m_counts.Transition(commandList, D3D12_RESOURCE_STATE_COPY_SOURCE);
        commandList->CopyBufferRegion(m_readback[input.frameSlot].Get(), 0, m_counts.GetResource(), 0,
            sizeof(std::uint32_t) * 2 * MaximumBuckets);
        Statistics& pending = m_pending[input.frameSlot];
        pending = {};
        pending.frameSerial = input.frameSerial;
        pending.candidates = candidateCount;
        pending.buckets = static_cast<std::uint32_t>(buckets.size());
        pending.triangles = input.triangles;
        pending.valid = true;
    }

    std::swap(m_hiz, m_previousHiz);
    m_previousDepthSize[0] = depth.GetWidth();
    m_previousDepthSize[1] = depth.GetHeight();
    m_previousHizViewProjection = input.viewProjection;
    m_previousHizSerial = input.frameSerial;
    m_previousHizValid = true;
    ++m_frameStamp;
    return true;
}
