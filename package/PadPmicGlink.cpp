// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 PM8550 battery manager. PILDxe or the board's loader owns ADSP startup.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <libkern/c++/OSSharedPtr.h>
#include <pexpert/pexpert.h>
#include "QcomGlink.h"
#include "QcomScm.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
#include "ShengGpr.h"
#include "PadBattery.h"
#include "PadBatteryHeat.h"
#include "PadSvoocProto.h"
#include "PadPps.h"
#include "PadWcdUsbss.h"

extern "C" bool opd2404_svooc_update(const PadSvoocInputs *, PadChargerState *);
extern "C" bool opd2404_svooc_stopped(bool);
extern "C" bool opd2404_svooc_available();
extern "C" bool opd2404_svooc_retry();
extern "C" void opd2404_svooc_irq();
extern "C" bool opd2404_pps_available(void);
extern "C" bool opd2404_pps_stopped(void);
extern "C" bool opd2404_pps_prepare(uint32_t ucsiGen, PadPumpAdc outLeg[2], uint8_t *outStep);
extern "C" bool opd2404_pps_enable_master(void);
extern "C" bool opd2404_pps_enable_slave(void);
extern "C" bool opd2404_pps_sample(uint32_t buckMw, PadPumpAdc outLeg[2], uint8_t *outFault);
extern "C" bool opd2404_pps_stop(uint8_t reason);
extern "C" int opd2404_charge_limit_pct __attribute__((weak_import));

extern "C" {
void qcom_dwc3_vbus(int) __attribute__((weak_import));
void qcom_dwc3_orientation(int, uint32_t) __attribute__((weak_import));
void qcom_dwc3_otg_hint(int) __attribute__((weak_import));
void qcom_dwc3_altmode(uint16_t, uint8_t, uint8_t, uint8_t, uint32_t, uint32_t, uint32_t, uint32_t) __attribute__((weak_import));
void opd2404_dp_altmode_notify(uint16_t, uint8_t, uint8_t, uint8_t, uint32_t, uint32_t, uint32_t, uint32_t) __attribute__((weak_import));
bool qcom_ucsi_power_source(void) __attribute__((weak_import));
uint32_t qcom_ucsi_start(uint8_t *) __attribute__((weak_import));
uint32_t qcom_ucsi_receive(const uint8_t *, uint32_t, uint8_t *) __attribute__((weak_import));
uint32_t qcom_ucsi_tick(uint8_t *) __attribute__((weak_import));
bool qcom_ucsi_polling(void) __attribute__((weak_import));
uint32_t qcom_ucsi_request_data_host(uint8_t *) __attribute__((weak_import));
bool qcom_ucsi_connection(uint32_t *, uint32_t *) __attribute__((weak_import));
bool qcom_ucsi_ready(void) __attribute__((weak_import));
bool opd2404_usb_active(void) __attribute__((weak_import));
bool opd2404_usb_device_enumerated(void) __attribute__((weak_import));
bool opd2404_dp_is_active(void) __attribute__((weak_import));
bool opd2404_sc8547_init(void) __attribute__((weak_import));
bool opd2404_sc8547_set_pdqc_config(void) __attribute__((weak_import));
bool opd2404_sc8547_eval_policy(int socPct, int tempDeciC, uint8_t protocol,
                                uint32_t vbusMv, uint32_t ibusMa) __attribute__((weak_import));
void opd2404_sc8547_on_unplug(int socPct, int tempDeciC) __attribute__((weak_import));
unsigned opd2404_sc8547_report(char *, size_t) __attribute__((weak_import));
void opd2404_clamshell_reevaluate(void) __attribute__((weak_import));
int reboot_kernel(int, char *); // bsd/kern/kern_shutdown.c
extern volatile int32_t opd2404_thermal_now[5] __attribute__((weak_import));
}

namespace {
constexpr uint32_t kSmemSize = 0x200000, kOwner = 32778, kUcsiOwner = 32779, kAltmodeOwner = 32780;
constexpr uint32_t kBatteryGet = 0x30, kBatterySet = 0x31, kUsbGet = 0x32, kUsbSet = 0x33;
constexpr uint32_t kBattPropFv = 8, kBattPropFcc = 10, kBattPropChgEnable = 24, kBattPropPdConfig = 25, kBattPropQcConfig = 26;
constexpr uint32_t kUsbPropIcl = 5;
// Exact OPD2404 SM8650 oplus_chg_v2.ko USB property IDs (verified from stock /vendor_dlkm/lib/modules/oplus_chg_v2.ko).
constexpr uint32_t kUsbPropOtgApEnable = 17; // 0x11: OPLUS_USB_OTG_AP_ENABLE
constexpr uint32_t kUsbPropOtgSwitch   = 18; // 0x12: OPLUS_USB_OTG_SWITCH
constexpr uint32_t kUsbPropTypecCcOri  = 20; // 0x14: OPLUS_USB_TYPEC_CC_ORIENTATION (0=none, 1=CC1, 2=CC2)
constexpr uint32_t kUsbPropCidStatus   = 21; // 0x15: OPLUS_USB_CID_STATUS (0=unplugged, 1=plugged)
constexpr uint32_t kUsbPropTypecMode   = 22; // 0x16: OPLUS_USB_TYPEC_MODE (SET: 0=DRP, 1=SNK; GET: 0=SNK/idle, 1=SRC)
constexpr uint32_t kUsbPropOtgVbusEn   = 24; // 0x18: OPLUS_USB_OTG_VBUS_REGULATOR_ENABLE (PM8550B 5V OTG boost)
constexpr uint32_t kTypecRoleDrp       = 0;
constexpr uint32_t kTypecRoleSnk       = 1;
constexpr uint32_t kBcNotifyInd        = 0x07;
constexpr uint32_t kBcOtgEnable        = 0x50;
constexpr uint32_t kBcOtgDisable       = 0x51;
constexpr uint32_t kBcCidDetect        = 0x53;
constexpr uint32_t kBcTypecStateChange = 0x55;
constexpr uint32_t kBcPluginIrq        = 0x57;
constexpr uint8_t kHvIdle = 0, kHvDropIcl = 1, kHvWait9V = 2, kHvActive9V = 3, kHvFallback5V = 4;
constexpr uint32_t kUcsiBufMax = 560;
// qcom,intents for the stock adsp_apps channel is <0x200 0x14>.
constexpr unsigned audioIntentCount = 20, audioBufferBytes = GPR_MAX_PACKET * audioIntentCount;
// Stock ADSP IPCRTR QRTR channel (4096 B intents x 8 = 32 KiB for SEE protobuf indications)
constexpr unsigned qrtrIntentSize = 4096, qrtrIntentCount = 8, qrtrBufferBytes = qrtrIntentSize * qrtrIntentCount;
// Stock ADSP fastrpcglink-apps-dsp channel (128 B intents x 16 = 2 KiB for FastRPC invoke responses)
constexpr unsigned fastrpcIntentSize = 128, fastrpcIntentCount = 16, fastrpcBufferBytes = fastrpcIntentSize * fastrpcIntentCount;
struct Property { uint32_t op, id; };
struct SetCmd {
    uint32_t op, id, value;
    uint32_t generation = 0;
    bool ucsiValid = false, fromSource = false;
};
// Order matches PadBatteryField. See oplus_hal_sm8350 / oplus_chg_v2.ko BC_BATTERY_STATUS_GET/BC_USB_STATUS_GET.
constexpr Property properties[] = {{kUsbGet,0},{kBatteryGet,0},{kBatteryGet,2},{kBatteryGet,4},
    {kBatteryGet,7},{kBatteryGet,9},{kBatteryGet,14},{kBatteryGet,12},{kUsbGet,1},{kUsbGet,3},
    {kUsbGet,5},{kBatteryGet,17},{kUsbGet,4},{kBatteryGet,24},{kBatteryGet,1},{kBatteryGet,3},
    {kUsbGet,7},{kBatteryGet,16},{kUsbGet,2},{kUsbGet,13},{kUsbGet,14},{kBatteryGet,8},
    {kUsbGet,kUsbPropTypecCcOri},{kUsbGet,kUsbPropCidStatus},{kUsbGet,kUsbPropTypecMode},{kBatteryGet,15},
    {kUsbGet,kUsbPropOtgVbusEn}};
static_assert(sizeof(properties) / sizeof(properties[0]) == FieldCount, "battery field count");
static_assert(kOwner == PadBatteryGauge::request[0]);
struct Session {
    QcomGlink link;
    uint8_t buffers[8 * 1024];
    uint8_t *audioBuffers;
    uint8_t *qrtrBuffers;
    uint8_t *fastrpcBuffers;
    GprSpfProbe spf;
    uint64_t nextAudioAction, audioDeadline;
    PadBatteryReading reading;
    int cursor;
    int gaugeResult;
    bool waiting;
    bool useLegacyCycles;
    PadBatteryGauge::Neighbours gauge;
    bool changed;
    // Fast-charging + OTG/DRP SET command queue & state (serialized with GET polls on caihong-pmic-glink).
    SetCmd cmdQueue[16];
    uint8_t cmdHead, cmdTail;
    bool cmdWaiting;
    SetCmd activeCmd;
    uint64_t cmdDeadline;
    uint32_t attachPolls;
    uint32_t hvWaitPolls;
    bool weSuspendedCharger;
    bool bypassActive;
    bool fccInitialized;
    bool fastPollNeeded;
    uint32_t fastPollMs;
    PadChargerState chg;
    PadBatteryHeat heat;
    // OPLUS Type-C OTG / DRP / 5V VBUS boost state
    bool pumpIcl, pumpAck, restoreAck, pumpAttempt, pumpFailed, recovering, prepareSleep, sleepSafe;
    bool pumpPrepAck, pumpCandidate, pumpBuckLatched;
    bool pumpStepDownSent, recoverStepDownSent, recoverFromExternalIclZero, chgEnableRetrySent, unsuspendSent;
    uint32_t pumpHoldUa;
    int32_t pumpAdapter, pumpSubtype;
    uint64_t pollStart, pumpDeadline, retryAt, classifyUntil, pumpStepDownDeadline, recoverDeadline;
    uint64_t pumpCooldownUntil, pumpStableAt, retryGiveUpAt;
    uint8_t pumpResetFailures, tempStepStreak;
    int16_t stablePumpTempDeciC;
    uint32_t pumpErrors, pumpGeneration;
    bool otgInitPending;
    bool otgRearmPending;
    int otgApplied;
    int vbusBoostApplied;
    bool otgConfigFailed, boostBlocked;
    bool otgDetached;
    uint32_t otgGeneration;
    uint8_t boostTries;
    uint8_t otgOnline;
    uint32_t otgNotifyCount;
    uint32_t cidNotifyCount;
    uint32_t otgRearmCount;
    uint32_t vbusBoostCmdCount;
    uint32_t lastNotifyCode;
    uint64_t nextOtgRearm;
    uint64_t nextBoostRetry;
    uint64_t nextIdleDrpRefresh;
    // UCSI + Altmode PAN state on PMIC_RTR_ADSP_APPS
    uint8_t ucsiTx[kUcsiBufMax];
    uint32_t ucsiTxLen;
    bool ucsiNeedStart;
    uint64_t ucsiStartTime;
    uint32_t lastUcsiGen, lastUcsiStatus;
    bool altmodeNeedEnable;
    bool altmodeEnableAcked;
    uint8_t altmodeEnableRetries;
    uint64_t nextAltmodeEnable;
    bool altmodePokeDone;
    uint64_t altmodePokeDeadline;
    uint32_t altmodeEnTxCount;
    uint32_t altmodeAckRxCount;
    int32_t altmodeLastAckRc;
    uint32_t altmodeRxCount;
    uint32_t altmodeAckTxCount;
    uint32_t altmodeOtherRxCount;
    uint32_t altmodeLastOp;
    uint32_t altmodeLastTxSubcmd;
    bool altmodeNeedAck;
    uint32_t altmodeAckPort;
    uint64_t nextUcsiTick;
    // UniXNU-sheng PR #290: one-shot UCSI SET_UOR(DFP) for PD-Source UFP single-cable DP monitors.
    bool dpUorEnabled;
    bool dpUorArmed;
    uint32_t dpUorSentGen;
    uint32_t dpUorRetries;
    uint64_t dpUorDeadline;
    uint32_t dpUorSentCount;
    // USB-PD SPR PPS Dual-SC8547A high-current fast-charging state.
    bool ppsAttempt, ppsRecovering, ppsFailed, ppsUnsupported, ppsWallBrick;
    bool ppsPdoQueryPending, ppsPdoWaiting, ppsStepDownSent, ppsRecoverSent, ppsPrepCmdsSent;
    uint8_t ppsCenterSteps, ppsLastScStep;
    uint32_t ppsGeneration, ppsSessionCeilingMa, ppsErrors;
    uint64_t ppsPdoDeadline, ppsSettleUntil, ppsKeepaliveAt, ppsStartedAt, ppsRetryAt, ppsRecoverDeadline, ppsLastMonitorAt;
    PadPpsApdo ppsApdo;
    PadPpsRegState ppsReg;
    PadPumpAdc ppsLegs[2];
};
struct PowerTrace {
    unsigned cycles, up, rx, tx, published;
    unsigned audioUp;
    GprSpfProbe spf;
    int gaugeResult;
    PadBatteryReading reading;
    bool legacyCycles;
    PadBatteryGauge::Neighbours gauge;
    PadChargerState chg;
    uint8_t otgEnabled;
    uint8_t otgOnline;
    uint8_t vbusBoostOn;
    uint32_t otgNotifyCount;
    uint32_t cidNotifyCount;
    uint32_t otgRearmCount;
    uint32_t vbusBoostCmdCount;
    uint32_t lastNotifyCode;
    uint32_t altmodeEnTxCount;
    uint32_t altmodeAckRxCount;
    int32_t altmodeLastAckRc;
    uint32_t altmodeRxCount;
    uint32_t altmodeAckTxCount;
    uint32_t altmodeOtherRxCount;
    uint32_t altmodeLastOp;
    uint32_t dpUorSentCount;
    char ssrReason[128];
};
PowerTrace trace;
IOLock *traceLock;
IOLock *glinkLock;
Session *activeSession;
bool glinkPaused, cachedOnline;
QcomGlinkChannel *activePmicChannel;
QcomGlinkChannel *activeAudioChannel;
QcomGlinkChannel *activeQrtrChannel;
QcomGlinkChannel *activeFastrpcChannel;
volatile unsigned hboostAck;
volatile int32_t hboostRc;
typedef void (*Opd2404AdspRxFn)(void *ctx, const uint8_t *data, uint32_t length);
typedef void (*Opd2404AdspStateFn)(void *ctx, int up);
Opd2404AdspRxFn audioRxCallback;
void *audioRxContext;
Opd2404AdspStateFn qrtrStateCallback;
Opd2404AdspRxFn qrtrRxCallback;
void *qrtrCbContext;
volatile unsigned qrtrLinkUp;
volatile unsigned qrtrActive;
Opd2404AdspStateFn fastrpcStateCallback;
Opd2404AdspRxFn fastrpcRxCallback;
void *fastrpcCbContext;
volatile unsigned fastrpcLinkUp;
volatile unsigned fastrpcActive;
volatile unsigned audioActive;
volatile int fastchgEnabled = 1;
volatile int ppsEnabled = 1;
volatile int otgEnabled = 1;
volatile int heatOffEnabled = 1; // boot argument opd2404-heat-off=0 disables emergency thermal shutdown
unsigned started;
int step;
void phase(int value) { __atomic_store_n(&step, value, __ATOMIC_RELEASE); }

OSSharedPtr<IOMemoryMap> window(uint64_t address, size_t size) {
    OSSharedPtr<IOMemoryDescriptor> m(IOMemoryDescriptor::withPhysicalAddress(address, size, kIODirectionInOut), OSNoRetain);
    return OSSharedPtr<IOMemoryMap>(m ? m->map(kIOMapInhibitCache) : nullptr, OSNoRetain);
}

void kick(void *ctx) {
    *static_cast<volatile uint32_t *>(ctx) = qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP);
    __asm__ volatile("dsb sy" ::: "memory");
}

// 对齐原厂 kernel_power_off 语义，RB_HALT | RB_QUICK 会落盘文件系统后迅速断电保护电芯。
void heatOff(void *, wait_result_t) {
    (void)reboot_kernel(0x08 | 0x400, nullptr); // RB_HALT | RB_QUICK
    thread_terminate(current_thread());
}

// 电池高温期间返回 true，以便未插电状态下也维持加快采样节拍。
bool watchHeat(Session *s, const PadBatteryReading &r) {
    const int32_t t = r.value[Temperature];
    if (!__atomic_load_n(&heatOffEnabled, __ATOMIC_ACQUIRE) || !(r.valid & (1u << Temperature)) || t < -4000 || t > 12000)
        return s->heat.high != 0;
    static bool going;
    uint64_t pause;
    nanoseconds_to_absolutetime(static_cast<uint64_t>(PadBatteryHeat::kPauseMs) * 1000000u, &pause);
    const unsigned before = s->heat.high;
    const bool off = s->heat.look(mach_absolute_time(), pause, t);
    if (s->heat.high > before)
        IOLog("battery: %d.%d C, too hot, look %u of %u (above 77 C: %u of %u)\n", t / 100, t / 10 % 10, s->heat.high,
              PadBatteryHeat::kHighLooks, s->heat.emergency, PadBatteryHeat::kEmergencyLooks);
    if (off && !going) {
        thread_t thread = THREAD_NULL;
        IOLog("battery: too hot, shutting down for battery safety\n");
        if (kernel_thread_start(heatOff, nullptr, &thread) == KERN_SUCCESS) { going = true; thread_deallocate(thread); }
    }
    return s->heat.high != 0;
}

void resetFastChargeSession(Session *s) {
    s->attachPolls = 0;
    s->classifyUntil = 0;
    s->hvWaitPolls = 0;
    s->weSuspendedCharger = false;
    s->bypassActive = false;
    s->fccInitialized = false;
    s->chgEnableRetrySent = false;
    s->unsuspendSent = false;
    s->pumpStepDownSent = false;
    s->pumpStepDownDeadline = 0;
    s->recoverStepDownSent = false;
    s->recoverFromExternalIclZero = false;
    s->recoverDeadline = 0;
    s->fastPollNeeded = false;
    s->fastPollMs = 2000u;
    s->chg.thermalSuspended = 0;
    s->chg.pdRequestedMv = 0;
    s->chg.qcRequestedMv = 0;
    s->chg.targetIclUa = 0;
    s->chg.appliedIclUa = 0;
    s->chg.targetFccUa = 0;
    s->chg.appliedFccUa = 0;
    s->chg.appliedFvMv = 0;
    s->chg.collapseCeilingUa = 0;
    s->chg.qcDetectSent = 0;
    s->chg.hvStage = kHvIdle;
    s->chg.mode = 0;
    s->chg.pumpVbusMv = s->chg.pumpIbusMa = 0;
    s->chg.pumpPowerMw = s->chg.adapterRatedWatts = 0;
}

bool enqueueSetCmd(Session *s, uint32_t op, uint32_t id, uint32_t value) {
    const uint8_t nextTail = static_cast<uint8_t>((s->cmdTail + 1u) & 15u);
    if (nextTail == s->cmdHead) return false;
    s->cmdQueue[s->cmdTail] = {op, id, value};
    s->cmdTail = nextTail;
    return true;
}

// Called with glinkLock held. Never mix a VOOC PHY exchange and a regular
// PD/QC SET. A SET ACK is not evidence of the voltage or current on the wire.
void pumpStop(Session *s) {
    (void)opd2404_svooc_update(nullptr,&s->chg);
    s->retryAt = 0;
    s->retryGiveUpAt = 0;
    if ((s->chg.voocFault == PadVoocTimeout || s->chg.voocFault == PadVoocArm ||
         s->chg.voocFault == PadVoocFrame) &&
        s->chg.voocRetries < 2 && !s->prepareSleep) {
        const uint32_t delayMs = 1000u << s->chg.voocRetries;
        clock_interval_to_deadline(delayMs,kMillisecondScale,&s->retryAt);
        clock_interval_to_deadline(delayMs + 1500u,kMillisecondScale,&s->retryGiveUpAt);
    }
    if (!s->prepareSleep) {
        if (s->pumpResetFailures < 255u) ++s->pumpResetFailures;
        clock_interval_to_deadline(6000, kMillisecondScale, &s->pumpCooldownUntil);
    }
    s->pumpPrepAck = false;
    s->pumpBuckLatched = false;
    s->pumpStableAt = 0;
    s->stablePumpTempDeciC = 0;
    s->tempStepStreak = 0;
    s->pumpStepDownSent = false;
    s->pumpStepDownDeadline = 0;
    s->pumpFailed = true;
    s->pumpAck = false;
    s->pumpAttempt = false;
    s->recovering = s->pumpIcl;
    s->recoverStepDownSent = false;
    s->recoverFromExternalIclZero = false;
    s->recoverDeadline = 0;
    if (s->recovering) clock_interval_to_deadline(1500, kMillisecondScale, &s->recoverDeadline);
    s->changed = true;
}

void pumpAck(Session *s, bool accepted) {
    const SetCmd &cmd = s->activeCmd;
    if (cmd.op != kUsbSet || cmd.id != kUsbPropIcl) return;
    if (s->pumpAttempt && !s->pumpIcl && cmd.value == s->pumpHoldUa) {
        if (accepted) s->pumpPrepAck = true;
        else { pumpStop(s); s->chg.voocFault = PadVoocBuck; }
        s->changed = true;
        return;
    }
    if (!s->pumpIcl) return;
    if (cmd.value == 0 && s->pumpAttempt) {
        if (accepted) s->pumpAck = true;
        else { pumpStop(s); s->chg.voocFault = PadVoocBuck; }
    } else if (cmd.value == 500000 && s->recovering) {
        s->restoreAck = accepted;
    }
    s->changed = true;
}

