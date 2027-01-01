// VirCam tray app: a notification-area icon that runs the HostEngine in the background, plus a
// preview window showing the phone camera picture. Left click (or the menu) toggles the preview.
//
//   vircam_tray [--adb <adb.exe>]
#include <algorithm>
#include <atomic>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>
#include <shellapi.h>
#include <objbase.h>

#include "core/autostart.h"
#include "core/host_engine.h"
#include "tray/guide_dialog.h"
#include "tray/tray_resources.h"

using namespace vircam;

namespace {

constexpr UINT WM_APP_TRAY = WM_APP + 1;
constexpr UINT WM_APP_STATUS = WM_APP + 2;
constexpr UINT WM_APP_FRAME = WM_APP + 3;
constexpr UINT WM_APP_GUIDE = WM_APP + 4;

constexpr UINT kMenuTogglePreview = 101;
constexpr UINT kMenuSwitchCamera = 102;
constexpr UINT kMenuReconnect = 103;
constexpr UINT kMenuExit = 104;
constexpr UINT kMenuMirror = 105;
constexpr UINT kMenuConnectionGuide = 106;
constexpr UINT kMenuAutostart = 107;
constexpr UINT kMenuResolutionFirst = 110;   // 110 + index into kResolutions
constexpr UINT kMenuBitrateFirst = 120;      // 120 + index into kBitrates
constexpr UINT kMenuOrientationFirst = 130;  // 130 + index into kOrientations
constexpr UINT kIconId = IDI_VIRCAM;

struct Resolution { const wchar_t* label; uint32_t width; uint32_t height; };
const Resolution kResolutions[] = {
    {L"1920 × 1080", 1920, 1080}, {L"1440 × 1080（4:3）", 1440, 1080}, {L"1280 × 720", 1280, 720}, {L"640 × 480（4:3）", 640, 480},
};
struct Bitrate { const wchar_t* label; uint32_t kbps; };
const Bitrate kBitrates[] = {
    {L"自动", 0}, {L"4 Mbps", 4000}, {L"8 Mbps", 8000}, {L"16 Mbps", 16000},
};
struct Orientation { const wchar_t* label; int degrees; };
const Orientation kOrientations[] = {
    {L"自动（跟随手机方向）", -1}, {L"竖屏正向", 0}, {L"横屏（顶部朝右）", 90}, {L"竖屏倒置", 180}, {L"横屏（顶部朝左）", 270},
};

HINSTANCE g_instance = nullptr;
HWND g_mainWindow = nullptr;
HWND g_previewWindow = nullptr;
NOTIFYICONDATAW g_nid{};
UINT g_taskbarCreated = 0;
bool g_trayAdded = false;
WCHAR g_trayTip[128] = L"";

HostEngine* g_engine = nullptr;
std::mutex g_statusMutex;
HostStatus g_status;

std::mutex g_frameMutex;
std::vector<uint8_t> g_frame; // BGRA, top-down
int g_frameWidth = 0;
int g_frameHeight = 0;
std::atomic<bool> g_previewVisible{false};
std::string g_adbPath;

std::wstring ExePath();

HostStatus CurrentStatus() {
    std::lock_guard<std::mutex> lock(g_statusMutex);
    return g_status;
}

std::wstring Widen(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring result(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), result.data(), length);
    return result;
}

// ---- tray icon ----------------------------------------------------------------------------------

std::wstring BuildTooltip(const HostStatus& s) {
    std::wstring text = L"VirCam";
    switch (s.state) {
    case HostStatus::State::Starting:
        text += L" — 正在启动…";
        break;
    case HostStatus::State::NoPhone:
        text += L" — 等待手机（连接 USB 并允许 USB 调试）";
        break;
    case HostStatus::State::Connecting:
        text += L" — 正在连接手机…";
        break;
    case HostStatus::State::Streaming: {
        wchar_t buffer[96];
        swprintf(buffer, 96, L" — %u×%u · %u fps%s%s", s.width, s.height, s.fps, s.mirror ? L" · 镜像" : L"",
                 s.consumers > 0 ? L" · 使用中" : L"");
        text += buffer;
        break;
    }
    case HostStatus::State::Stopped:
        text += L" — 已停止";
        break;
    case HostStatus::State::Error:
        text += L" — 出错：" + Widen(s.detail);
        break;
    }
    if (text.size() > 127) {
        text.resize(127);
    }
    return text;
}

