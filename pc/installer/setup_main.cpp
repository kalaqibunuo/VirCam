// VirCam installer / uninstaller.
//
// GUI:        VirCamSetup.exe
// Silent:     VirCamSetup.exe /S [/DIR=<dir>] [/AUTOSTART|/NOAUTOSTART] [/DESKTOP|/NODESKTOP] [/LOG=<file>]
// Uninstall:  <install dir>\uninstall.exe /uninstall [/S]   (or VirCamSetup.exe /uninstall /DIR=<dir>)
//
// The installer is deliberately self-contained: it expects its payload (tray, media source DLL,
// adb + DLLs) in the "payload" directory next to the executable. It requires elevation because the
// virtual camera media source is registered machine-wide (HKLM) by vircam_source.dll!DllRegisterServer.
#include <windows.h>
#include <commctrl.h>
#include <shlobj.h>
#include <shellapi.h>

#include <cstdarg>
#include <cstdio>
#include <cwchar>
#include <functional>
#include <string>
#include <vector>

#include "common/version.h"
#include "core/autostart.h"
#include "installer/setup_resources.h"

using namespace vircam;

namespace {

constexpr wchar_t kAppName[] = L"VirCam";
constexpr wchar_t kUninstallKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\VirCam";
constexpr wchar_t kTrayWindowClass[] = L"VirCamTrayHost";
constexpr DWORD kMinWindowsBuild = 22000;
constexpr wchar_t kUninstallerName[] = L"uninstall.exe";

struct Options {
    bool silent = false;
    bool uninstall = false;
    bool fromTemp = false;
    bool selfDelete = false;
    DWORD waitPid = 0;
    bool autostart = false;
    bool autostartSet = false;
    bool desktop = false;
    bool desktopSet = false;
    std::wstring installDir;
    std::wstring payloadDir;
    std::wstring logPath;
};

struct PayloadFile {
    const wchar_t* name;
    bool required;
};

const PayloadFile kPayloadFiles[] = {
    {L"vircam_tray.exe", true},
    {L"vircam_source.dll", true},
    {L"adb.exe", true},
    {L"AdbWinApi.dll", true},
    {L"AdbWinUsbApi.dll", true},
    {L"adb-NOTICE.txt", false},
};

Options g_options;
FILE* g_log = nullptr;

using Progress = std::function<void(int percent, const std::wstring& text)>;

// ---- logging and small helpers ------------------------------------------------------------------

void Log(const wchar_t* format, ...) {
    if (!g_log) {
        return;
    }
    SYSTEMTIME time;
    GetLocalTime(&time);
    fwprintf(g_log, L"[%02u:%02u:%02u] ", time.wHour, time.wMinute, time.wSecond);
    va_list args;
    va_start(args, format);
    vfwprintf(g_log, format, args);
    va_end(args);
    fwprintf(g_log, L"\n");
    fflush(g_log);
}

bool OpenLog() {
    if (g_options.logPath.empty() && !g_options.silent) {
        return true;
    }
    std::wstring path = g_options.logPath;
    if (path.empty()) {
        wchar_t temp[MAX_PATH] = {};
        const DWORD length = GetTempPathW(MAX_PATH, temp);
        if (length == 0 || length >= MAX_PATH) {
            return false;
        }
        path = std::wstring(temp, length) + L"VirCamSetup.log";
    }
    return _wfopen_s(&g_log, path.c_str(), L"w, ccs=UTF-8") == 0 && g_log != nullptr;
}

void CloseLog() {
    if (g_log) {
        fclose(g_log);
        g_log = nullptr;
    }
}

std::wstring LastErrorText(DWORD error) {
    wchar_t* buffer = nullptr;
    const DWORD length = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM
                                                | FORMAT_MESSAGE_IGNORE_INSERTS,
                                        nullptr, error, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                                        reinterpret_cast<LPWSTR>(&buffer), 0, nullptr);
    std::wstring text;
    if (length > 0 && buffer != nullptr) {
        text.assign(buffer, length);
    }
    if (buffer != nullptr) {
        LocalFree(buffer);
    }
    while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n' || text.back() == L' ')) {
        text.pop_back();
    }
    return text.empty() ? L"错误码 " + std::to_wstring(error) : text;
}

std::wstring ExePath() {
    wchar_t path[32768] = {};
    const DWORD length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    return length > 0 && length < std::size(path) ? std::wstring(path, length) : std::wstring();
}

std::wstring DirectoryOf(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash);
}

std::wstring FileNameOf(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

std::wstring JoinPath(const std::wstring& directory, const std::wstring& name) {
    if (directory.empty()) {
        return name;
    }
    const wchar_t last = directory.back();
    return last == L'\\' || last == L'/' ? directory + name : directory + L"\\" + name;
}

std::wstring FullPath(const std::wstring& path) {
    if (path.empty()) {
        return {};
    }
    const DWORD needed = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (needed == 0) {
        return path;
    }
    std::wstring result(needed, L'\0');
    const DWORD written = GetFullPathNameW(path.c_str(), needed, result.data(), nullptr);
    if (written == 0 || written >= needed) {
        return path;
    }
    result.resize(written);
    return result;
}

std::wstring NormalizeDirectory(std::wstring path) {
    path = FullPath(path);
    while (path.size() > 3 && (path.back() == L'\\' || path.back() == L'/')) {
        path.pop_back();
    }
    return path;
}

bool SamePath(const std::wstring& left, const std::wstring& right) {
    return _wcsicmp(NormalizeDirectory(left).c_str(), NormalizeDirectory(right).c_str()) == 0;
}

bool FileExists(const std::wstring& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool DirExists(const std::wstring& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

std::wstring Quote(const std::wstring& argument) {
    return L"\"" + argument + L"\"";
}

std::wstring DefaultInstallDir() {
    wchar_t path[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_PROGRAM_FILES, nullptr, 0, path))) {
        return JoinPath(path, kAppName);
    }
    wchar_t env[MAX_PATH] = {};
    const DWORD length = GetEnvironmentVariableW(L"ProgramFiles", env, MAX_PATH);
    if (length > 0 && length < MAX_PATH) {
        return JoinPath(std::wstring(env, length), kAppName);
    }
    return L"C:\\Program Files\\VirCam";
}

std::wstring CommonStartMenuDir() {
    wchar_t path[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_COMMON_PROGRAMS, nullptr, 0, path))) {
        return path;
    }
    return {};
}