bool pumpControl(Session *s, const PadBatteryReading &r, bool source) {
    auto &c = s->chg;
    const auto *v = r.value;
    auto valid = [&](unsigned field) { return (r.valid & (1u<<field)) != 0; };
    uint32_t status = 0, generation = 0;
    const bool ucsiSink = &qcom_ucsi_connection && qcom_ucsi_connection(&generation,&status) &&
        padWallSink(status) && valid(TypecMode) && !v[TypecMode];
    const bool rawOnline = valid(Online) && v[Online] == 1;
    const bool pumpOnline = s->pumpIcl && (s->pumpAttempt || s->recovering) &&
        ucsiSink && (!s->pumpGeneration || generation == s->pumpGeneration) &&
        !source && !s->otgOnline &&
        valid(UsbVoltage) && v[UsbVoltage] >= 4000000 && v[UsbVoltage] <= 11500000;
    const bool online = rawOnline || pumpOnline;
    const bool discharged = valid(Online) && !v[Online] && valid(UsbVoltage) &&
        v[UsbVoltage] >= 0 && v[UsbVoltage] <= 800000;
    const bool detached = valid(Online) && !v[Online] && !source &&
        ((valid(UsbVoltage) && v[UsbVoltage] >= 0 && v[UsbVoltage] < 1000000) ||
         (!valid(UsbVoltage) && !s->pumpIcl && valid(CidStatus) && !v[CidStatus] &&
          valid(TypecCcOrientation) && !v[TypecCcOrientation]));
    const bool at5 = valid(UsbVoltage) && v[UsbVoltage] >= 4000000 && v[UsbVoltage] <= 5500000;
    const bool iclZero = valid(UsbLimit) && !v[UsbLimit];
    const bool iclBounded = valid(UsbLimit) && v[UsbLimit] >= 0 &&
                            (!s->pumpHoldUa || uint32_t(v[UsbLimit]) <= s->pumpHoldUa);
    const bool buckQuiet = valid(UsbCurrent) && v[UsbCurrent] >= -5000 && v[UsbCurrent] <= 5000;
    if (s->pumpAttempt && s->pumpIcl && s->pumpAck && iclBounded && buckQuiet)
        s->pumpBuckLatched = true;
    const bool buckReady = s->pumpAck && iclBounded && (buckQuiet || s->pumpBuckLatched);
    const bool restored = valid(UsbLimit) && v[UsbLimit] > 0;
    const bool buckRestored = restored && (!s->pumpIcl || s->restoreAck);
    const uint64_t now = mach_absolute_time();
    const uint32_t lastIbus = c.pumpIbusMa;
    const bool running = c.mode == PadModeSupervooc;
    c.pumpVbusMv = c.pumpIbusMa = c.adapterRatedWatts = c.pumpPowerMw = 0;
    if (c.mode == PadModeSupervooc) c.mode = 0;
    if (detached) {
        if (s->pumpAttempt) pumpStop(s);
        const bool physicalUnplug = (!valid(CidStatus) || v[CidStatus] == 0) &&
                                    (!valid(TypecCcOrientation) || v[TypecCcOrientation] == 0);
        const bool plugStillIn = !physicalUnplug &&
                                 ((valid(CidStatus) && v[CidStatus] == 1) ||
                                  (s->pumpCooldownUntil && now < s->pumpCooldownUntil));
        if (!plugStillIn) {
            s->pumpResetFailures = 0;
            s->pumpCooldownUntil = 0;
            s->pumpFailed = !opd2404_svooc_stopped(true);
        } else {
            (void)opd2404_svooc_stopped(true);
            s->pumpFailed = s->pumpResetFailures >= 2;
        }
        s->retryAt = 0;
        s->retryGiveUpAt = 0;
        s->stablePumpTempDeciC = 0;
        s->tempStepStreak = 0;
        s->pumpBuckLatched = false;
        s->pumpAdapter = s->pumpSubtype = 0;
        s->pumpStepDownSent = false;
        s->pumpStepDownDeadline = 0;
        s->recoverStepDownSent = false;
        s->recoverFromExternalIclZero = false;
        s->recoverDeadline = 0;
        c.voocRetries = c.voocFault = c.voocPhase = c.voocModel = c.voocCode = 0;
    }
    // Fresh sink-only evidence is required for every sample, including after
    // a UCSI role change. No fallback from a missing field to a default wall port.
    const bool sink = ucsiSink && (!s->pumpAttempt || s->pumpGeneration == generation);
    const bool holdAdapter = pumpOnline && s->pumpAdapter != 0 &&
        (!valid(AdapterType) || (v[AdapterType] != 17 && v[AdapterType] != 3 &&
         (v[AdapterType] != 1 || !&opd2404_usb_device_enumerated || !opd2404_usb_device_enumerated())));
    const int32_t adapterType = holdAdapter ? s->pumpAdapter : (valid(AdapterType) ? v[AdapterType] : -1);
    const int32_t adapterSubtype = holdAdapter ? s->pumpSubtype : (valid(AdapterSubtype) ? v[AdapterSubtype] : -1);
    const bool wall = online && adapterType >= 0 && adapterSubtype >= 0 &&
        padWallPort(adapterType, adapterSubtype, sink,
                    !&opd2404_usb_device_enumerated || opd2404_usb_device_enumerated(),
                    !&opd2404_dp_is_active || opd2404_dp_is_active(), source || s->otgOnline);
    const bool pumpActive = s->pumpAttempt && s->pumpIcl;
    const int32_t maxBattUa = pumpActive ? 16000000 : kScMaxBatteryUa;
    const int32_t maxUsbUv = pumpActive ? 11500000 : 11000000;
    const bool collapseOk = s->pumpAttempt || (valid(VbusCollapse) && v[VbusCollapse] == 0);
    const bool fresh = valid(Capacity) && v[Capacity] >= 0 && v[Capacity] < 10000 &&
        valid(Temperature) && v[Temperature] > 1500 && v[Temperature] <= 4800 &&
        valid(Current) && v[Current] >= -maxBattUa && v[Current] <= maxBattUa &&
        valid(Present) && v[Present] == 1 && valid(Voltage) && v[Voltage] >= 3404000 &&
        v[Voltage] < 4455000 && valid(Status) && v[Status] != 4 &&
        collapseOk && valid(UsbVoltage) &&
        v[UsbVoltage] >= 4000000 && v[UsbVoltage] <= maxUsbUv;
    if (!s->pumpAttempt && !s->recovering && wall && s->pumpGeneration &&
        generation != s->pumpGeneration && opd2404_svooc_stopped(true)) {
        s->pumpGeneration = generation;
        s->retryAt = 0;
        s->retryGiveUpAt = 0;
        s->pumpStepDownSent = false;
        s->pumpStepDownDeadline = 0;
        if (s->pumpResetFailures < 2) {
            s->pumpFailed = false;
            c.voocRetries = c.voocFault = c.voocPhase = c.voocModel = c.voocCode = 0;
        } else {
            s->pumpFailed = true;
        }
    }
    uint64_t age = 0;
    if (s->pollStart) absolutetime_to_nanoseconds(now - s->pollStart,&age);
    if (source || s->prepareSleep || (generation && generation != s->pumpGeneration)) {
        s->retryAt = 0;
        s->retryGiveUpAt = 0;
    }
    if (s->retryAt && now >= s->retryAt && !s->recovering) {
        if (wall && !at5 && s->retryGiveUpAt && now < s->retryGiveUpAt) {
            s->fastPollNeeded = true;
            s->fastPollMs = 80;
        } else {
            s->retryAt = 0;
            s->retryGiveUpAt = 0;
            if (wall && at5 && fresh && generation == s->pumpGeneration &&
                __atomic_load_n(&fastchgEnabled,__ATOMIC_ACQUIRE) && opd2404_svooc_retry()) {
                ++c.voocRetries;
                s->pumpFailed = false;
            }
        }
    }
    const bool allow = !s->prepareSleep && !s->pumpFailed && wall && fresh &&
        age < (s->pumpAttempt ? 5000000000ULL : 2500000000ULL) && s->pollStart && __atomic_load_n(&fastchgEnabled,__ATOMIC_ACQUIRE) &&
        &opd2404_charge_limit_pct && &opd2404_sc8547_eval_policy && !s->bypassActive &&
        !s->weSuspendedCharger && !s->chg.thermalSuspended && !s->otgInitPending;
    const int soc = fresh ? (v[Capacity]+50)/100 : -1;
    const int rawTemp = fresh ? v[Temperature]/10 : 0;
    int temp = rawTemp;
    if (!fresh || !s->pumpAttempt) {
        s->stablePumpTempDeciC = fresh ? static_cast<int16_t>(rawTemp) : 0;
        s->tempStepStreak = 0;
    } else {
        const bool hardBoundary = rawTemp <= 150 || rawTemp > 480;
        if (hardBoundary || s->stablePumpTempDeciC <= 0) {
            s->stablePumpTempDeciC = static_cast<int16_t>(rawTemp);
            s->tempStepStreak = 0;
        } else {
            const uint8_t rawCode = opd2404_charge_request_code(rawTemp);
            const uint8_t curCode = opd2404_charge_request_code(s->stablePumpTempDeciC);
            if (rawCode < curCode) {
                if (++s->tempStepStreak >= 2u) {
                    s->stablePumpTempDeciC = static_cast<int16_t>(rawTemp);
                    s->tempStepStreak = 0;
                }
            } else {
                s->stablePumpTempDeciC = static_cast<int16_t>(rawTemp);
                s->tempStepStreak = 0;
            }
            temp = s->stablePumpTempDeciC;
        }
    }
    if (!s->pumpAttempt && online && iclZero && !s->weSuspendedCharger && !source && !s->recovering) {
        // An interrupted boot may have left the buck in input suspend.
        s->restoreAck = false;
        s->pumpIcl = s->recovering = true;
        s->recoverStepDownSent = false;
        s->recoverFromExternalIclZero = true;
        clock_interval_to_deadline(1500, kMillisecondScale, &s->recoverDeadline);
        s->pumpFailed = true;
    }
    // Share this poll's sink and cell evidence with evaluateFastCharge, even
    // while waiting for OTG initialization or a fresh ICL readback.
    s->pumpCandidate = wall && fresh && opd2404_charge_request_code(temp) &&
        &opd2404_charge_limit_pct && soc < __atomic_load_n(&opd2404_charge_limit_pct,__ATOMIC_ACQUIRE);
    const bool permitted = allow && s->pumpCandidate && (s->pumpAttempt || opd2404_svooc_available()) &&
        opd2404_sc8547_eval_policy(soc,temp,running ? PAD_CHARGE_PROTO_SVOOC_CP : PAD_CHARGE_PROTO_DCP,
                                   v[UsbVoltage]/1000,lastIbus);
    const bool idle = !s->cmdWaiting && s->cmdHead == s->cmdTail;
    if (s->pumpAttempt && (!permitted || s->pumpErrors != c.cmdErr+c.cmdTimeout ||
        ((!s->pumpPrepAck || (s->pumpIcl && !buckReady)) && now >= s->pumpDeadline))) {
        pumpStop(s);
        if (!c.voocFault || c.voocFault == PadVoocPort)
            c.voocFault = !wall ? PadVoocPort : !fresh ? PadVoocGauge : !permitted ? PadVoocLimit : PadVoocBuck;
    }
    // 先回到 5 V，等待 UCSI 与电源类型稳定。禁止与升压请求共用一轮。
    if (!s->pumpAttempt && permitted && !s->recovering && !s->pumpFailed && restored) {
        if (&qcom_ucsi_ready && !qcom_ucsi_ready()) {
            s->fastPollNeeded = true;
            s->fastPollMs = 50;
            return true;
        }
        const bool stepDownSettled = !s->pumpStepDownSent || (valid(UsbVoltage) && v[UsbVoltage] <= 5350000);
        if (!at5 || !stepDownSettled || c.pdRequestedMv > 5000 || c.qcRequestedMv > 5000) {
            const bool purePdAtHv = valid(AdapterType) && v[AdapterType] >= 6 && v[AdapterType] <= 8 &&
                valid(AdapterSubtype) && v[AdapterSubtype] == 0 &&
                valid(UsbVoltage) && v[UsbVoltage] >= 7800000;
            if (purePdAtHv && c.pdRequestedMv != 5000) {
                s->pumpFailed = true;
                s->pumpStepDownSent = false;
                s->pumpStepDownDeadline = 0;
                return false;
            }
            if (!s->pumpStepDownSent && idle) {
                const bool pd = c.pdRequestedMv > 5000 || (v[AdapterType] >= 6 && v[AdapterType] <= 8);
                const bool qc = c.qcRequestedMv > 5000 || v[AdapterType] == 2 || v[AdapterType] == 9 ||
                                (valid(AdapterSubtype) && v[AdapterSubtype] == 4);
                if (pd || qc) {
                    enqueueSetCmd(s,kUsbSet,kUsbPropIcl,500000);
                    enqueueSetCmd(s,kBatterySet,pd ? kBattPropPdConfig : kBattPropQcConfig,5000);
                    if (pd) c.pdRequestedMv = 5000;
                    else c.qcRequestedMv = 5000;
                }
                s->pumpStepDownSent = true;
                clock_interval_to_deadline(1500, kMillisecondScale, &s->pumpStepDownDeadline);
            } else if (s->pumpStepDownSent && s->pumpStepDownDeadline && now >= s->pumpStepDownDeadline && !at5) {
                s->pumpFailed = true;
                s->pumpStepDownSent = false;
                s->pumpStepDownDeadline = 0;
                return false;
            }
            c.hvStage = kHvIdle;
            s->fastPollNeeded = true;
            s->fastPollMs = 250;
            return true;
        }
        s->pumpStepDownSent = false;
        s->pumpStepDownDeadline = 0;
        c.hvStage = kHvIdle;
        if (idle) {
            s->pumpHoldUa = padIdentifyIclUa(valid(UsbMax) ? v[UsbMax] : 0, v[UsbLimit]);
            if (c.collapseCeilingUa && c.collapseCeilingUa < s->pumpHoldUa)
                s->pumpHoldUa = c.collapseCeilingUa;
            if (s->pumpHoldUa && enqueueSetCmd(s,kUsbSet,kUsbPropIcl,s->pumpHoldUa) &&
                enqueueSetCmd(s,kBatterySet,kBattPropFv,opd2404_charge_float_mv(temp)*1000u)) {
                s->pumpAttempt = true;
                s->pumpGeneration = generation;
                s->pumpAdapter = v[AdapterType];
                s->pumpSubtype = v[AdapterSubtype];
                s->pumpErrors = c.cmdErr+c.cmdTimeout;
                s->restoreAck = s->pumpAck = s->pumpPrepAck = s->pumpBuckLatched = false;
                s->pumpStableAt = 0;
                s->stablePumpTempDeciC = static_cast<int16_t>(temp);
                s->tempStepStreak = 0;
                c.voocFault = PadVoocOk;
                clock_interval_to_deadline(2000,kMillisecondScale,&s->pumpDeadline);
            }
        } else {
            s->fastPollNeeded = true;
            s->fastPollMs = 80;
            return true;
        }
    } else if (s->pumpAttempt && s->pumpPrepAck && idle && (!s->pumpIcl || s->pumpAck)) {
        PadSvoocInputs in{};
        in.fresh = fresh; in.wall = wall; in.limitOk = permitted;
        in.soc = soc; in.tempDeciC = temp; in.cellMv = v[Voltage]/1000;
        in.dual = true;
        in.buckReady = buckReady;
        // ICL=0 ACK can precede both the limit and the current readbacks.
        const bool iclOk = s->pumpIcl || (at5 && restored && uint32_t(v[UsbLimit]) <= s->pumpHoldUa);
        const uint32_t maxBuckFvUv = (s->pumpIcl || temp >= 450) ? 4455000u : opd2404_charge_float_mv(temp)*1000u;
        if (!iclOk || !valid(BatteryVoltageMax) || v[BatteryVoltageMax] < 4000000 ||
            uint32_t(v[BatteryVoltageMax]) > maxBuckFvUv) {
            pumpStop(s);
            c.voocFault = PadVoocBuck;
        } else if (!opd2404_svooc_update(&in,&c)) {
            pumpStop(s);
        } else {
            if (c.mode == PadModeSupervooc && c.pumpIbusMa >= 1000) {
                if (!s->pumpStableAt) {
                    clock_interval_to_deadline(15000, kMillisecondScale, &s->pumpStableAt);
                } else if (now >= s->pumpStableAt) {
                    s->pumpResetFailures = 0;
                    s->pumpCooldownUntil = 0;
                }
            } else {
                s->pumpStableAt = 0;
            }
            if (c.voocIdentified && !s->pumpIcl && enqueueSetCmd(s,kUsbSet,kUsbPropIcl,0)) {
                s->pumpIcl = true;
                clock_interval_to_deadline(1500,kMillisecondScale,&s->pumpDeadline);
            }
        }
    }
    if (s->pumpAttempt) {
        c.fastchgEnabled = 1;
        c.targetIclUa = s->pumpIcl ? 0 : s->pumpHoldUa;
        if (valid(UsbLimit) && v[UsbLimit] >= 0) c.appliedIclUa = uint32_t(v[UsbLimit]);
        if (c.mode != PadModeSupervooc) c.mode = PAD_CHARGE_PROTO_DCP;
        s->fastPollNeeded = true;
        s->fastPollMs = buckReady ? 80 : 20;
        return true;
    }
    if (s->recovering || s->prepareSleep) {
        const bool stopped = opd2404_svooc_stopped(false);
        if (!stopped) (void)opd2404_svooc_update(nullptr,nullptr);
        // At a thermal transition the old FV may exceed the new ceiling.
        // Read back the lower limit before releasing input suspend.
        const bool tempValid = valid(Temperature) && v[Temperature] >= 0 && v[Temperature] <= 4800;
        const bool busOff = detached || discharged;
        // 退出直充时若已达到养护上限，先确认主充停用，再恢复输入限流。
        const bool mustStop = s->pumpIcl && !busOff && (!tempValid || !valid(Capacity) ||
            v[Capacity] < 0 || v[Capacity] > 10000 || !&opd2404_charge_limit_pct ||
            (v[Capacity]+50)/100 >= __atomic_load_n(&opd2404_charge_limit_pct,__ATOMIC_ACQUIRE));
        if (mustStop && (!valid(ChargerEnabled) || v[ChargerEnabled] != 0)) {
            if (idle && enqueueSetCmd(s,kBatterySet,kBattPropChgEnable,0)) s->weSuspendedCharger = true;
            s->fastPollNeeded = true;
            s->fastPollMs = 80;
            return true;
        }
        const uint32_t fv = tempValid ? opd2404_charge_float_mv(v[Temperature]/10)*1000u : 4130000u;
        const bool fvOk = !s->pumpIcl || busOff || mustStop || (tempValid && valid(BatteryVoltageMax) &&
            v[BatteryVoltageMax] >= 4000000 && uint32_t(v[BatteryVoltageMax]) <= fv);
        const bool buckSafeVbus = valid(UsbVoltage) && v[UsbVoltage] >= 4000000 && v[UsbVoltage] <= 9600000;
        const bool recoverTimeout = s->recovering && !s->prepareSleep && buckSafeVbus &&
            (s->recoverFromExternalIclZero || (s->recoverDeadline && now >= s->recoverDeadline));
        const bool voltReady = at5 || busOff || recoverTimeout;
        // Do not reconnect a suspended buck to a high voltage pump input.
        if (stopped && fvOk && voltReady && (buckRestored || (busOff && (!s->pumpIcl || s->restoreAck)))) {
            s->restoreAck = s->pumpIcl = s->recovering = false;
            s->recoverStepDownSent = false;
            s->recoverFromExternalIclZero = false;
            s->recoverDeadline = 0;
            if (at5) {
                c.hvStage = kHvIdle;
                c.pdRequestedMv = c.qcRequestedMv = 0;
            }
            c.appliedIclUa = restored ? uint32_t(v[UsbLimit]) : 0;
            s->sleepSafe = s->prepareSleep && !s->cmdWaiting && s->cmdHead == s->cmdTail;
        } else if (!s->cmdWaiting && s->cmdHead == s->cmdTail) {
            if (online && !at5 && !source && stopped && !s->recoverStepDownSent && !recoverTimeout) {
                const bool pd = adapterType >= 6 && adapterType <= 8;
                if (pd || c.pdRequestedMv > 5000) enqueueSetCmd(s,kBatterySet,kBattPropPdConfig,5000);
                else if (c.qcRequestedMv > 5000 ||
                         adapterType == 2 || adapterType == 9 ||
                         adapterSubtype == 4)
                    enqueueSetCmd(s,kBatterySet,kBattPropQcConfig,5000);
                s->recoverStepDownSent = true;
            }
            if (stopped && (at5 || recoverTimeout) && !fvOk && tempValid)
                enqueueSetCmd(s,kBatterySet,kBattPropFv,fv);
            else if (stopped && fvOk && voltReady && s->pumpIcl && !buckRestored) {
                enqueueSetCmd(s, kUsbSet, kUsbPropIcl, 0xffffffffu);
                enqueueSetCmd(s, kUsbSet, kUsbPropIcl, 500000u);
            }
        }
        s->fastPollNeeded = true;
        s->fastPollMs = 80;
        if (s->prepareSleep || s->recovering) return true;
    }
    return false;
}

