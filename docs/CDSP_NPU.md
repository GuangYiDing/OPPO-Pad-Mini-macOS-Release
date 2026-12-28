# OPD2515：在 RAM 镜像中启用 Hexagon

默认启动不启用 NPU。要让自己的程序调用 Hexagon，使用 `--npu` 构建测试镜像，再配对[本机计算套件](../tools/tablet/OPDNativeNPU/README.md)。若要验证系统实况文本，再加 `--ane`，并在平板上临时注册[文字识别服务](../tools/tablet/OPDNativeNPU/ane/README.md)。两者都需要指定独立输出文件。

| 入口 | 可以验证什么 | 成功依据 |
|---|---|---|
| `--npu` | CDSP 固件、FastRPC、DMA、HVX/HMX 和计算图 | 真实设备返回的后端、计算计数和 CPU 对照值一致 |
| `--npu --ane` | 系统文字检测、方向、Latin/Cyrillic 和中日文识别卷积段 | 原生请求命中已核对的 HWX，日志为 `sim=0`、`served=NPU`，能识别对应的合成文字 |

ANE 兼容层只支持 26C5035r 上核验过的模型与过程。它不执行 Apple 指令，也不自动加速任意 Core ML、Metal 或 MPSGraph 程序。仅看到设备名称、GPU 正常或识别结果正确，均不足以证明使用了 Hexagon。

## 构建和启动

先按[编译指南](BUILD_FROM_SOURCE.md)准备 OPD2515 工作区。在项目根目录执行：

```bash
bash scripts/build_and_audit.sh --npu --output out/hexagon/npu.img
bash scripts/build_and_audit.sh --pack-and-audit-only --npu --ane \
  --gpu-backend nativemetal --output out/hexagon/ane.img
bash tools/tablet/OPDNativeNPU/ane/build-system.sh out/hexagon/ane.img
```

第一条沿用默认图形后端。第二条复用同一内核，显式选择仓库固定的 NativeMetal。打包器核验板级 ADT 已完整保留 CDSP 和设备树的物理范围，只修改临时副本的启动参数。若缺少保留区，请重新构建载荷，不要手工改地址。

在独占启动租约内确认唯一目标是 OPD2515 的 GBL Fastboot，通过 `bash scripts/check_prereqs.sh` 后，选用一条命令做纯内存启动：

```bash
bash scripts/boot_and_probe.sh --probe cdsp_survey out/hexagon/npu.img out/hexagon/npu.log
# 或启动系统文字识别版本
bash scripts/boot_and_probe.sh --probe ane_ready out/hexagon/ane.img out/hexagon/ane.log
```

`survey=PASS` 只证明固件布局和资源可用。登录桌面并保持亮屏，等开机满 90 秒后，先运行直接诊断，再使用普通客户端。已经安装 `opd-npud` 且服务持有设备时，请勿同时使用独占诊断。系统识字验证须让同一 provider 贯穿测试；结束后撤销临时注册，恢复原图库和原启动环境。

## 准备计算套件

在 Apple Silicon Mac 上使用 Xcode、带 Hexagon V81 后端的 LLVM 和 LLD。`HEXAGON_CLANG`、`HEXAGON_LD` 可指定工具路径。以下三种构建方式任选其一：

```bash
# 仅编译开源部分，输出 out/OPDNativeNPU/，不连接设备
python3 scripts/build_native_npu.py
# 本机已有这台 OPD2515 的原厂 shell，输出 out/OPDNativeNPU-local/
python3 scripts/build_native_npu.py --shell capture/fastrpc_shell_unsigned_3
# 或在 ColorOS 下用授权的 USB ADB 从同一台平板读取该文件并构建本机套件
python3 scripts/build_native_npu.py --adb
```

若文件仅对 root 可读，需先确认平板已授权，再显式加 `--root`。若输出目录仍有旧版工具，新套件放在其下的 `npu4/`，请按构建脚本打印的目录复制。脚本只读取机型和指定文件，校验 ELF32、Hexagon 架构和可执行加载段。专有文件仅用于本机，不进入启动镜像或仓库。请在进入 GBL **之前**准备好本机套件。

## 平台休眠与唤醒

系统首次通知将要休眠时就停止接收任务，取消前台调用和反向监听，用独立控制页发出 RELEASE，撤销 User PD 路由并同步 TLB。休眠时等待 RELEASE 最多一秒；未确认时保留 FAULT 路由。已取消的调用稍后返回时不能碰新会话的 DMA。CDSP 启动时借用的电源投票在交接或启动失败时归还。逐项确认，重试未确认项，不重复扣减共享的 CE0 引用。若出现 `[npu] sleep drain incomplete`，保存串口记录：`votes` 位 0/1/2/3 依次表示待撤销的 load_state、CE0、CO0/XO、供电轨；另查 `fenced` 和 `quarantine`。系统原有的 RPMh 休眠表、95 °C 硬件限制和 30 秒看门狗不变。原厂 CDSP 只定义了停止位，休眠不发停机指令。

