# sm86_framewarp 与 dlssg_for_sm86 共存规范

2026-12-30 · 目标进程 `yysls.exe` x64 · D3D12 · RTX 4060 Laptop · 2560×1440 · 无 ReShade、无面板、独立 INI

**工程结论。** 可以先交付透明转发与只读遥测。当前证据不足以承诺“零冲突且 4X 每个输出都精确 Warp”。有三个独立的放行条件：收到真正逐输出的原生 Present，知道这张图的源相机与子帧，拥有可独立安全使用的 Latewarp 运行时和已同步输入。任一不成立就原样呈现。仅凭 DLL 在场、INI 倍率、PCL 标记、连续四次 Present 或画面流畅，均不能宣告通过。

| 问题 | 现有证据可做到 | 发布前必须补齐 |
|---|---|---|
| 共存 | 划分入口所有权，排除已知冲突，检查日志 | 闭源扫描器无完整公开规则，须按具体二进制做 A/B |
| DXGI | 同名导出、按名解析、定位原生链及实际队列 | 证明代理参与主链创建，原生边界逐输出可见 |
| SL | 只读收集主视口相机、标签和宿主事件 | 证明实际调用覆盖率、接口版本、线程和生命周期 |
| 4X | 正常组可建模为 G1、G2、G3、R | 精确模式要求输出级关联，单靠公开 SL 事件只能预测 |
| HUD / Depth / MV | 按标签记录、按合法录制点快照 | 本机没有逐帧标签跟踪，生成图无 HUD 层尤其不能假设 |
| 重置 | 分代、停止提交、按 fence 退休 | 在授权测试环境验证切屏、延迟提交、设备丢失与退出 |

## 0. 取证范围与实机基线

本次只读检查文件、PE、签名、既有日志和源代码，未启动游戏、注入、改配置、录 GPU 帧或实测驱动稳定性。分辨率、GPU、管理员运行及切图行为来自需求。以下行号以本地 `dlssg_sm86_framewarp` 提交 `cb1d610`（记为 S）和 `tmp/MFGAdaUnlock-RenoDx` 提交 `069406c` 的 `src/addons/mfgunlock/`（记为 M）为准。版本不同须重新验收。

