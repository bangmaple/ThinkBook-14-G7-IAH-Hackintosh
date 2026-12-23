# ThinkBookHWPFix 1.2.4-hp: HP ProBook 4 G1i branch

Branch `hp-probook-4-g1i` of a fork of [Fromnowon/ThinkBook-14-G7-IAH-Hackintosh](https://github.com/Fromnowon/ThinkBook-14-G7-IAH-Hackintosh).
Only `kexts/ThinkBookHWPFix/` is changed. The rest of this repository is the upstream ThinkBook 14 G7+ IAH EFI and is
**not** the HP configuration. The HP setup (Core Ultra 7 255H, Arc 140T, macOS Tahoe, OpenCore) is at
https://github.com/bangmaple/HP-PROBOOK-4-G1i-HACKINTOSH

Base: upstream commit `2d95c35` (ThinkBookHWPFix 1.1.1). Upstream credit stays with the ThinkBook repo author. The
upstream repository states no license for ThinkBookHWPFix. This fork adds none, and for that reason no binary release
is attached.

## What changed and why

The full per-version notes are at the top of `kexts/ThinkBookHWPFix/ThinkBookHWPFix.cpp`; one commit per version.

| Version | Change | Why |
|---|---|---|
| 1.1.1-hp | Read-only limit telemetry (0x1FC, 0x19C, 0x1B1, 0x64F, 0x198) | CPU and GPU were capped together; find the limiter. |
| 1.1.3-hp | **No `mp_rendezvous` at runtime**; node renamed `debug.arlhwp` -> `debug.hphwp`, root-only writes; per-core enforcement; opt-in `max_floor` | 1.1.1 ran an all-CPU rendezvous from every sysctl handler, and a plain `sysctl debug.arlhwp` read panicked the HP. Settings are now applied lazily by each core in its own `xcpm_set_pstate` hook. The only rendezvous left is the one-time probe at boot. |
| 1.1.4-1.1.6 | MMIO RAPL (MCHBAR+0x59A0) readout and opt-in writes, MCHBAR fallback, `d3_unused` (GNA/NPU to D3hot), EXTRA status line | Diagnosis of the package power cap. |
| 1.1.7-hp | Opt-in package power limits `hphwp_pl1` / `hphwp_pl2` (5..1024 W, MSR 0x610 + MMIO copy, re-applied) | Root cause of the slow CPU: without Intel DTT the HP firmware (EC0.DDPL) writes PL1 17 W / PL2 25 W on adapters under 65 W at boot, AC events and wake. Fixed: P 4.09 GHz x6, E 3.69 GHz x8 all-core on AC. |
| 1.1.8-hp | `debug.hphwp.edp` telemetry, opt-in `hphwp_dc_pl4` | Firmware lowers PL4 to 80 W on battery via an SMI. |
| 1.1.9-hp | Timers stop across sleep, slower idle polling; opt-in `hphwp_xcpmoff` | Don't keep the package awake during Deep Idle (S0ix). |
| 1.2.0-hp | Opt-in root-only pl3 / pl4 / BD PROCHOT sysctls | For a user-space power profile helper. |
| 1.2.1-hp | ACPI AC notifier, unplug event recorder, opt-in dcfast | Diagnose the stall on AC unplug. |
| 1.2.2-hp | `hphwp_pebias=1`: EPP floors per core type and EPB per power source, lazy per core | Battery life (ideas from IntelSpeedShiftEPP, without its 15 s `mp_rendezvous` timer). |
| 1.2.3-hp | pebias yields to XCPM on busy cores; runtime knob `debug.hphwp.pebias` (0 off, 1 yielding, 2 legacy) | 1.2.2 overrode XCPM's EPP on cores XCPM was driving (including the real-time coreaudiod DSP thread), which starved audio on battery. |
| 1.2.4-hp (**untested**) | Opt-in `debug.hphwp.epp_valid` (default 0 = 1.2.3 behaviour): sets EPP_Valid (0x774 bit 60) so `epp_override` takes effect; turbo-ratio MSRs in `debug.hphwp.edp` (read only) | XCPM leaves Package_Control (bit 42) set, so the per-core EPP was ignored and the core followed the package request. |

## Boot-args used on the HP

`hphwp_pl1=1024 hphwp_pl2=1024 hphwp_dc_pl4=120 hphwp_pebias=1` (with CpuTopologyRebuild A2 `ctra2_hwp=auto`).

## Build

```sh
cd kexts/ThinkBookHWPFix
SOURCE_DATE_EPOCH=1797595200 MAC_KERNEL_SDK=/path/to/MacKernelSDK LILU_DIR=/path/to/Lilu/Lilu OUT_DIR=out bash build.sh
shasum -a 256 out/ThinkBookHWPFix.kext/Contents/MacOS/ThinkBookHWPFix
```

With the MacKernelSDK and Lilu headers used on the HP and `SOURCE_DATE_EPOCH=1797595200` (Lilu's `plugin_start.cpp`
embeds `__DATE__`), the result is byte-identical to the installed binary:

| Build | sha256 (Contents/MacOS/ThinkBookHWPFix) |
|---|---|
| 1.2.3-hp (installed) | `d0c0f32b6ea53a46de74d778a25592faab40cb7699d8e18e65c771354a98d462` |
| 1.2.4-hp (built, never loaded, no gain measured) | `4d9054ec523206233d32525210b63f1a7a2a8a5fb6cb8b1a6cbd6126429a0e97` |
