# OPD2515：在「预览」和「照片」中验证原生实况文本

[主线 RAM 内核 `3df22e31-clean` 的实测](../../../../docs/CDSP_NPU.md#主线移植验证2026-12-28)覆盖 VisionKit 和四类模型。下表是移植前在「预览」和「照片」中的选字复制验收。

**「预览」和「照片」均能显示大图、拖选并复制实况文本。** 两张验收图的文字检测结果均由 Hexagon 交付。2026-12-28，OPD2515，macOS 27.3（26C5035r）、ColorOS 17.0.0.104(CN01) 固件 `_a`，SIP 开启。RAM 内核 `0e1617b5-6f2bf6cc`，NativeMetal leap11 加下述 Core Image 修复。此组合用于单次开发会话。

| 应用 | 原生复制结果 | 匹配的 HVX 检测请求 | 该图测量窗口内的 NPU 累计完成数 |
|---|---|---|---|
| 预览 | `River 7373` | 403、425 | 166 → 190 |
| 照片 | `Forest 7377` | 527 | 228 → 241 |

每组第 4 张单独打开后，核对大图编号、可见选区、前台应用和新复制的文字。三个请求均来自 `mediaanalysisd`（PID 872），检测输入的图案编号与复制内容一致，且有 `sim=0`、`served=NPU` 和 `source=system binding=hwx` 回包。累计完成数还包括其他模型和精度校验。

### 为什么原先只有选区，没有底图

- **预览：** 同版 Mac 的 Core Image 运行时着色器内嵌了声明，通过 `-D_BUILDING_CORE_IMAGE_LIB_` 和 `-D__BUILDING_RUNTIME_COMPILE_HEADER__` 控制编译。NativeMetal 请求 13 漏传了宏。只加公开头文件路径仍会找不到 `CIKernelMetalLibPrivate.h`。保留这两个宏并纳入缓存键后，平板上 128×128 反色测试从无输出变为 16,384 个像素全部正确，预览恢复显示。
- **照片：** 单改编译参数后大图仍空白，进程级关闭全 HDR 也无效。在相同内核 `0e1617b5-e13e4280` 和相同修复版驱动上，只去掉 `opd-ane=1`，同一张 `Forest 4347` 恢复显示。实际提交模型的是后台分析服务。因此在 [0101 补丁](../../../../board/opd2515/patches/xnu/0101-opd2515-ane-client-profile.patch)里把两个前台应用移出 ANE 专用配置，保留它们的默认显示路径。重新启用 ANE 后两款应用均通过上表验收。

### VisionKit 整图识别和服务生命周期

同一注册会话内，先交替分析 `meeting` 和 `travel` 各 4 次，再测试两款应用，最后启动全新的 VisionKit 客户端再测两图。**首次 8/8、换进程后 2/2 转录逐字匹配**（忽略空白）。首次第 2–4 轮 6 次端到端耗时中位数为 3,527.13 ms。下表统计首次客户端窗口内的 82 次 DSP 完成，63 次交付 NPU 结果，19 次交付 CPU 精度对照。后台服务可同时处理其他请求，不能把窗口总数折算为每张图的固定调用数。

| 系统模型 | DSP 计算 | 交付 NPU 结果 | 交付 CPU 对照 | 单次 DSP 中位数 |
|---|---:|---:|---:|---:|
| 文字检测 `cr_td` | 57 | 54 | 3 | 290.8 ms |
| 方向校正 `cr_orientation` | 8 | 2 | 6 | 441.1 ms |
| Latin/Cyrillic `cr_tr` | 9 | 2 | 7 | 390.9 ms |
| 中日文卷积段 `cj_v3` | 8 | 5 | 3 | 29.6 ms |

新客户端（PID 1332 → 1628）使用同一后台服务。两个样图分别耗时 3,482.89 和 3,080.15 ms；该窗口 20 次计算均采用 NPU 结果（检测 14、方向 2、Latin 2、中日文卷积 2）。方向的 `backend=3` 为 Hexagon 标量执行。数字不涵盖完整 OCR 的所有处理，也不能直接和其他设备比较提速。

整场 NPU 完成 261 次，计算错误 0；ANE 桥接 592/592，`range=10`、`offline=2`，无超时、异步回调错误、GPU 丢失或 SMMU 错误。桌面服务 PID 未变。开机后新增 1 份 CacheDeleteExtension 报告（11:37:30，早于 11:38 的测量会话）。退出后核实 IOResources、Apple 任务注册及原图库已恢复。

**测试完必须切回不带 `--ane` 的镜像。** 撤回临时 provider 后，原 `mediaanalysisd` 仍在运行，新客户端两张图均返回空文本。先前在同次开机中重新注册也因旧句柄出现 `native-map-owner`，8/8 空文本。不要跨注册继承旧句柄。使用同一修复版 NativeMetal、仅带 `--npu` 的对照镜像，Core ML 枚举 CPU 和 GPU，中英文识字 2/2 通过。

[sqlsec 的方案](https://github.com/sqlsec/Snapdragon-Hackintosh/blob/eaa3489/docs/zh-CN/npu.md#4-实况文本对照)切换系统 ANE 任务，在 XPC 层读取模型源和子网描述；[其测试程序](https://github.com/sqlsec/Snapdragon-Hackintosh/blob/eaa3489/tools/cdsp-npu/tests/live-text.swift)使用 VisionKit 检查转录。这里保留原生 Apple 任务，在 IOKit 层核对编译后的 HWX。因此需要分别实现检测、方向校正、Latin/Cyrillic 和中日文卷积段的加载与映射。VisionKit 识字通过不代替两个应用的选字复制验收。

## 历史对照：仅支持检测器的版本（2026-12-27）

OPD2515，ColorOS 17.0.0.104(CN01) 固件 `_a`，macOS 27.3（26C5035r），SIP 开启，NativeMetal leap11，RAM 内核 `0e1617b5-932f438b`。

| 检查 | 结果 |
|---|---|
| Apple `aned` → `mediaanalysisd` → `cr_td` | 两张合成图各 7 次 HVX 计算，`opd-npud` 完成数 135 → 149，错误 0。每张图前 3 次用 CPU 对照并交付 CPU 结果，后 4 次交付 NPU 结果。8 个请求均匹配 `sim=0`、`served=NPU` 和 `source=system binding=hwx`。14 次 DSP 耗时中位数 292.8 ms，不含整图识字。 |
| VisionKit 整图识字 | `meeting`、`travel` 均返回空文本。每次卸载检测器后，下一份 7,733,248 字节的 HWX 均被拒绝（`native-identity`），紧接着出现 `ANEProgramCreate ret=0x18` 和 TextRecognition 的 E5RT 错误 13。仅凭长度不能确定是哪一份模型。 |
| 恢复基线 | 切回同为 leap11 的 RAM 内核 `0e1617b5-9cabcedc`，不注册 provider。相同 VisionKit 程序重新生成相同两组中英文样图，识字 2/2 正确；Core ML 只列出 CPU 和 GPU。 |
| 原生应用 | 「预览」9773 和「照片」9777 的整图标记均在 DSP 输入中出现，但对应请求仍在 CPU 对照阶段。后续请求的第 6 个输出 `table_score` 未达到精度要求，转回 CPU。两张图均未取得带相同编号的 NPU 交付回包，也未复制出目标文本。照片缩略图正常，两个应用的大图均为空白。 |
| 退出与健康 | 5 次注册、5 次撤销；IOResources 和 Apple 任务恢复，原图库已复原。ANE 传输、回调、超时错误均为 0，GPU lost 和 SMMU 错误均为 0。启动后另有 1 份 CacheDeleteExtension 崩溃报告；累计 `range=8`、`offline=4`，底层 NPU 的 `cancelled` 和 `unsolicited` 各为 10，不计作推理成功。 |

普通 Core ML 直接加载方向和 Latin/Cyrillic 资源时，两者均提示缺少 MIL 输入 `pe_pe_to_fp16`，未取得可比的程序身份。后续四模型版用系统分段编译和固定子网对照完成了身份核实。独立数值对照、系统回包、完整识字和原生复制分别判定。

## 早期硬件与系统对照

在 OPD2515、26C5035r、ColorOS 17.0.0.104(CN01) 固件 `_a`、RAM 内核 `0e1617b5-b0a655bd` 上，用平板系统编译器将本机 `cr_td` 编译成 h13 HWX。两阶段加载和匿名 XPC 各做四次计算，`opd-npud` 完成数 0 → 8，错误 0。每组前三次与 CPU 对照，第四次交付 HVX 结果，七个输出最低余弦相似度 0.9997334、最差相对 L2 0.0242429。单次 DSP 时间 292.3–293.0 ms，不含模型加载和识字。这里的跨进程测试用专用传输代替 Apple 调度和内核票据；计算由真实 DSP 完成。

SIP 开启时，`org.opd2515.ane-provider` 已能临时注册、触发原生服务并在退出时恢复 IOResources。它不替换 Apple 的 XPC 服务。对照内核 `0e1617b5-373f8fd7` 上，单独发布 IOKit 节点不够：设备树还要提供四字节 `ane-type=0x20`，参与进程要使用同一套直接设备配置。`opd-ane-device-check` 报告 h13、1 个设备、16 个兼容核心及 `MLNeuralEngineComputeDevice`；默认 VM 配置只列 CPU 和 GPU。兼容核心数不代表 Qualcomm 物理核心数。该版系统编译器仍报告 MIL 需要 H13+。

在保留原版 NativeMetal leap11 的 RAM 内核 `0e1617b5-dc0a8362` 上，Apple 的 `aned` 已完成两阶段创建和准备，`mediaanalysisd` 映射了缓冲区，随后通过 type 1、异步方法 2 发出 3152 字节的检测请求。该次请求在检查输出 IOSurface 容量时失败，DSP 完成数为 0。在修正版中，实测 7 个输出共享一块内存。例如，一个视图的偏移为 491,520 字节，分配大小为 1,177,600 字节，描述符长度为 1,179,648 字节。可用上限应为分配大小和剩余 688,128 字节中较小者；比较时只读这个张量实际写入的 122,880 字节（240 行 × 512 字节）。

## 在平板上独立复测 HWX 与 XPC

在 Mac 的工程根目录运行 `OPD_ANE_HARDWARE_CHECK=1 bash tools/tablet/OPDNativeNPU/ane/build-xpc-check.sh out/ane-hardware`。将该目录复制到已运行匹配 NPU 服务的平板，保持亮屏、开机满 90 秒且没有其他 NPU 任务，执行 `bash check-hwx-hardware.sh`。脚本在临时目录编译本机模型并生成有编号的合成图，要求两次第四帧均交付 NPU 结果，硬件完成数正好增加 8，错误数不变。它不注册系统服务或访问图库。

## 系统服务如何接入

26C5035r 的 `com.apple.aned.plist` 和 `com.apple.aneuserd.plist` 分别监听 `IOResources` 上的 `aned` 和 `aneuserd` 布尔属性。只发布 `ANEDriver` 和 `H11ANEIn` 设备节点不能满足这两项启动条件。OPD 任务先检查真实的 `opd-npud` 和计算模块 ABI，然后以 provider 类型独占打开 `Opd2515AneBridge`。内核只在该连接生效时发布两个资源，断开时恢复原值。若已有其他提供者或只发布了一项，拒绝接入并回滚。普通 IOKit 自测不会触发通知。

## 如何从已编译程序找到对应计算图

[sqlsec 的实现](https://github.com/sqlsec/Snapdragon-Hackintosh/blob/eaa3489/tools/cdsp-npu/ane_system/x1e_aned.mm#L2058-L2088)由兼容 XPC 服务加载模型并分配程序句柄。保留 Apple 服务时，原生加载进程与使用句柄的评估进程可以不同。新增的 provider 路径按 macOS 27.3（26C5035r）的 ANEServices 10.203 和 `aned` 调用约定工作：

1. 具备 ANE 控制权限的 type 2 客户端以方法 2、3 提交 32 字节参数块。内核在提交任务内核对 3464 字节创建参数、232 字节结果和第二阶段附表。工作进程拿不到用户地址。只有下表三种固定的布局能通过[长度和索引检查](../../../../board/opd2515/package/Opd2515AneEnvelope.h)。
2. [HWX 身份校验](../../../../board/opd2515/package/Opd2515AneIdentity.h)覆盖程序段、权重、接口、源信息、符号和重定位记录。排除编译路径所在的 `LC_IDENT` 并归一化受其影响的偏移。只有与[已核实的完整身份](DetectorCatalog.h)匹配的程序才能绑定，不能靠模型名、大小或输出维度推断。
3. [兼容服务](OpdAneNative.hpp)从本机只读 TextRecognition 资源构建 OPD 计算图，核对每个过程的接口并返回对应符号表。方法 4 完成准备后，只允许对应 PID 和进程版本的 type 1 客户端评估。取消准备、销毁或关闭控制连接均撤销句柄。重新加载相同身份时，仅同一控制连接、同一进程版本可复用图和逐过程精度记录，包含已降级的结果。缓存不授予旧句柄或旧 IOSurface 的权限。
4. OPD 执行 `EXEC_GRAPH`，不执行 Apple 机器码。以下映射来自 26C5035r 的编译报告、同版 Mac 上 Vision 的实际请求和 OPD2515 的系统加载记录。每项均需单独验证交付结果。

| 系统程序 | 输入数 / 输出数 / 过程数 | 附表 | 实际接口 |
|---|---:|---:|---|
| `cr_td` 文字检测 | 1 / 7 / 1 | 8,160 B | 独立编译为 `main`，系统分段为 `main_ane`，输出名分别以 `@output` 和 `_ane@output` 结尾 |
| `cr_orientation` 方向、`cr_tr` Latin/Cyrillic | 44 / 22 / 22 | 106,920 B | 每个宽度各有图像和位置编码两个输入。W384 对应过程 12；实测输入按 25、24 提交，输出为 12。两块输入分配均多 64 B，不能把这些字节算作图像宽度 |
| `cj_v3` 中日文卷积段 | 61 / 61 / 61 | 256,200 B | `img_input → output.3`，只计算第 0 段。原生表在 60 种配置前增加 `0@default`（W100），W350 的过程号为 47。独立 XPC 的 60 项表保持原编号 |

方向和 Latin/Cyrillic 的系统 HWX 分别为 7,733,248 和 7,847,936 B。已核对源标记和本机 h13 编译的常量段（4,169,280 和 4,272,960 B）。中日文的 3,211,264 B 子网通过两次独立的 Apple 加载请求与系统程序比对。普通 Core ML 直接打开这些资源时缺少位置编码或输出声明，不能替代系统分段编译。其他系统版本、语言和模型需重新验证。

## 在 Mac 上离线验证

在同版 macOS、Apple Silicon 主机的项目根目录运行。测试只使用本机系统资源、匿名 XPC 和独立的 NPU 模拟服务。无需平板租约，不注册系统 ANE 端点。

```bash
a=tools/tablet/OPDNativeNPU/ane
bash "$a/test-system.sh"
bash "$a/test-procedures.sh"
bash "$a/test-models.sh"
```

- `test-system.sh`：用本机 ANECCompile 生成 h13s 检测程序，按编译器报告和系统模型元数据独立校验附表，再用真实 `_ANEModel` 检查索引。先走 HWX 创建、准备、跨进程执行、撤销和销毁，随后独立复测匿名 XPC 的模型加载路径。两条路径都传送 8 个 IOSurface 的访问权，每帧清除旧结果，检查乱序输出、64 字节回复和 13 个回调参数。拒绝被改动的常量、错误连接、错误所有者、旧进程版本和未准备的句柄。测试替代了 IOKit 传输和内核提供的进程版本，未调用系统 `aned` 或注册 Apple 服务。
- `test-procedures.sh`：检查 Latin/Cyrillic 和方向模型各 22 个过程的接口映射，执行宽度 128、192、384；检查中日文 `cj_v3` 的 60 项独立配置（执行 W450、W1000）与 61 项原生配置（执行 W350、默认 W100）。公开过程编号与内部图顺序独立；宽度与缓冲区不匹配时拒绝执行。
- `test-models.sh`：对照检测图和两个宽度的识别卷积段。以上日志中的 `sim=1` 均代表宿主机模拟；不代表 Hexagon 硬件执行，也不证明系统决定走 ANE。

## 构建系统套件

```bash
# 先保留不启用 ANE 的对照镜像，再打包同一内核的实验镜像。
bash scripts/build_and_audit.sh --npu --gpu-backend nativemetal --output out/hexagon/opd2515-npu.img
image=out/ane-compiled/opd2515-ane.img
bash scripts/build_and_audit.sh --npu --ane --gpu-backend nativemetal \
    --pack-and-audit-only --output "$image"
bash tools/tablet/OPDNativeNPU/ane/build-system.sh "$image"
```

`out/ane-compiled/kit/` 与旁边的 RAM 镜像按 build ID 配对。包含签名的服务、计数器、IOKit 诊断、合成图片工具和测试脚本，不包含独立识图应用或 Apple 模型。平板需另有[匹配的 NPU 服务](../README.md)。OPD 参考了 sqlsec 的 [IOKit 驱动](https://github.com/sqlsec/Snapdragon-Hackintosh/blob/eaa3489/tools/stage1-kc/native-cdsp/X1ECdspService.cpp#L2511-L2566)、ANE 接口与模型编译实现。上游的[启动配置](https://github.com/sqlsec/Snapdragon-Hackintosh/blob/eaa3489/config/unixnu.toml#L31)和[内核补丁](https://github.com/sqlsec/Snapdragon-Hackintosh/blob/eaa3489/patches/xnu-x1e/0016-x1e-preboot-mount-sip-and-vnodes.patch#L42-L56)使用了部分 SIP 例外，[安装器](https://github.com/sqlsec/Snapdragon-Hackintosh/blob/eaa3489/tools/cdsp-npu/ane_system/install-aned.sh#L30-L45)还会尝试持久停用原任务。不能据此认定完整 SIP 下可以替换服务。

## 先单独验证注册，不需要打开图库

在设备租约内核对 OPD2515 和 GBL，纯内存启动配对镜像并执行 `ane_ready`。确认桌面已登录、亮屏且开机满 90 秒。在平板的套件目录通过远程终端运行：

```bash
sudo bash native-session.sh check
sudo bash native-session.sh register
```

- `check` 只读。原厂两个服务都已注册时，应显示 `profile=provider`；只存在一个时停止。如果系统原本没有这两个服务，仅在具备端点注册权限的隔离开发环境使用旧的 `isolated` 配置。
- `register` 进行一次有界的实际注册和撤回。看 OPD 任务路径、服务进程 PID、两个 IOResources 值、Apple 任务的运行次数和 PID。记录同一窗口的串口 `rproc cdsp status`：`provider`、`stops` 各加 1，`publisherr`、`restoreerr` 不增加，结束后资源恢复且两个原任务仍注册。脚本不会启动识图程序或切换图库。
- `[opd-aned] iokit` 只列请求号、PID、类型、选择器及长度，需与 Apple 任务的 PID 对照。注册成功但没有请求时，不能认定 Apple 调用了驱动。出现 `bound` 时，依次核对方法 2、3、4 的 loader 和 owner。出现 `native-identity` 表示程序不在已知参考内；`native-changed` 表示两次身份不一致。串口的 `envelope`、`owner`、`image`、`metadata`、`writeerr` 能区分创建参数、进程、程序读取、附表及回写故障。

## 不切换图库，先测系统识字

仅做独立识字诊断时，在套件目录运行 `sudo bash native-session.sh vision`。脚本用桌面用户生成两张临时中英文样图，调用系统 VisionKit 连测 4 轮，逐张打印结果及测试前后的 NPU 计数，退出时撤回 provider。任一张文字不符都返回非零；第一张文字不符时仍检查第二张。

退出码只表示识字和脚本检查的结果。判断是否交付了 NPU 计算结果，需按同一请求号核对 `OPD_ANE done ... sim=0`、`eval ... served=NPU ok=1` 和 `accepted ... served=NPU source=system binding=hwx`，并核对调用 PID、计数和错误数。不要将这项诊断计入原生应用验收。

## 两个原生应用分别验收

1. 通过上面的注册检查后，记录固件版本、槽位和 build ID。若返回 `BLOCKED`，保留原因并停止，不切换图库。
2. 仅在系统允许测试服务注册且检查通过时，记下原图库，首次创建空白、非系统测试图库，不关联 iCloud；后续复测只复用这份仅含合成图的图库。远程运行 `sudo bash native-session.sh measure`，保留终端输出。测试工具不会替你切换图库。确认 `TEST` 后生成 8 张带随机编号的中英文合成图，临时注册本项目的服务。在 provider 配置下自动执行 4 轮 VisionKit 预热，然后在同一会话中提示打开应用。每个提示最多等待 4 分钟。
3. 保持「预览」在前台，依次打开 Preview 组前三张图，指针留在图上，等待每张图的实况文本检测完成。输入 `READY` 后才打开第 4 张，拖选中间一行，保存选区截图并按 ⌘C。保持应用在前台，在远程终端输入 `COPY`。再在「照片」的独立图库中仅导入 Photos 组前三张，逐张打开大图，重复上述步骤；第 4 张必须在第二个 `READY` 后单独导入并打开。工具只在确认后检查前台应用和新复制的文本是否一致，不记录剪贴板内容。
4. 核对第 4 张大图上的编号后再复制；导入不代表已选中，仍可能停在上一张。两款应用测试结束后，脚本会在同一注册会话内另起一个 VisionKit 进程复测两张图。前后任一识字阶段失败都会使整场返回非零。
5. 无论成功或失败，都要恢复原图库。脚本退出时注销自己临时注册的服务，移除临时服务文件；异常中断后核对本次选用的 OPD 任务不再注册。保留合成样图以便复核。检查串口 `rproc cdsp status`、`npu_health`、关键进程 PID、崩溃记录及 SMMU，要求没有新增异步错误、超时、进程重启、崩溃或 SMMU 故障。

**判据：** 每个应用各自需要原生选区、复制正确、当前样图的硬件计算和系统回包。检测器的实际 480×480 输入必须匹配本轮图上两排黑白标记；同一请求必须依次出现 `done sim=0`（HVX 或 HMX，DSP 时间为正）、`eval served=NPU ok=1` 和 `accepted served=NPU source=system binding=hwx`。旧隔离配置只接受 `binding=xpc`，不能作为 HWX 验收。另查计数起止平衡、完成数增加、错误数不变。首次三次按模型过程分别与 CPU 对照，仍交付 CPU 结果；下一次才允许交付 NPU 结果。错误、缓存命中未重新推理或标记不匹配，均不能计作硬件通过。该判据证明文字检测阶段使用 NPU，不能推断识别全图、所有语种或每个阶段都使用 NPU。

## 历史对照：独立应用与 IOKit

以下数据来自旧镜像，用于定位问题，不计入上述两个系统应用的验收。

**平板上使用：**在装有 OPDNativeNPU 的 OPD2515（macOS 27.3，26C5035r）上，亮屏并等开机满 90 秒。双击 `OPDLiveText.app`，点击“打开图片…”，然后拖选图中文字或点击“复制全文”。也可用“打开方式”交给这个应用。只需 `--npu` 镜像和 [匹配的守护进程](../README.md)，不需要切换 Apple 服务。

应用直接将系统的 `cr_td` 检测网络送到 Hexagon，按 NPU 输出的文字热图截取一个包围全部检测区域的矩形。VisionKit 对这块图像执行原生识别和选取。检测分数用 CPU 对照，未找到文字或 NPU 不可用时会提示，不会悄悄改用整图。小字、旋转文字和很长的图可能被漏检；应用内显示的是裁剪后的区域。检测和 CPU 对照都计入实际开销。

### OPD2515 实测（2026-12-27）

macOS 27.3（26C5035r），RAM 内核 `0e1617b5-222155fa`，ColorOS 17.0.0.104(CN01) 的 `_a` 固件，计算模块 ABI `0x0001001d`，SIP 开启。对照只使用两张合成样图，不能据此推断其他照片的识别率或提速比例。

| 路径 | 实测结果 |
|---|---|
| VisionKit 直接识别整图 | 中英文 2/2 正确；NPU 完成数 4 → 4，Core ML 列出 CPU 和 Adreno GPU |
| 应用先调用 NPU 做文字定位，再调用 VisionKit | 两张图各两次，4/4 正确；NPU 完成数 4 → 8，错误 0。原图为 1300×630，检测区分别为 689×536 和 418×536 |
| 独立 IOKit 客户端 | 4 次异步回调均匹配。前三次校验，第四次由 NPU 提供 `cr_td` 的 7 个输出，最低余弦相似度 0.9999478，最大相对 L2 0.0129916 |
| IOKit 与 GPU 健康检查 | 4 次请求均完成，49 次读、49 次写；拒绝、超时、过期回包、GPU lost、SMMU 错误均为 0 |

另外在原 NPU RAM 内核 `0e1617b5-a21d9aa4` 上单独对照了 `cr_td` 和 `cj_v3` 卷积段。三个图都由平板上的 DSP 完成，耗时分别为 291.844、48.071、95.672 ms；不含完整的识字流程。检测图采用逐输出阈值，包括高动态范围热图的相对误差检查，详见 [X1EAneCompare.hpp](X1EAneCompare.hpp)。

### 重新打开应用

在带原 NPU 服务的另一份 RAM 内核 `0e1617b5-03845f47` 上，用三个独立进程各识别两张图。修复前，已导出的 DMA 页尚未回收时，申请工作区会得到 `EAGAIN`，导致第二个测试进程退出。修复后，第三个进程遇到同一情况，等服务就绪后重新申请 23,482,240 字节成功。6 次识别均通过，完成数 1179 → 1185，错误数保持为 0。随后用应用打开会议样图，完成数变为 1186，实际拖选了“广州图书馆”。该版只依赖 NPU 服务，未经过 ANE 系统后台任务。

## 分开验证文字识别、计算图和系统调用

在 Mac 上从项目根目录构建。保留同一套 PNG 贯穿测试；预期文本来自绘图时的字符串，不依赖首次 OCR 输出。

```bash
a=tools/tablet/OPDNativeNPU/ane
kit=out/LiveText
bash "$a/build-live-text.sh" "$kit"
bash "$a/build-model-check.sh" "$kit"
bash "$a/build-io-check.sh" "$kit"
bash "$a/build-viewer.sh" "$kit"
bash "$a/build-aned.sh" "$kit"
cp "$a/test-reopen.sh" "$a/README.md" "$kit/"
# 首次生成；后续测试复用同一份图片
"$kit/opd-live-text" "$kit/fixtures" generate
```

将套件目录传给平板的图形登录用户。使用 [NPU 测试镜像和守护进程](../../../../docs/CDSP_NPU.md)，亮屏、开机满 90 秒后，在平板套件目录执行：

```bash
./opd-ane-count
./opd-live-text fixtures 1
./opd-ane-count
./opd-region-check fixtures 2
./opd-ane-count
./opd-ane-check
```

- `opd-live-text` 只调用 Apple 的 `VisionKit.ImageAnalyzer(.text)`。每次都要求完整中英文文本一致，忽略空白和换行。它不链接 OPD NPU 客户端。成功识别并不能说明用到了 Hexagon。
- `opd-region-check` 复用应用的检测和裁剪代码，调用原生 VisionKit 并逐字检查结果。日志中的 `box` 为左上原点的 x、y、宽、高。两张图应该有不同的检测框；`sim=0` 才是硬件执行。
- `opd-ane-count` 连接真实守护进程，读取模块版本和累计计数，不提交计算图。计数是全局的，测试期间关闭其他 NPU 工作负载。
- `opd-ane-check` 直接读取该机 TextRecognition 自带的模型。检测网络 `cr_td` 检查七个输出，`cj_v3` 只测试从输入到首次批次转置的卷积段，宽度为 450 和 1000。将输出逐项与 CPU 对照。该程序不经过系统 ANE 服务。
- 在套件中运行 `bash test-reopen.sh .`，依次启动三个独立的识别进程。直接导出给旧进程的页不会分配给新进程；可用空间不足时 `opd-npud` 会回收 DSP 进程。在此期间分配返回 `EAGAIN`，客户端在服务恢复就绪后只重新申请一次缓冲区，不重提计算图。
- 宿主机可用 `bash tools/tablet/OPDNativeNPU/ane/test-models.sh` 做同源模拟。返回的 `sim=1` 只用于验证模型编译和数值，不是硬件证据。

## 独立验证 ANE 驱动

在设备租约内按[项目测试流程](../../../../docs/DEV_WORKFLOW.md)操作。构建时不持设备锁。设备须确认是唯一的 OPD2515，GBL Fastboot 的 product 为 `canoe`。

```bash
bash scripts/build_and_audit.sh --npu --ane --gpu-backend nativemetal --output out/opd2515-ane.img
bash scripts/boot_and_probe.sh out/opd2515-ane.img out/ane-boot.log --probe ane_ready
```

`ane_ready` 只读取设备状态。开机满 90 秒、亮屏后，在套件目录运行 `./opd-ane-count` 确认 NPU 就绪，再用 `sudo ./opd-ane-io-check` 独立验证新驱动。该程序只使用自己的图、图像和 IOSurface；通过真实 IOKit 异步请求验证七个乱序输出、回调和 CPU 精度门控，不向系统注册 Apple 的服务名。它与原生 VisionKit 测试是两个独立的证据。

## 旧版 VisionKit 回归实验（不属于系统套件）

`trial.sh` 仅适用于已有相应服务管理权限的隔离测试机。SIP 开启或状态未知时直接停止。本机实测系统拒绝了服务切换（launchctl 150），原有服务保留。不要为此改变系统安全设置。在允许实验的环境，脚本要求桌面已登录、保持亮屏且没有其他图像分析任务。它会在本次测试窗口中临时卸载 macOS 的两个 ANE 任务，运行仅接受系统媒体分析服务的兼容程序。其他应用在此期间不能使用原 ANE 服务。脚本不写 launchd 禁用配置、不安装自启任务；退出时卸载测试任务并恢复原先加载的 Apple 任务。如果异常中断且未看到恢复确认，重启回原启动项并核查 `launchctl print system/com.apple.aned` 和 `launchctl print system/com.apple.aneuserd`。

首次执行的计算结果不直接交给系统。每个模型过程分别做三次 CPU 对照，通过后才允许后续请求使用 NPU 输出。数值不一致的过程继续使用 CPU。独立测量窗口要求：

1. 换一个进程重新调用 VisionKit，两张图片的识别结果正确。
2. 同一请求和模型对应真实的 `OPD_ANE done ... sim=0` 与 `served=NPU ok=1`。CPU 校验阶段产生的 DSP 计数不算交付。
3. `npud` 完成数增加，没有新增计算错误，关键服务没有重启。串口 `rproc cdsp status` 提供 ANE 排队、完成、读写及拒绝计数；最后用 `scripts/probes/npu_health.steps` 检查 GPU、CDSP 和 SMMU。

## 实现边界

`ANEDriver` 和 `H11ANEIn` 处理系统请求；独立的 `Opd2515AneBridge` 供管理员服务取单。内核只保留调用任务有权使用的 IOSurface，按在途请求检查输入、输出及写入方向。服务将 MIL 或 Espresso 转译为现有的 `EXEC_GRAPH`，通过普通 NPU 客户端运行，不另开 FastRPC 进程。这里没有把所有 Core ML 应用切换到 NPU。

编译器、对照逻辑及接口布局改编自 [sqlsec/Snapdragon-Hackintosh eaa3489](https://github.com/sqlsec/Snapdragon-Hackintosh/tree/eaa3489/tools/cdsp-npu)，适用许可见 [LICENSE.sqlsec](../LICENSE.sqlsec)。系统模型只在运行设备上读取。
