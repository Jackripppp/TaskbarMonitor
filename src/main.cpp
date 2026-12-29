#include <windows.h>
#define DB11L_API
#include "deskband11lib.h"
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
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
#pragma comment(lib, "advapi32.lib")

namespace {
constexpr UINT_PTR TIMER_ID = 1;
UINT g_refreshMs = 100; // Configurable refresh interval.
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
HWND g_taskbar = nullptr;
HWND g_monitor = nullptr, g_controller = nullptr, g_settings = nullptr;
HMODULE g_deskbandModule = nullptr;
db11l_host g_deskbandHost = nullptr;
bool g_hostAttachPending = false;
bool g_recreateInProgress = false;
bool g_roundedTaskbarOverlay = false;
using DbOptionsInitFn = decltype(&db11l_options_init);
using DbHostCreateFn = decltype(&db11l_host_create);
using DbHostDestroyFn = decltype(&db11l_host_destroy);
using DbHostAttachReadyFn = decltype(&db11l_host_attach_when_layout_ready);
using DbHostRefreshFn = decltype(&db11l_host_refresh_layout);
using DbHostIsAttachedFn = decltype(&db11l_host_is_attached);
using DbLastErrorFn = decltype(&db11l_get_last_error_message);
DbOptionsInitFn g_dbOptionsInit = nullptr;
DbHostCreateFn g_dbHostCreate = nullptr;
DbHostDestroyFn g_dbHostDestroy = nullptr;
DbHostAttachReadyFn g_dbHostAttachReady = nullptr;
DbHostRefreshFn g_dbHostRefresh = nullptr;
DbHostIsAttachedFn g_dbHostIsAttached = nullptr;
DbLastErrorFn g_dbLastError = nullptr;
HINSTANCE g_instance = nullptr;
bool g_shuttingDown = false;
constexpr UINT_PTR WATCHDOG_TIMER_ID = 2;
constexpr UINT WM_RECREATE_MONITOR = WM_APP + 17;
constexpr UINT WM_RETRY_HOST = WM_APP + 18;
constexpr int ID_STARTUP=201, ID_PANEL=202, ID_EMPTY=203, ID_FILL=204, ID_OUTLINE=205, ID_REFRESH=206, ID_APPLY=207;
constexpr int ID_CPU=208, ID_RAM=209, ID_DISK=210, ID_NET=211, ID_GPU=212;
constexpr int ID_COLOR_CPU=213, ID_COLOR_RAM=214, ID_COLOR_DISK=215, ID_COLOR_NET=216, ID_COLOR_GPU=217, ID_REFRESH_VALUE=218;
const int g_monitorControlIds[5]={ID_CPU,ID_RAM,ID_DISK,ID_NET,ID_GPU};
const wchar_t* g_monitorLabels[5]={L"CPU",L"Memory (RAM)",L"Disk",L"Network",L"GPU"};
ULONG_PTR g_gdiplusToken = 0;
COLORREF g_panelColor = RGB(37, 29, 33);
COLORREF g_emptyColor = RGB(48, 39, 43);
COLORREF g_fillColor = RGB(143, 30, 35);
std::array<COLORREF,5> g_metricColors{{g_fillColor,g_fillColor,g_fillColor,g_fillColor,g_fillColor}};
std::array<HBRUSH,5> g_metricBrushes{}; std::array<COLORREF,5> g_cachedMetricColors{};
COLORREF g_outlineColor = RGB(37, 29, 33);
COLORREF g_customColors[16]{};
std::array<bool,5> g_enabled{{true,true,true,true,true}};
HBRUSH g_panelBrush=nullptr, g_emptyBrush=nullptr, g_fillBrush=nullptr;
HPEN g_outlinePen=nullptr;
COLORREF g_cachedPanel=0, g_cachedEmpty=0, g_cachedFill=0, g_cachedOutline=0;
std::array<std::unique_ptr<Gdiplus::Bitmap>, 5> g_icons;

void AddCounter(const wchar_t* path, PDH_HCOUNTER* counter) {
    if (g_query) PdhAddEnglishCounterW(g_query, path, 0, counter);
}

double ReadWildcard(PDH_HCOUNTER counter, bool maximum) {
    if (!counter) return 0.0;
    DWORD bytes = 0, count = 0;
    PDH_STATUS status = PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &bytes, &count, nullptr);
    if (status != PDH_MORE_DATA || !bytes) return 0.0;
    static std::vector<unsigned char> buffer;
    if (buffer.size() < bytes) buffer.resize(bytes);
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

bool UpdateMetrics() {
    const bool needPdh=g_enabled[0]||g_enabled[2]||g_enabled[3]||g_enabled[4];
    if (g_query && needPdh) {
        PdhCollectQueryData(g_query);
        if (g_enabled[0] && g_cpu) {
            PDH_FMT_COUNTERVALUE v{};
            if (PdhGetFormattedCounterValue(g_cpu, PDH_FMT_DOUBLE, nullptr, &v) == ERROR_SUCCESS &&
                (v.CStatus == PDH_CSTATUS_VALID_DATA || v.CStatus == PDH_CSTATUS_NEW_DATA))
                g_cpuValue = std::clamp(v.doubleValue, 0.0, 100.0);
        }
        if(g_enabled[2]) g_diskValue=ReadWildcard(g_disk,false);
        if(g_enabled[3]) g_netValue=ReadWildcard(g_net,false);
        // GPU Engine counters are per-engine; use the busiest engine to keep the result within 100%.
        if(g_enabled[4]) g_gpuValue=std::clamp(ReadWildcard(g_gpu,true),0.0,100.0);
    }
    if(g_enabled[1]) {
        MEMORYSTATUSEX m{}; m.dwLength=sizeof(m);
        if(GlobalMemoryStatusEx(&m)&&m.ullTotalPhys)
            g_ramValue=100.0*double(m.ullTotalPhys-m.ullAvailPhys)/double(m.ullTotalPhys);
    }
    const std::array<double,5> levels{{g_enabled[0]?g_cpuValue:0.0,g_enabled[1]?g_ramValue:0.0,
        g_enabled[2]?std::min(100.0,g_diskValue/(50.0*1024.0*1024.0)*100.0):0.0,
        g_enabled[3]?std::min(100.0,g_netValue/(50.0*1024.0*1024.0)*100.0):0.0,
        g_enabled[4]?g_gpuValue:0.0}};
    static std::array<int,5> last{{-1,-1,-1,-1,-1}};
    bool changed=false;
    for(size_t i=0;i<levels.size();++i) { int bucket=static_cast<int>(std::round(std::clamp(levels[i],0.0,100.0)*2.0)); if(bucket!=last[i]) {last[i]=bucket;changed=true;} }
    return changed;
}

std::wstring ExeFolder();

bool LoadDeskbandApi() {
    if (g_deskbandModule) return true;
    const std::wstring dllPath = ExeFolder() + L"\\deskband11lib.dll";
    g_deskbandModule = LoadLibraryW(dllPath.c_str());
    if (!g_deskbandModule) return false;
    g_dbOptionsInit = reinterpret_cast<DbOptionsInitFn>(GetProcAddress(g_deskbandModule, "db11l_options_init"));
    g_dbHostCreate = reinterpret_cast<DbHostCreateFn>(GetProcAddress(g_deskbandModule, "db11l_host_create"));
    g_dbHostDestroy = reinterpret_cast<DbHostDestroyFn>(GetProcAddress(g_deskbandModule, "db11l_host_destroy"));
    g_dbHostAttachReady = reinterpret_cast<DbHostAttachReadyFn>(GetProcAddress(g_deskbandModule, "db11l_host_attach_when_layout_ready"));
    g_dbHostRefresh = reinterpret_cast<DbHostRefreshFn>(GetProcAddress(g_deskbandModule, "db11l_host_refresh_layout"));
    g_dbHostIsAttached = reinterpret_cast<DbHostIsAttachedFn>(GetProcAddress(g_deskbandModule, "db11l_host_is_attached"));
    g_dbLastError = reinterpret_cast<DbLastErrorFn>(GetProcAddress(g_deskbandModule, "db11l_get_last_error_message"));
    if (!g_dbOptionsInit || !g_dbHostCreate || !g_dbHostDestroy ||
        !g_dbHostAttachReady || !g_dbHostRefresh || !g_dbHostIsAttached || !g_dbLastError) {
        FreeLibrary(g_deskbandModule);
        g_deskbandModule = nullptr;
        return false;
    }
    return true;
}

void LogDeskbandError(const wchar_t* operation, int result) {
    char detail[512]{};
    if (g_dbLastError) g_dbLastError(detail, static_cast<int32_t>(sizeof(detail)));
    wchar_t message[768]{};
    swprintf_s(message, L"Taskbar Monitor: %s failed (%d): %S\\n", operation, result, detail);
    OutputDebugStringW(message);
}

bool HasRoundedTaskbarRegion(HWND taskbar) {
    if (!IsWindow(taskbar)) return false;
    HRGN region = CreateRectRgn(0, 0, 0, 0);
    if (!region) return false;
    const int result = GetWindowRgn(taskbar, region);
    DeleteObject(region);
    return result == SIMPLEREGION || result == COMPLEXREGION;
}

bool IsFullscreenForegroundOnTaskbarMonitor(HWND taskbar) {
    HWND foreground = GetForegroundWindow();
    if (!IsWindow(foreground) || foreground == taskbar ||
        foreground == g_monitor || foreground == g_controller ||
        foreground == g_settings) return false;

    // Resolve child/helper HWNDs to the actual foreground application window.
    HWND root = GetAncestor(foreground, GA_ROOTOWNER);
    if (!IsWindow(root)) root = GetAncestor(foreground, GA_ROOT);
    if (!IsWindow(root)) root = foreground;

    DWORD processId = 0;
    GetWindowThreadProcessId(root, &processId);
    if (processId == GetCurrentProcessId()) return false;

    HMONITOR taskbarMonitor = MonitorFromWindow(taskbar, MONITOR_DEFAULTTONEAREST);
    HMONITOR foregroundMonitor = MonitorFromWindow(root, MONITOR_DEFAULTTONEAREST);
    if (!taskbarMonitor || foregroundMonitor != taskbarMonitor) return false;

    MONITORINFO monitorInfo{sizeof(monitorInfo)};
    RECT foregroundRect{}, taskbarRect{};
    if (!GetMonitorInfoW(taskbarMonitor, &monitorInfo) ||
        !GetWindowRect(root, &foregroundRect) ||
        !GetWindowRect(taskbar, &taskbarRect)) return false;

    // The decisive test is whether the foreground app actually covers the
    // taskbar strip. This catches fullscreen games and fullscreen video even
    // when their reported bounds are a few pixels short of the monitor edges.
    const LONG taskbarCenterX = taskbarRect.left +
        (taskbarRect.right - taskbarRect.left) / 2;
    const LONG taskbarCenterY = taskbarRect.top +
        (taskbarRect.bottom - taskbarRect.top) / 2;
    const bool coversTaskbar = foregroundRect.left <= taskbarCenterX &&
        foregroundRect.right >= taskbarCenterX &&
        foregroundRect.top <= taskbarCenterY &&
        foregroundRect.bottom >= taskbarCenterY;

    // Also recognize monitor-filling borderless/exclusive windows if the
    // shell reports a narrow or unusual taskbar HWND rectangle.
    const LONG monitorWidth = monitorInfo.rcMonitor.right - monitorInfo.rcMonitor.left;
    const LONG monitorHeight = monitorInfo.rcMonitor.bottom - monitorInfo.rcMonitor.top;
    const LONG windowWidth = foregroundRect.right - foregroundRect.left;
    const LONG windowHeight = foregroundRect.bottom - foregroundRect.top;
    const bool nearlyMonitorSized =
        windowWidth >= monitorWidth - 4 && windowHeight >= monitorHeight - 4 &&
        foregroundRect.left <= monitorInfo.rcMonitor.left + 3 &&
        foregroundRect.top <= monitorInfo.rcMonitor.top + 3 &&
        foregroundRect.right >= monitorInfo.rcMonitor.right - 3 &&
        foregroundRect.bottom >= monitorInfo.rcMonitor.bottom - 3;

    return coversTaskbar || nearlyMonitorSized;
}

struct TrayWindowSearch {
    HWND tray = nullptr;
};

BOOL CALLBACK FindTrayNotifyChild(HWND child, LPARAM parameter) {
    auto* search = reinterpret_cast<TrayWindowSearch*>(parameter);
    wchar_t className[128]{};
    if (GetClassNameW(child, className, static_cast<int>(std::size(className))) > 0 &&
        wcscmp(className, L"TrayNotifyWnd") == 0) {
        search->tray = child;
        return FALSE;
    }
    return TRUE;
}

HWND FindTrayNotifyWindow(HWND taskbar) {
    TrayWindowSearch search{};
    // On Windows 11 the notification-area host is often nested several
    // levels below Shell_TrayWnd, so FindWindowEx(taskbar, ...) misses it.
    EnumChildWindows(taskbar, FindTrayNotifyChild,
        reinterpret_cast<LPARAM>(&search));
    return search.tray;
}

bool PositionRoundedTaskbarOverlay(HWND hwnd) {
    HWND taskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!IsWindow(taskbar) || !HasRoundedTaskbarRegion(taskbar)) return false;
    RECT taskbarRect{};
    if (!GetWindowRect(taskbar, &taskbarRect)) return false;