void UpdateTray(const HostStatus& status) {
    const std::wstring tip = BuildTooltip(status);
    if (tip == g_trayTip) {
        return;
    }
    wcscpy_s(g_trayTip, tip.c_str());
    wcscpy_s(g_nid.szTip, tip.c_str());
    if (g_trayAdded) {
        Shell_NotifyIconW(NIM_MODIFY, &g_nid);
    }
}

void AddTrayIcon() {
    g_nid = {};
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = g_mainWindow;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_APP_TRAY;
    g_nid.hIcon = LoadIconW(g_instance, MAKEINTRESOURCEW(kIconId));
    if (!g_nid.hIcon) {
        g_nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    }
    wcscpy_s(g_nid.szTip, L"VirCam");
    Shell_NotifyIconW(NIM_ADD, &g_nid);
    g_trayAdded = true;
    g_trayTip[0] = L'\0'; // force the tooltip refresh
    UpdateTray(CurrentStatus());
}

// ---- preview window -----------------------------------------------------------------------------

void SetPreviewVisible(bool visible) {
    g_previewVisible = visible;
    if (g_engine) {
        g_engine->SetPreviewEnabled(visible);
    }
    if (visible) {
        ShowWindow(g_previewWindow, SW_SHOW);
        SetForegroundWindow(g_previewWindow);
    } else {
        ShowWindow(g_previewWindow, SW_HIDE);
    }
    InvalidateRect(g_previewWindow, nullptr, FALSE);
}

void TogglePreview() {
    SetPreviewVisible(!g_previewVisible);
}

void PaintPreview(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(hwnd, &ps);
    RECT client;
    GetClientRect(hwnd, &client);
    const int width = client.right - client.left;
    const int height = client.bottom - client.top;

    // Double-buffered so the 30 fps frames do not flicker.
    HDC memory = CreateCompatibleDC(dc);
    HBITMAP bitmap = CreateCompatibleBitmap(dc, width, height);
    HGDIOBJ oldBitmap = SelectObject(memory, bitmap);
    RECT full{0, 0, width, height};
    FillRect(memory, &full, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));

    bool drew = false;
    {
        std::lock_guard<std::mutex> lock(g_frameMutex);
        if (!g_frame.empty() && g_frameWidth > 0 && g_frameHeight > 0) {
            const double scale = std::min(static_cast<double>(width) / g_frameWidth,
                                          static_cast<double>(height) / g_frameHeight);
            const int targetWidth = std::max(1, static_cast<int>(g_frameWidth * scale));
            const int targetHeight = std::max(1, static_cast<int>(g_frameHeight * scale));
            const int left = (width - targetWidth) / 2;
            const int top = (height - targetHeight) / 2;

            BITMAPINFO info{};
            info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            info.bmiHeader.biWidth = g_frameWidth;
            info.bmiHeader.biHeight = -g_frameHeight; // top-down rows
            info.bmiHeader.biPlanes = 1;
            info.bmiHeader.biBitCount = 32;
            info.bmiHeader.biCompression = BI_RGB;
            SetStretchBltMode(memory, HALFTONE);
            SetBrushOrgEx(memory, 0, 0, nullptr);
            StretchDIBits(memory, left, top, targetWidth, targetHeight, 0, 0, g_frameWidth, g_frameHeight,
                          g_frame.data(), &info, DIB_RGB_COLORS, SRCCOPY);
            drew = true;
        }
    }
    if (!drew) {
        const HostStatus status = CurrentStatus();
        std::wstring text = L"正在等待手机画面…";
        switch (status.state) {
        case HostStatus::State::NoPhone:
            text = L"未检测到手机\n请用数据线连接手机，并在手机上允许 USB 调试";
            break;
        case HostStatus::State::Connecting:
            text = L"正在连接手机…";
            break;
        case HostStatus::State::Starting:
            text = L"正在启动…";
            break;
        case HostStatus::State::Error:
            text = L"出错了：" + Widen(status.detail);
            break;
        case HostStatus::State::Stopped:
            text = L"已停止";
            break;
        default:
            break;
        }
        SetBkMode(memory, TRANSPARENT);
        SetTextColor(memory, RGB(220, 220, 220));
        DrawTextW(memory, text.c_str(), -1, &full, DT_CENTER | DT_VCENTER | DT_WORDBREAK);
    }

    BitBlt(dc, 0, 0, width, height, memory, 0, 0, SRCCOPY);
    SelectObject(memory, oldBitmap);
    DeleteObject(bitmap);
    DeleteDC(memory);
    EndPaint(hwnd, &ps);
}

