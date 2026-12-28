#include <windows.h>
#include <commdlg.h>
#include <objidl.h>
#include <gdiplus.h>
#include <filesystem>
#include <memory>
#include <pdh.h>
#include <pdhmsg.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#pragma comment(lib, "pdh.lib")
#pragma comment(lib, "comdlg32.lib")

namespace {
constexpr UINT_PTR TIMER_ID = 1;
constexpr UINT REFRESH_MS = 100; // Ten refreshes per second.
constexpr int STRIP_W = 590;
constexpr int MIN_STRIP_W = 300;
constexpr int SEGMENTS = 8;

struct Meter {
    const wchar_t* label;
    COLORREF color;
    double level;
    std::wstring value;
};

PDH_HQUERY g_query = nullptr;
PDH_HCOUNTER g_cpu = nullptr, g_disk = nullptr, g_net = nullptr, g_gpu = nullptr;
double g_cpuValue = 0, g_ramValue = 0, g_diskValue = 0, g_netValue = 0, g_gpuValue = 0;
HWND g_taskbar = nullptr, g_rebar = nullptr;
HWND g_monitor = nullptr, g_controller = nullptr;
HINSTANCE g_instance = nullptr;
bool g_shuttingDown = false;
constexpr UINT_PTR WATCHDOG_TIMER_ID = 2;
constexpr UINT WM_RECREATE_MONITOR = WM_APP + 17;
RECT g_rebarOriginal{};
bool g_haveRebarOriginal = false;
ULONG_PTR g_gdiplusToken = 0;
COLORREF g_panelColor = RGB(37, 29, 33);
COLORREF g_emptyColor = RGB(48, 39, 43);
COLORREF g_fillColor = RGB(143, 30, 35);
COLORREF g_outlineColor = RGB(37, 29, 33);
COLORREF g_customColors[16]{};
std::array<std::unique_ptr<Gdiplus::Bitmap>, 5> g_icons;

void AddCounter(const wchar_t* path, PDH_HCOUNTER* counter) {
    if (g_query) PdhAddEnglishCounterW(g_query, path, 0, counter);
}

double ReadWildcard(PDH_HCOUNTER counter, bool maximum) {
    if (!counter) return 0.0;
    DWORD bytes = 0, count = 0;
    PDH_STATUS status = PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &bytes, &count, nullptr);
    if (status != PDH_MORE_DATA || !bytes) return 0.0;
    std::vector<unsigned char> buffer(bytes);
    auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer.data());
    status = PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &bytes, &count, items);
    if (status != ERROR_SUCCESS) return 0.0;
    double result = 0.0;
    for (DWORD i = 0; i < count; ++i) {
        const auto& v = items[i].FmtValue;
        if (v.CStatus == PDH_CSTATUS_VALID_DATA || v.CStatus == PDH_CSTATUS_NEW_DATA) {
            if (maximum) result = (std::max)(result, v.doubleValue);
            else result += (std::max)(0.0, v.doubleValue);
        }
    }
    return result;
}

void UpdateMetrics() {
    if (g_query) {
        PdhCollectQueryData(g_query);
        if (g_cpu) {
            PDH_FMT_COUNTERVALUE v{};
            if (PdhGetFormattedCounterValue(g_cpu, PDH_FMT_DOUBLE, nullptr, &v) == ERROR_SUCCESS &&
                (v.CStatus == PDH_CSTATUS_VALID_DATA || v.CStatus == PDH_CSTATUS_NEW_DATA))
                g_cpuValue = std::clamp(v.doubleValue, 0.0, 100.0);
        }
        g_diskValue = ReadWildcard(g_disk, false);
        g_netValue = ReadWildcard(g_net, false);
        // GPU Engine counters are per-engine; use the busiest engine to keep the result within 100%.
        g_gpuValue = std::clamp(ReadWildcard(g_gpu, true), 0.0, 100.0);
    }
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof(m);
    if (GlobalMemoryStatusEx(&m) && m.ullTotalPhys)
        g_ramValue = 100.0 * double(m.ullTotalPhys - m.ullAvailPhys) / double(m.ullTotalPhys);
}

RECT ChildRect(HWND parent, HWND child, bool* valid = nullptr) {
    RECT r{};
    if (valid) *valid = false;
    if (!parent || !child || !GetWindowRect(child, &r)) return {};
    POINT p[2]{{r.left, r.top}, {r.right, r.bottom}};
    MapWindowPoints(nullptr, parent, p, 2);
    if (valid) *valid = true;
    return {p[0].x, p[0].y, p[1].x, p[1].y};
}

