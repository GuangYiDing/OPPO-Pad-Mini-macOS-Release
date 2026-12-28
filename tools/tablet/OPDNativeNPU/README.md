# OPDNativeNPU：直接调用平板的 Hexagon

使用 [ABI 2 测试内核](../../../docs/CDSP_NPU.md) 和同版套件。普通程序通过 Mach
服务使用 NPU；管理员诊断工具直接独占驱动。先做直接诊断，再安装服务。
`info` 仅读取内核状态，启动参数为 `opd-npu=1` 时，首次计算前 `link=0` 正常。

## 准备和验证

在 Apple Silicon Mac 的项目根目录执行：

```bash
python3 scripts/build_native_npu.py --shell capture/fastrpc_shell_unsigned_3
```

脚本把这台平板原厂固件中的 `fastrpc_shell_unsigned_3` 放进本机
`out/OPDNativeNPU-local/dsp/`，与 `libopd_npu_skel.so` 同级。不要改名替换为 Android
的 ARM64 Stub 或其他型号的 shell。原目录已有 ABI 1 工具时，构建脚本输出到
`out/OPDNativeNPU-local/npu4/`。只把打印出的套件目录传到自己的平板。
在平板对应目录里运行：

```bash
sudo ./opd-npu info
sudo ./opd-npu test ./dsp
sudo ./opd-npu bench ./dsp latency
sudo ./opd-npu bench ./dsp
```

`latency` 测量空调用，按空闲、活动、撤票后三种状态列出提交、唤醒和两项合计的中位数与 P95（微秒）。`wake_zero` 统计唤醒时间为零的样本，可能没有观测到对应门铃。

常规验证只走 DSP 向量和标量路径。它分别核对 Echo、HVX 整数加法、FP16
矩阵乘法、带偏置的向量矩阵乘法、权重分块打包、普通卷积、深度卷积、
Add → ReLU 计算图及量化算子。结果逐元素与独立 CPU 计算比较，每个计算
还检查 DSP 返回的完成次数与实际后端。图计时会检查算子数和分项总和。
VTCM 不可用时，仍会检查外部内存图，VTCM 专项返回不支持。

HMX 是独立的显式实验，涉及实际矩阵指令。确认设备和固件匹配并保存工作后，
才运行 `sudo ./opd-npu hmx ./dsp`。它要求完成一次 32×32 FP16 矩阵乘法，
且后端是 HMX；不会把 HVX 结果作为替代。

退出码：`0` 全部通过，`1` 运行或核验失败，`2` 专项能力不可用，`64` 参数错误。
每次以 `RESULT PASS` 或 `RESULT FAIL` 结束。通信超时后停止使用该会话；
保存串口 `rproc cdsp status`。若 `fenced=1`（未确认 RELEASE）或 `quarantine=1`
（无法证明 DMA 已撤销），本次开机只用 GPU，重启平板后才能再次使用 NPU。
仅在 `online=1` 且上述两项均为 0 时才可用新连接重试。
CPU 参考计算只验算结果，库没有 CPU 代算路径。

## 重放 Metal 计算图

在套件目录下创建 `metal-plans/`，将同名的 `.plan` 和 `.spans` 放入其中。
按 `.spans` 的原始行号（从 1 开始），为每个输入或常量提供 `名称.N.bin`，
为每个可见输出提供连续 FP16 格式的 `名称.N.ref`。临时区只占一个行号，不需要文件。
例如，若第 4、5 行都是输出，则分别读取 `example.4.ref` 和 `example.5.ref`。

```bash
sudo ./opd-npu bench ./dsp plans-hvx example  # 仅用 HVX 执行矩阵和卷积
sudo ./opd-npu bench ./dsp plans example      # HMX 专项通过后，自动选核
```

名称不带路径或扩展名；省略时运行十个内置计划。预热一次后，按三次同步调用的
墙钟耗时选取中位数，报告对应的 `dsp_us` 和逐算子耗时，以及卷积形状、核大小和步长。
每个输出单独报告 `span`、余弦相似度和相对 L2 误差；全部输出均有限、余弦相似度
至少 0.9995 且相对 L2 误差不超过 1% 才通过。

## 守护进程与普通客户端

亮屏且开机满 90 秒后再测试。单独运行 `sudo ./opd-npu bench ./dsp hmx`
可核验矩阵专项边界。`sudo ./opd-npu bench ./dsp raw` 单独测量向量核，
仅在已批准 HMX 且直接矩阵验算通过后，才运行 `sudo ./opd-npu bench ./dsp raw-hmx`。每个用例报告最大误差、算子、提交、DSP、唤醒时间（微秒）。
通过向量与所需矩阵检查后，在平板套件目录执行：

```bash
sudo bash install.sh
/usr/local/libexec/opd-npu/opd-npu stress
# 结束测试、恢复之前的文件和服务加载状态
sudo bash uninstall.sh
```

安装到 `/usr/local/libexec/opd-npu`，由系统 launchd 的 `org.opd2515.npud`
按需启动，备份在 `/var/db/org.opd2515.npud.previous`。再次安装前先卸载。
`stress` 顺序开关 50 个会话，观察到任务执行后终止测试子进程，再并发验算两个客户端，
核对会话、图、区域、字节、完成与错误计数。测试时不要运行其他 NPU 应用。
服务占有 IOKit 期间不能同时做管理员直接诊断。

第一次打开客户端就会请求启动。即使客户端读到 STARTING 后马上关闭，守护进程仍会在最后一次
Open 或会话 Info 后的 10 秒内继续尝试；温度、电量和开机时间限制仍然生效。

