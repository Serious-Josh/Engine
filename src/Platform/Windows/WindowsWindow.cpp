#include "WindowsWindow.h"
#include "WindowsText.h"
#include "Core/InputCodes.h"
#include "Core/Assert.h"
#include <Core/Log.h>

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <Windowsx.h>
#include <shellapi.h>

#include <atomic>
#include <utility>
#include "imgui_impl_win32.h"

namespace
{
    std::atomic<unsigned int> g_displayChangeSerial{0};

    void NoteDisplayChange() noexcept
    {
        g_displayChangeSerial.fetch_add(1, std::memory_order_relaxed);
    }
}

unsigned int WindowsWindow::GetDisplayChangeSerial() noexcept
{
    return g_displayChangeSerial.load(std::memory_order_relaxed);
}

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(
    HWND hwnd,
    UINT msg,
    WPARAM wParam,
    LPARAM lParam);

LRESULT CALLBACK WindowProc(
    HWND hwnd,
    UINT uMsg,
    WPARAM wParam,
    LPARAM lParam)
{
    WindowsWindow* window = nullptr;

    if (uMsg == WM_NCCREATE)
    {
        const CREATESTRUCTW* createStruct = reinterpret_cast<const CREATESTRUCTW*>(lParam);

        window = static_cast<WindowsWindow*>(createStruct->lpCreateParams);

        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(window));
    }
    else
    {
        window = reinterpret_cast<WindowsWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    // A gameplay cursor lock hides the cursor over the client area ahead of ImGui's choice.
    if(uMsg == WM_SETCURSOR && window && window->IsCursorConfined() && LOWORD(lParam) == HTCLIENT)
    {
        SetCursor(nullptr);
        return TRUE;
    }

    const LRESULT imguiResult = ImGui_ImplWin32_WndProcHandler(hwnd, uMsg, wParam, lParam);

    // ImGui owns client-area cursor selection while its backend is active.
    // Do not replace its handled cursor with the fallback arrow below.
    // Other messages still reach Engine's input/event dispatch as before.
    if(uMsg == WM_SETCURSOR && imguiResult != 0)
    {
        return imguiResult;
    }

    switch (uMsg)
    {
    case WM_DROPFILES:
    {
        const HDROP drop = reinterpret_cast<HDROP>(wParam);
        POINT point{};
        WindowsWindow::FileDrop request;

        if(window && DragQueryPoint(drop, &point))
        {
            request.x = point.x;
            request.y = point.y;
            const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);

            for(UINT index = 0; index < count; ++index)
            {
                const UINT length = DragQueryFileW(drop, index, nullptr, 0);
                std::wstring path(length + 1, L'\0');

                if(DragQueryFileW(drop, index, path.data(), length + 1))
                {
                    path.resize(length);
                    request.files.emplace_back(path);
                }
            }

            window->QueueFileDrop(std::move(request));
        }

        DragFinish(drop);
        return 0;
    }

    case WM_SETCURSOR:
    {
        if (LOWORD(lParam) == HTCLIENT)
        {
            SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)));

            return TRUE;
        }

        break;
    }

    case WM_MOUSEMOVE:
    {
        Event event;
        event.type = EventType::MouseMoved;
        event.mouseX = static_cast<int>(GET_X_LPARAM(lParam));
        event.mouseY = static_cast<int>(GET_Y_LPARAM(lParam));

        if (window)
        {
            window->DispatchEvent(event);
        }

        return 0;
    }

    case WM_LBUTTONDOWN:
    {

        Event event;
        event.type = EventType::MouseButtonPressed;
        event.code = MouseButton::Left;

        if (window)
        {
            window->DispatchEvent(event);
        }

        return 0;
    }

    case WM_LBUTTONUP:
    {
        Event event;

        event.type = EventType::MouseButtonReleased;
        event.code = MouseButton::Left;

        if (window)
        {
            window->DispatchEvent(event);
        }

        return 0;
    }

    case WM_RBUTTONDOWN:
    {
        Event event;
        event.type = EventType::MouseButtonPressed;

        event.code = MouseButton::Right;

        if (window)
        {
            window->DispatchEvent(event);
        }

        return 0;
    }

    case WM_RBUTTONUP:
    {
        Event event;
        event.type = EventType::MouseButtonReleased;

        event.code = MouseButton::Right;

        if (window)
        {
            window->DispatchEvent(event);
        }

        return 0;
    }

    case WM_MBUTTONDOWN:
    {
        Event event;
        event.type = EventType::MouseButtonPressed;

        event.code = MouseButton::Middle;

        if (window)
        {
            window->DispatchEvent(event);
        }

        return 0;
    }

    case WM_MBUTTONUP:
    {
        Event event;
        event.type = EventType::MouseButtonReleased;

        event.code = MouseButton::Middle;

        if (window)
        {
            window->DispatchEvent(event);
        }

        return 0;
    }

    case WM_MOUSEWHEEL:
    {
        Event event;
        event.type = EventType::MouseScrolled;

        const short delta = GET_WHEEL_DELTA_WPARAM(wParam);

        event.scrollY = static_cast<float>(delta) / WHEEL_DELTA;

        if (window)
        {
            window->DispatchEvent(event);
        }

        return 0;
    }

    case WM_KILLFOCUS:
    {
        Event event;
        event.type = EventType::FocusLost;

        if (window)
        {
            // Never keep the cursor confined or hidden for a window the user has left.
            window->ReleaseCursorConfinement();
            window->DispatchEvent(event);
        }

        return 0;
    }

    case WM_SETFOCUS:
    {
        Event event;
        event.type = EventType::FocusGained;

        if (window)
        {
            window->DispatchEvent(event);
        }

        return 0;
    }

    case WM_INPUT:
    {
        RAWINPUT input{};
        UINT size = sizeof(input);

        // Relative motion only; absolute devices (tablets, remote desktop) keep using positions.
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, &input, &size, sizeof(RAWINPUTHEADER)) !=
                static_cast<UINT>(-1) &&
            input.header.dwType == RIM_TYPEMOUSE && !(input.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) && window)
        {
            Event event;
            event.type = EventType::MouseRawMoved;
            event.mouseX = static_cast<int>(input.data.mouse.lLastX);
            event.mouseY = static_cast<int>(input.data.mouse.lLastY);
            window->DispatchEvent(event);
        }

        // DefWindowProc must still clean up the raw input message.
        break;
    }

    case WM_SYSKEYDOWN:
    case WM_KEYDOWN:
    {
        // F10 arrives as a system key even without Alt. Forward it through
        // Engine input just like F9/F11; retain default handling for Alt keys.
        if (uMsg == WM_SYSKEYDOWN && wParam != VK_F10)
        {
            return DefWindowProcW(hwnd, uMsg, wParam, lParam);
        }

        Event event;

        event.type = EventType::KeyPressed;
        event.code = static_cast<unsigned int>(wParam);

        if (window)
        {
            window->DispatchEvent(event);
        }

        return 0;
    }

    case WM_SYSKEYUP:
    case WM_KEYUP:
    {
        if (uMsg == WM_SYSKEYUP && wParam != VK_F10)
        {
            return DefWindowProcW(hwnd, uMsg, wParam, lParam);
        }

        Event event;

        event.type = EventType::KeyReleased;
        event.code = static_cast<unsigned int>(wParam);

        if (window)
        {
            window->DispatchEvent(event);
        }

        return 0;
    }

    case WM_DISPLAYCHANGE:
    {
        NoteDisplayChange();
        return DefWindowProcW(hwnd, uMsg, wParam, lParam);
    }

    case WM_SIZE:
    {
        Event event;

        event.type = EventType::WindowResized;
        event.width = (wParam == SIZE_MINIMIZED) ? 0u : static_cast<unsigned int>(LOWORD(lParam));

        event.height = (wParam == SIZE_MINIMIZED) ? 0u : static_cast<unsigned int>(HIWORD(lParam));

        if (window)
        {
            window->DispatchEvent(event);
        }

        return DefWindowProcW(hwnd, uMsg, wParam, lParam);
    }

    case WM_SYSCOMMAND:
    {
        // Title-bar X, Alt+F4, the system menu and the taskbar's Close window arrive here first;
        // DefWindowProc then sends WM_CLOSE. Logged to tell user/shell closes from posted ones.
        if ((wParam & 0xFFF0) == SC_CLOSE)
        {
            Log::Info("Close requested through the window system command (title bar, Alt+F4 or taskbar).");
        }

        return DefWindowProcW(hwnd, uMsg, wParam, lParam);
    }

    case WM_CLOSE:
    {
        // Sent from another thread/process, or posted/sent by this thread (including after SC_CLOSE).
        const DWORD sendState = InSendMessageEx(nullptr);
        const bool sentByOther = (sendState & (ISMEX_SEND | ISMEX_NOTIFY)) != 0;
        Log::Info(sentByOther ?
            "WM_CLOSE received (sent by another thread or process)." :
            "WM_CLOSE received (posted, or sent by this thread).");

        Event event;
        event.type = EventType::WindowClose;

        if (window)
        {
            window->DispatchEvent(event);
        }

        return 0;
    }

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcW(hwnd, uMsg, wParam, lParam);
}

