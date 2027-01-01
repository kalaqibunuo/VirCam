# VirCam

把 Android 手机的摄像头变成 Windows 电脑的外接摄像头，通过 USB 数据线连接。电脑上看到的设备名是 **「VirCam (Windows 虚拟摄像头)」**，浏览器、腾讯会议、Windows 相机等需要摄像头的应用都可以直接使用。

- 手机端：前台服务 + Camera2 → GL（自动旋转/镜像）→ MediaCodec 硬件编码 H.264，通过 USB（adb 隧道）推到电脑
- 电脑端：解码后交给自研的 Media Foundation 虚拟摄像头驱动层（无需内核驱动）
- 1080p 30 fps，从传感器曝光到电脑解码完成约 100 ms，解码只缓冲 1 帧
- 切后台、熄屏都不断流；记住上次的摄像头、分辨率、码率、镜像和画面方向

> **说明**：本项目完全由 AI Vibe Coding 生成，包括电脑端与手机端代码、构建与打包脚本以及文档。

## 系统要求

| | 要求 |
|---|---|
| 电脑 | **Windows 11**（build 22000 以上）。Windows 10 没有用户态虚拟摄像头接口，暂不支持 |
| 手机 | Android 8.0（API 26）以上，开启 **USB 调试** 并授权本机 |
| 连接 | USB 数据线（需要能传数据，不能是纯充电线） |

首次使用时，手机会弹出「允许 USB 调试」授权提示，需要点「允许」。Android 10 以上手机还需在 USB 连接方式里选择「传输文件」（不能是「仅充电」），否则 adb 看不到设备。

## 快速开始

### 使用安装包

1. 解压 `VirCam-<版本>-win-x64.zip`，运行 `VirCamSetup.exe`（需要管理员权限）；向导中可自行修改安装路径，勾选“开机自动启动 VirCam”或“创建桌面快捷方式（打开预览界面）”。安装程序会注册虚拟摄像头，并把托盘程序、媒体源 DLL 和 adb 工具装好。
2. 在手机上安装解压目录中的 `VirCam-Android.apk`（需要允许安装未知来源应用；若从旧 debug 签名版本升级，需先卸载旧版）。手机端 App 不会由电脑自动安装或更新。
3. 从开始菜单启动 VirCam（托盘常驻），或双击桌面「VirCam」快捷方式直接打开预览与控制面板；手机用数据线连接电脑。首次启动会自动弹出「连接助手」，按提示完成 USB 调试授权和连接模式设置。
4. 手机提示“允许 USB 调试”时点“允许”；Android 10 以上在 USB 连接方式中选择“传输文件”。托盘会拉起手机端 App（锁屏状态下也会亮屏显示）。
5. 打开相机 / 浏览器 / 腾讯会议，摄像头选择 **「VirCam (Windows 虚拟摄像头)」**。
6. 手机可以直接按 Home 切到后台，或者按电源键熄屏，画面都会继续。手机通知栏会有一个 VirCam 常驻通知，上面有「停止」按钮可以停止。

托盘启动时会自动完成：注册虚拟摄像头 → 拉起手机上已安装的 VirCam App → 启动手机端前台服务 → 建立 USB 隧道 → 开始推流。断开后会自动重连；如果手机上未安装 App，连接助手和托盘状态会提示先安装 `VirCam-Android.apk`。

**备选通道（USB 网络共享）**：如果手机无法使用 USB 调试（无法授权、adb 不可用等），可以在手机上打开「USB 网络共享」，再打开并停留在 VirCam App 界面。手机端 App 会在 USB 共享网卡上监听 TCP 17397，电脑端自动探测到后改用这条直连 USB 的通道推流（不经过 adb，不经过 Wi-Fi/局域网）；连上后同样可以切后台或熄屏，预览界面的状态卡片会显示「USB 网络共享」。在使用 `auto` 模式时，adb 可用则优先走 adb。

