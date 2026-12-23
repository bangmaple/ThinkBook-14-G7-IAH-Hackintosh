//
// ThinkBookHWPFix.cpp
// 无损修正 Arrow Lake-H (Core Ultra 9 285H) 在 macOS XCPM 下的 HWP 性能刻度失配。
// 保留原生 _xcpm_hwp_enabled、CPUFriend 分档动态 EPP、电池低电量模式与 S0ix 深度睡眠路径。
//
// 1.1.2-hp (HP ProBook 4 G1i / Core Ultra 7 255H) changes vs 1.1.1:
//  * NO mp_rendezvous at runtime. 1.1.1 ran mp_rendezvous_no_intrs from every sysctl handler (status read and
//    every write); on 2026-12-14 19:10 a plain `sysctl debug.arlhwp` read panicked the machine
//    ("mp_rv_action() entry: 15 of 16 responses"). Now: writes only update atomics + a generation counter; each core
//    applies the new setting itself the next time XCPM calls xcpm_set_pstate on it (lazy, in the hook). The status
//    read uses per-core values each core cached in the hook, plus package-scope MSRs read on the calling CPU.
//    The only rendezvous left is the one-time capability probe at boot (onPatcherLoad), as in 1.1.1.
//  * sysctl node renamed debug.arlhwp -> debug.hphwp (so nothing written for 1.1.1 can hit the old, dangerous node)
//    and writes are root-only (1.1.1 had CTLFLAG_ANYBODY: any user could trigger an all-CPU rendezvous).
//  * Final per-core enforcement step at the end of every hook call, whoever wrote MSR 0x774 last. On this machine
//    CpuTopologyRebuild 2.2.0-a2 (ctra2_hwp=auto) byte-patches the HWP pack block inside the same xcpm_set_pstate:
//    raw max >= 51 becomes 0xFF (which 1.1.1 then ignores, "not an XCPM update") - so 1.1.1's epp_override was lost
//    on those writes. Now: epp_override (if >= 0) is forced into 0x774 after every call, and
//  * max_floor (new, default 0): 1 = a per-core max below the core's HWP highest is raised to highest. Measured
//    2026-12-14 with 1.1.1 + a2: single cores pinned at exactly 2.3 GHz (P, = XCPM per-core max 23 scaled) and one
//    E module at 1.7 GHz for whole 2 s all-core runs while their neighbours ran 4.1-4.8 GHz. Those are XCPM's own
//    per-core caps (a2 keeps values < 51 so LPM/thermal caps survive). max_floor=1 drops them; XCPM's LPM and
//    thermal caps are then ignored too - hardware PL1/PL2/PROCHOT/TjMax still protect. Low Power Mode is never used
//    on this machine. Test live (safe now): sudo sysctl debug.hphwp.max_floor=1 ; boot-arg arlhwp_maxfloor=1.
//  * 1.1.4-hp: MMIO RAPL readout (00:04.0 BAR0+0x59A0) in status + opt-in debug.hphwp.mmio_pl1/mmio_pl2 (see below).
//  * 1.1.6-hp: (a) mmio_pl1/mmio_pl2 writes copy the tau/clamp byte from MSR 0x610 when the MMIO field was disabled
//    or had tau=0 (else a fresh enable would run with a ~1 ms window). (b) read-only EXTRA line in status: MSR 0xE2
//    PKG_CST_CONFIG_CONTROL (package C-state limit + lock), cTDP MSRs 0x648-0x64C, MMIO 0x5F3C/0x5F50 (cTDP mirror),
//    and the PCI D-state (PMCSR) of 00:04.0 DTT, 00:08.0 GNA (8086:774c), 00:0b.0 NPU (8086:7d1d) - devices with no
//    macOS driver that Linux pmc/arl.c puts in D3 because they block package C-state entry. (c) opt-in
//    debug.hphwp.d3_unused: 1 = put GNA + NPU in D3hot (only if no driver is attached), 0 = back to D0, -1 untouched.
//    Runtime only; a reboot reverts everything. All MSR reads use rdmsr_carefully; still no cross-call.
//  * 1.1.7-hp: opt-in package power limits, MSR 0x610 and its MMIO/MCHBAR copy (0x59A0), 5..1024 W:
//    - sysctl debug.hphwp.msr_pl1 / msr_pl2 (new) and mmio_pl1 / mmio_pl2 (range now 5..1024, -1 = stop enforcing).
//    - boot-args hphwp_pl1=<W> / hphwp_pl2=<W>: set both the MSR and the MMIO field at boot.
//    A value that is set is enforced by a 30 s thread_call (thread context, not the XCPM hook): first run 20 s after
//    start, retried until MCHBAR/IOPCI is reachable, re-applied whenever firmware rewrote it (e.g. after wake);
//    counted as reapply. MSR writes: one rdmsr/wrmsr_carefully on the calling CPU (0x610 is package scope), no
//    cross-call. Refused and never retried when the lock bit (63) of that register is set. tau/clamp kept; a
//    disabled MMIO field gets the MSR's tau (28 s here). No boot-arg and no sysctl write = nothing touched.
//    MSR 0x601 (PL4 / VR current limit) is never written by 1.1.7 (1.1.8: only with hphwp_dc_pl4, see below).
//  * 1.1.8-hp: (a) read-only debug.hphwp.edp: MSR 0x601/0x603/0x615/0x638/0x63A/0x640/0x642/0x64F/0x65C/0x6B0/0x6B1/
//    0x1B0, package/IA/GT/PSys power from the energy counters, GT0 + media GT PERF_LIMIT_REASONS (GPU BAR0, read only),
//    MCHBAR 0x5900-0x59FF dump. (b) opt-in battery PL4 (MSR 0x601 + MCHBAR 0x59B0): boot-arg hphwp_dc_pl4=<40..120>
//    or sysctl debug.hphwp.dc_pl4. Only while on battery (AppleSmartBattery ExternalConnected = No), SoC >= 20 %,
//    battery <= 45 C, >= 10.5 V; raise-only above the firmware's DC value, capped by a battery current budget
//    (hphwp_dc_imax, default 10.7 A = what HP's own 80 W allows near empty) and by 120 W (HP's AC value). Restores
//    the firmware value when a guard trips or it is turned off; leaves PL4 alone on AC. Off by default.
//  * 1.1.9-hp (kext-audit 2026-12-16): sleep quiesce + slower idle polling for S0ix.
//    (a) The 30 s PL enforcer and the 5 s DC_PL4 thread_call kept firing through system sleep (Deep Idle / S0ix), each
//        one a CPU wake (DC tick also walked the IORegistry for AppleSmartBattery). Now a root-domain general-interest
//        notifier cancels both on kIOMessageSystemWillSleep and re-arms them on kIOMessageSystemWillPowerOn /
//        HasPoweredOn (PL enforcer 2 s after wake, so firmware _WAK RAPL rewrites are undone sooner than before).
//    (b) DC_PL4 tick: 5 s only while our raised value is applied on battery; otherwise 15 s (was always 5 s, also on AC).
//    (c) AppleSmartBattery service looked up once and cached (was getMatchingServices every tick).
//    Kill switch: boot-arg -hphwpnosleepq = 1.1.8 timer behaviour (no notifier, 5 s DC tick, no cache).
//    (d) OPT-IN boot-arg hphwp_xcpmoff=1 (idea from watchthelight-labs/WTLLegionCpuPower, done without its 1 s tick and
//        mp_rendezvous): clear _xcpm_hwp_enabled so XCPM stops rewriting IA32_HWP_REQUEST on every p-state step (measured
//        ~5,200 hook calls/s, ~2,900 EPP re-writes/s with arlhwp_epp=32). Each core, on its own next xcpm_set_pstate
//        call, gets one request: min kept, max = HWP highest, desired 0 (autonomous), EPP = epp_override (or kept),
//        bit 42 clear. Afterwards one rdmsr per call; rewrite only if something else changed 0x774. XCPM per-core
//        caps (LPM/thermal) no longer apply - PL1/PL2/PROCHOT/TjMax still do. Default off.
//  * 1.2.0-hp (core-monitor-perf 2026-12-16): opt-in root-only sysctls pl3 (MSR 0x615), pl4 (AC only, MSR 0x601 +
//    MCHBAR 0x59B0, <= 127 W), bdprochot (MSR 0x1FC bit 0, lazy per core in the hook, 2 s temperature guard while off,
//    -hphwpnobdp kill switch), bd_templimit; status line TS:. Nothing is written unless those sysctls are written.
//  * 1.2.1-hp (ac-unplug 2026-12-17): ACPI AC device notifier (Notify(AC) from EC _Q06). (a) read-only AC/DC event
//    recorder debug.hphwp.unplug (+ UNPLUG: status line, debug.hphwp.unplug_arm): 0x1B1/0x19C/0x64F/0x1FC/PL4/PL1/PL2/
//    GT0 limit reasons every 50 ms for 3 s, PROCHOT log bits cleared per sample (hphwp_unplug=0 off, 1 no clearing).
//    (b) DC limits react to the notify: dc_pl4 + PL1/PL2 re-apply burst over 3 s instead of the 15 s / 30 s ticks
//    (DCFAST: status line; kill switch hphwp_dcfast=0). No new imports, no IPI.
//  * boot-arg arlhwp_epp=<0..255> = initial EPP override (default -1 = keep XCPM/CPUFriend EPP).
//

#include <Headers/kern_api.hpp>
#include <Headers/kern_patcher.hpp>
#include <Headers/kern_util.hpp>
#include <Headers/plugin_start.hpp>

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/acpi/IOACPITypes.h>
#include <libkern/libkern.h>
#include <sys/sysctl.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <stdint.h>
#include <stdarg.h>

extern "C" {
    int cpu_number(void);
    uint64_t mach_absolute_time(void);
    int rdmsr_carefully(uint32_t msr, uint32_t *lo, uint32_t *hi);
    int wrmsr_carefully(uint32_t msr, uint32_t lo, uint32_t hi);
    void mp_rendezvous_no_intrs(void (*action_func)(void *), void *arg);
}

