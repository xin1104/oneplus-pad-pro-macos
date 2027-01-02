// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AdrenoHfi.h"
#include "PadA750HfiSource.h"
#include <cstdio>
#include <cstring>
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr,"%d: %s\n",__LINE__,#x); return 1; } } while (0)
static struct { AdrenoHfi hfi; } padA750GmuDevice;
alignas(4096) static uint32_t shared[4096];
constexpr int REG_GMU_GMU2HOST_INTR_INFO=1, REG_GMU_GMU2HOST_INTR_CLR=2, NSEC_PER_MSEC=1000000;
static uint64_t now;
static unsigned irq, clears;
static const char *scenario;
static bool test(const char *name) { return !std::strcmp(name,scenario); }
static void clock_interval_to_deadline(unsigned i,unsigned scale,uint64_t *d) { *d=now+uint64_t(i)*scale; }
static uint64_t mach_absolute_time() { return now; }
static bool padA750HfiHealthy() { return !test("unhealthy") || !now; }
static int padReadA750HfiCore(int, uint32_t &v) { v=irq; return 0; }
static int padWriteA750HfiCore(int, uint32_t v) { irq &= ~v; ++clears; return 0; }
static void publishAck() {
    auto *v=shared+6+12;
    auto *packet=shared+PAD_HFI_RING_DWORD_OFFSET+1024;
    packet[0]=test("corrupt") ? 0 : (1u<<16)|(3u<<8)|126;
    packet[1]=padA750GmuDevice.hfi.pending_header ^ (test("unrelated") ? 1u<<20 : 0);
    packet[2]=test("firmware") ? 9 : 0;
    v[11]=4;
}
static int notify(void *) {
    if (!test("early") && !test("absent") && !test("timeout") && !test("unhealthy")) publishAck();
    irq=test("irq") || test("early");
    return 0;
}
static void IODelay(unsigned us) { now+=1000*us; if (test("early") && now==30000) publishAck(); }
static void IOSleep(unsigned ms) { now+=ms*1000000; }
struct IOLock { bool held=false; };
static IOLock gate;
static IOLock *padEnsureA750HfiLock() { return &gate; }
static void IOLockLock(IOLock *g) { if(g->held) __builtin_trap(); g->held=true; }
static void IOLockUnlock(IOLock *g) { if(!g->held) __builtin_trap(); g->held=false; }
static uint32_t padA750HfiLastStatus, padA750HfiLastError, padA750HfiTimeouts, padA750HfiVoteResyncPending;
@EXCHANGE@
#include "PadA750DcvsSource.h"
constexpr unsigned padDdrLevels=10, padFullDdrKbps=66000000;
static uint32_t padGpuAverageBwState=2, padGpuAverageBwVotes, padBusAppliedMBps;
static uint32_t native_gpu_dcvs[16], padDcvsPeakMHz, padVoteAckWithoutIrq;
static uint32_t padVoteFirstFailure, padVoteFirstFwError;
static unsigned ShengGmuPerfVote(unsigned level, unsigned *bw) { *bw=3; return level; }
static uint64_t padDcvsHfiTotalSent;
static uint32_t padDcvsLastFailStage, padDcvsLastFailLevel, padDcvsLastFailBusVote, padDcvsLastFailStatus, padDcvsLastFailError;
@VOTE@
int main(int argc, char **argv) {
    CHECK(argc==2);
    scenario=argv[1];
    auto &hfi=padA750GmuDevice.hfi;
    CHECK(AdrenoHfiInitializeStopped(&hfi,shared,sizeof(shared),4096,nullptr,notify)==AdrenoHfiSuccess);
    uint32_t header=0,error=0,vote[3]={1,6,3};
    if (test("runtime")) {
        CHECK(padGpuVote(6,2000));
        CHECK(padVoteAckWithoutIrq==1 && !padVoteFirstFailure && !hfi.pending_header);
        CHECK(native_gpu_dcvs[1]==6 && padDcvsPeakMHz==578 && padBusAppliedMBps==2000);
        return 0;
    }
    if (test("timeout")) {
        CHECK(!padGpuVote(6,2000) && !hfi.pending_header && padA750HfiVoteResyncPending && !gate.held);
        CHECK(padA750HfiTimeouts==1 && padDcvsLastFailStage==3);
        scenario="firmware";
        CHECK(!padGpuVote(6,0) && padVoteFirstFailure==AdrenoHfiTimeout && !padVoteFirstFwError);
        CHECK(padDcvsLastFailError==9 && !gate.held);
        CHECK(!native_gpu_dcvs[1] && !padBusAppliedMBps && !padVoteAckWithoutIrq);
        return 0;
    }
    uint32_t recovered=0;
    auto rc=padA750HfiExchange(test("other")?11:30,vote,3,header,error,nullptr,
                                 test("startup") ? nullptr : &recovered);
    CHECK(!gate.held);
    CHECK(recovered==unsigned(test("early") || test("lost")));
    CHECK(clears==unsigned(test("irq") || test("early")));
    if (test("corrupt")) CHECK(rc==AdrenoHfiCorrupt && hfi.poisoned);
    else if (test("firmware")) CHECK(rc==AdrenoHfiFirmwareError && error==9 && !hfi.poisoned && !hfi.pending_header);
    else if (test("unhealthy")) CHECK(rc==AdrenoHfiWaitError && hfi.pending_header);
    else if (test("absent") || test("unrelated")) {
        CHECK(rc==AdrenoHfiTimeout && !hfi.pending_header && padA750HfiVoteResyncPending);
        CHECK(padA750HfiTimeouts==1 && !native_gpu_dcvs[1]);
    } else {
        CHECK(rc==AdrenoHfiSuccess && !error && !hfi.pending_header);
        CHECK(now<=300000 && shared[6+12+10]==4);
    }
}
