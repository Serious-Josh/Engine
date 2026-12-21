#pragma once

#include "Core/Log.h"

#include <Windows.h>

#include <string>

// M-11: an unbounded wait that shows in the log when it lasts. Every `LoggedWaitMilliseconds` it names what it waits for
// (`describe` returns the state, such as fence values) and keeps waiting, so a stall ends the log with its cause and not with
// an unrelated earlier line. The result is WaitForSingleObject's, never WAIT_TIMEOUT.
inline constexpr DWORD LoggedWaitMilliseconds = 10000;

template<typename Describe>
DWORD WaitLogged(HANDLE handle, const char* what, const Describe& describe)
{
    DWORD result = WaitForSingleObject(handle, LoggedWaitMilliseconds);

    for(DWORD seconds = LoggedWaitMilliseconds / 1000; result == WAIT_TIMEOUT; seconds += LoggedWaitMilliseconds / 1000)
    {
        Log::Warning(std::string(what) + " has been waiting for " + std::to_string(seconds) + " s (" + describe() + ").");
        result = WaitForSingleObject(handle, LoggedWaitMilliseconds);
    }

    return result;
}
