# Taskbar Monitor

A lightweight native Windows taskbar-area system monitor.

## Current prototype features
- Overall CPU usage (Windows PDH performance counter)
- Overall memory usage
- Segmented red usage meters
- Small, non-activating overlay positioned over the Windows taskbar
- 500 ms refresh interval

## Current limitations
- The overlay does not reserve space in the taskbar; Windows may move or cover it.
- Disk, network, and GPU monitoring are not implemented yet.
- Color customization, settings UI, tray menu, and Windows startup options are not implemented yet.
- CPU usage depends on Windows performance counters being available.

## Build with GitHub Actions
Every push to `main` and every pull request runs the Windows x64 build workflow. The compiled executable is uploaded as a workflow artifact named `TaskbarMonitor-windows-x64`.

## Build locally
Install Visual Studio 2022 with **Desktop development with C++** and CMake.

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release
```

Run:

```powershell
.\build\Release\TaskbarMonitor.exe
```

## Exit
Right-click the monitor and choose **Exit**.
