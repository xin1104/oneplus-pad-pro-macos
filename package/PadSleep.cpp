// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 / SM8650 IOPMrootDomain Platform Sleep (Stage C1):
//   - Registers armcpu_sleep_board with ArmCpu (Hall GPIO 66 via TLMM summary INTID 240,
//     Power Button via SPMI periph_irq PDC pin 1 -> GIC INTID 513).
//   - Strictly skips SM8650 TZ-reserved TLMM GPIOs {36, 37, 38, 39, 74} so EL1 never
//     triggers an XPU/TZ bus fault while saving/masking TLMM interrupts.
//   - Coordinates all 3 watchdog layers (PMK8550 PMIC WDT, Gunyah 28s WDT, Layer 1 timer WDT)
//     by pausing them before the wait and resuming them immediately on wake.
//   - Pauses Stage A/B C4/OSI deep idle cleanly across system sleep and resumes on wake.

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/thread.h>
#include <libkern/c++/OSSharedPtr.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <sys/errno.h>
#include "PadBattery.h"
#include "PadSmemSleepStats.h"

extern "C" {
int opd2404_sleep_ready = 0;
bool opd2404_sleep_rtc_init();
bool opd2404_sleep_rtc_arm();
bool opd2404_sleep_rtc_fired();
void opd2404_sleep_rtc_disarm();
void opd2404_wdt_restore_guard();
bool opd2404_rpmh_sleep_ready();
bool opd2404_ufs_sleep_ready() __attribute__((weak_import));
bool opd2404_ufs_sleep_park() __attribute__((weak_import));
bool opd2404_ufs_sleep_unpark() __attribute__((weak_import));
bool opd2404_gpu_system_sleep(bool) __attribute__((weak_import));
bool opd2404_gpu_sleep_ready() __attribute__((weak_import));
bool opd2404_glink_system_sleep(bool);
bool opd2404_camera_system_sleep(bool);
bool opd2404_audio_system_sleep(bool);
bool opd2404_usb_system_sleep(bool) __attribute__((weak_import));
bool opd2404_usb_sleep_ready(void) __attribute__((weak_import));
extern "C" void opd2404_sensors_system_sleep(bool);
extern "C" int opd2404_sensors_hall_closed(void) __attribute__((weak_import));
extern "C" int opd2404_sensors_refresh_hall_on_wake(void) __attribute__((weak_import));
bool opd2404_clamshell_eligible(void);
void opd2404_clamshell_reevaluate(void);
void opd2404_pencil_system_sleep(bool);
bool opd2404_smem_sleep_item(volatile uint8_t *, uint16_t, uint16_t, uint32_t *, uint32_t *);
}

// Matches sources/UniXNU/drivers/ArmCpu/ArmCpuSleep.h exactly.
struct armcpu_sleep_board {
    void (*prepare)(void);
    int (*should_wake)(uint32_t intid);
    void (*restore)(void);
    const uint32_t *wake_spis;
    uint32_t wake_spi_count;
    void (*tick)(void);
    uint32_t tick_s;
};
struct armcpu_sleep_stats {
    uint32_t phase, entries, spurious, last_intid, last_reason, cpu_off_failures;
    uint64_t asleep_ticks;
    uint32_t masked, ticks, unarmed;
};
static_assert(sizeof(armcpu_sleep_board) == 56, "armcpu_sleep_board size mismatch");
static_assert(sizeof(armcpu_sleep_stats) == 48, "armcpu_sleep_stats size mismatch");

extern "C" int armcpu_sleep_register(const struct armcpu_sleep_board *) __attribute__((weak_import));
extern "C" volatile struct armcpu_sleep_stats armcpu_sleep_stats __attribute__((weak_import));
extern "C" void armcpu_sleep_set_wake_after(uint32_t seconds) __attribute__((weak_import));
extern "C" uint32_t armcpu_sleep_get_wake_after(void) __attribute__((weak_import));
extern "C" bool armcpu_sleep_is_enabled(void) __attribute__((weak_import));
extern "C" uint32_t opd2404_pmrd_sleep_disabled_get(void) __attribute__((weak_import));
extern "C" int opd2404_power_button_pressed_raw(void) __attribute__((weak_import));
extern "C" bool opd2404_wdt_sleep_ready(void) __attribute__((weak_import));
extern "C" void opd2404_wdt_sleep_prepare(void) __attribute__((weak_import));
extern "C" void opd2404_wdt_sleep_tick(void) __attribute__((weak_import));
extern "C" void opd2404_wdt_sleep_resume(void) __attribute__((weak_import));
extern "C" void opd2404_wdt_s2idle_prepare(void) __attribute__((weak_import));
extern "C" void opd2404_wdt_s2idle_resume(void) __attribute__((weak_import));
extern "C" void opd2404_dp_system_shutdown(void) __attribute__((weak_import));
extern "C" void opd2404_pmic_sw_hard_reset(void) __attribute__((weak_import));
extern "C" void opd2404_cpu_idle_set_sleep_pause(bool pause) __attribute__((weak_import));
extern "C" void opd2404_display_sleep_request(bool sleep) __attribute__((weak_import));
extern "C" void opd2404_internal_panel_sleep_request(bool sleep) __attribute__((weak_import));
extern "C" void opd2404_external_dp_sleep_request(bool sleep) __attribute__((weak_import));
extern "C" void opd2404_bt_system_wake(void) __attribute__((weak_import));
extern "C" bool opd2404_gop_asleep(void) __attribute__((weak_import));
extern "C" bool opd2404_dp_is_ready(void) __attribute__((weak_import));
extern "C" bool opd2404_external_power_connected(void) __attribute__((weak_import));
extern "C" bool opd2404_sleep_usbin_online_raw(int *outOnline) __attribute__((weak_import));
extern "C" bool opd2404_usb_active(void) __attribute__((weak_import));
extern "C" bool opd2404_usb_device_enumerated(void) __attribute__((weak_import));
extern "C" int opd2404_usb_get_role(void) __attribute__((weak_import));
extern "C" int opd2404_camera_set_torch(int pct) __attribute__((weak_import));
static const char opd2404_sleep_abi[] __attribute__((used)) = "opd2404-wifi-v3-sleep";
extern "C" int opd2404_wifi_system_will_sleep(void) __attribute__((weak_import));
extern "C" void opd2404_wifi_system_did_wake(bool slept) __attribute__((weak_import));
extern "C" void opd2404_wifi_wow_kick_worker(void) __attribute__((weak_import));
extern "C" void opd2404_rpmh_prepare_sleep_cx(void) __attribute__((weak_import));
extern "C" int opd2404_rpmh_program_sleep_wake(bool enable) __attribute__((weak_import));
extern "C" bool opd2404_rpmh_sleep_stats_read(uint32_t *, uint64_t *, uint32_t *, uint64_t *) __attribute__((weak_import));
extern "C" void opd2404_bcast_sleep_disarm(void) __attribute__((weak_import));
extern "C" volatile uint32_t armcpu_deep_sleep_cold __attribute__((weak_import));
extern "C" volatile uint32_t armcpu_deep_sleep_warm __attribute__((weak_import));
extern "C" volatile int32_t  armcpu_deep_sleep_last_rc __attribute__((weak_import));
extern "C" IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *) __attribute__((weak_import));
extern "C" IOReturn armcpu_spi_mask(uint32_t, bool) __attribute__((weak_import));
extern "C" int opd2404_power_button_irq_arm(void) __attribute__((weak_import));
extern "C" bool opd2404_power_button_irq_clear(void) __attribute__((weak_import));
extern "C" void opd2404_power_button_swallow(void) __attribute__((weak_import));
extern "C" bool opd2404_ufs_park(void) __attribute__((weak_import));
extern "C" bool opd2404_ufs_unpark(void) __attribute__((weak_import));
extern "C" unsigned opd2404_ufs_park_report(char *, size_t) __attribute__((weak_import));
extern "C" void opd2404_sleep_trace_record(uint16_t, uint32_t, uint32_t, uint32_t, bool) __attribute__((weak_import));
extern "C" unsigned int ml_get_cpu_number_local(void);

