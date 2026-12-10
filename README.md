# DeviceBattery

Mouse battery level in the Windows 11 tray, between the chevron and the language indicator. It looks like a part of Windows: same icon font, same text, same hover highlight and tooltip.

Hover over it to see `Charged 57%` or `Charging 57%`. It has no menu or settings.

## Install

Download `DeviceBattery.exe` from [Releases](../../releases), put it anywhere and run it once. It adds itself to startup and pins itself to the tray. If you move the file, run it again from the new place.

To remove it, run `DeviceBattery.exe /uninstall` and delete the file.

## Supported devices

Logitech mice that speak HID++ 2.0, through a receiver or a cable. Tested on a PRO X3 SUPERSTRIKE. G HUB can be running or not.

Headsets have an icon and a slot in the layout, but stay hidden for now (`kDevices` in `src/devices.h`).

## How it works

A tray icon is a 16 px square, so an icon with a number does not fit. The program adds blank tray icons to reserve the space and draws a child window of the taskbar over them. Nothing is injected into Explorer.

The mouse reports its own battery changes, so the program sleeps until one arrives and asks by itself only once in 10 minutes. Idle CPU usage is 0%, with about 1.5 MB of memory in use.

## Build

Needs Visual Studio with the C++ tools. Run `build.bat`; the result is `build\DeviceBattery.exe`.
