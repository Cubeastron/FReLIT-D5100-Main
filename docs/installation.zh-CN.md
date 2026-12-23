# 从零安装 FReLIT D5100 单主摄

[English](installation.md)

本指南从系统已经装好、还没有拍摄软件和 FReLIT 的状态开始。使用原厂 Nikon D5100（已验证的固件指纹为 `v1.01b`），拨到 **M 档**，用 USB 数据线连接。Windows 和 Linux 单主摄均输出 **`4928 × 3264` 原生 14 位 RGGB**，FITS 用 16 位容器保存。

| 你的环境 | 走哪一节 | 拍摄软件里的设备名 |
| --- | --- | --- |
| Windows 10/11 x64 | [Windows 与 N.I.N.A.](#windows-与-nina) | `VirtualCMOS D5100 Main (14-bit)` |
| RDK X5（ARM64、Ubuntu、KStars Flatpak） | [RDK X5 与 KStars Flatpak 本地模式](#rdk-x5-与-kstars-flatpak-本地模式) | `FReLIT D5100 Full Frame` |
| 原生安装 KStars 的 Ubuntu/Debian | [Linux 原生 KStars](#linux-原生-kstars) | `FReLIT D5100 Full Frame` |

Windows 已用 N.I.N.A. 和 FITS 命令行实拍验证。RDK X5 已用 Ubuntu 22.04 ARM64、宿主 INDI 2.2.1 和 KStars 3.8.5 Flatpak 验证本地注册、自动连接、全幅预览和断开后恢复待机。每次只让一套驱动连接同一台相机。

## Windows 与 N.I.N.A.

### 下载免安装包

1. 下载 [FReLIT-D5100-Main-Windows.zip](https://github.com/Cubeastron/FReLIT-D5100-Main/releases/latest/download/FReLIT-D5100-Main-Windows.zip)，右键选择 **全部解压缩**。将程序、两个 WPD DLL 和 RAM 载荷放在同一个目录。
2. 如果电脑上还没有 N.I.N.A.，先[下载安装 N.I.N.A.](https://nighttime-imaging.eu/download/)。FReLIT 预编译包适用于 Windows 10/11 x64，免装 Git、Python，解压即可运行。

### 连接相机并拍摄

1. 将 D5100 拨到 **M 档**，开机后接上 USB 数据线。
2. 在解压后的目录双击 `VirtualCmosAlpaca.exe`，保留打开的控制台窗口。
3. 在 **N.I.N.A. → 设备 → 相机** 刷新列表，选择 **`VirtualCMOS D5100 Main (14-bit)`** 并连接。设备名后可能显示 `@ 127.0.0.1 #0`。
4. 在 **主控台** 选择 `1×1` 合并，关闭子采样，设置曝光后点拍摄。室内亮场可从 `0.1 s`、增益 `0` 开始。达到饱和时调暗光源或收小光圈。
5. 拍完先在 N.I.N.A. 断开相机，再回控制台按 `Ctrl+C`。

### 用模拟模式试运行

在解压后的目录打开 PowerShell，运行：

~~~powershell
.\VirtualCmosAlpaca.exe --mock
~~~

在另一个窗口查看设备：

~~~powershell
(Invoke-RestMethod 'http://127.0.0.1:11111/management/v1/configureddevices').Value
~~~

应只看到 `DeviceNumber = 0`，名称为 `VirtualCMOS D5100 Main (14-bit)`。按 `Ctrl+C` 结束模拟服务。

### 从源码编译或用命令行拍 FITS

这些操作需要 [Git for Windows](https://git-scm.com/install/windows) 和 [Python 3](https://www.python.org/downloads/windows/)。在你希望放置源码的目录打开 PowerShell，运行：

~~~powershell
git clone https://github.com/Cubeastron/FReLIT-D5100-Main.git
cd FReLIT-D5100-Main
powershell.exe -NoProfile -ExecutionPolicy RemoteSigned -File .\alpaca\build.ps1
~~~

程序和依赖在 `alpaca\bin`。如果需要自己生成免安装 ZIP，运行 `powershell.exe -NoProfile -ExecutionPolicy RemoteSigned -File .\alpaca\package.ps1`。

如果已经启动了默认端口上的 Alpaca 服务，可以在源码目录用以下命令直接拍 FITS。同一时间只用一个客户端拍摄。

~~~powershell
python -m pip install -r requirements.txt
python .\tools\capture_fits.py --exp 0.1 --gain 0 --out captures
~~~

如果希望 FITS 工具自动启动和关闭源码编译出来的程序，先结束手动启动的服务，再给工具加 `--auto-server` 参数。

## Linux 共用步骤

Ubuntu/Debian 从零开始时，先安装 Git 和 USB 枚举工具：

~~~bash
sudo apt update
sudo apt install git usbutils
~~~

再在你希望放置工程的目录执行：

~~~bash
git clone https://github.com/Cubeastron/FReLIT-D5100-Main.git
cd FReLIT-D5100-Main
sudo install -m 0644 indi/99-frelit-d5100.rules /etc/udev/rules.d/
sudo udevadm control --reload-rules
~~~

如果 Linux 机器访问不了 GitHub，可以在另一台电脑下载并解压[项目 ZIP](https://github.com/Cubeastron/FReLIT-D5100-Main/archive/refs/heads/main.zip)，通过 SSH 或 U 盘把解压后的目录复制过去。进入该目录，执行上面的两条 `sudo` 命令。

重新插拔 USB 数据线。`lsusb -d 04b0:0429` 应列出 Nikon D5100。接着根据 KStars 的安装方式选择下方一条路线。

## RDK X5 与 KStars Flatpak 本地模式

这一节把驱动加入 **Ekos → 本地 → CCDs → Others**。Ekos 负责启动 Flatpak 自带的 INDI 服务。

**从旧版单主摄升级到 v1.3.0**。如果已安装 Flatpak 启动器和 INDI 开发文件，且宿主库没有变化，先断开相机并停止 Ekos。打开终端，进入用于存放新源码的目录。若 INDI 安装在自定义目录，先将 `indi_prefix` 设为原来的安装前缀，默认使用 `/usr`。

~~~bash
git clone --depth 1 --branch v1.3.0 https://github.com/Cubeastron/FReLIT-D5100-Main.git FReLIT-D5100-Main-1.3.0 &&
cd FReLIT-D5100-Main-1.3.0 &&
make -C indi main INDI_PREFIX="${indi_prefix:-/usr}" && sh indi/install-rdk-x5-main.sh
~~~

启动原来的 `D5100 Full Frame` 配置，在 **INDI 控制面板 → 一般信息 → 驱动信息** 中确认版本为 `1.3`。「接口」仍显示 `2`，表示相机类型。要验证取消功能，可启动 30 秒曝光，约 2 秒后取消，等相机空闲再拍一张 5 秒曝光。[Ekos 测试记录](hardware-contract.md#rdk-x5-and-ekos-in-13)

首次安装请按下方第 1 至 4 步操作。如果宿主库有变化，请按第 3 步重新复制动态库。

### 1. 安装 KStars Flatpak 和编译依赖

从工程目录运行：

~~~bash
sudo apt update
sudo apt install git python3 build-essential cmake pkg-config flatpak usbutils \
  libev-dev libusb-1.0-0-dev libcfitsio-dev libnova-dev libgsl-dev \
  libjpeg-dev libcurl4-gnutls-dev libfftw3-dev zlib1g-dev libudev-dev

flatpak remote-add --user --if-not-exists flathub https://flathub.org/repo/flathub.flatpakrepo
flatpak install --user flathub org.kde.kstars
~~~

Ubuntu 22.04 的默认仓库提供 INDI 1.9.4。本项目的 Linux 驱动要求 INDI 2.0 以上；以下使用 RDK X5 实测过的 2.2.1 接口。若板子已安装兼容的 `libindi-dev`，用对应的 `INDI_PREFIX` 编译，跳过以下 INDI 源码构建。下面的源码安装使用独立用户目录。[KStars Linux 下载](https://kstars.kde.org/download/linux/) · [INDI 2.2.1 构建说明](https://github.com/indilib/indi/blob/v2.2.1/README.md)

### 2. 构建宿主 INDI 2.2.1

以下命令在工程目录运行，保留同一个 Bash 终端供下一步使用：

~~~bash
indi_prefix="$HOME/.local/indi-2.2.1"
git clone --depth 1 --branch v2.2.1 https://github.com/indilib/indi.git "$HOME/indi-2.2.1-src"

cmake -S "$HOME/indi-2.2.1-src" -B "$HOME/indi-2.2.1-src/build" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="$indi_prefix" \
  -DCMAKE_INSTALL_LIBDIR=lib \
  -DCMAKE_INSTALL_RPATH="$indi_prefix/lib" \
  -DINDI_BUILD_DRIVERS=OFF -DINDI_BUILD_EXAMPLES=OFF \
  -DINDI_BUILD_XISF=OFF -DINDI_INSTALL_UDEV_RULES=OFF -DBUILD_TESTING=OFF

cmake --build "$HOME/indi-2.2.1-src/build" -j2
cmake --install "$HOME/indi-2.2.1-src/build"
~~~

如果 RDK X5 无法从 GitHub 克隆 INDI，可以在另一台电脑下载 [INDI v2.2.1 源码包](https://github.com/indilib/indi/archive/refs/tags/v2.2.1.tar.gz)，解压并把源码目录复制到板上的 `$HOME/indi-2.2.1-src`。按上面的命令设置 `indi_prefix`，再从 `cmake` 命令继续。

### 3. 构建驱动并加入 Flatpak 的驱动列表

~~~bash
make -C indi main INDI_PREFIX="$indi_prefix"
ldd indi/indi_frelit_d5100_main
~~~

确认 `ldd` 输出没有 `not found`，并且 `libindidriver.so.2` 来自本次使用的 INDI 安装。然后准备注册目录、保存 Flatpak 自带的驱动清单，并复制新驱动在板上使用的动态库：

~~~bash
root="$HOME/.var/app/org.kde.kstars/data/rdk-indi"
mkdir -p "$root"/{bin,registry,host-libs}

flatpak run --command=sh org.kde.kstars -c \
  'cp -n /app/share/indi/*.xml "$XDG_DATA_HOME/rdk-indi/registry/"'

install -m 0755 /lib/ld-linux-aarch64.so.1 "$root/host-libs/"
ldd indi/indi_frelit_d5100_main |
  awk '$2 == "=>" && $3 ~ /^\// {print $1, $3}' |
  while read -r lib src; do
    cp -L -- "$src" "$root/host-libs/$lib"
  done

sh indi/install-rdk-x5-main.sh
printf '%s\n' "$root/registry"
~~~

脚本安装单主摄启动器、全幅 RAM 载荷及 XML 清单。目录和库均位于当前用户的 KStars Flatpak 数据目录。

如需在打开 Ekos 前测试 Flatpak 启动器，可以在终端运行独立的模拟服务：

~~~bash
flatpak run --die-with-parent --env=FRELIT_MOCK=1 --command=/app/bin/indiserver \
  org.kde.kstars -v -p 7625 -u /tmp/frelit-d5100-flatpak-mock \
  /../../var/data/rdk-indi/bin/indi_frelit_d5100_main
~~~

第二个终端用 `indi_getprop -p 7625 '*.CONNECTION.CONNECT'` 检查设备名。如果 INDI 是装在用户目录里的，用相同安装前缀下的 `bin/indi_getprop`。检查完先结束模拟，再打开实际拍摄配置。

### 4. 在 KStars 建立本地配置

1. 打开 **设置 → 配置 KStars → INDI**。将 **INDI 服务**设为 `/app/bin/indiserver`，将 **INDI 驱动 XML 目录**设为上一步打印的完整路径。保存并重新打开 KStars。
2. 打开 **Ekos → 新建配置**。建议命名 `D5100 Full Frame`，选择 **本地**，勾选 **自动连接**，关闭 **端口选择器**。
3. 在 **CCDs → Others** 中选择 **`FReLIT D5100 Full Frame`**，点右箭头把它加入配置并保存。单主摄配置只需加入这一台相机。
4. 重新插拔 D5100 后，选刚建的配置，点 **启动 Ekos**。相机连接后在 **拍摄**页确认宽高为 `4928 × 3264`，用 `1×1` 合并拍一张 **预览**。用完在 Ekos 点 **断开 → 停止 Ekos**。[KStars INDI 设置](https://kstars-docs.kde.org/en/user_manual/indi-configure.html) · [Ekos 配置编辑器](https://kstars-docs.kde.org/en/user_manual/ekos-profile-editor.html)

## Linux 原生 KStars

这一节用于系统原生安装的 KStars。先准备 **INDI 2.0 以上的服务器、开发库**以及 `build-essential`、`pkg-config`、`python3`、`libusb-1.0-0-dev`、`libcfitsio-dev` 和 `zlib1g-dev`。在 Ubuntu/Debian 上可用 `apt-cache policy libindi-dev indi-bin` 确认版本；仓库版本不足时，使用上一节的 [INDI 2.2.1 源码构建](#2-构建宿主-indi-221)。[INDI 安装说明](https://docs.indilib.org/getting-started/)

若仓库提供兼容的 INDI 版本，安装原生 KStars 和依赖后，在工程目录运行：

~~~bash
sudo apt install kstars indi-bin libindi-dev build-essential pkg-config python3 \
  libusb-1.0-0-dev libcfitsio-dev zlib1g-dev
make -C indi main INDI_PREFIX=/usr
sudo make -C indi install-main INDI_PREFIX=/usr
~~~

若使用上面的用户目录构建，先安装原生 KStars（例如 `sudo apt install kstars`），再运行：

~~~bash
make -C indi main INDI_PREFIX="$HOME/.local/indi-2.2.1"
make -C indi install-main INDI_PREFIX="$HOME/.local/indi-2.2.1"
~~~

在 **设置 → 配置 KStars → INDI** 中，设定对应的 `bin/indiserver` 和 `share/indi`。例如系统安装用 `/usr/bin/indiserver`、`/usr/share/indi`。然后按 [本地配置步骤](#4-在-kstars-建立本地配置) 添加 **`FReLIT D5100 Full Frame`** 并启用自动连接。

## 验收与常见问题

- **Windows 验收**。Alpaca 设备列表只有 `camera/0`，真机保存一张 `4928 × 3264` FITS。检验 FITS 文件时，`BITPIX=16` 表示文件容器，D5100 原始采样为 14 位。
- **Linux 验收**。启动本地配置后，INDI 控制面板只出现一台 `FReLIT D5100 Full Frame`，执行程序为 `indi_frelit_d5100_main`。驱动信息里「接口 2」是相机类型代码。确认 Ekos 收到 `4928 × 3264` 预览，并能正常断开。[INDI 接口定义](https://docs.indilib.org/drivers/basics/driver-interface.html)
- **Linux 离线检查**。如果还没接相机，可在终端以 `FRELIT_MOCK=1` 启动独立服务检查类型和图像尺寸。下面以系统 INDI 为例，使用用户安装时改用对应的 `bin/indiserver`。在第二个终端用 `indi_getprop -p 7625 '*.CONNECTION.CONNECT'` 检查只发布一个设备，完成后退出这个测试服务。

~~~bash
FRELIT_MOCK=1 indiserver -v -p 7625 -u /tmp/frelit-d5100-mock \
  "$PWD/indi/indi_frelit_d5100_main"
~~~

- **Ekos 搜不到驱动**。检查 `indi_frelit_d5100_main.xml` 是否在 KStars 设置选中的目录，保存设置后重开 KStars。RDK X5 另查 `rdk-indi/bin` 下是否有可执行启动器，以及 `host-libs` 下的宿主库是否来自本机。
- **能找到驱动但连不上**。确认 USB 枚举和权限，并确认另一套 Nikon、FReLIT 或其他相机应用没有占用这台 D5100。如果日志报 `Firmware mismatch`，保留错误信息并核对机型及固件。
- **Ekos 启动后等你手动连接**。停止 Ekos，编辑这个配置，勾选 **自动连接** 后保存，再启动。
- **亮场预览近乎全黑**。先查看原始 FITS 数值。过曝画面可能在自动拉伸后显示得很暗；室内用 `0.1 s`、增益 `0` 起步，必要时减光。

## 交给 AI 安装

把下面整段复制给有本机或 RDK X5 终端访问权限的 AI。将系统项换成你的实际环境：

~~~text
请从 https://github.com/Cubeastron/FReLIT-D5100-Main 安装 Nikon D5100 单主摄。
我的环境是【Windows + N.I.N.A. / RDK X5 ARM64 + KStars Flatpak / 原生 Linux + KStars】。
先读取该仓库 main 分支的 docs/installation.zh-CN.md，检查系统、当前安装、
D5100 USB 状态及是否有现有拍摄会话。Windows 优先用预编译 ZIP，Linux 按对应章节编译安装。
RDK X5 必须使用 Ekos 本地模式，把 FReLIT D5100 Full Frame 加入 CCDs → Others，
新建独立配置并启用自动连接，保留其它设备及现有配置。
先验证模拟或设备发现，只应出现一台相机。USB 空闲时再用真机验证一张
4928 × 3264 的 RGGB FITS，以及正常断开。报告实际完成的步骤、实测结果、
输出文件和任何需要我在界面或相机上完成的操作。
~~~
