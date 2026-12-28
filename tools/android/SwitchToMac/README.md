# SwitchToMac（切到 macOS）

专为 **OPPO Pad Mini (`OPD2515` / `OP6548L1`)** 安卓 + macOS 双系统用户打造的轻量级原生安卓工具（**零第三方依赖、零网络权限**）。  
装好之后，在安卓桌面点一下图标就能**自动重启并直接进入 macOS**——**不用插电脑，也不用狂按音量键进启动菜单**。

> **Lightweight, zero-permission Android → macOS 0-button switcher for OPPO Pad Mini (`OPD2515` / `OP6548L1`) dual-boot.**  
> Author: [MarzerWong](https://github.com/MarzerWong)

---

## 一、使用前准备

1. 平板为 **OPPO Pad Mini (`OPD2515` / `OP6548L1`)** 且已完成原生 macOS 双系统刷入；
2. 安卓系统（ColorOS）已获取 **Root 权限**（KernelSU / Magisk 均可，兼容原厂 `toybox`，不依赖 `awk` 或 BusyBox）。

---

## 二、构建与安装（从源码构建）

> 本工具仅提交纯源码（不提交预编译 `.apk` 或签名私钥）；后续如官方在 Releases 发布预编译包也可直接下载安装，当前请按下方命令从源码构建：

```bash
# 1. 运行宿主机单元测试（需要 Java 11+）
mkdir -p /tmp/stm-test && javac --release 11 -d /tmp/stm-test \
  src/com/opd2515/switchtomac/EfispStore.java test/EfispStoreTest.java
java -cp /tmp/stm-test EfispStoreTest

# 2. 编译并签名 APK（输出默认在仓库根目录 out/SwitchToMac/SwitchToMac.apk，绝不污染源码目录）
#    支持通过环境变量自定义 Android SDK 与签名密钥：
#      ANDROID_SDK_ROOT / ANDROID_HOME  Android SDK 路径（默认自动探测常见目录）
#      BUILD_TOOLS_DIR / ANDROID_JAR    可选：指定 build-tools 与 android.jar
#      OUT_DIR                          可选：自定义输出目录（默认 <repo>/out/SwitchToMac）
#      KEYSTORE_PATH / KEYSTORE_PASS / KEY_ALIAS  可选：自定义发布签名 keystore
bash build.sh

# 3. 安装到平板
adb install -r ../../../out/SwitchToMac/SwitchToMac.apk
```

安装完成后，平板桌面会出现图标 **`切到 macOS`**。

---

## 三、三步快速上手

1. **授予 Root 权限**  
   首次打开 **`切到 macOS`**，在弹出的 KernelSU / Magisk 授权提示框中点击 **「允许」**（若误点拒绝，可在管理器 →「超级用户」里找到 `com.opd2515.switchtomac` 重新开启）。
2. **核对 5 项安全检测全绿**  
   打开 App 后界面会自动校验机型、Root、`efisp` 分区、双系统引导文件与当前默认项。
3. **一键切换**  
   点击 **「一键切换到 macOS 27.3」**，平板会自动写入默认启动项、完成 4096 B SHA-256 回读校验并重启，**全程无需按任何实体按键**，十几秒后直接进入 macOS。
   - 界面底部提供 **「检查更新」** 按钮：不申请任何网络权限，仅调用系统浏览器打开项目 Releases 页面方便查看新版。

---

## 四、界面 5 项安全检测说明

| 检测项 | 正常状态 | 异常处理 |
|---|---|---|
| **1. 机型硬门禁** | `OPD2515 (OP6548L1)` | 非适配机型会自动锁定按钮并拒绝写盘，防止误操作 |
| **2. Root 权限** | `uid=0` 已获取 | 在 KernelSU / Magisk 中给本 App 开启超级用户权限后重试 |
| **3. `efisp` 分区与 `BDS.efi`** | 分区大小合法且头部为 `MZ` | 确认双系统 `BDS.efi` 已正确刷入 `efisp` |
| **4. `unixnu_esp` 与引导文件** | `p17`、`UniXNU.efi`、`ABL_normal.efi` 均存在 | 检查双系统安装是否完整，确保 `/mnt/vendor/persist/efisp/` 文件齐全 |
| **5. 当前默认启动项** | 显示当前为 `Normal Boot` 或 `macOS 27.3` | 仅作状态展示，不论当前是哪项均可直接切换为 macOS |

---

## 五、如何从 macOS 切回安卓？

- 在 macOS 打开 **OPPO Pad 控制中心 → 电源与系统 → 双系统重启 →「重启到 Android」**（或直接点苹果菜单重启）；
- 如果当前刷的是原版 `BDS.efi`（未含 `0x3e` 补丁），在重启黑屏阶段按住平板 **音量上键（Vol+）**，看到 `Entering Boot Menu` 后松手，选择 **`Normal Boot`** 回到 ColorOS；
- 如已更新含 `0x3e` 补丁的 `BDS.efi`，点「重启到 Android」即可免按键直进安卓。

---

## 六、工作原理与安全性

`SwitchToMac` 严格遵循 `gbl_root_canoe` 的 `SuperFbStore` 规范，**零网络权限，绝不修改 `BDS.efi`、`boot_a`、`abl`、`xbl` 或系统分区**：

1. **前置只读体检 + 机型硬门禁**：双重校验 `ro.product.model` / `ro.product.device` 为 `OPD2515` / `OP6548L1`，校验 Root 权限、`/dev/block/by-name/efisp` 大小（`>= 1 MiB` 且 4096 字节对齐）、块 0 的 PE/EFI `MZ` 魔数，以及 `unixnu_esp`、`UniXNU.efi`、`ABL_normal.efi` 存在性；
2. **安全读-改-写（4096 B RMW）**：读取 `efisp` 最后一个 4096 字节块（`lastBlock = efispSize / 4096 - 1`），**完整保留 `[0..2047]` 和 Slot 1（`SFB_STORE_CUSTOM`, `[3072..4095]`）**，仅将 Slot 0（`SFB_STORE_DEFAULT`, `[2048..3071]`）更新为 `SFB1||\efisp\UniXNU.efi|macOS 27.3`（NUL 补齐）；
3. **强制 SHA-256 回读校验**：使用原厂 `toybox` 兼容的 POSIX `cut -d' ' -f1` 校验暂存文件后，通过 `conv=notrunc` 写回并 `sync` 落盘，随后立即回读该 4096 字节块计算 SHA-256，**确认 100% 一致后才执行 `svc power reboot || reboot`**。
