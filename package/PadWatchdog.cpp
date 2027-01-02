// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "OriginalWatchdogABI.h"
#include "PadGunyahWatchdog.h"
#include "PadUsbWakePolicy.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSSharedPtr.h>
#include <IOKit/IOKitKeysPrivate.h>
#include <IOKit/IOUserClient.h>
#include <kern/thread.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
kern_return_t OSKextLoadKextWithIdentifier(const char *);
void pad_watchdog_static_init(void) __asm__("__GLOBAL__sub_I_PadWatchdog.cpp");
int opd2404_watchdog_service_state;
int opd2404_watchdog_boot_stage = -1;
uint64_t opd2404_watchdog_last_extend_tick = 0;
uint32_t opd2404_watchdog_extend_count = 0;
uint32_t opd2404_watchdog_disable_count = 0;
uint32_t opd2404_watchdog_userspace_armed = 0;
extern volatile int opd2404_watchdog_force_freeze __attribute__((weak_import));
}

static uint32_t gPadGunyahProbed = 0;
static uint32_t gPadGunyahAvailable = 0;

class PadWatchdog final : public IOWatchdog {
    OSDeclareDefaultStructors(PadWatchdog)

    uint64_t diagnosticDeadline = 0;

public:
    bool start(IOService *provider) override
    {
        const uint64_t frequency = PadGunyahWatchdog::frequency();
        if (!frequency || frequency > UINT32_MAX)
            return false;
        // watchdogd locates the board's boot-stage recorder by this registry ABI.
        if (!setProperty("IOPMUPrimary", 1ULL, 32))
            return false;
        diagnosticDeadline = PadGunyahWatchdog::counter() + PadGunyahWatchdog::diagnosticWindowSeconds() * frequency;
        return IOWatchdog::start(provider, 0, 0);
    }