游戏根目录 `D:\yysls\yysls_fast\Engine\Binaries\Win64rh\`。实际 `Streamline\` 共 **20 个 DLL**，按 Windows 文件版本归类如下。

| 版本 | 数量 | 文件名 |
|---|---:|---|
| 2.14.16.0 | 13 | `sl.common.dll`、`sl.deepdvc.dll`、`sl.directsr.dll`、`sl.dlss.dll`、`sl.dlss_d.dll`、`sl.dlss_g.dll`、`sl.dlss_nr.dll`、`sl.interposer.dll`、`sl.latewarp.dll`、`sl.nis.dll`、`sl.nvperf.dll`、`sl.pcl.dll`、`sl.reflex.dll` |
| 310.9.16.0 | 6 | `nvngx_deepdvc.dll`、`nvngx_dlss.dll`、`nvngx_dlssd.dll`、`nvngx_dlssg.dll`、`nvngx_dlssnr.dll`、`nvngx_latewarp.dll` |
| 未提供 FileVersion | 1 | `NvLowLatencyVk.dll` |

实测 `sl.interposer`、`sl.dlss_g`、`sl.latewarp`、`nvngx_latewarp` 四个 DLL 的 Authenticode 均为 Valid，签名人为 NVIDIA Corporation。**有两层 Latewarp**。前者 SL 插件文件 412288 字节，后者 NGX snippet 870000 字节。签名和在场均不能证明已加载、功能已启用或可重复初始化。

| 本机文件 | SHA-256 |
|---|---|
| `version.dll` | `898190fe1521027cd6b3a2a881a2558a993be7dbf9c94ec90c6128e36f634a56` |
| `dlssg_sm86\backend\sm86_backend.dll` | `2e73ff16db16cf75bd9aecfdbe918520c112db4595572602bab0be311e472fdb` |
| `Streamline\sl.interposer.dll` | `b1d7395aebd7b9722841d64dcf7433680020b6a8e421f851c16d5ba0c2182edf` |
| `Streamline\sl.dlss_g.dll` | `3ed9538df724993bea8a050195a6a78b9c8c8a566d5b05ade477aab3c390e90f` |
| `Streamline\sl.latewarp.dll` | `3d323d31aafdee973fadb475d88db1eace8674492f159cab26b2369f78a63af6` |
| `Streamline\nvngx_latewarp.dll` | `0211f20b1eb801466b25f8db9949b96f73bc8ae6e3d79314ef757cd852f4ecdb` |

- 实机 INI 确认 `Engine=XeSS`、`MaxGeneratedFrames=3`、`[XeSSFG] Mode=Performance`、`FlowResolution=Coarse`、`UseHudless=Auto`、`[Runtime] Mode=Bundled`、`Level=1`。`[DLSSG] Mode=Quality` 属于另一引擎。3 是生成数上限。
- `dlssg_sm86\logs\dlssg_sm86.log` 留有 2026-12-29 18:05、PID 3420 的两条记录。`log_session` 确认版本 `0.4.3-bugfix2`；`ngx_override_active` 表示 NGX 通过模型库请求 DLSS-G snippet。没有逐帧、标签、实际倍率或完整插件加载记录。该次无 `foreign_fg_mod` 记录，尚未测试本插件。
- 本机模型库 `sl_dlss_g_0\versions\134672\files\190_E658703.dll` 与游戏 `sl.dlss_g.dll` SHA-256 相同。日志中另一个 `dlssg\versions\20318480\files\160_E658700.bin` 是 snippet 请求。不要把两者混为同一文件。按已加载模块的完整路径、文件身份、版本与签名识别 OTA，不能只查叶名。
- 本地 S 仓库的代理和后端哈希前缀分别为 `db33d7c1`、`bc2cb4a2`，与实机两份文件不同。文档说明用于确定设计意图，实机 PE 优先用于核对 ABI。不要把构建标签当成二进制等价证明。

## 1. 共存边界与 foreign_fg_mod

S `docs/INSTALL.md:753` 明确这是 Level 1 **只记录**的模块诊断。第一次 FG CreateFeature 后扫描，后续检查新加载模块。记录 module、kind、matched、version、when。未找到依据证明它查找 Present 跳板、MinHook 特征或检测到就停用。真实的钩子冲突可以完全没有这条日志。公开树缺少其引用的 `COMPAT.md` C88 和扫描实现。

| kind（文档） | 本机后端可见的字面量或文档含义 |
|---|---|
| `rtx_encore`、`dlssg_transfusion` | rtx-encore、rtx encore、rtxencore、rtx_encore、rtx-unlocker、rtx unlocker、rtxunlocker、transfusion |
| `mfg_unlock`、`optiscaler`、`dlssg_to_fsr3` | mfgadaunlock、mfg-ada-unlock、mfg ada unlock、mfg-unlock、mfg_unlock、mfgunlock、mfg unlock、optiscaler、dlssg_to_fsr3、dlssg-to-fsr3、dlssgtofsr3 |
| `dlssg_sm86_other_copy`、`second_backend`、`second_dlssg_runtime` | dlssg-sm86、dlssg_sm86、dlssg sm86、dlssg_for_sm86、dlssg-for-sm86，第二份 sm86_backend.dll 或未由其管理的 nvngx_dlssg.dll |
| `reshade_fg_addon`、`ngx_wrapper` | .addon64、.addon、reshade、framegen 等，非 NVIDIA 模块的 `export:NVSDK_NGX_D3D12_CreateFeature` |

附近还有 `file_name`、`version:InternalName`、`file_name_or_version`、`sibling:`、`DlssgProxy_Role`、ProductName、FileDescription、CompanyName、OriginalFilename、InternalName、`sm86`、`dxgi.dll` 以及 rtx-encore.jsonc、rtx-encore-logs、rtx-unlocker.json[c]、dlssg-transfusion.json、optiscaler.ini。字符串存在只能说明候选项，无法推出布尔组合、签名例外、精确匹配或子串规则。尤其不能断言 `dxgi.dll` 或产品名里的 `sm86` 一定触发或一定安全。

**所有权协议**

1. 保留原 `version.dll` 和整个 SM86 包，仅规划新增独立 `dxgi.dll` 与 `sm86_framewarp.ini`。S `INSTALL.md:26,56` 的 alternatives 是同一加载器的替代入口，绝不再投放它的 DXGI 版。若已有其他 dxgi 代理则停止部署。使用真实产品版本信息，只导出系统 DXGI 表，禁止额外 `DlssgProxy_*`、`DlssgMod_*`、`SM86Bridge_*`、`NVSDK_NGX_*` 或 ReShade 接口。
2. SM86 独占 NGX 核心的 Create/Evaluate/Release、运行库选择、加载重定向、架构能力与 FG 参数。S `ARCHITECTURE.md:521,525–535,556,583` 说明 XeSS 使用自有模型执行器，不加载 libxess_fg.dll。特性 11 在核心 Evaluate 跳板处被接管，通常不会到达 NVIDIA snippet 的 Evaluate。再钩 snippet 既可能空收，也无法替代核心回调。禁用第二套 FG、修改 sl.dlss_g、重设 Reflex/帧节奏、全局 LoadLibrary/GetProcAddress 拦截。
3. 无固定的 version → dxgi 加载顺序。实际后端按名导入 `dxgi!CreateDXGIFactory1`，本机 sl.dlss_g 又导入 VERSION。DXGI 可能因后端初始化先被拉入，遇到这种工厂只转发，不能把它当游戏主链。禁止在加载器锁内互相等待。若有冲突日志，保留原始 matched 与文件身份、退回纯转发，按版本复测，禁止屏蔽日志或修改扫描器。
4. S `ARCHITECTURE.md:395,442` 指出抓取功能可能占用队列槽 10。检测到捕获、未验证覆盖层、目标已被改写或归属不明时，放弃该路径。FrameTiming 本身在 Evaluate 内打时间戳（同文 583、589），不等同于提交观察器。不得以抢先安装保证独占。

## 2. DXGI 透明代理与原生输出边界

### 2.1 导出、构建与启动

本机 x64 System32 DXGI 10.0.26100.10248 的 PE 导出如下。可据此生成该构建的 .def 和跳转表，发版按目标 OS 再比一次。数字为系统真实 ordinal，不按字母顺序重新编号。

```text
 1 ApplyCompatResolutionQuirking       11 CreateDXGIFactory1
 2 CompatString                        12 CreateDXGIFactory2
 3 CompatValue                         13 DXGID3D10CreateDevice
 4 DXGIDumpJournal                     14 DXGID3D10CreateLayeredDevice
 5 PIXBeginCapture                     15 DXGID3D10GetLayeredDeviceSize
 6 PIXEndCapture                       16 DXGID3D10RegisterLayers
 7 PIXGetCaptureState                  17 DXGIDeclareAdapterRemovalSupport
 8 SetAppCompatStringPointer           18 DXGIDisableVBlankVirtualization
 9 UpdateHMDEmulationStatus            19 DXGIGetDebugInterface1
