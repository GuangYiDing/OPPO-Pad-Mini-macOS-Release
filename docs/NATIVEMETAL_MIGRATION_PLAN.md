# OPD2515 NativeMetal 移植适配与上游同步工程方案

> 本文档记录 OPPO Pad Mini (`OPD2515` / SM8845P / Adreno 829) 从已废弃的 `AdrenoMetal`（`metal2vulkan` + Turnip）平滑演进至 `NativeMetal`（直连 `AIR -> NIR -> IR3 -> PM4`）的工程实施清单、**实测 dry-run 合并冲突图谱**以及 **Go/No-Go 验收门禁**。

---

## 1. 基线快照与同步状态（2026-12-30）

| 仓库 / 分支 | Commit / PR | 状态与说明 |
|---|---|---|
| 上游 `UniXNU/AdrenoMetal` | `a28c12ee` | 已正式标记 Deprecated，仅保留默认回退 |
| 上游 `UniXNU/NativeMetal` (`main`) | `2ff51c48d99817a3ae586108388e8a3af4cd219b` | **已完整合入 Fork（17 个提交）**：`air-v3 + pso-v1` 持久化缓存、UBWC4 生命周期、`SCANOUT_CANCEL_RETURN`、UBO specialization 元数据保留、串行 dispatch 写保序、A740 TPL1/UCHE texture barrier 失效 |
| Fork `GuangYiDing/NativeMetal` (`opd2515`) | `f013f1593157e6e5c45d52df248d59339c5c7cce`（[PR #2](https://github.com/GuangYiDing/NativeMetal/pull/2) + [PR #3](https://github.com/GuangYiDing/NativeMetal/pull/3)） | 已完成：① ABI Bit 9/10 → Bit 25/26 迁移与上游 `2ff51c48` 17 提交合入；② A8xx Compute `THREAD128` 与 Patch `0017`；③ Gen8 `vsc_bo` 按需门控（消除首帧 `~12 ms` `p1a` 尖峰）与 `nm-commit-offload=0` 修复；④ 零上下文冷视角审查全绿 + PAC 审计通过 |
| 主仓 `OPPO-Pad-Mini-macOS-Release` | **Phase B 已切换 NativeMetal 默认主线**（基于 [PR #483](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/483) + [PR #499](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/499)） | `build_and_audit.sh` / `pack_bootimg.py` / `prepare_runtime_inputs.py` 默认构建并路由至 **NativeMetal**（标准输出 `out/opd2515-stage6b.img`，`agx-nm-epilogue` 默认 ON、支持 `=0` 热回退）；`NativeAdrenoMetal.bundle`（Turnip）保留于镜像内，支持 `agx_nmfb` 自动回退与 `--gpu-backend turnip` 显式回退 |

---

## 2. ABI `params_flags` 位域解冲突清单（Fork 同步前置阻断项）

### 2.1 冲突表

| Bit / Mask | 上游 `UniXNU/NativeMetal` (`2ff51c48`) | Fork `GuangYiDing/NativeMetal` (`5b5e2af2`) | 目标统一分配（OPD2515 内核已对齐） |
|---|---|---|---|
| Bit `0..8` (`0x001..0x100`) | `HOST_IMPORT` .. `IMPORT_UNCACHED_PROBE` | 一致 | 保持上游定义 |
| **Bit `9` (`0x200`)** | **`SCANOUT_CANCEL_RETURN`** | **`NM_ABI_FLAG_KERNEL_FULL_EPILOGUE`（冲突）** | 归还上游 `SCANOUT_CANCEL_RETURN` |
| **Bit `10..11` (`0x400..0x800`)** | **`DPU_UBWC_MODE` (2-bit)** | **Bit 10 = `NM_ABI_FLAG_WS_MARK`（冲突）** | 归还上游 `DPU_UBWC_MODE` |
| Bit `12` (`0x1000`) | `UBWC_COMPANION_STATE` | 未定义 | 保留上游 `UBWC_COMPANION_STATE` |
| Bit `24` (`1 << 24`) | 未占用 | `SURFACE_LOCK_WAITS` | 保持 `kAGXParamsSurfaceLockWaits = 1u << 24` |
| **Bit `25` (`1 << 25`)** | 未占用 | — | **`NM_ABI_FLAG_KERNEL_FULL_EPILOGUE`**（内核 `agx-nm-epilogue` 默认 ON；传 `agx-nm-epilogue=0` 可热回退） |
| **Bit `26` (`1 << 26`)** | 未占用 | — | **`NM_ABI_FLAG_WS_MARK`**（待内核按需实现后再开启） |

### 2.2 Fork `GuangYiDing/NativeMetal@5b5e2af2` 精确改造点（Bit 9/10 → Bit 25/26）

以下为 dry-run `git grep` 实测检出的全部引用位置：

1. **定义与位判断（必须改值）**：
   - `rust/backend-xnu-adreno/src/abi.rs:93`：`pub const NM_ABI_FLAG_KERNEL_FULL_EPILOGUE: u32 = 1 << 25;`（原 `512`）
   - `rust/backend-xnu-adreno/src/abi.rs:98`：`pub const NM_ABI_FLAG_WS_MARK: u32 = 1 << 26;`（原 `1024`）
   - `rust/backend-xnu-adreno/src/lib.rs:918-922, 1058-1062`：不再因 Bit 10 冲突而对 A8XX 屏蔽 `DPU_UBWC_MODE` 位语义；`ws_mark_active` 直接判断 `1 << 26`
   - `rust/backend-xnu-adreno/src/lib.rs:6847, 6850, 6871, 6885`：更新 `ws_mark` 与 `DPU_UBWC_MODE` 单测（新增断言 `NM_ABI_FLAG_KERNEL_FULL_EPILOGUE & 0x1fff == 0`、`NM_ABI_FLAG_WS_MARK & 0x1fff == 0`）
   - `rust/native-metal-v2-ffi/src/lib.rs:12712-12716`：引用 `abi::params_flags::NM_ABI_FLAG_KERNEL_FULL_EPILOGUE`（自动跟随 `abi.rs` 更新；同步更新第 `110, 651, 2892` 行注释）
2. **注释与文档同步（零运行逻辑改动，保持描述一致）**：
   - `cpp/pm4-a740/include/pm4_a740/pm4_a740_cabi.h:25`
   - `cpp/pm4-a8xx/include/pm4_a8xx/ib_writer.hpp:42, 441`
   - `cpp/pm4-a8xx/src/ib_writer_a8xx.cpp:362, 1317`
   - `cpp/pm4-a8xx/tests/a8xx_perf_rules_test.cpp:1435`
   - `objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm:2524-2527, 5379`
   - `objc/NativeAdrenoMetalV2/NativeMetalV2FFI.h:38, 160`

---

## 3. 上游 `13fdbead..2ff51c48`（17 个提交）Dry-Run 合并分析

在临时目录执行 `git merge --no-commit --no-ff upstream/main` 的实测结果：

### 3.1 自动无冲突合入（13 个文件）
- `cpp/pm4-a740/` 全部 6 文件（`ib_writer.hpp`, `pm4_a740_cabi.h`, `descriptors_a740.cpp`, `emitter.cpp`, `ib_writer.cpp`, `pm4_a740_test.cpp`）
- `cpp/air-to-nir/src/air_imageblock.inc`、`air_to_nir_internal.hpp`、`tests/test_air_cache.cpp`
- `objc/NativeAdrenoMetalV2/NativeMetalPsoCache.hpp`（新增，统一 PSO 持久化缓存）
- `rust/metal-plan/src/resource.rs`
- `schema/include/native_metal/command_batch.h`、`schema/rust/src/command_batch.rs`

### 3.2 存在文本冲突需人工消解（16 个文件）

| 模块 | 冲突文件（16 个） | 消解策略 |
|---|---|---|
| `cpp/air-to-nir`（8 个） | `air_cache_cabi.h`, `air_to_nir.hpp`, `air_to_nir_cabi.h`, `air_cache.cpp`, `air_to_nir.cpp`, `air_to_nir_cabi.cpp`, `ir3_pipeline.cpp`, `test_air_v6_unit.cpp` | 保留 Fork 的 A8XX `ir3` / bfloat / int / ray / indirect / reflection 支持，同时并入上游 `100be55d`（`air-v3 + pso-v1` 持久化缓存与 iOS/macOS 27 shader 修复） |
| `objc/NativeAdrenoMetalV2`（3 个） | `NativeAdrenoMetalV2.mm`, `NativeMetalV2FFI.h`, `tests/nmv2_objc_runtime_test.mm` | **必保上游 4 个正确性修复**：`044b9ce`（UBO specialization 元数据保留）、`e162c42`（串行 dispatch 写保序）、`3975925`（移除未用 helper 保 `-Werror`）、`7780c11`（去重 counter）；保留 Fork 的 A8XX 路径、`nm_xr10.h`、`nm_surface_sync.h`、`nm_ws_capture_skip.h` 与光追/GL/CL 修复 |
| `rust/`（5 个） | `backend-xnu-adreno/src/{abi.rs,lib.rs,transport.rs}`, `metal-plan/src/batch_builder.rs`, `native-metal-v2-ffi/src/lib.rs` | 先落实 §2 位域重排，再合入上游 `SCANOUT_CANCEL_RETURN` / `UBWC_COMPANION_STATE` 与 `f1194d1` / `80333c5` / `100be55` 传输与批处理修复 |

### 3.3 `cpp/pm4-a8xx` 同步专项审计项
上游 `ec29141` 修复了 A740 上 `BlurStateCompute -> CASDFLayer` 跨 pass 纹理 barrier 跳过 `CACHE_CLEAN + CACHE_INVALIDATE7` 导致 TPL1/UCHE 读到旧纹素的问题。合并后必须同步审计 `cpp/pm4-a8xx/src/ib_writer_a8xx.cpp` 的 shader-to-shader texture barrier 路径，并用本仓 `verify_metal_parity` 的 **`P16_Compute_SerialOrder_And_TextureBarrier`** 实机核验。

### 3.4 Fork 侧合并后必跑宿主机验证命令（PR #2 已全绿）
```bash
python3 tools/verify_schemas.py
python3 tools/run_a8xx_tests.py
python3 tools/run_cpp_tests.py
python3 tools/run_objc_tests.py
cargo test --workspace
tools/build-bundle build/out
```

---

## 4. 实机 A/B 验收实证（OPD2515 / ColorOS `16.0.8.310(CN01)` / Android `_a` / 纯内存 RAM 启动）

在同内核 `kernel.macho` + `agx-nm-epilogue=1` 条件下完成 Baseline A（`AdrenoMetal` / Turnip）与 Candidate B v3（`NativeMetal@58d8985` + Patch `0017`；PR #2 最终提交 `342da753117c` 在 `58d8985` 基础上仅追加 R1/R2 冷视角防崩溃/缓存加固提交 `13e7caf`/`342da75` 并已过全套宿主机单测与 PAC 审计，Phase B 翻转默认前再补跑 `342da753117c` 实机 `daily_workload` 复测）实机对照：

| 维度 | Baseline A（Turnip） | Candidate B v1 (`5b5e2af2`) | Candidate B v3 (`58d8985` + Bit 25) | 结论 |
|---|---:|---:|---:|---|
| `verify_metal_parity` (P01..P16) | 15 PASS / 1 SKIP (`P06`) | 16/16 PASS | **16/16 PASS**（`P01 62.7ms, P13 5.3ms`） | **PASS（IMPROVED）** |
| `verify_macos_apis` (10 项) | 10/10 PASS | FAIL (`new_ips=1`) | **10/10 PASS**（`new_ips=0, pid_drift={}`） | **PASS** |
| `nm-gpubench` (10 项稳态) | **FAIL**（8/10） | 10/10 PASS | **10/10 PASS**（`pass_fusion` wall `0.641 vs 1.349ms`，**2.10× 反超**） | **PASS（反超）** |
| `nm-glcheck` | 58 PASS, 0 FAIL, 7 SKIP | 58 PASS, 0 FAIL | **58 PASS, 0 FAIL, 7 SKIP** | **PASS** |
| `bench_low_fps` (7 场景) | `30.5..120.1`（`burst 91.91`） | 2 FAIL | **7/7 PASS**（`burst 93.71`, `glass_blur 99.38`） | **PASS（7/7）** |
| `OPDMark` Overall | `489.5` | `374.3` | **`504.8`（+3.1% 反超）** | **PASS（反超）** |
| `OPDMark --only gpu`（配对 E3） | `459.9`（FP32 `1131` / FP16 `2228` / BW `37.1`） | `231.8`（`349 / 353`） | **`577.8`**（FP32 `1809.8` 峰 `2454.7` / FP16 `2922.9` 峰 `3131.0` / BW `60.4 GB/s`；回退 `NM_IR3_ALLOW_SALU_LOOP_FMAD=1` 降至 `261.7`） | **PASS（+25.6% 反超，E3 证实）** |
| 硬件不变式 | `smmu_err=0` | `smmu_err=0` | **`smmu_err=0, gpu_lost=0, cpulock_late=0, new_ips=0`** | **PASS** |

---

## 5. 三阶段切换路线与 Go / No-Go 门禁

1. **Phase A（已完成）**：`AdrenoMetal` 保持默认并完成双驱动 A/B 对比（`verify_metal_parity` 16/16、`verify_macos_apis` 10/10、`OPDMark` +25.6% GPU 反超、`bench_low_fps` 根因清零）。
2. **Phase B（当前，NativeMetal 默认主线 + 自动回退）**：全部 Go/No-Go 门禁全绿后，默认构建（`bash scripts/build_and_audit.sh` → `out/opd2515-stage6b.img`）、ESP 升级与含双驱动的本机 OTA 已切换至 **NativeMetal 主线**，同时内核 `agx_nm_epilogue()` 默认开启 Bit 25（支持 `agx-nm-epilogue=0` 热回退），并完整保留 `NativeAdrenoMetal.bundle`、`Opd2515AgxNmFallback.h`（WindowServer 2 次无 swap 退出或亮屏 60 秒无出图零重启自动回退 Turnip）、`--gpu-backend turnip` 显式回退镜像及 ESP `macos-stable` 双槽保底。
3. **Phase C（纯 NativeMetal + 免电脑 OTA）**：将 `GuangYiDing/NativeMetal`（`opd2515`）接入 `GuangYiDing/UniXNU` `drivers/NativeMetal` 子模块，以 `NativeAdrenoMetal.bundle`（内核 `kind=2`）打包并附预编 `Contents/Resources/air-cache`，改造 `scripts/prepare_runtime_inputs.py ota-gpu` 改调自包含 `tools/build-bundle`（平板免电脑 OTA 仅需 CLT + macOS 27 SDK）。

### Go / No-Go 切换硬门禁（`scripts/verify_metal_parity.py compare`）
- `P01..P16` 零 `PASS -> FAIL` 回归且零未知 `FAIL`；
- 候选 B `smmu_err == 0`、`gpu_faults_delta == 0`、`new_ips == 0`、`pid_drift == {}`；
- `OPDMark` / `nm-gpubench` / `bench_low_fps.py` 核心指标退化 ≤ 3%，`nm-glcheck` 零失败；
- `daily_workload.py diff --strict` 多应用稳态功耗 ≤ 4.6 W、Die 温度 ≤ 62.0 ℃。
