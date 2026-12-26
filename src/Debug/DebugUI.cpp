#include "DebugUI.h"
#include "Editor/InspectorLayout.h"
#include "Editor/SliderInput.h"
#include "Debug/MemoryProfilerWindow.h"
#include "LightingModeTransitionPresentation.h"

#include "Engine/RenderingConfigurationResolver.h"
#include "Core/Log.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/Sharc/SharcCache.h"
#include "Platform/Windows/WindowsWindow.h"

#include <cmath>
#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx12.h"
#include "ImGuizmo.h"

void DebugUI::RecordCpuFrameTiming(const CpuTiming::FrameSample& sample)
{
    if (!sample.valid)
    {
        return;
    }

    m_cpuFrameSamples[m_nextCpuFrameSample] = sample;

    m_nextCpuFrameSample = (m_nextCpuFrameSample + 1u) % m_cpuFrameSamples.size();
    m_cpuFrameSampleCount = (std::min)(m_cpuFrameSampleCount + 1u, static_cast<unsigned int>(m_cpuFrameSamples.size()));
}

void DebugUI::DrawFramePacingSpikes()
{
    if (!InspectorLayout::CollapsingHeader("Frame Pacing Spikes"))
    {
        return;
    }

    ImGui::TextWrapped(

        "GPU boundary gaps above 10 ms; newest 16. These are not proven GPU idle times or evidence of causation.");

    if (InspectorLayout::Button(m_framePacingViewPaused ? "Resume##FramePacing" : "Pause##FramePacing"))
    {
        m_framePacingViewPaused = !m_framePacingViewPaused;

        if (m_framePacingViewPaused)
        {
            // Freeze only the view; live collection and pending CPU matches continue.
            m_pausedFramePacingEventCount = m_framePacingMonitor.EventCount();

            for (unsigned int i = 0; i < m_pausedFramePacingEventCount; ++i)
            {
                m_pausedFramePacingEvents[i] = m_framePacingMonitor.NewestEvent(i);
            }
        }
    }

    if (m_framePacingViewPaused)
    {

        ImGui::SameLine();

        InspectorLayout::TextUnformatted("View paused; collection continues.");
    }

    const unsigned int eventCount =
        m_framePacingViewPaused ? m_pausedFramePacingEventCount : m_framePacingMonitor.EventCount();

    if (eventCount == 0)
    {
        InspectorLayout::TextUnformatted("No qualifying gaps collected.");
    }

    for (unsigned int i = 0; i < eventCount; ++i)
    {
        const auto& event =

            m_framePacingViewPaused ? m_pausedFramePacingEvents[i] : m_framePacingMonitor.NewestEvent(i);
        const bool hasPrevious = event.previous.state == FramePacingMonitor::RecordState::Available;
        const bool hasCurrent = event.current.state == FramePacingMonitor::RecordState::Available;
        const auto& previous = event.previous.sample;
        const auto& current = event.current.sample;
        ImGui::PushID(&event);
        const bool expanded = InspectorLayout::TreeNode(
            "Event", "GPU gap %.3f ms | frames %llu -> %llu%s", event.gap.milliseconds,
            static_cast<unsigned long long>(event.gap.previousSerial),
            static_cast<unsigned long long>(event.gap.currentSerial), hasPrevious && hasCurrent ? "" : " | incomplete");

        const auto timing = [](const char* label, bool available, double milliseconds)
        {
            if (available)
            {
                InspectorLayout::Text("%s: %.3f ms", label, milliseconds);
            }
            else
            {
                InspectorLayout::Text("%s: unavailable", label);
            }
        };
        timing("Previous Present", hasPrevious && previous.presentationReturned, previous.present);
        timing("Current fence wait", hasCurrent, current.fenceWait);
        timing("Current command recording", hasCurrent, current.recording);
        const auto interval = [](CpuTiming::Clock::time_point begin, CpuTiming::Clock::time_point end)
        { return std::chrono::duration<double, std::milli>(end - begin).count(); };
        timing("Execute start-to-start", hasPrevious && hasCurrent,
               interval(previous.executeStart, current.executeStart));

        if (expanded)
        {
            const auto status = [](const char* label, FramePacingMonitor::RecordState state)
            {
                if (state != FramePacingMonitor::RecordState::Available)
                {
                    InspectorLayout::Text("%s CPU record: %s", label,
                                state == FramePacingMonitor::RecordState::Pending ? "awaiting publication"
                                                                                  : "missing or expired");
                }
            };
            status("Previous", event.previous.state);
            status("Current", event.current.state);

            timing("Previous Execute duration", hasPrevious, previous.execute);
            timing("Current Execute duration", hasCurrent, current.execute);
            timing("Previous frame execution", hasPrevious, previous.frameExecution);
            timing("Current frame execution", hasCurrent, current.frameExecution);
            timing("Previous command recording", hasPrevious, previous.recording);
            timing("Previous fence wait", hasPrevious, previous.fenceWait);
            timing("Current Present", hasCurrent && current.presentationReturned, current.present);
            timing("Previous Present return to current Execute",
                   hasPrevious && hasCurrent && previous.presentationReturned,
                   interval(previous.presentReturn, current.executeStart));
            // Relative CPU anchors preserve ordering without exposing implementation-specific clock epochs.
            timing("Previous Execute after previous frame start", hasPrevious,
                   interval(previous.frameStart, previous.executeStart));
            timing("Previous Present return after previous frame start", hasPrevious && previous.presentationReturned,
                   interval(previous.frameStart, previous.presentReturn));
            timing("Current frame start after previous frame start", hasPrevious && hasCurrent,
                   interval(previous.frameStart, current.frameStart));
            timing("Current Execute after previous frame start", hasPrevious && hasCurrent,
                   interval(previous.frameStart, current.executeStart));

            if (hasCurrent)
            {
                InspectorLayout::Text("Current Begin waited: %s", current.fenceWaited ? "yes" : "no");
            }

            ImGui::TreePop();
        }

        ImGui::PopID();
        ImGui::Separator();
    }
}

void DebugUI::DrawCpuTiming()
{
    if (!InspectorLayout::CollapsingHeader("CPU Timing"))
    {
        return;
    }

    if (m_cpuFrameSampleCount == 0)
    {
        InspectorLayout::TextUnformatted("Waiting for a completed CPU frame.");
        return;
    }

    const unsigned int latestIndex = (m_nextCpuFrameSample + m_cpuFrameSamples.size() - 1u) % m_cpuFrameSamples.size();

    const CpuTiming::FrameSample& latest = m_cpuFrameSamples[latestIndex];

    InspectorLayout::Text("Completed CPU frame %llu | Begin fence wait: %s", static_cast<unsigned long long>(latest.frameSerial),
                latest.fenceWaited ? "entered" : "not needed");
    InspectorLayout::TextUnformatted("Wall-clock durations, including blocking. Latest / last 120 average / maximum.");
    InspectorLayout::TextUnformatted("Begin contains wait + reset; Render contains all renderer stages.");
    InspectorLayout::TextUnformatted("Start interval ends at this frame's entry; execution measures this frame's work.");
    InspectorLayout::TextUnformatted("Execute start-to-start is CPU submission cadence, not GPU start or idle time.");

    struct TimingRow
    {
        const char* label;
        double CpuTiming::FrameSample::* value;
        bool CpuTiming::FrameSample::* valid = nullptr;
    };
    static constexpr TimingRow rows[] = {
        {"Frame start-to-start", &CpuTiming::FrameSample::frameInterval, &CpuTiming::FrameSample::frameIntervalValid},
        {"Frame execution (incl. messages/UI)", &CpuTiming::FrameSample::frameExecution},
        {"NVIDIA Reflex sleep (in frame execution)", &CpuTiming::FrameSample::reflexSleep},
        {"Renderer::Render total", &CpuTiming::FrameSample::render},
        {"CommandContext::Begin total", &CpuTiming::FrameSample::begin},
        {"Begin fence wait only", &CpuTiming::FrameSample::fenceWait},
        {"Begin allocator/list reset", &CpuTiming::FrameSample::commandReset},
        {"Renderer command recording", &CpuTiming::FrameSample::recording},
        {"CommandContext::End", &CpuTiming::FrameSample::end},
        {"CommandContext::Execute (incl. Signal)", &CpuTiming::FrameSample::execute},
        {"Execute start-to-start", &CpuTiming::FrameSample::executeInterval,
         &CpuTiming::FrameSample::executeIntervalValid},
        {"SwapChain::Present (VSync)", &CpuTiming::FrameSample::present}};

    if (ImGui::BeginTable("CPU frame durations", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV))
    {
        for (const char* heading : {"CPU stage", "Latest ms", "Average ms", "Maximum ms"})
        {
            ImGui::TableSetupColumn(heading);
        }
        ImGui::TableHeadersRow();

        for (const TimingRow& row : rows)
        {
            double sum = 0.0;
            double maximum = 0.0;
            unsigned int count = 0;

            for (unsigned int i = 0; i < m_cpuFrameSampleCount; ++i)
            {
                const CpuTiming::FrameSample& sample = m_cpuFrameSamples[i];

                if (row.valid != nullptr && !(sample.*(row.valid)))
                {
                    continue;
                }

                const double value = sample.*(row.value);

                sum += value;
                maximum = (std::max)(maximum, value);
                ++count;
            }

            ImGui::TableNextRow();

            ImGui::TableNextColumn();
            InspectorLayout::TextUnformatted(row.label);
            ImGui::TableNextColumn();

            if (row.valid == nullptr || latest.*(row.valid))
            {
                InspectorLayout::Text("%.3f", latest.*(row.value));
            }
            else
            {
                InspectorLayout::TextUnformatted("--");
            }
            ImGui::TableNextColumn();

            if (count > 0)
            {
                InspectorLayout::Text("%.3f", sum / count);
            }
            else
            {
                InspectorLayout::TextUnformatted("--");
            }
            ImGui::TableNextColumn();

            if (count > 0)
            {
                InspectorLayout::Text("%.3f", maximum);
            }
            else
            {
                InspectorLayout::TextUnformatted("--");
            }
        }

        ImGui::EndTable();
    }
}

