# 手机当键盘（Phone-as-Keyboard）设计稿 — 路线 B：Safari 零安装

> 状态：**实现中** — M1 ✅（协议 + Gate C 真源码单测）· M2 🔧（监听器/网页/注入桥接，本地构建验证）· 2026-12-30
> 范围：OPD2515 macOS 栈 · 宿主 = `OPDTouchControl.app`（用户级 agent）
> 手机侧：iPhone（用户已确认）；页面天然兼容 Android/iPad 浏览器，零额外代码
> 前置研判：Apple TV Remote 机制 = 目标设备文本框获焦 → 手机系统通知 → 点开用系统键盘输入 → 文字实时出现在目标设备。本设计复刻其**结果**（手机上打字、平板上出字），形态为「手机打开一次网页即用」。

---

## 1. 结论摘要

**可行，且注入层零新增原语。** 虚拟键盘的按键注入链已全链实证：

```
App (Swift) ──OPDTouchBridge.sendKeyStateMods──▶ Feature Report 7 (kKbdInjectReportId=0x07)
  ──▶ 内核 Opd2515TouchHid.cpp 解码 ──▶ sendKeyReport6 (6KRO) ──▶ 虚拟 HID 键盘 0x0627:0x0001
  ──▶ 系统派发到前台输入框（抗 secure input，锁屏密码框已实证）
```

- 证据：`OPDHidBridge.mm:1405-1420`（`IOHIDDeviceSetReport` + `encodeKbdSetKeyState`）、`Opd2515TouchHid.cpp:718-740/602`、`OPDHidBridge.h:141-143`（Swift 可见导出 `sendKeyStateMods` / `sendConsumerTap` / `clearAllKeys`）。
- CJK 最终文本：`pad_ui.py:1246-1252 copy_text`（pbcopy + Cmd+V over HID）已端到端实证 → 平板侧等价物 = `NSPasteboard` + `sendKeyStateMods(Cmd, V)`。
- 新代码只有**传输层**（HTTP 监听 + mDNS + 网页），全部住进 `OPDTouchControl`（LSUIElement、AX trusted、已有 `OPDHidBridge` + `OPDKeyboardIPC` + 设置 UI + telemetry）——**不新增 App、不新增权限**。

## 2. 目标 / 非目标

**目标（MVP）**
- iPhone Safari 打开一个页面 → 打字 → 平板前台输入框实时出字（ASCII + 中文 + Enter/方向/Cmd 组合键）。
- 手机侧零安装（只有 Safari）；平板侧零新 App（住进 OPDTouchControl）。
- **可选模式**：手机输入会话激活时虚拟键盘不弹出 —— 挂进既有「外部键盘接入 → 静默」策略面（`silenceOnExternalKeyboard` / `hasExternalHardwareKeyboard`），原键盘路径零改动。
- 锁屏场景可用（会话在、app 在跑）——额外收益，见 §7。
- Android/iPad 浏览器同页兼容（同一协议，零额外代码）。

**非目标（明示边界）**
- 登录前 `loginwindow`（无任何用户会话）远程打字 —— 用户级 agent 未运行，不在 MVP。
- Apple TV 式「焦点触发系统通知推送」——需 Apple 生态 + 自建推送通道，三期可选。
- 触控板/手势模式 —— 二期（同通道 + CGEvent 鼠标事件，成本低）。
- iPhone 专属适配 —— 页面协议对任何浏览器一致。

## 3. 用户流程

1. **平板**：设置 →「手机键盘」Section（新增，模板 = OTG 开关 `OPDSettingsViews.swift:640-662`）→ 开启监听 → 页面显示 **配对令牌 + URL/IP**（mDNS `http://OPPO-Pad-Mini.local:8765/`，兜底 `http://<IP>:8765/`）。
2. **手机**：Safari 打开该 URL → 首次要求输入配对令牌 → 页面就绪。
3. **打字**：点页面输入区 → iOS 键盘弹出 → 逐字输入 → 页面把字符流 POST 到平板 → 平板前台出字；**手机键盘的 Return 与 Backspace（删除）键在页面 `keydown` 实时转发为平板 `enter` / `backspace` 键**（非按钮单独点击；待发送文本与键事件合并进同一请求，服务器按序解码；IME 组字期间不转发，Enter = 确认候选）；方向/Cmd 键行按物理键语义注入；**平板切换输入框时页面缓冲自动清空**（§7 focus 令牌）。
4. **状态**：平板 popover 显示「iPhone 正在输入 · 已连接」；断连自动恢复；第二台手机连入时按属主规则处理（§6）。
5. **键盘让位**：会话激活期间虚拟键盘保持收起（与外接硬件键盘同一策略面）；会话结束自动恢复原行为 —— 不破坏原键盘。
6. **模式切换开关**：页面顶部「手机键盘 ⇄ 本机触屏」一键切换 —— 切到本机时 `local:false` 释放属主（`peer=0`，虚拟键盘恢复，手机连接保留），切回时 `local:true` 即时重认；`/status` 的 `local` 位回显当前模式。

## 4. 架构

```
iPhone Safari（页面 = OPDTouchControl Resources 内置，随 app 分发）
   │  HTTP POST（JSON 单向流，同网 LAN ~1-5 ms；无需 WebSocket）
   ▼
OPDRemoteServer.swift（NWListener，常驻）
   ├─ OPDRemoteProto.swift   纯 Codable 协议解码 + usage 名→码映射   [Gate C 真源码单测]
   ├─ 令牌校验 / 单键盘属主 / hello-ping 保活 / 状态回调 / focus 令牌
   ▼
OPDRemoteInjector.swift（事件 → 注入计划）
   ├─ ASCII/控制键 → OPDTouchBridge.sendKeyStateMods（Feature Report 7）  [已实证]
   ├─ 中文/最终文本 → NSPasteboard + sendKeyStateMods(Cmd, V)             [已实证]
   └─ 断连/焦点切换 → clearAllKeys + 状态归位
```

- **键盘让位（不破坏原键盘）**：`OPDRemoteServer` 维护单一 `remoteKeyboardActive` 状态 → 挂进 `OPDLiquidGlassUI` store（`:80` 旁新增 `@Published`）+ bridge `remoteKeyboardActive` 属性 → **全部既有判定面 OR 入**（M2 实测修正：不止两处 —— `OPDFocusMonitor` 的 4 处 auto-popup 静默判定 `:544/:812/:1178/:1402` 也必须挂，否则焦点驱动自动弹出仍会弹）：统一读 bridge 计算属性 `hasKeyboardPeer`（= 外部硬件键盘 ∥ 手机会话）+ `store.remoteKeyboardActive`（SwiftUI 侧），覆盖 `OPDSettingsViews.swift:741`、`Onboarding/OPDOnboardingViews.swift:1430`、`OPDLiquidGlassUI.swift:1291`、`OPDKeyboardPanel.swift:1548`。键盘 UI 零分支、零改动。

- 监听器只**发布** mDNS（`NetService` publish，`_opdremote._tcp`），手机发起连接 —— 发布不触发 Local Network TCC（若 macOS 弹一次授权，接受即可；页面加载由手机侧发起，平板无需 TCC）。
- **Focus 令牌（M7）**：`/status` 回 `focus` = `<frontmost-pid>:<seq>` —— 由 NSWorkspace 激活通知（App 切换，恒通）+ `OPDFocusMonitor.onAnyFocusChanged` 旁路回调（换框；同 App 内换框依赖 AX 信任，`trusted=0` 时可能不触发 —— §7 已知缺口）抬升。页面 3 s 轮询比对，变化即清手机缓冲（`pad`+`sent`；首 poll 只建基线不清空）。
- 单向流 → **HTTP POST 足够**，无 WebSocket、无长连接保活负担；`NWListener` 常驻不依赖任何连接。

## 5. 协议规格（`OPDRemoteProto.swift`，纯 Swift + Codable + Sendable）

信封：`{"v":1, "token":"…", "type":"…", …}`；批量：`{"v":1, "token":"…", "events":[…]}`。

