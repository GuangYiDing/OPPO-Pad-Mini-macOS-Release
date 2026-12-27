# SwitchToMac（切到 macOS）

专为 **OPPO Pad Mini (`OPD2515`)** 安卓 + macOS 双系统用户打造的轻量级原生安卓工具。  
装好之后，在安卓桌面点一下图标就能**自动重启并直接进入 macOS**——**不用插电脑，也不用狂按音量键进启动菜单**。

> **Lightweight Android → macOS 0-button switcher for OPPO Pad Mini (`OPD2515`) dual-boot.**  
> Tap once in ColorOS to reboot straight into native macOS — no PC and no volume-button timing required.

---

## 一、使用前准备

1. 平板已完成 **OPPO Pad Mini (`OPD2515`)** 原生 macOS 双系统刷入；
2. 安卓系统（ColorOS）已获取 **Root 权限**（KernelSU / Magisk 均可）。

---

## 二、三步快速上手

### 第 1 步：安装 App
- **直接安装**：下载预编译的 `SwitchToMac-v2.0.apk`（可在仓库的 **Releases** 页面下载），在平板上直接点击安装；
- 或用电脑通过 ADB 安装：
  ```bash
  adb install -r SwitchToMac-v2.0.apk
  ```
- 安装完成后，桌面会出现图标 **`切到 macOS`**。

### 第 2 步：授予 Root 权限
- 首次打开 **`切到 macOS`**，在弹出的 KernelSU / Magisk 授权提示框中点击 **「允许」**；
- 如果不小心点了拒绝：打开 **KernelSU 管理器 → 底部「超级用户」→ 找到 `切到 macOS`（`com.opd2515.switchtomac`）→ 开启 Root 授权**，然后重新打开 App。

### 第 3 步：一键切换到 macOS
- 打开 App 后，界面会自动执行 **4 项安全检测**；
- 确认 **4 项全部显示绿色通过** 后，点击底部按钮 **「立即切换到 macOS」**；
- 平板会自动写入默认启动项、完成 SHA-256 校验并重启，**全程无需按任何实体按键**，十几秒后直接进入 macOS。

---

## 三、界面 4 项安全检测说明

如果点击切换前发现某一项不是绿色，可按下面对应排查：

| 检测项 | 正常状态 | 异常处理 |
|---|---|---|
| **1. Root 权限** | `uid=0` 已获取 | 在 KernelSU / Magisk 中给本 App 开启超级用户权限后重试 |
| **2. `efisp` 分区与 `BDS.efi`** | 分区大小合法且头部为 `MZ` | 说明双系统引导未就绪，请先确认 `BDS.efi` 已正确刷入 `efisp` |
| **3. `unixnu_esp` 与引导文件** | `p17`、`UniXNU.efi`、`ABL_normal.efi` 均存在 | 检查双系统安装是否完整，确保 `persist/efisp/` 下文件未缺失 |
| **4. 当前默认启动项** | 显示当前为 `Normal Boot` 或 `macOS 27.3` | 仅作状态展示，不论当前是哪项均可直接切换为 macOS |

---

## 四、如何从 macOS 切回安卓？

- 在 macOS 打开 **OPPO Pad 控制中心 → 电源与系统 → 双系统重启 →「重启到 Android」**（或直接点苹果菜单重启）；
- 如果当前平板刷的是原版 `BDS.efi`（未含 `0x3e` 补丁），请在重启黑屏阶段按住平板 **音量上键（Vol+）**，看到 `Entering Boot Menu` 后松手，选择 **`Normal Boot`** 即可回到 ColorOS；
- 如果后续已更新支持 `0x3e` 补丁的 `BDS.efi`，点击「重启到 Android」即可免按键直进安卓。
- 回到安卓后，下次想再切回 macOS，直接点桌面 **`切到 macOS`** 即可再次免按键直进。

---

## 五、工作原理与安全性

`SwitchToMac` 严格遵循 `gbl_root_canoe` 的 `SuperFbStore` 规范，**绝不修改 `BDS.efi`、`boot_a`、`abl`、`xbl` 或系统分区**：

1. **前置只读体检**：校验 Root 权限、`/dev/block/by-name/efisp` 大小（`>= 1 MiB` 且 4096 字节对齐）、块 0 的 PE/EFI `MZ` 魔数，以及 `unixnu_esp`、`UniXNU.efi`、`ABL_normal.efi` 存在性；
2. **安全读-改-写（4096 B RMW）**：读取 `efisp` 的最后一个 4096 字节块（`lastBlock = efispSize / 4096 - 1`），**完整保留 `[0..2047]` 和 Slot 1（`SFB_STORE_CUSTOM`, `[3072..4095]`）**，仅将 Slot 0（`SFB_STORE_DEFAULT`, `[2048..3071]`）更新为 `SFB1||\efisp\UniXNU.efi|macOS 27.3`（NUL 补齐）；
3. **强制 SHA-256 回读校验**：使用 `conv=notrunc` 写回并 `sync` 落盘，随后立即回读该 4096 字节块计算 SHA-256，**确认与预期 100% 一致后才执行 `svc power reboot || reboot`**。

---

## 六、常见问题（FAQ）

- **Q：第一次使用还需要按音量键进 Boot Menu 吗？**  
  **A：不需要。** 只要平板已经刷好双系统，装上本 App 并授予 Root 权限，第一次就能直接 0 按键切进 macOS。
- **Q：会弄坏引导分区或变砖吗？**  
  **A：不会。** 程序仅改写 `efisp` 末尾预留给 `SuperFbStore` 的 1024 字节启动项记录，与手动在 Boot Menu 里切换默认项写入的数据完全一致，且带有前置体检和写入后 SHA-256 校验。
- **Q：点击切换后提示失败怎么办？**  
  **A：不会强行重启。** 界面会直接显示具体失败原因（通常是未授 Root 权限），按提示修复后再点即可。

---

## 七、开发者：单元测试与自行编译（Build & Unit Test）

本工具为纯原生 Java + Android SDK 构建，零第三方依赖、无需 Gradle：

```bash
# 1. 运行宿主机单元测试（需要 Java 11+）
mkdir -p /tmp/stm-test && javac --release 11 -d /tmp/stm-test \
  src/com/opd2515/switchtomac/EfispStore.java test/EfispStoreTest.java
java -cp /tmp/stm-test EfispStoreTest

# 2. 编译并签名 APK（需要 Android SDK build-tools 35.0.0 与 platform android-35）
bash build.sh

# 3. 安装到平板
adb install -r SwitchToMac.apk
```
