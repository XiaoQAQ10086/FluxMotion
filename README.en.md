<div align="center">

# FluxMotion

**Open-Source 64-bit Smooth Frame Generation (2x) Engine for NVIDIA GeForce RTX 30 / RTX 20 Series GPUs**

[简体中文](README.md) | **English**

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Platform: Windows x64](https://img.shields.io/badge/Platform-Windows%20x64-0078D6.svg)](#prerequisites--system-requirements)
[![Version: v0.1.3-preview](https://img.shields.io/badge/Version-v0.1.3--preview-orange.svg)](#compatibility--project-status)

</div>

---

## Overview

**FluxMotion** is a clean-room, open-source C++20 frame generation engine for 64-bit Windows games. It is designed to bring smooth 2x frame generation to **NVIDIA GeForce RTX 30** and **RTX 20** series GPUs without modifying system driver binaries, triggering process restarts, or requiring external VC++ runtime DLLs.

At startup, FluxMotion inspects the active GPU's CUDA compute capability and routes execution automatically:

- **RTX 30 Series (Ampere, SM 8.6) — `DriverAI` Backend**  
  Dynamically locates `NvPresent64.dll` and non-FP8 CUDA kernels within the loaded NVIDIA display driver and adapts them in memory—enabling driver-level AI frame generation at **locked 100% native Parity quality**, without artificially capping game frame rates or interfering with Reflex frame pacing.
- **RTX 20 Series (Turing, SM 7.5) & Legacy-Driver Fallback — `NVOF` Backend**  
  Executes hardware-accelerated optical flow (`nvofapi64.dll`, API 5.0) paired with custom anti-ghosting HLSL synthesis shaders for 2x frame generation. Also serves as an automatic fallback if `DriverAI` cannot activate on older driver branches.

> [!NOTE]
> **Naming Rationale**  
> *Smooth Motion* is NVIDIA's proprietary feature name. Because FluxMotion integrates both in-memory driver AI adaptation (RTX 30) and a custom hardware optical-flow synthesis pipeline (RTX 20), it is named **FluxMotion** to maintain a clear project identity and technical scope.

---

## Prerequisites & System Requirements

Ensure the target system satisfies all mandatory prerequisites before deployment:

| Requirement | Specification | Details |
|---|---|---|
| **Operating System** | Windows 10 (2004 or newer) / Windows 11 **64-bit** | Supports **64-bit (x64)** games only; 32-bit (`x86`) applications are not supported |
| **Hardware-Accelerated GPU Scheduling (HAGS)** | **Required (Enabled)** for RTX 30 `DriverAI` | Driver-level Smooth Motion requires Windows HAGS. Enable via `Windows Settings -> System -> Display -> Graphics -> Default graphics settings -> Hardware-accelerated GPU scheduling` (a reboot is required after enabling) |
| **NVIDIA Driver (RTX 30)** | GeForce driver containing Smooth Motion (`NvPresent64.dll`; verified on **`591.86`** and **`621.47`**) | GeForce Game Ready R572+ / R580+ / R590+ or newer recommended; older drivers lacking compatible `NvPresent64` exports automatically fall back to `NVOF` |
| **NVIDIA Driver (RTX 20)** | Standard GeForce driver supporting **NVIDIA Optical Flow API 5.0 (`nvofapi64.dll`)** | No Smooth Motion driver-branch restriction |
| **Manual Driver / NVIDIA App Toggle** | **Not Required** | NVIDIA Control Panel and the NVIDIA App do not expose Smooth Motion toggles for RTX 20/30 GPUs. FluxMotion configures and activates interpolation in-process automatically. **Do not stack with other proxy-based frame-generation tools.** |
| **Graphics API & Window Mode** | **DirectX 12 / DirectX 11 / Vulkan (x64)** | Legacy `BitBlt` D3D11 titles are routed via `D3D11Bridge` in windowed/borderless modes; Borderless Windowed or standard DXGI Flip-Model fullscreen is recommended |

---

## Key Architecture & Features

- **Zero External Runtime Dependencies**: Built statically against the CRT (`/MT`) and validated by a strict post-build [PE Hygiene Gate](scripts/check_pe_hygiene.ps1) (zero `MSVCP140.dll` / `VCRUNTIME140.dll` imports, zero ordinal imports), eliminating startup crashes caused by outdated game-bundled redistributables.
- **Zero-Restart In-Memory Activation**: Leaves persistent NVIDIA DRS profiles untouched and initializes `NVP_Init_D3D` / `NVP_Init_Vulkan` directly inside the target process, avoiding secondary relaunch rejections from Steam, Epic, or anti-tamper launchers.
- **64-bit Graphics API Coverage**:
  - **DirectX 12**: Native `NvPresent64` swapchain wrapping and cross-queue GPU fence synchronization.
  - **DirectX 11**: In `Auto` mode, safely promotes non-waitable Flip-Model swapchains from 2 -> 3 buffers to eliminate backpressure stalls (`Mode=Quality` leaves buffer counts untouched for minimum latency); legacy `BitBlt` (`DISCARD` / `SEQUENTIAL`) swapchains are bridged to D3D12 via a zero-CPU-stall 3-slot `D3D11Bridge` (`D3D11.4 <-> D3D12` shared fence).
  - **Vulkan**: `DriverAI` integrates into NVIDIA's official `VK_LAYER_NV_present` layer chain via `nvoglv64.dll`; `NVOF` bridges Vulkan swapchains to D3D11 with zero-copy external Win32 shared textures (direct `shared_out` RTV synthesis) and timeline semaphores.
- **Hardened Early-Load Capture & RTSS Immunity**: Hooks `kernelbase.dll!LoadLibraryExW`, `D3D11CreateDevice`, and `CreateDXGIFactory*`, and patches SwapChain `Present`/`Present1`/`ResizeBuffers` via lock-free COM vtable slots so inline hookers (such as RTSS / MSI Afterburner) cannot clobber hooks.
- **High-Throughput RTX 20 / NVOF Pipeline (v0.1.3 Overhaul)**: Resolution-aware half-res hardware optical flow (keeping color & synthesis at 100% native resolution for a 4–8× OFA speedup at 1440p/4K), 3-tier error-gated HLSL anti-ghosting shaders (`~0.12–0.33 ms` on 2K moving scenes), non-blocking D3D11 GPU timestamp budget adaptation, and zero-redundant-copy D3D12/Vulkan interop.
- **Zero-GPU-Overhead Telemetry (`F10`)**: Renders status and frame-rate metrics on an independent layered Win32 window without touching the game's render queue, paired with structured diagnostic logs under `fluxmotion\logs\*.log`.

---

## Compatibility & Project Status

> [!IMPORTANT]
> **`v0.1.0-preview` is an early public preview build (not a final stable release).** Full Release compilation, offline unit tests, 7/7 PE hygiene checks, and live **RTX 3070** 8-way API verification probes across both `DriverAI` (D3D12 / DX11 / Vulkan) and `NVOF` (D3D12 / DX11 / Vulkan) pass cleanly. **Broad validation on physical RTX 20 hardware, hybrid-GPU Optimus laptops, and additional retail commercial games is still pending—please treat this preview as experimental and share logs for troubleshooting.**

| Target / Scope | Status | Notes |
|---|---|---|
| **Windows x64 + RTX 30 Series (SM 8.6)** | ✅ Supported (`DriverAI`) | Locked 100% Parity AI quality; dynamic `cfg` layout verified on driver branches including `591.86` and `621.47` |
| **Windows x64 + RTX 20 Series (SM 7.5)** | 🧪 Experimental (`NVOF + HLSL`) | Pipeline and Vulkan interop implemented; **physical RTX 20 hardware benchmarking and visual QA pending** |
| **GTX 16 Series (e.g., GTX 1660 / 1650)** | ⚠️ Unverified / Not Guaranteed | Despite partial SM 7.5 overlap on certain SKUs, **no GTX 16-series hardware has been tested**; GPUs lacking hardware OFA (such as TU117) safely bypass activation |
| **32-bit (x86) / Native DX9 / OpenGL** | ❌ Not Supported | Scoped strictly to 64-bit DX11, DX12, and Vulkan (legacy APIs require external translation such as DXVK if applicable) |

---

## Installation & Usage

1. Download the release archive from [Releases](https://github.com/XiaoQAQ10086/FluxMotion/releases) (or build from source to generate `dist/FluxMotion-Release/`).
2. Copy the release contents into your **64-bit game executable (`.exe`) directory**:
   ```text
   <Game Directory>\
   ├── version.dll                  # Default proxy entrypoint
   ├── fluxmotion.ini               # Minimal user configuration
   └── fluxmotion\
       └── fluxmotion_core.dll      # Core runtime library
   ```
3. Launch the game normally.
   - Press **`F10`** in-game to toggle the top-left status overlay (`ACTIVE (2x)`, native FPS -> output FPS estimate).
   - **Telemetry Note**: Because FluxMotion avoids modifying persistent global driver settings, NVIDIA's stock `Alt+R` overlay cannot detect this frame-generation state. Use the built-in `F10` HUD or `fluxmotion\logs\*.log` to confirm activation.
4. **Alternative Loaders (if `version.dll` is ignored or conflicts with another mod)**:  
   Remove `version.dll` and place one proxy from `alternatives\` into the game directory:
   - `winmm.dll` / `dxgi.dll` / `dbghelp.dll` / `dinput8.dll`
   - `FluxMotion.asi` for titles using **Ultimate ASI Loader** (place alongside `fluxmotion\fluxmotion_core.dll` or inside `plugins\` with `fluxmotion\fluxmotion_core.dll` in the game root).

---

## Configuration (`fluxmotion.ini`)

[config/fluxmotion.ini](config/fluxmotion.ini) works out of the box with `Mode=Auto` while exposing clean backend and performance controls:

```ini
[General]
; 1 = Enable frame generation, 0 = Disable
Enabled=1
; Auto (recommended) | DriverAI | NVOF
Backend=Auto
; Auto (smart adaptive, recommended) | Quality | Balanced | Performance
Mode=Auto

[DriverAI]
; Safe D3D11 non-waitable triple-buffering: Auto | 0 | 1
TripleBuffering=Auto
; D3D11 MaximumFrameLatency: Auto (0=native) | 0..4
MaxFrameLatency=Auto

[NVOF]
; Optical flow resolution (color always stays 100% native): Auto | Full | Half
FlowResolution=Auto
; Hardware OFA preset: Auto | Slow | Medium | Fast
FlowQuality=Auto
; Auto-mode GPU budget (% of frame time, 0 = unlimited, default 25)
GpuBudgetPercent=25

[Overlay]
; In-game top-left HUD: 1 = Show, 0 = Hide
Enabled=1
; Toggle hotkey (default F10; supports F8 / F9 / F12 / Home / Insert / None)
ToggleKey=F10
PosX=16
PosY=16
Opacity=215

[Logging]
; 0 = Fatal only, 1 = Errors, 2 = Normal (recommended), 3 = Verbose debug
Level=2
Directory=fluxmotion\logs
PeriodicStatsSeconds=10
```

Logs are written to `<Game Directory>\fluxmotion\logs\fluxmotion_<executable>.log`. Please attach this file when reporting issues.

---

## Building from Source

### Prerequisites
- Windows 10 / 11 x64
- **Visual Studio 2022 / 18+** (BuildTools or IDE) with Desktop C++ x64 workload and Windows 10/11 SDK
- CMake (>= 3.25) and Ninja

### Build, Verify, and Stage

Run in PowerShell from the repository root:

```powershell
.\scripts\build.ps1 -Config Release
```

This script configures and builds all targets with `/MT`, executes `FluxMotionOfflineTests` via CTest, runs the [PE Hygiene Gate](scripts/check_pe_hygiene.ps1), and stages the clean distribution directory under `dist\FluxMotion-Release\`.

---

## Acknowledgements & Referenced Projects

FluxMotion is an independent, clean-room C++20 implementation released under the [MIT License](LICENSE). It was built by studying and drawing architectural inspiration from the following open-source projects, community research, and third-party libraries:

1. **[ItsAdeline/NVSmooth30](https://github.com/ItsAdeline/NVSmooth30)** (MIT License)  
   Pioneered restart-free in-process `NvPresent64.dll` initialization (`NVP_Init_D3D` / `NVP_Init_Vulkan` and in-memory config setup), the `D3D11 -> D3D12` shared-fence bridge concept, and NVOF + HLSL synthesis baselines.
2. **[sdli1995/dlssg_for_sm86](https://github.com/sdli1995/dlssg_for_sm86)** (MIT License)  
   Informed the post-build PE hygiene gate discipline (zero ordinal imports, isolated proxy import libraries), `kernelbase.dll!LoadLibraryExW` dynamic-load hooking, multi-proxy & subdirectory `.asi` loader design, and Ampere SM 8.6 CUDA compatibility research.
3. **`dlssg_for_sm86-MFG-version` / SmoothMotion 2.8.5 (Fix28–Fix37) & RTXMFG SmoothMotion-next Community Research**  
   Provided empirical insights into ELF ABI v8 target re-tagging (`sm_89 -> sm_86`) on newer NVIDIA driver branches as well as Turing optical-flow artifact mitigation concepts (HUD edge protection, disocclusion handling, and repetitive-texture repair).
4. **[MinHook](third_party/minhook/LICENSE.txt)** (BSD 2-Clause License, Tsuda Kageyu) & **HDE64** (Vyacheslav Patkov)  
   Provides x64 API and COM vtable hooking support.
5. **[NVIDIA Optical Flow SDK Headers](third_party/nvof/LICENSE.txt)** (MIT / BSD 3-Clause License, NVIDIA Corporation)  
   Provides the official public header definitions (`nvOpticalFlowCommon.h`, `nvOpticalFlowD3D11.h`) used by the `NVOF` backend.

---

## Trademark & Legal Compliance Notice

- **No Affiliation / Trademark Notice**: `NVIDIA`, `GeForce`, `RTX`, `Ampere`, `Turing`, and `Smooth Motion` are trademarks or registered trademarks of NVIDIA Corporation. **FluxMotion** is an independent open-source interoperability project and is **not** affiliated with, endorsed by, or sponsored by NVIDIA Corporation.
- **No Proprietary NVIDIA Binaries or Weights Distributed**: Neither this repository nor the `v0.1.0-preview` release archive ships any NVIDIA proprietary driver binaries (`NvPresent64.dll`, `nvofapi64.dll`), proprietary CUDA cubin images, or neural network weights. FluxMotion interfaces strictly at runtime with the official NVIDIA display driver already installed on the user's local system.
- **Offline / Single-Player & Research Use Only**: FluxMotion operates via local DLL/ASI proxy loading. **Do not use in multiplayer games with online anti-cheat systems.** Provided "AS IS" under the MIT License without warranty of any kind.