| type | 载荷 | 注入计划 |
|---|---|---|
| `text` | `text: String`（最终文本，IMK 组字结果，CJK/ASCII 混排） | 分批 pasteboard + Cmd+V（每批 ≤ 4 KiB，超界拆批） |
| `key` | `usage: String`（`enter`/`backspace`/`escape`/`tab`/`space`/`left`/`right`/`up`/`down`…） | `sendKeyStateMods(0, [usage→HID code])` |
| `combo` | `mods: ["cmd","shift",…]` + `usage: String` | `sendKeyStateMods(modBits, [code])` |
| `clear` | — | `clearAllKeys`（断连/焦点切换兜底） |
| `hello`/`ping` | 页面版本 + 能力 | 保活 + 版本协商 |
| `local` | `active: Bool`（页面模式开关：`false` = 交还本机触屏，`true` = 恢复手机输入） | 控制事件 —— 服务器翻转属主/抑制位，无注入计划 |

规则：
- **fail-closed**：未知 `v`、未知 type、超限 → 400（对齐 `OPDAudioSettingsCore` 的 fail-closed 风格，`audio_settings_core_swift_test.swift:19-23` 的断言风格）。
- 上限：单事件 `text` ≤ 4 KiB；每请求 `events` ≤ 64；配对令牌 6–12 位（32 符号字母表，无 0/O/1/I）。**页面侧对超长输入（如整段粘贴）自行分批**，服务器只做防滥用上限 —— 注入层 1:1（每个 text 事件已 ≤ 上限，无需再拆批）。
- 草稿编辑：以 Unicode 字素比较已发送与当前草稿，只对不同的尾部发送 Backspace 后重打；`clear` 仅释放 HID 按键，不能删除文字。Return、方向键和快捷键先发送待提交文本，再结束当前草稿镜像；焦点变化丢弃尚未发送的旧字段任务。目标应用需按常规文本控件处理 Backspace；手工移动目标光标但不换字段、应用自行改写文本等情况无法由这一单向协议自动校准。
- `usage` 名→码映射为**纯函数**，期望向量来自 **USB HID Usage Tables v1.22**（usb.org 官方表）；与 `OPDHidKey`（`OPDKeyboardLayout.swift:154+`）同表镜像 —— 因 `OPDKeyboardLayout` 拖 AppKit/AX 重依赖链（`OPDFocusMonitor` 1437 行），host 测试只编译协议真源码 + 规范向量，镜像一致性由 review + kbd 侧 E2E 覆盖兜底。

## 6. 安全与属主模型

- **配对令牌（M20）**：高熵随机令牌 —— 32 符号字母表（无 0/O/1/I，屏上易读），8 位 = 2^40 熵；设置页可改 6–12 位、"New token" 一键重生成。**旧 4 位 PIN（10^4）秒级可爆破 → 迁移时必然重生成**（`RemoteKeyboardToken` pref）。页面首次输入后存 Safari localStorage；错误 → 401 `bad_token`。失败预算 = **按来源 IP 的滑动窗**（5 次 / 60 s，桶映射上限 64 个 IP、最旧末次失败先逐出）+ **全局指数退避**（触发 → 60 s → 120 s → …，上限 15 min；退避期间**正确令牌也被拒** → 403 `rate_limited` + `retry_after` 秒）；成功复位 trips 并只清该 IP 的桶。**跨站简单请求守卫**：POST /event 严格校验 `Host`（∈ mDNS/LAN/回环，忽略端口）、`Content-Type: application/json`（前缀、大小写不敏感、容忍 charset —— 无头 curl 也必须带）、同源 `Origin` / `Sec-Fetch-Site`（GET 豁免 —— 页面本身是文档导航）；分类计数进 `/status` `counters`。同网明文 + 无 TLS —— 体验量级近似 AirDrop 配对码，但**传输本身不加密**（勿跨网复用；M14 措辞修正，原「AirDrop-grade」易误读为等价安全）。
- **单键盘属主 + 自动接管**：先到先得；**第二台手机用正确令牌连入 → 自动接管**（旧端被顶替：保持按键释放、页面 `you:"other"` 显示「另一台手机正在输入 — 输入配对令牌拿回」，点 Pair 一键取回）。`/status?owner=<id>` 回 `you: "owner"|"other"|"none"`（页面身份 = sessionStorage 每标签页一个会话）；平板设置页保留「接管键盘」按钮（全量释放）。
- **模式切换开关**：页面「手机键盘 ⇄ 本机触屏」→ `local` 控制事件（§5）：`false` 释放属主（保留连接，虚拟键盘恢复），`true` 重认属主；绕过手动接受门 —— 一键切回本机触屏，无需重连。
- **手动接受模式**：默认**关**（纯令牌，体验同 Apple TV）；可开 —— 页面状态卡内出现「Start typing」确认钮（接受前事件 403），按下后 `accepted` 置位、按钮隐藏。
- **日志脱敏**：复用 `OPDLogSanitizer`（`tools/tablet/OPDTouchControl/OPDLogSanitizer.swift`）—— 令牌不入日志。
- 无持久信任、无账号体系：关掉开关即全停。

## 7. 失败模式与边界

| 场景 | 行为 | 备注/风险 |
|---|---|---|
| Wi-Fi 断连 | 监听器常驻；页面显示重连；恢复后自动续传 | 继承 WCN7750 稳定性（#6/#115/#53 历史）；UI 必须带连接状态 |
| mDNS 失效 | 设置页显示 IP 兜底 `http://IP:PORT/` | iOS 热点 mDNS 有历史风险 → **双通道**（mDNS + 手输 IP）；昨天 Mac↔平板走手机热点 mDNS SSH 已实证通路 |
| 手机=热点 AP | AP↔client 直连，无隔离问题 | 昨天 Mac↔平板（双 client）已通，AP↔client 只会更容易 |
| 锁屏（会话在） | **可用** —— app 锁屏时运行（`canBecomeVisibleWithoutLogin` + `OPDLockScreenKeyboardCore` 先例） | 额外收益；验收时补锁屏场景 |
| 手机输入会话激活 | 虚拟键盘不弹出（复用外部键盘静默策略）；结束自动恢复 | 原键盘行为不变（用户约束①） |
| 登录前 loginwindow | **不可用**（用户级 agent 未运行） | 明示边界；三期若需要 = 系统 daemon 或 OPDUnlock 集成 |
| 密码框 | HID 路径抗 secure input（锁屏键盘实证）；粘贴入密码框系统允许 | M16 实测 ✓：`sudo true` → `Password:` → 手机键击 `macos` + Enter → 干净提示行无 `Sorry, try again`，打文字不滞留剪贴板（M14 恢复） |
| 息屏唤醒 | **风险项**：HID 键事件是否唤醒显示待验证 | 若不醒 → 补 wake 通道（内核已有 idle-lock 通知机制可参照） |
| 多手机同网 | 单属主 + 自动接管（后连的正确令牌顶替先连的；旧端一键取回） | §6 |
| 多平板同网段 | 每平板独立监听 + 独立属主；mDNS 实例名带每平板 4-hex 标识（`OPPO-Pad-Mini Keyboard (xxxx)`），`/status` 回 `tablet` 位，页面显示 `tablet · xxxx`；设置页提示用本机 IP 精确指向（mDNS 名可能重复） | §6 |
| 手机打开列表混入不可达 IP | 设置页手机 URL 只列 LAN/热点地址；169.254/16 链本地（USB-C Mac 直连链）经 `phoneURL` 剔除 —— 手机在 Wi-Fi 网段路由不到 | RFC 3927；2026-12-30 用户现场反馈 |
| mDNS URL 行端口带千分位（`8,765`） | 端口经 `mdnsURL` seam 纯 Swift 内插建串；`Text` 字面量插值（LocalizedStringKey/`String(localized:)`）按 locale 分组整数（主机探针实证：`…:\(8765)/` → `…:8,765/`），M4 只修了 TextField `.number.grouping(.never)` 路径，漏了此路径 | macOS 26 SDK 行为；2026-12-30 用户现场反馈 |
| 平板切换输入框 | 手机缓冲自动清空：`/status` `focus` 令牌（`<pid>:<seq>`）比对，变化即清 `pad`+`sent`（首 poll 只建基线）；App 切换经 NSWorkspace 激活通知（恒通），同 App 内换框经 `OPDFocusMonitor` 旁路回调 —— **M17 起两路皆通**：`autoPopupEnabled` 不再门控观察（M13 原则补完），令牌只认 settle 落定后的身份变化（200 ms 重探测 vs 上次确认身份），同字段内值变化抖动（远端粘贴）不误清 —— **M18 起长轮询 `/status?wait=1`**：server 挂起请求至令牌变化（或 20 s 空闲）并标 `held:true`，页面立即重挂，清除延迟从 0.5–2.5 s（相位随机）降到 ~0.4 s（跨 App），同 App 受 settle 链限定 ~1.3 s | M7/M17/M18；2026-12-30 用户反馈 + RED×2 闭环 |
| 同 App 观察 × adhoc 签名 | 同 App 观察依赖 `AXIsProcessTrusted()`；adhoc 重签每次换 CDHash → 授权可能失效需重拨（系统设置 → 隐私与安全性 → 辅助功能 → 「OPPO Pad 控制中心」）；长期解 = 平板放稳定签名身份（Developer ID / Apple Development），`codesign_identity.sh` 现回退 adhoc | M17 实测：3 次重 build 各需重授权一次；tccd 缓存权威（行不动而 trusted 翻转） |
| 屏幕旋转 | 页面与注入均旋转无关 | 无 |
| 双 IME 冲突 | 手机侧 IME 组字 → 只发**最终文本**（不走键码） | 避免平板二次 IME 介入，语义干净 |
| Cmd+V 被目标 app 异步消费 | `pasteSettleDelay = 0.25 s` 在 `typeText` 内支付（Cmd+V 之后）—— 下一键击 / 下一 chunk 覆盖 / 批末恢复全部等待粘贴落地；纯键批不付 | M16 实测：TextEdit ~5–20 ms，Terminal shell 抖动横跨旧 80 ms 边界；最坏 64 text events × 250 ms ≈ 16 s 串行队列占用（病态突发，正常批 1–2 chunk） |