方法 15 的临时区标记由守护进程在验证后的私有计划中生成。只有标为
`OPD_NPU_SPAN_SCRATCH` 的中间区可供级联跳过写回；所有 `OUT` 都会写入。
首次执行也使用此标记，与后续调用才启用的缓存维护掩码无关。

守护进程要求模块 ABI `0x0001001d`，将 ACTIVE、计算和统计合并为一次 RPC。加载时核对
SYS_INFO，若日志出现 `rejecting DSP module`，按日志中的实际版本与所需版本核对套件，
请勿混用旧模块。请整体更新套件和客户端，并使用带
`OpdNpuInvokeTail` 的内核，以支持占满 15 个跨度的图和区分未提交的请求。直接共享的页
释放后不再转交其他客户端；没有活动区域且空间不足或空闲 30 秒后才在后台回收 User PD。
`/var/log/opd-npud.log` 在每个 User PD 首次使用 direct 或 copy 时各记录一次，重复的调用错误最多记录十次。

普通应用编入 `include/opd_npu_client.cpp`，使用同目录的 `opd_npu_client.h`。
`open` 后通过 `get_info` 确认 READY，再分配、填写输入和常量、载入私有计划、
按截止时间运行、释放。一个客户端最多 64 个区域、64 张图。临时区排在输入侧，
外部缓冲区共不超过 15 个，偏移必须按 128 字节对齐。释放区域会卸载引用它的图。
排队过期、同一客户端正在调用或后台更换 User PD 时返回 EAGAIN，本次使用 GPU，保留已载入的图。
图计算约满 1.5 秒时，DSP 会在算子或矩阵分块边界主动退出。守护进程将模块返回的
`OPD_NPU_GRAPH_BUDGET`（-9）映射为 ENOTSUP；本图改走 GPU，其他图可继续使用同一会话。
只有已提交到 DSP 且未按时收到回包才返回 ETIMEDOUT。EPIPE 表示通信中断。
这两种情况都需关闭失效会话。休眠会撤销旧会话，包括已取消的休眠；恢复后须重新连接、分配区域并载入计划。不要改写已载入的常量。

## 在 Mac 上验证 IPC

在项目根目录运行（需要用户会话允许本地 Mach 服务注册）：

```bash
bash tools/tablet/OPDNativeNPU/daemon/build-sim.sh out/npu-sim
out/npu-sim/opd-npud --simulate
# 另一个终端：ASan + UBSan 和 TSan 各自启动独立服务
nice bash tests/npu_daemon.sh
```

模拟客户端编译时加 `-DOPD_NPU_SIMULATOR=1`。默认服务名为
`org.opd2515.npud.sim`；可在两端指定相同的 `OPD_NPU_SERVICE`。模拟进程可设
`OPD_NPU_FAULT=cold|paused1s`，使首次 Open 后一秒内分别报告 STARTING 或 PAUSED，随后加载模块。
另可设为 `eagain|eio|delay|corrupt`，分别模拟拒绝、失败、回包延迟一秒、错误输出。
正式版本不读取这两个变量。Mac 运行同源可移植计算模块，不能验证平板的 DMA、
HVX、HMX 或性能。实机已验证的范围见 [硬件记录](../../../docs/CDSP_NPU.md)。
`OPD_NPU_SIM_BUDGET_MS` 可放宽模拟器的 1.5 秒计算上限：CPU 模拟远慢于 DSP，比较大图结果时需要它。

## 管理员直接调用

头文件在 `include/`，库为 `libOPDNativeNPU.dylib`。连接仅限管理员，
同一时间只允许一个用户进程。一个会话内的前台调用串行执行，不必每次重建
User PD；调用者在所有计算完成后关闭会话。以下示例传入 128 字节对齐长度的
整数向量，指针本身不需要特殊对齐。

```c
#include <opd_npu.h>

opd_npu_status add32(opd_npu_session *session, const int32_t *a,
                     const int32_t *b, int32_t *out) {
    opd_npu_input inputs[] = {{a, 128}, {b, 128}};
    opd_npu_output output = {out, 128};
    return opd_npu_invoke(session, X1E_NPU_SKEL_METHOD_HVX_ADD,
                          inputs, 2, &output, 1);
}
```

调用 `opd_npu_open("./dsp", &session)` 和 `opd_npu_close(session)` 管理生命周期。
若返回值 `domain != OPD_NPU_OK`，按 `domain` 区分系统、IOKit、DSP、加载器
或协议错误；`detail` 保留原错误码。计算图参数 0 为计划，后续输入紧邻输出，
外部张量的 `ext_idx` 从 1 开始。精确的数据形状见 [诊断程序](opd-npu.cpp)。

反向文件服务只接收宿主在创建 User PD 前加载的只读快照，不会根据 DSP 消息
打开宿主路径。平板加载器首先通过方法 31 的扩展选择器 36 请求可映射的文件描述符。
服务对已收录的只读文件返回 `0x14`，让加载器改用普通文件流；这项返回本身不是
加载失败。`./` 只可作为文件名前的单个虚拟前缀，不接受子目录或路径穿越。除算子模块外，允许同目录中的 Hexagon ELF 依赖仅有
`libc++.so.1`、`libc++abi.so.1`、`libc++.so`、`libc++abi.so`、
`libgcc.so`、`libgcc_s.so.1`、`libc.so`、`libm.so`。不接受符号链接或多重硬链接。

## 来源

FastRPC 反向调用处理、算子线格式及部分 Hexagon 实现参考或改编自
[Snapdragon-Hackintosh eaa3489](https://github.com/sqlsec/Snapdragon-Hackintosh/tree/eaa3489/tools/cdsp-npu)。
Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors.
各源码文件标注适用的 SPDX 许可，套件附带 `LICENSE.sqlsec` 和 `BSD-2-Clause-Patent.txt`。