LRESULT CALLBACK PreviewWndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_APP_FRAME:
        if (g_previewVisible) {
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_CLOSE:
        SetPreviewVisible(false); // closing the preview only hides it; the tray keeps running
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        PaintPreview(hwnd);
        return 0;
    default:
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
}

// ---- tray menu and the hidden host window -------------------------------------------------------

template <size_t N>
void AppendChoices(HMENU parent, const wchar_t* title, UINT firstId, const wchar_t* const (&labels)[N], int current) {
    HMENU submenu = CreatePopupMenu();
    for (size_t i = 0; i < N; ++i) {
        AppendMenuW(submenu, MF_STRING | (static_cast<int>(i) == current ? MF_CHECKED : 0), firstId + static_cast<UINT>(i),
                    labels[i]);
    }
    AppendMenuW(parent, MF_POPUP, reinterpret_cast<UINT_PTR>(submenu), title);
}

// Applies a change to one picture setting chosen from the submenus; false when the id is not one of them.
bool ApplyMenuChoice(UINT id) {
    VideoSettings settings = g_engine ? g_engine->Settings() : LoadSettings();
    if (id >= kMenuResolutionFirst && id < kMenuResolutionFirst + std::size(kResolutions)) {
        settings.width = kResolutions[id - kMenuResolutionFirst].width;
        settings.height = kResolutions[id - kMenuResolutionFirst].height;
    } else if (id >= kMenuBitrateFirst && id < kMenuBitrateFirst + std::size(kBitrates)) {
        settings.bitrateKbps = kBitrates[id - kMenuBitrateFirst].kbps;
    } else if (id >= kMenuOrientationFirst && id < kMenuOrientationFirst + std::size(kOrientations)) {
        settings.orientation = kOrientations[id - kMenuOrientationFirst].degrees;
    } else {
        return false;
    }
    if (g_engine) {
        g_engine->ApplySettings(settings);
    }
    return true;
}

void ShowTrayMenu() {
    const HostStatus status = CurrentStatus();
    const VideoSettings settings = g_engine ? g_engine->Settings() : LoadSettings();
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING | (g_previewVisible ? MF_CHECKED : 0), kMenuTogglePreview, L"显示预览");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuSwitchCamera,
                status.facing == "front" ? L"切换到后置摄像头" : L"切换到前置摄像头");
    AppendMenuW(menu, MF_STRING | (settings.mirror ? MF_CHECKED : 0), kMenuMirror, L"镜像画面");

    int resolution = -1;
    for (size_t i = 0; i < std::size(kResolutions); ++i) {
        if (kResolutions[i].width == settings.width && kResolutions[i].height == settings.height) {
            resolution = static_cast<int>(i);
        }
    }
    int bitrate = -1;
    for (size_t i = 0; i < std::size(kBitrates); ++i) {
        if (kBitrates[i].kbps == settings.bitrateKbps) {
            bitrate = static_cast<int>(i);
        }
    }
    int orientation = -1;
    for (size_t i = 0; i < std::size(kOrientations); ++i) {
        if (kOrientations[i].degrees == settings.orientation) {
            orientation = static_cast<int>(i);
        }
    }
    const wchar_t* resolutionLabels[std::size(kResolutions)];
    for (size_t i = 0; i < std::size(kResolutions); ++i) {
        resolutionLabels[i] = kResolutions[i].label;
    }
    const wchar_t* bitrateLabels[std::size(kBitrates)];
    for (size_t i = 0; i < std::size(kBitrates); ++i) {
        bitrateLabels[i] = kBitrates[i].label;
    }
    const wchar_t* orientationLabels[std::size(kOrientations)];
    for (size_t i = 0; i < std::size(kOrientations); ++i) {
        orientationLabels[i] = kOrientations[i].label;
    }
    AppendChoices(menu, L"分辨率", kMenuResolutionFirst, resolutionLabels, resolution);
    AppendChoices(menu, L"码率", kMenuBitrateFirst, bitrateLabels, bitrate);
    AppendChoices(menu, L"画面方向", kMenuOrientationFirst, orientationLabels, orientation);

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuReconnect, L"重新连接手机");
    AppendMenuW(menu, MF_STRING, kMenuConnectionGuide, L"连接助手…");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (IsAutostartEnabled() ? MF_CHECKED : 0), kMenuAutostart, L"开机自启动");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuExit, L"退出");

    POINT point{};
    GetCursorPos(&point);
    SetForegroundWindow(g_mainWindow);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, point.x, point.y, 0, g_mainWindow, nullptr);
    DestroyMenu(menu);
    PostMessageW(g_mainWindow, WM_NULL, 0, 0);
}