namespace {

constexpr uint32_t kMsrPkgPowerLimit    = 0x610;
constexpr uint32_t kMsrPkgPowerUnit     = 0x606;
constexpr uint32_t kMsrHwpCapabilities  = 0x771;
constexpr uint32_t kMsrHwpRequestPkg    = 0x772;
constexpr uint32_t kMsrHwpRequest       = 0x774;
constexpr uint64_t kHwpPkgControl       = 1ULL << 42;   // IA32_HWP_REQUEST Package_Control
constexpr uint64_t kHwpEppValid         = 1ULL << 60;   // IA32_HWP_REQUEST EPP_Valid (needs CPUID.6:EAX[17])
constexpr uint64_t kHwpDesiredValid     = 1ULL << 61;   // IA32_HWP_REQUEST Desired_Valid
constexpr int      kMaxCpus             = 64;

struct CoreHwpCap {
    volatile uint32_t valid;
    uint8_t  coreType;        // 0x40 = P-core (Core), 0x20 = E/LP-E-core (Atom)
    uint8_t  highest;         // IA32_HWP_CAPABILITIES[7:0]
    uint8_t  guaranteed;      // IA32_HWP_CAPABILITIES[15:8]
    uint8_t  efficient;       // IA32_HWP_CAPABILITIES[23:16]
    uint8_t  lowest;          // IA32_HWP_CAPABILITIES[31:24]
    uint8_t  maxRatio100Mhz;  // 官标最高频 / 100 MHz (P=54, E=45, LP-E=25)
    uint32_t nativeModel;     // CPUID 0x1A[23:0]
    uint32_t apicId;          // CPUID 0x1F EDX
    volatile uint64_t lastRawReq; // 最近一次观测到的原版 XCPM 写入 MSR 0x774 原始值
    volatile uint32_t hasRawReq;
    volatile uint32_t seenGen;    // 1.1.2-hp: settings generation this core has applied
    volatile uint64_t lastReq;    // 1.1.2-hp: MSR 0x774 as left by the hook (after fix-up), for status
    volatile uint64_t lastSeen;   // 1.1.2-hp: mach_absolute_time of that snapshot
};

static CoreHwpCap gCaps[kMaxCpus] {};
static volatile uint64_t gLastRawPkg     = 0;
static volatile uint32_t gHasRawPkg      = 0;
static volatile uint32_t gPCoreHighest   = 0;
static volatile uint32_t gXcpmNominalMax = 54;
static volatile uint32_t gScaleActive    = 0;  // 仅当检测到 cap.highest > nominal 时激活

// 运行时 sysctl 开关
static int gEnabled     = 1;   // debug.hphwp.enable (1=启用修正, 0=透明直通原版 XCPM)
static int gDesiredZero = 1;   // debug.hphwp.desired_zero (1=单核硬件自主选频[默认M3], 0=按真实刻度缩放每核 desired)
static int gPerCore     = 1;   // debug.hphwp.per_core (1=清零 bit42 Package_Control 使 P/E/LP-E 核独立控频, 0=保留原版 pkg 位)
static int gMaxFloor    = 0;   // debug.hphwp.max_floor (1.1.2-hp: 1 = raise per-core max < HWP highest to highest)
// 1.2.2-hp pebias (opt-in boot-arg hphwp_pebias=1): EPP floors per core type and EPB per power source, computed in
// the 30 s tick / AC burst (registry reads), applied lazily by each core's own hook (no cross-calls).
static int gPeBias = 0, gPeEppEDc = 208, gPeEppPLow = 200, gPeEppELow = 224, gPeLowSoc = 20;
static int gPeEpbAc = 0, gPeEpbDc = 10, gPeEpbLow = 12;
static volatile int gPeFloorP = -1, gPeFloorE = -1, gPeEpb = -1, gPeState = 0;   // state 0 off/AC, 1 battery, 2 low
static bool gEpbOk = false;
// 1.2.4-hp (2026-12-23): debug.hphwp.epp_valid opt-in + turbo-ratio MSRs in debug.hphwp.edp (read only) + v= in status.
// 1.2.3-hp: gPeBias 0 off, 1 on (floor yields to XCPM performance requests, default), 2 legacy 1.2.2 (always floor).
// Root cause fixed: the 1.2.2 floor ran after orig() and rewrote the EPP XCPM had just picked for a core it was
// driving hard (XCPM desired above the core's efficient ratio: foreground and pcps real-time override, e.g. the
// coreaudiod HAL IO thread, which IntelHybridCores leaves unclassified and XNU places on E/LP-E cores too). On
// battery that held E/LP-E cores at EPP 208 under real-time audio -> late IO cycles (coreaudiod 0xE00002EE).
static volatile uint64_t gPeYields = 0, gPeFloors = 0;
static int gEppOverride = -1;  // debug.hphwp.epp_override (-1=保留 XCPM/CPUFriend 分档 EPP, 0..255=在线标定覆写 EPP)
static volatile int gEppValid = 0;   // 1.2.4 opt-in: debug.hphwp.epp_valid
static volatile uint32_t gGen = 1;   // 1.1.2-hp: bumped by every sysctl write; cores catch up lazily in the hook
static volatile uint64_t gLazyApplied = 0;
static volatile uint64_t gEnforceFixes = 0;

// 统计与诊断状态
static volatile uint64_t gHookCalls   = 0;
static volatile uint64_t gReqFixes    = 0;
static volatile uint64_t gPkgFixes    = 0;
static volatile uint32_t gHooked      = 0;
static mach_vm_address_t gTargetAddr  = 0;
static int *gXcpmHwpEnabled           = nullptr;
static int gXcpmOff                   = 0;     // 1.1.9: hphwp_xcpmoff=1 (opt-in, boot only)
static volatile uint64_t gTakeoverWrites = 0, gTakeoverCalls = 0;

using XcpmSetPstateFn = void (*)(uint32_t multiplier);
static XcpmSetPstateFn gOrigXcpmSetPstate = nullptr;

static inline uint64_t rdmsr64_inline(uint32_t msr) {
    uint32_t lo = 0, hi = 0;
    __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

static inline void wrmsr64_inline(uint32_t msr, uint64_t val) {
    uint32_t lo = static_cast<uint32_t>(val & 0xFFFFFFFFULL);
    uint32_t hi = static_cast<uint32_t>(val >> 32);
    __asm__ __volatile__("wrmsr" : : "c"(msr), "a"(lo), "d"(hi));
}

static inline void cpuid_leaf(uint32_t leaf, uint32_t subleaf,
                              uint32_t &a, uint32_t &b, uint32_t &c, uint32_t &d) {
    __asm__ __volatile__("cpuid"
                         : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                         : "a"(leaf), "c"(subleaf));
}

// 采集当前逻辑核的真实 HWP 刻度与混合核心类型（可在任意核安全调用）
static void probeCurrentCoreCap(int cpu) {
    if (cpu < 0 || cpu >= kMaxCpus) return;
    if (__atomic_load_n(&gCaps[cpu].valid, __ATOMIC_ACQUIRE)) return;

    uint32_t lo = 0, hi = 0;
    if (rdmsr_carefully(kMsrHwpCapabilities, &lo, &hi) != 0) {
        return;
    }

    uint8_t highest    = static_cast<uint8_t>(lo & 0xFFu);
    uint8_t guaranteed = static_cast<uint8_t>((lo >> 8) & 0xFFu);
    uint8_t efficient  = static_cast<uint8_t>((lo >> 16) & 0xFFu);
    uint8_t lowest     = static_cast<uint8_t>((lo >> 24) & 0xFFu);
    if (highest == 0) return;

    uint32_t a = 0, b = 0, c = 0, d = 0;
    cpuid_leaf(0x1A, 0, a, b, c, d);
    uint8_t coreType = static_cast<uint8_t>((a >> 24) & 0xFFu);
    uint32_t nativeModel = a & 0xFFFFFFu;

    uint32_t a1f = 0, b1f = 0, c1f = 0, d1f = 0;
    cpuid_leaf(0x1F, 0, a1f, b1f, c1f, d1f);

    uint32_t a16 = 0, b16 = 0, c16 = 0, d16 = 0;
    cpuid_leaf(0x16, 0, a16, b16, c16, d16);
    uint32_t maxMhz = b16 & 0xFFFFu;
    uint8_t maxRatio = (maxMhz >= 1000 && maxMhz <= 9900)
                           ? static_cast<uint8_t>((maxMhz + 50u) / 100u)
                           : 54u;

    // Arrow Lake-H LP-E-core (Atom native_model=0x2) 的 CPUID 0x16 仍报 4500 MHz，
    // 但其实际最高频为 2500 MHz（且 HWP highest <= 40）。
    if (coreType == 0x20 && nativeModel == 0x2 && highest <= 42) {
        maxRatio = 25u;
    }

    gCaps[cpu].coreType       = coreType;
    gCaps[cpu].highest        = highest;
    gCaps[cpu].guaranteed     = guaranteed;
    gCaps[cpu].efficient      = efficient;
    gCaps[cpu].lowest         = (lowest > 0) ? lowest : 1u;
    gCaps[cpu].maxRatio100Mhz = maxRatio;
    gCaps[cpu].nativeModel    = nativeModel;
    gCaps[cpu].apicId         = d1f;

    __atomic_store_n(&gCaps[cpu].valid, 1u, __ATOMIC_RELEASE);

    // 刷新全局 P-core 最高刻度与 XCPM 标称上限（用于包级 MSR 0x772 映射与自适应开关）
    if (coreType == 0x40) {
        uint32_t curP = __atomic_load_n(&gPCoreHighest, __ATOMIC_RELAXED);
        if (highest > curP) {
            __atomic_store_n(&gPCoreHighest, highest, __ATOMIC_RELEASE);
        }
        if (maxRatio >= 20 && maxRatio <= 80) {
            __atomic_store_n(&gXcpmNominalMax, maxRatio, __ATOMIC_RELEASE);
        }
        if (highest > maxRatio) {
            __atomic_store_n(&gScaleActive, 1u, __ATOMIC_RELEASE);
        }
    } else if (highest > maxRatio) {
        __atomic_store_n(&gScaleActive, 1u, __ATOMIC_RELEASE);
    }
}

static inline uint32_t scalePerCoreRatio(uint32_t reqVal, const CoreHwpCap &cap, uint32_t nominalMax) {
    if (reqVal == 0 || reqVal >= nominalMax || reqVal >= cap.maxRatio100Mhz) {
        return cap.highest;
    }
    uint32_t scaled = (reqVal * static_cast<uint32_t>(cap.highest) + (cap.maxRatio100Mhz / 2u))
                      / static_cast<uint32_t>(cap.maxRatio100Mhz);
    if (scaled < cap.lowest) scaled = cap.lowest;
    if (scaled > cap.highest) scaled = cap.highest;
    return scaled;
}

static inline uint32_t scalePkgRatio(uint32_t pkgVal, uint32_t pCoreHighest, uint32_t nominalMax) {
    if (pkgVal == 0 || pkgVal >= nominalMax) {
        return 0xFFu; // Intel HWP 规范：包级写 0xFF 时每个核自动钳位到自身 IA32_HWP_CAPABILITIES.Highest
    }
    uint32_t denom = (nominalMax > 0) ? nominalMax : 54u;
    uint32_t num   = (pCoreHighest > denom) ? pCoreHighest : denom;
    uint32_t scaled = (pkgVal * num + (denom / 2u)) / denom;
    if (scaled < 4u) scaled = 4u;
    if (scaled > 0xFFu) scaled = 0xFFu;
    return scaled;
}

static void applyFixupOnCurrentCore(uint64_t beforeReq, uint64_t beforePkg, bool forceCheck) {
    int cpu = cpu_number();
    if (cpu < 0 || cpu >= kMaxCpus) return;
    if (!__atomic_load_n(&gCaps[cpu].valid, __ATOMIC_ACQUIRE)) {
        probeCurrentCoreCap(cpu);
        if (!__atomic_load_n(&gCaps[cpu].valid, __ATOMIC_ACQUIRE)) return;
    }
    if (!__atomic_load_n(&gScaleActive, __ATOMIC_ACQUIRE)) return;

    const CoreHwpCap &cap = gCaps[cpu];
    const uint32_t nominalMax   = __atomic_load_n(&gXcpmNominalMax, __ATOMIC_RELAXED);
    const uint32_t pCoreHighest = __atomic_load_n(&gPCoreHighest, __ATOMIC_RELAXED);
    const bool desiredZero      = (__atomic_load_n(&gDesiredZero, __ATOMIC_RELAXED) != 0);
    const bool perCore          = (__atomic_load_n(&gPerCore, __ATOMIC_RELAXED) != 0);
    const int  eppOverride      = __atomic_load_n(&gEppOverride, __ATOMIC_RELAXED);

    // 1. 先检查并修正包级 IA32_HWP_REQUEST_PKG (MSR 0x772)，并刷新原始包级上限缓存
    uint64_t afterPkg = rdmsr64_inline(kMsrHwpRequestPkg);
    uint32_t afterPkgMax = static_cast<uint32_t>((afterPkg >> 8) & 0xFFu);
    bool pkgUpdatedByXcpm = (!forceCheck && afterPkg != beforePkg && afterPkgMax <= nominalMax);
    bool shouldWritePkg   = false;
    uint64_t rawPkg       = 0;

    if (pkgUpdatedByXcpm) {
        rawPkg = afterPkg;
        __atomic_store_n(&gLastRawPkg, rawPkg, __ATOMIC_RELEASE);
        __atomic_store_n(&gHasRawPkg, 1u, __ATOMIC_RELEASE);
        shouldWritePkg = true;
    } else if (forceCheck) {
        if (__atomic_load_n(&gHasRawPkg, __ATOMIC_ACQUIRE)) {
            rawPkg = __atomic_load_n(&gLastRawPkg, __ATOMIC_ACQUIRE);
            shouldWritePkg = true;
        } else if (afterPkgMax <= nominalMax) {
            rawPkg = afterPkg;
            __atomic_store_n(&gLastRawPkg, rawPkg, __ATOMIC_RELEASE);
            __atomic_store_n(&gHasRawPkg, 1u, __ATOMIC_RELEASE);
            shouldWritePkg = true;
        }
    }

    if (shouldWritePkg) {
        uint32_t pkgMin = static_cast<uint32_t>(rawPkg & 0xFFu);
        uint32_t pkgMax = static_cast<uint32_t>((rawPkg >> 8) & 0xFFu);
        uint32_t pkgDes = static_cast<uint32_t>((rawPkg >> 16) & 0xFFu);
        uint32_t pkgEpp = static_cast<uint32_t>((rawPkg >> 24) & 0xFFu);
        uint64_t pkgHi  = rawPkg & 0xFFFFFFFF00000000ULL;

        uint32_t newPkgMax = scalePkgRatio(pkgMax, pCoreHighest, nominalMax);
        uint32_t newPkgMin = (pkgMin > newPkgMax) ? newPkgMax : pkgMin;
        // 异构核（P/E/LP-E）下，仅在关闭 perCore 且 desiredZero==0 时兼容缩放 pkgDes；
        // 其余模式一律置 0，严禁以 P-core 刻度污染 E-core / LP-E-core。
        uint32_t newPkgDes = 0;
        if (!desiredZero && !perCore) {
            newPkgDes = (pkgDes == 0) ? 0u : scalePkgRatio(pkgDes, pCoreHighest, nominalMax);
            if (newPkgDes > newPkgMax) newPkgDes = newPkgMax;
            if (newPkgDes > 0 && newPkgDes < newPkgMin) newPkgDes = newPkgMin;
        }
        uint32_t newPkgEpp = (eppOverride >= 0 && eppOverride <= 255)
                                 ? static_cast<uint32_t>(eppOverride)
                                 : pkgEpp;
        uint64_t newPkg = pkgHi
                        | (static_cast<uint64_t>(newPkgEpp) << 24)
                        | (static_cast<uint64_t>(newPkgDes) << 16)
                        | (static_cast<uint64_t>(newPkgMax) << 8)
                        | static_cast<uint64_t>(newPkgMin);
        if (newPkg != afterPkg) {
            wrmsr64_inline(kMsrHwpRequestPkg, newPkg);
            __atomic_fetch_add(&gPkgFixes, 1ULL, __ATOMIC_RELAXED);
        }
    }

    // 2. 检查并修正 per-CPU IA32_HWP_REQUEST (MSR 0x774)
    uint64_t afterReq = rdmsr64_inline(kMsrHwpRequest);
    uint32_t afterReqMax = static_cast<uint32_t>((afterReq >> 8) & 0xFFu);
    bool reqUpdatedByXcpm = (!forceCheck && afterReq != beforeReq && afterReqMax <= nominalMax);
    bool shouldWriteReq   = false;
    uint64_t rawReq       = 0;

    if (reqUpdatedByXcpm) {
        rawReq = afterReq;
        __atomic_store_n(&gCaps[cpu].lastRawReq, rawReq, __ATOMIC_RELEASE);
        __atomic_store_n(&gCaps[cpu].hasRawReq, 1u, __ATOMIC_RELEASE);
        shouldWriteReq = true;
    } else if (forceCheck || (perCore && pkgUpdatedByXcpm)) {
        if (__atomic_load_n(&gCaps[cpu].hasRawReq, __ATOMIC_ACQUIRE)) {
            rawReq = __atomic_load_n(&gCaps[cpu].lastRawReq, __ATOMIC_ACQUIRE);
            shouldWriteReq = true;
        } else if (afterReqMax <= nominalMax) {
            rawReq = afterReq;
            __atomic_store_n(&gCaps[cpu].lastRawReq, rawReq, __ATOMIC_RELEASE);
            __atomic_store_n(&gCaps[cpu].hasRawReq, 1u, __ATOMIC_RELEASE);
            shouldWriteReq = true;
        }
    }

    if (shouldWriteReq) {
        uint32_t reqMin = static_cast<uint32_t>(rawReq & 0xFFu);
        uint32_t reqMax = static_cast<uint32_t>((rawReq >> 8) & 0xFFu);
        uint32_t reqDes = static_cast<uint32_t>((rawReq >> 16) & 0xFFu);
        uint32_t reqEpp = static_cast<uint32_t>((rawReq >> 24) & 0xFFu);
        uint64_t reqHi  = rawReq & 0xFFFFFFFF00000000ULL;

        uint32_t newMax = scalePerCoreRatio(reqMax, cap, nominalMax);
        // perCore 清零 bit42 时，必须继承包级原始上限（确保 lowpowermode=1 / 热限频严格生效）
        if (perCore && __atomic_load_n(&gHasRawPkg, __ATOMIC_ACQUIRE)) {
            uint64_t cachedRawPkg = __atomic_load_n(&gLastRawPkg, __ATOMIC_ACQUIRE);
            uint32_t rawPkgMax = static_cast<uint32_t>((cachedRawPkg >> 8) & 0xFFu);
            if (rawPkgMax > 0 && rawPkgMax < nominalMax) {
                uint32_t pkgCapMax = scalePerCoreRatio(rawPkgMax, cap, nominalMax);
                if (newMax > pkgCapMax) {
                    newMax = pkgCapMax;
                }
            }
        }

        uint32_t newMin = (reqMin < cap.lowest) ? cap.lowest : reqMin;
        if (newMin > newMax) newMin = newMax;

        uint32_t newDes = 0;
        if (!desiredZero) {
            newDes = (reqDes == 0) ? 0u : scalePerCoreRatio(reqDes, cap, nominalMax);
            if (newDes > newMax) newDes = newMax;
            if (newDes > 0 && newDes < newMin) newDes = newMin;
        }

        uint32_t newEpp = (eppOverride >= 0 && eppOverride <= 255)
                              ? static_cast<uint32_t>(eppOverride)
                              : reqEpp;
        if (perCore) {
            reqHi &= ~(1ULL << 42);
        }

        uint64_t newReq = reqHi
                        | (static_cast<uint64_t>(newEpp) << 24)
                        | (static_cast<uint64_t>(newDes) << 16)
                        | (static_cast<uint64_t>(newMax) << 8)
                        | static_cast<uint64_t>(newMin);
        if (newReq != afterReq) {
            wrmsr64_inline(kMsrHwpRequest, newReq);
            __atomic_fetch_add(&gReqFixes, 1ULL, __ATOMIC_RELAXED);
        }
    }
}

static void bdMaybeApplyHere();   // 1.2.0-hp
// 被 Lilu routeFunctionShort 挂接的热路径包装函数
static void hookedXcpmSetPstate(uint32_t multiplier) {
    XcpmSetPstateFn orig = __atomic_load_n(&gOrigXcpmSetPstate, __ATOMIC_ACQUIRE);
    if (!orig) {
        return;
    }
    bdMaybeApplyHere();   // 1.2.0-hp: BD PROCHOT request (one atomic load when nothing is pending)

    if (gXcpmOff && gXcpmHwpEnabled && !__atomic_load_n(&gEnabled, __ATOMIC_RELAXED) && *gXcpmHwpEnabled == 0) {
        *gXcpmHwpEnabled = 1;   // 1.1.9: enable=0 with takeover -> hand HWP back to XCPM at once
    }
    if (!gXcpmHwpEnabled || (*gXcpmHwpEnabled == 0 && !gXcpmOff)) {
        orig(multiplier);
        return;
    }
    const int cpu = cpu_number();
    const bool cpuOk = (cpu >= 0 && cpu < kMaxCpus);
    const uint32_t gen = __atomic_load_n(&gGen, __ATOMIC_ACQUIRE);
    const bool stale = cpuOk && __atomic_load_n(&gCaps[cpu].seenGen, __ATOMIC_RELAXED) != gen;

    // 1.1.9 opt-in takeover: XCPM's HWP writes off, one per-core request written here, checked with one rdmsr/call
    if (gXcpmOff && gXcpmHwpEnabled && __atomic_load_n(&gEnabled, __ATOMIC_RELAXED)) {
        if (*gXcpmHwpEnabled) *gXcpmHwpEnabled = 0;   // XCPM may set it again (init/wake): keep it off
        orig(multiplier);
        if (!cpuOk || !__atomic_load_n(&gCaps[cpu].valid, __ATOMIC_ACQUIRE)) return;
        __atomic_fetch_add(&gTakeoverCalls, 1ULL, __ATOMIC_RELAXED);
        const uint64_t cur = rdmsr64_inline(kMsrHwpRequest);
        const uint32_t hi = gCaps[cpu].highest, lo = gCaps[cpu].lowest;
        uint32_t mn = static_cast<uint32_t>(cur & 0xFFu);
        if (mn < lo) mn = lo;
        if (hi > 0 && mn > hi) mn = hi;
        const int epp = __atomic_load_n(&gEppOverride, __ATOMIC_RELAXED);
        const uint64_t eppBits = (epp >= 0 && epp <= 255) ? (static_cast<uint64_t>(epp) << 24) : (cur & 0xFF000000ULL);
        const uint64_t want = (cur & 0xFFFFFFFF00000000ULL & ~(1ULL << 42)) | eppBits |
                              (static_cast<uint64_t>(hi ? hi : ((cur >> 8) & 0xFFu)) << 8) | mn;   // desired = 0
        if (want != cur) {
            wrmsr64_inline(kMsrHwpRequest, want);
            __atomic_fetch_add(&gTakeoverWrites, 1ULL, __ATOMIC_RELAXED);
        }
        if (stale) __atomic_store_n(&gCaps[cpu].seenGen, gen, __ATOMIC_RELEASE);
        __atomic_store_n(&gCaps[cpu].lastReq, want, __ATOMIC_RELAXED);
        __atomic_store_n(&gCaps[cpu].lastSeen, mach_absolute_time(), __ATOMIC_RELAXED);
        return;
    }

    if (!__atomic_load_n(&gEnabled, __ATOMIC_RELAXED)) {
        orig(multiplier);
        if (stale) {
            // disabled since this core last ran: hand XCPM's own last raw values back to this core (was mode 2 of
            // the boot/sysctl rendezvous in 1.1.1). Package MSR: whichever core gets here first.
            if (__atomic_load_n(&gCaps[cpu].hasRawReq, __ATOMIC_ACQUIRE)) {
                wrmsr64_inline(kMsrHwpRequest, __atomic_load_n(&gCaps[cpu].lastRawReq, __ATOMIC_ACQUIRE));
            }
            if (__atomic_load_n(&gHasRawPkg, __ATOMIC_ACQUIRE)) {
                wrmsr64_inline(kMsrHwpRequestPkg, __atomic_load_n(&gLastRawPkg, __ATOMIC_ACQUIRE));
            }
            __atomic_store_n(&gCaps[cpu].seenGen, gen, __ATOMIC_RELEASE);
            __atomic_fetch_add(&gLazyApplied, 1ULL, __ATOMIC_RELAXED);
        }
        return;
    }

    __atomic_fetch_add(&gHookCalls, 1ULL, __ATOMIC_RELAXED);
    uint64_t beforeReq = rdmsr64_inline(kMsrHwpRequest);
    uint64_t beforePkg = rdmsr64_inline(kMsrHwpRequestPkg);

    orig(multiplier);

    applyFixupOnCurrentCore(beforeReq, beforePkg, false);
    if (stale) {
        // a setting changed (sysctl write): re-apply from the cached raw XCPM values on this core
        applyFixupOnCurrentCore(0ULL, 0ULL, true);
        const int epb = __atomic_load_n(&gPeEpb, __ATOMIC_RELAXED);   // 1.2.2 pebias: EPB is per thread
        if (gEpbOk && epb >= 0 && epb <= 15) {
            const uint64_t v = rdmsr64_inline(0x1B0);
            if ((v & 0xFULL) != static_cast<uint64_t>(epb)) wrmsr64_inline(0x1B0, (v & ~0xFULL) | static_cast<uint64_t>(epb));
        }
        __atomic_store_n(&gCaps[cpu].seenGen, gen, __ATOMIC_RELEASE);
        __atomic_fetch_add(&gLazyApplied, 1ULL, __ATOMIC_RELAXED);
    }
    if (cpuOk && __atomic_load_n(&gCaps[cpu].valid, __ATOMIC_ACQUIRE)) {
        // final enforcement on this core (see header): EPP override and max floor, whoever wrote 0x774
        const int epp = __atomic_load_n(&gEppOverride, __ATOMIC_RELAXED);
        const bool floorOn = __atomic_load_n(&gMaxFloor, __ATOMIC_RELAXED) != 0;
        // 1.2.2 pebias: battery floor for this core's type (0x20 = E/LP-E), never lowers a higher EPP
        int pol = __atomic_load_n(gCaps[cpu].coreType == 0x20 ? &gPeFloorE : &gPeFloorP, __ATOMIC_RELAXED);
        if (pol >= 0 && __atomic_load_n(&gPeBias, __ATOMIC_RELAXED) == 1) {
            // 1.2.3: XCPM's desired ratio above this core's efficient ratio = XCPM wants performance here; keep its EPP
            const uint32_t des = static_cast<uint32_t>((rdmsr64_inline(kMsrHwpRequest) >> 16) & 0xFFu);
            if (des > gCaps[cpu].efficient) { pol = -1; __atomic_fetch_add(&gPeYields, 1ULL, __ATOMIC_RELAXED); }
            else __atomic_fetch_add(&gPeFloors, 1ULL, __ATOMIC_RELAXED);
        }
        if (epp >= 0 || floorOn || pol >= 0 || stale) {
            const uint64_t cur = rdmsr64_inline(kMsrHwpRequest);
            uint64_t want = cur;
            if (epp >= 0 && epp <= 255) {
                want = (want & ~0xFF000000ULL) | (static_cast<uint64_t>(epp) << 24);
            }
            if (pol >= 0 && pol <= 255 && ((want >> 24) & 0xFFULL) < static_cast<uint64_t>(pol)) {
                want = (want & ~0xFF000000ULL) | (static_cast<uint64_t>(pol) << 24);
            }
            const uint32_t hi = gCaps[cpu].highest;
            if (floorOn && hi > 0 && ((want >> 8) & 0xFFu) < hi) {
                want = (want & ~0xFF00ULL) | (static_cast<uint64_t>(hi) << 8);
            }
            // 1.2.4: XCPM (pcps_mode 2) leaves Package_Control (bit 42) set, so the EPP byte above is ignored and the core
            // follows IA32_HWP_REQUEST_PKG. EPP_Valid (bit 60) makes this core use its own EPP; min/max/desired still come
            // from the package request. Cores under a pebias floor are left as in 1.2.3.
            // XCPM sets EPP_Valid only together with Desired_Valid (0x3000040000000000), so EPP_Valid alone is ours: it is
            // removed when the knob is off, because XCPM does not rewrite 0x774 on every call.
            if (epp >= 0 && pol < 0 && (want & kHwpPkgControl) && __atomic_load_n(&gEppValid, __ATOMIC_RELAXED)) {
                want |= kHwpEppValid;
            } else if ((want & (kHwpPkgControl | kHwpEppValid | kHwpDesiredValid)) == (kHwpPkgControl | kHwpEppValid)) {
                want &= ~kHwpEppValid;
            }
            if (want != cur) {
                wrmsr64_inline(kMsrHwpRequest, want);
                __atomic_fetch_add(&gEnforceFixes, 1ULL, __ATOMIC_RELAXED);
            }
        }
    }
    if (cpuOk) {
        __atomic_store_n(&gCaps[cpu].lastReq, rdmsr64_inline(kMsrHwpRequest), __ATOMIC_RELAXED);
        __atomic_store_n(&gCaps[cpu].lastSeen, mach_absolute_time(), __ATOMIC_RELAXED);
    }
}

// mp_rendezvous 回调：采集全核能力并可选立即执行一次 HWP 刷新或恢复原始 XCPM 值
static void probeAndRefreshPerCpu(void *arg) {
    uintptr_t mode = reinterpret_cast<uintptr_t>(arg);
    int cpu = cpu_number();
    probeCurrentCoreCap(cpu);
    if (!gXcpmHwpEnabled || *gXcpmHwpEnabled == 0) {
        return;
    }
    if (mode == 1u && __atomic_load_n(&gEnabled, __ATOMIC_RELAXED)) {
        applyFixupOnCurrentCore(0ULL, 0ULL, true);
    } else if (mode == 2u) {
        if (cpu >= 0 && cpu < kMaxCpus && __atomic_load_n(&gCaps[cpu].hasRawReq, __ATOMIC_ACQUIRE)) {
            wrmsr64_inline(kMsrHwpRequest, __atomic_load_n(&gCaps[cpu].lastRawReq, __ATOMIC_ACQUIRE));
        }
        if (cpu == 0 && __atomic_load_n(&gHasRawPkg, __ATOMIC_ACQUIRE)) {
            wrmsr64_inline(kMsrHwpRequestPkg, __atomic_load_n(&gLastRawPkg, __ATOMIC_ACQUIRE));
        }
    }
}

// 1.1.2-hp: sysctl handlers never cross-call. A write updates the setting and bumps gGen; every core re-applies on
// its next xcpm_set_pstate (see hookedXcpmSetPstate). Root-only (no CTLFLAG_ANYBODY).
static void bumpGen() { __atomic_fetch_add(&gGen, 1u, __ATOMIC_ACQ_REL); }

static int sysctlEnableHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    int val = __atomic_load_n(&gEnabled, __ATOMIC_RELAXED);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        __atomic_store_n(&gEnabled, val ? 1 : 0, __ATOMIC_RELEASE);
        bumpGen();
    }
    (void)arg1; (void)arg2;
    return err;
}

static int sysctlDesiredZeroHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    int val = __atomic_load_n(&gDesiredZero, __ATOMIC_RELAXED);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        __atomic_store_n(&gDesiredZero, val ? 1 : 0, __ATOMIC_RELEASE);
        bumpGen();
    }
    (void)arg1; (void)arg2;
    return err;
}

static int sysctlPerCoreHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    int val = __atomic_load_n(&gPerCore, __ATOMIC_RELAXED);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        __atomic_store_n(&gPerCore, val ? 1 : 0, __ATOMIC_RELEASE);
        bumpGen();
    }
    (void)arg1; (void)arg2;
    return err;
}

static int sysctlEppOverrideHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    int val = __atomic_load_n(&gEppOverride, __ATOMIC_RELAXED);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        int clamped = (val < 0) ? -1 : ((val > 255) ? 255 : val);
        __atomic_store_n(&gEppOverride, clamped, __ATOMIC_RELEASE);
        bumpGen();
    }
    (void)arg1; (void)arg2;
    return err;
}

// 1.2.3-hp: debug.hphwp.pebias 0/1/2 at runtime (A/B without a reboot). Recomputed here (thread context, IOLock ok);
// cores pick the new floors/EPB up lazily from their own hook via bumpGen (no cross-calls).
static void peBiasUpdate();
static int sysctlPeBiasHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    int val = __atomic_load_n(&gPeBias, __ATOMIC_RELAXED);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val < 0 || val > 2) return EINVAL;
        __atomic_store_n(&gPeBias, val, __ATOMIC_RELEASE);
        peBiasUpdate();
        bumpGen();
    }
    (void)arg1; (void)arg2;
    return err;
}

// 1.2.4-hp: debug.hphwp.epp_valid (default 0 = exactly 1.2.3). 1 = the EPP override is honoured by the hardware.
// Refused when the CPU does not report flexible HWP. 1 -> 0: the hook clears bit 60 on each core's next call.
static int sysctlEppValidHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    int val = __atomic_load_n(&gEppValid, __ATOMIC_RELAXED);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        uint32_t a, b, c, d;
        cpuid_leaf(6, 0, a, b, c, d);
        if (val < 0 || val > 1) return EINVAL;
        if (val && !(a & (1u << 17))) return ENOTSUP;
        __atomic_store_n(&gEppValid, val, __ATOMIC_RELEASE);
        bumpGen();
    }
    (void)arg1; (void)arg2;
    return err;
}

static int sysctlMaxFloorHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    int val = __atomic_load_n(&gMaxFloor, __ATOMIC_RELAXED);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        __atomic_store_n(&gMaxFloor, val ? 1 : 0, __ATOMIC_RELEASE);
        bumpGen();
    }
    (void)arg1; (void)arg2;
    return err;
}