void RestoreTaskList() {
    if (g_haveRebarOriginal && IsWindow(g_rebar)) {
        MoveWindow(g_rebar, g_rebarOriginal.left, g_rebarOriginal.top,
                   g_rebarOriginal.right - g_rebarOriginal.left,
                   g_rebarOriginal.bottom - g_rebarOriginal.top, TRUE);
    }
    g_haveRebarOriginal = false;
    g_rebar = nullptr;
    g_taskbar = nullptr;
}

bool AttachToTaskbar(HWND hwnd) {
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!tray) return false;

    if (tray != g_taskbar || !IsWindow(g_taskbar)) {
        RestoreTaskList();
        g_taskbar = tray;
        g_rebar = FindWindowExW(tray, nullptr, L"ReBarWindow32", nullptr);
        if (g_rebar) g_rebarOriginal = ChildRect(tray, g_rebar, &g_haveRebarOriginal);
    }

    if (GetParent(hwnd) != tray) {
        SetWindowLongPtrW(hwnd, GWL_STYLE, WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS);
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_NOPARENTNOTIFY);
        SetParent(hwnd, tray);
        if (GetParent(hwnd) != tray) return false;
    }

    RECT client{};
    if (!GetClientRect(tray, &client)) return false;
    HWND notify = FindWindowExW(tray, nullptr, L"TrayNotifyWnd", nullptr);
    RECT notifyRect = notify ? ChildRect(tray, notify) : client;
    int rightEdge = notify ? notifyRect.left : client.right;
    int taskbarWidth = client.right - client.left;
    int taskbarHeight = client.bottom - client.top;
    if (taskbarWidth < taskbarHeight) return false; // first release supports horizontal taskbars

    int width = (std::min)(STRIP_W, (std::max)(MIN_STRIP_W, rightEdge - 12));
    width = (std::min)(width, taskbarWidth);
    // Keep a clear buffer before the notification-area chevron and overflow button.
    constexpr int NOTIFY_GAP = 12;
    int x = (std::max)(static_cast<int>(client.left), rightEdge - width - NOTIFY_GAP);

    // Windows 10 task buttons live in ReBarWindow32. Narrow it to reserve a real slot.
    if (g_rebar && g_haveRebarOriginal && IsWindow(g_rebar)) {
        RECT current = ChildRect(tray, g_rebar);
        int newRight = (std::max)(static_cast<int>(g_rebarOriginal.left + 80), x - 3);
        int newWidth = (std::max)(80, newRight - static_cast<int>(current.left));
        int currentHeight = static_cast<int>(current.bottom - current.top);
        if (current.right != newRight)
            MoveWindow(g_rebar, current.left, current.top, newWidth, currentHeight, TRUE);
    }

    SetWindowPos(hwnd, HWND_TOP, x, client.top, width, taskbarHeight,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    return true;
}