void evaluateFastCharge(Session *s, const PadBatteryReading &r) {
    const uint32_t valid = r.valid;
    const int32_t *v = r.value;
    const int socPct = ((valid & (1u << Capacity)) && v[Capacity] >= 0 && v[Capacity] <= 10000)
        ? static_cast<int>((v[Capacity] + 50) / 100) : -1;
    const bool enabled = __atomic_load_n(&fastchgEnabled, __ATOMIC_ACQUIRE) != 0;
    s->chg.fastchgEnabled = enabled ? 1u : 0u;
    s->fastPollNeeded = false;
    s->fastPollMs = 2000u;

    const bool online = (valid & (1u << Online)) && v[Online] == 1;
    if (!online) {
        resetFastChargeSession(s);
        if (&opd2404_sc8547_on_unplug) {
            const bool tempOkUnplug = (valid & (1u << Temperature)) && v[Temperature] >= -4000 && v[Temperature] <= 12000;
            const int tempDeciUnplug = tempOkUnplug ? static_cast<int>(v[Temperature] / 10) : 250;
            opd2404_sc8547_on_unplug(socPct, tempDeciUnplug);
        }
        return;
    }

    if (!enabled) {
        if (s->chg.pdRequestedMv > 5000u) {
            enqueueSetCmd(s, kBatterySet, kBattPropPdConfig, 5000u);
            s->chg.pdRequestedMv = 5000u;
            s->fastPollNeeded = true;
        }
        if (s->chg.qcRequestedMv > 5000u) {
            enqueueSetCmd(s, kBatterySet, kBattPropQcConfig, 5000u);
            s->chg.qcRequestedMv = 5000u;
            s->fastPollNeeded = true;
        }
        /* Gemini-R3-01: 关闭快充（fastchg_enable=0）时仍需照常评估电池养护上限（charge_limit_pct） */
        const bool tempOkOff = (valid & (1u << Temperature)) && v[Temperature] >= -4000 && v[Temperature] <= 12000;
        const int tempDeciOff = tempOkOff ? static_cast<int>(v[Temperature] / 10) : 250;
        const int32_t vbusUvOff = (valid & (1u << UsbVoltage)) ? v[UsbVoltage] : 0;
        const uint32_t vbusMvOff = vbusUvOff > 0 ? static_cast<uint32_t>(vbusUvOff / 1000) : 5000u;
        const uint32_t ibusMaOff = ((valid & (1u << UsbCurrent)) && v[UsbCurrent] > 0)
            ? static_cast<uint32_t>(v[UsbCurrent] / 1000) : 0u;
        const bool limitAllowOff = (&opd2404_sc8547_eval_policy != nullptr)
            ? opd2404_sc8547_eval_policy(socPct, tempDeciOff, 1u, vbusMvOff, ibusMaOff)
            : true;
        if (!tempOkOff || !limitAllowOff) {
            if (!(valid & (1u << ChargerEnabled)) || v[ChargerEnabled] != 0) {
                enqueueSetCmd(s, kBatterySet, kBattPropChgEnable, 0u);
                s->weSuspendedCharger = true;
            }
            s->chg.targetIclUa = 500000u;
            s->chg.targetFccUa = 0u;
        } else if (s->weSuspendedCharger) {
            enqueueSetCmd(s, kBatterySet, kBattPropChgEnable, 1u);
            s->weSuspendedCharger = false;
            s->chg.thermalSuspended = 0;
        }
        s->chg.hvStage = kHvIdle;
        s->chg.mode = 0;
        if (&opd2404_clamshell_reevaluate) opd2404_clamshell_reevaluate();
        return;
    }

    ++s->attachPolls;
    const bool tempOk = (valid & (1u << Temperature)) && v[Temperature] >= -4000 && v[Temperature] <= 12000;
    const int32_t temp = tempOk ? v[Temperature] : 2500; // centi-Celsius (2500 = 25.00 C)

    // Official OPD2404 FDT thermal boundaries (oplus,comm batt-them-thr: 0C, 5C, 45C, 53C).
    if (!tempOk || temp < 0 || temp >= 5300) {
        s->chg.thermalSuspended = 1;
    } else if (s->chg.thermalSuspended && temp >= 200 && temp <= 5000) {
        s->chg.thermalSuspended = 0;
    }

    const bool coldBand = !s->chg.thermalSuspended && temp < 500;
    const bool warmBand = !s->chg.thermalSuspended && temp >= 4500;
    const bool normalBand = !s->chg.thermalSuspended && !coldBand && !warmBand;

    const int32_t vbusUv = (valid & (1u << UsbVoltage)) ? v[UsbVoltage] : 0;
    const int32_t vbattUv = (valid & (1u << Voltage)) ? v[Voltage] : 0;
    const int32_t ibattUa = (valid & (1u << Current)) ? v[Current] : 0;
    const int32_t status = (valid & (1u << Status)) ? v[Status] : 0;
    // OPD2404 FDT oplus_spec,vbus_ov_thr_mv = 10200 mV. Never exceed 9V on PM8550B buck.
    const bool vbusOverVolt = vbusUv > 10000000;
    const bool isFullOrTail = (status == 4) || (vbattUv >= 4420000 && ibattUa > -500000);
    const uint64_t now = mach_absolute_time();
    if (!s->classifyUntil) clock_interval_to_deadline(2000,kMillisecondScale,&s->classifyUntil);
    const bool identifying = now < s->classifyUntil || s->retryAt || s->otgInitPending ||
        s->chg.ppsPending ||
        (enabled && !s->pumpFailed && s->pumpCandidate) ||
        !(valid & (1u << AdapterSubtype)) || v[AdapterSubtype] == 1 || v[AdapterSubtype] == 2;
    const bool allowHv = !identifying && normalBand && !vbusOverVolt && !isFullOrTail;

    // Exact Android oplus_chg_8350_get_charger_type mapping (verified from oplus_chg_v2.ko):
    //   adap == 6 (PD), 7 (PD_DRP), 8 (PPS), 17 (PD_SDP with UsbCommCapable=1)
    //   subtype == 4 -> QC2 (type 11); subtype == 1 -> VOOC (type 13); subtype == 2 -> SVOOC (type 14)
    // Match stock Android: never force 9V PD re-negotiation on adap == 17 (PD_SDP USB-C dock/monitor)
    // since switching PDO from 5V->9V disrupts USB-C DP AltMode on pass-through hubs/monitors.
    const int32_t adap = (valid & (1u << AdapterType)) ? v[AdapterType] : 0;
    const int32_t sub = (valid & (1u << AdapterSubtype)) ? v[AdapterSubtype] : 0;
    const bool isPdWall = (adap == 6 || adap == 7 || adap == 8);
    const bool isPdSdp = (adap == 17);
    const bool isPd = isPdWall || isPdSdp;
    const bool isQc = !isPd && (sub == 4);
    const bool isVooc = !isPd && (sub == 1 || sub == 2);
    const bool isDcp = !isPd && !isQc && !isVooc && (adap == 2 || adap == 9);
    const bool isTypeC = !isPd && !isQc && !isVooc && (adap == 5);
    const bool isCdp = !isPd && !isQc && !isVooc && (adap == 3);

    if (s->chg.thermalSuspended) {
        if (s->chg.pdRequestedMv > 5000u) {
            enqueueSetCmd(s, kBatterySet, kBattPropPdConfig, 5000u);
            s->chg.pdRequestedMv = 5000u;
        }
        if (s->chg.qcRequestedMv > 5000u) {
            enqueueSetCmd(s, kBatterySet, kBattPropQcConfig, 5000u);
            s->chg.qcRequestedMv = 5000u;
        }
        if (!(valid & (1u << ChargerEnabled)) || v[ChargerEnabled] != 0) {
            enqueueSetCmd(s, kBatterySet, kBattPropChgEnable, 0u);
            s->weSuspendedCharger = true;
        }
        s->chg.hvStage = kHvIdle;
        s->chg.targetIclUa = 500000u;
        s->chg.targetFccUa = 0u;
        return;
    }

    // 接入 SC8547A 电池养护上限（hw.opd2404_charge_limit_pct）与电芯温控阶梯评估
    const int tempDeciC = static_cast<int>(temp / 10);
    const uint32_t vbusMv = vbusUv > 0 ? static_cast<uint32_t>(vbusUv / 1000) : 0u;
    const uint32_t ibusMa = ((valid & (1u << UsbCurrent)) && v[UsbCurrent] > 0)
        ? static_cast<uint32_t>(v[UsbCurrent] / 1000) : 0u;
    uint8_t evalProto = s->chg.mode;
    if (evalProto == 0u) {
        if (isVooc) evalProto = sub == 1 ? 10u : 3u;
        else if (isPd) evalProto = (vbusMv >= 7800u) ? 6u : 5u;
        else if (isQc) evalProto = (vbusMv >= 7800u) ? 8u : 7u;
        else if (isDcp) evalProto = 3u;
        else if (isTypeC) evalProto = 4u;
        else if (isCdp) evalProto = 2u;
        else evalProto = 1u;
    }
    const bool limitPolicyAllow = (&opd2404_sc8547_eval_policy != nullptr)
        ? opd2404_sc8547_eval_policy(socPct, tempDeciC, evalProto, vbusMv, ibusMa)
        : true;
    if (!limitPolicyAllow) {
        if (s->chg.pdRequestedMv > 5000u) {
            enqueueSetCmd(s, kBatterySet, kBattPropPdConfig, 5000u);
            s->chg.pdRequestedMv = 5000u;
        }
        if (s->chg.qcRequestedMv > 5000u) {
            enqueueSetCmd(s, kBatterySet, kBattPropQcConfig, 5000u);
            s->chg.qcRequestedMv = 5000u;
        }
        if (!(valid & (1u << ChargerEnabled)) || v[ChargerEnabled] != 0) {
            enqueueSetCmd(s, kBatterySet, kBattPropChgEnable, 0u);
            s->weSuspendedCharger = true;
        }
        s->chg.hvStage = kHvIdle;
        s->chg.targetIclUa = 500000u;
        s->chg.targetFccUa = 0u;
        return;
    }

    if ((valid & (1u << ChargerEnabled)) && v[ChargerEnabled] == 1) {
        s->chgEnableRetrySent = false;
    s->unsuspendSent = false;
    }
    if ((valid & (1u << ChargerEnabled)) && v[ChargerEnabled] == 0 &&
        !s->bypassActive && !isFullOrTail &&
        (s->weSuspendedCharger || !s->chgEnableRetrySent)) {
        enqueueSetCmd(s, kBatterySet, kBattPropChgEnable, 1u);
        s->weSuspendedCharger = false;
        s->chgEnableRetrySent = true;
        s->fastPollNeeded = true;
    }
    if (!s->unsuspendSent && !s->bypassActive && !isFullOrTail &&
        ((valid & (1u << UsbCurrent)) && v[UsbCurrent] == 0)) {
        if (enqueueSetCmd(s, kUsbSet, kUsbPropIcl, 0xffffffffu)) {
            s->unsuspendSent = true;
            s->fastPollNeeded = true;
            s->fastPollMs = 250u;
        }
    }

    // 0. Match Android oplus,comm official Float Voltage via BATT_VOLT_MAX (0x31:8, in uV):
    //    0..5C -> 4430 mV, 5..45C -> 4455 mV, 45..53C -> 4130 mV.
    const uint32_t wantFvMv = warmBand ? 4130u : (coldBand ? 4430u : 4455u);
    if (s->chg.appliedFvMv != wantFvMv) {
        if (enqueueSetCmd(s, kBatterySet, kBattPropFv, wantFvMv * 1000u)) {
            s->chg.appliedFvMv = wantFvMv;
        }
    }

    // 1. Exact Android oplus_wired_qc_config_work / oplus_wired_pd_config_work HV sequence:
    //    Step A: Trigger QC detect once on dedicated DCP chargers (never on SDP/CDP).
    if (isDcp && allowHv && !s->chg.qcDetectSent && s->attachPolls >= 2) {
        enqueueSetCmd(s, kBatterySet, kBattPropQcConfig, 0u);
        s->chg.qcDetectSent = 1;
        s->fastPollNeeded = true;
        s->fastPollMs = 1000u;
    }

    const bool vbusHigh = vbusUv >= 7800000;
    if (isPdWall || isQc) {
        if (!allowHv || vbusOverVolt) {
            // Step down to 5V on warm/cold/full/OVP.
            if (isPdWall && s->chg.pdRequestedMv != 5000u) {
                enqueueSetCmd(s, kBatterySet, kBattPropPdConfig, 5000u);
                s->chg.pdRequestedMv = 5000u;
                s->fastPollNeeded = true;
                s->fastPollMs = 800u;
            } else if (isQc && s->chg.qcRequestedMv != 5000u) {
                enqueueSetCmd(s, kBatterySet, kBattPropQcConfig, 5000u);
                s->chg.qcRequestedMv = 5000u;
                s->fastPollNeeded = true;
                s->fastPollMs = 800u;
            }
            if (s->chg.hvStage != kHvFallback5V) s->chg.hvStage = kHvIdle;
        } else if (vbusHigh) {
            s->chg.hvStage = kHvActive9V;
            s->hvWaitPolls = 0;
        } else if (s->chg.hvStage == kHvIdle) {
            // Match Android: configure SC8547A master+slave PDQC OVP & drop ICL to 500 mA BEFORE requesting 9V!
            if (!opd2404_sc8547_set_pdqc_config || !opd2404_sc8547_set_pdqc_config() ||
                !enqueueSetCmd(s, kUsbSet, kUsbPropIcl, 500000u)) {
                s->chg.hvStage = kHvFallback5V;
                return;
            }
            s->chg.appliedIclUa = 500000u;
            s->chg.targetIclUa = 500000u;
            s->chg.hvStage = kHvDropIcl;
            s->hvWaitPolls = 0;
            s->fastPollNeeded = true;
            s->fastPollMs = 500u;
            return;
        } else if (s->chg.hvStage == kHvDropIcl) {
            // 只有主充输入回读已降至 500 mA 以内才允许常规升压。
            if (!(valid & (1u << UsbLimit)) || v[UsbLimit] <= 0 || v[UsbLimit] > 500000 ||
                vbusUv < 4000000 || vbusUv > 5500000 || !opd2404_svooc_stopped(false)) {
                s->chg.hvStage = kHvFallback5V;
                return;
            }
            if (isPdWall) {
                enqueueSetCmd(s, kBatterySet, kBattPropPdConfig, 9000u);
                s->chg.pdRequestedMv = 9000u;
            } else {
                enqueueSetCmd(s, kBatterySet, kBattPropQcConfig, 9000u);
                s->chg.qcRequestedMv = 9000u;
            }
            s->chg.hvStage = kHvWait9V;
            s->hvWaitPolls = 0;
            s->fastPollNeeded = true;
            s->fastPollMs = 600u;
            return;
        } else if (s->chg.hvStage == kHvWait9V) {
            if (isPdWall && s->chg.lastSetOp == kBatterySet &&
                s->chg.lastSetId == kBattPropPdConfig && s->chg.lastSetVal == 9000u &&
                s->chg.lastSetRc != 0) {
                s->chg.hvStage = kHvFallback5V;
                s->chg.pdRequestedMv = 5000u;
                s->fastPollNeeded = true;
                s->fastPollMs = 1000u;
            } else {
                ++s->hvWaitPolls;
                if (s->hvWaitPolls < 3) {
                    s->fastPollNeeded = true;
                    s->fastPollMs = 600u;
                    return;
                }
                // Exact Android oplus_chg_8350_set_qc_config fallback: VBUS < 8000 mV -> reset request to 5000 mV.
                if (isPdWall) {
                    enqueueSetCmd(s, kBatterySet, kBattPropPdConfig, 5000u);
                    s->chg.pdRequestedMv = 5000u;
                } else {
                    enqueueSetCmd(s, kBatterySet, kBattPropQcConfig, 5000u);
                    s->chg.qcRequestedMv = 5000u;
                }
                s->chg.hvStage = kHvFallback5V;
                s->fastPollNeeded = true;
                s->fastPollMs = 1000u;
            }
        }
    }

    // 2. Check VBUS collapse / weak cable brownout and cap ICL if needed.
    const bool collapsed = ((valid & (1u << VbusCollapse)) && v[VbusCollapse] != 0) ||
                           (vbusHigh && vbusUv < 7800000) ||
                           (!vbusHigh && vbusUv > 2000000 && vbusUv < 4400000);
    if (collapsed && s->chg.appliedIclUa > 750000u) {
        const uint32_t reduced = s->chg.appliedIclUa - 250000u;
        const uint32_t floorUa = reduced < 500000u ? 500000u : reduced;
        if (!s->chg.collapseCeilingUa || floorUa < s->chg.collapseCeilingUa) {
            s->chg.collapseCeilingUa = floorUa;
        }
    }

    // 3. Select safe ICL / FCC matching Android OPD2404 FDT (oplus,wired).
    const uint32_t usbMaxUa = (valid & (1u << UsbMax)) && v[UsbMax] > 0 ? static_cast<uint32_t>(v[UsbMax]) : 0u;
    uint32_t targetIcl = 500000u;
    uint32_t targetFcc = 1000000u;
    if (isPd) {
        if (vbusHigh) {
            // 9V PD buck fast charge: official pd-iclmax-ma = 2000 mA (18W), led_on-fccmax = 4000 mA.
            targetIcl = (usbMaxUa >= 500000u && usbMaxUa < 2000000u) ? usbMaxUa : 2000000u;
            targetFcc = 4000000u;
            s->chg.mode = 6;
        } else {
            // 5V PD: up to 5V 3A (15W) per adapter UsbMax.
            targetIcl = (usbMaxUa >= 500000u) ? (usbMaxUa > 3000000u ? 3000000u : usbMaxUa) : 1500000u;
            targetFcc = targetIcl + 200000u;
            if (targetFcc > 3000000u) targetFcc = 3000000u;
            s->chg.mode = 5;
        }
    } else if (isQc) {
        if (vbusHigh) {
            // 9V QC buck fast charge: official qc-iclmax-ma = 2000 mA (18W), led_on-fccmax = 4000 mA.
            targetIcl = 2000000u;
            targetFcc = 4000000u;
            s->chg.mode = 8;
        } else {
            // 5V fallback on QC/high-current wall adapter (e.g. max_ua >= 3A): up to 3A (15W) with collapse guard.
            targetIcl = (usbMaxUa >= 2500000u) ? (usbMaxUa > 3000000u ? 3000000u : usbMaxUa) : 2000000u;
            targetFcc = targetIcl >= 2500000u ? 3000000u : 2200000u;
            s->chg.mode = 7;
        }
    } else if (isVooc || isDcp) {
        targetIcl = (usbMaxUa >= 2500000u) ? (usbMaxUa > 3000000u ? 3000000u : usbMaxUa) : 2000000u;
        targetFcc = targetIcl >= 2500000u ? 3000000u : 2200000u;
        s->chg.mode = isVooc && sub == 1 ? PadModeVooc : 3;
    } else if (isTypeC) {
        targetIcl = (usbMaxUa >= 500000u) ? (usbMaxUa > 3000000u ? 3000000u : usbMaxUa) : 1500000u;
        targetFcc = targetIcl + 200000u;
        if (targetFcc > 3000000u) targetFcc = 3000000u;
        s->chg.mode = 4;
    } else if (isCdp) {
        targetIcl = 1500000u; // 5V 1.5A = 7.5W
        targetFcc = 1600000u;
        s->chg.mode = 2;
    } else {
        // SDP / unknown host port: strictly honor host USB budget (500 mA USB2 / 900 mA USB3).
        targetIcl = (usbMaxUa >= 500000u && usbMaxUa <= 900000u) ? usbMaxUa : 500000u;
        targetFcc = 1000000u;
        s->chg.mode = 1;
    }

    if (coldBand) {
        if (targetIcl > 1000000u) targetIcl = 1000000u;
        if (targetFcc > 1000000u) targetFcc = 1000000u;
    } else if (warmBand) {
        if (targetIcl > 1200000u) targetIcl = 1200000u;
        if (targetFcc > 1000000u) targetFcc = 1000000u;
    }
    if ((identifying || isVooc) && !vbusHigh) {
        const uint32_t ceiling = padIdentifyIclUa(usbMaxUa, 2000000);
        if (targetIcl > ceiling) targetIcl = ceiling;
        s->fastPollNeeded = true;
        s->fastPollMs = 250;
    }
    if (s->chg.collapseCeilingUa && targetIcl > s->chg.collapseCeilingUa) {
        targetIcl = s->chg.collapseCeilingUa;
    }

    // 3b. Full-charge & gaming thermal bypass: keep full USB ICL powering VSYS directly
    // from the wall adapter while dropping battery FCC to 0 uA when already full (100% CV tail)
    // or hot under load (SoC >= 72 C with >= 90% SoC), eliminating 4+ W of charging heat.
    const int32_t bypassSoc = (socPct >= 0) ? socPct : 0;
    int32_t maxSocTempMc = 0;
    if (&opd2404_thermal_now) {
        for (unsigned ti = 0; ti < 5; ++ti) {
            const int32_t tmc = __atomic_load_n(&opd2404_thermal_now[ti], __ATOMIC_RELAXED);
            if (tmc > maxSocTempMc && tmc < 150000) maxSocTempMc = tmc;
        }
    }
    const bool fullCutoff = (status == 4) || (bypassSoc >= 100 && vbattUv >= 4420000);
    const bool hotBypass = (bypassSoc >= 90 && maxSocTempMc >= 72000);
    if (!s->bypassActive) {
        if (fullCutoff || hotBypass) s->bypassActive = true;
    } else {
        if (bypassSoc < 85 || (bypassSoc <= 95 && maxSocTempMc < 65000)) s->bypassActive = false;
    }
    if (s->bypassActive) {
        targetFcc = 0u;
    }

    s->chg.targetIclUa = targetIcl;
    s->chg.targetFccUa = targetFcc;

    // 4. Ramp ICL safely in +500 mA steps so weak cables never hard-collapse.
    const bool hasLimit = (valid & (1u << UsbLimit)) && v[UsbLimit] >= 0;
    const uint32_t hwIcl = hasLimit ? static_cast<uint32_t>(v[UsbLimit]) : 500000u;
    const uint32_t curIcl = hwIcl > 0u ? hwIcl : 500000u;
    uint32_t stepIcl = targetIcl;
    if (stepIcl > curIcl + 500000u) {
        stepIcl = curIcl + 500000u;
        s->fastPollNeeded = true;
    }

    if (!s->fccInitialized || s->chg.appliedFccUa != targetFcc) {
        if (enqueueSetCmd(s, kBatterySet, kBattPropFcc, targetFcc)) {
            s->chg.appliedFccUa = targetFcc;
            s->fccInitialized = true;
        }
    }
    const bool iclZeroRecover = hasLimit && hwIcl == 0u && stepIcl > 0u;
    const bool iclDrifted = !collapsed && ((curIcl + 100000u < stepIcl) || (stepIcl + 100000u < curIcl));
    if (s->chg.appliedIclUa != stepIcl || iclDrifted || iclZeroRecover) {
        if (enqueueSetCmd(s, kUsbSet, kUsbPropIcl, stepIcl)) {
            s->chg.appliedIclUa = stepIcl;
            if (stepIcl < targetIcl) s->fastPollNeeded = true;
        }
    }
    if (s->attachPolls <= 4) s->fastPollNeeded = true;
}

