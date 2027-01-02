"""用模拟 GLINK 应答和端口采样验证实际角色决策。"""
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

from installer.layout import BOARD

ROOT = Path(__file__).resolve().parents[1]
PMIC = (ROOT / "package/PadPmicGlink.cpp").read_text(encoding="utf-8")
DWC = (ROOT / "package/PadUsbDwc3.cpp").read_text(encoding="utf-8")
CXX = os.environ.get("CXX", "c++")


def part(source, start, end):
    a = source.index(start)
    return source[a:source.index(end, a)]


WORKLOOP_PATCH = "opd2404-pm-quiesce-restart.patch"


def workloop_source():
    patch = (ROOT / "patches/xnu" / WORKLOOP_PATCH).read_text()
    diff = part(patch, "+++ b/iokit/Kernel/IOWorkLoop.cpp", "--- a/iokit/Kernel/IOServicePM.cpp")
    # 排除删除行，避免把上游旧白名单当作修复后的代码。
    return "\n".join(line[1:] for line in diff.splitlines()[1:] if line.startswith(("+", " ")))


class UsbHost(unittest.TestCase):
    @unittest.skipUnless(shutil.which(CXX), "需要 C++17 编译器")
    def test_glink_and_roles(self):
        # 只提取 OTG 路径用到的常量，避免 Clang 在 -Werror 下拒绝未使用的定义。
        otg_constants = (
            "constexpr uint32_t " + part(PMIC, "kUsbSet =", ";") + ";\n"
            + part(PMIC, "constexpr uint32_t kUsbPropOtgApEnable", "constexpr uint32_t kUsbPropTypecCcOri")
            + part(PMIC, "constexpr uint32_t kUsbPropTypecMode", "constexpr uint32_t kBcNotifyInd")
        )
        code = r"""
#include "PadBattery.h"
#include <cassert>
#include <cstdint>
constexpr unsigned kMillisecondScale=1;
unsigned now, hints;
bool stopped=true, ppsStopped=true, owned;
void clock_interval_to_deadline(unsigned ms,unsigned,uint64_t *d) {*d=now+ms;}
bool opd2404_svooc_stopped(bool) {return stopped;}
bool opd2404_pps_stopped() {return ppsStopped;}
bool opd2404_wcd_pump_owned() {return owned;}
void hint(int on) {hints=on;}
auto qcom_dwc3_otg_hint=&hint;
volatile int otgEnabled=1;
""" + otg_constants + part(PMIC, "struct SetCmd {", "};") + """};
struct Session {
    PadBatteryReading reading;
    PadChargerState chg;
    SetCmd activeCmd,cmdQueue[16];
    uint8_t cmdHead,cmdTail;
    bool changed,cmdWaiting,prepareSleep,pumpAttempt,pumpIcl,recovering,ppsAttempt,ppsRecovering;
""" + part(PMIC, "    bool otgInitPending;", "    uint8_t ucsiTx") + """
};
void pumpStop(Session *s) {s->pumpAttempt=false;stopped=false;}
enum {PadPpsPort=1};
void ppsStop(Session *s, uint8_t) {s->ppsAttempt=false;ppsStopped=false;}
enum {kRoleNone,kRoleDevice,kRoleHost,kUcsiPartnerDfp=1,kUcsiPartnerUfp=2,kUcsiPartnerCableUfp=4};
""" + part(PMIC, "bool enqueueSetCmd(", "void pumpStop(") + part(
            PMIC, "void otgAck(", "void ppsSetPhase(") + part(
            DWC, "static int autoRole(", "static void cableChanged()") + r"""
int main() {
    constexpr unsigned connected=1u<<19,src=connected|(1u<<20),sink=connected|(1u<<29);
    for (unsigned p=0;p<8;p++) {
        unsigned st=src|(p<<29);
        assert(autoRole(true,st,false,false)==kRoleNone);
        assert((autoRole(true,st,true,false)==kRoleHost)==(p==0||p==2||p==4));
    }
    assert(autoRole(true,sink|(1u<<21),false,true)==kRoleDevice);
    assert(autoRole(true,connected|(2u<<29),false,true)==kRoleHost);
    assert(autoRole(true,0,false,false)==kRoleNone);
    Session s{};
    s.otgApplied=s.vbusBoostApplied=-1;
    PadBatteryReading r{};
    r.valid=(1u<<FieldCount)-1;
    r.value[CidStatus]=r.value[TypecMode]=1;
    unsigned gen=1;
    auto poll=[&](unsigned status,bool enable=true) {
        return otgControl(&s,r,enable,true,gen,status,true,now);
    };
    auto ack=[&](unsigned id,unsigned value,bool ok=true) {
        assert(s.cmdHead!=s.cmdTail);
        s.activeCmd=s.cmdQueue[s.cmdHead++ & 15];
        assert(s.activeCmd.id==id && s.activeCmd.value==value);
        otgAck(&s,ok);
    };
    assert(!poll(sink) && !s.cmdTail);
    assert(poll(src) && s.cmdTail==3 && !hints);
    ack(17,1);ack(18,1);ack(22,0);
    assert(s.otgApplied==1 && poll(src) && !hints && s.vbusBoostApplied!=1);
    const auto queued=s.cmdQueue[s.cmdHead];
    assert(!staleOtgBoost(&s,queued,true,gen,src));
    assert(staleOtgBoost(&s,queued,true,gen,sink));
    assert(staleOtgBoost(&s,queued,true,gen,0));
    assert(staleOtgBoost(&s,queued,false,gen,src));
    assert(staleOtgBoost(&s,queued,true,gen+1,src));
    assert(staleOtgBoost(&s,queued,true,gen,src|(1u<<29)));
    ack(24,1,false);
    assert(s.chg.otgFault==2 && poll(src) && s.cmdHead==s.cmdTail && !hints);
    now=301;
    assert(poll(src)); ack(24,1);
    assert(!s.chg.otgConfirmed && !hints);
    r.value[UsbVoltage]=5000000;
    r.value[Online]=r.value[OtgVbus]=1;
    s.otgRearmPending=true;now+=61000;
    assert(poll(src) && s.chg.otgConfirmed && hints && s.cmdHead==s.cmdTail);
    assert(poll(src,false) && !hints);
    assert(!staleOtgBoost(&s,s.cmdQueue[s.cmdHead],false,gen+1,0));
    ack(24,0,false);
    assert(poll(src,false) && !hints && s.vbusBoostApplied==1);
    ack(24,0);
    s={};s.otgApplied=1;
    r.value[Online]=r.value[OtgVbus]=0;
    r.value[UsbVoltage]=9000000;
    assert(poll(src) && !s.cmdTail);
    r.value[UsbVoltage]=0;
    assert(poll(src) && s.boostBlocked && !s.cmdTail);
    ++gen;
    assert(poll(src) && !s.boostBlocked && s.cmdTail==1);
    // 快速重插没有空口轮询，旧代次和外部供电都不能启动升压。
    s.otgDetached=true; s.chg.otgRequested=0; s.cmdHead=s.cmdTail;
    now+=500;
    assert(poll(src) && s.cmdHead==s.cmdTail);
    ++gen; r.value[UsbVoltage]=5000000;
    assert(poll(src) && s.otgDetached && s.cmdHead==s.cmdTail);
    r.value[UsbVoltage]=0;
    assert(poll(src) && !s.otgDetached && s.cmdTail==2 && s.boostTries==1);
    s={};s.otgApplied=1;s.pumpAttempt=true;
    assert(poll(src) && !s.pumpAttempt && !s.cmdTail);
    stopped=true;owned=true;
    assert(poll(src) && !s.cmdTail);
    owned=false;
    assert(poll(0) && s.cmdTail==1);
    assert(!staleOtgBoost(&s,s.cmdQueue[s.cmdHead],true,gen,0));
    assert(staleOtgBoost(&s,s.cmdQueue[s.cmdHead],true,gen,sink));
    Session changed=s;
    changed.reading=r;
    otgPortChanged(&changed);
    assert(staleOtgBoost(&changed,changed.cmdQueue[changed.cmdHead],true,gen,0));
    assert(!(changed.reading.valid & ((1u<<CidStatus)|(1u<<TypecMode))));
    ack(24,1);
    r.valid &= ~(1u<<OtgVbus);
    r.value[UsbVoltage]=5000000;
    assert(poll(0) && hints);
    assert(poll(sink) && !hints);ack(24,0);
    s={};s.otgApplied=1;r.value[UsbVoltage]=0;
    for (unsigned i=0;i<3;i++) {
        now+=1500;
        assert(poll(src));ack(24,1);
    }
    now+=2000;assert(poll(src) && s.boostBlocked && !hints);ack(24,0);
    assert(poll(src) && s.cmdHead==s.cmdTail);
    ++gen;
    assert(poll(src) && !s.boostBlocked && s.boostTries==1);
    s={};s.otgApplied=-1;
    assert(poll(src) && s.cmdTail==3);
    ack(17,1,false);ack(18,1);ack(22,0);
    assert(s.otgApplied==-1 && s.chg.otgFault==1);
    assert(poll(src) && s.cmdHead==s.cmdTail);
    now+=2001;
    assert(poll(src) && s.cmdTail==6);
    s={};s.otgApplied=1;s.otgOnline=1;
    r.valid &= ~(1u<<CidStatus);
    assert(!poll(0) && !s.cmdTail && !hints);
    s.cmdTail=15;
    assert(poll(src) && s.cmdTail==15 && !s.boostTries);

    // 带 U 盘启动时只有 CID，先配置 DRP，识别到 Rd 后立即升压。
    s={};s.otgApplied=s.vbusBoostApplied=-1;
    r={};r.valid=(1u<<FieldCount)-1;
    r.value[CidStatus]=1;
    assert(!poll(0) && s.cmdTail==3);
    ack(17,1);ack(18,1);ack(22,0);
    assert(s.otgApplied==1 && now<s.nextOtgRearm);
    r.value[TypecMode]=1;
    assert(poll(0) && s.cmdTail==4);
    ack(24,1);

    // 快拔快插漏掉了空口采样，有外部供电或处于 Sink 时仍须禁止重刷。
    s={};s.otgApplied=1;s.otgDetached=s.otgRearmPending=true;
    r.value[TypecMode]=0;
    r.value[UsbVoltage]=5000000;
    assert(!poll(0) && !s.cmdTail);
    r.value[UsbVoltage]=800001;
    assert(!poll(0) && !s.cmdTail);
    r.value[UsbVoltage]=0;r.value[Online]=1;
    assert(!poll(0) && !s.cmdTail);
    r.value[Online]=0;
    assert(!poll(sink) && !s.cmdTail && s.otgRearmPending);
    assert(!poll(0) && s.cmdTail==3 && !s.otgRearmPending);
    ack(17,1);ack(18,1);ack(22,0);
    assert(s.otgApplied==1);

    // 已识别 Source 时撤销重武装，不能让角色命令抢在升压之前。
    now+=2000;s.otgRearmPending=true;
    assert(poll(src) && !s.otgRearmPending && s.cmdTail==4);
    ack(24,1);

    // PPS 双泵会话未完全停稳前不得开启 OTG 5V 升压。
    s={};s.otgApplied=1;s.ppsAttempt=true;
    r={};r.valid=(1u<<FieldCount)-1;
    r.value[CidStatus]=r.value[TypecMode]=1;
    ++gen;
    assert(poll(src) && !s.ppsAttempt && !s.cmdTail);
    assert(poll(src) && !s.cmdTail);
    ppsStopped=true;
    assert(poll(src) && s.cmdTail==1);
    ack(24,1);
}
"""
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "otg"
            subprocess.run([CXX, "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-I", str(ROOT / "package"), "-x", "c++", "-", "-o", str(exe)],
                           text=True, input=code, check=True)
            subprocess.run([str(exe)], cwd=td, check=True, timeout=5)

    @unittest.skipUnless(shutil.which(CXX), "需要 C++17 编译器")
    def test_host_retry_and_partial_power(self):
        code = r"""
#include <cassert>
#include <cstdint>
#include <cstring>
constexpr int kRoleHost=2;
int gRoleWanted=kRoleHost;
bool sleeping=false;
bool opd2404_system_sleep_in_progress() { return sleeping; }
unsigned gHostFault=5, gHostPmErrors, gHostPowerRequests, walks, now, kMillisecondScale=1;
constexpr unsigned kIOPMPowerOn=2, kIOPMDeviceUsable=0x8000, kIOReturnSuccess=0;
struct IOService {
    unsigned state=0, capability=0, desired=0, attempts=0, error=0, rc=7;
    bool inactive=false, pending=false;
    unsigned deviceVotes=0;
    static IOService *getPMRootDomain();
    unsigned getPowerState() {return state;}
    unsigned getDesiredPowerState() {return desired;}
    unsigned currentCapability() {return capability;}
    bool isInactive() {return inactive;}
    unsigned changePowerStateTo(unsigned long target) {
        ++attempts;
        if (!rc) desired=target;
        return rc;
    }
    unsigned makeUsable() {++deviceVotes; return rc;}
    unsigned getProperty(const char *key) {return strcmp(key,"OPD2404PowerPending") ? error : pending;}
    bool setProperty(const char *, bool value) {pending=value;return true;}
    void setProperty(const char *, unsigned value, unsigned) {error=value;}
    void removeProperty(const char *key) {
        if (strcmp(key,"OPD2404PowerPending")) error=0;
        else pending=false;
    }
} root, controller, *gHost=&controller;
IOService *IOService::getPMRootDomain() {return &root;}
uint64_t mach_absolute_time() { return now; }
void clock_interval_to_deadline(unsigned ms,unsigned,uint64_t *d) { *d=now+ms; }
void ensureHostTreePower(IOService *) { ++walks; }
""" + part(DWC, "static bool hostDomainOn(", "static void setHostProperties(") + part(
            DWC, "static unsigned hostRetryMs(", "static void hostStats() {") + r"""
int main() {
    assert(hostRetryMs(1)==1000 && hostRetryMs(2)==2000 && hostRetryMs(3)==4000);
    assert(hostRetryMs(5)==16000 && hostRetryMs(1000)==16000);
    unsigned retries=0; uint64_t deadline=0;
    unsigned &attempts=controller.attempts;
    maintainHostPower(retries,deadline);
    assert(!attempts && !deadline);
    root.state=4; root.capability=kIOPMPowerOn;
    for (now=0; now<10000; ++now) maintainHostPower(retries,deadline);
    assert(attempts==3 && !walks && gHostFault==5 && gHostPmErrors==3 && controller.error==7);
    retries=0; deadline=0;
    maintainHostPower(retries,deadline);
    assert(attempts==3);
    now+=250; maintainHostPower(retries,deadline);
    assert(attempts==4 && !walks);
    controller.rc=0;
    now+=500; maintainHostPower(retries,deadline);
    // 受理请求时尚未完成。延迟应答不能靠重复请求或写注册表代替。
    assert(attempts==5 && !walks && controller.desired==3 && gHostPowerRequests==1);
    maintainHostPower(retries,deadline);
    controller.state=3;
    maintainHostPower(retries,deadline);
    assert(attempts==5 && !walks && controller.error);
    controller.capability=kIOPMDeviceUsable;
    maintainHostPower(retries,deadline);
    assert(walks==1 && !gHostFault && !controller.error && !retries && !deadline);
    root.capability=0;
    maintainHostPower(retries,deadline);
    assert(walks==1);
    assert(!opd2404_pm_usb_host_active(gHost));
    root.capability=kIOPMPowerOn;
    IOService port;
    port.rc=0;
    assert(!opd2404_pm_usb_host_active(&port) && opd2404_pm_usb_host_active(gHost));
    sleeping=true;
    assert(!opd2404_pm_usb_host_active(gHost) && !powerHostChild(&port,3,true));
    sleeping=false; gRoleWanted=0;
    assert(!opd2404_pm_usb_host_active(gHost) && !powerHostChild(&port,3,true));
    assert(!port.deviceVotes && !port.attempts);
    gRoleWanted=kRoleHost;
    // IOPM 已受理，但端口仍显示 0/0。轮询不得继续刷 Driver 或 Device 请求。
    for (unsigned tick=0; tick<2000; ++tick) assert(!powerHostChild(&port,3,true));
    assert(port.deviceVotes==1 && port.pending && !port.attempts && gHostPowerRequests==2);
    port.state=3; port.capability=kIOPMDeviceUsable;
    assert(powerHostChild(&port,3,true) && !port.pending);
    port.state=port.capability=0; port.desired=3;
    assert(!powerHostChild(&port,3,true) && port.deviceVotes==1);
    port.desired=0;
    assert(!powerHostChild(&port,3,true) && port.deviceVotes==2);
    gHost=nullptr;
    assert(!opd2404_pm_usb_host_active(&controller) && !opd2404_pm_usb_host_active(nullptr));
    gHost=&controller;
    // MiniKing 配置完成后仍可能处于 0/0。断电后的下一次请求不能被旧成功状态吞掉。
    IOService dev;
    dev.rc=0;
    assert(!powerHostChild(&dev,2) && dev.desired==2 && !dev.state && !dev.capability);
    dev.state=2; dev.capability=kIOPMDeviceUsable;
    assert(powerHostChild(&dev,2));
    dev.state=dev.desired=1; dev.capability=0;
    assert(!powerHostChild(&dev,2) && dev.attempts==1);
    dev.state=dev.desired=0;
    assert(!powerHostChild(&dev,2) && dev.attempts==2);
    dev.inactive=true; dev.desired=0;
    assert(!powerHostChild(&dev,2) && dev.attempts==2);
}
"""
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "host"
            subprocess.run([CXX, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-x", "c++", "-", "-o", exe],
                           input=code, text=True, check=True)
            subprocess.run([exe], check=True, cwd=td)

    def test_nub_pm_lifetime(self):
        cleanup = part(DWC, "static void retireNub(", "static void leaveRole(")
        self.assertLess(cleanup.index("route(nullptr)"), cleanup.index("nub->PMstop()"))
        self.assertLess(cleanup.index("nub->PMstop()"), cleanup.index("nub->terminate("))
        self.assertLess(cleanup.index("nub->terminate("), cleanup.index("nub->release()"))
        leave = part(DWC, "static void leaveRole(", "static bool setCoreRole(")
        self.assertLess(leave.index("&gHost, nullptr"), leave.index("retireNub(gHostNub)"))
        enter = part(DWC, "static void enterHost()", "static bool enterRole(")
        self.assertLess(enter.index("nub->setHost()"), enter.index("route(nub)"))
        self.assertLess(enter.index("route(nub)"), enter.index("host->start(nub)"))
        self.assertLess(enter.index("route(nullptr)"), enter.index("host->detach(nub)"))
        self.assertLess(enter.index("&gHost, host"), enter.index("host->start(nub)"))
        self.assertLess(enter.index("&gHost, nullptr"), enter.index("host->detach(nub)"))
        self.assertIn("retireNub(nub)", enter)
        publish = part(DWC, "void qcom_dwc3_publish(", "int opd2404_usb_get_role(")
        self.assertEqual(publish.count("return;"), 1)
        self.assertLess(publish.index("stage(12)"), publish.index("return;"))
        self.assertLess(publish.index("} while (false);"), publish.index("retireNub(nub)"))

    def test_xhci_registers_and_report(self):
        read = part(DWC, "uint64_t XHCI_READ64(", "void XHCI_WRITE64(")
        self.assertLess(read.index("at[0]"), read.index("at[1]"))
        write = part(DWC, "void XHCI_WRITE64(", "OSDefineMetaClassAndStructors(QcomDwc3Xhci")
        self.assertEqual(re.findall(r"at\[\d\] = .*?;|barrier\(\);", write), [
            "at[1] = static_cast<uint32_t>(value >> 32);", "barrier();",
            "at[0] = static_cast<uint32_t>(value);", "barrier();"])
        report = part(DWC, "int n = snprintf(out, room,", "static_cast<int>(native_usb_stats[0])")
        fmt = "".join(re.findall(r'"([^"]+)"', report)).replace(r"\n", "\n")
        self.assertTrue(fmt.endswith(" sec=%u polls=%u iman1=0x%x iman2=0x%x\n"))
        support = (ROOT / "package/KernelSupport.c").read_text(encoding="utf-8")
        handler = part(support, "pad_usb_status SYSCTL_HANDLER_ARGS", "SYSCTL_PROC")
        room = int(re.search(r"char text\[(\d+)\]", handler)[1])
        widths = {"%d": 11, "%u": 10, "%x": 8, "%llx": 16, "%s": 8 * 10 - 1}
        for token, width in widths.items():
            fmt = fmt.replace(token, "0" * width)
        self.assertNotIn("%", fmt)
        self.assertLess(len(fmt.encode()), room)

    @unittest.skipUnless(shutil.which(CXX), "需要 C++17 编译器")
    def test_xhci_interrupts_and_poll(self):
        nub = part(DWC, "static uint32_t xhciRuntimeOffset()", "OSDefineMetaClassAndStructors(QcomDwc3Nub")
        self.assertIn("kSources = 3", nub)
        unregister = part(nub, "IOReturn unregisterInterrupt(", "IOReturn enableInterrupt(")
        self.assertLess(unregister.index("enabled = false"), unregister.index("dmb ish"))
        self.assertLess(unregister.index("dmb ish"), unregister.index("fSrc[source] = {}"))
        self.assertLess(unregister.index("fSrc[source] = {}"), unregister.index("&gServing"))
        nub = nub.replace('__asm__ volatile("dmb ish" ::: "memory")', 'std::atomic_thread_fence(std::memory_order_seq_cst)')
        nub = nub.replace('__asm__ volatile("yield" ::: "memory")', 'waited = true')
        code = r"""
#include <atomic>
#include <cassert>
#include <cstdint>
#include <initializer_list>
#include <mutex>
#include <thread>
#define OSDeclareDefaultStructors(T)
using IOReturn=int;
using OSObject=int;
struct IOService;
using IOInterruptAction=void (*)(OSObject *,void *,IOService *,int);
enum {kIOReturnSuccess, kIOReturnNoInterrupt, kIOReturnNoResources, kIOInterruptTypeLevel,
      kIOInterruptTypeEdge, THREAD_CALL_PRIORITY_HIGH, THREAD_CALL_OPTIONS_ONCE};
struct IOService {
    void PMstop() {}
    virtual void stop(IOService *) {}
    virtual int getInterruptType(int,int *)=0;
    virtual int registerInterrupt(int,OSObject *,IOInterruptAction,void *)=0;
    virtual int unregisterInterrupt(int)=0;
    virtual int enableInterrupt(int)=0;
    virtual int disableInterrupt(int)=0;
};
using boolean_t=bool;
using IOInterruptState=bool;
using IOSimpleLock=std::mutex;
using thread_t=int *;
thread_t current_thread() { static thread_local int id; return &id; }
thread_local bool ints=true;
constexpr bool FALSE=false;
bool ml_set_interrupts_enabled(bool on) { bool prev=ints; ints=on; return prev; }
bool IOSimpleLockLockDisableInterrupt(IOSimpleLock *l) { l->lock(); return ml_set_interrupts_enabled(false); }
void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l,bool on) { l->unlock(); ints=on; }
uint32_t native_usb_stats[54],gNubReg,gNubEn,gNubDis,regs[0x8000/4];
struct { uint32_t *va; } gXhciRegs;
constexpr unsigned kIrq=165, kMillisecondScale=1;
bool masked=true, powered=true;
bool hostDomainOn() { return powered; }
void (*irq)(void *);
int armcpu_spi_attach(unsigned id,bool edge,void (*fn)(void *),void *,void *,void *) {
    assert(id==165 && !edge && !irq && ints); irq=fn; return 0;
}
void armcpu_spi_mask(unsigned id,bool mask) { assert(id==165); masked=mask; }
uint64_t now,deadline;
uint64_t mach_absolute_time() { return now; }
void clock_interval_to_deadline(unsigned ms,unsigned,uint64_t *d) { *d=now+ms; }
using thread_call_param_t=void *;
using thread_call_t=void (*)(void *,void *);
std::atomic<bool> running,waiting,waited,cancelling;
bool allocFail=true;
thread_call_t thread_call_allocate_with_options(thread_call_t fn,void *,int pri,int flags) {
    assert(ints && pri==THREAD_CALL_PRIORITY_HIGH && flags==THREAD_CALL_OPTIONS_ONCE);
    return allocFail ? nullptr : fn;
}
void thread_call_free(thread_call_t) { assert(false); }
void thread_call_enter_delayed(thread_call_t fn,uint64_t d) { assert(fn); deadline=d; }
void thread_call_cancel_wait(thread_call_t);
""" + nub + part(DWC, "void QcomDwc3Nub::pollSecondary(", "static void enterHost()") + r"""
void thread_call_cancel_wait(thread_call_t fn) {
    assert(ints && !gActiveNub && !gHostNub && masked && fn==gPollCall);
    deadline=0;
    cancelling=true;
    while (running) std::this_thread::yield();
    assert(!deadline);
}
void poll() {
    assert(deadline); now=deadline; deadline=0;
    running=true; gPollCall(nullptr,nullptr); running=false;
    assert(ints);
}
OSObject owners[3];
unsigned calls[3],order;
int block=-1;
void handler(OSObject *o,void *ctx,IOService *nub,int s) {
    assert(!ints && o==owners+s && ctx==&calls[s] && nub==gActiveNub);
    ++calls[s]; order=order*10+s+1;
    if (!s) assert(!nub->disableInterrupt(0)); // Level 回调同步屏蔽物理线
    if (s==block) {
        waiting=true;
        while (!waited && !cancelling) std::this_thread::yield();
    }
}
int main() {
    IOSimpleLock lock; gIrqLock=&lock;
    QcomDwc3Nub host,device;
    int type;
    auto reg=[](QcomDwc3Nub &n,int s) { return n.registerInterrupt(s,owners+s,handler,&calls[s]); };
    assert(!reg(device,0) && reg(device,1)==kIOReturnNoInterrupt && !gPollCall);
    assert(!device.enableInterrupt(0)); QcomDwc3Nub::route(&device);
    assert(!masked && !gHostNub); QcomDwc3Nub::route(nullptr);
    host.setHost(); QcomDwc3Nub::route(&host);
    assert(host.getInterruptType(0,nullptr)==kIOReturnNoInterrupt);
    assert(host.enableInterrupt(-1)==kIOReturnNoInterrupt && host.disableInterrupt(3)==kIOReturnNoInterrupt);
    assert(host.unregisterInterrupt(3)==kIOReturnNoInterrupt && reg(host,1)==kIOReturnNoResources);
    allocFail=false;
    for (int s=0;s<3;s++) {
        assert(!host.getInterruptType(s,&type) && type==(s ? kIOInterruptTypeEdge : kIOInterruptTypeLevel));
        assert(!reg(host,s) && reg(host,s)==kIOReturnNoResources);
        assert(!host.enableInterrupt(s) && !masked);
    }
    assert(deadline==4 && !xhciRuntimeOffset());
    gXhciRegs.va=regs;
    for (uint32_t off : {0u,31u,0x7fa0u,0xffffffe0u,0xffffffffu}) {
        regs[6]=off; assert(!xhciRuntimeOffset());
    }
    regs[6]=0x7f9f; assert(xhciRuntimeOffset()==0x7f80);
    ints=false; irq(nullptr); ints=true;
    assert(order==123 && masked && gSecCalls==2);
    assert(!host.disableInterrupt(1) && masked);
    poll(); assert(order==1233 && deadline==now+4 && gPolls==1);
    regs[0x7fc0/4]=2; deadline+=251; poll(); assert(deadline==now+20);
    for (unsigned off : {0x7fc0u,0x7fe0u}) {
        regs[off/4]=3; poll();
        assert(deadline==now+4 && (off==0x7fc0 ? gXhciIman1 : gXhciIman2)==3);
        regs[off/4]=0; deadline+=251; poll(); assert(deadline==now+20);
    }
    powered=false; unsigned count=gPolls; poll(); assert(gPolls==count && deadline);
    powered=true; assert(!host.enableInterrupt(0) && !host.enableInterrupt(1));
    // 轮询停在源 1：物理 IRQ 仍须处理源 0，不能重入源 1/2；注销须等待快照退出。
    block=1;
    std::thread worker(poll);
    while (!waiting) std::this_thread::yield();
    unsigned before=gSecCalls;
    ints=false; irq(nullptr); ints=true; assert(masked && gSecCalls==before);
    assert(!host.unregisterInterrupt(1)); worker.join();
    assert(waited && !gServing && gSecCalls==before+1);
    block=-1; poll(); assert(calls[1]==2);
    assert(!host.unregisterInterrupt(2)); poll(); assert(!deadline);
    // 在回调未返回时拔盘，取消后不能重排。切回 XDCI 也不能误派发。
    assert(!reg(host,2) && !host.enableInterrupt(2));
    block=2; waited=false; waiting=false;
    std::thread retiring(poll);
    while (!waiting) std::this_thread::yield();
    QcomDwc3Nub::route(nullptr); retiring.join();
    assert(cancelling && !deadline && !gServing);
    QcomDwc3Nub::route(&device); count=gSecCalls;
    gPollCall(nullptr,nullptr); assert(!deadline && gSecCalls==count);
    ints=false; irq(nullptr); ints=true; assert(masked && gSecCalls==count);
    QcomDwc3Nub::route(nullptr);
    QcomDwc3Nub next; next.setHost(); block=-1;
    assert(!reg(next,1) && !next.enableInterrupt(1) && !deadline);
    QcomDwc3Nub::route(&next); assert(deadline==now+4);
    poll(); assert(gSecCalls==count+1 && deadline);
    QcomDwc3Nub::route(nullptr); assert(!deadline);
}
"""
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "xhci"
            subprocess.run([CXX, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-pthread",
                            "-x", "c++", "-", "-o", exe], input=code, text=True, check=True)
            subprocess.run([exe], cwd=td, check=True, timeout=5)

    def test_iopm_workloop_queues(self):
        self.assertIn(WORKLOOP_PATCH, (ROOT / "patches/xnu/series").read_text().splitlines())
        active = workloop_source()
        self.assertIn("#include <ptrauth.h>", active)
        self.assertIn("defined(HAS_APPLE_PAC)", active)
        self.assertIn("__has_feature(ptrauth_member_function_pointer_type_discrimination)", active)
        self.assertIn("!__has_builtin(__builtin_load_member_function_pointer)", active)
        self.assertIn('__asm__("__ZN13IOEventSource12checkForWorkEv")', active)
        for obj in ("controlG", "inEventSource"):
            self.assertIn(f"ptrauth_strip(*(void *const *){obj}, ptrauth_key_asda)", active)
        for ptr in ("(const void *)baseCheckForWork", "ctlVt[i]", "ctlVt[slot]", "srcVt[slot]"):
            self.assertIn(f"ptrauth_strip({ptr}, ptrauth_key_asia)", active)
        self.assertIn("static int sCheckForWorkSlot = -1", active)
        self.assertIn("__atomic_load_n(&sCheckForWorkSlot", active)
        self.assertIn("__atomic_store_n(&sCheckForWorkSlot, slot", active)
        fallback = part(active, "} else {", "#else")
        self.assertIn("OSDynamicCast(IOInterruptEventSource, inEventSource)", fallback)
        for cls in ("IOPMRequestQueue", "IOPMWorkQueue", "IOPMCompletionQueue", "IOPMPowerStateQueue",
                    "AppleUSBHostRequestCompleter", "AppleUSBRequestCompleter", "IOTimerEventSource"):
            self.assertIn(f'inEventSource->metaCast("{cls}")', fallback)
        self.assertNotIn("-fno-ptrauth", active)
        self.assertNotIn("opd2404-pm-forced", DWC)

    @unittest.skipUnless(shutil.which(CXX), "需要 C++17 编译器")
    def test_workloop_check_for_work(self):
        active = workloop_source()
        flags = part(active, "if (IOEventSource::kPassive", "#if XNU_BOARD_OPD2404")
        compare = part(active, "constexpr int kScanSlots", "#else")
        code = r"""
#include <cassert>
#include <cstring>
struct IOEventSource {
    enum { kPassive = 1, kActive = 2 };
    const void **vt;
    const char *name;
    int flags = 0;
    bool metaCast(const char *type) const { return !strcmp(type, name); }
};
template<class T> struct OSBoundedArrayRef {
    T *data;
    int size;
    OSBoundedArrayRef(T *p, int n) : data(p), size(n) { assert(n <= 48); }
    T operator[](int i) const { assert(i >= 0 && i < size); return data[i]; }
};
#define OSDynamicCast(type, obj) (obj)->metaCast(#type)
int baseMethod, signedBase, overrideMethod;
const void *baseCheckForWork = &baseMethod;
enum { ptrauth_key_asda, ptrauth_key_asia };
const void *ptrauth_strip(const void *p, int key) {
    return key == ptrauth_key_asia && p == &signedBase ? &baseMethod : p;
}
bool performs(IOEventSource *controlG, IOEventSource *inEventSource) {
    bool result = true;
""" + flags + compare + r"""
    }
    return result;
}
int main(int argc, char **) {
    const void *ctl[48]{}, *src[48]{};
    IOEventSource gate{ctl, "IOCommandGate"}, event{src, "UnknownSource"};
    assert(performs(nullptr, &gate));
    assert(!performs(&gate, &event));
    event.name = "AppleUSBHostRequestCompleter";
    assert(performs(&gate, &event));  // 未找到槽位，走兜底
    int slot = argc == 1 ? 40 : 45;   // 26C62 实测槽位和模拟的不同布局
    ctl[slot] = &signedBase;
    src[slot] = &baseMethod;
    assert(!performs(&gate, &event)); // 兜底名单不能盖过槽位判定
    assert(!performs(&gate, &gate));
    event.name = "UnknownSource";
    src[slot] = &overrideMethod;
    assert(performs(&gate, &event));
    event.flags = IOEventSource::kPassive | IOEventSource::kActive;
    assert(!performs(&gate, &event));
    gate.flags = IOEventSource::kActive;
    assert(performs(&gate, &gate));
}
"""
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "workloop"
            subprocess.run([CXX, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-x", "c++", "-",
                            "-o", str(exe)], text=True, input=code, check=True)
            for args in ([], ["shifted"]):
                subprocess.run([str(exe), *args], cwd=td, check=True, timeout=5)

    @unittest.skipUnless(shutil.which(CXX), "需要 C++17 编译器")
    def test_root_ports_share_one_type_c_connector(self):
        code = r"""
#include <cassert>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
unsigned gHostBudgetMa=900;
struct OSNumber {
    uint32_t ma;
    uint64_t unsigned64BitValue() {return ma;}
};
using OSObject=OSNumber;
#define OSDynamicCast(type, v) static_cast<type *>(v)
#define OSSafeReleaseNULL(v) delete v
struct IOService {
    std::map<std::string,uint32_t> data, numbers;
    bool getProperty(const char *key) {return data.count(key) || numbers.count(key);}
    OSObject *copyProperty(const char *key) {
        return numbers.count(key) ? new OSNumber{numbers.at(key)} : nullptr;
    }
    void setProperty(const char *key, void *value, unsigned n) {
        assert(n==4);
        memcpy(&data[key],value,n);
    }
    void setProperty(const char *key, uint64_t value, unsigned n) {
        assert(n==32);
        numbers[key]=value;
    }
};
""" + part(DWC, "static void setHostProperties(IOService *service) {", "static bool gHostDriverReady") + r"""
int main() {
    IOService hs, ss;
    hs.numbers["kUSBWakePortCurrentLimit"]=500;
    hs.numbers["kUSBWakePowerSupply"]=500;
    ss.numbers["kUSBWakePortCurrentLimit"]=1500;
    ss.numbers["kUSBWakePowerSupply"]=1500;
    ss.numbers["kUSBWakeExtraCurrentLimit"]=500;
    ss.numbers["kUSBSleepPortCurrentLimit"]=500;
    ss.numbers["kUSBSleepPowerSupply"]=500;
    IOService empty;
    for (auto *port : {&hs,&ss,&empty}) {
        setHostProperties(port);
        assert(port->data.empty() && port->numbers.size()==5);
        const unsigned budget=port==&hs ? 500 : gHostBudgetMa;
        assert(port->numbers.at("kUSBWakePortCurrentLimit")==budget);
        assert(port->numbers.at("kUSBWakePowerSupply")==budget);
        assert(!port->numbers.at("kUSBWakeExtraCurrentLimit"));
        assert(!port->numbers.at("kUSBSleepPortCurrentLimit") && !port->numbers.at("kUSBSleepPowerSupply"));
    }
}
"""
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "ports"
            subprocess.run([CXX, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-x", "c++", "-", "-o", exe],
                           input=code, text=True, check=True)
            subprocess.run([exe], check=True, cwd=td)

    def test_host_power_and_abi(self):
        self.assertNotIn('"port-type"', DWC)
        self.assertNotIn('"port-number"', DWC)
        for name in ("xdci", "xhci"):
            spec = json.loads((ROOT / f"scripts/abi-26C62/usb-{name}-26C62.json").read_bytes())
            self.assertEqual(spec["kernelcache_sha256"], BOARD["kernel"]["prelink"]["kernelcache_sha256"])
        for prop in ("kUSBWakePortCurrentLimit", "kUSBWakePowerSupply", "kUSBSleepPowerSupply",
                     "OPD2404PoweredPorts", "OPD2404PowerErrors", "AppleUSBHostResources"):
            self.assertIn(f'"{prop}"', DWC)
        role = part(DWC, "static bool setCoreRole(", "static void followOrientation")
        self.assertLess(role.index("vbusOverride(false)"), role.index("repeater(true, role == kRoleHost)"))
        self.assertIn("opd2404_wcd_usb_host()", role)
        self.assertIn("repeater(true, false, true)", DWC)
        self.assertIn("probing || (status & kPadRepeaterOk) != 0", DWC)
        self.assertIn("if (!repeater(true, role == kRoleHost))", role)
        self.assertLess(DWC.index("setHostProperties(nub)"), DWC.index("nub->registerService()"))
        self.assertLess(DWC.index("setHostProperties(host)"), DWC.index("host->start(nub)"))
        self.assertIn("if (!depth) setHostProperties(svc)", DWC)
        self.assertIn("waitBits(irq,bit,bit,30)", DWC)
        self.assertIn("otgAck(s,false)", PMIC)
        self.assertIn("OPD2404RootPortPowerMask", DWC)
        self.assertIn("if (!gHostDriverReady)", DWC)
        self.assertIn("if (needBoost) battery.value[Online] = 0", PMIC)