    IOReturn setProperties(OSObject *properties) override
    {
        auto *dictionary = OSDynamicCast(OSDictionary, properties);
        if (!dictionary || dictionary->getCount() != 1)
            return kIOReturnUnsupported;
        auto *stage = OSDynamicCast(OSNumber, dictionary->getObject("IOPMUBootStage"));
        if (!stage || stage->unsigned64BitValue() > UINT8_MAX)
            return kIOReturnBadArgument;
        if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator))
            return kIOReturnNotPrivileged;
        const unsigned value = stage->unsigned32BitValue();
        if (!setProperty("IOPMUBootStage", value, 32))
            return kIOReturnNoMemory;
        __atomic_store_n(&opd2404_watchdog_last_extend_tick, PadGunyahWatchdog::counter(), __ATOMIC_RELEASE);
        __atomic_store_n(&opd2404_watchdog_boot_stage, static_cast<int>(value), __ATOMIC_RELEASE);
        return kIOReturnSuccess;
    }

    void enableWatchdog() override
    {
        if (&opd2404_watchdog_force_freeze &&
            __atomic_load_n(&opd2404_watchdog_force_freeze, __ATOMIC_ACQUIRE) != 0)
            return;
        __atomic_store_n(&opd2404_watchdog_userspace_armed, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&opd2404_watchdog_last_extend_tick, PadGunyahWatchdog::counter(), __ATOMIC_RELEASE);
        __atomic_add_fetch(&opd2404_watchdog_extend_count, 1, __ATOMIC_RELAXED);
        if (!PadGunyahWatchdog::desktopKeepaliveRequested() &&
            PadGunyahWatchdog::counter() >= diagnosticDeadline)
            return;
        if (__atomic_exchange_n(&gPadGunyahProbed, 1u, __ATOMIC_ACQ_REL) == 0u) {
            if (PadGunyahWatchdog::enabled() ||
                (PadGunyahWatchdog::call(0x86000008, 28000, 32000) == 0 &&
                 PadGunyahWatchdog::call(0x86000005, 3) == 0 &&
                 PadGunyahWatchdog::enabled())) {
                __atomic_store_n(&gPadGunyahAvailable, 1u, __ATOMIC_RELEASE);
            }
        }
        if (__atomic_load_n(&gPadGunyahAvailable, __ATOMIC_ACQUIRE) != 0u &&
            !PadGunyahWatchdog::refresh())
            IOLog("OPD2404 IOWatchdog: initial refresh failed\n");
    }

    void disableWatchdog() override
    {
        __atomic_add_fetch(&opd2404_watchdog_disable_count, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&opd2404_watchdog_userspace_armed, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&opd2404_watchdog_last_extend_tick, 0ULL, __ATOMIC_RELEASE);
        if (__atomic_load_n(&gPadGunyahAvailable, __ATOMIC_ACQUIRE) == 0u)
            return;
        // Keep the Gunyah hardware watchdog permanently armed during desktop
        // keepalive so any kernel panic or hang automatically resets to Android.
        if (PadGunyahWatchdog::desktopKeepaliveRequested()) {
            if (!(&opd2404_watchdog_force_freeze &&
                  __atomic_load_n(&opd2404_watchdog_force_freeze, __ATOMIC_ACQUIRE) != 0)) {
                (void)PadGunyahWatchdog::refresh();
            }
            return;
        }
        if (PadGunyahWatchdog::enabled() && PadGunyahWatchdog::call(0x86000005, 2))
            IOLog("OPD2404 IOWatchdog: disable failed\n");
    }

    void extendWatchdog() override
    {
        if (&opd2404_watchdog_force_freeze &&
            __atomic_load_n(&opd2404_watchdog_force_freeze, __ATOMIC_ACQUIRE) != 0)
            return;
        __atomic_store_n(&opd2404_watchdog_last_extend_tick, PadGunyahWatchdog::counter(), __ATOMIC_RELEASE);
        __atomic_add_fetch(&opd2404_watchdog_extend_count, 1, __ATOMIC_RELAXED);
        if (__atomic_load_n(&gPadGunyahAvailable, __ATOMIC_ACQUIRE) != 0u &&
            (PadGunyahWatchdog::desktopKeepaliveRequested() ||
             PadGunyahWatchdog::counter() < diagnosticDeadline) &&
            !PadGunyahWatchdog::refresh())
            IOLog("OPD2404 IOWatchdog: refresh failed\n");
    }
};

OSDefineMetaClassWithInit(PadWatchdog, IOWatchdog, )
OSMetaClassConstructorInit(PadWatchdog, IOWatchdog, )
OSDefineBasicStructors(PadWatchdog, IOWatchdog)
void *PadWatchdog::operator new(size_t bytes) { return OSObject::operator new(bytes); }
void PadWatchdog::operator delete(void *p, size_t bytes) { OSObject::operator delete(p, bytes); }

static int
publishWatchdog()
{
    const uint64_t frequency = PadGunyahWatchdog::frequency();
    if (!frequency || frequency > UINT32_MAX)
        return -1;
    if (OSKextLoadKextWithIdentifier("com.apple.driver.AppleARMWatchdogTimer"))
        return -2;
    const OSSymbol *name = OSSymbol::withCString("IOWatchdog");
    const OSMetaClass *original = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    OSSafeReleaseNULL(name);
    if (original != &IOWatchdog::gMetaClass || original->getClassSize() != sizeof(IOWatchdog))
        return -3;

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle)
        return -4;
    pad_watchdog_static_init();
    if (OSMetaClass::postModLoad(handle))
        return -5;

    IOService *parent = IOService::getResourceService();
    auto *watchdog = new PadWatchdog;
    if (!watchdog || !parent || !watchdog->init() || !watchdog->attach(parent)) {
        OSSafeReleaseNULL(watchdog);
        return -6;
    }
    if (!watchdog->start(parent)) {
        watchdog->detach(parent);
        watchdog->release();
        return -7;
    }
    return 1;
}

