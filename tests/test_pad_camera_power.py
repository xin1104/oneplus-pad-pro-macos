# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise camera boot, RPMh votes and failure rollback without mapping hardware."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from tools.pad_sim import native
from tools.pad_sim.native import fixture, section

ROOT = Path(__file__).resolve().parents[1]
PACKAGE = Path(os.environ.get("PAD_CAMERA_PACKAGE", ROOT / "package"))

MOCK = r"""
#include "PadRpmhVote.h"
#include <condition_variable>
using IOSimpleLock = int;
using IOInterruptState = int;
static int mockLock;
static void ensureLocks();
int IOSimpleLockLockDisableInterrupt(int*) { return 0; }
void IOSimpleLockUnlockEnableInterrupt(int*, int) {}
namespace {
// @RPM@
static void ensureLocks() { gTableLock = &mockLock; }

IOLock lock;
bool mapOK=true, gdscOK=true, cciOK=true, usbActive=true;
unsigned calls, failCall, failRelease, failLdo, failOff, rails, gccWrites, mclks;
bool failMclk;
std::condition_variable resuming;
std::atomic<bool> waiting;
constexpr unsigned cam=OPD2404_RPMH_CLIENT_CAMERA, dpu=OPD2404_RPMH_CLIENT_DPU;
bool rpmhSend(unsigned n, const unsigned *a, const unsigned *v) {
    ++calls;
    for (unsigned i=0;i<n;++i) opd2404_rpmh_merge_write(cam,a[i],v[i]);
    if (failRelease && (v[0]==0 || v[0]==(1u<<30))) { --failRelease; return false; }
    return calls!=failCall;
}
bool loadCmdDb() { return true; }
bool mapWindow(Window &,uint64_t,uint32_t) { return mapOK; }
bool mapCameraGpios() { return true; }
// Distinct windows and posted status bits. MMIO outside a live domain fails
// the test even if the driver would otherwise see a plausible zero.
uint32_t cc[0x20000/4], gcc[0x30000/4], isp[0x2800/4], cp[0x1000/4];
bool deny, stuck, badReset, failCollapse, failRoot, badOn, faultRead;
unsigned badGate, pllStuck, resets, down, parkedRoots, lateAck;
bool powered;
bool coreReadZero, coreReadInvalid;
unsigned failEnable, mmuDrop, cancelCount;
bool isRoot(unsigned off) {
    constexpr unsigned roots[]={kCamSlowAhbRcg,kCamFastAhbRcg,kCamXoRcg,kCamNocAxiRtRcg,
        kCamCsidRcg,kCamIcpRcg,kCamCci0Rcg,kCamCphyRxRcg,kCamCsi1TimerRcg,kCamCsi4TimerRcg,
        kCamIfeLiteRcg,kCamIfeLiteCsidRcg,kCamMclk1Rcg,kCamMclk4Rcg};
    for (unsigned root : roots) if (off==root) return true;
    return false;
}
bool isBranch(unsigned off) {
    constexpr unsigned branches[]={kCamCpasAhbCbcr,kCamCpasFastAhbCb,kCamCci0Cbcr,
        kCamIcpAhbCbcr,kCamIcpCbcr,kCamCsidCbcr,kCamQdssDebugXoCb,
        kCamNocAxiRtCbcr,kCamNocAxiNrtCbcr,kCamNocDcdXoCbcr,kCamNocXoCbcr,
        kCamCsi1TimerCbcr,kCamCsi4TimerCbcr,kCamCsiphy1Cbcr,kCamCsiphy4Cbcr,
        kCamCpasIfeLiteCb,kCamIfeLiteCbcr,kCamIfeLiteAhbCb,kCamIfeLiteCphyCb,
        kCamIfeLiteCsidCb,kCamMclk1Cbcr,kCamMclk4Cbcr};
    for (unsigned branch : branches) if (off==branch) return true;
    return false;
}
struct PadPlatformResource { enum { AppsSmmu }; };
struct PadPlatformGuard { explicit PadPlatformGuard(int) {} operator bool() const { return true; } };
uint32_t mmu[0x10000/4], mmuWrites;
uint32_t rd(const Window &w,uint32_t off) {
    if (&w==&gCam.smmu) {
        if (off==0x20) return (1u<<30)|8;
        if (off==0x24) return 4;
        if (off==0x28) return 1u<<12;
        return mmu[off/4];
    }
    if (&w==&gCam.gcc) return gcc[off/4];
    if (&w==&gCam.camcc) {
        if (off==kCamCoreAhbCbcr && coreReadInvalid) return UINT32_MAX;
        if (off==kCamCoreAhbCbcr && coreReadZero) return 0;
        if (faultRead && off==kCamTitanTopGdscr+4) return UINT32_MAX;
        return cc[off/4];
    }
    if (&w==&gCam.cpas || &w==&gCam.ifeLite0 || &w==&gCam.cci0) {
        CHECK(powered && (cc[kCamCoreAhbCbcr/4]&1) && (cc[kCamCpasAhbCbcr/4]&1));
        if (&w==&gCam.cpas) {
            CHECK(cc[kCamIcpCbcr/4]&1);
            if (off==0x60 && lateAck && !cp[0x5c/4] && !--lateAck) cp[0x60/4]=0;
            return cp[off/4];
        }
        if (&w==&gCam.ifeLite0) {
            CHECK((cp[0x60/4]&3)==1 && (cc[kCamIfeLiteCbcr/4]&1));
            return isp[off/4];
        }
    }
    return 1;
}
void wr(const Window &w,unsigned off,unsigned v) {
    if (&w==&gCam.smmu) { if (mmuDrop!=off) mmu[off/4]=v; ++mmuWrites; return; }
    if (&w==&gCam.gcc) {
        ++gccWrites;
        gcc[off/4]=v;
    } else if (&w==&gCam.camcc) {
        if (off==kCamTitanTopGdscr) {
            if (v&1) {
                CHECK(!mclks && !(rails&~16u) && !(v&(1u<<11)));
                CHECK(!(cc[off/4]&(1u<<11))); // retention must already be disabled
                CHECK((cp[0x60/4]&3)==0 && !(cc[kCamIfeLiteCbcr/4]&1));
                CHECK((cc[kCamCoreAhbCbcr/4]&1) && (gcc[kGccCamHfAxi/4]&1));
                if (!failCollapse) { ++down; powered=false; }
            } else powered=gdscOK;
            cc[off/4+1]=powered ? (1u<<16) : (1u<<15);
            cc[off/4]=(v&0x7fffffff) | (powered ? 0x80000000u : 0u);
            return;
        }
        if (isRoot(off)) {
            // Hardware clears update only after the new source is latched.
            if ((v&1) && !powered) ++parkedRoots;
            if (!(failRoot && !powered)) v &= ~1u;
        } else if (off==kCamPll0+4 || off==kCamPll2+4) {
            if (v&1) cc[off/4-1]|=0x80000000;
            else cc[off/4-1]&=~0x80000000u;
        } else if (off==kCamPll0 || off==kCamPll2) {
            if (!powered && !(v&1)) {
                CHECK(parkedRoots>=13);
                if (pllStuck==off+1) return;
            }
            v=(v&0x7fffffff) | (cc[off/4]&0x80000000u);
        } else if (isBranch(off)) {
            if (badGate && off==badGate && !(v&1)) return;
            if (off==kCamMclk1Cbcr || off==kCamMclk4Cbcr) {
                unsigned bit=off==kCamMclk1Cbcr ? 1 : 2;
                if (v&1) mclks|=bit; else mclks&=~bit;
            } else if (!(v&1) && powered) CHECK((cp[0x60/4]&3)==0);
            bool running=(v&1) && off!=failEnable && !(off==kCamMclk1Cbcr && failMclk);
            // On the tablet QDSS XO reads 0x80000001 before TITAN_TOP is up.
            if (off==kCamQdssDebugXoCb && !powered) running=false;
            v=(v&0x7fffffff) | (running ? 0u : 0x80000000u);
        }
        cc[off/4]=v;
    } else if (&w==&gCam.cpas) {
        (void)rd(w,off);
        cp[off/4]=v;
        if (off==0x5c) {
            if (v) {
                ++cancelCount;
                cp[0x60/4]=badOn ? 0 : 1;
            }
            else {
                CHECK(!isp[0x500/4] && !isp[0x200/4] && !isp[0x204/4] && !isp[0x1400/4]);
                CHECK(resets>down);
                cp[0x60/4]=deny ? 2 : ((stuck || lateAck) ? 1 : 0);
            }
        }
    } else if (&w==&gCam.ifeLite0) {
        (void)rd(w,off);
        isp[off/4]=v;
        if (off==0x14 && v==1) isp[0x7c/4] &= ~isp[0x84/4];
        if (off==0x10 && v==2) {
            CHECK(isp[0xc/4]==0x11 && !(isp[0x7c/4]&1));
            ++resets;
            if (!badReset) isp[0x7c/4]|=1;
        }
    }
}
void upd(const Window &w,unsigned off,unsigned mask,unsigned value) {
    wr(w,off,(rd(w,off)&~mask)|(value&mask));
}
void IODelay(int) {}
// @CLOCKS@
void setPinMux(unsigned,unsigned,unsigned,unsigned,bool) {}
void setGpioOut(unsigned,bool) {}
bool cciReset() { return cciOK; }
void cciConfigureTiming(unsigned) {}
int cciRead16(unsigned,unsigned,unsigned,uint8_t *,unsigned,uint32_t *) { return 0; }
void afProbeAndInitLocked() {}
void torchProbeLocked() {}
// @SMMU@
uint8_t dma[2][10*1024*1024];
bool allocDmaBuffer() {
    for (int i=0;i<2;++i) {
        gCam.dmaVa[i]=dma[i];
        gCam.dmaPa[i]=(i+1)*0x1000000u;
    }
    return true;
}
void csiphyStart4LaneDphy(const Window &,uint8_t) { CHECK(powered && mclks==3); }
void csiphyStop(const Window &) { CHECK(powered); }
void cacheInvalidate(void *,size_t) { CHECK(powered); }
int cciWriteTable(unsigned,uint8_t,const CamRegWrite *,size_t) { return 0; }
void applySmartSensAe(bool,unsigned,uint8_t,uint32_t,uint32_t) {}
void thread_deallocate(thread_t) {}
void streamCaptureLoop(void*,int) {}
int kernel_thread_start(void (*)(void*,int),void*,thread_t*) { return KERN_SUCCESS; }
void IOSleep(unsigned) {
    if (gCam.streamStopReq) gCam.streamThreadExited=true;
}
bool IOLockTryLock(IOLock *l) { if (!l->try_lock()) return false; locked=true; return true; }
void IOLockWakeup(IOLock *,void *,bool) { resuming.notify_all(); }
constexpr int THREAD_UNINT=0;
void IOLockSleep(IOLock *l,void *,int) {
    std::unique_lock<std::mutex> guard(*l,std::adopt_lock);
    waiting=true;
    resuming.wait(guard);
    guard.release();
}
bool setVrmLdo(unsigned id,unsigned,bool on) {
    CHECK(id>=1 && id<=6);
    if (!on && failOff==id) return false;
    if (on) rails|=1u<<(id-1);
    else rails&=~(1u<<(id-1));
    return !(on && failLdo==id);
}
unsigned otherVote(unsigned a) { return (a>>16)==3 ? 2 : 0x60004001u; }
unsigned retained() {
    unsigned count=0;
    for (unsigned i=0;i<gTrackedCount;++i) {
        const auto &t=gTracked[i];
        CHECK(t.votes[dpu]==otherVote(t.addr));
        count+=t.lastAgg!=otherVote(t.addr);
    }
    return count;
}
"""

