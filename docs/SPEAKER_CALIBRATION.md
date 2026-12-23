# 外放扬声器声学校准指南 / Speaker Acoustic Calibration (`OPDTune`)

> 本仓库**不分发** OPPO / NXP 专有 ACDB 文件或原厂双二阶滤波器系数。本文档介绍如何使用纯开源工具 `scripts/extract_speaker_acdb.py` 从**你本人设备**的原厂 ColorOS 分区中只读提取 `acdb_cal.acdb` 内的 NXP TFA9866 声学校准参数，并在平板 macOS 上运行用户态菜单栏插件 `OPDTune.app` 实时加载。

---

## 一、背景与方案设计

- **根因**：OPPO Pad Mini（`OPD2515`）的原生 macOS 音频链路通过 `MI2S1` 将裸 PCM 直接送到功放，未加载 ColorOS 侧 NXP TFA9866 的多段双二阶逆滤波校准（用于压平微型扬声器腔体在 ~4–6 kHz 的共振峰与低频滚降），因此直出外放显得单薄、刺耳。
- **架构选择（零内核改动 · OTA 免疫 · 一键开关）**：
  1. **提取器（`scripts/extract_speaker_acdb.py`）**：只读扫描本机 `acdb_cal.acdb` 中的 NXP CoolFlux `BQFB.SetCoeffs`（`size=552`，头 `00 82 00`）块，解码 24-bit Q23+指数格式的双二阶系数，执行严格 Jury/Schur 极点稳定性校验，按声学特性区分 `media` 与 `vocal` 两组滤波器，输出到 `vendor-fw-out/opdtune/speaker_calib.json`。
  2. **用户态菜单栏宿主（`tools/tablet/OPDTune/`）**：
     - 启动时动态读取 `~/Library/Application Support/OPDTune/speaker_calib.json`（若未放置则安全退化为直通 EQ，不崩溃）；
     - 采用 **分离双 IOProc 架构**（独立 Tap-Only Private AggregateDevice 锁定 `ClockDevice = "Speaker"` + 直接 `Speaker` 硬件 IOProc，由无锁 C11 SPSC 环形缓冲桥接），规避单 AggregateDevice 在 `Speaker` 16-bit PCM 流上无 Float32 转换器导致静音的问题；
     - 串联 **PowerBass 心理声学低音谐波**、**300 Hz Linkwitz-Riley 双频轻柔动态**（相比原厂重压限更保留音乐动态，并支持 `0% 压限` 纯净原声模式）与 **防削波安全限幅器**；
     - 检测到耳机 / AirPods / USB-C DAC / DisplayPort 音频时自动旁路，零内核改动，随系统 OTA 保留。

---

## 二、从本机提取 `speaker_calib.json`（100% 只读）

### 方式 A：从已 Root 的原厂 ColorOS 通过 ADB 直接只读提取

```bash
python3 scripts/extract_speaker_acdb.py --adb
```

### 方式 B：从本地已备份的 ColorOS `acdb_cal.acdb` 离线提取

```bash
python3 scripts/extract_speaker_acdb.py \
  --acdb /path/to/odm/etc/acdbdata/acdb_cal.acdb
```

默认输出至 `vendor-fw-out/opdtune/speaker_calib.json`（`vendor-fw-out/` 已被 `.gitignore` 忽略）。

---

## 三、在平板 macOS 上部署与编译 `OPDTune.app`

```bash
# 1. 复制你本机提取的 speaker_calib.json 到平板 macOS
ssh macos@<TABLET_IP> 'mkdir -p "$HOME/Library/Application Support/OPDTune"'
scp vendor-fw-out/opdtune/speaker_calib.json \
  'macos@<TABLET_IP>:~/Library/Application Support/OPDTune/speaker_calib.json'

# 2. 在平板 macOS 编译并安装 /Applications/OPDTune.app
bash tools/tablet/OPDTune/build_and_install.sh --launch
```

首次开启时，macOS 会弹出「录屏与系统音频录制」授权提示（用于 CoreAudio `ProcessTap`），点击允许后即可实时生效。菜单栏图标支持随时：
- 一键开启/关闭（瞬时切回裸放直通）；
- 切换 4 档预设（自然音乐 / 纯净原声零压限 / 影院饱满 / 人声清晰）及独立微调压限与低音；
- 热重载 `speaker_calib.json`；
- 开启/关闭登录后自动启动（写入 `~/Library/LaunchAgents/org.unixnu.opdtune.plist`）。

---

## 四、卸载与回滚

```bash
rm -f ~/Library/LaunchAgents/org.unixnu.opdtune.plist
rm -rf /Applications/OPDTune.app "$HOME/Library/Application Support/OPDTune"
```