看到 `[npu] sleep drained` 后，检查平台休眠统计和电池电流。若系统仅进入 DarkWake 而未真正休眠，在图形界面恢复或通知满 45 秒时结束此次休眠准备。唤醒或撤销休眠时，尚未启动的 CDSP 保持冷态；已经使用的链路先复查 SMP2P、GLINK、Root PD 路由并重新查询能力，刷新温度样本后才接受新任务。检查串口 `[npu] wake check=PASS online=1`；若显示 `OFFLINE`，保存日志并改用 GPU。旧客户端需关闭失效会话，重新连接、分配并载入计划。

CDSP 启动时通过共享电源管理器请求 MXC；交接后仍保留相机和视频需要的等级。计算前后在独占交互租约内运行 `python3 scripts/usb_console.py --strict-exit --script scripts/probes/npu_health.steps`，检查 `online=1`、`quarantine=0`、`fenced=0`、`timeout=0`、`lost=0` 和 `smmu_err=0`。若出现隔离或围栏，不再复用本次会话。

## 板级依据

本机 `vendor_boot_a` 中 `qcom,alorp`、`qcom,msm-id = <727 65536>` 的基础设备树将两段内存标记为 `no-map`。地址区间均为左闭右开。

| 镜像 | 物理范围 | 容量 | PAS |
|---|---|---:|---:|
| `cdsp.mdt` | `0x9d700000..0x9f000000` | 25 MiB | 18 |
| `cdsp_dtb.mdt` | `0x9f000000..0x9f080000` | 512 KiB | 37 |

`remoteproc-cdsp@26300000` 的 SMEM PID 和 IPCC client 均为 5。SMP2P 收/发 item 为 94/432，信号为 2；GLINK 信号为 0。`slave-kernel` 的 bit 0/1/2 对应 fatal/ready/handover。FastRPC 通道名与传感器使用的 ADSP 相同，但属于另一条 GLINK 链路；不能沿用 ADSP 的上下文或映射。

原厂 Android 上可见 `26300000.remoteproc-cdsp`、`/dev/fastrpc-cdsp`、`/vendor/lib64/libcdsprpc.so` 和 `/odm/lib64/libQnnHtpV81Stub.so`。V81 是原厂用户态提供的 HTP 目标，驱动原样报告架构字段，不丢弃高位。

原厂实现：[OPPO Alor PAS 配置](https://github.com/oppo-source/android_kernel_oppo_sm8845/blob/oppo/sm8845_b_16.0_pad_mini/drivers/remoteproc/qcom_q6v5_pas.c#L3131-L3146)、[总线关系](https://github.com/oppo-source/android_kernel_oppo_sm8845/blob/oppo/sm8845_b_16.0_pad_mini/drivers/interconnect/qcom/alor.c#L2805-L2811)、[XO 时钟](https://github.com/oppo-source/android_kernel_oppo_sm8845/blob/oppo/sm8845_b_16.0_pad_mini/drivers/clk/qcom/clk-rpmh.c#L955-L959)。[X Elite 的实现](https://github.com/sqlsec/Snapdragon-Hackintosh/tree/eaa3489/tools/stage1-kc/native-cdsp)可参考协议分层，但它使用不同的内存范围、IPCC client 与固件。

### 复核其他版本的原厂布局

`tests/test_firmware_memory.py` 记录了 16.0.8.310(CN01) 的保留区。该版的两段地址与 17.0.0.104(CN01) 相同；这只能验证内存布局，不能证明两版的 MDT 段表或真机行为相同。已在 17.0.0.104(CN01) 的 `_a` 槽上通过启动探针核对两个镜像的放置。

在本机有对应版本的原始 modem 分区时，可直接回放真实 MDT。以下命令只读本地镜像，使用同一套固件解析及 CDSP 放置校验。不要将分区镜像提交到仓库。

```bash
mkdir -p out
cc -std=c11 -DOPD_HOST_TEST=1 -Itests/host_shims -Iboard/opd2515/package \
  tests/fw_loader_replay_host_test.c board/opd2515/package/Opd2515Firmware.c \
  board/opd2515/package/qcom/{FatVolume,QcomMdt}.c -o out/fw-replay
out/fw-replay --slot a --real-part modem_a=capture/modem_a.img \
  --open modem:cdsp --open modem:cdsp_dtb
```