// 只有最后一个角色命令确认且前两步无错，才算完成设置。
void otgAck(Session *s, bool ok)
{
    const auto &cmd = s->activeCmd;
    if (cmd.op != kUsbSet) return;
    if (cmd.id == kUsbPropOtgVbusEn) {
        // 停止命令未确认时仍按带电处理，继续撤销供电。
        s->vbusBoostApplied = ok ? int(cmd.value) : (cmd.value ? -1 : 1);
        if (!ok) s->chg.otgFault = 2;
        if (ok && !cmd.value) s->boostTries = 0;
        s->changed = true;
    } else if (cmd.id == kUsbPropOtgApEnable || cmd.id == kUsbPropOtgSwitch ||
               cmd.id == kUsbPropTypecMode) {
        if (!ok) { s->otgConfigFailed = true; s->chg.otgFault = 1; s->changed = true; }
        if (cmd.id == kUsbPropTypecMode) {
            s->otgApplied = s->otgConfigFailed ? -1 : int(cmd.value == kTypecRoleDrp);
            s->chg.otgFault = s->otgConfigFailed ? 1 : 0;
            s->changed = true;
        }
    }
}

bool otgSource(uint32_t status)
{
    const unsigned partner = status >> 29;
    return (status & (3u << 19)) == (3u << 19) && (partner == 0 || partner == 2 || partner == 4);
}

void otgPortChanged(Session *s)
{
    // CC 通知可能早于 UCSI 代次更新。只撤回尚未发出的开启请求，下一轮重新采样。
    s->reading.valid &= ~((1u << CidStatus) | (1u << TypecMode));
    if (s->cmdHead == s->cmdTail) return;
    const SetCmd &cmd = s->cmdQueue[s->cmdHead];
    if (cmd.op == kUsbSet && cmd.id == kUsbPropOtgVbusEn && cmd.value) s->chg.otgRequested = 0;
}

bool staleOtgBoost(const Session *s, const SetCmd &cmd, bool valid, uint32_t generation, uint32_t status)
{
    if (cmd.op != kUsbSet || cmd.id != kUsbPropOtgVbusEn || !cmd.value) return false;
    if (!s->chg.otgRequested || s->prepareSleep || !__atomic_load_n(&otgEnabled,__ATOMIC_ACQUIRE) ||
        cmd.ucsiValid != valid || cmd.generation != generation) return true;
    // 仅由本轮 CC 采样发起的请求允许走 Rd 路径，旧 Source 请求不能降级。
    return cmd.fromSource ? !valid || !otgSource(status) : valid && (status & (1u << 19));
}

void ppsStop(Session *s, uint8_t reason);

bool otgControl(Session *s, const PadBatteryReading &r, bool enabled,
                bool ucsi, uint32_t generation, uint32_t status, bool settled, uint64_t now)
{
    auto valid = [&](unsigned f) { return (r.valid & (1u << f)) != 0; };
    const auto *v = r.value;
    const bool connected = ucsi && (status & (1u << 19));
    const bool src = connected && (status & (1u << 20));
    const bool sink = connected && !src;
    const bool cid = valid(CidStatus) && v[CidStatus] == 1;
    const bool rd = cid && valid(TypecMode) && v[TypecMode] == 1;
    const bool unplug = !connected && valid(CidStatus) && !v[CidStatus] &&
        valid(TypecCcOrientation) && !v[TypecCcOrientation] && !rd;
    auto &c = s->chg;
    if (unplug || sink) {
        s->otgOnline = 0;
        if (unplug) s->otgDetached = false;
    }
    const bool source = !sink && (src ? otgSource(status) :
        (rd || (s->otgOnline && cid)));
    const int uv = valid(UsbVoltage) ? v[UsbVoltage] : -1;
    const bool at5 = uv >= 4400000 && uv <= 5500000;
    const bool own = c.otgRequested && s->vbusBoostApplied == 1;
    const bool offline = valid(Online) && !v[Online];
    const bool idle = !s->cmdWaiting && s->cmdHead == s->cmdTail;
    const bool on = valid(OtgVbus) && v[OtgVbus] == 1;
    if (settled) s->otgInitPending = false;
    if (source && s->pumpAttempt) pumpStop(s);
    if (source && s->ppsAttempt) ppsStop(s, PadPpsPort);
    const bool safe = !s->pumpAttempt && !s->pumpIcl && !s->recovering &&
        !s->ppsAttempt && !s->ppsRecovering &&
        opd2404_svooc_stopped(false) && opd2404_pps_stopped() && !opd2404_wcd_pump_owned();
    // 自供电压可能使 Online 置位。外部已有电压时不得从零启动升压。
    const bool canStart = offline && uv >= 0 && uv <= 800000;
    const bool newSource = src && source && generation != s->otgGeneration;
    const bool freshRd = !connected && rd && s->otgDetached && !s->boostBlocked;
    if ((newSource || freshRd) && canStart && safe && !on && s->vbusBoostApplied != 1) {
        s->otgDetached = s->boostBlocked = false;
        s->boostTries = 0;
        s->nextBoostRetry = 0;
    }
    if (source && ((!s->otgDetached && !s->boostBlocked) || uv > 5500000))
        s->otgGeneration = generation;
    const bool mismatch = own && (!at5 || (valid(OtgVbus) && !on)) && now >= s->nextBoostRetry;
    if (source && (uv > 5500000 || (mismatch && (!canStart || s->boostTries >= 3)))) {
        s->boostBlocked = true;
        c.otgFault = 4;
    }
    const bool want = enabled && !s->prepareSleep && !s->otgDetached && !s->boostBlocked && source && safe &&
                      (canStart || (own && (at5 || offline)) || (on && at5 && src));
    const bool active = own || on || s->vbusBoostApplied == 1;
    c.otgRequested = want;
    c.otgConfirmed = want && at5 && (valid(OtgVbus) ? on : own);
    if (qcom_dwc3_otg_hint) qcom_dwc3_otg_hint(c.otgConfirmed);
    if (c.otgConfirmed) {
        c.otgFault = 0;
        s->boostTries = 0;
    }
    // DRP 已识别出 Source 时直接升压，避免重刷角色打断供电。
    if (enabled && s->otgApplied == 1 && source && s->otgRearmPending)
        s->otgRearmPending = false;
    if (idle && !want && (active || (s->vbusBoostApplied < 0 && s->boostTries))) {
        if (enqueueSetCmd(s,kUsbSet,kUsbPropOtgVbusEn,0)) ++s->vbusBoostCmdCount;
    } else if (idle && !s->otgInitPending && !active && safe && !s->prepareSleep &&
               now >= s->nextOtgRearm &&
               ((!enabled && s->otgApplied != 0) ||
                (enabled && !sink && canStart &&
                 (s->otgApplied != 1 || (s->otgRearmPending && !source))))) {
        // 带盘启动或快拔快插时 CID 可能一直为 1，须先确认无外部供电并配置 DRP 才能识别 Source。
        s->otgConfigFailed = false;
        s->otgApplied = -1;
        enqueueSetCmd(s,kUsbSet,kUsbPropOtgApEnable,1);
        enqueueSetCmd(s,kUsbSet,kUsbPropOtgSwitch,enabled ? 1 : 0);
        enqueueSetCmd(s,kUsbSet,kUsbPropTypecMode,enabled ? kTypecRoleDrp : kTypecRoleSnk);
        s->otgRearmPending = false;
        ++s->otgRearmCount;
        clock_interval_to_deadline(2000,kMillisecondScale,&s->nextOtgRearm);
        clock_interval_to_deadline(60000,kMillisecondScale,&s->nextIdleDrpRefresh);
    } else if (idle && want && !c.otgConfirmed && canStart && s->otgApplied == 1 &&
               now >= s->nextBoostRetry) {
        const uint8_t slot = s->cmdTail;
        if (s->boostTries >= 3) {
            s->boostBlocked = true;
            c.otgFault = 4;
        } else if (enqueueSetCmd(s,kUsbSet,kUsbPropOtgVbusEn,1)) {
            s->cmdQueue[slot].generation = generation;
            s->cmdQueue[slot].ucsiValid = ucsi;
            s->cmdQueue[slot].fromSource = src;
            ++s->vbusBoostCmdCount;
            clock_interval_to_deadline(300u << s->boostTries++,kMillisecondScale,&s->nextBoostRetry);
            c.otgFault = 3;
        }
    }
    if (unplug && offline && !active && now >= s->nextIdleDrpRefresh) s->otgRearmPending = true;
    return source || src || active;
}

// Silicon-aligned USB-PD SPR PPS Dual-SC8547A controller.
// Runs serialized on caihong-pmic-glink under glinkLock; never touches WCD DP/DM or suspends buck (ICL stays 500 mA).
void ppsSetPhase(Session *s, uint8_t phase) {
    s->chg.ppsPhase = phase;
    if (phase > s->chg.ppsHighWaterPhase) s->chg.ppsHighWaterPhase = phase;
}

void ppsResetSession(Session *s, bool clearSticky = false) {
    s->ppsAttempt = false;
    s->ppsRecovering = false;
    s->ppsFailed = false;
    s->ppsUnsupported = false;
    s->ppsPdoQueryPending = false;
    s->ppsPdoWaiting = false;
    s->ppsStepDownSent = false;
    s->ppsRecoverSent = false;
    s->ppsPrepCmdsSent = false;
    s->ppsCenterSteps = 0;
    s->ppsLastScStep = 0;
    s->ppsGeneration = 0;
    s->ppsSessionCeilingMa = 0;
    s->ppsErrors = 0;
    s->ppsPdoDeadline = 0;
    s->ppsSettleUntil = 0;
    s->ppsKeepaliveAt = 0;
    s->ppsStartedAt = 0;
    s->ppsRetryAt = 0;
    s->ppsRecoverDeadline = 0;
    s->ppsLastMonitorAt = 0;
    s->ppsApdo = {};
    s->ppsReg = {};
    s->ppsLegs[0] = {};
    s->ppsLegs[1] = {};
    auto &c = s->chg;
    c.ppsActive = 0;
    c.ppsPending = 0;
    c.ppsPhase = PadPpsIdle;
    c.ppsFault = PadPpsOk;
    c.ppsPdoPos = 0;
    c.ppsRetries = 0;
    c.ppsRequestedMv = 0;
    c.ppsRequestedMa = 0;
    c.ppsApdoMaxMv = 0;
    c.ppsApdoMaxMa = 0;
    c.ppsTargetMa = 0;
    c.ppsPathDropMv = 0;
    c.ppsLegMa[0] = c.ppsLegMa[1] = 0;
    if (clearSticky) {
        s->ppsWallBrick = false;
        c.ppsHighWaterPhase = 0;
        c.ppsLastFault = 0;
        c.ppsGate = 0;
        c.ppsPdoBytes = 0;
        c.ppsPdoCount = 0;
        c.ppsRawApdo = 0;
    }
}

void ppsStop(Session *s, uint8_t reason) {
    // Mandatory fail-closed order: disable both SC8547A pumps & restore PDQC OVP BEFORE stepping VBUS down to 5V.
    (void)opd2404_pps_stop(reason);
    const bool wasActive = s->ppsAttempt;
    const bool hadHv = s->chg.ppsRequestedMv > 5000u || s->chg.ppsPhase >= PadPpsPreRamp;
    s->ppsAttempt = false;
    s->ppsPdoQueryPending = false;
    s->ppsPdoWaiting = false;
    s->ppsStepDownSent = false;
    s->ppsPrepCmdsSent = false;
    s->ppsSettleUntil = 0;
    s->ppsKeepaliveAt = 0;
    s->ppsStartedAt = 0;
    s->ppsLastMonitorAt = 0;
    s->ppsReg = {};
    s->chg.ppsActive = 0;
    s->chg.ppsFault = reason;
    if (reason != PadPpsOk) s->chg.ppsLastFault = reason;
    s->chg.ppsRequestedMv = 0;
    s->chg.ppsRequestedMa = 0;
    s->chg.ppsTargetMa = 0;
    s->chg.ppsPathDropMv = 0;
    s->chg.ppsLegMa[0] = s->chg.ppsLegMa[1] = 0;
    s->chg.pumpVbusMv = s->chg.pumpIbusMa = s->chg.pumpPowerMw = 0;

    const bool retryable = (reason == PadPpsPdoTimeout || reason == PadPpsCenterTimeout ||
                            reason == PadPpsMasterStart || reason == PadPpsSlaveStart);
    s->ppsRetryAt = 0;
    if (retryable && s->chg.ppsRetries < 2u && !s->prepareSleep) {
        const uint32_t delayMs = (reason == PadPpsPdoTimeout) ? 800u : 1500u;
        clock_interval_to_deadline(delayMs, kMillisecondScale, &s->ppsRetryAt);
    }
    s->ppsFailed = true;
    s->pumpFailed = true; // Skip 15s VOOC D+/D- timeout on pure PD/PPS adapters when falling back to 18W PD 9V.
    s->ppsRecovering = wasActive && hadHv;
    s->ppsRecoverSent = false;
    s->ppsRecoverDeadline = 0;
    if (s->ppsRecovering) {
        s->chg.ppsPhase = PadPpsRecover5V;
        clock_interval_to_deadline(1500, kMillisecondScale, &s->ppsRecoverDeadline);
    } else {
        s->chg.ppsPhase = PadPpsIdle;
    }
    s->changed = true;
}

void ppsAck(Session *s, bool accepted) {
    const SetCmd &cmd = s->activeCmd;
    if (cmd.op != kUsbSet) return;
    if (cmd.id != kPadUsbPropPpsVolt && cmd.id != kPadUsbPropPpsCurr) return;
    if (!s->ppsAttempt) return;
    if (!accepted) {
        ppsStop(s, PadPpsCmdErr);
        return;
    }
    if (cmd.id == kPadUsbPropPpsCurr) {
        const uint32_t settleMs = (s->chg.ppsPhase == PadPpsStartMaster || s->chg.ppsPhase == PadPpsStartSlave)
            ? 450u : 360u;
        clock_interval_to_deadline(settleMs, kMillisecondScale, &s->ppsSettleUntil);
        clock_interval_to_deadline(kPadPpsKeepaliveMs, kMillisecondScale, &s->ppsKeepaliveAt);
    }
    s->changed = true;
}

void ppsOnPdoReply(Session *s, const uint8_t *data, uint32_t bytes) {
    if (!s->ppsAttempt || s->chg.ppsPhase != PadPpsQueryPdo) return;
    if (!data || bytes == 0) {
        ppsStop(s, PadPpsPdoTimeout);
        return;
    }
    PadPpsApdo apdo{};
    const bool ok = padPpsParsePdoReply(data, bytes, &apdo);
    s->chg.ppsPdoBytes = apdo.rawLen;
    s->chg.ppsPdoCount = apdo.pdoCount;
    s->chg.ppsRawApdo = apdo.rawPdo;
    if (apdo.hasFixed5v && !apdo.usbCommOrDrd) {
        s->ppsWallBrick = true;
    }
    if (!ok) {
        if (apdo.hasFixed5v && apdo.pdoCount >= 1u) {
            s->ppsUnsupported = true;
            ppsStop(s, PadPpsNoApdo);
        } else {
            ppsStop(s, PadPpsPdoTimeout);
        }
        return;
    }
    s->ppsApdo = apdo;
    s->chg.ppsPdoPos = apdo.pos;
    s->chg.ppsApdoMaxMv = apdo.maxMv;
    s->chg.ppsApdoMaxMa = apdo.maxMa;
    const bool at5Now = (s->reading.valid & (1u << UsbVoltage)) &&
        s->reading.value[UsbVoltage] >= 4000000 && s->reading.value[UsbVoltage] <= 5500000;
    if (at5Now && s->chg.pdRequestedMv <= 5000u) {
        ppsSetPhase(s, PadPpsPrepareSc);
    } else {
        ppsSetPhase(s, PadPpsStepDown5V);
        clock_interval_to_deadline(2500, kMillisecondScale, &s->ppsRecoverDeadline);
    }
    s->changed = true;
}

bool ppsQueueRequest(Session *s, uint32_t mv, uint32_t ma) {
    const uint32_t qMv = padPpsQuantizeMv(&s->ppsApdo, mv);
    const uint32_t qMa = padPpsQuantizeMa(&s->ppsApdo, ma);
    if (!qMv || !qMa) return false;
    if (!enqueueSetCmd(s, kUsbSet, kPadUsbPropPpsVolt, qMv) ||
        !enqueueSetCmd(s, kUsbSet, kPadUsbPropPpsCurr, qMa)) {
        return false;
    }
    s->chg.ppsRequestedMv = qMv;
    s->chg.ppsRequestedMa = qMa;
    s->chg.pdRequestedMv = qMv;
    return true;
}