10 CreateDXGIFactory                   20 DXGIReportAdapterConfiguration
```

- **导出保持兼容，导入按名称。** .def 用 `CreateDXGIFactory1=fw_CreateDXGIFactory1 @11` 等，保留名字，不用 NONAME 抹去具名项。构建工具从受支持系统文件提取导出基数、空洞、别名、无名项、转发项并做差异检查。本机无纯序号项。某系统若有纯序号接口只能在该系统清单中单独保留，禁止把本表套到所有 Windows。不要给本机凭空增加 `DXGIGetDebugInterface`。
- CMake 使用独立 target 名、`RUNTIME_OUTPUT_NAME=dxgi`、`ARCHIVE_OUTPUT_NAME=fw_dxgi_proxy_import` 和隔离的 ARCHIVE 输出目录，或链接器 /NOIMPLIB。不得把代理 .lib 路径置于 SDK 前，代理不链接同名 DXGI 导入库。CI 比较全体成品普通及 delay import，拒绝自导入和 DXGI/D3D12 序号导入。S `README.md:41–46` 的 bugfix2 专门修正过此类污染。
- `DllMain` 只保存自身句柄与退出标志，适用时关闭线程通知。无 COM、文件读写、安装 hook、GPU 调用或等待。首次安全入口用 `GetSystemDirectoryW` 构造绝对路径，`LoadLibraryExW(..., LOAD_LIBRARY_SEARCH_SYSTEM32)`，核对实际文件身份且不等于自身，按名 GetProcAddress 一次发布完整地址表，保留到进程退出。不要直接写 `dxgi.CreateDXGIFactory` 作为同名转发。防止同线程首次解析递归进入 InitOnce。若调用方在 DllMain 内首次要求尚未加载的系统库，延迟加载也无法保证安全，该启动组合不支持，必须在安装前测试。
- 三个工厂入口严格匹配 SDK 的 HRESULT/WINAPI、REFIID、输出双指针，Factory2 另带 Flags，先调用真入口一次，成功且输出非空才观察。DeclareAdapterRemovalSupport 等不改变状态或额外调用。私有接口不猜签名，用经 x64 ABI 测试的 MASM thunk 保存参数寄存器、浮点寄存器和栈布局，解析后尾跳真实地址，保留 LastError。不能用统一 HRESULT 假函数填洞。仅增强初始化失败可纯转发，系统目标缺失须在预检拒绝该 OS，运行时不得跳空指针。
- **启动覆盖有硬限制。** 本机 yysls.exe 普通与延迟导入表未见 dxgi 或 sl.interposer 直连，interposer 自己也导出三种工厂。绝对路径加载、已有系统模块、其他引擎 DLL 或内部缓存都可能绕过本代理。记录工厂调用来源、返回对象、主 HWND 及后续链的完整证据。系统工厂已绕过时，可在安全初始化后观察已加载的 interposer 工厂与宿主的原生接口返回；若代理根本没有执行机会或无法绑定主链，报告 `no_main_chain`，不能宣称覆盖。

### 2.2 分层、槽位与所有权

预期逻辑路径为游戏 → SL 的 DXGISwapChainProxy（宿主帧）→ sl.dlss_g 调度/工作线程 → 原生 DXGI（候选输出帧）。FG 关闭时可能同步直通。M `sl_host.hpp:3–19,418–440,602–673,795–893` 是为缺少 SL 的游戏主动托管，代码记录了双包装导致双 Present 的故障。燕云已有 SL，不再 slInit、slUpgradeInterface、创建第二条链、补 PCL 或调用 ReflexSleep。M `addon_streamline.inl:12–40,70–92` 的 flip metering 与倍数补丁也不移植。

| 接口，含 IUnknown 的零基槽位 | 用途 |
|---|---|
| IDXGIFactory 10，IDXGIFactory2 15 / 16 / 24 | CreateSwapChain / ForHwnd / ForCoreWindow / ForComposition，记录输入设备和输出链 |
| IDXGISwapChain 8 / 13，IDXGISwapChain1 22 | Present / ResizeBuffers / Present1 |
| IDXGISwapChain3 36 / 39 | GetCurrentBackBufferIndex 只调用读取 / ResizeBuffers1 |
| ID3D12CommandQueue 10 | ExecuteCommandLists，仅在确有快照提交追踪需要时启用 |

1. 按 SDK 继承顺序与小型 COM 测试核对槽位。优先从工厂返回对象查找已验证的原生实现地址，选择一种拦截方式。可在安全点对已核验地址做一次 Detours 事务，按 `this` 所属接口过滤，原地址 → 独立 trampoline。不要写共享 vtable。若使用单对象影子表，仅限已知完整接口长度、全部所需别名和对象销毁可跟踪的场景，CAS 安装及仅在仍属自己时恢复，无法证明长度或存在私有尾槽则弃用。不可混用两套方式。
2. 记录每次创建的 `IUnknown` 身份、接口别名、生命周期代号、HWND、设备、适配器 LUID、描述和传入的 `pDevice`。D3D12 时应可 QI 到 DIRECT 队列，核对 queue/device 与 buffer/device 身份。按前台进程主窗口、持续输出和尺寸综合选主链，排除测试链、视频、小窗及受保护链。禁止“最后一次 Execute 的队列就是 Present 队列”。`ResizeBuffers1` 按索引重新绑定 ppPresentQueue 和节点，首版多队列或多节点直接旁路。
3. 观察 `slGetNativeInterface(proxy,&base)` 成功结果、同次工厂调用嵌套及已验证实现归属来建 proxy ↔ native 映射。不同 COM 对象的 IUnknown 可不同。不要猜私有字段偏移，不用接口地址相等作为唯一证据。短期 QI / GetBuffer 引用及时释放，借来的返回指针不擅自 Release。用经验证的对象销毁通知或私有 IUnknown 生命周期哨兵注销弱表，禁止用强持有交换链导致游戏无法销毁。复用地址必须重新建代。
4. 外层只记宿主事件。**仅选定的原生链入口可写图**。每条链独立递增 attempt，TLS 以原生链和操作种类挡住同一次 Present1 → Present 或 Resize1 → Resize 的嵌套，外层代理不可压掉内层原生事件。跨线程用每链非阻塞提交令牌和 epoch 复核，重叠则失锁。绝不手动补一次 Present，每个入口按原参数调用自己的下游一次，保留 flags、脏矩形、返回值与错误。插件提交用 TLS 标识排除自身。
5. `DXGI_PRESENT_TEST` 不计数，不碰图。`DO_NOT_WAIT`、局部/滚动 Present1、非标准重启、遮挡或不可判定状态不做全图写回。只在明确成功后提交计数，`DXGI_STATUS_OCCLUDED` 不是有效输出。失败或重试使当前组失效；若已提交写回且 Present 失败，标记该 buffer 内容代次已处理，必须证明有新内容才能再写。索引循环、PresentCount、线程 ID 及 QPC 均不能单独证明子帧。原生调用成功也不保证显示器实际扫出。

## 3. 只读观察 Streamline

本机 interposer 的具名导出包括下表各项。绑定与运行时一致的 [SL API 头文件](https://github.com/NVIDIA-RTX/Streamline/blob/main/include/sl_core_api.h)，核对 structType、structVersion、next 可读边界和 ABI。下列编号仅供本机审计，绝不按编号解析。

| 导出 | 记录策略 |
|---|---|
| slGetNewFrameToken (22) | 成功后立即按 SDK 转成 uint32，记录请求值是否为空及 QPC。不要存 token 指针跨帧，允许 0、同值重复、回绕。 |
| slSetConstants (26) | 键为 session、viewport、展开后的 frameId。复制 cameraRight/Up/Fwd、位置、cameraViewToClip、clipToPrevClip、reset、depthInverted、jitterOffset、mvecScale 等已验证字段，成功后发布。 |
| slSetTag (29) / slSetTagForFrame (30) | 入口只复制值和资源描述，后者有明确 token。旧接口按视口与录制上下文暂存，只有唯一归属才绑定，否则 unknown。空标签使对应资源失效。 |
| slEvaluateFeature (16) | 记录 feature、token、command list、inputs 中可识别的 viewport/tag 和结果。不能假设每个内部 NGX Evaluate 都经过这里。 |
| slGetNativeInterface (21) / slUpgradeInterface (33) | 只观察既有成功调用的前后指针，不改 out 参数或额外升级接口。 |
| slGetFeatureFunction (18) | 真调用后读取已有的 PCL、DLSSGGetState、DLSSGSetOptions 等函数地址。插件文件本身仅见 DllMain 和 slGetPluginFunction 两个直接导出。 |
| slShutdown (32) | 原调用前封闭新工作并进入退出流程，不能替宿主再次 shutdown。 |

优先接入确定调用模块的具名 IAT，动态取址或缓存造成漏收时选择已加载 interposer 的对应入口做 Detours **或** MinHook 批量安装。检测同一地址别名、既有重定向和模块卸载风险，不覆盖未知 hook，不对加载通知回调执行安装。先准备全部原函数和无锁旁路，再统一提交，失败回滚本次所有改动。模块可能早于 DXGI 初始化，错过一次性函数查找要报告缺失，不能主动重放调用。按模块代次管理地址，在有效期无法保证时停用。

M `framecount.hpp:657–678,2066–2096,2416–2424,3416–3425` 会回写 PCL 返回函数指针，且另有修改标签和选项的路径。本设计保留返回指针，若安全可在获得的确切函数入口安装同签名观察器。记录 [PCL](https://github.com/NVIDIA-RTX/Streamline/blob/main/include/sl_pcl.h) 的 PresentStart/End 和 token，分别统计实际出现的 out-of-band、LateWarp、vendor async 标记，不能把枚举存在视为事件一定发出。只读宿主已有 GetState 的成功结果。[DLSSGState](https://github.com/NVIDIA-RTX/Streamline/blob/main/include/sl_dlss_g.h) 的 numFramesActuallyPresented 是距上次查询的累计量，额外轮询会改变宿主观察窗口，禁止主动查询来猜相位。

热路径使用预分配有界队列、全局事件序号、QPC、线程 ID、epoch，丢事件即失锁。原函数在锁外恰好调用一次，原参数、返回、错误码、可选指针均保持。观察器异常只关闭自身，不能吞宿主异常或重调下游。**只读模式不录 GPU 命令**。第 5 节的快照和 Warp 明确属于主动工作，增加带宽和时延，需单独验收。

## 4. 4X 逐输出识别与相机同步

### 4.1 先区分三个时钟

- **宿主渲染**。SL token 和 PCL PresentStart/End 命名宿主真实帧 B。渲染线程可能已经发布 C 的相机，呈现线程仍在处理 A→B。按视口保留有界历史和实际相邻关系，不能直接取全局 latest 或盲算 B−1。
- **生成评估**。S `ARCHITECTURE.md:537–547,585–587` 以 MultiFrameIndex 从 1 到 N 的 Evaluate 组成一个真实帧组。正常时 OutputInterpolated 为子图，索引 1 可另写 OutputReal。Reset 时生成输出也可能只是当前画面的副本，算法未做插值。OutputReal 非空只说明发生拷贝，不能证明下一次 Present 一定为 R。
- **输出呈现**。[NVIDIA DLSS-G 指南 §6.7、§8](https://github.com/NVIDIA-RTX/Streamline/blob/main/docs/ProgrammingGuideDLSS_G.md) 说明有异步呈现，宿主拿到的可能是以前的错误。原生 Present 观察的是一次提交尝试。实机 sl.dlss_g 含 vmFrame、subframe、host frame 的错误消息，但它们没有通过已核实的公共 API 逐张公开。错误日志不能充当同步机制。

**为什么只读 SL + 原生 Present 不够。** 同样的 B 标记和四次成功 Present，可以来自正常 3 张插值加 1 张真实图，也可以来自一次重置后的复制图，或者是异步队列跨组的四次输出。四次调用携带的 DXGI 参数可以完全相同。即使确认生成数，未知相位仍有四种起点。相机静止时，图像与 clipToPrevClip 也可能重复。缺少外部锚点时，任何单靠这些观测的分类器都存在不可区分的输入。不得用 `presentCounter % 4`、bufferIndex、PCL 最近值或两次呈现的间距给生产路径解锁。

### 4.2 参考实现能拿到什么

M `addon_provider.inl:216–245` 在自己持有的 NGX 核心 Evaluate 跳板里，区分 XMX 合成句柄与已知 NVIDIA FG 句柄，成功后调用 `g_framewarp_fg_evaluated`。M `xmx_generator.hpp:682–703` 读请求索引和数量。`xemfg/vendor/xvkhost/mfg_xemfg_provider.h:34` 描述一次请求一张图。M `addon_framewarp.inl:524–595,1254–1267` 还专门接自家 XMX 合成 UI 前的画面。**SM86 的 XeSS 不调用这些 M 内部函数**，装 SL 导出观察器不会自动获得同样的信息。

M `addon_framewarp.inl:517–576,765–791,862–901` 用 PCL ePresentStart 辅助，用 Evaluate 参数的 `DLSSG.ClipToPrevClip` 在相机环中匹配，比较原矩阵与转置的最大元素误差，门限约 1e−4。队列最多 8 个生成记录，丢弃超过 100 ms 的记录。最后一个匹配的生成记录弹出后设置 real_due，优先归还对应真实帧，再消费下一组。源码还会选最新同分相机、在无效索引时猜 1、缺乏匹配时用近 500 ms 的 marker 或最新相机。这里仅保留为诊断对照，严格模式拒绝这些回退。上述毫秒值是经验参数，不能证明 GPU 已完成或身份正确。

### 4.3 两种证据等级与可实现的接口

**现有二进制，Observe。** 记录宿主事件、原生尝试/成功、现有 GetState 差分、配置变化、线程和时间。用已知边界做离线序列预测，倍率仅作候选。若每宿主帧只能观察到一次调用，记录 `host_only`。即使平均 4:1 也只记 `predicted`。没有逐图可信关联时，FG 开启期间全部旁路，不能改外层真实帧冒充四张输出。FG 确认关闭、同步单链、同一宿主 token 和同一原生提交因果关系已证实时，可单独验收 1X。

**精确路径，需额外的合作接口。** 首选由 FG 所有者在既有跳板成功后发布值拷贝，再由呈现所有者在最终拷入指定 backbuffer 时提供输出关联。若有直接携带等价信息的官方逐输出回调，可省去中间步骤。下列为拟议事件，不是当前 DLL 已承诺的 API。

```text
Real    {epoch, viewport, token64, prevToken64, camera, qpc, reset}
EvalOK  {epoch, viewport, group, token?, i, N, reset, repeated,
         clipToPrev[16], interpolatedImageVersion, realImageVersion?}
