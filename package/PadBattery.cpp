// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <string.h>
#include "PadBattery.h"

namespace {
const char *padBatterySerial() {
    static char cached[32] = {};
    if (cached[0]) return cached;
    if (auto *root = IORegistryEntry::fromPath("/", gIODTPlane)) {
        static const char *const kKeys[] = { "serial-number", "board-serial-number" };
        for (const char *key : kKeys) {
            if (auto *prop = OSDynamicCast(OSData, root->getProperty(key))) {
                const unsigned len = prop->getLength();
                const char *raw = static_cast<const char *>(prop->getBytesNoCopy());
                if (raw && raw[0] && len > 0 && len < sizeof(cached)) {
                    memcpy(cached, raw, len);
                    cached[len] = '\0';
                    break;
                }
            }
        }
        root->release();
    }
    if (!cached[0]) {
        if (auto *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
            if (auto *ecid = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"))) {
                if (ecid->getLength() == 8) {
                    uint64_t id = 0;
                    memcpy(&id, ecid->getBytesNoCopy(), sizeof(id));
                    if (id) snprintf(cached, sizeof(cached), "OPDB%012llX", static_cast<unsigned long long>(id & 0xffffffffffffULL));
                }
            }
            chosen->release();
        }
    }
    if (!cached[0]) {
        strlcpy(cached, "OPD2404BATT", sizeof(cached));
    }
    return cached;
}
} // namespace

class AppleSmartBatteryPack : public IOService {
    OSDeclareDefaultStructors(AppleSmartBatteryPack)
public:
    void refresh(const int32_t *v, uint32_t valid) {
        const uint32_t cap = static_cast<uint32_t>((v[Capacity] + 50) / 100);
        const uint32_t rawCap = static_cast<uint32_t>(v[Charge] / 1000);
        const uint32_t fullCap = (valid & (1u << Full)) && v[Full] > 0 ? static_cast<uint32_t>(v[Full] / 1000) : 0;
        const uint32_t designCap = (valid & (1u << DesignCapacity)) && v[DesignCapacity] > 0
            ? static_cast<uint32_t>(v[DesignCapacity] / 1000) : 0;
        const uint32_t mv = static_cast<uint32_t>(v[Voltage] / 1000);
        const int32_t ma = -(v[Current] / 1000);
        setProperty("ID", 0ULL, 32);
        setProperty("PackIndex", 0ULL, 32);
        setProperty("PackID", 0ULL, 32);
        setProperty("BankCount", 0ULL, 32);
        const char *battSerial = padBatterySerial();
        setProperty("Serial", battSerial);
        setProperty("BatterySerialNumber", battSerial);
        setProperty("SerialSource", "board-derived");
        setProperty("CurrentCapacity", cap, 32);
        setProperty("MaxCapacity", 100ULL, 32);
        setProperty("RemainingCapacity", rawCap, 32);
        setProperty("AppleRawCurrentCapacity", rawCap, 32);
        if (fullCap) {
            setProperty("AppleRawMaxCapacity", fullCap, 32);
            setProperty("NominalChargeCapacity", fullCap, 32);
        } else {
            removeProperty("AppleRawMaxCapacity");
            removeProperty("NominalChargeCapacity");
        }
        if (designCap) {
            setProperty("DesignCapacity", designCap, 32);
        } else {
            removeProperty("DesignCapacity");
        }
        if (fullCap && designCap) {
            uint64_t pct = (static_cast<uint64_t>(v[Full]) * 100ULL + static_cast<uint64_t>(v[DesignCapacity]) / 2ULL) /
                           static_cast<uint64_t>(v[DesignCapacity]);
            if (pct > 100) pct = 100;
            setProperty("MaximumCapacityPercent", static_cast<uint32_t>(pct), 32);
        } else {
            removeProperty("MaximumCapacityPercent");
        }
        setProperty("Voltage", mv, 32);
        setProperty("AverageCurrent", static_cast<uint64_t>(static_cast<int64_t>(ma)), 32);
        // PMIC GLINK 未上报独立电芯循环次数时省略 CycleCount，避免将已损耗电芯伪造为 0 次循环
        if (valid & (1u << CycleCount)) setProperty("CycleCount", static_cast<uint32_t>(v[CycleCount]), 32);
        else removeProperty("CycleCount");
        setProperty("BatteryInstalled", v[Present] == 1);
        setProperty("FullyCharged", v[Present] == 1 && v[Status] == 4);
        removeProperty("PermanentFailureStatus");
        if (OSDictionary *bd = OSDictionary::withCapacity(10)) {
            auto putU32 = [&](const char *k, uint32_t val) {
                if (OSNumber *n = OSNumber::withNumber(val, 32)) { bd->setObject(k, n); n->release(); }
            };
            if (OSString *s = OSString::withCString(battSerial)) { bd->setObject("Serial", s); s->release(); }
            if (OSString *src = OSString::withCString("board-derived")) { bd->setObject("SerialSource", src); src->release(); }
            if (valid & (1u << CycleCount)) putU32("CycleCount", static_cast<uint32_t>(v[CycleCount]));
            if (designCap) putU32("DesignCapacity", designCap);
            if (fullCap) {
                putU32("AppleRawMaxCapacity", fullCap);
                putU32("NominalChargeCapacity", fullCap);
                putU32("Qmax", fullCap);
            }
            putU32("RemainingCapacity", rawCap);
            putU32("Voltage", mv);
            setProperty("BatteryData", bd);
            bd->release();
        }
    }
};
OSDefineMetaClassAndStructors(AppleSmartBatteryPack, IOService)

class CaihongBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(CaihongBattery)
    AppleSmartBatteryPack *pack0 = nullptr;
    PadBatteryTimes times;
    void flag(const char *name, bool value) {
        const OSSymbol *key = OSSymbol::withCString(name);
        if (key) setPSProperty(key, value ? kOSBooleanTrue : kOSBooleanFalse);
        OSSafeReleaseNULL(key);
    }
    void number(const char *name, uint32_t value) {
        const OSSymbol *key = OSSymbol::withCString(name);
        OSNumber *n = OSNumber::withNumber(value, 32);
        if (key && n) setPSProperty(key, n);
        OSSafeReleaseNULL(key);
        OSSafeReleaseNULL(n);
    }
    void string(const char *name, const char *value) {
        const OSSymbol *key = OSSymbol::withCString(name);
        OSString *s = OSString::withCString(value);
        if (key && s) setPSProperty(key, s);
        OSSafeReleaseNULL(key);
        OSSafeReleaseNULL(s);
    }
    void clearReading(const char *name) {
        if (properties && properties->getObject(name)) {
            properties->removeObject(name);
            settingsChangedSinceUpdate = true;
        }
        removeProperty(name);
    }
public:
    void markSample(bool current) {
        setProperty("PMICSampleValid", current);
        if (pack0) pack0->setProperty("PMICSampleValid", current);
        if (!current) {
            times = {};
            const char *const fields[] = {"TimeRemaining", "AvgTimeToEmpty", "AvgTimeToFull", "CycleCount",
                "Voltage", "Amperage", "InstantAmperage", "AverageCurrent",
                "Temperature", "AdapterDetails", "PowerTelemetryData", "BatteryData", "CaihongCharger",
                "CurrentCapacity", "AppleRawCurrentCapacity", "RemainingCapacity", "AppleRawMaxCapacity",
                "NominalChargeCapacity", "DesignCapacity", "MaximumCapacityPercent", "ExternalConnected",
                "ExternalChargeCapable", "AppleRawExternalConnected", "IsCharging", "FullyCharged"};
            for (const char *field : fields) {
                clearReading(field);
                if (pack0) pack0->removeProperty(field);
            }
            setAtWarnLevel(false);
            setAtCriticalLevel(false);
            updateStatus();
        }
    }
    void attachPack(const int32_t *v, uint32_t valid) {
        if (pack0) { pack0->refresh(v, valid); return; }
        auto *p = new AppleSmartBatteryPack;
        if (!p) return;
        if (!p->init() || !p->attach(this)) { p->release(); return; }
        p->refresh(v, valid);
        p->registerService();
        pack0 = p;
    }
    void refresh(const int32_t *v, uint32_t valid) {
        const bool present = (v[Present] == 1);
        const bool online = (v[Online] == 1);
        const bool fullyCharged = (present && v[Status] == 4);
        PadChargerState chg{};
        const bool haveChg = opd2404_charger_state(&chg);
        const bool svoocPump = online && haveChg && chg.mode == PadModeSupervooc;
        const bool ppsPump = online && haveChg && chg.ppsActive != 0;
        const bool pump = svoocPump || ppsPump;
        // The firmware can report CHARGING while the adapter is supplying only
        // part of the system load. The gauge measures the current into the cell.
        const bool charging = (present && online &&
            ((v[Status] == 1 && v[Current] < 0) || (pump && (v[Current] < 0 || chg.pumpIbusMa >= 500))));
        setBatteryInstalled(present);
        setExternalConnected(online);
        flag("AppleRawExternalConnected", online);
        flag("FullyCharged", fullyCharged);
        setIsCharging(charging);
        const uint32_t capPct = (v[Capacity] + 50) / 100;
        const bool draining = (present && !charging && (!online || v[Current] > 50000));
        setCurrentCapacity(capPct);
        setMaxCapacity(100);
        setAtWarnLevel(draining && capPct <= 10);
        setAtCriticalLevel(draining && capPct <= 2);
        setVoltage(v[Voltage] / 1000);
        // OnePlus reports negative battery current into the cell; IOKit expects positive.
        setAmperage(-(v[Current] / 1000));
        number("InstantAmperage", static_cast<uint32_t>(-(v[Current] / 1000)));
        const PadBatteryTimes::Estimate left = times.update(v, valid);
        setTimeRemaining(left.remaining);
        number("AvgTimeToEmpty", static_cast<uint32_t>(left.toEmpty));
        number("AvgTimeToFull", static_cast<uint32_t>(left.toFull));
        number("AppleRawCurrentCapacity", v[Charge] / 1000);
        const uint32_t fullCap = (valid & (1u << Full)) && v[Full] > 0 ? static_cast<uint32_t>(v[Full] / 1000) : 0;
        const uint32_t designCap = (valid & (1u << DesignCapacity)) && v[DesignCapacity] > 0
            ? static_cast<uint32_t>(v[DesignCapacity] / 1000) : 0;
        if (fullCap) {
            number("AppleRawMaxCapacity", fullCap);
            number("NominalChargeCapacity", fullCap);
        } else {
            clearReading("AppleRawMaxCapacity");
            clearReading("NominalChargeCapacity");
        }
        if (designCap) number("DesignCapacity", designCap);
        else clearReading("DesignCapacity");
        if (fullCap && designCap) {
            uint64_t pct = (static_cast<uint64_t>(v[Full]) * 100ULL + static_cast<uint64_t>(v[DesignCapacity]) / 2ULL) /
                           static_cast<uint64_t>(v[DesignCapacity]);
            if (pct > 100) pct = 100;
            number("MaximumCapacityPercent", static_cast<uint32_t>(pct));
        } else clearReading("MaximumCapacityPercent");
        // PMIC GLINK reports centi-Celsius (e.g. 2300 = 23.00 C); IOPMPowerSource expects deci-Kelvin (2962 = 296.2 K).
        if ((valid & (1u << Temperature)) && v[Temperature] >= -4000 && v[Temperature] <= 12000)
            number("Temperature", static_cast<uint32_t>((v[Temperature] + 27315) / 10));
        else clearReading("Temperature");
        // 直充时主充输入已挂起，供电能力来自运行中的电荷泵。
        setExternalChargeCapable(pump || (online && (valid & (1u << UsbLimit)) && v[UsbLimit] > 0));
        // IOPM counts the logical power source exposed by this driver.
        number("BatteryPackCount", 1);
        if (valid & (1u << CycleCount)) number("CycleCount", static_cast<uint32_t>(v[CycleCount]));
        else clearReading("CycleCount");
        const char *battSerial = padBatterySerial();
        string("Serial", battSerial);
        string("BatterySerialNumber", battSerial);
        string("SerialSource", "board-derived");
        if (OSDictionary *bd = OSDictionary::withCapacity(8)) {
            auto putU32 = [&](const char *k, uint32_t val) {
                if (OSNumber *n = OSNumber::withNumber(val, 32)) { bd->setObject(k, n); n->release(); }
            };
            if (OSString *s = OSString::withCString(battSerial)) { bd->setObject("Serial", s); s->release(); }
            if (OSString *src = OSString::withCString("board-derived")) { bd->setObject("SerialSource", src); src->release(); }
            if (valid & (1u << CycleCount)) putU32("CycleCount", static_cast<uint32_t>(v[CycleCount]));
            if (designCap) putU32("DesignCapacity", designCap);
            if (fullCap) {
                putU32("AppleRawMaxCapacity", fullCap);
                putU32("NominalChargeCapacity", fullCap);
            }
            putU32("RemainingCapacity", static_cast<uint32_t>(v[Charge] / 1000));
            putU32("Voltage", static_cast<uint32_t>(v[Voltage] / 1000));
            const OSSymbol *bdKey = OSSymbol::withCString("BatteryData");
            if (bdKey) { setPSProperty(bdKey, bd); bdKey->release(); }
            bd->release();
        }
        // PMIC does not report a reason code. Leave ChargerData absent.
        const uint32_t buckMv = (online && (valid & (1u << UsbVoltage)) && v[UsbVoltage] > 0) ? uint32_t(v[UsbVoltage] / 1000) : 0u;
        const uint32_t buckMa = (online && (valid & (1u << UsbCurrent)) && v[UsbCurrent] > 0) ? uint32_t(v[UsbCurrent] / 1000) : 0u;
        const uint32_t usbMv = svoocPump ? chg.pumpVbusMv :
            (ppsPump ? (chg.pumpVbusMv ? chg.pumpVbusMv : buckMv) : buckMv);
        const uint32_t usbMa = svoocPump ? chg.pumpIbusMa :
            (ppsPump ? (chg.pumpIbusMa + buckMa) : buckMa);
        const uint32_t inMw = svoocPump ? chg.pumpPowerMw :
            (ppsPump ? (chg.pumpPowerMw + uint32_t(uint64_t(buckMv ? buckMv : usbMv) * buckMa / 1000u))
                     : uint32_t(uint64_t(usbMv) * usbMa / 1000u));
        const int64_t battPowerMw = -int64_t(v[Voltage])*v[Current]/1000000000LL;
        int64_t sysLoadMw = online ? (int64_t(inMw) - battPowerMw) : (-battPowerMw);
        if (sysLoadMw < 0) sysLoadMw = 0;
        // mV, mA, mW. Battery power has the same charging-positive sign as Amperage.
        if (OSDictionary *t = OSDictionary::withCapacity(5)) {
            auto put = [&](const char *k, int64_t val) {
                if (OSNumber *n = OSNumber::withNumber(static_cast<uint64_t>(val),64)) {
                    t->setObject(k,n);
                    n->release();
                }
            };
            put("SystemVoltageIn",usbMv);
            put("SystemCurrentIn",usbMa);
            put("SystemPowerIn",inMw);
            put("SystemLoad",sysLoadMw);
            put("BatteryPower",battPowerMw);
            const OSSymbol *key = OSSymbol::withCString("PowerTelemetryData");
            if (key) { setPSProperty(key,t); key->release(); }
            t->release();
        }
        if (online) {
            const char *desc = "USB Power Adapter";
            if (ppsPump) {
                desc = "USB-C PD PPS Fast Charger";
            } else if (haveChg) {
                switch (chg.mode) {
                case PadModeSupervooc: desc = "SUPERVOOC"; break;
                case PadModeVooc: desc = "VOOC"; break;
                case 6: desc = "USB-C PD Fast Charger (9V)"; break;
                case 5: desc = "USB-C PD Power Adapter"; break;
                case 8: desc = "Quick Charge Fast Charger (9V)"; break;
                case 7: desc = "Quick Charge Power Adapter"; break;
                case 4: desc = "USB-C Power Adapter"; break;
                case 3: desc = "USB Wall Charger"; break;
                case 2: desc = "USB CDP Port"; break;
                case 1: desc = "USB Host Port"; break;
                default: break;
                }
            }
            if (OSDictionary *ad = OSDictionary::withCapacity(6)) {
                auto putU32 = [&](const char *k, uint32_t val) {
                    if (OSNumber *n = OSNumber::withNumber(val, 32)) { ad->setObject(k, n); n->release(); }
                };
                if (usbMv) putU32("AdapterVoltage", usbMv);
                if (usbMa) putU32("Current", usbMa);
                putU32("Watts", (inMw + 500u)/1000u);
                ad->setObject("SUPERVOOC", svoocPump ? kOSBooleanTrue : kOSBooleanFalse);
                ad->setObject("IsWireless", kOSBooleanFalse);
                if (OSString *s = OSString::withCString(desc)) {
                    ad->setObject("Name", s);
                    ad->setObject("Description", s);
                    s->release();
                }
                const OSSymbol *adKey = OSSymbol::withCString("AdapterDetails");
                if (adKey) { setPSProperty(adKey, ad); adKey->release(); }
                ad->release();
            }
        } else {
            clearReading("AdapterDetails");
        }
        if (haveChg) {
            if (OSDictionary *cc = OSDictionary::withCapacity(52)) {
                auto putU32 = [&](const char *k, uint32_t val) {
                    if (OSNumber *n = OSNumber::withNumber(val, 32)) { cc->setObject(k, n); n->release(); }
                };
                putU32("FastChargeEnabled", chg.fastchgEnabled);
                putU32("Mode", chg.mode);
                putU32("InputPowerMW", inMw);
                putU32("PpsActive", chg.ppsActive);
                putU32("PpsPhase", chg.ppsPhase);
                putU32("PpsFault", chg.ppsFault);
                putU32("PpsRequestedMV", chg.ppsRequestedMv);
                putU32("PpsRequestedMA", chg.ppsRequestedMa);
                putU32("PpsTargetMA", chg.ppsTargetMa);
                putU32("PpsApdoMaxMA", chg.ppsApdoMaxMa);
                putU32("PpsPathDropMV", chg.ppsPathDropMv);
                putU32("VoocPhase", chg.voocPhase);
                putU32("VoocFault", chg.voocFault);
                putU32("VoocModel", chg.voocModel);
                putU32("VoocCode", chg.voocCode);
                putU32("VoocRetries", chg.voocRetries);
                putU32("OTGRequested", chg.otgRequested);
                putU32("OTGConfirmed", chg.otgConfirmed);
                putU32("OTGFault", chg.otgFault);
                putU32("PumpVbusMV", pump ? chg.pumpVbusMv : 0u);
                putU32("PumpIbusMA", pump ? chg.pumpIbusMa : 0u);
                const uint32_t usbMaxMv = (valid & (1u << UsbVoltageMax)) && v[UsbVoltageMax] > 0 ? static_cast<uint32_t>(v[UsbVoltageMax] / 1000) : 0u;
                const uint32_t usbMaxMa = (valid & (1u << UsbMax)) && v[UsbMax] > 0 ? static_cast<uint32_t>(v[UsbMax] / 1000) : 0u;
                uint32_t ratedW = online ? chg.adapterRatedWatts : 0u;
                if (online && ratedW == 0u && usbMaxMv > 0u && usbMaxMa > 0u) {
                    ratedW = static_cast<uint32_t>((uint64_t(usbMaxMv) * usbMaxMa + 500000ULL) / 1000000ULL);
                }
                putU32("AdapterRatedWatts", ratedW);
                putU32("HvStage", chg.hvStage);
                putU32("ThermalSuspended", chg.thermalSuspended);
                putU32("AdapterType", (valid & (1u << AdapterType)) ? static_cast<uint32_t>(v[AdapterType]) : 0u);
                putU32("AdapterSubtype", (valid & (1u << AdapterSubtype)) ? static_cast<uint32_t>(v[AdapterSubtype]) : 0u);
                putU32("UsbVoltageMV", (valid & (1u << UsbVoltage)) && v[UsbVoltage] > 0 ? static_cast<uint32_t>(v[UsbVoltage] / 1000) : 0u);
                putU32("UsbVoltageMaxMV", (valid & (1u << UsbVoltageMax)) && v[UsbVoltageMax] > 0 ? static_cast<uint32_t>(v[UsbVoltageMax] / 1000) : 0u);
                putU32("UsbCurrentMA", (valid & (1u << UsbCurrent)) && v[UsbCurrent] > 0 ? static_cast<uint32_t>(v[UsbCurrent] / 1000) : 0u);
                putU32("UsbLimitMA", (valid & (1u << UsbLimit)) && v[UsbLimit] > 0 ? static_cast<uint32_t>(v[UsbLimit] / 1000) : 0u);
                putU32("UsbMaxMA", (valid & (1u << UsbMax)) && v[UsbMax] > 0 ? static_cast<uint32_t>(v[UsbMax] / 1000) : 0u);
                putU32("VbusCollapse", (valid & (1u << VbusCollapse)) ? static_cast<uint32_t>(v[VbusCollapse]) : 0u);
                putU32("RequestedPDMV", chg.pdRequestedMv);
                putU32("RequestedQCMV", chg.qcRequestedMv);
                putU32("AppliedFVMV", chg.appliedFvMv);
                putU32("TargetICLMA", chg.targetIclUa / 1000u);
                putU32("AppliedICLMA", chg.appliedIclUa / 1000u);
                putU32("TargetFCCMA", chg.targetFccUa / 1000u);
                putU32("AppliedFCCMA", chg.appliedFccUa / 1000u);
                putU32("CollapseCeilingMA", chg.collapseCeilingUa / 1000u);
                putU32("CmdSent", chg.cmdSent);
                putU32("CmdOk", chg.cmdOk);
                putU32("CmdErr", chg.cmdErr);
                putU32("CmdTimeout", chg.cmdTimeout);
                putU32("LastSetOp", chg.lastSetOp);
                putU32("LastSetId", chg.lastSetId);
                putU32("LastSetRc", static_cast<uint32_t>(chg.lastSetRc));
                setProperty("CaihongCharger", cc);
                cc->release();
            }
        } else removeProperty("CaihongCharger");
        updateStatus();
        attachPack(v, valid);
        markSample(true);
    }
};
OSDefineMetaClassAndStructors(CaihongBattery, IOPMPowerSource)