bool ppsControl(Session *s, const PadBatteryReading &r, bool source) {
    auto &c = s->chg;
    const auto *v = r.value;
    auto valid = [&](unsigned field) { return (r.valid & (1u << field)) != 0; };
    const uint64_t now = mach_absolute_time();

    uint32_t status = 0, generation = 0;
    const bool haveUcsi = &qcom_ucsi_connection && qcom_ucsi_connection(&generation, &status);
    c.ppsUcsiGen = generation;
    c.ppsUcsiStatus = status;
    const bool ucsiSink = haveUcsi && padPpsWallSink(status) && valid(TypecMode) && !v[TypecMode];
    const bool rawOnline = valid(Online) && v[Online] == 1;
    const bool ppsOnline = (s->ppsAttempt || s->ppsRecovering) &&
        ucsiSink && (!s->ppsGeneration || generation == s->ppsGeneration) &&
        !source && !s->otgOnline &&
        valid(UsbVoltage) && v[UsbVoltage] >= 4000000 && v[UsbVoltage] <= 10800000;
    const bool online = rawOnline || ppsOnline;
    const bool discharged = valid(Online) && !v[Online] && valid(UsbVoltage) &&
        v[UsbVoltage] >= 0 && v[UsbVoltage] <= 800000;
    const bool detached = valid(Online) && !v[Online] && !source &&
        ((valid(UsbVoltage) && v[UsbVoltage] >= 0 && v[UsbVoltage] < 1000000) ||
         (!valid(UsbVoltage) && !s->ppsAttempt && valid(CidStatus) && !v[CidStatus] &&
          valid(TypecCcOrientation) && !v[TypecCcOrientation]));
    const bool at5 = valid(UsbVoltage) && v[UsbVoltage] >= 4000000 && v[UsbVoltage] <= 5500000;
    const bool idle = !s->cmdWaiting && s->cmdHead == s->cmdTail && !s->ppsPdoWaiting && !s->ppsPdoQueryPending;

    if (source && s->ppsAttempt) ppsStop(s, PadPpsPort);

    if (detached) {
        if (s->ppsAttempt) ppsStop(s, PadPpsPort);
        const bool physicalUnplug = (!valid(CidStatus) || v[CidStatus] == 0) &&
                                    (!valid(TypecCcOrientation) || v[TypecCcOrientation] == 0);
        if (physicalUnplug && !s->ppsRecovering && opd2404_pps_stopped()) {
            ppsResetSession(s, true);
        }
    }

    if (s->ppsRecovering || (s->prepareSleep && (s->ppsAttempt || !opd2404_pps_stopped()))) {
        if (s->ppsAttempt) ppsStop(s, PadPpsPort);
        const bool stopped = opd2404_pps_stopped();
        if (!stopped) (void)opd2404_pps_stop(PadPpsPort);
        const bool busOff = detached || discharged;
        const bool recoverTimeout = s->ppsRecoverDeadline && now >= s->ppsRecoverDeadline;
        if (stopped && (at5 || busOff || recoverTimeout) && idle) {
            s->ppsRecovering = false;
            s->ppsRecoverSent = false;
            s->ppsRecoverDeadline = 0;
            c.ppsPhase = PadPpsIdle;
            c.ppsActive = 0;
            if (at5) {
                c.hvStage = kHvIdle;
                c.pdRequestedMv = 0;
            }
            return false;
        }
        if (stopped && online && !at5 && !source && !s->ppsRecoverSent && idle) {
            enqueueSetCmd(s, kUsbSet, kUsbPropIcl, 500000u);
            enqueueSetCmd(s, kBatterySet, kBattPropPdConfig, 5000u);
            c.pdRequestedMv = 5000u;
            s->ppsRecoverSent = true;
        }
        s->fastPollNeeded = true;
        s->fastPollMs = 80u;
        return true;
    }

    if (!s->ppsAttempt && !s->ppsRecovering && s->ppsGeneration && generation && generation != s->ppsGeneration &&
        opd2404_pps_stopped()) {
        ppsResetSession(s, false);
    }

    const int32_t adap = valid(AdapterType) ? v[AdapterType] : -1;
    const int32_t sub = valid(AdapterSubtype) ? v[AdapterSubtype] : -1;
    const bool isPpsAdapter = ((adap == 6 || adap == 7 || adap == 8) && sub <= 0) ||
                              (ppsOnline && (adap == 0 || adap == 6 || adap == 7 || adap == 8) && sub <= 0);
    const bool sink = ucsiSink && (!s->ppsAttempt || s->ppsGeneration == generation);
    const bool usbOrDp = !&opd2404_usb_device_enumerated || opd2404_usb_device_enumerated() ||
                         !&opd2404_dp_is_active || opd2404_dp_is_active();
    const bool wallPps = online && isPpsAdapter && sink && !usbOrDp && !source && !s->otgOnline;

    const bool enabled = __atomic_load_n(&fastchgEnabled, __ATOMIC_ACQUIRE) != 0 &&
                         __atomic_load_n(&ppsEnabled, __ATOMIC_ACQUIRE) != 0;
    const bool freshBase = valid(Capacity) && v[Capacity] >= 0 && v[Capacity] < 10000 &&
        valid(Temperature) && v[Temperature] >= 1510 && v[Temperature] <= 4800 &&
        valid(Current) && v[Current] >= -11000000 && v[Current] <= 11000000 &&
        valid(Present) && v[Present] == 1 && valid(Voltage) && v[Voltage] >= 3404000 &&
        v[Voltage] < 4455000 && valid(Status) && v[Status] != 4 &&
        valid(UsbVoltage) && v[UsbVoltage] >= 4000000 && v[UsbVoltage] <= 10500000;
    const int soc = freshBase ? (v[Capacity] + 50) / 100 : -1;
    const int tempDeciC = freshBase ? (v[Temperature] / 10) : 0;
    const uint32_t cellMv = freshBase ? uint32_t(v[Voltage] / 1000) : 0u;
    const int limitPct = &opd2404_charge_limit_pct
        ? __atomic_load_n(&opd2404_charge_limit_pct, __ATOMIC_ACQUIRE)
        : OPD2404_CHARGE_LIMIT_DEFAULT_PCT;
    c.ppsPending = (enabled && !s->ppsFailed && !s->ppsUnsupported && !s->prepareSleep &&
                    online && isPpsAdapter && !source && !s->otgOnline &&
                    (!freshBase || (soc >= 0 && soc < 98 && soc < limitPct && cellMv < 4400u)))
        ? 1u : 0u;

    if (s->ppsRetryAt && now >= s->ppsRetryAt && !s->ppsAttempt) {
        s->ppsRetryAt = 0;
        if (wallPps && freshBase && generation == s->ppsGeneration && enabled && !s->prepareSleep) {
            ++c.ppsRetries;
            s->ppsFailed = false;
        }
    }

    if (!s->ppsAttempt) {
        uint8_t gate = 0;
        if (online) {
            if (!isPpsAdapter) gate |= 0x01u;
            if (!sink) gate |= 0x02u;
            if (usbOrDp) gate |= 0x04u;
            if ((&qcom_ucsi_ready && !qcom_ucsi_ready()) || !idle) gate |= 0x08u;
            if (!freshBase || soc < 0 || soc >= 98 || soc >= limitPct ||
                tempDeciC < 155 || tempDeciC > 445 || cellMv >= 4400u) gate |= 0x10u;
            if (!opd2404_svooc_stopped(false) || !opd2404_pps_available()) gate |= 0x20u;
            if (s->ppsFailed || s->ppsUnsupported) gate |= 0x40u;
            if (!enabled || source || s->otgOnline || s->prepareSleep ||
                s->pumpAttempt || s->pumpIcl || s->recovering || s->bypassActive ||
                s->weSuspendedCharger || s->chg.thermalSuspended || s->otgInitPending) gate |= 0x80u;
        }
        c.ppsGate = gate;
        if (!wallPps || !enabled || s->ppsFailed || s->ppsUnsupported || s->prepareSleep ||
            s->pumpAttempt || s->pumpIcl || s->recovering || s->bypassActive ||
            s->weSuspendedCharger || s->chg.thermalSuspended || s->otgInitPending) {
            return false;
        }
        if (!freshBase || soc < 0 || soc >= 98 || soc >= limitPct ||
            tempDeciC < 155 || tempDeciC > 445 || cellMv >= 4400u ||
            !opd2404_svooc_stopped(false) || !opd2404_pps_available()) {
            return false;
        }
        if ((&qcom_ucsi_ready && !qcom_ucsi_ready()) || !idle) {
            s->fastPollNeeded = true;
            s->fastPollMs = 50u;
            return true;
        }
        if (&opd2404_sc8547_eval_policy &&
            !opd2404_sc8547_eval_policy(soc, tempDeciC, PAD_CHARGE_PROTO_PD5V, uint32_t(v[UsbVoltage] / 1000), 0)) {
            c.ppsGate |= 0x80u;
            return false;
        }
        c.ppsGate = 0;
        s->ppsAttempt = true;
        s->ppsGeneration = generation;
        s->ppsErrors = c.cmdErr + c.cmdTimeout;
        s->ppsStepDownSent = false;
        s->ppsPrepCmdsSent = false;
        s->ppsCenterSteps = 0;
        s->ppsLastScStep = 0;
        s->ppsSessionCeilingMa = 0;
        s->ppsReg = {};
        s->ppsSettleUntil = 0;
        s->ppsKeepaliveAt = 0;
        s->ppsStartedAt = 0;
        s->ppsLastMonitorAt = 0;
        c.ppsActive = 0;
        c.ppsFault = PadPpsOk;
        // Inspect 0x10004 Source Capabilities FIRST before touching VBUS so Fixed-PD chargers are never disturbed.
        ppsSetPhase(s, PadPpsQueryPdo);
    }

    // Active PPS session guard checks
    const bool policyOk = !&opd2404_sc8547_eval_policy ||
        opd2404_sc8547_eval_policy(soc, tempDeciC,
            c.ppsActive ? PAD_CHARGE_PROTO_PPS_CP : PAD_CHARGE_PROTO_PD5V,
            uint32_t(v[UsbVoltage] / 1000),
            (valid(UsbCurrent) && v[UsbCurrent] > 0) ? uint32_t(v[UsbCurrent] / 1000) : 0u);
    if (!wallPps || !freshBase || !enabled || s->prepareSleep || soc >= limitPct || soc >= 98 ||
        !policyOk || s->ppsErrors != c.cmdErr + c.cmdTimeout) {
        const uint8_t reason = !wallPps ? PadPpsPort : (!freshBase || !policyOk || soc >= limitPct || soc >= 98)
            ? PadPpsLimitDone : PadPpsCmdErr;
        ppsStop(s, reason);
        return true;
    }

    const uint32_t buckMv = (valid(UsbVoltage) && v[UsbVoltage] > 0) ? uint32_t(v[UsbVoltage] / 1000) : 0u;
    const uint32_t buckMa = (valid(UsbCurrent) && v[UsbCurrent] > 0) ? uint32_t(v[UsbCurrent] / 1000) : 0u;
    const uint32_t buckMw = uint32_t(uint64_t(buckMv) * buckMa / 1000u);

    auto publishPpsActive = [&]() {
        c.fastchgEnabled = 1;
        c.ppsActive = 1;
        c.mode = PAD_CHARGE_PROTO_PD9V; // Keep Mode=6 so installed v0.6.88 PadCompanion displays PD Fast badge + full wattage.
        c.hvStage = kHvActive9V;
        c.targetIclUa = 500000u;
        if (valid(UsbLimit) && v[UsbLimit] >= 0) c.appliedIclUa = uint32_t(v[UsbLimit]);
        c.pumpVbusMv = (s->ppsLegs[0].vbus + s->ppsLegs[1].vbus) / 2u;
        c.pumpIbusMa = s->ppsLegs[0].ibus + s->ppsLegs[1].ibus;
        c.pumpPowerMw = padPumpPowerMw(s->ppsLegs);
        c.adapterRatedWatts = s->ppsApdo.ratedWatts ? s->ppsApdo.ratedWatts : 45u;
        c.ppsLegMa[0] = s->ppsLegs[0].ibus;
        c.ppsLegMa[1] = s->ppsLegs[1].ibus;
    };

    if (!idle || (s->ppsSettleUntil && now < s->ppsSettleUntil)) {
        if (c.ppsPhase >= PadPpsAcquire) {
            publishPpsActive();
            s->fastPollNeeded = true;
            s->fastPollMs = 150u;
        } else {
            c.mode = PAD_CHARGE_PROTO_PD5V;
            s->fastPollNeeded = true;
            s->fastPollMs = 60u;
        }
        return true;
    }

    switch (c.ppsPhase) {
    case PadPpsQueryPdo:
        s->ppsPdoQueryPending = true;
        s->fastPollNeeded = true;
        s->fastPollMs = 50u;
        return true;

    case PadPpsStepDown5V:
        if (at5) {
            s->ppsStepDownSent = false;
            s->ppsRecoverDeadline = 0;
            c.hvStage = kHvIdle;
            ppsSetPhase(s, PadPpsPrepareSc);
            s->fastPollNeeded = true;
            s->fastPollMs = 60u;
            return true;
        }
        if (!s->ppsStepDownSent) {
            enqueueSetCmd(s, kUsbSet, kUsbPropIcl, 500000u);
            enqueueSetCmd(s, kBatterySet, kBattPropPdConfig, 5000u);
            c.pdRequestedMv = 5000u;
            s->ppsStepDownSent = true;
        } else if (s->ppsRecoverDeadline && now >= s->ppsRecoverDeadline) {
            ppsStop(s, PadPpsCmdErr);
            return true;
        }
        s->fastPollNeeded = true;
        s->fastPollMs = 100u;
        return true;

    case PadPpsPrepareSc: {
        if (!at5) {
            ppsStop(s, PadPpsPort);
            return true;
        }
        if (!s->ppsPrepCmdsSent) {
            // Keep PM8550B buck ACTIVE at 500 mA (ICL=0 trips SC8547A PPS start interlock on real silicon!).
            // Never write FCC=6A to PM8550B (31:10=6000000 fails with rc=514 on SM8650 ADSP);
            // only restore stock 2.2A normal FCC if bypass mode had previously zeroed it.
            enqueueSetCmd(s, kUsbSet, kUsbPropIcl, 500000u);
            const uint32_t wantFvMv = opd2404_charge_float_mv(tempDeciC);
            enqueueSetCmd(s, kBatterySet, kBattPropFv, wantFvMv * 1000u);
            if (s->bypassActive || (s->fccInitialized && c.appliedFccUa == 0u)) {
                enqueueSetCmd(s, kBatterySet, kBattPropFcc, 2200000u);
                c.appliedFccUa = 2200000u;
                c.targetFccUa = 2200000u;
                s->bypassActive = false;
            }
            if (valid(ChargerEnabled) && v[ChargerEnabled] == 0) {
                enqueueSetCmd(s, kBatterySet, kBattPropChgEnable, 1u);
            }
            c.targetIclUa = 500000u;
            s->ppsPrepCmdsSent = true;
            s->fastPollNeeded = true;
            s->fastPollMs = 60u;
            return true;
        }
        uint8_t step = 0;
        if (!opd2404_pps_prepare(generation, s->ppsLegs, &step)) {
            s->ppsLastScStep = step;
            ppsStop(s, PadPpsScPrep);
            return true;
        }
        s->ppsLastScStep = step;
        const uint32_t initTarget = padPpsComputeTargetMa(&s->ppsApdo, soc, tempDeciC, cellMv,
                                                          buckMa, kPadPpsEntryMv, &s->ppsSessionCeilingMa);
        if (initTarget < kPadPpsMinTargetMa) {
            ppsStop(s, PadPpsLimitDone);
            return true;
        }
        c.ppsTargetMa = initTarget;
        if (!ppsQueueRequest(s, kPadPpsEntryMv, kPadPpsEntryMa)) {
            ppsStop(s, PadPpsCmdErr);
            return true;
        }
        ppsSetPhase(s, PadPpsPreRamp);
        s->fastPollNeeded = true;
        s->fastPollMs = 100u;
        return true;
    }

    case PadPpsPreRamp: {
        uint8_t scFault = PadPpsOk;
        if (!opd2404_pps_sample(0, s->ppsLegs, &scFault)) {
            ppsStop(s, scFault ? scFault : uint8_t(PadPpsScPrep));
            return true;
        }
        bool reached = false;
        const uint32_t nextMv = padPpsRampNextMv(&s->ppsApdo, c.ppsRequestedMv, s->ppsLegs[0].vbat, &reached);
        if (nextMv != c.ppsRequestedMv) {
            if (!ppsQueueRequest(s, nextMv, kPadPpsEntryMa)) {
                ppsStop(s, PadPpsCmdErr);
                return true;
            }
        }
        if (reached) {
            ppsSetPhase(s, PadPpsCenter);
            s->ppsCenterSteps = 0;
        }
        s->fastPollNeeded = true;
        s->fastPollMs = 100u;
        return true;
    }

    case PadPpsCenter: {
        uint8_t scFault = PadPpsOk;
        if (!opd2404_pps_sample(0, s->ppsLegs, &scFault)) {
            ppsStop(s, scFault ? scFault : uint8_t(PadPpsScPrep));
            return true;
        }
        uint32_t nextMv = c.ppsRequestedMv;
        const int rc = padPpsCenterStep(&s->ppsApdo, c.ppsRequestedMv, s->ppsLegs[0].vbus, s->ppsLegs[0].vbat, &nextMv);
        if (rc == 0) {
            ppsSetPhase(s, PadPpsStartMaster);
            s->fastPollNeeded = true;
            s->fastPollMs = 60u;
            return true;
        }
        if (rc < 0 || ++s->ppsCenterSteps > kPadPpsCenterMaxSteps) {
            ppsStop(s, PadPpsCenterTimeout);
            return true;
        }
        if (!ppsQueueRequest(s, nextMv, kPadPpsEntryMa)) {
            ppsStop(s, PadPpsCmdErr);
            return true;
        }
        s->fastPollNeeded = true;
        s->fastPollMs = 100u;
        return true;
    }

    case PadPpsStartMaster: {
        if (!opd2404_pps_enable_master()) {
            ppsStop(s, PadPpsMasterStart);
            return true;
        }
        if (!ppsQueueRequest(s, c.ppsRequestedMv + 40u, kPadPpsEntryMa)) {
            ppsStop(s, PadPpsCmdErr);
            return true;
        }
        ppsSetPhase(s, PadPpsStartSlave);
        s->fastPollNeeded = true;
        s->fastPollMs = 100u;
        return true;
    }

    case PadPpsStartSlave: {
        uint8_t scFault = PadPpsOk;
        if (!opd2404_pps_sample(buckMw, s->ppsLegs, &scFault)) {
            ppsStop(s, scFault ? scFault : uint8_t(PadPpsMasterStart));
            return true;
        }
        if (s->ppsLegs[1].vbus + 50u < 2u * s->ppsLegs[0].vbat || s->ppsLegs[1].vbus > kPadPpsChipVbusMaxMv) {
            ppsStop(s, PadPpsSlaveStart);
            return true;
        }
        if (!opd2404_pps_enable_slave()) {
            ppsStop(s, PadPpsSlaveStart);
            return true;
        }
        const uint32_t runMa = padPpsQuantizeMa(&s->ppsApdo, padPpsMinU32(kPadPpsReqMaxMa, s->ppsApdo.maxMa));
        if (!ppsQueueRequest(s, c.ppsRequestedMv + 40u, runMa)) {
            ppsStop(s, PadPpsCmdErr);
            return true;
        }
        s->ppsStartedAt = now;
        s->ppsLastMonitorAt = now;
        ppsSetPhase(s, PadPpsAcquire);
        publishPpsActive();
        s->fastPollNeeded = true;
        s->fastPollMs = 200u;
        return true;
    }

    case PadPpsAcquire:
    case PadPpsHold: {
        uint8_t scFault = PadPpsOk;
        if (!opd2404_pps_sample(buckMw, s->ppsLegs, &scFault)) {
            ppsStop(s, scFault ? scFault : uint8_t(PadPpsOutputOvp));
            return true;
        }
        const uint32_t targetMa = padPpsComputeTargetMa(&s->ppsApdo, soc, tempDeciC, cellMv,
                                                        buckMa, c.ppsRequestedMv, &s->ppsSessionCeilingMa);
        c.ppsTargetMa = targetMa;

        uint64_t elapsedNs = 0, monNs = 0;
        if (s->ppsStartedAt && now > s->ppsStartedAt) absolutetime_to_nanoseconds(now - s->ppsStartedAt, &elapsedNs);
        if (s->ppsLastMonitorAt && now > s->ppsLastMonitorAt) absolutetime_to_nanoseconds(now - s->ppsLastMonitorAt, &monNs);
        const bool checkFullNow = monNs >= 2000000000ULL;
        if (checkFullNow) s->ppsLastMonitorAt = now;

        PadPpsRegInput in{};
        in.curReqMv = c.ppsRequestedMv;
        in.curReqMa = c.ppsRequestedMa;
        in.targetMa = targetMa;
        in.cellMv = cellMv;
        in.battCurrentUa = v[Current];
        in.socPct = soc;
        in.tempDeciC = tempDeciC;
        in.pastInputGrace = elapsedNs >= uint64_t(kPadPpsInputLossGraceMs) * 1000000ULL;
        in.checkFullNow = checkFullNow;
        in.leg[0] = s->ppsLegs[0];
        in.leg[1] = s->ppsLegs[1];

        const PadPpsRegOutput reg = padPpsRegulateStep(&s->ppsApdo, &in, &s->ppsReg);
        c.ppsPathDropMv = reg.pathDropMv;
        if (reg.action == PadPpsRegStop) {
            ppsStop(s, uint8_t(reg.fault));
            return true;
        }
        if (c.ppsPhase == PadPpsAcquire &&
            (s->ppsLegs[0].ibus + s->ppsLegs[1].ibus + 300u >= targetMa || s->ppsReg.acquireSteps >= kPadPpsAcquireMaxSteps)) {
            ppsSetPhase(s, PadPpsHold);
        }
        const bool needKeepalive = s->ppsKeepaliveAt && now >= s->ppsKeepaliveAt;
        if (reg.action == PadPpsRegAdjust || needKeepalive) {
            if (!ppsQueueRequest(s, reg.nextReqMv, reg.nextReqMa)) {
                ppsStop(s, PadPpsCmdErr);
                return true;
            }
        }
        publishPpsActive();
        s->fastPollNeeded = true;
        s->fastPollMs = 420u;
        return true;
    }

    default:
        ppsStop(s, PadPpsPort);
        return true;
    }
}

void state(void *ctx, QcomGlinkChannel *, int up) {
    auto *s = static_cast<Session *>(ctx);
    s->waiting = false; s->cursor = -2; s->gaugeResult = -1; s->changed = true; s->reading = {};
    if (s->pumpAttempt || s->pumpIcl) pumpStop(s);
    if (s->ppsAttempt || s->ppsRecovering) ppsStop(s, PadPpsPort);
    ppsResetSession(s);
    s->useLegacyCycles = false;
    s->gauge = {};
    s->cmdHead = s->cmdTail = 0;
    s->cmdWaiting = false;
    resetFastChargeSession(s);
    s->heat.reset();
    s->ucsiTxLen = 0;
    s->ucsiNeedStart = (up != 0);
    s->ucsiStartTime = mach_absolute_time();
    s->altmodeNeedEnable = (up != 0);
    s->altmodeEnableAcked = false;
    s->altmodeEnableRetries = 0;
    s->nextAltmodeEnable = 0;
    s->altmodePokeDone = false;
    s->altmodePokeDeadline = 0;
    s->altmodeEnTxCount = 0;
    s->altmodeAckRxCount = 0;
    s->altmodeLastAckRc = 0;
    s->altmodeRxCount = 0;
    s->altmodeAckTxCount = 0;
    s->altmodeOtherRxCount = 0;
    s->altmodeLastOp = 0;
    s->altmodeLastTxSubcmd = 0;
    s->altmodeNeedAck = false;
    s->nextUcsiTick = 0;
    s->dpUorArmed = false;
    s->dpUorSentGen = 0;
    s->dpUorRetries = 0;
    s->dpUorDeadline = 0;
    s->dpUorSentCount = 0;
    {
        unsigned v = 1u;
        PE_parse_boot_argn("dp-uor", &v, sizeof(v));
        s->dpUorEnabled = (v != 0u);
    }
    s->lastUcsiGen = s->lastUcsiStatus = 0;
    s->otgInitPending = (up != 0);
    s->otgRearmPending = false;
    s->otgApplied = -1;
    s->vbusBoostApplied = -1;
    s->boostTries = 0;
    s->boostBlocked = s->otgConfigFailed = false;
    s->otgDetached = false;
    s->otgGeneration = 0;
    s->chg.otgConfirmed = s->chg.otgRequested = s->chg.otgFault = 0;
    if (qcom_dwc3_otg_hint) qcom_dwc3_otg_hint(0);
    s->otgOnline = 0;
    s->nextOtgRearm = 0;
    s->nextBoostRetry = 0;
    s->nextIdleDrpRefresh = 0;
}
// FV/FCC 在收到 NACK 或超时时失效对应缓存以便下轮重发，ACK 成功时刷新实效值。
void chargeSetAck(Session *s, bool ok)
{
    const auto &cmd = s->activeCmd;
    if (cmd.op != kBatterySet) return;
    if (cmd.id == kBattPropFv) {
        const uint32_t mv = cmd.value / 1000u;
        if (ok) {
            s->chg.appliedFvMv = mv;
        } else if (s->chg.appliedFvMv == mv) {
            s->chg.appliedFvMv = 0u;
        }
    } else if (cmd.id == kBattPropFcc) {
        if (ok) {
            s->chg.appliedFccUa = cmd.value;
            s->fccInitialized = true;
        } else if (s->chg.appliedFccUa == cmd.value) {
            s->chg.appliedFccUa = 0u;
            s->fccInitialized = false;
        }
    }
}

