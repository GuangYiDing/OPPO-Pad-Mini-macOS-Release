<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# RFC：借鉴 `onepluspad-2pro-macos` 升级 OPD2515 引导 UI、预构建分发与 OTA 体验

> **状态**：Draft / 评审中  
> **参考项目**：[`yzddmr6/onepluspad-2pro-macos`](https://github.com/yzddmr6/onepluspad-2pro-macos)（`v1.1.0`，SM8750P `erhai`）  
> **适用目标**：OPPO Pad Mini（`OPD2515` / `OP6548L1`，SM8845P `canoe`）及配套 Fork `GuangYiDing/UniXNU`（`opd2515` 分支）  
> **红线前置**：本 RFC 所有落地 PR 必须 100% 遵守 [AGENTS.md](../AGENTS.md) 安全红线——**严禁刷写/劫持 `boot_a`、`abl_*`、`xbl_*`、`efisp`、`persist`**，严禁在主仓新建 `UniXNU` `.patch` 目录，严禁分发 Apple 闭源文件、未授权高通/OPPO 专有固件或已链接 GPL+APSL 内核产物，保持 `p17 unixnu_esp` GPT 类型为 `0700` 且保留低位内存禁区。

---

## 一、背景与现状对比

`yzddmr6/onepluspad-2pro-macos` 在 UniXNU 生态中实现了消费级水准的引导视觉、零主机编译门槛安装与免电脑自升级体验。但 OPPO Pad Mini（`OPD2515`）在启动链、硬件规格与安全模型上与 `erhai` 存在本质差异，且 OPD2515 在**签名信任模型与双槽 macOS 原生 OTA** 上已有更强的基础。

下表逐项对齐双方现状，明确**直接吸收什么、改造适配什么、绝不盲抄什么**：

| 维度 | OPD2515 当前实现 | `onepluspad-2pro-macos` 实现 | 借鉴策略与差异判定 |
|---|---|---|---|
| **底层引导链** | XBL → **GBL (`BDS.efi` + `efisp/BOOTENTRIES`)** → `p17 unixnu_esp` (`0700`, 512 MiB) → `UniXNU.efi` → `DarwinBoot.efi` | XBL → ABL → **劫持 `boot_a`（Stage 0 + 板级 UEFI）** → `macos_esp` (1 GiB) → `UniXNU.efi` → `DarwinLoader` | **绝不抄袭 `boot_a` 劫持**；坚持 OPD2515 纯 GBL + `p17` 无损双系统路线 |
| **UEFI 启动菜单 UI** | `GuangYiDing/UniXNU` `UiOcLike.c`：8×16 像素缩放 ASCII 文本（非 ASCII 显示 `?`），无圆角、无图标、无中文 | `UiPicker.c` + `PickerLogic.h` + `gen-picker-assets.py`：2-bit RLE 4×4 超采样圆角、几何图标、Noto Sans CJK SC 双语字形子集、暗色大卡片 + 胶囊栏 | **高优先吸收（PR-1）**；核心改造点是适配 OPD2515 **竖屏 `1680×2520`**（原版 `w < h` 直接拒绝渲染）并保留双槽 Boot Guard 提示 |
| **UEFI 触控输入** | 仅音量键 / 电源键（`SimpleTextIn`） | `ErhaiTouch.c` 共享 `Nt36536Protocol.h` 在倒计时期间下发触控固件并暴露 `EFI_ABSOLUTE_POINTER_PROTOCOL` | **分阶段吸收**：Phase 1 先接标准 `EFI_ABSOLUTE_POINTER_PROTOCOL` + 按键；Phase 2 再只读评估 Goodix GT9966（`CB79` + GENI SPI）在 GBL UEFI 下的可行性与 GPIO 还原安全 |
| **OTA 升级架构** | macOS 原生 `OPDTouchControl` + `OPDUpdater` + `ota_local_build.py`：**Ed25519 强签名** + Developer ID 团队钉定 + HTTP Range 拉取 30 MiB Apple `kernelcache` + `p17` `macos-next` 双槽 + PMK8550 SDAM Boot Guard | 常驻 ESP 的迷你 Linux 环境 + 两阶段自举（先更新安装器、再更新系统）；**无独立签名**，信任链依赖 GitHub Release | **保留 OPD2515 更强的 Ed25519 签名与原生 macOS 更新体验**；核心补齐「免编译预构建 `.o` 分发」，把平板 OTA 从 15–25 分钟降到 < 2 分钟 |
| **合规分发模式** | `--mode oss-only`（仅 EFI + 随行套件）与 `--mode source-build`（平板下载完整源码包并本地编译 XNU + 驱动） | 发布 4 个纯净未链接 `tar.zst`（`boot` / 未链接 `kernel .o` / `userland` / `host-tools`）+ `prebuilt-manifest.json` + 黑名单审计，设备端只做链接 | **高优先吸收（PR-2）**；新增 `--mode prebuilt-unlinked` + `FORBIDDEN_*` 强制合规黑名单门禁 + 组件源码指纹校验 |
| **用户态随行组件同步** | 5 套独立 `releases/companion/*.tar.zst`，与 `kernel.macho.trustcache` 中的 `OPDCamera.systemextension` CDHash 需人工/脚本联动 | 全部打进只读项目映像（Project Image）随 `BOOT.BIN` 原子替换并叠挂 `/opt/erhai` | **渐进借鉴（PR-3）**：受限于 `p17` 仅 512 MiB 与 macOS SystemExtension / AuthorizationPlugin 签名要求，优先做 manifest 事务化绑定，长期评估轻量只读 CLI/脚本映像 |
| **0→1 初装环境** | 需 Apple Silicon Mac 本地编译 `boot.img` + `build_shngroot.py`（从 Apple IPSW 组装 `16.395 GiB` 根盘） | `fastboot boot installer.img`（基于作者自维护的 SM8750 主线 Linux）+ LVGL 9.6.1 触控 UI + `apple_aea.py` 平板端直拉解密就地组装 | **长期路线（PR-4）**：SM8845P 尚无主线 Linux，短期先减负宿主机（免 Mac/Xcode 预构建 + AEA 直拉），长期评估基于 OPPO 官方开源 GKI 内核的 GBL RAM `installer.img` |

---

## 二、总体架构与分阶段落地路线图

```mermaid
flowchart LR
    P1["PR-1: UEFI 图形引导菜单<br/>(UniXNU.efi 竖屏 1680x2520)"]
    P2["PR-2: 合规预构建分发 +<br/>平板免编译 OTA 加速"]
    P3["PR-3: Manifest 事务联动<br/>与轻量只读项目映像评估"]
    P4A["PR-4A: 宿主机减负<br/>(跨平台免编译构建)"]
    P4B["PR-4B: SM8845P GKI<br/>LVGL installer.img (远期)"]

    P1 --> P3
    P2 --> P3
    P2 --> P4A
    P4A --> P4B
```

| 阶段 | 目标与用户收益 | 涉及仓库 | 优先级 | 风险等级 |
|---|---|---|---|---|
| **Workstream 1（PR-1A / PR-1B）** | 消费级暗色圆角中英双语 UEFI 引导菜单，彻底告别像素块 ASCII TUI | `GuangYiDing/UniXNU`（`opd2515`）+ 本仓 `releases/efi/` | **P0** | 低（纯只读渲染，保留原 `UiOcLike` 降级路径） |
| **Workstream 2（PR-2A / PR-2B）** | 新增合规未链接预构建分发模式；平板 OTA 跳过 XNU/驱动编译，仅本机 `XnuPrelink`，耗时从 ~20 分钟缩至 < 2 分钟 | 本仓 `scripts/`、`tools/tablet/OPDUpdater/`、`tests/` | **P0** | 中（强依赖合规黑名单审计与源码指纹门禁） |
| **Workstream 3（PR-3A / PR-3B）** | 随行套件与 `OPDCamera` TrustCache CDHash 事务化原子绑定；评估只读项目映像可行性 | 本仓 `scripts/`、`tools/tablet/OPDUpdater/`、`board/opd2515/` | **P1** | 中（需严控 512 MiB ESP 容量与 SystemExtension 兼容性） |
| **Workstream 4（PR-4A / PR-4B）** | 0→1 初装门槛大幅降低（先跨平台免 Xcode，远期评估基于 OPPO 开源 GKI 的平板端 LVGL 安装器） | 本仓 `scripts/` + 独立内核构建工装 | **P2** | 高（强依赖 SM8845P GKI 内核驱动可用性） |

---

## 三、Workstream 1：UEFI 图形化引导菜单（`UniXNU.efi`）详细设计

### 3.1 仓库边界（严格遵守跨仓规范）
* 所有 UEFI C 源码修改提交至 **`GuangYiDing/UniXNU` 的 `opd2515` 分支**（严禁在主仓新建 `UniXNU` `.patch` 目录）。
* `GuangYiDing/UniXNU` 合入并编译 `UniXNU.efi` 后，主仓 PR 同步更新：
  * `scripts/setup_build.sh`（更新 `UNIXNU_COMMIT`）
  * `releases/efi/UniXNU.efi`、`releases/efi/unixnu.toml.template`、`releases/SHA256SUMS.txt`
  * `THIRD_PARTY_NOTICES.md` / `releases/efi/LICENSE`（新增 SIL OFL 1.1 字体声明，对应 Noto Sans CJK SC 字形子集）

### 3.2 渲染架构与资产管线
直接借鉴 `onepluspad-2pro-macos` 的零运行时依赖渲染模型，放入 `GuangYiDing/UniXNU/package/UniXNUPkg/Library/UniXNULib/`：

1. **离线确定性资产生成器**（`scripts/gen-picker-assets.py` → `PickerAssets.h`）：
   * **圆角蒙版**：4×4 超采样生成 16×16 左上四分之一圆 2-bit 覆盖率表（`gPickerCornerMask[16][16]`），四象限镜像绘制抗锯齿圆角卡片与胶囊按钮。
   * **程序化几何图标**：离线用 Pillow 4× 超采样绘制 144×144 主入口图标（macOS Stable、macOS Next / Canary、Android、Generic）和 36×36 底部工具图标（重启、关机、UEFI Tools、Fastboot、语言切换），全矢量几何无版权争议。
   * **中英双语最小字形子集**：从 SIL OFL 1.1 的 `NotoSansCJK-Regular.ttc`（SC face）抽取界面固定文案 + Boot Guard 提示 + ASCII 可打印字符（含数字/版本号/符号），支持 2 档字号（如 44 px 正文/标题 + 32 px 副标题/提示，或统一 44 px 保证体积极致紧凑）。
   * **2-bit RLE 压缩**：`byte = ((run_len - 1) << 2) | alpha2`（`run_len ∈ [1..64]`，`alpha2 ∈ [0..3]`），单二进制头文件体积控制在 **~40–70 KiB** 内，保持 `UniXNU.efi` 总大小 < 220 KiB。
   * 提供 `--check` 模式纳入 CI，防止手改生成头文件导致漂移。

2. **竖屏 + 横屏双自适应纯逻辑布局引擎（`PickerLogic.h`）**：
   * **关键差异修正**：`erhai` 原版 `picker_compute_layout` 硬性要求 `w >= h` 且 `w >= 1600 && h >= 900`，在 OPD2515 的 **竖屏 `1680×2520`** GOP 帧缓冲上会直接返回 `0` 退回旧 UI。
   * 新版 `PickerLogic.h` 保持**零 UEFI/内核依赖**（便于主机端 C 单测），支持两种模式自动切换：
     * **竖屏模式（`w < h`，OPD2515 主路径 `1680×2520`）**：
       * 顶部标题栏（`top_h = 112 px`）：左标题 `OPPO Pad Mini · UniXNU`，右版本号 + 硬件标识，底 1 px 分割线 `#262A33`。
       * 琥珀色告警带（`notice_y = top_h + 24 px`）：专用于展示 `BootGuard.c` 回退/故障提示（自动中英翻译）。
       * **主系统卡片区**（纵向全宽大卡片列表，或 2 列宽卡片 + 全宽主卡）：
         * OPD2515 `unixnu.toml` 默认有 2 个 XNU 槽位（`macos-stable`、`macos-next`）+ 重启 Android，采用**纵向圆角大卡片**（宽 `1360 px` × 高 `260 px`，左图标井 `180×180` + 右侧主标题 + 副标题/槽位状态徽章如 `Stable` / `Next · Canary`），即使未来增加至 4 个入口也不截断、不挤爆宽度。
       * 倒计时状态带（`status_y`）：`3 秒后启动 macOS 27.3 (Stable)` / `Booting ... in 3 s`。
       * 底部胶囊工具栏（`pill_y`）：支持自动折行（2×2 或 1×4 胶囊按钮）：`重启 Android`、`关机`、`UEFI Tools`、`中文 / EN`。
       * 底部操作提示带（`hint_y`）：`音量+/-：选择   电源键：确认`（若检测到 `EFI_ABSOLUTE_POINTER_PROTOCOL` 则追加 `触控：点击选择/启动`）。
     * **横屏模式（`w >= h`，兼容外接显示器 / QEMU / 其他 UniXNU 设备）**：
       * 沿用横向并排大卡片（最多 4 张）+ 单行底部胶囊栏布局，与 `erhai` 体验一致。

3. **与现有 `UniXNULib` 集成与无缝兼容**：
   * 在 `Config.c` 扩展 `[ui]` 段（完全向后兼容现有 `unixnu.toml`）：
     ```toml
     [ui]
     theme = "picker"   # 新增：picker（默认新版）| oclike | classic
     lang = "zh"        # 新增：zh | en（支持界面实时切换）
     scale = 4          # 保留，供 oclike/classic 降级路径使用
     ```
   * 保留 `UiOcLike.c` / `Ui.c` 作为 fallback：当分辨率低于最小阈值（如 `< 800×600`）或配置 `theme = "oclike"` / 无 GOP 时平滑回落。
   * **与 `BootGuard.c`（`qcom-sm8845`）深度联动**：将 `BootGuard.c` 现有的英文回退提示字符串（如 `macos-next failed twice; falling back to macos-stable`）全部纳入 `NOTICE_MAP` 双语映射，并在故障触发时用琥珀色 `#F5B971` 高亮醒目展示。
   * 统一色板（与后续可能的图形工具一致）：背景 `#0A0B0E`、卡片 `#14161B`、选中态 `#20242D`、默认边框 `#262A33`、选中边框 `#E8ECF4`、图标井 `#1B1E26`、主字 `#F2F4F8`、次字 `#8E94A0`、琥珀警告 `#F5B971`。

4. **UEFI 触控输入（两阶段规划）**：
   * **Phase 1（随 PR-1A 交付）**：在 `Menu.c` 增加标准 `gEfiAbsolutePointerProtocolGuid` 轮询/事件支持（与 `SimpleTextIn` 音量键/电源键并存），接入 `picker_hit_test` / `picker_resolve_tap`（点一次选中并暂停倒计时，再点一次确认启动；点语言胶囊切换中英）。
   * **Phase 2（独立硬件研究 PR，可选）**：OPD2515 使用 **Goodix GT9966**（GENI SPI + `CB79`）。接入 UEFI 触控前必须先做**只读探针验证**：确认 GBL 阶段 GT9966 是否已有片上闪存/固件就绪（无需像 NT36536 那样热下发固件）、SPI 总线时钟是否由 UEFI 已开启、退出菜单进入 `DarwinBoot` 前是否必须完整恢复 TLMM GPIO/IRQ 寄存器（`L-20` 停机屏障），避免干扰 macOS `Opd2515TouchHid` 启动。

### 3.3 PR-1 验证标准
* **Gate C 主机单测**：新增 `PickerLogic.h` + `Blend2`/RLE 解码主机单测，覆盖 `1680×2520` 竖屏、`2520×1680` / `3392×2400` 横屏、边界低分辨率降级、1~4 OS 槽位与工具栏折行、触控坐标缩放与命中测试，确保零越界/重叠。
* **离屏视觉验收**：主机侧编写轻量模拟渲染器把 `UiPicker.c` 输出保存为 `1680×2520` PNG，检查竖屏排版、中文字形、Boot Guard 琥珀色横幅与圆角抗锯齿质量。
* **真机验收**：先通过纯内存 `fastboot boot` 验证新 `UniXNU.efi` 启动菜单渲染、音量键切换、中英切换、倒计时自动启动、以及 `macos-next` 故障回退文案，确认 `smmu_err=0` 后再更新 `releases/efi/UniXNU.efi`。

---

## 四、Workstream 2：合规预构建分发与免编译 OTA 加速（`prebuilt-unlinked`）

### 4.1 痛点分析与合规红线
OPD2515 现有免电脑 OTA（`OPDTouchControl → 系统更新` → `OPDUpdater` → `scripts/ota_local_build.py`）架构非常扎实（Ed25519 签名 + HTTP Range 仅拉取 ~30 MiB Apple `kernelcache` + 双槽 Boot Guard），但 `--mode source-build` 存在两个体验瓶颈：
1. **初始化重**：平板需下载完整 LLVM 工具链与全部源码树（数 GB 空间）；
2. **升级慢**：每次小版本升级都要在平板本地从头编译 XNU 内核与全部驱动 C++ 代码（15–25 分钟，机身发热明显）。

`onepluspad-2pro-macos` 证明了一条完全合规且高效的加速路径：**将“编译”与“链接”分离**。
* **可分发（开源 + 公开工具链产物，不含 Apple/专有内容）**：自编 XNU 未链接对象、OPD2515 驱动未链接静态库/目标文件（`.a`/`.o`）、UEFI 引导程序、开源随行套件、`XnuPrelink` 工具本身；
* **严禁分发（必须在用户设备上本地完成）**：Apple `kernelcache`、已链接的 `kernel.macho`（因含 Apple 闭源 kext 与 APSL/GPL 混合链接）、`kernel.macho.trustcache`、`kernel.macho.vroot`、`kernel.macho.gpuaddon`（含本机提取的高通 GPU 固件）、`scratch-data.img`、任何高通/OPPO 原厂固件（`.mbn`/`.fw`/`bdwlan.elf`）。

### 4.2 预构建归档拆分与合规门禁（`scripts/prebuilt_release.py`）
新增独立的打包与校验模块 `scripts/prebuilt_release.py`，并接入 `scripts/build_ota_manifest.py --mode prebuilt-unlinked`：

1. **合规发布资产清单（随 GitHub Release 发布，并由现有 Ed25519 私钥签名）**：

| 归档 / 文件 | 内容 | 是否含 Apple / 专有固件 | 预估体积 |
|---|---|---|---|
| `opd2515-prebuilt-boot.tar.zst` | `UniXNU.efi`、`DarwinBoot.efi`、`unixnu.toml.template`、`LICENSE`（含 OFL-1.1 全文） | 否 | < 0.2 MiB |
| `opd2515-prebuilt-kernel-objs.tar.zst` | **仅限纯开源未链接对象**：5 个洁净静态库（`libArmCpu.a`、`libArmDTPlatform.a`、`libAppleKeyStoreState.a`、`libpthread_kernel.a`、`libNativeGOPPresenter.a`）+ 纯 BSD 驱动 `.o`；**严格排除**已链接 `mach.development.*`、含固件的 `Opd2515GpuFirmware.o`/`Opd2515WifiBdf.o`、组合包 `libNativeLegacyDisplay.late.a`、每机私钥 `RootAnchor.o`、GPL-2.0-only `iris_*.o` 及绑定 Apple VA 的 `*.late.o`/`*-addresses.o` | 否 | ~4–6 MiB |
| `opd2515-<release>-src.tar.gz` | 随单伴随的开源源码包（供本机编译固件 `.o`/`iris_*.o`/`RootAnchor.o` 与本地 XNU + `XnuPrelink` 链接） | 否 | ~5 MiB |
| `releases/companion/*.tar.zst` | 现有 5 套 Developer ID 签名的开源随行套件 | 否 | ~25 MiB |
| `prebuilt-manifest.json` | 每个组件由源码算出的确定性版本指纹（`unixnu_commit` / `board_toml` / `board_dts` / `xnu_patches` / `driver_sources`） | 否 | ~1 KiB |
| `manifest.json` + `.sig` | 现有 Ed25519 签名清单（比 `erhai` 多一层密码学防篡改保护） | 否 | ~6 KiB |

2. **确定性归档与强制合规黑名单审计**：
   * 打包使用确定性 `tar`（`uid=gid=mtime=0`、排序成员、禁止绝对路径/`..`/逃逸符号链接）+ `zstd -15`。
   * 打包后与消费前双端强制执行黑名单审计（同时纳入 `scripts/preflight_audit.py` 与 `tests/`）：
     * `FORBIDDEN_SUBSTRINGS`：`kernel.macho`、`kernelcollection`、`kernelcache`、`boot.img`、`payload.img`、`trustcache`、`gpuaddon`、`vroot`、`scratch-data`、`data-`、`.dbr`、`gen80900_`、`bdwlan`、`regdb.bin`、`amss`、`capture/`、`inputs/`、`libclang_rt.cc_kext`、`corecrypto`（闭源段）、`AppleKeyStore`（闭源段）等；
     * `FORBIDDEN_SUFFIXES`：`.ipsw`、`.dmg`、`.pkg`、`.aea`、`.mbn`、`.mdt`、`.fw`、`.bin`（对白名单外二进制拦截）；
     * `FORBIDDEN_BINARY_MARKERS`：扫描 `.o`/`.a` 中是否误混入 Apple 专有运行时/profile 标记（如 `libclang_rt.cc_kext`、`___llvm_profile_register_function`）。
   * **本地源码指纹防漂移校验**：主机开发者使用 `--prebuilt auto` 时，重新计算本地源码组件指纹并与 `prebuilt-manifest.json` 逐项核对，任一不匹配立刻报错停止（防错版混用）。

### 4.3 改造 `scripts/ota_local_build.py` 与 `OPDUpdater`
1. **平板端极速链接流程（`ota_local_build.py link-prebuilt`）**：
   * `OPDUpdater` 校验 `ota-manifest.json` 的 Ed25519 签名与各预构建归档 SHA-256；
   * 执行合规解包审计（拒绝任何非法路径或黑名单文件）；
   * 复用本机已缓存的 Apple `26C5035r` `kernelcache.decompressed`（若缺失则沿用现有 HTTP Range 30 MiB 直拉流程）；
   * 复用本机已验证符合 `gpu-firmware.pins` / `wifi-bdf.pins` 的用户自提固件与 `opd2515-gpu-addon.bin` / `opd2515-owner-trust-gpu.bundle`；
   * **跳过全部 XNU/C++/Rust 编译**，直接调用预构建 `XnuPrelink` 将 `opd2515-prebuilt-kernel-objs` 与本地 Apple `kernelcache` 链接成新的 `kernel.macho`，重新生成 `.adt` 与 `.trustcache`；
   * 按现有双槽流程写入 `p17 unixnu_esp` 的 `macos-next` 槽位，上膛 Boot Guard，重启试跑，进入桌面后自动或手动升格为 `macos-stable`。
2. **保留双模式降级**：
   * `ota-manifest.json` 允许同时声明 `prebuiltUnlinked` 与 `sourceBuild` 入口；
   * 普通用户默认走 `prebuilt-unlinked`（**< 2 分钟、无需初始化完整 LLVM 编译环境**）；
   * 需要自改驱动/内核补丁的开发者可继续走 `source-build`。
3. **宿主机端同样受益**：
   * `scripts/build_and_audit.sh` 可增加 `--prebuilt auto|<dir>` 选项，Mac 宿主机新用户无需本地编译 20 分钟 XNU/LLVM，几分钟内即可用预构建 `.o` + 本机提取固件 + Apple IPSW 组装出 `out/opd2515-stage6b.img`。

### 4.4 PR-2 验证标准
* **Gate C 主机单测（Fail-before-Fix）**：
  * 合规黑名单拦截用例（故意塞入 `.mbn`、`kernel.macho`、`../escape` 软链、`libclang_rt.cc_kext` 标记必须 100% 拦截失败）；
  * 源码指纹漂移拦截用例（改 1 字节 `board.toml` 必须拒绝不匹配的 `prebuilt-manifest.json`）；
  * `ota_local_build.py link-prebuilt` 端到端 Mock 测试（校验 NDJSON 进度流、Ed25519 签名验证链与 5 个 ESP 产物哈希校验）。
* **实机双槽 OTA 验收**：在真机从旧版通过 `OPDTouchControl → 系统更新` 拉取本地/测试 Release 的 `prebuilt-unlinked` 清单，验证 `macos-next` 试跑、Boot Guard 计数清零、`opd-hw-check --doctor == HEALTHY`、`smmu_err=0`。

---

## 五、Workstream 3：随行套件原子同步与只读项目映像评估

### 5.1 为什么不能原样照搬 `erhai` 的只读 Project Image
`onepluspad-2pro-macos` 将全部自研用户态组件（含相机 App、状态栏、固件）塞进 `BOOT.BIN` 里的只读项目映像，开机叠挂 `/opt/erhai` 并往 `/Applications` 建符号链接。直接照搬到 OPD2515 会撞上 3 个现实约束：
1. **ESP 容量约束**：OPD2515 存量用户的 `p17 unixnu_esp` 为 **512 MiB**（双槽 5 件套 + `scratch-data.img` 已占 ~311 MiB，仅余 ~200 MiB）；若双槽各内嵌一份数十 MiB 的只读映像，会挤爆 `p17` 并迫使存量用户重分区（违反无损升级原则）。
2. **macOS 系统扩展与授权插件约束**：OPD2515 的 `OPDCamera.systemextension`（CoreMediaIO 扩展）、`OPDUnlockPlugin.bundle`（AuthorizationPlugin）与 `OPDTouchControl`（含 ControlWidget 与特权 `opd-updater` daemon）强依赖 Apple Developer ID 团队签名验证与固定安装路径，通过符号链接指向只读叠挂目录易触发 macOS `sysextd` / `launchd` / AMFI 边界问题。
3. **固件隔离红线**：`AGENTS.md` 严禁随仓分发高通/OPPO 专有固件，用户本机外置固件仍需独立保存在 Data 卷对应目录。

### 5.2 推荐两步演进方案
* **Phase 3.1（PR-3A，推荐优先落地）：OTA Manifest 事务化绑定随行套件与 TrustCache**
  * 在 `build_ota_manifest.py` 中强制校验：当发布包含 `OPDCamera-kit.tar.zst` 时，自动提取其 `OPDCamera.systemextension` 的 `CDHash` 写入 `ota-manifest.json` 的 `companionTrustBindings`；
  * `ota_local_build.py` 在本地生成 `kernel.macho.trustcache` 时，自动把新版随行套件的 `CDHash` 编入 `macos-next` 槽位的 TrustCache；
  * `OPDUpdater` 在用户点击“一键升级”时，将「下载预构建链接 `macos-next` + 暂存新版 5 套随行套件 + 重启进 `macos-next` 后由 `opd-updater` 首次登录自动原子替换并验证 5 套套件」串成单次事务，回退 `macos-stable` 时自动还原上一版套件快照。
  * **收益**：零扩容 `p17`、100% 兼容现有 Developer ID 签名与 `sysextd`，彻底消除「升级了内核却忘了装新版随行套件 / `OPDCamera` CDHash 不匹配」的根源。
* **Phase 3.2（PR-3B，按需评估）：轻量只读核心工具映像（< 15 MiB）**
  * 若后续需要把零 GUI 的核心系统守护进程与 CLI（`opd-hw-check`、`opd-early`、`opd-sleepd`、`opd-tuned`、`opd-colorspace`）与内核强绑定，可将其打成只读 `opd2515-core-tools.img` 随 `kernel-{stable,next}` 槽位挂载至 `/opt/opd2515`；GUI App（`OPDTouchControl`、`OPDCamera`、`OPDPenBridge`、`OPDUnlock`）继续留在 Data 卷标准路径由 Phase 3.1 事务管理。

---

## 六、Workstream 4：0→1 安装减负与 SM8845P `installer.img` 可行性路线图

### 6.1 为什么 OPD2515 短期无法直接复制 `erhai` 的 Linux `installer.img`
`erhai` 能用一条 `fastboot boot installer.img` 在平板上完成全部下载、分区与 APFS 组装，依赖两个前置条件：
1. 作者已先完成 SM8750P 主线 Linux 移植（`linux-sm8750`），能稳定驱动显示、触控、Wi-Fi、电池、UFS 并编译外部 `apfs.ko`；
2. 接受「清空全盘 Android 数据 + 劫持 `boot_a`」的破坏性安装模式。

反观 OPD2515：
* SM8845P（`canoe`）目前没有可用的主线 Linux 桌面内核；
* OPD2515 的核心卖点之一是**无损双系统**（不改 `boot_a`，靠 GBL `BDS.efi` + `p17 unixnu_esp` 共存，且尽量保留原厂 Android 完整可用）。

### 6.2 分阶段可行路线

#### 阶段 4A（中短期可落地，无需 Linux 内核）：宿主机 0→1 构建大幅减负
目标：让首次从零装机的用户**不再必须拥有一台 Apple Silicon Mac + Xcode + 30 分钟全量编译**。
1. **跨平台 Apple AEA / IPSW 流式提取**：借鉴 `tools/apple_aea.py`（纯 Python + `cryptography` 实现 RFC 9180 HPKE 解密 `wkms-public.apple.com` FCS 密钥 + `updates.cdn-apple.com` 按需流式读取），改造 `scripts/build_shngroot.py`（当前已支持跨平台构建，进一步支持全平台免 macOS 原生工具依赖，仅需 `liblzfse`）。
2. **复用 PR-2 的 `prebuilt-unlinked`**：宿主机（Linux / Intel Mac / Apple Silicon Mac / WSL2）只需拉取预构建 `.o` + 本机 ADB 提取的 vendor 固件 + Apple IPSW 成员，几分钟内即可本地链接出 `out/opd2515-stage6b.img` 与 `shngroot` 根盘，零编译 XNU / Mesa / Rust。
3. **跨平台统一向导脚本（CLI / TUI）**：整合 `check_prereqs.sh` → 双槽 `abl_a`/`abl_b` 防单槽毒丸体检 → GPT 只读备份 → 展示精确 LBA 确认 → 分区/写盘/导入 ESP，进一步压低新手出错率。

#### 阶段 4B（远期探索）：基于 OPPO 开源 GKI 内核的 GBL RAM `installer.img` + LVGL 触控安装器
OPPO 已公开 SM8845P 官方内核源码（`oppo/sm8845_b_16.0_pad_mini`，见 [HARDWARE_REFERENCE.md](HARDWARE_REFERENCE.md)）。这为不等待完整主线 Linux 移植提供了一条务实路径：

1. **内核来源（GKI 极简配置）**：基于 `oppo/sm8845_b_16.0_pad_mini` 裁剪构建最小 RAM installer 内核 + 必要 vendor modules（仅保留 `ufs_qcom`、DPU/simpledrm `fbdev`、Goodix GT9966 `evdev`、WCN7750 Wi-Fi、`qcom_battmgr` 电量读取），并针对同版本 GKI 源码编译 `linux-apfs-rw`（`apfs.ko`）。
2. **引导方式（绝不碰 `boot_a`）**：
   * 打包为 GBL 接受的 Android Boot Image v0（沿用 `board.toml` `[bootimg.image]` 参数）；
   * 首次安装仍通过 **GBL Fastboot `fastboot boot opd2515-installer.img`** 纯内存运行；
   * 装好双系统后，可选择性解包常驻到 `p17 unixnu_esp`（前提是新装用户将 `p17` 规划为 `1 GiB` 而非旧版 `512 MiB`），由 `UniXNU.efi` 菜单的「安装与更新 / 救援」项直接启动。
3. **图形前端（直接移植 LVGL 9.6.1 + JSON 协议解耦架构）**：
   * 移植 `boot/installer/ui/` 架构（C/LVGL 9.6.1 + TinyTTF + `NotoSansCJKsc-Regular.otf` + cJSON），按 OPD2515 竖屏 `1680×2520` 定制页面流；
   * 保留 **stdin/stdout 单行 JSON 协议** + `--headless` 离屏截图与 ASan/UBSan 协议回归测试（`shots` + `test-protocol`）；
   * 保留安全护栏：启动即 `blockdev --setro`、长按 2 秒确认、GPT 主备自动备份到 ESP、步骤持久化 `state.json` 断电续跑、HTTP 代理与换网续传、电量 < 30% 拦截。
4. **明确前置解锁条件（Go / No-Go 门禁）**：
   * 在启动 4B 编码前，必须先通过一个最小 **S1 活体 PoC**：用 OPPO 开源 GKI 内核编出最小 initramfs 镜像，通过 GBL `fastboot boot` 在真机实测同时跑通 **① `/dev/fb0` 点亮 + ② Goodix 触屏 `evdev` 上报 + ③ UFS 分区可见 + ④ WCN7750 连上 Wi-Fi + ⑤ `insmod apfs.ko` 挂载读写**。五项任一不通过则暂停 4B，继续深耕 4A + macOS 原生 `OPDUpdater`。

---

## 七、分 PR 拆解与工程门禁计划

每个 PR 落地前均须完整执行：
* `python3 scripts/check_pr_hygiene.py --base origin/main --head HEAD`
* `python3 scripts/preflight_audit.py --public --gate-c-only --no-cache`
* 零上下文冷视角软件 Diff Review（[.agents/skills/opd2515-pr-review/SKILL.md](../.agents/skills/opd2515-pr-review/SKILL.md)）

| PR 编号 | 仓库 | 核心交付物 | 关键单测与验收 |
|---|---|---|---|
| **PR-1A** | `GuangYiDing/UniXNU` (`opd2515`) | `scripts/gen-picker-assets.py`、`PickerAssets.h`、`PickerLogic.h`、`UiPicker.c`、`Config.c`/`Menu.c` 接入（含竖屏 `1680×2520` + 横屏自适应、双语、Boot Guard 提示、标准 `EFI_ABSOLUTE_POINTER` 支持） | `PickerLogic.h` 主机 C 单测、RLE 往返测试、`--check` 资产确定性检查、离屏 `1680×2520` PNG 视觉验收 |
| **PR-1B** | 主仓 `OPPO-Pad-Mini-macOS-Release` | 升级 `scripts/setup_build.sh`（`UNIXNU_COMMIT`）、刷新 `releases/efi/UniXNU.efi`、`unixnu.toml.template`（`theme = "picker"`）、`releases/SHA256SUMS.txt`、`THIRD_PARTY_NOTICES.md` | 真机纯内存 Boot + 双槽 Boot Guard 实测（`smmu_err=0`） |
| **PR-2A** | 主仓 `OPPO-Pad-Mini-macOS-Release` | `scripts/prebuilt_release.py`（确定性打包 + 源码指纹 + `FORBIDDEN_*` 黑名单审计）、`scripts/build_ota_manifest.py --mode prebuilt-unlinked`（Ed25519 签名） | Gate C 黑名单注入拦截单测、指纹漂移拦截单测、Ed25519 签验往返单测 |
| **PR-2B** | 主仓 `OPPO-Pad-Mini-macOS-Release` | `scripts/ota_local_build.py link-prebuilt` + `OPDUpdater` / `OPDTouchControl` 优先消费预构建 `.o`（保留 `source-build` 降级）+ `scripts/build_and_audit.sh --prebuilt` | `ota_local_build` Mock 端到端单测 + 真机零电脑双槽 OTA 实测（计时与 `opd-hw-check --doctor`） |
| **PR-3A** | 主仓 `OPPO-Pad-Mini-macOS-Release` | `ota-manifest.json` 事务化绑定 5 套随行套件与 `OPDCamera` CDHash；`OPDUpdater` 跨槽切换同步/回滚随行套件 | Gate C CDHash 一致性单测 + 随行套件回滚恢复单测 |
| **PR-4A** | 主仓 `OPPO-Pad-Mini-macOS-Release` | 跨平台 `apple_aea.py` 流式 IPSW 解密接入 + 宿主机免 Mac/Xcode 预构建拼装工具链 | 跨平台（Linux/macOS）干跑与向量校验单测 |
| **PR-4B** | 独立 PoC / 后续立项 | 基于 OPPO 开源 GKI 的 SM8845P RAM `installer.img` S1 活体 PoC + LVGL 9.6.1 触控界面 | S1 五项硬件活体门禁 + Headless LVGL ASan/UBSan 协议测试 |

---

## 八、开放决策点（启动 PR-1A 前确认）

1. **PR-1A 默认语言与入口文案**：开机启动菜单默认语言设为 **中文（`zh`）** 还是 **英文（`en`）**？（支持通过底部胶囊按钮一键切换，建议默认 `zh`，同时在 `unixnu.toml` 暴露 `lang = "zh"` 可配置。）
2. **PR-1A 是否需要增加「重启到 GBL Fastboot」胶囊按钮**：OPD2515 已有已证实的 SPMI v8 0 按键进 GBL Fastboot 原语（`sdam@7148 = 0x7a`），可在 UEFI 菜单直接提供一个「Fastboot」胶囊按钮，彻底省去关机按 `Vol+ + Power` 进 GBL Fastboot 的步骤。
3. **PR-2A 预构建发布策略**：是否在 GitHub Release 中同时保留 `--mode source-build` 与 `--mode prebuilt-unlinked` 两条轨道（推荐：双轨并存，默认走 `prebuilt-unlinked`，高级用户可切回 `source-build`）。