extern kmod_info_t g_kernel_kmod_info;
extern "C" void pad_battery_class_init() __asm__("__GLOBAL__sub_I_PadBattery.cpp");

// One PMIC writer. Refuse torn, failed and stale samples, including across sleep.
static uint64_t gPowerSampleTime, gPowerSampleValues;
static uint32_t gPowerSampleSequence;

static void publishPowerSample(int32_t uv, int32_t ua)
{
    const uint64_t when = uv > 0 ? mach_continuous_time() : 0;
    __atomic_add_fetch(&gPowerSampleSequence, 1u, __ATOMIC_ACQ_REL);
    __atomic_store_n(&gPowerSampleValues, (uint64_t(uint32_t(uv)) << 32) | uint32_t(ua), __ATOMIC_RELAXED);
    __atomic_store_n(&gPowerSampleTime, when, __ATOMIC_RELAXED);
    __atomic_add_fetch(&gPowerSampleSequence, 1u, __ATOMIC_RELEASE);
}

extern "C" bool opd2404_battery_power_sample(int32_t *outVoltageUv, int32_t *outCurrentUa)
{
    const uint32_t seq = __atomic_load_n(&gPowerSampleSequence, __ATOMIC_ACQUIRE);
    const uint64_t when = __atomic_load_n(&gPowerSampleTime, __ATOMIC_RELAXED);
    const uint64_t values = __atomic_load_n(&gPowerSampleValues, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (!when || (seq & 1) || seq != __atomic_load_n(&gPowerSampleSequence, __ATOMIC_RELAXED)) return false;
    uint64_t age;
    absolutetime_to_nanoseconds(mach_continuous_time() - when, &age);
    if (age > 30000000000ull) return false;
    if (outVoltageUv) *outVoltageUv = int32_t(values >> 32);
    if (outCurrentUa) *outCurrentUa = int32_t(values);
    return true;
}

// Called only on the PMIC transport thread.
extern "C" void opd2404_touch_power_connected(bool) __attribute__((weak_import));
extern "C" bool opd2404_battery_update(const PadBatteryReading *r)
{
    static CaihongBattery *battery;
    const int32_t *v = r->value;
    if ((r->valid & 0xff) != 0xff || unsigned(v[Capacity]) > 10000 ||
        unsigned(v[Online]) > 1 || unsigned(v[Present]) > 1 || unsigned(v[Status]) > 4 ||
        v[Voltage] <= 0 || v[Charge] < 0) {
        publishPowerSample(0, 0);
        opd2404_smc_update(PadBatteryReading{});
        if (battery) battery->markSample(false);
        return false;
    }
    publishPowerSample(v[Voltage], v[Current]);
    opd2404_smc_update(*r);
    if (opd2404_touch_power_connected) opd2404_touch_power_connected(v[Online] != 0);
    static bool registeredClass;
    static bool failedRegistration;
    if (!registeredClass) {
        if (failedRegistration) return false;
        void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!handle) return false;
        pad_battery_class_init();
        if (OSMetaClass::postModLoad(handle) != 0) {
            failedRegistration = true;
            return false;
        }
        registeredClass = true;
    }
    if (battery) { battery->refresh(v, r->valid); return true; }
    CaihongBattery *source = new CaihongBattery;
    if (!source) return false;
    if (!source->init() || !source->attach(IOService::getPlatform())) { source->release(); return false; }
    source->refresh(v, r->valid);
    source->registerService();
    battery = source;
    return true;
}
