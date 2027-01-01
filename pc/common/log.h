#pragma once
#include <cstdarg>
#include <cstdio>
#include <windows.h>

namespace vircam {

// Console logger for the host and tools (the media source DLL has its own file logger).
inline void Log(const char* format, ...) {
    SYSTEMTIME now;
    GetLocalTime(&now);
    printf("%02u:%02u:%02u.%03u ", now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    printf("\n");
    fflush(stdout);
}

} // namespace vircam
