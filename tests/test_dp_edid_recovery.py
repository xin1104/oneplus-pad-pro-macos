# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the board's EDID, training, programming and publication paths against fake AUX/MMIO."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PACKAGE = ROOT / "package"


def section(source, start, end):
    i = source.index(start)
    return source[i:source.index(end, i)] + "\n"


def board():
    dp = (PACKAGE / "PadDp.cpp").read_text()
    ext = (PACKAGE / "PadExternalDisplay.cpp").read_text()
    stream_start = "uint32_t linkBudget(" if "uint32_t linkBudget(" in dp else "void dpProgramStream("
    clear = section(ext, "    void clearEdidProperties()", "    void updateChildEdid(") if "void clearEdidProperties(" in ext else ""
    return (
        section(dp, "constexpr uint32_t kDpMainlinkCtrl ", "struct RegPair")
        + section(dp, "static constexpr unsigned kMaxEdidBytes", "DpState gDp;")
        + "DpState gDp;\n"
        + STUBS
        + section(dp, "bool dpHardwareBlocked() {", "\n}") + "}\n"
        + section(dp, "bool dpReadEdidBlock(", "// Block E:")
        + section(dp, "uint8_t linkRateToBwCode(", "void dpCtrlSwReset()")
        + section(dp, stream_start, "// Forward declarations for Block G helpers")
        + section(dp, "uint32_t chooseLinkRateForMode(const PadDpTiming &m, uint8_t lanes, uint32_t maxRateKhz) {", "bool ensureMapped() {")
        + section(dp, "void dpTeardownLocked() {", "void dpRunStepLocked(")
        + section(dp, "void dpRunStepLocked(", "// Block H:")
        + section(dp, "void dpWorker(", "} // namespace")
        + section(dp, "void opd2404_dp_altmode_notify(", "int opd2404_dp_set_control(")
        + section(dp, "bool opd2404_dp_is_ready(", "void opd2404_dp_get_identity(")
        + section(dp, "uint32_t opd2404_dp_max_pclk_khz(", "bool opd2404_dp_audio_is_available(")
        + section(ext, "constexpr uint64_t kExtColorID ", "volatile uint32_t gExtStats")
        + OUTPUT + clear
        + section(ext, "bool publishEdidProperties()", "char mfg[4]")
        + "return true; }\n"
        + section(ext, "void handleHotplugOnGate(", "void publishOneLayer(")
        + section(ext, "IOReturn setDigitalOutMode(", "bool validateSwap(")
        + "};\n"
    )