void DebugUI::DrawGpuTimingMonitor(const GpuTimestampProfiler::Results& results)
{
    GpuTimingMonitor& monitor = m_gpuTimingMonitor;

    const bool open = InspectorLayout::CollapsingHeader("GPU Timing Monitor");

    if (open)
    {
        if (InspectorLayout::Checkbox("Monitoring enabled", &monitor.enabled))
        {
            // A disabled interval should not leave an old excursion latched.
            monitor.ResetExcursions();
        }

        if (SliderInput::SliderFloat("Spike/drop threshold (ms)", &monitor.threshold, 0.01f, 5.0f, "%.2f"))
        {
            monitor.ResetExcursions();
        }

        if (InspectorLayout::Button(monitor.frozen ? "Unfreeze" : "Freeze"))
        {
            monitor.frozen = !monitor.frozen;
        }

        ImGui::SameLine();

        if (InspectorLayout::Button("Clear history"))
        {
            monitor.Clear();
        }
    }

    if (!open)
    {
        return;
    }

    InspectorLayout::TextUnformatted("Resolved GPU frames; freeze pauses monitor sampling. Times in ms.");

    if (monitor.hasFrame)
    {
        InspectorLayout::Text("Monitor GPU frame: %llu", static_cast<unsigned long long>(monitor.sampledFrame));
    }

    InspectorLayout::TextUnformatted("Recent events (newest first)");

    ImGui::BeginChild("GPU timing events", ImVec2(0.0f, ImGui::GetTextLineHeightWithSpacing() * 6.0f), false,
                      ImGuiWindowFlags_HorizontalScrollbar);

    if (monitor.eventCount == 0)
    {
        InspectorLayout::TextUnformatted("No events (requires 10 previous valid samples).");
    }

    for (unsigned int i = 0; i < monitor.eventCount; ++i)
    {
        const unsigned int eventIndex =

            (monitor.nextEvent + GpuTimingMonitor::EventCapacity - 1u - i) % GpuTimingMonitor::EventCapacity;
        const GpuTimingMonitor::Event& event = monitor.events[eventIndex];

        const bool spike = event.delta > 0.0;

        const ImVec4 eventColor = spike ? ImVec4(1.0f, 0.55f, 0.35f, 1.0f) : ImVec4(0.35f, 0.85f, 1.0f, 1.0f);

        InspectorLayout::TextColored(eventColor, "%s | %s | %.3f -> %.3f | %+.3f ms | frame %llu",
                           GpuTimingRegionNames[event.region], spike ? "Spike" : "Drop", event.baseline, event.current,
                           event.delta, static_cast<unsigned long long>(event.frame));
    }

    ImGui::EndChild();

    struct RegionStatistics
    {
        unsigned int region;
        double average;
        double minimum;
        double maximum;
    };

    std::array<RegionStatistics, GpuTimingMonitor::RegionCount> rows{};

    for (unsigned int region = 0; region < rows.size(); ++region)
    {
        const GpuTimingMonitor::History& history = monitor.histories[region];

        RegionStatistics& row = rows[region];
        row.region = region;

        if (history.count == 0)
        {
            continue;
        }

        row.minimum = history.samples[0];
        row.maximum = history.samples[0];

        for (unsigned int sampleIndex = 0; sampleIndex < history.count; ++sampleIndex)
        {
            const double value = history.samples[sampleIndex];

            row.average += value;
            row.minimum = (std::min)(row.minimum, value);
            row.maximum = (std::max)(row.maximum, value);
        }

        row.average /= history.count;
    }

    std::sort(rows.begin(), rows.end(),
              [](const RegionStatistics& left, const RegionStatistics& right)
              {
                  const double leftRange = left.maximum - left.minimum;
                  const double rightRange = right.maximum - right.minimum;

                  if (leftRange == rightRange)
                  {
                      return left.region < right.region;
                  }

                  return leftRange > rightRange;
              });
    InspectorLayout::TextUnformatted("Last 120 valid samples per region, sorted by range");

    if (ImGui::BeginTable("GPU timing statistics", 6,
                          ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY,
                          ImVec2(0.0f, ImGui::GetTextLineHeightWithSpacing() * 12.0f)))
    {
        ImGui::TableSetupScrollFreeze(0, 1);

        for (const char* heading : {"Region", "Current", "Average", "Min", "Max", "Range"})
        {
            ImGui::TableSetupColumn(heading);
        }

        ImGui::TableHeadersRow();

        for (const RegionStatistics& row : rows)
        {
            const GpuTimingMonitor::History& history = monitor.histories[row.region];
            ImGui::TableNextRow();

            ImGui::TableNextColumn();
            InspectorLayout::TextUnformatted(GpuTimingRegionNames[row.region]);

            ImGui::TableNextColumn();

            if (history.currentValid)
            {
                InspectorLayout::Text("%.3f", history.current);
            }
            else
            {
                InspectorLayout::TextUnformatted("--");
            }

            const double values[] = {row.average, row.minimum, row.maximum, row.maximum - row.minimum};

            for (double value : values)
            {
                ImGui::TableNextColumn();

                if (history.count != 0)
                {
                    InspectorLayout::Text("%.3f", value);
                }
                else
                {
                    InspectorLayout::TextUnformatted("--");
                }
            }
        }

        ImGui::EndTable();
    }
}

static void AllocateImGuiDescriptor(
    ImGui_ImplDX12_InitInfo* info,
    D3D12_CPU_DESCRIPTOR_HANDLE* cpuHandle,
    D3D12_GPU_DESCRIPTOR_HANDLE* gpuHandle)
{
    DescriptorHeap* descriptorHeap = static_cast<DescriptorHeap*>(info->UserData);

    unsigned int index = descriptorHeap->Allocate();

    if (index == UINT_MAX)
    {
        *cpuHandle = {};
        *gpuHandle = {};

        return;
    }

    *cpuHandle = descriptorHeap->GetCPUHandle(index);

    *gpuHandle = descriptorHeap->GetGPUHandle(index);
}

static void FreeImGuiDescriptor(
    ImGui_ImplDX12_InitInfo* info,
    D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle,
    D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle)
{
    DescriptorHeap* descriptorHeap = static_cast<DescriptorHeap*>(info->UserData);

    unsigned int index = descriptorHeap->GetIndex(cpuHandle);

    if (index != UINT_MAX)
    {
        descriptorHeap->Free(index);
    }
}

bool DebugUI::Initialize(
    HWND windowHandle,
    ID3D12Device* device,
    ID3D12CommandQueue* commandQueue,
    DescriptorHeap& descriptorHeap)
{
    m_descriptorHeap = &descriptorHeap;

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();

    ImGui::StyleColorsDark();

    if (!ImGui_ImplWin32_Init(windowHandle))
    {
        ImGui::DestroyContext();

        m_descriptorHeap = nullptr;
        return false;
    }

    m_imguiDevice = device;
    m_imguiCommandQueue = commandQueue;

    if (!InitializeImGuiRenderer(DXGI_FORMAT_R8G8B8A8_UNORM))
    {
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        m_descriptorHeap = nullptr;
        return false;
    }

    m_editorIcons.Initialize(device, descriptorHeap, WindowsWindow::GetExecutableDirectory() / "assets/Editor/Icons");
    return true;
}

bool DebugUI::InitializeImGuiRenderer(DXGI_FORMAT format)
{
    ImGui_ImplDX12_InitInfo initInfo{};

    initInfo.Device = m_imguiDevice;
    initInfo.CommandQueue = m_imguiCommandQueue;
    // FG.3: four, because a DLSS Frame Generation frame renders the UI twice (RenderUiOverGeneratedImage) and the backend
    // takes the next vertex and index buffers on every RenderDrawData; two frames are in flight.
    initInfo.NumFramesInFlight = 4;
    // F-08: R8G8B8A8_UNORM (the back buffer) in SDR; R16G16B16A16_FLOAT (the UI target) while HDR output runs.
    initInfo.RTVFormat = format;

    initInfo.DSVFormat = DXGI_FORMAT_D32_FLOAT;

    initInfo.SrvDescriptorHeap = m_descriptorHeap->GetHeap();

    initInfo.UserData = m_descriptorHeap;

    initInfo.SrvDescriptorAllocFn = AllocateImGuiDescriptor;
    initInfo.SrvDescriptorFreeFn = FreeImGuiDescriptor;

    if (!ImGui_ImplDX12_Init(&initInfo))
    {
        return false;
    }

    m_imguiRenderTargetFormat = format;
    return true;
}

bool DebugUI::SetRenderTargetFormat(DXGI_FORMAT format)
{
    if (!m_descriptorHeap || !m_imguiDevice || format == m_imguiRenderTargetFormat)
    {
        return true;
    }

    // The backend's pipeline is created for one render target format. Its textures (the font atlas) are destroyed with it and
    // uploaded again by the next frame (ImGui's texture system); the renderer waited for the GPU.
    const DXGI_FORMAT previous = m_imguiRenderTargetFormat;
    ImGui_ImplDX12_Shutdown();

    if (InitializeImGuiRenderer(format))
    {
        return true;
    }

    Log::Error("ImGui could not be initialized for the new render target format.");
    return InitializeImGuiRenderer(previous) && false;
}

const char* DebugUI::PrimaryDiShadowBackendName() const
{
    if(m_lightingTransition.active != RendererLightingMode::PathTracedRasterPrimaryReSTIRPT)
    {
        return "Not in use";
    }

    // The ReSTIR DI direct pass is a compute shader with inline RayQuery visibility (its only backend).
    return "Compute (inline RayQuery)";
}

void DebugUI::Shutdown()
{
    m_editorIcons.Shutdown();
    ImGui_ImplDX12_Shutdown();
    ImGui_ImplWin32_Shutdown();

    ImGui::DestroyContext();

    m_descriptorHeap = nullptr;
}

void DebugUI::BeginFrame()
{
    ImGui_ImplDX12_NewFrame();
    ImGui_ImplWin32_NewFrame();
#ifndef NDEBUG
    if(m_inputForTesting)
    {
        m_inputForTesting();
    }
#endif
    ImGui::NewFrame();

    ImGuizmo::BeginFrame();
}

DebugUI::GpuTimingConfiguration DebugUI::CurrentGpuTimingConfiguration() const
{
    GpuTimingConfiguration configuration;
    configuration.epoch = m_visibilityTimingEpoch;
    configuration.lightingMode = static_cast<int>(GetEffectiveRenderingSettings().lightingMode);
    configuration.activeLightingMode = m_lightingTransition.active;
    configuration.renderScale = GetPathTraceRenderScaleIndex();
    configuration.renderWidth = m_gpuTimingRenderWidth;
    configuration.renderHeight = m_gpuTimingRenderHeight;
    configuration.outputWidth = m_gpuTimingOutputWidth;
    configuration.outputHeight = m_gpuTimingOutputHeight;
    configuration.dlssActive = m_gpuTimingDlssActive;
    configuration.dlssInputPreparation = m_dlssInputPreparation;
    configuration.cameraJitter = GetRenderingConfiguration().cameraJitter;
    configuration.settings = GetPathTraceReferenceSettings();
    configuration.pathTraceActive = m_pathTraceActiveLastFrame;
    configuration.secondaryShadowActive = m_secondaryShadowActive;
    configuration.denoiser = GetPathTraceDenoiserMode();
    configuration.denoiserPreparing = !m_pathTraceDenoiserPreparation.empty();
    configuration.temporalHistory = m_pathTraceDenoiserStages.temporalHistory;
    configuration.spatialFilter = m_pathTraceDenoiserStages.spatialFilter;
    configuration.extendedDiffuseHistory = m_pathTraceDenoiserStages.extendedDiffuseHistory;
    configuration.sharc = GetSharcSettings();
    configuration.sharcActive = m_sharcStatus.active;
    return configuration;
}