**局域网通道（同一 Wi-Fi，0.1.1）**：手机和电脑连接同一个 Wi-Fi（或电脑连手机热点）时，在手机 VirCam 界面开启「同一 Wi-Fi 共享」，界面会显示电脑连接地址（如 `192.168.1.26:17398`）和 8 位配对码。电脑端打开托盘预览窗口，在右侧「同一 Wi-Fi 连接」卡片里**只填配对码**（手机地址留空即可，电脑会通过 UDP 广播在同一 Wi-Fi 下自动发现手机；也可以手动填手机地址跳过查找），点「通过同一 Wi-Fi 连接」即可（托盘菜单「同一 Wi-Fi 连接…」可直接打开并定位到配对码输入框）；命令行则用 `--channel wifi --wifi-token <配对码>`（可选 `--wifi-host <手机地址>`）。填入的地址和配对码只保存在本次运行内，**不会写入注册表**，重启后需要重新填写。连接前必须通过配对码鉴权，失败会被拒绝；连上后同样可以切后台或熄屏，状态卡片会显示「同一 Wi-Fi」。自动发现依赖局域网广播，若路由器开启了客户端隔离或屏蔽广播，请手动填写手机地址。

卸载入口在“设置 → 应用 → 已安装的应用 → VirCam”；卸载时会自动停止托盘、注销虚拟摄像头并清理开机自启、快捷方式和安装目录，手机上的 App 保留。

### 开发运行

1. 手机用数据线连接电脑，USB 调试已授权。
2. 双击 `run-tray.cmd`（或见下方「从命令行运行」）。
3. 等几秒，任务栏通知区域出现 VirCam 图标，手机上的 VirCam App 会自动被拉到前台（锁屏状态下也会亮屏显示）。
4. 打开相机 / 浏览器 / 腾讯会议，摄像头选择 **「VirCam (Windows 虚拟摄像头)」**。
5. 手机可以直接按 Home 切到后台，或者按电源键熄屏，画面都会继续。手机通知栏会有一个 VirCam 常驻通知，上面有「Stop」按钮可以停止。

手机重启之后，第一次需要解锁一次（App 要在前台才能启动前台服务），之后就不需要了。

### 托盘菜单

| 操作 | 效果 |
|---|---|
| 左键单击图标 | 显示 / 隐藏预览窗口 |
| 右键 → 显示预览 | 同上 |
| 右键 → 切换到前置 / 后置摄像头 | 实时切换，不断线 |
| 右键 → 镜像画面 | 水平翻转（自拍视角） |
| 右键 → 分辨率 | 1920×1080 / 1440×1080 / 1280×720 / 640×480，实时生效 |
| 右键 → 码率 | 自动 / 4 / 8 / 16 Mbps |
| 右键 → 画面方向 | 自动跟随手机方向，或固定为某个方向 |
| 右键 → 重新连接手机 | 手动断开并重连 |
| 右键 → 连接助手… | 检查手机连接状态，给出 USB 调试、传输文件模式、USB 网络共享和 ADB 驱动的排查步骤 |
| 右键 → 开机自启动 | 勾选/取消登录 Windows 后自动启动托盘（`HKCU\Software\Microsoft\Windows\CurrentVersion\Run`） |
| 右键 → 退出 | 停止并注销虚拟摄像头 |

预览窗口右侧面板提供与托盘菜单相同的选项：状态显示、切换前后摄像头、镜像画面、分辨率、码率、画面方向、重新连接手机、连接助手、开机自启动、同一 Wi-Fi 连接（填写手机地址和配对码）和退出。关闭预览窗口只隐藏窗口，托盘继续运行；桌面快捷方式带 `--preview` 参数，即使托盘已经运行，再次双击也会直接打开预览窗口。

「分辨率 / 码率 / 镜像 / 画面方向」是电脑侧的设置，会被记住（注册表 `HKCU\Software\VirCam`），下次启动沿用；手机端也会记住，所以重连后不会退回默认值。

改分辨率时正在使用摄像头的程序不会中断：已经在采集的程序继续按原来的尺寸收画面（由虚拟摄像头缩放）。Windows 在注册虚拟摄像头时就固定了它对外提供的尺寸列表，所以等所有程序都关闭摄像头之后，VirCam 会自动重新注册一次，之后再打开摄像头的程序就得到新尺寸。

