# FrameWarp-WWM (Standalone Reflex 2 Frame Warp for 《燕云十六声》)

> [!CAUTION]
> **高风险警示（使用前必读）**
>
> 《燕云十六声》（Where Winds Meet / `yysls.exe`）是一款**联网游戏**。本插件通过本地未签名的 `dxgi.dll` 代理注入游戏进程，运行期间会对 **DXGI / D3D12 渲染管线、Streamline、`_nvngx.dll` 以及 `user32.dll` 鼠标原始输入（Raw Input）** 进行 Hook，并在本地释放隔离调用模块。
>
> * **反作弊与账号风险**：任何第三方 DLL 注入和输入层 Hook 在联网游戏中都存在被反作弊系统检测、拦截、强制退出甚至**账号处罚/封禁**的潜在风险（即使当前版本未触发，也无法保证游戏或反作弊更新后依然安全）。
> * **稳定性风险**：游戏大版本更新、显卡驱动升级或 Streamline 版本变动均可能导致插件失效、画面异常或闪退。
> * 本项目仅供个人技术学习与图形渲染研究，**请勿盲目在珍贵主号上使用**；一旦下载、编译或使用本插件，即视为你已充分知晓并自行承担一切可能产生的风险与后果。

> [!IMPORTANT]
> **核心来源声明与诚挚致谢**
>
> 本项目并非从零发明，而是以 **[mavismmg/MFGAdaUnlock-RenoDx](https://github.com/mavismmg/MFGAdaUnlock-RenoDx)（MIT License）** 的 Frame Warp 模块为核心移植剥离而来。
>
> **核心算法、相机与鼠标自动学习机制、第三人称角色防扭曲、前后帧空洞修补、全部 8 个 HLSL 计算着色器、`nvngx_latewarp.dll` 隔离运行时宿主与伴生 Shim 架构，以及全部 16 项 `[FrameWarp]` 参数体系，均源自 `MFGAdaUnlock-RenoDx` 作者的卓越设计与开创性工作**（其中的鼠标-相机标定算法源自 **[chasmlol/reflex2-framewarp-reshade](https://github.com/chasmlol/reflex2-framewarp-reshade)**，同样基于 MIT License）。
>
> 本仓库仅在此基础上完成 **ReShade / ImGui 依赖彻底剥离、独立 `dxgi.dll` 透明代理封装、与 `dlssg_for_sm86`（XeSS-FG 4X）的正交共存适配、以及面向《燕云十六声》的专项稳定性加固与调优**。由衷感谢上游开源作者的无私贡献与 MIT 开源精神

---

## 项目简介

面向 **《燕云十六声》（Where Winds Meet / `yysls.exe`）** 构建与调优的独立 **NVIDIA Reflex 2 Frame Warp（`nvngx_latewarp.dll`）** 降延迟插件（Windows x64 / DirectX 12）。

本项目主要解决《燕云十六声》在高帧率场景下，使用外部 **XeSS-FG 4X（如 [sdli1995/dlssg_for_sm86](https://github.com/sdli1995/dlssg_for_sm86) 的 `version.dll` 性能加速档）** 时既想保留极限帧率与流畅度、又希望显著压低多帧生成操作延迟的需求：
* **零 ReShade 依赖、无内置调参面板、纯 INI 配置**（仅 `dxgi.dll` + `FrameWarp.ini` 两个文件）。
* **直接调用游戏目录自带的官方签名 `Streamline\nvngx_latewarp.dll`**（不分发任何 NVIDIA 闭源二进制，并自动校验 `NVIDIA Corporation` 数字签名与独立隔离加载）。
* **与 `dlssg_for_sm86`（`version.dll` + XeSS-FG 4X）正交共存**：只读观察 Streamline 相机/深度/运动矢量与 NGX 帧生成评估，不修改任何帧生成参数、不触发 `foreign_fg_mod`，实机测试中 4X 生成帧匹配率达 **100%**。
* **完整沿用 `MFGAdaUnlock-RenoDx` 的 `[FrameWarp]` 核心参数体系**，并针对《燕云十六声》新增 `AutoHudMask` 解耦开关、第三人称镜头/边缘/空洞修补、外部 Overlay（RTSS / Steam / NVIDIA App）串联、GPU 等待超时防 TDR 及安全退出等专项加固。

---

## 版本更新记录

### v1.1.2（双模型交叉审查深度稳定性与工程加固）
* **消除 Hook 与输入层潜在锁序反转**：将 `fw_hook.hpp` 事务结果日志移至释放 `ProcessHeapGuard` 进程堆锁之后；将 `frame_warp_input.hpp` 的 `GetClassNameA` / `GetModuleHandleExW` / 日志输出全部移至释放 `g_registration` 锁之后，显著降低并发死锁与 Loader Lock 风险。
* **D3D12 能力自检与显存保留监控**：新增 `D3D12_FEATURE_D3D12_OPTIONS3`（`WriteBufferImmediate`）与 `D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD` 能力检查；修复 `AutoHudMask=1` 时部分 HUD 纹理分配失败未自动调用 `MaskFail()` 降级的问题；为长期保留的旧副本新增字节估算与每 128 MiB 限频告警。
* **日志实时共享只读与统计加固**：`FrameWarp.log` 改为 `_SH_DENYWR` 共享模式，支持**游戏运行期间直接只读查看实时日志**；新增异步日志队列丢弃计数，并将区间统计全面切换为原子 `exchange(0)`。
* **全链路默认值与构建审计统一**：统一 C++ 缺失 INI 回退默认 `ThirdPersonLeadMs=9`、收紧 `Hold` / `MotionVectors` 拷贝可达条件；`build.ps1` 将完整 PE 导出（20/20）/ 静态导入白名单 / 0 序号导入 / 敏感词审计前置到覆盖 `dist\` 之前，审计不通过绝不污染成品目录。

### v1.1.1（《燕云十六声》专项画质、显存与流畅度优化）
* **解耦共享计算管线与 HUD 自动检测，新增 `AutoHudMask=0`**：彻底修复《燕云十六声》因 `backbuffer` 与 `hudless` 全屏后处理差异触发 HUD 自动检测（超过 50% 像素不同）关闭时，连带把主角防扭曲（`Hold`）、前后帧深度补洞（`Holes`）与屏幕边缘修补（`EdgeFix`）一并停用的问题；默认关闭不适用于燕云的自动 HUD 差分掩码（`AutoHudMask=0`），同时保留原生 `UIColorAndAlpha` 兼容。
* **菜单 / 地图 / 过场零惩罚恢复**：打开菜单、地图或过场动画期间引擎暂停提交 3D 相机矩阵时，不再计入 32 帧失败滑窗触发 1 秒故障暂停，切回战斗画面后立即 0 ms 恢复 Frame Warp。
* **按需构建 PSO 与 2K 中间纹理，显著省显存**：根据 `FrameWarp.ini` 开关仅创建启用的 Compute PSO 与全分辨率中间纹理，默认跳过 `hud_mask` / `debug` / `background` / `weapon_layer` 及其 2K 纹理分配，在 2560×1440 分辨率下为 8GB 显存显卡（如 RTX 4060 Laptop）节省 100 MB+ 显存并缩短预热时间。
* **鼠标 Raw Input 注册日志去重**：按 `(状态, 目标窗口, flags)` 精确去重，反复切出/收回鼠标不再重复输出 `INFO` 日志，并在默认日志级别下跳过重复路径中的冗余 Win32 查询。

### v1.1.0（彻底消除进游戏 1~3 秒冻结卡顿）
* **离线 `fxc.exe` 预编译全部 8 个 HLSL 计算着色器**：将原先在渲染主线程中同步执行、耗时约 **2.5~2.9 秒**的 `D3DCompile` 全部移至构建期离线编译为静态 DXBC 字节码，彻底移除运行时 `d3dcompiler_47.dll` 依赖。
* **全异步后台预热引擎**：首次有效 Present（大厅/读条期间）即以 `< 0.1 ms` 派发低优先级后台预热线程，并行完成 `nvngx_latewarp.dll` 查找与双次签名校验、伴生 Shim 校验释放、`FwShim_Init` 初始化及全部 8 个 Compute PSO 预建；预热完成前渲染主线程 0 等待透传且不中断相机/鼠标学习，切分辨率（Resize）自动复用已预热的设备与 PSO。
* **异步鼠标 Raw Input 启动与有界异步日志**：消除 `input::Start()` 潜在的最长 2 秒同步线程等待与热路径日志刷盘阻塞；同时修复 `DXGI: skipping slot` 重复刷屏、`Step` 逐步骤刷屏，以及首启未获首张 HUD 时误计入 32 帧失败位图触发 1 秒暂停的问题。

### v1.0.0
* 首发版本：零 ReShade、无调参面板、纯 INI 配置的独立 Reflex 2 Frame Warp（`dxgi.dll`），与 `dlssg_for_sm86` XeSS-FG 4X 实现 100% 生成帧匹配与零冲突共存。

---

## 实机测试数据（《燕云十六声》）

测试环境：`RTX 4060 Laptop` / `2560×1440` / `Win11 26300` / `dlssg_for_sm86 v0.4.3-bugfix2`（`Engine=XeSS`, `MaxGeneratedFrames=3` 即 4X, `Mode=Performance`, `FlowResolution=Coarse`）+ 本插件（`ThirdPersonLeadMs=10` 实测数据）：

| 实测指标 | 结果 |
| :--- | :--- |
| 进游戏首次预热派发（渲染线程） | **`0.029 ms`**（v1.0.0 同步编译冻结约 `2,750 ms` → 降幅 **99.7%+**） |
| 首次 Warp 提交总耗时 | **`6.35 ms`**（后台全异步预热 8 个离线 DXBC 着色器） |
| 4X 生成帧识别匹配率 | **100.0%**（如 10 秒区间 4036 帧含 3027 生成帧，`evaluations matched 3027`） |
| 相机矩阵校验精度 | `60/30` 满分，平均重投影误差 `0.1 ~ 0.6 px` |
| 原始视角延迟（相机采样 → 上屏） | 平均 **`16.5 ~ 19.5 ms`**（高负载段 `23 ~ 34 ms`） |
| 开启后实际有效视角延迟（`ThirdPersonLeadMs=10`） | 平均 **`8.0 ms`**（流畅段低至 **`6.1 ms`**，总视角延迟降低约 **51.5%**） |
| 稳定性与冲突 | `FrameWarp.log` **0 ERROR**、`busy 0`、`copies failed 0`，`dlssg_sm86.log` 无冲突告警 |

---

## 快速安装（《燕云十六声》）

1. 将编译或 Releases 下载的 `dxgi.dll` 与 `FrameWarp.ini` 复制到《燕云十六声》可执行文件同目录：
   * `...\Engine\Binaries\Win64rh\`
   * `...\Engine\Binaries\Win64r\`（若也会从此目录启动）
2. 确保游戏目录内存在官方自带的 `Streamline\nvngx_latewarp.dll`（本插件默认优先自动加载该路径）。
3. 正常启动游戏，进入场景后转动几秒鼠标完成相机与灵敏度自动学习，随后 Frame Warp 自动生效。
4. 运行日志输出在同目录的 `FrameWarp.log`；卸载只需关闭游戏后删除 `dxgi.dll` 与 `FrameWarp.ini`（不影响原游戏文件及 `version.dll`）。

---

## 配置说明（`FrameWarp.ini`）

修改配置后重启游戏生效（默认配置已针对《燕云十六声》第三人称优化）：

```ini
[FrameWarp]
Enabled=1
MaxDegrees=10
MaxLeadMs=20
KeepHud=1
AutoHudMask=0
HoldNearCm=75
HoldGrowPx=2
ThirdPersonHold=1
HoldMoving=1
ThirdPersonLeadMs=9
Holes=1
GeneratedMouseOnly=1
ViewModel=0
Background=0
Debug=0
TraceCsv=0
RuntimePath=

[Logging]
Level=3
File=FrameWarp.log
SummaryIntervalMs=10000
```

### 各参数详细作用与调优指南

#### 1. 核心延迟与视角扭转幅度控制

| 参数 | 范围 / 默认值 | 详细作用与调整效果 |
| :--- | :--- | :--- |
| **`Enabled`** | `0` / `1`（默认 `1`） | 总开关。设为 `0` 时插件退化为纯透明 `dxgi.dll` 转发，不安装 Streamline/NGX/鼠标钩子，零额外开销，可用于不删文件快速开关对比。 |
| **`ThirdPersonLeadMs`** | `0..200`（默认 `9`） | **《燕云十六声》最核心的手感调优参数**。控制第三人称镜头下 Frame Warp 每帧最多允许“追回”多少毫秒的延迟上限。<br>• **调高（如 `9` → `10` / `12`）**：进一步降低转向延迟、镜头更跟手；但旋转角度变大，偶尔可能在镜头平滑切换时引入极轻微抖动，或出现主角边缘轻微光晕与屏幕边缘拉伸条变宽。<br>• **调低（如 `9` → `6` / `8`）**：画面最干净、零边缘瑕疵，同时延迟追回量相应减少。建议范围 **`8 ~ 10`**。 |
| **`MaxLeadMs`** | `0..200`（默认 `20`） | 通用/第一人称模式下的最大超前追回上限（毫秒，`0` 表示不限制）。在《燕云十六声》识别出第三人称后，实际生效上限由 `ThirdPersonLeadMs` 接管（取两者较小值）。 |
| **`MaxDegrees`** | `1..30`（默认 `10`） | 单帧允许扭转的最大角度上限（度）。超过此角度会按比例截断。<br>• 平时小幅转镜仅需 `0.1° ~ 0.6°` 远碰不到上限；若**极速大甩鼠标**时觉得屏幕左右边缘黑边/拉伸条过于明显，可适当降到 **`5 ~ 6`**。 |
| **`GeneratedMouseOnly`** | `0` / `1`（默认 `1`） | **多帧生成（4X）强烈建议保持 `1`**。开启后，生成的插值帧仅基于自身插值相机叠加“纯鼠标旋转”，不额外叠加上一帧到下一帧的角色位移/镜头平移，能大幅减少主角身后的背景空洞与撕裂；设为 `0` 会激进追踪更新相机位置，容易导致第三人称重影加重。 |

#### 2. 主角轮廓保护、HUD 与空洞修补（画质稳定性）

| 参数 | 范围 / 默认值 | 详细作用与调整效果 |
| :--- | :--- | :--- |
| **`KeepHud`** | `0` / `1`（默认 `1`） | **务必保持 `1`**。不仅用于在游戏提供独立 UI 层时固定 HUD，更是 `HoldMoving` 利用燕云的 `hudless`（无 HUD 纯 3D 层）进行前景颜色边缘识别的前提条件；关闭会导致角色发丝/特效保护能力下降。 |
| **`AutoHudMask`** | `0` / `1`（默认 `0`） | **《燕云十六声》强烈建议保持 `0`**。当游戏未提供独立 `UIColorAndAlpha` 层时，开启此项会通过对比 `backbuffer` 与 `hudless` 像素差异自动提取 HUD；由于《燕云十六声》两路存在全屏后处理差异（62%~88% 像素不同），自动提取会失效并徒增 2K 纹理显存占用。保持 `0` 即可在零额外显存开销下完整保留 `Hold` / `Holes` / `EdgeFix` 与原生 UI 层支持。 |
| **`ThirdPersonHold`** | `0` / `1`（默认 `1`） | **《燕云十六声》必开**。自动识别镜头绕主角公转的距离，将主角本体写入 `NoWarpMask` 固定原位，防止转镜头时主角整个人被扭曲变形或与背景撕裂。 |
| **`HoldMoving`** | `0` / `1`（默认 `1`） | **《燕云十六声》必开**。结合游戏的运动矢量（Motion Vectors）与 `hudless` 颜色块匹配，识别并保护跟随相机移动、但缺乏深度信息的细节（如武侠角色飘逸的头发丝、武器流光、衣袂边缘），避免它们在转镜头时“掉队”撕裂。 |
| **`HoldGrowPx`** | `0..64`（默认 `2`） | 在被保护的主角/近景轮廓外额外向外扩展的保护像素宽度。<br>• **调高（如 `3 ~ 4`）**：若甩镜头时发现人物头发丝、武器发光边缘仍有轻微断裂，可稍微调大以包住边缘；<br>• **调低（如 `1`）**：若觉得人物四周紧贴着的一小圈背景跟着人物“发粘/发糊”，可调小到 `1`（设为 `0` 则不外扩）。 |
| **`HoldNearCm`** | `0..500`（默认 `75`） | 近景防扭曲深度阈值（厘米，`0` 为关闭）。将距离相机小于该距离的极近物体固定原位，主要服务于第一人称武器或贴脸前景；在第三人称下会与 `ThirdPersonHold` 协同取较大保护范围，保持默认 `75` 即可。 |
| **`Holes`** | `0` / `1`（默认 `1`） | **强烈建议保持 `1`**。第三人称绕主角转镜时，主角身体遮挡后方露出的缝隙会产生“空洞”；设为 `1` 时利用前后真实帧的深度一致性精准填补空洞，设为 `0` 则完全交给 NVIDIA 运行时做模糊拉伸填充（光晕会明显加重）。 |
| **`ViewModel`** | `0` / `1`（默认 `0`） | 第一人称武器独立分层覆层模式。在《燕云十六声》这类第三人称游戏中**请保持 `0`**。 |
| **`Background`** | `0` / `1`（默认 `0`） | 实验性历史背景缓存（跨帧保留被近景遮挡的背景以减少光晕）。在部分复杂场景下可能误将历史背景涂覆到人物边缘上，**日常建议保持 `0`**。 |

#### 3. 路径、调试与日志控制

| 参数 | 范围 / 默认值 | 详细作用与调整效果 |
| :--- | :--- | :--- |
| **`RuntimePath`** | 路径字符串（默认留空） | 手动指定 `nvngx_latewarp.dll` 的完整文件路径或所在目录。**留空即可**，插件会按优先级自动命中游戏自带的 `Streamline\nvngx_latewarp.dll` 并校验 `NVIDIA Corporation` 签名。 |
| **`Debug`** | `0` / `1`（默认 `0`） | 调试掩码着色开关（仅用于直观排障，日常游玩务必设 `0`）：**绿色**=被固定的主角/近景轮廓，**蓝色/青色**=前后帧补洞区域，**橙色**=屏幕边缘修补条，**品红**=识别到的 HUD，**黄色**=历史背景填充。 |
| **`TraceCsv`** | `0` / `1`（默认 `0`） | 设为 `1` 时将每帧的精确时间戳、相机角差、追回毫秒数写入 `FrameWarp-trace.csv`（最多 10 万行），用于离线性能分析；日常游玩保持 `0`。 |
| **`[Logging] Level`** | `0..4`（默认 `3`） | 日志详细度：`0=关闭`、`1=仅错误`、`2=警告`、`3=常规信息（含汇总统计）`、`4=详细调试`。稳定使用后若不需要看汇总统计，可改为 `1` 减少磁盘写入。 |
| **`[Logging] File`** | 文件名（默认 `FrameWarp.log`） | 日志输出文件名（默认保存在 `dxgi.dll` 同目录）。 |
| **`[Logging] SummaryIntervalMs`** | `1000..600000`（默认 `10000`） | 每隔多少毫秒在日志中输出一次帧率、匹配率与延迟追回汇总（默认 10 秒一次）。 |

---

## 从源码构建（维护与二次开发）

### 环境要求
* Windows 10/11 x64
* Visual Studio 2022（或 Build Tools）安装 **“使用 C++ 的桌面开发”**（含 MSVC x64、`ml64`、Windows 10/11 SDK 与 CMake）

### 一键构建
在项目根目录打开 PowerShell（`pwsh`）执行：

```powershell
.\build.ps1
```

脚本会自动完成：
1. 编译 `detours_static`（Microsoft Detours）与 `fw_nvngx.dll`（`/Ob0` 伴生防尾调 Shim，并作为 `RCDATA` 嵌入主 DLL）；
2. 汇编 `src/dxgi_thunks.asm`（含 Win64 `PROC FRAME` 展开元数据）并链接主产物 `dxgi.dll`（隔离导入库，零 `dxgi.lib` / `d3d12.lib` 静态依赖）；
3. 运行 `ctest`（`fw_unit_tests`）；
4. 输出成品至 `dist\dxgi.dll` 与 `dist\FrameWarp.ini`。

---

## 项目结构

* `src/dllmain.cpp` — 极简 Loader-Lock 安全入口
* `src/dxgi.def` / `src/dxgi_thunks.asm` / `src/dxgi_proxy.*` — System32 `dxgi.dll` 20/20 透明导出转发层
* `src/dxgi_hooks.*` — 原生 DXGI 工厂与 SwapChain vtable Detours（含主链筛选、Overlay 串联、ResizeBuffers 排空）
* `src/streamline_ngx_hooks.*` — Streamline 与 `_nvngx.dll` 只读观察及四代无锁防重入钩子
* `src/frame_warp_math.hpp` / `frame_warp_input.hpp` / `frame_warp_runtime.hpp` / `frame_warp_core.cpp` / `fw_lifecycle.hpp` — Frame Warp 核心数学、异步 Raw Input 截获、全异步 D3D12 运行时宿主与生命周期协调器
* `src/shaders/*.hlsl` — 8 个构建期由 `fxc.exe` 离线预编译的 HLSL Compute Shader（零运行时编译开销）
* `src/fw_shim.cpp` / `src/latewarp_utils.hpp` — 签名校验与逐字节完整性校验的伴生 Shim
* `src/fw_config.*` / `src/fw_log.*` / `src/fw_hook.hpp` — INI 解析、日志器与线程安全 Detours 事务封装
* `docs/` — 架构移植规范与共存工程设计文档

---

## 致谢与许可

本项目以 **MIT License** 开源（详见 [LICENSE](LICENSE) 与 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)）。再次向以下开源项目与作者致以最诚挚的感谢：

* **[mavismmg/MFGAdaUnlock-RenoDx](https://github.com/mavismmg/MFGAdaUnlock-RenoDx)**（MIT License）— 本项目 Frame Warp 核心引擎、HLSL 着色器、隔离运行时架构与参数体系的直接来源，感谢作者高质量的工程设计与开源共享。
* **[chasmlol/reflex2-framewarp-reshade](https://github.com/chasmlol/reflex2-framewarp-reshade)**（MIT License）— 鼠标-相机灵敏度与输入滞后自动标定方法来源。
* **[sdli1995/dlssg_for_sm86](https://github.com/sdli1995/dlssg_for_sm86)** — 提供高性能 XeSS-FG 4X 加速方案与详尽架构文档，使本作得以与之实现高效互补共存。
* **[Microsoft Detours](https://github.com/microsoft/Detours)**（MIT License）与 **NVIDIA Streamline / DLSS SDK** 公共头文件。

本项目与 NVIDIA、网易或《燕云十六声》官方无任何关联。