## 8. 与 Apple TV 的对齐度

| Apple TV 行为 | 本设计 | 判定 |
|---|---|---|
| 手机打字 → 目标设备实时出字 | 同 | ✅ 匹配 |
| 手机侧免装软件 | 同（Safari） | ✅ 匹配 |
| 目标设备免装软件 | 同（内置进 OPDTouchControl） | ✅ 匹配 |
| 焦点触发系统通知推送 | 需 Apple 生态 + 推送通道 | ⚠️ 三期可选（AWDL + 自建推送） |
| 同 iCloud 自动发现 | 用配对令牌替代 | ⚠️ 形态不同，效果等价 |
| 触控板模式 | 同通道 + CGEvent 鼠标事件 | 🔜 二期 |

## 9. 测试计划

**Gate C（Red→Green，真源码）**
- `tests/remote_proto_swift_test.swift` 直接编译生产 `OPDRemoteProto.swift`（同 `kbd_engine_swift_test.swift:1-7` 模式，禁抄写副本）。
- 覆盖：text/key/combo 解码、令牌校验（字母表/长度/大小写不敏感/旧 PIN 失效）、版本 fail-closed、超限拒绝、CJK round-trip、`usage` 名→码映射（USB HID v1.22 规范向量）、批量信封、`local` 切换事件（含缺 `active`/非 bool fail-closed）、注入计划保序（`local` 无注入）、端口格式 spec 向量、`mdnsURL` 端口无分组向量、`statusJSON` focus 位 + `counters` 位（同源编译，`testStatusFocus`）、`phoneURL` 可达性（RFC 3927 链本地剔除，同源编译 `OPDRemoteServer.swift`）、**跨站头守卫**（Host/Origin/Sec-Fetch-Site/Content-Type 字面量向量 + `urlHost`/`allowedHosts`/`sourceID` 纯 seam）、**按 IP 有界桶 + 指数退避时间线**（触发 60 s → 翻倍 120 s → 退避期间正确令牌被拒 → 窗口后成功复位）。
- 接线：`preflight_audit.py` `_run_swift`（`:1312`），照 `l10n_swift_test` 注册（`:1439-1444`）。
- `check_pr_hygiene.py`：`.swift` SPDX + `tests/*_test.swift` 命名（`:175`）。

**真机验收（pad-gui 规则，Act vs Assert 严格分离）**
- 入口真实性：手机/替身浏览器打开**真实页面**输入 = 真实入口，无串口/IPC 后门。
- 3 宿主：`TextEdit` + `Safari` + `Terminal`；密码框：`Terminal sudo` 提示（secure input ON）。
- 证据：frame hash / 帧变化 + 进程态（`pid_drift == {}`、`new_ips == 0`、`smmu_err == 0`），无 0-10 自评分。
- 两阶段：① **Mac Safari 当手机替身**打通全链（协议+注入，本机即验）② 真 iPhone 同热点实测（含 mDNS 兜底路径）。
- 锁屏场景补测一次（会话在）。

## 10. 文件级改动清单

| 文件 | 动作 | 说明 |
|---|---|---|
| `tools/tablet/OPDTouchControl/OPDRemoteProto.swift` | **新增** | 纯 Codable 协议 + usage 映射（Gate C 真源码） |
| `tools/tablet/OPDTouchControl/OPDRemoteServer.swift` | **新增** | NWListener + 最小 HTTP/1.1 响应 + mDNS 发布 + 令牌/属主 + 状态回调 |
| `tools/tablet/OPDTouchControl/OPDRemoteInjector.swift` | **新增** | 事件→注入计划（调 `OPDTouchBridge` + `NSPasteboard`） |
| `tools/tablet/OPDTouchControl/Resources/OPDRemoteWeb/index.html` | **新增** | 手机页面（输入区 + Enter/方向/Cmd 键行 + 配对令牌 + 状态） |
| `tools/tablet/OPDTouchControl/OPDHidBridge.h` / `.mm` | **修改** | `remoteKeyboardActive` 属性 + `hasKeyboardPeer` 计算属性（让位单一面） |
| `tools/tablet/OPDTouchControl/Keyboard/OPDFocusMonitor.swift` | **修改** | 4 处 auto-popup 静默判定 → `hasKeyboardPeer` |
| `tools/tablet/OPDTouchControl/Keyboard/OPDKeyboardPanel.swift` | **修改** | IME `toggleVirtualKeyboard` 忽略判定 → `hasKeyboardPeer` |
| `tools/tablet/OPDTouchControl/Onboarding/OPDOnboardingViews.swift` | **修改** | 弹出判定 → `hasKeyboardPeer` |
| `tools/tablet/OPDTouchControl/OPDSettingsViews.swift` | **修改** | 新增「手机键盘」Section（开关 + 配对令牌 + 端口 + URL/IP + 状态 + 接管） |
| `tools/tablet/OPDTouchControl/OPDLiquidGlassUI.swift` | **修改** | `remoteKeyboardActive` `@Published`（`:80` 旁）+ server 接线 + 状态栏图标判定 |
| `tools/tablet/OPDTouchControl/OPDTouchControlWidget.swift`（可选） | **修改** | popover 状态指示「iPhone 正在输入」 |
| `tools/tablet/OPDTouchControl/build_and_install.sh` | **修改** | swiftc 文件列表（`:43-65`）+ Resources 拷贝 |
| `tests/remote_proto_swift_test.swift` | **新增** | Gate C 真源码单测 |
| `scripts/preflight_audit.py` | **修改** | `_run_swift` 接线（照 `:1439-1444`） |

## 11. 里程碑与工作量