请始终通过「退出」关闭程序。直接结束进程会让虚拟摄像头残留在系统里，直到下次重启或重新运行并正常退出。

## 从命令行运行

```
pc\build\Release\vircam_tray.exe --adb <adb.exe 路径> [--preview]
pc\build\Release\vircam_tray.exe --channel auto|adb|tether [--tether-host <ip>]
pc\build\Release\vircam_tray.exe --channel wifi --wifi-token <配对码> [--wifi-host <手机IP>]
```

`--adb` 可省略：程序会先找同目录下的 `adb.exe`，再找 Android SDK 默认位置。`--preview` 启动时直接显示预览与控制面板；手机端 APK 需要自行安装。`--channel` 默认 `auto`（优先 adb，adb 不可用时自动改用 USB 网络共享；配置了 Wi-Fi 参数时 adb/USB 共享都不可用后也会尝试同一 Wi-Fi）；`--tether-host` 用于手动指定 USB 网络共享时的手机地址（排障用）；同一 Wi-Fi 通道必须提供 `--wifi-token`（手机界面显示的配对码），`--wifi-host` 可省略，省略时通过 UDP 广播自动发现手机；也可以在预览面板的「同一 Wi-Fi 连接」卡片里填写。

调试时可以用控制台宿主，能看到实时日志（帧率、码率、延迟、连接状态）。它和托盘**二选一**，不要同时运行：

```
pc\build\Release\vircam_host.exe --adb <adb.exe>
```

按 Ctrl+C 退出。可选参数：

| 参数 | 作用 |
|---|---|
| `--no-camera` | 不注册虚拟摄像头，只看日志 |
| `--channel <auto\|adb\|tether\|wifi>` | 连接方式：`auto`（默认，优先 adb，不可用时自动改用 USB 网络共享，配置了 `--wifi-host` 时再回退同一 Wi-Fi）、`adb`、`tether` 或 `wifi` |
| `--tether-host <ip>` | 指定 USB 网络共享使用的手机地址（调试/排障） |
| `--wifi-token <code>` | 同一 Wi-Fi 通道的配对码（手机 App 界面显示，必填） |
| `--wifi-host <ip>` | 同一 Wi-Fi 通道的手机地址（手机 App 界面显示，可选；省略时自动发现） |
| `--serve <文件>` | 该文件出现时退出 |
| `--video <宽x高[@帧率]>` | 例如 `1280x720`、`1920x1080@60`（帧率取手机支持的最接近值） |
| `--bitrate <kbps>` | 0 = 自动 |
| `--mirror` | 镜像 |
| `--orientation <auto\|0\|90\|180\|270>` | 固定画面方向（手机相对竖直方向顺时针转过的角度） |
| `--dump <文件.h264>` | 把收到的 H.264 原始流写到文件，方便用 ffprobe 查看 |

这些画面参数会被保存，托盘下次启动时沿用。

运行时在 stdin 输入一行 JSON 可以直接给手机发控制命令，例如：

```
{"cmd":"camera","facing":"front"}
{"cmd":"settings","width":1280,"height":720,"fps":30,"bitrateKbps":0,"mirror":true,"orientation":-1}
```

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