    // RoundedTB supplies a window region in taskbar-local coordinates.
    // Use its real bounds so the monitor fits the rounded taskbar instead
    // of assuming a fixed 590x48 rectangle.
    HRGN taskbarRegion = CreateRectRgn(0, 0, 0, 0);
    if (!taskbarRegion) return false;
    const int regionType = GetWindowRgn(taskbar, taskbarRegion);
    RECT regionBounds{};
    const int regionBox = GetRgnBox(taskbarRegion, &regionBounds);
    DeleteObject(taskbarRegion);
    if ((regionType != SIMPLEREGION && regionType != COMPLEXREGION) ||
        regionBox == ERROR || regionBox == NULLREGION) return false;

    const int left = static_cast<int>(taskbarRect.left + regionBounds.left) + 8;
    const int right = static_cast<int>(taskbarRect.left + regionBounds.right) - 8;
    const int top = static_cast<int>(taskbarRect.top + regionBounds.top);
    const int bottom = static_cast<int>(taskbarRect.top + regionBounds.bottom);

    // Reserve the actual notification-area width. On Windows 11 its host
    // is usually nested below Shell_TrayWnd rather than a direct child.
    HWND tray = FindTrayNotifyWindow(taskbar);
    RECT trayRect{};
    int availableRight = right;
    if (IsWindow(tray) && GetWindowRect(tray, &trayRect)) {
        availableRight = (std::min)(availableRight,
            static_cast<int>(trayRect.left) - 8);
    } else {
        // Fallback to the rightmost visible taskbar child that occupies the
        // notification-area end of the bar; do not place over centered apps.
        struct RightChildSearch { int taskbarRight; int bestLeft; } search{right, right};
        EnumChildWindows(taskbar, [](HWND child, LPARAM parameter) -> BOOL {
            auto* data = reinterpret_cast<RightChildSearch*>(parameter);
            if (!IsWindowVisible(child)) return TRUE;
            RECT r{};
            if (!GetWindowRect(child, &r)) return TRUE;
            const int width = r.right - r.left;
            const int height = r.bottom - r.top;
            if (width >= 40 && height >= 12 &&
                r.right >= data->taskbarRight - 4 &&
                r.left < data->bestLeft) data->bestLeft = r.left;
            return TRUE;
        }, reinterpret_cast<LPARAM>(&search));
        if (search.bestLeft < right - 20)
            availableRight = (std::min)(availableRight, search.bestLeft - 8);
    }