namespace {

// Stock OPD2404 FDT constants:
// SM8650 TLMM active GPIO tile sits at 0x0f100000 (pinctrl@f000000 + 0x100000 tile offset).
constexpr uint64_t kTlmmBase = 0x0f100000ULL;
constexpr uint32_t kGpioStride = 0x1000U;
constexpr uint32_t kGpioCount = 210U;
constexpr uint32_t kHallGpio = 66U; // ROHM bu52053nvx Hall sensor
constexpr uint32_t kTlmmSummaryIntid = 32U + 0xd0U; // GIC INTID 240
constexpr uint32_t kSpmiPeriphIntid  = 32U + 0x1e1U; // PDC pin 1 -> SPI 481 -> GIC INTID 513
constexpr uint32_t kBcastPhysIntid = 32U + 8U;
constexpr uint32_t kBcastVirtIntid   = 32U + 6U;     // CNTBase0 virtual timer -> GIC INTID 38

constexpr uint32_t kRegIo         = 0x04U;
constexpr uint32_t kRegIntrCfg    = 0x08U;
constexpr uint32_t kRegIntrStatus = 0x0cU;

// TLMM INTR_CFG bits (Qualcomm SM8650)
constexpr uint32_t kIntrEnable     = 1U << 0;
constexpr uint32_t kIntrPolHigh    = 1U << 1;
constexpr uint32_t kIntrDetectMask = 3U << 2;
constexpr uint32_t kIntrDetectDual = 3U << 2; // dual-edge (triggers on both lid open and close)
constexpr uint32_t kIntrRawStatus  = 1U << 4;
// From bit 8 on this chip (Linux pinctrl-sm8650.c; bits 6 and 7 are the wake-up bits). With bit 5 the cover never interrupted here.
constexpr uint32_t kIntrTargetMask = 7U << 8;
constexpr uint32_t kIntrTargetApps = 3U << 8; // APSS summary

constexpr IOOptionBits kWakeEventSource = 0x1U; // kIOPMWakeEventSource

constexpr uint32_t kIpccIntid = 32u + 229u;
constexpr uint32_t kWakeSpis[] = { kTlmmSummaryIntid, kSpmiPeriphIntid, kBcastVirtIntid, kBcastPhysIntid, kIpccIntid };
OSSharedPtr<IOMemoryMap> gIpccMap, gSmemMap;
volatile uint32_t *gIpcc;
bool gPrepared, gParked, gRtcArmed, gClientsReady, gRtcAvailable;
uint32_t gDoorbells, gAlarmTicks, gAborted, gDiskFailures;

void drainDoorbells() {
    if (!gIpcc) return;
    for (unsigned i = 0; i < 64; ++i) {
        uint32_t id = gIpcc[0x10/4];
        if (id == UINT32_MAX) break;
        gIpcc[0x1c/4] = id;
        __asm__ volatile("dsb sy" ::: "memory");
        ++gDoorbells;
    }
}

OSSharedPtr<IOMemoryMap> sleepMap(uint64_t pa, size_t bytes, bool input) {
    OSSharedPtr<IOMemoryDescriptor> d(IOMemoryDescriptor::withPhysicalAddress(
        pa, bytes, input ? kIODirectionIn : kIODirectionInOut), OSNoRetain);
    return OSSharedPtr<IOMemoryMap>(d ? d->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr, OSNoRetain);
}

enum PadWakeSource : int32_t {
    kWakeNone = 0,
    kWakeHall = 1,
    kWakePower = 2,
    kWakeCharger = 3,
    kWakeWifi = 4,
};

OSSharedPtr<IOMemoryMap> gTlmmMap;
uintptr_t gTlmm = 0;
uint32_t gSavedIntrCfg[kGpioCount] = {};
uint32_t gAsleepIntrCfg[kGpioCount] = {};

volatile uint32_t gStartOnce = 0;
volatile int32_t  gStage = 0;
volatile int32_t  gRegRc = -999;
volatile uint32_t gHallRawAtSleep = 1U;
volatile uint32_t gChargerOnlineAtSleep = 0U;
volatile int32_t  gWakeSource = kWakeNone;
volatile uint32_t s2LastFaultReason = 0;
volatile uint32_t gSleepCount = 0;
volatile uint32_t gHallWakes = 0;
volatile uint32_t gPowerWakes = 0;
volatile uint32_t gChargerWakes = 0;
volatile uint32_t gSpuriousHall = 0;
volatile uint32_t gSpuriousUsb = 0;
volatile uint32_t gClamshellActive = 0;
volatile uint32_t gClamshellEntries = 0;
volatile uint32_t gWillSleepMsgs = 0;
// Skip RPMh sleep votes if PCIe teardown could not be confirmed.
volatile int32_t gWifiSuspendStatus = 0;
volatile uint32_t gHasPoweredOnMsgs = 0;
volatile uint32_t gTickCount = 0;
volatile uint32_t gSystemSleeping = 0;
// Serialized by the PM workloop. Include the current attempt before calling
// each client because even a timeout can have published a request.
enum SleepStep { kNoStep, kUsbStep, kCameraStep, kAudioStep, kSensorsStep,
                 kPencilStep, kGlinkStep, kWifiStep, kIdleStep, kDisplayStep, kGpuStep };
SleepStep gAttempted = kNoStep;
bool gDisplayWasAwake, gClientRestoreFailed, gNeedDisplayRestore;
uint32_t gRestoreFailures;
uint32_t gFailedClient;
volatile int32_t  gLastRpmhTcsCmds = 0;
volatile int32_t  gButtonIrqRc = 1;    // 0: the power key raises INTID 513
volatile uint32_t gButtonIrqs = 0;
volatile uint32_t gSleepEpoch = 0;
volatile uint32_t gPendingWakePressEpoch = 0;
volatile uint32_t gPendingWifiWakeEpoch = 0;
volatile uint32_t gWifiWakeReportedEpoch = 0;
volatile int32_t  gLastButtonIrqCpu = -1;
// ArmCpu calls the readiness hook only for an explicit deep-sleep=1.
unsigned gDeepSleepMode = 0U;
bool gUfsParked = false;
volatile uint32_t gDeepRefused = 0;
uint32_t gPdcVer = 0;
uint32_t gPdcEn0 = 0;

inline bool pinUsable(uint32_t gpio)
{
    // Stock OPD2404 FDT: qcom,gpios-reserved = <0x24 0x25 0x26 0x27 0x4a> (36..39, 74).
    if (gpio >= kGpioCount) return false;
    if (gpio >= 36U && gpio <= 39U) return false;
    if (gpio == 74U) return false;
    return true;
}

inline volatile uint32_t *tlmmReg(uint32_t gpio, uint32_t off)
{
    return reinterpret_cast<volatile uint32_t *>(gTlmm + static_cast<uintptr_t>(gpio) * kGpioStride + off);
}

inline uint32_t readHallRaw()
{
    return gTlmm ? (*tlmmReg(kHallGpio, kRegIo) & 1U) : 1U;
}

inline bool readChargerOnline()
{
    int rawOnline = 0;
    if (&opd2404_sleep_usbin_online_raw && opd2404_sleep_usbin_online_raw(&rawOnline)) {
        return rawOnline != 0;
    }
    if (&opd2404_external_power_connected) {
        return opd2404_external_power_connected();
    }
    PadChargerState chg{};
    if (&opd2404_charger_state && opd2404_charger_state(&chg)) {
        return chg.mode != 0u;
    }
    return false;
}

void sleepPrepare()
{
    __atomic_store_n(&gWakeSource, kWakeNone, __ATOMIC_RELEASE);
    __atomic_store_n(&gChargerOnlineAtSleep, readChargerOnline() ? 1U : 0U, __ATOMIC_RELEASE);
    gPrepared = gRtcArmed = false;
    if (gButtonIrqRc == 0) (void)opd2404_power_button_irq_clear();
    if (&opd2404_wdt_sleep_prepare) {
        opd2404_wdt_sleep_prepare();
    }
    // Last possible point for storage. Earlier PM notifications can still
    // generate filesystem traffic, so do not park during SystemWillSleep.
    if (!gParked && !gUfsParked && gClientsReady &&
        &opd2404_wdt_sleep_ready && opd2404_wdt_sleep_ready() &&
        __atomic_load_n(&opd2404_sleep_ready, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&gWifiSuspendStatus, __ATOMIC_ACQUIRE) &&
        (!&opd2404_gop_asleep || opd2404_gop_asleep()) &&
        (!&opd2404_gpu_sleep_ready || opd2404_gpu_sleep_ready()) &&
        (!&opd2404_usb_sleep_ready || opd2404_usb_sleep_ready()) &&
        &opd2404_ufs_sleep_park && opd2404_ufs_sleep_park()) {
        gParked = true;
        const int rc = opd2404_rpmh_program_sleep_wake(true);
        __atomic_store_n(&gLastRpmhTcsCmds, rc, __ATOMIC_RELEASE);
        gPrepared = rc > 0;
        if (gPrepared) {
            drainDoorbells();
            opd2404_wdt_sleep_tick();
            gRtcArmed = gRtcAvailable && opd2404_sleep_rtc_arm();
        }
    }
    if (!gPrepared) ++gAborted;
    if (gTlmm) {
        const uint32_t curHall = readHallRaw();
        __atomic_store_n(&gHallRawAtSleep, curHall, __ATOMIC_RELEASE);
        for (uint32_t i = 0; i < kGpioCount; ++i) {
            if (!pinUsable(i)) continue;
            const uint32_t cfg = *tlmmReg(i, kRegIntrCfg);
            gSavedIntrCfg[i] = cfg;
            if (i == kHallGpio) {
                // Arm Hall GPIO 66 on dual-edge -> APSS summary to track both edges and wake on open.
                const uint32_t wakeCfg = (cfg & ~(kIntrDetectMask | kIntrTargetMask | kIntrPolHigh)) |
                                         kIntrEnable | kIntrDetectDual | kIntrRawStatus | kIntrTargetApps;
                gAsleepIntrCfg[i] = wakeCfg;
            } else {
                gAsleepIntrCfg[i] = cfg & ~kIntrEnable;
            }
            if (gAsleepIntrCfg[i] != cfg) {
                *tlmmReg(i, kRegIntrCfg) = gAsleepIntrCfg[i];
            }
        }
        // Clear any stale Hall edge latched prior to entering sleep wait.
        *tlmmReg(kHallGpio, kRegIntrStatus) = 0U;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    __atomic_fetch_add(&gSleepCount, 1U, __ATOMIC_RELAXED);
}

int sleepShouldWake(uint32_t intid)
{
    // Accept the next wake interrupt instead of filtering it back to sleep.
    if (__atomic_load_n(&gWifiSuspendStatus, __ATOMIC_ACQUIRE)) return 1;
    if (intid == kIpccIntid) { drainDoorbells(); return 0; }
    if (intid == kTlmmSummaryIntid && gTlmm) {
        const uint32_t curHall = readHallRaw();
        *tlmmReg(kHallGpio, kRegIntrStatus) = 0U;
        __asm__ volatile("dsb sy" ::: "memory");
        // 共享中断上的旧边沿和瞬时抖动不能替代实际开盖。
        IODelay(250);
        if (readHallRaw() != curHall) return 0;
        const uint32_t before = __atomic_exchange_n(&gHallRawAtSleep, curHall, __ATOMIC_ACQ_REL);
        if (curHall != 0U && before == 0U) {
            __atomic_store_n(&gWakeSource, kWakeHall, __ATOMIC_RELEASE);
            return 1;
        }
        __atomic_fetch_add(&gSpuriousHall, 1U, __ATOMIC_RELAXED);
        return 0;
    }
    if (intid == kSpmiPeriphIntid) {
        __atomic_fetch_add(&gButtonIrqs, 1U, __ATOMIC_RELAXED);
        const bool latched = gButtonIrqRc == 0 && opd2404_power_button_irq_clear();
        if (latched || (&opd2404_power_button_pressed_raw && opd2404_power_button_pressed_raw() != 0)) {
            __atomic_store_n(&gWakeSource, kWakePower, __ATOMIC_RELEASE);
            return 1;
        }
        const bool maintenance = gRtcArmed && opd2404_sleep_rtc_fired();
        if (maintenance) {
            ++gAlarmTicks;
            opd2404_wdt_sleep_tick();
            drainDoorbells();
            gRtcArmed = opd2404_sleep_rtc_arm();
            if (!gRtcArmed) return 1;
        }
        const uint32_t chgBefore = __atomic_load_n(&gChargerOnlineAtSleep, __ATOMIC_ACQUIRE);
        int rawOnline = 0;
        const bool haveRaw = (&opd2404_sleep_usbin_online_raw != nullptr) &&
                             opd2404_sleep_usbin_online_raw(&rawOnline);
        if (haveRaw) {
            const bool chgNow = (rawOnline != 0);
            if (chgNow != (chgBefore != 0)) {
                int confirm = 0;
                bool sampled = false;
                for (unsigned i = 0; i < 3 && !sampled; ++i) {
                    IODelay(500);
                    sampled = opd2404_sleep_usbin_online_raw(&confirm);
                }
                // 反向读数说明边沿抖动。总线暂不可用时保留首次插电事件，拔电仍需确认。
                if (sampled ? (confirm != 0) != chgNow : !chgNow) return 0;
                __atomic_store_n(&gChargerOnlineAtSleep, chgNow ? 1U : 0U, __ATOMIC_RELEASE);
            }
            if (!chgBefore && chgNow) {
                __atomic_store_n(&gWakeSource, kWakeCharger, __ATOMIC_RELEASE);
                return 1;
            }
            /* 空 USB-C 口双角色（DRP）翻转引起的无负载误唤醒过滤 */
            const bool usbBusy = (&opd2404_usb_device_enumerated != nullptr) && opd2404_usb_device_enumerated();
            if (!chgNow && !usbBusy) {
                __atomic_fetch_add(&gSpuriousUsb, 1U, __ATOMIC_RELAXED);
            }
            return 0;
        }
        /* 若 SPMI 只读观察通道不可用，绝不依赖深睡期冻结的 GLINK 缓存吞掉未知插电中断 */
        if (!maintenance && !chgBefore) {
            __atomic_store_n(&gWakeSource, kWakeCharger, __ATOMIC_RELEASE);
            return 1;
        }
        return 0;
    }
    if (intid == kBcastVirtIntid || intid == kBcastPhysIntid) {
        if (&opd2404_bcast_sleep_disarm) opd2404_bcast_sleep_disarm();
        return 1;
    }
    return 0;
}

void sleepRestore()
{
    opd2404_wdt_restore_guard();
    opd2404_sleep_rtc_disarm();
    gRtcArmed = false;
    gPrepared = false;
    if (&opd2404_bcast_sleep_disarm) opd2404_bcast_sleep_disarm();
    bool restored = true;
    if (gParked || gUfsParked) {
        // 冷返回可能跳过唤醒过滤。两条停放路径均须撤销投票并恢复磁盘。
        if (__atomic_load_n(&gWakeSource, __ATOMIC_ACQUIRE) == kWakeNone &&
            gButtonIrqRc == 0 && opd2404_power_button_irq_clear()) {
            __atomic_store_n(&gWakeSource, kWakePower, __ATOMIC_RELEASE);
        }
        if (opd2404_rpmh_program_sleep_wake(false) < 0) restored = false;
        if (gParked && !opd2404_ufs_sleep_unpark()) restored = false;
        if (gUfsParked && !opd2404_ufs_unpark()) restored = false;
        gParked = gUfsParked = false;
    }
    if (!restored || (&opd2404_ufs_sleep_ready && !opd2404_ufs_sleep_ready())) {
        ++gDiskFailures;
        __atomic_store_n(&opd2404_sleep_ready, 0, __ATOMIC_RELEASE);
    }
    if (gTlmm) {
        for (uint32_t i = 0; i < kGpioCount; ++i) {
            if (!pinUsable(i)) continue;
            if (gAsleepIntrCfg[i] != gSavedIntrCfg[i]) {
                *tlmmReg(i, kRegIntrCfg) = gSavedIntrCfg[i];
            }
        }
        __asm__ volatile("dsb sy" ::: "memory");
    }
    if (&opd2404_wdt_sleep_resume) {
        opd2404_wdt_sleep_resume();
    }
    const int32_t src = __atomic_load_n(&gWakeSource, __ATOMIC_ACQUIRE);
    if (src == kWakeHall) __atomic_fetch_add(&gHallWakes, 1U, __ATOMIC_RELAXED);
    if (src == kWakePower) __atomic_fetch_add(&gPowerWakes, 1U, __ATOMIC_RELAXED);
    if (src == kWakeCharger) __atomic_fetch_add(&gChargerWakes, 1U, __ATOMIC_RELAXED);
    if ((src == kWakePower || src == kWakeHall) && &opd2404_power_button_swallow) {
        opd2404_power_button_swallow();
    }
}

void sleepTick()
{
    __atomic_fetch_add(&gTickCount, 1U, __ATOMIC_RELAXED);
    if (&opd2404_wdt_sleep_tick) {
        opd2404_wdt_sleep_tick();
    }
    // CNTV 到期时补收丢失的 RTC 边沿，续期失败后保留定时等待。
    if (gRtcArmed && opd2404_sleep_rtc_fired()) {
        ++gAlarmTicks;
        gRtcArmed = opd2404_sleep_rtc_arm();
    }
    drainDoorbells();
}

const armcpu_sleep_board gBoard = {
    &sleepPrepare,
    &sleepShouldWake,
    &sleepRestore,
    kWakeSpis,
    static_cast<uint32_t>(sizeof(kWakeSpis) / sizeof(kWakeSpis[0])),
    &sleepTick,
    10U, // CNTV fallback if the RTC APID is unavailable or already owned.
};

bool prepareClients()
{
    gDisplayWasAwake = !(&opd2404_gop_asleep && opd2404_gop_asleep());
    __atomic_store_n(&gWifiSuspendStatus, 0, __ATOMIC_RELEASE);
    gAttempted = kUsbStep;
    if (&opd2404_usb_system_sleep && !opd2404_usb_system_sleep(true)) return false;
    if (&opd2404_camera_set_torch) {
        const int rc = opd2404_camera_set_torch(0);
        if (rc != 0 && rc != ENODEV) {
            IOLog("OPD2404 sleep: torch off failed (%d)\n", rc);
            return false;
        }
    }
    gAttempted = kCameraStep;
    if (!opd2404_camera_system_sleep(true)) return false;
    gAttempted = kAudioStep;
    if (!opd2404_audio_system_sleep(true)) return false;
    gAttempted = kSensorsStep;
    opd2404_sensors_system_sleep(true);
    gAttempted = kPencilStep;
    opd2404_pencil_system_sleep(true);
    gAttempted = kGlinkStep;
    if (!opd2404_glink_system_sleep(true)) return false;
    gAttempted = kWifiStep;
    if (&opd2404_wifi_system_will_sleep) {
        const int status = opd2404_wifi_system_will_sleep();
        __atomic_store_n(&gWifiSuspendStatus, status, __ATOMIC_RELEASE);
        if (status) {
            IOLog("OPD2404 sleep: wireless suspend failed (%d)\n", status);
            return false;
        }
    }
    gAttempted = kIdleStep;
    if (&opd2404_cpu_idle_set_sleep_pause) opd2404_cpu_idle_set_sleep_pause(true);
    gAttempted = kDisplayStep;
    if (gDisplayWasAwake && &opd2404_display_sleep_request) opd2404_display_sleep_request(true);
    gAttempted = kGpuStep;
    return !&opd2404_gpu_system_sleep || opd2404_gpu_system_sleep(true);
}

void restoreClients(bool slept)
{
    const SleepStep step = gAttempted;
    const bool prepared = gClientsReady;
    gAttempted = kNoStep;
    gClientsReady = false;
    if (step == kNoStep) return;
    bool ok = true;
    if (step >= kGpuStep && &opd2404_gpu_system_sleep && !opd2404_gpu_system_sleep(false)) {
        // Only treat GPU restore failure as fatal when GPU sleep preparation actually completed.
        if (slept || prepared) ok = false;
    }
    // Defer display unblank until all non-display clients finish restoring and gSystemSleeping clears.
    if (!slept && step >= kDisplayStep && gDisplayWasAwake)
        gNeedDisplayRestore = true;
    if (step >= kIdleStep && &opd2404_cpu_idle_set_sleep_pause) opd2404_cpu_idle_set_sleep_pause(false);
    if (step >= kWifiStep && &opd2404_wifi_system_will_sleep && &opd2404_wifi_system_did_wake)
        opd2404_wifi_system_did_wake(slept);
    if (step >= kGlinkStep && !opd2404_glink_system_sleep(false)) ok = false;
    if (step >= kPencilStep) opd2404_pencil_system_sleep(false);
    if (step >= kSensorsStep) opd2404_sensors_system_sleep(false);
    if (step >= kAudioStep && !opd2404_audio_system_sleep(false)) ok = false;
    if (step >= kCameraStep && !opd2404_camera_system_sleep(false)) ok = false;
    if (step >= kUsbStep && &opd2404_usb_system_sleep && !opd2404_usb_system_sleep(false)) ok = false;
    if (!ok) {
        gClientRestoreFailed = true;
        __atomic_add_fetch(&gRestoreFailures, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&opd2404_sleep_ready, 0, __ATOMIC_RELEASE);
        IOLog("OPD2404 sleep: client restore incomplete, disabling further sleep\n");
    }
}

IOReturn sleepWakeInterest(void *, void *, natural_t message, IOService *, void *, vm_size_t)
{
    IOPMrootDomain *root = IOService::getPMRootDomain();
    switch (message) {
    case kIOMessageSystemWillSleep:
        if (__atomic_exchange_n(&gSystemSleeping, 1U, __ATOMIC_SEQ_CST)) break;
        __atomic_fetch_add(&gWillSleepMsgs, 1U, __ATOMIC_RELAXED);
        __atomic_fetch_add(&gSleepEpoch, 1U, __ATOMIC_ACQ_REL);
        __atomic_store_n(&gPendingWakePressEpoch, 0U, __ATOMIC_RELEASE);
        __atomic_store_n(&gPendingWifiWakeEpoch, 0U, __ATOMIC_RELEASE);
        __atomic_store_n(&gWifiWakeReportedEpoch, 0U, __ATOMIC_RELEASE);
        gClientsReady = false;
        gNeedDisplayRestore = false;
        if (!gClientRestoreFailed) gClientsReady = prepareClients();
        __atomic_store_n(&gFailedClient, gClientsReady ? 0u : unsigned(gAttempted), __ATOMIC_RELEASE);
        if (!gClientsReady) restoreClients(false);
        else if (gButtonIrqRc == 0) {
            // Clear any stale awake PON/Arbiter latch (e.g. from pressing the power
            // button to turn off the screen) BEFORE unmasking SPI 513, otherwise
            // unmasking fires buttonAwake() immediately and self-wakes sleep.
            (void)opd2404_power_button_irq_clear();
            (void)armcpu_spi_mask(kSpmiPeriphIntid, false);
        }
        break;
    case kIOMessageSystemWillNotSleep:
        if (&opd2404_wdt_s2idle_resume) opd2404_wdt_s2idle_resume();
        if (&opd2404_wdt_sleep_resume) opd2404_wdt_sleep_resume();
        restoreClients(false);
        __atomic_store_n(&gSystemSleeping, 0U, __ATOMIC_RELEASE);
        if (gNeedDisplayRestore) {
            gNeedDisplayRestore = false;
            if (&opd2404_display_sleep_request) opd2404_display_sleep_request(false);
        }
        if (opd2404_bt_system_wake) {
            opd2404_bt_system_wake();
        }
        break;
    case kIOMessageSystemWillRestart:
    case kIOMessageSystemWillPowerOff:
        if (&opd2404_dp_system_shutdown) opd2404_dp_system_shutdown();
        break;
    case kIOMessageSystemWillPowerOn: {
        const int32_t src = __atomic_load_n(&gWakeSource, __ATOMIC_ACQUIRE);
        const uint32_t faultReason = __atomic_load_n(&s2LastFaultReason, __ATOMIC_ACQUIRE);
        if (root && (src != kWakeNone || faultReason != 0u)) {
            const char *reason = (src == kWakeHall) ? "OPD2404 Hall Lid"
                               : (src == kWakeCharger) ? "OPD2404 Charger Plug"
                               : (src == kWakeWifi) ? "OPD2404 WiFi WoW"
                               : (src == kWakePower) ? "OPD2404 Power Button"
                                                     : "OPD2404 S2idle Fault";
            root->claimSystemWakeEvent(root, kWakeEventSource, reason);
            // Promote explicit user/WoW wake events out of DarkWake immediately instead
            // of waiting for background maintenance tasks or looping in DarkWake.
            if (src == kWakePower || src == kWakeHall || src == kWakeWifi) {
                if (src == kWakeWifi) {
                    const uint32_t ep = __atomic_load_n(&gSleepEpoch, __ATOMIC_ACQUIRE);
                    if (ep != 0u) __atomic_store_n(&gWifiWakeReportedEpoch, ep, __ATOMIC_RELEASE);
                    if (&opd2404_wifi_wow_kick_worker) opd2404_wifi_wow_kick_worker();
                }
                root->requestUserActive(root, reason);
            }
        }
        break;
    }
    case kIOMessageSystemHasPoweredOn: {
        __atomic_fetch_add(&gHasPoweredOnMsgs, 1U, __ATOMIC_RELAXED);
        if (&opd2404_wdt_s2idle_resume) {
            opd2404_wdt_s2idle_resume();
        }
        if (&opd2404_wdt_sleep_resume) {
            opd2404_wdt_sleep_resume();
        }
        const bool prepared = gClientsReady;
        gNeedDisplayRestore = false;
        restoreClients(prepared);
        const bool lidClosed = (&opd2404_sensors_refresh_hall_on_wake != nullptr)
            ? (opd2404_sensors_refresh_hall_on_wake() != 0)
            : ((&opd2404_sensors_hall_closed != nullptr) && opd2404_sensors_hall_closed() != 0);
        const int32_t src = __atomic_load_n(&gWakeSource, __ATOMIC_ACQUIRE);
        // Display requests may synchronously enter DP AUX. All clients,
        // including the USB clock checks, must finish before opening this gate.
        __atomic_store_n(&gSystemSleeping, 0U, __ATOMIC_RELEASE);
        const bool clamshell = lidClosed && opd2404_clamshell_eligible();
        const bool keepDark = lidClosed && !clamshell &&
                              src != kWakeHall && src != kWakePower;
        if (clamshell) {
            const uint32_t prevClamshell = __atomic_exchange_n(&gClamshellActive, 1U, __ATOMIC_ACQ_REL);
            if (prevClamshell == 0U) {
                __atomic_fetch_add(&gClamshellEntries, 1U, __ATOMIC_RELAXED);
            }
            if (&opd2404_internal_panel_sleep_request &&
                (!&opd2404_gop_asleep || !opd2404_gop_asleep())) {
                opd2404_internal_panel_sleep_request(true);
            }
            if (&opd2404_external_dp_sleep_request) {
                opd2404_external_dp_sleep_request(false);
            }
        } else {
            if (__atomic_load_n(&gClamshellActive, __ATOMIC_ACQUIRE) != 0U) {
                __atomic_store_n(&gClamshellActive, 0U, __ATOMIC_RELEASE);
            }
            if (keepDark) {
                if (&opd2404_display_sleep_request) {
                    opd2404_display_sleep_request(true);
                }
            } else if (&opd2404_display_sleep_request && (!&opd2404_gop_asleep || opd2404_gop_asleep())) {
                opd2404_display_sleep_request(false);
            }
        }
        if (root && !keepDark) {
            root->requestUserActive(root, src == kWakeHall ? "OPD2404 Hall Lid" :
                                         (src == kWakeCharger ? "OPD2404 Charger Plug" :
                                         (src == kWakePower ? "OPD2404 Power Button" :
                                         (src == kWakeWifi ? "OPD2404 WiFi WoW" : "OPD2404 PlatformWake"))));
        }
        if (opd2404_bt_system_wake) {
            opd2404_bt_system_wake();
        }
        break;
    }
    default:
        break;
    }
    return kIOReturnSuccess;
}

// ArmCpu keeps only those wake lines on during the sleep that were on before, and nothing else uses the power key's. Awake it is not
// expected: the handler turns it off, and the next sleep turns it on again. A press while the system is going to sleep latches
// gPendingWakePressEpoch so prepareWait() never silently drops a short press in the SystemWillSleep -> IOCPUSleepKernel window.
void buttonAwake(void *)
{
    static uint32_t taken;
    __atomic_store_n(&gLastButtonIrqCpu, static_cast<int32_t>(ml_get_cpu_number_local()), __ATOMIC_RELEASE);
    const bool cleared = opd2404_power_button_irq_clear();
    if (__atomic_load_n(&gSystemSleeping, __ATOMIC_ACQUIRE)) {
        if (cleared) {
            const uint32_t ep = __atomic_load_n(&gSleepEpoch, __ATOMIC_ACQUIRE);
            __atomic_store_n(&gPendingWakePressEpoch, ep, __ATOMIC_RELEASE);
        }
        if (++taken > 1000U) {
            taken = 0;
            (void)armcpu_spi_mask(kSpmiPeriphIntid, true);
        }
    } else {
        taken = 0;
        (void)armcpu_spi_mask(kSpmiPeriphIntid, true);
    }
}

void armButtonInterrupt()
{
    if (!&armcpu_spi_attach || !&armcpu_spi_mask || !&opd2404_power_button_irq_arm || !&opd2404_power_button_irq_clear) return;
    int rc = -1;
    for (unsigned i = 0; i < 120 && rc == -1; ++i) {
        rc = opd2404_power_button_irq_arm(); // -1: the button driver is not up yet
        if (rc == -1) IOSleep(250);
    }
    if (rc == 0) {
        opd2404_power_button_irq_clear();
        const IOReturn attached = armcpu_spi_attach(kSpmiPeriphIntid, false, &buttonAwake, nullptr, nullptr, nullptr);
        if (attached != kIOReturnSuccess) rc = -100;
    }
    __atomic_store_n(&gButtonIrqRc, rc, __ATOMIC_RELEASE);
}

void configureM1();
void armSleepTraceIfRequested();

void initWorker(void *, wait_result_t)
{
    configureM1();
    thread_set_thread_name(current_thread(), "caihong-sleep");

    PE_parse_boot_argn("deep-sleep", &gDeepSleepMode, sizeof(gDeepSleepMode));
    unsigned enabled = 1U;
    PE_parse_boot_argn("platform-sleep", &enabled, sizeof(enabled));
    unsigned noSleep = 0;
    PE_parse_boot_argn("opd2404-no-sleep", &noSleep, sizeof(noSleep));
    if (enabled == 0U || noSleep) {
        __atomic_store_n(&gStage, -10, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
        return;
    }

    if (!&armcpu_sleep_register) {
        __atomic_store_n(&gStage, -1, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
        return;
    }

    OSSharedPtr<IOMemoryDescriptor> desc(
        IOMemoryDescriptor::withPhysicalAddress(
            kTlmmBase, static_cast<IOByteCount>(kGpioCount) * kGpioStride, kIODirectionInOut),
        OSNoRetain);
    if (desc) {
        gTlmmMap = OSSharedPtr<IOMemoryMap>(desc->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
    }
    gTlmm = gTlmmMap ? static_cast<uintptr_t>(gTlmmMap->getVirtualAddress()) : 0;
    if (!gTlmm) {
        __atomic_store_n(&gStage, -2, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
        return;
    }

    int rc = -1;
    for (unsigned i = 0; i <= 240; ++i) {
        rc = armcpu_sleep_register(&gBoard);
        if (rc == 0) break;
        IOSleep(250);
    }
    __atomic_store_n(&gRegRc, rc, __ATOMIC_RELEASE);
    if (rc != 0) {
        __atomic_store_n(&gStage, -3, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
        return;
    }

    armButtonInterrupt();

    IONotifier *notifier = nullptr;
    for (unsigned i = 0; i <= 240 && !notifier; ++i) {
        if (IOService::getPMRootDomain()) {
            notifier = registerSleepWakeInterest(&sleepWakeInterest, nullptr, nullptr);
        }
        if (!notifier) IOSleep(250);
    }
    if (!notifier) {
        __atomic_store_n(&gStage, -4, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
        return;
    }

    if (&opd2404_rpmh_prepare_sleep_cx) {
        opd2404_rpmh_prepare_sleep_cx();
    }
    gIpccMap = sleepMap(0x00406000, 0x1000, false);
    gSmemMap = sleepMap(0x81d00000, 0x200000, true);
    gIpcc = gIpccMap ? reinterpret_cast<volatile uint32_t *>(gIpccMap->getVirtualAddress()) : nullptr;
    gRtcAvailable = opd2404_sleep_rtc_init();
    if (&opd2404_ufs_sleep_ready) {
        for (unsigned i = 0; i < 240 && !opd2404_ufs_sleep_ready(); ++i) IOSleep(250);
    }
    if (!gIpcc || !&armcpu_sleep_is_enabled || !armcpu_sleep_is_enabled() ||
        !&opd2404_ufs_sleep_park || !&opd2404_ufs_sleep_unpark || !&opd2404_ufs_sleep_ready ||
        !opd2404_ufs_sleep_ready() || !opd2404_rpmh_sleep_ready() ||
        !&opd2404_rpmh_program_sleep_wake || !&opd2404_wdt_sleep_ready || !&opd2404_wdt_sleep_prepare ||
        !&opd2404_wdt_sleep_tick || !&opd2404_wdt_sleep_resume) {
        __atomic_store_n(&gStage, -5, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
        return;
    }
    __atomic_store_n(&opd2404_sleep_ready, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&gStage, 2, __ATOMIC_RELEASE);
    armSleepTraceIfRequested();
    // Note: 0x0b220000 (qcom,pineapple-pdc) is EL2/TZ stage-2 protected under Gunyah;
    // ABL/QTEE already enables PDC pin 1 (SPMI INTID 513) and TLMM wake-up paths.

    // Optional one-shot self-test triggered when boot-arg slp=<sec> or opd2404-sleep-selftest=<sec> is set.
    unsigned selfTestSec = 0U;
    if (!PE_parse_boot_argn("slp", &selfTestSec, sizeof(selfTestSec))) {
        (void)PE_parse_boot_argn("opd2404-sleep-selftest", &selfTestSec, sizeof(selfTestSec));
    }
    if (selfTestSec >= 2U && selfTestSec <= 60U) {
        IOSleep(75000);
        if (&armcpu_sleep_set_wake_after) {
            armcpu_sleep_set_wake_after(selfTestSec);
        }
        if (auto *root = IOService::getPMRootDomain()) {
            root->receivePowerNotification(kIOPMSleepNow);
        }
        IOSleep(45000);
        if (&armcpu_sleep_stats && armcpu_sleep_stats.entries == 0U &&
            __atomic_load_n(&gHasPoweredOnMsgs, __ATOMIC_ACQUIRE) == 0U &&
            &opd2404_pmic_sw_hard_reset) {
            opd2404_pmic_sw_hard_reset();
        }
    }

    thread_terminate(current_thread());
}

} // namespace

#include "PadS2Idle.inc"

// Called on the boot core after the other CPUs stop, immediately before PSCI.
// Never drop CX with a live link, a failed Wi-Fi suspend or missing restore hooks.
extern "C" bool opd2404_deep_sleep_ready(void)
{
    if (!gParked && !gUfsParked && gDeepSleepMode == 1U && gClientsReady &&
        __atomic_load_n(&opd2404_sleep_ready, __ATOMIC_ACQUIRE) &&
        &opd2404_wdt_sleep_ready && opd2404_wdt_sleep_ready() &&
        (!&opd2404_gop_asleep || opd2404_gop_asleep()) &&
        (!&opd2404_gpu_sleep_ready || opd2404_gpu_sleep_ready()) &&
        (!&opd2404_usb_sleep_ready || opd2404_usb_sleep_ready()) &&
        !__atomic_load_n(&gWifiSuspendStatus, __ATOMIC_ACQUIRE) &&
        &opd2404_rpmh_program_sleep_wake && &opd2404_ufs_park && &opd2404_ufs_unpark && opd2404_ufs_park()) {
        const int commands = opd2404_rpmh_program_sleep_wake(true);
        __atomic_store_n(&gLastRpmhTcsCmds, commands, __ATOMIC_RELEASE);
        if (commands > 0) {
            gUfsParked = true;
            return true;
        }
        const int cleared = opd2404_rpmh_program_sleep_wake(false);
        if (!opd2404_ufs_unpark() || cleared < 0) {
            ++gDiskFailures;
            __atomic_store_n(&opd2404_sleep_ready, 0, __ATOMIC_RELEASE);
        }
    }
    __atomic_fetch_add(&gDeepRefused, 1U, __ATOMIC_RELAXED);
    return false;
}

extern "C" bool opd2404_clamshell_eligible(void)
{
    const bool extDpReady = (&opd2404_dp_is_ready != nullptr) && opd2404_dp_is_ready();
    return extDpReady && readChargerOnline();
}

extern "C" void opd2404_clamshell_reevaluate(void)
{
    if (__atomic_load_n(&gClamshellActive, __ATOMIC_ACQUIRE) != 0U && !opd2404_clamshell_eligible()) {
        __atomic_store_n(&gClamshellActive, 0U, __ATOMIC_RELEASE);
        if (&opd2404_gop_asleep && opd2404_gop_asleep() && &opd2404_external_dp_sleep_request) {
            opd2404_external_dp_sleep_request(true);
        } else if (&opd2404_display_sleep_request) {
            opd2404_display_sleep_request(true);
        }
    }
}

extern "C" void opd2404_handle_lid_state(bool closed)
{
    if (closed) {
        if (opd2404_clamshell_eligible()) {
            __atomic_store_n(&gClamshellActive, 1U, __ATOMIC_RELEASE);
            __atomic_fetch_add(&gClamshellEntries, 1U, __ATOMIC_RELAXED);
            if (&opd2404_internal_panel_sleep_request) {
                opd2404_internal_panel_sleep_request(true);
            }
            return;
        }
        __atomic_store_n(&gClamshellActive, 0U, __ATOMIC_RELEASE);
        if (&opd2404_display_sleep_request) {
            opd2404_display_sleep_request(true);
        }
        return;
    }
    const uint32_t wasClamshell = __atomic_exchange_n(&gClamshellActive, 0U, __ATOMIC_ACQ_REL);
    if (wasClamshell && &opd2404_internal_panel_sleep_request) {
        opd2404_internal_panel_sleep_request(false);
        return;
    }
    if (&opd2404_display_sleep_request) {
        opd2404_display_sleep_request(false);
    }
}

extern "C" bool opd2404_system_sleep_in_progress(void)
{
    return __atomic_load_n(&gSystemSleeping, __ATOMIC_SEQ_CST) != 0U;
}

extern "C" void opd2404_sleep_start(void)
{
    uint32_t expected = 0U;
    if (!__atomic_compare_exchange_n(&gStartOnce, &expected, 1U, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return;
    }
    __atomic_store_n(&gStage, 1, __ATOMIC_RELEASE);
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(initWorker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        __atomic_store_n(&gStage, -5, __ATOMIC_RELEASE);
    }
}

extern "C" int opd2404_sleep_trigger_timed(int seconds)
{
    if (__atomic_load_n(&gStage, __ATOMIC_ACQUIRE) != 2 ||
        !__atomic_load_n(&opd2404_sleep_ready, __ATOMIC_ACQUIRE)) return -19;
    if (seconds < 0 || seconds > 3600) return -22;
    if (seconds > 0 && &armcpu_sleep_set_wake_after) {
        armcpu_sleep_set_wake_after(static_cast<uint32_t>(seconds));
    }
    auto *root = IOService::getPMRootDomain();
    if (!root) return -19;
    root->receivePowerNotification(kIOPMSleepNow);
    return 0;
}

extern "C" unsigned opd2404_sleep_report(char *out, size_t size)
{
    if (!out || size == 0) return 0;
    uint64_t hz = 19200000ULL;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    if (!hz) hz = 19200000ULL;

    const bool armEn = (&armcpu_sleep_is_enabled != nullptr) ? armcpu_sleep_is_enabled() : false;
    const uint32_t wakeAfter = (&armcpu_sleep_get_wake_after != nullptr) ? armcpu_sleep_get_wake_after() : 0U;
    const uint32_t pmrdDis = (&opd2404_pmrd_sleep_disabled_get != nullptr) ? opd2404_pmrd_sleep_disabled_get() : 99U;

    uint32_t phase = 0, entries = 0, spurious = 0, lastInt = 0, lastReason = 0;
    uint32_t cpuOffFail = 0, masked = 0, ticks = 0, unarmed = 0;
    uint64_t asleepMs = 0;
    if (&armcpu_sleep_stats) {
        phase = armcpu_sleep_stats.phase;
        entries = armcpu_sleep_stats.entries;
        spurious = armcpu_sleep_stats.spurious;
        lastInt = armcpu_sleep_stats.last_intid;
        lastReason = armcpu_sleep_stats.last_reason;
        cpuOffFail = armcpu_sleep_stats.cpu_off_failures;
        masked = armcpu_sleep_stats.masked;
        ticks = armcpu_sleep_stats.ticks;
        unarmed = armcpu_sleep_stats.unarmed;
        asleepMs = (armcpu_sleep_stats.asleep_ticks * 1000ULL) / hz;
    }

    uint32_t aosdCnt = 0, cxsdCnt = 0;
    uint64_t aosdMs = 0, cxsdMs = 0;
    if (&opd2404_rpmh_sleep_stats_read) {
        (void)opd2404_rpmh_sleep_stats_read(&aosdCnt, &aosdMs, &cxsdCnt, &cxsdMs);
    }

    const int n = snprintf(out, size,
        "OPD2404 sleep: stage=%d reg_rc=%d armcpu_en=%u pmrd_disabled=%u wake_after_s=%u "
        "will_sleep=%u has_woken=%u prep=%u hall_wakes=%u pwr_wakes=%u chg_wakes=%u "
        "spur_hall=%u spur_usb=%u clamshell=%u(%u) ticks=%u "
        "wifi_suspend=%d rpmh_tcs=%d button_irq=%d/%u pdc=(ver=0x%x,en0=0x%x)\n"
        "  armcpu: phase=%u entries=%u asleep_ms=%llu last_intid=%u last_reason=%u "
        "spurious=%u masked=%u ticks=%u unarmed=%u cpu_off_fail=%u "
        "deep=(mode=%u,cold=%u,warm=%u,refused=%u,rc=%d)\n"
        "  rpmh_sleep: aosd(cnt=%u,acc_ms=%llu) cxsd(cnt=%u,acc_ms=%llu)\n",
        __atomic_load_n(&gStage, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gRegRc, __ATOMIC_ACQUIRE),
        armEn ? 1U : 0U,
        pmrdDis,
        wakeAfter,
        __atomic_load_n(&gWillSleepMsgs, __ATOMIC_RELAXED),
        __atomic_load_n(&gHasPoweredOnMsgs, __ATOMIC_RELAXED),
        __atomic_load_n(&gSleepCount, __ATOMIC_RELAXED),
        __atomic_load_n(&gHallWakes, __ATOMIC_RELAXED),
        __atomic_load_n(&gPowerWakes, __ATOMIC_RELAXED),
        __atomic_load_n(&gChargerWakes, __ATOMIC_RELAXED),
        __atomic_load_n(&gSpuriousHall, __ATOMIC_RELAXED),
        __atomic_load_n(&gSpuriousUsb, __ATOMIC_RELAXED),
        __atomic_load_n(&gClamshellActive, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gClamshellEntries, __ATOMIC_RELAXED),
        __atomic_load_n(&gTickCount, __ATOMIC_RELAXED),
        __atomic_load_n(&gWifiSuspendStatus, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gLastRpmhTcsCmds, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gButtonIrqRc, __ATOMIC_ACQUIRE), __atomic_load_n(&gButtonIrqs, __ATOMIC_RELAXED),
        gPdcVer, gPdcEn0,
        phase, entries, static_cast<unsigned long long>(asleepMs),
        lastInt, lastReason, spurious, masked, ticks, unarmed, cpuOffFail,
        gDeepSleepMode,
        (&armcpu_deep_sleep_cold ? __atomic_load_n(&armcpu_deep_sleep_cold, __ATOMIC_RELAXED) : 0U),
        (&armcpu_deep_sleep_warm ? __atomic_load_n(&armcpu_deep_sleep_warm, __ATOMIC_RELAXED) : 0U),
        __atomic_load_n(&gDeepRefused, __ATOMIC_RELAXED),
        (&armcpu_deep_sleep_last_rc ? __atomic_load_n(&armcpu_deep_sleep_last_rc, __ATOMIC_RELAXED) : 0),
        aosdCnt, static_cast<unsigned long long>(aosdMs),
        cxsdCnt, static_cast<unsigned long long>(cxsdMs));
    if (n < 0 || static_cast<size_t>(n) >= size) return 0;
    size_t used = n;
    auto append = [&](int len) { if (len > 0) used += size_t(len) < size-used ? size_t(len) : size-used-1; };
    append(snprintf(out+used, size-used, "  ready=%d veto=%u disk_fail=%u ipcc=%u rtc=%u restore_fail=%u\n",
        __atomic_load_n(&opd2404_sleep_ready,__ATOMIC_ACQUIRE),gAborted,gDiskFailures,gDoorbells,gAlarmTicks,
        __atomic_load_n(&gRestoreFailures, __ATOMIC_RELAXED)));
    if (m1Mode) append(snprintf(out + used, size - used,
        "  m1 gen=%u phase=%u result=%u parked=%#x frozen=%#x returned=%#x wait_us=%llu\n",
        m1.load(m1.generation), m1.load(m1.phase), m1.load(m1.result), m1.load(m1.parked),
        m1.load(m1.frozen), m1.load(m1.returned), __atomic_load_n(&m1.waitUs,__ATOMIC_ACQUIRE)));
    if (m1Mode) append(snprintf(out + used, size - used,
        "  m1_gate mode=%u exp=%u ms=%u cap=%u blocked=%#x last=%#x usb=%#x client=%u online=%#x step=%u rtc_available=%u c4mask=%#x ufs_park=%u\n",
        m1Mode, m1Experiment, m1Duration, m1StageCap, m1Blockers(m1Mode), m1.load(m1LastDeny),
        &opd2404_usb_m1_blockers ? opd2404_usb_m1_blockers() : ~0u,
        m1.load(gFailedClient), m1.load(m1Hardware.onlineMask), m1.load(m1Hardware.failedStep),
        unsigned(gRtcAvailable), s2C4MaskCfg, s2UseUfsPark));
    if (m1Experiment >= 2u) {
        uint32_t c4Att = 0, c4Cold = 0, c4Warm = 0, c4Err = 0;
        for (unsigned c = 0; c < 8u; ++c) {
            c4Att += __atomic_load_n(&s2C4Att[c], __ATOMIC_RELAXED);
            c4Cold += __atomic_load_n(&s2C4Cold[c], __ATOMIC_RELAXED);
            c4Warm += __atomic_load_n(&s2C4Warm[c], __ATOMIC_RELAXED);
            c4Err += __atomic_load_n(&s2C4Err[c], __ATOMIC_RELAXED);
        }
        append(snprintf(out + used, size - used,
            "  s2_depth cyc=%u asleep_ms=%llu wake_intid=%u spur=%u ticks=%u wifi_wakes=%u(g96=%u) "
            "c4=(att=%u,cold=%u,warm=%u,err=%u) d4=(att=%u,cold=%u,warm=%u,denied=%u) "
            "sec_fb=%u boot_fb=%u drains=%u bcast=%u ppi27=%u\n",
            __atomic_load_n(&s2Cycles, __ATOMIC_RELAXED),
            static_cast<unsigned long long>(__atomic_load_n(&s2TotalAsleepUs, __ATOMIC_RELAXED) / 1000ULL),
            __atomic_load_n(&s2LastWakeIntid, __ATOMIC_RELAXED),
            __atomic_load_n(&s2SpuriousIrqs, __ATOMIC_RELAXED),
            __atomic_load_n(&s2MaintTicks, __ATOMIC_RELAXED),
            __atomic_load_n(&s2WifiWakes, __ATOMIC_RELAXED),
            __atomic_load_n(&s2Gpio96Wakes, __ATOMIC_RELAXED),
            c4Att, c4Cold, c4Warm, c4Err,
            __atomic_load_n(&s2D4Att, __ATOMIC_RELAXED),
            __atomic_load_n(&s2D4Cold, __ATOMIC_RELAXED),
            __atomic_load_n(&s2D4Warm, __ATOMIC_RELAXED),
            __atomic_load_n(&s2D4Denied, __ATOMIC_RELAXED),
            __atomic_load_n(&s2SecWfiFallbacks, __ATOMIC_RELAXED),
            __atomic_load_n(&s2BootWfiFallbacks, __ATOMIC_RELAXED),
            __atomic_load_n(&s2SecLocalDrains, __ATOMIC_RELAXED),
            __atomic_load_n(&s2BcastTicks, __ATOMIC_RELAXED),
            __atomic_load_n(&s2Ppi27Ticks, __ATOMIC_RELAXED)));
        append(snprintf(out + used, size - used,
            "  s2_ctrl direct=%u latch=%u storm=%u(id=%u) ipcc=%u rescue=%u(cfg=%us) wdt_err=%u "
            "q=(tot=%u,fail=%u,us=%llu) fault=%u prep_fail=%u pre=(hppir=%u,pend=0x%x,bist=%u) late=0x%x tb_delta=%llu cnt_delta=%llu\n",
            __atomic_load_n(&s2WakeDirectIrq, __ATOMIC_RELAXED),
            __atomic_load_n(&s2WakeLatchFallback, __ATOMIC_RELAXED),
            __atomic_load_n(&s2StormExits, __ATOMIC_RELAXED),
            __atomic_load_n(&s2LastStormIntid, __ATOMIC_ACQUIRE),
            __atomic_load_n(&s2IpccDrains, __ATOMIC_RELAXED),
            __atomic_load_n(&s2RescueExits, __ATOMIC_RELAXED),
            s2RescueSec,
            __atomic_load_n(&s2WdtErrors, __ATOMIC_RELAXED),
            __atomic_load_n(&s2TotalQuantums, __ATOMIC_RELAXED),
            __atomic_load_n(&s2QuantumFails, __ATOMIC_RELAXED),
            static_cast<unsigned long long>(__atomic_load_n(&s2LastQuantumUs, __ATOMIC_ACQUIRE)),
            __atomic_load_n(&s2LastFaultReason, __ATOMIC_ACQUIRE),
            __atomic_load_n(&s2PrepFailStep, __ATOMIC_ACQUIRE),
            __atomic_load_n(&s2LastPreClearHppir, __ATOMIC_ACQUIRE),
            __atomic_load_n(&s2LastPreClearPend, __ATOMIC_ACQUIRE),
            __atomic_load_n(&s2LastPreClearBcast, __ATOMIC_ACQUIRE),
            __atomic_load_n(&s2LateMissingMask, __ATOMIC_ACQUIRE),
            static_cast<unsigned long long>(__atomic_load_n(&s2TimebaseDeltaTicks, __ATOMIC_ACQUIRE)),
            static_cast<unsigned long long>(__atomic_load_n(&s2SleepCntvctDelta, __ATOMIC_ACQUIRE))));
    }
    if (&opd2404_s2idle_gic_probe_spi) {
        int32_t cpu513 = -1;
        uint64_t r513 = 0;
        uint32_t p513 = 0, fl513 = 0;
        uint8_t ponRt = 0, ponLat = 0;
        uint32_t arbR = 0, chSts = 0;
        if (&opd2404_power_button_pon_diag) {
            opd2404_power_button_pon_diag(&ponRt, &ponLat, &arbR, &chSts);
        }
        if (opd2404_s2idle_gic_probe_spi(kSpmiPeriphIntid, &cpu513, &r513, &p513, &fl513)) {
            append(snprintf(out + used, size - used,
                "  spi513 cpu=%d router=0x%llx prio=0x%02x fl=0x%x btn_cpu=%d pon=(rt=0x%02x,lat=0x%02x,arb=%u,ch=0x%x)\n",
                cpu513, static_cast<unsigned long long>(r513), p513, fl513,
                __atomic_load_n(&gLastButtonIrqCpu, __ATOMIC_ACQUIRE),
                ponRt, ponLat, arbR, chSts));
        }
    }
    if (gSmemMap) {
        const struct { const char *name; uint16_t host, item; } parts[] = {
            {"modem",1,605},{"wpss",13,605},{"adsp",2,606},{"cdsp",5,607},
            {"slpi",3,608},{"gpu",0,609},{"display",0,610},{"apss",0,631}
        };
        auto *base = reinterpret_cast<volatile uint8_t *>(gSmemMap->getVirtualAddress());
        uint64_t now;
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(now));
        for (const auto &p : parts) {
            uint32_t at = 0, len = 0;
            PadSmemStats st{};
            if (!opd2404_smem_sleep_item(base,p.host,p.item,&at,&len) ||
                at >= 0x200000 || len > 0x200000-at || !padSmemDecode(base+at,len,now,&st)) continue;
            append(snprintf(out+used, size-used, "  smem %s cnt=%u acc_ms=%llu\n",
                p.name, st.count, static_cast<unsigned long long>(st.ticks/19200)));
        }
    }
    if (&opd2404_ufs_park_report && used < size) {
        used += opd2404_ufs_park_report(out + used, size - used);
    }
    return static_cast<unsigned>(used);
}

extern "C" void opd2404_sleep_request_wifi_wake(void)
{
    const uint32_t ep = __atomic_load_n(&gSleepEpoch, __ATOMIC_ACQUIRE);
    __atomic_store_n(&gWakeSource, kWakeWifi, __ATOMIC_RELEASE);
    if (ep != 0u && __atomic_load_n(&gSystemSleeping, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_store_n(&gPendingWifiWakeEpoch, ep, __ATOMIC_RELEASE);
    }
    if (ep != 0u && __atomic_exchange_n(&gWifiWakeReportedEpoch, ep, __ATOMIC_ACQ_REL) == ep) {
        return;
    }
    if (auto *root = IOService::getPMRootDomain()) {
        root->requestUserActive(root, "OPD2404 WiFi WoW");
    }
}

extern "C" bool opd2404_sleep_can_wait() { return gPrepared; }
extern "C" bool opd2404_sleep_can_collapse() { return gPrepared && gParked && gRtcArmed; }