std::wstring StartMenuShortcutPath() {
    const std::wstring directory = CommonStartMenuDir();
    return directory.empty() ? std::wstring() : JoinPath(directory, L"VirCam.lnk");
}

std::wstring CommonDesktopShortcutPath() {
    wchar_t path[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_COMMON_DESKTOPDIRECTORY, nullptr, 0, path))) {
        return JoinPath(path, L"VirCam.lnk");
    }
    return {};
}

DWORD WindowsBuildNumber() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", 0,
                      KEY_READ | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) {
        return 0;
    }
    wchar_t text[32] = {};
    DWORD type = 0;
    DWORD bytes = sizeof(text);
    DWORD build = 0;
    if (RegQueryValueExW(key, L"CurrentBuildNumber", nullptr, &type, reinterpret_cast<BYTE*>(text), &bytes)
            == ERROR_SUCCESS
            && (type == REG_SZ || type == REG_EXPAND_SZ)) {
        build = static_cast<DWORD>(wcstoul(text, nullptr, 10));
    }
    RegCloseKey(key);
    return build;
}

bool ValidatePayload(const std::wstring& payloadDir, std::wstring& error) {
    std::wstring missing;
    for (const PayloadFile& file : kPayloadFiles) {
        if (file.required && !FileExists(JoinPath(payloadDir, file.name))) {
            missing += L"\n  " + std::wstring(file.name);
        }
    }
    if (!missing.empty()) {
        error = L"安装文件不完整，缺少：" + missing + L"\n请重新下载或解压完整的安装包。";
        return false;
    }
    return true;
}

bool EnsureDirectory(const std::wstring& path) {
    if (path.empty()) {
        return false;
    }
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES) {
        return (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    }
    const size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos && slash > 0) {
        std::wstring parent = path.substr(0, slash);
        if (parent.size() == 2 && parent[1] == L':') {
            parent += L"\\";
        }
        if (!EnsureDirectory(parent)) {
            return false;
        }
    }
    return CreateDirectoryW(path.c_str(), nullptr) != 0 || GetLastError() == ERROR_ALREADY_EXISTS;
}

// ---- file / registry operations -----------------------------------------------------------------

bool CopyFileRetry(const std::wstring& source, const std::wstring& destination) {
    if (SamePath(source, destination)) {
        return true;
    }
    SetFileAttributesW(destination.c_str(), FILE_ATTRIBUTE_NORMAL);
    DWORD lastError = 0;
    for (int attempt = 0; attempt < 10; ++attempt) {
        if (CopyFileW(source.c_str(), destination.c_str(), FALSE)) {
            return true;
        }
        lastError = GetLastError();
        if (lastError != ERROR_SHARING_VIOLATION && lastError != ERROR_ACCESS_DENIED
                && lastError != ERROR_LOCK_VIOLATION) {
            break;
        }
        Sleep(100);
    }
    // vircam_source.dll can stay loaded in the Frame Server service after the tray exited. A loaded
    // DLL cannot be overwritten, but it can be renamed in place so the new file takes its name.
    if (FileExists(destination)) {
        std::wstring backup = destination + L".old";
        const DWORD backupAttributes = GetFileAttributesW(backup.c_str());
        if (backupAttributes != INVALID_FILE_ATTRIBUTES && !DeleteFileW(backup.c_str())) {
            backup = destination + L".old-" + std::to_wstring(GetCurrentProcessId());
        }
        if (MoveFileExW(destination.c_str(), backup.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            if (CopyFileW(source.c_str(), destination.c_str(), FALSE)) {
                Log(L"replaced locked file via rename: %ls -> %ls", destination.c_str(), backup.c_str());
                MoveFileExW(backup.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
                return true;
            }
            MoveFileExW(backup.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
    }
    Log(L"copy failed: %ls -> %ls (%ls)", source.c_str(), destination.c_str(),
        LastErrorText(lastError).c_str());
    return false;
}

bool DeleteFileRetry(const std::wstring& path) {
    if (!FileExists(path)) {
        return true;
    }
    SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
    DWORD lastError = 0;
    for (int attempt = 0; attempt < 20; ++attempt) {
        if (DeleteFileW(path.c_str())) {
            return true;
        }
        lastError = GetLastError();
        if (lastError == ERROR_FILE_NOT_FOUND || lastError == ERROR_PATH_NOT_FOUND) {
            return true;
        }
        if (lastError != ERROR_SHARING_VIOLATION && lastError != ERROR_ACCESS_DENIED
                && lastError != ERROR_LOCK_VIOLATION) {
            break;
        }
        Sleep(100);
    }
    Log(L"delete failed, scheduling at reboot: %ls (%ls)", path.c_str(), LastErrorText(lastError).c_str());
    MoveFileExW(path.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
    return !FileExists(path);
}

void DeleteTree(const std::wstring& directory) {
    WIN32_FIND_DATAW entry{};
    HANDLE find = FindFirstFileW(JoinPath(directory, L"*").c_str(), &entry);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(entry.cFileName, L".") == 0 || wcscmp(entry.cFileName, L"..") == 0) {
                continue;
            }
            const std::wstring child = JoinPath(directory, entry.cFileName);
            if ((entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                DeleteTree(child);
                RemoveDirectoryW(child.c_str());
            } else {
                DeleteFileRetry(child);
            }
        } while (FindNextFileW(find, &entry));
        FindClose(find);
    }
    if (!RemoveDirectoryW(directory.c_str()) && DirExists(directory)) {
        Log(L"could not remove directory yet: %ls", directory.c_str());
    }
}

// The Frame Server service keeps vircam_source.dll loaded for the rest of its lifetime. Pausing it
// briefly lets setup replace or remove the DLL immediately; both services are Manual-start and are
// restarted afterwards if they were running before.
struct FrameServerState {
    bool wasRunning = false;
    bool stopped = false;
};

FrameServerState PauseFrameServer() {
    FrameServerState state;
    SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (manager == nullptr) {
        return state;
    }
    SC_HANDLE service = OpenServiceW(manager, L"FrameServer", SERVICE_QUERY_STATUS | SERVICE_STOP);
    if (service != nullptr) {
        SERVICE_STATUS_PROCESS status{};
        DWORD bytes = 0;
        if (QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&status), sizeof(status),
                                 &bytes)) {
            state.wasRunning = status.dwCurrentState != SERVICE_STOPPED;
            if (!state.wasRunning) {
                state.stopped = true;
            } else {
                SERVICE_STATUS control{};
                const bool requested = ControlService(service, SERVICE_CONTROL_STOP, &control) != 0
                        || GetLastError() == ERROR_SERVICE_NOT_ACTIVE;
                if (requested) {
                    for (int attempt = 0; attempt < 80; ++attempt) {
                        Sleep(100);
                        SERVICE_STATUS_PROCESS current{};
                        DWORD currentBytes = 0;
                        if (!QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&current),
                                                  sizeof(current), &currentBytes)) {
                            break;
                        }
                        if (current.dwCurrentState == SERVICE_STOPPED) {
                            state.stopped = true;
                            break;
                        }
                    }
                }
            }
        }
        CloseServiceHandle(service);
    }
    CloseServiceHandle(manager);
    Log(L"frame server: wasRunning=%d stopped=%d", state.wasRunning ? 1 : 0, state.stopped ? 1 : 0);
    return state;
}