void DrawShieldCell(HDC dc, int x, int y, int w, int h, bool pointDown, COLORREF fill) {
    const int tip = (std::min)(h / 3, 9);
    POINT p[5]{};
    if (pointDown) {
        POINT shape[5]{{x,y},{x+w,y},{x+w,y+h-tip},{x+w/2,y+h},{x,y+h-tip}};
        std::copy(std::begin(shape), std::end(shape), p);
    } else {
        POINT shape[5]{{x,y+tip},{x+w/2,y},{x+w,y+tip},{x+w,y+h},{x,y+h}};
        std::copy(std::begin(shape), std::end(shape), p);
    }
    HBRUSH brush = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, 3, g_outlineColor);
    HGDIOBJ oldBrush = SelectObject(dc, brush), oldPen = SelectObject(dc, pen);
    Polygon(dc, p, 5);
    SelectObject(dc, oldBrush); SelectObject(dc, oldPen);
    DeleteObject(brush); DeleteObject(pen);
}
std::wstring ExeFolder() {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr,path,MAX_PATH);
    return std::filesystem::path(path).parent_path().wstring();
}
void DrawShieldCell(HDC dc, int x, int y, int w, int h, bool pointDown, double fillAmount, bool fillFromBottom) {
    const int tip = (std::min)(h / 3, 8);
    POINT p[5]{};
    if (pointDown) {
        POINT shape[5]{{x,y},{x+w,y},{x+w,y+h-tip},{x+w/2,y+h},{x,y+h-tip}};
        std::copy(std::begin(shape), std::end(shape), p);
    } else {
        POINT shape[5]{{x,y+tip},{x+w/2,y},{x+w,y+tip},{x+w,y+h},{x,y+h}};
        std::copy(std::begin(shape), std::end(shape), p);
    }
    HRGN clip = CreatePolygonRgn(p, 5, WINDING);
    HBRUSH inactive = CreateSolidBrush(g_emptyColor);
    HBRUSH active = CreateSolidBrush(g_fillColor);
    HBRUSH oldBrush = (HBRUSH)SelectObject(dc, inactive);
    Polygon(dc, p, 5);
    if (fillAmount > 0.0) {
        int amount = static_cast<int>(std::round(h * std::clamp(fillAmount, 0.0, 1.0)));
        int top = fillFromBottom ? y + h - amount : y;
        HRGN oldClip = CreateRectRgn(0,0,0,0);
        GetClipRgn(dc, oldClip);
        SelectClipRgn(dc, clip);
        RECT fillRect{x, top, x+w, y+h+1};
        FillRect(dc, &fillRect, active);
        SelectClipRgn(dc, nullptr);
        DeleteObject(oldClip);
    }
    SelectObject(dc, oldBrush);
    HPEN outline = CreatePen(PS_SOLID, 3, g_outlineColor);
    HPEN oldPen = (HPEN)SelectObject(dc, outline);
    HBRUSH hollow = (HBRUSH)GetStockObject(HOLLOW_BRUSH);
    HBRUSH prior = (HBRUSH)SelectObject(dc, hollow);
    Polygon(dc, p, 5);
    SelectObject(dc, prior); SelectObject(dc, oldPen);
    DeleteObject(outline); DeleteObject(inactive); DeleteObject(active); DeleteObject(clip);
}
void DrawHoneycomb(HDC dc, const RECT& rc, const std::array<Meter,5>& meters) {
    HBRUSH bg = CreateSolidBrush(g_panelColor);
    FillRect(dc, &rc, bg); DeleteObject(bg);

    const int totalW = rc.right - rc.left;
    const int totalH = rc.bottom - rc.top;
    const int groupPitch = totalW / 5;
    const int groupGap = 4;
    const int miniGap = 2;

    // Leave a small safety margin for the 3px outline so neither row
    // is clipped by the top or bottom edge of the taskbar child window.
    const int cellH = (std::max)(12, ((std::max)(0, totalH - 4) * 3) / 5);
    const int overlap = (std::max)(4, cellH / 3);
    const int topY = 2;
    const int bottomY = topY + cellH - overlap;

    // Each group occupies exactly 5.5 mini-cell pitches. This preserves
    // the half-cell stagger while keeping the final upper shield inside
    // the group's right boundary.
    for (int m = 0; m < 5; ++m) {
        const int groupX = m * groupPitch + groupGap / 2;
        const int groupW = groupPitch - groupGap;
        const int miniPitch = (groupW * 2) / 11;
        const int cellW = (std::max)(1, miniPitch - miniGap);
        const double pathProgress = std::clamp(meters[m].level, 0.0, 100.0) / 10.0;

        for (int c = 0; c < 5; ++c) {
            const int lowerIndex = c * 2;
            const int upperIndex = lowerIndex + 1;
            const double lowerFill = std::clamp(pathProgress - lowerIndex, 0.0, 1.0);
            const double upperFill = std::clamp(pathProgress - upperIndex, 0.0, 1.0);
            const int lowerX = groupX + c * miniPitch;
            const int upperX = groupX + c * miniPitch + miniPitch / 2;
            const bool fillFromBottom = (c % 2) == 0;

            DrawShieldCell(dc, upperX, topY, cellW, cellH, true, upperFill, fillFromBottom);
            DrawShieldCell(dc, lowerX, bottomY, cellW, cellH, false, lowerFill, fillFromBottom);
        }

        if (g_icons[m] && g_icons[m]->GetLastStatus() == Gdiplus::Ok) {
            const int iconSize = (std::min)(18, cellH - 4);
            Gdiplus::Graphics gr(dc);
            gr.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
            gr.DrawImage(g_icons[m].get(),
                Gdiplus::Rect(groupX + (groupW - iconSize) / 2,
                              topY + (cellH - iconSize) / 2,
                              iconSize, iconSize));
        }
    }
}