    const int availableWidth = availableRight - left;
    const int taskbarHeight = bottom - top;
    // Keep the five-metric strip proportional instead of squeezing width
    // and height independently on narrow RoundedTB layouts.
    const double scale = (std::min)({1.0,
        static_cast<double>(availableWidth) / STRIP_W,
        static_cast<double>(taskbarHeight - 4) / 48.0});
    if (scale < 0.42) {
        ShowWindow(hwnd, SW_HIDE);
        return false;
    }
    const int width = static_cast<int>(std::lround(STRIP_W * scale));
    const int height = static_cast<int>(std::lround(48.0 * scale));
    const int x = availableRight - width;
    const int y = top + (taskbarHeight - height) / 2;

    SetLastError(0);
    SetWindowLongPtrW(hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(taskbar));
    if (GetLastError() != 0) return false;

    g_taskbar = taskbar;
    g_roundedTaskbarOverlay = true;
    if (IsFullscreenForegroundOnTaskbarMonitor(taskbar)) {
        ShowWindow(hwnd, SW_HIDE);
        return true;
    }

    SetWindowPos(hwnd, HWND_TOP, x, y, width, height,
        SWP_NOACTIVATE | SWP_SHOWWINDOW);
    return true;
}

void DB11L_CALL OnDeskbandEvent(void* userData, const db11l_event* event) {
    HWND hostedWindow = static_cast<HWND>(userData);
    if (!event) return;
    switch (event->kind) {
    case DB11L_EVENT_ATTACHED:
        g_hostAttachPending = false;
        g_taskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
        if (IsWindow(hostedWindow) && !g_roundedTaskbarOverlay) {
            ShowWindow(hostedWindow, SW_SHOWNOACTIVATE);
            InvalidateRect(hostedWindow, nullptr, FALSE);
        }
        break;
    case DB11L_EVENT_ATTACH_FAILED:
    case DB11L_EVENT_ERROR:
        g_hostAttachPending = false;
        LogDeskbandError(L"taskbar attachment", event->result);
        if (IsWindow(g_controller)) PostMessageW(g_controller, WM_RETRY_HOST, 0, 0);
        break;
    case DB11L_EVENT_TASKBAR_WINDOW_RECREATION_REQUIRED:
    case DB11L_EVENT_TASKBAR_WINDOW_RECREATED:
    case DB11L_EVENT_TASKBAR_WINDOW_DISAPPEARED:
    case DB11L_EVENT_TASKBAR_DPI_CHANGED:
        g_hostAttachPending = false;
        if (IsWindow(g_controller)) PostMessageW(g_controller, WM_RECREATE_MONITOR, 0, 0);
        break;
    default:
        break;
    }
}