产物在 `pc\build\Release\`：`vircam_tray.exe`、`vircam_host.exe`、`vircam_source.dll`、`vircam_setup.exe`，以及调试工具 `vcam_probe.exe`、`decode_test.exe`。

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

手机端 App 一律通过 USB 调试手动安装（例如 `adb install -r ...`），PC 端不会自动安装或更新 APK；更新开发 APK 后需要重新安装并重启托盘。

### 发布打包

Android 发布签名密钥（只需生成一次；密钥位于 `android/keystore/`，不会被 git 跟踪，请自行备份）：

```
bash android\tools\create-keystore.sh <keystore密码> [别名，默认 vircam]
VIRCAM_KEYSTORE_PASS=<keystore密码> bash android\tools\build-release.sh
```

产物在 `android\app\build\release\vircam-release.apk`。可用环境变量 `VIRCAM_KEYSTORE`、`VIRCAM_KEY_ALIAS`、`VIRCAM_KEY_PASS`、`VIRCAM_VERSION_NAME`、`VIRCAM_VERSION_CODE` 覆盖默认值。注意：Android 只有使用同一签名密钥才能覆盖升级；从旧 debug 签名版本切到正式签名时，需要先卸载手机上的旧 App 一次。

一键打包（构建 PC、构建 release APK、收集 adb 工具与许可声明、生成安装目录与 ZIP）：

```
set VIRCAM_KEYSTORE_PASS=<keystore密码>
pc\tools\package.cmd
```

产物在 `dist\VirCam-0.1.1\`（`VirCamSetup.exe`、`payload\` 和独立的 `VirCam-Android.apk`）和 `dist\VirCam-0.1.1-win-x64.zip`。`VirCam-Android.apk` 需要单独安装到手机，不进入 `payload\`、不由 PC 自动安装。可选参数：`-SkipPcBuild`、`-SkipAndroidBuild`、`-ApkPath <apk>`、`-PlatformTools <platform-tools目录>`。adb 及 `AdbWinApi.dll`、`AdbWinUsbApi.dll`、`NOTICE.txt` 从 Android SDK 的 platform-tools 收集，许可文本随包放在 `adb-NOTICE.txt`。

安装包支持 GUI 和静默模式：

```
VirCamSetup.exe /S [/DIR=<目录>] [/AUTOSTART|/NOAUTOSTART] [/DESKTOP|/NODESKTOP] [/LOG=<日志文件>]
<安装目录>\uninstall.exe /uninstall [/S]
```

静默模式日志默认写到 `%TEMP%\VirCamSetup.log`。安装/卸载时会自动停止正在运行的托盘，并临时暂停再恢复 Windows Camera Frame Server 服务，以便立即替换或删除被占用的 `vircam_source.dll`。

PC 文件默认不签名；配置证书后打包脚本会用 `signtool` 签名 `VirCamSetup.exe`、`vircam_tray.exe`、`vircam_source.dll`：

```
set VIRCAM_CERT_PFX=<证书.pfx路径>
set VIRCAM_CERT_PASSWORD=<证书密码>
set VIRCAM_TIMESTAMP_URL=<可选，时间戳服务器 URL>
pc\tools\package.cmd
```

## 项目结构

```
android/                  手机 App（Java）
  app/src/main/java/com/vircam/android/
    StreamService.java    前台服务（camera 类型）：通知、WakeLock，持有 StreamServer
    MainActivity.java     状态界面、权限申请、启动服务
    StreamServer.java     服务端：localabstract socket + USB 共享网卡 TCP(17397) + Wi-Fi TCP(17398，配对码鉴权)、帧协议、控制命令、设置持久化
    WifiSharing.java      同一 Wi-Fi 共享开关、配对码与本机 Wi-Fi 地址
    Settings.java         摄像头/分辨率/帧率/码率/镜像/方向（SharedPreferences）
    CameraEncoder.java    Camera2 → GL → MediaCodec 编码管线
    GlRenderer.java       把相机画面旋转/镜像后画到编码器输入 Surface
    DeviceOrientation.java 加速度计判断手机握持方向
  tools/build-debug.sh    无 Gradle 调试构建脚本
  tools/build-release.sh  无 Gradle 发布构建脚本（正式密钥签名）
  tools/create-keystore.sh 生成本地发布 keystore

pc/                       电脑端（C++20）
  common/                 协议定义（protocol.h 帧格式、frame_wire.h 帧分发消息、version.h 版本号）
  core/                   adb 控制、USB 共享网卡探测（tether）、开机自启、socket、MF H.264 解码、SPS VUI 解析、帧分发（命名管道）、设置、HostEngine
  source/                 MF 虚拟摄像头媒体源 DLL（Activator / MediaSource / MediaStream / FrameClient）
  host/                   控制台宿主 vircam_host.exe
  tray/                   托盘程序 vircam_tray.exe（含预览控制面板、连接助手对话框、资源与 Manifest）
  installer/              安装/卸载程序 vircam_setup.exe（GUI/静默、自选路径、DLL 注册、快捷方式、自启）
  tools/                  build.cmd、package.ps1/.cmd（分发打包与签名）、vcam_probe、decode_test
  CMakeLists.txt

