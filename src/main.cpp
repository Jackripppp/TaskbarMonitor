#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#pragma comment(lib, "pdh.lib")

namespace {
constexpr UINT_PTR TIMER_ID = 1;
constexpr UINT REFRESH_MS = 1000;
constexpr int STRIP_W = 410;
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
RECT g_rebarOriginal{};
bool g_haveRebarOriginal = false;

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

    int width = (std::min)(STRIP_W, (std::max)(MIN_STRIP_W, rightEdge - 24));
    width = (std::min)(width, taskbarWidth);
    int x = (std::max)(static_cast<int>(client.left), rightEdge - width - 4);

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

void DrawMeter(HDC dc, int x, int y, int w, int h, const Meter& m, bool first) {
    const int inset = first ? 0 : 4;
    POINT shape[6] = {
        {x + inset, y + 1}, {x + w - 8, y + 1}, {x + w - 1, y + h / 2},
        {x + w - 8, y + h - 1}, {x + inset, y + h - 1}, {x + inset + 7, y + h / 2}
    };
    HBRUSH panel = CreateSolidBrush(RGB(34, 36, 42));
    HPEN outline = CreatePen(PS_SOLID, 1, RGB(65, 68, 77));
    HGDIOBJ oldBrush = SelectObject(dc, panel), oldPen = SelectObject(dc, outline);
    Polygon(dc, shape, 6);
    SelectObject(dc, oldBrush); SelectObject(dc, oldPen);
    DeleteObject(panel); DeleteObject(outline);

    SetBkMode(dc, TRANSPARENT);
    HFONT labelFont = CreateFontW(-10, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    HFONT valueFont = CreateFontW(-10, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    HGDIOBJ oldFont = SelectObject(dc, labelFont);
    SetTextColor(dc, m.color);
    TextOutW(dc, x + 12, y + 4, m.label, lstrlenW(m.label));
    SelectObject(dc, valueFont);
    SetTextColor(dc, RGB(232, 233, 238));
    TextOutW(dc, x + 12, y + 16, m.value.c_str(), static_cast<int>(m.value.size()));

    const int barX = x + 12, barY = y + h - 12;
    const int segW = (std::max)(4, (w - 27 - (SEGMENTS - 1) * 2) / SEGMENTS);
    const int lit = static_cast<int>(std::round(std::clamp(m.level, 0.0, 100.0) * SEGMENTS / 100.0));
    HBRUSH on = CreateSolidBrush(m.color), off = CreateSolidBrush(RGB(65, 68, 77));
    for (int i = 0; i < SEGMENTS; ++i) {
        RECT r{barX + i * (segW + 2), barY, barX + i * (segW + 2) + segW, barY + 5};
        FillRect(dc, &r, i < lit ? on : off);
    }
    DeleteObject(on); DeleteObject(off);
    SelectObject(dc, oldFont);
    DeleteObject(labelFont); DeleteObject(valueFont);
}

void Paint(HWND hwnd) {
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(hwnd, &ps);
    RECT rc{}; GetClientRect(hwnd, &rc);
    HBRUSH bg = CreateSolidBrush(RGB(25, 27, 32));
    FillRect(dc, &rc, bg); DeleteObject(bg);

    double diskLevel = std::min(100.0, g_diskValue / (50.0 * 1024.0 * 1024.0) * 100.0);
    double netLevel = std::min(100.0, g_netValue / (50.0 * 1024.0 * 1024.0) * 100.0);
    std::array<Meter, 5> meters{{
        {L"CPU", RGB(255,116,74), g_cpuValue, L""},
        {L"RAM", RGB(90,170,255), g_ramValue, L""},
        {L"DISK", RGB(190,135,255), diskLevel, L""},
        {L"NET", RGB(73,207,220), netLevel, L""},
        {L"GPU", RGB(125,220,135), g_gpuValue, L""}
    }};
    wchar_t value[32]{};
    swprintf_s(value, L"%.0f%%", g_cpuValue); meters[0].value = value;
    swprintf_s(value, L"%.0f%%", g_ramValue); meters[1].value = value;
    swprintf_s(value, L"%.1f MB/s", g_diskValue / (1024.0 * 1024.0)); meters[2].value = value;
    swprintf_s(value, L"%.1f MB/s", g_netValue / (1024.0 * 1024.0)); meters[3].value = value;
    swprintf_s(value, L"%.0f%%", g_gpuValue); meters[4].value = value;

    int cell = rc.right / 5;
    for (int i = 0; i < 5; ++i)
        DrawMeter(dc, i * cell - (i ? 3 : 0), 1, cell + 4, rc.bottom - 2, meters[i], i == 0);
    EndPaint(hwnd, &ps);
}

void ShowContextMenu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, 1, L"Exit Taskbar Monitor");
    POINT p{}; GetCursorPos(&p); SetForegroundWindow(hwnd);
    UINT selected = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
    if (selected == 1) DestroyWindow(hwnd);
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE:
        UpdateMetrics();
        SetTimer(hwnd, TIMER_ID, REFRESH_MS, nullptr);
        AttachToTaskbar(hwnd);
        return 0;
    case WM_TIMER:
        UpdateMetrics();
        // Re-find Explorer's taskbar periodically; never switch to a floating overlay.
        AttachToTaskbar(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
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

    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        CLASS_NAME, L"Taskbar Monitor", WS_POPUP, 0, 0, STRIP_W, 48,
        nullptr, nullptr, instance, nullptr);
    if (!hwnd) { if (g_query) PdhCloseQuery(g_query); return 1; }

    ShowWindow(hwnd, SW_HIDE);
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg); DispatchMessageW(&msg);
    }
    if (g_query) PdhCloseQuery(g_query);
    return 0;
}
