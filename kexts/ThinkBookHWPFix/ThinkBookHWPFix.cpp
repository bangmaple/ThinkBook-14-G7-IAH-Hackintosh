//
// ThinkBookHWPFix.cpp
// 无损修正 Arrow Lake-H (Core Ultra 9 285H) 在 macOS XCPM 下的 HWP 性能刻度失配。
// 保留原生 _xcpm_hwp_enabled、CPUFriend 分档动态 EPP、电池低电量模式与 S0ix 深度睡眠路径。
//

#include <Headers/kern_api.hpp>
#include <Headers/kern_patcher.hpp>
#include <Headers/kern_util.hpp>
#include <Headers/plugin_start.hpp>

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
#include <sys/sysctl.h>
#include <stdint.h>

extern "C" {
    int cpu_number(void);
    int rdmsr_carefully(uint32_t msr, uint32_t *lo, uint32_t *hi);
    void mp_rendezvous_no_intrs(void (*action_func)(void *), void *arg);
}

namespace {

constexpr uint32_t kMsrPkgPowerLimit    = 0x610;
constexpr uint32_t kMsrPkgPowerUnit     = 0x606;
constexpr uint32_t kMsrHwpCapabilities  = 0x771;
constexpr uint32_t kMsrHwpRequestPkg    = 0x772;
constexpr uint32_t kMsrHwpRequest       = 0x774;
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
};

static CoreHwpCap gCaps[kMaxCpus] {};
static volatile uint64_t gLastRawPkg     = 0;
static volatile uint32_t gHasRawPkg      = 0;
static volatile uint32_t gPCoreHighest   = 0;
static volatile uint32_t gXcpmNominalMax = 54;
static volatile uint32_t gScaleActive    = 0;  // 仅当检测到 cap.highest > nominal 时激活

// 运行时 sysctl 开关
static int gEnabled     = 1;   // debug.arlhwp.enable (1=启用修正, 0=透明直通原版 XCPM)
static int gDesiredZero = 1;   // debug.arlhwp.desired_zero (1=单核硬件自主选频[默认M3], 0=按真实刻度缩放每核 desired)
static int gPerCore     = 1;   // debug.arlhwp.per_core (1=清零 bit42 Package_Control 使 P/E/LP-E 核独立控频, 0=保留原版 pkg 位)
static int gEppOverride = -1;  // debug.arlhwp.epp_override (-1=保留 XCPM/CPUFriend 分档 EPP, 0..255=在线标定覆写 EPP)

// 统计与诊断状态
static volatile uint64_t gHookCalls   = 0;
static volatile uint64_t gReqFixes    = 0;
static volatile uint64_t gPkgFixes    = 0;
static volatile uint32_t gHooked      = 0;
static mach_vm_address_t gTargetAddr  = 0;
static int *gXcpmHwpEnabled           = nullptr;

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

