# VirCam

把 Android 手机的摄像头变成 Windows 电脑的外接摄像头，通过 USB 数据线连接。电脑上看到的设备名是 **「VirCam (Windows 虚拟摄像头)」**，浏览器、腾讯会议、Windows 相机等需要摄像头的应用都可以直接使用。

- 手机端：Camera2 → MediaCodec 硬件编码 H.264，通过 USB（adb 隧道）推到电脑
- 电脑端：解码后交给自研的 Media Foundation 虚拟摄像头驱动层（无需内核驱动）
- 1080p 30 fps，采集到电脑约 80 ms，解码只缓冲 1 帧

## 系统要求

| | 要求 |
|---|---|
| 电脑 | **Windows 11**（build 22000 以上）。Windows 10 没有用户态虚拟摄像头接口，暂不支持 |
| 手机 | Android 8.0（API 26）以上，开启 **USB 调试** 并授权本机 |
| 连接 | USB 数据线（需要能传数据，不能是纯充电线） |

首次使用时，手机会弹出「允许 USB 调试」授权提示，需要点「允许」。

## 快速开始

1. 手机用数据线连接电脑，USB 调试已授权。
2. 双击 `run-tray.cmd`（或见下方「从命令行运行」）。
3. 等几秒，任务栏通知区域出现 VirCam 图标，手机上的 VirCam App 会自动被拉到前台。
4. 打开相机 / 浏览器 / 腾讯会议，摄像头选择 **「VirCam (Windows 虚拟摄像头)」**。

托盘启动时会自动完成：注册虚拟摄像头 → 在手机上安装并启动 App（App 缺失时）→ 建立 USB 隧道 → 开始推流。断开后会自动重连。

### 托盘菜单

| 操作 | 效果 |
|---|---|
| 左键单击图标 | 显示 / 隐藏预览窗口 |
| 右键 → 显示预览 | 同上 |
| 右键 → 切换到前置 / 后置摄像头 | 实时切换，不断线 |
| 右键 → 重新连接手机 | 手动断开并重连 |
| 右键 → 退出 | 停止并注销虚拟摄像头 |

请始终通过「退出」关闭程序。直接结束进程会让虚拟摄像头残留在系统里，直到下次重启或重新运行并正常退出。

## 从命令行运行

```
pc\build\Release\vircam_tray.exe --adb <adb.exe 路径> --apk <vircam.apk 路径>
```

`--adb` 和 `--apk` 可省略：程序会先找同目录下的 `adb.exe` 和 `vircam.apk`，再找 Android SDK 默认位置。

调试时可以用控制台宿主，能看到实时日志（帧率、码率、延迟、连接状态）。它和托盘**二选一**，不要同时运行：

```
pc\build\Release\vircam_host.exe --adb <adb.exe> --apk <vircam.apk>
```

按 Ctrl+C 退出。可选参数：`--install`（每次连接都重装 APK，开发用）、`--no-camera`（不注册虚拟摄像头，只看日志）、`--serve <文件>`（该文件出现时退出）。

## 从源码构建

### 环境

- Visual Studio 2022/2026 **生成工具**（含 C++ 桌面工作负载）或等效的 MSVC + CMake
- Windows SDK 10.0.26100 或更高（需要 `mfvirtualcamera.h`）
- JDK 17 以上
- Android SDK：build-tools 35、platform android-35、platform-tools

### 电脑端

```
pc\tools\build.cmd Release
```

产物在 `pc\build\Release\`：`vircam_tray.exe`、`vircam_host.exe`、`vircam_source.dll`，以及调试工具 `vcam_probe.exe`、`decode_test.exe`。

重新构建前先退出正在运行的托盘或宿主，否则 `vircam_source.dll` 被占用会导致链接失败。

### 手机端

```
JAVA_HOME=<JDK 路径> bash android\tools\build-debug.sh
```

产物在 `android\app\build\manual\vircam-debug.apk`。这个脚本直接调用 aapt2 / javac / d8 / apksigner，不依赖 Gradle。

安装到手机：

```
adb install -r android\app\build\manual\vircam-debug.apk
```

托盘只在 App 缺失时才自动安装，更新 App 后需要手动安装并重启托盘。

## 项目结构

```
android/                  手机 App（Java）
  app/src/main/java/com/vircam/android/
    MainActivity.java     界面、权限、日志显示
    StreamServer.java     本地 socket 服务、帧协议、控制命令
    CameraEncoder.java    Camera2 → MediaCodec 编码管线
  tools/build-debug.sh    无 Gradle 构建脚本

