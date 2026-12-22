#include "DisplayInfo.h"

#include "Core/Log.h"

#include <Windows.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <string>
#include <vector>

namespace
{
    std::string Narrow(const std::wstring& text)
    {
        std::string result;
        result.reserve(text.size());

        for(const wchar_t character : text)
        {
            result.push_back(character < 128 ? static_cast<char>(character) : '?');
        }

        return result;
    }

    long OverlapArea(const RECT& a, const RECT& b)
    {
        const long width = (std::min)(a.right, b.right) - (std::max)(a.left, b.left);
        const long height = (std::min)(a.bottom, b.bottom) - (std::max)(a.top, b.top);
        return width > 0 && height > 0 ? width * height : 0;
    }
}

DisplayInfo::~DisplayInfo()
{
    Shutdown();
}

void DisplayInfo::Shutdown()
{
    if(m_factory)
    {
        m_factory->Release();
        m_factory = nullptr;
    }

    m_description = {};
}

float DisplayInfo::QuerySdrWhiteNits(const std::wstring& gdiDeviceName)
{
    constexpr float Fallback = 80.0f;
    UINT32 pathCount = 0;
    UINT32 modeCount = 0;

    if(gdiDeviceName.empty() ||
        GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS)
    {
        return Fallback;
    }

    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);

    if(QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr) != ERROR_SUCCESS)
    {
        return Fallback;
    }

    for(UINT32 index = 0; index < pathCount; ++index)
    {
        const DISPLAYCONFIG_PATH_INFO& path = paths[index];
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = path.sourceInfo.adapterId;
        source.header.id = path.sourceInfo.id;

        if(DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS || gdiDeviceName != source.viewGdiDeviceName)
        {
            continue;
        }

        DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
        white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        white.header.size = sizeof(white);
        white.header.adapterId = path.targetInfo.adapterId;
        white.header.id = path.targetInfo.id;

        if(DisplayConfigGetDeviceInfo(&white.header) != ERROR_SUCCESS || white.SDRWhiteLevel == 0)
        {
            return Fallback;
        }

        // SDRWhiteLevel is in thousandths of the 80-nit scRGB reference white (1000 = 80 nits).
        return static_cast<float>(white.SDRWhiteLevel) / 1000.0f * 80.0f;
    }

    return Fallback;
}