static void
watchdogWorker(void *, wait_result_t)
{
    const int result = publishWatchdog();
    __atomic_store_n(&opd2404_watchdog_service_state, result, __ATOMIC_RELEASE);
    IOLog("OPD2404 IOWatchdog: service result %d\n", result);
    thread_terminate(current_thread());
}

extern "C" void opd2404_start_watchdog_service()
{
    // Use IOKit's own bounded retry policy while the registry starts.
    auto *root = IOService::getServiceRoot();
    if (root && !root->getProperty(kIOServiceBusyTimeoutExtensionsKey) &&
        root->setProperty(kIOServiceBusyTimeoutExtensionsKey, 4ULL, 32)) {
        IOLog("OPD2404 IOKit: enabled four registry startup wait periods\n");
    }
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(watchdogWorker, nullptr, &thread) == KERN_SUCCESS)
        thread_deallocate(thread);
}

// Platform callbacks run on the sole online CPU with IRQs masked. Resolve
// PMK8550 APIDs in thread context. Never borrow another EE's write channel.
namespace {
struct SleepWindow {
    OSSharedPtr<IOMemoryMap> map;
    volatile uint32_t *open(uint64_t pa, size_t len) {
        OSSharedPtr<IOMemoryDescriptor> d(
            IOMemoryDescriptor::withPhysicalAddress(pa, len, kIODirectionInOut), OSNoRetain);
        if (d) map = OSSharedPtr<IOMemoryMap>(d->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
        return map ? reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress()) : nullptr;
    }
};
SleepWindow rtcObs, rtcWrite;
volatile uint32_t *rtcReadCh, *alarmReadCh, *alarmWriteCh;
volatile uint32_t *usbinReadCh, *typecReadCh;
bool alarmOwned;
uint32_t alarmCtrl, alarmEnable, alarmTime, alarmAccess, alarmType, alarmHigh, alarmLow;
constexpr unsigned kPicEnable = 0x100/4, kPicStatus = 0x104/4, kPicClear = 0x108/4;

bool rtcIo(volatile uint32_t *ch, unsigned reg, uint32_t *val, unsigned n) {
    if (!ch) return false;
    if (!val) return false;
    const bool write = ch == alarmWriteCh;
    if (write) ch[4] = *val;
    __asm__ volatile("dsb sy" ::: "memory");
    ch[0] = (write ? 0 : (1u<<27)) | (reg<<4) | (n-1);
    __asm__ volatile("dsb sy" ::: "memory");
    for (unsigned i = 0; i < 2000; ++i) {
        uint32_t s = ch[2];
        if (s & 1u) {
            if (s & 14u) return false;
            if (!write) *val = ch[6] & (n == 1 ? 255u : UINT32_MAX);
            return true;
        }
        IODelay(1);
    }
    return false;
}

bool alarmWrite(unsigned reg, uint32_t v, unsigned n = 1) {
    return rtcIo(alarmWriteCh, reg, &v, n);
}
}

