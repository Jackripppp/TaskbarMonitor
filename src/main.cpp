#include <windows.h>
#include <windowsx.h>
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
HWND g_taskbar = nullptr, g_rebar = nullptr;
HWND g_monitor = nullptr, g_controller = nullptr, g_settings = nullptr;
HWND g_tooltip = nullptr;
std::array<std::array<wchar_t,128>,5> g_tooltipText{};
HINSTANCE g_instance = nullptr;
bool g_shuttingDown = false;
constexpr UINT_PTR WATCHDOG_TIMER_ID = 2;
constexpr UINT WM_RECREATE_MONITOR = WM_APP + 17;
constexpr int ID_STARTUP=201, ID_PANEL=202, ID_EMPTY=203, ID_FILL=204, ID_OUTLINE=205, ID_REFRESH=206, ID_APPLY=207;
constexpr int ID_CPU=208, ID_RAM=209, ID_DISK=210, ID_NET=211, ID_GPU=212;
constexpr int ID_COLOR_CPU=213, ID_COLOR_RAM=214, ID_COLOR_DISK=215, ID_COLOR_NET=216, ID_COLOR_GPU=217, ID_REFRESH_VALUE=218;
const int g_monitorControlIds[5]={ID_CPU,ID_RAM,ID_DISK,ID_NET,ID_GPU};
const wchar_t* g_monitorLabels[5]={L"CPU",L"Memory (RAM)",L"Disk",L"Network",L"GPU"};
RECT g_rebarOriginal{};
bool g_haveRebarOriginal = false;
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

std::wstring FormatRate(double bytesPerSecond) {
    wchar_t value[64]{};
    if (bytesPerSecond >= 1024.0*1024.0) swprintf_s(value,L"%.2f MB/s",bytesPerSecond/(1024.0*1024.0));
    else if (bytesPerSecond >= 1024.0) swprintf_s(value,L"%.1f KB/s",bytesPerSecond/1024.0);
    else swprintf_s(value,L"%.0f B/s",bytesPerSecond);
    return value;
}

std::wstring g_tooltipCurrentText;

LRESULT CALLBACK MetricTooltipProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps{}; HDC dc=BeginPaint(hwnd,&ps);
        RECT rc{}; GetClientRect(hwnd,&rc);
        HBRUSH bg=CreateSolidBrush(RGB(35,35,38));
        FillRect(dc,&rc,bg); DeleteObject(bg);
        HPEN pen=CreatePen(PS_SOLID,1,RGB(105,105,110));
        HGDIOBJ oldPen=SelectObject(dc,pen);
        HGDIOBJ oldBrush=SelectObject(dc,GetStockObject(HOLLOW_BRUSH));
        Rectangle(dc,0,0,rc.right,rc.bottom);
        SelectObject(dc,oldBrush); SelectObject(dc,oldPen); DeleteObject(pen);
        SetBkMode(dc,TRANSPARENT); SetTextColor(dc,RGB(245,245,245));
        HFONT font=static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
        HGDIOBJ oldFont=SelectObject(dc,font);
        RECT textRc{9,3,rc.right-9,rc.bottom-3};
        DrawTextW(dc,g_tooltipCurrentText.c_str(),-1,&textRc,DT_SINGLELINE|DT_VCENTER|DT_LEFT|DT_NOPREFIX);
        SelectObject(dc,oldFont); EndPaint(hwnd,&ps); return 0;
    }
    if(msg==WM_ERASEBKGND) return 1;
    if(msg==WM_NCHITTEST) return HTTRANSPARENT;
    return DefWindowProcW(hwnd,msg,wp,lp);
}

void UpdateMetricTooltips() {
    if (!IsWindow(g_monitor)) return;
    MEMORYSTATUSEX memory{}; memory.dwLength=sizeof(memory);
    const bool haveMemory=GlobalMemoryStatusEx(&memory)!=FALSE;
    const double usedGB=haveMemory?double(memory.ullTotalPhys-memory.ullAvailPhys)/(1024.0*1024.0*1024.0):0.0;
    const double totalGB=haveMemory?double(memory.ullTotalPhys)/(1024.0*1024.0*1024.0):0.0;
    const wchar_t* labels[]={L"CPU",L"RAM",L"DISK",L"NET",L"GPU"};
    for(size_t i=0;i<5;++i) {
        std::wstring value;
        if(!g_enabled[i]) value=L"Disabled";
        else if(i==0) { wchar_t b[64]{}; swprintf_s(b,L"%.1f%%",g_cpuValue); value=b; }
        else if(i==1) { wchar_t b[96]{}; swprintf_s(b,L"%.2f / %.2f GB (%.1f%%)",usedGB,totalGB,g_ramValue); value=b; }
        else if(i==2) value=FormatRate(g_diskValue);
        else if(i==3) value=FormatRate(g_netValue);
        else { wchar_t b[64]{}; swprintf_s(b,L"%.1f%%",g_gpuValue); value=b; }
        const std::wstring line=std::wstring(labels[i])+L": "+value;
        wcsncpy_s(g_tooltipText[i].data(),g_tooltipText[i].size(),line.c_str(),_TRUNCATE);
    }
}

