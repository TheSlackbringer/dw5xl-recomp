// dw5xl_setup is a window program on Windows (no console of its own). With --no-window it prints to the console it
// was started from, unless its output already goes to a file or another program. Kept apart from wizard_main.cpp: <windows.h> and raylib.h define clashing names.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdio>

namespace {
bool redirected(DWORD which)
{
    const HANDLE handle = GetStdHandle(which);
    const DWORD type = handle && handle != INVALID_HANDLE_VALUE ? GetFileType(handle) : FILE_TYPE_UNKNOWN;
    return type == FILE_TYPE_DISK || type == FILE_TYPE_PIPE;
}
} // namespace

void attachParentConsole()
{
    const bool out = redirected(STD_OUTPUT_HANDLE), err = redirected(STD_ERROR_HANDLE); // asked before attaching
    if (AttachConsole(ATTACH_PARENT_PROCESS))
    {
        if (!out)
            std::freopen("CONOUT$", "w", stdout);
        if (!err)
            std::freopen("CONOUT$", "w", stderr);
    }
}
#else
void attachParentConsole() {}
#endif