// The official oplus_ap_init_adsp_gague sends this once when the service opens.
constexpr Property gaugeInit{0x31, 38};  // BATT_ADSP_GAUGE_INIT
void receive(void *ctx, QcomGlinkChannel *, const uint8_t *data, uint32_t bytes) {
    auto *s = static_cast<Session *>(ctx);
    uint32_t header[3];
    if (bytes < sizeof(header)) return;
    memcpy(header, data, sizeof(header));
    if (header[0] == kUcsiOwner) {
        if (qcom_ucsi_receive) {
            const uint32_t n = qcom_ucsi_receive(data, bytes, s->ucsiTx);
            if (n && n <= sizeof(s->ucsiTx)) s->ucsiTxLen = n;
            uint32_t gen = 0, status = 0;
            if (qcom_ucsi_connection && qcom_ucsi_connection(&gen,&status)) {
                const bool reconnected = gen != s->lastUcsiGen;
                if (reconnected || status != s->lastUcsiStatus) {
                    if (reconnected) otgPortChanged(s);
                    s->changed = true;
                    s->lastUcsiGen = gen;
                    s->lastUcsiStatus = status;
                }
                if (reconnected || ((status & (1u << 19)) && !otgSource(status))) {
                    s->chg.otgRequested = s->chg.otgConfirmed = 0;
                    if (qcom_dwc3_otg_hint) qcom_dwc3_otg_hint(0);
                }
            }
            if (s->pumpAttempt) {
                if (!&qcom_ucsi_connection || !qcom_ucsi_connection(&gen,&status) ||
                    gen != s->pumpGeneration || !padWallSink(status)) pumpStop(s);
            }
            if (s->ppsAttempt) {
                if (!&qcom_ucsi_connection || !qcom_ucsi_connection(&gen,&status) ||
                    gen != s->ppsGeneration || !padPpsWallSink(status)) ppsStop(s, PadPpsPort);
            }
        }
        return;
    }
    if (header[0] == kAltmodeOwner) {
        const uint32_t op = header[2] & 0xffu;
        const uint16_t svid = static_cast<uint16_t>(header[2] >> 16);
        if (s->pumpAttempt && (op == 0x16u || op == 0x13u)) pumpStop(s);
        if (s->ppsAttempt && (op == 0x16u || op == 0x13u)) ppsStop(s, PadPpsPort);
        s->altmodeLastOp = header[2];
        if (op == 0x15u) { // USBC_CMD_WRITE_REQ response (ALTMODE_PAN_EN / ALTMODE_PAN_ACK)
            ++s->altmodeAckRxCount;
            if (bytes >= 16) {
                memcpy(&s->altmodeLastAckRc, data + 12, sizeof(s->altmodeLastAckRc));
                if (s->altmodeLastTxSubcmd == 0x10u && s->altmodeLastAckRc == 0) {
                    s->altmodeEnableAcked = true;
                }
            }
            return;
        }
        if (op == 0x16u && bytes >= 16) { // USBC_NOTIFY_IND (SM8550/SM8650: 32 bytes total)
            const uint8_t portIdx = data[12];
            const uint8_t ori = data[13];
            const uint8_t mux = data[14];
            uint32_t w[4] = {};
            const uint32_t copyLen = bytes > 28 ? 16u : (bytes - 12u);
            memcpy(w, data + 12, copyLen);
            ++s->altmodeRxCount;
            if (qcom_dwc3_altmode) qcom_dwc3_altmode(svid, portIdx, ori, mux, w[0], w[1], w[2], w[3]);
            if (opd2404_dp_altmode_notify) opd2404_dp_altmode_notify(svid, portIdx, ori, mux, w[0], w[1], w[2], w[3]);
            if (qcom_dwc3_orientation) qcom_dwc3_orientation(ori <= 1 ? static_cast<int>(ori) : -1, mux);
            s->altmodeAckPort = portIdx;
            s->altmodeNeedAck = true;
        } else if (op == 0x13u && bytes >= 16) { // USBC_SC8180X_NOTIFY_IND fallback
            uint32_t notif = 0;
            memcpy(&notif, data + 12, 4);
            const uint8_t portIdx = static_cast<uint8_t>(notif & 0xffu);
            const uint8_t ori = static_cast<uint8_t>((notif >> 8) & 0xffu);
            const uint8_t mux = static_cast<uint8_t>((notif >> 16) & 0xffu);
            ++s->altmodeRxCount;
            if (qcom_dwc3_altmode) qcom_dwc3_altmode(svid, portIdx, ori, mux, notif, 0u, 0u, 0u);
            if (opd2404_dp_altmode_notify) opd2404_dp_altmode_notify(svid, portIdx, ori, mux, notif, 0u, 0u, 0u);
            if (qcom_dwc3_orientation) qcom_dwc3_orientation(ori <= 1 ? static_cast<int>(ori) : -1, mux);
            s->altmodeAckPort = portIdx;
            s->altmodeNeedAck = true;
        } else {
            ++s->altmodeOtherRxCount;
        }
        return;
    }
    if (header[0] == 32785u) { // MSG_OWNER_HBOOST (oplus_wireless_pen_glink)
        if (header[1] == 1u && header[2] == 0x10007u && bytes >= 16) {
            int32_t rc = 0;
            memcpy(&rc, data + 12, sizeof(rc));
            __atomic_store_n(&hboostRc, rc, __ATOMIC_RELEASE);
            __atomic_store_n(&hboostAck, 1u, __ATOMIC_RELEASE);
        }
        return;
    }
    if (header[0] != kOwner) return;
    if (header[1] == 2 && header[2] == kBcNotifyInd && bytes >= 16) {
        uint32_t notif = 0;
        memcpy(&notif, data + 12, sizeof(notif));
        s->lastNotifyCode = notif;
        opd2404_svooc_irq();
        uint32_t notifyGen = 0, notifySt = 0;
        const bool keepSink = &qcom_ucsi_connection && qcom_ucsi_connection(&notifyGen, &notifySt) &&
            notifyGen == s->pumpGeneration && padWallSink(notifySt);
        const bool keepPpsSink = &qcom_ucsi_connection && qcom_ucsi_connection(&notifyGen, &notifySt) &&
            notifyGen == s->ppsGeneration && padPpsWallSink(notifySt);
        if (s->pumpAttempt && (notif == kBcOtgEnable ||
            (!keepSink && (notif == kBcTypecStateChange || notif == kBcPluginIrq || notif == kBcCidDetect))))
            pumpStop(s);
        if (s->ppsAttempt && (notif == kBcOtgEnable ||
            (!keepPpsSink && (notif == kBcTypecStateChange || notif == kBcPluginIrq || notif == kBcCidDetect))))
            ppsStop(s, PadPpsPort);
        if (notif == kBcOtgEnable || notif == kBcOtgDisable) {
            s->otgOnline = notif == kBcOtgEnable;
            ++s->otgNotifyCount;
            s->changed = true;
            if (!s->otgOnline) {
                s->otgDetached = true;
                otgPortChanged(s);
                s->otgRearmPending = true;
                s->chg.otgRequested = s->chg.otgConfirmed = 0;
                if (qcom_dwc3_otg_hint) qcom_dwc3_otg_hint(0);
            }
            return;
        }
        if (notif == kBcCidDetect || notif == kBcTypecStateChange || notif == kBcPluginIrq)
            otgPortChanged(s);
        if (notif == kBcCidDetect) {
            ++s->cidNotifyCount;
            s->changed = true;
            if (!keepSink && !keepPpsSink && !s->pumpAttempt && !s->recovering && !s->ppsAttempt && !s->ppsRecovering)
                s->otgRearmPending = true;
            return;
        }
        if (notif == kBcTypecStateChange || notif == kBcPluginIrq) {
            s->changed = true;
            return;
        }
        s->changed = true;
        return;
    }
    if (s->ppsPdoWaiting && header[1] == 1 && header[2] == kPadPpsPdoOpcode) {
        s->ppsPdoWaiting = false;
        ppsOnPdoReply(s, data, bytes);
        s->changed = true;
        return;
    }
    if (s->cmdWaiting && header[1] == 1 && header[2] == s->activeCmd.op) {
        if (bytes == 24) {
            uint32_t msg[6];
            memcpy(msg, data, sizeof(msg));
            if (msg[3] == s->activeCmd.id) {
                const bool ok = (msg[5] == 0);
                s->chg.lastSetRc = static_cast<int32_t>(msg[5]);
                pumpAck(s, ok);
                ppsAck(s, ok);
                otgAck(s, ok);
                chargeSetAck(s, ok);
                if (ok) ++s->chg.cmdOk;
                else {
                    ++s->chg.cmdErr;
                    s->chg.ppsLastErrOp = s->activeCmd.op;
                    s->chg.ppsLastErrId = s->activeCmd.id;
                    s->chg.ppsLastErrRc = s->chg.lastSetRc;
                }
                s->cmdWaiting = false;
                return;
            }
        } else if (bytes == 16) {
            uint32_t msg[4];
            memcpy(msg, data, sizeof(msg));
            const bool ok = (msg[3] == 0);
            s->chg.lastSetRc = static_cast<int32_t>(msg[3]);
            pumpAck(s, ok);
            ppsAck(s, ok);
            otgAck(s, ok);
            chargeSetAck(s, ok);
            if (ok) ++s->chg.cmdOk;
            else {
                ++s->chg.cmdErr;
                s->chg.ppsLastErrOp = s->activeCmd.op;
                s->chg.ppsLastErrId = s->activeCmd.id;
                s->chg.ppsLastErrRc = s->chg.lastSetRc;
            }
            s->cmdWaiting = false;
            return;
        }
    }
    if (s->cursor == -2) {
        if (s->waiting && header[2] == 0x04) {
            s->waiting = false;
            ++s->cursor;
        }
        return;
    }
    if (!s->waiting || s->cursor >= FieldCount) return;
    if (s->cursor == CycleCount && !s->useLegacyCycles) {
        if (header[1] != 1 || header[2] != PadBatteryGauge::request[2]) return;
        s->useLegacyCycles = !PadBatteryGauge::decode(data, bytes, s->reading, s->gauge);
        s->waiting = false;
        ++s->cursor;
        return;
    }
    uint32_t msg[6];
    if (bytes != sizeof(msg)) return;
    memcpy(msg, data, sizeof(msg));
    const auto &p = s->cursor < 0 ? gaugeInit : properties[s->cursor];
    if (msg[0] != kOwner || msg[1] != 1 || msg[2] != p.op || msg[3] != p.id) return;
    if (s->cursor < 0) {
        s->gaugeResult = static_cast<int>(msg[5]);
    } else if (msg[5] == 0 && (s->cursor != CycleCount || msg[4] <= 0x7fffffffU)) {
        s->reading.value[s->cursor] = static_cast<int32_t>(msg[4]);
        s->reading.valid |= 1u << s->cursor;
    }
    ++s->cursor;
    s->waiting = false;
}

void audioState(void *ctx, QcomGlinkChannel *, int up) {
    auto *s = static_cast<Session *>(ctx);
    const uint32_t lastToken = s->spf.token;
    // An early "not ready" reply consumes a query too. Keep probing at
    // 500 ms intervals for the audio worker's bounded 60 s startup window.
    gpr_spf_init(&s->spf, 0x2001, 120);
    s->spf.token = lastToken;
    s->nextAudioAction = 0;
    if (up) clock_interval_to_deadline(60000, kMillisecondScale, &s->audioDeadline);
}

void audioReceive(void *ctx, QcomGlinkChannel *, const uint8_t *data, uint32_t length) {
    auto *s = static_cast<Session *>(ctx);
    auto *cb = __atomic_load_n(&audioRxCallback, __ATOMIC_ACQUIRE);
    if (cb) cb(__atomic_load_n(&audioRxContext, __ATOMIC_RELAXED), data, length);
    GprPacket packet{};
    if (gpr_decode(data, length, &packet) != GprOk || packet.dst_domain != GPR_DOMAIN_APPS ||
        packet.src_port != GPR_PORT_APM) return;
    if (gpr_spf_receive(&s->spf, data, length) != SpfIgnored)
        clock_interval_to_deadline(500, kMillisecondScale, &s->nextAudioAction);
}

void qrtrState(void *, QcomGlinkChannel *, int up) {
    __atomic_store_n(&qrtrLinkUp, up ? 1u : 0u, __ATOMIC_RELEASE);
    auto *cb = __atomic_load_n(&qrtrStateCallback, __ATOMIC_ACQUIRE);
    if (cb) cb(__atomic_load_n(&qrtrCbContext, __ATOMIC_RELAXED), up);
}

void qrtrReceive(void *, QcomGlinkChannel *, const uint8_t *data, uint32_t length) {
    auto *cb = __atomic_load_n(&qrtrRxCallback, __ATOMIC_ACQUIRE);
    if (cb) cb(__atomic_load_n(&qrtrCbContext, __ATOMIC_RELAXED), data, length);
}

void fastrpcState(void *, QcomGlinkChannel *, int up) {
    __atomic_store_n(&fastrpcLinkUp, up ? 1u : 0u, __ATOMIC_RELEASE);
    auto *cb = __atomic_load_n(&fastrpcStateCallback, __ATOMIC_ACQUIRE);
    if (cb) cb(__atomic_load_n(&fastrpcCbContext, __ATOMIC_RELAXED), up);
}

void fastrpcReceive(void *, QcomGlinkChannel *, const uint8_t *data, uint32_t length) {
    auto *cb = __atomic_load_n(&fastrpcRxCallback, __ATOMIC_ACQUIRE);
    if (cb) cb(__atomic_load_n(&fastrpcCbContext, __ATOMIC_RELAXED), data, length);
}

void queryAudio(Session *s, QcomGlinkChannel *channel, uint64_t now) {
    if (!channel || !channel->up || now < s->nextAudioAction ||
        s->spf.state == SpfReady || s->spf.state == SpfGaveUp) return;
    if (s->spf.state == SpfWaiting) {
        gpr_spf_timeout(&s->spf);
        clock_interval_to_deadline(500, kMillisecondScale, &s->nextAudioAction);
        return;
    }
    if (now >= s->audioDeadline) {
        s->spf.state = SpfGaveUp;
        return;
    }
    uint8_t request[GPR_HEADER_BYTES];
    auto next = s->spf;
    const uint32_t bytes = gpr_spf_next(&next, request);
    const bool sent = bytes && qcom_glink_send(&s->link, channel, request, bytes) == QcomGlinkOk;
    if (sent) s->spf = next;
    clock_interval_to_deadline(sent ? 1500 : 250, kMillisecondScale, &s->nextAudioAction);
}

