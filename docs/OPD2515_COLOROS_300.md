# OPD2515 上的 ColorOS 17.0.2.300 双系统与外屏使用记录

适用于已经能分别启动 Android 和 UniXNU 的 OPPO Pad Mini。本页记录一台设备上的结果。所有工具均为可选组件，现有发布模板、默认安装包和启动顺序不变。

| 项目 | 本机结果 |
| --- | --- |
| Android | OPD2515_17.0.2.300(CN01)，Android 17，A 槽。没有降级。Normal Boot 和修正后的第二层 Android 入口都进入了 ColorOS，KernelSU 授权验证通过 |
| macOS | 27.3（26C5035r），内置 ESP，默认和回退均为 Stable。手选 Next 后可重启回 Stable |
| 分区 | macOS 共 256 GiB，包含 255.5 GiB 的 unixnu 和 512 MiB 的 unixnu_esp（0700，FAT32）。本机 userdata 约 201.59 GiB |
| 显示与输入 | HP E243 经 USB-C 接入，已观察到开机 OTG、登录键盘点击、六排键盘、触控板、按键反馈、收起后直触及右侧唤回。已在 78 键加高版实测「中 / 英」单键双向切换、状态高亮、拼音候选及英文输入 |

不能据此判断其他机器的硬件防回滚状态。B 槽在这台设备上本就不可启动，未作为救援槽验证。分区大小仅供比较。本页不提供通用分区表、固件或首次刷写工具。

## 第二层选 Android 却又启动 macOS

先区分两层菜单。第一层 GBL 的 Normal Boot 在本机可以启动 Android。第二层 UniXNU 的旧 Android 动作依赖一次性重启标记，实测又回到了默认的 macOS。若第一层也无法进入 ColorOS，请先排查 Android 引导，下面的调整不适用。

本机复用了第一层已经成功启动的 **同一份** `ABL_normal.efi`。在第二层菜单目录内将副本命名为 `ABL_0300.EFI`，仅在 `id = "android"` 的条目中替换两行。

```diff
-type = "action"
-action = "android"
+type = "efi"
+path = "ABL_0300.EFI"
```

[离线准备工具](../scripts/prepare_android_picker_300.py) 使用 Python 3.11 或更高版本。在仓库根目录运行，输入为自己的菜单副本和经本机 Normal Boot 实测的 EFI 文件。

```sh
mkdir -p work/picker-input
# 将 unixnu.toml 和 ABL_normal.efi 的副本放在 work/picker-input 下
python3 scripts/prepare_android_picker_300.py work/picker-input/unixnu.toml \
    work/picker-input/ABL_normal.efi --output-dir work
```

工具校验已验证 EFI 的 SHA-256、Stable 默认项和回退项、条目唯一性、修改前后的 TOML 结构及字节长度。它在新目录生成两份文件，不挂载磁盘。摘要只能确认相同文件，不能证明其他设备兼容。固件、ABL 或菜单版本不同，应停止并重新验证。

已验证的部署位置为 p17 的 `EFI/UniXNU/`。保留原菜单和整盘离线备份，先核验 EFI 副本，再替换菜单。重新挂载只读回验时应检查其他 EFI 文件均未改动。撤销时先恢复本机原菜单，确认菜单不再引用副本后才可移除副本。第二层手选 ColorOS 后检查 Android 版本、活动槽、系统启动完成和授权状态。此方法不改变第一层默认项，也没有修改 Android 的 A/B 分区。升级或重建 ESP 可能替换菜单，需复核。

## 外屏只充电、键盘收起后内屏不能点

这套线和显示器在其他设备上有画面。平板复现时 USB 把它识别为需要平板供电的外设。启用驱动受保护的 USB 2.0 OTG 后同样的连接能够出画面。可先用控制中心手动开启 OTG 并重新插线，确认这一步是否适用于自己的屏幕。

[OPDDesktop 源码](../tools/tablet/OPDDesktop/)提供三个可以独立选择的功能。

- 登录触控助手在 LoginWindow 切换绝对鼠标点击，使系统无障碍键盘可以按下。在 Aqua 会话启动时将鼠标模式切回直触。它不读取按键或密码，也不会对会话内每次锁屏重跑。
- 桌面程序需要当前版本的 OPDTouchControl 和一台独立的 DP 扩展显示器。内屏上方是六排美式键盘，下方为触控板。修饰键支持按住组合和单击待用。按键有短暂高亮，按键音跟随控制中心设置。
- 开机 OTG 助手由 launchd 以 nobody 身份执行一次。只在驱动报告 500 mA 限流、600 秒闲置保护时尝试开启 USB 2.0 OTG。该开关也可能给其他 USB 外设供电。闲置超时后仍可能需要重新连接。

### 桌面键盘的中英文切换