extern "C" bool opd2404_sleep_rtc_init() {
    SleepWindow coreMap, cfgMap;
    auto *core = coreMap.open(0x0c400000,0x3000);
    auto *cfg = cfgMap.open(0x0c42d000,0x4000);
    if (!core || !cfg || core[0] >> 28 != 7) return false;
    unsigned count = core[1] & 0x7ffu;
    if (!count || count > 1024) return false;
    auto *obs = rtcObs.open(0x0c440000, 32u * count);
    if (!obs) return false;
    for (unsigned i = 0; i < count; ++i) {
        unsigned id = (core[0x800+i] >> 8) & 0xfffu;
        if (id == 0x61) rtcReadCh = obs + i*8;
        if (id == 0x62 && (core[0x800+i] & (1u<<24)) && !(cfg[i] & 7u)) {
            alarmReadCh = obs + i*8;
            alarmWriteCh = rtcWrite.open(0x0c500000ULL + i*4096ULL,4096);
        }
    }
    // 只读扫描 SID 7 (PM8550B) 最低充电外设 (TYPE=0x02)，定位 USBIN (+0x300/+0x600) 与 Type-C (+0x600/+0x900)
    // 供深睡期间（GLINK 线程暂停时）通过只读 SPMI observer 直接检测真实插电事件。
    uint32_t bestChgBase = 0xffffu;
    uint32_t bestChgSubtype = 0u;
    for (unsigned i = 0; i < count; ++i) {
        const uint32_t map = core[0x800 + i];
        const unsigned ppid = (map >> 8) & 0xfffu;
        if (!map || (ppid >> 8) != 7u) continue;
        const uint32_t base = (ppid & 0xffu) << 8;
        if (base >= bestChgBase) continue;
        uint32_t kind = 0;
        if (rtcIo(obs + i * 8, 0x04, &kind, 2)) {
            const uint8_t ptype = uint8_t(kind & 0xffu);
            const uint8_t psub = uint8_t((kind >> 8) & 0xffu);
            if (ptype == 0x02u && (psub == 0x7fu || psub == 0xa8u || psub == 0xbau || (psub >= 0xbau && psub <= 0xc4u))) {
                bestChgBase = base;
                bestChgSubtype = psub;
            }
        }
    }
    if (bestChgBase < 0xffffu) {
        const uint32_t shift = (bestChgSubtype >= 0xbau && bestChgSubtype <= 0xc4u) ? 0x300u : 0u;
        const unsigned usbinPpid = (7u << 8) | (((bestChgBase + shift + 0x300u) >> 8) & 0xffu);
        const unsigned typecPpid = (7u << 8) | (((bestChgBase + shift + 0x600u) >> 8) & 0xffu);
        for (unsigned i = 0; i < count; ++i) {
            const unsigned ppid = (core[0x800 + i] >> 8) & 0xfffu;
            if (ppid == usbinPpid) usbinReadCh = obs + i * 8;
            if (ppid == typecPpid) typecReadCh = obs + i * 8;
        }
    }
    return rtcReadCh && alarmReadCh && alarmWriteCh;
}

extern "C" bool opd2404_sleep_usbin_status_raw(uint32_t *outMask) {
    if (!outMask || (!usbinReadCh && !typecReadCh)) return false;
    bool usbinValid = false;
    bool typecValid = false;
    uint32_t usbinVal = 0;
    uint32_t typecVal = 0;
    // SCHG USBIN INT_RT_STS (0x10): bit 4 = USBIN_PLUGIN_RT_STS
    if (usbinReadCh && rtcIo(usbinReadCh, OPD2404_SCHG_USBIN_INT_RT_STS_REG, &usbinVal, 1)) {
        usbinValid = true;
    }
    // Linux qcom_pmic_typec_port.h TYPEC_MISC_STATUS (0x0B): bit 5 = VBUS_DETECTED (0x20)
    if (typecReadCh && rtcIo(typecReadCh, OPD2404_TYPEC_MISC_STATUS_REG, &typecVal, 1)) {
        typecValid = true;
    }
    if (!usbinValid && !typecValid) return false;
    *outMask = opd2404_usb_wake_pack_raw(
        usbinValid, static_cast<uint8_t>(usbinVal & 0xffu),
        typecValid, static_cast<uint8_t>(typecVal & 0xffu));
    return true;
}

extern "C" bool opd2404_sleep_usbin_online_raw(int *outOnline) {
    if (!outOnline) return false;
    uint32_t rawMask = 0;
    if (!opd2404_sleep_usbin_status_raw(&rawMask)) return false;
    const PadUsbWakeSample sample = opd2404_usb_wake_sample_from_raw(rawMask, false);
    if (!sample.read_ok) return false;
    *outOnline = sample.online ? 1 : 0;
    return true;
}