| 里程碑 | 内容 | 状态 |
|---|---|---|
| M1 | 协议 + Gate C 单测（Red→Green） | ✅ `6a96408`（7/7 suites + hygiene PASSED） |
| M2 | 监听器 + 网页 + 注入桥接（Mac 替身全链打通） | 🔧 构建验证中（typecheck 全绿；全量 build 跑动） |
| M3 | 设置 UI + 状态指示 + 真机验收（3 宿主 + 密码框 + 锁屏） | 待 M2 绿 |

**总计 2–3 个工作会话**（传输层全新但薄；注入层全复用）。风险最高项：息屏唤醒（§7）、mDNS 兜底（已双通道对冲）。

## 12. 决策记录（2026-12-30 已拍板）

1. **PIN 形态**：✅ **固定可改** —— 设置页显示、可改；手机输一次存 Safari localStorage，之后免输。（M20 取代：4 位 PIN → 高熵令牌，形态仍固定可改）
2. **手动接受模式**：✅ **默认关**（纯 PIN，体验同 Apple TV）；保留开关，可开。（M20 取代：纯 PIN → 纯配对令牌）
3. **MVP 范围**：✅ **锁屏场景纳入**（成本≈0，验收补测）；✅ **Android/iPad 同页兼容纳入**（零额外代码）；✅ **触控板放二期**（M3 后）。
4. **默认端口**：✅ **固定 8765**（简单、可手输兜底），设置页可改。
5. **开发分支**：✅ 独立分支 `phone-keyboard`（worktree `~/.local/share/opencode/worktree/43b108/phone-keyboard`），不污染主线；提交前走 pr-review 冷视角审查。
6. **键盘让位**：✅ 手机输入时虚拟键盘不弹出（复用既有外部键盘静默策略，见 §4/§7）——原键盘零改动。
7. **双手机抢占**：✅ **后连的正确令牌自动接管**（旧端被顶替，页面一键取回）—— 2026-12-30 用户拍板。
8. **多平板同网段**：✅ 每平板独立属主 + mDNS 实例名带 4-hex 标识 + 设置页 IP 精确指向提示。

## 13. 冷视角审计整改记录（2026-12-30，audit `FIX_BEFORE_PR`）

独立冷视角审查（upstream `431e1bd` × branch `50434ed`）→ 6×P1 + 2 清理，按审计顺序整改；每里程碑：同源 Gate C Red→Green + 构建 + 实机 smoke + fork 提交（非官方仓）。

