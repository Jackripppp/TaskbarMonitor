# Taskbar Monitor

A lightweight Windows 10 x64 system monitor designed to live inside the Windows taskbar.

## Current development build
- Parents its strip window to the Windows taskbar window (Shell_TrayWnd).
- Reserves room by adjusting the Windows 10 task-list host (ReBarWindow32).
- Restores the task-list rectangle on exit.
- Does not use a floating-window fallback; it retries taskbar attachment instead.
- Displays CPU, RAM, disk throughput, network throughput and GPU engine utilization.
- Right-click the strip and choose Exit Taskbar Monitor to close it.

## Notes
- The first release targets the standard horizontal Windows 10 taskbar.
- The strip is placed immediately left of the notification area.
- Performance-counter availability depends on Windows and installed drivers.
- Explorer restart recovery and physical Windows 10 testing remain part of validation.

## Build
Use the included GitHub Actions workflow to build the Windows x64 executable.