六排键盘保留原来的 78 个键，占内屏高度约 66%，下方约 34% 为触控板。左下角「中 / 英」整键可点，每次在 Apple「拼音 - 简体」和「ABC」之间切换。蓝底标记当前的「中」或「英」，空格键显示系统当前输入源。用菜单栏或快捷键切换也会更新。若当前使用其他输入法，两个字都不会高亮，点一次进入简体拼音。Control + 空格仍遵循系统快捷键设置。

在平板「系统设置 → 键盘 → 文本输入 → 编辑」里启用这两项。缺少输入源或文本框限制切换时，空格键会显示提示。在平板用户会话运行 `./opd-desktop --sources` 可检查两项是否已启用且可选择，不会改动设置。请在普通文本框切到「中」，输入 `nihao` 并选出「你好」，再切到「英」输入 `nihao`，确认直接显示字母。

### 收起与唤回

点「收起」并抬手，等待约两秒。仅切回触控模式在这台机器上仍无法操作内屏，因此程序还会清除键盘直触区、将内屏设为主屏，并在双屏直触期间暂停额外的指针预定位。点右侧「键盘」即可唤回，驱动启用四指双击切换时也可使用该手势。拔线后恢复触控、方向和键盘偏好。镜像、无线投屏及多外屏未验证。

### 构建与按需安装

在有 macOS SDK 的 Mac 上运行 `bash tools/tablet/OPDDesktop/build.sh`。把生成的 `out/OPDDesktop` 目录复制到平板。以下命令均在**平板 macOS** 的该目录运行。先准备实体键盘，并备份同名旧文件。已安装本地版本的设备无需重复安装。新装后正常重启即可，启动前请保存工作。

仅安装当前用户的桌面程序，先确保 OPDTouchControl 可用。

```sh
./opd-desktop --check
```

检查成功后继续。自动供电默认关闭。如果希望程序在登录、解锁或换线时准备 OTG，请同时执行下面最后一行。

```sh
mkdir -p "$HOME/Library/Application Support/OPDDesktop" "$HOME/Library/LaunchAgents"
install -m 755 opd-desktop "$HOME/Library/Application Support/OPDDesktop/"
install -m 644 local.opd2515.desktop.plist "$HOME/Library/LaunchAgents/"
defaults write local.opd2515.desktop AutomaticOTG -bool true
```

需要登录键盘时，先在系统设置的「锁定屏幕 → 无障碍选项」开启「无障碍键盘」，再安装点击助手。它会影响这台平板的所有登录会话。

```sh
sudo install -o root -g wheel -m 755 opd2515-login-touch /Library/PrivilegedHelperTools/
sudo install -o root -g wheel -m 644 local.opd2515.login-touch.plist /Library/LaunchAgents/
```

需要在登录前准备 OTG 时才安装以下两项。

```sh
sudo install -o root -g wheel -m 644 boot-otg.sh /Library/PrivilegedHelperTools/opd2515-boot-otg.sh
sudo install -o root -g wheel -m 644 local.opd2515.boot-otg.plist /Library/LaunchDaemons/
```

### 停用与测试边界

先拔下外屏，等待内屏恢复。将自己安装的对应 plist 移出上述启动目录后正常重启。移除登录助手前确认有其他输入方式。仅需停用桌面自动供电时执行 `defaults write local.opd2515.desktop AutomaticOTG -bool false` 并重新登录，单独安装的开机助手仍会运行。必要时从控制中心手动关闭 OTG。若桌面程序意外退出后偏好未恢复，可在停止登录项、控制中心正在运行时执行 `./opd-desktop --restore`。

实机观察来自此前本机版本。公开源码移除了用户名、固定 UID 和 USB 传输依赖，补充了供电保护检查。整理后的代码通过主机测试，尚未在平板上再次安装。未完成三类应用的输入回归、睡眠唤醒、快速用户切换和长时间插拔测试。没有把 Apple 账户登录、Intel 应用或企业 VPN 列为已解决。

## 本地账户更改密码提示不允许

本机的当前密码验证和密码策略检查通过，随后创建首个 SEP 凭据时报错 5103。该移植环境没有 Apple 安全隔区。仅在确认 FileVault 关闭、数据卷未加密、账户没有安全令牌之后，参照 [UniXNU 的账户兼容处理](https://github.com/UniXNU/UniXNU/commit/3f02e3456d2b9ae254108d70fb49ee6c8fe3e4b3)，备份并保留已有认证属性，为这个本地账户追加一次 `;DisabledTags;SecureToken`。用户随后在系统设置中完成了改密。

这是单机排障记录。没有更改全局密码策略，未包含自动修改账户的脚本。不要套用到已加密、持有安全令牌、受管理或具备安全隔区的系统。