void ResumeFrameServer(const FrameServerState& state) {
    if (!state.wasRunning || !state.stopped) {
        return;
    }
    SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (manager == nullptr) {
        return;
    }
    const wchar_t* names[] = {L"FrameServer", L"FrameServerMonitor"};
    for (const wchar_t* name : names) {
        SC_HANDLE service = OpenServiceW(manager, name, SERVICE_START);
        if (service != nullptr) {
            StartServiceW(service, 0, nullptr);
            CloseServiceHandle(service);
        }
    }
    CloseServiceHandle(manager);
}

struct FrameServerGuard {
    FrameServerState state;
    bool resumed = false;
    FrameServerGuard() : state(PauseFrameServer()) {}
    ~FrameServerGuard() {
        if (!resumed) {
            ResumeFrameServer(state);
        }
    }
    void Resume() {
        if (!resumed) {
            resumed = true;
            ResumeFrameServer(state);
        }
    }
};

bool StopRunningTray() {
    HWND window = FindWindowW(kTrayWindowClass, nullptr);
    if (window == nullptr) {
        return true;
    }
    Log(L"stopping running tray");
    PostMessageW(window, WM_CLOSE, 0, 0);
    for (int attempt = 0; attempt < 60; ++attempt) {
        Sleep(100);
        window = FindWindowW(kTrayWindowClass, nullptr);
        if (window == nullptr) {
            return true;
        }
        if (attempt == 25) {
            // A hung tray should not block installation; force it down after the graceful attempt.
            DWORD processId = 0;
            GetWindowThreadProcessId(window, &processId);
            if (processId != 0) {
                HANDLE process = OpenProcess(PROCESS_TERMINATE, FALSE, processId);
                if (process != nullptr) {
                    TerminateProcess(process, 1);
                    CloseHandle(process);
                }
            }
        }
    }
    return FindWindowW(kTrayWindowClass, nullptr) == nullptr;
}

bool CallDllServer(const std::wstring& dllPath, bool registerServer, HRESULT& result) {
    result = E_FAIL;
    HMODULE module = LoadLibraryW(dllPath.c_str());
    if (module == nullptr) {
        return false;
    }
    using ServerProc = HRESULT(STDAPICALLTYPE*)();
    ServerProc proc = reinterpret_cast<ServerProc>(
            GetProcAddress(module, registerServer ? "DllRegisterServer" : "DllUnregisterServer"));
    if (proc != nullptr) {
        result = proc();
    }
    FreeLibrary(module);
    return SUCCEEDED(result);
}

bool CreateShortcut(const std::wstring& lnkPath, const std::wstring& target, const std::wstring& description,
                    const std::wstring& arguments = {}) {
    IShellLinkW* link = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW,
                                reinterpret_cast<void**>(&link)))) {
        return false;
    }
    link->SetPath(target.c_str());
    if (!arguments.empty()) {
        link->SetArguments(arguments.c_str());
    }
    link->SetDescription(description.c_str());
    link->SetWorkingDirectory(DirectoryOf(target).c_str());
    link->SetIconLocation(target.c_str(), 0);
    IPersistFile* file = nullptr;
    bool ok = false;
    if (SUCCEEDED(link->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&file)))) {
        ok = SUCCEEDED(file->Save(lnkPath.c_str(), TRUE));
        file->Release();
    }
    link->Release();
    return ok;
}

bool SetRegString(HKEY key, const wchar_t* name, const std::wstring& value) {
    return RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()),
                          static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

bool SetRegDword(HKEY key, const wchar_t* name, DWORD value) {
    return RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value))
            == ERROR_SUCCESS;
}

