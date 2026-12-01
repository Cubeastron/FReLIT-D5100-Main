<div align="center">

# FReLIT-CMOS

*Firmware-defined Regional Light Integration Timing*

### **一颗物理传感器，多台逻辑相机。**

[English](README.md) | [简体中文](README_zh.md)

<p align="center">
  <a href="#实现原理"><img height="20" src="https://img.shields.io/badge/RAW-原生_14--bit-1d4ed8?style=flat-square" alt="原生 14-bit RAW"></a>
  <a href="#安全与许可"><img height="20" src="https://img.shields.io/badge/固件-零刷机_%28纯内存%29-059669?style=flat-square" alt="零刷机纯内存注入"></a>
  <a href="#安全与许可"><img height="20" src="https://img.shields.io/badge/许可-PolyForm_非商业科研_1.0-7c3aed?style=flat-square" alt="PolyForm 非商业科研许可 1.0"></a>
  <a href="#范围与路线图"><img height="20" src="https://img.shields.io/badge/硬件-Nikon_D5100_%2F_IMX071-334155?style=flat-square" alt="Nikon D5100 IMX071"></a>
</p>

</div>

---

**FReLIT-CMOS** 是一个面向市售消费级单反相机的非商业开源固件与传感时序研究项目，首发验证机型为原厂 **Nikon D5100**（**Sony IMX071** 16.2 MP APS-C 传感器，4.78 µm 像元、RGGB 拜耳阵列，官方固件 `v1.01b`）。

无需定制传感器芯片、改造电路或刷写机身固件，本项目在实时预览状态下向机身运行内存加载 1.7 KB 控制程序以接管传感器总线，按需下发行带读出与休眠指令，并切换至原厂静态拍照的原生 14-bit 硬件配置，使单颗市售传感器能够并行执行多个独立曝光任务（适用于计算成像、多尺度 HDR 与开放协议科学成像实验）。

<p align="center">
  <img src="docs/assets/frelit_5050_showcase_zh.png" alt="FReLIT-CMOS 单传感器 50/50 同步双时标原生 14-bit 实拍对照" width="100%">
</p>

<p align="center">
  <img src="docs/assets/frelit_5050_loop_zh.gif" alt="FReLIT-CMOS 单传感器同步独立曝光实时演示" width="76%">
</p>

<p align="center">
  <sub><b>原厂 Nikon D5100 真机实拍（135 mm 镜头，全图统一 14-bit 线性 RGGB 解拜耳与白平衡，无局部 HDR 合成）：</b>下半 50% 持续执行单次 4.5 s 长曝光期间，上半 50% 同步独立完成 4 帧 0.10 s 清晰定格（曝光比 45 倍；下半长曝中值 3598 vs 常规对照 3545 ADU，偏差 1.5%）。</sub>
</p>

---

## 实现原理

<p align="center">
  <img src="docs/assets/frelit_architecture_zh.png" alt="FReLIT-CMOS 命令自顶向下穿过机内硬件的执行链路" width="100%">
</p>

### 1. 原厂两条拍摄链路的差异

| 对比维度 | 静态拍照（Still） | 实时预览（Live View） |
|---|---|---|
| **快门与反光板** | 每帧曝光结束后闭合机械快门、落下反光板 | 反光板常抬、机械快门全程常开 |
| **驱动方式** | 由封闭状态机连续完成固定全幅曝光，曝光期间控制权锁定 | 由电子帧循环逐帧驱动，且 USB 服务通道全程在线 |
| **原生画质** | 完整原生 14-bit（线性范围约 15,800 级，暗噪约 1.2 ADU） | 受限于 10-bit ADC 与 12-bit 截断（有效灰阶仅 256 级 / 8-bit），且 10–30 fps 连续读出易引入放大器辉光 |
| **能否中途插入命令** | **不能**（曝光期间无法中断或单独读出局部行带） | **可以**（快门常开，且可暂停电子循环并接管传感器） |

### 2. 中途接管与行带独立曝光