static uint64_t readMsrHere(uint32_t msr) {
    uint32_t lo = 0, hi = 0;
    if (rdmsr_carefully(msr, &lo, &hi) != 0) return 0;
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

// 1.1.3-hp: platform (PSys) power limit, MSR 0x65C. The HP EC lowers it to what the charger can give; when it binds,
// 0x64F bit 8 (other/EDP) is set and the GPU and CPU are clamped. debug.hphwp.psys_pl: -1 = never written (default),
// 0 = clear both PSys enables, N = PSys PL1 = PL2 = N W (enabled). One wrmsr_carefully on the calling CPU (package
// scope), refused when the lock bit is set. No cross-call.
static volatile int gPsysPl = -1;
static volatile int gPsysLastErr = 0;
static volatile uint64_t gPsysBefore = 0, gPsysAfter = 0;
static int sysctlPsysHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    int val = __atomic_load_n(&gPsysPl, __ATOMIC_RELAXED);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < -1 || val > 200) return EINVAL;
    if (val == -1) { __atomic_store_n(&gPsysPl, -1, __ATOMIC_RELAXED); return 0; }
    uint32_t lo = 0, hi = 0, ulo = 0, uhi = 0;
    if (rdmsr_carefully(0x65C, &lo, &hi) != 0 || rdmsr_carefully(kMsrPkgPowerUnit, &ulo, &uhi) != 0) {
        __atomic_store_n(&gPsysLastErr, 1, __ATOMIC_RELAXED); return EIO;
    }
    const uint64_t before = (static_cast<uint64_t>(hi) << 32) | lo;
    __atomic_store_n(&gPsysBefore, before, __ATOMIC_RELAXED);
    if (before >> 63) { __atomic_store_n(&gPsysLastErr, 2, __ATOMIC_RELAXED); return EPERM; }
    const uint32_t unit = ulo & 0xFu;
    if (val == 0) {
        lo &= ~(1u << 15); hi &= ~(1u << 15);
    } else {
        const uint32_t raw = (static_cast<uint32_t>(val) << unit) & 0x7FFFu;
        lo = (lo & ~0xFFFFu) | raw | (1u << 15);
        hi = (hi & ~0xFFFFu) | raw | (1u << 15);
    }
    if (wrmsr_carefully(0x65C, lo, hi) != 0) { __atomic_store_n(&gPsysLastErr, 3, __ATOMIC_RELAXED); return EIO; }
    __atomic_store_n(&gPsysAfter, (static_cast<uint64_t>(hi) << 32) | lo, __ATOMIC_RELAXED);
    __atomic_store_n(&gPsysLastErr, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gPsysPl, val, __ATOMIC_RELAXED);
    (void)arg1; (void)arg2;
    return 0;
}

// 1.1.7-hp: MSR 0x610 package PL1/PL2. debug.hphwp.msr_pl1 / msr_pl2: -1 = untouched (default), N = 5..120 W.
// The CPU enforces the lower of MSR 0x610 and the MMIO RAPL copy (0x59A0, mmio_pl1/2), so raise both.
static volatile int gMsrPl1 = -1, gMsrPl2 = -1, gMsrPlErr = 0;
static volatile uint64_t gMsrPlBefore = 0, gMsrPlAfter = 0, gMsrPlReapply = 0;
// field value for N W in the 0x610 half (bits 14:0 power, 15 enable); tau/clamp bits 16-23 kept
static uint32_t msrPlHalf(uint32_t half, int watts, uint32_t unit) {
    const uint32_t raw = (static_cast<uint32_t>(watts) << unit) & 0x7FFFu;
    return (half & ~0xFFFFu) | raw | 0x8000u;
}
static int msrPlApply(int pl1, int pl2, bool countReapply) {
    uint32_t lo = 0, hi = 0, ulo = 0, uhi = 0;
    if (rdmsr_carefully(kMsrPkgPowerLimit, &lo, &hi) != 0 || rdmsr_carefully(kMsrPkgPowerUnit, &ulo, &uhi) != 0) {
        __atomic_store_n(&gMsrPlErr, 1, __ATOMIC_RELAXED); return EIO;
    }
    if (hi >> 31) { __atomic_store_n(&gMsrPlErr, 2, __ATOMIC_RELAXED); return EPERM; }
    const uint32_t unit = ulo & 0xFu;
    uint32_t nlo = lo, nhi = hi;
    if (pl1 > 0) nlo = msrPlHalf(lo, pl1, unit);
    if (pl2 > 0) nhi = msrPlHalf(hi, pl2, unit);
    if (nlo == lo && nhi == hi) return 0;
    if (!countReapply) __atomic_store_n(&gMsrPlBefore, (static_cast<uint64_t>(hi) << 32) | lo, __ATOMIC_RELAXED);
    if (wrmsr_carefully(kMsrPkgPowerLimit, nlo, nhi) != 0) { __atomic_store_n(&gMsrPlErr, 3, __ATOMIC_RELAXED); return EIO; }
    uint32_t alo = 0, ahi = 0;
    if (rdmsr_carefully(kMsrPkgPowerLimit, &alo, &ahi) != 0) { __atomic_store_n(&gMsrPlErr, 1, __ATOMIC_RELAXED); return EIO; }
    __atomic_store_n(&gMsrPlAfter, (static_cast<uint64_t>(ahi) << 32) | alo, __ATOMIC_RELAXED);
    if ((alo & 0xFFFFu) != (nlo & 0xFFFFu) || (ahi & 0xFFFFu) != (nhi & 0xFFFFu)) {
        __atomic_store_n(&gMsrPlErr, 4, __ATOMIC_RELAXED); return EIO;   // write ignored / clipped by hardware
    }
    if (countReapply) __atomic_fetch_add(&gMsrPlReapply, 1ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&gMsrPlErr, 0, __ATOMIC_RELAXED);
    return 0;
}
static void msrPlReapplyHere() {
    const int pl1 = __atomic_load_n(&gMsrPl1, __ATOMIC_RELAXED), pl2 = __atomic_load_n(&gMsrPl2, __ATOMIC_RELAXED);
    if (pl1 <= 0 && pl2 <= 0) return;
    if (__atomic_load_n(&gMsrPlErr, __ATOMIC_RELAXED) == 2) return;    // locked: stop trying
    (void)msrPlApply(pl1, pl2, true);
}
static volatile int gBootPl1 = -1, gBootPl2 = -1;   // boot-args hphwp_pl1 / hphwp_pl2
static int msrPlSysctl(struct sysctl_oid *oidp, struct sysctl_req *req, int which) {
    volatile int *slot = (which == 1) ? &gMsrPl1 : &gMsrPl2;
    int val = __atomic_load_n(slot, __ATOMIC_RELAXED);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val == -1) { __atomic_store_n(slot, -1, __ATOMIC_RELAXED); return 0; }
    if (val < 5 || val > 1024) return EINVAL;
    const int rc = msrPlApply(which == 1 ? val : -1, which == 2 ? val : -1, false);
    if (rc == 0) __atomic_store_n(slot, val, __ATOMIC_RELAXED);
    return rc;
}
static int sysctlMsrPl1Handler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    (void)arg1; (void)arg2; return msrPlSysctl(oidp, req, 1);
}
static int sysctlMsrPl2Handler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    (void)arg1; (void)arg2; return msrPlSysctl(oidp, req, 2);
}

// 1.1.4-hp: MMIO RAPL package power limit (Processor Thermal device 00:04.0 BAR0 + 0x59A0, the register Linux
// processor_thermal_rapl / rapl_mmio uses; also 0x5938 unit, 0x59B0 PL4, 0x5930 info). The CPU enforces the LOWER of
// MSR 0x610 and this MMIO copy. Measured 2026-12-14 23:38 on AC 60 W: 16 threads ran ~28 W for ~6 s, then held
// ~16.8 W with 0x64F = PL1, while MSR 0x610 says PL1 33 W / PL2 60 W -> the firmware's MMIO limit is the binding one.
// Read: lazily on the first status read (thread context, IOKit matching by "pcidebug" = "0:4:0", vendor 8086), one
// IOMemoryMap kept. Sanity: MMIO 0x5938 power unit must equal MSR 0x606 bits 3:0, else MMIO is never used.
// Write (opt-in, root): debug.hphwp.mmio_pl1 / mmio_pl2 = N W (5..120) sets that field + its enable bit, keeps tau
// and clamp; refused (EPERM) when bit 63 (lock) is set. -1 = never written. No MSR write, no cross-call.
constexpr uint32_t kMmioRaplLimit = 0x59A0;
constexpr uint32_t kMmioRaplUnit  = 0x5938;
constexpr uint32_t kMmioRaplInfo  = 0x5930;
constexpr uint32_t kMmioRaplPl4   = 0x59B0;
constexpr uint32_t kMmioRaplNeed  = 0x6000;
static IOLock *gMmioLock = nullptr;
static IOMemoryMap *gMmioMap = nullptr;
static volatile uint8_t *gMmioVirt = nullptr;
static uint64_t gMmioPhys = 0;
static volatile int gMmioState = 0;   // 0 untried, 1 ok, -1 device not found, -2 map failed, -3 unit mismatch/all-ones
// 1.1.6: when 00:04.0 is unusable (in D3 at boot on this HP: BAR reads all-ones), the same register block is read
// through MCHBAR (host bridge 0:0:0 config 0x48, bit 0 = enable) + 0x59A0, as the DPTF ASL and older tools do.
static volatile int gMmioSrc = 0;     // 0 none, 1 = 00:04.0 BAR0, 2 = MCHBAR
static bool gMchTried = false;
static volatile int gMmioPl1 = -1, gMmioPl2 = -1, gMmioErr = 0;
static volatile uint64_t gMmioBefore = 0, gMmioAfter = 0;

static inline uint64_t mmioRead64(uint32_t off) { return *reinterpret_cast<volatile uint64_t *>(gMmioVirt + off); }
static inline uint32_t mmioRead32(uint32_t off) { return *reinterpret_cast<volatile uint32_t *>(gMmioVirt + off); }

// Find the IOPCIDevice nub with "pcidebug" == bdf and vendor 8086. Returned retained (caller releases) or nullptr.
static IOPCIDevice *findIntelPci(const char *bdf) {
    IOPCIDevice *dev = nullptr;
    OSDictionary *m = IOService::serviceMatching("IOPCIDevice");
    OSIterator *it = m ? IOService::getMatchingServices(m) : nullptr;
    if (m) m->release();
    if (!it) return nullptr;
    while (OSObject *o = it->getNextObject()) {
        IOPCIDevice *s = OSDynamicCast(IOPCIDevice, o);
        if (!s) continue;
        OSString *dbg = OSDynamicCast(OSString, s->getProperty("pcidebug"));
        OSData *ven = OSDynamicCast(OSData, s->getProperty("vendor-id"));
        if (!dbg || !dbg->isEqualTo(bdf) || !ven || ven->getLength() < 2) continue;
        const uint8_t *vb = static_cast<const uint8_t *>(ven->getBytesNoCopy());
        if (vb[0] != 0x86 || vb[1] != 0x80) continue;
        dev = s; dev->retain(); break;
    }
    it->release();
    return dev;
}

static bool mmioEnsure() {
    if (__atomic_load_n(&gMmioState, __ATOMIC_ACQUIRE) == 1) return true;
    if (!gMmioLock) return false;
    IOLockLock(gMmioLock);
    if (gMmioState != 1 && gMmioState != -3) {
        IOService *dev = nullptr;
        OSDictionary *m = IOService::serviceMatching("IOPCIDevice");
        OSIterator *it = m ? IOService::getMatchingServices(m) : nullptr;
        if (m) m->release();
        if (it) {
            while (OSObject *o = it->getNextObject()) {
                IOService *s = OSDynamicCast(IOService, o);
                if (!s) continue;
                OSString *dbg = OSDynamicCast(OSString, s->getProperty("pcidebug"));
                OSData *ven = OSDynamicCast(OSData, s->getProperty("vendor-id"));
                if (!dbg || !dbg->isEqualTo("0:4:0") || !ven || ven->getLength() < 2) continue;
                const uint8_t *vb = static_cast<const uint8_t *>(ven->getBytesNoCopy());
                if (vb[0] != 0x86 || vb[1] != 0x80) continue;
                dev = s; dev->retain(); break;
            }
            it->release();
        }
        if (!dev) {
            gMmioState = -1;
        } else {
            IODeviceMemory *dm = dev->getDeviceMemoryWithIndex(0);
            if (!dm || dm->getLength() < kMmioRaplNeed) {
                gMmioState = -2;
            } else {
                IOMemoryMap *map = dm->map(kIOMapInhibitCache);
                if (!map) {
                    gMmioState = -2;
                } else {
                    gMmioPhys = dm->getPhysicalAddress();
                    gMmioVirt = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
                    const uint32_t unitMmio = mmioRead32(kMmioRaplUnit);
                    const uint64_t lim = mmioRead64(kMmioRaplLimit);
                    const uint64_t unitMsr = readMsrHere(kMsrPkgPowerUnit);
                    if (unitMmio == 0xFFFFFFFFu || lim == ~0ULL || (unitMmio & 0xFu) != (unitMsr & 0xFu) || (unitMsr & 0xFu) == 0) {
                        map->release(); gMmioVirt = nullptr; gMmioState = -3;
                        SYSLOG("arlhwp", "MMIO RAPL sanity failed (unit mmio=0x%x msr=0x%llx lim=0x%llx), not used",
                               unitMmio, unitMsr, lim);
                    } else {
                        gMmioMap = map;
                        __atomic_store_n(&gMmioState, 1, __ATOMIC_RELEASE);
                        SYSLOG("arlhwp", "MMIO RAPL at phys 0x%llx: 59A0=0x%llx", gMmioPhys, lim);
                    }
                }
            }
            dev->release();
        }
    }
    if (gMmioState == 1 && gMmioSrc == 0) gMmioSrc = 1;
    if (gMmioState != 1 && !gMchTried) {
        IOPCIDevice *hb = findIntelPci("0:0:0");
        if (hb) gMchTried = true;   // 1.1.7: host bridge not published yet (early boot) -> try again later
        uint64_t mch = 0;
        if (hb) {
            mch = (static_cast<uint64_t>(hb->configRead32(0x4C)) << 32) | hb->configRead32(0x48);
            hb->release();
        }
        const uint64_t base = mch & 0x000003FFFFFE0000ULL;
        if (!(mch & 1) || !base) {
            SYSLOG("arlhwp", "MCHBAR not enabled/found (0x%llx)", mch);
            gMmioState = -4;
        } else {
            IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(static_cast<IOPhysicalAddress>(base),
                                                                             kMmioRaplNeed, kIODirectionInOut);
            IOMemoryMap *map = md ? md->map(kIOMapInhibitCache) : nullptr;
            if (md) md->release();
            if (!map) {
                gMmioState = -5;
            } else {
                gMmioPhys = base;
                gMmioVirt = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
                const uint32_t unitMmio = mmioRead32(kMmioRaplUnit);
                const uint64_t lim = mmioRead64(kMmioRaplLimit);
                const uint64_t unitMsr = readMsrHere(kMsrPkgPowerUnit);
                if (unitMmio == 0xFFFFFFFFu || lim == ~0ULL || (unitMmio & 0xFu) != (unitMsr & 0xFu) || (unitMsr & 0xFu) == 0) {
                    map->release(); gMmioVirt = nullptr; gMmioState = -6;
                    SYSLOG("arlhwp", "MCHBAR RAPL sanity failed (base 0x%llx unit mmio=0x%x msr=0x%llx lim=0x%llx)",
                           base, unitMmio, unitMsr, lim);
                } else {
                    gMmioMap = map;
                    gMmioSrc = 2;
                    __atomic_store_n(&gMmioState, 1, __ATOMIC_RELEASE);
                    SYSLOG("arlhwp", "MCHBAR RAPL at phys 0x%llx: 59A0=0x%llx", base, lim);
                }
            }
        }
    }
    const bool ok = (gMmioState == 1);
    IOLockUnlock(gMmioLock);
    return ok;
}

// tau of a PL field (bits 23:17 of the 32-bit half): 2^Y * (1 + Z/4) * time unit, in ms
static unsigned tauMs(uint32_t half, uint32_t tu) {
    const uint32_t y = (half >> 17) & 0x1Fu, z = (half >> 22) & 0x3u;
    if (y + 10 > 63 || tu > 20) return 0;
    return static_cast<unsigned>(((1ULL << y) * (4u + z) * 1000ULL) >> (tu + 2));
}

static int mmioPlWrite(int which, int val) {
    if (val < 5 || val > 1024) return EINVAL;
    if (!mmioEnsure()) { __atomic_store_n(&gMmioErr, 1, __ATOMIC_RELAXED); return ENODEV; }
    IOLockLock(gMmioLock);
    const uint64_t before = mmioRead64(kMmioRaplLimit);
    const uint32_t unit = static_cast<uint32_t>(readMsrHere(kMsrPkgPowerUnit) & 0xFu);
    __atomic_store_n(&gMmioBefore, before, __ATOMIC_RELAXED);
    int rc = 0;
    if (before >> 63) {
        rc = EPERM; __atomic_store_n(&gMmioErr, 2, __ATOMIC_RELAXED);
    } else {
        const uint64_t raw = (static_cast<uint64_t>(val) << unit) & 0x7FFFULL;
        const int shift = (which == 1) ? 0 : 32;
        uint64_t v = before & ~(0xFFFFULL << shift);
        v |= (raw | 0x8000ULL) << shift;
        // 1.1.5: a disabled field or tau=0 would give a ~1 ms window once enabled: take clamp+tau (bits 16-23 of
        // this half) from MSR 0x610, which the firmware programmed (28 s on this machine).
        const uint64_t half = before >> shift;
        if (!(half & 0x8000ULL) || ((half >> 17) & 0x7FULL) == 0) {
            const uint64_t msr610 = readMsrHere(kMsrPkgPowerLimit);
            v = (v & ~(0xFFULL << (shift + 16))) | (msr610 & (0xFFULL << (shift + 16)));
        }
        *reinterpret_cast<volatile uint64_t *>(gMmioVirt + kMmioRaplLimit) = v;
        const uint64_t after = mmioRead64(kMmioRaplLimit);
        __atomic_store_n(&gMmioAfter, after, __ATOMIC_RELAXED);
        if (((after >> shift) & 0xFFFFULL) != ((v >> shift) & 0xFFFFULL)) {
            rc = EIO; __atomic_store_n(&gMmioErr, 3, __ATOMIC_RELAXED);
        } else {
            __atomic_store_n(&gMmioErr, 0, __ATOMIC_RELAXED);
            if (which == 1) __atomic_store_n(&gMmioPl1, val, __ATOMIC_RELAXED);
            else __atomic_store_n(&gMmioPl2, val, __ATOMIC_RELAXED);
        }
    }
    IOLockUnlock(gMmioLock);
    return rc;
}

static int sysctlMmioPl1Handler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    int val = __atomic_load_n(&gMmioPl1, __ATOMIC_RELAXED);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    (void)arg1; (void)arg2;
    if (val == -1) { __atomic_store_n(&gMmioPl1, -1, __ATOMIC_RELAXED); return 0; }   // 1.1.7: stop enforcing
    return mmioPlWrite(1, val);
}
static int sysctlMmioPl2Handler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    int val = __atomic_load_n(&gMmioPl2, __ATOMIC_RELAXED);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    (void)arg1; (void)arg2;
    if (val == -1) { __atomic_store_n(&gMmioPl2, -1, __ATOMIC_RELAXED); return 0; }   // 1.1.7: stop enforcing
    return mmioPlWrite(2, val);
}

// 1.1.7: enforcer for msr_pl1/2 + mmio_pl1/2 (values from boot-args or sysctl). Thread context, every 30 s.
static thread_call_t gPlCall = nullptr;
static volatile uint64_t gPlTicks = 0, gMmioReapply = 0;
// 1.1.9: sleep quiesce state (see header)
static volatile int gSleepQ = 1;            // 0 with -hphwpnosleepq
static volatile int gSysAsleep = 0;         // between WillSleep and WillPowerOn/HasPoweredOn
static volatile uint64_t gSqSleeps = 0, gSqWakes = 0, gSqCancelled = 0, gSqSkippedArm = 0;
static IONotifier *gSqNotifier = nullptr;
static volatile int gSqState = 0;           // 0 not tried, 1 registered, -1 no root domain yet, -2 register failed
static void sqRegisterOnce();
static void acRegisterOnce();   // 1.2.1-hp
static void tsPlTick();   // 1.2.0-hp
static void peBiasUpdate();   // 1.2.2-hp
static void plArm(uint32_t sec) {
    if (__atomic_load_n(&gSysAsleep, __ATOMIC_ACQUIRE)) { __atomic_fetch_add(&gSqSkippedArm, 1ULL, __ATOMIC_RELAXED); return; }
    uint64_t deadline = 0;
    clock_interval_to_deadline(sec, 1000000000ULL, &deadline);
    thread_call_enter_delayed(gPlCall, deadline);
}
static bool mmioFieldIs(int which, int val) {   // MMIO PL field already = val W and enabled?
    IOLockLock(gMmioLock);
    const uint64_t cur = mmioRead64(kMmioRaplLimit);
    IOLockUnlock(gMmioLock);
    const uint32_t unit = static_cast<uint32_t>(readMsrHere(kMsrPkgPowerUnit) & 0xFu);
    const uint64_t half = (which == 1) ? (cur & 0xFFFFULL) : ((cur >> 32) & 0xFFFFULL);
    return half == ((((static_cast<uint64_t>(val) << unit) & 0x7FFFULL)) | 0x8000ULL);
}
// MMIO PL1/PL2 targets: each field is written only if it differs, and only that field changes (raise-only when the
// firmware lowered it; never a transient lower value). 1.2.1: also called by the AC/DC burst (dcFastTick).
static void mmioPlReapplyNow() {
    const int m1 = __atomic_load_n(&gMmioPl1, __ATOMIC_RELAXED), m2 = __atomic_load_n(&gMmioPl2, __ATOMIC_RELAXED);
    if ((m1 > 0 || m2 > 0) && __atomic_load_n(&gMmioErr, __ATOMIC_RELAXED) != 2 && mmioEnsure()) {
        if (m2 > 0 && !mmioFieldIs(2, m2) && mmioPlWrite(2, m2) == 0) __atomic_fetch_add(&gMmioReapply, 1ULL, __ATOMIC_RELAXED);
        if (m1 > 0 && !mmioFieldIs(1, m1) && mmioPlWrite(1, m1) == 0) __atomic_fetch_add(&gMmioReapply, 1ULL, __ATOMIC_RELAXED);
    }
}
static void plEnforce(thread_call_param_t, thread_call_param_t) {
    __atomic_fetch_add(&gPlTicks, 1ULL, __ATOMIC_RELAXED);
    sqRegisterOnce();   // 1.1.9: root domain exists by the first tick (20 s after start)
    acRegisterOnce();   // 1.2.1: ACPI AC device notifier (retried every tick until it exists)
    if (__atomic_load_n(&gSysAsleep, __ATOMIC_ACQUIRE)) return;   // fired while going to sleep: re-armed on wake
    msrPlReapplyHere();
    tsPlTick();   // 1.2.0-hp: PL3 / AC PL4 targets
    peBiasUpdate();   // 1.2.2-hp: EPP floors / EPB for the power source
    mmioPlReapplyNow();
    plArm(30);
}
static void plStart() {
    if (checkKernelArgument("-hphwpnosleepq")) gSleepQ = 0;
    if (gBootPl1 > 0) { __atomic_store_n(&gMsrPl1, gBootPl1, __ATOMIC_RELAXED); __atomic_store_n(&gMmioPl1, gBootPl1, __ATOMIC_RELAXED); }
    if (gBootPl2 > 0) { __atomic_store_n(&gMsrPl2, gBootPl2, __ATOMIC_RELAXED); __atomic_store_n(&gMmioPl2, gBootPl2, __ATOMIC_RELAXED); }
    gPlCall = thread_call_allocate(plEnforce, nullptr);
    if (gPlCall) plArm(20);
}