void RestoreTaskList() {
    if (g_deskbandHost && g_dbHostDestroy) {
        g_dbHostDestroy(g_deskbandHost);
        g_deskbandHost = nullptr;
    }
    g_hostAttachPending = false;
    if (g_roundedTaskbarOverlay && IsWindow(g_monitor)) {
        ShowWindow(g_monitor, SW_HIDE);
        SetWindowLongPtrW(g_monitor, GWLP_HWNDPARENT, 0);
    }
    g_roundedTaskbarOverlay = false;
    g_taskbar = nullptr;
}

bool IsDeskbandAttached() {
    if (!g_deskbandHost || !g_dbHostIsAttached) return false;
    int32_t attached = 0;
    return g_dbHostIsAttached(g_deskbandHost, &attached) == DB11L_OK && attached != 0;
}

bool AttachToTaskbar(HWND hwnd) {
    HWND taskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (IsWindow(taskbar) && HasRoundedTaskbarRegion(taskbar)) {
        if (g_deskbandHost && g_dbHostDestroy) {
            g_dbHostDestroy(g_deskbandHost);
            g_deskbandHost = nullptr;
            g_hostAttachPending = false;
        }
        return PositionRoundedTaskbarOverlay(hwnd);
    }
    if (g_roundedTaskbarOverlay) {
        ShowWindow(hwnd, SW_HIDE);
        SetWindowLongPtrW(hwnd, GWLP_HWNDPARENT, 0);
        g_roundedTaskbarOverlay = false;
        g_taskbar = nullptr;
    }
    if (g_deskbandHost) return IsDeskbandAttached() || g_hostAttachPending;
    if (!LoadDeskbandApi()) {
        OutputDebugStringW(L"Taskbar Monitor: deskband11lib.dll could not be loaded.\\n");
        return false;
    }

    db11l_options options{};
    int32_t result = g_dbOptionsInit(&options, static_cast<uint32_t>(sizeof(options)));
    if (result != DB11L_OK) {
        LogDeskbandError(L"options initialization", result);
        return false;
    }
    options.animate_layout_changes = 0;
    options.high_refresh_rate_mode = 0;
    options.track_taskbar_buttons = 1;
    options.track_notification_area = 1;
    options.preferred_monitor_identity = 0;
    options.allow_fixed_slot_resize = 1;
    options.placement = DB11L_PLACEMENT_BEFORE_NOTIFICATION_AREA;
    options.manual_slot_priority = 100;
    options.preferred_width = static_cast<double>(STRIP_W);
    options.preferred_height = 48.0;
    options.layout_refresh_interval = 1000.0;

    result = g_dbHostCreate(hwnd, &options, OnDeskbandEvent, hwnd, &g_deskbandHost);
    if (result != DB11L_OK) {
        g_deskbandHost = nullptr;
        LogDeskbandError(L"host creation", result);
        return false;
    }

    g_hostAttachPending = true;
    result = g_dbHostAttachReady(g_deskbandHost);
    if (result != DB11L_OK) {
        g_hostAttachPending = false;
        LogDeskbandError(L"layout-ready attachment", result);
        g_dbHostDestroy(g_deskbandHost);
        g_deskbandHost = nullptr;
        return false;
    }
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
void EnsureDrawingResources() {
    if(!g_panelBrush||g_cachedPanel!=g_panelColor){if(g_panelBrush)DeleteObject(g_panelBrush);g_panelBrush=CreateSolidBrush(g_panelColor);g_cachedPanel=g_panelColor;}
    if(!g_emptyBrush||g_cachedEmpty!=g_emptyColor){if(g_emptyBrush)DeleteObject(g_emptyBrush);g_emptyBrush=CreateSolidBrush(g_emptyColor);g_cachedEmpty=g_emptyColor;}
    if(!g_fillBrush||g_cachedFill!=g_fillColor){if(g_fillBrush)DeleteObject(g_fillBrush);g_fillBrush=CreateSolidBrush(g_fillColor);g_cachedFill=g_fillColor;}
    if(!g_outlinePen||g_cachedOutline!=g_outlineColor){if(g_outlinePen)DeleteObject(g_outlinePen);g_outlinePen=CreatePen(PS_SOLID,3,g_outlineColor);g_cachedOutline=g_outlineColor;}
    for(size_t i=0;i<5;++i) if(!g_metricBrushes[i]||g_cachedMetricColors[i]!=g_metricColors[i]) {if(g_metricBrushes[i])DeleteObject(g_metricBrushes[i]);g_metricBrushes[i]=CreateSolidBrush(g_metricColors[i]);g_cachedMetricColors[i]=g_metricColors[i];}
}
void DestroyDrawingResources(){for(auto& b:g_metricBrushes){if(b)DeleteObject(b);b=nullptr;}if(g_panelBrush)DeleteObject(g_panelBrush);g_panelBrush=nullptr;if(g_emptyBrush)DeleteObject(g_emptyBrush);g_emptyBrush=nullptr;if(g_fillBrush)DeleteObject(g_fillBrush);g_fillBrush=nullptr;if(g_outlinePen)DeleteObject(g_outlinePen);g_outlinePen=nullptr;}

void DrawShieldCell(HDC dc, int x, int y, int w, int h, bool pointDown, double fillAmount, bool fillFromBottom, HBRUSH metricBrush) {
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
    HBRUSH oldBrush = (HBRUSH)SelectObject(dc, g_emptyBrush);
    Polygon(dc, p, 5);
    if (fillAmount > 0.0) {
        int amount = static_cast<int>(std::round(h * std::clamp(fillAmount, 0.0, 1.0)));
        int top = fillFromBottom ? y + h - amount : y;
        HRGN oldClip = CreateRectRgn(0,0,0,0);
        GetClipRgn(dc, oldClip);
        SelectClipRgn(dc, clip);
        RECT fillRect{x, top, x+w, y+h+1};
        FillRect(dc, &fillRect, metricBrush);
        SelectClipRgn(dc, nullptr);
        DeleteObject(oldClip);
    }
    SelectObject(dc, oldBrush);
    HPEN oldPen = (HPEN)SelectObject(dc, g_outlinePen);
    HBRUSH hollow = (HBRUSH)GetStockObject(HOLLOW_BRUSH);
    HBRUSH prior = (HBRUSH)SelectObject(dc, hollow);
    Polygon(dc, p, 5);
    SelectObject(dc, prior); SelectObject(dc, oldPen);
    DeleteObject(clip);
}
void DrawHoneycomb(HDC dc, const RECT& rc, const std::array<Meter,5>& meters) {
    // Color-key only the empty panel area. Cell fills, outlines, and logos
    // remain visible over the taskbar background.
    HBRUSH transparentBrush = CreateSolidBrush(RGB(1, 2, 3));
    FillRect(dc, &rc, transparentBrush);
    DeleteObject(transparentBrush);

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

            DrawShieldCell(dc, upperX, topY, cellW, cellH, true, upperFill, fillFromBottom, g_metricBrushes[m]);
            DrawShieldCell(dc, lowerX, bottomY, cellW, cellH, false, lowerFill, fillFromBottom, g_metricBrushes[m]);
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
    EnsureDrawingResources();
    RECT rc{}; GetClientRect(hwnd,&rc);
    double dl=std::min(100.0,g_diskValue/(50.0*1024.0*1024.0)*100.0);
    double nl=std::min(100.0,g_netValue/(50.0*1024.0*1024.0)*100.0);
    std::array<Meter,5> meters{{
        {L"CPU",RGB(255,116,74),g_enabled[0]?g_cpuValue:0.0,L""},
        {L"RAM",RGB(90,170,255),g_enabled[1]?g_ramValue:0.0,L""},
        {L"DISK",RGB(190,135,255),g_enabled[2]?dl:0.0,L""},
        {L"NET",RGB(73,207,220),g_enabled[3]?nl:0.0,L""},
        {L"GPU",RGB(125,220,135),g_enabled[4]?g_gpuValue:0.0,L""}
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
    g_refreshMs = GetPrivateProfileIntW(L"General", L"RefreshMs", 100, path.c_str());
    g_refreshMs = (std::clamp)(g_refreshMs, 50u, 2000u);
    const wchar_t* keys[]={L"CPU",L"RAM",L"Disk",L"Network",L"GPU"};
    for(size_t i=0;i<g_enabled.size();++i) {g_enabled[i]=GetPrivateProfileIntW(L"Monitoring",keys[i],1,path.c_str())!=0; wchar_t ck[32]{}; swprintf_s(ck,L"%sFill",keys[i]); g_metricColors[i]=GetPrivateProfileIntW(L"MetricColors",ck,g_metricColors[i],path.c_str());}
}

void SaveMetricColor(size_t i,COLORREF c){const wchar_t* k[]={L"CPUFill",L"RAMFill",L"DiskFill",L"NetworkFill",L"GPUFill"};wchar_t v[32]{};swprintf_s(v,L"%u",static_cast<unsigned>(c));auto p=SettingsPath();WritePrivateProfileStringW(L"MetricColors",k[i],v,p.c_str());if(IsWindow(g_monitor))InvalidateRect(g_monitor,nullptr,FALSE);}
void ChooseMetricColor(HWND h,size_t i){CHOOSECOLORW cc{};cc.lStructSize=sizeof(cc);cc.hwndOwner=h;cc.rgbResult=g_metricColors[i];cc.lpCustColors=g_customColors;cc.Flags=CC_FULLOPEN|CC_RGBINIT;if(ChooseColorW(&cc)){g_metricColors[i]=cc.rgbResult;SaveMetricColor(i,cc.rgbResult);}}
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


bool StartupEnabled() {
    HKEY key{};
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) return false;
    DWORD type=0, size=0;
    LONG result=RegQueryValueExW(key,L"TaskbarMonitor",nullptr,&type,nullptr,&size);
    RegCloseKey(key);
    return result==ERROR_SUCCESS;
}
bool SetStartup(bool enabled) {
    HKEY key{};
    if(RegCreateKeyExW(HKEY_CURRENT_USER,L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",0,nullptr,0,KEY_SET_VALUE,nullptr,&key,nullptr)!=ERROR_SUCCESS) return false;
    LONG result=ERROR_SUCCESS;
    if(enabled) {
        std::wstring command=L"\"" + ExeFolder() + L"\\TaskbarMonitor.exe\"";
        result=RegSetValueExW(key,L"TaskbarMonitor",0,REG_SZ,reinterpret_cast<const BYTE*>(command.c_str()),static_cast<DWORD>((command.size()+1)*sizeof(wchar_t)));
    } else {
        result=RegDeleteValueW(key,L"TaskbarMonitor");
        if(result==ERROR_FILE_NOT_FOUND) result=ERROR_SUCCESS;
    }
    RegCloseKey(key);
    return result==ERROR_SUCCESS;
}
void SaveMonitoringOption(size_t index){const wchar_t* keys[]={L"CPU",L"RAM",L"Disk",L"Network",L"GPU"};const auto path=SettingsPath();WritePrivateProfileStringW(L"Monitoring",keys[index],g_enabled[index]?L"1":L"0",path.c_str());if(IsWindow(g_monitor))InvalidateRect(g_monitor,nullptr,FALSE);}
void SaveRefreshInterval() {
    wchar_t value[16]{};
    swprintf_s(value,L"%u",g_refreshMs);
    const auto path=SettingsPath();
    WritePrivateProfileStringW(L"General",L"RefreshMs",value,path.c_str());
    if(IsWindow(g_monitor)) SetTimer(g_monitor,TIMER_ID,g_refreshMs,nullptr);
}
LRESULT CALLBACK SettingsProc(HWND hwnd,UINT msg,WPARAM wp,LPARAM lp) {
    switch(msg) {
    case WM_CREATE: {
        CreateWindowW(L"BUTTON",L"Start Taskbar Monitor with Windows",WS_CHILD|WS_VISIBLE|BS_AUTOCHECKBOX,16,16,310,24,hwnd,reinterpret_cast<HMENU>(ID_STARTUP),g_instance,nullptr);
        SendDlgItemMessageW(hwnd,ID_STARTUP,BM_SETCHECK,StartupEnabled()?BST_CHECKED:BST_UNCHECKED,0);
        CreateWindowW(L"STATIC",L"Appearance",WS_CHILD|WS_VISIBLE,16,52,280,20,hwnd,nullptr,g_instance,nullptr);
        CreateWindowW(L"BUTTON",L"Panel background...",WS_CHILD|WS_VISIBLE,16,76,145,28,hwnd,reinterpret_cast<HMENU>(ID_PANEL),g_instance,nullptr);
        CreateWindowW(L"BUTTON",L"Unfilled cells...",WS_CHILD|WS_VISIBLE,176,76,145,28,hwnd,reinterpret_cast<HMENU>(ID_EMPTY),g_instance,nullptr);
        CreateWindowW(L"BUTTON",L"Progress fill...",WS_CHILD|WS_VISIBLE,16,112,145,28,hwnd,reinterpret_cast<HMENU>(ID_FILL),g_instance,nullptr);
        CreateWindowW(L"BUTTON",L"Cell outlines...",WS_CHILD|WS_VISIBLE,176,112,145,28,hwnd,reinterpret_cast<HMENU>(ID_OUTLINE),g_instance,nullptr);
        CreateWindowW(L"STATIC",L"Individual meter fill colors",WS_CHILD|WS_VISIBLE,16,152,280,20,hwnd,nullptr,g_instance,nullptr);
        const wchar_t* labels[]={L"CPU color...",L"RAM color...",L"Disk color...",L"Network color...",L"GPU color..."}; for(int i=0;i<5;++i){int col=i%2,row=i/2;CreateWindowW(L"BUTTON",labels[i],WS_CHILD|WS_VISIBLE,16+col*160,176+row*32,145,26,hwnd,reinterpret_cast<HMENU>(ID_COLOR_CPU+i),g_instance,nullptr);}
        CreateWindowW(L"STATIC",L"Refresh interval",WS_CHILD|WS_VISIBLE,16,264,160,20,hwnd,nullptr,g_instance,nullptr); wchar_t value[32]{};swprintf_s(value,L"%u ms",g_refreshMs);CreateWindowW(L"STATIC",value,WS_CHILD|WS_VISIBLE|SS_RIGHT,240,264,80,20,hwnd,reinterpret_cast<HMENU>(ID_REFRESH_VALUE),g_instance,nullptr);
        HWND slider=CreateWindowW(TRACKBAR_CLASSW,L"",WS_CHILD|WS_VISIBLE|TBS_AUTOTICKS|TBS_HORZ,16,286,305,36,hwnd,reinterpret_cast<HMENU>(ID_REFRESH),g_instance,nullptr);SendMessageW(slider,TBM_SETRANGE,TRUE,MAKELONG(50,2000));SendMessageW(slider,TBM_SETPAGESIZE,0,50);SendMessageW(slider,TBM_SETPOS,TRUE,g_refreshMs);
        CreateWindowW(L"STATIC",L"Monitoring",WS_CHILD|WS_VISIBLE,16,330,280,20,hwnd,nullptr,g_instance,nullptr);for(int i=0;i<5;++i){int col=i%2,row=i/2;HWND cb=CreateWindowW(L"BUTTON",g_monitorLabels[i],WS_CHILD|WS_VISIBLE|BS_AUTOCHECKBOX,16+col*160,354+row*27,145,22,hwnd,reinterpret_cast<HMENU>(g_monitorControlIds[i]),g_instance,nullptr);SendMessageW(cb,BM_SETCHECK,g_enabled[i]?BST_CHECKED:BST_UNCHECKED,0);}CreateWindowW(L"STATIC",L"Disabled metrics keep their space but show empty cells.",WS_CHILD|WS_VISIBLE,16,438,310,20,hwnd,nullptr,g_instance,nullptr);
        return 0;
    }
    case WM_COMMAND: {
        int id=LOWORD(wp);
        if(id==ID_STARTUP && HIWORD(wp)==BN_CLICKED) {
            bool on=SendDlgItemMessageW(hwnd,ID_STARTUP,BM_GETCHECK,0,0)==BST_CHECKED;
            if(!SetStartup(on)) {
                MessageBoxW(hwnd,L"Could not change the Windows startup setting.",L"Taskbar Monitor",MB_ICONWARNING);
                SendDlgItemMessageW(hwnd,ID_STARTUP,BM_SETCHECK,on?BST_UNCHECKED:BST_CHECKED,0);
            }
        } else if(id==ID_PANEL) ChooseMonitorColor(g_monitor,g_panelColor,L"Panel");
        else if(id==ID_EMPTY) ChooseMonitorColor(g_monitor,g_emptyColor,L"Empty");
        else if(id==ID_FILL) ChooseMonitorColor(g_monitor,g_fillColor,L"Fill");
        else if(id==ID_OUTLINE) ChooseMonitorColor(g_monitor,g_outlineColor,L"Outline");
        else if(id>=ID_COLOR_CPU && id<=ID_COLOR_GPU) ChooseMetricColor(g_monitor,static_cast<size_t>(id-ID_COLOR_CPU));
        else if(id>=ID_CPU && id<=ID_GPU) {size_t index=static_cast<size_t>(id-ID_CPU);g_enabled[index]=SendDlgItemMessageW(hwnd,id,BM_GETCHECK,0,0)==BST_CHECKED;SaveMonitoringOption(index);}
        
        return 0;
    }
    case WM_HSCROLL: {HWND slider=reinterpret_cast<HWND>(lp);if(slider&&GetDlgCtrlID(slider)==ID_REFRESH){g_refreshMs=static_cast<UINT>(SendMessageW(slider,TBM_GETPOS,0,0));wchar_t v[32]{};swprintf_s(v,L"%u ms",g_refreshMs);SetDlgItemTextW(hwnd,ID_REFRESH_VALUE,v);if(IsWindow(g_monitor))SetTimer(g_monitor,TIMER_ID,g_refreshMs,nullptr);if(LOWORD(wp)==SB_ENDSCROLL)SaveRefreshInterval();}return 0;}
    case WM_CLOSE: DestroyWindow(hwnd); return 0;
    case WM_DESTROY: if(g_settings==hwnd) g_settings=nullptr; return 0;
    }
    return DefWindowProcW(hwnd,msg,wp,lp);
}
void OpenSettings(HWND owner) {
    if(IsWindow(g_settings)) { ShowWindow(g_settings,SW_SHOWNORMAL); SetForegroundWindow(g_settings); return; }
    const wchar_t cls[]=L"TaskbarMonitorSettingsWindow";
    WNDCLASSW wc{}; wc.lpfnWndProc=SettingsProc; wc.hInstance=g_instance; wc.lpszClassName=cls; wc.hCursor=LoadCursorW(nullptr,IDC_ARROW);
    RegisterClassW(&wc);
    g_settings=CreateWindowExW(WS_EX_DLGMODALFRAME,cls,L"Taskbar Monitor Settings",WS_CAPTION|WS_SYSMENU,CW_USEDEFAULT,CW_USEDEFAULT,350,500,owner,nullptr,g_instance,nullptr);
    if(g_settings) { ShowWindow(g_settings,SW_SHOW); UpdateWindow(g_settings); }
}

void ShowContextMenu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    HMENU colors = CreatePopupMenu();
    AppendMenuW(colors, MF_STRING, 10, L"Panel background...");
    AppendMenuW(colors, MF_STRING, 11, L"Unfilled cells...");
    AppendMenuW(colors, MF_STRING, 12, L"Progress fill...");
    AppendMenuW(colors, MF_STRING, 13, L"Cell outlines...");
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(colors), L"Customize colors");
    AppendMenuW(menu, MF_STRING, 20, L"Settings...");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 1, L"Exit Taskbar Monitor");
    POINT p{}; GetCursorPos(&p); SetForegroundWindow(hwnd);
    UINT selected = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
    switch (selected) {
    case 20: OpenSettings(hwnd); break;
    case 10: ChooseMonitorColor(hwnd, g_panelColor, L"Panel"); break;
    case 11: ChooseMonitorColor(hwnd, g_emptyColor, L"Empty"); break;
    case 12: ChooseMonitorColor(hwnd, g_fillColor, L"Fill"); break;
    case 13: ChooseMonitorColor(hwnd, g_outlineColor, L"Outline"); break;
    case 1: if (g_controller) DestroyWindow(g_controller); else DestroyWindow(hwnd); break;
    }
}

HWND CreateMonitorWindow() {
    const wchar_t CLASS_NAME[] = L"TaskbarMonitorEmbeddedWindow";
    HWND monitor = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
        CLASS_NAME, L"Taskbar Monitor", WS_POPUP, 0, 0, STRIP_W, 48,
        nullptr, nullptr, g_instance, nullptr);
    if (monitor) {
        SetLayeredWindowAttributes(monitor, RGB(1, 2, 3), 0, LWA_COLORKEY);
        g_monitor = monitor;
    }
    return monitor;
}

