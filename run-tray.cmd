@echo off
rem Starts the VirCam tray host with adb from the Android SDK.
rem Install the phone APK separately via USB debugging before running.
rem If you changed the code, rebuild first:  pc\tools\build.cmd Release
start "" "%~dp0pc\build\Release\vircam_tray.exe" ^
  --adb "%LOCALAPPDATA%\Android\Sdk\platform-tools\adb.exe"