Nikon D5100 内部由 **EXPEED 2** 主控处理器、**EI-155** 外部定时芯片与 **Sony IMX071** 图像传感器三块核心硬件协同工作。进入实时预览后，主机经标准 USB 连接将约 1.7 KB 的运行期控制程序加载至机身易失性内存（不修改机身固件，退出或断电即完全恢复），**暂停原厂连续预览循环**，同时维持反光板常抬并保留原厂热敏电阻过热保护。

接管总线后，主机按需下发控制指令（全幅复位、局部行带读出、全幅读出、独立模拟增益与退出还原），由机身主控处理器解析并经 SPI 总线转发至 **Sony IMX071** 执行：
- **仅扫描目标行带，未扫描行继续积分**：下发窗口读出指令后，传感器仅扫描并读出指定起止范围的水平行带（读出耗时约 0.1 s），读出同时复位该行带并开启新一轮曝光；其余未扫描行跨越 1 行物理边界保持不受干扰、持续线性累积曝光，且每次读出均可独立配置 ISO 100–3200 模拟增益。
- **读出间隙休眠，抑制辉光**：两次读出之间将传感器置入低功耗休眠状态，避免连续扫描带来的电路发热与放大器辉光。
- **原始图像回传**：读出的像素经图像前端写入机身内存，再经同一 USB 连接传回主机（二进制传输单帧约 86 ms）。

### 3. 将实时预览参数替换为静态 14-bit 配置

若沿用实时预览的默认参数，读出结果仍受限于低位深管线。因此，控制程序在接管总线的同时复用机身固件内置的静态拍照配置，同步替换三处硬件参数：
- **定时芯片（EI-155）**：由 29.0 µs 预览行时序切换为 35.0 µs 静态高精度行时序，满足 14-bit 模数转换周期；
- **传感器（Sony IMX071）**：由 10-bit 预览模式切换为原生 14-bit 静态模式（`MODE 0`）；
- **图像前端与 DMA（EXPEED 2）**：切换为 `1.0×` 单位数字增益与 16-bit 大端无损直写内存，绕过原厂 12-bit 截断（实测线性范围约 15,800 ADU，ISO 100 暗区读噪 0.89 ADU / 约 2.6 e⁻）。

退出时全部硬件参数、中断与内存均完整恢复。完整的底层寄存器、USB 指令、SPI 数据包定义与实机对比数据见 [docs/hardware-contract.md](docs/hardware-contract.md) 与 [docs/native-14bit-architecture.md](docs/native-14bit-architecture.md)。

---

## 随仓提供的多逻辑相机与软件适配

除 1.7 KB 机内时序控制程序外，本仓库随附覆盖 **Windows（ASCOM Alpaca）** 与 **Linux（原生 `libusb-1.0` + `INDI 2.0`）** 的完整主机端虚拟化软件栈，可将单根 USB 连接的原厂 Nikon D5100 拆解为**两台彼此独立的标准逻辑相机**：

| 逻辑设备 | 默认输出规格（可在 `build_payload.py` 自由重划） | 曝光与增益控制 | 典型用途 |
|---|---|---|---|
| **主行带相机**（`camera/0` / `FReLIT D5100 Main`） | `4928 × 2912` 原生 14-bit RGGB（`MaxADU = 16383`） | 独立长曝光（`0.1 s`–`3600 s`）、独立模拟增益、ROI 子帧 | 低照度长曝光成像 |
| **次行带相机**（`camera/1` / `FReLIT D5100 Guide`） | 默认 `2464 × 240` 2×2 合并灰度（加 `--raw-guide` 或 `FRELIT_RAW_GUIDE=1` 输出 `4928 × 240` 原生 14-bit RGGB） | 独立短曝光（`0.1 s`–`10 s`）、独立模拟增益、不打断主区积分 | 并发短曝光 / 导星 / 高亮监测 |

