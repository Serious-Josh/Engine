#include "Renderer/Renderer.h"

#include "Core/Log.h"
#include "Renderer/PostProcess/ColorGrading.h"

#include <cmath>
#include <cstring>
#include <vector>

// Post processing PP2: "Export grading frame" (Renderer.h, ExportGradingFrame; ColorGrading.h for the format).
namespace
{
    float HalfToFloat(std::uint16_t half)
    {
        const std::uint32_t sign = std::uint32_t(half & 0x8000u) << 16;
        const std::uint32_t exponent = (half >> 10) & 0x1Fu;
        const std::uint32_t mantissa = half & 0x3FFu;
        float value;

        if(exponent == 0)
        {
            value = std::ldexp(float(mantissa), -24);
        }
        else if(exponent == 31)
        {
            value = mantissa ? std::nanf("") : INFINITY;
        }
        else
        {
            value = std::ldexp(float(mantissa | 0x400u), int(exponent) - 25);
        }

        return sign ? -value : value;
    }
}

bool Renderer::ExportGradingFrame(const std::filesystem::path& tiffPath, std::string& error)
{
    RenderTarget* target = m_gradingFrameSource;

    if(!target || !target->GetResource())
    {
        error = "no frame has been tone mapped yet";
        return false;
    }

    const DXGI_FORMAT format = target->GetFormat();

    if(format != DXGI_FORMAT_R16G16B16A16_FLOAT && format != DXGI_FORMAT_R32G32B32A32_FLOAT)
    {
        error = "the frame's HDR image has an unexpected format";
        return false;
    }

    if(!WaitForGPU())
    {
        error = "the GPU did not finish";
        return false;
    }

    const auto description = target->GetResource()->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 bytes = 0;
    GetDevice()->GetCopyableFootprints(&description, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = bytes;
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    Microsoft::WRL::ComPtr<ID3D12Resource> staging;

    if(FAILED(GetDevice()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
        IID_PPV_ARGS(&staging))) || !BeginTrackedRecording(0))
    {
        error = "the readback could not be prepared";
        return false;
    }

    ID3D12GraphicsCommandList* commands = m_commandContext.GetCommandList();
    const D3D12_RESOURCE_STATES previous = target->GetState();
    target->Transition(commands, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = target->GetResource();
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = staging.Get();
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint = footprint;
    commands->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    target->Transition(commands, previous);

    if(!EndTrackedRecording() || !ExecuteTrackedRecording(0) || !WaitForGPU())
    {
        error = "the readback did not complete";
        return false;
    }

    void* mapped = nullptr;
    const D3D12_RANGE readRange{0, static_cast<SIZE_T>(bytes)};

    if(FAILED(staging->Map(0, &readRange, &mapped)))
    {
        error = "the readback could not be read";
        return false;
    }

    // The frame as the tone map saw it: times the camera exposure (the last value the meter read back).
    const AutoExposurePass::Readback& exposure = GetExposureReadback();
    const float multiplier = exposure.valid ? exposure.multiplier : 1.0f;
    const std::uint32_t width = footprint.Footprint.Width;
    const std::uint32_t height = footprint.Footprint.Height;
    std::vector<float> rgba(std::size_t(width) * height * 4);

    for(std::uint32_t row = 0; row < height; ++row)
    {
        const std::uint8_t* line = static_cast<const std::uint8_t*>(mapped) + footprint.Offset + std::size_t(row) * footprint.Footprint.RowPitch;

        for(std::uint32_t x = 0; x < width; ++x)
        {
            float* out = &rgba[(std::size_t(row) * width + x) * 4];

            for(int c = 0; c < 4; ++c)
            {
                float value;

                if(format == DXGI_FORMAT_R16G16B16A16_FLOAT)
                {
                    std::uint16_t half;
                    std::memcpy(&half, line + (std::size_t(x) * 4 + c) * 2, 2);
                    value = HalfToFloat(half);
                }
                else
                {
                    std::memcpy(&value, line + (std::size_t(x) * 4 + c) * 4, 4);
                }

                out[c] = c < 3 ? value * multiplier : value;
            }
        }
    }

    staging->Unmap(0, nullptr);
    std::error_code directoryError;
    std::filesystem::create_directories(tiffPath.parent_path(), directoryError);

    if(!ColorGrading::WriteGradingFrame(tiffPath, rgba.data(), width, height, ColorSpace::Working(), error))
    {
        return false;
    }

    Log::Info("Post processing: grading frame written to " + tiffPath.string() + " (Engine log, Rec.2020; identity .cube beside it).");
    return true;
}
