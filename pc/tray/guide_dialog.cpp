#include "tray/guide_dialog.h"

#include <algorithm>
#include <string>
#include <vector>

#include <windows.h>
#include <shellapi.h>

#include "core/adb.h"
#include "core/tether.h"
#include "tray/tray_resources.h"

namespace vircam {
namespace {

std::string g_adbPath;
HFONT g_titleFont = nullptr;
HFONT g_statusFont = nullptr;

std::wstring Utf8ToWide(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring result(static_cast<size_t>(std::max(0, length)), L'\0');
    if (length > 0) {
        MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), length);
    }
    return result;
}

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

bool FileExists(const std::string& path) {
    const DWORD attributes = GetFileAttributesA(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring DescribeDevices(const std::vector<AdbDevice>& devices) {
    if (devices.empty()) {
        return L"未检测到手机。\n请确认数据线支持数据传输、手机已开启 USB 调试，并在通知栏把 USB 连接方式设为“传输文件”；"
               L"无法使用 USB 调试时，可在手机上开启“USB 网络共享”并打开 VirCam App，电脑会自动通过它连接。";
    }
    bool authorized = false;
    std::wstring model;
    std::wstring unauthorized;
    std::wstring offline;
    std::wstring other;
    for (const AdbDevice& device : devices) {
        if (device.state == "device") {
            authorized = true;
            if (!device.model.empty()) {
                model = Utf8ToWide(device.model);
            }
        } else if (device.state == "unauthorized") {
            unauthorized = L"已检测到手机，但尚未允许 USB 调试。\n请在手机弹窗中点击“允许”，然后点“重新检测”。";
        } else if (device.state == "offline") {
            offline = L"手机处于离线状态。\n请重新插拔数据线，确认选择“传输文件”，然后点“重新检测”。";
        } else {
            other = L"检测到设备（状态：" + Utf8ToWide(device.state) + L"）。\n请重新插拔数据线，并检查设备管理器中的驱动。";
        }
    }
    if (authorized) {
        std::wstring text = L"已检测到已授权手机";
        text += model.empty() ? L"。" : L"：" + model + L"。";
        text += L"\n如果 VirCam 仍未开始推流，请在手机上把 USB 连接方式设为“传输文件”。";
        return text;
    }
    if (!unauthorized.empty()) {
        return unauthorized;
    }
    if (!offline.empty()) {
        return offline;
    }
    return other.empty() ? L"未检测到手机。" : other;
}

void RefreshStatus(HWND hwnd) {
    SetDlgItemTextW(hwnd, IDC_GUIDE_STATUS, L"正在检测手机连接…");
    UpdateWindow(hwnd);
    const bool tether = HasTetherAdapter();
    if (!FileExists(g_adbPath)) {
        std::wstring text = L"未找到 adb.exe：\n" + Utf8ToWide(g_adbPath) + L"\n请重新安装 VirCam。";
        if (tether) {
            text += L"\n已检测到 USB 网络共享，VirCam 仍可通过它连接（需在手机上打开 App）。";
        }
        SetDlgItemTextW(hwnd, IDC_GUIDE_STATUS, text.c_str());
        return;
    }
    Adb adb(g_adbPath);
    const std::string version = adb.Run({"version"}, 3000);
    if (version.find("Android Debug Bridge") == std::string::npos) {
        std::wstring text = L"无法运行 adb.exe。\n请确认安装目录中的 AdbWinApi.dll 和 AdbWinUsbApi.dll 完整，或重新安装 VirCam。";
        if (tether) {
            text += L"\n已检测到 USB 网络共享，VirCam 仍可通过它连接（需在手机上打开 App）。";
        }
        SetDlgItemTextW(hwnd, IDC_GUIDE_STATUS, text.c_str());
        return;
    }
    std::wstring text = DescribeDevices(adb.Devices(5000));
    if (tether) {
        text += L"\n已检测到 USB 网络共享，VirCam 会自动通过它连接（需在手机上打开 VirCam App）。";
    }
    SetDlgItemTextW(hwnd, IDC_GUIDE_STATUS, text.c_str());
}

INT_PTR CALLBACK GuideProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    (void)lParam;
    switch (message) {
    case WM_INITDIALOG: {
        g_titleFont = CreateUiFont(14, FW_BOLD);
        g_statusFont = CreateUiFont(9, FW_SEMIBOLD);
        if (g_titleFont) {
            SendDlgItemMessageW(hwnd, IDC_GUIDE_TITLE, WM_SETFONT, reinterpret_cast<WPARAM>(g_titleFont), TRUE);
        }
        if (g_statusFont) {
            SendDlgItemMessageW(hwnd, IDC_GUIDE_STATUS, WM_SETFONT, reinterpret_cast<WPARAM>(g_statusFont), TRUE);
        }
        RECT desktop{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &desktop, 0);
        RECT window{};
        GetWindowRect(hwnd, &window);
        const int width = window.right - window.left;
        const int height = window.bottom - window.top;
        const int x = desktop.left + (desktop.right - desktop.left - width) / 2;
        const int y = desktop.top + (desktop.bottom - desktop.top - height) / 2;
        SetWindowPos(hwnd, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
        RefreshStatus(hwnd);
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDC_GUIDE_REFRESH:
            RefreshStatus(hwnd);
            return TRUE;
        case IDC_GUIDE_DEVICEMGR:
            ShellExecuteW(hwnd, L"open", L"devmgmt.msc", nullptr, nullptr, SW_SHOWNORMAL);
            return TRUE;
        case IDCANCEL:
            EndDialog(hwnd, IDCANCEL);
            return TRUE;
        default:
            break;
        }
        break;
    case WM_CLOSE:
        EndDialog(hwnd, IDCANCEL);
        return TRUE;
    case WM_DESTROY:
        if (g_titleFont) {
            DeleteObject(g_titleFont);
            g_titleFont = nullptr;
        }
        if (g_statusFont) {
            DeleteObject(g_statusFont);
            g_statusFont = nullptr;
        }
        return TRUE;
    default:
        break;
    }
    return FALSE;
}

} // namespace

void ShowConnectionGuide(void* instance, const std::string& adbPath) {
    g_adbPath = adbPath;
    DialogBoxParamW(static_cast<HINSTANCE>(instance), MAKEINTRESOURCEW(IDD_CONNECTION_GUIDE), nullptr, GuideProc, 0);
}

} // namespace vircam
