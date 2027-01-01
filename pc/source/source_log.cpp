#include "source/source_common.h"

#include <cstdarg>
#include <cstdio>
#include <mutex>

namespace vircam {
namespace {

std::mutex g_logMutex;

HANDLE OpenLogFile() {
    std::wstring directory = L"C:\\ProgramData";
    wchar_t programData[MAX_PATH] = {};
    DWORD length = GetEnvironmentVariableW(L"ProgramData", programData, MAX_PATH);
    if (length > 0 && length < MAX_PATH) {
        directory = programData;
    }
    const std::wstring parent = directory + L"\\VirCam";
    directory += L"\\VirCam\\logs";
    CreateDirectoryW(parent.c_str(), nullptr);
    CreateDirectoryW(directory.c_str(), nullptr);

    wchar_t name[48] = {};
    swprintf(name, 48, L"\\source-%lu.log", GetCurrentProcessId());
    return CreateFileW((directory + name).c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL, nullptr);
}

} // namespace

void SourceLog(const char* format, ...) {
    static HANDLE logFile = OpenLogFile(); // thread-safe one-time initialization

    SYSTEMTIME now;
    GetLocalTime(&now);
    char text[2048];
    int length = snprintf(text, sizeof(text), "%02u:%02u:%02u.%03u [%lu:%lx] ", now.wHour, now.wMinute, now.wSecond,
                          now.wMilliseconds, GetCurrentProcessId(), GetCurrentThreadId());
    va_list args;
    va_start(args, format);
    length += vsnprintf(text + length, sizeof(text) - static_cast<size_t>(length), format, args);
    va_end(args);
    if (length < 0 || length >= static_cast<int>(sizeof(text)) - 1) {
        length = static_cast<int>(sizeof(text)) - 2;
    }
    text[length] = '\n';
    text[length + 1] = '\0';

    OutputDebugStringA(text);
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (logFile != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(logFile, text, static_cast<DWORD>(length + 1), &written, nullptr);
        FlushFileBuffers(logFile);
    }
}

} // namespace vircam