LRESULT CALLBACK ControllerProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE:
        SetTimer(hwnd, WATCHDOG_TIMER_ID, 500, nullptr);
        return 0;
    case WM_TIMER:
        if (!g_shuttingDown && !IsWindow(g_monitor)) CreateMonitorWindow();
        return 0;
    case WM_RECREATE_MONITOR:
        if (!g_shuttingDown) {
            g_recreateInProgress = true;
            if (IsWindow(g_monitor)) DestroyWindow(g_monitor);
            g_recreateInProgress = false;
            if (!g_shuttingDown) CreateMonitorWindow();
        }
        return 0;
    case WM_RETRY_HOST:
        if (!g_shuttingDown && IsWindow(g_monitor)) {
            RestoreTaskList();
            AttachToTaskbar(g_monitor);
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
        SetTimer(hwnd, TIMER_ID, g_refreshMs, nullptr);
        // Keep the top-level window hidden until Deskband11Lib confirms
        // that it has been attached and positioned inside the taskbar.
        // OnDeskbandEvent shows it after DB11L_EVENT_ATTACHED.
        AttachToTaskbar(hwnd);
        return 0;
    case WM_TIMER: {
        const bool visualChanged=UpdateMetrics();
        // Retry only when the hosting library has no active or pending attachment.
        static unsigned attachTick = 0;
        if (++attachTick >= 3) {
            attachTick = 0;
            if (g_roundedTaskbarOverlay) AttachToTaskbar(hwnd);
            else if (!g_deskbandHost && !g_hostAttachPending) AttachToTaskbar(hwnd);
            else if (g_deskbandHost && !g_hostAttachPending && !IsDeskbandAttached() && g_dbHostRefresh)
                g_dbHostRefresh(g_deskbandHost);
        }
        if(visualChanged) InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_PAINT: Paint(hwnd); return 0;
    case WM_ERASEBKGND: return 1;
    // Handle the mouse button directly. Relying on DefWindowProc to synthesize
    // WM_CONTEXTMENU is unreliable for this layered, non-activating popup.
    case WM_RBUTTONUP:
        ShowContextMenu(hwnd);
        return 0;
    case WM_CONTEXTMENU:
        ShowContextMenu(hwnd);
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd, TIMER_ID);
        if (g_monitor == hwnd) g_monitor = nullptr;
        RestoreTaskList();
        if (!g_shuttingDown && !g_recreateInProgress && IsWindow(g_controller)) PostMessageW(g_controller, WM_RECREATE_MONITOR, 0, 0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    g_instance = instance;
    if (!SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
        MessageBoxW(nullptr, L"Taskbar Monitor requires per-monitor DPI awareness to integrate with the Windows 11 taskbar.", L"Taskbar Monitor", MB_ICONERROR);
        return 1;
    }
    INITCOMMONCONTROLSEX controls{sizeof(controls),ICC_BAR_CLASSES};InitCommonControlsEx(&controls);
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

    const wchar_t SETTINGS_CLASS[] = L"TaskbarMonitorSettingsWindow";
    WNDCLASSW settingsClass{}; settingsClass.lpfnWndProc=SettingsProc; settingsClass.hInstance=instance; settingsClass.lpszClassName=SETTINGS_CLASS; RegisterClassW(&settingsClass);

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
    DestroyDrawingResources();
    for (auto& icon : g_icons) icon.reset();
    Gdiplus::GdiplusShutdown(g_gdiplusToken);
    return 0;
}