int run(Session *s) {
    auto memory = window(0x81d00000, kSmemSize);
    auto ipcc = window(0x406000, 0x1000);
    auto mutex = window(0x1f43000, 0x1000);
    if (!memory || !ipcc || !mutex) return -1;
    QcomSmem smem{reinterpret_cast<volatile uint8_t *>(memory->getVirtualAddress()), kSmemSize};
    QcomSmemPartition part{};
    if (qcom_smem_partition(&smem, 0, 2, &part) != 0) return -2;
    auto item = [&](uint16_t id, uint32_t &size) -> volatile uint8_t * {
        uint32_t at = 0;
        if (qcom_smem_find(&smem, &part, id, &at, &size) || at & 3 ||
            at > kSmemSize || size > kSmemSize - at) return nullptr;
        return smem.base + at;
    };
    phase(2);
    auto *lock = reinterpret_cast<volatile uint32_t *>(mutex->getVirtualAddress());
    bool locked = false;
    for (unsigned n = 0; n < 1000; ++n) {
        *lock = 1;
        __asm__ volatile("dsb sy" ::: "memory");
        if (*lock == 1) { locked = true; break; }
        IODelay(10);
    }
    if (!locked) return -4;
    int outRc = qcom_smem_alloc(&smem, &part, 429, QCOM_SMP2P_ITEM_BYTES);
    int descRc = qcom_smem_alloc(&smem, &part, 478, 32);
    int txRc = qcom_smem_alloc(&smem, &part, 479, 16384);
    __asm__ volatile("dsb sy" ::: "memory");
    *lock = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    if ((outRc && outRc != QcomSmemExists) || (descRc && descRc != QcomSmemExists) || (txRc && txRc != QcomSmemExists)) return -5;
    uint32_t descSize = 0, txSize = 0;
    auto *d = reinterpret_cast<volatile uint32_t *>(item(478, descSize));
    auto *tx = item(479, txSize);
    if (!d || descSize != 32 || !tx || txSize != 16384) return -6;
    // Linux initializes the AP side first. The DSP may only create its FIFO
    // after the AP has signaled VERSION and published its SMP2P state.
    uint32_t outSize, rxSize;
    auto *out = reinterpret_cast<volatile uint32_t *>(item(429, outSize));
    if (!out || outSize < QCOM_SMP2P_ITEM_BYTES) return -13;
    if (d[0] || d[1] || d[2] || (d[3] & 7)) return -7;
    auto *send = reinterpret_cast<volatile uint32_t *>(ipcc->getVirtualAddress() + QCOM_IPCC_SEND);
    QcomSmp2p peer{};
    if (outRc == QcomSmemOk) {
        qcom_smp2p_init_out(&peer, out, 0, 2);
        qcom_smp2p_add_entry(&peer, "master-kernel");
    } else {
        if (qcom_smp2p_check_in(out, 2, 0)) return -14;
        peer.out = out;
        peer.remote_pid = 2;
    }
    *send = qcom_ipcc_id(3, QCOM_IPCC_SIGNAL_SMP2P);
    __asm__ volatile("dsb sy" ::: "memory");
    qcom_glink_init(&s->link, {&d[1], &d[0], tx, txSize}, {&d[3], &d[2], nullptr, 0},
                    kick, const_cast<uint32_t *>(send));
    const QcomGlinkClient client{state, receive};
    auto *channel = qcom_glink_channel(&s->link, "PMIC_RTR_ADSP_APPS", 1024, 8, s->buffers, &client, s, 0);
    if (!channel) return -8;
    const QcomGlinkClient audioClient{audioState, audioReceive};
    auto *audio = qcom_glink_channel(&s->link, "adsp_apps", GPR_MAX_PACKET, audioIntentCount, s->audioBuffers, &audioClient, s, 0);
    const QcomGlinkClient qrtrClient{qrtrState, qrtrReceive};
    auto *qrtr = s->qrtrBuffers
        ? qcom_glink_channel(&s->link, "IPCRTR", qrtrIntentSize, qrtrIntentCount, s->qrtrBuffers, &qrtrClient, s, 0)
        : nullptr;
    const QcomGlinkClient fastrpcClient{fastrpcState, fastrpcReceive};
    auto *fastrpc = s->fastrpcBuffers
        ? qcom_glink_channel(&s->link, "fastrpcglink-apps-dsp", fastrpcIntentSize, fastrpcIntentCount, s->fastrpcBuffers, &fastrpcClient, s, 0)
        : nullptr;
    IOLockLock(glinkLock);
    activeSession = s;
    activePmicChannel = channel;
    activeAudioChannel = audio;
    activeQrtrChannel = qrtr;
    activeFastrpcChannel = fastrpc;
    IOLockUnlock(glinkLock);
    phase(3);
    uint64_t deadline = 0, nextPoll = 0, earliestChangePoll = 0;
    unsigned handshakeSpins = 0;
    PadBatteryReading lastStaticReading{};
    uint8_t pumpCompactCycle = 0;
    for (;;) {
        IOLockLock(glinkLock);
        while (glinkPaused) IOLockSleep(glinkLock,&glinkPaused,THREAD_UNINT);
        IOLockUnlock(glinkLock);
        if (!peer.in) {
            uint32_t n;
            auto *in = reinterpret_cast<volatile uint32_t *>(item(443, n));
            if (in && n >= QCOM_SMP2P_ITEM_BYTES) peer.in = in;
        }
        uint32_t value, changed;
        if (qcom_smp2p_service(&peer, "slave-kernel", &value, &changed)) {
            *send = qcom_ipcc_id(3, QCOM_IPCC_SIGNAL_SMP2P);
            __asm__ volatile("dsb sy" ::: "memory");
        }
        if (value & 1) {
            char reason[128]{};
            uint32_t rsz = 0;
            volatile uint8_t *rp = item(423, rsz);
            if (!rp) {
                QcomSmemPartition gpart{};
                uint32_t at = 0;
                if (qcom_smem_partition(&smem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &gpart) == 0 &&
                    qcom_smem_find(&smem, &gpart, 423, &at, &rsz) == 0 &&
                    !(at & 3) && at <= kSmemSize && rsz <= kSmemSize - at) {
                    rp = smem.base + at;
                }
            }
            if (rp && rsz) {
                const uint32_t lim = rsz < sizeof(reason) - 1u ? rsz : static_cast<uint32_t>(sizeof(reason) - 1u);
                for (uint32_t k = 0; k < lim; ++k) {
                    const uint8_t ch = rp[k];
                    if (!ch) break;
                    reason[k] = (ch >= 32 && ch < 127) ? static_cast<char>(ch) : ' ';
                }
            }
            IOLockLock(traceLock);
            strlcpy(trace.ssrReason, reason, sizeof(trace.ssrReason));
            IOLockUnlock(traceLock);
            IOLockLock(glinkLock);
            activeSession = nullptr;
            activePmicChannel = nullptr;
            activeAudioChannel = nullptr;
            activeQrtrChannel = nullptr;
            activeFastrpcChannel = nullptr;
            IOLockUnlock(glinkLock);
            return -15;
        }
        IOLockLock(glinkLock);
        if (!s->link.rx.data) {
            if (auto *rx = item(480, rxSize)) {
                if (rxSize < 64 || rxSize > part.size || (rxSize & 7) || d[3] >= rxSize) {
                    activeSession = nullptr;
                    activePmicChannel = nullptr;
                    activeAudioChannel = nullptr;
                    activeQrtrChannel = nullptr;
                    activeFastrpcChannel = nullptr;
                    IOLockUnlock(glinkLock);
                    return -3;
                }
                qcom_glink_set_rx(&s->link, rx, rxSize);
            }
        }
        if (qcom_glink_poll(&s->link) < 0) {
            activeSession = nullptr;
            activePmicChannel = nullptr;
            activeAudioChannel = nullptr;
            activeQrtrChannel = nullptr;
            activeFastrpcChannel = nullptr;
            IOLockUnlock(glinkLock);
            return -9;
        }
        const uint64_t now = mach_absolute_time();
        if (s->changed && (now >= earliestChangePoll || s->pumpAttempt || s->recovering || s->ppsAttempt || s->ppsRecovering || s->prepareSleep)) {
            s->changed = false;
            nextPoll = 0;
        }
        if (channel->up) {
            if (s->ucsiNeedStart && qcom_ucsi_start && !s->ucsiTxLen) {
                const uint32_t n = qcom_ucsi_start(s->ucsiTx);
                if (n && n <= sizeof(s->ucsiTx)) s->ucsiTxLen = n;
                s->ucsiNeedStart = false;
            }
            if (s->ucsiTxLen) {
                if (qcom_glink_send(&s->link, channel, s->ucsiTx, s->ucsiTxLen) == QcomGlinkOk) {
                    s->ucsiTxLen = 0;
                }
            } else if (qcom_ucsi_polling && qcom_ucsi_tick && qcom_ucsi_polling() && now >= s->nextUcsiTick) {
                const uint32_t n = qcom_ucsi_tick(s->ucsiTx);
                if (n && n <= sizeof(s->ucsiTx) &&
                    qcom_glink_send(&s->link, channel, s->ucsiTx, n) != QcomGlinkOk) {
                    s->ucsiTxLen = n;
                }
                clock_interval_to_deadline(20, kMillisecondScale, &s->nextUcsiTick);
            }
            uint32_t ucsiGenNow = 0, ucsiStNow = 0;
            const bool ucsiValidNow = (qcom_ucsi_connection && qcom_ucsi_connection(&ucsiGenNow, &ucsiStNow));
            uint64_t ucsiElapsedNs = 0;
            if (now > s->ucsiStartTime) absolutetime_to_nanoseconds(now - s->ucsiStartTime, &ucsiElapsedNs);
            const bool ucsiSettled = ucsiValidNow || (ucsiElapsedNs >= 1500000000ULL);
            if (s->altmodeNeedEnable && now >= s->nextAltmodeEnable) {
                uint32_t req[6] = {kAltmodeOwner, 1u, 0x15u, 0x10u, 0u, 0u}; // ALTMODE_PAN_EN
                if (qcom_glink_send(&s->link, channel, req, sizeof(req)) == QcomGlinkOk) {
                    s->altmodeNeedEnable = false;
                    s->altmodeLastTxSubcmd = 0x10u;
                    ++s->altmodeEnTxCount;
                    ++s->altmodeEnableRetries;
                    clock_interval_to_deadline(500, kMillisecondScale, &s->nextAltmodeEnable);
                    if (!s->altmodePokeDone && s->altmodePokeDeadline == 0) {
                        clock_interval_to_deadline(2500, kMillisecondScale, &s->altmodePokeDeadline);
                    }
                }
            } else if (!s->altmodeNeedEnable && !s->altmodeEnableAcked && s->altmodeRxCount == 0 &&
                       s->altmodeEnableRetries < 8u && now >= s->nextAltmodeEnable) {
                s->altmodeNeedEnable = true;
            } else if (!s->altmodeNeedEnable && !s->altmodePokeDone && s->altmodeRxCount == 0 &&
                       ucsiSettled && ucsiValidNow && ((ucsiStNow >> 19) & 1u) != 0u &&
                       s->altmodePokeDeadline != 0 && now >= s->altmodePokeDeadline) {
                s->altmodePokeDone = true;
                s->altmodeNeedEnable = true;
            } else if (s->altmodeNeedAck) {
                uint32_t req[6] = {kAltmodeOwner, 1u, 0x15u, 0x11u, s->altmodeAckPort, 0u}; // ALTMODE_PAN_ACK
                if (qcom_glink_send(&s->link, channel, req, sizeof(req)) == QcomGlinkOk) {
                    s->altmodeNeedAck = false;
                    s->altmodeLastTxSubcmd = 0x11u;
                    ++s->altmodeAckTxCount;
                }
            }
            if (s->dpUorEnabled && !s->altmodeNeedEnable && !s->ucsiTxLen &&
                qcom_ucsi_connection && qcom_ucsi_request_data_host) {
                uint32_t gen = 0, st = 0;
                const bool haveConn = qcom_ucsi_connection(&gen, &st);
                const bool connected = haveConn && (((st >> 19) & 1u) != 0u);
                const uint32_t opmode = (st >> 16) & 7u;
                const bool altmode = ((st >> 22) & 1u) != 0u;
                const uint32_t partner = (st >> 29) & 7u;
                const bool dpActive = (&opd2404_dp_is_active && opd2404_dp_is_active());
                const bool ppsWallOrPending = s->ppsWallBrick || s->ppsAttempt || s->ppsRecovering ||
                    s->ppsRetryAt || s->pumpAttempt || s->recovering ||
                    (__atomic_load_n(&fastchgEnabled, __ATOMIC_ACQUIRE) != 0 &&
                     __atomic_load_n(&ppsEnabled, __ATOMIC_ACQUIRE) != 0 &&
                     !s->ppsFailed && !s->ppsUnsupported &&
                     (((!s->classifyUntil || now < s->classifyUntil) &&
                       (!(s->reading.valid & (1u << AdapterType)) || s->reading.value[AdapterType] != 17)) ||
                      ((s->reading.valid & (1u << AdapterType)) &&
                       (s->reading.value[AdapterType] == 6 ||
                        s->reading.value[AdapterType] == 7 ||
                        s->reading.value[AdapterType] == 8))));
                if (!connected || opmode != 3u || altmode || partner != 1u || dpActive || ppsWallOrPending) {
                    s->dpUorArmed = false;
                    s->dpUorRetries = 0;
                } else if (gen != s->dpUorSentGen) {
                    if (!s->dpUorArmed) {
                        s->dpUorArmed = true;
                        s->dpUorRetries = 0;
                        clock_interval_to_deadline(1500, kMillisecondScale, &s->dpUorDeadline);
                    } else if (now >= s->dpUorDeadline) {
                        if (&opd2404_usb_device_enumerated && opd2404_usb_device_enumerated()) {
                            s->dpUorSentGen = gen;
                            s->dpUorArmed = false;
                        } else {
                            const uint32_t n = qcom_ucsi_request_data_host(s->ucsiTx);
                            if (n && n <= sizeof(s->ucsiTx)) {
                                s->dpUorSentGen = gen;
                                s->dpUorArmed = false;
                                ++s->dpUorSentCount;
                                s->altmodePokeDone = false;
                                clock_interval_to_deadline(1500, kMillisecondScale, &s->altmodePokeDeadline);
                                if (qcom_glink_send(&s->link, channel, s->ucsiTx, n) != QcomGlinkOk) {
                                    s->ucsiTxLen = n;
                                }
                            } else if (++s->dpUorRetries < 16u) {
                                clock_interval_to_deadline(500, kMillisecondScale, &s->dpUorDeadline);
                            } else {
                                s->dpUorSentGen = gen;
                                s->dpUorArmed = false;
                            }
                        }
                    }
                }
            }
        }
        if (channel->up && !s->waiting && !s->cmdWaiting && (s->ppsPdoWaiting || s->ppsPdoQueryPending)) {
            if (s->ppsPdoWaiting && now >= s->ppsPdoDeadline) {
                s->ppsPdoWaiting = false;
                ppsOnPdoReply(s, nullptr, 0);
            } else if (!s->ppsPdoWaiting && s->ppsPdoQueryPending) {
                const uint32_t pdoReq[4] = {kOwner, 1u, kPadPpsPdoOpcode, kPadPpsPdoPayloadBytes};
                if (qcom_glink_send(&s->link, channel, pdoReq, sizeof(pdoReq)) == QcomGlinkOk) {
                    s->ppsPdoQueryPending = false;
                    s->ppsPdoWaiting = true;
                    clock_interval_to_deadline(800, kMillisecondScale, &s->ppsPdoDeadline);
                }
            }
        } else if (channel->up && !s->waiting && !s->ppsPdoWaiting && (s->cmdWaiting || s->cmdHead != s->cmdTail)) {
            if (s->cmdWaiting && now >= s->cmdDeadline) {
                s->cmdWaiting = false;
                ++s->chg.cmdTimeout;
                pumpAck(s,false);
                ppsAck(s,false);
                otgAck(s,false);
                chargeSetAck(s,false);
            }
            if (!s->cmdWaiting && s->cmdHead != s->cmdTail) {
                const SetCmd cmd = s->cmdQueue[s->cmdHead];
                // 通知可在入队和发送之间改变端口方向，丢弃已失效的请求。
                uint32_t portGeneration = 0, portStatus = 0;
                const bool valid = qcom_ucsi_connection && qcom_ucsi_connection(&portGeneration,&portStatus);
                const bool staleBoost = staleOtgBoost(s,cmd,valid,portGeneration,portStatus);
                const bool supplying = s->otgOnline || s->chg.otgRequested || s->vbusBoostApplied == 1 ||
                    (valid && (portStatus & (3u << 19)) == (3u << 19));
                const bool staleCharge = (cmd.op == kUsbSet && cmd.id == kUsbPropIcl &&
                    ((!cmd.value && !s->pumpAttempt) ||
                     (cmd.value != 0xffffffffu && cmd.value > 500000 && supplying))) ||
                    (cmd.op == kBatterySet && (cmd.id == kBattPropPdConfig || cmd.id == kBattPropQcConfig) &&
                     cmd.value != 5000 && (supplying || s->pumpAttempt || s->ppsAttempt || s->prepareSleep || s->recovering || s->ppsRecovering || s->retryAt || s->ppsRetryAt)) ||
                    (cmd.op == kUsbSet && (cmd.id == kPadUsbPropPpsVolt || cmd.id == kPadUsbPropPpsCurr) &&
                     (supplying || !s->ppsAttempt || s->prepareSleep));
                const bool failedRole = cmd.op == kUsbSet && s->otgConfigFailed &&
                    (cmd.id == kUsbPropOtgSwitch || cmd.id == kUsbPropTypecMode);
                if (staleBoost || staleCharge || failedRole) {
                    if (staleBoost) {
                        s->chg.otgRequested = s->chg.otgConfirmed = 0;
                        if (s->boostTries) --s->boostTries;
                        if (qcom_dwc3_otg_hint) qcom_dwc3_otg_hint(0);
                    }
                    s->cmdHead = uint8_t((s->cmdHead + 1) & 15);
                    s->changed = true;
                    IOLockUnlock(glinkLock);
                    continue;
                }
                uint32_t req[6] = {kOwner, 1u, cmd.op, 0u, cmd.id, cmd.value};
                if (qcom_glink_send(&s->link, channel, req, sizeof(req)) == QcomGlinkOk) {
                    s->cmdHead = static_cast<uint8_t>((s->cmdHead + 1u) & 15u);
                    s->activeCmd = cmd;
                    s->cmdWaiting = true;
                    ++s->chg.cmdSent;
                    s->chg.lastSetOp = cmd.op;
                    s->chg.lastSetId = cmd.id;
                    s->chg.lastSetVal = cmd.value;
                    clock_interval_to_deadline(1500, kMillisecondScale, &s->cmdDeadline);
                }
            }
        } else if (channel->up && now >= nextPoll) {
            if (s->waiting && now >= deadline) {
                if (s->cursor == CycleCount) s->useLegacyCycles = true;
                s->waiting = false;
                ++s->cursor;
            }
            if (s->cursor == FieldCount) {
                const bool rawOnline = (s->reading.valid & (1u << Online)) && s->reading.value[Online] == 1;
                if (s->reading.valid & (1u << TypecCcOrientation)) {
                    const int32_t cc = s->reading.value[TypecCcOrientation];
                    if (qcom_dwc3_orientation) {
                        if (cc == 1) qcom_dwc3_orientation(0, 0x100u);      // CC1 normal
                        else if (cc == 2) qcom_dwc3_orientation(1, 0x100u); // CC2 reverse
                        else if (cc == 0 && !rawOnline && !s->otgOnline) qcom_dwc3_orientation(-1, 0x100u);
                    }
                }
                const bool wantOtg = __atomic_load_n(&otgEnabled, __ATOMIC_ACQUIRE) != 0;
                const int32_t usbUv = (s->reading.valid & (1u << UsbVoltage)) ? s->reading.value[UsbVoltage] : 0;
                uint32_t generation = 0, status = 0;
                const bool valid = qcom_ucsi_connection && qcom_ucsi_connection(&generation,&status);
                uint64_t elapsed = 0;
                if (now > s->ucsiStartTime) absolutetime_to_nanoseconds(now - s->ucsiStartTime,&elapsed);
                const bool rawUnplugged = ((s->reading.valid & (1u << CidStatus)) == 0 || s->reading.value[CidStatus] == 0) &&
                                          ((s->reading.valid & (1u << TypecCcOrientation)) == 0 || s->reading.value[TypecCcOrientation] == 0);
                if (!rawUnplugged && s->otgApplied == 1 &&
                    (s->pumpAttempt || s->recovering || s->ppsAttempt || s->ppsRecovering ||
                     (s->pumpCooldownUntil && now < s->pumpCooldownUntil))) {
                    s->otgRearmPending = false;
                }
                const bool needBoost = otgControl(s,s->reading,wantOtg,valid,generation,status,
                                                  valid || elapsed >= 1500000000ULL,now);
                if (!ppsControl(s,s->reading,needBoost) && !pumpControl(s,s->reading,needBoost) && !needBoost)
                    evaluateFastCharge(s, s->reading);
                const bool pumpHosted = !needBoost && (s->pumpAttempt || (s->pumpIcl && s->recovering)) &&
                    valid && padWallSink(status) && (!s->pumpGeneration || generation == s->pumpGeneration) &&
                    usbUv >= 4000000 && usbUv <= 11500000;
                const bool ppsHosted = !needBoost && (s->ppsAttempt || s->ppsRecovering) &&
                    valid && padPpsWallSink(status) && (!s->ppsGeneration || generation == s->ppsGeneration) &&
                    usbUv >= 4000000 && usbUv <= 10800000;
                const bool online = rawOnline || pumpHosted || ppsHosted;
                if (qcom_dwc3_vbus && ((s->reading.valid & (1u << Online)) || pumpHosted || ppsHosted))
                    qcom_dwc3_vbus(online && !needBoost);
                if (!online && !needBoost && now < s->nextOtgRearm) {
                    s->fastPollNeeded = true;
                    s->fastPollMs = 250;
                }
                if (needBoost) {
                    s->chg.mode = 0;
                    s->fastPollNeeded = true;
                    s->fastPollMs = s->chg.otgConfirmed ? 1000 : 100;
                }
                IOLockLock(traceLock);
                trace.chg = s->chg;
                IOLockUnlock(traceLock);
                // 保存原始端口读数用于诊断，不能把本机升压当成外部电源，同时在主充主动挂起直充期间保持逻辑供电在线。
                auto battery = s->reading;
                if (needBoost) battery.value[Online] = 0;
                else if (pumpHosted || ppsHosted) {
                    battery.value[Online] = 1;
                    battery.valid |= 1u << Online;
                    if ((s->chg.mode == PadModeSupervooc || s->chg.ppsActive) &&
                        (((battery.valid & (1u << Current)) && battery.value[Current] < 0) || s->chg.pumpIbusMa >= 500) &&
                        battery.value[Status] != 4) {
                        battery.value[Status] = 1;
                        battery.valid |= 1u << Status;
                    }
                }
                bool published = opd2404_battery_update(&battery);
                const bool hot = watchHeat(s, s->reading);
                const uint32_t pollMs = s->fastPollNeeded
                    ? (s->fastPollMs ? s->fastPollMs : 1000u)
                    : ((s->cmdHead != s->cmdTail) ? 1000u : (hot ? 2500u : ((online || needBoost) ? 5000u : 10000u)));
                IOLockLock(traceLock);
                __atomic_store_n(&cachedOnline,!needBoost && (online || usbUv >= 4000000),__ATOMIC_RELEASE);
                trace.reading = s->reading;
                trace.legacyCycles = s->useLegacyCycles;
                trace.gauge = s->gauge;
                trace.chg = s->chg;
                trace.published = published;
                trace.otgEnabled = wantOtg ? 1u : 0u;
                trace.otgOnline = s->otgOnline;
                trace.vbusBoostOn = s->chg.otgConfirmed;
                trace.otgNotifyCount = s->otgNotifyCount;
                trace.cidNotifyCount = s->cidNotifyCount;
                trace.otgRearmCount = s->otgRearmCount;
                trace.vbusBoostCmdCount = s->vbusBoostCmdCount;
                trace.lastNotifyCode = s->lastNotifyCode;
                ++trace.cycles;
                IOLockUnlock(traceLock);
                /* D06: 发布新供电读数并释放锁后，统一对在线/离线变化重新评估 Clamshell 状态 */
                if (!online && &opd2404_clamshell_reevaluate) {
                    opd2404_clamshell_reevaluate();
                }
                const uint32_t effectivePollMs =
                    (s->pumpAttempt && s->chg.mode != PadModeSupervooc) ? 4u : pollMs;
                lastStaticReading = s->reading;
                if (s->pumpAttempt || s->ppsAttempt) ++pumpCompactCycle;
                else pumpCompactCycle = 0;
                s->reading = {}; s->cursor = 0;
                clock_interval_to_deadline(effectivePollMs, kMillisecondScale, &nextPoll);
                clock_interval_to_deadline(250, kMillisecondScale, &earliestChangePoll);
            } else if (!s->waiting) {
                if (s->cursor == 0) s->pollStart = now;
                if ((s->pumpAttempt || s->ppsAttempt) && (pumpCompactCycle & 7u) != 0u &&
                    (s->cursor == Full || s->cursor == DesignCapacity || s->cursor == Charge ||
                     s->cursor == Health || s->cursor == ChargeType || s->cursor == CycleCount) &&
                    (lastStaticReading.valid & (1u << s->cursor)) != 0u) {
                    s->reading.value[s->cursor] = lastStaticReading.value[s->cursor];
                    s->reading.valid |= 1u << s->cursor;
                    ++s->cursor;
                    IOLockUnlock(glinkLock);
                    continue;
                }
                uint32_t request[7] = {kOwner, 2, 0x04}; // BC_SET_NOTIFY_REQ
                unsigned bytes = sizeof(request);
                // Use the OEM buffer for the final field. A timeout or malformed reply
                // selects the legacy property on the next poll for this channel.
                if (s->cursor == OtgVbus && !s->chg.otgRequested && !s->boostTries && s->vbusBoostApplied != 1) {
                    ++s->cursor;
                    IOLockUnlock(glinkLock);
                    continue;
                }
                if (s->cursor == CycleCount && !s->useLegacyCycles) {
                    bytes = sizeof(PadBatteryGauge::request);
                    memcpy(request, PadBatteryGauge::request, bytes);
                } else if (s->cursor != -2) {
                    const auto &p = s->cursor < 0 ? gaugeInit : properties[s->cursor];
                    request[1] = 1; request[2] = p.op; request[4] = p.id;
                    request[5] = s->cursor < 0 ? 1u : 0u;
                    bytes = 6 * sizeof(uint32_t);
                }
                if (!qcom_glink_send(&s->link, channel, request, bytes)) {
                    s->waiting = true;
                    clock_interval_to_deadline(s->cursor == OtgVbus ? 100 : 1500, kMillisecondScale, &deadline);
                }
            }
        }
        queryAudio(s, audio, now);
        const bool pumpHandshake = channel->up && s->pumpAttempt && s->chg.mode != PadModeSupervooc;
        const bool pumpCollecting = channel->up && s->pumpAttempt &&
            (s->cursor > 0 || s->waiting || s->cmdWaiting || s->cmdHead != s->cmdTail);
        const bool pumpBusy = pumpCollecting || (pumpHandshake && now >= nextPoll);
        IOLockUnlock(glinkLock);
        IOLockLock(traceLock);
        trace.audioUp = audio && audio->up;
        trace.spf = s->spf;
        trace.gaugeResult = s->gaugeResult;
        trace.chg = s->chg;
        trace.altmodeEnTxCount = s->altmodeEnTxCount;
        trace.altmodeAckRxCount = s->altmodeAckRxCount;
        trace.altmodeLastAckRc = s->altmodeLastAckRc;
        trace.altmodeRxCount = s->altmodeRxCount;
        trace.altmodeAckTxCount = s->altmodeAckTxCount;
        trace.altmodeOtherRxCount = s->altmodeOtherRxCount;
        trace.altmodeLastOp = s->altmodeLastOp;
        trace.dpUorSentCount = s->dpUorSentCount;
        trace.up = channel->up; trace.rx = s->link.rx_messages; trace.tx = s->link.tx_messages;
        IOLockUnlock(traceLock);
        if (pumpBusy && handshakeSpins < 32u) {
            ++handshakeSpins;
            IODelay(200);
            continue;
        }
        handshakeSpins = 0;
        const bool fastAudio = __atomic_load_n(&audioActive, __ATOMIC_ACQUIRE) != 0;
        const bool fastRpc = __atomic_load_n(&fastrpcActive, __ATOMIC_ACQUIRE) != 0;
        const bool fastQrtr = __atomic_load_n(&qrtrActive, __ATOMIC_ACQUIRE) != 0;
        const bool fastUcsi = channel->up && (s->ucsiTxLen != 0 || (qcom_ucsi_polling && qcom_ucsi_polling()));
        const bool fastCmd = channel->up && (s->cmdWaiting || s->cmdHead != s->cmdTail || s->ppsPdoWaiting || s->ppsPdoQueryPending);
        IOSleep((pumpHandshake || pumpCollecting) ? 1 :
                ((fastAudio || fastRpc || s->recovering || s->ppsRecovering || s->prepareSleep) ? 2 :
                 (fastQrtr || (channel->up && now >= nextPoll) || fastUcsi || fastCmd || s->pumpAttempt || s->ppsAttempt ? 10 : 200)));
    }
}