LRESULT CALLBACK MainWndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == g_taskbarCreated) {
        g_trayAdded = false;
        AddTrayIcon(); // Explorer restarted: put the icon back
        return 0;
    }
    switch (message) {
    case WM_APP_GUIDE:
        ShowConnectionGuide(g_instance, g_adbPath);
        return 0;
    case WM_APP_TRAY:
        if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK) {
            TogglePreview();
        } else if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) {
            ShowTrayMenu();
        }
        return 0;
    case WM_COMMAND:
        if (ApplyMenuChoice(LOWORD(wParam))) {
            return 0;
        }
        switch (LOWORD(wParam)) {
        case kMenuTogglePreview:
            TogglePreview();
            return 0;
        case kMenuSwitchCamera: {
            const HostStatus status = CurrentStatus();
            if (g_engine) {
                g_engine->SwitchCamera(status.facing == "front" ? "back" : "front");
            }
            return 0;
        }
        case kMenuMirror:
            if (g_engine) {
                VideoSettings settings = g_engine->Settings();
                settings.mirror = !settings.mirror;
                g_engine->ApplySettings(settings);
            }
            return 0;
        case kMenuReconnect:
            if (g_engine) {
                g_engine->Reconnect();
            }
            return 0;
        case kMenuConnectionGuide:
            ShowConnectionGuide(g_instance, g_adbPath);
            return 0;
        case kMenuAutostart: {
            const bool enable = !IsAutostartEnabled();
            if (!SetAutostart(enable, ExePath())) {
                MessageBoxW(g_mainWindow, L"无法修改开机自启动设置，请检查注册表权限。", L"VirCam",
                            MB_ICONERROR | MB_OK);
            }
            return 0;
        }
        case kMenuExit:
            DestroyWindow(hwnd);
            return 0;
        default:
            break;
        }
        break;
    case WM_APP_STATUS: {
        const HostStatus status = CurrentStatus();
        UpdateTray(status);
        if (g_previewWindow) {
            std::wstring title = L"VirCam 预览";
            if (status.state == HostStatus::State::Streaming) {
                wchar_t buffer[64];
                swprintf(buffer, 64, L" — %u×%u · %u fps", status.width, status.height, status.fps);
                title += buffer;
            }
            SetWindowTextW(g_previewWindow, title.c_str());
            InvalidateRect(g_previewWindow, nullptr, FALSE);
        }
        return 0;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
}

// ---- notification helpers from the engine (called on the engine thread) --------------------------

void OnStatus(const HostStatus& status) {
    {
        std::lock_guard<std::mutex> lock(g_statusMutex);
        g_status = status;
    }
    PostMessageW(g_mainWindow, WM_APP_STATUS, 0, 0);
}

void OnPreview(const uint8_t* bgra, int width, int height) {
    const size_t bytes = static_cast<size_t>(width) * height * 4;
    {
        std::lock_guard<std::mutex> lock(g_frameMutex);
        g_frame.assign(bgra, bgra + bytes);
        g_frameWidth = width;
        g_frameHeight = height;
    }
    PostMessageW(g_previewWindow, WM_APP_FRAME, 0, 0);
}

// ---- options ------------------------------------------------------------------------------------

std::wstring ExePath() {
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    return path;
}

std::wstring ExeDirectory() {
    std::wstring path = ExePath();
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : path.substr(0, slash);
}

