#include <windows.h>
#include <pdh.h>
#include <algorithm>
#include <string>

#pragma comment(lib, "pdh.lib")

namespace {
constexpr UINT_PTR TIMER_ID = 1;
constexpr UINT REFRESH_MS = 500;
constexpr int WINDOW_W = 310;
constexpr int WINDOW_H = 48;
constexpr int BAR_W = 42;
constexpr int BAR_H = 9;

PDH_HQUERY g_query = nullptr;
PDH_HCOUNTER g_cpuCounter = nullptr;
double g_cpu = 0.0;
double g_memory = 0.0;

void UpdateMetrics() {
    if (g_query) {
        PdhCollectQueryData(g_query);
        PDH_FMT_COUNTERVALUE value{};
        if (PdhGetFormattedCounterValue(g_cpuCounter, PDH_FMT_DOUBLE, nullptr, &value) == ERROR_SUCCESS) {
            g_cpu = std::clamp(value.doubleValue, 0.0, 100.0);
        }
    }

    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    if (GlobalMemoryStatusEx(&memory) && memory.ullTotalPhys > 0) {
        g_memory = 100.0 * static_cast<double>(memory.ullTotalPhys - memory.ullAvailPhys)
                 / static_cast<double>(memory.ullTotalPhys);
    }
}

void DrawMeter(HDC dc, int x, int y, const wchar_t* label, double percent) {
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(225, 225, 230));
    TextOutW(dc, x, y, label, static_cast<int>(wcslen(label)));

    const int barY = y + 19;
    const int segments = 8;
    const int gap = 2;
    const int segmentW = (BAR_W - (segments - 1) * gap) / segments;
    const int lit = static_cast<int>((std::clamp(percent, 0.0, 100.0) / 100.0) * segments + 0.5);

    HBRUSH onBrush = CreateSolidBrush(RGB(225, 58, 65));
    HBRUSH offBrush = CreateSolidBrush(RGB(66, 68, 74));
    for (int i = 0; i < segments; ++i) {
        RECT r{x + i * (segmentW + gap), barY, x + i * (segmentW + gap) + segmentW, barY + BAR_H};
        FillRect(dc, &r, i < lit ? onBrush : offBrush);
    }
    DeleteObject(onBrush);
    DeleteObject(offBrush);

    wchar_t text[16]{};
    swprintf_s(text, L"%.0f%%", percent);
    SetTextColor(dc, RGB(205, 205, 212));
    TextOutW(dc, x, barY + 11, text, static_cast<int>(wcslen(text)));
}

void ShowContextMenu(HWND hwnd) {
    POINT p{};
    GetCursorPos(&p);
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, 1, L"Exit");
    SetForegroundWindow(hwnd);
    const UINT selected = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
    if (selected == 1) DestroyWindow(hwnd);
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE:
        UpdateMetrics();
        SetTimer(hwnd, TIMER_ID, REFRESH_MS, nullptr);
        return 0;
    case WM_TIMER:
        UpdateMetrics();
        InvalidateRect(hwnd, nullptr, TRUE);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT client{};
        GetClientRect(hwnd, &client);
        HBRUSH bg = CreateSolidBrush(RGB(35, 37, 42));
        FillRect(dc, &client, bg);
        DeleteObject(bg);

        DrawMeter(dc, 10, 5, L"CPU", g_cpu);
        DrawMeter(dc, 88, 5, L"RAM", g_memory);

        SetTextColor(dc, RGB(155, 158, 166));
        const wchar_t* status = L"prototype";
        TextOutW(dc, 178, 15, status, static_cast<int>(wcslen(status)));
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_CONTEXTMENU:
        ShowContextMenu(hwnd);
        return 0;
    case WM_NCHITTEST:
        return HTCLIENT;
    case WM_DESTROY:
        KillTimer(hwnd, TIMER_ID);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    if (PdhOpenQueryW(nullptr, 0, &g_query) == ERROR_SUCCESS) {
        PdhAddEnglishCounterW(g_query, L"\\Processor(_Total)\\% Processor Time", 0, &g_cpuCounter);
        PdhCollectQueryData(g_query);
    }

    const wchar_t CLASS_NAME[] = L"TaskbarMonitorWindow";
    WNDCLASSW wc{};
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = instance;
    wc.lpszClassName = CLASS_NAME;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    RegisterClassW(&wc);

    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int x = std::max(work.left + 10, work.right - WINDOW_W - 10);
    const int y = work.bottom + 6;

    HWND hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        CLASS_NAME, L"Taskbar Monitor",
        WS_POPUP,
        x, y, WINDOW_W, WINDOW_H,
        nullptr, nullptr, instance, nullptr
    );

    if (!hwnd) {
        if (g_query) PdhCloseQuery(g_query);
        return 1;
    }

    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (g_query) PdhCloseQuery(g_query);
    return 0;
}