- **M8 `ba5e678`** — 同步 upstream `origin/main` 进 `phone-keyboard`（merge 而非 rebase；PR 时再线性化）。唯一冲突 `OPDSettingsViews.swift` Face & Touch Unlock 段：保留上游「前往设置…」按钮（解锁控制已迁至 `OPDUnlockMainSettingsView`），把手机键盘静默条件移植进新 `onRequestKeyboard` 落点（`hasExternalHardwareKeyboard` → `hasKeyboardPeer`，手机会话也压住本机键盘）。
- **M9 `4eeb90b`** — HTTP framing 加固（审计 item 2）：单一 `parseRequest` seam；头/体上限（16 KiB / 256 KiB）先于任何算术；完整性按剩余字节比较（不再 `offset + declaredLength` —— 整改前 `Int64.max` Content-Length 在 PIN 校验前 SIGTRAP 整进程）；负值/非数字/重复/超限/截断全 fail-closed；分类计数 sanitized。Gate C `testFraming`（13/13）；实机：巨量 + 截断 POST 均 400，app pid 不变。
- **M10（本提交）** — 生命周期/停机（审计 item 3）：config 归一为单一串行属主（MainActor 写经 server queue  hop，queue 侧读 locked mirror）；listener 回调 / watchdog 捕获 **generation** —— `stop()` 递增世代，被取代世代的迟到 `.failed/.cancelled` 再也打不掉重启后的 listener；同步 `stop()` 幂等拆除 listener + mDNS + 在途连接（上限 4 条、每连接 30 s 读期限）+ 属主释放（`.clear`）；store 停机顺序反转 —— server stop → injector drain → bridge stop，释放的按键先落再拆 HID；注入队列上限 64 plans（超限丢弃 + 计数）；设置页显示真实监听状态（`status.running` / `status.failure`）。Gate C `testLifecycleStop` + `testLifecycleGeneration`（15/15：世代陈旧拆除被丢弃、当前世代拆除生效、stop 幂等、恰一次 `.clear`）。**实机崩溃修复**：首次部署后 app 崩溃循环（`EXC_BREAKPOINT/SIGTRAP`，`__DISPATCH_WAIT_FOR_QUEUE__ ← OPDRemoteServer.handleEvent`）—— 每条入站连接都以 `conn.start(queue: queue)` 跑在 server 串行队列上，而 `handleEvent` 的 manual-accept 闸门仍读公开 `manualAccept` getter（`queue.sync`）→ **同队列 sync 陷阱**；M10 把其余 queue 侧读取换成 locked mirror 时漏掉了这一处（`:575`）。修复 = 改用 `manualAcceptLocked`；宿主机同源探针复现（修复前 rc=133 / 修复后 rc=0，store 式 `Task { @MainActor }` 接线全链路 hello→claim→active→status→200 通过），实机重新部署后崩溃消失。
- **M11（本提交）** — 鉴权/属主权威（审计 item 1）：手机信封不再携带 `accept` 字段 —— 手动接受的权威在**平板**（`approveOwner()` / `revokeOwner()`；设置页 Phone as Keyboard 区新增 接受/撤回 行，`@Published remoteAccepted` 反映会话状态）；属主变更只经显式 `.hello`（配对/重配对）或平板侧接管 —— 纯 `ownerDecision` seam（claim / takeover / sameOwner / ownerTaken：无属主→claim；同会话→sameOwner；异会话+hello→takeover；异会话无 hello→409 `owner_taken`，页面回 PIN 卡重配对）；claim/takeover 的 `onActiveChanged` 改为 `?(ownerAccepted)` —— 手动接受开启时键盘不再在人工确认前被抑制（修「键盘先于接受即活跃」）；坏 PIN 限速：每属主 5 次 / 60 s 滑动窗（纯 `isThrottled` seam），超限 403 `rate_limited`（页面区分文案并亮出 PIN 卡）；首次开启且无已存 PIN → 生成随机 4 位 PIN 一次持久化（`remotePin` didSet 校验+回退、`suppressRemotePinPersist` 保护初次加载不重写存储值）；页面移除 acceptBtn（CSS/元素/变量/监听/可见性五处），manual accept 未接受时 pad 锁定 + 状态行「waiting for accept on the tablet」。Gate C `testOwnerDecision` + `testRateLimit`（17/17，Red→Green：seam 缺失编译失败 → 全绿）。
- **M12（本提交）** — 输入顺序/草稿语义（审计 item 4）：页面纯逻辑抽离为 `Resources/OPDRemoteWeb/opd_remote_core.js`（零 DOM/fetch），由新 `/opd_remote_core.js` 路由从 bundle 逐字节服务（build 脚本同步拷贝）；Gate C 新增 `tests/remote_page_js_test.swift` 在 **JavaScriptCore 中求值同一份生产文件**（本机 `node` 是坏的容器 wrapper；Safari 在浏览器跑同一文件）—— 31 向量：线帽 parity（4096 B / 64 events、`utf8Size`）、UAX #29 grapheme 退格（🙂/肤色/ZWJ 整体消亡 —— 旧 `slice(0,-1)` 留孤代理对）、UTF-8 字符边界分块（1400 汉 = 4200 B → 4095+105 B；超宽单字符自成一块）、草稿批（a/b→aab、cat→cot = clear+retype；追加 = 仅 delta；无变化 = 静默）、实时键批（Enter-before-debounce 同批有序；backspace 同步态 = key-only / 防抖前 = [text, key]）、串行队列（FIFO、单在途、cb-then-pump、按发送 `seq` 编号、失败仍排水）+ **lazy batch**（`enqueueBatch` —— build 发生在**发送时刻**、对着最新 `sent` 镜像；多请求单 job、cb 一次 AND 语义；空 build 跳过 wire）。页面接线：全部 POST 经 `SerialQueue`（`rawSend(events, seq, done)`，`seq` 上 wire、decode 容忍多余键）；`pushText`/`sendKeyRealtime` 走 `sendLazy` + `expandCapped`（每 text ≤ 4096 B 字符边界分块、≤ 64 事件拆请求、cb 一次 AND）；`draftGen` 防在途 stale 草稿在换字段后回灌 `sent`；PAGE_VERSION 2→3。**实机抓到的竞态修复**：旧 Enter-before-debounce 在入队时刻用 stale `sent` 快照构批 → 第二批再发 `[text, key]`（平板重复文本，live log 115 B + 146 B 相距 14 ms）；修复后实机重放 = `[text]`→`[key]`（状态 `1 events`、`sent` 收敛）。Gate C 17/17 + JSC 31/31（Red→Green：模块缺失 run rc=2 → 全绿）；实机：页面/模块 md5 逐字节一致、4095 B→200 / 4097 B→400 线帽 parity、hello/takeover/release 链路、pid 稳定、无新 crash。已知缺口：fill 类测试工具的 select-all+Backspace 会被 real-time 处理器接住（工具伪影；真机键击下两侧各删一个字符收敛）；队列在途时的多键击竞态靠 clear+retype 自愈兜底。
- **M13（本提交）** — 焦点观察/显示解耦（审计 item 5）：分支把 `hasExternalHardwareKeyboard` 换成 `hasKeyboardPeer` 后，门控落在 `applyInspectionResult` 的**观察簿记之上** —— 手机会话活跃时 `currentFocusedHash`/`lastInputContextKind` 冻结、`notifyFocusedElementChanged` 停发 → **M7 焦点令牌侧信道恰好在手机打字时死掉**（特性自相矛盾），面板 context/候选复位同步停摆。修法 = 观察与显示彻底分离：抽 `Keyboard/OPDFocusPolicy.swift`（纯、零 AppKit）—— `OPDFocusSuppressionPolicy.shouldSuppressAutoShow` 为**唯一显示决策 seam**（6 处 inline 谓词收拢：monitor×4 + settings/onboarding×2，面板 IME toggle 的无条件 peer 门控语义不同、保持原样）+ `OPDFocusTracker` 状态机（focused hash / 手动撤回抑制 / context kind；`OPDInputContextKind` 自 monitor 迁入以便宿主机同源编译）；`applyInspectionResult` 重写为观察恒跑（notify + hash + kind 更新），仅 `autoShow`/`autoHide` 被 peer 门控，suppressed 时保留 `cancelPendingDebounces`（可见态零 delta）；`lastInputContextKind` 变为 tracker 的计算镜像（外部仅面板只读消费）；`noteManualDismiss` / mouseDown / app-switch / 双击采纳（远端 `adoptFocusedHash`、本地 `adoptContext`）全部走 tracker 方法。Gate C `tests/kbd_focus_policy_swift_test.swift` 编译同一份生产文件（Red→Green：模块缺失编译 rc=1 → 全绿）—— 5 组 15 向量：suppression 四组合、首字段/同字段/手动撤回/撤回后换字段、**M13 核心不变式 ×2**（suppressed display + 换字段 ⇒ notify=true ∧ autoShow=false；suppressed display + 非可编辑 ⇒ notify=true ∧ autoHide=false）、原语义锁（重复非可编辑再 notify、同 hash 仅 kind 跟随、`clearSuppression` 重开 auto-show、`adoptFocusedHash` 不再 notify）。实机：build PASS、hot_deploy PASS（pids=[7025]、new_ips=0）、`[kbd-status] peer=1`（会话活跃时正确上报）、`/status` focus token `940:1`→`2063:2`（NSWorkspace 恒活路径实测存活，pid 段与 Terminal 一致）、hello→owner 200、页面/core.js md5 逐字节一致、`smmu_err=0`、无新 crash。已知缺口：同 app 内换字段仍依赖 AX trust（本机 `trusted=0`，§7 既有缺口）；auto-popup 活体向量未覆盖（本机 `auto=0`）。
- **M14（本提交）** — 剪贴板保存/恢复 + 曝光措辞（审计 item 6）：远端文本注入路径（`NSPasteboard` + Cmd+V）**每批都覆盖平板剪贴板** —— 平板上复制了东西、用手机打字，下一次 Cmd+V 粘出的是手机的文本；打过的密码滞留在 pasteboard（经 Universal Clipboard 还可能同步回手机）。修法：抽 `OPDRemoteClipboard.swift`（纯）—— `OPDClipboardPolicy.snapshot`（有序 type→data 捕获；不可读类型跳过；空剪贴板 → 空快照）+ `shouldRestore(ourWriteCount:afterCount:)`（changeCount 守卫：仅当 pasteboard 仍持有我方最后一次写入才恢复 —— 更新的属主/通用剪贴板拷贝获胜；0 = 写失败或纯按键批 → 不触碰）；injector 每批快照一次、`typeText` 返回写后 changeCount、最后一次写入后恢复（空快照 = `clearContents` → 打字文本清回空态）。措辞：`OPDRemoteServer` 头「AirDrop-grade exposure」→ 精确曝光（同网明文 + 一次性 PIN + 单属主；**传输本身不加密、勿跨网复用**），设计稿 §6 同步（原「量级同 AirDrop 配对码」易误读为等价安全）。Gate C `tests/remote_clipboard_swift_test.swift` 编译同一份生产文件（Red→Green：模块缺失编译 rc=1 → 全绿）—— 10 向量：changeCount 五组合（干净恢复 / 中途新拷贝获胜 / 写失败 / 纯按键批 / 分块链末次写入）、快照顺序保留 + 不可读跳过 + 空态、数据逐字节往返。实机（build PASS、hot_deploy PASS pids=[7246]、new_ips=0、`smmu_err=0`、无新 crash）：V1 文本批 → 剪贴板恢复为 marker；V2 纯按键批 → 不触碰；V3 2×3000 B 分块链 → 末次写入后恢复；V4 空剪贴板 → 打字文本不滞留（密码隐私属性）。已知局限：恢复窗口 best-effort（毫秒级 —— snapshot 与写入之间落地的拷贝会被我方恢复覆盖；写入之后落地的拷贝经 changeCount 守卫获胜）。密码框 / 锁屏活体向量 → M16 验收（§7 已录：Terminal `sudo` = secure-input 现场）。
- **M15（本提交）** — hello-ping 保活 + 生产日志聚合（审计项）：两处死线码/状态陈旧缺陷。① **保活**：server 端 `ping` 早已全量实现（decode、`lastActivity` 刷新、`isHandshake` 免手动接受门、`.sameOwner` 无状态变化）但**页面从未发过 ping** —— 死线码；且 `/status` GET 轮询不刷新 `lastActivity` → **配对手机 60 s 不打字即丢键盘**（实机 RED：hello → 65 s 静默 → `connected:false, you:null`），tab 后台化后 Safari 节流定时器更糟。修法：`opd_remote_core.js` 加 `KEEPALIVE_INTERVAL_MS = 25000` + `pingDue(lastPingAt, now, intervalMs)`（纯时间窗 seam：哨兵 `lastPingAt=0` 立即发、边界含等号、时钟回拨 = resync 立即发）；页面经 SerialQueue 每 25 s ping（5 s tick + seam 门控）+ `visibilitychange` 恢复即 ping（回来先 re-arm 再打字）；平板模式静默 + 未配对访客静默（无 401 刷屏）。server 加 claim 守卫：**纯 ping 批在平板模式永不复认**（`eventsOnlyPing && ownerLocalMode` → 仅 200 ack）—— 模式切换的释放粘滞（in-flight ping 兜底）；手机模式下 ping 复认可过期会话（配对手机持续打字）。Gate C：JSC 37 向量（新 6：哨兵立即 / 24 s 静默 / 25 s 边界 / 超时 / 时钟回拨 resync / cadence < server 60 s idle parity）—— RED 为我自己的向量算术错（`34999−1000=34 s` 误标 24 s；seam 正确、向量错）→ 修向量 + 哨兵契约显式化 → 全绿。实机：V-A 70 s 静默（页面每 25 s ping）→ `you:"owner"`（RED 对照：旧二进制 65 s 静默 → `connected:false`）；V-B `local:false`（响应自带 `local:true`）→ 30 s → ping → 200 ack 不复认（`connected:false, local:true` 粘滞）；V-C 新手机 hello → 65 s 过期 → ping → 复认 `you:"owner"` + 旧 tab `you:"other"`（顶替信号，M11 回归）。② **日志**：每请求 **4 行** `[remote]`（conn accepted / route / respond / send done），3 s 轮询下 ~28 行/20 s 淹没键盘遥测。修法：`routeInfo` 每连接存 "METHOD path" 标签、route() 写入、respond() 一次消费 → **每请求 1 行**（`[remote] GET /status?owner=… -> 200 bytes=277`）；异常行保持独立身份（分支计数器、`send error`、bundle MISSING）且永不被成功路径限流（L-06）；`dropConnection` 同步清标签（未应答连接不泄漏）。实机：20 s 窗口 **28 → 8 行**（≈7 请求 × 1 行，比率与 4→1 吻合）；ping 到达节奏精确（load 即时 hello → t+5 s 哨兵首 ping → t+30 s 周期 ping）。健康：pid 稳定、new_ips=0、`smmu_err=0`、无新 crash。已知缺口：后台 tab 定时器节流是浏览器行为（Safari ≥1/min 或挂起）—— visibilitychange 恢复 ping 兜底，但 iOS 真后台时长未在本机实测；server 60 s idle watchdog 不变（25 s cadence 是页面侧承诺，parity 向量锁死）。
- **M16（本提交）** — 门禁 + 实机验收收尾（audit 最终里程碑）：① **M14 竞态实证闭环**（验收期间抓到，RED）：Cmd+V 由目标 app **异步消费** —— TextEdit ~5–20 ms，Terminal shell 抖动横跨旧 80 ms 边界（一批在恢复前粘贴、下一批在恢复后 —— shell 最终粘出的是恢复快照而非打文字，live：`secret-typedecho: command not found` + 0 B 重定向文件）。修法：`OPDClipboardPolicy.pasteSettleDelay = 0.25`（3× 观测边界）**移入 `typeText`**（Cmd+V tap 后即付 —— 下一键击 / 下一 chunk 覆盖 / 批末恢复全部等待粘贴落地；纯键批不付）；批末恢复去冗余 sleep。Gate C +2 边界向量（`>0`、`≤0.5`）→ 12/12；proto 17/17、JSC 37/37、focus 15/15 重编译全绿。② **实机验收全绿**（pid 8382 全程零漂移、new_ips=0、`smmu_err=0`、`touch_mode=touch`、rotation 270）：TextEdit 双批 `DOCsecond line` + 剪贴板 `MARKER-XYZ` 恢复（0.08/0.25 双档均闭环）；Terminal `[text, enter]` `echo FOURTH | pbcopy` → `pbpaste = FOURTH`（shell 新拷贝胜过恢复 —— M14 changeCount 守卫活体）；Safari 地址栏 `safari-ok`；密码/secure-input `sudo true` → `Password:` → 手机 `macos` + Enter → 干净提示行无 `Sorry, try again`（§7 密码行闭环）；接管：第二 tab hello → `you:"owner"` + 首 tab 重配对卡「another phone is typing — enter pairing code to take back」；重连：reload → hello（同 owner id）→ takeover 回抢；切回本地 `local:true` + 属主释放 + `peer=0`（平板键盘恢复）→ 切回手机 `local:false` + 重认 + `peer=1` + 实打 `SWITCH-OK`（往返后全链路完好）；CJK 混合输入（V1 round 1）✓。留证 5 张旋正 PNG（`out/e2e-m16-*.png`）。已知缺口（§7 同步）：同 app 换字段仍依赖 AX trust（`trusted=0`）；auto-popup 活体未覆盖（`auto=0`）；真双机接管 = M4 实机（M16 为双 tab 代理）；锁屏延后；突发最坏 64 text events × 250 ms ≈ 16 s 串行队列占用（病态输入）。
- **M17（本提交）** — 同 app 换字段手机缓冲不清空（用户反馈；RED×2 → 修复 → GREEN 全矩阵）：根因 = `autoPopupEnabled` 门控残留 —— M13 只拆了 peer 门控，`KbdAutoPopupEnabled=0` 时观察路径仍被 10 处 `kbd.autoPopupEnabled` 守卫冻结（`handleFrontAppChanged` :572 摘观察者 / `handleAXNotification` :643 丢通知 / `applyInspectionResult` :1172 整条 bookkeeping+notify 早退 / 探针 :246/:357/:714/:1005/:1014/:1027 / `refreshSettingAndTrust` :558 摘观察者），同 app 换框无 notify → 令牌冻结 → 页面不清；跨 app 之所以能清 = `OPDLiquidGlassUI` :302–307 NSWorkspace 激活观察者**无条件** bump（:295 注释自证）。修法①（拆门控）：观察 10 处全部去 `autoPopupEnabled`（显示点 :1399/:1415 自门控保留；:530 secure-show 保留 —— :529 notify 已在门前），`OPDFocusTracker.applyEditable/applyNonEditable` 新增 `autoPopupEnabled: Bool = true` 参数折入 `autoShow`/`autoHide`（seam 诚实化：设置关 = 只扣显示、notify 照发）。**RED×2**：R1 原始症状（trusted=1 + auto=0 下 tap B 令牌冻结 `1937:2`、pad 残留 `[AAA]`）；R2 拆门控后实机抓到的副作用 —— 远端文本走 Cmd+V 粘贴，WebKit AX 值变化瞬时抖动 → 每次发送 +2 抬升 → pad 打字中被清 + `sent` 镜像失步（`BBBCCC` 追加而非重打；同字段重点击静默 `21→21` 证明 CFHash 跨查询稳定 → 抖动源 = 值变化本身）。修法②（settle 确认令牌）：`notifyFocusedElementChanged` 拆双路 —— 面板 `onFocusedElementChanged` 照发，令牌 `onAnyFocusChanged` 改经 `scheduleTokenConfirmation()`（200 ms 后 `tokenSettle` 重探测系统级焦点）：`applyInspectionResult` 对 `trigger == "tokenSettle"` 走确认支路 —— 可编辑且 `res.elemHash != confirmedFocusHash` 才 bump 并确认；非可编辑且 `confirmedFocusHash != 0` 才 bump（真离场）；同字段抖动落回原身份 → 丢弃。`confirmedFocusHash` 在 app 切换（:583）清零、双击采纳（:976）同步；`cancelPendingDebounces` 收编 `confirmFocusWork`。Gate C `tests/kbd_focus_policy_swift_test.swift` +3 向量（M17：auto-popup OFF + 换字段 ⇒ notify=true ∧ autoShow=false；tracker 状态保鲜；auto-popup OFF 非可编辑 ⇒ notify 存活 ∧ hide 扣发）→ 18/18 全绿（同源编译生产文件）。实机 GREEN 全矩阵（pid 10679、`trusted=1`）：T0 `1937:3` 重认领 → tap A `→1937:4` + 手机 `AAA` → A=`AAA` ∧ **pad 保留 `[AAA]`** ∧ 令牌 `1937:4` 不动（R2 闭环）→ tap B `→1937:5` ∧ **pad 清空 `[]`**（R1 闭环）→ 手机 `BBB` → B=`BBB` ∧ pad 保留 ∧ 令牌不动（`b|AAA|BBB`）；健康 `visible=0 trusted=1 peer=1 auto=0`、`touch_mode=touch`、rotation 270、无 app 崩溃（唯一 `.ips` = `csreq` 工具自身）。**adhoc 信任告诫（§7 新行）**：本机 0 签名身份 → adhoc 重签每次换 CDHash → AX 授权需重拨（今日 3 次重 build 各重授权一次；行 `last_modified` 不动而 `AXIsProcessTrusted()` 翻转 = tccd 缓存权威）；长期解 = 平板稳定签名身份。已知缺口：settle 窗 200 ms 按观测抖动（毫秒级）调参，超久抖动未实测；真双机接管仍 = M4 实机；锁屏延后。
- **M18（本提交）** — 换字段清除延迟（用户反馈：相位随机 0.5–2.5 s）→ 长轮询 `/status`：RED 实机测量（M17 二进制，harness 包 `setStatus` 记录「buffer cleared」事件 + 填 pad）4 次跨 App 切换 **497 / 2263 / 1007 / 2533 ms**（两种用户印象同时证实：相位随机 + 最坏 ~2.5 s）；bump 本身 ≤463 ms（250 ms curl 采样 `1937:35 → 940:36`）—— 瓶颈 = 页面固定 3 s `/status` 轮询（index.html:370），清除延迟 = bump 相位 + 轮询相位。修法：长轮询 —— server 侧 `OPDStatusWaiters`（纯 seam：arm/dismiss/fireOne/fire/clear；`/status?wait=1` 每连接挂起一个闭包，routed 连接无读期限所以 20 s 挂起安全（:519），`respond()` 发 `Connection: close` + cancel 故每请求 = 新连接；`maxConnections=4` 覆盖 2 台挂起手机 + 瞬时 POST），`focusToken` setter 每次置值即 drain waiters（queue 一致），`dropConnection` dismiss（死连接不泄漏），`stopLocked` clear（waiters 随连接消亡，页面重轮询），挂起计时器 generation 守卫，`statusJSON` 增 `held: Bool = false`（附加字段，PAGE_VERSION 保持 3）；页面侧 `pollStatus()` 循环取代 `setInterval(refresh, 3000)` —— `refresh(done)` 带 `&wait=1`，`held:true` 立即重挂，`pollDelayMs(held)`（纯 seam）对即时应答（旧 server / fetch 失败）退避 1 s 永不热转。Gate C：proto 19/19（新 2 套件：waiters arm/fire/dismiss/fireOne/clear/re-arm + held true/false 向量）+ JSC 40/40（新 3 向量：held→0 / instant→1000 / backoff<3000）—— RED = `OPDStatusWaiters` 编译错 + js `pollDelayMs` undefined → 修（测试键改持久实例、struct 提顶层）→ 全绿零警告。实机 GREEN（pid 11497、`trusted=1`，adhoc 重签后按 §7 告诫重拨一次）：跨 App 3 轮 **377 / 384 ms**（第 1 轮 Safari 本为前台 —— `open -a` 不发激活通知、无 bump，符合预期）—— **方差消失、最坏 ~2.5–3 s → ~0.4 s**；残余 ~380 ms 归属 = OS 激活 → NSWorkspace → app bump 本身 ~400–500 ms（含 ssh 派发噪声；100 ms 采样 `token_change 514 ms`）—— 手机侧已是「bump 即推」，无可再压。同 App 矩阵复验（M18 传输层下）：tap A → `AAA`（令牌 `1937:4` 稳、pad 保留）→ tap B → **pad 清空 `[]`**，清除 1327 ms vs 令牌 bump 1338 ms（**传输即时**；剩余 ~1.3 s = M17 settle 链固有成本：inspect + 200 ms settle + 重探测，每次 AX 检查带 80 ms 超时 —— 非回归）→ `BBB`（令牌 `1937:7` 稳、pad 保留、`b|AAA|BBB`）。挂起行为实测：`curl …?wait=1` 空闲 **20.6 s** 返回 `held:true`（令牌变化 13.7 s 提前返回亦证实）。健康：`visible=0 trusted=1 peer=1 auto=0`、`touch_mode=touch`、rotation 270、new_ips=0、每请求 1 行 `[remote]`、无 app 崩溃（唯一 `.ips` = `csreq` 工具自身）。已知缺口：同 App 清除 ~1.3 s 受 settle 链限定（未来收紧候选：非可编辑重通知在 hash 已为 0 时去重）；M18 实机 = Mac 浏览器 tab 代理（同 M16 模式），iPhone 真机未复测；锁屏仍延后。