pc/                       电脑端（C++20）
  common/                 协议定义（protocol.h 帧格式、frame_wire.h 帧分发消息）
  core/                   adb 控制、socket、MF H.264 解码、帧分发（命名管道）、HostEngine
  source/                 MF 虚拟摄像头媒体源 DLL（Activator / MediaSource / MediaStream / FrameClient）
  host/                   控制台宿主 vircam_host.exe
  tray/                   托盘程序 vircam_tray.exe
  tools/                  build.cmd、vcam_probe（枚举/抓帧）、decode_test（解码延迟测试）
  CMakeLists.txt

run-tray.cmd              一键启动托盘
```

## 工作原理

```
手机                                           电脑
┌──────────────────────────┐                 ┌─────────────────────────────────────┐
│ Camera2 ─▶ MediaCodec    │   USB           │ vircam_tray / vircam_host           │
│ (H.264 硬编码)            │ ──────────────▶ │   adb forward tcp:0 localabstract:vircam
│      │                   │                 │   MF H.264 解码 ──▶ FrameHub         │
│ LocalServerSocket        │                 │        (命名管道 \\.\pipe\vircam_frames_v1)
│ ("vircam")               │                 │                    │                │
└──────────────────────────┘                 │   vircam_source.dll（运行在 Frame Server 服务里）
                                             │        │                            │
                                             │   「VirCam (Windows 虚拟摄像头)」    │
                                             │   MF 应用 ◀── ── ▶ DirectShow 应用   │
                                             └─────────────────────────────────────┘
```

- **传输**：`adb forward` 把手机上的本地 socket 映射为电脑上的回环 TCP 端口，不需要额外驱动。
- **虚拟摄像头**：Windows 11 的 `MFCreateVirtualCamera` 允许注册一个用户态媒体源作为摄像头。媒体源 DLL 会被 Frame Server 服务（session 0）加载，所以帧通过命名管道跨会话传递。
- **DirectShow 兼容**：MF 虚拟摄像头对 DirectShow 程序同样可见，所以浏览器、会议软件无需单独适配。
- **低延迟**：编码端禁用 B 帧、1 秒 GOP；解码端开启 `MF_LOW_LATENCY`，只缓冲 1 帧。

## 已验证情况

| 场景 | 结果 |
|---|---|
| Windows 相机应用 | ✅ 用户实测正常 |
| 腾讯会议 | ✅ 用户实测正常 |
| Media Foundation 读取（探针） | ✅ NV12 1920×1080 @ 30 fps |
| DirectShow 读取（ffmpeg） | ✅ YUY2 1920×1080 @ 30 fps |
| 前后摄切换、断线重连 | ✅ 切换实时，重连约 0.4 s |
| 测试设备 | vivo V2352A（Android 16），Windows 11 build 26300 |

## 已知限制

- **手机 App 必须保持在前台**。切到后台或锁屏会断开（重连后自动恢复，但会回到后置摄像头）。这是下一步要解决的问题。
- 重连后摄像头回到后置，不记忆上次选择。
- 目前假设手机横握，暂不支持旋转和镜像。
- 尚未打包为安装包，`adb.exe`、APK 需要手动指定或放在 exe 同目录。
- 只支持一台手机同时连接（自动选第一台已授权的）。

## 开发笔记

调试时最有用的两个工具：

```
vcam_probe --enum                       列出 Media Foundation 看到的摄像头
vcam_probe --grab out.raw 5             从 VirCam 抓 5 帧 NV12 原始数据
decode_test stream.h264                 测解码器缓冲了多少帧
ffmpeg -f dshow -i "video=VirCam (Windows 虚拟摄像头)" -frames:v 1 out.png
```

媒体源 DLL 的日志在 `C:\ProgramData\VirCam\logs\source-<pid>.log`，排查 Frame Server 侧的问题时看这里。

## 路线图

- [x] M0 技术验证：传输、编码、虚拟摄像头可行性
- [x] M1 可用版本：完整链路、托盘程序、相机与会议软件验收
- [ ] M2 稳定与体验：前台服务、记忆摄像头选择、分辨率/码率设置、横竖屏
- [ ] M3 可分发：安装包、ADB 驱动引导、代码签名
- [ ] M4 扩展：USB 网络共享备选通道等
