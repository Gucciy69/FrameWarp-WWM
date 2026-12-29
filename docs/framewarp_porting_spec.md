# Frame Warp (NVIDIA Reflex 2 / `nvngx_latewarp.dll`) 独立 `dxgi.dll` 代理移植设计规范

本文档基于 `D:\多agent\tmp\MFGAdaUnlock-RenoDx`（MIT 许可）中的 Frame Warp (1.13.0 / 2.1.x) 源码分析撰写，目标是将 **NVIDIA Reflex 2 Frame Warp** 完整剥离 ReShade 与 RenoDX/ImGui 依赖，构建为一个**纯 C++20、Windows x64、独立 `dxgi.dll` 代理插件**（无内置调参 UI 面板、纯 INI 配置，1:1 沿用 `MFGAdaUnlock.ini` 的 `[FrameWarp]` 参数体系与渲染效果）。

---

## 目录

1. [总体架构与调用链路](#1-总体架构与调用链路)
2. [完整文件与符号依赖清单](#2-完整文件与符号依赖清单)
3. [ReShade 解耦清单与原生 DXGI/D3D12 Hook 映射](#3-reshade-解耦清单与原生-dxgid3d12-hook-映射)
4. [数据喂入契约（结构体字段、资源状态与调用时序）](#4-数据喂入契约结构体字段资源状态与调用时序)
5. [INI 参数清单与 `nvngx_latewarp.dll` 自动查找规范](#5-ini-参数清单与-nvngx_latewarpdll-自动查找规范)
6. [着色器、伴生 Shim 与编译链接要求](#6-着色器伴生-shim-与编译链接要求)
7. [工程落地风险点与关键约束](#7-工程落地风险点与关键约束)

---

## 1. 总体架构与调用链路

Frame Warp 的核心工作原理是在**每一帧（含真实帧与 DLSS-G 生成帧）真正送显（底层 `IDXGISwapChain::Present` / `Present1`）之前**，向该交换链绑定的 `ID3D12CommandQueue` 提交一条私有 `ID3D12GraphicsCommandList`，调用 NVIDIA `nvngx_latewarp.dll`（NGX Feature 15）将当前后备缓冲区按**最新鼠标原始输入（Raw Input）**或**游戏已产出的更新相机**进行重投影扭曲（Warp），并结合自研 HLSL Compute Pass 完成 HUD 保护、近景武器/第三人称角色防扭曲、边缘/空洞修补与后备写回。

在独立 `dxgi.dll` 代理架构下，插件位于游戏及 Streamline 之下、系统 `System32\dxgi.dll` 之上：

```
Game Engine
  ├── slSetConstants / slSetTag / slSetTagForFrame / slGetFeatureFunction(PCL) / slShutdown
  │     └── [Hook: sl.interposer.dll] ──► FrameWarp Core (相机学习 / 纹理拷贝 / Present Marker / 退出清理)
  ├── NVSDK_NGX_D3D12_CreateFeature / EvaluateFeature / ReleaseFeature
  │     └── [Hook: _nvngx.dll / nvngx.dll] ──► FrameWarp Core (识别 DLSS-G 生成帧及其 ClipToPrevClip)
  ├── RegisterRawInputDevices / GetRawInputData / GetRawInputBuffer
  │     └── [Hook: user32.dll] ──► FrameWarp Input (独立隐藏窗口先行截获 WM_INPUT 并伪句柄转发)
  └── IDXGISwapChain::Present / Present1 (可能先经过 sl.interposer.dll 代理交换链产出 1 个真实帧 + N 个生成帧)
        └── [Proxy: 本插件 dxgi.dll 包装的底层 IDXGISwapChain]
              ├── Present 前: 执行 FrameWarp::OnPresent (Host::Warp 提交私有 CommandList 到关联 CommandQueue)
              ├── ResizeBuffers 前: 执行 FrameWarp::OnDestroySwapchain(resize = true)
              ├── SwapChain Release 归零: 执行 FrameWarp::OnDestroySwapchain(resize = false)
              └── 转发到 System32\dxgi.dll 真实实现
```

> **核心位置优势**：因为独立 `dxgi.dll` 处于 `sl.interposer.dll` 下层，DLSS-G 代理交换链在内部呈现的**每一个真实帧和每一个生成帧**都会最终落到本代理包装的真实系统 `IDXGISwapChain::Present` / `Present1` 上，天然 1:1 等价于 ReShade 的 `addon_event::present` 时机。

---

## 2. 完整文件与符号依赖清单

以下按**复用策略**分类列出 `MFGAdaUnlock-RenoDx` 中 Frame Warp 直接与间接依赖的全部源文件、结构体、常量与外部 SDK。

### 2.1 可直接原样复用（零或极小修改）

| 源文件 | 依赖内容 / 核心符号 | 原样复用说明 |
| :--- | :--- | :--- |
| `src/addons/mfgunlock/frame_warp_math.hpp` | `mfgunlock::framewarp::math`: `Vec3`, `Axes`, `Mat4`, `WorldUp`, `Orientation`, `OrientationOf`, `Turned`, `MouseAxis`, `Multiply`, `Invert`, `Transform`, `ForwardSign`, `WorldToView`, `MatrixBuffer`, `PrevClipMismatch`, `PrevClipCheck`, `NearPlane`, `PositionCheck`, `Partway`, `Between`, `Rotated`, `Sound`, `AngleBetween`, `Wrapped`, `kPi` | **100% 纯 C++ STL 数学库**，仅依赖 `<algorithm>`, `<array>`, `<cmath>`, `<cstdint>`, `<cstring>`，无任何 Windows/D3D12/ReShade 依赖，可直接原样拷贝。 |
| `src/addons/mfgunlock/nr_parameters.hpp` | `mfgunlock::nr::Parameters`（继承 `NVSDK_NGX_Parameter`，实现 8 个 `Set`、8 个 `Get`、`Reset` 及诊断 `Asked()`） | **零 ReShade 依赖**，仅依赖 `<d3d11.h>`, `<d3d12.h>`, `<nvsdk_ngx_defs.h>`, `<nvsdk_ngx_params.h>` 及 STL。可直接原样复用。 |
| `tests/nr_shim.cpp` | 导出 `MfgNr_Init`, `MfgNr_Create`, `MfgNr_Evaluate`, `MfgNr_Release`, `MfgNr_Shutdown`, `MfgNr_ShutdownDevice`, `MfgNr_AbiVersion`（Vulkan 导出可留可删） | 必须独立编译为文件名包含 `nvngx.dll` 的伴生 DLL（如 `mfgunlock_nvngx.dll`），使用 `/Ob0` 禁止内联，再以 `RCDATA` 资源 `MFGUNLOCK_NR_SHIM` 嵌入 `dxgi.dll`。**直接原样复用**。 |

### 2.2 最小裁剪（仅去 ReShade 日志 / 解耦辅助函数后复用）

| 源文件 | 依赖内容 / 核心符号 | 裁剪与改造要点 |
| :--- | :--- | :--- |
| `src/addons/mfgunlock/frame_warp_runtime.hpp` | `mfgunlock::framewarp::runtime`: `State`, `StateName`, `Inputs`, `Host`（`Locate`, `Warp`, `Shutdown`, `Release`, `Crashed`, `Asked`, 全部 8 个内联 HLSL Compute Shader 及 D3D12 管线管理） | 1. 移除 `#include <include/reshade.hpp>`，将 `reshade::log::message` 替换为插件自建日志函数。<br>2. 移除 `#include "nr_runtime.hpp"`，改为引入提取出的轻量工具头 `latewarp_utils.hpp`（提供 `SignedByNvidia`、`FileVersion`、`ExtractShim` 三个函数）。<br>3. 扩展 `Host::Locate()` 的搜索顺序以优先支持游戏 `Streamline\nvngx_latewarp.dll`（见第 5 节）。 |
| `src/addons/mfgunlock/frame_warp_input.hpp` | `mfgunlock::framewarp::input`: `NowUs`, `Mode`, `Counts`, `Start`, `SetWindow`, `CurrentMode`, `Taken`, `Read`, `Newest`, `SumsAt`, `ArrivedBy`, `LastMoveUs`, `Passed`, `Kept` | 1. 移除 `#include <include/reshade.hpp>`，将 `internal::Log` 映射到插件日志。<br>2. `Start()` 中使用 `mfgunlock::hook::Install(user32, hooks, "user32.dll")`（Detours 或适配 MinHook 封装）。其余核心 Raw Input 逻辑无需任何改动。 |
| `src/addons/mfgunlock/addon_framewarp.inl` | `framewarp`: `Frame`, `Copy`, `Generated`, `Counters`, `Record`, `Locate`, `OnConstants`, `CopyInto`, `OnTags`, `CopyFor`, `OnMarker`, `OnFrameGeneration`, `OnGeneratedHudless`（可选）, `LogNow`, `GuardedWarp`, `OnPresent`, `OnDestroySwapchain`, `ShutDownRuntime`, `OnDestroyDevice`, `Register`, `Unregister`, `Describe` | 1. 剥离 ReShade 回调签名与注册、ImGui 面板 `DrawSection()`、`adv::*`、`ui::*`、`perfosd::*`、`xmx::*`。<br>2. 改为直接读取 `FrameWarpConfig`（由 INI 一次性加载），不再依赖面板缓存。<br>3. 内联 `nr_sl_guides.hpp` 的 `CopyFormat` 与 `Barrier`。<br>4. 调整为独立 C++ 模块（如 `frame_warp_core.hpp/.cpp`）。 |

### 2.3 仅提取最小子集（严禁整文件引入）

| 源文件 | 原文件体量 | Frame Warp 实际使用的符号（精确子集） | 移植建议 |
| :--- | :--- | :--- | :--- |
| `src/addons/mfgunlock/nr_runtime.hpp` | 2484 行 | **仅 3 个静态工具函数**：<br>1. `mfgunlock::nr::internal::SignedByNvidia(const std::wstring& path)`（动态加载 `wintrust.dll` + `crypt32.dll` 校验 Authenticode 签名者为 `L"NVIDIA Corporation"`）<br>2. `mfgunlock::nr::internal::Runtime::FileVersion(const std::wstring& path)`（调用 `version.dll` `GetFileVersionInfoW` / `VerQueryValueW`）<br>3. `mfgunlock::nr::internal::Runtime::ExtractShim()`（从当前 DLL 资源 `MFGUNLOCK_NR_SHIM` 类型 `RT_RCDATA(10)` 按 FNV-1a 64-bit 哈希释放 `mfgunlock_nvngx.dll` 到 `%LOCALAPPDATA%\...\<size>-<hash>\mfgunlock_nvngx.dll`） | **提取为独立 ~110 行头文件 `latewarp_utils.hpp`**。注意原 `ExtractShim()` 通过 `&ApplyFault` 调用 `GetModuleHandleExW(FROM_ADDRESS)` 获取自身 `HMODULE`，移植后直接使用当前函数地址或 `g_self_module`。 |
| `src/addons/mfgunlock/nr_sl_guides.hpp` | 187 行 | **仅 2 个纯函数**：<br>1. `CopyFormat(DXGI_FORMAT f, bool depth, bool color)`<br>2. `Barrier(ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)` | **直接内联提取**（约 35 行），放入 `frame_warp_core` 内部命名空间，不引入 `nr_sl_guides.hpp` 的状态槽。 |
| `src/addons/mfgunlock/framecount.hpp` | 3739 行 | **仅 5 个 `sl.interposer.dll` Hook**：<br>1. `slSetConstants` -> 触发 `OnConstants(values, uint32_t(frame))`<br>2. `slSetTag` -> 触发 `OnTags(tags, count, command_buffer, -1)`<br>3. `slSetTagForFrame` -> 触发 `OnTags(tags, count, command_buffer, int64_t(uint32_t(frame)))`<br>4. `slGetFeatureFunction` -> 当 `feature == sl::kFeaturePCL && strcmp(name, "slPCLSetMarker") == 0` 时返回 `HookedPclSetMarker` 包装，监听 `sl::PCLMarker::ePresentStart`<br>5. `slShutdown` -> 调用 `ShutDownRuntime()` 卸载 `nvngx_latewarp` 先于 Streamline 退出 | **新建精简模块 `streamline_hooks.hpp/.cpp`（~120 行）**，完全不携带 DLSS-G 倍率强制、Dynamic MFG、Latency Guard、Quality Guard 等无关逻辑。 |
| `src/addons/mfgunlock/addon_provider.inl` | 1554 行 | **仅 3 个 `_nvngx.dll` / `nvngx.dll` Hook**：<br>1. `NVSDK_NGX_D3D12_CreateFeature` -> 记录 `feature == NVSDK_NGX_Feature_FrameGeneration` 的成功句柄 (`NoteNvidiaFgCreate`)<br>2. `NVSDK_NGX_D3D12_EvaluateFeature` -> 若 `IsNvidiaFg(handle)` 且返回成功，调用 `OnFrameGeneration(list, params)`<br>3. `NVSDK_NGX_D3D12_ReleaseFeature` -> 移除已释放句柄 (`NoteNvidiaFgRelease`) | **新建精简模块 `ngx_fg_hooks.hpp/.cpp`（~130 行）**。保留 `Rehookable` 或周期检测防其它 Mod 覆盖 NGX 钩子，以及 `Retry` 机制（每 250ms 在 Present 重试直到 `_nvngx.dll` 加载）。 |
| `src/addons/mfgunlock/loadhook.hpp` | 195 行 | 仅需监控 `LoadLibraryW` / `LoadLibraryExW` 以在 `sl.interposer.dll` 与 `_nvngx.dll`/`nvngx.dll` 映射时第一时间安装上述钩子（防止游戏在首次 Present 之前调用 `slGetFeatureFunction` 或 `CreateFeature` 漏掉抓取） | **精简提取 `loader_hooks.hpp/.cpp`（~80 行）**，移除 `nvngx_dlssg` / `sl.dlss_g` / `nvapi64` 监控分支；严禁在回调（Loader Lock）内调用 `CreateToolhelp32Snapshot`。 |
| `src/addons/mfgunlock/ngx_hook.hpp` + `hook_lock.hpp` + `module_session.hpp` + `patch_transaction.hpp` | 共 ~635 行 | `ngx_hook.hpp` 提供线程安全的 Detours 事务安装 `Install`, `InstallOne`, `Uninstall`, `Rehookable`, `InstallGeneration`, `Reinstall`, `Trampoline`, `Nesting`, `JumpsIntoSelf`, `FollowJumps`。其依赖 `hook_lock.hpp` (`HookTransactionLock`, `ProcessHeapGuard`)、`module_session.hpp` (`modulesession::Acquire`)、`patch_transaction.hpp` (`patching::Readable`)。 | **方案 A（推荐，最稳健）**：保留 `ngx_hook.hpp` + `hook_lock.hpp` + 精简 `Readable`/`Acquire`（仅去掉 `reshade::log::message`），链接 Microsoft Detours 静态库 `detours.lib`。<br>**方案 B**：若项目选用 MinHook，需自行保留全局互斥锁 + `ProcessHeapGuard`（防止挂起线程持有进程堆锁导致死锁）及重入/代际防环保护。 |

### 2.4 明确不需要移植的关联文件

- **`addon_streamline.inl`**：仅用于给 `sl.dlss_g.dll` 打翻页计量（flip metering）与帧上限二进制补丁，**Frame Warp 完全不依赖此文件**。
- **`sl_host.hpp`**：仅用于在无 Streamline 的游戏（纯 NGX DLSS-SR）中托管 Streamline 2 以注入 DLSS-G。独立 Frame Warp 面向已集成 Streamline（或由外部如 `dlssg_sm86` 提供 Streamline）的 D3D12 游戏，**不需要移植 `sl_host.hpp`**。
- **`xmx_generator.hpp`**：其中的 `g_generated_hudless` 仅是 XeMFG/XMX 专用优化回调。剥离后 `Generated::hudless` 恒为 `nullptr`，`OnPresent` 自动走通用的 `in.last_hud = true` + `in.last_scene` + `in.last_ui` 路径，**不需要移植**。

### 2.5 外部 SDK 头文件与最小 ABI 符号依赖

1. **Streamline SDK (`sl.h`, `sl_pcl.h`, `sl_consts.h`, `sl_struct.h`, `sl_result.h`, `sl_core_types.h`)**：
   - 使用的类型与常量：`sl::Result`, `sl::Boolean::eTrue`, `sl::Feature`, `sl::kFeaturePCL`, `sl::FrameToken`（隐式转 `uint32_t`）, `sl::ViewportHandle`, `sl::CommandBuffer`, `sl::Constants`, `sl::ResourceTag`, `sl::Resource`, `sl::Extent`, `sl::BufferType`（`kBufferTypeDepth`, `kBufferTypeMotionVectors`, `kBufferTypeHUDLessColor`, `kBufferTypeUIColorAndAlpha`）, `sl::PCLMarker::ePresentStart`, `PFun_slSetConstants`, `PFun_slSetTagForFrame`, `PFun_slPCLSetMarker`。
   - 建议使用官方 Streamline 2.x 公共头文件（MIT 许可），确保 `sl::Constants` / `sl::ResourceTag` 结构体内存布局与对齐 100% 二进制兼容。
2. **NVIDIA NGX SDK (`nvsdk_ngx_defs.h`, `nvsdk_ngx_params.h`)**：
   - 使用的类型与常量：`NVSDK_CONV`, `NVSDK_NGX_Result`, `NVSDK_NGX_Result_Success`, `NVSDK_NGX_Result_Fail`, `NVSDK_NGX_Result_FAIL_InvalidParameter`, `NVSDK_NGX_FAILED`, `NVSDK_NGX_Handle`, `NVSDK_NGX_Feature`, `NVSDK_NGX_Feature_FrameGeneration`, `NVSDK_NGX_Parameter`（精确虚表顺序：8 个 `Set` 在前，8 个 `Get` 在后，最后 `Reset`）。
   - 注意：`NVSDK_NGX_Parameter` 的虚函数声明顺序决定 ABI，必须使用官方 NGX SDK 头文件或与之字节级一致的声明。
3. **Hook 库**：Microsoft Detours (`detours.h` + `detours.lib`，MIT 许可) 或 MinHook。

---

## 3. ReShade 解耦清单与原生 DXGI/D3D12 Hook 映射

### 3.1 全部 `reshade::*` API 调用逐项清单

经全量扫描，Frame Warp 相关代码中所有 `reshade::*` 调用仅集中在以下 4 类：

| 类别 | 原始调用点（文件:行号） | 原始 API / 符号 | 独立 `dxgi.dll` 替换映射 |
| :--- | :--- | :--- | :--- |
| **1. 日志输出** | `addon_framewarp.inl`: L323, L348, L569, L637, L718, L1220, L1269<br>`frame_warp_runtime.hpp`: L385, L1700, L1710<br>`frame_warp_input.hpp`: L88-89, L238, L261, L285, L362, L374, L383, L396, L399, L403<br>`ngx_hook.hpp`: L156, L168, L194, L216, L226, L332<br>`framecount.hpp` (子集): L3424<br>`addon_provider.inl` (子集): 若干信息日志 | `reshade::log::message(reshade::log::level::{info\|warning\|error}, const char*)` | 替换为线程安全的自建日志器 `fwlog::Log(Level, const char* fmt, ...)`，支持 `[Logging] Level` 级别过滤，输出时间戳 + PID/TID 到插件旁日志文件和 `OutputDebugStringA`。 |
| **2. Present 事件** | `addon_framewarp.inl`: L742 (`OnPresent`), L1267 (`register_event`), L1283 (`unregister_event`) | `reshade::addon_event::present(command_queue*, swapchain*, ...)`<br>- `queue->get_device()->get_api()`<br>- `queue->get_native()`<br>- `swapchain->get_hwnd()`<br>- `swapchain->get_current_back_buffer().handle` | **原生 DXGI SwapChain 代理拦截** `IDXGISwapChain::Present` 与 `IDXGISwapChain1::Present1`（在调用真实系统 `Present`/`Present1` **之前**执行）：<br>- API 检查：创建交换链时对 `pDevice` 执行 `QueryInterface<ID3D12CommandQueue>()`，失败则非 D3D12，直接透传；<br>- `queue`：即创建该交换链时捕获并保存的 `ID3D12CommandQueue*`；<br>- `hwnd`：通过 `IDXGISwapChain1::GetHwnd(&hwnd)` 或 `IDXGISwapChain::GetDesc(&desc)` 的 `desc.OutputWindow` 获取；<br>- `backbuffer`：通过 `IDXGISwapChain3::GetCurrentBackBufferIndex()` + `GetBuffer(idx, IID_PPV_ARGS(&bb))` 获取当前 `ID3D12Resource*`（使用后及时 `Release()`，绝不跨帧持有，避免阻塞 `ResizeBuffers`）。 |
| **3. SwapChain 销毁 / 缩放** | `addon_framewarp.inl`: L1233 (`OnDestroySwapchain(swapchain*, bool resize)`), L1268, L1284 | `reshade::addon_event::destroy_swapchain` | 拆分为两个原生 DXGI 拦截点：<br>- **缩放（`resize = true`）**：在 `IDXGISwapChain::ResizeBuffers` 与 `IDXGISwapChain3::ResizeBuffers1` **调用真实实现之前**调用 `OnDestroySwapchain(true)` -> 执行 `g_host.Release(g_queue.Get())`（WaitIdle + 释放 NGX Feature 与内部纹理；**保留** `g_queue` 与 `g_copies`）；<br>- **销毁（`resize = false`）**：在代理 SwapChain `Release()` 引用计数归零析构前调用 `OnDestroySwapchain(false)` -> 除 `g_host.Release()` 外，重置 `g_queue`、清空 `g_copies[4][3]`、`g_retired` 与 `g_depth_staging`。 |
| **4. Device 销毁** | `addon_framewarp.inl`: L1250 (`OnDestroyDevice`), L1265, L1282 | `reshade::addon_event::destroy_device` | 1. **主触发**：`slShutdown` Hook 先行调用 `ShutDownRuntime()`（在 Streamline 卸载其插件与日志 Sink 之前关闭并 `FreeLibrary` `nvngx_latewarp`）；<br>2. **次触发**：在底层 `ID3D12Device`（可通过 `g_queue->GetDevice()` 获取或通过挂钩 `ID3D12Device::Release`）销毁或最后一个 SwapChain 销毁时若尚未 Shutdown 则清理；<br>3. **退出兜底**：`DLL_PROCESS_DETACH` 时若 `lpvReserved != nullptr`（进程终止），仅关闭 `g_trace` 文件流，**不做** GPU WaitIdle / `FreeLibrary` / Detours 卸载。 |
| **5. `init_swapchain` / `execute_command_list`** | **无** | Frame Warp **未注册也未使用** `init_swapchain` 或 `execute_command_list` | 无需挂钩 `ID3D12CommandQueue::ExecuteCommandLists`！<br>- 游戏资源拷贝直接在 `slSetTag`/`slSetTagForFrame` 回调传入的 `ID3D12GraphicsCommandList*` 上录制；<br>- Frame Warp 自身工作在 `Present` 前于私有 CommandList 上录制并由 `queue->ExecuteCommandLists(1, &l)` 提交。 |

### 3.2 其他非 ReShade 耦合点的剥离清单

| 原始符号（文件） | 用途 | 独立插件替换方案 |
| :--- | :--- | :--- |
| `adv::Current(adv::kFrameWarp[i])` (`addon_framewarp.inl`) | 从 ReShade 面板缓存读取 8 个 UI 参数 | 替换为 `Config` 结构体（启动时一次性从 `FrameWarp.ini` / `MFGAdaUnlock.ini` 解析全部 `[FrameWarp]` 参数）。 |
| `mfgunlock::backend::Directory()` (`addon_framewarp.inl`) | 获取 INI 与插件所在目录 | 替换为 `GetSelfDirectory()`（由 `GetModuleFileNameW(g_self_module, ...)` 取 `parent_path()`）。 |
| `g_self_module` (`addon_framewarp.inl`) | 传给 `input::Start(g_self_module)` 注册窗口类 `WNDCLASSW::hInstance` | `DllMain(HMODULE hModule, ...)` 中保存的 `g_self_module`。 |
| `perfosd::internal::g_warp_latency` (`addon_framewarp.inl` L616-625) | 向性能覆盖层写入扭曲前后延迟 | 直接移除（延迟统计已通过 `LogNow()` 每 10 秒日志与 `TraceCsv` 完整输出）。 |
| `DrawSection()`、`ui::*`、`ImGui::*`、`T(Str::*)` (`addon_framewarp.inl` L1341-1391) | 绘制 ImGui 设置界面 | 全部删除。 |
| `mfgunlock::xmx::generator::g_generated_hudless` (`addon_framewarp.inl` L1263, L1280) | 接收 XMX 生成帧的 HUD-less 图 | 删除外部原子绑定（保留 `OnGeneratedHudless` 逻辑为内部可选扩展或移除）。 |

### 3.3 原生 `dxgi.dll` 代理关键实现细节

1. **系统 `dxgi.dll` 转发与防自递归**：
   - 本 DLL 文件名为 `dxgi.dll`，放置于游戏可执行文件旁目录。
   - **严禁静态链接 `dxgi.lib`**。通过 `GetSystemDirectoryW` 拼出 `C:\Windows\System32\dxgi.dll` 后 `LoadLibraryW` 加载真实系统模块。
   - 使用 `.def` 文件 + 汇编/C 转发桩导出标准 DXGI 入口：`CreateDXGIFactory`, `CreateDXGIFactory1`, `CreateDXGIFactory2`, `DXGIDeclareAdapterRemovalSupport`, `DXGIGetDebugInterface1`, `CreateDXGIFactory` 及常见未文档化/调试导出（可参考 `standalone/forward_*.txt` 风格转发全部导出）。
2. **包装链（Factory -> SwapChain）**：
   - 拦截 `CreateDXGIFactory` / `CreateDXGIFactory1` / `CreateDXGIFactory2`，对返回的 `IDXGIFactory*` 执行**vtable Hook 或 COM 包装（推荐对真实 `IDXGIFactory` / `IDXGISwapChain` 的虚表槽或包装类二选一；考虑到 Streamline 可能会 `QueryInterface` 私有接口与 `slUpgradeInterface`，**vtable Hook 系统 `dxgi.dll` 的工厂与交换链实现，或完整透传未知 IID 的 COM Proxy** 是最安全方案）**：
     - **强烈推荐方案（与 `sl_host.hpp` / `framecount.hpp` 同源思路）**：在 `CreateDXGIFactory*` 首次成功拿到真实系统 `IDXGIFactory2*` 后，直接对其真实实现类的 vtable 槽：
       - `IDXGIFactory::CreateSwapChain`（vtable slot 10）
       - `IDXGIFactory2::CreateSwapChainForHwnd`（vtable slot 15）
       - `IDXGIFactory2::CreateSwapChainForCoreWindow`（vtable slot 16）
       - `IDXGIFactory2::CreateSwapChainForComposition`（vtable slot 24）
       安装 Detours Hook（**只 Hook 位于系统 `dxgi.dll` 地址空间内的函数实现，绝不误 Hook `sl.interposer.dll` 的代理工厂**）。
     - 当上述 `CreateSwapChain*` 成功返回真实系统 `IDXGISwapChain*` 时：
       - 检验 `pDevice` 是否支持 `ID3D12CommandQueue`；若支持，在全局线程安全映射表 `std::unordered_map<IDXGISwapChain*, SwapChainContext>` 中记录 `{queue, hwnd}`；
       - 对真实系统 `IDXGISwapChain` 实现类的以下 vtable 槽安装一次性 Detours Hook：
         - `IUnknown::Release`（slot 2，检测归零时移除映射并调用 `OnDestroySwapchain(false)`）
         - `IDXGISwapChain::Present`（slot 8，调用真实实现前触发 `OnPresent`）
         - `IDXGISwapChain::ResizeBuffers`（slot 13，调用真实实现前触发 `OnDestroySwapchain(true)`）
         - `IDXGISwapChain1::Present1`（slot 22，调用真实实现前触发 `OnPresent`）
         - `IDXGISwapChain3::ResizeBuffers1`（slot 39，调用真实实现前触发 `OnDestroySwapchain(true)`）
   - **为什么 vtable Detours 优于 COM 外壳包装？**
     1. 不会破坏 `QueryInterface` 对 `IDXGISwapChain4`、内部未公开 DXGI 接口（如 `IDXGIFactoryMedia`、`IDXGISwapChainDWM`、Streamline 内部私有接口）的查询；
     2. 避免 Streamline 的 `slUpgradeInterface` 误判工厂身份或产生双重代理崩溃；
     3. 无论游戏还是 `sl.interposer.dll` 直接调用系统 `dxgi.dll` 创建底层交换链，都会 100% 落入同一个系统实现类的 `Present`/`Present1`，天然捕获真实帧与所有 DLSS-G 生成帧！
   - **防重入注意**：某些驱动/DXGI 实现中 `Present` 内部可能调用 `Present1`（或反之），必须使用 `thread_local bool t_in_present` 守卫确保单次送显只执行一次 `OnPresent`！同理 `ResizeBuffers` 与 `ResizeBuffers1` 需加 `thread_local` 重入守卫。
   - **`Present` 特殊标志过滤**：当 `flags & DXGI_PRESENT_TEST` 时，DXGI 仅做状态测试不提交画面，**必须跳过 `OnPresent`** 直接透传。

---

## 4. 数据喂入契约（结构体字段、资源状态与调用时序）

### 4.1 相机常量与场景参数契约（`slSetConstants` -> `OnConstants`）

- **拦截函数**：`sl.interposer.dll!slSetConstants`
  ```cpp
  sl::Result HookedSetConstants(const sl::Constants& values,
                                const sl::FrameToken& frame,
                                const sl::ViewportHandle& viewport);
  ```
- **提取字段清单（精确到 `sl::Constants` 字段）**：

| `sl::Constants` 字段 | 类型 | 写入 `Frame` 字段 | 用途说明 |
| :--- | :--- | :--- | :--- |
| `(uint32_t)frame` | `uint32_t` | `f.id`（按 `id % 64` 存入环形表 `g_frames[64]`） | 帧唯一编号（Streamline Frame ID） |
| `values.cameraRight` | `sl::float3` | `f.camera.right` | 世界空间相机右轴（单位向量校验 `< 0.01`） |
| `values.cameraUp` | `sl::float3` | `f.camera.up` | 世界空间相机上轴 |
| `values.cameraFwd` | `sl::float3` | `f.camera.fwd` | 世界空间相机前轴 |
| `values.cameraPos` | `sl::float3` | `f.pos` | 世界空间相机位置（非有限值则置零） |
| `values.cameraViewToClip` | `sl::float4x4` (64B) | `f.proj` | Row-major、Row-vector 投影矩阵（`clip = world * View * Proj`） |
| `values.clipToPrevClip` | `sl::float4x4` (64B) | `f.clip_to_prev` | 当前帧裁剪空间到上一帧裁剪空间矩阵（用于相机校验、生成帧匹配、HoldMoving 与 Background） |
| `values.depthInverted` | `sl::Boolean` | `f.inverted` | `== sl::Boolean::eTrue` 表示反向深度（近 1 远 0） |
| `values.reset` | `sl::Boolean` | `f.reset` | 相机切换/不连续标志（阻断跨切镜插值与学习） |
| `values.mvecScale` | `sl::float2` | `f.mvec_scale[2]` | 运动矢量到 UV 空间的缩放系数 |
| `values.cameraMotionIncluded` | `sl::Boolean` | `f.camera_motion_included` | 运动矢量是否已包含相机运动（影响 `kHoldShader::Moving` 公式） |

- **调用时序与自动学习流水线**：
  1. 校验 `math::Sound(camera)`（三轴单位长度且两两正交误差 `< 0.01`），非法则直接返回。
  2. 记录本帧对应的鼠标已读累计计数 `Counts(false, x, y)` 和时间戳 `given_us`（在 `Mode::kTaken` 下，若游戏已读取到报告 `took` 且存在下一条报告 `took + 1`，取 `min(NowUs(), next_report_us)` 作为该相机最后有效输入时刻，消除游戏提交延迟偏差）。
  3. 同一 `id` 重复调用（多视口）时更新矩阵但不重复执行学习（`if (again) return;`）。
  4. **世界向上轴学习 (`g_up.Observe`)**：对连续 `camera.right` 做外积累加，每 8 帧（`>= 24` 帧）执行 3x3 Jacobi 特征分解，最小特征值对应特征向量即为 `WorldUp`（满足展宽 `>= 6°` 且平面度 `<= 0.02`，误差 `< 3°` 自动吸附到坐标轴 $\pm X/\pm Y/\pm Z$）。
  5. **相机自洽验证 (`g_check.Observe`)**：帧间转角在 `[0.2°, 20°]` 内时，根据 `ForwardSign(proj)`（`proj[11] < 0 ? -1 : +1`）构造 `WorldToView` 计算理论 `clipToPrevClip`，与游戏给出的 `clipToPrevClip` 在 500m 远平面 4 个采样点（`±0.6 NDC`）比对（2560px 基准，误差允许值 `max(3.0, 0.15 * turn_deg * 1280 / 45)`）。匹配 `+1`、失配 `-4`（范围 `0..60`，达到 `kOn = 30` 才允许开启扭曲）。
  6. **相机位置与第三人称判定 (`g_positions.Observe` + `g_orbit`)**：在 50 倍 `NearPlane` 处比对含位移 vs 不含位移的重投影误差，`with <= 0.5 * without` 则 `+1` 否则 `-4`（`kOn = 30`）。转角 `> 0.5°` 时估算相机绕点半径 $d = \text{clamp}(-\Delta\mathbf{p}\cdot\Delta\mathbf{f}/\|\Delta\mathbf{f}\|^2, 0, 1000\cdot z_{\text{near}})$，EMA 平滑 `g_orbit = 0.9 * g_orbit + 0.1 * d`；连续 `kThirdFrames = 30` 个转动帧满足 `d > 5*near && g_orbit > 5*near` 才切入第三人称模式 `g_third_on`（反向同样需连续 30 帧防抖）。
  7. **鼠标灵敏度与输入滞后学习 (`g_mouse[2][2]`)**：俯仰角绝对值 `<= 75°` 时，分别对 `lag = 0`（`f - before`）与 `lag = 1`（`before - older`）观测 `(delta_counts, delta_heading/pitch)`。每轴维护 15 帧滑动窗口取中位数，信任度 `kTrustOn = 12`（上限 24，失败扣 6，容忍 `kSway = 0.0087 rad` 晃动并用 32 帧线性拟合复核）。`g_lag` 仅当另一滞后档信任度高出至少 `+8` 时切换。

---

### 4.2 渲染资源喂入契约（`slSetTag` / `slSetTagForFrame` -> `OnTags`）

- **拦截函数**：
  - `sl.interposer.dll!slSetTag(viewport, tags, count, command_buffer)` -> `OnTags(tags, count, command_buffer, -1)`（`frame = -1` 自动绑定到当前 `g_latest`）
  - `sl.interposer.dll!slSetTagForFrame(frame, viewport, tags, count, command_buffer)` -> `OnTags(tags, count, command_buffer, int64_t(uint32_t(frame)))`
- **命令列表要求**：强校验 `list->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT`（Compute 列表禁止 Pixel Shader 资源状态 Barrier，直接跳过并计入 `g_mv_other_list`）。
- **捕获的资源类型（最多遍历 64 个 Tag）**：

| `sl::BufferType` | 内部 `Kind` | 开关条件 | 支持的源格式与拷贝方式 |
| :--- | :--- | :--- | :--- |
| `sl::kBufferTypeDepth` | `kDepth` (0) | 始终捕获 | - `D32_FLOAT` / `R32_TYPELESS` / `R32_FLOAT` -> 直接 `CopyResource` 到 `R32_FLOAT`<br>- `D16_UNORM` / `R16_TYPELESS` / `R16_UNORM` -> 直接 `CopyResource` 到 `R16_UNORM`<br>- **`D32_FLOAT_S8X24_UINT` / `R32G8X24_TYPELESS`（含模板，如 RE Engine）**：经 `g_depth_staging` 默认堆 Buffer，用 `CopyTextureRegion` 仅拷贝 Plane 0（`SubresourceIndex = 0`）到 `R32_FLOAT`<br>- **`D24_UNORM_S8_UINT` / `R24G8_TYPELESS`**：经 `g_depth_staging` 拷贝 Plane 0 为 `R32_UINT`，随后在 `Host::Warp` 内由 `kDepthShader` 解包低 24 位转为 `R32_FLOAT` |
| `sl::kBufferTypeHUDLessColor` | `kHudless` (1) | `KeepHud != 0` | `R8G8B8A8_*`, `B8G8R8A8_*`, `R10G10B10A2_*`, `R16G16B16A16_*`, `R11G11B10_FLOAT` -> 直接 `CopyResource` 到对应 Typed 无 SRGB 格式 |
| `sl::kBufferTypeUIColorAndAlpha` | `kUi` (2) | `KeepHud != 0` | 同上颜色格式 |
| `sl::kBufferTypeMotionVectors` | `kMvec` (3) | `HoldMoving != 0` | `R16G16_FLOAT/TYPELESS/SNORM/UNORM`, `R32G32_FLOAT/TYPELESS`, 以及 4 通道 `R16G16B16A16_FLOAT/TYPELESS`, `R32G32B32A32_FLOAT/TYPELESS`（Cyberpunk 2077）-> 直接 `CopyResource` |

- **D3D12 资源状态转换契约**：
  - 跳过 `tag.resource == nullptr || tag.resource->native == nullptr || tag.resource->state == UINT_MAX`。
  - 仅接受 `TEXTURE2D`、`MipLevels == 1`、`DepthOrArraySize == 1`、`SampleDesc.Count == 1`。
  - 每种 `Kind` 维护 `kCopies = 3` 个副本槽（同帧覆盖，否则复用最旧槽）；分辨率或格式变更时旧资源移入 `g_retired`，延后 **2000 ms** 释放以保证 GPU 不再引用。
  - **严格状态恢复**：
    - 普通拷贝：`copy: NON_PIXEL_SHADER_RESOURCE -> COPY_DEST`；`source: state -> COPY_SOURCE`；`CopyResource`；`source: COPY_SOURCE -> state`；`copy: COPY_DEST -> NON_PIXEL_SHADER_RESOURCE`。
    - 平面深度拷贝：多经 `g_depth_staging`（`COMMON/COPY_DEST <-> COPY_SOURCE`），结束时 `source` 完整还原为原始 `state`，`copy` 统一保持在 `NON_PIXEL_SHADER_RESOURCE`。
  - **有效尺寸 (`slot->w`, `slot->h`)**：若 `extent.width == 0 || extent.height == 0 || extent.left != 0 || extent.top != 0`，取整张纹理宽高，否则取 `extent.width/height`。

---

### 4.3 生成帧识别、帧编号匹配与呈现时序

Frame Warp 必须准确区分**真实帧**与**DLSS-G 生成帧**，否则会把生成帧当成下一真实帧的相机扭曲，造成严重的前后跳动（judder）。完整匹配机制由 3 条路径协同完成：

1. **Present Marker 路径（`slPCLSetMarker`）**：
   - 在 `slGetFeatureFunction(sl::kFeaturePCL, "slPCLSetMarker", fn)` 返回时包装 `fn`。
   - 当 `marker == sl::PCLMarker::ePresentStart` 时，原子更新 `g_present_frame = uint32_t(frame)` 与 `g_present_tick = GetTickCount64()`。
2. **NGX 帧生成评估路径（`_nvngx.dll` / `nvngx.dll`）**：
   - Hook `NVSDK_NGX_D3D12_CreateFeature`：当 `feature == NVSDK_NGX_Feature_FrameGeneration` 且成功时，将 `*handle` 加入 `g_nvidia_fg_handles`（SRWLock 保护）。
   - Hook `NVSDK_NGX_D3D12_ReleaseFeature`：从 `g_nvidia_fg_handles` 移除。
   - Hook `NVSDK_NGX_D3D12_EvaluateFeature`：若 `IsNvidiaFg(handle)` 且调用成功，回调 `OnFrameGeneration(list, params)`：
     - 读取 `params->Get("DLSSG.MultiFrameIndex", &index)` 与 `params->Get("DLSSG.MultiFrameCount", &count)`（无效则回退 `index = 1, count = max(count, 1)`）。
     - 读取 `params->Get("DLSSG.ClipToPrevClip", &matrix)`（`void*`，16 个 `float`）。
     - 遍历 `g_frames[64]`，计算 `matrix` 与 `f.clip_to_prev`（同时检验原矩阵与转置矩阵）的最大绝对差 `o = min(off, off_t)`，取 `o < 1e-4` 的最佳匹配（相等时取最大 `f.id`），记录 `frame = f.id, matched = true`。
     - 推入队列 `g_generated`（上限 8 项，队列满时丢弃队首）。
3. **`OnPresent` 消费与时间步进规则**：
   - 丢弃 `g_generated` 中超过 100ms 未消费的过期项。
   - **真实帧优先防错位规则（`real_due`）**：当某个批次的最后一个生成帧（`generated.matched && generated.index == generated.count`）被消费后，置 `g_real_frame = generated.frame; g_real_tick = now`。下一次 `OnPresent` 若距今 `< 100ms`，**强制判定为该真实帧**（即便下一批次的生成帧已经提前 Evaluate 入队），并将 `generated.frame = g_real_frame; generated.matched = true; generated.count = 0`。
   - **帧编号优先级**：`generated.matched ? generated.frame : (marker < 500ms ? g_present_frame : g_latest)`。
   - **Burst 呈现时间平滑**：DLSS-G 常在 `< 1ms` 内突发提交多个 Present。对于已匹配批次的第 $k$ 帧（总 $n = \text{count} + 1$ 帧，生成帧 $k = 1..\text{count}$，真实帧 $k = n$），基准时刻 `g_batch_start_us` 按上一批次实际间隔 `g_real_interval_us` 预测并向实际到达时间修正 $1/6$，本帧目标采样时刻为：
     $$\text{sample\_us} = \text{batch\_start\_us} - (n - k) \cdot \min\left(\frac{\text{real\_interval\_us}}{n},\ 20000\ \mu\text{s}\right)$$
   - **生成帧绘制相机插值**：对于生成帧，按 $t = \text{index} / (\text{count} + 1)$ 对 `Find(id - 1)` 与 `Find(id)` 做相机轴插值 `Partway`、位置插值 `Between` 及时间戳线性插值 `drawn_us`。
   - **目标相机推算**：
     - 计算允许最大提前量 `lead_us = min(MaxLeadMs*1000, third ? ThirdPersonLeadMs*1000 : inf, g_speed > 0 ? 0.8 * MaxDegrees_rad / g_speed : inf)`；
     - `target_us = min(sample_us, drawn_us + lead_us)`；若 `target_us <= drawn_us` 则不扭曲（`Outcome::kStill`）；
     - 若非 `GeneratedMouseOnly`（或当前为真实帧），优先沿 `g_frames` 向前追踪游戏已给出的更新相机直到 `target_us`（遇 `reset` 或单帧转角 `> 30°` 视作切镜终止）；
     - 剩余时间差由最新鼠标原始输入 `input::ArrivedBy(target_us, 0)` 按学习到的 `PerCount` 补齐（第三人称模式限制额外鼠标转角不超过 `0.5°`，俯仰夹紧在 `±89°`，并绕 `pivot = pos + g_orbit * fwd` 公转）；
     - 最终扭曲角钳制在 `MaxDegrees` 内，小于 `0.005°` 且位移 `< near_plane / 50` 视为静止跳过。

---

### 4.4 `nvngx_latewarp.dll` 运行时交互契约（`Host::Warp`）

1. **隔离加载与 Shim 过检**：
   - `nvngx_latewarp.dll` 校验调用方返回地址所在模块路径必须包含 `"nvngx.dll"`，否则返回 `0xBAD00002`。因此所有 5 个 NGX 入口必须通过 `mfgunlock_nvngx.dll`（无内联、无尾调用优化）转发。
   - `Host::Start()` 将找到的 `nvngx_latewarp.dll` 复制到 Shim 同目录并重命名为 `nvngx_latewarp_mfgunlock.dll`（检查大小与修改时间增量同步），再校验 `SignedByNvidia(own)` 并用 `LOAD_WITH_ALTERED_SEARCH_PATH` 加载，避免与游戏自身加载的 `nvngx_latewarp.dll` 冲突。
2. **初始化与特征生命周期**：
   - `MfgNr_Init(NVSDK_NGX_D3D12_Init_Ext, 0x1000000ull, temp_dir, device, 0x15, nullptr)`（成功返回 `1`）。
   - 分辨率首次出现或改变时，`WaitIdle(queue)` -> `ReleaseFeature()` -> 设置 `Latewarp.Output.Width/Height`, `CreationNodeMask = 1`, `VisibilityNodeMask = 1` -> `MfgNr_Create(NVSDK_NGX_D3D12_CreateFeature, list, 15, &params_, &feature_)`。
   - 退出/流式关闭：`WaitIdle(queue)` -> `MfgNr_Release(NVSDK_NGX_D3D12_ReleaseFeature, feature_)` -> `MfgNr_ShutdownDevice(NVSDK_NGX_D3D12_Shutdown1, device)` -> `FreeLibrary(snippet_)`。
3. **单帧命令列表录制顺序（`kSlots = 8` 环形槽）**：
   1. 等待当前 `slot` 的 `fence_` 完成（最多 `WaitForSingleObject(..., 3)` ms；仍未完成则放弃本帧并递增 `busy_`）。
   2. 读取上一轮同槽位回读的 HUD 覆盖率计数（连续 30 帧 `> 50%` 则自动关闭自动 HUD 掩码提取 `mask_off_ = true`）与近景占比计数。
   3. 若 `in.depth` 为 `R32_UINT`（24-bit 深度），执行 `DepthAsFloat` 转为 `depth_float_` (`R32_FLOAT`)。
   4. 将 `in.backbuffer`（`PRESENT -> COPY_SOURCE`）拷贝到 `colour_`（`NON_PIXEL_SHADER_RESOURCE`）。
   5. 计算 128 字节 `MatrixBuffer`（`[0..15] = inv(VP_target) * VP_drawn`，`[16..31] = inv([0..15])`）写入当前槽位 256B Upload Heap Buffer（`slot.matrices`）。
   6. **HUD 决策链**：
      - 若游戏同时提供 `hudless` + `ui` -> 直接使用，并顺带执行 `HudMask` 更新 `ui_` 供后续生成帧复用；
      - 否则若提供本帧 `scene`（HUD-less）-> 执行 `HudMask` 对比 `colour_` 与 `scene` 生成软边缘 + 历史防闪烁 `ui_`；
      - 否则若 `last_hud && last_ui` -> 复用最新真实帧 `last_ui`，若存在 `last_scene` 则执行 `Compose` 填充 HUD 下方场景；
      - 否则若 `mask_tick_` 在 3 秒内有效 -> 复用 `ui_`，并用 `last_scene` 执行 `Compose`；
      - 若 `hud_required && !hud && !mask_off_` -> 放弃本帧扭曲（防止 HUD 随画面跳动）。
   7. **近景与运动防扭曲**：`in.hold_near_m > 0` 时执行 `Hold` 生成 `nowarp_` (`R8_UNORM`)；若 `viewmodel_layer == true`，再执行 `Layer` 将近景武器剥离为独立覆层 `layer_ui_` 并修补底层 `layer_scene_`；否则若启用 `Background`，执行 `KeepBackground` 更新双缓冲历史背景 `bg_colour_[2]` / `bg_depth_[2]`。
   8. **填充 NGX 参数并调用 `EvaluateFeature`**：
      - `Latewarp.NoWarpMask`: `(held && !layered) ? nowarp_ : nullptr`
      - `Latewarp.HudlessColor`: `hud ? hudless : colour_`
      - `Latewarp.Backbuffer`: `hud ? colour_ : nullptr`
      - `Latewarp.UIColorAlpha`: `hud ? ui : nullptr`
      - `Depth`: `in.depth`
      - `MotionVectors`: `nullptr`
      - `Output`: `output_` (`UNORDERED_ACCESS`)
      - Subrect (`Base.X/Y=0`, `Width`, `Height`)：`Latewarp.HudlessColor`, `Latewarp.Output`, `Latewarp.Backbuffer`, `Latewarp.UIColorAlpha`, `Latewarp.Depth`, `Latewarp.NoWarpMask`
      - `Latewarp.MatrixBuffer`: `(void*)slot.matrices.Get()`
      - `Latewarp.WorldToViewMatrix` (`target_view`), `Latewarp.ViewToClipMatrix` (`target_proj`), `Latewarp.PrevRenderedWorldToViewMatrix` (`drawn_view`), `Latewarp.PrevRenderedViewToClipMatrix` (`drawn_proj`)
      - `Latewarp.DepthInverted`: `0u / 1u`
      - `Latewarp.EvalFlags`: `0u`, `Latewarp.UsePremultiplyUIAlpha`: `0u`, `Latewarp.IsRenderedFrame`: `0u`, `Latewarp.FrameID`: `++frame_id_`
   9. **后处理**：执行 `EdgeFix`（边缘取新帧/旧帧/拉伸 + 空洞重投影修补 + 可选 `Background` 填充）-> 若 `Debug != 0` 执行 `Tint`（绿=Held，品红=HUD，橙=边缘，蓝=新帧补洞，青=旧帧补洞，黄=Background）。
   10. 将 `output_` 拷回 `in.backbuffer` 并恢复 `PRESENT` 状态，`Close` 后在 `queue` 上 `ExecuteCommandLists` 并 `Signal(fence_, ++fence_value_)`。
4. **安全护栏**：
   - `GuardedWarp` 使用 Windows SEH `__try / __except` 捕获 `nvngx_latewarp.dll` 或驱动内异常，一旦触发立即熔断（`g_faulted = true`，整局停用且不再对可能持锁的 `g_host` 调用 `Release`）。
   - `Record` 析构时维护最近 32 帧失败位图，若 `__popcnt(g_outcomes & 0xFFFFFFFFu) >= 6`，自动暂停扭曲 1000ms，避免扭曲与未扭曲帧交替出现剧烈抖动。

---

### 4.5 Raw Input 鼠标独立拦截（`frame_warp_input.hpp`）

`frame_warp_input.hpp` 本身**与 ReShade 无任何功能耦合**，移植后仅需替换其中的日志宏即可完全独立工作：

1. **延迟启动时机**：**严禁在 `DllMain` 中调用 `input::Start()`**（内部 `CreateThread` + `WaitForSingleObject` 会在 Loader Lock 下永久死锁）。遵循原设计，在 `g_constants_called == true` 之后的首次 `OnPresent` 通过 `std::call_once` 启动。
2. **专属高优先级消息线程**：创建 `THREAD_PRIORITY_HIGHEST` 线程，注册窗口类 `MFGUnlockFrameWarpMouse` 并创建 `HWND_MESSAGE` 隐藏消息窗口 `g_window`，进入 `GetMessageW` / `DispatchMessageW` 循环。
3. **`user32.dll` 三函数 Hook**：
   - `RegisterRawInputDevices`：拦截鼠标注册（`usUsagePage == 1 && usUsage == 2`，排除 `RIDEV_REMOVE`/`RIDEV_EXCLUDE`/`RIDEV_PAGEONLY`）。保留最多 4 个注册目标 `g_targets[4]`（解决 NVIDIA Overlay `nvspcap64.dll` 等定期重注册抢占游戏窗口的问题），将实际注册重定向到 `g_window` 并强制去除 `RIDEV_CAPTUREMOUSE`、加上 `RIDEV_INPUTSINK`。同时在 `Start()` 时主动用 `GetRegisteredRawInputDevices` 接管游戏已经完成的鼠标注册。
   - `WindowProc (WM_INPUT)`：调用真实 `GetRawInputData` 读取鼠标原始位移，结合 `GameInFront()`（前台窗口属当前进程）决定目标窗口集合；向 16384 槽环形缓冲区 `g_ring[kRing]` 写入原始包、累加位移 `sum_x`/`sum_y` 及 QPC 时间戳 `us`，更新 `g_arrived`（Release 语义）；使用伪造句柄 `LPARAM(0x4D46570000000000ull | n)` 向各注册目标窗口 `PostMessageW(WM_INPUT, ...)`。
   - `GetRawInputData`：检测到句柄高 24 位匹配 `0x4D4657` (`"MFW"`) 时，直接从 `g_ring[n % kRing]` 回填 `RAWINPUTHEADER` / `RAWMOUSE`（完整支持 `data == nullptr` 查大小与 `RID_HEADER` / `RID_INPUT`），并在首次 `RID_INPUT` 读取时原子推进 `g_took`（CAS 单调递增）及累加 `g_read_x`/`g_read_y`。非伪造句柄透传真实 API。
   - `GetRawInputBuffer`：若游戏使用缓冲批量读取（伪句柄无法进入系统队列），首次调用立即触发 `GiveBack()`，恢复游戏原始 `RegisterRawInputDevices` 注册并降级为 `Mode::kReadOnly`（停止扭曲但保证游戏鼠标输入 100% 正常）。

---

## 5. INI 参数清单与 `nvngx_latewarp.dll` 自动查找规范

### 5.1 配置文件路径与命名

- 配置文件默认位于 `dxgi.dll` 旁目录（游戏可执行文件同级目录），1:1 兼容 `MFGAdaUnlock.ini` 节与键名风格（建议主配置文件名如 `FrameWarp.ini` 或 `MFGAdaUnlock.ini`，可在设计阶段二选一；若同时兼容两者，优先读 `FrameWarp.ini`，不存在则回退读 `MFGAdaUnlock.ini`）。
- 使用 `GetPrivateProfileIntW` / `GetPrivateProfileStringW` 读取，全参数在初始化（`Locate()` / `Register()`）阶段一次性解析缓存到全局 `FrameWarpConfig`（因无内置 UI 面板，不需要每帧重复解析 INI）。

### 5.2 `[FrameWarp]` 完整参数清单（共 16 项，100% 沿用 `MFGAdaUnlock.ini`）

| 键名 | 类型 | 取值范围 / 合法值 | 原始代码默认值 | 原出处 | 功能说明 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `Enabled` | `int` (bool) | `0` / `1` | `0` *(注1)* | `advanced_settings.hpp` | 总开关。启动时读取；为 `0` 时不安装 Streamline / NGX / RawInput 钩子且不拦截 Present 扭曲。 |
| `MaxDegrees` | `int` | `1..30` | `10` | `advanced_settings.hpp` | 单帧最大允许扭曲角度（度）。超出时按比例截断以控制画面边缘拉伸宽度。 |
| `MaxLeadMs` | `int` | `0..200` | `20` | `advanced_settings.hpp` | 最大超前时间上限（毫秒，`0` 表示不限制，实际设为 `1e9 us`）。限制生成帧/高延迟场景下的扭曲幅度。 |
| `KeepHud` | `int` (bool) | `0` / `1` | `1` | `advanced_settings.hpp` | 保护 HUD 不随画面扭曲（利用游戏 `HUDLessColor` / `UIColorAndAlpha` 或自动差分提取 HUD 掩码）。 |
| `HoldNearCm` | `int` | `0..500` | `75` *(注2)* | `addon_framewarp.inl` | 近景防扭曲深度阈值（厘米，`0` 为关闭）。小于此距离的第一人称武器/手部写入 `NoWarpMask` 保持原位。 |
| `HoldGrowPx` | `int` | `0..64` | `2` | `advanced_settings.hpp` | 近景防扭曲掩码外扩像素半径（覆盖无深度的瞄具发光边缘或头发边缘）。 |
| `ThirdPersonHold` | `int` (bool) | `0` / `1` | `1` | `advanced_settings.hpp` | 第三人称自动防扭曲：检测到相机绕角色公转时，将防扭曲距离扩展至 `max(HoldNearCm, g_orbit * 1.3)` 固定角色本体。 |
| `HoldMoving` | `int` (bool) | `0` / `1` | `1` | `advanced_settings.hpp` | 跟随相机运动物体防扭曲：第三人称利用运动矢量对比 `clipToPrevClip`（带 0.15s 半衰期记忆）锁定角色；近景周边利用 5x5 颜色块匹配锁定无深度/无 MV 的全息瞄具发光。 |
| `ThirdPersonLeadMs` | `int` | `0..200` | `8` | `addon_framewarp.inl` | 第三人称模式下的专用最大超前时间（毫秒），缩小绕角色公转产生的边缘与光晕。 |
| `Holes` | `int` (bool) | `0` / `1` | `1` | `addon_framewarp.inl` | 启用 `EdgeFix` 中的新帧/旧帧深度一致性空洞修补（填补近景移动露出的背景空洞）；`0` 交给 NVIDIA 运行时自行填补。 |
| `GeneratedMouseOnly` | `int` (bool) | `0` / `1` | `1` | `addon_framewarp.inl` | 生成帧仅按自身插值相机叠加纯鼠标旋转扭曲，不向前追踪游戏更新相机位置（减少生成帧位移空洞）。 |
| `ViewModel` | `int` (bool) | `0` / `1` | `0` | `addon_framewarp.inl` | 武器分层模式（`kLayerShader`）：将近景武器像 HUD 一样剥离覆层并在底层场景修补背景，替代 `NoWarpMask`。 |
| `Background` | `int` (bool) | `0` / `1` | `0` | `addon_framewarp.inl` | 实验性历史背景缓冲（`kBackgroundShader`）：跨帧缓存被近景遮挡的背景颜色与深度供 `EdgeFix` 填充。 |
| `Debug` | `int` (bool) | `0` / `1` | `0` | `advanced_settings.hpp` | 调试着色开关（绿=Hold 掩码，品红=提取的 HUD，橙=边缘修补，蓝=新帧补洞，青=旧帧补洞，黄=Background）。 |
| `TraceCsv` | `int` (bool) | `0` / `1` | `0` | `addon_framewarp.inl` | 将每帧详细时序与扭曲结果写入同目录 `MFGUnlock-FrameWarp-trace.csv`（上限 100,000 行，每 1024 行刷新缓冲）。 |
| `RuntimePath` | `wstring` | 文件或目录路径 | `""` | `addon_framewarp.inl` | 手动指定 `nvngx_latewarp.dll` 的完整路径或其所在目录（空则走自动查找）。 |

> *注1*：代码中 `GetPrivateProfileIntW` 的默认回退值保持与原版一致（`0` 或在独立专用插件中可明确约定：无 INI 文件时建议由发行包自带一份默认 INI 写明 `Enabled=1`，或将代码回退值设为 `1` 并与总架构师确认；为保证 100% 行为可预期，建议在默认随包 INI 中明确写出全部 16 个键值)。
> *注2*：沿用原版 `Locate()` 逻辑：当 `HoldNearCm == 0` 且 `ViewModel == 1` 时，自动将 `HoldNearCm` 修正为 `60`（即 `0.60f` 米）。

### 5.3 新增 `[Logging]` 参数清单

| 键名 | 类型 | 取值范围 | 默认值 | 说明 |
| :--- | :--- | :--- | :--- | :--- |
| `Level` | `int` | `0..4` | `3` | 日志级别：`0=Off`, `1=Error`, `2=Warning`, `3=Info`, `4=Debug`。 |
| `File` | `wstring` | 文件名或路径 | `FrameWarp.log` | 日志输出文件（相对路径解析到 `dxgi.dll` 旁目录；空字符串则仅写 `OutputDebugStringA`）。 |
| `SummaryIntervalMs` | `int` | `1000..600000` | `10000` | `LogNow()` 周期汇总统计日志输出间隔（毫秒），默认与原版一致为 `10000`。 |

### 5.4 `nvngx_latewarp.dll` 自动查找顺序与安全校验

按以下严格优先级查找第一个存在的常规文件（`std::filesystem::is_regular_file`）：

1. **显式配置路径**：`[FrameWarp] RuntimePath`（若配置为目录，自动拼接 `nvngx_latewarp.dll`；若配置为文件路径则直接使用）—— 用户手动覆盖始终最高优先；
2. **游戏 Streamline 目录**（新增优先项）：
   - `<exe_dir>\Streamline\nvngx_latewarp.dll`
   - `<self_dir>\Streamline\nvngx_latewarp.dll`（当 `dxgi.dll` 不在 exe 同级时）
   - `<exe_dir>\Engine\Plugins\Runtime\Nvidia\StreamlineCore\Binaries\ThirdParty\Win64\nvngx_latewarp.dll`（Unreal 常见目录）
3. **旁目录**：
   - `<self_dir>\nvngx_latewarp.dll`（`dxgi.dll` 同级目录）
   - `<exe_dir>\nvngx_latewarp.dll`（游戏主程序同级目录）
4. **Steam 库 `THE FINALS` 兜底（沿用原逻辑）**：
   - 读取 `HKCU\Software\Valve\Steam\SteamPath` 及 `steamapps\libraryfolders.vdf`，依次检查 `<library>\steamapps\common\THE FINALS\Engine\Plugins\Runtime\Nvidia\StreamlineCore\Binaries\ThirdParty\Win64\nvngx_latewarp.dll`。

找到后必须执行原版双重保护：
1. 调用 `SignedByNvidia(path)` 验证有效 Authenticode 签名且证书显示名为 `L"NVIDIA Corporation"`（未通过则置 `State::kUnsigned` 拒绝加载）。
2. 调用 `OwnCopy()` 复制为 `%LOCALAPPDATA%\...\nvngx_latewarp_mfgunlock.dll` 并二次验签，使用 `LoadLibraryExW(..., LOAD_WITH_ALTERED_SEARCH_PATH)` 独立映射。

---

## 6. 着色器、伴生 Shim 与编译链接要求

### 6.1 HLSL 计算着色器盘点（全部 8 个，运行时 `D3DCompile`）

`frame_warp_runtime.hpp` 内置的 **全部 8 个 HLSL 着色器**均为 C++ 原始字符串字面量，在首次需要时于 `Host::MaskReady()` 中通过动态加载 `d3dcompiler_47.dll` 调用 `D3DCompile`（Profile `cs_5_0`，入口 `"main"`，标志 `D3DCOMPILE_OPTIMIZATION_LEVEL3`）实时编译，**不依赖 `fxc.exe` 构建期生成头文件**（可选保留 `tests/frame_warp_shader_tests.py` 作为 CI 离线语法验证）。

所有着色器共享同一个着色器可见 `CBV_SRV_UAV` 描述符堆：共 `kSlots = 8` 槽 × `kPerSlot = 52` 描述符 = **416 个描述符**。

| # | 源码常量名 | 编译标签名 | SRV / UAV / Sampler | Root Constants (32-bit) | 槽内起始偏移 | 功能摘要 |
| :-: | :--- | :--- | :--- | :-: | :-: | :--- |
| 1 | `kMaskShader` | `framewarp_hud_mask` | 2 SRV (`t0..t1`), 3 UAV (`u0..u2`) | 4 | `+20` (`kMaskAt`) | 对比后备缓冲与 HUD-less 提取 HUD 掩码（3x3 柔边 + 历史帧衰减 + 1/16 覆盖率原子计数） |
| 2 | `kComposeShader` | `framewarp_hud_compose` | 3 SRV (`t0..t2`), 1 UAV (`u0`) | 2 | `+4` | 将最新真实帧场景填补到生成帧 HUD 区域下方 |
| 3 | `kHoldShader` | `framewarp_hold` | 5 SRV (`t0..t1` @+8, `t2` @+15, `t3..t4` @+17), 3 UAV (`u0..u1` @+10, `u2` @+16) | 36 (`kHoldConstants`) | `+8` | 深度近景阈值 + `HoldGrowPx` 稀疏膨胀 + MV 相机运动抵消 + 0.15s 记忆衰减 + 5x5 颜色块匹配 |
| 4 | `kDebugShader` | `framewarp_debug` | 2 SRV (`t0..t1`), 1 UAV (`u0`) | 4 | `+12` | 调试覆色（Hold 绿 / HUD 品红） |
| 5 | `kEdgeShader` | `framewarp_edges` | 10 SRV (`t0..t9`), 1 UAV (`u0`), 1 Static Linear Clamp Sampler (`s0`) | 60 (`kEdgeConstants`) | `+34` (`kEdgeAt`) | 扭曲后边缘填补（新帧/旧帧/边缘拉伸）+ 深度迭代反投影空洞修补 + `Background` 填充 |
| 6 | `kBackgroundShader` | `framewarp_background` | 5 SRV (`t0..t4`), 2 UAV (`u0..u1`), 1 Static Linear Clamp Sampler (`s0`) | 24 | `+45` (`kBackgroundAt`) | 维护双缓冲无近景历史背景颜色与深度（经 `clipToPrevClip` 迭代重投影） |
| 7 | `kDepthShader` | `framewarp_depth24` | 1 SRV (`t0`), 1 UAV (`u0`) | 2 | `+25` | 将 24-bit 深度位图 `R32_UINT` (`& 0xFFFFFF / 16777215.0`) 转为 `R32_FLOAT` |
| 8 | `kLayerShader` | `framewarp_weapon_layer` | 5 SRV (`t0..t4`), 2 UAV (`u0..u1`), 1 Static Linear Clamp Sampler (`s0`) | 20 | `+27` | `ViewModel=1` 时将近景武器抽离至独立覆层并从新帧或八方向采样修补背景 |

> **D3D12 接口版本要求**：`HudMask()` 与 `Hold()` 使用 `ID3D12GraphicsCommandList2::WriteBufferImmediate` 在 GPU 端清零原子计数缓冲区（通过 `list_.As(&list2_)` 获取），需要系统具备 Windows 10 1809+ D3D12 运行时（`d3d12.h` 含 `ID3D12GraphicsCommandList2`）。

### 6.2 伴生 Shim DLL（`mfgunlock_nvngx.dll`）构建与嵌入要求

1. 源码：`tests/nr_shim.cpp`（编译输出名为 `mfgunlock_nvngx.dll`——**文件名必须包含 `"nvngx.dll"`**）。
2. **强制编译标志**：MSVC 必须传 `/Ob0`（禁止任何内联），配合源码中的 `__declspec(noinline)` 与 `volatile int result` 确保不被编译器优化为 `jmp` 尾调用，保证 `nvngx_latewarp.dll` 栈回溯看到的直接调用者地址位于 `mfgunlock_nvngx.dll` 内。
3. **资源嵌入**：参照 `src/addons/mfgunlock/xemfg/CMakeLists.txt` L209-215，生成 `.rc` 文件嵌入到主 `dxgi.dll` 中：
   ```rc
   MFGUNLOCK_NR_SHIM RCDATA "path/to/mfgunlock_nvngx.dll"
   ```
   运行时 `ExtractShim()` 自动将其解压到 `%LOCALAPPDATA%\MFGUnlock\DLSS5\<size>-<fnv1a64>\mfgunlock_nvngx.dll`（或新项目独立路径如 `%LOCALAPPDATA%\SM86FrameWarp\shim\<size>-<fnv1a64>\mfgunlock_nvngx.dll`）。

### 6.3 编译器、标准与链接库清单

| 项目 | 要求 / 说明 |
| :--- | :--- |
| **目标架构** | Windows x64 (`AMD64` / `x86_64`)，不支持 x86 |
| **C++ 标准** | **C++20**（MSVC `/std:c++20`，`CMAKE_CXX_STANDARD 20`） |
| **推荐编译选项** | `/utf-8`, `/EHsc`（含 SEH 的 `GuardedWarp` 文件若需混用 C++ 析构与 `__try`，将 `GuardedWarp` 放进不含局部 C++ 析构对象的纯函数，符合默认 `/EHsc`）, `/MT`（Release 静态 CRT，避免目标机缺 VCRUNTIME）, `/DNOMINMAX`, `/DUNICODE`, `/D_UNICODE` |
| **静态链接系统库** | `kernel32.lib`, `user32.lib`, `advapi32.lib`（`RegGetValueW` 读取 Steam 路径）, `version.lib`（`GetFileVersionInfoW` / `VerQueryValueW`）, `dxguid.lib`（若用到 DXGI/D3D12 IID 常量） |
| **第三方 Hook 库** | `detours.lib`（Microsoft Detours x64 静态库）或 MinHook 静态编译源码 |
| **严禁静态链接 / 必须运行时动态加载的 DLL** | - **`dxgi.dll`**：**绝对禁止静态链接 `dxgi.lib`**（本插件自身就是 `dxgi.dll`，静态链接会导致自递归加载）；通过 `GetSystemDirectoryW` + `LoadLibraryW` 加载真实系统 `dxgi.dll`。<br>- **`d3d12.dll`**：建议保持原版做法，运行时 `GetModuleHandleW(L"d3d12.dll")` + `GetProcAddress("D3D12SerializeRootSignature")`，不写入静态导入表（避免游戏在加载 `dxgi.dll` 探测适配器时过早触发 `d3d12.dll` 加载）。<br>- **`d3dcompiler_47.dll`**：运行时 `LoadLibraryW(L"d3dcompiler_47.dll")` + `GetProcAddress("D3DCompile")`，不链接 `d3dcompiler.lib`（缺失时仅降级关闭辅助 Shader，不阻断游戏启动）。<br>- **`wintrust.dll` / `crypt32.dll`**：沿用原版 `LoadLibraryExW(..., LOAD_LIBRARY_SEARCH_SYSTEM32)` 按需加载，保持极简导入表。 |
| **头文件依赖目录** | Windows 10/11 SDK（含 `d3d12.h`, `dxgi1_6.h`, `d3dcompiler.h`, `wintrust.h`, `softpub.h`, `wrl/client.h`）、Streamline 2.x SDK `include/`、NVIDIA NGX SDK `include/`、Detours `include/` |

---

## 7. 工程落地风险点与关键约束

1. **`DllMain` Loader Lock 红线**：
   - 在 `DLL_PROCESS_ATTACH` 中**只做**：保存 `g_self_module`、读取 INI 配置、加载系统 `dxgi.dll`（或延迟到首次导出函数调用时加载）、初始化日志路径。
   - **绝对禁止**在 `DllMain` 中调用 `input::Start()`（创建线程并等待）、安装 `DetourUpdateThread` 遍历线程（挂起其他线程可能死锁）、或调用 D3D12/DXGI API。
   - 推荐时机：在首次 `CreateDXGIFactory*` 调用时（已离开 Loader Lock）安装 `LoadLibraryW/ExW` 钩子并扫描已映射的 `sl.interposer.dll` 与 `_nvngx.dll`，注册 Streamline/NGX 钩子；在首次 `slSetConstants` 后的 `OnPresent` 启动 `input::Start()`。
2. **与 `sl.interposer.dll` 及其他代理 DLL（如 `dlssg_sm86` / `version.dll`）的共存顺序**：
   - 我们的 `dxgi.dll` 仅 Hook 系统 `dxgi.dll` 工厂与交换链的底层 vtable，确保位于 `sl.interposer.dll` 之下，从而能够同时观测到真实帧与所有 DLSS-G 生成帧。
   - 在 `HookedCreateFeature` / `HookedCoreEvaluate` 上保留 `Rehookable`（多层代际防环）与 1 秒周期巡检，避免其他同样 Hook `_nvngx.dll` 的组件（例如 `dlssg_sm86` 或其他 Mod）移除我们的回调或形成无限递归。
3. **资源生命周期与 `ResizeBuffers` 零泄漏**：
   - `OnPresent` 中通过 `IDXGISwapChain3::GetBuffer(index, IID_PPV_ARGS(&bb))` 取得的 `ComPtr<ID3D12Resource>` 必须在 `OnPresent` 返回前释放，**绝不可长期缓存**，否则游戏调用 `ResizeBuffers` 时必然返回 `DXGI_ERROR_INVALID_CALL`。
   - `ResizeBuffers` / `ResizeBuffers1` 调用系统实现**之前**必须同步执行 `g_host.Release(queue)` 等待内部命令列表 GPU 执行完毕，确保没有任何在途指令仍引用旧后备缓冲区。
4. **反作弊声明**：
   - 本插件会拦截并改写每一帧后备缓冲区、Hook `user32.dll` Raw Input 与加载外部签名 `nvngx_latewarp.dll`，**仅适用于单机游戏，严禁用于带内核级反作弊的在线联机游戏**。
