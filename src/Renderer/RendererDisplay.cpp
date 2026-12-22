// F-08 HDR display output: the display the window is on, whether HDR output runs, and the switch between SDR and HDR (swap chain
// format and color space, the display image's format, the UI target, ImGui's pipeline and the tone mapper's mode).
//
// SDR output is exactly the renderer's behaviour before HDR existed: an 8-bit display image, ImGui straight into the 8-bit back
// buffer. HDR output keeps the same encoding (sRGB relative to UI white, extended above 1 for highlights and below 0 outside
// Rec.709) in FP16 images, so every Editor overlay and the UI draw as in SDR, and PresentEncode turns the finished image into
// scRGB for the swap chain.

#include "Renderer.h"

#include "Core/Log.h"
#include "HdrOutputMath.h"
#include "Platform/Windows/WindowsWindow.h"
#include "UiWideColor.h"

#include "imgui.h"
#include "imgui_impl_dx12.h"

#include <algorithm>
#include <string>
#include <utility>

namespace
{
    std::string Nits(float value)
    {
        return std::to_string(static_cast<int>(value + 0.5f)) + " nits";
    }

    // CS10c follow-up: the swatch pipeline the draw callback uses (the renderer's; null while there is none).
    const UiSwatchPass* g_uiSwatchPass = nullptr;