### M19：PR #452 Big-3 冷审复跑

初轮结论 `FIX_BEFORE_PR`，8 项修复均补同源回归：

- 注入容量在入队前预留，覆盖执行中与等待中的 64 个 plan；满载返回 HTTP 503，释放屏障取消旧属主积压并在新输入前释放按键。停机/监听失败拒绝迟到的接收回调。
- 剪贴板 `changeCount` 在我方写入后立即捕获，模拟等待窗口中的另一份复制，确保新复制不被恢复覆盖。
- 草稿以 Backspace + 新尾部真正修改目标文字；删除空稿亦同步，修正原先把 HID `clear` 当作文本删除的断言。
- 页面发送前校验字段世代，旧草稿及旧按键不在换字段后重放；工具栏与键盘共用先文本后按键的队列路径。
- 显示去抖取消不再取消焦点确认；确认查询被其他 AX 查询取代时重新安排。调度器抽为 Foundation 同源模块，覆盖重复检查与停止。
- 无 `Intl.Segmenter` 的回退识别低代理项，避免退格留下孤立代理项；旧浏览器回退仅保证码点边界，不保证所有组合字素。
- PIN 失败预算按监听器统一计数，最多保存 5 个时间戳，每次尝试清理过期记录；不信任客户端自报属主作为限速身份，停止时清空。（M20 取代：监听器统一计数 → 按来源 IP 有界桶 + 全局指数退避）

