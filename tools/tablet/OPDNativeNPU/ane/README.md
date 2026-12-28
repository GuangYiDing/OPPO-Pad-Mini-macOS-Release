# OPD2515：在「预览」和「照片」中验证原生实况文本

在 26C5035r 的 RAM 测试镜像中，先用 `native-session.sh check` 核对环境，再按目的选一次会话：`vision` 只测中英文合成图，`measure` 会先运行同样的整图测试，再分别验证「预览」和「照片」选字复制。请勿在同一次开机中反复切换 provider，系统进程可能仍保留上一轮的模型句柄。

[准备内核与计算套件](../../../../docs/CDSP_NPU.md) · [构建系统套件](#构建系统套件) · [应用验收](#两个原生应用分别验收)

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

将套件目录传给平板的图形登录用户。独立应用的检测器直接调用 NPU，但裁剪后的识别仍依赖 VisionKit。此处使用只开启 `--npu` 的[对照镜像和守护进程](../../../../docs/CDSP_NPU.md)，不要在开启 `--ane` 却未注册 provider 的环境中验证，后者可能返回空文本。亮屏、开机满 90 秒后，在平板套件目录执行：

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

## 实现边界

`ANEDriver` 和 `H11ANEIn` 处理系统请求；独立的 `Opd2515AneBridge` 供管理员服务取单。内核只保留调用任务有权使用的 IOSurface，按在途请求检查输入、输出及写入方向。服务将 MIL 或 Espresso 转译为现有的 `EXEC_GRAPH`，通过普通 NPU 客户端运行，不另开 FastRPC 进程。这里没有把所有 Core ML 应用切换到 NPU。

编译器、对照逻辑及接口布局改编自 [sqlsec/Snapdragon-Hackintosh eaa3489](https://github.com/sqlsec/Snapdragon-Hackintosh/tree/eaa3489/tools/cdsp-npu)，适用许可见 [LICENSE.sqlsec](../LICENSE.sqlsec)。系统模型只在运行设备上读取。