WindowsWindow::WindowsWindow()
{
}

WindowsWindow::~WindowsWindow()
{
    Shutdown();
}

bool WindowsWindow::Initialize(const WindowProperties& properties)
{
    SetSize(properties.width, properties.height);

    HINSTANCE instance = GetModuleHandle(nullptr);

    const auto title=WindowsText::FromUTF8(properties.title);

    WNDCLASSW windowClass{};

    windowClass.lpfnWndProc = WindowProc;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(32512));
    windowClass.lpszClassName = L"EngineWindowClass";

    if (!RegisterClassW(&windowClass))
    {
        return false;
    }

    m_windowHandle = CreateWindowExW(0, L"EngineWindowClass", title.c_str(), WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                                     CW_USEDEFAULT, static_cast<int>(properties.width),
                                     static_cast<int>(properties.height), nullptr, nullptr, instance, this);

    if (m_windowHandle == nullptr)
    {
        return false;
    }

    DragAcceptFiles(static_cast<HWND>(m_windowHandle), TRUE);

    // Raw relative mouse motion for gameplay look; legacy mouse messages are unaffected.
    RAWINPUTDEVICE mouse{};
    mouse.usUsagePage = 0x01;
    mouse.usUsage = 0x02;
    mouse.hwndTarget = static_cast<HWND>(m_windowHandle);

    if (!RegisterRawInputDevices(&mouse, 1, sizeof(mouse)))
    {
        // Gameplay mouse deltas stay zero; everything else keeps working.
        OutputDebugStringW(L"Raw mouse input registration failed.\n");
    }

    ShowWindow(static_cast<HWND>(m_windowHandle), SW_SHOW);

    return true;
}