- **Windows ASCOM Alpaca（`alpaca/VirtualCmosAlpaca.exe`）**：内置标准 **ASCOM Alpaca `ICameraV3`** 自动发现（`UDP 32227`）与高速二进制 `ImageBytes` 传输。支持 Alpaca 协议的常见拍摄软件（如 **N.I.N.A.**、**SharpCap**、**ASCOM Diagnostics** 及自定义 REST / Python 客户端）均无需额外插件即可自动发现并并发连接两台逻辑相机。
- **Linux 原生 `libusb-1.0` + INDI 驱动（`indi/indi_frelit_d5100`）**：独立 C++17 USB PTP/MTP 控制器与多设备 `INDI::CCD` 驱动（不依赖 `gphoto2`），同时暴露 `FReLIT D5100 Main` 与 `FReLIT D5100 Guide` 两路标准相机。可直接接入 **KStars/Ekos**、**PHD2**、**CCDciel** 及 **QHY QUARCS** 等开源 Linux 天文盒子（已完成实机 D5100 + QUARCS 官方手机端双相机同步绑定与 14-bit FITS 并发实拍验证）。详见 [indi/README.md](indi/README.md)。
- **开箱即用标准 FITS 采集（`tools/capture_fits.py`）**：零第三方拍摄软件依赖，直接同步采集双逻辑相机图像并保存为标准无符号 16-bit FITS（`BITPIX=16`、`BZERO=32768`、`BAYERPAT='RGGB'`），可直接导入 **Siril**、**PixInsight**、**ASTAP** 与 **DS9** 处理。
- **行带比例可按需定制**：仓库默认提供“宽主区 + 窄次区”参考配置；可在 [firmware/build_payload.py](firmware/build_payload.py) 中自由修改行带起止与高度（`WIN_START`、`WIN_H`），实现如首页实拍所示的 50% / 50% 等任意分区比例。

<p align="center">
  <img src="docs/assets/nina_dual_5050_concurrent.gif" alt="两个独立 N.I.N.A. 实例通过单根 USB 与 ASCOM Alpaca 并发驱动一台 50/50 拆分的原厂 Nikon D5100" width="960"/>
</p>
<p align="center"><sub>
  <b>Windows ASCOM Alpaca 实机录屏（2 倍速）：</b>两个独立的 <b>N.I.N.A. 3.2</b> 实例经单根 USB 线并发接入同一台原厂 Nikon D5100（50% / 50% 均分，各 <code>4928 × 1552</code> 原生 14-bit RGGB）。左侧实例对下半幅执行连续 <b>6.0 s</b> 长曝光（最终完整呈现 180° 6 秒时钟扇面与贯通金色光轨）期间，右侧实例对上半幅持续 <b>0.2 s</b> 连拍，不间断交付 3 帧锐利短曝光画面，彼此互不打断。
</sub></p>

<p align="center">
  <img src="docs/assets/quarcs_mobile_dual_binding.png" alt="QHY QUARCS 官方手机端将单台原厂 Nikon D5100 同时绑定为主摄与导星相机" width="49%"/>
  <img src="docs/assets/quarcs_mobile_dual_connected.png" alt="QHY QUARCS 官方手机端星空主界面同步连接 FReLIT D5100 Main 与 FReLIT D5100 Guide" width="49%"/>
</p>
<p align="center"><sub>
  <b>Linux 原生 INDI + 开源天文盒子实机验证：</b>QHY <b>QUARCS</b> 官方手机端经 <code>indi_frelit_d5100</code> 接入单台原厂 Nikon D5100，零改 QUARCS 源码即可同时识别并绑定 <code>MainCamera: FReLIT D5100 Main</code> 与 <code>Guider: FReLIT D5100 Guide</code> 两台独立相机。
</sub></p>

---

## 快速开始

**硬件前提**：运行尼康官方 `v1.01` 固件的原厂 Nikon D5100（模式拨盘置于 `M` 档，标准 USB 线连接，无需 SD 卡与第三方驱动）。

### Windows（ASCOM Alpaca / 独立 FITS CLI）

需 Python 3 与 Windows 自带 `.NET 4.0`：

```powershell
# 1. 编译运行期 RAM 载荷（Python 3 标准库）与多逻辑相机 Alpaca 桥接服务
python firmware\build_payload.py
powershell -ExecutionPolicy Bypass -File alpaca\build.ps1

# 2a. 独立 FITS 实拍 CLI（需 numpy：pip install -r requirements.txt）
python tools\capture_fits.py --auto-server --exp 2.0 --gain 100 --guide-count 2 --out captures

# 2b. 或启动 ASCOM Alpaca 双逻辑相机服务，直接接入 N.I.N.A. / SharpCap 等标准客户端
.\alpaca\bin\VirtualCmosAlpaca.exe
```