bool FileExistsW(const std::wstring& path) {
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

// True only the first time the tray starts for this Windows user; records that the guide was shown.
bool TakeFirstRunGuide() {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\VirCam", 0, nullptr, 0, KEY_READ | KEY_WRITE, nullptr, &key,
                        nullptr) != ERROR_SUCCESS) {
        return false;
    }
    DWORD value = 0;
    DWORD size = sizeof(value);
    DWORD type = 0;
    const bool first = RegQueryValueExW(key, L"GuideShown", nullptr, &type, reinterpret_cast<BYTE*>(&value), &size)
            != ERROR_SUCCESS;
    if (first) {
        const DWORD one = 1;
        RegSetValueExW(key, L"GuideShown", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&one), sizeof(one));
    }
    RegCloseKey(key);
    return first;
}

std::string Narrow(const std::wstring& text) {
    const int length = WideCharToMultiByte(CP_ACP, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string result(static_cast<size_t>(length), '\0');
    WideCharToMultiByte(CP_ACP, 0, text.c_str(), static_cast<int>(text.size()), result.data(), length, nullptr, nullptr);
    return result;
}

HostOptions DefaultOptions() {
    HostOptions options;
    options.video = LoadSettings();
    const std::wstring directory = ExeDirectory();
    const std::wstring localAdb = directory + L"\\adb.exe";
    if (FileExistsW(localAdb)) {
        options.adbPath = Narrow(localAdb);
    } else if (const char* local = std::getenv("LOCALAPPDATA")) {
        options.adbPath = std::string(local) + "\\Android\\Sdk\\platform-tools\\adb.exe";
    }
    return options;
}

void ApplyCommandLine(HostOptions& options) {
    int count = 0;
    LPWSTR* arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    if (arguments == nullptr) {
        return;
    }
    for (int i = 1; i + 1 < count; ++i) {
        if (wcscmp(arguments[i], L"--adb") == 0) {
            options.adbPath = Narrow(arguments[++i]);
        }
    }
    LocalFree(arguments);
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    g_instance = instance;

    HANDLE singleInstance = CreateMutexW(nullptr, TRUE, L"Local\\VirCamTrayInstance");
    if (singleInstance != nullptr && GetLastError() == ERROR_ALREADY_EXISTS) {
        MessageBoxW(nullptr, L"VirCam 已经在运行（请查看任务栏通知区域）。", L"VirCam", MB_ICONINFORMATION | MB_OK);
        CloseHandle(singleInstance);
        return 0;
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSW mainClass{};
    mainClass.lpfnWndProc = MainWndProc;
    mainClass.hInstance = instance;
    mainClass.lpszClassName = L"VirCamTrayHost";
    RegisterClassW(&mainClass);
    // A hidden top-level window (not HWND_MESSAGE) so it receives the TaskbarCreated broadcast.
    g_mainWindow = CreateWindowExW(0, L"VirCamTrayHost", L"VirCam", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance, nullptr);

    WNDCLASSW previewClass{};
    previewClass.lpfnWndProc = PreviewWndProc;
    previewClass.hInstance = instance;
    previewClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    previewClass.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    previewClass.lpszClassName = L"VirCamPreviewWnd";
    RegisterClassW(&previewClass);
    g_previewWindow = CreateWindowExW(WS_EX_APPWINDOW, L"VirCamPreviewWnd", L"VirCam 预览", WS_OVERLAPPEDWINDOW,
                                      CW_USEDEFAULT, CW_USEDEFAULT, 1000, 600, nullptr, nullptr, instance, nullptr);

    AddTrayIcon();

    HostOptions options = DefaultOptions();
    ApplyCommandLine(options);
    g_adbPath = options.adbPath;
    g_engine = new HostEngine(options, OnStatus, OnPreview);
    std::thread engineThread([] { g_engine->Run(); });
    if (TakeFirstRunGuide()) {
        PostMessageW(g_mainWindow, WM_APP_GUIDE, 0, 0);
    }

    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    g_engine->RequestStop();
    if (engineThread.joinable()) {
        engineThread.join();
    }
    delete g_engine;
    g_engine = nullptr;
    if (g_previewWindow) {
        DestroyWindow(g_previewWindow);
        g_previewWindow = nullptr;
    }
    if (g_trayAdded) {
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
    }
    if (singleInstance) {
        CloseHandle(singleInstance);
    }
    CoUninitialize();
    return 0;
}
