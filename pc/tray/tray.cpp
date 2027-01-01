// VirCam tray app: a notification-area icon that runs the HostEngine in the background, plus a
// preview window showing the phone camera picture. Left click (or the menu) toggles the preview.
//
//   vircam_tray [--adb <adb.exe>] [--channel auto|adb|tether|wifi] [--tether-host <ip>]
//               [--wifi-host <phone-ip>] [--wifi-token <pairing-code>] [--preview]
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
#include <uxtheme.h>
#include <dwmapi.h>
#include <windowsx.h>
#include <commctrl.h>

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
constexpr UINT WM_APP_SETTINGS = WM_APP + 5;
constexpr UINT WM_APP_SHOW_PREVIEW = WM_APP + 6;

constexpr UINT kPreviewStatus = 300;
constexpr UINT kPreviewCamera = 301;
constexpr UINT kPreviewMirror = 302;
constexpr UINT kPreviewResolutionLabel = 303;
constexpr UINT kPreviewResolution = 304;
constexpr UINT kPreviewBitrateLabel = 305;
constexpr UINT kPreviewBitrate = 306;
constexpr UINT kPreviewOrientationLabel = 307;
constexpr UINT kPreviewOrientation = 308;
constexpr UINT kPreviewReconnect = 309;
constexpr UINT kPreviewGuide = 310;
constexpr UINT kPreviewAutostart = 311;
constexpr UINT kPreviewExit = 312;
constexpr UINT kPreviewStatusDetail = 313;
constexpr UINT kPreviewWifiHostLabel = 314;
constexpr UINT kPreviewWifiHost = 315;
constexpr UINT kPreviewWifiTokenLabel = 316;
constexpr UINT kPreviewWifiToken = 317;
constexpr UINT kPreviewWifiConnect = 318;
constexpr int kPanelWidth = 288;
constexpr int kPanelMargin = 12;
constexpr int kPanelInset = 16;

constexpr UINT kMenuTogglePreview = 101;
constexpr UINT kMenuSwitchCamera = 102;
constexpr UINT kMenuReconnect = 103;
constexpr UINT kMenuExit = 104;
constexpr UINT kMenuMirror = 105;
constexpr UINT kMenuConnectionGuide = 106;
constexpr UINT kMenuAutostart = 107;
constexpr UINT kMenuWifiConnect = 108;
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
bool g_openPreviewOnStart = false;
HFONT g_uiFont = nullptr;
HFONT g_titleFont = nullptr;
HFONT g_subtitleFont = nullptr;
HFONT g_cardTitleFont = nullptr;
HFONT g_statusFont = nullptr;
HBRUSH g_darkBrush = nullptr;
HBRUSH g_cardBrush = nullptr;
HBRUSH g_comboListBrush = nullptr;
HBRUSH g_editBrush = nullptr;
HWND g_hoverControl = nullptr;
bool g_mirrorChecked = false;
bool g_autostartChecked = false;
RECT g_videoRect{0, 0, 0, 0};
RECT g_panelRect{0, 0, 0, 0};

std::wstring ExePath();
std::string Narrow(const std::wstring& text);
std::wstring TrimText(const std::wstring& text);

HFONT CreateUiFont(int pointSize, int weight);
void SyncPreviewControls();
void HandleTrayCommand(UINT id, HWND parent);
bool ApplyMenuChoice(UINT id);

HostStatus CurrentStatus() {
    std::lock_guard<std::mutex> lock(g_statusMutex);
    return g_status;
}

std::wstring TrimText(const std::wstring& text) {
    const size_t first = text.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos) {
        return {};
    }
    const size_t last = text.find_last_not_of(L" \t\r\n");
    return text.substr(first, last - first + 1);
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
        text += L" — 等待手机（USB 调试或 USB 网络共享）";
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
        SyncPreviewControls();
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

constexpr COLORREF kBgTop = RGB(0x0B, 0x12, 0x20);
constexpr COLORREF kBgBottom = RGB(0x14, 0x21, 0x3B);
constexpr COLORREF kCardBg = RGB(0x16, 0x24, 0x3C);
constexpr COLORREF kCardBorder = RGB(0x25, 0x39, 0x5A);
constexpr COLORREF kTextPrimary = RGB(0xEA, 0xF1, 0xFF);
constexpr COLORREF kTextSecondary = RGB(0x9D, 0xB2, 0xD2);
constexpr COLORREF kAccent = RGB(0x2F, 0x80, 0xFF);
constexpr COLORREF kAccentBright = RGB(0x5A, 0xA9, 0xFF);
constexpr COLORREF kSuccess = RGB(0x38, 0xD3, 0x9F);
constexpr COLORREF kWarning = RGB(0xFF, 0x6B, 0x81);
constexpr COLORREF kDangerBg = RGB(0x3A, 0x1C, 0x27);
constexpr COLORREF kDangerBorder = RGB(0x6E, 0x30, 0x44);
constexpr COLORREF kDangerText = RGB(0xFF, 0x8F, 0xA3);

constexpr int kStatusY = 56;
constexpr int kStatusH = 62;
constexpr int kCard1Y = 128;
constexpr int kCard1H = 226;
constexpr int kCard2Y = 364;
constexpr int kCard2H = 112;
constexpr int kCard3Y = 486;
constexpr int kCard3H = 140;