extern "C" void opd2404_sleep_rtc_disarm() {
    if (!alarmOwned) return;
    alarmWrite(0x46, alarmCtrl);
    alarmWrite(0x48, 0);
    if (!(alarmEnable & 2u)) alarmWrite(0x16, 2);
    alarmWriteCh[kPicClear] = 2;
    alarmWrite(0x14, 2);
    alarmWrite(0x11, alarmType);
    alarmWrite(0x12, alarmHigh);
    alarmWrite(0x13, alarmLow);
    alarmWrite(0x40, alarmTime, 4);
    alarmWriteCh[kPicEnable] = alarmAccess;
    __asm__ volatile("dsb sy" ::: "memory");
    alarmOwned = false;
}

extern "C" bool opd2404_sleep_rtc_arm() {
    uint32_t ctrl = 0, check = 0, now = 0, low = 0;
    if (!alarmOwned) {
        // Preserve any existing alarm, pending edge or other owner's IRQ.
        if (!alarmWriteCh || !rtcIo(alarmReadCh,0x46,&alarmCtrl,1) || (alarmCtrl & 0x80) ||
            !rtcIo(alarmReadCh,0x15,&alarmEnable,1) || (alarmEnable & 2) ||
            !rtcIo(alarmReadCh,0x11,&alarmType,1) || !rtcIo(alarmReadCh,0x12,&alarmHigh,1) ||
            !rtcIo(alarmReadCh,0x13,&alarmLow,1) || !rtcIo(alarmReadCh,0x40,&alarmTime,4) ||
            !rtcIo(alarmReadCh,0x18,&check,1) || (check & 2) || (alarmWriteCh[kPicStatus] & 2))
            return false;
        alarmAccess = alarmWriteCh[kPicEnable];
        if (alarmAccess & ~1u) return false;
        alarmOwned = true;
        alarmWriteCh[kPicEnable] = 1;
        if (!(alarmWriteCh[kPicEnable] & 1) || !alarmWrite(0x11,alarmType | 2u) ||
            !alarmWrite(0x12,alarmHigh | 2u) || !alarmWrite(0x13,alarmLow & ~2u)) {
            opd2404_sleep_rtc_disarm();
            return false;
        }
    }
    alarmWriteCh[kPicClear] = 2;
    // A decrement of the low byte during the bulk read indicates rollover.
    if (rtcIo(rtcReadCh,0x46,&ctrl,1) && (ctrl & 0x80) &&
        rtcIo(rtcReadCh,0x48,&now,4) && rtcIo(rtcReadCh,0x48,&low,1) &&
        (low >= (now & 255u) || rtcIo(rtcReadCh,0x48,&now,4)) && now < UINT32_MAX - 10 &&
        alarmWrite(0x46,alarmCtrl) && alarmWrite(0x48,0) && alarmWrite(0x14,2) &&
        alarmWrite(0x40,now + 10,4) && alarmWrite(0x15,2) && alarmWrite(0x46,alarmCtrl | 0x80) &&
        rtcIo(alarmReadCh,0x40,&check,4) && check == now + 10 &&
        rtcIo(alarmReadCh,0x15,&check,1) && (check & 2u) && (alarmWriteCh[kPicEnable] & 1u) &&
        rtcIo(alarmReadCh,0x46,&ctrl,1) && (ctrl & 0x80)) return true;
    opd2404_sleep_rtc_disarm();
    return false;
}

extern "C" bool opd2404_sleep_rtc_fired() {
    uint32_t latched = 0;
    return alarmOwned && rtcIo(alarmReadCh,0x18,&latched,1) && (latched & 2u);
}

extern "C" void opd2404_wdt_restore_guard() {
    (void)PadGunyahWatchdog::call(0x86000008, 28000, 30000);
    (void)PadGunyahWatchdog::call(0x86000005, 3);
    (void)PadGunyahWatchdog::refresh();
}