int g_activeTooltip = -1;

void ShowMetricTooltip(HWND hwnd, int index, LPARAM lParam) {
    if (!IsWindow(g_tooltip) || index < 0 || index >= 5) return;
    g_tooltipCurrentText=g_tooltipText[index].data();
    POINT pt{GET_X_LPARAM(lParam),GET_Y_LPARAM(lParam)};
    ClientToScreen(hwnd,&pt);
    HDC dc=GetDC(g_tooltip);
    HFONT font=static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
    HGDIOBJ oldFont=SelectObject(dc,font);
    SIZE measured{}; GetTextExtentPoint32W(dc,g_tooltipCurrentText.c_str(),static_cast<int>(g_tooltipCurrentText.size()),&measured);
    SelectObject(dc,oldFont); ReleaseDC(g_tooltip,dc);
    const int width=(std::max)(120,static_cast<int>(measured.cx)+20);
    const int height=(std::max)(26,static_cast<int>(measured.cy)+10);
    SetWindowPos(g_tooltip,HWND_TOPMOST,pt.x+14,pt.y-height-12,width,height,SWP_NOACTIVATE|SWP_SHOWWINDOW);
    InvalidateRect(g_tooltip,nullptr,TRUE);
    g_activeTooltip=index;
}

void CreateMetricTooltips(HWND hwnd) {
    if(g_tooltip) DestroyWindow(g_tooltip);
    g_tooltip=CreateWindowExW(WS_EX_TOPMOST|WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE,
        L"TaskbarMonitorMetricTooltip",L"",WS_POPUP,0,0,160,28,
        hwnd,nullptr,g_instance,nullptr);
    UpdateMetricTooltips();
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
    int x = (std::max)(static_cast<int>(client.left), rightEdge - width - NOTIFY_GAP - 10);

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
    FillRect(dc, &rc, g_panelBrush);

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
        AttachToTaskbar(hwnd);
        CreateMetricTooltips(hwnd);
        UpdateMetrics();
        UpdateMetricTooltips();
        SetTimer(hwnd, TIMER_ID, g_refreshMs, nullptr);
        return 0;
    case WM_TIMER: {
        const bool visualChanged=UpdateMetrics();
        UpdateMetricTooltips();
        // Retry Explorer attachment every five seconds, not on every metric refresh.
        // This avoids repeatedly resizing the task-list area and reduces taskbar flicker.
        static unsigned attachTick = 0;
        if (++attachTick >= 50) {
            attachTick = 0;
            if (!IsWindow(g_taskbar) || GetParent(hwnd) != g_taskbar)
                AttachToTaskbar(hwnd);
        }
        if(visualChanged) InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_MOUSEMOVE: {
        TRACKMOUSEEVENT tme{sizeof(tme),TME_LEAVE,hwnd,0};
        TrackMouseEvent(&tme);
        RECT rc{}; GetClientRect(hwnd,&rc);
        const int x=GET_X_LPARAM(lParam);
        const int section=(rc.right>0)?(std::clamp)(x*5/static_cast<int>(rc.right),0,4):0;
        ShowMetricTooltip(hwnd,section,lParam);
        return 0;
    }
    case WM_MOUSELEAVE: {
        if(g_tooltip && g_activeTooltip>=0) {
            TOOLINFOW ti{}; ti.cbSize=sizeof(ti);
            ti.hwnd=hwnd; ti.uId=static_cast<UINT_PTR>(g_activeTooltip+1);
            ShowWindow(g_tooltip,SW_HIDE);
        }
        g_activeTooltip=-1;
        return 0;
    }
    case WM_PAINT: Paint(hwnd); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_CONTEXTMENU: ShowContextMenu(hwnd); return 0;
    case WM_DESTROY:
        KillTimer(hwnd, TIMER_ID);
        if(g_tooltip) { DestroyWindow(g_tooltip); g_tooltip=nullptr; }
        if (g_monitor == hwnd) g_monitor = nullptr;
        RestoreTaskList();
        if (!g_shuttingDown && IsWindow(g_controller)) PostMessageW(g_controller, WM_RECREATE_MONITOR, 0, 0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    g_instance = instance;
    INITCOMMONCONTROLSEX controls{sizeof(controls),ICC_BAR_CLASSES|ICC_WIN95_CLASSES};InitCommonControlsEx(&controls);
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

    const wchar_t TOOLTIP_CLASS[] = L"TaskbarMonitorMetricTooltip";
    WNDCLASSW tooltipClass{}; tooltipClass.lpfnWndProc=MetricTooltipProc; tooltipClass.hInstance=instance; tooltipClass.lpszClassName=TOOLTIP_CLASS; tooltipClass.hCursor=LoadCursorW(nullptr,IDC_ARROW); tooltipClass.hbrBackground=CreateSolidBrush(RGB(35,35,38)); RegisterClassW(&tooltipClass);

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
