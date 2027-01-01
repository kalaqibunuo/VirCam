@echo off
rem Configure + build the PC side (vircam_host.exe, vircam_source.dll, vircam_tray.exe, vcam_probe.exe).
rem   tools\build.cmd [Release|Debug]
rem Finds the MSVC environment through vswhere, falling back to the standard Build Tools location.
setlocal
set "PC_DIR=%~dp0.."
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VCVARS="
if exist "%VSWHERE%" (
    for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
        if exist "%%i\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
    )
)
if not defined VCVARS (
    if exist "%ProgramFiles(x86)%\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat" (
        set "VCVARS=%ProgramFiles(x86)%\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
    ) else if exist "%ProgramFiles%\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" (
        set "VCVARS=%ProgramFiles%\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
    )
)
if not defined VCVARS (
    echo build.cmd: could not find an MSVC installation ^(Visual Studio or Build Tools with the C++ workload^).
    exit /b 1
)
call "%VCVARS%" >nul
cmake -S "%PC_DIR%" -B "%PC_DIR%\build" -A x64
if errorlevel 1 exit /b 1
cmake --build "%PC_DIR%\build" --config %1 --parallel