void DebugUI::UpdateFrameRateMeter()
{
    using Clock = std::chrono::steady_clock;
    constexpr double WindowSeconds = 0.5;
    FrameRateMeter& meter = m_frameRates;
    const Clock::time_point now = Clock::now();

    // Switching the present path drains the GPU and restarts the presenter: a fresh window, in the new mode only.
    if(!meter.started || meter.frameGenerationPresentation != m_frameGenerationPresentation)
    {
        meter = {};
        meter.windowStart = now;
        meter.started = true;
        meter.frameGenerationPresentation = m_frameGenerationPresentation;
        meter.presentsBaseline = m_frameGenerationPresents;
        meter.generatedBaseline = m_frameGenerationGeneratedPresents;
        return;
    }

    // One call per rendered frame: each counts the interval since the previous one.
    ++meter.realFrames;

    if(meter.frameGenerationPresentation)
    {
        // The presenter's counters restart with it (a resize restarts the present path without leaving it).
        if(m_frameGenerationPresents < meter.presentsBaseline || m_frameGenerationGeneratedPresents < meter.generatedBaseline)
        {
            meter.presentsBaseline = 0;
            meter.generatedBaseline = 0;
        }

        meter.presentedFrames += m_frameGenerationPresents - meter.presentsBaseline;
        meter.generatedFrames += m_frameGenerationGeneratedPresents - meter.generatedBaseline;
        meter.presentsBaseline = m_frameGenerationPresents;
        meter.generatedBaseline = m_frameGenerationGeneratedPresents;
    }
    else
    {
        // Ordinary presentation presents each rendered frame once.
        ++meter.presentedFrames;
    }

    const double elapsed = std::chrono::duration<double>(now - meter.windowStart).count();

    if(elapsed < WindowSeconds)
    {
        return;
    }

    meter.valid = true;
    meter.realFps = static_cast<double>(meter.realFrames) / elapsed;
    meter.presentedFps = static_cast<double>(meter.presentedFrames) / elapsed;
    meter.generatedFps = static_cast<double>(meter.generatedFrames) / elapsed;
    meter.windowStart = now;
    meter.realFrames = 0;
    meter.presentedFrames = 0;
    meter.generatedFrames = 0;
}

void DebugUI::DrawFrameRates() const
{
    const FrameRateMeter& rates = m_frameRates;

    if(!rates.valid)
    {
        InspectorLayout::TextUnformatted("Real FPS: -- (measuring)");
        InspectorLayout::TextUnformatted("Presented FPS: -- (measuring)");
        return;
    }

    InspectorLayout::Text("Real FPS: %.1f (%.2f ms per rendered frame)", rates.realFps, 1000.0 / rates.realFps);

    if(ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Frames the renderer rendered, over the last half second.");
    }

    if(!rates.frameGenerationPresentation)
    {
        InspectorLayout::Text("Presented FPS: %.1f (Frame Generation off)", rates.presentedFps);
    }
    else if(rates.generatedFps > 0.0)
    {
        InspectorLayout::Text("Presented FPS: %.1f (%.1f of them generated)", rates.presentedFps, rates.generatedFps);
    }
    else
    {
        InspectorLayout::Text("Presented FPS: %.1f (Frame Generation on, none generated)", rates.presentedFps);
    }

    if(ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Frames handed to the display, over the same half second: real frames plus DLSS Frame Generation's\n"
            "generated frames while it runs. Above the monitor's refresh rate, Windows drops some of them.");
    }
}