bool WriteUninstallEntry(const std::wstring& installDir) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, kUninstallKey, 0, nullptr, 0, KEY_WRITE | KEY_WOW64_64KEY, nullptr, &key,
                        nullptr) != ERROR_SUCCESS) {
        return false;
    }
    const std::wstring uninstaller = JoinPath(installDir, kUninstallerName);
    const std::wstring tray = JoinPath(installDir, L"vircam_tray.exe");
    bool ok = true;
    ok = SetRegString(key, L"DisplayName", L"VirCam") && ok;
    ok = SetRegString(key, L"DisplayVersion", VIRCAM_VERSION_WIDE) && ok;
    ok = SetRegString(key, L"Publisher", L"VirCam") && ok;
    ok = SetRegString(key, L"InstallLocation", installDir) && ok;
    ok = SetRegString(key, L"DisplayIcon", tray) && ok;
    ok = SetRegString(key, L"UninstallString", Quote(uninstaller) + L" /uninstall") && ok;
    ok = SetRegString(key, L"QuietUninstallString", Quote(uninstaller) + L" /uninstall /S") && ok;
    ok = SetRegDword(key, L"NoModify", 1) && ok;
    ok = SetRegDword(key, L"NoRepair", 1) && ok;
    RegCloseKey(key);
    return ok;
}

// ---- install / uninstall ------------------------------------------------------------------------

bool InstallProduct(const std::wstring& installDir, const std::wstring& payloadDir, bool autostart, bool desktop,
                    const Progress& progress, std::wstring& error) {
    progress(3, L"正在检查系统版本…");
    const DWORD build = WindowsBuildNumber();
    Log(L"install: build=%lu dir=%ls payload=%ls autostart=%d desktop=%d", build, installDir.c_str(),
        payloadDir.c_str(), autostart ? 1 : 0, desktop ? 1 : 0);
    if (build < kMinWindowsBuild) {
        error = L"VirCam 需要 Windows 11（build 22000 及以上）。当前系统 build：" + std::to_wstring(build) + L"。";
        return false;
    }

    progress(8, L"正在检查安装文件…");
    if (!ValidatePayload(payloadDir, error)) {
        return false;
    }

    progress(15, L"正在停止运行中的 VirCam…");
    if (!StopRunningTray()) {
        error = L"无法停止正在运行的 VirCam。\n请先从任务栏通知区域退出 VirCam，然后重试安装。";
        return false;
    }

    progress(18, L"正在准备替换虚拟摄像头组件…");
    FrameServerGuard frameServer;

    progress(22, L"正在复制程序文件…");
    if (!EnsureDirectory(installDir)) {
        error = L"无法创建安装目录：\n" + installDir + L"\n" + LastErrorText(GetLastError());
        return false;
    }
    for (const PayloadFile& file : kPayloadFiles) {
        const std::wstring source = JoinPath(payloadDir, file.name);
        if (!FileExists(source)) {
            if (file.required) {
                error = L"缺少安装文件：" + source;
                return false;
            }
            continue;
        }
        const std::wstring destination = JoinPath(installDir, file.name);
        if (!CopyFileRetry(source, destination)) {
            error = L"复制文件失败：\n" + std::wstring(file.name)
                    + L"\n请确认没有其他程序占用该文件，然后重试。";
            return false;
        }
    }
    const std::wstring self = ExePath();
    const std::wstring installedUninstaller = JoinPath(installDir, kUninstallerName);
    if (!SamePath(self, installedUninstaller) && !CopyFileRetry(self, installedUninstaller)) {
        error = L"无法写入卸载程序：\n" + installedUninstaller;
        return false;
    }

    progress(58, L"正在注册虚拟摄像头…");
    HRESULT hr = E_FAIL;
    const std::wstring dllPath = JoinPath(installDir, L"vircam_source.dll");
    if (!CallDllServer(dllPath, true, hr)) {
        wchar_t code[32] = {};
        swprintf(code, 32, L"0x%08X", static_cast<unsigned>(hr));
        error = L"注册虚拟摄像头组件失败（" + std::wstring(code) + L"）。\n请确认以管理员身份运行安装程序：" + dllPath;
        return false;
    }
    frameServer.Resume();

    progress(72, L"正在创建快捷方式…");
    const std::wstring tray = JoinPath(installDir, L"vircam_tray.exe");
    const std::wstring shortcut = StartMenuShortcutPath();
    if (shortcut.empty() || !CreateShortcut(shortcut, tray, L"VirCam 虚拟摄像头")) {
        error = L"无法创建开始菜单快捷方式。";
        return false;
    }
    if (desktop) {
        const std::wstring desktopShortcut = CommonDesktopShortcutPath();
        if (desktopShortcut.empty()
                || !CreateShortcut(desktopShortcut, tray, L"打开 VirCam 预览与控制面板", L"--preview")) {
            error = L"无法创建桌面快捷方式。";
            return false;
        }
    }

    progress(82, autostart ? L"正在设置开机自启动…" : L"正在更新开机自启动设置…");
    if (!SetAutostart(autostart, tray)) {
        error = L"无法更新开机自启动设置，请检查当前用户注册表权限。";
        return false;
    }

    progress(92, L"正在写入卸载信息…");
    if (!WriteUninstallEntry(installDir)) {
        error = L"无法写入卸载信息（HKLM\\Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\VirCam）。";
        return false;
    }

    progress(100, L"安装完成。");
    Log(L"install succeeded");
    return true;
}