// one status line for the MMIO limit (and MSR 0x610 tau for comparison)
static int mmioStatusLine(char *buf, size_t len, uint64_t pl610, uint64_t punit) {
    const uint32_t pu = static_cast<uint32_t>(punit & 0xFu), tu = static_cast<uint32_t>((punit >> 16) & 0xFu);
    auto w = [pu](uint64_t raw) -> unsigned { return pu < 16 ? static_cast<unsigned>((raw & 0x7FFFu) >> pu) : 0u; };
    const unsigned msrTau = tauMs(static_cast<uint32_t>(pl610), tu);
    if (!mmioEnsure()) {
        return snprintf(buf, len, "MMIO_RAPL: unavailable (state=%d; -3 dtt dead, -4 no mchbar, -5 map, -6 mchbar sanity) MSR_610 tau1=%ums\n",
                        __atomic_load_n(&gMmioState, __ATOMIC_RELAXED), msrTau);
    }
    const uint64_t lim = mmioRead64(kMmioRaplLimit);
    const uint64_t pl4 = mmioRead64(kMmioRaplPl4);
    const uint64_t info = mmioRead64(kMmioRaplInfo);
    const uint32_t lo = static_cast<uint32_t>(lim), hi = static_cast<uint32_t>(lim >> 32);
    const unsigned m1 = w(lo), m2 = w(hi), r1 = w(pl610), r2 = w(pl610 >> 32);
    const unsigned e1 = (lo >> 15) & 1u, e2 = (hi >> 15) & 1u;
    const unsigned eff1 = e1 ? (m1 < r1 ? m1 : r1) : r1, eff2 = e2 ? (m2 < r2 ? m2 : r2) : r2;
    return snprintf(buf, len,
        "MMIO_RAPL[%s](59A0)=0x%016llx(PL1=%uW en=%u clamp=%u tau=%ums,PL2=%uW en=%u,lock=%u) PL4(59B0)=0x%llx(%uW) "
        "INFO(5930)=0x%llx(TDP=%uW) MSR_610 tau1=%ums EFFECTIVE PL1=%uW PL2=%uW mmio_pl1=%d mmio_pl2=%d mmio_err=%d "
        "mmio_before=0x%llx mmio_after=0x%llx\n",
        gMmioSrc == 2 ? "mchbar" : "dtt", static_cast<unsigned long long>(lim), m1, e1, (lo >> 16) & 1u, tauMs(lo, tu), m2, e2,
        static_cast<unsigned>(lim >> 63), static_cast<unsigned long long>(pl4), w(pl4),
        static_cast<unsigned long long>(info), w(info), msrTau, eff1, eff2,
        __atomic_load_n(&gMmioPl1, __ATOMIC_RELAXED), __atomic_load_n(&gMmioPl2, __ATOMIC_RELAXED),
        __atomic_load_n(&gMmioErr, __ATOMIC_RELAXED),
        static_cast<unsigned long long>(__atomic_load_n(&gMmioBefore, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gMmioAfter, __ATOMIC_RELAXED)));
}

// 1.1.5: D-state of a PCI function from its PM capability (PMCSR bits 1:0). -1 = no device, -2 = no PM cap.
static int pciDState(IOPCIDevice *d, uint16_t *devId, int *hasClient) {
    if (!d) return -1;
    *devId = d->configRead16(static_cast<IOByteCount>(kIOPCIConfigDeviceID));
    *hasClient = d->getClient() ? 1 : 0;
    UInt8 off = 0;
    if (!d->findPCICapability(kIOPCIPowerManagementCapability, &off) || !off) return -2;
    return d->configRead16(static_cast<IOByteCount>(off + 4)) & 3;
}

static const struct { const char *bdf; uint16_t id; const char *name; } kD3Targets[] = {
    { "0:8:0", 0x774C, "GNA" }, { "0:11:0", 0x7D1D, "NPU" },
};
static volatile int gD3Unused = -1, gD3Err = 0;
static IOLock *gD3Lock = nullptr;

static int d3Apply(int on) {
    int rc = 0;
    if (!gD3Lock) return ENODEV;
    IOLockLock(gD3Lock);
    for (const auto &t : kD3Targets) {
        IOPCIDevice *d = findIntelPci(t.bdf);
        if (!d) continue;
        UInt8 off = 0;
        const uint16_t id = d->configRead16(static_cast<IOByteCount>(kIOPCIConfigDeviceID));
        if (id != t.id || d->getClient() || !d->findPCICapability(kIOPCIPowerManagementCapability, &off) || !off) {
            rc = EPERM;   // unexpected device, a driver owns it, or no PM capability: leave it alone
        } else {
            uint16_t pmcsr = d->configRead16(static_cast<IOByteCount>(off + 4));
            const uint16_t want = on ? 3 : 0;
            if ((pmcsr & 3) != want) {
                pmcsr = static_cast<uint16_t>((pmcsr & ~0x3u) & ~0x8000u);   // never write-1-clear PME status
                d->configWrite16(static_cast<IOByteCount>(off + 4), static_cast<uint16_t>(pmcsr | want));
                IOSleep(10);   // PCI PM: 10 ms D3hot <-> D0 transition time
            }
            SYSLOG("arlhwp", "d3_unused: %s %s PMCSR now 0x%x", t.name, t.bdf, d->configRead16(static_cast<IOByteCount>(off + 4)));
        }
        d->release();
    }
    IOLockUnlock(gD3Lock);
    return rc;
}

static int sysctlD3Handler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    int val = __atomic_load_n(&gD3Unused, __ATOMIC_RELAXED);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    (void)arg1; (void)arg2;
    if (val != 0 && val != 1) return EINVAL;
    const int rc = d3Apply(val);
    __atomic_store_n(&gD3Err, rc, __ATOMIC_RELAXED);
    if (!rc) __atomic_store_n(&gD3Unused, val, __ATOMIC_RELAXED);
    return rc;
}

// 1.1.5: read-only extra telemetry (package C-state limit, cTDP, PCI D-states of driverless devices)
static int extraStatusLine(char *buf, size_t len) {
    const uint64_t cst = readMsrHere(0xE2);
    const uint64_t tdpNom = readMsrHere(0x648), tdp1 = readMsrHere(0x649), tdp2 = readMsrHere(0x64A);
    const uint64_t tdpCtl = readMsrHere(0x64B), tar = readMsrHere(0x64C);
    static const char *pcName[16] = { "PC0", "PC2", "PC3", "PC6", "PC7", "PC7s", "PC8", "PC9", "PC10",
                                      "?9", "?10", "?11", "?12", "?13", "?14", "unlimited" };
    int off = snprintf(buf, len,
        "EXTRA: PKG_CST_CONFIG(E2)=0x%llx(limit=%u/%s lock=%u) CTDP: NOM(648)=0x%llx L1(649)=0x%llx L2(64A)=0x%llx "
        "CTL(64B)=0x%llx(level=%u lock=%u) TAR(64C)=0x%llx",
        static_cast<unsigned long long>(cst), static_cast<unsigned>(cst & 0xF), pcName[cst & 0xF],
        static_cast<unsigned>((cst >> 15) & 1u), static_cast<unsigned long long>(tdpNom),
        static_cast<unsigned long long>(tdp1), static_cast<unsigned long long>(tdp2),
        static_cast<unsigned long long>(tdpCtl), static_cast<unsigned>(tdpCtl & 3u),
        static_cast<unsigned>((tdpCtl >> 31) & 1u), static_cast<unsigned long long>(tar));
    if (__atomic_load_n(&gMmioState, __ATOMIC_ACQUIRE) == 1 && off < static_cast<int>(len))
        off += snprintf(buf + off, len - static_cast<size_t>(off), " MMIO 5F3C=0x%x 5F50=0x%x", mmioRead32(0x5F3C), mmioRead32(0x5F50));
    static const char *bdfs[3] = { "0:4:0", "0:8:0", "0:11:0" };
    for (int i = 0; i < 3 && off < static_cast<int>(len); i++) {
        IOPCIDevice *d = findIntelPci(bdfs[i]);
        uint16_t id = 0; int cl = 0;
        const int ds = pciDState(d, &id, &cl);
        if (d) d->release();
        off += snprintf(buf + off, len - static_cast<size_t>(off), " %s[%04x]=%s%d%s", bdfs[i], id, ds >= 0 ? "D" : "err", ds,
                        cl ? "+drv" : "");
    }
    if (off < static_cast<int>(len))
        off += snprintf(buf + off, len - static_cast<size_t>(off), " d3_unused=%d d3_err=%d\n",
                        __atomic_load_n(&gD3Unused, __ATOMIC_RELAXED), __atomic_load_n(&gD3Err, __ATOMIC_RELAXED));
    return off;
}

// ===================================================================================================================
// 1.1.8-hp: EDP telemetry (read-only, debug.hphwp.edp) + opt-in battery PL4 (boot-arg hphwp_dc_pl4, default off).
// Measured 2026-12-15 on battery: the HP firmware lowers PL4 (MSR 0x601 and MCHBAR 0x59B0) from 0x3C0/0x3F8
// (120/127 W, AC) to 0x280 (80 W) when the adapter is pulled (EC _Q06 -> UDTS -> TM06 -> PT04 -> SW-SMI 0xB3,
// "battery"); 0x64F bit 8 (other/EDP) is set and the GT tops out at ~1450 MHz (AC: 1650-2250) with SLPC asking 2250.
// ===================================================================================================================
static IOLock *gEdpLock = nullptr;      // energy snapshot + GT BAR maps
static IOLock *gDcLock = nullptr;       // DC PL4 state machine

// --- energy counters (power since the previous edp read) ---
static const uint32_t kEnergyMsrs[4] = { 0x611 /*PKG*/, 0x639 /*PP0 IA*/, 0x641 /*PP1 GT*/, 0x64D /*PSYS*/ };
static uint32_t gEnPrev[4] = { 0, 0, 0, 0 };
static uint64_t gEnPrevT = 0;

// --- GPU (0:2:0) BAR0 pages holding GT0_PERF_LIMIT_REASONS (0x1381A8) and the media GT copy (0x380000+0x138030),
//     Linux i915 intel_gt_regs.h. Read only, uncached, mapped once; never written.
static IOMemoryMap *gGtMap = nullptr, *gGtMediaMap = nullptr;
static int gGtState = 0;                // 0 untried, 1 ok, <0 failed (-1 no dev, -2 BAR, -3 map)
static int gGtTries = 0;
static IOMemoryMap *mapPhysRO(uint64_t phys, uint32_t len) {
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(static_cast<IOPhysicalAddress>(phys), len, kIODirectionIn);
    IOMemoryMap *m = md ? md->map(kIOMapInhibitCache | kIOMapReadOnly) : nullptr;
    if (md) md->release();
    return m;
}
static bool gtEnsureLocked() {
    if (gGtState == 1) return true;
    if (gGtTries >= 3) return false;
    gGtTries++;
    IOPCIDevice *g = findIntelPci("0:2:0");
    if (!g) { gGtState = -1; return false; }
    const uint32_t cls = g->configRead32(0x08) >> 24;
    IODeviceMemory *dm = g->getDeviceMemoryWithIndex(0);
    const uint64_t base = dm ? dm->getPhysicalAddress() : 0;
    const uint64_t len = dm ? dm->getLength() : 0;
    g->release();
    if (cls != 0x03 || !base || len < 0x1000000ULL) { gGtState = -2; return false; }
    gGtMap = mapPhysRO(base + 0x138000ULL, 0x1000);
    gGtMediaMap = mapPhysRO(base + 0x380000ULL + 0x138000ULL, 0x1000);
    if (!gGtMap) { if (gGtMediaMap) { gGtMediaMap->release(); gGtMediaMap = nullptr; } gGtState = -3; return false; }
    gGtState = 1;
    return true;
}
static int gtReasonsText(char *buf, size_t len, uint32_t v) {
    return snprintf(buf, len, "0x%08x[%s%s%s%s%s%s%s%s|log:%s%s%s%s]", v,
        (v & 1) ? " prochot" : "", (v & 2) ? " thermal" : "", (v & 0x20) ? " ratl" : "", (v & 0x40) ? " vr_therm" : "",
        (v & 0x80) ? " vr_tdc" : "", (v & 0x100) ? " PL4/EDP" : "", (v & 0x400) ? " pl1" : "", (v & 0x800) ? " pl2" : "",
        (v & 0x10000) ? " prochot" : "", (v & 0x1000000) ? " PL4/EDP" : "", (v & 0x4000000) ? " pl1" : "", (v & 0x8000000) ? " pl2" : "");
}

// --- battery state from the AppleSmartBattery service (SMCBatteryManager) ---
struct BattInfo { int ok, ext, mV, mA, tempC100, socPct; };
static int osNum(OSObject *o, int dflt) {
    OSNumber *n = OSDynamicCast(OSNumber, o);
    return n ? static_cast<int>(static_cast<int64_t>(n->unsigned64BitValue())) : dflt;
}
static IOService *gBattSvc = nullptr;   // 1.1.9: cached + retained (only touched under gDcLock)
static void readBattery(BattInfo &b) {
    b.ok = 0; b.ext = -1; b.mV = -1; b.mA = 0; b.tempC100 = -1; b.socPct = -1;
    if (gBattSvc && (gBattSvc->isInactive() || !__atomic_load_n(&gSleepQ, __ATOMIC_RELAXED))) {
        gBattSvc->release(); gBattSvc = nullptr;
    }
    if (!gBattSvc) {
        OSDictionary *m = IOService::nameMatching("AppleSmartBattery");
        OSIterator *it = m ? IOService::getMatchingServices(m) : nullptr;
        if (m) m->release();
        if (!it) return;
        if (IOService *s = OSDynamicCast(IOService, it->getNextObject())) { s->retain(); gBattSvc = s; }
        it->release();
    }
    if (IOService *s = gBattSvc) {
        OSBoolean *e = OSDynamicCast(OSBoolean, s->getProperty("ExternalConnected"));
        b.ext = e ? (e->isTrue() ? 1 : 0) : -1;
        b.mV = osNum(s->getProperty("Voltage"), -1);
        b.mA = osNum(s->getProperty("InstantAmperage"), 0);
        b.tempC100 = osNum(s->getProperty("Temperature"), -1);
        const int cur = osNum(s->getProperty("CurrentCapacity"), -1), max = osNum(s->getProperty("MaxCapacity"), -1);
        b.socPct = (cur >= 0 && max > 0) ? (cur * 100) / max : -1;
        b.ok = (b.ext >= 0 && b.mV > 0) ? 1 : 0;
    }
    if (!__atomic_load_n(&gSleepQ, __ATOMIC_RELAXED) && gBattSvc) { gBattSvc->release(); gBattSvc = nullptr; }
}

// --- DC PL4 policy (opt-in) ---
// Battery peak-current budget: HP's own DC PL4 (80 W) with the pack at ~9.9 V (3.3 V/cell, near empty under load),
// a VR efficiency of 85 % and ~12 W for the rest of the platform is (80/0.85 + 12) / 9.9 = ~10.7 A. The kext allows
// PL4(V) = (Imax * V - 12 W) * 0.85, i.e. never more battery current than HP's firmware already allows when the pack
// is nearly empty; with a full pack (12.6 V) that is ~102 W, at 11.5 V ~92 W, at <= 10.0 V back to HP's 80 W.
// Hard ceiling 120 W = the lowest PL4 the HP firmware itself programs on AC (0x3C0; the VR is sized for that).
constexpr int kDcPl4HardMax = 120;
constexpr int kDcRestW = 12, kDcEtaPct = 85;
static volatile int gDcPl4Target = -1;  // W; -1 off
static volatile int gDcImaxMa = 10700;  // hphwp_dc_imax=<mA>, 6000..10700 (it can only be lowered)
static volatile int gDcMinSoc = 20, gDcMaxTempC100 = 4500, gDcMinMv = 10500;
static volatile int gDcAllowedW = -1, gDcErr = 0, gDcApplied = 0;
static volatile uint32_t gDcFwRaw = 0, gDcOurRaw = 0;   // firmware's DC value (saved) / the raw value we wrote
static volatile uint64_t gDcWrites = 0, gDcRestores = 0, gDcTicks = 0;
static BattInfo gDcLastBatt = { 0, -1, -1, 0, -1, -1 };
static void bumpGen();
// 1.2.2-hp pebias: AC = EPB ac, no EPP floors; battery = E-core EPP floor + EPB dc; low (<= lowsoc %) = P/E floors + EPB low.
static void peBiasUpdate() {
    if (!gDcLock) return;
    if (!__atomic_load_n(&gPeBias, __ATOMIC_RELAXED)) {   // 1.2.3: off at runtime -> no floors, EPB back to the AC value
        __atomic_store_n(&gPeFloorP, -1, __ATOMIC_RELAXED);
        __atomic_store_n(&gPeFloorE, -1, __ATOMIC_RELAXED);
        const int epb = __atomic_load_n(&gPeEpb, __ATOMIC_RELAXED) >= 0 ? gPeEpbAc : -1;   // never touched EPB: leave it
        if (__atomic_exchange_n(&gPeEpb, epb, __ATOMIC_ACQ_REL) != epb || __atomic_exchange_n(&gPeState, 0, __ATOMIC_ACQ_REL) != 0)
            bumpGen();
        return;
    }
    BattInfo b;
    IOLockLock(gDcLock);
    readBattery(b);
    IOLockUnlock(gDcLock);
    if (!b.ok) return;
    const bool dc = b.ext == 0;
    const bool low = dc && gPeLowSoc > 0 && b.socPct >= 0 && b.socPct <= gPeLowSoc;
    const int st = low ? 2 : (dc ? 1 : 0);
    const int p = low ? gPeEppPLow : -1;
    const int e = low ? gPeEppELow : (dc ? gPeEppEDc : -1);
    const int epb = low ? gPeEpbLow : (dc ? gPeEpbDc : gPeEpbAc);
    __atomic_store_n(&gPeFloorP, p, __ATOMIC_RELAXED);
    __atomic_store_n(&gPeFloorE, e, __ATOMIC_RELAXED);
    if (__atomic_exchange_n(&gPeEpb, epb, __ATOMIC_ACQ_REL) != epb || __atomic_exchange_n(&gPeState, st, __ATOMIC_ACQ_REL) != st)
        bumpGen();   // EPB is re-applied on each core's next stale pass
}
static thread_call_t gDcCall = nullptr;