void DebugUI::DrawPerformanceWindow(
    const std::vector<std::string>& environmentNames,
    size_t currentEnvironmentIndex,
    const RendererStatistics& statistics)
{
    const GpuTimestampProfiler::Results& gpu = statistics.gpuTimings;

    // Counted whether or not Pass Timings is open, so the readout is current when it opens.
    UpdateFrameRateMeter();

    // D1: a different pass graph starts fresh statistics. Frames up to the newest completed one plus every slot still
    // in flight were recorded before this request reaches the renderer, so they are skipped as well.
    const GpuTimingConfiguration gpuTimingConfiguration = CurrentGpuTimingConfiguration();

    if(!m_gpuTimingConfigurationKnown || !(gpuTimingConfiguration == m_gpuTimingConfiguration))
    {
        m_gpuTimingMonitor.Invalidate(gpu.frameSerial + GpuTimestampProfiler::FrameCount + 1);
        m_referenceRayCounts = {};
        m_gpuTimingConfiguration = gpuTimingConfiguration;
        m_gpuTimingConfigurationKnown = true;
    }

    // Sample completed results independently of timing-window visibility.
    m_gpuTimingMonitor.Update(gpu);

    const auto visibilitySettings = GetPathTraceReferenceSettings();

    if(m_sampledVisibilityEpoch != m_visibilityTimingEpoch ||
        !(visibilitySettings == m_visibilityTimingSettings) ||
        !(GetSharcSettings() == m_visibilityTimingSharc) ||
        GetPathTraceDenoiserMode() != m_visibilityTimingDenoiser ||
        m_pathTraceDenoiserStages.temporalHistory != m_visibilityTimingStages.temporalHistory ||
        m_pathTraceDenoiserStages.spatialFilter != m_visibilityTimingStages.spatialFilter ||
        m_pathTraceDenoiserStages.historyResetRequest != m_visibilityTimingStages.historyResetRequest ||
        m_pathTraceDenoiserStages.extendedDiffuseHistory != m_visibilityTimingStages.extendedDiffuseHistory ||
        m_pathTraceRenderScale != m_visibilityTimingScale ||
        static_cast<int>(GetEffectiveRenderingSettings().lightingMode) != m_visibilityTimingLighting ||
        !m_pathTraceActiveLastFrame)
    {
        m_visibilityTimings.Clear();
        m_sampledVisibilityEpoch = m_visibilityTimingEpoch;
        m_visibilityTimingSettings = visibilitySettings;
        m_visibilityTimingSharc = GetSharcSettings();
        m_visibilityTimingDenoiser = GetPathTraceDenoiserMode();
        m_visibilityTimingStages = m_pathTraceDenoiserStages;
        m_visibilityTimingScale = m_pathTraceRenderScale;
        m_visibilityTimingLighting = static_cast<int>(GetEffectiveRenderingSettings().lightingMode);
        // Completed timestamps lag recording. Discard buffered/reset frames and 60 warm-up frames.
        m_visibilityWarmupUntil = gpu.frameSerial + 62;
    }

    if(gpu.frameSerial > m_visibilityWarmupUntil)
    {
        m_visibilityTimings.Update(gpu);
    }


    if(m_showPassTimings)
    {
        ImGui::SetNextWindowPos(ImVec2(20.0f, 40.0f), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSize(ImVec2(460.0f, 650.0f), ImGuiCond_FirstUseEver);

        if(ImGui::Begin("Pass Timings", &m_showPassTimings))
        {
            DrawFrameRates();

            ImGui::Separator();

            InspectorLayout::Text("Geometry draws: %llu", static_cast<unsigned long long>(statistics.geometryDrawCalls));

            InspectorLayout::Text("Triangles: %llu", static_cast<unsigned long long>(statistics.submittedTriangles));

            if(statistics.geometryTrianglesDrawn != 0 && statistics.renderPixels != 0)
            {
                InspectorLayout::Text("Drawn after culling: %llu (%.1f per pixel)",
                    static_cast<unsigned long long>(statistics.geometryTrianglesDrawn),
                    static_cast<double>(statistics.geometryTrianglesDrawn) / static_cast<double>(statistics.renderPixels));
                InspectorLayout::Text("Geometry overdraw: %.2f",
                    static_cast<double>(statistics.geometryPixelShaderRuns) / static_cast<double>(statistics.renderPixels));
            }

            if(statistics.displacementStatisticsSerial != 0 && statistics.displacementDraws != 0)
            {
                InspectorLayout::Text("Displaced: %u draws, %u patches + %u flat, %llu triangles, %.3f ms",
                    statistics.displacementDraws, statistics.displacementPatches, statistics.displacementFlats,
                    static_cast<unsigned long long>(statistics.displacementTriangles), statistics.displacementMilliseconds);
                InspectorLayout::Text("  of it selection %.3f ms", statistics.displacementSelectionMilliseconds);
                InspectorLayout::Text("Displacement edge %.1f px, geometry range %.1f px%s", statistics.displacementEdgePixels,
                    statistics.displacementRangePixels, statistics.displacementDropped != 0 ? " (buffers growing)" : "");
            }

            InspectorLayout::Text("Render objects: %llu", static_cast<unsigned long long>(statistics.renderObjectCount));

            InspectorLayout::Text("TLAS instances: %llu", static_cast<unsigned long long>(statistics.tlasInstanceCount));

            ImGui::Separator();


            auto drawGpuTiming = [&](const char* name, GpuTimestampProfiler::Region region)
            {
                const unsigned int index = static_cast<unsigned int>(region);

                const uint64_t mask = 1ull << index;

                if ((gpu.validRegions & mask) != 0)
                {
                    InspectorLayout::Text("%s: %.3f ms", name, gpu.milliseconds[index]);
                }
                else
                {
                    InspectorLayout::Text("%s: -- (inactive / unavailable)", name);
                }
            };

            drawGpuTiming("GPU frame", GpuTimestampProfiler::Region::TotalFrame);

            ImGui::SeparatorText("Ray Counts (Reference)");
            if(InspectorLayout::Checkbox("Enable ray counts", &m_referenceRayCountsEnabled)) m_referenceRayCounts = {};
            if(!m_referenceRayCountsEnabled) InspectorLayout::TextUnformatted("Disabled");
            else if(!m_referenceRayCounts.valid)
                InspectorLayout::TextUnformatted(m_referenceRayCounts.pending ? "Pending GPU completion" : "Unavailable (no counted Reference dispatch)");
            else
            {
                const auto& counts = m_referenceRayCounts;
                InspectorLayout::Text("Camera: %llu | Continuation: %llu", (unsigned long long)counts.camera,
                    (unsigned long long)counts.continuation);
                InspectorLayout::Text("Shadow: %llu | Total: %llu", (unsigned long long)counts.shadow,
                    (unsigned long long)(counts.camera + counts.continuation + counts.shadow));
                InspectorLayout::Text("Dispatch: %u x %u | spp: %u | max depth: %u", counts.width, counts.height, counts.spp, counts.depth);
                InspectorLayout::Text("Completed frame: %llu", (unsigned long long)counts.frame);
            }


            if (gpu.interFrameGapValid)
            {
                InspectorLayout::Text("GPU inter-frame gap: %.3f ms", gpu.interFrameGapMilliseconds);
            }
            else
            {
                InspectorLayout::Text("GPU inter-frame gap: -- (%s)",
                            gpu.interFrameGapOutOfOrder ? "timestamp order error" : "unavailable");
            }
            if (gpu.interFrameGapSampleCount > 0)
            {
                InspectorLayout::Text("  Last 120 valid: average %.3f ms | max %.3f ms", gpu.interFrameGapAverage,
                            gpu.interFrameGapMaximum);
            }
            else
            {
                InspectorLayout::TextUnformatted("  Last 120 valid: average -- | max --");
            }
            InspectorLayout::TextUnformatted("  Timestamp boundary interval; not proven GPU idle time.");

            InspectorLayout::TextUnformatted("Geometry / scene");

            drawGpuTiming("  TLAS update", GpuTimestampProfiler::Region::TlasUpdate);

            drawGpuTiming("  Geometry", GpuTimestampProfiler::Region::Geometry);
            drawGpuTiming("  Selection mask", GpuTimestampProfiler::Region::SelectionMask);

            InspectorLayout::TextUnformatted("Shadows");
            drawGpuTiming("  RT shadows", GpuTimestampProfiler::Region::RayTracedShadows);

            drawGpuTiming("  Shadow denoise", GpuTimestampProfiler::Region::ShadowDenoise);

            InspectorLayout::TextUnformatted("Ambient occlusion");
            drawGpuTiming("  Ray-Traced AO", GpuTimestampProfiler::Region::RayTracedAO);
            drawGpuTiming("  AO Temporal", GpuTimestampProfiler::Region::AOTemporal);
            drawGpuTiming("  AO Denoise", GpuTimestampProfiler::Region::AODenoise);

            InspectorLayout::TextUnformatted("Reflections");
            drawGpuTiming("  RT reflections", GpuTimestampProfiler::Region::RayTracedReflections);

            drawGpuTiming("  Reflection limiter", GpuTimestampProfiler::Region::ReflectionContributionLimiter);

            drawGpuTiming("  NRD prepare", GpuTimestampProfiler::Region::NrdPrepare);

            drawGpuTiming("  NRD REBLUR Specular", GpuTimestampProfiler::Region::NrdReblurSpecular);
            drawGpuTiming("  Shadow maps", GpuTimestampProfiler::Region::SunShadowMaps);
            drawGpuTiming("  GI probes", GpuTimestampProfiler::Region::GIProbeVolume);
            drawGpuTiming("  NRD REBLUR GI", GpuTimestampProfiler::Region::RayTracingGIReblur);

            drawGpuTiming("  NRD reflection resolve", GpuTimestampProfiler::Region::NrdResolve);

            InspectorLayout::Text("Primary DI shadows: %s", PrimaryDiShadowBackendName());
            InspectorLayout::Text("Secondary shadows: %s | rolling GPU median (last 30 samples)",
                m_secondaryShadowActive ? "RayQuery (GI.6)" : "TraceRay (Original)");
            if(InspectorLayout::Button("Restart GPU comparison warm-up"))
            {
                m_visibilityTimings.Clear();
                m_visibilityWarmupUntil = gpu.frameSerial + 62;
            }

            const auto drawVisibilityMedian = [this](const char* label, GpuTimestampProfiler::Region region)
            {
                const auto& history = m_visibilityTimings.histories[static_cast<unsigned int>(region)];

                if(history.count >= GpuTimingMonitor::MinimumBaselineSamples && history.currentValid)
                {
                    InspectorLayout::Text("  %s: %.3f ms", label, GpuTimingMonitor::CalculateBaseline(history));
                }
                else
                {
                    InspectorLayout::Text("  %s: -- (warming up / inactive)", label);
                }
            };
            // Path Tracing (hybrid, 2026-12-02): RTXDI direct + bounce kernel + ReSTIR GI + SHARC + DLSS RR. The
            // PathTraceReference region wraps all path-tracing passes in both Path Tracing and the Reference Path
            // Tracer; PathTraceSplitDirect is the RTXDI direct pass.
            drawVisibilityMedian("Total GPU frame", GpuTimestampProfiler::Region::TotalFrame);
            drawVisibilityMedian("Path tracing (all passes)", GpuTimestampProfiler::Region::PathTraceReference);
            drawVisibilityMedian("RTXDI direct", GpuTimestampProfiler::Region::PathTraceSplitDirect);
            drawVisibilityMedian("Bounce kernel", GpuTimestampProfiler::Region::RestirPtInitial);
            drawVisibilityMedian("ReSTIR GI", GpuTimestampProfiler::Region::HybridGi);
            drawVisibilityMedian("SHARC training", GpuTimestampProfiler::Region::RadianceCacheTraining);
            drawVisibilityMedian("DLSS RR", GpuTimestampProfiler::Region::RrEvaluate);

            InspectorLayout::TextUnformatted("Path tracing (this frame)");
            drawGpuTiming("  All path-tracing passes", GpuTimestampProfiler::Region::PathTraceReference);
            drawGpuTiming("    RTXDI direct", GpuTimestampProfiler::Region::PathTraceSplitDirect);
            drawGpuTiming("    Bounce kernel", GpuTimestampProfiler::Region::RestirPtInitial);
            drawGpuTiming("    ReSTIR GI", GpuTimestampProfiler::Region::HybridGi);

            InspectorLayout::TextUnformatted("Global illumination");
            drawGpuTiming("  Ray-Traced GI", GpuTimestampProfiler::Region::RayTracedGI);
            drawGpuTiming("  NRD diffuse resolve", GpuTimestampProfiler::Region::NrdDiffuseResolve);

            drawGpuTiming("  GI spatial denoise", GpuTimestampProfiler::Region::GISpatialDenoise);

            InspectorLayout::TextUnformatted("Deferred lighting / presentation");
            drawGpuTiming("  Deferred lighting", GpuTimestampProfiler::Region::DeferredLighting);

            drawGpuTiming("  Tone map", GpuTimestampProfiler::Region::ToneMap);
            drawGpuTiming("  DebugUI rendering", GpuTimestampProfiler::Region::DebugUI);

            ImGui::Separator();

            InspectorLayout::Text("TLAS update %s", m_tlasUpdated ? "yes" : "no");
            InspectorLayout::Text("TLAS updates: %llu", static_cast<unsigned long long>(m_totalTLASUpdates));

        }

        ImGui::End();
    }

    if (m_showRenderingSettings)
    {
        if (ImGui::Begin("Rendering Settings", &m_showRenderingSettings))
        {
            InspectorLayout::Scope propertyRows;

            DrawCpuTiming();
            DrawFramePacingSpikes();



            DrawGpuTimingMonitor(gpu);

            DrawPathTraceReferenceSettings();

            InspectorLayout::TextUnformatted("Environment");

            const char* currentEnvironmentName = currentEnvironmentIndex < environmentNames.size()
                                                     ? environmentNames[currentEnvironmentIndex].c_str()
                                                     : "Unknown";

            if (m_skyEditedInLevelSky)
            {
                // Physical sky S4: the project scene's sky (its HDRI, intensity and rotation) is edited in Level > Sky.
                InspectorLayout::TextUnformatted("HDRI and sky:");
                ImGui::SameLine();

                if (InspectorLayout::SmallButton("Level > Sky##DebugSky"))
                {
                    m_openSkyWindowRequested = true;
                }
            }
            else if (InspectorLayout::BeginCombo("HDRI", currentEnvironmentName))
            {
                for (size_t i = 0; i < environmentNames.size(); ++i)
                {
                    ImGui::PushID(static_cast<int>(i));
                    const bool selected = i == currentEnvironmentIndex;

                    if (ImGui::Selectable(environmentNames[i].c_str(), selected))
                    {
                        m_requestedEnvironmentIndex = static_cast<int>(i);
                    }

                    if (selected)
                    {
                        ImGui::SetItemDefaultFocus();
                    }
                    ImGui::PopID();
                }

                ImGui::EndCombo();
            }

            ImGui::Separator();

            const char* views[] = {"None",
                                   "Specular tracking distance",
                                   "NRD ViewZ",
                                   "NRD Normal",
                                   "NRD Roughness",
                                   "NRD Motion",
                                   "NRD Spec Radiance",
                                   "NRD Hit Distance",
                                   "NrdResolvedReflection",
                                   "GBuffer Motion",
                                   "Selection Mask (BLACK SCREEN)",
                                   "GI Raw",
                                   "GI Hit Distance",
                                   "GI Denoised",
                                   "AO Raw",
                                   "AO Temporal",
                                   "AO Filtered",
                                   "GBuffer World Normal",
                                   "GBuffer Albedo",
#ifndef NDEBUG
                                   "Shading Normal View Horizon",
#endif
            };
            const RenderingSettings effective = GetEffectiveRenderingSettings();
            RenderingOverrides& overrides = m_renderingOverrides;

            OverrideCheckbox("NRD contribution limiter", effective.legacy.contributionLimiter,
                overrides.contributionLimiter, RenderingOverrideField::contributionLimiter);
            OverrideCheckbox("Enable RTGI", effective.legacy.rtgi, overrides.rtgi, RenderingOverrideField::rtgi);
            OverrideCheckbox("Ray-traced sun shadows (High)", effective.legacy.rayTracedSunShadows,
                overrides.rayTracedSunShadows, RenderingOverrideField::rayTracedSunShadows);
            OverrideSliderFloat("RTGI Contact AO Strength", effective.legacy.rtgiContactAOStrength,
                LegacyRenderingSettings::MinimumContactAOStrength, LegacyRenderingSettings::MaximumContactAOStrength,
                "%.2f", 0, overrides.rtgiContactAOStrength, RenderingOverrideField::rtgiContactAOStrength);
            OverrideSliderFloat("RTGI Contact AO Radius", effective.legacy.rtgiContactAORadius,
                LegacyRenderingSettings::MinimumContactAORadius, LegacyRenderingSettings::MaximumContactAORadius,
                "%.2f", 0, overrides.rtgiContactAORadius, RenderingOverrideField::rtgiContactAORadius);
            // Ray Tracing mode L7: the HDRI study views (19-31) were deleted; the entry after GBuffer Albedo is view 32.
            constexpr int shadingNormalView = static_cast<int>(ToneMapDebugView::ShadingNormalViewHorizon);
            int viewEntry = m_toneMapDebugView == shadingNormalView ? 19 : m_toneMapDebugView;

            if(InspectorLayout::Combo("Diagnostic view", &viewEntry, views, IM_ARRAYSIZE(views)))
            {
                m_toneMapDebugView = viewEntry == 19 ? shadingNormalView : viewEntry;
            }

            // RTXPT D.3B.0: path-trace denoiser views. They need the diagnostic extraction and temporal passes
            // (Renderer flags); otherwise the presentation is unchanged.
            {
                const char* denoiserViews[] = {"Normal", "Temporal (demodulated)", "Spatial (demodulated)",
                    "Spatial - temporal difference", "Estimated uncertainty", "History length", "Raw extraction"};
                const char* signals[] = {"Diffuse lighting", "Specular"};
                using Limits = PathTracingRenderingSettings;
                const PathTracingRenderingSettings& pathTracing = effective.pathTracing;
                const int denoiserView = static_cast<int>(OverrideCombo("PT denoiser view", pathTracing.denoiserView,
                    denoiserViews, IM_ARRAYSIZE(denoiserViews), overrides.denoiserView,
                    RenderingOverrideField::denoiserView));
                OverrideCombo("PT denoiser signal", pathTracing.denoiserSignal, signals, IM_ARRAYSIZE(signals),
                    overrides.denoiserSignal, RenderingOverrideField::denoiserSignal);
                OverrideSliderFloat("PT view exposure (stops)", pathTracing.viewExposureStops,
                    Limits::MinimumViewExposureStops, Limits::MaximumViewExposureStops, "%.1f", 0,
                    overrides.viewExposureStops, RenderingOverrideField::viewExposureStops);
                OverrideSliderFloat("PT difference amplification", pathTracing.differenceAmplification,
                    Limits::MinimumDifferenceAmplification, Limits::MaximumDifferenceAmplification, "%.0f",
                    ImGuiSliderFlags_Logarithmic, overrides.differenceAmplification,
                    RenderingOverrideField::differenceAmplification);
                OverrideSliderFloat("PT uncertainty floor (log10)", pathTracing.uncertaintyFloorLog10,
                    Limits::MinimumUncertaintyFloorLog10, Limits::MaximumUncertaintyFloorLog10, "%.1f", 0,
                    overrides.uncertaintyFloorLog10, RenderingOverrideField::uncertaintyFloorLog10);

                if(denoiserView == 3)
                {
                    ImGui::TextWrapped("Grey: |spatial - temporal| luminance x 2^stops x amplification. What filtering "
                        "changed, not error.");
                }
                else if(denoiserView == 4)
                {
                    ImGui::TextWrapped("sigma / Y of the spatial filter's estimate, log scale: blue = floor, green, red = "
                        "100%. Magenta: history 1 (unknown). Cyan: no estimate. Stripes: history 2-7. Not error.");
                }
                else if(denoiserView == 5)
                {
                    ImGui::TextWrapped("Red: history 1 (new or rejected). Orange to yellow: 2-7. Yellow-green to green: "
                        "8 to 32.");
                }
            }

#ifndef NDEBUG
            InspectorLayout::Checkbox("Shading normal horizon correction", &m_shadingNormalCorrectionEnabled);

            if (GetToneMapDebugView() == ToneMapDebugView::ShadingNormalViewHorizon)
            {
                ImGui::TextWrapped("Magenta: Ng dot V > 0 and Ns dot V <= 0. Black: no crossing. "
                                   "Yellow: invalid input. Ng is the unperturbed interpolated vertex normal.");
            }
#endif

            if (GetToneMapDebugView() == ToneMapDebugView::GBufferWorldNormal)
            {
                InspectorLayout::TextUnformatted("Raw raster world normal: XYZ mapped to RGB; black background, magenta invalid.");
            }
            else if (GetToneMapDebugView() == ToneMapDebugView::GBufferAlbedo)
            {
                InspectorLayout::TextUnformatted("Raster linear albedo encoded to sRGB for display; no lighting or tone mapping.");
            }
            ImGui::Separator();

            if (GetToneMapDebugView() == ToneMapDebugView::SpecularTrackingDistance)
            {
                InspectorLayout::TextUnformatted("Magenta: invalid | Blue: environment miss | Gray: geometry");
            }
            else if (GetToneMapDebugView() == ToneMapDebugView::GBufferMotion)
            {
                InspectorLayout::TextUnformatted("Gray: zero UV motion | R: signed X | G: signed Y (20x)");
            }

            else if (GetToneMapDebugView() == ToneMapDebugView::NrdViewZ)
            {
                InspectorLayout::TextUnformatted("Gray: Z / (Z + 10) | Magenta: beyond NRD range | Red: invalid Z");
            }

            else if (GetToneMapDebugView() == ToneMapDebugView::NrdMotion)
            {
                InspectorLayout::TextUnformatted("Black: exact zero XYZ | RGB: amplified absolute XYZ (100x)");

                InspectorLayout::TextUnformatted("Any nonzero component has at least 25% intensity; camera motion should stay black.");
            }
            else if (GetToneMapDebugView() == ToneMapDebugView::NrdSpecularRadiance)
            {
                InspectorLayout::TextUnformatted("Decoded demodulated radiance with AgX display mapping");
            }
            else if (GetToneMapDebugView() == ToneMapDebugView::NrdRoughness ||
                     GetToneMapDebugView() == ToneMapDebugView::NrdHitDistance)
            {

                InspectorLayout::TextUnformatted("Decoded value: 0 = black | 1 = white");
            }
            else if (GetToneMapDebugView() == ToneMapDebugView::GIRaw)
            {
                InspectorLayout::TextUnformatted("Raw diffuse GI irradiance (noisy) | Black: invalid surface");
            }
            else if (GetToneMapDebugView() == ToneMapDebugView::GIHitDistance)
            {
                InspectorLayout::TextUnformatted("Gray: hit distance | Blue: miss | Magenta: invalid");
            }
            else if (GetToneMapDebugView() == ToneMapDebugView::AORaw)
            {
                InspectorLayout::TextUnformatted("White: unoccluded | Black: occluded | Background: white");
            }
            else if (GetToneMapDebugView() == ToneMapDebugView::AOTemporal)
            {

                InspectorLayout::TextUnformatted("Temporally accumulated ray-traced ambient occlusion.");
            }
            else if (GetToneMapDebugView() == ToneMapDebugView::AOFiltered)
            {
                InspectorLayout::TextUnformatted("Temporally accumulated AO after edge-aware spatial filtering.");
            }
        }

        ImGui::End();
    }

}

void DebugUI::EndFrame(
    ID3D12GraphicsCommandList* commandList,
    bool* textureUploadRequested)
{
    m_editorIcons.Prepare(commandList);
    m_gpuTimingGraph.Draw(m_gpuTimingMonitor);
    MemoryProfilerWindow::Draw();

    ImGui::Render();

    if (textureUploadRequested)
    {
        *textureUploadRequested = false;

        const ImDrawData* drawData = ImGui::GetDrawData();

        if (drawData && drawData->Textures)
        {
            for (const ImTextureData* texture : *drawData->Textures)
            {
                if (texture->Status == ImTextureStatus_WantCreate || texture->Status == ImTextureStatus_WantUpdates)
                {
                    *textureUploadRequested = true; // Request observed, not proof of wait duration.
                }
            }
        }
    }

    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), commandList);
}