bool UninstallProduct(const std::wstring& installDir, const Progress& progress, std::wstring& error) {
    Log(L"uninstall: dir=%ls", installDir.c_str());

    progress(12, L"正在停止运行中的 VirCam…");
    if (!StopRunningTray()) {
        error = L"无法停止正在运行的 VirCam。\n请先从任务栏通知区域退出 VirCam，然后重试卸载。";
        return false;
    }

    progress(18, L"正在准备移除虚拟摄像头组件…");
    FrameServerGuard frameServer;

    progress(25, L"正在注销虚拟摄像头…");
    const std::wstring dllPath = JoinPath(installDir, L"vircam_source.dll");
    if (FileExists(dllPath)) {
        HRESULT hr = E_FAIL;
        if (!CallDllServer(dllPath, false, hr)) {
            wchar_t code[32] = {};
            swprintf(code, 32, L"0x%08X", static_cast<unsigned>(hr));
            error = L"注销虚拟摄像头组件失败（" + std::wstring(code) + L"）。\n请确认以管理员身份运行卸载程序。";
            return false;
        }
    }

    progress(42, L"正在移除快捷方式和注册表项…");
    if (!SetAutostart(false)) {
        error = L"无法移除开机自启动设置，请检查当前用户注册表权限。";
        return false;
    }
    const std::wstring startShortcut = StartMenuShortcutPath();
    if (!startShortcut.empty()) {
        DeleteFileW(startShortcut.c_str());
    }
    const std::wstring desktopShortcut = CommonDesktopShortcutPath();
    if (!desktopShortcut.empty()) {
        DeleteFileW(desktopShortcut.c_str());
    }
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, kUninstallKey);

    progress(66, L"正在删除程序文件…");
    DeleteTree(installDir);

    progress(86, L"正在清理日志…");
    wchar_t programData[MAX_PATH] = {};
    const DWORD length = GetEnvironmentVariableW(L"ProgramData", programData, MAX_PATH);
    if (length > 0 && length < MAX_PATH) {
        DeleteTree(JoinPath(std::wstring(programData, length), L"VirCam"));
    }
    frameServer.Resume();

    progress(100, L"卸载完成。");
    Log(L"uninstall succeeded");
    return true;
}

// ---- GUI ----------------------------------------------------------------------------------------

struct DialogState {
    std::wstring installDir;
    std::wstring payloadDir;
    bool uninstall = false;
    bool desktop = false;
    bool finished = false;
    HFONT titleFont = nullptr;
    HFONT subtitleFont = nullptr;
};

HFONT CreateUiFont(int pointSize, int weight) {
    HDC dc = GetDC(nullptr);
    const int dpi = dc != nullptr ? GetDeviceCaps(dc, LOGPIXELSY) : 96;
    if (dc != nullptr) {
        ReleaseDC(nullptr, dc);
    }
    return CreateFontW(-MulDiv(pointSize, dpi, 72), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                       L"Microsoft YaHei UI");
}

void LaunchTray(const std::wstring& trayPath) {
    const std::wstring parameters = Quote(trayPath);
    // explorer.exe hands the request to the already-running, non-elevated shell so the tray does not
    // inherit the installer's administrator token.
    const HINSTANCE result = ShellExecuteW(nullptr, L"open", L"explorer.exe", parameters.c_str(), nullptr,
                                           SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(result) <= 32) {
        ShellExecuteW(nullptr, L"open", trayPath.c_str(), nullptr, DirectoryOf(trayPath).c_str(), SW_SHOWNORMAL);
    }
}

int CALLBACK BrowseDirProc(HWND hwnd, UINT message, LPARAM, LPARAM lParam) {
    if (message == BFFM_INITIALIZED) {
        const auto* state = reinterpret_cast<const DialogState*>(lParam);
        std::wstring initial = state != nullptr ? state->installDir : DefaultInstallDir();
        while (!initial.empty() && !DirExists(initial) && initial.size() > 3) {
            const size_t slash = initial.find_last_of(L"\\/");
            if (slash == std::wstring::npos || slash <= 2) {
                break;
            }
            initial = initial.substr(0, slash);
        }
        if (!initial.empty()) {
            SendMessageW(hwnd, BFFM_SETSELECTIONW, TRUE, reinterpret_cast<LPARAM>(initial.c_str()));
        }
    }
    return 0;
}

bool ResolveChosenDir(HWND hwnd, std::wstring& dir, std::wstring& error) {
    wchar_t buffer[1024] = {};
    GetDlgItemTextW(hwnd, IDC_SETUP_DIR, buffer, static_cast<int>(std::size(buffer)));
    const std::wstring raw = buffer;
    // Check before NormalizeDirectory: GetFullPathNameW would silently resolve a relative path
    // against the setup executable's working directory.
    const bool absolute = raw.size() >= 3 && raw[1] == L':' && (raw[2] == L'\\' || raw[2] == L'/');
    if (!absolute) {
        error = L"请填写完整的安装路径（含盘符），例如 C:\\Program Files\\VirCam。";
        return false;
    }
    dir = NormalizeDirectory(raw);
    if (SamePath(dir, g_options.payloadDir)) {
        error = L"安装路径不能与安装包内的 payload 目录相同。";
        return false;
    }
    return true;
}

