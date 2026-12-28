# Taskbar Monitor

A lightweight native Windows 10 x64 taskbar monitor. The development build uses a connected two-row honeycomb strip, red-to-pink cells, and the supplied CPU, memory, disk, network, and GPU icons.

## Build
```powershell
cmake -S . -B build -A x64
cmake --build build --config Release
```

Keep the assets folder beside TaskbarMonitor.exe. The GitHub Actions artifact includes both the executable and required icons.

## Current behavior and limitations
- Shows overall CPU, physical memory, disk throughput, network throughput, and busiest GPU engine utilization.
- Honeycomb fill updates once per second.
- Right-click the strip and choose Exit Taskbar Monitor to close it.
- Uses Windows 10 Explorer taskbar internals to reserve an inline area; this is experimental and may need adjustment after Windows or Explorer updates.
- Horizontal taskbars only; vertical taskbars are not supported yet.
