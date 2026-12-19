> **Fork note:** branch `hp-probook-4-g1i` only changes `kexts/ThinkBookHWPFix` (1.2.3-hp, HP ProBook 4 G1i). See [HP-PROBOOK.md](HP-PROBOOK.md).

<h1 align="center">ThinkBook 14 G7+ IAH</h1>

<p align="center"><sub><strong>macOS Tahoe 26.0</strong> · Core Ultra 9 285H · Arc 140T　|　<strong><a href="README.md">简体中文</a></strong> · English</sub></p>

<p>
  <picture>
    <source media="(max-width: 520px)" srcset="assets/wake-milestone-mobile.en.svg">
    <img src="assets/wake-milestone.en.svg" width="100%" alt="Latest: Built-in PDM microphone array working in full duplex via ArlDmic v1.0.0 (Intel ACE 1.5 SOF IPC4 + dynamic speaker passthrough bridge, zero S0ix regression).">
  </picture>
</p>

<p align="center">
  <picture>
    <source media="(max-width: 520px)" srcset="assets/compatibility-snake-mobile.svg">
    <img src="assets/compatibility-snake.svg" width="100%" alt="Daily usability matrix: 95% working, 3% known limits, 2% unverified.">
  </picture>
</p>

This repository is the bring-up record and developer source of truth for macOS Tahoe on a **ThinkBook 14 G7+ IAH**: Core Ultra 9 285H + Arc 140T, 3072 × 1920 @ 120 Hz, with the original Windows 11 installation preserved. It contains auditable ACPI, OpenCore configuration, Kext sources and patches — no prebuilt EFI distribution.

## Status

| Status | Area | Result |
| :--- | :--- | :--- |
| ✅ | Display | Arc 140T acceleration, 120 Hz internal panel, brightness persistence and hardware cursor |
| ✅ | Video decode | Hardware H.264, HEVC (8/10-bit), AV1 and VP9 decoding (Vulkan Video + zero-copy VideoToolbox) |
| ✅ | Sleep | S0ix `mode=3`, 68-hour lid-closed battery run at `99.6%` `SLP_S0` (about `0.59%/h`), wake in about `2.5 s` |
| ✅ | Daily peripherals | BE200 Wi-Fi 7 / Bluetooth, ALC257 audio + built-in PDM microphone array (`ArlDmic` full duplex), Goodix GPIO trackpad, ELAN fingerprint for login, admin prompts and `sudo` |
| ✅ | Dual boot | OpenCore now lives on the internal NVMe ESP; the factory Windows boot path is untouched and the external USB drive remains the rescue baseline |
| ⚠️ | Known limits | Extreme `Liquid Glass` blur scenes run at about `60 fps`; idle power can still improve |
| ⚠️ | Unverified | BayHub SD reader and a full overnight battery-only run with peripherals removed |

<details>
<summary>View the 120 Hz screenshot</summary>

![Built-in display set to 120 Hz on the ThinkBook, alongside macOS Tahoe system information](assets/thinkbook-120hz.png)

</details>

## Source & collaboration

This repository is for developers who can build and debug kernel / ACPI code independently. Detailed hardware and validation records are in [docs/status.md](docs/status.md).

| Entry point | Contents |
| :--- | :--- |
| [acpi/](acpi/) | Darwin-isolated ACPI sources and experiments |
| [config/](config/) | Declarative OpenCore configuration and generator |
| [kexts/](kexts/) | ThinkBookECWake, ArlDmic and model-specific Kexts |
| [patches/](patches/) | Graphics, networking, trackpad and other patch stacks |
| [tools/](tools/) | S0ix diagnostics and RidgeKeyHUD |
| [CONTRIBUTING.md](CONTRIBUTING.md) | PR process and non-negotiable safety rules |

Current focus: remaining PMC blockers, battery-only runtime, the BayHub SD reader and `Liquid Glass` performance.

## Next

- [ ] Repeat a full overnight battery-only run and keep reducing PMC blockers.
- [ ] Validate BayHub SD reader behavior at cold boot and across sleep.
- [ ] Further improve extreme `Liquid Glass` blur scenes.

## Upstream

- **Graphics & video decode**: [WTLIntelGfx](https://github.com/watchthelight-labs/WTLIntelGfx) · [ArrowWhatever](https://github.com/Mountainatic/ArrowWhatever) · [samwu07 ThinkBook 14+](https://github.com/samwu07/xegfx-thinkbook14plus-mtl) · [intel-gpu-macos-driver](https://github.com/yusufklncc/intel-gpu-macos-driver)
- **Boot & sleep**: [OpenCore](https://github.com/acidanthera/OpenCorePkg) · [S0ixStandby](https://github.com/labrouss/S0ixStandby) · [CPUFriend](https://github.com/acidanthera/CPUFriend)
- **Networking**: [IntelMausiEthernet](https://github.com/Mieze/IntelMausiEthernet) · [AirportItlwm](https://github.com/Ersiter/Eric-AirportItlwm)
- **Input, fingerprint & audio**: [VoodooI2C](https://github.com/VoodooI2C/VoodooI2C) · [RidgeKey](https://github.com/labrouss/RidgeKey) · [SimpleHDA](https://github.com/laobamac/SimpleHDA) · [AppleALC](https://github.com/acidanthera/AppleALC) · [SOF](https://github.com/thesofproject/sof-bin)

<sub>Last updated: 2026-12-09　·　<a href="patches/README.md">Patch stack</a> · <a href="evidence/display-120hz.txt">120 Hz log</a> · <a href="licenses/">Licenses</a> · <a href="https://github.com/Fromnowon/ThinkBook-14-G7-IAH-Hackintosh/issues/1">Same-model discussion</a></sub>