static int dcAllowedW(const BattInfo &b) {
    const int64_t w = ((static_cast<int64_t>(gDcImaxMa) * b.mV / 1000000LL) - kDcRestW) * kDcEtaPct / 100;
    return static_cast<int>(w);
}
// write PL4 = raw to MSR 0x601 (and to MCHBAR 0x59B0 if it did not follow). 0 = ok.
static int pl4WriteRaw(uint32_t raw) {
    uint32_t lo = 0, hi = 0;
    if (rdmsr_carefully(0x601, &lo, &hi) != 0) return 1;
    if (lo >> 31) return 2;                                   // locked: never write
    const uint32_t nlo = (lo & ~0x1FFFu) | (raw & 0x1FFFu);
    if (nlo != lo && wrmsr_carefully(0x601, nlo, hi) != 0) return 3;
    uint32_t alo = 0, ahi = 0;
    if (rdmsr_carefully(0x601, &alo, &ahi) != 0 || (alo & 0x1FFFu) != (raw & 0x1FFFu)) return 4;
    if (__atomic_load_n(&gMmioState, __ATOMIC_ACQUIRE) == 1) {
        IOLockLock(gMmioLock);
        const uint64_t cur = mmioRead64(kMmioRaplPl4);
        if ((cur & 0x1FFFULL) != (raw & 0x1FFFu) && !((cur >> 31) & 1ULL) && cur != ~0ULL) {
            *reinterpret_cast<volatile uint64_t *>(gMmioVirt + kMmioRaplPl4) = (cur & ~0x1FFFULL) | (raw & 0x1FFFu);
        }
        const uint64_t after = mmioRead64(kMmioRaplPl4);
        IOLockUnlock(gMmioLock);
        if ((after & 0x1FFFULL) != (raw & 0x1FFFu)) return 5;
    }
    return 0;
}
static void dcTickLocked() {
    __atomic_fetch_add(&gDcTicks, 1ULL, __ATOMIC_RELAXED);
    const int target = __atomic_load_n(&gDcPl4Target, __ATOMIC_RELAXED);
    uint32_t lo = 0, hi = 0;
    if (rdmsr_carefully(0x601, &lo, &hi) != 0) { gDcErr = 1; return; }
    if (lo >> 31) { gDcErr = 2; return; }
    const uint32_t unit = static_cast<uint32_t>(readMsrHere(kMsrPkgPowerUnit) & 0xFu);
    if (unit == 0 || unit > 6) { gDcErr = 6; return; }
    const uint32_t cur = lo & 0x1FFFu;
    (void)mmioEnsure();
    BattInfo b; readBattery(b); gDcLastBatt = b;
    // firmware rewrote PL4 since our write (unplug/replug SMI, wake): forget our write
    if (gDcApplied && cur != gDcOurRaw) { gDcApplied = 0; }
    bool guardOk = target > 0 && b.ok && b.ext == 0 && b.mV >= gDcMinMv && b.socPct >= gDcMinSoc &&
                   (b.tempC100 < 0 || b.tempC100 <= gDcMaxTempC100);
    int allowW = -1;
    if (guardOk) {
        allowW = dcAllowedW(b);
        if (allowW > target) allowW = target;
        if (allowW > kDcPl4HardMax) allowW = kDcPl4HardMax;
    }
    gDcAllowedW = allowW;
    const uint32_t fw = gDcApplied ? gDcFwRaw : cur;
    const uint32_t allowRaw = (allowW > 0) ? (static_cast<uint32_t>(allowW) << unit) & 0x1FFFu : 0;
    if (guardOk && allowRaw > fw) {
        if (cur != allowRaw) {                                // raise (or follow the battery-voltage budget down)
            if (!gDcApplied) gDcFwRaw = cur;
            const int rc = pl4WriteRaw(allowRaw);
            gDcErr = rc;
            if (rc == 0) { gDcOurRaw = allowRaw; gDcApplied = 1; __atomic_fetch_add(&gDcWrites, 1ULL, __ATOMIC_RELAXED); }
        }
    } else if (gDcApplied) {                                  // AC, guard tripped, budget <= firmware, or off
        if (b.ext == 1) {                                     // on AC: firmware's SMI owns PL4, leave it alone
            gDcApplied = 0;
        } else {
            const int rc = pl4WriteRaw(gDcFwRaw);
            gDcErr = rc;
            if (rc == 0) { gDcApplied = 0; __atomic_fetch_add(&gDcRestores, 1ULL, __ATOMIC_RELAXED); }
        }
    }
}
static void dcArm(uint32_t sec) {
    if (__atomic_load_n(&gSysAsleep, __ATOMIC_ACQUIRE)) { __atomic_fetch_add(&gSqSkippedArm, 1ULL, __ATOMIC_RELAXED); return; }
    uint64_t deadline = 0;
    clock_interval_to_deadline(sec, 1000000000ULL, &deadline);
    thread_call_enter_delayed(gDcCall, deadline);
}
static void dcEnforce(thread_call_param_t, thread_call_param_t) {
    if (__atomic_load_n(&gSysAsleep, __ATOMIC_ACQUIRE)) return;   // 1.1.9: re-armed on wake
    IOLockLock(gDcLock);
    dcTickLocked();
    const bool keep = __atomic_load_n(&gDcPl4Target, __ATOMIC_RELAXED) > 0 || gDcApplied;
    // 1.1.9: fast (5 s) only while our raised PL4 is applied on battery; else 15 s
    const bool fast = !__atomic_load_n(&gSleepQ, __ATOMIC_RELAXED) || (gDcApplied && gDcLastBatt.ext == 0);
    IOLockUnlock(gDcLock);
    if (keep) dcArm(fast ? 5 : 15);
}
static int sysctlDcPl4Handler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    int val = __atomic_load_n(&gDcPl4Target, __ATOMIC_RELAXED);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    (void)arg1; (void)arg2;
    if (val == 0) val = -1;
    if (val != -1 && (val < 40 || val > kDcPl4HardMax)) return EINVAL;
    if (!gDcLock || !gDcCall) return ENODEV;
    IOLockLock(gDcLock);
    __atomic_store_n(&gDcPl4Target, val, __ATOMIC_RELAXED);
    dcTickLocked();                                           // -1 restores the firmware value at once
    const int rc = gDcErr;
    IOLockUnlock(gDcLock);
    if (val > 0) dcArm(5);
    return (rc == 0) ? 0 : ((rc == 2) ? EPERM : EIO);
}
static int dcStatusLine(char *buf, size_t len) {
    if (!gDcLock) return 0;
    IOLockLock(gDcLock);
    const BattInfo b = gDcLastBatt;
    const int n = snprintf(buf, len,
        "DC_PL4: target=%d allowed=%dW applied=%d fw_raw=0x%x our_raw=0x%x writes=%llu restores=%llu ticks=%llu err=%d "
        "imax=%dmA min_soc=%d%% max_temp=%d.%02dC min_mv=%d batt(ok=%d ext=%d %dmV %dmA T=%d soc=%d%%)\n",
        __atomic_load_n(&gDcPl4Target, __ATOMIC_RELAXED), gDcAllowedW, gDcApplied, gDcFwRaw, gDcOurRaw,
        static_cast<unsigned long long>(gDcWrites), static_cast<unsigned long long>(gDcRestores),
        static_cast<unsigned long long>(gDcTicks), gDcErr, gDcImaxMa, gDcMinSoc, gDcMaxTempC100 / 100,
        gDcMaxTempC100 % 100, gDcMinMv, b.ok, b.ext, b.mV, b.mA, b.tempC100, b.socPct);
    IOLockUnlock(gDcLock);
    if (n < 0) return 0;
    return (n >= static_cast<int>(len)) ? static_cast<int>(len) - 1 : n;
}

// bounded append: never writes past len, off stays <= len - 1
static void ap(char *buf, size_t len, int *off, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static void ap(char *buf, size_t len, int *off, const char *fmt, ...) {
    if (*off < 0 || *off >= static_cast<int>(len) - 1) return;
    va_list va;
    va_start(va, fmt);
    const int n = vsnprintf(buf + *off, len - static_cast<size_t>(*off), fmt, va);
    va_end(va);
    if (n > 0) *off += n;
    if (*off > static_cast<int>(len) - 1) *off = static_cast<int>(len) - 1;
}

// debug.hphwp.edp (read-only, anyone): the registers that can hold the GT back, read on the calling CPU, no cross-call.
static int sysctlEdpHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    (void)arg1; (void)arg2;
    if (req->newptr) return EPERM;
    const size_t kLen = 4096;
    char *buf = static_cast<char *>(IOMalloc(kLen));
    if (!buf) return ENOMEM;
    buf[0] = 0;
    int off = 0;
    char t[160];
    static const uint32_t msrs[] = { 0x601, 0x603, 0x606, 0x615, 0x638, 0x63A, 0x640, 0x642, 0x64F, 0x65C,
                                     0x6B0, 0x6B1, 0x1B0, 0x1B1, 0x19C,
                                     0x1AD, 0x1AE, 0x650, 0x651, 0x620, 0x1A0, 0x1FC, 0x772, 0x774 };   // 1.2.4: turbo tables
    ap(buf, kLen, &off, "MSR:");
    for (uint32_t m : msrs) {
        uint32_t lo = 0, hi = 0;
        if (rdmsr_carefully(m, &lo, &hi) == 0)
            ap(buf, kLen, &off, " %X=0x%llx", m, (static_cast<unsigned long long>(hi) << 32) | lo);
        else
            ap(buf, kLen, &off, " %X=gp", m);
    }
    {
        const uint64_t v601 = readMsrHere(0x601);
        const uint32_t pu = static_cast<uint32_t>(readMsrHere(kMsrPkgPowerUnit) & 0xFu);
        ap(buf, kLen, &off, "\nPL4(601)=%uW lock=%u\n", pu < 16 ? static_cast<unsigned>((v601 & 0x1FFFu) >> pu) : 0u,
           static_cast<unsigned>((v601 >> 31) & 1u));
    }
    if (gEdpLock) {
        IOLockLock(gEdpLock);
        // power from the energy counters since the previous read
        const uint32_t esu = static_cast<uint32_t>((readMsrHere(kMsrPkgPowerUnit) >> 8) & 0x1Fu);
        const uint64_t now = mach_absolute_time();
        uint32_t cur[4];
        for (int i = 0; i < 4; i++) cur[i] = static_cast<uint32_t>(readMsrHere(kEnergyMsrs[i]));
        if (gEnPrevT && now > gEnPrevT + 100000000ULL) {
            const uint64_t dtUs = (now - gEnPrevT) / 1000ULL;
            static const char *nm[4] = { "pkg", "ia", "gt", "psys" };
            ap(buf, kLen, &off, "POWER(over %llums):", static_cast<unsigned long long>(dtUs / 1000ULL));
            for (int i = 0; i < 4; i++) {
                const uint64_t d = static_cast<uint32_t>(cur[i] - gEnPrev[i]);
                const uint64_t uJ = (d * 1000000ULL) >> esu;
                const uint64_t mW = dtUs ? (uJ * 1000ULL) / dtUs : 0;
                ap(buf, kLen, &off, " %s=%llu.%03lluW", nm[i], static_cast<unsigned long long>(mW / 1000ULL),
                   static_cast<unsigned long long>(mW % 1000ULL));
            }
            ap(buf, kLen, &off, "\n");
        } else {
            ap(buf, kLen, &off, "POWER: read again after >=100 ms for watts\n");
        }
        for (int i = 0; i < 4; i++) gEnPrev[i] = cur[i];
        gEnPrevT = now;
        // GT limit reasons (read only)
        if (gtEnsureLocked()) {
            const uint32_t g0 = *reinterpret_cast<volatile uint32_t *>(gGtMap->getVirtualAddress() + 0x1A8);
            gtReasonsText(t, sizeof(t), g0);
            ap(buf, kLen, &off, "GT0_PERF_LIMIT_REASONS(1381A8)=%s", t);
            if (gGtMediaMap) {
                const uint32_t m0 = *reinterpret_cast<volatile uint32_t *>(gGtMediaMap->getVirtualAddress() + 0x030);
                gtReasonsText(t, sizeof(t), m0);
                ap(buf, kLen, &off, " MEDIA(4B8030)=%s", t);
            }
            ap(buf, kLen, &off, "\n");
        } else {
            ap(buf, kLen, &off, "GT: unavailable (state=%d)\n", gGtState);
        }
        IOLockUnlock(gEdpLock);
    }
    // MCHBAR 0x5900-0x59FF (pcode power/limit mirrors; PL4 at 0x59B0, PRIP/SECP turbo policy 0x5920/0x5924)
    if (mmioEnsure()) {
        IOLockLock(gMmioLock);
        ap(buf, kLen, &off, "MCHBAR[%s] 5900..59FC:", gMmioSrc == 2 ? "mchbar" : "dtt");
        for (uint32_t o = 0x5900; o < 0x5A00; o += 4) {
            if ((o & 0x1F) == 0) ap(buf, kLen, &off, "\n %04X:", o);
            ap(buf, kLen, &off, " %08x", mmioRead32(o));
        }
        IOLockUnlock(gMmioLock);
        ap(buf, kLen, &off, "\n");
    }
    if (off < static_cast<int>(kLen) - 1) off += dcStatusLine(buf + off, kLen - static_cast<size_t>(off));
    int err = sysctl_handle_string(oidp, buf, kLen, req);
    IOFree(buf, kLen);
    return err;
}
// ===================================================================================================================
// 1.2.0-hp (core-monitor-perf 2026-12-16): ThrottleStop-style knobs for CoreMonitor's privileged helper. All opt-in,
// root-only sysctls; nothing is written unless one of them is written. No IPI / rendezvous.
//  * debug.hphwp.pl3: MSR 0x615 PL3 (package scope). -1 = untouched (default), 0 = clear the enable bit,
//    N = 40..200 W (enable set; time window/duty bits kept as the firmware left them). Refused if lock bit 31 is set,
//    verified by read-back (EIO if the write did not stick). Re-applied by the 30 s PL tick if firmware rewrote it.
//  * debug.hphwp.pl4: MSR 0x601 PL4 + MCHBAR 0x59B0 on AC only. -1 = untouched (default), N = 40..127 W
//    (127 W = 0x3F8, the highest value the HP firmware itself programs; never raised above that: PL4 is the VR/EDP peak
//    limit). Refused on battery (EBUSY: dc_pl4 with its battery-current budget owns PL4 there). Read-back verified.
//  * debug.hphwp.bdprochot: MSR 0x1FC bit 0 (bi-directional PROCHOT input). 1 = enabled (default, firmware state),
//    0 = ignore external PROCHOT# (EC/VR requests). The CPU's own TjMax thermal control and critical-temperature
//    shutdown are NOT affected. Applied lazily per core inside the next xcpm_set_pstate call on that core (works
//    whether 0x1FC is package or core scoped; no IPI). While disabled a 2 s guard thread_call (a) re-enables it when
//    the package temperature reaches debug.hphwp.bd_templimit (80..100 C, default 95) and (b) re-applies the request
//    when firmware (wake, AC/DC SMI) flipped the bit back. Sleep: guard cancelled on WillSleep; on wake the request is
//    re-applied. Kill switch boot-arg -hphwpnobdp: writes of 0 are refused (EPERM).
//  * status line "TS:" with PL3/PL4/BD PROCHOT/0x1B1/0x19C decoded.
// ===================================================================================================================
static volatile int gPl3 = -1, gPl3Err = 0;
static volatile int gPl4Ac = -1, gPl4Err = 0;
static volatile uint64_t gPl3Reapply = 0, gPl4Reapply = 0;
constexpr int kPl4AcMax = 127;
static volatile int gBdReq = 1;              // requested BD PROCHOT state (1 = enabled = firmware default)
static volatile int gBdTempLimit = 95;
static volatile int gBdKill = 0;             // -hphwpnobdp
static volatile uint32_t gBdGen = 0;         // bumped on every request change / re-check; 0 = never requested
static volatile uint32_t gBdSeen[kMaxCpus] = {};
static volatile uint32_t gBdCore[kMaxCpus] = {};   // low 32 bits of 0x1FC after the last apply on that core (+1<<31 = valid)
static volatile uint64_t gBdWrites = 0, gBdWriteErr = 0, gBdTrips = 0, gBdReapply = 0, gBdTicks = 0;
static volatile int gBdLastTripC = 0;
static thread_call_t gBdCall = nullptr;

static int pkgTempC() {   // package temperature from 0x1B1 readout and 0x1A2 TjMax; -1 if unknown
    const uint64_t th = readMsrHere(0x1B1), tg = readMsrHere(0x1A2);
    const int tj = static_cast<int>((tg >> 16) & 0xFFu);
    if (tj < 50) return -1;   // a failed read (0) gives temp = TjMax -> guard trips (safe direction)
    return tj - static_cast<int>((th >> 16) & 0x7Fu);
}

// called at the top of every hooked xcpm_set_pstate: one atomic load unless a BD request is pending for this core
static void bdMaybeApplyHere() {
    const uint32_t g = __atomic_load_n(&gBdGen, __ATOMIC_ACQUIRE);
    if (g == 0) return;
    const int cpu = cpu_number();
    if (cpu < 0 || cpu >= kMaxCpus || __atomic_load_n(&gBdSeen[cpu], __ATOMIC_RELAXED) == g) return;
    __atomic_store_n(&gBdSeen[cpu], g, __ATOMIC_RELAXED);
    uint32_t lo = 0, hi = 0;
    if (rdmsr_carefully(0x1FC, &lo, &hi) != 0) { __atomic_fetch_add(&gBdWriteErr, 1ULL, __ATOMIC_RELAXED); return; }
    const uint32_t want = __atomic_load_n(&gBdReq, __ATOMIC_ACQUIRE) ? 1u : 0u;
    if ((lo & 1u) != want) {
        const uint32_t nlo = (lo & ~1u) | want;
        if (wrmsr_carefully(0x1FC, nlo, hi) != 0 || rdmsr_carefully(0x1FC, &lo, &hi) != 0 || (lo & 1u) != want) {
            __atomic_fetch_add(&gBdWriteErr, 1ULL, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&gBdWrites, 1ULL, __ATOMIC_RELAXED);
        }
    }
    __atomic_store_n(&gBdCore[cpu], (lo & 0x7FFFFFFFu) | 0x80000000u, __ATOMIC_RELAXED);
}
static inline void bdBump() {
    uint32_t n = __atomic_add_fetch(&gBdGen, 1u, __ATOMIC_ACQ_REL);
    if (n == 0) __atomic_store_n(&gBdGen, 1u, __ATOMIC_RELEASE);
}
static void bdArm(uint32_t sec) {
    if (!gBdCall) return;
    if (__atomic_load_n(&gSysAsleep, __ATOMIC_ACQUIRE)) return;
    uint64_t deadline = 0;
    clock_interval_to_deadline(sec, 1000000000ULL, &deadline);
    thread_call_enter_delayed(gBdCall, deadline);
}
static void bdGuard(thread_call_param_t, thread_call_param_t) {
    if (__atomic_load_n(&gSysAsleep, __ATOMIC_ACQUIRE)) return;
    if (__atomic_load_n(&gBdReq, __ATOMIC_ACQUIRE)) return;            // enabled: guard not needed
    __atomic_fetch_add(&gBdTicks, 1ULL, __ATOMIC_RELAXED);
    const int t = pkgTempC();
    if (t >= __atomic_load_n(&gBdTempLimit, __ATOMIC_RELAXED)) {
        __atomic_store_n(&gBdReq, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&gBdLastTripC, t, __ATOMIC_RELAXED);
        __atomic_fetch_add(&gBdTrips, 1ULL, __ATOMIC_RELAXED);
        bdBump();
        SYSLOG("arlhwp", "1.2.0-hp BD PROCHOT re-enabled: package %d C >= limit %d C", t, gBdTempLimit);
        return;
    }
    // firmware (wake / AC-DC SMI) may have set the bit again: re-check on every core
    if ((readMsrHere(0x1FC) & 1ULL) != 0) { __atomic_fetch_add(&gBdReapply, 1ULL, __ATOMIC_RELAXED); bdBump(); }
    bdArm(2);
}
static int sysctlBdHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    int val = __atomic_load_n(&gBdReq, __ATOMIC_RELAXED);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    (void)arg1; (void)arg2;
    if (val != 0 && val != 1) return EINVAL;
    if (val == 0) {
        if (gBdKill) return EPERM;
        if (!gBdCall) return ENODEV;
        uint32_t lo = 0, hi = 0;
        if (rdmsr_carefully(0x1FC, &lo, &hi) != 0) return EIO;
        const int t = pkgTempC();
        if (t < 0 || t >= __atomic_load_n(&gBdTempLimit, __ATOMIC_RELAXED) - 5) return EBUSY;   // too hot / unknown
    }
    __atomic_store_n(&gBdReq, val, __ATOMIC_RELEASE);
    bdBump();
    if (val == 0) bdArm(2);
    return 0;
}
static int sysctlBdLimitHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    int val = __atomic_load_n(&gBdTempLimit, __ATOMIC_RELAXED);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    (void)arg1; (void)arg2;
    if (val < 80 || val > 100) return EINVAL;
    __atomic_store_n(&gBdTempLimit, val, __ATOMIC_RELAXED);
    return 0;
}

// PL3 (0x615): bits 14:0 power, 15 enable, 23:17 window, 30:24 duty, 31 lock
static int pl3Apply(int val) {
    uint32_t lo = 0, hi = 0, ulo = 0, uhi = 0;
    if (rdmsr_carefully(0x615, &lo, &hi) != 0 || rdmsr_carefully(kMsrPkgPowerUnit, &ulo, &uhi) != 0) return 1;
    if (lo >> 31) return 2;
    const uint32_t unit = ulo & 0xFu;
    uint32_t nlo;
    if (val == 0) nlo = lo & ~0x8000u;
    else nlo = (lo & ~0xFFFFu) | ((static_cast<uint32_t>(val) << unit) & 0x7FFFu) | 0x8000u;
    if (nlo == lo) return 0;
    if (wrmsr_carefully(0x615, nlo, hi) != 0) return 3;
    uint32_t alo = 0, ahi = 0;
    if (rdmsr_carefully(0x615, &alo, &ahi) != 0 || (alo & 0xFFFFu) != (nlo & 0xFFFFu)) return 4;
    return 0;
}
static int sysctlPl3Handler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    int val = __atomic_load_n(&gPl3, __ATOMIC_RELAXED);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    (void)arg1; (void)arg2;
    if (val == -1) { __atomic_store_n(&gPl3, -1, __ATOMIC_RELAXED); return 0; }
    if (val != 0 && (val < 40 || val > 200)) return EINVAL;
    const int rc = pl3Apply(val);
    __atomic_store_n(&gPl3Err, rc, __ATOMIC_RELAXED);
    if (rc == 0) { __atomic_store_n(&gPl3, val, __ATOMIC_RELAXED); return 0; }
    return rc == 2 ? EPERM : EIO;
}

// PL4 on AC (see header). Caller holds gDcLock (order gDcLock -> gMmioLock, same as dcTickLocked).
static int pl4AcApplyLocked(int val, bool *onBattery) {
    BattInfo b; readBattery(b);
    *onBattery = (b.ok && b.ext == 0);
    if (*onBattery) return 7;
    const uint32_t unit = static_cast<uint32_t>(readMsrHere(kMsrPkgPowerUnit) & 0xFu);
    if (unit == 0 || unit > 6) return 6;
    const uint32_t raw = (static_cast<uint32_t>(val) << unit) & 0x1FFFu;
    if ((readMsrHere(0x601) & 0x1FFFu) == raw) return 0;
    (void)mmioEnsure();
    return pl4WriteRaw(raw);
}
static int sysctlPl4Handler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    int val = __atomic_load_n(&gPl4Ac, __ATOMIC_RELAXED);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    (void)arg1; (void)arg2;
    if (val == -1) { __atomic_store_n(&gPl4Ac, -1, __ATOMIC_RELAXED); return 0; }
    if (val < 40 || val > kPl4AcMax) return EINVAL;
    if (!gDcLock) return ENODEV;
    bool batt = false;
    IOLockLock(gDcLock);
    const int rc = pl4AcApplyLocked(val, &batt);
    IOLockUnlock(gDcLock);
    __atomic_store_n(&gPl4Err, rc, __ATOMIC_RELAXED);
    if (rc == 7) return EBUSY;
    if (rc == 0) { __atomic_store_n(&gPl4Ac, val, __ATOMIC_RELAXED); return 0; }
    return rc == 2 ? EPERM : EIO;
}