STUBS = r"""
uint8_t fixture[512], offset, segment;
bool failRead, clockOk, ready, forceLow;
unsigned acceptRate, acceptLanes, pixelCalls, writes, trains, auxReads;
uint32_t sinkBw, sinkLanes;
bool dpI2cWriteByte(unsigned addr, uint8_t v, bool) {
    if (addr == 0x30) segment = v;
    else offset = v;
    return !failRead;
}
bool dpI2cReadChunk(unsigned, uint8_t *dst, unsigned len) {
    ++auxReads;
    memcpy(dst, fixture + 256 * segment + offset, len);
    return !failRead;
}
bool ensureMapped() { return true; }
bool wcdSetDpAuxSwitch(unsigned) { return true; }
bool dispccEnableAuxClk() { return true; }
void dpCtrlSwReset() {}
void dpCtrlConfigLink(unsigned) {}
uint32_t rd32(uintptr_t, unsigned) { return 0; }
void wr32(uintptr_t, unsigned, unsigned) { ++writes; }
void IODelay(unsigned) {}
bool waitMask(uintptr_t, unsigned, unsigned, unsigned, unsigned, unsigned) { return ready; }
bool phyAuxInit(bool, bool) { return true; }
void dpAuxEnable() {}
bool dpcdRead(unsigned addr, uint8_t *out, unsigned) {
    if (!addr) { out[1] = sinkBw; out[2] = sinkLanes; }
    return true;
}
bool dpTrainAt(uint32_t rate, uint8_t lanes, bool) {
    ++trains;
    const bool ok = rate <= acceptRate && lanes <= acceptLanes;
    if (ok) { gDp.linkRateKhz = forceLow ? 162000 : rate; gDp.linkLanes = forceLow ? 2 : lanes; }
    gDp.setTrained(ok);
    return ok;
}
bool dispccEnablePixelClk(unsigned, unsigned, uint32_t *, uint32_t *) {
    ++pixelCalls;
    return gDp.pixelClkOn = clockOk;
}
bool failStart, failStartOnce;
unsigned starts, stops;
bool dpDpuStartTestBarsLocked() { return false; }
bool dpcdWriteByte(unsigned, unsigned) { return true; }
bool dpDpuStartLocked(const PadDpTiming &m, uint32_t, uint32_t, bool) {
    ++starts;
    const bool dropOnce = failStartOnce;
    failStartOnce = false;
    if (dropOnce) {
        gDp.dpuActive = false;
        gDp.setTrained(false);
        return false;
    }
    const bool ok = !failStart && (gDp.trained ? opd2404_dp_set_mode(&m, false) : dpTrainAt(gDp.linkRateKhz, gDp.linkLanes, false) && opd2404_dp_set_mode(&m, false));
    if (ok) gDp.dpuActive = true;
    return ok;
}
bool opd2404_dp_is_active(void) { return gDp.trained && gDp.dpuActive; }
bool opd2404_dp_dpu_start(const PadDpTiming *m, uint32_t iova, uint32_t stride) {
    return dpDpuStartLocked(*m,iova,stride,!iova);
}
void opd2404_dp_dpu_stop() { ++stops; }
bool sleeping, refreshing;
bool opd2404_usb_port_ready() { return !refreshing; }
bool opd2404_system_sleep_in_progress() { return sleeping; }
bool opd2404_audio_dp_quiesce(bool) { return true; }
void dpDpuStopLocked() { gDp.dpuActive = false; }
void dpCtrlMainlinkDisable() {}
void dispccDisableLinkClks() {}
void phyPowerOff(bool) {}
void qcom_qmp_set_dp_mode(bool, bool, bool) {}
void nanoseconds_to_absolutetime(uint64_t t, uint64_t *v) { *v = t; }
using wait_result_t = int;
uint32_t native_ufs_dpu_state __attribute__((weak)) = 1u << 31;
int opd2404_ext_display_attach() { return 0; }
struct EndPoll {};
void IOSleep(unsigned ms) { if (ms==250) throw EndPoll{}; }
"""

OUTPUT = r"""
using IOReturn = int;
constexpr int kIOReturnSuccess = 0, kIOReturnNotReady = 1, kIOReturnBadArgument = 2;
uint32_t gExtStats[12];
struct OriginalLegacySwapRequest {};
struct Timer { void cancelTimeout() {} };
struct IOMobileFramebufferLegacy {
    virtual IOReturn setDigitalOutMode(uint32_t, uint32_t) = 0;
    void completeCurrentSwap() {}
};
void native_legacy_hotplug_notify(void *, int) {}
void native_legacy_set_refresh_properties(void *) {}
struct Properties {
    unsigned removed = 0;
    void removeProperty(const char *key) {
        const char *names[] = {"DisplayAttributes","TimingElements","NativeDisplayEDID",
                               "IODisplayEDID","DisplayVendorID","DisplayProductID"};
        for (unsigned i = 0; i < 6; ++i) if (!strcmp(key,names[i])) removed |= 1u << i;
    }
};
struct Output : IOMobileFramebufferLegacy, Properties {
    PadDpTiming modes[kExtMaxModes]{}, activeMode{};
    unsigned modeCount{}, activeModeIdx{}, activeTimingID{}, activeWidth{}, activeHeight{}, vsyncHz{};
    uint64_t vsyncInterval{};
    uint32_t activeColorID{}, scratchIova{}, scratchStride{};
    bool connected{}, transferred{}, fenceCaptured{};
    int shownSlot = -1, pendingSlot = -1;
    const OriginalLegacySwapRequest *latchRequest{}, *fenceFor{};
    const void *fenceSlot{};  // borrowed direct slot cleared on a mode change or disconnect
    Timer *fenceTimer{}, *latchTimer{}, *vsyncFallbackTimer{};
    Properties *childDisplay{};
    void installBootDimensions(unsigned, unsigned) {}
    void setProperty(const char *, unsigned, unsigned) {}
    void announcePowered(bool) {}
    void armFallbackVsync() {}
    void kickSwapQueue() {}
    void releaseDirectSlots() {}
    bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *) { return false; }
    void removeValidated(const OriginalLegacySwapRequest *) {}
    bool ensureScratch(unsigned, unsigned) { return false; }
"""