INT_PTR CALLBACK SetupProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<DialogState*>(GetWindowLongPtrW(hwnd, DWLP_USER));
    switch (message) {
    case WM_INITDIALOG: {
        state = reinterpret_cast<DialogState*>(lParam);
        SetWindowLongPtrW(hwnd, DWLP_USER, lParam);
        state->titleFont = CreateUiFont(16, FW_BOLD);
        state->subtitleFont = CreateUiFont(9, FW_SEMIBOLD);
        if (state->titleFont) {
            SendDlgItemMessageW(hwnd, IDC_SETUP_TITLE, WM_SETFONT, reinterpret_cast<WPARAM>(state->titleFont), TRUE);
        }
        if (state->subtitleFont) {
            SendDlgItemMessageW(hwnd, IDC_SETUP_SUBTITLE, WM_SETFONT, reinterpret_cast<WPARAM>(state->subtitleFont),
                                TRUE);
        }
        RECT work{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        RECT window{};
        GetWindowRect(hwnd, &window);
        const int width = window.right - window.left;
        const int height = window.bottom - window.top;
        SetWindowPos(hwnd, nullptr, work.left + (work.right - work.left - width) / 2,
                     work.top + (work.bottom - work.top - height) / 2, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
        SendDlgItemMessageW(hwnd, IDC_SETUP_PROGRESS, PBM_SETRANGE32, 0, 100);

        if (state->uninstall) {
            SetWindowTextW(hwnd, L"卸载 VirCam");
            SetDlgItemTextW(hwnd, IDC_SETUP_TITLE, L"卸载 VirCam");
            SetDlgItemTextW(hwnd, IDC_SETUP_SUBTITLE, L"移除电脑端程序、虚拟摄像头注册和开机自启设置");
            const std::wstring body = L"将从以下位置卸载 VirCam：\n" + state->installDir
                    + L"\n\n手机上的 VirCam App 不会被自动卸载，可在手机上自行卸载。";
            SetDlgItemTextW(hwnd, IDC_SETUP_BODY, body.c_str());
            ShowWindow(GetDlgItem(hwnd, IDC_SETUP_AUTOSTART), SW_HIDE);
            ShowWindow(GetDlgItem(hwnd, IDC_SETUP_DIR_LABEL), SW_HIDE);
            ShowWindow(GetDlgItem(hwnd, IDC_SETUP_DIR), SW_HIDE);
            ShowWindow(GetDlgItem(hwnd, IDC_SETUP_BROWSE), SW_HIDE);
            ShowWindow(GetDlgItem(hwnd, IDC_SETUP_DESKTOP), SW_HIDE);
            SetDlgItemTextW(hwnd, IDOK, L"卸载");
            SetDlgItemTextW(hwnd, IDC_SETUP_STATUS, L"点击“卸载”开始。");
        } else {
            SetWindowTextW(hwnd, L"安装 VirCam");
            SetDlgItemTextW(hwnd, IDC_SETUP_DIR, state->installDir.c_str());
            const bool autostart = IsAutostartEnabled();
            CheckDlgButton(hwnd, IDC_SETUP_AUTOSTART, autostart ? BST_CHECKED : BST_UNCHECKED);
            const bool desktop = g_options.desktopSet ? g_options.desktop : true;
            CheckDlgButton(hwnd, IDC_SETUP_DESKTOP, desktop ? BST_CHECKED : BST_UNCHECKED);
            SetDlgItemTextW(hwnd, IDC_SETUP_BODY,
                            L"安装内容：虚拟摄像头组件、托盘程序和 ADB 工具。\n"
                            L"手机端 App 需单独安装随包提供的 VirCam-Android.apk。");
            std::wstring error;
            if (WindowsBuildNumber() < kMinWindowsBuild) {
                SetDlgItemTextW(hwnd, IDC_SETUP_BODY,
                                L"VirCam 需要 Windows 11（build 22000 及以上）。\n当前系统版本不满足要求，无法安装。");
                SetDlgItemTextW(hwnd, IDC_SETUP_STATUS, L"系统版本不满足要求。");
                EnableWindow(GetDlgItem(hwnd, IDOK), FALSE);
            } else if (!ValidatePayload(state->payloadDir, error)) {
                SetDlgItemTextW(hwnd, IDC_SETUP_BODY, error.c_str());
                SetDlgItemTextW(hwnd, IDC_SETUP_STATUS, L"安装文件不完整，无法继续。");
                EnableWindow(GetDlgItem(hwnd, IDOK), FALSE);
                MessageBoxW(hwnd, error.c_str(), L"VirCam", MB_ICONERROR | MB_OK);
            } else {
                SetDlgItemTextW(hwnd, IDC_SETUP_STATUS,
                                L"点击“安装”开始。安装程序会自动关闭正在运行的 VirCam。");
            }
        }
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(wParam) == IDC_SETUP_BROWSE && state != nullptr) {
            BROWSEINFOW info{};
            info.hwndOwner = hwnd;
            info.lpszTitle = L"选择 VirCam 安装文件夹";
            info.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
            info.lpfn = BrowseDirProc;
            info.lParam = reinterpret_cast<LPARAM>(state);
            PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&info);
            if (pidl != nullptr) {
                wchar_t path[MAX_PATH] = {};
                if (SHGetPathFromIDListW(pidl, path)) {
                    SetDlgItemTextW(hwnd, IDC_SETUP_DIR, path);
                }
                CoTaskMemFree(pidl);
            }
            return TRUE;
        }
        if (LOWORD(wParam) == IDOK && state != nullptr) {
            if (state->finished) {
                if (!state->uninstall && IsDlgButtonChecked(hwnd, IDC_SETUP_RUN) == BST_CHECKED) {
                    LaunchTray(JoinPath(state->installDir, L"vircam_tray.exe"));
                }
                EndDialog(hwnd, IDOK);
                return TRUE;
            }
            HWND primary = GetDlgItem(hwnd, IDOK);
            HWND cancel = GetDlgItem(hwnd, IDCANCEL);
            HWND dirEdit = GetDlgItem(hwnd, IDC_SETUP_DIR);
            HWND browse = GetDlgItem(hwnd, IDC_SETUP_BROWSE);
            HWND progressBar = GetDlgItem(hwnd, IDC_SETUP_PROGRESS);
            if (!state->uninstall) {
                std::wstring pathError;
                if (!ResolveChosenDir(hwnd, state->installDir, pathError)) {
                    MessageBoxW(hwnd, pathError.c_str(), L"VirCam", MB_ICONWARNING | MB_OK);
                    SetFocus(dirEdit);
                    return TRUE;
                }
            }
            EnableWindow(dirEdit, FALSE);
            EnableWindow(browse, FALSE);
            EnableWindow(primary, FALSE);
            EnableWindow(cancel, FALSE);
            ShowWindow(progressBar, SW_SHOW);
            SendDlgItemMessageW(hwnd, IDC_SETUP_PROGRESS, PBM_SETPOS, 0, 0);
            UpdateWindow(hwnd);

            const Progress progress = [hwnd](int percent, const std::wstring& text) {
                SendDlgItemMessageW(hwnd, IDC_SETUP_PROGRESS, PBM_SETPOS, static_cast<WPARAM>(percent), 0);
                SetDlgItemTextW(hwnd, IDC_SETUP_STATUS, text.c_str());
                UpdateWindow(hwnd);
                Log(L"%d%% %ls", percent, text.c_str());
            };
            std::wstring error;
            const bool ok = state->uninstall
                    ? UninstallProduct(state->installDir, progress, error)
                    : InstallProduct(state->installDir, state->payloadDir,
                                     IsDlgButtonChecked(hwnd, IDC_SETUP_AUTOSTART) == BST_CHECKED,
                                     IsDlgButtonChecked(hwnd, IDC_SETUP_DESKTOP) == BST_CHECKED, progress, error);
            if (!ok) {
                Log(L"failed: %ls", error.c_str());
                ShowWindow(progressBar, SW_HIDE);
                SetDlgItemTextW(hwnd, IDC_SETUP_STATUS, L"操作失败，请根据提示处理后重试。");
                EnableWindow(dirEdit, TRUE);
                EnableWindow(browse, TRUE);
                EnableWindow(primary, TRUE);
                EnableWindow(cancel, TRUE);
                SetDlgItemTextW(hwnd, IDOK, L"重试");
                MessageBoxW(hwnd, error.c_str(), L"VirCam", MB_ICONERROR | MB_OK);
                SetFocus(primary);
                return TRUE;
            }

            state->finished = true;
            ShowWindow(progressBar, SW_HIDE);
            ShowWindow(GetDlgItem(hwnd, IDC_SETUP_AUTOSTART), SW_HIDE);
            ShowWindow(GetDlgItem(hwnd, IDC_SETUP_DIR_LABEL), SW_HIDE);
            ShowWindow(dirEdit, SW_HIDE);
            ShowWindow(browse, SW_HIDE);
            ShowWindow(GetDlgItem(hwnd, IDC_SETUP_DESKTOP), SW_HIDE);
            ShowWindow(cancel, SW_HIDE);
            SetDlgItemTextW(hwnd, IDOK, L"完成");
            if (state->uninstall) {
                SetDlgItemTextW(hwnd, IDC_SETUP_BODY,
                                L"VirCam 已从电脑移除。\n\n手机上的 VirCam App 仍保留，可在手机上自行卸载。");
                SetDlgItemTextW(hwnd, IDC_SETUP_STATUS, L"卸载完成。");
            } else {
                SetDlgItemTextW(hwnd, IDC_SETUP_BODY,
                                L"VirCam 已成功安装。\n\n请先在手机上安装随包提供的 VirCam-Android.apk，"
                                L"再将手机连接到电脑，VirCam 会启动手机端 App 并开始推流。\n\n"
                                L"可在开始菜单中找到 VirCam，或右键任务栏通知区域的图标修改设置。");
                SetDlgItemTextW(hwnd, IDC_SETUP_STATUS, L"安装完成。");
                ShowWindow(GetDlgItem(hwnd, IDC_SETUP_RUN), SW_SHOW);
                CheckDlgButton(hwnd, IDC_SETUP_RUN, BST_CHECKED);
            }
            EnableWindow(primary, TRUE);
            SetFocus(primary);
            return TRUE;
        }
        if (LOWORD(wParam) == IDCANCEL) {
            EndDialog(hwnd, IDCANCEL);
            return TRUE;
        }
        break;
    case WM_CLOSE:
        EndDialog(hwnd, IDCANCEL);
        return TRUE;
    case WM_DESTROY:
        if (state != nullptr) {
            if (state->titleFont) {
                DeleteObject(state->titleFont);
                state->titleFont = nullptr;
            }
            if (state->subtitleFont) {
                DeleteObject(state->subtitleFont);
                state->subtitleFont = nullptr;
            }
        }
        return TRUE;
    default:
        break;
    }
    return FALSE;
}