void DebugUI::RenderUiOverGeneratedImage(ID3D12GraphicsCommandList* commandList, std::uint64_t sceneTexture,
    std::uint64_t generatedTexture)
{
    ImDrawData* const drawData = ImGui::GetDrawData();

    if(!drawData || !drawData->Valid)
    {
        return;
    }

    // Stage 1: every draw of the scene image draws the generated image instead (user textures only; atlases untouched).
    const auto scene = static_cast<ImTextureID>(sceneTexture);
    const auto generated = static_cast<ImTextureID>(generatedTexture);
    std::vector<ImDrawCmd*> replaced;

    for(ImDrawList* list : drawData->CmdLists)
    {
        for(ImDrawCmd& command : list->CmdBuffer)
        {
            if(command.TexRef._TexData == nullptr && command.TexRef._TexID == scene)
            {
                command.TexRef._TexID = generated;
                replaced.push_back(&command);
            }
        }
    }

    // Stage 2: the second submission of this frame's draw data (the backend's buffers allow four per two frames in flight).
    ImGui_ImplDX12_RenderDrawData(drawData, commandList);

    for(ImDrawCmd* command : replaced)
    {
        command->TexRef._TexID = scene;
    }
}

void DebugUI::SetTLASUpdated(bool updated)
{
    m_tlasUpdated = updated;

    if (updated)
    {
        ++m_totalTLASUpdates;
    }
}

namespace
{
    constexpr std::uint32_t SharcTrainingTiles[] = {5, 8};
    constexpr std::uint32_t SharcNvidiaCapacities[] = {20, 21, 22};
}

RenderingSettings DebugUI::GetEffectiveRenderingSettings() const
{
    return ApplyRenderingOverrides(m_savedRendering, m_renderingOverrides);
}

void DebugUI::OnProjectSettingsSaved(const RenderingSettings& previousSaved, const RenderingSettings& saved)
{
    ClearConflictingOverrides(m_renderingOverrides, previousSaved, saved);
    m_savedRendering = saved;
}

RenderingDiagnostics DebugUI::GetRenderingDiagnostics() const
{
    RenderingDiagnostics diagnostics;
    diagnostics.diagnosticRenderScale = m_pathTraceRenderScale;
    diagnostics.dlssInputPreparation = m_dlssInputPreparation;
    diagnostics.denoiserStages = m_pathTraceDenoiserStages;

    SharcSettings& sharc = diagnostics.sharcTuning;
    sharc.trainingTile = SharcTrainingTiles[m_sharcDensity];
    sharc.freezeTraining = m_sharcFreezeTraining;
    sharc.statistics = m_sharcStatistics;
    sharc.resetRequest = m_sharcResetRequest;
    sharc.nvidiaCacheFeedback = m_sharcNvidiaFeedback;
    sharc.nvidiaCapacityLog2 = SharcNvidiaCapacities[m_sharcNvidiaCapacity];
    diagnostics.forwardMirror = m_forwardMirror;
    diagnostics.forwardDiffuseRay = m_forwardDiffuseRay;
    diagnostics.forwardRefraction = m_forwardRefraction;
    diagnostics.forwardStableCache = m_forwardStableCache;
    diagnostics.forwardSmoothedRefraction = m_forwardSmoothedRefraction;
    diagnostics.forwardSmoothedDiffuse = m_forwardSmoothedDiffuse;
    diagnostics.forwardMirrorCacheLighting = m_forwardMirrorCacheLighting;
    diagnostics.forwardMirrorCacheBounce = m_forwardMirrorCacheBounce;
    diagnostics.forwardThickRefraction = m_forwardThickRefraction;
    diagnostics.forwardFrostedDiffuseRay = m_forwardFrostedDiffuseRay;
    diagnostics.forwardMultipleCopies = m_forwardMultipleCopies;
    diagnostics.forwardMirrorAllTileLights = m_forwardMirrorAllTileLights;
    diagnostics.maskedDistantCutoutOverride = static_cast<std::uint32_t>(m_maskedDistantCutoutOverride);
    diagnostics.meshLevels = m_meshLevels;
    diagnostics.meshLevelColors = m_meshLevelColors;
    diagnostics.triangleDensity = m_triangleDensity;
    // Relative to the conifers' import bias, which lets their shape be 8 pixels off; the triangle size goes with the plain 1 pixel.
    constexpr float NeedleImportBias = 3.0f;
    constexpr int NeedlesByTriangleSize = 3;
    const bool needlesByTriangleSize = m_coniferNeedles == NeedlesByTriangleSize;
    diagnostics.heavyFoliageLevelBias = needlesByTriangleSize ? -NeedleImportBias :
        static_cast<float>(m_coniferNeedles - DefaultConiferNeedles);
    diagnostics.foliageTriangleSize = m_foliageTriangleSize ? 2 : needlesByTriangleSize ? 1 : 0;

    ApplyReferenceOverrides(m_renderingOverrides, diagnostics);

    return diagnostics;
}

RenderingConfiguration DebugUI::GetRenderingConfiguration() const
{
    return ResolveRenderingConfiguration(GetEffectiveRenderingSettings(), GetRenderingDiagnostics());
}

void DebugUI::DrawOverrideMarker(RenderingOverrideField field)
{
    if(!IsOverridden(m_renderingOverrides, field))
    {
        return;
    }

    ImGui::SameLine();
    ImGui::PushID(static_cast<int>(field));

    if(InspectorLayout::SmallButton("Overridden  x"))
    {
        ClearOverride(m_renderingOverrides, field);
    }

    if(ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Session override; not saved. Click to use the project setting.");
    }

    ImGui::PopID();
}

bool DebugUI::OverrideCheckbox(const char* label, bool value, std::optional<bool>& slot, RenderingOverrideField field)
{
    if(InspectorLayout::Checkbox(label, &value))
    {
        slot = value;
    }

    DrawOverrideMarker(field);
    return value;
}

float DebugUI::OverrideSliderFloat(const char* label, float value, float minimum, float maximum, const char* format,
    int flags, std::optional<float>& slot, RenderingOverrideField field)
{
    if(SliderInput::SliderFloat(label, &value, minimum, maximum, format, flags))
    {
        slot = value;
    }

    DrawOverrideMarker(field);
    return value;
}

std::uint32_t DebugUI::OverrideSliderUInt(const char* label, std::uint32_t value, int minimum, int maximum, int flags,
    std::optional<std::uint32_t>& slot, RenderingOverrideField field)
{
    int edited = static_cast<int>(value);

    if(SliderInput::SliderInt(label, &edited, minimum, maximum, "%d", flags))
    {
        value = static_cast<std::uint32_t>((std::max)(edited, minimum));
        slot = value;
    }

    DrawOverrideMarker(field);
    return value;
}

