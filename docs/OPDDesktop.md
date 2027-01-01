# OPDDesktop 外屏桌面模式

实测设备为 OPD2515，运行 macOS 27.3，使用 USB-C 直连 HP E243。

## 外屏只充电、键盘收起后内屏不能点

这套线和显示器在其他设备上有画面。平板复现时 USB 把它识别为需要平板供电的外设。启用驱动受保护的 USB 2.0 OTG 后同样的连接能够出画面。可先用控制中心手动开启 OTG 并重新插线，确认这一步是否适用于自己的屏幕。

[OPDDesktop 源码](../tools/tablet/OPDDesktop/)提供三个可以独立选择的功能。

- 登录触控助手在 LoginWindow 切换绝对鼠标点击，使系统无障碍键盘可以按下。在 Aqua 会话启动时将鼠标模式切回直触。它不读取按键或密码，也不会对会话内每次锁屏重跑。
- 桌面程序需要当前版本的 OPDTouchControl 和一台独立的 DP 扩展显示器。内屏上方是六排美式键盘，下方为触控板。修饰键支持按住组合和单击待用。按键有短暂高亮，按键音跟随控制中心设置。
- 开机 OTG 助手由 launchd 以 nobody 身份执行一次。只在驱动报告 500 mA 限流、600 秒闲置保护时尝试开启 USB 2.0 OTG。该开关也可能给其他 USB 外设供电。闲置超时后仍可能需要重新连接。

### 桌面键盘的中英文切换

六排键盘保留原来的 78 个键，占内屏高度约 66%，下方约 34% 为触控板。左下角「中 / 英」整键可点，每次在 Apple「拼音 - 简体」和「ABC」之间切换。蓝底标记当前的「中」或「英」，空格键显示系统当前输入源。用菜单栏或快捷键切换也会更新。若当前使用其他输入法，两个字都不会高亮，点一次进入简体拼音。Control + 空格仍遵循系统快捷键设置。

在平板「系统设置 → 键盘 → 文本输入 → 编辑」里启用这两项。缺少输入源或文本框限制切换时，空格键会显示提示。在平板用户会话运行 `./opd-desktop --sources` 可检查两项是否已启用且可选择，不会改动设置。请在普通文本框切到「中」，输入 `nihao` 并选出「你好」，再切到「英」输入 `nihao`，确认直接显示字母。

### 外屏应用窗口与标题栏拖移

展开键盘后，程序会检查外屏是否已成为主屏。若启用「系统设置 → 隐私与安全性 → 辅助功能 → OPDDesktop」，它还会把当前桌面上落在键盘后方的普通应用窗口和可移动对话框移到外屏。收起、拔线和锁屏时停止管理窗口。窗口保留移动后的坐标，不会强制拉回内屏。系统全屏空间、最小化窗口和不允许辅助功能移动的窗口不在处理范围内。同一应用有多个位置和尺寸相同的窗口时，程序会跳过无法唯一匹配的窗口，避免移动其他桌面上的窗口。

在下方触控板上轻点一下，再迅速在原位置按住第二下，拖动外屏窗口标题栏的空白处。驱动需要识别到按住左键，程序才会在系统没有移动窗口时辅助拖动。不会拦截普通单击、标题栏按钮或系统已经生效的窗口拖动。无需开启屏幕录制。

WPS 12.1.30324 在标题栏收到第二次按下时会放大窗口。为保留原地拖动手势，OPDDesktop 在前台 WPS 普通窗口最上方 36 点范围内，首次轻点后短暂显示浅蓝色触控区。请在标签旁空白处原地按住第二下并滑动，松手结束。该区域内第二次按下用于拖动，包括没有移动的双击。要放大窗口请使用窗口按钮。程序排除两端按钮和可识别的标签控件，自绘标签可能与空白区域无法区分。正文仍由 WPS 处理。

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

OPDDesktop 与 OPDTouchControl 分开运行。桌面应用用蓝紫色键盘和指针图标，构建时由 `Icon.mm` 绘制各尺寸并打包为 `AppIcon.icns`。如需管理外屏窗口，请为当前用户安装应用包。下列命令假设前面已安装桌面程序，且尚未安装同名应用。更新已有安装时须先备份，停止旧登录项后再替换。重新签名后可能需要重新授权。

```sh
mkdir -p "$HOME/Applications"
ditto OPDDesktop.app "$HOME/Applications/OPDDesktop.app"
plutil -replace ProgramArguments -json '[]' "$HOME/Library/LaunchAgents/local.opd2515.desktop.plist"
plutil -insert ProgramArguments.0 -string "$HOME/Applications/OPDDesktop.app/Contents/MacOS/opd-desktop" "$HOME/Library/LaunchAgents/local.opd2515.desktop.plist"
touch "$HOME/Library/Application Support/OPDDesktop/request-window-access"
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

恢复时若 HID 清理失败，程序仍会尝试恢复触控、键盘和旋转偏好，在清理成功前保留恢复记录。若发现无法读取的 `~/Library/Application Support/OPDDesktop/before.plist`，程序会保留它并暂停自动展开。请先备份文件并核对权限，恢复可读性后再重启桌面程序。

在 OPD2515 直连 HP E243 的扩展模式下，OPDDesktop 2.1.1 已通过实机验证。WPS 12.1.30324 普通窗口可在顶部标签旁空白处轻点后按住第二下拖动，正文双击选词正常。此前已验证新开和切换应用时窗口移到外屏。恢复失败、已有损坏记录和跨桌面窗口位置重合的保护逻辑只做了主机回归。未完成三类应用的输入回归、睡眠唤醒、快速用户切换和长时间插拔测试。