CASES = r"""
extern "C" bool opd2404_usb_active() { return usbActive; }
int main(int argc,char **argv) {
    CHECK(argc==2);
    gCam.lock=&lock;
    gStarted=2;
    for (unsigned i=0;i<4;++i) {
        gCam.arcAddr[i]=(i==3 ? 0x50104 : 0x30100+8*i);
        gCam.arcNom[i]=(i==3 ? 0x60080020 : 5);
        opd2404_rpmh_merge_write(dpu,gCam.arcAddr[i],otherVote(gCam.arcAddr[i]));
    }
    gCam.mm0Addr=0x50100;
    opd2404_rpmh_merge_write(dpu,gCam.mm0Addr,otherVote(gCam.mm0Addr));
    for (unsigned i=0;i<6;++i) gCam.ldoAddr[i]=i+1;
    const char *mode=argv[1];
    if (!strcmp(mode,"core-delay")) {
        // Model the write and its observation separately. MMIO behind
        // CORE_AHB still requires the actual request in the register file.
        coreReadZero=true;
        CHECK(bringUpSubsysForProbe() && powered && (cc[kCamCoreAhbCbcr/4]&1));
        coreReadInvalid=true;
        CHECK(!drainCameraLocked() && !resets);
        coreReadInvalid=false;
        cc[kCamSlowAhbRcg/4]=0x80000000u;
        CHECK(!drainCameraLocked() && !resets);
        cc[kCamSlowAhbRcg/4]=0;
        cc[kCamCpasAhbCbcr/4]=0x80000001u;
        CHECK(!drainCameraLocked() && !resets);
        cc[kCamCpasAhbCbcr/4]=1;
        CHECK(opd2404_camera_system_sleep(true) && !powered && !(cc[kCamCoreAhbCbcr/4]&1));
        CHECK(opd2404_camera_system_sleep(false));
        CHECK(bringUpSubsysForProbe() && powered && (cc[kCamCoreAhbCbcr/4]&1));
    } else if (!strcmp(mode,"qdss-domain")) {
        CHECK(bringUpSubsysForProbe() && powered && cc[kCamQdssDebugXoCb/4]==1);
        CHECK(opd2404_camera_system_sleep(true) && !powered);
        CHECK(opd2404_camera_system_sleep(false));
        failEnable=kCamQdssDebugXoCb;
        CHECK(!bringUpSubsysForProbe() && powered && gCam.err==-8);
        CHECK(!gCam.clocksInit && retained()==5);
        failEnable=0;
        CHECK(bringUpSubsysForProbe() && powered);
    } else if (!strcmp(mode,"gcc-halt")) {
        // 23927 reports this HALT bit even with both AXI requests latched.
        gcc[kGccCamHfAxi/4]=gcc[kGccCamSfAxi/4]=0x80200001u;
        CHECK(bringUpSubsysForProbe() && gCam.clocksInit && powered);
        CHECK(gCam.gccHfAxi==0x80200001u && gCam.gccSfAxi==0x80200001u);
        for (auto gate : {kGccCamHfAxi,kGccCamSfAxi}) {
            gcc[gate/4]=0x80200000u;
            CHECK(!drainCameraLocked() && powered);
            gcc[gate/4]=UINT32_MAX;
            CHECK(!drainCameraLocked() && powered);
            gcc[gate/4]=0x80200001u;
        }
        CHECK(opd2404_camera_system_sleep(true) && !powered && !retained());
        CHECK(opd2404_camera_system_sleep(false));
        CHECK(bringUpSubsysForProbe() && powered);
    } else if (!strcmp(mode,"map") || !strcmp(mode,"arc") || !strcmp(mode,"mm0")) {
        mapOK=strcmp(mode,"map");
        failCall=!strcmp(mode,"arc") ? 1 : !strcmp(mode,"mm0") ? 2 : 0;
        CHECK(!bringUpSubsysForProbe());
        fprintf(stderr,"%s: retained=%u gcc=%u\n",mode,retained(),gccWrites);
        CHECK(!retained() && !gccWrites);
        mapOK=true;
        failCall=0;
        CHECK(bringUpSubsysForProbe() && retained()==5 && gccWrites==6);
    } else if (!strcmp(mode,"sensors")) {
        for (unsigned id : {1u,2u,3u,4u,5u,6u}) {
            usbActive=false;
            failLdo=id;
            CHECK(!powerSensors(true,true));
            CHECK(!(rails & ~16u) && !mclks);
        }
        failLdo=0;
        usbActive=true;
        CHECK(powerSensors(true,true) && rails==63 && mclks==3);
        CHECK(powerSensors(false,true) && rails==16 && !mclks);
        usbActive=false;
        CHECK(powerSensors(true,true) && powerSensors(false,true) && rails==16);
        failMclk=true;
        CHECK(!powerSensors(true,true) && !mclks && rails==16);
        failMclk=false;
        CHECK(powerSensors(true,true));
        failOff=2;
        CHECK(!powerSensors(false,true) && rails==18);
        CHECK(!powerSensors(true,true));
        failOff=0;
        CHECK(powerSensors(true,true) && powerSensors(false,true) && rails==16);
    } else if (!strcmp(mode,"shared")) {
        // A USB init could have raised ldoi3 before its active flag changes.
        usbActive=false;
        CHECK(powerSensors(true,true) && powerSensors(false,true));
        CHECK(rails==16 && !mclks);
    } else if (!strcmp(mode,"boot")) {
        CHECK(bringUpSubsysForProbe());
        fprintf(stderr,"boot: retained=%u gcc=%u qch=%u mclk=%u ldo=%u\n",
                retained(),gccWrites,gCam.qchCtrl,mclks,rails);
        CHECK(gCam.clocksInit && gccWrites==6 && retained()==5 && !mclks && !rails);
#ifdef HAS_SLEEP
        CHECK(opd2404_camera_system_sleep(true));
        CHECK(!retained() && !powered && !gCam.clocksInit && !gCam.clocksTouched);
        fprintf(stderr, "boot after prepare: retained=%u gdsc_on=%u mclk=%u ldo=%u\n",
                retained(),unsigned(powered),mclks,rails);
        CHECK(opd2404_camera_system_sleep(false) && retained()==0);
#endif
    }
#ifdef HAS_SLEEP
    else if (!strcmp(mode,"defer")) {
        gStarted=1;
        CHECK(!opd2404_camera_system_sleep(true) && opd2404_camera_system_sleep(false));
        gStarted=2;
        gCam.torchChanEn=1;
        CHECK(!opd2404_camera_system_sleep(true));
        gCam.torchChanEn=0;
        CHECK(opd2404_camera_system_sleep(true));
        std::thread probe([] { CHECK(bringUpSubsysForProbe()); });
        while (!waiting.load()) std::this_thread::yield();
        CHECK(!calls && !gccWrites);
        CHECK(opd2404_camera_system_sleep(false));
        probe.join();
        CHECK(gccWrites && retained()==5 && opd2404_camera_system_sleep(true));
    } else if (!strcmp(mode,"rollback")) {
        mapOK=false; failRelease=2;
        CHECK(!bringUpSubsysForProbe());
        CHECK(!opd2404_camera_system_sleep(true));
        CHECK(opd2404_camera_system_sleep(false));
        CHECK(opd2404_camera_system_sleep(true) && !retained());
        unsigned old=calls;
        CHECK(opd2404_camera_system_sleep(true) && calls==old);
        CHECK(opd2404_camera_system_sleep(false) && opd2404_camera_system_sleep(false));
        mapOK=true;
        CHECK(bringUpSubsysForProbe() && retained()==5);
    } else if (!strcmp(mode,"pm")) {
        CHECK(bringUpSubsysForProbe());
        gCam.frontPresent=gCam.rearPresent=true;
        pm::gRtcAvailable=pm::mayPark=true;
        pm::commands=2;
        pm::opd2404_sleep_ready=1;
        for (unsigned n=0;n<12;++n) {
            // Only the first sleep is probe-only. Next pass reopens a real
            // stream through the production configuration/close path.
            if (n) {
                CHECK(!opd2404_camera_stream_open(n%2) && gCam.streamActive && powered);
                pm::notify(pm::kIOMessageSystemWillSleep);
                CHECK(!pm::gClientsReady && powered && gCam.streamActive);
                pm::notify(pm::kIOMessageSystemWillNotSleep);
                opd2404_camera_stream_close(n%2);
                CHECK(!gCam.streamActive && !mclks);
            }
            pm::veto=(n%3==1) ? 'A' : 0;
            pm::notify(pm::kIOMessageSystemWillSleep);
            CHECK(!powered && !retained());
            if (pm::veto) {
                CHECK(!pm::gClientsReady && !gCam.sleepPrepared);
                pm::notify(pm::kIOMessageSystemWillNotSleep);
                pm::veto=0;
                pm::notify(pm::kIOMessageSystemWillSleep);
            }
            CHECK(gCam.sleepPrepared && pm::gClientsReady);
            CHECK(opd2404_camera_stream_open(0)==EBUSY);
            pm::sleepPrepare();
            CHECK(pm::opd2404_sleep_can_collapse());
            pm::sleepRestore();
            pm::notify(n%2 ? pm::kIOMessageSystemWillNotSleep : pm::kIOMessageSystemHasPoweredOn);
            CHECK(!pm::gSystemSleeping && !gCam.sleepPrepared && !powered && !retained());
        }
        CHECK(pm::parks==12 && pm::unparks==12 && down==12 && rails==16);
        fprintf(stderr,"PM: 12 parks, 12 restores, 11 stream vetoes, 4 audio cancellations, retained=%u shared=%u\n", retained(), rails);
    } else if (!strcmp(mode,"rearm")) {
        CHECK(bringUpSubsysForProbe() && opd2404_camera_system_sleep(true));
        CHECK(opd2404_camera_system_sleep(false));
        failEnable=kCamIcpCbcr;
        CHECK(!ensureSubsysReady() && !gCam.clocksInit && retained()==5);
        CHECK(!opd2404_camera_system_sleep(true));
        failEnable=0;
        CHECK(ensureSubsysReady() && gCam.clocksInit);
        failLdo=5; // shared 1.2 V supply was attempted but not confirmed
        CHECK(!powerSensors(true,true) && !opd2404_camera_system_sleep(true));
        failLdo=0;
        CHECK(powerSensors(true,true) && powerSensors(false,true));
        CHECK(opd2404_camera_system_sleep(true) && rails==16 && !retained());
    } else if (!strcmp(mode,"retry")) {
        CHECK(bringUpSubsysForProbe());
        deny=true;
        CHECK(!opd2404_camera_system_sleep(true) && powered && cancelCount==2);
        deny=false;
        badGate=kCamCci0Cbcr;
        CHECK(!opd2404_camera_system_sleep(true) && powered && retained()==5);
        badGate=0;
        failCollapse=true;
        CHECK(!opd2404_camera_system_sleep(true) && powered && retained()==5);
        failCollapse=false;
        failRoot=true;
        CHECK(!opd2404_camera_system_sleep(true) && !powered && retained()==5);
        failRoot=false;
        failRelease=1;
        CHECK(!opd2404_camera_system_sleep(true) && !powered && gCam.votesPending);
        CHECK(opd2404_camera_system_sleep(true) && !retained() && down==1 && resets==2);
        CHECK(opd2404_camera_system_sleep(false));
        CHECK(bringUpSubsysForProbe() && retained()==5);
    } else if (!strcmp(mode,"smmu")) {
        CHECK(bringUpSubsysForProbe() && gCam.smmuReady);
        const unsigned bank=gCam.smmuBank, first=mmuWrites;
        for (int i=0;i<64;++i) {
            CHECK(opd2404_camera_system_sleep(true) && !gCam.smmuReady);
            CHECK(opd2404_camera_system_sleep(false));
            CHECK(setupCamSmmu() && gCam.smmuBank==bank && mmuWrites==first);
            CHECK(ensureSubsysReady() && powered);
        }
        CHECK(opd2404_camera_system_sleep(true) && opd2404_camera_system_sleep(false));
        memset(mmu,0,sizeof(mmu));
        CHECK(setupCamSmmu() && gCam.smmuBank==bank && mmuWrites==first*2);
        gCam.smmuReady=false;
        mmu[0x800/4]=0;
        CHECK(setupCamSmmu() && mmuWrites==first*2+2);
        const unsigned writes=mmuWrites;
        gCam.smmuReady=false;
        mmu[0xc00/4]=bank+1;
        CHECK(!setupCamSmmu() && mmuWrites==writes);
        mmu[0xc00/4]=bank;
        mmu[0x808/4]=0x80001234;
        mmu[0xc08/4]=bank;
        CHECK(!setupCamSmmu() && mmuWrites==writes);
        mmu[0x808/4]=0;
        mmu[0x1000/4+bank]=0x12340000;
        CHECK(!setupCamSmmu() && mmuWrites==writes);
        mmu[0x1000/4+bank]=0x10000;
        CHECK(setupCamSmmu() && mmuWrites==writes);
        gCam.smmuReady=false;
        mmu[0x800/4]=0;
        mmuDrop=0x800;
        CHECK(!setupCamSmmu() && !gCam.smmuReady);
        mmuDrop=0;
        CHECK(setupCamSmmu() && gCam.smmuReady && gCam.smmuBank==bank);
    } else if (!strcmp(mode,"cycles")) {
        CHECK(bringUpSubsysForProbe());
        for (unsigned i=0;i<32;++i) {
            CHECK(powered && gCam.clocksInit && retained()==5);
            if (i%2) {
                CHECK(powerSensors(true,true) && powerSensors(false,true));
                CHECK(rails==16);
            }
            lateAck=3;
            CHECK(opd2404_camera_system_sleep(true));
            CHECK(!powered && !retained() && !gCam.clocksInit && !gCam.clocksTouched);
            CHECK(!gCam.smmuReady && !mclks && rails==(i ? 16u : 0u));
            CHECK((gcc[kGccCamXo/4]&1) && (gcc[kGccCamAhb/4]&1));
            CHECK((cc[kCamDrvXoCb/4]&1) && (cc[kCamDrvAhbCb/4]&1) && (cc[kCamGdscClkCbcr/4]&1));
            CHECK(!(gcc[kGccCamHfAxi/4]&1) && !(gcc[kGccCamSfAxi/4]&1));
            unsigned last=calls;
            CHECK(!ensureSubsysReady() && opd2404_camera_system_sleep(true) && calls==last);
            CHECK(opd2404_camera_system_sleep(false) && opd2404_camera_system_sleep(false));
            CHECK(calls==last && !powered);
            CHECK(bringUpSubsysForProbe());
        }
        CHECK(down==32);
        fprintf(stderr,"repeat: cycles=%u reopened=%u shared=%u\n",down,unsigned(powered),rails);
    } else if (!strcmp(mode,"busy")) {
        CHECK(bringUpSubsysForProbe());
        for (bool *flag : {&gCam.streamActive,&gCam.streamReading,&gCam.streamClosing,
                           &gCam.streamFaulted,&gCam.sensorClocks,&gCam.torchUncertain}) {
            *flag=true;
            CHECK(!opd2404_camera_system_sleep(true) && !resets && retained()==5);
            *flag=false;
        }
        gCam.streamThreadExited=false;
        CHECK(!opd2404_camera_system_sleep(true));
        gCam.streamThreadExited=true;
        CHECK(opd2404_camera_system_sleep(true));
    } else if (!strcmp(mode,"badOn")) {
        badOn=true;
        CHECK(!bringUpSubsysForProbe() && !gCam.clocksInit);
        CHECK(!opd2404_camera_system_sleep(true) && retained()==5);
        badOn=false;
        CHECK(bringUpSubsysForProbe() && opd2404_camera_system_sleep(true));
    } else if (!strncmp(mode,"fault-",6)) {
        CHECK(bringUpSubsysForProbe());
        isp[0x7c/4]=1; // stale reset-done must be cleared before asking again
        const char *fault=mode+6;
        if (!strcmp(fault,"deny")) deny=true;
        else if (!strcmp(fault,"stuck")) stuck=true;
        else if (!strcmp(fault,"reset")) badReset=true;
        else if (!strcmp(fault,"power")) failCollapse=true;
        else if (!strcmp(fault,"read")) faultRead=true;
        else if (!strcmp(fault,"gate")) badGate=kCamCci0Cbcr;
        else if (!strcmp(fault,"root")) failRoot=true;
        else if (!strcmp(fault,"pll")) pllStuck=kCamPll0+1;
        else if (!strcmp(fault,"vote")) failRelease=1;
        else CHECK(false);
        CHECK(!opd2404_camera_system_sleep(true) && !gCam.sleepPrepared);
        if (!failRelease && strcmp(fault,"vote")) CHECK(retained()==5);
        if (deny || stuck || badReset || failCollapse || badGate) CHECK(powered);
        CHECK(opd2404_camera_system_sleep(false));
        deny=stuck=badReset=failCollapse=faultRead=failRoot=false;
        badGate=pllStuck=failRelease=0;
        CHECK(bringUpSubsysForProbe() && powered && retained()==5);
        CHECK(opd2404_camera_system_sleep(true) && !powered && !retained());
    } else if (!strcmp(mode,"clocks")) {
        gdscOK=false;
        CHECK(!bringUpSubsysForProbe() && gccWrites && !gCam.clocksInit);
        CHECK(!opd2404_camera_system_sleep(true) && retained()==5);
        CHECK(opd2404_camera_system_sleep(false));
        gdscOK=true;
        // Without reopening camera (no bringUpSubsysForProbe), a second sleep attempt MUST recover half-init and release all 5 votes.
        CHECK(opd2404_camera_system_sleep(true) && !powered && !retained());
        CHECK(opd2404_camera_system_sleep(false));
    }
#endif
    else { fprintf(stderr,"missing sleep hook or unknown scenario: %s\n",mode); CHECK(false); }
}
"""