### Linux（原生 `libusb-1.0` + INDI / QUARCS / Ekos）

```bash
# 1. 编译运行期 RAM 载荷与原生 C++17 libusb + INDI 驱动
python3 firmware/build_payload.py
make -C indi && sudo make -C indi install

# 2. 安装 udev 权限规则与 INDI 驱动清单（自定义 INDI_PREFIX 详见 indi/README.md）
sudo install -m 0644 indi/99-frelit-d5100.rules /etc/udev/rules.d/
sudo install -m 0644 indi/indi_frelit_d5100.xml /usr/share/indi/
sudo udevadm control --reload-rules && sudo udevadm trigger

# 3. 实机自检或经 indiserver / KStars / QUARCS 启动
./indi/d5100_libusb_test --live
indiserver -v indi_frelit_d5100
```

按 `Ctrl+C` 或断开全部客户端连接后，程序自动执行还原流程，使机身恢复至原厂待机态（`lv=0`）。

---

## 仓库结构

```text
frelit-cmos/
├── firmware/    # 独立汇编器、确定性 14-bit 载荷构建器与已验证的运行期载荷
├── alpaca/      # 单进程 Windows WPD USB 桥 + ASCOM Alpaca ICameraV3 服务与零 SDK 编译脚本
├── indi/        # 原生 Linux libusb-1.0 PTP/MTP 控制器 + INDI 2.0 双相机驱动（支持 KStars/Ekos/QUARCS）
├── tools/       # 零第三方依赖的原生 14-bit FITS 实拍与质检 CLI
├── docs/        # 单页硬件契约（hardware-contract.md）、实测对比笔记与架构图
├── tests/       # 离线单测（载荷哈希 / FITS 往返）与双通道并发验证脚本（--mock / --live）
└── LICENSE      # PolyForm Noncommercial License 1.0.0
```

```powershell
python -m unittest discover -s tests -v        # 离线单测（载荷哈希 + FITS 格式）
python tests\verify_alpaca_live.py --mock      # 离线模拟 ASCOM Alpaca + ImageBytes + UDP
python tests\verify_alpaca_live.py --live      # 真机双行带并发曝光 + ROI + 无损还原验收
```

---

## 范围与路线图

- **物理边界**：属于行带级破坏性滚动窗口读出（非无损读出 NDR），读出某一行带即重置该行带电荷；保留与原厂 14-bit Still NEF 一致的硬件黑电平扣除（约 600 ADU）；当前仅验证原厂 Nikon D5100 `v1.01b`（连接前强制校验固件指纹，不匹配即中止）。
- **后续计划**：运行期动态传入任意行带坐标（免重编载荷切换分区比例）；可选未截断正黑电平基底开关；向同平台 Sony IMX071 / EXPEED 2 机身（如 Nikon D7000）泛化。

---

## 安全与许可

- **无损与合规**：控制程序仅驻留易失性运行内存，退出或断电即 100% 还原原厂状态，保留原厂热敏电阻过热保护；仓库不包含任何尼康受版权保护的固件二进制。
- **非商业科研许可**：本项目依据 **[PolyForm Noncommercial License 1.0.0](LICENSE)**（`PolyForm-Noncommercial-1.0.0`）发布，**仅授权用于非商业目的的科学研究、学术探讨与个人硬件定时实验**，禁止未经许可的商业化使用。软件按“现状（AS IS）”提供，不附带任何明示或默示担保（含第三方专利合规或不侵权担保）。
  > `Required Notice: Copyright (c) 2026 Narrowcat (https://github.com/Narrowcat/FReLIT-CMOS)`
- **致谢**：感谢早期 **Nikon Hacker** 社区公开的 IMX071 寄存器与尼康 PTP 服务资料，以及 **ASCOM Alpaca** 开放协议社区。
