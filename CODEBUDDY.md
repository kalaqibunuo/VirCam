# CODEBUDDY.md

This file provides guidance to CodeBuddy Code when working with code in this repository.

VirCam turns an Android phone into a Windows 11 virtual camera over USB/adb. The PC side is C++20/MSVC; the Android side is plain Java built without Gradle.

## Commands

- Build the PC side (Release or Debug):
  ```
  pc\tools\build.cmd Release
  ```
  Output goes to `pc\build\<Config>\`: `vircam_tray.exe`, `vircam_host.exe`, `vircam_source.dll`, `vircam_setup.exe`, `vcam_probe.exe`, `decode_test.exe`. Exit any running tray/host first: Frame Server or the host process locks `vircam_source.dll` and linking fails.
- Register the media source DLL once (elevated shell; writes `HKLM\Software\Classes\CLSID\{AFB7BE9E-291A-413F-89E4-E694EE43B289}\InprocServer32`):
  ```
  regsvr32 pc\build\Release\vircam_source.dll
  ```
  Re-register after moving the DLL. If the host reports "is vircam_source.dll registered?", this registration is missing or stale.
- Build the Android APK (Git Bash; the script calls `aapt2`, `javac`, `d8`, `apksigner` directly and uses no network/Gradle):
  ```
  JAVA_HOME="/c/Program Files/Java/jdk-17" bash android/tools/build-debug.sh
  ```
  Output: `android\app\build\manual\vircam-debug.apk`. The Gradle files are present but the script is the real build path.
- Build a release-signed APK (Git Bash; generate a keystore once with `bash android/tools/create-keystore.sh <password> [alias]`, stored gitignored under `android/keystore/`):
  ```
  VIRCAM_KEYSTORE_PASS=<password> bash android/tools/build-release.sh
  ```
  Output: `android\app\build\release\vircam-release.apk`. Env overrides: `VIRCAM_KEYSTORE`, `VIRCAM_KEY_ALIAS`, `VIRCAM_KEY_PASS`, `VIRCAM_VERSION_NAME`, `VIRCAM_VERSION_CODE`.
- Package a distribution (`dist\VirCam-<version>\` + `VirCam-<version>-win-x64.zip`; needs `VIRCAM_KEYSTORE_PASS` unless `-SkipAndroidBuild`/`-ApkPath`; collects adb and `NOTICE.txt` from Android platform-tools; puts the standalone `VirCam-Android.apk` at the dist root, outside `payload\`):
  ```
  pc\tools\package.cmd [-SkipPcBuild] [-SkipAndroidBuild] [-ApkPath <apk>] [-CertPfx <pfx> -CertPassword <pw>]
  ```
  Set `VIRCAM_CERT_PFX`/`VIRCAM_CERT_PASSWORD` (and optionally `VIRCAM_TIMESTAMP_URL`) to sign setup/tray/source DLL with `signtool`. Version comes from `pc\common\version.h`.
- Installer smoke tests without touching Program Files:
  ```
  dist\VirCam-0.1.0\VirCamSetup.exe /S /DIR=D:\tmp\vircam-test /AUTOSTART /LOG=D:\tmp\setup.log
  D:\tmp\vircam-test\uninstall.exe /uninstall /S /LOG=D:\tmp\uninstall.log
  ```
  Both need elevation (`DllRegisterServer` writes HKLM). Silent logs default to `%TEMP%\VirCamSetup.log`. The installer pausing/restarting the `FrameServer` service is what releases `vircam_source.dll`; restore any dev registration with `regsvr32` afterwards if needed.
- Install the phone APK manually via USB debugging: `adb install -r android\app\build\manual\vircam-debug.apk` (or the standalone `dist\VirCam-<version>\VirCam-Android.apk`). The PC never installs or updates the APK automatically; when the app is missing the host reports `phone app is not installed; install VirCam-Android.apk on the phone first`.
- Run the tray (one-click development launcher): `run-tray.cmd`. Or:
  ```
  pc\build\Release\vircam_tray.exe --adb <adb.exe>
  ```
- Run the console host for logs and stdin JSON control (mutually exclusive with the tray; Ctrl+C exits):
  ```
  pc\build\Release\vircam_host.exe --adb <adb.exe>
  ```
  Useful flags: `--no-camera`, `--serve <stopfile>`, `--video 1280x720` (or `1920x1080@60`), `--bitrate <kbps>`, `--mirror`, `--orientation auto|0|90|180|270`, `--dump stream.h264`. Picture flags override and re-save the registry settings. Stdin lines are raw control JSON, e.g. `{"cmd":"camera","facing":"front"}` or `{"cmd":"settings","width":1280,"height":720,"mirror":true,"orientation":-1}`. Not every flag is listed in its usage error text; see `pc/host/main.cpp`.
- No automated test suite exists; this is hardware-in-the-loop. Diagnostic commands:
  ```
  vcam_probe --enum
  vcam_probe --grab out.raw 5
  decode_test stream.h264
  ffmpeg -f dshow -i "video=VirCam (Windows 虚拟摄像头)" -frames:v 1 out.png
  ffprobe -show_streams stream.h264
  adb logcat -s VirCam
  ```
  Logs: media source DLL at `C:\ProgramData\VirCam\logs\source-<pid>.log`; phone diagnostics also arrive at the host as `phone: ...` log lines. Env vars: `VIRCAM_DECODER_THREADS` (default 2) and `VIRCAM_DEBUG` (decoder setup output).

## Architecture

End-to-end path:

```
Camera2 -> SurfaceTexture -> GL rotate/mirror -> MediaCodec H.264
  -> StreamServer LocalServerSocket "vircam" (phone)
  -> adb forward tcp:<port> -> loopback TCP
  -> HostEngine StreamLoop -> MF H.264 decoder -> FrameHub
  -> named pipe \\.\pipe\vircam_frames_v1 (NV12)
  -> FrameClient/MediaSource/MediaStream in vircam_source.dll
  -> Windows MF / DirectShow consumers
