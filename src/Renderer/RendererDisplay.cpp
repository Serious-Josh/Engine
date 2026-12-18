// F-08 HDR display output: the display the window is on, whether HDR output runs, and the switch between SDR and HDR (swap chain
// format and colour space, the display image's format, the UI target, ImGui's pipeline and the tone mapper's mode).
//
// SDR output is exactly the renderer's behaviour before HDR existed: an 8-bit display image, ImGui straight into the 8-bit back
// buffer. HDR output keeps the same encoding (sRGB relative to UI white, extended above 1 for highlights and below 0 outside
// Rec.709) in FP16 images, so every Editor overlay and the UI draw as in SDR, and PresentEncode turns the finished image into
// scRGB for the swap chain.

#include "Renderer.h"

#include "Core/Log.h"
#include "HdrOutputMath.h"
#include "Platform/Windows/WindowsWindow.h"

#include <algorithm>
#include <string>
#include <utility>

namespace
{
    std::string Nits(float value)
    {
        return std::to_string(static_cast<int>(value + 0.5f)) + " nits";
    }
}

void Renderer::SetDisplayOutputRequest(const DisplayOutputRequest& request)
{
    if(request == m_displayOutputRequest)
    {
        return;
    }

    m_displayOutputRequest = request;
    // A new request may succeed where the last one failed.
    m_hdrOutputFailed = false;
}

bool Renderer::EnsureUiComposition()
{
    if(m_uiComposition.GetResource() && m_uiComposition.GetWidth() == m_applicationWidth &&
        m_uiComposition.GetHeight() == m_applicationHeight)
    {
        return true;
    }

    // A window resize: the old target may still be read by frames in flight.
    if(m_uiComposition.GetResource() && !m_commandContext.WaitForGPU())
    {
        m_resizeFailed = true;
        return false;
    }

    m_uiComposition.Shutdown();

    if(!m_uiComposition.Initialize(m_graphicsDevice.GetDevice(), m_applicationWidth, m_applicationHeight,
        DXGI_FORMAT_R16G16B16A16_FLOAT, m_rtvDescriptorHeap, m_resourceDescriptorHeap))
    {
        Log::Error("HDR output: the UI target could not be created at " + std::to_string(m_applicationWidth) + "x" +
            std::to_string(m_applicationHeight) + ".");
        return false;
    }

    return true;
}