PRELUDE = r"""
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include "PadDp.h"
#define IOLog(...) ((void)0)
using IOLock = int;
void IOLockLock(IOLock *) {}
void IOLockUnlock(IOLock *) {}
struct Region { uintptr_t va = 0; };
struct GeniI2c {};
struct IOBufferMemoryDescriptor {};
template<class T> using OSSharedPtr = T *;
constexpr uint32_t kDpHwVersion = 0, kQmpDpPhy = 0;
"""

CASES = r"""
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)
constexpr PadDpTiming modes[] = {
    {74250,1280,370,110,40,720,30,5,5,60,0,0,0},
    {148500,1920,280,88,44,1080,45,4,5,60,0,0,1},
    {241500,2560,160,48,32,1440,41,3,5,60,0,0,0},
    {594000,3840,560,176,88,2160,90,8,10,60,0,0,0}
};
void checksum() {
    for (int i = 0; i < 512; i += 128) {
        fixture[i+127] = 0;
        for (int j = 0; j < 127; ++j) fixture[i+127] -= fixture[i+j];
    }
}
void reset() {
    static int lock;
    gDp = {};
    gDp.lock = &lock;
    gDp.altMux = 2;
    sinkBw = 0x1e; sinkLanes = acceptLanes = 4; acceptRate = 810000;
    writes = trains = pixelCalls = segment = 0;
    forceLow = failStart = failRead = false;
    starts = stops = 0;
    ready = clockOk = true;
    memset(fixture, 0, sizeof(fixture));
    memset(fixture+1, 255, 6);
    fixture[8]=0x10; fixture[9]=0xac; fixture[10]=0x23; fixture[11]=1;
    fixture[18]=1; fixture[19]=4; fixture[20]=0x80; fixture[21]=61; fixture[22]=34;
    uint8_t dtd[]={0x02,0x3a,0x80,0x18,0x71,0x38,0x2d,0x40,0x58,0x2c,0x45,0,0,0,0,0,0,0x1e};
    memcpy(fixture+54,dtd,18);
    fixture[75]=0xfc; memcpy(fixture+77, "Monitor A", 9);
    fixture[126]=1;
    uint8_t cta[]={2,3,10,0x40,0x41,97,0x23,9,4,1};
    memcpy(fixture+128,cta,sizeof(cta));
    checksum();
}
bool clean() {
    PadDpTiming cur{};
    return !gDp.edidLen && !gDp.modeCount && !gDp.productId && !gDp.mfgId[0] &&
        !gDp.monName[0] && !gDp.widthCm && !gDp.heightCm && !gDp.audioBasic &&
        !gDp.audioEdidSupported && !gDp.audioLpcm48k && !gDp.audioSadCount && !gDp.audioMaxCh &&
        !opd2404_dp_get_active_mode(&cur) && !opd2404_dp_is_ready() && !gDp.activeMode.pixelClockKhz;
}
int recovery() {
    unsigned stale = 0, lostBase = 0;
    for (unsigned i = 0; i < 256; ++i) {
        reset();
        CHECK(readFullEdid() && gDp.audioSadCount && gDp.productId == 0x123);
        gDp.activeMode = modes[1]; gDp.setActiveModeValid(true); gDp.setTrained(true);
        fixture[i] ^= 1;
        if (i < 128) { CHECK(!readFullEdid()); stale += !clean(); }
        else lostBase += !readFullEdid() || gDp.edidLen != 128 || gDp.audioBasic ||
            gDp.audioEdidSupported || gDp.audioSadCount || gDp.modeCount != 1 ||
            gDp.modes[0].pixelClockKhz != 148500;
    }
    printf("128 bad base blocks, stale=%u; 128 bad extensions, lost/contaminated base=%u\n", stale,lostBase);
    CHECK(!stale && !lostBase);
    reset(); CHECK(readFullEdid()); failRead = true;
    CHECK(!readFullEdid() && clean());
    failRead = false; fixture[0] = 1; checksum();
    CHECK(!readFullEdid() && clean());
    reset(); CHECK(readFullEdid()); fixture[10]=0x11; fixture[126]=0;
    memset(fixture+54,0,72); checksum();
    CHECK(readFullEdid() && gDp.productId == 0x111 && !gDp.modeCount && !gDp.audioBasic && !gDp.monName[0]);
    dpTeardownLocked(); CHECK(clean());
    return 0;
}
int cta() {
    reset(); CHECK(readFullEdid());
    CHECK(gDp.modeCount == 2 && gDp.modes[1].pixelClockKhz == 594000 &&
          gDp.modes[1].hActive == 3840 && gDp.modes[1].refreshHz == 60);
    memset(fixture+54,0,72);
    uint8_t svds[] = {0x90,16,4,19,31,32,33,34,93,94,95,96,97,97,5,0xe1,118,0,255};
    fixture[130]=5+sizeof(svds); fixture[132]=0x40+sizeof(svds);
    memcpy(fixture+133,svds,sizeof(svds)); checksum();
    CHECK(readFullEdid() && gDp.modeCount == 12 && gDp.modes[0].preferred);
    for (auto tag : {0xe2,0x43,0x42}) {
        fixture[130]=7; fixture[132]=tag; fixture[133]=tag==0xe2?0xe:5; fixture[134]=tag==0x42?0xe1:97;
        checksum(); CHECK(readFullEdid() && !gDp.modeCount);
    }
    for (auto idx : {2,8,9,10,17}) {
        reset(); fixture[126] = 0;
        if (idx == 2) fixture[54+idx] |= 1;
        else fixture[54+idx] = idx == 17 ? 0x9e : 0;
        checksum(); CHECK(readFullEdid() && !gDp.modeCount);
    }
    return 0;
}
int matrix() {
    unsigned accepted=0, refused=0, over=0, absent=0, publicationErrors=0;
    for (auto lanes : {1,2,4}) for (auto rate : {162000,270000,540000,810000}) {
        uint64_t cap = uint64_t(rate)*lanes*1000/3150;
        for (int mask=0; mask<16; ++mask) {
            reset();
            gDp.linkLanes = lanes; gDp.linkRateKhz = rate; gDp.setTrained(true);
            unsigned fitting = 0;
            for (unsigned j=0; j<4; ++j) if (mask & (1<<j)) {
                addModeUnique(modes[j]); fitting += modes[j].pixelClockKhz <= cap;
            }
            PadDpTiming sel{};
            bool ok = pickBestModeForBudget(lanes,rate,&sel);
            if (ok) {
                ++accepted;
                over += sel.pixelClockKhz > cap;
                bool found=false;
                for (unsigned j=0; j<4; ++j) found |= (mask & (1<<j)) && modes[j].pixelClockKhz == sel.pixelClockKhz;
                absent += !found;
                gDp.activeMode = sel; gDp.setActiveModeValid(true);
            } else { ++refused; CHECK(!fitting); }
            Output o{};
            bool published = o.publishEdidProperties();
            publicationErrors += published != !!fitting || o.modeCount != fitting;
            for (unsigned j=0; j<o.modeCount; ++j) publicationErrors += o.modes[j].pixelClockKhz > cap;
        }
    }
    printf("192 budgets, accepted=%u refused=%u over=%u absent=%u publication errors=%u\n",
           accepted,refused,over,absent,publicationErrors);
    CHECK(accepted==138 && refused==54 && !over && !absent && !publicationErrors);
    return 0;
}
int publication() {
    for (bool active : {false,true}) {
        reset(); gDp.linkLanes = 2; gDp.linkRateKhz = 162000; gDp.setTrained(true);
        gDp.activeMode = modes[1]; gDp.setActiveModeValid(active);
        Output o{};
        CHECK(!o.publishEdidProperties() && !o.modeCount);
    }
    return 0;
}
int fallback() {
    reset(); acceptLanes = 2; acceptRate = 162000;
    dpBringUpLocked(false);
    CHECK(!pixelCalls && !writes && !opd2404_dp_is_ready() && !gDp.trained && gDp.stage < 0);
    reset(); failRead=true; dpBringUpLocked(false);
    CHECK(!pixelCalls && !writes && !trains && !opd2404_dp_is_ready());
    reset(); acceptLanes=2; acceptRate=162000; fixture[133]=4; checksum();
    dpBringUpLocked(false);
    CHECK(gDp.stage == 10 && gDp.activeMode.hActive == 1280 && pixelCalls==1);
    CHECK(opd2404_dp_max_pclk_khz() == 102857);
    Output o{}; CHECK(o.publishEdidProperties() && o.modeCount == 1 && o.activeWidth == 1280);
    for (unsigned code : {0u, 0xffu}) {
        reset(); sinkBw=code; dpBringUpLocked(false);
        CHECK(!trains && !pixelCalls && !opd2404_dp_is_ready());
    }
    reset(); forceLow=true; dpBringUpLocked(false);
    CHECK(trains && !pixelCalls && !writes && !gDp.trained && !opd2404_dp_is_ready());
    reset(); forceLow=true; fixture[133]=4; checksum(); dpBringUpLocked(false);
    CHECK(gDp.stage==10 && pixelCalls==1 && gDp.activeMode.pixelClockKhz==74250);
    reset(); clockOk=false; dpBringUpLocked(false);
    CHECK(!gDp.trained && !opd2404_dp_is_ready() && gDp.stage < 0);
    return 0;
}
int stream() {
    reset(); dpBringUpLocked(false);
    Output o{}; CHECK(o.publishEdidProperties() && o.modeCount==2);
    CHECK(opd2404_dp_set_mode(&modes[3], false) && gDp.activeMode.hActive==3840);
    gDp.linkLanes = 2; gDp.linkRateKhz = 162000;
    writes = pixelCalls = 0;
    CHECK(!opd2404_dp_set_mode(&modes[1],false) && !writes && !pixelCalls);
    gDp.linkRateKhz = 540000;
    auto forged = modes[1]; forged.hFrontPorch += 2;
    CHECK(!opd2404_dp_set_mode(&forged,false) && !writes && !pixelCalls);
    CHECK(opd2404_dp_set_mode(&modes[1],false) && pixelCalls == 1);
    return 0;
}
int hotplug() {
    reset();
    opd2404_dp_altmode_notify(0xff01,0,0,2,0,0,0x43,0);
    dpBringUpLocked(false);
    Output o{};
    Properties child;
    o.childDisplay = &child;
    o.handleHotplugOnGate(true);
    CHECK(o.connected && o.modeCount && o.activeWidth == 1920);
    // The worker can receive both notifications before it wakes.
    opd2404_dp_altmode_notify(0xff01,0,0,2,0,0,3,0);
    opd2404_dp_altmode_notify(0xff01,0,0,2,0,0,0x43,0);
    CHECK(clean() && !opd2404_dp_max_pclk_khz());
    o.handleHotplugOnGate(false);
    CHECK(!o.connected && !o.modeCount && !o.activeTimingID && !o.activeWidth);
    CHECK(o.removed == 7 && child.removed == 56);
    dpTeardownLocked();
    failRead = true; dpBringUpLocked(false); o.handleHotplugOnGate(true);
    CHECK(!o.connected && clean());
    failRead = false; fixture[10]=0x11; fixture[126]=0; checksum();
    dpBringUpLocked(false); o.handleHotplugOnGate(true);
    CHECK(o.connected && o.modeCount==1 && !gDp.audioBasic && gDp.productId==0x111);
    return 0;
}
int irq() {
    reset();
    opd2404_dp_altmode_notify(0xff01,0,0,2,0,0,0x43,0);
    dpBringUpLocked(false);
    gDp.phyAuxReady = gDp.dpuActive = true;
    unsigned disconnects=0;
    gDp.hotplugCtx = &disconnects;
    gDp.hotplugCb = [](bool on, void *ctx) { if (!on) ++*static_cast<unsigned *>(ctx); };
    auto irq = [] {
        opd2404_dp_altmode_notify(0xff01,0,0,2,0,0,0xc3,0);
        try { dpWorker(nullptr,0); } catch (EndPoll &) {}
    };
    irq();
    CHECK(!disconnects && opd2404_dp_is_ready());
    fixture[133]=4; checksum(); // Same product and base block, different CTA.
    const unsigned before=auxReads;
    sleeping=true;
    irq();
    CHECK(!disconnects && gDp.dirty && gDp.altHpdIrq && auxReads==before);
    sleeping=false; refreshing=true;
    try { dpWorker(nullptr,0); } catch (EndPoll &) {}
    CHECK(!disconnects && gDp.dirty && gDp.altHpdIrq && auxReads==before);
    printf("sleep_and_refresh_aux_reads=%u sticky_irq=%u\n",auxReads-before,unsigned(gDp.altHpdIrq));
    refreshing=false;
    try { dpWorker(nullptr,0); } catch (EndPoll &) {}
    CHECK(auxReads>before);
    CHECK(disconnects==1 && clean() && !gDp.dpuActive);
    dpBringUpLocked(false); gDp.phyAuxReady = gDp.dpuActive = true;
    failRead=true; irq();
    CHECK(disconnects==2 && clean());
    return 0;
}
int switches() {
    reset(); dpBringUpLocked(false);
    Output o{};
    o.handleHotplugOnGate(true);
    CHECK(o.connected && o.activeWidth==1920 && starts==1);
    gDp.linkRateKhz=270000;
    CHECK(o.setDigitalOutMode(200,2001)!=0 && o.activeWidth==1920 && starts==1 && !stops);
    gDp.linkRateKhz=540000;
    CHECK(!o.setDigitalOutMode(200,2001) && o.activeWidth==3840 && starts==2);
    // Single-failure modeset that drops gDp.trained must STILL roll back via canRollbackRetrain.
    failStartOnce=true;
    CHECK(o.setDigitalOutMode(200,2000)!=0 && o.connected && o.activeWidth==3840 && starts==4);
    failStart=true;
    CHECK(o.setDigitalOutMode(200,2000)!=0 && !o.connected && !o.modeCount && !o.activeTimingID);
    const unsigned afterFail = starts;
    CHECK(o.setDigitalOutMode(200,2000)!=0 && starts==afterFail);
    return 0;
}
int diagnostics() {
    reset();
    // A 1-lane HBR3 link carries 1440p60 but HBR2 cannot. Keep both the
    // active mode and the published alternatives safe during a forced test.
    sinkLanes=1; dpBringUpLocked(false);
    addModeUnique(modes[2]);
    gDp.linkRateKhz = 810000;
    writes = pixelCalls = trains = 0;
    dpRunStepLocked(31);
    CHECK(gDp.stage < 0 && !writes && !pixelCalls && !trains && gDp.linkRateKhz == 810000);
    CHECK(opd2404_dp_set_mode(&modes[2],false));
    writes = pixelCalls = 0;
    dpRunStepLocked(31);
    CHECK(gDp.stage < 0 && !writes && !pixelCalls && !trains && gDp.linkRateKhz == 810000);
    reset(); sinkLanes=2; acceptLanes=2; sinkBw=0x1e;
    fixture[133]=95; checksum(); dpBringUpLocked(false);
    CHECK(opd2404_dp_set_mode(&gDp.modes[1],false));
    gDp.linkLanes=1; gDp.linkRateKhz=162000; writes = pixelCalls = 0;
    dpRunStepLocked(15);
    CHECK(!writes && !pixelCalls && gDp.stage < 0);
    reset(); gDp.dpcdOk = true; gDp.dpcd[1]=6; gDp.dpcd[2]=2; CHECK(readFullEdid());
    dpRunStepLocked(14);
    CHECK(gDp.stage < 0 && !gDp.trained && !writes && !pixelCalls);
    return 0;
}
int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (!strcmp(argv[1],"hotplug")) return hotplug();
    if (!strcmp(argv[1],"irq")) return irq();
    if (!strcmp(argv[1],"switches")) return switches();
    if (!strcmp(argv[1],"diagnostics")) return diagnostics();
    if (!strcmp(argv[1],"recovery")) return recovery();
    if (!strcmp(argv[1],"cta")) return cta();
    if (!strcmp(argv[1],"matrix")) return matrix();
    if (!strcmp(argv[1],"publication")) return publication();
    if (!strcmp(argv[1],"fallback")) return fallback();
    if (!strcmp(argv[1],"stream")) return stream();
    return 2;
}
"""


class DpEdidRecovery(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.exe = Path(tmp.name) / "probe"
        cxx = os.environ.get("CXX", "c++")
        flags = []
        if sys.platform == "darwin":
            flags += ["-isysroot", subprocess.check_output(["xcrun", "--show-sdk-path"], text=True).strip()]
        if os.environ.get("PAD_DP_SANITIZE"):
            flags += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
        subprocess.run([cxx, "-std=c++17", *flags, "-I", PACKAGE, "-x", "c++", "-", "-o", cls.exe],
                       input=PRELUDE + board() + CASES, text=True, check=True, timeout=60)

    def test_production_paths(self):
        for case in ("recovery", "cta", "matrix", "publication", "fallback", "stream", "hotplug", "irq", "switches", "diagnostics"):
            with self.subTest(case=case):
                result = subprocess.run([self.exe, case], text=True, capture_output=True, timeout=10)
                print(case, result.stdout.strip() or ("passed" if not result.returncode else "failed"), flush=True)
                self.assertEqual(result.returncode, 0, result.stderr)


if __name__ == "__main__":
    unittest.main()