    // ImGui draw callback (UiWideColor::FillRectangle): the swatch rectangle with its float color, clipped like ImGui's own draws.
    void DrawUiSwatch(const ImDrawList*, const ImDrawCmd* command)
    {
        const ImGui_ImplDX12_RenderState* const renderState = ImGui_ImplDX12_GetRenderState();
        const ImDrawData* const drawData = ImGui::GetDrawData();

        if(!g_uiSwatchPass || !g_uiSwatchPass->IsInitialized() || !renderState || !renderState->CommandList || !drawData ||
            !command->UserCallbackData || command->UserCallbackDataSize != sizeof(UiWideColor::SwatchCommand) ||
            drawData->DisplaySize.x <= 0.0f || drawData->DisplaySize.y <= 0.0f)
        {
            return;
        }

        const auto& swatch = *static_cast<const UiWideColor::SwatchCommand*>(command->UserCallbackData);
        const ImVec2 origin = drawData->DisplayPos;
        const ImVec2 scale = drawData->FramebufferScale;
        const float left = (std::max)(swatch.rectangle[0], command->ClipRect.x);
        const float top = (std::max)(swatch.rectangle[1], command->ClipRect.y);
        const float right = (std::min)(swatch.rectangle[2], command->ClipRect.z);
        const float bottom = (std::min)(swatch.rectangle[3], command->ClipRect.w);

        if(right <= left || bottom <= top)
        {
            return;
        }

        const D3D12_RECT scissor{static_cast<LONG>((left - origin.x) * scale.x), static_cast<LONG>((top - origin.y) * scale.y),
            static_cast<LONG>((right - origin.x) * scale.x), static_cast<LONG>((bottom - origin.y) * scale.y)};
        renderState->CommandList->RSSetScissorRects(1, &scissor);
        // ImGui's viewport covers the display: ImGui coordinates to clip space.
        const auto clipX = [&](float x) { return (x - origin.x) / drawData->DisplaySize.x * 2.0f - 1.0f; };
        const auto clipY = [&](float y) { return 1.0f - (y - origin.y) / drawData->DisplaySize.y * 2.0f; };
        const float rectangle[4] = {clipX(swatch.rectangle[0]), clipY(swatch.rectangle[1]), clipX(swatch.rectangle[2]),
            clipY(swatch.rectangle[3])};
        const DXGI_FORMAT format = UiWideColor::Current().targetFp16 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
        g_uiSwatchPass->Draw(renderState->CommandList, format, rectangle, swatch.color);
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

    if(hdr && !m_frameGenerationHdrPass.Initialize(m_graphicsDevice.GetDevice(), m_shaderLibrary))
    {
        Log::Error("HDR output: the Frame Generation HDR encode pipeline could not be created.");
        return false;
    }

    // CS10c follow-up: the Editor's float color swatches (not fatal: the controls keep their 8-bit sRGB swatch without it).
    if(hdr && !m_packagedRuntime && !m_uiSwatchPass.IsInitialized() &&
        !m_uiSwatchPass.Initialize(m_graphicsDevice.GetDevice(), m_shaderLibrary))
    {
        Log::Warning("HDR output: the color swatch pipeline could not be created; color controls show sRGB swatches.");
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

    ShutdownFrameGenerationImages();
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
    UiWideColor::Current().targetFp16 = created && hdr;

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
    // output list went stale (Windows' HDR switch); while HDR is requested the SDR white level (UI white, and paper white in Auto)
    // is polled every 2 s.
    const unsigned int displayChangeSerial = WindowsWindow::GetDisplayChangeSerial();
    const bool force = std::exchange(m_displayChangePending, false) || displayChangeSerial != m_displayChangeSerial;
    m_displayChangeSerial = displayChangeSerial;
    const DisplayOutputRequest& request = m_displayOutputRequest;
    const double whitePoll = request.hdr ? 2.0 : 0.0;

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
        status.uiWhiteNits = HdrOutputMath::ResolveUiWhiteNits(display.sdrWhiteNits, brightness.paperWhiteNits);
    }
    else if(!request.hdr)
    {
        status.state = DisplayOutputState::Sdr;
    }
    else
    {
        status.state = displayHdr && m_hdrOutputFailed ? DisplayOutputState::Unsupported : DisplayOutputState::DisplayNotHdr;
    }

    const bool brightnessChanged = status.state != m_displayOutputStatus.state ||
        status.peakNits != m_displayOutputStatus.peakNits || status.paperWhiteNits != m_displayOutputStatus.paperWhiteNits ||
        status.uiWhiteNits != m_displayOutputStatus.uiWhiteNits;
    m_displayOutputStatus = status;

    ToneMapDisplayOutput toneMapOutput;
    toneMapOutput.hdr = m_hdrOutputActive;
    toneMapOutput.peakNits = status.peakNits;
    // H3: the scene's white at paper white; the UI (display-image 1.0) at Windows' SDR white, as the desktop.
    toneMapOutput.paperWhiteNits = status.paperWhiteNits;
    toneMapOutput.uiWhiteNits = status.uiWhiteNits;
    // CS11: the gamut HDR colors are compressed into.
    const HdrOutputMath::DisplayGamut gamut = HdrOutputMath::ResolveDisplayGamut(request.gamut, display.primaries,
        display.whitePoint);
    toneMapOutput.gamutCompression = gamut.compress;

    for(int r = 0; r < 3; ++r)
    {
        for(int c = 0; c < 3; ++c)
        {
            toneMapOutput.targetFromRec2020[r][c] = float(gamut.targetFromRec2020[r][c]);
        }
    }

    const bool gamutChanged = gamut.name != m_displayGamutName;
    m_displayGamutName = gamut.name;
    m_toneMapPass.SetDisplayOutput(toneMapOutput);

    // CS10c follow-up: what the color controls' float swatches need this frame.
    UiWideColor::State& wide = UiWideColor::Current();
    g_uiSwatchPass = m_uiSwatchPass.IsInitialized() ? &m_uiSwatchPass : nullptr;
    wide.hdr = m_hdrOutputActive && g_uiSwatchPass;
    wide.draw = DrawUiSwatch;
    wide.uiWhiteNits = status.uiWhiteNits;

    // The name carries the primaries (a reported gamut) or names a fixed one.
    if(wide.gamut.name != gamut.name)
    {
        wide.gamut = gamut;
    }

    std::string readout;

    switch(status.state)
    {
    case DisplayOutputState::Sdr:
        readout = "SDR";
        break;
    case DisplayOutputState::HdrActive:
        readout = "HDR active: peak " + Nits(status.peakNits) + ", paper white " + Nits(status.paperWhiteNits) +
            (request.autoBrightness ? " (from the display and Windows)" : " (manual)") + ", UI white " +
            Nits(status.uiWhiteNits) + ", gamut " + gamut.name;
        break;
    case DisplayOutputState::DisplayNotHdr:
        readout = display.valid ? "SDR: this display is not in HDR mode (Windows Settings > Display > Use HDR)" :
            "SDR: no display information";
        break;
    case DisplayOutputState::Unsupported:
        readout = "SDR: HDR output could not start on this display";
        break;
    }

    if((brightnessChanged || gamutChanged) && status.state == DisplayOutputState::HdrActive)
    {
        Log::Info("Display output: " + readout + ".");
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
        m_displayOutputStatus.uiWhiteNits);
}

void Renderer::RecordUiThroughComposition(ID3D12GraphicsCommandList* commandList, D3D12_CPU_DESCRIPTOR_HANDLE target,
    const float clearColor[4], const std::function<void()>& draw)
{
    // The UI's clear color is an sRGB color, which the UI target holds as is (UI-white-relative extended sRGB).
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