bool Renderer::SwitchDisplayOutput(bool hdr)
{
    // Like a resize: nothing in flight reads the images or the swap chain buffers that change.
    if(!m_commandContext.WaitForGPU())
    {
        m_resizeFailed = true;
        Log::Error("HDR output: GPU completion is unconfirmed; rendering stops.");
        return false;
    }

    if(!m_presentEncodePass.Initialize(m_graphicsDevice.GetDevice(), m_shaderLibrary))
    {
        Log::Error("HDR output: the PresentEncode pipeline could not be created.");
        return false;
    }

    // Stage 1: the swap chain. On the Frame Generation present path its thread owns the swap chain: stopped first (it presents
    // what was submitted), started again with composites of the new format.
    const bool presentingFromThread = m_frameGenerationPresentation && m_framePresenter.IsStarted();

    if(presentingFromThread)
    {
        m_framePresenter.Stop();
    }

    const bool swapChainSwitched = m_swapChain.SetHdr(hdr);

    if(presentingFromThread)
    {
        std::string failure;

        if(!m_framePresenter.Start(m_swapChain, m_commandContext.GetFence(), m_applicationWidth, m_applicationHeight,
            m_swapChain.GetFormat(), failure))
        {
            // As after a failed resize: nothing presents.
            Log::Error("HDR output: the Frame Generation present path could not restart: " + failure + ".");
            m_resizeFailed = true;
            return false;
        }
    }
    else
    {
        SyncFrameSlotToSwapChain();
    }

    if(!swapChainSwitched)
    {
        return false;
    }

    // Stage 2: the display image and everything of its format. The images are created again at the current extents; the
    // Frame Generation images and feature follow on their next frame (FrameGenerationImagesNeeded, FrameGenerationCreationNeeded).
    m_hdrOutputActive = hdr;
    const bool hadFinalImage = m_finalSceneColor.GetResource() != nullptr;
    const unsigned int finalWidth = m_finalSceneColor.GetWidth();
    const unsigned int finalHeight = m_finalSceneColor.GetHeight();
    m_finalSceneColor.Shutdown();

    bool created = !hadFinalImage || m_finalSceneColor.Initialize(m_graphicsDevice.GetDevice(), finalWidth, finalHeight,
        GetDisplayImageFormat(), m_rtvDescriptorHeap, m_resourceDescriptorHeap);

    m_frameGenerationOutput.Shutdown();
    m_frameGenerationHudless.Shutdown();
    m_frameGenerationImagesFailed = false;
    m_frameGenerationResetPending = true;

    if(hdr)
    {
        created = created && EnsureUiComposition();
    }
    else
    {
        m_uiComposition.Shutdown();
    }

    // Stage 3: ImGui's pipeline renders into the UI target (HDR) or the back buffer (SDR).
    created = created && m_debugUI.SetRenderTargetFormat(hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM);

    if(!created)
    {
        // Half switched: rendering stops, as after a failed resize.
        Log::Error(std::string("HDR output: the ") + (hdr ? "HDR" : "SDR") + " images could not be created; rendering stops.");
        m_resizeFailed = true;
        return false;
    }

    m_gpuTimestampProfiler.BreakFrameSequence();
    ResetCpuSubmissionCadence();
    Log::Info(std::string("Display output: ") + (hdr ? "HDR (scRGB)" : "SDR") + ".");
    return true;
}

void Renderer::ApplyDisplayOutput()
{
    if(m_resizeFailed || m_applicationWidth == 0 || m_applicationHeight == 0 || !m_windowHandle)
    {
        return;
    }

    // Stage 1: the display. Read again after WM_DISPLAYCHANGE or a resize, when the window moved to another monitor or DXGI's
    // output list went stale (Windows' HDR switch); in Auto brightness the SDR white level is polled every 2 s.
    const unsigned int displayChangeSerial = WindowsWindow::GetDisplayChangeSerial();
    const bool force = std::exchange(m_displayChangePending, false) || displayChangeSerial != m_displayChangeSerial;
    m_displayChangeSerial = displayChangeSerial;
    const DisplayOutputRequest& request = m_displayOutputRequest;
    const double whitePoll = request.hdr && request.autoBrightness ? 2.0 : 0.0;

    if(m_displayInfo.Refresh(m_windowHandle, force, whitePoll))
    {
        m_hdrOutputFailed = false;
    }

    const DisplayDescription& display = m_displayInfo.Get();
    const bool displayHdr = display.valid && display.hdrEnabled;
    const bool wanted = request.hdr && displayHdr && !m_hdrOutputFailed;

    // Stage 2: the switch, between frames.
    if(wanted != m_hdrOutputActive && !SwitchDisplayOutput(wanted) && wanted)
    {
        m_hdrOutputFailed = true;
    }

    if(m_hdrOutputActive && !m_resizeFailed && !EnsureUiComposition())
    {
        // The UI target cannot follow the window: back to SDR.
        m_hdrOutputFailed = true;
        SwitchDisplayOutput(false);
    }

    // Stage 3: brightness (H3) and the status line.
    DisplayOutputStatus status;
    status.displayPeakNits = display.maxLuminanceNits;
    status.displaySdrWhiteNits = display.sdrWhiteNits;

    if(m_hdrOutputActive)
    {
        status.state = DisplayOutputState::HdrActive;
        const HdrOutputMath::Brightness brightness = HdrOutputMath::ResolveBrightness(request.autoBrightness,
            display.maxLuminanceNits, display.sdrWhiteNits, request.peakNits, request.paperWhiteNits);
        status.peakNits = brightness.peakNits;
        status.paperWhiteNits = brightness.paperWhiteNits;
    }
    else if(!request.hdr)
    {
        status.state = DisplayOutputState::Sdr;
    }
    else
    {
        status.state = displayHdr && m_hdrOutputFailed ? DisplayOutputState::Unsupported : DisplayOutputState::DisplayNotHdr;
    }

    m_displayOutputStatus = status;

    ToneMapDisplayOutput toneMapOutput;
    toneMapOutput.hdr = m_hdrOutputActive;
    toneMapOutput.peakNits = status.peakNits;
    // H3: the UI is shown at paper white too, so scene and UI whites match the desktop's.
    toneMapOutput.paperWhiteNits = status.paperWhiteNits;
    toneMapOutput.uiWhiteNits = status.paperWhiteNits;
    m_toneMapPass.SetDisplayOutput(toneMapOutput);

    std::string readout;

    switch(status.state)
    {
    case DisplayOutputState::Sdr:
        readout = "SDR";
        break;
    case DisplayOutputState::HdrActive:
        readout = "HDR active: peak " + Nits(status.peakNits) + ", paper white " + Nits(status.paperWhiteNits) +
            (request.autoBrightness ? " (from the display and Windows)" : " (manual)");
        break;
    case DisplayOutputState::DisplayNotHdr:
        readout = display.valid ? "SDR: this display is not in HDR mode (Windows Settings > Display > Use HDR)" :
            "SDR: no display information";
        break;
    case DisplayOutputState::Unsupported:
        readout = "SDR: HDR output could not start on this display";
        break;
    }

    m_debugUI.SetDisplayOutputReadout(std::move(readout), m_hdrOutputActive);
}