def render():
    src = (PACKAGE / "PadCamera.cpp").read_text()
    rpm = (PACKAGE / "PadRpmhVote.cpp").read_text()
    merge = section(rpm, "constexpr unsigned kMaxTracked", "IOLock *gDbLock")
    merge += section(rpm, "static uint32_t mergeBcmLocked", 'extern "C" bool opd2404_rpmh_lookup')
    hook = 'extern "C" bool opd2404_camera_system_sleep('
    sleep = ("#define HAS_SLEEP 1\n" + section(src, hook, "\n}") + "\n}\n") if hook in src else ""
    # Use real prepare/restore callbacks and camera gate together. The other
    # clients and CPU power transition remain deterministic simulation inputs.
    pm = section(native.sleep(), "namespace pm {", "void transactions()") + "\n}\n"
    stub = "static bool opd2404_camera_system_sleep(bool b) { return action('C', b); }"
    if pm.count(stub) != 1:
        raise ValueError("camera callback not replaceable")
    pm = pm.replace(stub, "")
    stream = section(src, 'extern "C" bool opd2404_camera_is_present(', 'static bool streamMatchesLocked(')
    stream += section(src, 'extern "C" void opd2404_camera_stream_close(', 'extern "C" int opd2404_camera_capture_test(')
    mock = MOCK.replace("// @RPM@", merge)
    mock = mock.replace("// @SMMU@", section(src, "static bool setupCamSmmu()", "static bool allocDmaBuffer()"))
    mock = mock.replace("// @CLOCKS@", section(src, "static bool cbcrEnable(", "static bool mapCameraGpios("))
    return (fixture("test_camera_frame_ownership.py")["PREAMBLE"] + "#include <string>\n#include <cassert>\n"
            + section(src, "constexpr uint64_t kGccBase", "struct CsiphyReg")
            + section(src, "struct CaptureStats {", "static bool rpmhSend(")
            + mock
            + section(src, "static uint32_t cciWriteTable(", "static void csiphyStart4LaneDphy(").split(
                "return fails;\n}")[1]
            + section(src, "static bool bringUpSubsysForProbe(", "static void cameraWorker(")
            + sleep + stream + pm + CASES)


