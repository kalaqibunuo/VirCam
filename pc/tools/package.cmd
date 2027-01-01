@echo off
rem Packages the PC binaries, Android release APK and ADB tools into dist\VirCam-<version>[-win-x64.zip].
rem   tools\package.cmd [-SkipPcBuild] [-SkipAndroidBuild] [-ApkPath <apk>] [-CertPfx <pfx> -CertPassword <pw>]
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0package.ps1" %*
exit /b %errorlevel%