void FillRoundRect(HDC dc, const RECT& rect, int radius, COLORREF fill, COLORREF border) {
    HPEN pen = CreatePen(PS_SOLID, 1, border);
    HBRUSH brush = CreateSolidBrush(fill);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    HGDIOBJ oldBrush = SelectObject(dc, brush);
    RoundRect(dc, rect.left, rect.top, rect.right, rect.bottom, radius * 2, radius * 2);
    SelectObject(dc, oldPen);
    SelectObject(dc, oldBrush);
    DeleteObject(pen);
    DeleteObject(brush);
}

void DrawUiText(HDC dc, const wchar_t* text, const RECT& rect, COLORREF color, HFONT font,
                UINT flags = DT_LEFT | DT_VCENTER | DT_SINGLELINE) {
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, color);
    HGDIOBJ oldFont = font != nullptr ? SelectObject(dc, font) : nullptr;
    DrawTextW(dc, text, -1, const_cast<RECT*>(&rect), flags);
    if (oldFont != nullptr) {
        SelectObject(dc, oldFont);
    }
}

COLORREF StatusDotColor(const HostStatus& status) {
    switch (status.state) {
    case HostStatus::State::Streaming:
        return kSuccess;
    case HostStatus::State::Connecting:
        return kAccentBright;
    case HostStatus::State::Error:
        return kWarning;
    default:
        return kTextSecondary;
    }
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

    TRIVERTEX vertices[2] = {
        {0, 0, static_cast<COLOR16>(GetRValue(kBgTop) * 256), static_cast<COLOR16>(GetGValue(kBgTop) * 256),
         static_cast<COLOR16>(GetBValue(kBgTop) * 256), 0},
        {0, static_cast<LONG>(height), static_cast<COLOR16>(GetRValue(kBgBottom) * 256),
         static_cast<COLOR16>(GetGValue(kBgBottom) * 256), static_cast<COLOR16>(GetBValue(kBgBottom) * 256), 0},
    };
    GRADIENT_RECT gradient{0, 1};
    GradientFill(memory, vertices, 2, &gradient, 1, GRADIENT_FILL_RECT_V);

    // Brand header.
    const int px = g_panelRect.left;
    HICON icon = LoadIconW(g_instance, MAKEINTRESOURCEW(IDI_VIRCAM));
    if (icon != nullptr) {
        DrawIconEx(memory, px + kPanelInset, 10, icon, 28, 28, 0, nullptr, DI_NORMAL);
        DestroyIcon(icon);
    }
    DrawUiText(memory, L"VirCam", RECT{px + 54, 8, px + kPanelWidth - 12, 32}, kTextPrimary, g_titleFont);
    DrawUiText(memory, L"USB 虚拟摄像头", RECT{px + 54, 32, px + kPanelWidth - 12, 52}, kTextSecondary, g_subtitleFont);

    // Status card with a live indicator dot.
    const RECT statusCard{px + 12, kStatusY, px + kPanelWidth - 12, kStatusY + kStatusH};
    FillRoundRect(memory, statusCard, 10, kCardBg, kCardBorder);
    const HostStatus status = CurrentStatus();
    HBRUSH dotBrush = CreateSolidBrush(StatusDotColor(status));
    HBRUSH oldBrush = static_cast<HBRUSH>(SelectObject(memory, dotBrush));
    HPEN dotPen = CreatePen(PS_NULL, 0, 0);
    HPEN oldPen = static_cast<HPEN>(SelectObject(memory, dotPen));
    Ellipse(memory, statusCard.left + 14, statusCard.top + 14, statusCard.left + 22, statusCard.top + 22);
    SelectObject(memory, oldPen);
    SelectObject(memory, oldBrush);
    DeleteObject(dotPen);
    DeleteObject(dotBrush);

    // The status title/detail texts are painted as static children; cards are drawn behind them.
    FillRoundRect(memory, RECT{px + 12, kCard1Y, px + kPanelWidth - 12, kCard1Y + kCard1H}, 10, kCardBg, kCardBorder);
    FillRoundRect(memory, RECT{px + 12, kCard2Y, px + kPanelWidth - 12, kCard2Y + kCard2H}, 10, kCardBg, kCardBorder);
    FillRoundRect(memory, RECT{px + 12, kCard3Y, px + kPanelWidth - 12, kCard3Y + kCard3H}, 10, kCardBg, kCardBorder);
    DrawUiText(memory, L"画面设置", RECT{px + kPanelInset + 4, kCard1Y + 8, px + kPanelWidth - 20, kCard1Y + 26},
               kAccentBright, g_cardTitleFont);
    DrawUiText(memory, L"连接与系统", RECT{px + kPanelInset + 4, kCard2Y + 8, px + kPanelWidth - 20, kCard2Y + 26},
               kAccentBright, g_cardTitleFont);
    DrawUiText(memory, L"同一 Wi-Fi 连接", RECT{px + kPanelInset + 4, kCard3Y + 8, px + kPanelWidth - 20, kCard3Y + 26},
               kAccentBright, g_cardTitleFont);

    // Video area: rounded black surface with a subtle border.
    RECT area = g_videoRect.right > g_videoRect.left && g_videoRect.bottom > g_videoRect.top
            ? g_videoRect : RECT{12, 12, std::max(13, px - 12), std::max(13, height - 12)};
    FillRoundRect(memory, area, 10, RGB(0x05, 0x08, 0x10), kCardBorder);
    const RECT frameArea{area.left + 4, area.top + 4, area.right - 4, area.bottom - 4};

    bool drew = false;
    {
        std::lock_guard<std::mutex> lock(g_frameMutex);
        if (!g_frame.empty() && g_frameWidth > 0 && g_frameHeight > 0) {
            const int areaWidth = frameArea.right - frameArea.left;
            const int areaHeight = frameArea.bottom - frameArea.top;
            const double scale = std::min(static_cast<double>(areaWidth) / g_frameWidth,
                                          static_cast<double>(areaHeight) / g_frameHeight);
            const int targetWidth = std::max(1, static_cast<int>(g_frameWidth * scale));
            const int targetHeight = std::max(1, static_cast<int>(g_frameHeight * scale));
            const int left = frameArea.left + (areaWidth - targetWidth) / 2;
            const int top = frameArea.top + (areaHeight - targetHeight) / 2;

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
        std::wstring text = L"正在等待手机画面…";
        switch (status.state) {
        case HostStatus::State::NoPhone:
            text = L"未检测到手机\n请用数据线连接手机，并在手机上允许 USB 调试";
            break;
        case HostStatus::State::Connecting:
            text = status.detail.find("not installed") != std::string::npos
                    ? L"手机未安装 VirCam App\n请先安装 VirCam-Android.apk"
                    : L"正在连接手机…";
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
        DrawUiText(memory, text.c_str(), frameArea, kTextSecondary, g_uiFont,
                   DT_CENTER | DT_VCENTER | DT_WORDBREAK);
    }

    BitBlt(dc, 0, 0, width, height, memory, 0, 0, SRCCOPY);
    SelectObject(memory, oldBitmap);
    DeleteObject(bitmap);
    DeleteDC(memory);
    EndPaint(hwnd, &ps);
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

// Subclass for the interactive controls: forwarding WM_MOUSEMOVE to the parent keeps hover tracking
// alive while the cursor is over a control, and skipping WM_ERASEBKGND removes the white flash
// between the standard button face and our owner-drawn repaint. WM_MOUSELEAVE is tracked per
// control: entering a child also fires the parent's own WM_MOUSELEAVE, so the parent must not
// clear the hover state itself or the panel flickers between hovered and unhovered.
LRESULT CALLBACK PreviewControlProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    auto original = reinterpret_cast<WNDPROC>(GetPropW(hwnd, L"VirCamOrigProc"));
    switch (message) {
    case WM_ERASEBKGND:
        return 1;
    case WM_MOUSEMOVE: {
        POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        MapWindowPoints(hwnd, GetParent(hwnd), &point, 1);
        SendMessageW(GetParent(hwnd), WM_MOUSEMOVE, wParam, MAKELPARAM(point.x, point.y));
        TRACKMOUSEEVENT tracking{sizeof(tracking), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tracking);
        break;
    }
    case WM_MOUSELEAVE:
        if (g_hoverControl == hwnd) {
            g_hoverControl = nullptr;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    default:
        break;
    }
    return original != nullptr ? CallWindowProcW(original, hwnd, message, wParam, lParam)
                               : DefWindowProcW(hwnd, message, wParam, lParam);
}

HWND AddPreviewControl(HWND parent, UINT id, const wchar_t* className, const wchar_t* text, DWORD style,
                       HFONT font = nullptr) {
    HWND control = CreateWindowExW(0, className, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, parent,
                                   reinterpret_cast<HMENU>(static_cast<UINT_PTR>(id)), g_instance, nullptr);
    if (control != nullptr) {
        if (wcscmp(className, L"COMBOBOX") == 0 || wcscmp(className, L"EDIT") == 0) {
            SetWindowTheme(control, L"DarkMode_CFD", nullptr);
        }
        if (wcscmp(className, L"BUTTON") == 0 || wcscmp(className, L"COMBOBOX") == 0) {
            auto previous = reinterpret_cast<WNDPROC>(
                    SetWindowLongPtrW(control, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(PreviewControlProc)));
            SetPropW(control, L"VirCamOrigProc", reinterpret_cast<HANDLE>(previous));
        }
        SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(font != nullptr ? font : g_uiFont), TRUE);
    }
    return control;
}

template <size_t N>
void FillCombo(HWND combo, const wchar_t* const (&labels)[N]) {
    for (size_t i = 0; i < N; ++i) {
        SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(labels[i]));
    }
}

void CreatePreviewControls(HWND hwnd) {
    g_uiFont = CreateUiFont(9, FW_NORMAL);
    g_titleFont = CreateUiFont(16, FW_BOLD);
    g_subtitleFont = CreateUiFont(8, FW_NORMAL);
    g_cardTitleFont = CreateUiFont(9, FW_SEMIBOLD);
    g_statusFont = CreateUiFont(10, FW_BOLD);

    AddPreviewControl(hwnd, kPreviewStatus, L"STATIC", L"正在启动…", SS_LEFT, g_statusFont);
    AddPreviewControl(hwnd, kPreviewStatusDetail, L"STATIC", L"", SS_LEFT);
    AddPreviewControl(hwnd, kPreviewCamera, L"BUTTON", L"切换到前置摄像头", BS_OWNERDRAW | WS_TABSTOP);
    AddPreviewControl(hwnd, kPreviewMirror, L"BUTTON", L"镜像画面", BS_OWNERDRAW | WS_TABSTOP);
    AddPreviewControl(hwnd, kPreviewResolutionLabel, L"STATIC", L"分辨率", SS_LEFT);
    AddPreviewControl(hwnd, kPreviewResolution, L"COMBOBOX", nullptr,
                      CBS_DROPDOWNLIST | CBS_HASSTRINGS | WS_VSCROLL | WS_TABSTOP);
    AddPreviewControl(hwnd, kPreviewBitrateLabel, L"STATIC", L"码率", SS_LEFT);
    AddPreviewControl(hwnd, kPreviewBitrate, L"COMBOBOX", nullptr,
                      CBS_DROPDOWNLIST | CBS_HASSTRINGS | WS_VSCROLL | WS_TABSTOP);
    AddPreviewControl(hwnd, kPreviewOrientationLabel, L"STATIC", L"画面方向", SS_LEFT);
    AddPreviewControl(hwnd, kPreviewOrientation, L"COMBOBOX", nullptr,
                      CBS_DROPDOWNLIST | CBS_HASSTRINGS | WS_VSCROLL | WS_TABSTOP);
    AddPreviewControl(hwnd, kPreviewReconnect, L"BUTTON", L"重新连接手机", BS_OWNERDRAW | WS_TABSTOP);
    AddPreviewControl(hwnd, kPreviewGuide, L"BUTTON", L"连接助手…", BS_OWNERDRAW | WS_TABSTOP);
    AddPreviewControl(hwnd, kPreviewAutostart, L"BUTTON", L"开机自启动", BS_OWNERDRAW | WS_TABSTOP);
    AddPreviewControl(hwnd, kPreviewWifiHostLabel, L"STATIC", L"手机地址", SS_LEFT);
    AddPreviewControl(hwnd, kPreviewWifiHost, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP);
    AddPreviewControl(hwnd, kPreviewWifiTokenLabel, L"STATIC", L"配对码", SS_LEFT);
    AddPreviewControl(hwnd, kPreviewWifiToken, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP);
    AddPreviewControl(hwnd, kPreviewWifiConnect, L"BUTTON", L"通过同一 Wi-Fi 连接", BS_OWNERDRAW | WS_TABSTOP);
    SendMessageW(GetDlgItem(hwnd, kPreviewWifiHost), EM_SETCUEBANNER, TRUE,
                 reinterpret_cast<LPARAM>(L"留空自动发现"));
    SendMessageW(GetDlgItem(hwnd, kPreviewWifiToken), EM_SETCUEBANNER, TRUE,
                 reinterpret_cast<LPARAM>(L"8 位配对码"));
    AddPreviewControl(hwnd, kPreviewExit, L"BUTTON", L"退出", BS_OWNERDRAW | WS_TABSTOP);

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
    FillCombo(GetDlgItem(hwnd, kPreviewResolution), resolutionLabels);
    FillCombo(GetDlgItem(hwnd, kPreviewBitrate), bitrateLabels);
    FillCombo(GetDlgItem(hwnd, kPreviewOrientation), orientationLabels);
}

void LayoutPreviewControls() {
    if (g_previewWindow == nullptr) {
        return;
    }
    RECT client{};
    GetClientRect(g_previewWindow, &client);
    const int width = client.right;
    const int height = client.bottom;
    const int px = std::max(420, width - kPanelWidth);
    g_panelRect = RECT{px, 0, width, height};
    g_videoRect = RECT{12, 12, px - 12, height - 12};

    const int cx = px + kPanelInset;
    const int cw = kPanelWidth - 2 * kPanelInset;
    auto place = [&](UINT id, int y, int h) {
        SetWindowPos(GetDlgItem(g_previewWindow, id), nullptr, cx, y, cw, h, SWP_NOZORDER);
    };
    SetWindowPos(GetDlgItem(g_previewWindow, kPreviewStatus), nullptr, px + 40, kStatusY + 8,
                 kPanelWidth - 56, 22, SWP_NOZORDER);
    SetWindowPos(GetDlgItem(g_previewWindow, kPreviewStatusDetail), nullptr, px + 26, kStatusY + 34,
                 kPanelWidth - 40, 22, SWP_NOZORDER);
    place(kPreviewCamera, kCard1Y + 30, 28);
    place(kPreviewMirror, kCard1Y + 64, 22);
    place(kPreviewResolutionLabel, kCard1Y + 90, 14);
    place(kPreviewResolution, kCard1Y + 106, 140);
    place(kPreviewBitrateLabel, kCard1Y + 136, 14);
    place(kPreviewBitrate, kCard1Y + 152, 140);
    place(kPreviewOrientationLabel, kCard1Y + 182, 14);
    place(kPreviewOrientation, kCard1Y + 198, 180);
    place(kPreviewReconnect, kCard2Y + 30, 26);
    place(kPreviewGuide, kCard2Y + 60, 26);
    place(kPreviewAutostart, kCard2Y + 90, 20);
    const int wifiLabelWidth = 58;
    SetWindowPos(GetDlgItem(g_previewWindow, kPreviewWifiHostLabel), nullptr, cx, kCard3Y + 32, wifiLabelWidth, 24,
                 SWP_NOZORDER);
    SetWindowPos(GetDlgItem(g_previewWindow, kPreviewWifiHost), nullptr, cx + wifiLabelWidth, kCard3Y + 32,
                 cw - wifiLabelWidth, 24, SWP_NOZORDER);
    SetWindowPos(GetDlgItem(g_previewWindow, kPreviewWifiTokenLabel), nullptr, cx, kCard3Y + 64, wifiLabelWidth, 24,
                 SWP_NOZORDER);
    SetWindowPos(GetDlgItem(g_previewWindow, kPreviewWifiToken), nullptr, cx + wifiLabelWidth, kCard3Y + 64,
                 cw - wifiLabelWidth, 24, SWP_NOZORDER);
    place(kPreviewWifiConnect, kCard3Y + 98, 28);
    place(kPreviewExit, std::max(kCard3Y + kCard3H + 12, height - 46), 30);
}

void SyncPreviewControls() {
    if (g_previewWindow == nullptr || !IsWindow(g_previewWindow)) {
        return;
    }
    const HostStatus status = CurrentStatus();
    const VideoSettings settings = g_engine ? g_engine->Settings() : LoadSettings();

    std::wstring title;
    std::wstring detail;
    wchar_t buffer[128] = {};
    switch (status.state) {
    case HostStatus::State::Streaming:
        swprintf(buffer, 128, L"%u×%u · %u fps%s", status.width, status.height, status.fps,
                 status.consumers > 0 ? L" · 使用中" : L"");
        title = buffer;
        if (!status.device.empty()) {
            detail = Widen(status.device);
        }
        if (!status.facing.empty()) {
            if (!detail.empty()) {
                detail += L" · ";
            }
            detail += status.facing == "front" ? L"前置摄像头" : L"后置摄像头";
        }
        if (status.channel == "tether" || status.channel == "wifi") {
            if (!detail.empty()) {
                detail += L" · ";
            }
            detail += status.channel == "tether" ? L"USB 网络共享" : L"同一 Wi-Fi";
        }
        break;
    case HostStatus::State::NoPhone:
        title = L"未检测到手机";
        detail = L"请开启 USB 调试或 USB 网络共享";
        break;
    case HostStatus::State::Connecting:
        if (status.detail.find("not installed") != std::string::npos) {
            title = L"手机未安装 VirCam App";
            detail = L"请先安装 VirCam-Android.apk";
        } else if (status.channel == "tether") {
            title = L"正在通过 USB 网络共享连接…";
            detail = L"请在手机上打开 VirCam App";
        } else if (status.channel == "wifi") {
            if (status.detail.find("pairing code rejected") != std::string::npos) {
                title = L"配对码不正确";
                detail = L"请核对手机 VirCam 界面上的配对码";
            } else if (status.detail.find("needs the pairing code") != std::string::npos) {
                title = L"未填写配对码";
                detail = L"请在预览面板填写手机上的 8 位配对码";
            } else if (status.detail.find("searching") != std::string::npos) {
                title = L"正在查找手机…";
                detail = L"请确保手机开启同一 Wi-Fi 共享并保持 App 在前台";
            } else if (status.detail.find("no phone found") != std::string::npos) {
                title = L"同一 Wi-Fi 下未找到手机";
                detail = L"请确认手机与电脑连同一个 Wi-Fi 且已开启共享";
            } else {
                title = L"正在通过同一 Wi-Fi 连接…";
                detail = L"请开启手机上的同一 Wi-Fi 共享并保持 App 在前台";
            }
        } else {
            title = L"正在连接手机…";
            detail = Widen(status.detail);
        }
        break;
    case HostStatus::State::Starting:
        title = L"正在启动…";
        detail = L"正在准备虚拟摄像头";
        break;
    case HostStatus::State::Stopped:
        title = L"已停止";
        break;
    case HostStatus::State::Error:
        title = L"出错了";
        detail = Widen(status.detail);
        break;
    }
    SetDlgItemTextW(g_previewWindow, kPreviewStatus, title.c_str());
    SetDlgItemTextW(g_previewWindow, kPreviewStatusDetail, detail.c_str());
    SetDlgItemTextW(g_previewWindow, kPreviewCamera,
                    status.facing == "front" ? L"切换到后置摄像头" : L"切换到前置摄像头");
    g_mirrorChecked = settings.mirror;
    g_autostartChecked = IsAutostartEnabled();
    InvalidateRect(GetDlgItem(g_previewWindow, kPreviewMirror), nullptr, FALSE);
    InvalidateRect(GetDlgItem(g_previewWindow, kPreviewAutostart), nullptr, FALSE);

    int resolution = -1;
    for (size_t i = 0; i < std::size(kResolutions); ++i) {
        if (kResolutions[i].width == settings.width && kResolutions[i].height == settings.height) {
            resolution = static_cast<int>(i);
            break;
        }
    }
    int bitrate = -1;
    for (size_t i = 0; i < std::size(kBitrates); ++i) {
        if (kBitrates[i].kbps == settings.bitrateKbps) {
            bitrate = static_cast<int>(i);
            break;
        }
    }
    int orientation = -1;
    for (size_t i = 0; i < std::size(kOrientations); ++i) {
        if (kOrientations[i].degrees == settings.orientation) {
            orientation = static_cast<int>(i);
            break;
        }
    }
    auto select = [&](UINT id, int index) {
        HWND combo = GetDlgItem(g_previewWindow, id);
        SendMessageW(combo, CB_SETCURSEL,
                     index < 0 ? static_cast<WPARAM>(-1) : static_cast<WPARAM>(index), 0);
        InvalidateRect(combo, nullptr, FALSE);
    };
    select(kPreviewResolution, resolution);
    select(kPreviewBitrate, bitrate);
    select(kPreviewOrientation, orientation);
}

bool IsPreviewCheck(UINT id) {
    return id == kPreviewMirror || id == kPreviewAutostart;
}

// Hover highlighting only makes sense for the interactive controls; the static labels are
// transparent to the mouse and must never be invalidated or they flicker while it moves.
bool IsPreviewHoverable(HWND control) {
    const UINT id = GetDlgCtrlID(control);
    return id == kPreviewCamera || id == kPreviewMirror || id == kPreviewResolution
            || id == kPreviewBitrate || id == kPreviewOrientation || id == kPreviewReconnect
            || id == kPreviewGuide || id == kPreviewAutostart || id == kPreviewExit;
}

void DrawOwnerButton(HDC dc, UINT id, const RECT& rect, const wchar_t* text, bool hovered, bool pressed) {
    // Owner-draw buttons start with the standard button face; clear it to the card colour first.
    FillRect(dc, &rect, g_cardBrush);
    if (IsPreviewCheck(id)) {
        const bool checked = id == kPreviewMirror ? g_mirrorChecked : g_autostartChecked;
        const int box = std::min(16, static_cast<int>(rect.bottom - rect.top) - 2);
        const RECT checkRect{rect.left + 1, rect.top + (rect.bottom - rect.top - box) / 2,
                             rect.left + 1 + box, rect.top + (rect.bottom - rect.top + box) / 2};
        FillRoundRect(dc, checkRect, 3, checked ? kAccent : RGB(0x0F, 0x1A, 0x2C),
                      checked ? kAccentBright : (hovered ? kAccentBright : kCardBorder));
        if (checked) {
            HPEN pen = CreatePen(PS_SOLID, 2, RGB(0xFF, 0xFF, 0xFF));
            HPEN oldPen = static_cast<HPEN>(SelectObject(dc, pen));
            MoveToEx(dc, checkRect.left + 3, checkRect.top + box / 2, nullptr);
            LineTo(dc, checkRect.left + box / 2 - 1, checkRect.bottom - 4);
            LineTo(dc, checkRect.right - 3, checkRect.top + 3);
            SelectObject(dc, oldPen);
            DeleteObject(pen);
        }
        RECT textRect{checkRect.right + 8, rect.top, rect.right, rect.bottom};
        DrawUiText(dc, text, textRect, kTextPrimary, g_uiFont);
        return;
    }

    COLORREF fill = RGB(0x1E, 0x30, 0x50);
    COLORREF border = RGB(0x2E, 0x47, 0x70);
    COLORREF textColor = kTextPrimary;
    if (id == kPreviewCamera || id == kPreviewReconnect) {
        fill = kAccent;
        border = kAccentBright;
        textColor = RGB(0xFF, 0xFF, 0xFF);
    } else if (id == kPreviewExit) {
        fill = kDangerBg;
        border = kDangerBorder;
        textColor = kDangerText;
    }
    if (hovered) {
        fill = RGB(std::min(255, GetRValue(fill) + 12), std::min(255, GetGValue(fill) + 14),
                   std::min(255, GetBValue(fill) + 18));
        border = kAccentBright;
    }
    if (pressed) {
        fill = RGB(std::max(0, GetRValue(fill) - 16), std::max(0, GetGValue(fill) - 16),
                   std::max(0, GetBValue(fill) - 16));
    }
    FillRoundRect(dc, rect, 7, fill, border);
    DrawUiText(dc, text, rect, textColor, g_uiFont, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
}

LRESULT CALLBACK PreviewWndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_CREATE: {
        BOOL dark = TRUE;
        DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
        g_darkBrush = CreateSolidBrush(RGB(0x0F, 0x1A, 0x2C));
        g_editBrush = CreateSolidBrush(RGB(0x0B, 0x14, 0x26));
        g_cardBrush = CreateSolidBrush(kCardBg);
        g_comboListBrush = CreateSolidBrush(RGB(0x16, 0x24, 0x3C));
        CreatePreviewControls(hwnd);
        LayoutPreviewControls();
        SyncPreviewControls();
        return 0;
    }
    case WM_GETMINMAXINFO: {
        auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
        info->ptMinTrackSize.x = 760;
        info->ptMinTrackSize.y = 720;
        return 0;
    }
    case WM_SIZE:
        LayoutPreviewControls();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_APP_FRAME:
        if (g_previewVisible) {
            InvalidateRect(hwnd, &g_videoRect, FALSE);
        }
        return 0;
    case WM_APP_STATUS:
    case WM_APP_SETTINGS:
        SyncPreviewControls();
        InvalidateRect(hwnd, &g_videoRect, FALSE);
        if (g_panelRect.right > g_panelRect.left) {
            RECT statusArea{g_panelRect.left, kStatusY, g_panelRect.right, kStatusY + kStatusH};
            InvalidateRect(hwnd, &statusArea, FALSE);
        }
        return 0;
    case WM_CTLCOLORSTATIC: {
        HDC dc = reinterpret_cast<HDC>(wParam);
        const UINT id = GetDlgCtrlID(reinterpret_cast<HWND>(lParam));
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, id == kPreviewStatus ? kTextPrimary : kTextSecondary);
        return g_cardBrush != nullptr ? reinterpret_cast<LRESULT>(g_cardBrush)
                                       : DefWindowProcW(hwnd, message, wParam, lParam);
    }
    case WM_CTLCOLOREDIT: {
        HDC dc = reinterpret_cast<HDC>(wParam);
        SetTextColor(dc, kTextPrimary);
        SetBkColor(dc, RGB(0x0B, 0x14, 0x26));
        return g_editBrush != nullptr ? reinterpret_cast<LRESULT>(g_editBrush)
                                      : DefWindowProcW(hwnd, message, wParam, lParam);
    }
    case WM_CTLCOLORLISTBOX: {
        HDC dc = reinterpret_cast<HDC>(wParam);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, kTextPrimary);
        return g_comboListBrush != nullptr ? reinterpret_cast<LRESULT>(g_comboListBrush)
                                           : DefWindowProcW(hwnd, message, wParam, lParam);
    }
    case WM_DRAWITEM: {
        const auto* item = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
        if (item->CtlType == ODT_BUTTON) {
            wchar_t text[128] = {};
            GetWindowTextW(item->hwndItem, text, 128);
            const bool hovered = item->hwndItem == g_hoverControl;
            const bool pressed = (item->itemState & ODS_SELECTED) != 0;
            DrawOwnerButton(item->hDC, GetDlgCtrlID(item->hwndItem), item->rcItem, text, hovered, pressed);
            return TRUE;
        }
        break;
    }
    case WM_MOUSEMOVE: {
        POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        HWND child = ChildWindowFromPointEx(hwnd, point, CWP_SKIPINVISIBLE | CWP_SKIPDISABLED);
        HWND target = child != nullptr && child != hwnd && IsPreviewHoverable(child) ? child : nullptr;
        if (target != g_hoverControl) {
            HWND previous = g_hoverControl;
            g_hoverControl = target;
            if (previous != nullptr) {
                InvalidateRect(previous, nullptr, FALSE);
            }
            if (target != nullptr) {
                InvalidateRect(target, nullptr, FALSE);
            }
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        // Entering a child control fires the parent's WM_MOUSELEAVE; the child subclass manages
        // hover state, so nothing to do here.
        return 0;
    case WM_COMMAND: {
        const UINT id = LOWORD(wParam);
        const UINT code = HIWORD(wParam);
        if (code == CBN_SELCHANGE) {
            if (id == kPreviewResolution) {
                const int index = static_cast<int>(SendDlgItemMessageW(hwnd, kPreviewResolution, CB_GETCURSEL, 0, 0));
                ApplyMenuChoice(kMenuResolutionFirst + static_cast<UINT>(index));
            } else if (id == kPreviewBitrate) {
                const int index = static_cast<int>(SendDlgItemMessageW(hwnd, kPreviewBitrate, CB_GETCURSEL, 0, 0));
                ApplyMenuChoice(kMenuBitrateFirst + static_cast<UINT>(index));
            } else if (id == kPreviewOrientation) {
                const int index = static_cast<int>(SendDlgItemMessageW(hwnd, kPreviewOrientation, CB_GETCURSEL, 0, 0));
                ApplyMenuChoice(kMenuOrientationFirst + static_cast<UINT>(index));
            }
            return 0;
        }
        if (code == BN_CLICKED) {
            switch (id) {
            case kPreviewCamera:
                HandleTrayCommand(kMenuSwitchCamera, hwnd);
                break;
            case kPreviewMirror:
                g_mirrorChecked = !g_mirrorChecked;
                InvalidateRect(GetDlgItem(hwnd, kPreviewMirror), nullptr, FALSE);
                HandleTrayCommand(kMenuMirror, hwnd);
                break;
            case kPreviewReconnect:
                HandleTrayCommand(kMenuReconnect, hwnd);
                break;
            case kPreviewGuide:
                HandleTrayCommand(kMenuConnectionGuide, hwnd);
                break;
            case kPreviewAutostart: {
                const bool enable = !g_autostartChecked;
                if (SetAutostart(enable, ExePath())) {
                    g_autostartChecked = enable;
                } else {
                    MessageBoxW(hwnd, L"无法修改开机自启动设置，请检查注册表权限。", L"VirCam",
                                MB_ICONERROR | MB_OK);
                }
                InvalidateRect(GetDlgItem(hwnd, kPreviewAutostart), nullptr, FALSE);
                break;
            }
            case kPreviewWifiConnect: {
                wchar_t host[128] = {};
                wchar_t token[64] = {};
                GetDlgItemTextW(hwnd, kPreviewWifiHost, host, 128);
                GetDlgItemTextW(hwnd, kPreviewWifiToken, token, 64);
                const std::wstring hostText = TrimText(host);
                const std::wstring tokenText = TrimText(token);
                if (tokenText.empty()) {
                    MessageBoxW(hwnd,
                                L"请先填写配对码。\n配对码显示在手机 VirCam 界面的「同一 WI-FI 共享」卡片中；"
                                L"手机地址可以留空，会自动在同一 Wi-Fi 下查找手机。",
                                L"VirCam", MB_ICONINFORMATION | MB_OK);
                    break;
                }
                if (g_engine) {
                    g_engine->ConnectWifi(Narrow(hostText), Narrow(tokenText));
                }
                break;
            }
            case kPreviewExit:
                HandleTrayCommand(kMenuExit, hwnd);
                break;
            default:
                return DefWindowProcW(hwnd, message, wParam, lParam);
            }
            return 0;
        }
        break;
    }
    case WM_CLOSE:
        SetPreviewVisible(false); // closing the preview only hides it; the tray keeps running
        return 0;
    case WM_DESTROY:
        if (g_uiFont) { DeleteObject(g_uiFont); g_uiFont = nullptr; }
        if (g_titleFont) { DeleteObject(g_titleFont); g_titleFont = nullptr; }
        if (g_subtitleFont) { DeleteObject(g_subtitleFont); g_subtitleFont = nullptr; }
        if (g_cardTitleFont) { DeleteObject(g_cardTitleFont); g_cardTitleFont = nullptr; }
        if (g_statusFont) { DeleteObject(g_statusFont); g_statusFont = nullptr; }
        if (g_darkBrush) { DeleteObject(g_darkBrush); g_darkBrush = nullptr; }
        if (g_cardBrush) { DeleteObject(g_cardBrush); g_cardBrush = nullptr; }
        if (g_comboListBrush) { DeleteObject(g_comboListBrush); g_comboListBrush = nullptr; }
        if (g_editBrush) { DeleteObject(g_editBrush); g_editBrush = nullptr; }
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        PaintPreview(hwnd);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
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
    if (g_previewWindow) {
        PostMessageW(g_previewWindow, WM_APP_SETTINGS, 0, 0);
    }
    return true;
}

void HandleTrayCommand(UINT id, HWND parent) {
    if (ApplyMenuChoice(id)) {
        return;
    }
    switch (id) {
    case kMenuTogglePreview:
        TogglePreview();
        return;
    case kMenuSwitchCamera: {
        const HostStatus status = CurrentStatus();
        if (g_engine) {
            g_engine->SwitchCamera(status.facing == "front" ? "back" : "front");
        }
        return;
    }
    case kMenuMirror:
        if (g_engine) {
            VideoSettings settings = g_engine->Settings();
            settings.mirror = !settings.mirror;
            g_engine->ApplySettings(settings);
        }
        if (g_previewWindow) {
            PostMessageW(g_previewWindow, WM_APP_SETTINGS, 0, 0);
        }
        return;
    case kMenuReconnect:
        if (g_engine) {
            g_engine->Reconnect();
        }
        return;
    case kMenuConnectionGuide:
        ShowConnectionGuide(g_instance, g_adbPath);
        return;
    case kMenuWifiConnect: {
        SetPreviewVisible(true);
        HWND tokenEdit = GetDlgItem(g_previewWindow, kPreviewWifiToken);
        if (tokenEdit != nullptr) {
            SetFocus(tokenEdit);
            SendMessageW(tokenEdit, EM_SETSEL, 0, -1);
        }
        return;
    }
    case kMenuAutostart: {
        const bool enable = !IsAutostartEnabled();
        if (!SetAutostart(enable, ExePath())) {
            MessageBoxW(parent, L"无法修改开机自启动设置，请检查注册表权限。", L"VirCam", MB_ICONERROR | MB_OK);
        }
        if (g_previewWindow) {
            PostMessageW(g_previewWindow, WM_APP_SETTINGS, 0, 0);
        }
        return;
    }
    case kMenuExit:
        DestroyWindow(g_mainWindow);
        return;
    default:
        return;
    }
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
    AppendMenuW(menu, MF_STRING, kMenuWifiConnect, L"同一 Wi-Fi 连接…");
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
    case WM_APP_SHOW_PREVIEW:
        SetPreviewVisible(true);
        return 0;
    case WM_APP_TRAY:
        if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK) {
            TogglePreview();
        } else if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) {
            ShowTrayMenu();
        }
        return 0;
    case WM_COMMAND:
        HandleTrayCommand(LOWORD(wParam), hwnd);
        return 0;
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
            SyncPreviewControls();
            InvalidateRect(g_previewWindow, &g_videoRect, FALSE);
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
        } else if (wcscmp(arguments[i], L"--channel") == 0) {
            const std::wstring value = arguments[++i];
            if (value == L"adb") {
                options.transport = Transport::Adb;
            } else if (value == L"tether") {
                options.transport = Transport::Tether;
            } else if (value == L"wifi") {
                options.transport = Transport::Wifi;
            } else {
                options.transport = Transport::Auto;
            }
        } else if (wcscmp(arguments[i], L"--tether-host") == 0) {
            options.tetherHost = Narrow(arguments[++i]);
        } else if (wcscmp(arguments[i], L"--wifi-host") == 0) {
            options.wifiHost = Narrow(arguments[++i]);
        } else if (wcscmp(arguments[i], L"--wifi-token") == 0) {
            options.wifiToken = Narrow(arguments[++i]);
        }
    }
    LocalFree(arguments);
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    g_instance = instance;

    int argumentCount = 0;
    LPWSTR* arguments = CommandLineToArgvW(GetCommandLineW(), &argumentCount);
    if (arguments != nullptr) {
        for (int i = 1; i < argumentCount; ++i) {
            if (wcscmp(arguments[i], L"--preview") == 0) {
                g_openPreviewOnStart = true;
            }
        }
        LocalFree(arguments);
    }

    HANDLE singleInstance = CreateMutexW(nullptr, TRUE, L"Local\\VirCamTrayInstance");
    if (singleInstance != nullptr && GetLastError() == ERROR_ALREADY_EXISTS) {
        // The desktop shortcut can be clicked while the tray is already running: bring up its preview.
        if (g_openPreviewOnStart) {
            HWND existing = FindWindowW(L"VirCamTrayHost", nullptr);
            if (existing != nullptr) {
                PostMessageW(existing, WM_APP_SHOW_PREVIEW, 0, 0);
                CloseHandle(singleInstance);
                return 0;
            }
        }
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
                                      CW_USEDEFAULT, CW_USEDEFAULT, 1000, 760, nullptr, nullptr, instance, nullptr);

    AddTrayIcon();

    HostOptions options = DefaultOptions();
    ApplyCommandLine(options);
    g_adbPath = options.adbPath;
    g_engine = new HostEngine(options, OnStatus, OnPreview);
    std::thread engineThread([] { g_engine->Run(); });
    if (g_openPreviewOnStart) {
        SetPreviewVisible(true);
    }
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