// from plEnforce (30 s, thread context): re-apply PL3 / AC PL4 targets if firmware rewrote them
static void tsPlTick() {
    const int p3 = __atomic_load_n(&gPl3, __ATOMIC_RELAXED);
    if (p3 >= 0 && __atomic_load_n(&gPl3Err, __ATOMIC_RELAXED) != 2) {
        uint32_t lo = 0, hi = 0;
        if (rdmsr_carefully(0x615, &lo, &hi) == 0) {
            const uint32_t unit = static_cast<uint32_t>(readMsrHere(kMsrPkgPowerUnit) & 0xFu);
            const bool ok = (p3 == 0) ? !(lo & 0x8000u)
                                      : ((lo & 0xFFFFu) == (((static_cast<uint32_t>(p3) << unit) & 0x7FFFu) | 0x8000u));
            if (!ok) {
                const int rc = pl3Apply(p3);
                __atomic_store_n(&gPl3Err, rc, __ATOMIC_RELAXED);
                if (rc == 0) __atomic_fetch_add(&gPl3Reapply, 1ULL, __ATOMIC_RELAXED);
            }
        }
    }
    const int p4 = __atomic_load_n(&gPl4Ac, __ATOMIC_RELAXED);
    if (p4 > 0 && gDcLock && __atomic_load_n(&gPl4Err, __ATOMIC_RELAXED) != 2) {
        bool batt = false;
        const uint64_t before = readMsrHere(0x601) & 0x1FFFu;
        IOLockLock(gDcLock);
        const int rc = pl4AcApplyLocked(p4, &batt);
        IOLockUnlock(gDcLock);
        if (rc != 7) {
            __atomic_store_n(&gPl4Err, rc, __ATOMIC_RELAXED);
            if (rc == 0 && (readMsrHere(0x601) & 0x1FFFu) != before) __atomic_fetch_add(&gPl4Reapply, 1ULL, __ATOMIC_RELAXED);
        }
    }
}

static void tsWake() {   // from the sleep notifier on wake (non-blocking)
    if (__atomic_load_n(&gBdGen, __ATOMIC_ACQUIRE) == 0) return;
    bdBump();                                            // every core re-applies the request at its next p-state call
    if (!__atomic_load_n(&gBdReq, __ATOMIC_ACQUIRE)) bdArm(2);
}
static void tsSleep() {
    if (gBdCall) thread_call_cancel(gBdCall);
}
static void tsStart() {
    if (checkKernelArgument("-hphwpnobdp")) gBdKill = 1;
    gBdCall = thread_call_allocate(bdGuard, nullptr);
}

static int tsStatusLine(char *buf, size_t len) {
    const uint64_t p615 = readMsrHere(0x615), p601 = readMsrHere(0x601), punit = readMsrHere(kMsrPkgPowerUnit);
    const uint64_t p1fc = readMsrHere(0x1FC), th = readMsrHere(0x1B1), cth = readMsrHere(0x19C), lim = readMsrHere(0x64F);
    const uint32_t u = static_cast<uint32_t>(punit & 0xFu);
    auto w = [u](uint64_t raw) -> unsigned { return u < 16 ? static_cast<unsigned>((raw & 0x7FFFu) >> u) : 0u; };
    uint32_t mask = 0, known = 0;
    for (int i = 0; i < kMaxCpus && i < 32; i++) {
        const uint32_t c = __atomic_load_n(&gBdCore[i], __ATOMIC_RELAXED);
        if (c & 0x80000000u) { known |= (1u << i); if (c & 1u) mask |= (1u << i); }
    }
    uint64_t mmioPl4 = ~0ULL;
    if (__atomic_load_n(&gMmioState, __ATOMIC_ACQUIRE) == 1 && gMmioLock) {
        IOLockLock(gMmioLock); mmioPl4 = mmioRead64(kMmioRaplPl4); IOLockUnlock(gMmioLock);
    }
    return snprintf(buf, len,
        "TS: v=120 PL3(615)=0x%llx(%uW en=%u lock=%u) pl3=%d pl3_err=%d pl3_reapply=%llu | PL4(601)=%uW lock=%u mmio59B0=%uW pl4_ac=%d pl4_err=%d pl4_reapply=%llu max=%dW | "
        "BDPROCHOT(1FC bit0)=%u here req=%d kill=%d templimit=%d tripped=%llu last_trip=%dC writes=%llu err=%llu reapply=%llu ticks=%llu core_known=0x%x core_bd=0x%x | "
        "PKG_THERM(1B1)=0x%llx[%s%s%s%s%s pkg=%dC] CORE_THERM(19C)=0x%llx[%s%s%s%s] PERF_LIMIT(64F)=0x%llx\n",
        static_cast<unsigned long long>(p615), w(p615), static_cast<unsigned>((p615 >> 15) & 1u), static_cast<unsigned>((p615 >> 31) & 1u),
        __atomic_load_n(&gPl3, __ATOMIC_RELAXED), __atomic_load_n(&gPl3Err, __ATOMIC_RELAXED),
        static_cast<unsigned long long>(__atomic_load_n(&gPl3Reapply, __ATOMIC_RELAXED)),
        u < 16 ? static_cast<unsigned>((p601 & 0x1FFFu) >> u) : 0u, static_cast<unsigned>((p601 >> 31) & 1u),
        (mmioPl4 == ~0ULL || u >= 16) ? 0u : static_cast<unsigned>((mmioPl4 & 0x1FFFu) >> u),
        __atomic_load_n(&gPl4Ac, __ATOMIC_RELAXED), __atomic_load_n(&gPl4Err, __ATOMIC_RELAXED),
        static_cast<unsigned long long>(__atomic_load_n(&gPl4Reapply, __ATOMIC_RELAXED)), kPl4AcMax,
        static_cast<unsigned>(p1fc & 1u), __atomic_load_n(&gBdReq, __ATOMIC_RELAXED), gBdKill,
        __atomic_load_n(&gBdTempLimit, __ATOMIC_RELAXED),
        static_cast<unsigned long long>(__atomic_load_n(&gBdTrips, __ATOMIC_RELAXED)), __atomic_load_n(&gBdLastTripC, __ATOMIC_RELAXED),
        static_cast<unsigned long long>(__atomic_load_n(&gBdWrites, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gBdWriteErr, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gBdReapply, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gBdTicks, __ATOMIC_RELAXED)), known, mask,
        static_cast<unsigned long long>(th),
        (th & 1) ? " THERMAL" : "", (th & 4) ? " PROCHOT" : "", (th & 0x400) ? " PL" : "",
        (th & 0x8) ? " prochot_log" : "", (th & 0x800) ? " pl_log" : "", pkgTempC(),
        static_cast<unsigned long long>(cth),
        (cth & 1) ? " THERMAL" : "", (cth & 4) ? " PROCHOT" : "", (cth & 0x8) ? " prochot_log" : "", (cth & 0x2) ? " therm_log" : "",
        static_cast<unsigned long long>(lim));
}

// ===================================================================================================================
// 1.2.1-hp (ac-unplug 2026-12-17): fast DC limits. Before, after an unplug the battery PL4 (dc_pl4) waited for the
// next DC tick (15 s while on AC, 5 s only once applied) and a firmware-lowered MMIO PL1/PL2 for the next 30 s PL tick,
// while the SMI 0xB3 had already set PL4 = 80 W. Now the ACPI AC notify (acNotify below) starts a burst: the same
// dcTickLocked() plus the PL1/PL2 re-apply at +0, 100 ms steps to 1 s, 250 ms steps to 2 s, then 2.5 and 3 s. The SMI
// runs at an unknown point right after the notify, and ExternalConnected turns 0 only at the next AppleSmartBattery
// poll (~750 ms here), so the repeats catch both. All dc_pl4 guards are unchanged (battery + SoC + temperature +
// voltage + current budget + 120 W ceiling + lock bit; nothing is written while ExternalConnected still says AC), and
// every write is raise-only toward the target. After the burst the normal DC tick is re-armed (5 s if applied on
// battery, else 15 s). Kill switch: boot-arg hphwp_dcfast=0 (1.2.0 timing).
// ===================================================================================================================
static volatile int gDcFast = 1;
static thread_call_t gDcFastCall = nullptr;
static volatile uint64_t gDcFastT0 = 0, gDcFastKicks = 0, gDcFastTicks = 0;
static volatile int gDcFastN = 0, gDcFastExt0Ms = -1, gDcFastOkMs = -1;
static const uint16_t kDcFastMs[] = { 0, 100, 200, 300, 400, 500, 600, 700, 800, 900, 1000,
                                      1250, 1500, 1750, 2000, 2500, 3000 };
constexpr int kDcFastSteps = static_cast<int>(sizeof(kDcFastMs) / sizeof(kDcFastMs[0]));
static void dcFastTick(thread_call_param_t, thread_call_param_t) {
    if (__atomic_load_n(&gSysAsleep, __ATOMIC_ACQUIRE)) return;   // the wake path re-arms the normal ticks
    __atomic_fetch_add(&gDcFastTicks, 1ULL, __ATOMIC_RELAXED);
    peBiasUpdate();   // 1.2.2-hp
    const uint64_t t0 = __atomic_load_n(&gDcFastT0, __ATOMIC_ACQUIRE);
    const uint64_t now = mach_absolute_time();
    const int ms = static_cast<int>(now > t0 ? (now - t0) / 1000000ULL : 0ULL);
    bool keep = false, fast = false;
    if (gDcLock && gDcCall) {
        IOLockLock(gDcLock);
        if (__atomic_load_n(&gDcPl4Target, __ATOMIC_RELAXED) > 0 || gDcApplied) {
            dcTickLocked();
            if (gDcLastBatt.ext == 0 && gDcFastExt0Ms < 0) gDcFastExt0Ms = ms;
            if (gDcApplied && gDcLastBatt.ext == 0 && gDcFastOkMs < 0) gDcFastOkMs = ms;
        }
        keep = __atomic_load_n(&gDcPl4Target, __ATOMIC_RELAXED) > 0 || gDcApplied;
        fast = gDcApplied && gDcLastBatt.ext == 0;
        IOLockUnlock(gDcLock);
    }
    msrPlReapplyHere();
    mmioPlReapplyNow();
    const int n = __atomic_add_fetch(&gDcFastN, 1, __ATOMIC_ACQ_REL);
    if (n < kDcFastSteps) {
        thread_call_enter_delayed(gDcFastCall, t0 + static_cast<uint64_t>(kDcFastMs[n]) * 1000000ULL);
    } else if (keep) {
        dcArm(fast ? 5 : 15);   // back to the normal DC tick
    }
}
static void dcFastKick() {   // from acNotify: non-blocking
    if (!__atomic_load_n(&gDcFast, __ATOMIC_RELAXED) || !gDcFastCall) return;
    const uint64_t now = mach_absolute_time();
    __atomic_store_n(&gDcFastT0, now, __ATOMIC_RELEASE);
    __atomic_store_n(&gDcFastN, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&gDcFastExt0Ms, -1, __ATOMIC_RELAXED);
    __atomic_store_n(&gDcFastOkMs, -1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&gDcFastKicks, 1ULL, __ATOMIC_RELAXED);
    thread_call_enter_delayed(gDcFastCall, now);   // restarts a burst that is still running
}
static int dcFastLine(char *buf, size_t len) {
    const int n = snprintf(buf, len, "DCFAST: on=%d kicks=%llu ticks=%llu last: ext0_at=%dms pl4_ok_at=%dms (ms after the AC notify, -1 = not seen)\n",
        __atomic_load_n(&gDcFast, __ATOMIC_RELAXED),
        static_cast<unsigned long long>(__atomic_load_n(&gDcFastKicks, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gDcFastTicks, __ATOMIC_RELAXED)),
        __atomic_load_n(&gDcFastExt0Ms, __ATOMIC_RELAXED), __atomic_load_n(&gDcFastOkMs, __ATOMIC_RELAXED));
    if (n < 0) return 0;
    return (n >= static_cast<int>(len)) ? static_cast<int>(len) - 1 : n;
}

// ===================================================================================================================
// 1.2.1-hp (ac-unplug 2026-12-17): AC/DC event recorder, read-only text in debug.hphwp.unplug.
// Hook: general interest on the ACPI AC device (IOACPIPlatformDevice "ACPI0003" = \_SB.AC), the notification
// SMCBatteryManager itself uses. EC _Q06 runs Notify(AC, 0x80) and then UDTS -> TM06 -> PT04 -> SW-SMI 0xB3 (battery
// PL4 80 W), so this is the earliest OS-visible point of a plug or unplug. AppleSmartBattery ExternalConnected
// follows only after its next poll (~750 ms later on 12-17). The handler only stamps the time and schedules a
// thread_call. Direction (AC->DC or DC->AC) comes from ExternalConnected at the start and the end of the window.
// Recorder: one sample at the notify, then every 50 ms for 3 s (61 samples): 0x1B1, 0x19C, 0x64F, 0x1FC, 0x601
// (PL4), MCHBAR 0x59A0 (PL1/PL2) / 0x59B0 (PL4), GT0_PERF_LIMIT_REASONS. Calling-CPU reads only; no IPI, no
// rendezvous. 0x19C and 0x1FC are those of the CPU the sample ran on (cpu column).
// hphwp_unplug=2 (default): the PROCHOT# log bit (bit 3, R/WC0 in the Intel SDM) of 0x1B1 and of the sampling CPU's
// 0x19C is cleared after every sample that shows it, so a sample's log bit means "PROCHOT# was asserted since the
// previous sample". The write is the one Linux therm_throt.c clear_therm_status_log() does: current value & log-bit
// mask, minus bit 3 (writes 1 only to log bits that are already 1, i.e. no change to them). The first faulting
// access (#GP caught by rdmsr/wrmsr_carefully) stops all clearing for the boot. The log bits are also cleared when the notifier is registered, at the end of
// each window and by `sudo sysctl debug.hphwp.unplug_arm=1`, so the first sample tells whether PROCHOT# was asserted
// between that arm and the notify (that is, before the OS saw the event). 0x64F and the GT register are never written.
// hphwp_unplug=1: record without any MSR write. hphwp_unplug=0: no notifier, nothing read or written.
// ===================================================================================================================
struct UpSample {
    uint32_t tUs;          // since the notify
    uint32_t th, cth, lim; // low 32 bits of 0x1B1, 0x19C, 0x64F
    uint32_t gt;           // GT0_PERF_LIMIT_REASONS (0xFFFFFFFF = not read)
    uint32_t m59a0lo, m59a0hi;   // MCHBAR 0x59A0 halves (PL1 / PL2), 0xFFFFFFFF = not mapped
    uint16_t pl4, m59b0;   // raw PL4 fields of 0x601 and MCHBAR 0x59B0 (0xFFFF = not mapped)
    uint8_t cpu, bd, clr;  // CPU, 0x1FC bit 0, log bits cleared after this sample (1 = 1B1, 2 = 19C)
};
constexpr int kUpMax = 61;
constexpr uint64_t kUpStepNs = 50000000ULL;   // 50 ms
static UpSample gUp[kUpMax];
static volatile int gUpN = 0;
static volatile int gUpMode = 2;              // hphwp_unplug: 0 off, 1 record, 2 record + clear PROCHOT log bits
static volatile int gUpActive = 0, gUpFresh = 0;
static volatile uint64_t gUpT0 = 0, gUpLastT0 = 0, gUpArmT = 0, gUpArmAgeMs = 0;
static volatile uint64_t gUpEvents = 0, gUpIgnored = 0, gUpClears = 0, gUpClearErr = 0, gUpWindows = 0;
static volatile int gUpExtStart = -1, gUpExtEnd = -1;
static IOLock *gUpLock = nullptr;
static thread_call_t gUpCall = nullptr;
static IONotifier *gAcNotifier = nullptr;
static volatile int gAcState = 0;             // 0 not tried, 1 registered, -1 AC device not found yet, -2 failed, -3 off
static volatile int gAcTries = 0;