void WindowsWindow::SetCursorConfinement(const std::optional<CursorRectangle>& clientRectangle)
{
    const auto window = static_cast<HWND>(m_windowHandle);

    if (!clientRectangle || !window || GetFocus() != window ||
        clientRectangle->right <= clientRectangle->left || clientRectangle->bottom <= clientRectangle->top)
    {
        ReleaseCursorConfinement();
        return;
    }

    POINT topLeft{clientRectangle->left, clientRectangle->top};
    POINT bottomRight{clientRectangle->right, clientRectangle->bottom};
    ClientToScreen(window, &topLeft);
    ClientToScreen(window, &bottomRight);
    const RECT screen{topLeft.x, topLeft.y, bottomRight.x, bottomRight.y};

    // Reapplied every frame, so window moves and resizes keep the confinement current.
    ClipCursor(&screen);

    if (!m_cursorConfined)
    {
        m_cursorConfined = true;
        SetCursor(nullptr);
    }
}

void WindowsWindow::ReleaseCursorConfinement()
{
    if (!m_cursorConfined)
    {
        return;
    }

    m_cursorConfined = false;
    ClipCursor(nullptr);
    SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)));
}

void WindowsWindow::Shutdown()
{
    ReleaseCursorConfinement();
    m_fileDrops.clear();
    if (m_windowHandle != nullptr)
    {
        DestroyWindow(static_cast<HWND>(m_windowHandle));
        m_windowHandle = nullptr;
    }

    HINSTANCE instance = GetModuleHandle(nullptr);

    UnregisterClassW(L"EngineWindowClass", instance);
}

void WindowsWindow::QueueFileDrop(FileDrop drop)
{
    m_fileDrops.push_back(std::move(drop));
}

std::vector<WindowsWindow::FileDrop> WindowsWindow::TakeFileDrops()
{
    return std::exchange(m_fileDrops, {});
}

namespace
{
    constexpr auto kMessageStallThreshold = std::chrono::seconds(2);
}

void WindowsWindow::ProcessMessages()
{
    const auto now = std::chrono::steady_clock::now();

    if(m_lastMessagePump != std::chrono::steady_clock::time_point{} && now - m_lastMessagePump > kMessageStallThreshold)
    {
        const auto stalled = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_lastMessagePump).count();
        Log::Warning("Window message processing stalled for " + std::to_string(stalled) +
            " ms (the window may have shown Not Responding).");
    }

    m_lastMessagePump = now;
    MSG message{};

    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
    {

        if (message.message == WM_QUIT)
        {
            m_shouldClose = true;
        }

        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

void WindowsWindow::WaitForMessage()
{
    // An idle wait still answers the system, so it is not a stall.
    WaitMessage();
    m_lastMessagePump = std::chrono::steady_clock::now();
}

bool WindowsWindow::ShouldClose() const
{
    return m_shouldClose;
}

void WindowsWindow::Close()
{
    m_shouldClose = true;
}

void WindowsWindow::Hide()
{
    // Repeated calls are harmless; the window stays alive until Shutdown destroys it.
    if (m_windowHandle != nullptr)
    {
        ShowWindow(static_cast<HWND>(m_windowHandle), SW_HIDE);
    }
}

void WindowsWindow::SetSize(

    unsigned int width,
    unsigned int height)
{
    m_clientWidth = width;
    m_clientHeight = height;
}

unsigned int WindowsWindow::GetWidth() const
{
    return m_clientWidth;
}

unsigned int WindowsWindow::GetHeight() const
{
    return m_clientHeight;
}

void* WindowsWindow::GetNativeHandle() const
{
    return m_windowHandle;
}

void WindowsWindow::SetEventCallback(EventCallback callback)
{
    ENGINE_ASSERT(callback);
    m_eventCallback = std::move(callback);
}

void WindowsWindow::DispatchEvent(const Event& event)
{
    if (m_eventCallback)
    {
        m_eventCallback(event);
    }
}

std::filesystem::path WindowsWindow::GetExecutableDirectory()
{
    wchar_t executablePath[MAX_PATH];

    DWORD length = GetModuleFileNameW(nullptr, executablePath, MAX_PATH);

    if (length == 0 || length == MAX_PATH)
    {
        return {};
    }

    return std::filesystem::path(executablePath).parent_path();
}
