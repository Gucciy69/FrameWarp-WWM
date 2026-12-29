# FrameWarp-WWM (Standalone Reflex 2 Frame Warp for 《燕云十六声》)

面向 **《燕云十六声》（Where Winds Meet / `yysls.exe`）** 打造与调优的独立 **NVIDIA Reflex 2 Frame Warp（`nvngx_latewarp.dll`）** 降延迟插件（Windows x64 / DirectX 12）。

本项目最初旨在解决《燕云十六声》在多人团本与高帧率场景下，使用外部 **XeSS-FG 4X（如 `dlssg_for_sm86` 的 `version.dll` 性能加速档）** 时既想保留极限帧率与流畅度、又希望显著压低多帧生成操作延迟的需求：
* **零 ReShade 依赖、无内置调参面板、纯 INI 配置**（仅 `dxgi.dll` + `FrameWarp.ini` 两个文件）。
* **直接调用游戏目录自带的官方签名 `Streamline\nvngx_latewarp.dll`**（不分发任何 NVIDIA 闭源二进制，并自动校验 `NVIDIA Corporation` 数字签名与独立隔离加载）。
* **与 `dlssg_for_sm86`（`version.dll` + XeSS-FG 4X）正交共存**：只读观察 Streamline 相机/深度/运动矢量与 NGX 帧生成评估，不修改任何帧生成参数、不触发 `foreign_fg_mod`，实机测试中 4X 生成帧匹配率达 **100%**。
* **完整沿用 `MFGAdaUnlock-RenoDx`（MIT）的 `[FrameWarp]` 16 项参数体系**，并针对第三人称镜头、边缘/空洞修补、外部 Overlay（RTSS / Steam / NVIDIA App）串联、GPU 等待超时防 TDR 及安全退出做了深度加固。

---

## 实机测试数据（《燕云十六声》）

测试环境：`RTX 4060 Laptop` / `2560×1440` / `Win11 26300` / `dlssg_for_sm86 v0.4.3-bugfix2`（`Engine=XeSS`, `MaxGeneratedFrames=3` 即 4X, `Mode=Performance`, `FlowResolution=Coarse`）+ 本插件（`ThirdPersonLeadMs=8` 默认基准）：

| 实测指标（13,102 帧加权统计） | 结果 |
| :--- | :--- |
| 4X 生成帧识别匹配率 | **100.0%**（如 10 秒区间 4036 帧含 3027 生成帧，`evaluations matched 3027`） |
| 相机矩阵校验精度 | `60/30` 满分，平均重投影误差 `0.1 ~ 0.6 px` |
| 原始视角延迟（相机采样 → 上屏） | 平均 **`19.5 ms`**（高负载段 `23 ~ 34 ms`） |
| Frame Warp 实际追回延迟 | 平均 **`-7.5 ms`**（高负载段顶格 **`-8.0 ms`**） |
| 开启后实际有效视角延迟 | **`12.0 ms`**（流畅段低至 **`8.8 ms`**，总视角延迟降低约 **38.5%**） |
| 稳定性与冲突 | `FrameWarp.log` **0 ERROR**、`busy 0`、`copies failed 0`，`dlssg_sm86.log` 无冲突告警 |

---

## 快速安装（《燕云十六声》）

1. 将编译或发布的 `dxgi.dll` 与 `FrameWarp.ini` 复制到《燕云十六声》可执行文件同目录：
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
MaxDegrees=10          ; 单帧最大允许扭转角度 (1..30)
MaxLeadMs=20           ; 第一人称/通用最大超前时间 (0..200 ms, 0=不限)
KeepHud=1              ; 保护 HUD 并启用基于 hudless 的近景边缘颜色识别
HoldNearCm=75          ; 近景防扭曲距离阈值 (0..500 cm)
HoldGrowPx=2           ; 主角/近景轮廓外扩保护像素 (0..64 px)
ThirdPersonHold=1      ; 第三人称自动锁定主角，减少转镜重影
HoldMoving=1           ; 结合运动矢量与颜色块保护跟随相机移动的前景/发丝
ThirdPersonLeadMs=10   ; 第三人称最大追回延迟 (0..200 ms; 8=最稳, 10~12=更跟手)
Holes=1                ; 利用前后真实帧深度填补主角身后空洞
GeneratedMouseOnly=1   ; 生成帧仅按鼠标纯旋转扭曲，避免位移撕裂
ViewModel=0            ; 武器分层模式（第三人称保持 0）
Background=0           ; 历史背景缓存（实验项，保持 0）
Debug=0                ; 调试着色 (1=显示绿/蓝/橙/品红掩码)
TraceCsv=0             ; 逐帧时序 CSV 记录（排障用）
RuntimePath=           ; 留空自动查找 Streamline\nvngx_latewarp.dll

[Logging]
Level=3                ; 0=关, 1=Error, 2=Warn, 3=Info, 4=Debug
File=FrameWarp.log
SummaryIntervalMs=10000
```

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
* `src/frame_warp_math.hpp` / `frame_warp_input.hpp` / `frame_warp_runtime.hpp` / `frame_warp_core.cpp` — Frame Warp 核心数学、Raw Input 截获、D3D12 运行时宿主与 8 个内联 HLSL Compute Shader
* `src/fw_shim.cpp` / `src/latewarp_utils.hpp` — 签名校验与逐字节完整性校验的伴生 Shim
* `src/fw_config.*` / `src/fw_log.*` / `src/fw_hook.hpp` — INI 解析、日志器与线程安全 Detours 事务封装
* `docs/` — 架构移植规范与共存工程设计文档

---

## 致谢与许可

本项目以 **MIT License** 开源（详见 [LICENSE](LICENSE) 与 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)）。
* 核心 Frame Warp 算法、HLSL 着色器与运行时宿主移植自 [mavismmg/MFGAdaUnlock-RenoDx](https://github.com/mavismmg/MFGAdaUnlock-RenoDx)（MIT）及 [chasmlol/reflex2-framewarp-reshade](https://github.com/chasmlol/reflex2-framewarp-reshade)（MIT）。
* 本项目与 NVIDIA、网易或《燕云十六声》官方无任何关联。

> **免责声明**：本工具通过本地 `dxgi.dll` 代理与图形/输入钩子运行，仅供技术研究与学习交流；在联网游戏中使用第三方 DLL 存在被反作弊检测或随游戏更新失效的风险，请自行评估并承担相应责任。