// 被 Lilu routeFunctionShort 挂接的热路径包装函数
static void hookedXcpmSetPstate(uint32_t multiplier) {
    XcpmSetPstateFn orig = __atomic_load_n(&gOrigXcpmSetPstate, __ATOMIC_ACQUIRE);
    if (!orig) {
        return;
    }

    if (!__atomic_load_n(&gEnabled, __ATOMIC_RELAXED) ||
        !gXcpmHwpEnabled || *gXcpmHwpEnabled == 0) {
        orig(multiplier);
        return;
    }

    __atomic_fetch_add(&gHookCalls, 1ULL, __ATOMIC_RELAXED);
    uint64_t beforeReq = rdmsr64_inline(kMsrHwpRequest);
    uint64_t beforePkg = rdmsr64_inline(kMsrHwpRequestPkg);

    orig(multiplier);

    applyFixupOnCurrentCore(beforeReq, beforePkg, false);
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

struct LiveSnapshot {
    uint64_t req[kMaxCpus];
    uint64_t pkg;
    uint64_t pl610;
    uint64_t punit;
    uint64_t pwrctl, therm, pkgtherm, limits, perfst;   // HP: 0x1FC 0x19C 0x1B1 0x64F 0x198
    uint8_t  seen[kMaxCpus];
};

static void snapshotPerCpu(void *arg) {
    auto *snap = static_cast<LiveSnapshot *>(arg);
    int cpu = cpu_number();
    probeCurrentCoreCap(cpu);
    if (cpu < 0 || cpu >= kMaxCpus) return;
    uint32_t lo = 0, hi = 0;
    if (rdmsr_carefully(kMsrHwpRequest, &lo, &hi) == 0) {
        snap->req[cpu] = (static_cast<uint64_t>(hi) << 32) | lo;
    }
    snap->seen[cpu] = 1;
    if (cpu == 0) {
        if (rdmsr_carefully(kMsrHwpRequestPkg, &lo, &hi) == 0) {
            snap->pkg = (static_cast<uint64_t>(hi) << 32) | lo;
        }
        if (rdmsr_carefully(kMsrPkgPowerLimit, &lo, &hi) == 0) {
            snap->pl610 = (static_cast<uint64_t>(hi) << 32) | lo;
        }
        if (rdmsr_carefully(kMsrPkgPowerUnit, &lo, &hi) == 0) {
            snap->punit = (static_cast<uint64_t>(hi) << 32) | lo;
        }
        /* HP ProBook diagnosis: PROCHOT/thermal/limit reasons (read-only). */
        if (rdmsr_carefully(0x1FC, &lo, &hi) == 0) snap->pwrctl = (static_cast<uint64_t>(hi) << 32) | lo;
        if (rdmsr_carefully(0x19C, &lo, &hi) == 0) snap->therm = (static_cast<uint64_t>(hi) << 32) | lo;
        if (rdmsr_carefully(0x1B1, &lo, &hi) == 0) snap->pkgtherm = (static_cast<uint64_t>(hi) << 32) | lo;
        if (rdmsr_carefully(0x64F, &lo, &hi) == 0) snap->limits = (static_cast<uint64_t>(hi) << 32) | lo;
        if (rdmsr_carefully(0x198, &lo, &hi) == 0) snap->perfst = (static_cast<uint64_t>(hi) << 32) | lo;
    }
}

// Sysctl 处理函数
static int sysctlEnableHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    int val = __atomic_load_n(&gEnabled, __ATOMIC_RELAXED);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        int clamped = val ? 1 : 0;
        __atomic_store_n(&gEnabled, clamped, __ATOMIC_RELEASE);
        mp_rendezvous_no_intrs(probeAndRefreshPerCpu,
                               reinterpret_cast<void *>(static_cast<uintptr_t>(clamped ? 1u : 2u)));
    }
    (void)arg1; (void)arg2;
    return err;
}

static int sysctlDesiredZeroHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    int val = __atomic_load_n(&gDesiredZero, __ATOMIC_RELAXED);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        int clamped = val ? 1 : 0;
        __atomic_store_n(&gDesiredZero, clamped, __ATOMIC_RELEASE);
        if (__atomic_load_n(&gEnabled, __ATOMIC_RELAXED)) {
            mp_rendezvous_no_intrs(probeAndRefreshPerCpu, reinterpret_cast<void *>(static_cast<uintptr_t>(1u)));
        }
    }
    (void)arg1; (void)arg2;
    return err;
}

static int sysctlPerCoreHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    int val = __atomic_load_n(&gPerCore, __ATOMIC_RELAXED);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        int clamped = val ? 1 : 0;
        __atomic_store_n(&gPerCore, clamped, __ATOMIC_RELEASE);
        if (__atomic_load_n(&gEnabled, __ATOMIC_RELAXED)) {
            mp_rendezvous_no_intrs(probeAndRefreshPerCpu, reinterpret_cast<void *>(static_cast<uintptr_t>(1u)));
        }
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
        if (__atomic_load_n(&gEnabled, __ATOMIC_RELAXED)) {
            mp_rendezvous_no_intrs(probeAndRefreshPerCpu, reinterpret_cast<void *>(static_cast<uintptr_t>(1u)));
        }
    }
    (void)arg1; (void)arg2;
    return err;
}

