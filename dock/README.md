# Squire Dock 本地开发

Dock 使用微雪 ESP32-S3-Touch-AMOLED-2.16，配备 480 × 480 的 2.16 英寸 AMOLED 触摸屏和通过 ES7210 采集的双麦克风。引脚、原理图和烧录资料见[微雪官方文档](https://docs.waveshare.net/ESP32-S3-Touch-AMOLED-2.16/)。

使用需求见 [Dock 需求说明](../docs/dock/requirements.md)。`demo/` 是以 Git 子模块引入的微雪官方示例，示例介绍见其[中文说明](demo/README_ZH.md)。

## 本地环境

当前 Mac 已通过 `eim` 安装 ESP-IDF v5.5.5 和 ESP32-S3 工具链，SDK 位于 `~/.espressif/v5.5.5/esp-idf`。系统 Ninja 为 1.13.2；SDK 环境使用其配套的 Ninja 1.12.1、CMake 3.30.2、GCC 14.2.0 和 Python 3.12.13。

每个新终端先激活环境，以下命令适用于 Bash、Zsh：

```sh
source "$HOME/.espressif/tools/activate_idf_v5.5.5.sh"
idf.py --version
```

Fish 使用对应的 `activate_idf_v5.5.5.fish` 脚本。通过 `eim list` 可查看安装状态。安装配置保存在本机 `~/.espressif/eim_config.toml`，组件在构建时按需下载。

## 桌面和会话 App

`src/` 是面向微雪 ESP32-S3-Touch-AMOLED-2.16 的 ESP-IDF 工程。[main.cpp](src/main/main.cpp) 启动 Brookesia 桌面并保留示例的 Squareline App，[threads_brookesia.cpp](src/main/threads_brookesia.cpp) 安装同级的 Squire Dock，[threads_app.c](src/main/threads_app.c) 显示 Server 通过蓝牙发送的会话状态。界面说明见 [Squire Dock 会话状态](../docs/dock/threads-preview.md)。

`src/managed_components` 通过相对软链接复用微雪 `03_esp-brookesia` 的依赖。工程直接引用该示例的 Brookesia 桌面和 Squareline 组件。新检出时先初始化 `dock/demo` 子模块，再运行下面的 `reconfigure` 准备依赖。已有依赖时可直接构建 `src/`。

激活环境后，从仓库根目录执行：

```sh
git submodule update --init dock/demo
idf.py -C dock/demo/examples/esp-idf/03_esp-brookesia -DIDF_TARGET=esp32s3 reconfigure
idf.py -C dock/src build
```

应用镜像生成在 `dock/src/build/squire_dock.bin`。从仓库根目录执行 `idf.py -C dock/src -p /dev/cu.usbmodemXXXX flash`，将端口换成实际设备端口。该命令会同时写入分区表、应用和会话标题字库。启动后点桌面上的 `Squire Dock`。进入蓝牙详情或会话页后，上下滑动滚动列表，向左或向右滑动返回助手首页。

### 会话标题字库

烧录时使用 `src/main/assets/dock_cjk32.bin`，写入 `dock_font` 数据分区。要重新生成，从仓库根目录运行以下命令。文件包含四字节小端长度及 LVGL 二进制字库。源字库由项目的 LVGL 依赖提供，许可证放在 `src/main/assets/OFL.txt`。

```sh
dock_font_bin=$(mktemp)
npx --yes lv_font_conv@1.5.3 \
  --font dock/src/managed_components/lvgl__lvgl/scripts/built_in_font/SourceHanSansSC-Normal.otf \
  --range 0x2000-0x206F,0x25A1,0x3000-0x30FF,0x4E00-0x9FFF,0xFF01-0xFFEF \
  --size 32 --bpp 1 --no-kerning --format bin -o "$dock_font_bin" &&
python3 -c 'import pathlib, sys
data = pathlib.Path(sys.argv[1]).read_bytes()
pathlib.Path("dock/src/main/assets/dock_cjk32.bin").write_bytes(len(data).to_bytes(4, "little") + data)
' "$dock_font_bin"
rm "$dock_font_bin"
```

## 在 Mac 上验证 dock 配对

从仓库根目录在每台 Mac 上构建连接工具，需要 Xcode Command Line Tools。

```sh
dock_connector="$PWD/dock/src/build/SquireDockConnector.app"
mkdir -p "$dock_connector/Contents/MacOS"
cp dock/src/tools/Info.plist "$dock_connector/Contents/Info.plist"
xcrun swiftc server/bluetooth/DockConnector.swift dock/src/tools/ble-connect.swift \
  -o "$dock_connector/Contents/MacOS/SquireDockConnector"
codesign --force --sign - "$dock_connector"
```

在 dock 点 `Squire Dock → Bluetooth connection → Pair a device`。在 Finder 双击 `SquireDockConnector.app`，输入这台 Mac 的显示名，点 `Find Squire Dock`。首次运行时在 macOS 允许蓝牙访问，出现配对提示时输入 dock 显示的六位数字。也可以从终端指定名称并记录日志。

```sh
open -n --stdout "$dock_connector.log" "$dock_connector" --args "Mac mini"
```

保持第一台 Mac 的工具运行，在 dock 再点配对，然后在另一台 Mac 上用不同的显示名连接。配对成功后可在 dock 确认两个名字都显示 `Online`。关闭连接工具可测试断开，再点配对并重新打开工具可测试已绑定设备重连。协议见 [dock 蓝牙配对](../docs/dock/bluetooth-connections.md)。

## 构建示例

从本仓库根目录进入 LVGL 示例，再构建：

```sh
cd dock/demo/examples/esp-idf/02_lvgl_demo_v9
idf.py -DIDF_TARGET=esp32s3 build
```

该示例当前运行图形性能演示。首次构建会下载 BSP、LVGL 等依赖；产物保存在示例的 `build/` 下，包括引导程序、分区表及 `lvgl_demo_v9.bin`。按需生成从 `0x0` 烧录的合并固件：

```sh
idf.py merge-bin -o "$PWD/build/dock-demo.bin"
```

2026-11-26 已使用上述环境完成该示例的构建与合并验证，生成约 1.1 MB 的 `build/dock-demo.bin`。同日已在开发板上完成烧录，写入校验通过，用户确认屏幕已出现动态的图形性能测试画面。该记录仅验证本示例的构建、烧录及画面显示，不代表所有外设功能均已验证。

## 构建桌面示例

`03_esp-brookesia` 包含桌面、状态栏、应用启动器和应用管理代码。入口是该工程的 `main/main.cpp`，通过 `phone->begin()` 启动桌面，再注册应用。

当前只注册一个 Squareline APP，内部包含时钟、通话、聊天、音乐、天气和闹钟等演示页面。这些页面不代表多个独立 APP，也不代表已经接入真实的通话、聊天或天气服务。

激活环境后，从本仓库根目录执行：

```sh
cd dock/demo/examples/esp-idf/03_esp-brookesia
idf.py -DIDF_TARGET=esp32s3 build
idf.py merge-bin -o "$PWD/build/brookesia-desktop.bin"
```

2026-11-26 已完成构建与合并，生成约 2.6 MB 的 `build/brookesia-desktop.bin`，烧录偏移为 `0x0`。应用镜像校验和分区大小检查均通过。同日已备份原有 LVGL 固件并刷入桌面固件，写入校验通过，用户确认桌面已正常显示；各应用页面及其他外设功能仍需分别验证。

## 烧录与串口监控

在已激活环境的示例目录中执行，将示例固件刷到设备，并查看日志：

```sh
ls /dev/cu.*
idf.py -p /dev/cu.usbmodemXXXX flash monitor
```

将端口替换为实际开发板串口；按 `Ctrl+]` 退出监控。烧录会替换当前固件，开始前保留所需备份。如果烧录后仍停在下载模式，松开 BOOT 键后按 RESET 或重新上电。

构建成功只代表固件能够生成，界面及外设功能仍需实机验证。出厂固件的恢复说明见 [demo/firmware/README_ZH.md](demo/firmware/README_ZH.md)。
