#pragma once

#include <cstdint>
#include <string>

struct IDXGIFactory1;

// F-08 HDR display output: what the display the window is on can show. The output is the DXGI output with the largest overlap with
// the window (IDXGIOutput6); HDR is on in Windows when its color space is ST 2084 / Rec.2020. The SDR white level is Windows'
// "SDR content brightness" (DisplayConfig), the brightness the desktop and SDR apps are shown at in HDR mode.
struct DisplayDescription
{
    // An output was found (false: no IDXGIOutput6, e.g. a remote session; output then stays SDR).
    bool valid = false;
    // Windows has HDR on for this display (DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020).
    bool hdrEnabled = false;
    // From the display's metadata (EDID), as DXGI reports it. 0 when unknown.
    float maxLuminanceNits = 0.0f;
    float maxFullFrameLuminanceNits = 0.0f;
    float minLuminanceNits = 0.0f;
    // Windows' SDR content brightness; 80 nits when it cannot be read (Windows' scRGB reference white).
    float sdrWhiteNits = 80.0f;
    std::uint32_t colorSpace = 0;
    // CS11: CIE 1931 xy of the red, green and blue primaries and the white point (DXGI_OUTPUT_DESC1). 0 when unknown.
    float primaries[3][2] = {};
    float whitePoint[2] = {};
    std::wstring deviceName;
    // The monitor the description belongs to (HMONITOR), to tell a move to another display.
    void* monitor = nullptr;

    bool operator==(const DisplayDescription& other) const
    {
        for(int c = 0; c < 3; ++c)
        {
            if(primaries[c][0] != other.primaries[c][0] || primaries[c][1] != other.primaries[c][1])
            {
                return false;
            }
        }

        return valid == other.valid && hdrEnabled == other.hdrEnabled && maxLuminanceNits == other.maxLuminanceNits &&
            maxFullFrameLuminanceNits == other.maxFullFrameLuminanceNits && minLuminanceNits == other.minLuminanceNits &&
            sdrWhiteNits == other.sdrWhiteNits && colorSpace == other.colorSpace && whitePoint[0] == other.whitePoint[0] &&
            whitePoint[1] == other.whitePoint[1] && deviceName == other.deviceName && monitor == other.monitor;
    }
};

class DisplayInfo
{
    public:
    DisplayInfo() = default;
    ~DisplayInfo();

    DisplayInfo(const DisplayInfo&) = delete;
    DisplayInfo& operator=(const DisplayInfo&) = delete;

    // Reads the display again when something may have changed it: forced (WM_DISPLAYCHANGE, a resize), the window moved to another
    // monitor, the DXGI factory is no longer current (outputs or Windows' HDR switch changed), or (sdrWhitePollSeconds > 0) the
    // SDR white level's poll interval passed. Returns true when the description changed.
    bool Refresh(void* windowHandle, bool force, double sdrWhitePollSeconds = 0.0);

    const DisplayDescription& Get() const noexcept { return m_description; }

    void Shutdown();

    // Windows' SDR content brightness for the GDI device (\\.\DISPLAYn); 80 nits when it cannot be read.
    static float QuerySdrWhiteNits(const std::wstring& gdiDeviceName);

    private:
    bool Read(void* windowHandle);

    IDXGIFactory1* m_factory = nullptr;
    DisplayDescription m_description;
    std::uint64_t m_lastWhitePollTicks = 0;
};