static int battExt() {   // ExternalConnected from the cached AppleSmartBattery (-1 unknown)
    if (!gDcLock) return -1;
    BattInfo b;
    IOLockLock(gDcLock);
    readBattery(b);
    IOLockUnlock(gDcLock);
    return b.ext;
}
// Clear the PROCHOT# log bit (3) of 0x1B1 (package) and of this CPU's 0x19C, as Linux clear_therm_status_log().
// Returns the mask of registers cleared (1 = 1B1, 2 = 19C). Thread/sysctl context only.
static uint8_t upClearLogsHere(uint32_t th, uint32_t cth) {
    if (__atomic_load_n(&gUpMode, __ATOMIC_RELAXED) != 2 || __atomic_load_n(&gUpClearErr, __ATOMIC_RELAXED)) return 0;
    uint8_t done = 0;
    static const struct { uint32_t msr, mask; uint8_t bit; } regs[2] = {
        { 0x1B1, 0x0AAAu, 1 },    // THERM_STATUS_CLEAR_PKG_MASK
        { 0x19C, 0xAAAAu, 2 },    // THERM_STATUS_CLEAR_CORE_MASK
    };
    for (int i = 0; i < 2; i++) {
        if (!(((i == 0) ? th : cth) & 0x8u)) continue;
        uint32_t lo = 0, hi = 0;
        // Only a faulting access counts as an error: a log bit set again at once by a PROCHOT# that is still asserted
        // is expected (and shows up in the next sample).
        if (rdmsr_carefully(regs[i].msr, &lo, &hi) != 0 ||
            wrmsr_carefully(regs[i].msr, (lo & regs[i].mask) & ~0x8u, 0) != 0) {
            __atomic_fetch_add(&gUpClearErr, 1ULL, __ATOMIC_RELAXED);
            SYSLOG("arlhwp", "1.2.1-hp PROCHOT log clear of MSR 0x%x failed (0x%x), log clearing off", regs[i].msr, lo);
            break;
        }
        done |= regs[i].bit;
        __atomic_fetch_add(&gUpClears, 1ULL, __ATOMIC_RELAXED);
    }
    return done;
}
static void upArmHere() {   // clear both log bits now and remember when (mode 2 only: else "armed" means nothing)
    if (__atomic_load_n(&gUpMode, __ATOMIC_RELAXED) != 2) return;
    (void)upClearLogsHere(static_cast<uint32_t>(readMsrHere(0x1B1)), static_cast<uint32_t>(readMsrHere(0x19C)));
    if (!__atomic_load_n(&gUpClearErr, __ATOMIC_RELAXED)) __atomic_store_n(&gUpArmT, mach_absolute_time(), __ATOMIC_RELEASE);
}
static void upSampleOnce(UpSample &s, uint64_t now, uint64_t t0) {
    s.tUs = static_cast<uint32_t>((now > t0 ? now - t0 : 0) / 1000ULL);
    const int cpu = cpu_number();
    s.cpu = static_cast<uint8_t>(cpu < 0 ? 0xFF : cpu);
    s.th = static_cast<uint32_t>(readMsrHere(0x1B1));
    s.cth = static_cast<uint32_t>(readMsrHere(0x19C));
    s.lim = static_cast<uint32_t>(readMsrHere(0x64F));
    s.bd = static_cast<uint8_t>(readMsrHere(0x1FC) & 1u);
    s.pl4 = static_cast<uint16_t>(readMsrHere(0x601) & 0x1FFFu);
    s.m59a0lo = s.m59a0hi = 0xFFFFFFFFu; s.m59b0 = 0xFFFF; s.gt = 0xFFFFFFFFu;
    if (__atomic_load_n(&gMmioState, __ATOMIC_ACQUIRE) == 1 || mmioEnsure()) {
        IOLockLock(gMmioLock);
        const uint64_t a0 = mmioRead64(kMmioRaplLimit), b0 = mmioRead64(kMmioRaplPl4);
        IOLockUnlock(gMmioLock);
        s.m59a0lo = static_cast<uint32_t>(a0); s.m59a0hi = static_cast<uint32_t>(a0 >> 32);
        s.m59b0 = static_cast<uint16_t>(b0 & 0x1FFFu);
    }
    if (gEdpLock) {
        IOLockLock(gEdpLock);
        if (gtEnsureLocked()) s.gt = *reinterpret_cast<volatile uint32_t *>(gGtMap->getVirtualAddress() + 0x1A8);
        IOLockUnlock(gEdpLock);
    }
    s.clr = upClearLogsHere(s.th, s.cth);
}
static void upTick(thread_call_param_t, thread_call_param_t) {
    if (__atomic_load_n(&gSysAsleep, __ATOMIC_ACQUIRE)) { __atomic_store_n(&gUpActive, 0, __ATOMIC_RELEASE); return; }
    const uint64_t t0 = __atomic_load_n(&gUpT0, __ATOMIC_ACQUIRE);
    if (__atomic_exchange_n(&gUpFresh, 0, __ATOMIC_ACQ_REL)) {
        const uint64_t arm = __atomic_load_n(&gUpArmT, __ATOMIC_ACQUIRE);
        IOLockLock(gUpLock);
        gUpN = 0;
        gUpLastT0 = t0;
        gUpArmAgeMs = (arm && t0 > arm) ? (t0 - arm) / 1000000ULL : 0;
        gUpExtEnd = -1;
        IOLockUnlock(gUpLock);
    }
    UpSample s;
    upSampleOnce(s, mach_absolute_time(), t0);   // sample 0 first: ExternalConnected lookup would delay it
    IOLockLock(gUpLock);
    int n = gUpN;
    if (n < kUpMax) { gUp[n] = s; gUpN = ++n; }
    IOLockUnlock(gUpLock);
    if (n == 1) { const int e = battExt(); IOLockLock(gUpLock); gUpExtStart = e; IOLockUnlock(gUpLock); }
    if (n < kUpMax) {
        thread_call_enter_delayed(gUpCall, t0 + static_cast<uint64_t>(n) * kUpStepNs);
        return;
    }
    const int e = battExt();
    IOLockLock(gUpLock); gUpExtEnd = e; IOLockUnlock(gUpLock);
    upArmHere();   // clean log bits for the next event
    __atomic_fetch_add(&gUpWindows, 1ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&gUpActive, 0, __ATOMIC_RELEASE);
}
// ACPI AC device notification (Notify(AC, 0x80) from EC _Q06). Non-blocking: stamp + schedule only.
static IOReturn acNotify(void *, void *, UInt32 type, IOService *, void *, vm_size_t) {
    if (type != kIOACPIMessageDeviceNotification) return kIOReturnSuccess;
    __atomic_fetch_add(&gUpEvents, 1ULL, __ATOMIC_RELAXED);
    if (__atomic_load_n(&gSysAsleep, __ATOMIC_ACQUIRE)) return kIOReturnSuccess;
    const uint64_t now = mach_absolute_time();
    if (gUpCall && __atomic_load_n(&gUpMode, __ATOMIC_RELAXED) > 0) {
        if (!__atomic_exchange_n(&gUpActive, 1, __ATOMIC_ACQ_REL)) {
            __atomic_store_n(&gUpT0, now, __ATOMIC_RELEASE);
            __atomic_store_n(&gUpFresh, 1, __ATOMIC_RELEASE);
            thread_call_enter_delayed(gUpCall, now);
        } else {
            __atomic_fetch_add(&gUpIgnored, 1ULL, __ATOMIC_RELAXED);   // window already running (replug bounce)
        }
    }
    dcFastKick();
    return kIOReturnSuccess;
}
static void acRegisterOnce() {
    const int st = __atomic_load_n(&gAcState, __ATOMIC_ACQUIRE);
    if (st != 0 && st != -1) return;
    if (__atomic_load_n(&gUpMode, __ATOMIC_RELAXED) == 0 && !(__atomic_load_n(&gDcFast, __ATOMIC_RELAXED) && gDcFastCall)) {
        __atomic_store_n(&gAcState, -3, __ATOMIC_RELEASE); return;
    }
    if (++gAcTries > 20) { __atomic_store_n(&gAcState, -2, __ATOMIC_RELEASE); return; }   // ~10 min of 30 s ticks
    IOService *ac = nullptr;
    OSDictionary *m = IOService::nameMatching("ACPI0003");
    OSIterator *it = m ? IOService::getMatchingServices(m) : nullptr;
    if (m) m->release();
    if (it) {
        if (IOService *s = OSDynamicCast(IOService, it->getNextObject())) { s->retain(); ac = s; }
        it->release();
    }
    if (!ac) { __atomic_store_n(&gAcState, -1, __ATOMIC_RELEASE); return; }
    gAcNotifier = ac->registerInterest(gIOGeneralInterest, acNotify, nullptr, nullptr);
    ac->release();   // the notifier holds its own reference
    __atomic_store_n(&gAcState, gAcNotifier ? 1 : -2, __ATOMIC_RELEASE);
    if (gAcNotifier) upArmHere();
    SYSLOG("arlhwp", "1.2.1-hp ACPI AC notifier %s (unplug recorder mode %d, dcfast %d)", gAcNotifier ? "registered" : "FAILED",
           gUpMode, gDcFast);
}
static void upSleep() {
    if (gUpCall && thread_call_cancel(gUpCall)) __atomic_store_n(&gUpActive, 0, __ATOMIC_RELEASE);
    if (gDcFastCall) thread_call_cancel(gDcFastCall);
}
static void upStart() {
    int v = -1;
    if (PE_parse_boot_argn("hphwp_unplug", &v, sizeof(v)) && v >= 0 && v <= 2) gUpMode = v;
    if (gUpMode == 0) return;
    gUpLock = IOLockAlloc();
    if (gUpLock) gUpCall = thread_call_allocate(upTick, nullptr);
    if (!gUpCall) gUpMode = 0;
}
static int sysctlUnplugArmHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    (void)arg1; (void)arg2;
    const uint64_t arm = __atomic_load_n(&gUpArmT, __ATOMIC_ACQUIRE), now = mach_absolute_time();
    int val = (arm && now > arm) ? static_cast<int>(((now - arm) / 1000000ULL) > 0x7FFFFFFFULL ? 0x7FFFFFFF : (now - arm) / 1000000ULL) : -1;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val != 1) return EINVAL;
    if (__atomic_load_n(&gUpMode, __ATOMIC_RELAXED) != 2) return EPERM;
    if (__atomic_load_n(&gUpClearErr, __ATOMIC_RELAXED)) return EIO;
    upArmHere();
    return 0;
}
static void upFlags(char *f, uint32_t th, uint32_t cth, uint32_t lim) {   // f: 8 chars + NUL
    f[0] = (th & 4) ? 'P' : '-';  f[1] = (th & 8) ? 'L' : '-';    // 1B1 PROCHOT# live / log
    f[2] = (cth & 4) ? 'p' : '-'; f[3] = (cth & 8) ? 'l' : '-';   // 19C PROCHOT# live / log (sampling CPU)
    f[4] = (lim & 1) ? 'H' : '-';                                  // 64F prochot now
    f[5] = (lim & 0x100) ? 'E' : '-';                              // 64F other/EDP (PL4/PSys/Icc) now
    f[6] = ((th | cth) & 1) ? 'T' : '-';                           // thermal (TjMax) now
    f[7] = 0;
}
static int unplugSummaryLine(char *buf, size_t len) {   // one line for debug.hphwp.status
    const uint64_t t0 = __atomic_load_n(&gUpLastT0, __ATOMIC_ACQUIRE), now = mach_absolute_time();
    int n = snprintf(buf, len,
        "UNPLUG: mode=%d notifier=%d events=%llu windows=%llu ignored=%llu last_age=%llus ext=%d->%d clears=%llu clear_err=%llu "
        "(details: sysctl debug.hphwp.unplug)\n",
        gUpMode, __atomic_load_n(&gAcState, __ATOMIC_RELAXED),
        static_cast<unsigned long long>(__atomic_load_n(&gUpEvents, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gUpWindows, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gUpIgnored, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>((t0 && now > t0) ? (now - t0) / 1000000000ULL : 0ULL),
        gUpExtStart, gUpExtEnd,
        static_cast<unsigned long long>(__atomic_load_n(&gUpClears, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gUpClearErr, __ATOMIC_RELAXED)));
    if (n < 0) return 0;
    return (n >= static_cast<int>(len)) ? static_cast<int>(len) - 1 : n;
}
// debug.hphwp.unplug (read-only, anyone): the last window, one line per sample in which anything changed.
static int sysctlUnplugHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    (void)arg1; (void)arg2;
    if (req->newptr) return EPERM;
    const size_t kLen = 8192;
    char *buf = static_cast<char *>(IOMalloc(kLen));
    if (!buf) return ENOMEM;
    buf[0] = 0;
    int off = unplugSummaryLine(buf, kLen);
    off += dcFastLine(buf + off, kLen - static_cast<size_t>(off));
    const uint32_t u = static_cast<uint32_t>(readMsrHere(kMsrPkgPowerUnit) & 0xFu);
    auto w = [u](uint32_t raw) -> unsigned { return u < 16 ? static_cast<unsigned>((raw & 0x7FFFu) >> u) : 0u; };
    if (gUpLock) {
        IOLockLock(gUpLock);
        const int n = gUpN;
        ap(buf, kLen, &off, "window: samples=%d/%d step=50ms armed %llums before the notify active=%d\n"
           "flags: P/L = 1B1 PROCHOT# now/log, p/l = 19C (that cpu) now/log, H = 64F prochot, E = 64F EDP(PL4/PSys/Icc), "
           "T = thermal; log bits are cleared after each sample (clr=1 1B1, 2 19C), so L/l = since the previous sample\n",
           n, kUpMax, static_cast<unsigned long long>(gUpArmAgeMs), __atomic_load_n(&gUpActive, __ATOMIC_RELAXED));
        int pFirst = -1, pLast = -1, logN = 0, edpN = 0;
        uint32_t gtOr = 0, limOr = 0;
        char f[8], t[160];
        for (int i = 0; i < n; i++) {
            const UpSample &s = gUp[i];
            const bool live = (s.th & 4) || (s.cth & 4) || (s.lim & 1);
            if (live) { if (pFirst < 0) pFirst = static_cast<int>(s.tUs / 1000); pLast = static_cast<int>(s.tUs / 1000); }
            if ((s.th & 8) || (s.cth & 8)) logN++;
            if (s.lim & 0x100) edpN++;
            if (s.gt != 0xFFFFFFFFu) gtOr |= s.gt;
            limOr |= s.lim;
            const UpSample *p = i ? &gUp[i - 1] : nullptr;
            const bool chg = !p || i == n - 1 || s.clr || ((s.th ^ p->th) & 0xFFFu) || ((s.cth ^ p->cth) & 0xFFFu) ||
                             ((s.lim ^ p->lim) & 0xFFFFu) || s.gt != p->gt || s.pl4 != p->pl4 || s.m59b0 != p->m59b0 ||
                             ((s.m59a0lo ^ p->m59a0lo) & 0xFFFFu) || ((s.m59a0hi ^ p->m59a0hi) & 0xFFFFu) || s.bd != p->bd;
            if (!chg) continue;
            upFlags(f, s.th, s.cth, s.lim);
            ap(buf, kLen, &off, "+%5ums cpu%02u %s 1B1=%08x 19C=%08x 64F=%08x bd=%u PL4=%uW/%uW PL1=%uW PL2=%uW clr=%u",
               s.tUs / 1000, s.cpu, f, s.th, s.cth, s.lim, s.bd, w(s.pl4),
               s.m59b0 == 0xFFFF ? 0u : w(s.m59b0),
               s.m59a0lo == 0xFFFFFFFFu ? 0u : w(s.m59a0lo), s.m59a0hi == 0xFFFFFFFFu ? 0u : w(s.m59a0hi), s.clr);
            if (s.gt != 0xFFFFFFFFu) { gtReasonsText(t, sizeof(t), s.gt); ap(buf, kLen, &off, " GT0=%s", t); }
            ap(buf, kLen, &off, "\n");
        }
        ap(buf, kLen, &off, "summary: prochot_now first=%dms last=%dms log_samples=%d edp_now_samples=%d 64F_or=0x%08x",
           pFirst, pLast, logN, edpN, limOr);
        if (gtOr) { gtReasonsText(t, sizeof(t), gtOr); ap(buf, kLen, &off, " GT0_or=%s", t); }
        ap(buf, kLen, &off, "\n");
        IOLockUnlock(gUpLock);
    }
    int err = sysctl_handle_string(oidp, buf, kLen, req);
    IOFree(buf, kLen);
    return err;
}

// 1.1.9: system sleep/wake notifier (root domain general interest; same channel registerSleepWakeInterest uses).
// Handler only flips a flag and cancels/arms thread_calls (non-blocking). Leaving notify->returnValue at 0 acks at once.
static IOReturn sqHandler(void *, void *, UInt32 type, IOService *, void *, vm_size_t) {
    switch (type) {
    case kIOMessageSystemWillSleep:
        __atomic_store_n(&gSysAsleep, 1, __ATOMIC_RELEASE);
        __atomic_fetch_add(&gSqSleeps, 1ULL, __ATOMIC_RELAXED);
        if (gPlCall && thread_call_cancel(gPlCall)) __atomic_fetch_add(&gSqCancelled, 1ULL, __ATOMIC_RELAXED);
        if (gDcCall && thread_call_cancel(gDcCall)) __atomic_fetch_add(&gSqCancelled, 1ULL, __ATOMIC_RELAXED);
        tsSleep();
        upSleep();   // 1.2.1-hp
        break;
    case kIOMessageSystemWillPowerOn:
    case kIOMessageSystemHasPoweredOn:
        if (__atomic_exchange_n(&gSysAsleep, 0, __ATOMIC_ACQ_REL)) {
            __atomic_fetch_add(&gSqWakes, 1ULL, __ATOMIC_RELAXED);
            if (gPlCall) plArm(2);
            if (gDcCall && (__atomic_load_n(&gDcPl4Target, __ATOMIC_RELAXED) > 0 || gDcApplied)) dcArm(3);
            tsWake();
        }
        break;
    default:
        break;
    }
    return kIOReturnSuccess;
}
static void sqRegisterOnce() {
    if (!__atomic_load_n(&gSleepQ, __ATOMIC_RELAXED) || __atomic_load_n(&gSqState, __ATOMIC_ACQUIRE) > 0 ||
        __atomic_load_n(&gSqState, __ATOMIC_ACQUIRE) == -2) return;
    IOPMrootDomain *rd = IOService::getPMRootDomain();
    if (!rd || !gIOGeneralInterest) { __atomic_store_n(&gSqState, -1, __ATOMIC_RELEASE); return; }
    gSqNotifier = rd->registerInterest(gIOGeneralInterest, sqHandler, nullptr, nullptr);
    __atomic_store_n(&gSqState, gSqNotifier ? 1 : -2, __ATOMIC_RELEASE);
    SYSLOG("arlhwp", "1.1.9-hp sleep quiesce notifier %s", gSqNotifier ? "registered" : "FAILED (timers run as 1.1.8)");
}

static void dcStart() {
    gEdpLock = IOLockAlloc();
    gDcLock = IOLockAlloc();
    int v = -1;
    if (PE_parse_boot_argn("hphwp_dc_pl4", &v, sizeof(v)) && v >= 40 && v <= kDcPl4HardMax) gDcPl4Target = v;
    v = -1;
    if (PE_parse_boot_argn("hphwp_dc_imax", &v, sizeof(v)) && v >= 6000 && v <= 10700) gDcImaxMa = v;
    v = -1;
    if (PE_parse_boot_argn("hphwp_dc_minsoc", &v, sizeof(v)) && v >= 5 && v <= 100) gDcMinSoc = v;
    gDcCall = thread_call_allocate(dcEnforce, nullptr);
    if (PE_parse_boot_argn("hphwp_pebias", &v, sizeof(v)) && v >= 1 && v <= 2) gPeBias = v;   // 1.2.2-hp opt-in (1.2.3: 2 = legacy)
    {
        uint32_t a = 0, bb = 0, c = 0, d = 0;
        cpuid_leaf(6, 0, a, bb, c, d);
        gEpbOk = (c & (1u << 3)) != 0;   // CPUID.06H:ECX[3] IA32_ENERGY_PERF_BIAS
    }
    SYSLOG("arlhwp", "1.2.3-hp pebias=%d epb_msr=%d (battery E-EPP>=%d, low<=%d%% P>=%d E>=%d, EPB ac/dc/low %d/%d/%d)",
           gPeBias, gEpbOk, gPeEppEDc, gPeLowSoc, gPeEppPLow, gPeEppELow, gPeEpbAc, gPeEpbDc, gPeEpbLow);
    v = -1;
    if (PE_parse_boot_argn("hphwp_dcfast", &v, sizeof(v)) && v == 0) gDcFast = 0;   // 1.2.1-hp kill switch
    if (gDcFast) gDcFastCall = thread_call_allocate(dcFastTick, nullptr);
    SYSLOG("arlhwp", "1.1.8-hp dc_pl4=%d imax=%dmA min_soc=%d (-1 = off, nothing written)", gDcPl4Target, gDcImaxMa, gDcMinSoc);
    if (gDcCall && gDcPl4Target > 0) dcArm(25);
}

static int sysctlStatusHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    // Package-scope MSRs are the same from any CPU: read them on whatever CPU runs this syscall. Per-core values
    // come from the hook's cache (lastReq/lastSeen). No IPI, no rendezvous.
    const uint64_t pkg    = readMsrHere(kMsrHwpRequestPkg);
    const uint64_t pl610  = readMsrHere(kMsrPkgPowerLimit);
    const uint64_t punit  = readMsrHere(kMsrPkgPowerUnit);
    const uint64_t pwrctl = readMsrHere(0x1FC);
    const uint64_t pkgth  = readMsrHere(0x1B1);
    const uint64_t limits = readMsrHere(0x64F);
    const uint64_t psys   = readMsrHere(0x65C);
    const uint64_t vrcur  = readMsrHere(0x601);
    const uint64_t pinfo  = readMsrHere(0x614);
    const uint64_t tgt    = readMsrHere(0x1A2);
    const uint64_t now    = mach_absolute_time();

    char *buf = static_cast<char *>(IOMalloc(8192));
    if (!buf) return ENOMEM;

    uint32_t powerUnitBits = static_cast<uint32_t>(punit & 0xFu);
    uint32_t pl1Raw = static_cast<uint32_t>(pl610 & 0x7FFFu);
    uint32_t pl2Raw = static_cast<uint32_t>((pl610 >> 32) & 0x7FFFu);
    uint32_t pl1W   = (powerUnitBits < 16) ? (pl1Raw >> powerUnitBits) : 0;
    uint32_t pl2W   = (powerUnitBits < 16) ? (pl2Raw >> powerUnitBits) : 0;
    uint32_t plLock = static_cast<uint32_t>((pl610 >> 63) & 1u);

    int off = snprintf(buf, 8192,
        "v1.2.4-hp hooked=%u active=%u enable=%d desired_zero=%d per_core=%d epp_ovr=%d max_floor=%d xcpm_hwp=%d pcore_hi=%u nom_max=%u calls=%llu req_fix=%llu pkg_fix=%llu enforce_fix=%llu gen=%u lazy=%llu"
        " pebias=%d pe_state=%d floorP=%d floorE=%d epb=%d pe_floor=%llu pe_yield=%llu\n"
        "HWP_PKG=0x%08llx(min=%u,max=%u,des=%u,epp=0x%02x) MSR_610=0x%016llx(PL1=%uW,PL2=%uW,lock=%u)\n"
        "POWER_CTL(1FC)=0x%llx PKG_THERM(1B1)=0x%llx LIMIT_REASONS(64F)=0x%llx\n",
        __atomic_load_n(&gHooked, __ATOMIC_RELAXED),
        __atomic_load_n(&gScaleActive, __ATOMIC_RELAXED),
        __atomic_load_n(&gEnabled, __ATOMIC_RELAXED),
        __atomic_load_n(&gDesiredZero, __ATOMIC_RELAXED),
        __atomic_load_n(&gPerCore, __ATOMIC_RELAXED),
        __atomic_load_n(&gEppOverride, __ATOMIC_RELAXED),
        __atomic_load_n(&gMaxFloor, __ATOMIC_RELAXED),
        gXcpmHwpEnabled ? *gXcpmHwpEnabled : -1,
        __atomic_load_n(&gPCoreHighest, __ATOMIC_RELAXED),
        __atomic_load_n(&gXcpmNominalMax, __ATOMIC_RELAXED),
        __atomic_load_n(&gHookCalls, __ATOMIC_RELAXED),
        __atomic_load_n(&gReqFixes, __ATOMIC_RELAXED),
        __atomic_load_n(&gPkgFixes, __ATOMIC_RELAXED),
        __atomic_load_n(&gEnforceFixes, __ATOMIC_RELAXED),
        __atomic_load_n(&gGen, __ATOMIC_RELAXED),
        __atomic_load_n(&gLazyApplied, __ATOMIC_RELAXED),
        __atomic_load_n(&gPeBias, __ATOMIC_RELAXED), __atomic_load_n(&gPeState, __ATOMIC_RELAXED),
        __atomic_load_n(&gPeFloorP, __ATOMIC_RELAXED), __atomic_load_n(&gPeFloorE, __ATOMIC_RELAXED),
        __atomic_load_n(&gPeEpb, __ATOMIC_RELAXED),
        static_cast<unsigned long long>(__atomic_load_n(&gPeFloors, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gPeYields, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(pkg & 0xFFFFFFFFULL),
        static_cast<unsigned>(pkg & 0xFFu),
        static_cast<unsigned>((pkg >> 8) & 0xFFu),
        static_cast<unsigned>((pkg >> 16) & 0xFFu),
        static_cast<unsigned>((pkg >> 24) & 0xFFu),
        static_cast<unsigned long long>(pl610),
        pl1W, pl2W, plLock,
        static_cast<unsigned long long>(pwrctl), static_cast<unsigned long long>(pkgth),
        static_cast<unsigned long long>(limits));
    {
        const uint32_t u = static_cast<uint32_t>(punit & 0xFu);
        auto w = [u](uint64_t raw) -> unsigned { return u < 16 ? static_cast<unsigned>((raw & 0x7FFFu) >> u) : 0u; };
        off += snprintf(buf + off, static_cast<size_t>(8192 - off),
            "PSYS(65C)=0x%016llx(PL1=%uW en=%u,PL2=%uW en=%u,lock=%u) VR_CUR(601)=0x%llx(PL4 raw=%u =%uW lock=%u) "
            "PKG_INFO(614)=0x%llx(TDP=%uW) TEMP_TGT(1A2)=0x%llx(tjmax=%u off=%u)\n"
            "LIMIT_NOW:%s%s%s%s%s%s%s%s psys_pl=%d psys_err=%d psys_before=0x%llx psys_after=0x%llx\n",
            static_cast<unsigned long long>(psys), w(psys), static_cast<unsigned>((psys >> 15) & 1u),
            w(psys >> 32), static_cast<unsigned>((psys >> 47) & 1u), static_cast<unsigned>((psys >> 63) & 1u),
            static_cast<unsigned long long>(vrcur), static_cast<unsigned>(vrcur & 0x1FFFu), w(vrcur & 0x1FFFu),
            static_cast<unsigned>((vrcur >> 31) & 1u),
            static_cast<unsigned long long>(pinfo), w(pinfo),
            static_cast<unsigned long long>(tgt), static_cast<unsigned>((tgt >> 16) & 0xFFu),
            static_cast<unsigned>((tgt >> 24) & 0x3Fu),
            (limits & 1) ? " prochot" : "", (limits & 2) ? " thermal" : "", (limits & 0x40) ? " vr_therm" : "",
            (limits & 0x80) ? " vr_tdc" : "", (limits & 0x100) ? " other_edp(pl4/psys/icc)" : "",
            (limits & 0x400) ? " pl1" : "", (limits & 0x800) ? " pl2" : "", (limits & 0x1000) ? " max_turbo" : "",
            __atomic_load_n(&gPsysPl, __ATOMIC_RELAXED), __atomic_load_n(&gPsysLastErr, __ATOMIC_RELAXED),
            static_cast<unsigned long long>(__atomic_load_n(&gPsysBefore, __ATOMIC_RELAXED)),
            static_cast<unsigned long long>(__atomic_load_n(&gPsysAfter, __ATOMIC_RELAXED)));
    }
    off += snprintf(buf + off, static_cast<size_t>(8192 - off),
        "MSR_PL: msr_pl1=%d msr_pl2=%d err=%d before=0x%016llx after=0x%016llx reapply=%llu boot_pl1=%d boot_pl2=%d mmio_reapply=%llu ticks=%llu\n",
        __atomic_load_n(&gMsrPl1, __ATOMIC_RELAXED), __atomic_load_n(&gMsrPl2, __ATOMIC_RELAXED),
        __atomic_load_n(&gMsrPlErr, __ATOMIC_RELAXED),
        static_cast<unsigned long long>(__atomic_load_n(&gMsrPlBefore, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gMsrPlAfter, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gMsrPlReapply, __ATOMIC_RELAXED)),
        __atomic_load_n(&gBootPl1, __ATOMIC_RELAXED), __atomic_load_n(&gBootPl2, __ATOMIC_RELAXED),
        static_cast<unsigned long long>(__atomic_load_n(&gMmioReapply, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gPlTicks, __ATOMIC_RELAXED)));
    off += mmioStatusLine(buf + off, static_cast<size_t>(8192 - off), pl610, punit);
    if (off < 7000) off += dcStatusLine(buf + off, static_cast<size_t>(8192 - off));
    if (off < 7400) {
        int n = snprintf(buf + off, static_cast<size_t>(8192 - off),
            "SLEEPQ: on=%d state=%d asleep=%d sleeps=%llu wakes=%llu cancelled=%llu skipped_arm=%llu batt_cached=%d\n"
            "XCPMOFF: on=%d xcpm_hwp_flag=%d takeover_calls=%llu takeover_writes=%llu\n",
            gSleepQ, gSqState, gSysAsleep, static_cast<unsigned long long>(gSqSleeps), static_cast<unsigned long long>(gSqWakes),
            static_cast<unsigned long long>(gSqCancelled), static_cast<unsigned long long>(gSqSkippedArm), gBattSvc != nullptr,
            gXcpmOff, gXcpmHwpEnabled ? *gXcpmHwpEnabled : -1, static_cast<unsigned long long>(gTakeoverCalls),
            static_cast<unsigned long long>(gTakeoverWrites));
        if (n > 0) off += (n < 8192 - off) ? n : (8192 - off - 1);
    }
    if (off < 7000) off += extraStatusLine(buf + off, static_cast<size_t>(8192 - off));
    if (off < 7000) off += tsStatusLine(buf + off, static_cast<size_t>(8192 - off));   // 1.2.0-hp
    if (off < 7000) off += unplugSummaryLine(buf + off, static_cast<size_t>(8192 - off));   // 1.2.1-hp
    if (off < 7000) off += dcFastLine(buf + off, static_cast<size_t>(8192 - off));          // 1.2.1-hp
    const uint32_t gen = __atomic_load_n(&gGen, __ATOMIC_RELAXED);
    for (int i = 0; i < kMaxCpus && off < 7700; i++) {
        const CoreHwpCap &c = gCaps[i];
        if (!__atomic_load_n(&c.valid, __ATOMIC_ACQUIRE)) continue;
        const char *kind = (c.coreType == 0x40) ? "P " :
                           (c.coreType == 0x20 && c.nativeModel == 0x2) ? "LP" :
                           (c.coreType == 0x20) ? "E " : "? ";
        uint64_t r = __atomic_load_n(&c.lastReq, __ATOMIC_RELAXED);
        uint64_t seen = __atomic_load_n(&c.lastSeen, __ATOMIC_RELAXED);
        // mach_absolute_time is ns on x86 (timebase 1/1)
        unsigned long long ageMs = (seen && now > seen) ? (now - seen) / 1000000ULL : 0ULL;
        off += snprintf(buf + off, static_cast<size_t>(8192 - off),
            "CPU%02d[%s apic=%02u]: cap(hi=%u,g=%u,e=%u,lo=%u,r100=%u) req(min=%u,max=%u,des=%u,epp=0x%02x,pkg=%u,v=%02x) age=%llums%s\n",
            i, kind, c.apicId,
            c.highest, c.guaranteed, c.efficient, c.lowest, c.maxRatio100Mhz,
            static_cast<unsigned>(r & 0xFFu),
            static_cast<unsigned>((r >> 8) & 0xFFu),
            static_cast<unsigned>((r >> 16) & 0xFFu),
            static_cast<unsigned>((r >> 24) & 0xFFu),
            static_cast<unsigned>((r >> 42) & 1u),
            static_cast<unsigned>((r >> 59) & 0x1Fu),
            seen ? ageMs : 0ULL,
            seen ? (__atomic_load_n(&c.seenGen, __ATOMIC_RELAXED) == gen ? "" : " (pending)") : " (no hook call yet)");
    }

    int err = sysctl_handle_string(oidp, buf, 8192, req);
    IOFree(buf, 8192);
    (void)arg1; (void)arg2;
    return err;
}

static int gVersion = 124;   // debug.hphwp.version: lets scripts check they talk to the rendezvous-free build

SYSCTL_NODE(_debug, OID_AUTO, hphwp, CTLFLAG_RW | CTLFLAG_LOCKED, 0,
            "Arrow Lake-H XCPM HWP unit scaling fix");
SYSCTL_PROC(_debug_hphwp, OID_AUTO, enable,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlEnableHandler, "I",
            "1 = scale XCPM HWP requests to native Arrow Lake units, 0 = stock XCPM");
SYSCTL_PROC(_debug_hphwp, OID_AUTO, desired_zero,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlDesiredZeroHandler, "I",
            "0 = scale per-core XCPM desired to native units, 1 = hardware autonomous (Desired=0)");
SYSCTL_PROC(_debug_hphwp, OID_AUTO, per_core,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlPerCoreHandler, "I",
            "1 = clear MSR 0x774 bit 42 Package_Control for per-core P/E/LP-E control, 0 = keep XCPM pkg bit");
SYSCTL_PROC(_debug_hphwp, OID_AUTO, epp_override,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlEppOverrideHandler, "I",
            "-1 = preserve XCPM/CPUFriend EPP, 0..255 = live override EPP");
SYSCTL_PROC(_debug_hphwp, OID_AUTO, epp_valid,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlEppValidHandler, "I",
            "1.2.4: 1 = set EPP_Valid (0x774 bit 60) so epp_override beats the package EPP, 0 = as 1.2.3 (default)");
SYSCTL_PROC(_debug_hphwp, OID_AUTO, pebias,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlPeBiasHandler, "I",
            "1.2.3: 0 = off, 1 = battery EPP floor that yields to XCPM performance requests, 2 = legacy 1.2.2 floor");
SYSCTL_PROC(_debug_hphwp, OID_AUTO, status,
            CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlStatusHandler, "A",
            "Per-core HWP capabilities, cached MSR 0x774 per core, 0x772 and PL1/PL2 telemetry (no cross-call)");
SYSCTL_PROC(_debug_hphwp, OID_AUTO, max_floor,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlMaxFloorHandler, "I",
            "1 = raise per-core HWP max below the core's highest to highest (drops XCPM per-core caps)");
SYSCTL_INT(_debug_hphwp, OID_AUTO, version, CTLFLAG_RD | CTLFLAG_LOCKED, &gVersion, 0,
           "124 = 1.2.4-hp (epp_valid, turbo tables in edp; 1.2.3 pebias yields to XCPM perf requests + debug.hphwp.pebias; 1.2.2 pebias; 1.2.1 unplug recorder, dcfast; 1.2.0 pl3/pl4/bdprochot; 1.1.9 sleep quiesce; no runtime mp_rendezvous; PSys + MMIO RAPL + E2/cTDP/D-state readout, psys_pl, mmio_pl1/2, msr_pl1/2, d3_unused, edp, dc_pl4)");
SYSCTL_PROC(_debug_hphwp, OID_AUTO, psys_pl,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlPsysHandler, "I",
            "-1 = untouched, 0 = clear PSys PL1/PL2 enables, N = PSys PL1=PL2=N W (MSR 0x65C, refused if locked)");

SYSCTL_PROC(_debug_hphwp, OID_AUTO, msr_pl1,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlMsrPl1Handler, "I",
            "-1 = untouched, N = MSR 0x610 PL1 = N W, 5..1024, refused if locked; re-applied every 30 s if rewritten");
SYSCTL_PROC(_debug_hphwp, OID_AUTO, msr_pl2,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlMsrPl2Handler, "I",
            "-1 = untouched, N = MSR 0x610 PL2 = N W, 5..1024, refused if locked; re-applied every 30 s if rewritten");
SYSCTL_PROC(_debug_hphwp, OID_AUTO, mmio_pl1,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlMmioPl1Handler, "I",
            "-1 = stop enforcing, N = MMIO RAPL (DTT BAR0 or MCHBAR +0x59A0) PL1 = N W, 5..1024, refused if locked");
SYSCTL_PROC(_debug_hphwp, OID_AUTO, mmio_pl2,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlMmioPl2Handler, "I",
            "-1 = stop enforcing, N = MMIO RAPL (DTT BAR0 or MCHBAR +0x59A0) PL2 = N W, 5..1024, refused if locked");

SYSCTL_PROC(_debug_hphwp, OID_AUTO, d3_unused,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlD3Handler, "I",
            "-1 = untouched, 1 = GNA (0:8:0) + NPU (0:11:0) to D3hot if driverless, 0 = back to D0");

SYSCTL_PROC(_debug_hphwp, OID_AUTO, edp,
            CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlEdpHandler, "A",
            "1.1.8: read-only EDP telemetry: PL4/VR/PL3/PP0/PP1 MSRs, power since last read, GT perf limit reasons, MCHBAR 5900-59FF");
SYSCTL_PROC(_debug_hphwp, OID_AUTO, dc_pl4,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlDcPl4Handler, "I",
            "1.1.8: -1/0 = off (restores the firmware's battery PL4), N = 40..120 W PL4 target on battery, bounded by the battery current budget");

SYSCTL_PROC(_debug_hphwp, OID_AUTO, pl3,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlPl3Handler, "I",
            "1.2.0: -1 = untouched, 0 = disable PL3, N = 40..200 W PL3 (MSR 0x615), refused if locked, read-back verified");
SYSCTL_PROC(_debug_hphwp, OID_AUTO, pl4,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlPl4Handler, "I",
            "1.2.0: -1 = untouched, N = 40..127 W PL4 on AC (MSR 0x601 + MCHBAR 0x59B0); EBUSY on battery (use dc_pl4)");
SYSCTL_PROC(_debug_hphwp, OID_AUTO, bdprochot,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlBdHandler, "I",
            "1.2.0: 1 = BD PROCHOT enabled (default), 0 = ignore external PROCHOT (auto re-enabled at bd_templimit)");
SYSCTL_PROC(_debug_hphwp, OID_AUTO, bd_templimit,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlBdLimitHandler, "I",
            "1.2.0: package temperature (80..100 C, default 95) at which BD PROCHOT is re-enabled");

SYSCTL_PROC(_debug_hphwp, OID_AUTO, unplug,
            CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlUnplugHandler, "A",
            "1.2.1: read-only AC/DC event record (ACPI AC notify): 0x1B1/0x19C/0x64F/0x1FC/PL4/PL1/PL2/GT0 reasons every 50 ms for 3 s");
SYSCTL_PROC(_debug_hphwp, OID_AUTO, unplug_arm,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlUnplugArmHandler, "I",
            "1.2.1: read = ms since the PROCHOT log bits were last cleared (-1 never); write 1 = clear 0x1B1/0x19C PROCHOT log now");

static bool gSysctlRegistered = false;

static void registerSysctlsOnce() {
    if (gSysctlRegistered) return;
    sysctl_register_oid(&sysctl__debug_hphwp);
    sysctl_register_oid(&sysctl__debug_hphwp_enable);
    sysctl_register_oid(&sysctl__debug_hphwp_desired_zero);
    sysctl_register_oid(&sysctl__debug_hphwp_per_core);
    sysctl_register_oid(&sysctl__debug_hphwp_epp_override);
    sysctl_register_oid(&sysctl__debug_hphwp_status);
    sysctl_register_oid(&sysctl__debug_hphwp_max_floor);
    sysctl_register_oid(&sysctl__debug_hphwp_version);
    sysctl_register_oid(&sysctl__debug_hphwp_psys_pl);
    sysctl_register_oid(&sysctl__debug_hphwp_msr_pl1);
    sysctl_register_oid(&sysctl__debug_hphwp_msr_pl2);
    sysctl_register_oid(&sysctl__debug_hphwp_mmio_pl1);
    sysctl_register_oid(&sysctl__debug_hphwp_mmio_pl2);
    sysctl_register_oid(&sysctl__debug_hphwp_d3_unused);
    sysctl_register_oid(&sysctl__debug_hphwp_edp);
    sysctl_register_oid(&sysctl__debug_hphwp_dc_pl4);
    sysctl_register_oid(&sysctl__debug_hphwp_pl3);
    sysctl_register_oid(&sysctl__debug_hphwp_pl4);
    sysctl_register_oid(&sysctl__debug_hphwp_bdprochot);
    sysctl_register_oid(&sysctl__debug_hphwp_bd_templimit);
    sysctl_register_oid(&sysctl__debug_hphwp_unplug);
    sysctl_register_oid(&sysctl__debug_hphwp_unplug_arm);
    sysctl_register_oid(&sysctl__debug_hphwp_pebias);
    sysctl_register_oid(&sysctl__debug_hphwp_epp_valid);
    gSysctlRegistered = true;
}

// 通过双符号 RIP-relative 反向锚定精准查找 static 函数 xcpm_set_pstate
static mach_vm_address_t findXcpmSetPstate(KernelPatcher &patcher,
                                           mach_vm_address_t hwpEnabledAddr) {
    mach_vm_address_t startAddr  = patcher.solveSymbol(KernelPatcher::KernelID, "_xcpm_enable_pstate_ctrs");
    mach_vm_address_t endAddr    = patcher.solveSymbol(KernelPatcher::KernelID, "_xcpm_get_deadline");
    mach_vm_address_t assertAddr = patcher.solveSymbol(KernelPatcher::KernelID, "_xcpm_assert_enable");
    patcher.clearError();

    if (!startAddr || !endAddr || !assertAddr || !hwpEnabledAddr || endAddr <= startAddr + 0x80) {
        SYSLOG("arlhwp", "required xcpm symbols unavailable (s=%llx e=%llx a=%llx h=%llx)",
               startAddr, endAddr, assertAddr, hwpEnabledAddr);
        return 0;
    }

    // 匹配入口 8 字节 PIC 序言: push rbp; mov rbp, rsp; push rbx; push rax; mov ebx, edi
    static constexpr uint8_t kPrologue[8] = {0x55, 0x48, 0x89, 0xE5, 0x53, 0x50, 0x89, 0xFB};

    for (mach_vm_address_t addr = startAddr; addr < endAddr - 0x60; addr++) {
        const auto *p = reinterpret_cast<const uint8_t *>(addr);
        if (memcmp(p, kPrologue, sizeof(kPrologue)) != 0) {
            continue;
        }
        // 校验 +8 处: cmpl $0x0, _xcpm_assert_enable(%rip) => 83 3d <disp32> 00
        if (p[8] != 0x83 || p[9] != 0x3D || p[14] != 0x00) {
            continue;
        }
        int32_t dispAssert = 0;
        memcpy(&dispAssert, p + 10, sizeof(dispAssert));
        mach_vm_address_t targetAssert = static_cast<mach_vm_address_t>(
            static_cast<int64_t>(addr + 15) + static_cast<int64_t>(dispAssert));
        if (targetAssert != assertAddr) {
            continue;
        }
        // 在 +15..+0x50 之间校验 cmpl $0x0, _xcpm_hwp_enabled(%rip)
        bool foundHwpCheck = false;
        for (size_t off = 15; off <= 0x50; off++) {
            if (p[off] == 0x83 && p[off + 1] == 0x3D && p[off + 6] == 0x00) {
                int32_t dispHwp = 0;
                memcpy(&dispHwp, p + off + 2, sizeof(dispHwp));
                mach_vm_address_t targetHwp = static_cast<mach_vm_address_t>(
                    static_cast<int64_t>(addr + off + 7) + static_cast<int64_t>(dispHwp));
                if (targetHwp == hwpEnabledAddr) {
                    foundHwpCheck = true;
                    break;
                }
            }
        }
        if (foundHwpCheck) {
            return addr;
        }
    }
    return 0;
}

static void onPatcherLoad(void *, KernelPatcher &patcher) {
    registerSysctlsOnce();

    mach_vm_address_t hwpEnabledAddr = patcher.solveSymbol(KernelPatcher::KernelID, "_xcpm_hwp_enabled");
    patcher.clearError();
    if (!hwpEnabledAddr) {
        SYSLOG("arlhwp", "_xcpm_hwp_enabled symbol not found, aborting");
        return;
    }
    gXcpmHwpEnabled = reinterpret_cast<int *>(hwpEnabledAddr);

    // 先在当前所有已上线核心采集一次 HWP 能力
    mp_rendezvous_no_intrs(probeAndRefreshPerCpu, nullptr);

    mach_vm_address_t target = findXcpmSetPstate(patcher, hwpEnabledAddr);
    if (!target) {
        SYSLOG("arlhwp", "xcpm_set_pstate pattern not matched on this kernel, leaving stock XCPM");
        return;
    }

    mach_vm_address_t hook = reinterpret_cast<mach_vm_address_t>(hookedXcpmSetPstate);
    int64_t delta = static_cast<int64_t>(hook) - static_cast<int64_t>(target + 5);
    if (delta < INT32_MIN || delta > INT32_MAX) {
        SYSLOG("arlhwp", "hook distance out of 32-bit short-jump range (%lld), aborting safely",
               static_cast<long long>(delta));
        return;
    }

    // 仅覆写前 5 字节 PIC 序言 (55 48 89 E5 53)，绝不触及 +8 处的 RIP-relative 指令
    mach_vm_address_t orig = patcher.routeFunctionShort(target, hook, true, true, false);
    if (patcher.getError() != KernelPatcher::Error::NoError || orig == 0 || orig == EINVAL) {
        SYSLOG("arlhwp", "routeFunctionShort failed (err=%d, orig=%llx)",
               static_cast<int>(patcher.getError()), orig);
        patcher.clearError();
        return;
    }

    __atomic_store_n(&gOrigXcpmSetPstate, reinterpret_cast<XcpmSetPstateFn>(orig), __ATOMIC_RELEASE);
    gTargetAddr = target;
    __atomic_store_n(&gHooked, 1u, __ATOMIC_RELEASE);

    SYSLOG("arlhwp", "1.1.2-hp hooked xcpm_set_pstate @ 0x%llx (pcore_hi=%u, nom_max=%u, active=%u)",
           target,
           __atomic_load_n(&gPCoreHighest, __ATOMIC_RELAXED),
           __atomic_load_n(&gXcpmNominalMax, __ATOMIC_RELAXED),
           __atomic_load_n(&gScaleActive, __ATOMIC_RELAXED));
}

static void pluginStart() {
    DBGLOG("arlhwp", "ThinkBookHWPFix initializing");
    int v = 0;
    if (PE_parse_boot_argn("arlhwp_percore", &v, sizeof(v))) gPerCore = v ? 1 : 0;
    v = 0;
    if (PE_parse_boot_argn("arlhwp_maxfloor", &v, sizeof(v))) gMaxFloor = v ? 1 : 0;
    v = 0;
    if (PE_parse_boot_argn("hphwp_xcpmoff", &v, sizeof(v))) gXcpmOff = (v == 1) ? 1 : 0;
    v = -1;
    if (PE_parse_boot_argn("arlhwp_epp", &v, sizeof(v))) gEppOverride = (v < 0) ? -1 : ((v > 255) ? 255 : v);
    SYSLOG("arlhwp", "1.1.2-hp per_core=%d epp_override=%d max_floor=%d (sysctl debug.hphwp, no runtime rendezvous)", gPerCore, gEppOverride, gMaxFloor);
    gMmioLock = IOLockAlloc();
    gD3Lock = IOLockAlloc();
    v = -1;
    if (PE_parse_boot_argn("hphwp_pl1", &v, sizeof(v)) && v >= 5 && v <= 1024) gBootPl1 = v;
    v = -1;
    if (PE_parse_boot_argn("hphwp_pl2", &v, sizeof(v)) && v >= 5 && v <= 1024) gBootPl2 = v;
    SYSLOG("arlhwp", "1.1.7-hp boot power limits pl1=%d pl2=%d (-1 = untouched)", gBootPl1, gBootPl2);
    plStart();
    dcStart();
    tsStart();   // 1.2.0-hp
    upStart();   // 1.2.1-hp
    lilu.onPatcherLoadForce(onPatcherLoad);
}

static const char *bootargOff[]   = { "-arlhwpoff" };
static const char *bootargDebug[] = { "-arlhwpdbg" };
static const char *bootargBeta[]  = { "-arlhwpbeta" };

} // namespace

PluginConfiguration ADDPR(config) {
    xStringify(PRODUCT_NAME),
    parseModuleVersion(xStringify(MODULE_VERSION)),
    LiluAPI::AllowNormal | LiluAPI::AllowSafeMode,
    bootargOff,
    arrsize(bootargOff),
    bootargDebug,
    arrsize(bootargDebug),
    bootargBeta,
    arrsize(bootargBeta),
    KernelVersion::Sonoma,
    KernelVersion::Tahoe,
    pluginStart
};