// The combo index is the enum value: every project enum lists its choices in display order.
template<typename Enum>
Enum DebugUI::OverrideCombo(const char* label, Enum value, const char* const* items, int count,
    std::optional<Enum>& slot, RenderingOverrideField field)
{
    int selection = static_cast<int>(value);

    if(InspectorLayout::Combo(label, &selection, items, count))
    {
        value = static_cast<Enum>(selection);
        slot = value;
    }

    DrawOverrideMarker(field);
    return value;
}

void DebugUI::DrawSharcSettings()
{
    InspectorLayout::TextUnformatted("SHARC radiance cache (experimental; tuning is not saved)");
    const bool sharcEnabled = OverrideCheckbox("Enable SHARC", GetEffectiveRenderingSettings().pathTracing.sharc,
        m_renderingOverrides.sharc, RenderingOverrideField::sharc);

    if (!sharcEnabled)
    {
        return;
    }

    const char* densities[] = {"5x5 (1/25)", "8x8 (1/64)"};
    InspectorLayout::Combo("Training density", &m_sharcDensity, densities, IM_ARRAYSIZE(densities));
    // Switching reallocates and clears the cache.
    const char* capacities[] = {"2^20 entries (40 MiB)", "2^21 entries (80 MiB)", "2^22 entries (160 MiB)"};
    InspectorLayout::Combo("Cache size", &m_sharcNvidiaCapacity, capacities, IM_ARRAYSIZE(capacities));
    InspectorLayout::Checkbox("Multi-bounce feedback (off: depth-matched diagnostic)", &m_sharcNvidiaFeedback);

    InspectorLayout::Checkbox("Freeze training", &m_sharcFreezeTraining);
    ImGui::SameLine();

    if (InspectorLayout::Button("Reset cache"))
    {
        ++m_sharcResetRequest;
    }

    InspectorLayout::Checkbox("SHARC statistics", &m_sharcStatistics);

    if (!m_sharcStatus.preparation.empty())
    {
        ImGui::TextWrapped("%s", m_sharcStatus.preparation.c_str());
        return;
    }

    if (!m_sharcStatus.active)
    {
        InspectorLayout::TextDisabled("Inactive: waiting for a scene with ray-traced geometry.");
        return;
    }

    InspectorLayout::Text("Trained frames: %llu%s", static_cast<unsigned long long>(m_sharcStatus.trainedFrames),
                m_sharcFreezeTraining ? " (frozen)" : "");
    InspectorLayout::Text("Cache memory: %.1f MiB", static_cast<double>(m_sharcStatus.cacheBytes) / (1024.0 * 1024.0));

    if (m_sharcStatistics && m_sharcStatus.statisticsValid)
    {
        const double eligible = m_sharcStatus.eligibleQueries > 0 ? m_sharcStatus.eligibleQueries : 1.0;
        InspectorLayout::Text("Lookup hits: %.1f%%, cached paths: %.1f%% of %u eligible",
                    100.0 * m_sharcStatus.lookupHits / eligible, 100.0 * m_sharcStatus.substitutions / eligible,
                    m_sharcStatus.eligibleQueries);
        InspectorLayout::Text("Occupied entries: %u", m_sharcStatus.occupiedEntries);

        const std::uint32_t* words = m_sharcStatus.nvidiaStatistics;
        InspectorLayout::Text("x2 reached %u, admitted %u, cached %u", words[SharcCache::StatisticQueryReached],
                    words[SharcCache::StatisticQueryAdmitted], words[SharcCache::StatisticQueryHit]);
        InspectorLayout::Text("Training paths %u, deposits %u (stopped %u), misses %u", words[SharcCache::StatisticTrainingPaths],
                    words[SharcCache::StatisticDeposits], words[SharcCache::StatisticDepositStops],
                    words[SharcCache::StatisticMisses]);
        InspectorLayout::Text("Max per-entry accumulation %u of 2^32, entries above 2^31: %u, saturated resolves: %u",
                    words[SharcCache::StatisticMaximumAccumulation], words[SharcCache::StatisticHighAccumulation],
                    words[SharcCache::StatisticSaturated]);
    }
}

void DebugUI::SetPathTraceReferenceStatus(
    PathTraceReferenceAvailability availability,
    const std::string& unavailableReason,
    bool activeLastFrame,
    std::uint32_t accumulatedSamples,
    std::uint64_t resourceBytes)
{
    m_pathTraceAvailability = availability;
    m_pathTraceUnavailableReason = unavailableReason;
    m_pathTraceActiveLastFrame = activeLastFrame;
    m_pathTraceAccumulatedSamples = accumulatedSamples;
    m_pathTraceResourceBytes = resourceBytes;
}

void DebugUI::SetLightingModeTransitionStatus(const LightingModeTransitionStatus& status)
{
    m_lightingTransition = status;
}

void DebugUI::DrawLightingModeTransitionIndicator(
    float viewportX,
    float viewportY,
    float viewportWidth,
    float viewportHeight)
{
    constexpr float Margin = 12.0f;
    const bool preparing = IsLightingModePreparing(m_lightingTransition.stage);
    const bool failed = m_lightingTransition.stage == LightingModeTransitionStage::Failed;

    if(!preparing)
    {
        m_lightingPreparationStartTime = -1.0;
    }

    if(!failed)
    {
        // Idle forgets the dismissal; a new attempt may fail again and is then shown again.
        m_dismissedLightingFailure.clear();
    }

    if(viewportWidth <= 0.0f || viewportHeight <= 0.0f)
    {
        return;
    }

    const bool showFailure = failed && GetLightingModeFailureKey(m_lightingTransition) != m_dismissedLightingFailure;

    if(!preparing && !showFailure)
    {
        return;
    }

    ImGui::SetNextWindowPos(ImVec2(viewportX + viewportWidth - Margin, viewportY + viewportHeight - Margin),
        ImGuiCond_Always, ImVec2(1.0f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.9f);
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
        ImGuiWindowFlags_NoMove;

    if(preparing)
    {
        // Elapsed time as this UI observed it, from the first snapshot of this preparation.
        if(m_lightingPreparationStartTime < 0.0 || m_lightingPreparationMode != m_lightingTransition.requested)
        {
            m_lightingPreparationStartTime = ImGui::GetTime();
            m_lightingPreparationMode = m_lightingTransition.requested;
        }

        const int elapsedSeconds = static_cast<int>(ImGui::GetTime() - m_lightingPreparationStartTime);

        // Display only: clicks pass through to the viewport underneath.
        if(ImGui::Begin("##LightingModePreparation", nullptr, flags | ImGuiWindowFlags_NoInputs))
        {
            InspectorLayout::Text("Preparing %s", GetLightingModeDisplayName(m_lightingTransition.requested));
            InspectorLayout::TextDisabled("%s, %d s. Rendering %s.", GetLightingModeStageLabel(m_lightingTransition.stage),
                elapsedSeconds, GetLightingModeDisplayName(m_lightingTransition.active));
            // A negative fraction is ImGui's indeterminate animation: DXC reports no progress.
            ImGui::ProgressBar(-1.0f * static_cast<float>(ImGui::GetTime()), ImVec2(260.0f, 0.0f), "");
        }

        ImGui::End();
        return;
    }

    if(ImGui::Begin("##LightingModeFailure", nullptr, flags))
    {
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 26.0f);
        InspectorLayout::Text("%s could not be activated.", GetLightingModeDisplayName(m_lightingTransition.requested));
        InspectorLayout::TextDisabled("Rendering %s. Saving a fix to the shader retries automatically.",
            GetLightingModeDisplayName(m_lightingTransition.active));
        InspectorLayout::TextUnformatted(SummarizeLightingModeDiagnostic(m_lightingTransition.diagnostic, 3).c_str());
        ImGui::PopTextWrapPos();

        if(InspectorLayout::SmallButton("Dismiss"))
        {
            m_dismissedLightingFailure = GetLightingModeFailureKey(m_lightingTransition);
        }
    }

    ImGui::End();
}