// ---- command line / entry points ----------------------------------------------------------------

bool InitOptions(std::wstring& error) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv != nullptr) {
        for (int i = 1; i < argc; ++i) {
            const std::wstring argument = argv[i];
            if (_wcsicmp(argument.c_str(), L"/S") == 0) {
                g_options.silent = true;
            } else if (_wcsicmp(argument.c_str(), L"/uninstall") == 0) {
                g_options.uninstall = true;
            } else if (_wcsicmp(argument.c_str(), L"/fromtemp") == 0) {
                g_options.fromTemp = true;
            } else if (_wcsicmp(argument.c_str(), L"/selfdelete") == 0) {
                g_options.selfDelete = true;
            } else if (argument.rfind(L"/WAITPID=", 0) == 0) {
                g_options.waitPid = static_cast<DWORD>(wcstoul(argument.c_str() + 9, nullptr, 10));
            } else if (_wcsicmp(argument.c_str(), L"/autostart") == 0) {
                g_options.autostart = true;
                g_options.autostartSet = true;
            } else if (_wcsicmp(argument.c_str(), L"/noautostart") == 0) {
                g_options.autostart = false;
                g_options.autostartSet = true;
            } else if (_wcsicmp(argument.c_str(), L"/desktop") == 0) {
                g_options.desktop = true;
                g_options.desktopSet = true;
            } else if (_wcsicmp(argument.c_str(), L"/nodesktop") == 0) {
                g_options.desktop = false;
                g_options.desktopSet = true;
            } else if (argument.rfind(L"/DIR=", 0) == 0) {
                g_options.installDir = argument.substr(5);
            } else if (argument.rfind(L"/PAYLOAD=", 0) == 0) {
                g_options.payloadDir = argument.substr(9);
            } else if (argument.rfind(L"/LOG=", 0) == 0) {
                g_options.logPath = argument.substr(5);
            }
        }
        LocalFree(argv);
    }

    if (g_options.payloadDir.empty()) {
        g_options.payloadDir = JoinPath(DirectoryOf(ExePath()), L"payload");
    }
    g_options.payloadDir = NormalizeDirectory(g_options.payloadDir);
    if (g_options.installDir.empty()) {
        if (g_options.uninstall && _wcsicmp(FileNameOf(ExePath()).c_str(), kUninstallerName) == 0) {
            // Running the installed uninstall.exe: its own directory is the installation to remove.
            g_options.installDir = DirectoryOf(ExePath());
        } else {
            g_options.installDir = DefaultInstallDir();
        }
    }
    g_options.installDir = NormalizeDirectory(g_options.installDir);
    if (g_options.installDir.empty()) {
        error = L"安装目录无效。";
        return false;
    }
    if (!g_options.logPath.empty()) {
        g_options.logPath = FullPath(g_options.logPath);
    }
    if (!g_options.autostartSet) {
        g_options.autostart = IsAutostartEnabled();
    }
    return true;
}