验证范围：本轮 **host-only**，新增 DOM 边界替身执行真实页面脚本，以及 pasteboard/HID 边界替身编译真实注入器。修复前页面 5 项、注入器容量/复制、焦点确认、认证记录增长均呈 RED，修复后回归转 GREEN。旧 M16–M18 的真机记录属于旧提交，本轮未重新部署平板，仍需复测手机真实输入法、跨宿主编辑、受保护输入、热重启和并发停机；不将宿主机替身测试申报为真机验收。协议 `PAGE_VERSION` 保持 3。（M20 取代：PAGE_VERSION 3 → 4，信封凭据 `pin` → `token`）

第二轮冷审另补 5 项跨层边界（仍为 host-only）：拆批逐请求提交已确认的文字镜像，首个失败立即停止余批，避免重放已经生效的删除；焦点变更向注入队列提交取消屏障，页面 POST 附带已知焦点并在服务端拒绝过期焦点；长轮询携带已知焦点，避免重挂间隙丢更新；Tablet 模式取消防抖/草稿世代且服务端禁止迟到输入重新认领；多 text 批遇到外部复制时更新恢复快照；HID 设备引用通过共享、可测试的 retained slot 原子查找并持有，设备移除不能在查找与 retain 之间释放它，后台路径不进行主线程同步调用。焦点变化无法撤回已经送到系统的当前一次按键/粘贴，取消的是其后的 plan；需结合真实 AX 令牌时延理解此边界。

### M20：维护者审查整改（PR #452，4 blockers + 1 merge-review finding）

维护者审查（逐字见 `pr452-reviews.txt`）→ 全数整改 + 同源回归，真机重新认证：