void DebugUI::DrawPathTraceReferenceSettings()
{
    RenderingOverrides& overrides = m_renderingOverrides;
    const RenderingSettings effective = GetEffectiveRenderingSettings();
    const RenderingConfiguration resolved = GetRenderingConfiguration();
    const PathTracingRenderingSettings& pathTracing = effective.pathTracing;

    // PS.2C: the project's saved rendering settings; edits here are session overrides and are never saved.
    InspectorLayout::TextUnformatted("Rendering (project settings; edits are session overrides)");
    const std::size_t overrideCount = CountOverrides(overrides);

    if(overrideCount == 0)
    {
        InspectorLayout::TextDisabled("Showing the project settings; no session overrides.");
    }
    else
    {
        InspectorLayout::Text("%zu session override%s active.", overrideCount, overrideCount == 1 ? "" : "s");
        ImGui::SameLine();

        if(InspectorLayout::SmallButton("Restore project settings"))
        {
            ClearRenderingOverrides();
        }
    }

    const char* modes[] = {"Ray Tracing", "Reference Path Tracer", "Path Tracing"};
    // While the Renderer prepares the requested mode, the selector shows it and accepts no other request.
    const bool preparing = IsLightingModePreparing(m_lightingTransition.stage);
    ImGui::BeginDisabled(preparing);
    const ProjectLightingMode lightingMode = OverrideCombo("Lighting mode", effective.lightingMode, modes,
        IM_ARRAYSIZE(modes), overrides.lightingMode, RenderingOverrideField::lightingMode);
    ImGui::EndDisabled();

    // Final display mapping only, in every lighting mode; switching keeps the HDR image and accumulation.
    const char* toneMappers[] = {"AgX", "GT7"};
    OverrideCombo("Tone mapper", effective.toneMapper, toneMappers, IM_ARRAYSIZE(toneMappers), overrides.toneMapper,
        RenderingOverrideField::toneMapper);
    // p2b: switches live (shaders and pipelines rebuilt, lighting restarts); the project's saved setting is unchanged.
    const char* workingColorSpaces[] = {"Linear Rec.709 (sRGB)", "Linear Rec.2020"};
    OverrideCombo("Working color space", effective.workingColorSpace, workingColorSpaces, IM_ARRAYSIZE(workingColorSpaces),
        overrides.workingColorSpace, RenderingOverrideField::workingColorSpace);

    if(!m_workingColorSpaceStatus.empty())
    {
        InspectorLayout::TextDisabled("%s", m_workingColorSpaceStatus.c_str());
    }

    const bool transitionFailed = m_lightingTransition.stage == LightingModeTransitionStage::Failed &&
        m_lightingTransition.requested == GetLightingMode();

    if(preparing)
    {
        InspectorLayout::TextDisabled("Preparing %s (%s); %s keeps rendering.",
            GetLightingModeDisplayName(m_lightingTransition.requested),
            GetLightingModeStageLabel(m_lightingTransition.stage),
            GetLightingModeDisplayName(m_lightingTransition.active));
    }
    else if(transitionFailed)
    {
        ImGui::TextWrapped("Unavailable, rendering %s: %s", GetLightingModeDisplayName(m_lightingTransition.active),
            SummarizeLightingModeDiagnostic(m_lightingTransition.diagnostic, 3).c_str());
    }

    if(lightingMode == ProjectLightingMode::Legacy)
    {
        ImGui::Separator();
        return;
    }

    const bool isPathTracing = lightingMode == ProjectLightingMode::PathTracing;
    const bool reference = lightingMode == ProjectLightingMode::ReferencePathTracer;

    // Path Tracing's bounce-kernel settings (one estimator since 2026-12-02: the hybrid; plain ReSTIR PT's reuse toggles were
    // retired with it).
    if(isPathTracing)
    {
        ImGui::Indent();
        // P-03: path-traced glass samples its reflection at least a quarter of the time (sharper reflections in motion).
        InspectorLayout::Checkbox("Path-traced glass: reflection floor", &m_restirPtGlassReflectionFloor);
        if(ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("On: the reflection on path-traced glass is traced at least 1 frame in 4 (less smear).\n"
                "Off: chosen by Fresnel only (about 1 frame in 25 on clear glass).");
        }
        // M5.6 O0: range-aware light candidates from the shared ReGIR cells (more than 64 local lights).
        InspectorLayout::Checkbox("ReGIR light candidates", &m_restirPtRegir);
        // M5.6 O0.1: ReSTIR PT's ReGIR grid (16 cells: 64 m across at 4 m cells; 32: 128 m).
        InspectorLayout::Checkbox("ReGIR 32-cell grid", &m_restirPtRegirWindow32);
        // M5.6 flashing fix: slots per ReGIR cell (more slots: less cell-wide frame-to-frame fluctuation; build cost grows
        // linearly). 64 is the pre-fix value.
        SliderInput::SliderInt("ReGIR slots per cell", &m_restirPtRegirSlots, 16, 1024);
        InspectorLayout::Checkbox("ReGIR spot-cone bound", &m_restirPtRegirCone);
        InspectorLayout::Checkbox("ReGIR direct fetch", &m_restirPtRegirDirect);
        // Point-light noise fix #1: slots drawn exactly in proportion to the cell target (off: 4-candidate RIS).
        InspectorLayout::Checkbox("ReGIR exact slot proposal", &m_restirPtRegirExact);
        // Point-light noise fix #2: spot lights' cell target from their mean cone factor over the cell, not the bound.
        InspectorLayout::Checkbox("ReGIR representative spot target", &m_restirPtRegirSpotTarget);

        // ReGIR architecture investigation: per-receiver light-grid list proposals.
        if(m_restirPtRegirListAvailable)
        {
            // Off: the three-fix ReGIR baseline; on: adaptive x1 + uniform-list hybrid.
            InspectorLayout::Checkbox("Adaptive light-list sampling (off = ReGIR baseline)", &m_restirPtRegirList);
        }
        else
        {
            InspectorLayout::TextDisabled("Adaptive light-list sampling: compiled out (ENGINE_RESTIR_PT_LIST_PROTOTYPE=0)");
        }

        // The SHARC radiance cache at x3 (off: conventional depth-limited paths). Switching on starts from an empty cache
        // (about 100 frames to converge).
        if(m_restirPtSharcAvailable)
        {
            InspectorLayout::Checkbox("SHARC radiance cache at x3", &m_restirPtSharc);
        }
        else
        {
            InspectorLayout::TextDisabled("SHARC radiance cache: unavailable (NVIDIA SHARC is not usable here)");
        }

        // Window noise (2026-12-08): what the bounce kernel does about rare bright paths.
        InspectorLayout::Checkbox("Sample glowing signs behind glass", &m_pathStability.chainMeshLights);
        if(ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("On: surfaces seen through glass or in a mirror are lit by emissive meshes with light sampling.\n"
                "Off: only bounces that happen to hit them (rooms behind windows flash).");
        }
        SliderInput::SliderFloat("Path regularization (least bounce roughness)", &m_pathStability.roughnessFloor, 0.0f, 1.0f, "%.2f");
        SliderInput::SliderFloat("Bounce brightness limit (EV 10 units, 0 = off)", &m_pathStability.indirectLimit, 0.0f, 2.0f, "%.3f");

        // ReSTIR GI outlier (boiling) filter by camera distance (2026-12-06): lower strength nearby keeps bright bounce light
        // from nearby lit surfaces; the far strength keeps the distant-tower noise fix. Off: the fixed 0.5 everywhere.
        GiBoilingDistanceSettings& boiling = m_giBoilingDistance;
        InspectorLayout::Checkbox("GI outlier filter by distance", &boiling.enabled);
        if(ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("On: the GI boiling filter's strength rises from Near to Far between the Start and End\n"
                "camera distances (lower strength drops fewer bright GI samples).\n"
                "Off: the fixed strength 0.5 everywhere (ENGINE_GI_BOILING_BY_DISTANCE=0 starts it off).");
        }
        ImGui::BeginDisabled(!boiling.enabled);
        SliderInput::SliderFloat("GI filter strength near", &boiling.nearStrength, 0.01f, 1.0f, "%.2f");
        SliderInput::SliderFloat("GI filter strength far", &boiling.farStrength, 0.01f, 1.0f, "%.2f");
        SliderInput::SliderFloat("GI filter start distance (m)", &boiling.startDistance, 0.0f, 200.0f, "%.1f");
        SliderInput::SliderFloat("GI filter end distance (m)", &boiling.endDistance, 0.0f, 200.0f, "%.1f");
        boiling.endDistance = (std::max)(boiling.endDistance, boiling.startDistance);
        ImGui::EndDisabled();

        // SHARC training's per-deposit luminance cap (on: today's behaviour; off: the cache trains unclamped).
        InspectorLayout::Checkbox("SHARC training clamp", &m_sharcTrainingClamp);
        if(ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("On: each SHARC training deposit is capped (0.1 luminance at Reference Exposure EV 10, scaled to the"
                " scene's Reference Exposure; ENGINE_SHARC_DEPOSIT_LIMIT).\n"
                "Off: the radiance cache trains unclamped (brighter bounce light, more risk of cache flicker).");
        }
        ImGui::Unindent();
    }

    const char* visibilityModes[] = {"TraceRay (Original)", "RayQuery (GI.6)"};
    InspectorLayout::Text("Active primary DI shadows: %s", PrimaryDiShadowBackendName());
    InspectorLayout::Text("Active secondary shadows: %s", visibilityModes[m_secondaryShadowActive ? 1 : 0]);

    if(!m_secondaryShadowReady)
    {
        InspectorLayout::TextDisabled("GI.6 unavailable or pipelines still preparing; original retained.");
    }

    // The mode's own quality: Path Tracing's settings, or Reference's fixed quality with Debug-only Reference
    // overrides. Ranges match IsValidPathTraceReferenceSettings; every change restarts accumulation.
    using Limits = PathTracingRenderingSettings;
    const PathTraceReferenceSettings& quality = resolved.pathTrace;

    if(reference)
    {
        InspectorLayout::TextDisabled("Reference uses fixed quality; changes are Debug-only overrides.");
        OverrideSliderUInt("PT samples per frame", quality.samplesPerFrame, 1, static_cast<int>(Limits::MaximumSamplesPerFrame),
            0, overrides.referenceSamplesPerFrame, RenderingOverrideField::referenceSamplesPerFrame);
        OverrideSliderUInt("PT max path depth", quality.maxPathDepth, 1, static_cast<int>(Limits::MaximumPathDepth), 0,
            overrides.referenceMaxPathDepth, RenderingOverrideField::referenceMaxPathDepth);
        OverrideSliderUInt("PT roulette from depth", quality.russianRouletteDepth, 1,
            static_cast<int>(Limits::MaximumRouletteDepth), 0, overrides.referenceRouletteFromDepth,
            RenderingOverrideField::referenceRouletteFromDepth);
        OverrideSliderUInt("PT sample target", quality.maxAccumulatedSamples, 1, 1 << 16, ImGuiSliderFlags_Logarithmic,
            overrides.referenceSampleTarget, RenderingOverrideField::referenceSampleTarget);
    }
    else
    {
        OverrideSliderUInt("PT samples per frame", quality.samplesPerFrame, 1, static_cast<int>(Limits::MaximumSamplesPerFrame),
            0, overrides.samplesPerFrame, RenderingOverrideField::samplesPerFrame);
        OverrideSliderUInt("PT max path depth", quality.maxPathDepth, 1, static_cast<int>(Limits::MaximumPathDepth), 0,
            overrides.maxPathDepth, RenderingOverrideField::maxPathDepth);
        OverrideSliderUInt("PT roulette from depth", quality.russianRouletteDepth, 1,
            static_cast<int>(Limits::MaximumRouletteDepth), 0, overrides.rouletteFromDepth,
            RenderingOverrideField::rouletteFromDepth);
        OverrideSliderUInt("PT sample target", quality.maxAccumulatedSamples, 1, 1 << 16, ImGuiSliderFlags_Logarithmic,
            overrides.sampleTarget, RenderingOverrideField::sampleTarget);
    }

    // PSR: primary surface replacement through pure-delta mirrors for Ray Reconstruction's guides, single-bounce (A -> B)
    // or two-bounce (A -> B -> D).
    const char* psrModes[] = {"Off", "Single-bounce", "Two-bounce"};
    const ProjectPsrMode psrMode = OverrideCombo("PT PSR mode", pathTracing.psrMode, psrModes, IM_ARRAYSIZE(psrModes),
        overrides.psrMode, RenderingOverrideField::psrMode);

    InspectorLayout::Text("Active PSR: %s", psrModes[m_psrActiveMode >= 2u ? 2 : m_psrActiveMode]);
    if(psrMode != ProjectPsrMode::Off)
    {
        if(psrMode == ProjectPsrMode::TwoBounce && pathTracing.maxPathDepth < 3)
        {
            ImGui::TextWrapped("Two-bounce needs PT max path depth 3 or more; replacing single-bounce.");
        }

        if(!m_psrLightingRequested)
        {
            // M5.5: ReSTIR PT Enhanced applies PSR as RR guides only (its lighting is unchanged).
            ImGui::TextWrapped("Inactive: select the Path Tracing lighting mode (ReSTIR DI, or ReSTIR PT Enhanced with "
                "Ray Reconstruction for guide-only PSR).");
        }
        else if(!m_psrLightingUnavailable.empty())
        {
            ImGui::TextWrapped("PSR status: %s.", m_psrLightingUnavailable.c_str());
        }
        else
        {
            InspectorLayout::TextDisabled("Active: reflected surfaces are lit.");
        }
    }

    ImGui::SeparatorText("DLSS Super Resolution");
    const bool dlssEnabled = OverrideCheckbox("Enable DLSS Super Resolution", pathTracing.dlss, overrides.dlss,
        RenderingOverrideField::dlss);
    const char* dlssQualities[] = {"Quality", "Balanced", "Performance"};
    ImGui::BeginDisabled(!dlssEnabled);
    OverrideCombo("DLSS quality", pathTracing.dlssQuality, dlssQualities, IM_ARRAYSIZE(dlssQualities),
        overrides.dlssQuality, RenderingOverrideField::dlssQuality);
    ImGui::EndDisabled();
    ImGui::TextWrapped("%s", m_dlssState.c_str());
    ImGui::TextWrapped("%s", m_dlssDetail.c_str());

    if(dlssEnabled && !IsDlssConfigurationEligible())
    {
        ImGui::TextWrapped("Requires an active Ray Tracing or Path Tracing mode (Path Tracing: a ready denoiser).");
    }

    if(dlssEnabled && m_dlssCanRetry && InspectorLayout::Button("Retry DLSS"))
    {
        m_dlssRetry = true;
    }

    // Foliage far-cutoff fix (2026-12-06): compare the masked alpha test far away (Triangle.hlsl MaskedFarCutoff).
    const char* distantCutouts[] = {"Per material", "All dithered", "All dithered late", "All fixed"};
    InspectorLayout::Combo("Masked distant cutout", &m_maskedDistantCutoutOverride, distantCutouts, IM_ARRAYSIZE(distantCutouts));

    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Masked materials far away, on DLSS frames. Per material (default): each material's \"Distant cutout\"\n"
            "(foliage Fixed, the chain-link fence Dithered). Dithered: the cutoff turns to per-pixel noise from 4 texels per\n"
            "pixel; Dithered late: from 16; Fixed: the plain cutoff at every distance. Session only.");
    }

    InspectorLayout::Checkbox("Levels of detail", &m_meshLevels);

    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Off draws every object at full detail, at every distance. Session only.");
    }

    InspectorLayout::Checkbox("Color levels of detail", &m_meshLevelColors);

    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Tints every object by the level of detail it is drawn at, in every lighting mode: full detail untinted, then green, blue, yellow,\n"
            "orange, red, magenta, cyan. Session only.");
    }

    const char* needleSettings[] = {"A: most detail", "B: simpler 2x sooner", "C: simpler 4x sooner (default)", "D: triangle size"};
    InspectorLayout::Combo("Conifer needles", &m_coniferNeedles, needleSettings, IM_ARRAYSIZE(needleSettings));

    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Foliage_DenseForest: how near the conifers' needles switch to simpler levels of detail. Applies to foliage meshes\n"
            "of 200,000 triangles or more. Triangle size: simpler once their triangles average under a pixel. Session only.");
    }

    InspectorLayout::Checkbox("Triangle size, all foliage", &m_foliageTriangleSize);

    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("All foliage gets simpler once its triangles average under a pixel, on top of the usual 1 pixel shape limit.\n"
            "Session only.");
    }

    InspectorLayout::Checkbox("Triangle density", &m_triangleDensity);

    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("How many triangles are seen per pixel: blue few, then green, yellow and red (one per 2 pixels), white one per\n"
            "pixel. Also counts the geometry pass's triangles and overdraw (under Triangles). Session only.");
    }

    // R-45: Path Tracing's only denoiser. Its quality is the DLSS control above: off renders DLAA (native), on renders the
    // preset. Requested and effective state come from the renderer; without it Path Tracing is unavailable.
    ImGui::SeparatorText("DLSS Ray Reconstruction");
    ImGui::TextWrapped("Path Tracing's denoiser (it replaces Super Resolution); quality: %s. Without it Path Tracing is "
        "unavailable and Ray Tracing renders.", dlssEnabled ? "the DLSS preset above" : "DLAA (native; enable DLSS above for a preset)");

    ImGui::TextWrapped("%s", m_rayReconstructionState.c_str());

    if(m_rayReconstructionCanRetry && InspectorLayout::Button("Retry Ray Reconstruction"))
    {
        m_dlssRetry = true;
    }

    if(InspectorLayout::TreeNode("Ray Reconstruction details"))
    {
        ImGui::TextWrapped("%s", m_rayReconstructionDetail.c_str());
        ImGui::TreePop();
    }

    // FG.1: capability only; the Frame Generation toggle arrives with FG.3.
    ImGui::TextWrapped("Frame Generation (2x): %s", m_frameGenerationState.c_str());

    if(InspectorLayout::TreeNode("Frame Generation details"))
    {
        ImGui::TextWrapped("%s", m_frameGenerationDetail.c_str());
        ImGui::TreePop();
    }

    if(InspectorLayout::TreeNode("Advanced upscaling diagnostics"))
    {
        const char* diagnosticScales[] = {"Native", "75% bilinear", "75% DLSS"};
        ImGui::BeginDisabled(dlssEnabled);
        InspectorLayout::Combo("Diagnostic render scale", &m_pathTraceRenderScale, diagnosticScales, IM_ARRAYSIZE(diagnosticScales));
        ImGui::EndDisabled();
        InspectorLayout::Checkbox("DLSS input preparation only", &m_dlssInputPreparation);

        if(!dlssEnabled && m_dlssCanRetry && InspectorLayout::Button("Retry diagnostic upscaling"))
        {
            m_dlssRetry = true;
        }

        ImGui::TreePop();
    }

    // SHARC.4E.1 / 5B: the denoiser and SHARC serve Path Tracing.
    if (isPathTracing)
    {
        // UPSCALING.2B (experimental, off by default): diagnostics for future temporal upscaling.
        OverrideCheckbox("PT camera jitter (experimental)", pathTracing.cameraJitter, overrides.cameraJitter,
            RenderingOverrideField::cameraJitter);

        if (m_pathTraceCameraJitterActive)
        {
            InspectorLayout::Text("Jitter phase %u/%u: (%+.3f, %+.3f) px", m_pathTraceCameraJitterPhase,
                        m_pathTraceCameraJitterPhaseCount, m_pathTraceCameraJitterX, m_pathTraceCameraJitterY);
        }

        // R-45: Path Tracing is denoised by DLSS Ray Reconstruction only (above); there is no denoiser to choose.
        if (!m_pathTraceDenoiserPreparation.empty())
        {
            ImGui::TextWrapped("%s", m_pathTraceDenoiserPreparation.c_str());
        }

        DrawSharcSettings();

        // Glass feature switches (live, not saved; for isolating glass noise).
        ImGui::SeparatorText("Transparency");
        OverrideCheckbox("Path-traced transparency (P-03)", GetEffectiveRenderingSettings().pathTracing.pathTracedTransparency,
            m_renderingOverrides.pathTracedTransparency, RenderingOverrideField::pathTracedTransparency);
        InspectorLayout::Checkbox("Glass mirror ray", &m_forwardMirror);
        ImGui::SameLine();
        InspectorLayout::Checkbox("Glass diffuse ray", &m_forwardDiffuseRay);
        ImGui::SameLine();
        InspectorLayout::Checkbox("Glass refraction", &m_forwardRefraction);
        InspectorLayout::Checkbox("Glass: stable cache read", &m_forwardStableCache);

        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Glass reflections and the glass diffuse ray read a slow running mean of the radiance cache (32 frames)\n"
                "instead of its fast resolved value, which flickers as blobs because nothing denoises the glass layer.");
        }

        InspectorLayout::Checkbox("Glass refraction: all thick glass", &m_forwardThickRefraction);

        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Every thick glass object (bottles, jars) refracts the screen behind it, not only materials with\n"
                "\"Screen refraction\" on. Off (default): they blend over the denoised frame like thin glass; the refraction\n"
                "copy is taken before denoising, so it speckles.");
        }

        InspectorLayout::Checkbox("Glass diffuse ray: frosted glass", &m_forwardFrostedDiffuseRay);

        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Frosted and translucent glass (doors, lamp lenses) trace the glass diffuse ray too. Off (default):\n"
                "they take the environment's light instead (the ray sparkled on them).");
        }

        InspectorLayout::Checkbox("Glass refraction: up to 4 copies", &m_forwardMultipleCopies);

        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Refracting glass may take up to 4 copies of the screen a frame, so frosted glass shows other glass drawn\n"
                "between it and the first copy. Off (default, Josh 2026-12-06): one copy, as Unreal and Unity HDRP take; glass drawn\n"
                "after it is missing behind refracting glass (about 0.3 ms less on NeonCity).");
        }

        InspectorLayout::Checkbox("Glass mirror: all tile Lights", &m_forwardMirrorAllTileLights);

        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Glass reflection hits are lit by every Light of their screen tile. Off (default, Josh 2026-12-06): only\n"
                "the tile's strongest few Lights (the list is ordered by an importance estimate), so dim far Lights drop out of\n"
                "reflections.");
        }

        InspectorLayout::Checkbox("Glass refraction: smoothed background", &m_forwardSmoothedRefraction);

        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Thick and frosted glass refract a running mean of the scene behind them (reprojected, 16 frames) instead\n"
                "of the path tracer's raw one-sample image. Only refraction reads it; the frame Ray Reconstruction denoises\n"
                "stays raw. On (default, Josh 2026-12-08): it removes most of the frosted door's flicker in motion (-89%,\n"
                "about 0.19 ms). Off: the raw image.");
        }

        InspectorLayout::Checkbox("Glass diffuse: smoothed", &m_forwardSmoothedDiffuse);

        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("The glass diffuse ray's light is a running mean per pixel over up to 12 frames (it follows camera and\n"
                "object motion and restarts where the glass at a pixel changes). Off: one ray's light per frame.");
        }

        InspectorLayout::Checkbox("Glass mirror: cache lighting", &m_forwardMirrorCacheLighting);

        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("What the glass mirror ray hits is lit from the radiance cache (stable read), like the diffuse ray's\n"
                "hits, instead of the nearby Lights' list (unshadowed) plus a bounce, which switches to the cache from pixel to\n"
                "pixel where the hit is hidden on screen. Noisier than the default (Josh 20:21Z).");
        }

        InspectorLayout::Checkbox("Glass mirror: cache bounce (old)", &m_forwardMirrorCacheBounce);

        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("The old mirror hit lighting: the nearby Lights plus a bounce ray read from the radiance cache, and the\n"
                "cache where the hit is hidden on screen. Off (default): the Lights and sun with an environment fill, no cache\n"
                "(calmer and about 2 ms cheaper in NeonCity; a little darker).");
        }
    }

    if (preparing || transitionFailed)
    {
        // Explained above, next to the selector.
    }
    else if (isPathTracing && m_pathTracingAvailability.availability == PathTraceRasterPrimaryAvailability::Unavailable)
    {
        ImGui::TextWrapped("Path Tracing is unavailable, rendering Ray Tracing: %s", m_pathTracingAvailability.reason.c_str());
    }
    else if (!isPathTracing && m_pathTraceAvailability == PathTraceReferenceAvailability::Unavailable)
    {
        ImGui::TextWrapped("Unavailable, rendering Legacy: %s", m_pathTraceUnavailableReason.c_str());
    }
    else if (m_pathTraceActiveLastFrame)
    {
        InspectorLayout::Text("Accumulated %u / %u samples per pixel", m_pathTraceAccumulatedSamples,
                    quality.maxAccumulatedSamples);
        InspectorLayout::Text("Accumulation memory: %.2f MiB",
                    static_cast<double>(m_pathTraceResourceBytes) / (1024.0 * 1024.0));
    }
    else
    {
        InspectorLayout::TextUnformatted("Waiting for a scene with ray-traced geometry.");
    }

    ImGui::Separator();
}

void DebugUI::DrawMenu()
{
    if(ImGui::MenuItem("Pass Timings", nullptr, &m_showPassTimings) && m_showPassTimings)
    {
        ImGui::SetWindowFocus("Pass Timings");
    }


    ImGui::MenuItem("Rendering Settings", nullptr, &m_showRenderingSettings);
    ImGui::Separator();
    ImGui::MenuItem("GPU Timing Graph", nullptr, &m_gpuTimingGraph.visible);
    // M0b.1 P3: Editor-only; the packaged build links an empty implementation.
    MemoryProfilerWindow::DrawMenuItem();
}
