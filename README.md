> **Fork note:** branch `hp-probook-4-g1i` only changes `kexts/ThinkBookHWPFix` (1.2.3-hp, HP ProBook 4 G1i). See [HP-PROBOOK.md](HP-PROBOOK.md).

<h1 align="center">ThinkBook 14 G7+ IAH</h1>

<p align="center"><sub><strong>macOS Tahoe 26.0</strong> · Core Ultra 9 285H · Arc 140T　|　<strong>简体中文</strong> · <a href="README.en.md">English</a></sub></p>

<p>
  <picture>
    <source media="(max-width: 520px)" srcset="assets/wake-milestone-mobile.svg">
    <img src="assets/wake-milestone.svg" width="100%" alt="最新进展：内建 PDM 阵列麦克风 ArlDmic v1.0.0 全双工打通（Intel ACE 1.5 SOF IPC4 + 动态扬声器直通桥接，S0ix 零退化）。">
  </picture>
</p>

<p align="center">
  <picture>
    <source media="(max-width: 520px)" srcset="assets/compatibility-snake-mobile.svg">
    <img src="assets/compatibility-snake.svg" width="100%" alt="日用适配矩阵：95% 已可用，3% 已知不足，2% 待验证。">
  </picture>
</p>

本项目是一台 **ThinkBook 14 G7+ IAH** 的 macOS Tahoe 黑苹果适配记录与源码真源：Core Ultra 9 285H + Arc 140T，3072 × 1920 @ 120 Hz，保留原厂 Windows 11 双系统。仓库只提供可审计的 ACPI、OpenCore 配置、Kext 源码与补丁栈，不提供免编译 EFI 包。

## 当前状态

| 状态 | 模块 | 结果 |
| :--- | :--- | :--- |
| ✅ | 显示 | Arc 140T 硬件加速，120 Hz 内屏、跨重启亮度记忆与硬件光标 |
| ✅ | 视频硬解 | H.264 / HEVC（8/10-bit）/ AV1 / VP9 硬件解码（Vulkan Video + VideoToolbox 零拷贝） |
| ✅ | 睡眠 | S0ix `mode=3`，68 小时纯电池合盖 `99.6%` `SLP_S0`（约 `0.59%/h`），约 `2.5 s` 唤醒 |
| ✅ | 日常外设 | BE200 Wi-Fi 7 / 蓝牙、ALC257 声卡 + 内建 PDM 阵列麦克风（`ArlDmic` 全双工）、Goodix GPIO 触控板、ELAN 指纹（锁屏 / 管理员 / `sudo`） |
| ✅ | 双系统 | OpenCore 已迁至内置 NVMe ESP，原厂 Windows 引导零改动，外置 U 盘作为救砖基线 |
| ⚠️ | 已知限制 | 极端 `Liquid Glass` 模糊场景约 `60 fps`；待机耗电仍有优化空间 |
| ⚠️ | 待验证 | BayHub SD 读卡器；去外设纯电池整晚续航复测 |

<details>
<summary>查看 120 Hz 实机截图</summary>

![ThinkBook 实机上内建显示器选择 120 Hz，旁边为 Tahoe 26.0 系统信息](assets/thinkbook-120hz.png)

</details>

## 源码与协作

本仓库面向能独立编译和排查内核 / ACPI 问题的开发者。详细硬件与实测记录见 [docs/status.md](docs/status.md)。

| 入口 | 内容 |
| :--- | :--- |
| [acpi/](acpi/) | Darwin 隔离的 ACPI 源码与实验表 |
| [config/](config/) | OpenCore 声明式配置与生成脚本 |
| [kexts/](kexts/) | ThinkBookECWake、ArlDmic 与机型专属 Kext |
| [patches/](patches/) | 图形、网卡、触控板等补丁栈 |
| [tools/](tools/) | S0ix 诊断与 RidgeKeyHUD |
| [CONTRIBUTING.md](CONTRIBUTING.md) | PR 流程与不可妥协的红线 |

当前重点：剩余 PMC 阻塞域、纯电池续航、BayHub SD 读卡器与 `Liquid Glass` 性能。

## 下一步

- [ ] 去外设纯电池整晚续航复测，继续压降 PMC 阻塞域。
- [ ] 验证 BayHub SD 读卡器冷启动读卡与睡眠影响。
- [ ] 进一步优化极端 `Liquid Glass` 模糊场景。

## 上游

- **图形与硬解**：[WTLIntelGfx](https://github.com/watchthelight-labs/WTLIntelGfx) · [ArrowWhatever](https://github.com/Mountainatic/ArrowWhatever) · [samwu07 ThinkBook 14+](https://github.com/samwu07/xegfx-thinkbook14plus-mtl) · [intel-gpu-macos-driver](https://github.com/yusufklncc/intel-gpu-macos-driver)
- **引导与睡眠**：[OpenCore](https://github.com/acidanthera/OpenCorePkg) · [S0ixStandby](https://github.com/labrouss/S0ixStandby) · [CPUFriend](https://github.com/acidanthera/CPUFriend)
- **网络**：[IntelMausiEthernet](https://github.com/Mieze/IntelMausiEthernet) · [AirportItlwm](https://github.com/Ersiter/Eric-AirportItlwm)
- **输入、指纹与音频**：[VoodooI2C](https://github.com/VoodooI2C/VoodooI2C) · [RidgeKey](https://github.com/labrouss/RidgeKey) · [SimpleHDA](https://github.com/laobamac/SimpleHDA) · [AppleALC](https://github.com/acidanthera/AppleALC) · [SOF](https://github.com/thesofproject/sof-bin)

<sub>最后更新：2026-12-09　·　<a href="patches/README.md">补丁栈总览</a> · <a href="evidence/display-120hz.txt">120 Hz 日志</a> · <a href="licenses/">许可证</a> · <a href="https://github.com/Fromnowon/ThinkBook-14-G7-IAH-Hackintosh/issues/1">同机型讨论</a></sub>
