<div align="center">

# FluxMotion

**面向 NVIDIA GeForce RTX 30 / RTX 20 系列显卡的开源 64 位游戏平滑插帧（2x Frame Generation）引擎**

**简体中文** | [English](README.en.md)

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Platform: Windows x64](https://img.shields.io/badge/Platform-Windows%20x64-0078D6.svg)](#前置条件与运行要求)
[![Version: v0.1.3-preview](https://img.shields.io/badge/Version-v0.1.3--preview-orange.svg)](#支持矩阵与项目状态)

</div>

---

## 概述

**FluxMotion** 是一个开源、纯 C++20 净室实现的 Windows x64 游戏平滑补帧引擎，旨在为未获得官方驱动原生放行的 **NVIDIA GeForce RTX 30 系列** 与 **RTX 20 系列** 显卡提供统一、免重启、无外部运行库依赖的 2x 帧生成能力。

系统在游戏启动时自动探测当前 GPU 计算能力（Compute Capability）并分流至以下两条管线：

- **RTX 30 系列（Ampere, SM 8.6）— `DriverAI` 后端**  
  在游戏进程内存内动态定位驱动自带的 `NvPresent64.dll` 与非 FP8 CUDA 内核并完成架构适配，在无须篡改驱动磁盘文件或强制重启进程的前提下激活驱动级 AI 插帧，**锁定与原生驱动一致的 100% 满血画质**，且不介入限制游戏原生帧率与低延迟排队逻辑。
- **RTX 20 系列（Turing, SM 7.5）及老驱动兜底 — `NVOF` 后端**  
  基于 NVIDIA Hardware Optical Flow API 5.0（`nvofapi64.dll`）与自研抗鬼影 HLSL 合成管线执行硬件光流 2x 帧生成；当 RTX 30 系列因使用过旧驱动版本导致 `DriverAI` 无法激活时，亦会自动无缝回退至此后端。

> [!NOTE]
> **项目命名说明**  
> 本项目未沿用 *Smooth Motion* 名称，原因在于 Smooth Motion 为 NVIDIA 官方驱动功能专有名称，而本工程同时整合了面向 RTX 30 的驱动 AI 适配管线与面向 RTX 20 的硬件光流合成管线，故独立命名为 **FluxMotion** 以区分项目边界与技术架构。

---

## 前置条件与运行要求

在部署 FluxMotion 前，请确认目标环境满足以下必要条件：

| 检查项 | 必要要求 | 说明 |
|---|---|---|
| **操作系统** | Windows 10（2004 及以上）或 Windows 11 **64 位** | 仅支持 64 位（x64）游戏进程；**不支持 32 位（x86）程序** |
| **Windows 硬件加速 GPU 计划（HAGS）** | **必须开启**（RTX 30 `DriverAI` 必需） | 驱动级 Smooth Motion 依赖系统调度支持。路径：`Windows 设置 -> 系统 -> 显示 -> 图形 -> 更改默认图形设置 -> 开启“硬件加速 GPU 计划”`（开启后须重启电脑生效） |
| **显卡驱动版本（RTX 30）** | **GeForce 驱动须包含 Smooth Motion 组件（已在 `591.86` / `621.47` 验证）** | 推荐使用 R572+ / R580+ / R590+ 及更新版本 GeForce Game Ready 驱动；若驱动过旧缺少对应组件，将自动回退至 `NVOF` 模式 |
| **显卡驱动版本（RTX 20）** | 支持 **NVIDIA Optical Flow API 5.0（`nvofapi64.dll`）** 的常规驱动 | 无特定新版 Smooth Motion 驱动限制 |
| **是否需要去驱动/NVIDIA App 手动开启 AI 插帧？** | **不需要** | NVIDIA 官方驱动控制面板与 NVIDIA App 并未对 RTX 20/30 开放 Smooth Motion 选项；FluxMotion 会在游戏进程内部自动完成配置与内存激活，**切勿与其他同类型帧生成/代理注入工具叠加使用** |
| **图形 API 与窗口模式** | **DirectX 12 / DirectX 11 / Vulkan（x64）** | 老旧 `BitBlt` D3D11 游戏会自动经由 `D3D11Bridge` 转接至无边框/窗口输出；若游戏本身支持，优先建议设为 **无边框窗口** 或常规 DXGI Flip 全屏 |

---

## 核心工程特性

- **零外部运行库依赖**：全项目使用静态 CRT（`/MT`）编译，并通过构建后 [PE 卫生门禁](scripts/check_pe_hygiene.ps1) 强制校验（零 `MSVCP140.dll` / `VCRUNTIME140.dll` 外部依赖、零序号导入），杜绝旧版游戏目录因附带过期运行库引发的启动崩溃。
- **零重启纯内存激活**：不写入或篡改全局/单游戏 NVIDIA DRS 配置，直接在进程内存内执行驱动初始化与结构适配，避免传统自重启代理引发的 Steam / Epic / 启动器进程追踪中断问题。
- **全现代 64 位 API 接管**：
  - **DirectX 12**：原生接入 `NvPresent64` 交换链包装与 GPU 跨队列围栏同步。
  - **DirectX 11**：`Auto` 模式下对非 `WAITABLE_OBJECT` 的 Flip-Model 交换链自动安全提升三缓冲（`2 -> 3`）消峰（`Mode=Quality` 则完全保留原生双缓冲最低延迟）；对传统 `BitBlt`（`DISCARD` / `SEQUENTIAL`）交换链通过基于 `D3D11.4 <-> D3D12` 共享围栏与 3 槽位环形分配器的 `D3D11Bridge` 零阻塞桥接。
  - **Vulkan**：`DriverAI` 通过拦截 `nvoglv64.dll` 官方 `VK_LAYER_NV_present` 层链接入；`NVOF` 通过 `Vulkan <-> D3D11` Win32 外部共享纹理（直写 `shared_out` RTV 零多余拷贝）与时间线信号量（Timeline Semaphore）实现显存零拷贝互通。
- **防漏拦截启动机制**：通过 `kernelbase.dll!LoadLibraryExW`、`D3D11CreateDevice` 及 `CreateDXGIFactory*` 捕获动态加载与延迟初始化的图形库，并通过无锁 COM 虚表槽补丁免疫 RTSS / MSI Afterburner 等第三方覆盖层的内联 Hook 覆盖。
- **RTX 20 / NVOF 高吞吐抗鬼影管线（v0.1.3 性能重构）**：支持自适应半分辨率硬件光流（2K/4K 仅光流降采，色彩与合成保持 100% 原生分辨率，OFA 提速 4–8×）、按误差动态剪枝的 3 档 HLSL 抗鬼影合成着色器（动态画面下稳态像素开销低至 ~0.12–0.33 ms）、无阻塞 D3D11 GPU 时间戳预算自适应，并移除了 D3D12/Vulkan 互操作中的 2 次多余全屏拷贝。
- **零 GPU 计算开销的悬浮监测（`F10`）**：采用独立 Win32 分层窗口展示状态与帧率数据，不占用显卡计算与渲染队列；配套分步体检日志（`fluxmotion\logs\*.log`）便于精确定位兼容性问题。

---

## 支持矩阵与项目状态

> [!IMPORTANT]
> 当前发布的 **`v0.1.0-preview` 为早期公开预览版（非正式稳定版）**：全部目标已通过 Release 编译、离线单元测试、PE 门禁校验，以及在 **RTX 3070** 实机上对 **DriverAI（D3D12 / DX11 / Vulkan）** 与 **NVOF（D3D12 / DX11 / Vulkan）** 共 8 组接口探针的全通验证。**物理 RTX 20 系列显卡、双显卡笔记本（Optimus）及更多大型商业游戏的长时实机测试尚未完成，存在未知兼容性风险，仅建议用于测试体验并反馈日志。**

| 平台 / 目标 | 支持状态 | 说明 |
|---|---|---|
| **Windows x64 + RTX 30 系列（SM 8.6）** | ✅ 支持（`DriverAI`） | 锁定 100% 原版 AI 画质；已适配 591.86 / 621.47 等跨驱动内存布局 |
| **Windows x64 + RTX 20 系列（SM 7.5）** | 🧪 实验支持（`NVOF + HLSL`） | 架构与全接口链路已就绪（含 DX11 / DX12 / Vulkan），**尚待物理 RTX 20 硬件实测确认画质与帧率表现** |
| **GTX 16 系列（如 GTX 1660 / 1650 等）** | ⚠️ 未经验证，不作保证 | 尽管部分型号架构代际为 SM 7.5，但本项目**未对其进行实机验证**；不具备硬件光流加速器（OFA）的型号（如 TU117）会自动旁路退出 |
| **32 位游戏 / 原生 DX9 / OpenGL** | ❌ 不支持 | 仅专注 64 位 DX11 / DX12 / Vulkan；老旧 API 可视情况自行尝试配合外部 DXVK 转译至 Vulkan |

---

## 安装与使用

1. 从 [Releases](https://github.com/XiaoQAQ10086/FluxMotion/releases) 下载发布压缩包（或自行编译获取 `dist/FluxMotion-Release/`）。
2. 将以下文件放入目标 **64 位游戏主程序（`.exe`）所在目录**：
   ```text
   <游戏主程序目录>\
   ├── version.dll                  # 默认入口代理 DLL
   ├── fluxmotion.ini               # 用户配置文件
   └── fluxmotion\
       └── fluxmotion_core.dll      # FluxMotion 核心引擎
   ```
3. 正常启动游戏即可。
   - 按 **`F10`** 可切换显示或隐藏左上角状态面板（`ACTIVE (2x)`、原始帧率与输出帧率参考）。
   - **监测说明**：由于本工具不写入系统全局驱动配置，NVIDIA 官方自带覆盖层（`Alt+R`）无法直接读取此插帧状态与倍增帧数，请以内置 `F10` 状态面板或日志文件为准。
4. **替代加载入口（当 `version.dll` 不被加载或与其他 Mod 冲突时）**：  
   删除 `version.dll`，从发行包 `alternatives\` 目录选取以下任意一个替换放入游戏主目录：
   - `winmm.dll` / `dxgi.dll` / `dbghelp.dll` / `dinput8.dll`
   - `FluxMotion.asi`：适用于已部署 **Ultimate ASI Loader** 的游戏（置于游戏目录或 `plugins\` 下，并确保游戏根目录存在 `fluxmotion\fluxmotion_core.dll`）。

---

## 配置文件说明（`fluxmotion.ini`）

[config/fluxmotion.ini](config/fluxmotion.ini) 默认开箱即用（`Mode=Auto` 智能自适应），同时也开放了安全可控的后端与性能档位选项：

```ini
[General]
; 1 = 开启补帧，0 = 关闭补帧
Enabled=1
; 后端选择：Auto（推荐）| DriverAI | NVOF
Backend=Auto
; 性能与画质档位：Auto（智能自适应，推荐）| Quality | Balanced | Performance
Mode=Auto

[DriverAI]
; D3D11 非 waitable 交换链三缓冲消峰：Auto | 0 | 1
TripleBuffering=Auto
; D3D11 最大帧延迟队列：Auto（0=游戏原生）| 0..4
MaxFrameLatency=Auto

[NVOF]
; 硬件光流分辨率：Auto（<=1080p 全分辨率，>1080p 半分辨率，画面本体始终 100% 原生）| Full | Half
FlowResolution=Auto
; 硬件光流预设：Auto | Slow | Medium | Fast
FlowQuality=Auto
; Auto 模式 GPU 耗时预算上限（占单帧时间百分比，0 = 不限制，默认 25）
GpuBudgetPercent=25

[Overlay]
; 游戏左上角状态面板：1 = 显示，0 = 隐藏
Enabled=1
; 显示 / 隐藏快捷键（默认 F10，支持 F8 / F9 / F12 / Home / Insert / None）
ToggleKey=F10
; 面板位置坐标与透明度（64 - 255）
PosX=16
PosY=16
Opacity=215

[Logging]
; 日志详细程度：0=仅致命错误，1=错误，2=常规（推荐），3=调试排错
Level=2
; 日志保存目录（相对游戏目录）
Directory=fluxmotion\logs
; 每隔多少秒记录一次运行数据（0 = 关闭）
PeriodicStatsSeconds=10
```

运行日志输出至 `<游戏目录>\fluxmotion\logs\fluxmotion_<可执行文件名>.log`。反馈异常时请完整附带该日志文件。

---

## 从源码构建

### 构建环境
- Windows 10 / 11 x64
- **Visual Studio 2022 / 18+**（BuildTools 或 IDE，需安装 C++ x64 桌面开发工具链及 Windows 10/11 SDK）
- CMake（>= 3.25）与 Ninja

### 一键构建与校验

在仓库根目录执行 PowerShell：

```powershell
.\scripts\build.ps1 -Config Release
```

构建脚本将按序执行：MSVC x64 `/MT` 全量编译、CTest 离线单元测试（`FluxMotionOfflineTests`）、全产物 [PE 卫生门禁](scripts/check_pe_hygiene.ps1) 检查，并将发布文件整理至 `dist\FluxMotion-Release\`。

---

## 致谢与参考项目

本项目采用净室（Clean-Room）方式使用 C++20 独立编写，基于 [MIT License](LICENSE) 开源发布。开发过程中充分学习并参考了以下开源项目、研究工作与第三方库的设计思路及经验（特此全部列出致谢）：

1. **[ItsAdeline/NVSmooth30](https://github.com/ItsAdeline/NVSmooth30)**（MIT License）  
   提供了进程内免重启初始化 `NvPresent64.dll`（`NVP_Init_D3D` / `NVP_Init_Vulkan` 与结构配置修改）、`D3D11 -> D3D12` 共享围栏桥接及基于 NVOF + HLSL 帧合成的技术基线参考。
2. **[sdli1995/dlssg_for_sm86](https://github.com/sdli1995/dlssg_for_sm86)**（MIT License）  
   借鉴了严谨的构建后 PE 卫生门禁（零序号导入、代理导入库隔离）、`kernelbase.dll!LoadLibraryExW` 动态加载拦截、多名称代理分发与 `.asi` 子目录加载架构，以及 SM 8.6 CUDA 内核兼容研究经验。
3. **`dlssg_for_sm86-MFG-version` / SmoothMotion 2.8.5（Fix28–Fix37）及社区 RTXMFG 构建研究**  
   参考了其关于 NVIDIA 新版驱动 ELF ABI v8 架构标签适配（`sm_89 -> sm_86`），以及 Turing 光流合成在 HUD 防残影、遮挡边缘修复与重复纹理防撕裂方向的工程改进经验。
4. **[MinHook](third_party/minhook/LICENSE.txt)**（BSD 2-Clause License, Tsuda Kageyu）与 **HDE64**（Vyacheslav Patkov）  
   提供本项目的轻量级 x64 API/虚表 Hook 运行时支持。
5. **[NVIDIA Optical Flow SDK Headers](third_party/nvof/LICENSE.txt)**（MIT / BSD 3-Clause License, NVIDIA Corporation）  
   提供 `NVOF` 后端所需的官方公开数据结构与接口定义头文件（`nvOpticalFlowCommon.h`、`nvOpticalFlowD3D11.h`）。

---

## 版权、商标与合规声明

- **无官方关联与商标声明**：`NVIDIA`、`GeForce`、`RTX`、`Ampere`、`Turing` 与 `Smooth Motion` 均为 NVIDIA Corporation 的注册商标或商标。**FluxMotion** 为完全独立的第三方开源互操作研究项目，与 NVIDIA Corporation 没有任何隶属、授权或赞助关系。
- **不含任何专有闭源二进制与模型权重**：本开源仓库及 `v0.1.0-preview` 发行包中**不包含**任何 NVIDIA 专有驱动文件（如 `NvPresent64.dll`、`nvofapi64.dll`）、专有 `.cubin` 内核镜像或神经网络权重数据；程序仅在运行时通过系统官方路径与用户本机已合法安装的 NVIDIA 显卡驱动进行接口交互。
- **仅限单机/离线环境与学习研究**：本工具通过本地 DLL 代理在进程内注入运行，**请仅用于单机离线游戏及图形互操作技术研究，严禁用于任何包含在线反作弊系统的多人联机游戏**。使用本软件所产生的一切风险由使用者自行承担。