Output  {epoch, nativeChain, bufferIndex, contentSerial, group, sourceImageVersion,
         role=G|R|Repeat, i, N, sourcePair?, t?, queueId, submitSerial}
```

同一个纹理会被循环覆盖，imageVersion 必须包含写入代次。Output 必须在 Warp 决策前到达。若生产者只提供 EvalOK，还需在受控集成中证明最后一笔源图到目标 buffer 的复制/合成、队列次序和写入代次，或取得有约束的严格顺序、起始锚点与丢弃通知。无此能力只能做预测。不能靠盲拦所有 CopyResource 解决 shader 合成与跨队列重用。实机后端确有 `SM86Bridge_SetObserver`、`SM86Bridge_GetStats`、`SM86Bridge_ProbeRequirements` 导出，但 S `ARCHITECTURE.md:648` 仅说明 Stats 的 size 配对约束，未见公开 SetObserver ABI、多订阅保证或 XeSS 逐图契约。禁止猜签名调用、替换既有观察者或把统计量解释为子帧事件。

**匹配和提交规则**

1. 建议每视口预留 32 个相机槽、每链 16 个待呈现组，CPU 元数据和 GPU 资源池分离。重复 token 仅更新同视口未封存记录。回绕按已确认的模序展开，跳号、冲突、回退、镜头切换、倍率变化、池满或事件缺失进入重新同步。只有明确 token 或唯一的矩阵匹配才能绑定 B，A 必须是同代相邻实际渲染帧。存在 Reset、相同分数或不合理时间差则拒绝。
2. 验证 N 在 1..3、i 在 1..N、组内 N 不变且输出有唯一来历。线程间允许下一组评估早到，按 group 隔离存放。严格顺序模式从已证实的组开始，按 G1…GN→R 建状态机，GN 后锁定 `real_due=B`，到达的下一组 G1 不得抢占 R。直接逐图事件优先于顺序推断，冲突立即失锁。
3. 原生入口先按 epoch、链、队列、当前索引和写入代次 **预留** 记录，检查输出和输入均已准备。严格区分“身份已知但因资源忙未 Warp”和“身份未知”。前者呈现成功仍推进，后者整组失锁。下游成功才提交消费；失败、重试、跨代、重复图或异步错误取消该组并等待新锚点。不要倒回已经提交给 GPU 的工作。
4. 预测丢弃和恢复须有计数。例：到达 `Eval(B,3), Eval(C,1), Present(G3_B), Present(R_B), Present(G1_C)` 时第四项仍为 R_B。若 R_B 被跳过且无可验证输出通知，不得将 G1_C 当成 R_B。

### 4.4 由输出还原相机

| 已验证的 A→B 正常等间隔组 | i | t | 源相机 |
|---|---:|---:|---|
| G1 | 1 | 0.25 | A 到 B 的四分之一 |
| G2 | 2 | 0.50 | 中点 |
| G3 | 3 | 0.75 | 四分之三 |
| R | — | 1.00 | B |

默认模型为 `t=i/(N+1)`，M `addon_framewarp.inl:896–901` 对姿态、位置和采样时间使用这一比例。它是相机估计，不能证明模型所有像素或实际扫描时间均匀，若有权威 t 则优先采用。旋转按最短弧插值并正交化，位置和时刻线性插值，投影/FOV 突变则重置。禁止逐元素线性混合 VP。用已校准的鼠标增量从该图对应采样时刻积分至提交前，生成帧沿用 GeneratedMouseOnly 思路，避免再次加上已经包含的游戏相机转动。禁止将 C 的相机用于整组 B。

M `frame_warp_math.hpp:345–356,395–415` 给出行向量约定下 `M = inverse(V_target × P_target) × (V_drawn × P_drawn)`，上传 M 与逆矩阵共 128 字节。核对 handedness、抖动、Z 方向、投影布局和 clipToPrevClip 残差。只在有转动样本且 PrevClipCheck 与鼠标比例、符号、0/1 帧延迟校准通过后工作。无焦点、手柄、过场、菜单、输入样本陈旧、奇异矩阵或异常转角旁路。首版只观察游戏已消费的 Raw Input，去重数据读取与批量读取，不抢注册、不伪造 WM_INPUT。相对 M `frame_warp_input.hpp:10–16,142–181` 的主动接收方案，这种选择会少拿尚未被游戏读取的鼠标报告，须实测延迟收益。

## 5. 标签、D3D12 资源和 Latewarp 执行

### 5.1 用事实决定哪些图可用

**没有证据证明燕云每帧都传 HUDLessColor、Depth 和 MotionVectors。** S `ARCHITECTURE.md:561–562` 保留了旧版 Auto 的条件回退说明。较新的 S `INSTALL.md:134,170,237` 明确 2026-11-10 C139 起 Auto 等同于 0，本机 INI 注释也一致。当前 XeSS 对含 UI 的后缓冲做整图插值，即使游戏另有无 HUD 标签也可能不用。强行改成 1 在缺图时有进程退出风险，不能作为获取标签的方法。

- 按 session/viewport/token 生成位图，分别记录 `kBufferTypeHUDLessColor`、`kBufferTypeUIColorAndAlpha`、`kBufferTypeDepth`、`kBufferTypeMotionVectors`，统计已标记、已成功关联、快照可读、缺失、置空、跨列表、尺寸不符和延期次数。分开统计战斗、转镜、加载、菜单、动态分辨率。记录 format、extent、subresource、lifecycle、state、queue、录制代次及更新序号，默认不保存像素。
- 真实帧优先采用同视口同帧且颜色空间、区域和 alpha 约定一致的 HUD-less + UI。仅有 HUD-less 时可试验在同一后处理阶段与带 UI 的图比较，验证遮罩误差后再用。生成帧没有 M 的 `OnGeneratedHudless` 通道，不能把 B 的 HUD-less 宣称为 G2 的场景。默认严格保 HUD 时缺可靠分层就跳过；允许实验复用 B 的 UI/遮罩时标为近似，限制时效，动态字幕、移动 HUD、切图立即失效。整屏 Warp 需明确选择，会扭曲 UI。
- 参考 M `addon_framewarp.inl:1091–1107,1177–1203` 取 B 的深度辅助 G，A 的深度可用于填洞。B 深度只是估计，快速运动、遮挡和视差下不等价于 t 时刻深度。首版缺对应 B 深度则跳过。M `frame_warp_runtime.hpp:322–342` 将 MotionVectors 参数设空，MV 主要给 HoldMoving 等增强使用。无可信 MV、比例为零或方向/抖动未知时关闭这些增强，不借用别帧 MV。

### 5.2 生命周期与快照协议

按 [SL ResourceLifecycle](https://github.com/NVIDIA-RTX/Streamline/blob/main/include/sl_core_types.h#L387-L424) 处理。标签有效期与资源状态、GPU 完成时刻是三个独立条件。AddRef 只能延长对象寿命，无法冻结纹理内容、阻止别名重用或证明写入可见。

| 生命周期 | 最晚使用边界 | 插件处理 |
|---|---|---|
| eOnlyValidNow | 提供给 SL 的当前调用 | 在转发前、原有合法打开的列表上录制快照，无法确认就跳过。不能存指针到 Present 再读。 |
| eValidUntilEvaluate | 相关 slEvaluateFeature 返回之前 | 优先在 tag 当下复制，若延到 Evaluate 入口必须明确匹配同帧、同资源状态和命令顺序。无该边界则弃用。 |
| eValidUntilPresent | 对应宿主帧呈现前 | 仅在有效期内、可证明状态的录制点复制。不得延伸到异步 G1…R 或下一帧。 |

1. 只在主动模式、提交追踪已就绪且有可用私有槽时复制。验证 D3D12 设备、命令列表真实身份、正在录制、DIRECT、无活动 render pass、无未配对 split barrier。无法从接口直接获知的条件必须由受控调用点或可靠追踪证明。SL 代理列表与底层列表地址可能不同，无法映射就不插命令。空列表、未知 state（含 UINT_MAX）、增强屏障布局不明、跨设备、受保护、MSAA、数组、多 mip、别名不明一律跳过。COMMON/PRESENT 值为 0，不能把 0 一概当作未知。
2. 对每个确知的子资源保存原状态 S。预分配 DEFAULT 堆快照，源 S → COPY_SOURCE，目标原态 → COPY_DEST，复制后还原源 S，目标转 NON_PIXEL_SHADER_RESOURCE。同态转换省略。只在全图维度、采样、格式族与子资源兼容时 [CopyResource](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-copyresource)。非零 left/top 必须保留，合法颜色裁剪可用 CopyTextureRegion。深度按整子资源复制，D32S8/D24S8 采用 GetCopyableFootprints 与合法平面布局，经中转缓冲分离深度，D24 在自有列表归一化，无法证明兼容则拒绝。不得在游戏列表改 PSO、根签名、描述符堆、Close 或 Reset。参考 M `addon_framewarp.inl:354–454`。
3. 一旦录入命令，即使后续 SL 返回错误，目标槽也必须继续保活，语义上标无效。按 `(list身份, Reset代次, recordingSerial)` 登记 Pending。原 ExecuteCommandLists 只调用一次，保留列表顺序，返回后在实际提交队列发私有 Signal。每队列有独立单调 fence，串行分配并发出信号，避免较小值后到。只有提交已确认且顺序可证才发布 Ready。同一有序队列可直接在其后消费，跨队列首版只接受生产 fence 已完成的资源，不给游戏队列插入未知 Wait。
4. 跟踪 Close / Reset / 销毁和可能的重复提交。未提交列表被 Reset 或销毁后才能取消对应录制引用；已提交列表可被再次执行，必须证明单次使用或保持到不可重放并跟踪每次提交。无法覆盖这些边界时关闭快照。回收必须同时满足无 CPU 读者、无待提交/仍可重放引用、所有生产和消费队列的最后 fence 完成。禁止照搬 M `addon_framewarp.inl:464–509` 的三槽、500 ms 复用和 2 s 淘汰当作同步。
5. 动态深度/MV extent 变化单独更新有效区域与比例。屏幕格式、颜色空间、设备、窗口、子矩形映射不兼容则换代。2560×1440 单张 4 B/像素约 14.06 MiB，8 B/像素约 28.13 MiB。按实际分配大小和显存预算限制池深，优先丢可选 MV、历史和该次 Warp，绝不靠无限扩池或等 GPU 保帧。

### 5.3 运行时与提交

实机 `sl.latewarp.dll` 直接导出 DllMain 和 slGetPluginFunction，文件中有 slLatewarpSetOptions、slLatewarpPreSubmit 字符串。不能据此推导公开签名、回调时机或已启用状态。若游戏已运行原生 Frame Warp，禁止二次 Warp。优先使用与该构建匹配且获支持的正式集成；未经验证不主动注册 SL 功能。

M `frame_warp_runtime.hpp:3–19,1765–1798` 走自有 NGX 15 宿主，依赖 `mfgunlock_nvngx.dll` 适配层、私有参数对象、独立模块实例、签名校验与 Init/Create/Evaluate/Release/Shutdown1 入口。源码记录共享实例时出现堆失效和退出回调崩溃。仅对游戏 DLL 再 LoadLibrary 同一路径通常只增加引用计数，无法隔离运行时。原适配层还引入第 1 节的命名与兼容风险。**单一 DXGI DLL 加 INI 并不能直接复用原方案。** 不调用游戏 NGX 核心的第二次 Init/Shutdown，不从当前目录或临时目录寻找替代 DLL。需在独立、获支持的宿主中验证目标签名、版本、ABI、授权、独立状态与释放顺序，再决定能否启用。若要求严格单 DLL 且无可用接口则 `runtime_unavailable`，不尝试伪装调用方或修改运行库。

主动路径参照 M `frame_warp_runtime.hpp:178–259,261–370,464–466`，按设备、节点、输出尺寸和格式创建特性。每个在飞槽有 allocator、列表、描述符、纹理、矩阵上传区、fence 值和 epoch。参考实现为 8 槽，首版热路径不等待空槽。CPU 在进入原生 Present 前最后一次采样输入，提交后禁止改写相应上传区。

```text
取得当前原生 buffer 与绑定的 DIRECT queue，校验上一写入已排在本次之前
buffer PRESENT → COPY_SOURCE，私有 colour → COPY_DEST
复制 buffer → colour，colour → NON_PIXEL_SHADER_RESOURCE
私有输入可读，output 为 UAV，记录 Latewarp，必要时加 UAV 同步
output → COPY_SOURCE，buffer → COPY_DEST，复制 output → buffer
buffer → PRESENT，output → UAV，Close 成功后 Execute 一次并 Signal
调用原生 Present / Present1 一次，提交或取消分类记录
```

按已验证 ABI 填写 Depth、Output、各 Subrect、DepthInverted、Latewarp.HudlessColor / Backbuffer / UIColorAlpha、MatrixBuffer、目标与绘制时的 view/projection。参考实现 `Latewarp.IsRenderedFrame=0` 且 FrameID 逐 Warp 递增，不能用该字段反向判断图像身份。先在独立测试复现 `tests/latewarp_probe.cpp` 的零角、已知角、转向、UI alpha 和矩阵缓冲测试。录制或 Evaluate 失败不提交整张私有列表，绝不让半完成状态进入队列。已经 Execute 后 Signal 失败必须按第 6 节隔离，不能假设提交被撤销。

## 6. 切图、全屏菜单、Resize 与退出

### 6.1 状态机

```text
ForwardOnly → Observe → Warmup → Active
                 ↑         ↑        │
                 └── Rebind ← Drain ← Quiesce