bool DisplayInfo::Read(void* windowHandle)
{
    DisplayDescription description;
    const HWND window = static_cast<HWND>(windowHandle);
    description.monitor = window ? MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST) : nullptr;

    if(!m_factory || !m_factory->IsCurrent())
    {
        if(m_factory)
        {
            m_factory->Release();
            m_factory = nullptr;
        }

        if(FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&m_factory))))
        {
            m_factory = nullptr;
            const bool changed = !(description == m_description);
            m_description = description;
            return changed;
        }
    }

    RECT windowRect{};

    if(window)
    {
        GetWindowRect(window, &windowRect);
    }

    IDXGIOutput6* best = nullptr;
    long bestArea = -1;
    IDXGIAdapter1* adapter = nullptr;

    for(UINT adapterIndex = 0; m_factory->EnumAdapters1(adapterIndex, &adapter) != DXGI_ERROR_NOT_FOUND; ++adapterIndex)
    {
        IDXGIOutput* output = nullptr;

        for(UINT outputIndex = 0; adapter->EnumOutputs(outputIndex, &output) != DXGI_ERROR_NOT_FOUND; ++outputIndex)
        {
            IDXGIOutput6* output6 = nullptr;
            DXGI_OUTPUT_DESC outputDescription{};

            if(SUCCEEDED(output->QueryInterface(IID_PPV_ARGS(&output6))) && SUCCEEDED(output->GetDesc(&outputDescription)))
            {
                // The window's own monitor wins outright; otherwise the largest overlap.
                const long area = outputDescription.Monitor == description.monitor ? LONG_MAX :
                    OverlapArea(windowRect, outputDescription.DesktopCoordinates);

                if(area > bestArea)
                {
                    if(best)
                    {
                        best->Release();
                    }

                    best = output6;
                    output6 = nullptr;
                    bestArea = area;
                }
            }

            if(output6)
            {
                output6->Release();
            }

            output->Release();
        }

        adapter->Release();
    }

    if(best)
    {
        DXGI_OUTPUT_DESC1 output{};

        if(SUCCEEDED(best->GetDesc1(&output)))
        {
            description.valid = true;
            description.colorSpace = static_cast<std::uint32_t>(output.ColorSpace);
            description.hdrEnabled = output.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
            description.maxLuminanceNits = output.MaxLuminance;
            description.maxFullFrameLuminanceNits = output.MaxFullFrameLuminance;
            description.minLuminanceNits = output.MinLuminance;
            const float reported[4][2] = {{output.RedPrimary[0], output.RedPrimary[1]}, {output.GreenPrimary[0],
                output.GreenPrimary[1]}, {output.BluePrimary[0], output.BluePrimary[1]}, {output.WhitePoint[0], output.WhitePoint[1]}};

            for(int c = 0; c < 3; ++c)
            {
                description.primaries[c][0] = reported[c][0];
                description.primaries[c][1] = reported[c][1];
            }

            description.whitePoint[0] = reported[3][0];
            description.whitePoint[1] = reported[3][1];
            description.deviceName = output.DeviceName;
            description.monitor = output.Monitor;
            description.sdrWhiteNits = QuerySdrWhiteNits(description.deviceName);
        }

        best->Release();
    }

    if(description == m_description)
    {
        return false;
    }

    Log::Info("Display: " + Narrow(description.deviceName) + (description.hdrEnabled ? ", HDR on" : ", HDR off") +
        ", peak " + std::to_string(static_cast<int>(description.maxLuminanceNits)) + " nits (full frame " +
        std::to_string(static_cast<int>(description.maxFullFrameLuminanceNits)) + "), SDR white " +
        std::to_string(static_cast<int>(description.sdrWhiteNits + 0.5f)) + " nits, primaries R " +
        std::to_string(description.primaries[0][0]).substr(0, 5) + "," + std::to_string(description.primaries[0][1]).substr(0, 5) +
        " G " + std::to_string(description.primaries[1][0]).substr(0, 5) + "," + std::to_string(description.primaries[1][1]).substr(0, 5) +
        " B " + std::to_string(description.primaries[2][0]).substr(0, 5) + "," + std::to_string(description.primaries[2][1]).substr(0, 5) +
        " W " + std::to_string(description.whitePoint[0]).substr(0, 5) + "," + std::to_string(description.whitePoint[1]).substr(0, 5) + ".");
    m_description = description;
    return true;
}

bool DisplayInfo::Refresh(void* windowHandle, bool force, double sdrWhitePollSeconds)
{
    const HWND window = static_cast<HWND>(windowHandle);
    const void* monitor = window ? MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST) : nullptr;
    const bool stale = !m_factory || !m_factory->IsCurrent();
    const bool moved = monitor != m_description.monitor;

    if(force || stale || moved)
    {
        m_lastWhitePollTicks = GetTickCount64();
        return Read(windowHandle);
    }

    // Windows sends no message when the SDR content brightness slider moves; poll it (DisplayConfig only, no DXGI).
    if(sdrWhitePollSeconds > 0.0 && m_description.valid &&
        static_cast<double>(GetTickCount64() - m_lastWhitePollTicks) >= sdrWhitePollSeconds * 1000.0)
    {
        m_lastWhitePollTicks = GetTickCount64();
        const float white = QuerySdrWhiteNits(m_description.deviceName);

        if(white != m_description.sdrWhiteNits)
        {
            Log::Info("Display: SDR white " + std::to_string(static_cast<int>(white + 0.5f)) + " nits.");
            m_description.sdrWhiteNits = white;
            return true;
        }
    }

    return false;
}