static int sysctlStatusHandler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    LiveSnapshot *snap = static_cast<LiveSnapshot *>(IOMalloc(sizeof(LiveSnapshot)));
    if (!snap) return ENOMEM;
    bzero(snap, sizeof(LiveSnapshot));

    mp_rendezvous_no_intrs(snapshotPerCpu, snap);

    char *buf = static_cast<char *>(IOMalloc(4096));
    if (!buf) {
        IOFree(snap, sizeof(LiveSnapshot));
        return ENOMEM;
    }

    uint32_t powerUnitBits = static_cast<uint32_t>(snap->punit & 0xFu);
    uint32_t pl1Raw = static_cast<uint32_t>(snap->pl610 & 0x7FFFu);
    uint32_t pl2Raw = static_cast<uint32_t>((snap->pl610 >> 32) & 0x7FFFu);
    uint32_t pl1W   = (powerUnitBits < 16) ? (pl1Raw >> powerUnitBits) : 0;
    uint32_t pl2W   = (powerUnitBits < 16) ? (pl2Raw >> powerUnitBits) : 0;
    uint32_t plLock = static_cast<uint32_t>((snap->pl610 >> 63) & 1u);

    int off = snprintf(buf, 4096,
        "hooked=%u active=%u enable=%d desired_zero=%d per_core=%d epp_ovr=%d xcpm_hwp=%d pcore_hi=%u nom_max=%u calls=%llu req_fix=%llu pkg_fix=%llu\n"
        "HWP_PKG=0x%08llx(min=%u,max=%u,des=%u,epp=0x%02x) MSR_610=0x%016llx(PL1=%uW,PL2=%uW,lock=%u)\n",
        __atomic_load_n(&gHooked, __ATOMIC_RELAXED),
        __atomic_load_n(&gScaleActive, __ATOMIC_RELAXED),
        __atomic_load_n(&gEnabled, __ATOMIC_RELAXED),
        __atomic_load_n(&gDesiredZero, __ATOMIC_RELAXED),
        __atomic_load_n(&gPerCore, __ATOMIC_RELAXED),
        __atomic_load_n(&gEppOverride, __ATOMIC_RELAXED),
        gXcpmHwpEnabled ? *gXcpmHwpEnabled : -1,
        __atomic_load_n(&gPCoreHighest, __ATOMIC_RELAXED),
        __atomic_load_n(&gXcpmNominalMax, __ATOMIC_RELAXED),
        __atomic_load_n(&gHookCalls, __ATOMIC_RELAXED),
        __atomic_load_n(&gReqFixes, __ATOMIC_RELAXED),
        __atomic_load_n(&gPkgFixes, __ATOMIC_RELAXED),
        static_cast<unsigned long long>(snap->pkg & 0xFFFFFFFFULL),
        static_cast<unsigned>(snap->pkg & 0xFFu),
        static_cast<unsigned>((snap->pkg >> 8) & 0xFFu),
        static_cast<unsigned>((snap->pkg >> 16) & 0xFFu),
        static_cast<unsigned>((snap->pkg >> 24) & 0xFFu),
        static_cast<unsigned long long>(snap->pl610),
        pl1W, pl2W, plLock);

    off += snprintf(buf + off, static_cast<size_t>(4096 - off),
        "POWER_CTL(1FC)=0x%llx THERM(19C)=0x%llx PKG_THERM(1B1)=0x%llx LIMIT_REASONS(64F)=0x%llx PERF_STATUS(198)=0x%llx ratio=%u\n",
        static_cast<unsigned long long>(snap->pwrctl), static_cast<unsigned long long>(snap->therm),
        static_cast<unsigned long long>(snap->pkgtherm), static_cast<unsigned long long>(snap->limits),
        static_cast<unsigned long long>(snap->perfst), static_cast<unsigned>((snap->perfst >> 8) & 0xFFu));
    for (int i = 0; i < kMaxCpus && off < 3900; i++) {
        if (!snap->seen[i]) continue;
        const CoreHwpCap &c = gCaps[i];
        const char *kind = (c.coreType == 0x40) ? "P " :
                           (c.coreType == 0x20 && c.nativeModel == 0x2) ? "LP" :
                           (c.coreType == 0x20) ? "E " : "? ";
        uint64_t r = snap->req[i];
        off += snprintf(buf + off, static_cast<size_t>(4096 - off),
            "CPU%02d[%s apic=%02u]: cap(hi=%u,g=%u,e=%u,lo=%u,r100=%u) req(min=%u,max=%u,des=%u,epp=0x%02x,pkg=%u)\n",
            i, kind, c.apicId,
            c.highest, c.guaranteed, c.efficient, c.lowest, c.maxRatio100Mhz,
            static_cast<unsigned>(r & 0xFFu),
            static_cast<unsigned>((r >> 8) & 0xFFu),
            static_cast<unsigned>((r >> 16) & 0xFFu),
            static_cast<unsigned>((r >> 24) & 0xFFu),
            static_cast<unsigned>((r >> 42) & 1u));
    }

    int err = sysctl_handle_string(oidp, buf, 4096, req);
    IOFree(buf, 4096);
    IOFree(snap, sizeof(LiveSnapshot));
    (void)arg1; (void)arg2;
    return err;
}