任何状态 → Suspended / DeviceLost / Shutdown
```

- **Warmup。** 验证原生主链、实际队列、相机方向、时间、输入、运行时、资源和输出来源。至少两张连续有效真实相机，另需第 4 节的身份锚点和校准通过。没有新锚点可一直停在 Observe。每次提交前复核 epoch 和关闭标记。
- **软重置。** SL constants.reset、可见的 DLSSG.Reset、时间中断、相机跃变、FG 开关或倍率变动、焦点丢失、菜单、最小化及 token 异常都可触发。S `ARCHITECTURE.md:543–545,573` 的 xefg_reset 可含 dlssg_reset、历史缺失等内部原因，未必有 Resize 或同步通知。日志只作复盘。自增 epoch，清空相机/鼠标时间基准、pending groups、real_due、标记与 HUD 历史的逻辑可见性，拒收旧代异步事件。保留被 GPU 使用的物理资源直到完成。首组 Reset 副本全部跳过。
- **硬重置。** 任一层先收到 ResizeBuffers/1、全屏切换导致重建、swapchain 销毁、格式/队列改变或 slShutdown 时封闭入口。外层若可见应及早停止，内层复用同一重置事务，禁止双重排空。创建期间的 0×0 或参数中的 0 要结合实际 desc 和窗口状态解释，不能直接分配零尺寸资源。

### 6.2 Resize 排空协议

1. **Quiesce**。原子关闭新录制和提交，generation++。回调先取短期租约，原生 Present 的插件部分在调用下游前释放租约。等待已进临界区的 CPU 录制者退场，等待期间不持有元数据锁、队列锁或游戏窗口锁。不得在下游 Present 持有插件全局锁，防止 UI 线程和 Present 线程互等。若无法保证这一握手，禁止启用写回路径。
2. **Drain**。冻结各实际队列最后已成功 Signal 的值，逐一检查 [GetCompletedValue](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12fence-getcompletedvalue)。先判 UINT64_MAX 为设备移除，再比较正常值。需要排空时用 SetEventOnCompletion + 有限总预算，超时后复查、查询 GetDeviceRemovedReason。事件及注册在完成前保活。示例总预算 100 ms，仅为测试起点，不保证安全完成。Present 热路径、加载器锁和 DLL_PROCESS_DETACH 内均不等 GPU。禁止 Sleep 猜时间、无限 Wait、等待尚未提交的列表或往同一队列排入依赖未来 Signal 的 Wait。
3. **释放顺序**。确认无录制者、GPU 完成后释放交换链缓冲的直接和间接引用，含私有列表持有的使用关系、视图、缓存、回调和参数对象中的 backbuffer。常态只在录制期短持 GetBuffer，运行时读私有 colour，禁止让后台任务长期持有宿主 buffer。清理自有资源后无锁调用下一层一次，参数不改，返回原 HRESULT。见 [ResizeBuffers 引用要求](https://learn.microsoft.com/en-us/windows/win32/api/dxgi/nf-dxgi-idxgiswapchain-resizebuffers)。
4. **超时与设备移除**。超时不等于完成。将仍在飞的私有对象与运行时放入有界退休队列，停止所有新 GPU 工作，不复用、不强释、不卸载相关模块。Signal 失败时只在确定同队列能安全补发且覆盖先前提交时使用新的完成点，否则隔离至设备销毁。超时后仍须把宿主 Resize 请求交给原实现一次，保留其失败结果；不能安全释放的旧引用可能导致 DXGI_ERROR_INVALID_CALL，记录并停用，禁止伪造成功或自动循环重试。若同步模型无法允许这种情况，发布前需先解决引用所有权。设备移除或挂起直接 DeviceLost，不再提交或等待旧设备，延后到新设备确认后独立建代。绝不调整系统 TDR。
5. **Rebind**。成功后重新读取尺寸、格式、色彩空间、buffer 数量、索引、设备、节点和 [ResizeBuffers1 的每缓冲队列](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_4/nf-dxgi1_4-idxgiswapchain3-resizebuffers1)。旧版尺寸相关特性排空后释放，按新参数重建。失败保持旁路，重新确认仍有效的链后才能 Warmup。不要使用失败调用的队列数组覆盖旧绑定。
6. **退出**。M `addon_framewarp.inl:1233–1267` 与 `frame_warp_runtime.hpp:407–413,1955–1967` 提供销毁时机参考。宿主 slShutdown 之前停止新调用，正常排空后仅释放插件持有的 feature、独立运行时和私有队列引用，再转发。禁止关闭游戏自己的 SL/NGX。仍有线程或 trampoline 在飞时不动态卸载。进程终止只设标志，不执行 Detours 事务、Join、写盘或重型析构。

管理员进程内的代理具有同等权限。限定目标进程及可信安装路径，验证依赖签名和最终文件身份，禁止从可写搜索路径隐式加载。只读自身相邻 INI，日志按需写入当前用户独立目录，不读取或修改游戏安全机制。受保护或不允许加载第三方模块的环境保持停用。未验证旧版 ReflexWarp 挂起的具体原因，本方案只能降低已识别的同步风险。

## 7. 配置与验收

以下为本插件建议的安全起点，选项只属于 `sm86_framewarp.ini`，不会写回 `dlssg_sm86.ini`。不创建面板、叠加层或热键。缺失配置、无效值或进程不匹配默认 ForwardOnly。

```ini
[FrameWarp]
Enabled=1
Mode=Observe
RequireExactOutput=1
RequireHud=1
CaptureTags=0
DrainTimeoutMs=100
Trace=1
```

`Mode=Observe` 仅记录元数据，`CaptureTags=0` 禁止 GPU 快照。主动模式另行显式开启，不能由配置强制跳过身份或同步检查。异步汇总字段包括 epoch、viewport、宿主 token、chainId、queueId、contentSerial、组与 i/N、role、匹配来源、t、marker、各标签状态、fence、HRESULT、跳过原因、丢事件数、Warp GPU 时间和池峰值。默认不记录键鼠内容、指针地址、用户路径或图像。

| 阶段 | 验证方法 | 放行标准 |
|---|---|---|
| A. 静态与代理 | 自建 x64 工厂/交换链测试，按名与按序号对比系统表，覆盖不同加载顺序、Factory2 flags、QI、Present1 嵌套、第二窗口 | 导出差异 0，无意外导入；每入口只转发一次，无虚假主链 |
| B. SM86 基线 | 独立授权环境依次跑原包、纯转发、Observe，记录具体模块哈希、SM86 诊断、成功 Present 和宿主计数 | 无新增 foreign_fg_mod、FG 反复创建、功能静默丢失或双 Present。比较 P50/P95/P99 帧间隔和实际倍率 |
| C. 身份真值 | 受控生产者写出每图 token、i/N、reset、内容代次。S README:75,247 的 DebugHud 节奏条或 INSTALL:320 的 MarkGeneratedFrames 可在独立测试副本确认支持后辅证；本次未改设置 | 1X/2X/3X/4X、插队、丢帧、静止、失败重试、Reset、切倍率均回放，已处理图错配为 0。另报覆盖率，零 Warp 不能算通过。无标记不等于真实帧 |
| D. GPU 与画面 | 自建测试程序启用 D3D12 debug layer、GPU validation 和 DRED，覆盖动态分辨率、HDR、D24S8、空 tag、列表未提交和复用、延迟 fence | 无状态错、活引用增长、非法复用、GPU 错误。零角保持图像，慢转无倒退，HUD/字幕与遮挡符合所选模式 |
| E. 压力和回退 | 高负载下循环至少 100 次菜单/地图/Alt-Tab/全屏/Resize，注入模拟的 Signal 失败、超时、设备移除和退出交错 | 无无限等待、死锁、重复提交、跨代写回与驱动重置；不可满足条件时仅插件停用。实际记录最长停顿、退休队列峰值与重建次数 |

**交付判定。** 当前已完成静态调查和设计。B 至 E 的运行数据均未取得。若只能拿到本机现有的 SL 公开事件，4X 路径应明确报告 `no_output_identity`。补齐逐输出关联与独立运行时验证应早于调节鼠标、遮罩、孔洞修复或帧率参数。回滚以退出游戏后撤下本插件自己的代理与 INI 为界，原有 version.dll、SM86 包和 Streamline 文件保持原样。