class CameraPower(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.exe = Path(tmp.name) / "power"
        flags = ["-std=c++17", "-pthread", "-O1", "-Wno-address", "-I", PACKAGE]
        if sys.platform == "darwin":
            flags += ["-isysroot", subprocess.check_output(["xcrun", "--show-sdk-path"], text=True).strip()]
        if os.environ.get("PAD_CAMERA_SANITIZE"):
            flags += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
        subprocess.run([os.environ.get("CXX", "c++"), *flags, "-x", "c++", "-", "-o", cls.exe],
                       input=render(), text=True, check=True)

    def test_camera_with_real_sleep_coordinator(self):
        subprocess.run([self.exe, "pm"],check=True,timeout=10)

    def test_gcc_axi_halt_is_not_a_gate_ack(self):
        subprocess.run([self.exe, "gcc-halt"],check=True,timeout=10)

    def test_qdss_requires_power_domain(self):
        subprocess.run([self.exe, "qdss-domain"],check=True,timeout=10)

    def test_core_ahb_zero_readback_requires_real_write(self):
        subprocess.run([self.exe, "core-delay"],check=True,timeout=10)

    def test_retained_and_lost_smmu(self):
        subprocess.run([self.exe, "smmu"],check=True,timeout=10)

    def test_collapse_and_reopen(self):
        for case in ("cycles","busy","badOn","rearm","retry"):
            with self.subTest(case=case):
                subprocess.run([self.exe,case],check=True,timeout=10)

    def test_failed_collapse_is_retryable(self):
        for fault in ("deny","stuck","reset","power","read","gate","root","pll","vote"):
            with self.subTest(fault=fault):
                subprocess.run([self.exe,"fault-"+fault],check=True,timeout=10)

    def test_camera_resources(self):
        for case in ("boot", "map", "arc", "mm0", "sensors", "shared", "rollback", "clocks", "defer"):
            with self.subTest(case=case):
                subprocess.run([self.exe, case], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