void Paint(HWND hwnd) {
    PAINTSTRUCT ps{}; HDC dc=BeginPaint(hwnd,&ps);
    RECT rc{}; GetClientRect(hwnd,&rc);
    double dl=std::min(100.0,g_diskValue/(50.0*1024.0*1024.0)*100.0);
    double nl=std::min(100.0,g_netValue/(50.0*1024.0*1024.0)*100.0);
    std::array<Meter,5> meters{{
        {L"CPU",RGB(255,116,74),g_cpuValue,L""},
        {L"RAM",RGB(90,170,255),g_ramValue,L""},
        {L"DISK",RGB(190,135,255),dl,L""},
        {L"NET",RGB(73,207,220),nl,L""},
        {L"GPU",RGB(125,220,135),g_gpuValue,L""}
    }};
    // Double-buffer the complete strip to avoid partially painted hexagons flickering.
    int w = rc.right - rc.left, h = rc.bottom - rc.top;
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bitmap = CreateCompatibleBitmap(dc, w, h);
    HGDIOBJ old = SelectObject(mem, bitmap);
    DrawHoneycomb(mem, rc, meters);
    BitBlt(dc, 0, 0, w, h, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old);
    DeleteObject(bitmap);
    DeleteDC(mem);
    EndPaint(hwnd,&ps);
}

std::wstring SettingsPath() { return ExeFolder() + L"\\TaskbarMonitor.ini"; }

void LoadColors() {
    const auto path = SettingsPath();
    g_panelColor = GetPrivateProfileIntW(L"Colors", L"Panel", RGB(37,29,33), path.c_str());
    g_emptyColor = GetPrivateProfileIntW(L"Colors", L"Empty", RGB(48,39,43), path.c_str());
    g_fillColor = GetPrivateProfileIntW(L"Colors", L"Fill", RGB(143,30,35), path.c_str());
    g_outlineColor = GetPrivateProfileIntW(L"Colors", L"Outline", RGB(37,29,33), path.c_str());
}

void SaveColor(const wchar_t* key, COLORREF color) {
    wchar_t value[32]{};
    swprintf_s(value, L"%u", static_cast<unsigned>(color));
    const auto path = SettingsPath();
    WritePrivateProfileStringW(L"Colors", key, value, path.c_str());
}

void ChooseMonitorColor(HWND hwnd, COLORREF& color, const wchar_t* key) {
    CHOOSECOLORW cc{};
    cc.lStructSize = sizeof(cc);
    cc.hwndOwner = hwnd;
    cc.rgbResult = color;
    cc.lpCustColors = g_customColors;
    cc.Flags = CC_FULLOPEN | CC_RGBINIT;
    if (ChooseColorW(&cc)) {
        color = cc.rgbResult;
        SaveColor(key, color);
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

void ShowContextMenu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    HMENU colors = CreatePopupMenu();
    AppendMenuW(colors, MF_STRING, 10, L"Panel background...");
    AppendMenuW(colors, MF_STRING, 11, L"Unfilled cells...");
    AppendMenuW(colors, MF_STRING, 12, L"Progress fill...");
    AppendMenuW(colors, MF_STRING, 13, L"Cell outlines...");
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(colors), L"Customize colors");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 1, L"Exit Taskbar Monitor");
    POINT p{}; GetCursorPos(&p); SetForegroundWindow(hwnd);
    UINT selected = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
    switch (selected) {
    case 10: ChooseMonitorColor(hwnd, g_panelColor, L"Panel"); break;
    case 11: ChooseMonitorColor(hwnd, g_emptyColor, L"Empty"); break;
    case 12: ChooseMonitorColor(hwnd, g_fillColor, L"Fill"); break;
    case 13: ChooseMonitorColor(hwnd, g_outlineColor, L"Outline"); break;
    case 1: if (g_controller) DestroyWindow(g_controller); else DestroyWindow(hwnd); break;
    }
}

HWND CreateMonitorWindow() {
    const wchar_t CLASS_NAME[] = L"TaskbarMonitorEmbeddedWindow";
    HWND monitor = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        CLASS_NAME, L"Taskbar Monitor", WS_POPUP, 0, 0, STRIP_W, 48,
        nullptr, nullptr, g_instance, nullptr);
    if (monitor) {
        g_monitor = monitor;
        AttachToTaskbar(monitor);
        ShowWindow(monitor, SW_SHOWNA);
    }
    return monitor;
}