- **P0 PIN 爆破** → 高熵配对令牌（`OPDRemoteProto`：32 符号字母表无 0/O/1/I，8 位 = 2^40 熵；可自定 6–12 位；旧 4 位 PIN 迁移时必然重生成 —— `RemoteKeyboardToken` pref + 设置页令牌字段 + "New token" 按钮；store didSet 递归守卫回退）。失败预算改键：**按来源 IP 滑动窗**（5 次 / 60 s，桶映射上限 64 IP、最旧末次失败先逐出）+ **全局指数退避**（触发 → `window · 2^(trips−1)`，上限 15 min；退避期间正确令牌也被拒 → 403 `rate_limited` + `retry_after` 秒；成功复位 trips 并只清该 IP 的桶）。`validateCredentialLocked(attempted:ip:now:)` seam + `CredentialOutcome {ok, badToken, rateLimited}`；`isThrottled` seam 及其向量保留。
- **P0 跨站简单请求爆破** → `headerRejection` 纯 seam，仅对 POST /event 强制（GET 豁免 —— 键入 URL 的文档导航发 `Sec-Fetch-Site: none`）：`Host` 存在 / 单 token / host-part ∈ allowedHosts（mDNS + LAN IP + 回环，忽略端口）；`Content-Type` 必须 `application/json`（前缀、大小写不敏感、容忍 charset —— 无头 curl 也必须带）；`Origin` 缺失或 `null` 放行，否则必须等于 `http://<Host>`；`Sec-Fetch-Site` 仅在 Origin 为真实 web origin 时校验（保住 file:// 两字段 harness）。分类计数（`header_bad_host` / `header_bad_origin` / `header_bad_site` / `header_bad_content_type`）经 `noteCounter`，暴露于 `/status` `counters`。`parseRequest` 在既有 headCap 内收集小写首值头。
- **P1 queuedPlans 上限** — 分支已修（`tests/remote_injector_swift_test.swift:73-80` 覆盖）；审查者看到的是过期 fork head `bfd8c67`。
- **P1 观察门** → `OPDFocusObservePolicy.shouldObserve(autoPopupEnabled:remoteKeyboardEnabled:)` seam；monitor 只门控**常驻**路径（`handleFrontAppChanged` 早退+detach、`attachObserver` 内 guard —— 覆盖事件驱动的 `reevaluateAfterExternalTap` 调用点、`refreshSettingAndTrust` 按 shouldObserve 评估/否则 detach）；tap/双击/secure 路径不门控（auto-popup 关时双击呼出仍工作）；`store.onRemoteSettingChanged` 钩子接 `focus.refreshSettingAndTrust()`；store 经注入的 `remoteEnabledProvider` 为真值源。`LESSONS_LEARNED.md` 移除 `L-23`（被此门取代）；PR 正文 `Fixes #451` → `Refs #451`。
- **Merge-review finding** — `OPDSettingsViews.swift` `requestKeyboard(explicit:false)` 在主合并中丢失 peer 抑制条件；经共享 seam 恢复（`OPDFocusSuppressionPolicy.shouldSuppressAutoShow(silenceOnExternalKeyboard:, hasKeyboardPeer:)`，镜像 onboarding 落点）。
- **Java skip** — `/usr/bin/javac` 存根存在但无 JDK，`shutil.which` 永不停用 APK 编译；`test_switch_serialization.py` 改真实 `-version` 探活（`_toolchainUsable`）。

### M21：用户反馈双缺陷修复（同批 ⌘V 双重粘贴 + 接管/再配对陈旧镜像）

用户报告两个缺陷，均真机复现后才修（Red→Green，双树实证）：

- **Issue 1（同批粘贴双份）**：页面实时按键随 pending text 同批下发（M12），注入器 `typeText` 借用剪贴板（NSPasteboard + Cmd+V）而恢复只在批末执行 → 批内 ⌘V 粘出借用的打文字（live：`QW`+⌘V → `QWQW`）。修法：`restoreIfBorrowed`（`OPDClipboardPolicy.shouldRestore` 同契约守卫、幂等 —— 批末恢复见更新 changeCount 自动跳过）在任何非 text 计划（keyPress/clearAll）前恢复用户剪贴板；M12「文字先于按键落地」语义保持（settle 已在 `typeText` 内支付）。Red→Green：`remote_injector_swift_test` 同批向量（pre-fix `["QW","QW"]` → post-fix `["QW","ZZMARK"]`）+ 全混合链向量 `[typeText, keyPress, typeText, clearAll]`（pre-fix `["QW","QW","EE"]`，post-fix `["QW","ZZMARK","EE"]` + 剪贴板 `ZZMARK` 存活）。
- **Issue 2（接管/再配对陈旧镜像）**：另一台手机接管后本页再配对（或经 ping 重认领），已确认镜像 `sent` 陈旧 → 后续编辑吃掉对方新打的字（live：A `aa` → B 接管 `bb` → A 再配对 → A 清空重打 `cc` → 旧版文档 `aacc`，B 的 `bb` 被吞；纯退格两路径结果相同 —— 各删一字 —— 损伤只在编辑缓冲显现）。修法：`clearDraft()` 挂到 409 `owner_taken`、hello 再配对成功、以及 `/status` 轮询 `you` 非 owner→owner 翻转（双机后台化、未见 409/hello 的重认领路线 —— `prevYou` 捕获 + 翻转检测，`s.you` null/undefined 归一 `"none"`）。Red→Green：`remote_page_js_test` 内联页 DOM harness 三向量（409+再配对 / 空闲接管+再配对 / 轮询翻转）+ 未确认缓冲重配对向量（`input()` 替换式 pad 建模「清空重打」语义）。
- 验证：host-only 同源（JSC harness 执行真实内联页 + 编译真实注入器，Red→Green 双树实证：新向量在 base 树全红、HEAD 树全绿，旧向量两树全绿）+ 真机复验（`hot_deploy` pids=[35619]、`new_ips=0`）：Issue 1 实机 `QWZZMARK` + 剪贴板 `ZZMARK` 恢复；Issue 2 实机浏览器页 E2E（A `aa` → B 接管 `bb` → A 再配对 → A 打 `cc` → 文档 `aabbcc`，pre-fix `aacc`）。两轮冷审均 **PASS_WITH_NOTES**（0 major）：第一轮 5 findings 全采纳/披露；第二轮 OPEN-1（`none→owner` 翻转清掉无主间隙里已 acked 的 pad 内容，≤20 s 窗口、文档保留文字 —— 既有「属主切换 → 新鲜缓冲」契约一致后果）入 PR 局限性，OPEN-2/OPEN-3（既有代码 nit）留作未来项。协议 `PAGE_VERSION` 保持 4。
- 页面：`PAGE_VERSION` 3 → 4（仅 bump、无服务端硬门 —— 旧页退化为 400 `bad_request` → 重配对）；令牌输入正则 `/^[A-HJ-NP-Z2-9]{6,12}$/i`、`opdToken` localStorage、信封键 `token`、rate_limited 文案用 `j.retry_after`。
- **冷审跟进（`5c005ca` 复审 → FIX_BEFORE_PR → 全数修毕）**：① [D6 major] 令牌大小写归一化死角 —— store `didSet` 提交前 `uppercased()`（两级收敛守卫）+ `loadOrMigrateRemoteToken` 启动自愈（持久化归一值）+ 新纯 seam `OPDRemoteProto.normalizedToken`（同源 Red→Green 向量）；`validateToken` 文档改为真实契约（校验大小写不敏感、**边界归一化**）+ `isASCII` 守卫（Unicode 大写可扩展越过长度门 —— 连字符向量）。② [D7 minor] 向量纠正 —— `"ABC123"` 重标（6 位含排除数字 1）+ 补 alphabet-pure 下限向量 `"ABC23"`。③ [D6 minor] 设置页令牌字段改**提交时校验**（本地草稿 + Return 提交 + 内联合法性提示 + "New token" 同步草稿；逐键回退使手输不可用）。④ [D3 minor] 未计数分支补 `noteCounter`（`auth_bad_request` / `auth_bad_token` / `auth_rate_limited`（全局退避服务路径）/ `bad_request` / `owner_taken` ×3 / `local_mode`+`focus_changed`（复用 rejection 键）/ `accept_required`，L-06）。⑤ [D6 nit] `isASCII` 守卫（同 ①）。Swift 6 严格并发下 `remoteEnabledProvider` 非隔离闭包捕获 `@MainActor` store 的告警留作未来项（现调用点全在 MainActor）。