```

### PC side

- `pc/common/protocol.h` and `android/.../StreamServer.java` define the same TCP framing: 20-byte little-endian header (`magic 'VCV1'`, length, timestampUs, type, flags) plus payload. Types: `VideoConfig`, `VideoFrame` (Annex-B H.264), `Control` (UTF-8 JSON, both ways), `Ping`/`Pong`. Keep both files in sync.
- `pc/common/frame_wire.h` is a separate format for the named pipe between host and source DLL: tagged messages plus NV12 pixels (`Hello`/`Info`/`Frame`/`Active`) and color flags.
- `pc/core/` builds `vircam_core`. `HostEngine` (`host_engine.cpp`) is the core used by both hosts:
  - starts `FrameHub` and registers the virtual camera with `MFCreateVirtualCamera` (session lifetime, current user);
  - drives adb in a loop: pick first authorized device, check that the phone app is installed (otherwise wait with a clear status), grant camera/notification permissions, launch `MainActivity`, set up `adb forward tcp:0 localabstract:vircam`, retry until a first packet arrives;
  - decodes H.264 with `H264Decoder` (Media Foundation low-latency transform, 2 worker threads) and publishes NV12 frames to `FrameHub`;
  - runs `StreamLoop`: parses the phone `hello`, updates format, compares phone settings with PC settings and sends `settings` only on mismatch, flushes queued control commands only after `hello`, pings once per second for phone/PC clock alignment and latency;
  - reconnects when the stream fails/stalls, and removes the adb forward and virtual camera on stop.
- `pc/core/settings.*`: PC picture settings in `HKCU\Software\VirCam`, serialized as the `settings` JSON command. Valid outputs are forced landscape (`width >= height`); the DirectShow bridge corrupts portrait sizes.
- `FrameHub` (`frame_hub.cpp`): named-pipe server that keeps only the latest frame and pushes it to every client; slow readers drop frames and never block the pipeline. Each media source instance runs in the Frame Server service (session 0), so the pipe ACL deliberately admits LocalService/LocalSystem/interactive users (`SDDL` in `ServerMain`). `Active` messages from source instances drive `ActiveCount()` (consumers actually capturing).
- Virtual camera format is fixed when `MFCreateVirtualCamera` registers the source. `HostEngine::EnsureCameraFormat` re-registers when the stream format changes, but only after `ActiveCount()` drops to 0 so running consumers are not interrupted. Until then `MediaStream` scales mismatched frames into the advertised size.
- `pc/source/` is the COM DLL: `dllmain.cpp` exposes `DllGetClassObject`/`DllRegisterServer`; `Activator` implements `IMFActivate`; `MediaSource`/`MediaStream` implement the single-stream MF media source (offers NV12 and RGB32); `FrameClient` connects to the pipe and feeds samples. It links only MF/COM libs (plus a private copy of `color_convert.cpp`), not `vircam_core`.
- Color coding: on each `VideoConfig`, `ParseSpsColorInfo` reads the H.264 SPS VUI (full range, BT.601/BT.709). That overrides the phone's `hello.colorFlags`; flags travel in `frame_wire::Frame`, the stream media type, and NV12-to-BGRA conversion.
- `pc/core/autostart.*`: per-user autostart in `HKCU\Software\Microsoft\Windows\CurrentVersion\Run\VirCam` (quoted exe path), shared by the tray menu and installer/uninstaller.
- `pc/tray/tray.cpp`: Win32 tray icon + preview window around `HostEngine` (same engine as `pc/host/main.cpp`). Single-instance mutex `Local\VirCamTrayInstance`. Menu changes call `HostEngine::ApplySettings` / `SwitchCamera` / `Reconnect`; it also hosts the "连接助手…" and "开机自启动" actions. Startup opens the connection guide once per user (`HKCU\Software\VirCam\GuideShown`). Shutdown must go through the menu so the virtual camera is removed.
- `pc/tray/guide_dialog.*` + `tray.rc`: modal connection guide that runs `adb version` / `adb devices -l` and reports missing adb, no device, unauthorized, offline or authorized states, explains manual APK installation, and offers "重新检测" and "打开设备管理器".
- `pc/installer/setup_main.cpp`: self-contained Win32 installer/uninstaller. It expects `payload\` beside the executable (tray, source DLL, adb + DLLs + notice), installs to `%ProgramFiles%\VirCam` by default or a user-chosen path in the GUI (`/DIR=` in silent mode), registers the source DLL via `DllRegisterServer`, writes the HKLM Uninstall entry, Start Menu shortcut and optional autostart, and copies itself to `uninstall.exe`. Uninstall runs from a `%TEMP%` copy (and a finalize helper in silent mode) so `uninstall.exe` can remove its own directory. Setup pauses `FrameServer`/`FrameServerMonitor` around DLL replacement/deletion and resumes them if they were running; both the tray and installer run elevated where needed (setup manifest is `requireAdministrator`, tray is `asInvoker`).

### Android side

- `StreamService` is a `camera`-type foreground service: it owns `StreamServer`, the notification, and a partial WakeLock acquired while a PC client is connected. `MainActivity` only requests permissions and starts the service; the manifest makes it `showWhenLocked`/`turnScreenOn` so the PC launching it can legally start the service on a locked phone. The PC must launch the activity before connecting.
- `StreamServer`: listens on `LocalServerSocket("vircam")`, handles one client at a time, reads commands on a separate thread, and runs `CameraEncoder` sessions. A facing or encoder-config change ends the session loop and starts a new `CameraEncoder`; mirroring and forced orientation apply live. Settings are persisted in SharedPreferences file `vircam`.
- `CameraEncoder`: Camera2 -> GL -> MediaCodec. Picks a hardware H.264 encoder supporting size/fps, enables low-latency/B-frame-free settings where available, falls back to platform defaults. Sends the `hello` control event only after the encoder announces its output format. Diagnostics go both to logcat and to the PC as `{"event":"log"}` control packets.
- `GlRenderer` + `DeviceOrientation` handle picture geometry:
  - Many camera HALs already rotate/mirror preview-class streams via buffer transform. `analyzeTransform` reads the `SurfaceTexture` matrix to find `sourceRotation`, `sourceMirrored`, and visible extent. Do not add `SENSOR_ORIENTATION` blindly; it would rotate twice or stretch.
  - Applied rotation is `((sensorOrientation + (front ? -deviceDegrees : +deviceDegrees) - sourceRotation) % 360 + 360) % 360`. Front cameras turn the opposite way because they face the viewer. Source mirroring is undone with `UNMIRROR`, then the user `mirror` option is applied.
  - Output format is landscape (PC settings reject portrait sizes); `GlRenderer` still fits upright portrait content into the frame with black side bars. Orientation comes from the accelerometer (`DeviceOrientation`, hysteresis, keeps last value when flat) or a forced setting (`-1` auto or 0/90/180/270).
- Color hints are requested as full-range BT.601, but the host trusts the SPS VUI first.

### Settings and protocol changes

Both sides remember camera settings independently (PC registry, phone SharedPreferences). If the phone's `hello` reports exactly the PC's saved settings, nothing is sent; on any mismatch the PC sends its `settings` command (so the PC's choice wins) and the phone restarts its encoder if needed. When changing a setting, update all of: `Settings.java` (parse/load/save/hello), `pc/core/settings.*` (`VideoSettings`, registry, JSON), `StreamServer.handleControl`, and the tray menu/CLI parsing as appropriate.