void Renderer::RecordPresentEncode(ID3D12GraphicsCommandList* commandList, RenderTarget& source,
    D3D12_CPU_DESCRIPTOR_HANDLE target, unsigned int width, unsigned int height)
{
    source.Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    ID3D12DescriptorHeap* const heap = m_resourceDescriptorHeap.GetHeap();
    commandList->SetDescriptorHeaps(1, &heap);
    m_presentEncodePass.Execute(commandList, source.GetSRVIndex(), target, m_swapChain.GetFormat(), width, height, true,
        m_displayOutputStatus.paperWhiteNits);
}

void Renderer::RecordUiThroughComposition(ID3D12GraphicsCommandList* commandList, D3D12_CPU_DESCRIPTOR_HANDLE target,
    const float clearColor[4], const std::function<void()>& draw)
{
    // The UI's clear colour is an sRGB colour, which the UI target holds as is (UI-white-relative extended sRGB).
    const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(m_applicationWidth), static_cast<float>(m_applicationHeight),
        0.0f, 1.0f};
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(m_applicationWidth), static_cast<LONG>(m_applicationHeight)};
    m_uiComposition.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const D3D12_CPU_DESCRIPTOR_HANDLE ui = m_uiComposition.GetRTV();
    commandList->RSSetViewports(1, &viewport);
    commandList->RSSetScissorRects(1, &scissor);
    commandList->ClearRenderTargetView(ui, clearColor, 0, nullptr);
    commandList->OMSetRenderTargets(1, &ui, FALSE, nullptr);
    ID3D12DescriptorHeap* const heap = m_resourceDescriptorHeap.GetHeap();
    commandList->SetDescriptorHeaps(1, &heap);
    draw();
    RecordPresentEncode(commandList, m_uiComposition, target, m_applicationWidth, m_applicationHeight);
    // Back to where the caller's own UI drawing left its render target: the target, full window.
    commandList->RSSetViewports(1, &viewport);
    commandList->RSSetScissorRects(1, &scissor);
}
