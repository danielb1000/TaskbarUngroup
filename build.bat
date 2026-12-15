@echo off
setlocal enabledelayedexpansion
cd /d "%~dp0"

where cl.exe >nul 2>&1
if %ERRORLEVEL% equ 0 goto COMPILE

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" (
    for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS_DIR=%%i"
)
if defined VS_DIR if exist "!VS_DIR!\VC\Auxiliary\Build\vcvarsall.bat" (
    call "!VS_DIR!\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul || exit /b 1
    goto COMPILE
)

echo Visual Studio C++ x64 tools not found.
exit /b 1

:COMPILE
if not exist build mkdir build
del /q build\*.obj build\*.res >nul 2>&1

rc.exe /nologo /i res /fo build\app.res res\app.rc || exit /b 1

cl.exe /nologo /std:c++17 /O2 /EHsc /utf-8 /W4 /MT ^
    /DNOMINMAX /D_UNICODE /DUNICODE /D_WIN32_WINNT=0x0A00 /DWINVER=0x0A00 ^
    /c src\main.cpp /Fobuild\ || exit /b 1

link.exe /nologo /SUBSYSTEM:WINDOWS /ENTRY:wWinMainCRTStartup /OPT:REF /MANIFEST:NO ^
    build\main.obj build\app.res ^
    user32.lib gdi32.lib shell32.lib advapi32.lib ole32.lib oleaut32.lib propsys.lib dwmapi.lib comctl32.lib ^
    /OUT:TaskbarUngroup.exe || exit /b 1

echo Built TaskbarUngroup.exe