// The installed uninstall.exe cannot delete itself, so relaunch a copy from %TEMP%.
bool RelaunchUninstallerFromTemp(int& exitCode) {
    const std::wstring self = ExePath();
    const std::wstring selfDir = NormalizeDirectory(DirectoryOf(self));
    if (!g_options.uninstall || g_options.fromTemp || !SamePath(selfDir, g_options.installDir)) {
        return false;
    }
    wchar_t tempDir[MAX_PATH] = {};
    const DWORD length = GetTempPathW(MAX_PATH, tempDir);
    if (length == 0 || length >= MAX_PATH) {
        return false;
    }
    const std::wstring tempExe = JoinPath(std::wstring(tempDir, length),
                                          L"VirCam-uninstall-" + std::to_wstring(GetCurrentProcessId()) + L".exe");
    if (!CopyFileW(self.c_str(), tempExe.c_str(), FALSE)) {
        return false;
    }
    std::wstring commandLine = Quote(tempExe) + L" /uninstall /fromtemp /DIR=" + Quote(g_options.installDir);
    if (g_options.silent) {
        commandLine += L" /S";
    }
    if (!g_options.logPath.empty()) {
        commandLine += L" /LOG=" + Quote(g_options.logPath);
    }
    std::vector<wchar_t> mutableCommand(commandLine.begin(), commandLine.end());
    mutableCommand.push_back(L'\0');
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(tempExe.c_str(), mutableCommand.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                        &startup, &process)) {
        DeleteFileW(tempExe.c_str());
        return false;
    }
    if (g_options.silent) {
        WaitForSingleObject(process.hProcess, INFINITE);
        DWORD code = 1;
        GetExitCodeProcess(process.hProcess, &code);
        exitCode = static_cast<int>(code);
        if (code == 0 && DirExists(g_options.installDir)) {
            // The waiting parent is still holding <installDir>\uninstall.exe open. Leave a tiny helper
            // copy in %TEMP% that removes the remaining files once this process has exited.
            const std::wstring helper = JoinPath(std::wstring(tempDir, length),
                                                 L"VirCam-finalize-" + std::to_wstring(GetCurrentProcessId()) + L".exe");
            if (CopyFileW(self.c_str(), helper.c_str(), FALSE)) {
                std::wstring helperCommand = Quote(helper) + L" /selfdelete /waitpid="
                        + std::to_wstring(GetCurrentProcessId()) + L" /DIR=" + Quote(g_options.installDir);
                std::vector<wchar_t> mutableHelper(helperCommand.begin(), helperCommand.end());
                mutableHelper.push_back(L'\0');
                STARTUPINFOW helperStartup{};
                helperStartup.cb = sizeof(helperStartup);
                PROCESS_INFORMATION helperProcess{};
                if (CreateProcessW(helper.c_str(), mutableHelper.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                                   &helperStartup, &helperProcess)) {
                    CloseHandle(helperProcess.hThread);
                    CloseHandle(helperProcess.hProcess);
                }
            }
        }
    } else {
        exitCode = 0;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    MoveFileExW(tempExe.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
    return true;
}

bool RunSilent() {
    const Progress progress = [](int percent, const std::wstring& text) {
        Log(L"%d%% %ls", percent, text.c_str());
    };
    std::wstring error;
    bool ok = false;
    if (g_options.uninstall) {
        ok = UninstallProduct(g_options.installDir, progress, error);
    } else {
        ok = InstallProduct(g_options.installDir, g_options.payloadDir, g_options.autostart, g_options.desktop,
                            progress, error);
    }
    if (!ok) {
        Log(L"failed: %ls", error.c_str());
    } else {
        Log(L"done: %ls", g_options.uninstall ? L"uninstall" : L"install");
    }
    return ok;
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    std::wstring error;
    if (!InitOptions(error)) {
        MessageBoxW(nullptr, error.c_str(), L"VirCam", MB_ICONERROR | MB_OK);
        return 1;
    }

    int relaunchExit = 0;
    if (g_options.selfDelete) {
        if (g_options.waitPid != 0) {
            HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, g_options.waitPid);
            if (parent != nullptr) {
                WaitForSingleObject(parent, 10000);
                CloseHandle(parent);
            }
        }
        DeleteTree(g_options.installDir);
        const std::wstring self = ExePath();
        if (!self.empty()) {
            MoveFileExW(self.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
        }
        return 0;
    }
    if (RelaunchUninstallerFromTemp(relaunchExit)) {
        return relaunchExit;
    }

    OpenLog();
    Log(L"VirCam setup %ls: silent=%d uninstall=%d installDir=%ls payload=%ls", VIRCAM_VERSION_WIDE,
        g_options.silent ? 1 : 0, g_options.uninstall ? 1 : 0, g_options.installDir.c_str(),
        g_options.payloadDir.c_str());

    INITCOMMONCONTROLSEX commonControls{sizeof(commonControls), ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&commonControls);
    const HRESULT comResult = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    if (g_options.silent) {
        const bool ok = RunSilent();
        if (SUCCEEDED(comResult)) {
            CoUninitialize();
        }
        CloseLog();
        return ok ? 0 : 1;
    }

    DialogState state;
    state.installDir = g_options.installDir;
    state.payloadDir = g_options.payloadDir;
    state.uninstall = g_options.uninstall;
    const INT_PTR result = DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_SETUP), nullptr, SetupProc,
                                           reinterpret_cast<LPARAM>(&state));
    if (SUCCEEDED(comResult)) {
        CoUninitialize();
    }
    CloseLog();
    return result == static_cast<INT_PTR>(-1) ? 1 : 0;
}