extern "C" void opd2404_adsp_audio_attach(Opd2404AdspRxFn rx, void *ctx) {
    __atomic_store_n(&audioRxContext, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&audioRxCallback, rx, __ATOMIC_RELEASE);
}

extern "C" void opd2404_adsp_audio_set_active(bool active) {
    __atomic_store_n(&audioActive, active ? 1u : 0u, __ATOMIC_RELEASE);
}

extern "C" bool opd2404_adsp_audio_is_ready(void) {
    if (__atomic_load_n(&step, __ATOMIC_ACQUIRE) != 3 || !traceLock) return false;
    IOLockLock(traceLock);
    const bool ready = trace.audioUp && trace.spf.state == SpfReady;
    IOLockUnlock(traceLock);
    return ready;
}

extern "C" int opd2404_adsp_audio_send(const void *data, uint32_t length) {
    if (!glinkLock || !data || !length) return -1;
    IOLockLock(glinkLock);
    int rc = -2;
    if (activeSession && activeAudioChannel && activeAudioChannel->up) {
        rc = qcom_glink_send(&activeSession->link, activeAudioChannel, data, length) == QcomGlinkOk ? 0 : -3;
    }
    IOLockUnlock(glinkLock);
    return rc;
}

extern "C" void opd2404_adsp_qrtr_attach(Opd2404AdspStateFn st, Opd2404AdspRxFn rx, void *ctx) {
    __atomic_store_n(&qrtrCbContext, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&qrtrRxCallback, rx, __ATOMIC_RELEASE);
    __atomic_store_n(&qrtrStateCallback, st, __ATOMIC_RELEASE);
    if (__atomic_load_n(&qrtrLinkUp, __ATOMIC_ACQUIRE) && st) st(ctx, 1);
}

extern "C" void opd2404_adsp_qrtr_set_active(bool active) {
    __atomic_store_n(&qrtrActive, active ? 1u : 0u, __ATOMIC_RELEASE);
}

extern "C" bool opd2404_adsp_qrtr_is_up(void) {
    return __atomic_load_n(&qrtrLinkUp, __ATOMIC_ACQUIRE) != 0;
}

extern "C" int opd2404_adsp_qrtr_send(const void *data, uint32_t length) {
    if (!glinkLock || !data || !length) return -10;
    IOLockLock(glinkLock);
    int rc = -2;
    if (activeSession && activeQrtrChannel && activeQrtrChannel->up) {
        rc = qcom_glink_send(&activeSession->link, activeQrtrChannel, data, length);
    }
    IOLockUnlock(glinkLock);
    return rc;
}

extern "C" void opd2404_adsp_fastrpc_attach(Opd2404AdspStateFn st, Opd2404AdspRxFn rx, void *ctx) {
    __atomic_store_n(&fastrpcCbContext, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&fastrpcRxCallback, rx, __ATOMIC_RELEASE);
    __atomic_store_n(&fastrpcStateCallback, st, __ATOMIC_RELEASE);
    if (__atomic_load_n(&fastrpcLinkUp, __ATOMIC_ACQUIRE) && st) st(ctx, 1);
}

extern "C" void opd2404_adsp_fastrpc_set_active(bool active) {
    __atomic_store_n(&fastrpcActive, active ? 1u : 0u, __ATOMIC_RELEASE);
}

extern "C" bool opd2404_adsp_fastrpc_is_up(void) {
    return __atomic_load_n(&fastrpcLinkUp, __ATOMIC_ACQUIRE) != 0;
}

extern "C" int opd2404_adsp_fastrpc_send(const void *data, uint32_t length) {
    if (!glinkLock || !data || !length) return -10;
    IOLockLock(glinkLock);
    int rc = -2;
    if (activeSession && activeFastrpcChannel && activeFastrpcChannel->up) {
        rc = qcom_glink_send(&activeSession->link, activeFastrpcChannel, data, length);
    }
    IOLockUnlock(glinkLock);
    return rc;
}

extern "C" void opd2404_adsp_glink_unknown_names(char *out, size_t room) {
    if (!out || !room) return;
    out[0] = 0;
    if (!glinkLock) return;
    IOLockLock(glinkLock);
    if (activeSession) {
        strlcpy(out, activeSession->link.unknown_names, room);
    }
    IOLockUnlock(glinkLock);
}

extern "C" bool opd2404_pmic_glink_is_up(void) {
    if (!glinkLock || __atomic_load_n(&step, __ATOMIC_ACQUIRE) != 3) return false;
    IOLockLock(glinkLock);
    const bool up = activeSession && activePmicChannel && activePmicChannel->up;
    IOLockUnlock(glinkLock);
    return up;
}

extern "C" int opd2404_pmic_glink_set_hboost(uint8_t reg_vout) {
    if (!glinkLock) return -1;
    struct {
        uint32_t owner;
        uint32_t type;
        uint32_t opcode;
        uint8_t vout;
        uint8_t pad[3];
    } req = { 32785u, 1u, 0x10007u, reg_vout, {0, 0, 0} };
    __atomic_store_n(&hboostAck, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&hboostRc, -110, __ATOMIC_RELEASE);
    IOLockLock(glinkLock);
    int rc = -2;
    if (activeSession && activePmicChannel && activePmicChannel->up) {
        rc = qcom_glink_send(&activeSession->link, activePmicChannel, &req, 13u) == QcomGlinkOk ? 0 : -3;
    }
    IOLockUnlock(glinkLock);
    if (rc != 0) return rc;
    for (unsigned i = 0; i < 250; ++i) {
        if (__atomic_load_n(&hboostAck, __ATOMIC_ACQUIRE)) {
            return static_cast<int>(__atomic_load_n(&hboostRc, __ATOMIC_ACQUIRE));
        }
        IOSleep(10);
    }
    return -110;
}

extern "C" unsigned opd2404_audio_report(char *out, size_t room) {
    const int stage = __atomic_load_n(&step, __ATOMIC_ACQUIRE);
    if (!stage || stage == -11) return 0;
    IOLockLock(traceLock);
    const auto spf = trace.spf;
    const unsigned up = trace.audioUp;
    char ssr[128]{};
    strlcpy(ssr, trace.ssrReason, sizeof(ssr));
    IOLockUnlock(traceLock);
    const int n = snprintf(out, room, "glink=%d channel=%u ready=%u state=%u queries=%u replies=%u errors=%u timeouts=%u dsp_status=%u%s%s%s\n",
        stage, up, stage == 3 && up && spf.state == SpfReady ? 1u : 0u,
        spf.state, spf.queries, spf.answers, spf.errors, spf.timeouts, spf.last_status,
        ssr[0] ? " ssr='" : "", ssr[0] ? ssr : "", ssr[0] ? "'" : "");
    return n > 0 && size_t(n) < room ? unsigned(n) : 0;
}
void worker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "caihong-pmic-glink");
    if (opd2404_sc8547_init) opd2404_sc8547_init();
    auto *session = IONewZero(Session, 1);
    if (session) {
        session->audioBuffers = IONewZero(uint8_t, audioBufferBytes);
        session->qrtrBuffers = IONewZero(uint8_t, qrtrBufferBytes);
        session->fastrpcBuffers = IONewZero(uint8_t, fastrpcBufferBytes);
    }
    phase(session ? run(session) : -10);
    (void)opd2404_svooc_update(nullptr,nullptr);
    (void)opd2404_pps_stop(PadPpsPort);
    if (session) {
        if (session->fastrpcBuffers) IODelete(session->fastrpcBuffers, uint8_t, fastrpcBufferBytes);
        if (session->qrtrBuffers) IODelete(session->qrtrBuffers, uint8_t, qrtrBufferBytes);
        if (session->audioBuffers) IODelete(session->audioBuffers, uint8_t, audioBufferBytes);
        IODelete(session, Session, 1);
    }
    thread_terminate(current_thread());
}
}

extern "C" void opd2404_charger_start() {
    unsigned initial = 0;
    if (!__atomic_compare_exchange_n(&started, &initial, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    unsigned fastchgArg = 1;
    if (PE_parse_boot_argn("opd2404-fastchg", &fastchgArg, sizeof(fastchgArg))) {
        __atomic_store_n(&fastchgEnabled, fastchgArg != 0 ? 1 : 0, __ATOMIC_RELEASE);
    }
    unsigned ppsArg = 1;
    if (PE_parse_boot_argn("opd2404-pps", &ppsArg, sizeof(ppsArg))) {
        __atomic_store_n(&ppsEnabled, ppsArg != 0 ? 1 : 0, __ATOMIC_RELEASE);
    }
    unsigned heatOffArg = 1;
    if (PE_parse_boot_argn("opd2404-heat-off", &heatOffArg, sizeof(heatOffArg))) {
        __atomic_store_n(&heatOffEnabled, heatOffArg != 0 ? 1 : 0, __ATOMIC_RELEASE);
    }
    traceLock = IOLockAlloc();
    glinkLock = IOLockAlloc();
    if (!traceLock || !glinkLock) { phase(-11); return; }
    opd2404_smc_publish();
    phase(1);
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else phase(-12);
}

extern "C" bool opd2404_charger_state(PadChargerState *out) {
    if (!out || !traceLock || __atomic_load_n(&step, __ATOMIC_ACQUIRE) != 3) return false;
    IOLockLock(traceLock);
    *out = trace.chg;
    IOLockUnlock(traceLock);
    return true;
}

extern "C" bool opd2404_external_power_connected(void) {
    // The boot CPU can call this with IRQs off and the GLINK worker frozen.
    return __atomic_load_n(&step, __ATOMIC_ACQUIRE) == 3 &&
           __atomic_load_n(&cachedOnline, __ATOMIC_ACQUIRE);
}

extern "C" int opd2404_fastchg_get_enable(void) {
    return __atomic_load_n(&fastchgEnabled, __ATOMIC_ACQUIRE);
}

extern "C" int opd2404_fastchg_set_enable(int enable) {
    __atomic_store_n(&fastchgEnabled, enable != 0 ? 1 : 0, __ATOMIC_RELEASE);
    if (glinkLock) {
        IOLockLock(glinkLock);
        if (activeSession) {
            if (!enable) {
                if (activeSession->pumpAttempt) pumpStop(activeSession);
                if (activeSession->ppsAttempt) ppsStop(activeSession, PadPpsLimitDone);
            } else {
                if (!activeSession->pumpAttempt) {
                    activeSession->pumpFailed = false;
                    activeSession->pumpResetFailures = 0;
                    activeSession->pumpCooldownUntil = 0;
                    (void)opd2404_svooc_stopped(true);
                }
                if (!activeSession->ppsAttempt && !activeSession->ppsRecovering) {
                    activeSession->ppsFailed = false;
                    activeSession->ppsUnsupported = false;
                    activeSession->chg.ppsRetries = 0;
                }
            }
            activeSession->changed = true;
        }
        IOLockUnlock(glinkLock);
    }
    return 0;
}

extern "C" int opd2404_pps_get_enable(void) {
    return __atomic_load_n(&ppsEnabled, __ATOMIC_ACQUIRE);
}

extern "C" int opd2404_pps_set_enable(int enable) {
    __atomic_store_n(&ppsEnabled, enable != 0 ? 1 : 0, __ATOMIC_RELEASE);
    if (glinkLock) {
        IOLockLock(glinkLock);
        if (activeSession) {
            if (!enable && activeSession->ppsAttempt) ppsStop(activeSession, PadPpsLimitDone);
            else if (enable && !activeSession->ppsAttempt && !activeSession->ppsRecovering) {
                activeSession->ppsFailed = false;
                activeSession->ppsUnsupported = false;
                activeSession->chg.ppsRetries = 0;
            }
            activeSession->changed = true;
        }
        IOLockUnlock(glinkLock);
    }
    return 0;
}

extern "C" int opd2404_usb_otg_get_enable(void) {
    return __atomic_load_n(&otgEnabled, __ATOMIC_ACQUIRE);
}

extern "C" int opd2404_usb_otg_set_enable(int enable) {
    __atomic_store_n(&otgEnabled, enable != 0 ? 1 : 0, __ATOMIC_RELEASE);
    if (glinkLock) {
        IOLockLock(glinkLock);
        if (activeSession) activeSession->changed = true;
        IOLockUnlock(glinkLock);
    }
    return 0;
}

extern "C" unsigned opd2404_pmic_report(char *out, size_t room) {
    int stage = __atomic_load_n(&step, __ATOMIC_ACQUIRE);
    if (!stage || stage == -11) return 0;
    IOLockLock(traceLock);
    auto t = trace;
    IOLockUnlock(traceLock);
    const auto &v = t.reading.value;
    const auto &c = t.chg;
    int n = snprintf(out, room,
        "OPD2404 pmic: stage=%d up=%u rx=%u tx=%u cycles=%u valid=%x online=%d status=%d soc=%d "
        "batt_uv=%d batt_ua=%d uah=%d temp=%d usb_uv=%d usb_vmax=%d usb_ua=%d icl_ua=%d max_ua=%d "
        "enabled=%d health=%d type=%d gauge=%d adapter=%d subtype=%d collapse=%d fv=%d published=%u "
        "fastchg=%u mode=%u hv=%u therm_susp=%u pd_mv=%u qc_mv=%u fv_set=%u tgt_icl=%u app_icl=%u "
        "tgt_fcc=%u app_fcc=%u ceil_icl=%u "
        "batt_cycles=%d cc_source=%s gauge_left=%d gauge_full=%d gauge_health=%d charger_cycle=%d "
        "cmd=%u/%u/%u/%u last=%x:%u=%u(rc=%d) "
        "vooc(phase=%u/%s,fault=%u/%s,retries=%u,mw=%u) "
        "pps(ph=%u/%s,flt=%u/%s,hw=%u,lflt=%u,gate=0x%02x,ucsi=%u:0x%x,pdo=%u/%u:0x%x,pos=%u,apdo=%u/%u,req=%u/%u,tgt=%u,legs=%u+%u,drop=%u,try=%u,lerr=%x:%u=%d) "
        "otg(en=%u,on=%u,boost=%u/%u,request=%u,fault=%u,cid=%d,tc=%d,cc=%d,ntf=%u/%u,lastn=0x%x,rearm=%u) "
        "alt(en=%u,ack=%u,rc=%d,rx=%u,atx=%u,oth=%u,op=0x%x,uor=%u)\n",
        stage, t.up, t.rx, t.tx, t.cycles, t.reading.valid, v[Online], v[Status], v[Capacity],
        v[Voltage], v[Current], v[Charge], v[Temperature], v[UsbVoltage], v[UsbVoltageMax],
        v[UsbCurrent], v[UsbLimit], v[UsbMax], v[ChargerEnabled], v[Health], v[ChargeType],
        t.gaugeResult, v[AdapterType], v[AdapterSubtype], v[VbusCollapse], v[BatteryVoltageMax],
        t.published, c.fastchgEnabled, c.mode, c.hvStage, c.thermalSuspended, c.pdRequestedMv,
        c.qcRequestedMv, c.appliedFvMv, c.targetIclUa, c.appliedIclUa, c.targetFccUa, c.appliedFccUa,
        c.collapseCeilingUa, (t.reading.valid & (1u << CycleCount)) ? v[CycleCount] : -1,
        t.legacyCycles ? "fallback" : "oem", t.gauge.left, t.gauge.full, t.gauge.health, t.gauge.chargerCycle,
        c.cmdSent, c.cmdOk, c.cmdErr, c.cmdTimeout, c.lastSetOp, c.lastSetId,
        c.lastSetVal, c.lastSetRc, c.voocPhase, padVoocPhaseName(c.voocPhase),
        c.voocFault, padVoocFaultName(c.voocFault), c.voocRetries, c.pumpPowerMw,
        unsigned(c.ppsPhase), padPpsPhaseName(c.ppsPhase), unsigned(c.ppsFault), padPpsFaultName(c.ppsFault),
        unsigned(c.ppsHighWaterPhase), unsigned(c.ppsLastFault), unsigned(c.ppsGate),
        c.ppsUcsiGen, c.ppsUcsiStatus, unsigned(c.ppsPdoBytes), unsigned(c.ppsPdoCount), c.ppsRawApdo,
        unsigned(c.ppsPdoPos), c.ppsApdoMaxMv, c.ppsApdoMaxMa, c.ppsRequestedMv, c.ppsRequestedMa,
        c.ppsTargetMa, c.ppsLegMa[0], c.ppsLegMa[1], c.ppsPathDropMv, unsigned(c.ppsRetries),
        c.ppsLastErrOp, c.ppsLastErrId, c.ppsLastErrRc,
        t.otgEnabled, t.otgOnline, t.vbusBoostOn, t.vbusBoostCmdCount, c.otgRequested, c.otgFault, v[CidStatus], v[TypecMode],
        v[TypecCcOrientation], t.otgNotifyCount, t.cidNotifyCount, t.lastNotifyCode, t.otgRearmCount,
        t.altmodeEnTxCount, t.altmodeAckRxCount, t.altmodeLastAckRc, t.altmodeRxCount,
        t.altmodeAckTxCount, t.altmodeOtherRxCount, t.altmodeLastOp, t.dpUorSentCount);
    if (n <= 0 || static_cast<size_t>(n) >= room) return 0;
    size_t used = static_cast<size_t>(n);
    if (opd2404_sc8547_report && used + 1 < room) {
        used += opd2404_sc8547_report(out + used, room - used);
    }
    return static_cast<unsigned>(used);
}

// Keep the SMEM partition ABI in the GLINK unit. No allocation of SMEM items.
extern "C" bool opd2404_smem_sleep_item(volatile uint8_t *base, uint16_t host, uint16_t item,
                                          uint32_t *at, uint32_t *bytes) {
    QcomSmem smem{base, kSmemSize};
    QcomSmemPartition part{};
    if (!base || !at || !bytes) return false;
    if (host && !qcom_smem_partition(&smem, 0, host, &part) &&
        !qcom_smem_find(&smem, &part, item, at, bytes)) return true;
    return !qcom_smem_partition(&smem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &part) &&
           !qcom_smem_find(&smem, &part, item, at, bytes);
}

extern "C" bool opd2404_glink_system_sleep(bool sleep) {
    if (!glinkLock) return false;
    IOLockLock(glinkLock);
    if (!sleep) {
        glinkPaused = false;
        if (activeSession) {
            activeSession->prepareSleep = false;
            activeSession->sleepSafe = false;
            activeSession->heat.reset();
            activeSession->changed = true;
        }
        IOLockWakeup(glinkLock,&glinkPaused,false);
        IOLockUnlock(glinkLock);
        return true;
    }
    Session *s = activeSession;
    if (!s) { IOLockUnlock(glinkLock); return false; }
    if (s->chg.otgRequested || s->chg.otgConfirmed || s->vbusBoostApplied == 1) {
        IOLockUnlock(glinkLock);
        return false;
    }
    s->prepareSleep = true;
    s->sleepSafe = false;
    if (s->pumpAttempt || s->pumpIcl) pumpStop(s);
    else (void)opd2404_svooc_update(nullptr,nullptr);
    if (s->ppsAttempt) ppsStop(s, PadPpsPort);
    else (void)opd2404_pps_stop(PadPpsPort);
    s->changed = true;
    // Allow the GLINK worker to drain its own commands and confirm the bus.
    for (unsigned i = 0; i < 300 && activeSession == s && !s->sleepSafe; ++i) {
        IOLockUnlock(glinkLock);
        IOSleep(10);
        IOLockLock(glinkLock);
    }
    glinkPaused = activeSession == s && s->sleepSafe;
    const bool ok = glinkPaused;
    if (!ok && activeSession == s) {
        s->prepareSleep = false;
        s->changed = true;
    }
    IOLockUnlock(glinkLock);
    return ok;
}
