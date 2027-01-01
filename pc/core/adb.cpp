#include "core/adb.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <sstream>

#include <windows.h>

namespace vircam {
namespace {

std::string Quote(const std::string& argument) {
    std::string quoted = "\"";
    for (char c : argument) {
        if (c == '"') {
            quoted += "\\\"";
        } else {
            quoted += c;
        }
    }
    return quoted + "\"";
}

std::string Trim(const std::string& text) {
    size_t begin = text.find_first_not_of(" \r\n\t");
    if (begin == std::string::npos) {
        return {};
    }
    size_t end = text.find_last_not_of(" \r\n\t");
    return text.substr(begin, end - begin + 1);
}

} // namespace

std::string Adb::Run(const std::vector<std::string>& args, int timeoutMs) const {
    std::string command = Quote(adbPath_);
    for (const std::string& argument : args) {
        command += " " + Quote(argument);
    }
    std::vector<char> commandLine(command.begin(), command.end());
    commandLine.push_back('\0');

    SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE readEnd = nullptr;
    HANDLE writeEnd = nullptr;
    if (!CreatePipe(&readEnd, &writeEnd, &inheritable, 0)) {
        return {};
    }
    SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, 0); // the child writes to writeEnd and must not keep readEnd open
    HANDLE nullInput = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable, OPEN_EXISTING, 0, nullptr);

    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = nullInput;
    startup.hStdOutput = writeEnd;
    startup.hStdError = writeEnd;
    PROCESS_INFORMATION process{};
    BOOL created = CreateProcessA(nullptr, commandLine.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr,
                                  &startup, &process);
    CloseHandle(writeEnd);
    if (nullInput != INVALID_HANDLE_VALUE) {
        CloseHandle(nullInput);
    }
    if (!created) {
        fprintf(stderr, "adb: CreateProcess failed (error %lu): %s\n", GetLastError(), command.c_str());
        CloseHandle(readEnd);
        return {};
    }

    std::string output;
    char buffer[4096];
    auto ReadAvailable = [&]() {
        DWORD available = 0;
        if (PeekNamedPipe(readEnd, nullptr, 0, nullptr, &available, nullptr) && available > 0) {
            DWORD read = 0;
            if (ReadFile(readEnd, buffer, (DWORD)std::min<DWORD>(available, sizeof(buffer)), &read, nullptr) && read > 0) {
                output.append(buffer, read);
            }
            return true;
        }
        return false;
    };

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        if (ReadAvailable()) {
            continue;
        }
        if (WaitForSingleObject(process.hProcess, 10) == WAIT_OBJECT_0) {
            while (ReadAvailable()) {
                // drain what the process wrote just before exiting
            }
            break;
        }
        if (std::chrono::steady_clock::now() > deadline) {
            TerminateProcess(process.hProcess, 1);
            WaitForSingleObject(process.hProcess, 1000);
            break;
        }
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    CloseHandle(readEnd);
    return output;
}

std::vector<AdbDevice> Adb::Devices() const {
    std::vector<AdbDevice> devices;
    std::istringstream output(Run({"devices", "-l"}));

    std::string line;
    while (std::getline(output, line) && line.rfind("List of devices attached", 0) != 0) {
        // skip adb's banner
    }
    while (std::getline(output, line)) {
        std::istringstream tokens(Trim(line));
        AdbDevice device;
        if (!(tokens >> device.serial >> device.state)) {
            continue;
        }
        std::string token;
        while (tokens >> token) {
            if (token.rfind("model:", 0) == 0) {
                device.model = token.substr(6);
            }
        }
        devices.push_back(device);
    }
    return devices;
}

bool Adb::Install(const std::string& serial, const std::string& apkPath) const {
    const std::string output = Run({"-s", serial, "install", "-r", apkPath}, 120000);
    return output.find("Success") != std::string::npos;
}

bool Adb::StartApp(const std::string& serial, const std::string& component) const {
    const std::string output = Run({"-s", serial, "shell", "am", "start", "-n", component});
    return !output.empty() && output.find("Error") == std::string::npos;
}

int Adb::Forward(const std::string& serial, const std::string& socketName) const {
    const std::string output = Trim(Run({"-s", serial, "forward", "tcp:0", "localabstract:" + socketName}));
    int port = 0;
    try {
        port = std::stoi(output);
    } catch (const std::exception&) {
        return -1;
    }
    return port > 0 && port <= 65535 ? port : -1;
}

} // namespace vircam