SYSCTL_NODE(_debug, OID_AUTO, arlhwp, CTLFLAG_RW | CTLFLAG_LOCKED, 0,
            "Arrow Lake-H XCPM HWP unit scaling fix");
SYSCTL_PROC(_debug_arlhwp, OID_AUTO, enable,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY,
            nullptr, 0, sysctlEnableHandler, "I",
            "1 = scale XCPM HWP requests to native Arrow Lake units, 0 = stock XCPM");
SYSCTL_PROC(_debug_arlhwp, OID_AUTO, desired_zero,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY,
            nullptr, 0, sysctlDesiredZeroHandler, "I",
            "0 = scale per-core XCPM desired to native units, 1 = hardware autonomous (Desired=0)");
SYSCTL_PROC(_debug_arlhwp, OID_AUTO, per_core,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY,
            nullptr, 0, sysctlPerCoreHandler, "I",
            "1 = clear MSR 0x774 bit 42 Package_Control for per-core P/E/LP-E control, 0 = keep XCPM pkg bit");
SYSCTL_PROC(_debug_arlhwp, OID_AUTO, epp_override,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY,
            nullptr, 0, sysctlEppOverrideHandler, "I",
            "-1 = preserve XCPM/CPUFriend EPP, 0..255 = live override EPP");
SYSCTL_PROC(_debug_arlhwp, OID_AUTO, status,
            CTLTYPE_STRING | CTLFLAG_RD,
            nullptr, 0, sysctlStatusHandler, "A",
            "Per-core HWP capabilities, active MSR 0x774/0x772 and PL1/PL2 telemetry");

static bool gSysctlRegistered = false;

static void registerSysctlsOnce() {
    if (gSysctlRegistered) return;
    sysctl_register_oid(&sysctl__debug_arlhwp);
    sysctl_register_oid(&sysctl__debug_arlhwp_enable);
    sysctl_register_oid(&sysctl__debug_arlhwp_desired_zero);
    sysctl_register_oid(&sysctl__debug_arlhwp_per_core);
    sysctl_register_oid(&sysctl__debug_arlhwp_epp_override);
    sysctl_register_oid(&sysctl__debug_arlhwp_status);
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

    SYSLOG("arlhwp", "hooked xcpm_set_pstate @ 0x%llx (pcore_hi=%u, nom_max=%u, active=%u)",
           target,
           __atomic_load_n(&gPCoreHighest, __ATOMIC_RELAXED),
           __atomic_load_n(&gXcpmNominalMax, __ATOMIC_RELAXED),
           __atomic_load_n(&gScaleActive, __ATOMIC_RELAXED));
}

static void pluginStart() {
    DBGLOG("arlhwp", "ThinkBookHWPFix initializing");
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