run-tray.cmd              开发用一键启动托盘
dist/                     打包产物（git 忽略）
```

## 工作原理

```
手机                                           电脑
┌──────────────────────────┐                 ┌─────────────────────────────────────┐
│ GL 旋转/镜像 → MediaCodec │   USB           │ vircam_tray / vircam_host           │
│ (H.264 硬编码)            │ ──────────────▶ │   adb forward tcp:0 localabstract:vircam
│      │                   │                 │   MF H.264 解码 ──▶ FrameHub         │
│ 前台服务 (camera 类型)   │                 │
│ LocalServerSocket        │                 │        (命名管道 \\.\pipe\vircam_frames_v1)
│ ("vircam")               │                 │                    │                │
└──────────────────────────┘                 │   vircam_source.dll（运行在 Frame Server 服务里）
                                             │        │                            │
                                             │   「VirCam (Windows 虚拟摄像头)」    │
                                             │   MF 应用 ◀── ── ▶ DirectShow 应用   │
                                             └─────────────────────────────────────┘
```

- **传输**：默认 `adb forward` 把手机上的本地 socket 映射为电脑上的回环 TCP 端口；如果 USB 调试不可用，可改用 USB 网络共享：手机 App 同时在 USB 共享网卡（`rndis0`/`usb0`/`ncm0`）上监听 TCP 17397（只绑定该网卡地址，不暴露到 Wi-Fi 或移动网络），电脑端探测 RNDIS/NCM 网卡的网关地址（即手机地址）直连。另提供局域网通道（同一 Wi-Fi）：在手机显式开启「同一 Wi-Fi 共享」后，App 在 Wi-Fi 网卡（`wlan0` 等）上监听 TCP 17398，并要求连接后先发送包含配对码的 `auth` 控制包（验证失败会返回失败事件并延迟断开）；共享期间持有 Wi-Fi 高性能锁和组播锁避免熄屏省电降速/丢弃广播；手机同时监听 UDP 17399，回应电脑发出的 `VIRCAM_DISCOVER` 广播（仅共享开启时回复 `VIRCAM1`），电脑端据此在只填配对码时自动发现手机地址（电脑会把探测包发往所有活动网卡的子网广播地址和 255.255.255.255）。三条通道使用完全相同的帧协议；`auto` 模式依次尝试 adb → USB 网络共享 →（配置了 Wi-Fi 参数时）同一 Wi-Fi，状态里会标明当前通道（`via adb` / `via tether` / `via wifi`）。
- **手机端前台服务**：Android 10 以后只有 `camera` 类型的前台服务才允许在后台使用相机，所以 App 一启动就把推流放进前台服务并常驻一条通知；推流期间持有 WakeLock，熄屏后 CPU 不会休眠。主界面设置成可以在锁屏上显示，电脑通过 adb 拉起它时就等于用户在前台启动了服务。
- **旋转和镜像**：相机画面先进 SurfaceTexture，再由 OpenGL 按手机的握持方向（加速度计）旋转、按需镜像后画到编码器的输入 Surface。很多手机的相机 HAL 会通过 buffer transform 把预览类流预先转过传感器方向（这台 vivo 就是这样；前置流还额外做了水平镜像），所以渲染器从 SurfaceTexture 的变换矩阵的列符号读出预旋转和镜像（以及裁剪比例），抵消镜像、只补转剩下的角度，避免转两次或者把竖向画面拉宽。手机转动时画面需要补转的方向前后置相反：后置摄像头和观看者朝同一方向看，手机顺时针转，画面也顺时针转回来；前置摄像头朝着观看者，方向相反（`rotation = SENSOR_ORIENTATION − deviceDegrees − 预旋转`，后置为 `+ deviceDegrees`）。竖握时相机给出的是 9:16 的画面，放在 16:9 的输出中间，两边黑边。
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
| 前后摄切换、断线重连 | ✅ 切换实时，重连约 1–2 s |
| 手机切到后台 / 熄屏 | ✅ 持续 30 fps 不中断（锁屏状态下实测） |
| 运行中切换分辨率 | ✅ 正在采集的程序不中断（1080p→720p 实测），新开的程序得到新尺寸 |
| 方向、比例、镜像 | ✅ 以后置摄像头前的魔方为参照验证：后置/前置、竖持/横持（顶部朝左、朝右）、强制固定方向，画面都正、魔方为正方形、红绿黄顺序正确（前置为照片式非镜像） |
| 重连后记忆设置 | ✅ 摄像头/分辨率/镜像/方向都保持 |
| 安装包（GUI / 静默） | ✅ 可自选安装路径、可选桌面快捷方式；注册虚拟摄像头、创建开始菜单快捷方式和卸载项；覆盖安装时自动停止托盘并正确替换 DLL |
| 预览窗口控制面板 | ✅ 桌面快捷方式直接打开预览，托盘已运行时也能唤起；分辨率、码率、方向、镜像、切摄像头、重连、连接助手、自启与退出均可用 |
| 卸载 | ✅ GUI 和静默卸载均清理安装目录、COM 注册、卸载项、快捷方式和开机自启 |
| 连接助手 | ✅ 首次启动自动弹出，正确检测已授权设备并给出指引 |
| 开机自启 | ✅ 安装器写入与托盘菜单切换均正常，卸载时移除 |
| 手机端 App 单独安装 | ✅ 发行包提供独立 `VirCam-Android.apk`，PC 端不自动安装；手机未安装时托盘给出明确提示 |
| USB 网络共享备选通道 | ✅ `--channel tether` 与 adb 缺失时的自动回退均可推流 1920×1080 @ 30 fps（约 10 Mbps）；连接后切后台/熄屏不中断；关闭再开启 USB 网络共享后自动重新绑定并恢复连接；`auto` 在 adb 可用时仍优先走 adb |
| 同一 Wi-Fi 通道（0.1.1） | ✅ 手机开启「同一 Wi-Fi 共享」后手机界面显示地址与配对码；预览面板只填配对码（手机地址留空）点击连接即可自动发现并推流 1080p @ 30 fps（约 10 Mbps，采集到电脑约 120–130 ms），也可手动填地址或命令行传参；错误配对码被拒绝并提示、空配对码给出提示；连接后切后台/熄屏不中断；关闭/重开共享自动重绑；`auto` 在 adb 可用时仍优先 adb，adb 不可用且无 USB 共享网卡时回退到 Wi-Fi；填写内容不写注册表 |
| 发布 APK 签名 | ✅ `build-release.sh` 使用非 debug 密钥签名，`apksigner verify` 通过 |
| PC 签名流水线 | ✅ 使用临时自签名证书验证 `signtool` 签名成功（正式证书未提供） |
| 测试设备 | vivo V2352A（Android 16），Windows 11 build 26300 |

## 已知限制

- 延迟约 100 ms（传感器曝光 → 电脑解码完成）。其中相机自身的通路约 60 ms、编码约 40 ms，GL 旋转只占 1–2 ms。
- 帧率上限取决于手机：测试机的前后摄都只支持 30 fps；支持 60 fps的手机可以用 `--video 1920x1080@60`。
- 手机重启后需要解锁一次，前台服务才能启动（之后锁屏、熄屏都没问题）。
- 输出尺寸只有横屏（16:9 / 4:3）：Windows 的 DirectShow 兼容层不能正确处理竖屏尺寸（画面会被拉斜），所以竖握手机时画面是居中的 9:16 加两侧黑边。
- 平放的手机无法判断「哪边朝上」，会沿用最后一次判断出的方向（开机后默认按「竖屏正向」）。需要固定方向时在托盘菜单「画面方向」里指定。
- 同一个虚拟摄像头同时只能被一个程序使用（Windows 默认的相机独占；实测第二个程序打开时两个都拿不到画面）。新版 Windows 11 在「设置 → 蓝牙和其他设备 → 相机 → VirCam → 高级设置」里有「允许多个应用同时使用相机」的开关，打开后可同时使用（本机未验证）。
- 发行包包含 adb 和独立的手机端 APK，APK 需手动安装；若以旧 debug 签名版本升级到 release 签名版本，需要先在手机上卸载一次旧 App。仓库不包含正式 Android keystore 和 PC 代码签名证书，公开分发前需自行生成并配置（见「发布打包」）。
- USB 网络共享备选通道需要在手机上开启「USB 网络共享」并让电脑识别到 RNDIS/NCM 网卡（Windows 一般免驱，个别机型可能需要厂商 USB 驱动）；未连接时部分手机系统（如测试机 vivo）会冻结后台的空闲 App，需先打开并停留在 VirCam App 界面等待连接，连上后即可切后台或熄屏。该通道只在测试机（RNDIS，10.153.9.0/24）上验证过，端口 17397 只绑定 USB 共享网卡。
- 同一 Wi-Fi 通道要求手机和电脑处于同一网段且路由器未开启客户端隔离/屏蔽广播（公共/公司 Wi-Fi 常隔离，此时自动发现会失败，可改用手动填写手机地址）；填写内容（手机地址、配对码）只在本次运行内存中保留，不写入注册表，重启后需重填。自动发现依赖 UDP 广播（端口 17399），仅手机端开启共享时才会应答；手机换网络/IP 变化后留空地址会自动重新发现，手动填写的地址需自行更新。推流本身走局域网明文 TCP（仅连接前校验配对码），不建议在不可信的网络中开启；延迟与抖动略高于 USB（实测约 120–140 ms，偶发波动）。手机端在未连接时同样可能被系统冻结后台，需要保持 App 在前台等待连接。手机开启热点供电脑连接时，电脑的默认路由也会经过手机（与 USB 网络共享同理）。
- 只支持一台手机同时连接（自动选第一台已授权的）。

## 开发笔记

调试时最有用的两个工具：

```
vcam_probe --enum                       列出 Media Foundation 看到的摄像头
vcam_probe --grab out.raw 5             从 VirCam 抓 5 帧 NV12 原始数据
decode_test stream.h264                 测解码器缓冲了多少帧
ffmpeg -f dshow -i "video=VirCam (Windows 虚拟摄像头)" -frames:v 1 out.png
vircam_host ... --dump stream.h264      保存原始码流，ffprobe -show_streams stream.h264 看色彩标记
adb logcat -s VirCam                    手机端日志（每秒一行：fps、码率、延迟、GL 各阶段耗时）
```

手机端还会把关键诊断（相机变换矩阵、握持方向判断、画面旋转角度）通过协议发给电脑，出现在宿主日志里以 `phone:` 开头。部分手机（如这台 vivo）对应用日志限流很狠，logcat 经常读不到 VirCam 的行，这时以 `phone:` 行为准。

色彩编码由电脑端从 H.264 码流的 SPS VUI 里读取（全范围 / BT.601 或 BT.709），所以换一台编码行为不同的手机也能正确显示。

媒体源 DLL 的日志在 `C:\ProgramData\VirCam\logs\source-<pid>.log`，排查 Frame Server 侧的问题时看这里。

安装/卸载程序排查日志：GUI 模式可传 `/LOG=<文件>`，静默模式默认写到 `%TEMP%\VirCamSetup.log`；首次启动的连接助手状态记录在 `HKCU\Software\VirCam\GuideShown`。

## 路线图

- [x] M0 技术验证：传输、编码、虚拟摄像头可行性
- [x] M1 可用版本：完整链路、托盘程序、相机与会议软件验收
- [x] M2 稳定与体验：前台服务（后台/熄屏不断流）、记忆设置、分辨率/码率/镜像/画面方向、竖屏自动旋转
- [x] M3 可分发：安装/卸载程序（自选安装路径）、ADB 与驱动引导、开机自启、独立 APK 分发、发布打包与签名支持
- [x] M4 扩展：USB 网络共享备选通道（同一 USB 线上的独立 TCP 通道，adb 不可用时自动回退）
- [x] 0.1.1：同一 Wi-Fi 局域网通道最小版（手机端共享开关/配对码/鉴权 + UDP 广播发现，电脑端只填配对码即可自动发现，也可手动填地址或命令行参数，均不写注册表）
