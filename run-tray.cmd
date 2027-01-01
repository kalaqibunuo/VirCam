@echo off
rem Starts the VirCam tray host with the development paths
rem (adb from the Android SDK, APK from the android build).
rem If you changed the code, rebuild first:  pc\tools\build.cmd Release
start "" "%~dp0pc\build\Release\vircam_tray.exe" ^
  --adb "%LOCALAPPDATA%\Android\Sdk\platform-tools\adb.exe" ^
  --apk "%~dp0android\app\build\manual\vircam-debug.apk"