LRESULT CALLBACK ControllerProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE:
        SetTimer(hwnd, WATCHDOG_TIMER_ID, 500, nullptr);
        return 0;
    case WM_TIMER:
    case WM_RECREATE_MONITOR:
        if (!g_shuttingDown) {
            if (!IsWindow(g_monitor)) {
                CreateMonitorWindow();
            } else {
                HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
                if (!IsWindow(g_taskbar) || GetParent(g_monitor) != tray || g_taskbar != tray)
                    AttachToTaskbar(g_monitor);
            }
        }
        return 0;
    case WM_DESTROY:
        g_shuttingDown = true;
        KillTimer(hwnd, WATCHDOG_TIMER_ID);
        if (IsWindow(g_monitor)) DestroyWindow(g_monitor);
        g_monitor = nullptr;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE:
        UpdateMetrics();
        SetTimer(hwnd, TIMER_ID, REFRESH_MS, nullptr);
        AttachToTaskbar(hwnd);
        return 0;
    case WM_TIMER: {
        UpdateMetrics();
        // Retry Explorer attachment every five seconds, not on every metric refresh.
        // This avoids repeatedly resizing the task-list area and reduces taskbar flicker.
        static unsigned attachTick = 0;
        if (++attachTick >= 50) {
            attachTick = 0;
            if (!IsWindow(g_taskbar) || GetParent(hwnd) != g_taskbar)
                AttachToTaskbar(hwnd);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_PAINT: Paint(hwnd); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_CONTEXTMENU: ShowContextMenu(hwnd); return 0;
    case WM_DESTROY:
        KillTimer(hwnd, TIMER_ID);
        RestoreTaskList();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    g_instance = instance;
    LoadColors();
    Gdiplus::GdiplusStartupInput gdsi;
    if (Gdiplus::GdiplusStartup(&g_gdiplusToken, &gdsi, nullptr) != Gdiplus::Ok) return 1;
    const wchar_t* iconNames[] = {L"cpu-48.png",L"memory-48.png",L"disk-48.png",L"network-48.png",L"gpu-48.png"};
    for (size_t i=0;i<g_icons.size();++i) {
        auto p=ExeFolder()+L"\\assets\\icons\\"+iconNames[i];
        g_icons[i]=std::make_unique<Gdiplus::Bitmap>(p.c_str());
    }
    if (PdhOpenQueryW(nullptr, 0, &g_query) == ERROR_SUCCESS) {
        AddCounter(L"\\Processor(_Total)\\% Processor Time", &g_cpu);
        AddCounter(L"\\PhysicalDisk(_Total)\\Disk Bytes/sec", &g_disk);
        AddCounter(L"\\Network Interface(*)\\Bytes Total/sec", &g_net);
        AddCounter(L"\\GPU Engine(*)\\Utilization Percentage", &g_gpu);
        PdhCollectQueryData(g_query);
    }

    const wchar_t CLASS_NAME[] = L"TaskbarMonitorEmbeddedWindow";
    WNDCLASSW wc{};
    wc.lpfnWndProc = WindowProc; wc.hInstance = instance;
    wc.lpszClassName = CLASS_NAME; wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&wc);

    const wchar_t CONTROLLER_CLASS[] = L"TaskbarMonitorControllerWindow";
    WNDCLASSW controllerClass{};
    controllerClass.lpfnWndProc = ControllerProc;
    controllerClass.hInstance = instance;
    controllerClass.lpszClassName = CONTROLLER_CLASS;
    RegisterClassW(&controllerClass);

    g_controller = CreateWindowExW(WS_EX_TOOLWINDOW, CONTROLLER_CLASS,
        L"Taskbar Monitor Controller", WS_POPUP, 0, 0, 1, 1,
        nullptr, nullptr, instance, nullptr);
    if (!g_controller || !CreateMonitorWindow()) {
        if (g_controller) DestroyWindow(g_controller);
        if (g_query) PdhCloseQuery(g_query);
        for (auto& icon : g_icons) icon.reset();
        Gdiplus::GdiplusShutdown(g_gdiplusToken);
        return 1;
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg); DispatchMessageW(&msg);
    }
    if (g_query) PdhCloseQuery(g_query);
    for (auto& icon : g_icons) icon.reset();
    Gdiplus::GdiplusShutdown(g_gdiplusToken);
    return 0;
}
