<p align="center">
  <img src="assets/logo.png" width="128" alt="Bm Carplay 图标">
</p>

<h1 align="center">Bm Carplay · 阿童木版</h1>

<p align="center">在搭载 Intel Atom 的特斯拉 MCU2 中控屏上使用无线 CarPlay</p>

<p align="center">
  <a href="#功能">功能</a> ·
  <a href="#使用前准备">兼容性与准备</a> ·
  <a href="#安装">安装</a> ·
  <a href="#使用">使用</a> ·
  <a href="#常见问题">常见问题</a> ·
  <a href="DEVELOPMENT.md">开发文档</a>
</p>

Bm Carplay 直接运行在车机上，无需额外的 CarPlay 盒子。首次配对后，车机通过蓝牙与 iPhone 建立连接，再通过 Wi-Fi 热点传输画面和声音。

> [!IMPORTANT]
> 本分支面向 **Intel Atom（阿童木）MCU2**。不同固件的 QtCar 界面插件可能不兼容，安装前请先[核对固件和构建配置](#使用前准备)。已安装的用户可以直接查看[首次配对](#首次配对)。
>
> 本文以 **2026.2.11** 的完整包为例。构建脚本不会自动识别车辆，省略配置参数会选用上游 AMD 固件的配置。

<p align="center">
  <img src="assets/demo.gif" width="800" alt="CarPlay 功能演示，包含分屏、全屏导航、切歌和倒车后恢复分屏">
</p>

## 功能

- **无线 CarPlay**：通过 `allplay-btbridge` 对接 Atom 车机的原厂 Synergy/BSA 蓝牙，支持配对、自动回连、设置主力手机和切换手机。
- **画面与触控**：支持全屏、右侧分屏和双指手势。默认在倒车时让出画面，收到泊车辅助或驾驶警示时自动收窄。实际行为取决于车况信号和原车界面状态。
- **Intel 硬件加速**：支持 H.264 和 HEVC 硬解。在匹配的 i915 / i965 环境下优先尝试 DRI3 直显，也可回退到 VA-API 直显或回读。默认画布为 1920 × 1080，最高协商 60 FPS，实际帧率随手机和车机负载变化。
- **声音与按键**：支持媒体和导航提示音独立调节、方向盘按键、Siri 和通话。车内麦克风和按键功能取决于原车音频与按键接口。
- **车辆信息**：可向 iPhone 提供车机可用的定位、车速、电量和昼夜信息。
- **驻车视频**：车辆处于 P 挡且静止时，支持兼容 App 的 AirPlay 和 DLNA 投屏。

## 使用前准备

### 先核对固件，再选安装包

确认车机为 **Intel Atom / MCU2**，再核对固件版本和 QtCar 实际加载的三个库。可参考[适配指南第 1、2 节](AI_AGENT_GUIDE.md)，在分析机上用 `readelf -n` 读取 `libQtCarGUI`、`libQtCarUIFramework`、`libQtCore` 的 GNU Build ID。使用 2026.2.11 配置时，三项都应与[这份清单](cmake/2026.2.11/qtcar.buildids)一致。任一项不同，请暂停安装并查看[适配其他固件](#适配其他固件)。

| 车机环境 | `ALLPLAY_QTCAR_PROFILE` | 包含内容 |
| --- | --- | --- |
| 与 2026.2.11 配置匹配，需要将应用注册到应用栏 | `2026.2.11-full` | 完整包，含界面插件、AppBox 启动器、蓝牙桥、启动脚本和兼容性文件 |
| 与 2026.2.11 配置匹配，宿主已注册 AllPlayView、提供蓝牙服务和 MFi 身份 | `2026.2.11` | 由宿主管理启动，不含 `inject/`、`restart_media.sh` 和身份文件 |
| 上游 AMD CN 2026.26.200.11 的参考配置 | `default`（省略参数时使用） | 仅供对照，不能据此判断 Atom 车机兼容 |

完整包还依赖匹配的系统库和 AppBox 配置。Build ID 一致只说明这三个库匹配，蓝牙、热点、音频与车辆信号仍需分别验证。

### 需要准备的设备和文件

- 已具备 root 权限的车机。本项目不提供获取 root 权限的方法。
- 支持无线 CarPlay 的 iPhone，开启蓝牙和 Wi-Fi。
- 安装了 Docker 的 macOS，或具备[构建依赖](Dockerfile)的 Linux x86-64 电脑。
- 与目标固件匹配的 Linux Qt 头文件。本文示例使用 Qt 4.8.7，头文件目录下应有 `QtCore/QObject` 和 `QtCore/qglobal.h`。
- **合法授权的 MFi 身份文件**。当前[车载芯片读取实现](src/rootd/mfi_device.cpp)只识别 AMD MP2 适配器。为 Atom 车机制作完整包时，请将配套的 `identity.pk8` 和 `certificate.p7b` 放在项目根目录的 `identity/` 下。已有安装请先备份并保留原身份。

> [!WARNING]
> 请在车辆停稳并挂入 P 挡后操作。完整包启动时可能重启原车蓝牙服务和 QtCar，中控界面会短暂中断。后台服务每次启动会尝试开启「屏蔽 OTA 更新」，并启动 USB 诊断导出，可能向行车记录仪 U 盘写入固件文件和日志。请先了解[高级设置](#高级设置)和[隐私与诊断数据](#隐私与诊断数据)。

## 安装

### GitHub Actions 自动编译

推送到 `main` 或向 `main` 提交 PR 时，[Build Atom](https://github.com/birdmichael/allplay-tesla/actions/workflows/build.yml) 会并行编译、测试和校验两个 Atom 2026.2.11 安装包。也可以选择 **Run workflow** 手动构建。

| 产物名称中的标记 | 适用环境 |
| --- | --- |
| `-full-` | 完整安装包，含 AppBox 启动器、启动脚本及配套兼容性文件 |
| `-hosted-` | [已注册界面包](DEVELOPMENT.md#2026211-已注册界面)，由宿主管理 AllPlayView 的注册和启动 |

**两种自动构建的包均不含 MFi 身份文件**。工作流在安装时设置 `ALLPLAY_SKIP_IDENTITY=1`，并在上传前按各自的文件清单检查压缩包。请在本地保留合法授权的身份文件，无需上传至 GitHub。工作流不会部署到车机。

推送到 `main` 或在 `main` 上手动构建时，两个包都通过测试和校验后，工作流会将它们一起发布到 [GitHub Releases](https://github.com/birdmichael/allplay-tesla/releases)。每次构建的标签格式为 `atom-运行编号-提交号前10位`。重新运行同一次构建不会覆盖已发布的版本。

从[最新版本](https://github.com/birdmichael/allplay-tesla/releases/latest)下载所需的 `.tar.gz` 和同名 `.tar.gz.sha256`。在 Linux 中运行 `sha256sum -c *.tar.gz.sha256` 校验，再解压 `.tar.gz` 以保留执行权限。

Actions 中的原始 ZIP 保留 14 天。PR 只验证构建和打包，不上传产物或发布 Release。已过时的提交不会替换新版本。

以下步骤适用于 **`2026.2.11-full` 完整包**。已由宿主管理应用注册和启动的环境，请按[已注册界面的构建说明](DEVELOPMENT.md#2026211-已注册界面)操作。仓库里的 Shell 脚本可用 `bash` 调用。

### 1. 编译

在项目根目录执行。先将 `QT4_INCLUDE` 改为实际路径。macOS 使用 Docker，Linux x86-64 默认使用本机工具链。

```sh
export QT4_INCLUDE=/path/to/qt4
export ALLPLAY_BUILD_IMAGE=local/allplay-tesla:native-dri3

bash scripts/build-ffmpeg.sh
bash scripts/build.sh --build-dir atom-2026.2.11-full \
    -DALLPLAY_QTCAR_PROFILE=2026.2.11-full
```

首次构建需要联网下载 FFmpeg 源码。使用 Docker 时，脚本还会按 [Dockerfile](Dockerfile) 构建缺少的工具链镜像。已有 `third_party/ffmpeg/libavformat.a` 时，脚本会跳过 FFmpeg 编译。**每次运行 `build.sh` 都要显式传入固件配置**，并为不同配置使用独立的构建目录。

### 2. 打包

使用空的输出目录，避免混入旧版插件或身份文件。请在上一步的终端中，按构建方式选择对应的打包命令。

**Docker（macOS 默认）**

```sh
mkdir -p dist/atom-2026.2.11-full
docker run --rm --platform linux/amd64 --network none \
    -v "$PWD:/src:ro" -v "$PWD/build/atom-2026.2.11-full:/build" \
    -v "$PWD/dist/atom-2026.2.11-full:/dist" \
    --user "$(id -u):$(id -g)" "$ALLPLAY_BUILD_IMAGE" \
    cmake --install /build --prefix /dist/allplay-tesla
```

**Linux x86-64 本机构建**

```sh
cmake --install build/atom-2026.2.11-full \
    --prefix "$PWD/dist/atom-2026.2.11-full/allplay-tesla"
```

检查 `dist/atom-2026.2.11-full/allplay-tesla/`，应包含 `bin/` 下的六个程序、`apps/AllPlayView/`、`inject/`、`compatibility/2026.2.11/`、`restart_media.sh` 和 `bsa-dg-overlay.sh`。

两份身份文件齐全时，打包会自动将它们复制到 `identity/`。缺少文件也可能打包成功，但没有可用身份时 CarPlay 认证会失败。**请勿分享含私钥的包。** 制作不含身份的包时，给 `docker run` 添加 `-e ALLPLAY_SKIP_IDENTITY=1`，或在 Linux 本机的 `cmake --install` 前加 `ALLPLAY_SKIP_IDENTITY=1`。

### 3. 部署到车机

已有安装请先按[更新与回退](#更新与回退)备份。将打包生成的 `allplay-tesla/` 目录复制到车机的 `/tmp/` 下，保留文件权限。脚本使用固定路径，请在车机上以 root 运行以下命令。

```sh
/tmp/allplay-tesla/restart_media.sh
```

按顺序确认启动结果：

1. `Bm Carplay btbridge=…` 表示蓝牙桥已就绪。出现 `Bluetooth bridge not ready` 时，脚本仍可能继续启动，需先排查蓝牙。
2. `Bm Carplay rootd=…` 和 `Bm Carplay supervisor=… source=… view=…` 表示后台服务已启动，接收器与显示端在运行，端口 7000 已监听。等待脚本结束，确认 `restart_media exit=0`。
3. 打开应用栏中的 **Bm Carplay**，确认能进入「手机连接」。旧版已注册的入口可能仍叫 **AllPlay**。完成配对并看到持续更新的 CarPlay 画面后，再检查触控和声音。

这里使用的是 `/tmp` 临时运行目录。仅按上述步骤部署不会配置开机自启，车机重启后可能需要重新部署和配对。已有开机副本的车辆还需核对重启时实际加载的版本。

### 更新与回退

更新前备份当前运行目录、已加载的界面插件、身份和配对数据。如有开机副本和启动配置，也一并备份。不要直接覆盖正在运行的程序。

升级时使用同一次构建的蓝牙桥、后台服务、接收器、显示端、supervisor、USB 工具、启动脚本和 QtCar 组件。保留原有的 `identity/`、`phone-state/` 和已有的 `wired-pair/`，按原部署方式切换整套程序。若加载失败，恢复备份的程序、插件和启动配置。详见[验证与回滚](DEVELOPMENT.md#候选版验证与回滚)。

## 使用

### 首次配对

1. 在 Bm Carplay 连接页点「配对手机」或「管理手机」，也可以从左侧浮动栏进入「手机连接」。
2. 打开「投屏蓝牙」和「Wi-Fi 热点」，等待两项就绪。无线 CarPlay 无需开启「共享 SIM 流量」。
3. 让 iPhone 停留在「设置 → 蓝牙」页面，**从车机发起配对**。
4. 在车机点「配对新手机」，核对手机名称和蓝牙地址尾号，再点「配对」。
5. 在 iPhone 上确认配对并允许使用 CarPlay，等待车机显示手机投屏画面。

保持蓝牙和热点开启，已配对的手机靠近后会尝试自动回连。自动回连与「连接后自动打开」是两个独立选项，后者控制应用是否切到前台。

### 快捷控制和手机管理

等待连接时，左侧浮动栏顶部用于切换全屏和分屏，底部齿轮打开「快捷控制」。投屏时点工具栏的「设置」也能进入。搜索手机时，先点返回取消搜索，再点一次退出设置。

| 页面 | 常用操作 |
| --- | --- |
| 快捷控制 | 开关车机声音、控制播放、切换窗口大小和外观。可选择跟随车辆、浅色或深色。「连接后自动打开」默认关闭，开启后仅在确认驻车且界面允许时尝试打开。 |
| 手机连接 | 设置主力手机、重新连接或切换设备。切换会结束当前投屏。「暂时断开」会暂停自动回连，点「恢复自动连接」或重启接收器后恢复。 |
| 声音 | 分别调整媒体和提示音量，选择全部播放、提示优先、媒体优先、静音投屏或智能混音。通话和 Siri 可能使用主路语音，车机声音总开关优先。 |
| 热点共享 | 显示密码或入网二维码。按需开启「共享 SIM 流量」，连接的设备会消耗车载流量。启用「空闲时关闭共享」后，连续 5 分钟未检测到连接时尝试关闭共享，热点保持开启。设备数和流量均为估算值。 |
| 运行诊断 | 查看渲染路径、最近活跃帧率、接收器资源占用和无线接口，也可点「恢复画面」「恢复声音」或「保存诊断报告」。 |

### 车机声音和蓝牙媒体

无线 CarPlay 的音乐通过 Wi-Fi 传输。保持手机蓝牙连接即可。使用 Atom 共享混音器时，请先选中原车网易云等网页播放器。CarPlay 开始播放音乐或检测到恢复播放时，如果原车播放器正在播放，AllPlay 会尝试发送一次暂停指令。两次切换之间无需等待。确认原车暂停且车内媒体通道可用后才输出声音。不会自动切换音源或调节原车音量。若原车未响应，请手动暂停原车媒体。

「快捷控制」和「声音」中的媒体栏显示投屏音乐的输出状态。若正在输出音乐时切到蓝牙或恢复原车播放，AllPlay 会让出通道并尝试向当前 iPhone 发送一次暂停。切回后可手动继续播放。通话、状态不明或音频异常时，可能会静音但不向手机发指令。

没有可用的开关记录时，「车机声音」默认关闭，同时影响 CarPlay 和驻车视频。原车声音和中控正常时，可在「快捷控制」打开。严重音频错误会暂停 AllPlay 的媒体输出，防止反复开关音频通道。若原车也无声或中控卡死，请停止使用投屏，不要反复切换音源或尝试恢复声音。

### 调整画面

在「显示」页面按手机选择「画面模式」：

- **自动**：根据渲染耗时调节刷新频率，触摸时优先响应。
- **流畅**：在支持的 GPU 路径上尝试双缓冲，额外占用约 8 MiB 显存。
- **低负载**：减少非交互时的刷新次数，触摸时临时提速。

「窗口记忆」可选跟随全局、分屏或全屏。开启「上车恢复窗口」后可恢复上次布局。倒车或警示结束后的「恢复全屏延时」可设为 1–10 秒，默认 5 秒。

**固定全屏可能遮挡原车警示。** 建议保留自动收窄。全屏按钮置灰时，先确认原车界面是否有弹层、挡位信号是否有效，以及应用是否在前台。详见[全屏按钮置灰诊断](DEVELOPMENT.md#全屏按钮置灰诊断)。

### 方向盘按键

在「声音 → 方向盘媒体键」中选择控制对象。默认「自动跟随」，也可以固定为「始终原车」或「始终 CarPlay」。设置会保存在车机上，所有手机共用。

- 自动模式下，CarPlay 开始输出非静音音乐后，上一首、下一首和中键控制 CarPlay。原车播放器开始播放或蓝牙媒体接管后，按键改为控制原车。两边暂停时保留上一次的选择，方便按中键继续播放。
- 新连接尚未检测到播放时优先控制 CarPlay。关闭车机声音、关闭投屏音乐或音频故障时，自动模式优先控制原车。断开投屏后按键交回原车。
- 选项只改变媒体按键的去向，不切换音源。来电、通话、语音键、导航音量和驻车视频仍按原有规则处理。

需要同时更新接收器、设置界面和车机插件。下表适用于 CarPlay 已连接且原车允许接管按键的情况。按键位置因方向盘型号而异。

| 按键 | 操作 |
| --- | --- |
| 上一首键 | 短按切到上一首，来电时**长按接听** |
| 下一首键 | 短按切到下一首，通话时**长按挂断** |
| 中键 | 播放或暂停 |
| 语音键 | 长按唤起 Siri，短按使用原车语音 |

### 驻车视频

1. 保持 P 挡、车速为零、无线 CarPlay 已连接，并让 Bm Carplay 界面保持可见。
2. 在 iPhone 上允许视频 App 访问本地网络。以哔哩哔哩为例，打开普通视频，点播放器的「TV 投屏」。
3. 在设备列表中选择 **Bm Carplay**。「隔空播放」中的「CarPlay 车载」可能只传音频。

播放时可拖动进度条，切换适应、拉伸或裁切，调整 0.75–1.5 倍速和 ±200 毫秒声音偏移。倍速播放会改变音调。实际播放取决于 App 提供的媒体地址、网络和硬件解码能力。

离开 P 挡、车辆移动、车况数据失效或 CarPlay 断开时，接收器会停止播放并撤销广播。重新驻车后需重新投送。

### 高级设置

- **导航与音乐卡片**默认关闭。开启后重新连接手机，可在「快捷控制」查看手机和 App 提供的转向、距离、车道、媒体标题和封面等信息。
- **屏蔽 OTA 更新**会在后台服务每次启动时尝试开启，可能隐藏更新提示和安装预约弹窗。后台仍可能收到更新，已有预约不会取消。此功能可能影响安全更新，请在启动后核对开关状态。
- **解除服务模式地理围栏**默认关闭，影响原车对服务模式入口的限制，车机重启后恢复关闭。请留意该选项对原车功能的影响。

## 常见问题

完整包的启动和运行日志位于车机 `/tmp/allplay-tesla/`。优先查看本次启动对应的记录。

| 现象 | 先检查什么 |
| --- | --- |
| 应用栏没有图标 | 核对 Build ID 和打包配置。完整包查看 `rootd.log`、`rootd-inject.log` 和 `/var/log/qtcar/current`。已注册界面包依赖宿主原有的应用入口。 |
| 启动脚本报错 | 在 `restart_media.log` 查看退出码和首个失败步骤，重点检查目录层级、执行权限、音频服务和插件刷新结果。 |
| 搜不到 iPhone | 检查 `btbridge.log` 和 `rootd.log`，确认投屏蓝牙就绪。保持 iPhone 蓝牙设置页打开，取消搜索后重试。 |
| 已配对但连不上 | 确认热点已就绪、手机 Wi-Fi 已打开、自动连接未暂停。在 `rootd.log` 中检查 `MFi source`。`unavailable` 表示身份不可用，`files` 表示文件通过本地校验，仍需手机接受认证。 |
| 有声音但画面不动 | 先退出设置页，打开设置会暂停画面刷新。仍未恢复时点「运行诊断 → 恢复画面」，再检查 `supervisor.log`。 |
| 画面卡顿 | 在「运行诊断」开启「投屏时显示调试信息」，回到动态画面观察帧率和解码方式。`supervisor.log` 中的 `path=dri3-egl` 表示已通过 DRI3 提交画面。详见 [Atom 视频说明](DEVELOPMENT.md#atom-视频色深传输和资源用量)。 |
| 仅投屏没有声音 | 先看「声音」页的媒体状态。「等待原车状态恢复」表示暂时读不到播放器状态，恢复后会自动复查。若显示「请打开并暂停原车音乐」，请打开原车网易云等网页播放器并暂停，再继续播放 CarPlay。若显示「投屏已静音」，检查「车机声音」、播放模式和音量。仅在驻车且原车声音正常时，可点一次「运行诊断 → 恢复声音」。 |
| TV 投屏找不到设备 | 确认车机能读到有效的 P 挡和零车速，检查本地网络权限、CarPlay 会话和应用前台状态，再刷新设备列表。 |

## 适配其他固件

QtCar 插件依赖固件的对象布局和接口，加载时会校验宿主库的 Build ID。固件更新后应重新核对，**不要只替换 Build ID 或混用不同固件的偏移量**，否则可能导致原车界面崩溃。

| 2026.2.11 配置文件 | 用途 |
| --- | --- |
| [qtcar.buildids](cmake/2026.2.11/qtcar.buildids) | 三个宿主库的 GNU Build ID |
| [qtcar.layout](cmake/2026.2.11/qtcar.layout) | 界面对象大小及方向盘按键等字段的布局 |
| [qtcar.appbox](cmake/2026.2.11/qtcar.appbox) | 完整包注册应用栏入口时使用的偏移量 |

[开发文档](DEVELOPMENT.md)说明了两种 2026.2.11 配置的差异。[偏移量说明](OFFSETS.md)和 [AI 适配指南](AI_AGENT_GUIDE.md)中的 2026.26.200.11 路径、数值和命令是上游参考示例。请以目标固件实际加载的库和所选配置目录为准。

## 隐私与诊断数据

- CarPlay 配对状态保存在 `/tmp/allplay-tesla/phone-state/`。按本文脚本启动时，显示端将设备偏好和月用量等保存到 `/home/tesla/.allplay-preferences-v1`，手动保存的诊断报告位于 `/home/tesla/.bm-carplay-diagnostic.txt`。
- `allplay-usb` 会自动向符合条件的可写 USB 卷导出诊断数据，包括 TeslaCam 盘。根目录下的 `allplay-debug/` 可能包含固件二进制文件、车辆信息、蓝牙信息和 QtCar 日志。请只接入可信设备，分享前检查并脱敏。详见 [U 盘诊断导出](DEVELOPMENT.md#u-盘诊断导出)。
- 项目没有云端中转服务。驻车视频可由车机直接请求公网媒体地址，也可通过当前 iPhone 加载。手机提供的代理配置仅在当前会话使用。
- DLNA 会在车机热点上广播设备名和服务地址。控制消息使用明文 HTTP，接收器限制当前 CarPlay 手机的 IPv4 地址访问控制和媒体接口。请妥善保管热点密码和二维码。

## 免责声明

本项目用于个人研究，与 Tesla、Apple 无关联，也未获得其认可。相关名称和标志归各自所有者所有。修改车机软件可能影响车辆功能和保修。请在停车时完成安装、设置和测试，驾驶时请以原车警示和道路情况为准。

## 致谢与许可

本分支基于 [allplay-tesla](https://github.com/pjaxcn/allplay-tesla) 和 [AllPlay](https://github.com/UnmetDecade/AllPlay)。协议实现参考了 [DiPlay](https://github.com/shihabal3amri/DiPlay) 和 xcertplay。详见 [AllPlay 第三方声明](third_party/AllPlay/THIRD_PARTY_NOTICES.zh-CN.md)和[二维码组件许可](third_party/qr/LICENSE)。

本项目以 [GPL-3.0](LICENSE) 许可发布。
