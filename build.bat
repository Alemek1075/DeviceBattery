@echo off
setlocal
cd /d "%~dp0"
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set VS=%%i
if not defined VS echo Visual Studio with C++ tools not found & exit /b 1
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul
if not exist build mkdir build
rc /nologo /fo build\app.res src\app.rc || exit /b 1
cl /nologo /std:c++17 /utf-8 /W4 /O1 /GL /Gy /GR- /EHs-c- /guard:cf /MT /DUNICODE /D_UNICODE /DNDEBUG /Fobuild\ /Febuild\DeviceBattery.exe ^
  src\main.cpp src\draw.cpp src\battery.cpp build\app.res ^
  /link /LTCG /OPT:REF,ICF /GUARD:CF /CETCOMPAT /SUBSYSTEM:WINDOWS /MANIFEST:NO ^
  user32.lib gdi32.lib advapi32.lib shell32.lib d2d1.lib dwrite.lib hid.lib cfgmgr32.lib || exit /b 1
