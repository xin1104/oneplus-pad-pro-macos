// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad Pro (OPD2404) macOS 27.3 software AWDL (awdl0) kernel glue:
//   - Attaches to ShengEthernet's awdl0 virtual NIC (boot-arg awdl=1)
//   - Bridges Apple80211 AWDL IOCTLs, IOUC 64 KiB event pipe, and BSD mbuf TX/RX
//     to WCN7850 PCIe vdev 1 (ath12k_awdl.c)
//   - Injects IPv6 ND6ALT neighbors via ifnet_notice_node_presence/absence() lock-free
//   - Quiesces on the same worker that tears down en0 before PCIe suspend
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kern_event.h>
#include <sys/kpi_mbuf.h>
#include <sys/systm.h>
#include <net/kpi_interface.h>
#include <net/if_dl.h>
#include <net/if_types.h>
extern "C" {
#include <net/bpf.h>
}
#include <stdint.h>
#include <string.h>

#include "PadWifiAwdlBridge.h"
#include "PadWifiAwdlCore.h"
#include "PadAwdlProto.h"

#define OPD_AWDL_SIOCSA80211 0x802869c8UL
#define OPD_AWDL_SIOCGA80211 0xc02869c9UL

extern "C" {
void sheng_wifi_wake(void);
void opd2404_wifi_country(char cc[3]);
int  opd2404_wifi_get_ready(void) __attribute__((weak_import));
int  opd2404_awdl_kev_post(struct kev_msg *) __asm__("_kev_post_msg");
// KERNEL_PRIVATE declarations in <net/kpi_interface.h>.
errno_t ifnet_notice_node_presence(ifnet_t ifp, struct sockaddr *sa, int32_t rssi, int lqm, int npm,
                                   u_int8_t srvinfo[48]);
errno_t ifnet_notice_node_absence(ifnet_t ifp, struct sockaddr *sa);
}

namespace {

struct apple80211req_awdl {
    char        req_if_name[16];
    int32_t     req_type;
    int32_t     req_val;
    uint32_t    req_len;
    uint32_t    req_kernel;
    user_addr_t req_data;
};
static_assert(sizeof(apple80211req_awdl) == 40 && __builtin_offsetof(apple80211req_awdl, req_data) == 32,
              "apple80211req layout");

IOLock *gAwdlLock = nullptr;
bool gAwdlStarted = false;
bool started() { return __atomic_load_n(&gAwdlStarted, __ATOMIC_ACQUIRE); }
sheng_awdl_ioctl_state *gAwdlState = nullptr;
// Lock ordering: gAwdlNodeLock may be taken while gAwdlLock is held, never reverse;
// NEVER hold either lock across ifnet_notice_node_presence/absence().
IOLock *gAwdlNodeLock = nullptr;
sheng_awdl_nodes *gAwdlNodes = nullptr;
uint32_t gAwdlTxCount = 0u, gAwdlTxDrop = 0u, gAwdlRxCount = 0u, gAwdlRxDrop = 0u;
uint32_t gAwdlAfRxCount = 0u, gAwdlAfRxDrop = 0u;

void postAwdlEvent(void *, uint32_t code, const void *payload, size_t length) {
    if (code != SHENG_A80211_EV_AWDL_AF_RX) {
        char name[16] = "awdl0";
        struct kev_msg msg;
        memset(&msg, 0, sizeof(msg));
        msg.vendor_code = KEV_VENDOR_APPLE;
        msg.kev_class = 6;
        msg.kev_subclass = 1;
        msg.event_code = code;
        msg.dv[0].data_length = sizeof(name);
        msg.dv[0].data_ptr = name;
        if (payload && length > 0u) {
            msg.dv[1].data_length = static_cast<uint32_t>(length);
            msg.dv[1].data_ptr = const_cast<void *>(payload);
        }
        (void)opd2404_awdl_kev_post(&msg);
    }
    opd2404_ethernet_awdl_post_event(code, payload, length);
}

// The control plane writes intent under gAwdlLock. Only the station's
// wireless worker enters ath12k, including on sleep, channel or MAC changes.
// WMI/DP can re-enter during a completion wait. Never take gAwdlLock there.
using namespace opd2404_awdl;
constexpr unsigned kQueueSlots = 32;
constexpr unsigned kFrameBytes = 4096;
// Bound RX aggregates separately. TX and management frames retain their existing limit.
constexpr unsigned kRxAggregateBytes = 8192;
enum class FrameKind : uint8_t { Ethernet, Action, Presence };
template<unsigned Capacity> struct RadioFrame {
    uint64_t ticks;
    uint32_t len, freq;
    int rssi;
    FrameKind kind;
    uint8_t dst[6];
    uint8_t bytes[Capacity];
};
using Frame = RadioFrame<kFrameBytes>;
using RxFrame = RadioFrame<kRxAggregateBytes>;
template<class Item> struct FrameQueue {
    unsigned head, count;
    Item slots[kQueueSlots];
    Item *reserve() {
        return count == kQueueSlots ? nullptr : &slots[(head + count++) % kQueueSlots];
    }
    void pop(Item &out) {
        memcpy(&out, &slots[head], offsetof(Item, bytes) + slots[head].len);
        head = (head + 1u) % kQueueSlots;
        --count;
    }
};
struct RadioBuffers {
    FrameQueue<RxFrame> rx;
    FrameQueue<Frame> tx;
    RxFrame rxScratch;
    Frame scratch;
    uint8_t raw[kFrameBytes], eth[1518];
    uint8_t queuedTlvs[SHENG_AWDL_MIF_SVC_TLVS_MAX], tlvs[SHENG_AWDL_MIF_SVC_TLVS_MAX];
    size_t queuedLen, tlvLen;
    opd_awdl_status status;
    char country[3];
};
RadioBuffers *gRadio;
IOSimpleLock *gRxLock;
bool gRxOpen, gDesired, gRunning;
bool radioWanted() { return __atomic_load_n(&gDesired, __ATOMIC_ACQUIRE); }
uint64_t gTsfSample, gTsfTicks, gRetryAt, gNextPsf, gNextMif, gNextStatus;
// Only the Wi-Fi worker changes the retry budget. Avoid repeated WMI
// creation and station power-save changes while the vdev is unavailable.
struct AwdlRetry {
    unsigned delayMs = 0;
    void reset() { delayMs = 0; }
    unsigned failed() {
        if (delayMs < 4000u) delayMs = delayMs ? delayMs * 2u : 250u;
        return delayMs;
    }
};
AwdlRetry gAwdlRetry;
uint32_t gFrequency;
AwdlEngineState gEngine;

uint64_t counterTicks() {
    uint64_t ticks;
    __asm__ volatile("isb\nmrs %0, cntvct_el0" : "=r"(ticks));
    return ticks;
}

int awdlEnqueue(FrameKind kind, const uint8_t *bytes, size_t len, const uint8_t *dst, uint32_t freq) {
    if (!gRadio || !dst || !bytes || !len || len > kFrameBytes - 24u) return -EINVAL;
    Frame *f = gRadio->tx.reserve();
    if (!f) return -ENOBUFS;
    f->kind = kind;
    f->freq = freq;
    f->ticks = counterTicks();
    f->len = static_cast<uint32_t>(len);
    memcpy(f->dst, dst, 6);
    memcpy(f->bytes, bytes, len);
    return 0;
}

void resetRadioIntent() {
    __atomic_store_n(&gDesired, false, __ATOMIC_RELEASE);
    gRadio->tx.count = 0;
    gRadio->queuedLen = 0;
}

int opsConfigure(void *, int enable, uint32_t, const uint8_t *) {
    if (!enable) resetRadioIntent();
    else __atomic_store_n(&gDesired, true, __ATOMIC_RELEASE);
    return 0;
}
int opsSetChanseq(void *, const uint16_t *, size_t count) {
    // sheng_awdl_handle_ioctl has already saved the validated channel list.
    return count <= sizeof(gAwdlState->chanseq) ? 0 : -EINVAL;
}
void opsStatusGet(void *, struct opd_awdl_status *out) { *out = gRadio->status; }
// Only the worker can safely dereference the live wiphy across hardware removal.
void opsCountryGet(void *, char cc[3]) { memcpy(cc, gRadio->country, 3); }
void opsSleepQuiesce(void *) { resetRadioIntent(); }
void opsSetLink(void *, int) {
    // Publish carrier only after the vdev operation has completed.
    sheng_wifi_wake();
}
void opsWakeWorker(void *) { sheng_wifi_wake(); }
int opsTxAction(void *, const uint8_t *dst, uint32_t freq, const uint8_t *body, size_t len) {
    if (len < 16u) return -EINVAL;
    return awdlEnqueue(FrameKind::Action, body, len, dst, freq);
}
int opsSetServiceTlvs(void *, const uint8_t *tlvs, size_t len) {
    if (len > sizeof(gRadio->queuedTlvs) || (!tlvs && len)) return -EINVAL;
    if (len) memcpy(gRadio->queuedTlvs, tlvs, len);
    gRadio->queuedLen = len;
    return 0;
}

void opsPresenceDone(void *, const uint8_t mac[6]) {
    if (!gAwdlNodeLock || !gAwdlNodes || !mac) return;
    IOLockLock(gAwdlNodeLock);
    sheng_awdl_nodes_ppp_done(gAwdlNodes, mac);
    IOLockUnlock(gAwdlNodeLock);
    (void)awdlEnqueue(FrameKind::Presence, mac, 6, mac, 0);
    sheng_wifi_wake();
}

// Hands queued neighbour events to XNU IPv6 ND6ALT stack. NEVER hold gAwdlLock or gAwdlNodeLock!
__attribute__((noinline))
void drainAwdlNodes() {
    if (!gAwdlNodeLock || !gAwdlNodes) return;
    sheng_awdl_node_event evs[SHENG_AWDL_MAX_NODE_EVENTS];
    IOLockLock(gAwdlNodeLock);
    const uint32_t n = sheng_awdl_nodes_take_events(gAwdlNodes, evs, SHENG_AWDL_MAX_NODE_EVENTS);
    IOLockUnlock(gAwdlNodeLock);
    if (n == 0u) return;
    ifnet_t ifp = static_cast<ifnet_t>(opd2404_ethernet_awdl_ifnet());
    for (uint32_t i = 0u; i < n; ++i) {
        errno_t rc = ENXIO;
        if (ifp) {
            struct sockaddr_dl sdl;
            memset(&sdl, 0, sizeof(sdl));
            sdl.sdl_len = sizeof(sdl);
            sdl.sdl_family = AF_LINK;
            sdl.sdl_index = static_cast<u_short>(ifnet_index(ifp));
            sdl.sdl_type = IFT_ETHER;
            sdl.sdl_alen = 6;
            memcpy(LLADDR(&sdl), evs[i].mac, 6u);
            if (evs[i].kind == SHENG_AWDL_NODE_PRESENT) {
                u_int8_t srvinfo[48];
                memset(srvinfo, 0, sizeof(srvinfo));
                rc = ifnet_notice_node_presence(ifp, reinterpret_cast<struct sockaddr *>(&sdl),
                                                evs[i].rssi, 100, 100, srvinfo);
            } else {
                rc = ifnet_notice_node_absence(ifp, reinterpret_cast<struct sockaddr *>(&sdl));
            }
        }
        if (rc) IOLog("OPD2404 AWDL: ND6ALT update failed (%d)\n", rc);
    }
}

const sheng_awdl_ops kAwdlOps = {
    nullptr,
    opsConfigure,
    opsSetChanseq,
    opsStatusGet,
    opsCountryGet,
    opsSleepQuiesce,
    postAwdlEvent,
    opsSetLink,
    opsWakeWorker,
    opsTxAction,
    opsSetServiceTlvs,
    opsPresenceDone,
};

const sheng_awdl_errnos kAwdlErrnos = { EINVAL, EOPNOTSUPP };

void onAwdlRx(const uint8_t *eth, size_t len) {
    if (!eth || len < 14u || len > 1514u) { __atomic_add_fetch(&gAwdlRxDrop, 1u, __ATOMIC_RELAXED); return; }
    ifnet_t ifp = static_cast<ifnet_t>(opd2404_ethernet_awdl_ifnet());
    if (!ifp) { __atomic_add_fetch(&gAwdlRxDrop, 1u, __ATOMIC_RELAXED); return; }

    constexpr size_t kAlign = 2u;
    unsigned int maxchunks = 1u;
    mbuf_t m = nullptr;
    if (mbuf_allocpacket(MBUF_DONTWAIT, len + kAlign, &maxchunks, &m) != 0 || !m) {
        if (mbuf_allocpacket(MBUF_DONTWAIT, len + kAlign, nullptr, &m) != 0 || !m) {
            __atomic_add_fetch(&gAwdlRxDrop, 1u, __ATOMIC_RELAXED);
            return;
        }
    }
    size_t done = 0u;
    bool first = true;
    for (mbuf_t n = m; n; n = mbuf_next(n)) {
        size_t room = mbuf_maxlen(n) - mbuf_leadingspace(n);
        if (first) {
            if (room < kAlign + 14u) { done = 0u; break; }
            mbuf_setdata(n, static_cast<uint8_t *>(mbuf_datastart(n)) + mbuf_leadingspace(n) + kAlign, 0);
            room -= kAlign;
            first = false;
        }
        const size_t take = (len - done) < room ? (len - done) : room;
        if (take > 0u) memcpy(mbuf_data(n), eth + done, take);
        mbuf_setlen(n, take);
        done += take;
    }
    if (done != len) {
        mbuf_freem(m);
        __atomic_add_fetch(&gAwdlRxDrop, 1u, __ATOMIC_RELAXED);
        return;
    }
    mbuf_pkthdr_setlen(m, len);
    mbuf_pkthdr_setrcvif(m, ifp);
    bpf_tap_in(ifp, DLT_EN10MB, m, nullptr, 0);
    mbuf_pkthdr_setheader(m, mbuf_data(m));
    mbuf_adj(m, 14);
    struct ifnet_stat_increment_param stats = {};
    stats.packets_in = 1;
    stats.bytes_in = static_cast<uint32_t>(len);
    if (ifnet_input(ifp, m, &stats) != 0) {
        __atomic_add_fetch(&gAwdlRxDrop, 1u, __ATOMIC_RELAXED);
        return;
    }
    __atomic_add_fetch(&gAwdlRxCount, 1u, __ATOMIC_RELAXED);
}

void onAwdlStateChanged(const struct opd_awdl_status *status) {
    if (!status) return;
    uint32_t ev = status->enabled ? (status->is_master ? 2u : 1u) : 0u;
    postAwdlEvent(nullptr, SHENG_A80211_EV_AWDL_SYNC_STATE, &ev, sizeof(ev));
    if (gAwdlNodeLock && gAwdlNodes) {
        IOLockLock(gAwdlNodeLock);
        sheng_awdl_nodes_update(gAwdlNodes, status);
        IOLockUnlock(gAwdlNodeLock);
        drainAwdlNodes();
    }
}

void onAwdlActionRx(const struct opd_awdl_action_meta *meta,
                    const uint8_t *action_body, size_t len) {
    if (!meta || !action_body || len < 16u || len > SHENG_AWDL_AF_RX_MAX_BODY) {
        __atomic_add_fetch(&gAwdlAfRxDrop, 1u, __ATOMIC_RELAXED);
        return;
    }
    const size_t total = SHENG_AWDL_ACT_FRM_HDR_BYTES + len;
    uint8_t *ev = static_cast<uint8_t *>(IOMallocData(total));
    if (!ev) {
        __atomic_add_fetch(&gAwdlAfRxDrop, 1u, __ATOMIC_RELAXED);
        return;
    }
    size_t outLen = 0u;
    if (sheng_awdl_build_af_rx_event(meta, action_body, len, ev, total, &outLen)) {
        postAwdlEvent(nullptr, SHENG_A80211_EV_AWDL_AF_RX, ev, outLen);
        __atomic_add_fetch(&gAwdlAfRxCount, 1u, __ATOMIC_RELAXED);
    } else {
        __atomic_add_fetch(&gAwdlAfRxDrop, 1u, __ATOMIC_RELAXED);
    }
    IOFreeData(ev, total);
}

int awdlOutput(void *mbufPtr) {
    mbuf_t m = static_cast<mbuf_t>(mbufPtr);
    if (!m) return EINVAL;
    const size_t len = mbuf_pkthdr_len(m);
    ifnet_t ifp = static_cast<ifnet_t>(opd2404_ethernet_awdl_ifnet());
    int err = EINVAL;
    if (len >= 14u && len <= 1514u) {
        uint8_t *flat = static_cast<uint8_t *>(IOMallocData(len));
        if (!flat) {
            err = ENOMEM;
        } else {
            if (mbuf_copydata(m, 0, len, flat) == 0) {
                // Keep L2 ether MAC, gAwdlState->mac, and WCN7850 vdev 1 strictly lock-step with
                // wifip2pd's rotated IPv6 EUI-64 link-local address (never let L2/L3 diverge!).
                uint8_t ip6Mac[6] = {};
                if (opd2404_awdl::extractEui64MacFromIpv6Eth(flat, static_cast<uint32_t>(len), ip6Mac)) {
                    if (memcmp(flat + 6u, ip6Mac, 6u) != 0) {
                        memcpy(flat + 6u, ip6Mac, 6u);
                    }
                    uint8_t curEthMac[6] = {};
                    if (opd2404_ethernet_awdl_mac(curEthMac) && memcmp(curEthMac, ip6Mac, 6u) != 0) {
                        opd2404_ethernet_awdl_set_mac(ip6Mac);
                        opd2404_wifi_awdl_on_mac_changed(ip6Mac);
                    }
                }
                IOLockLock(gAwdlLock);
                int rc = radioWanted() ? awdlEnqueue(FrameKind::Ethernet, flat, len, flat, 0) : -ENETDOWN;
                IOLockUnlock(gAwdlLock);
                if (!rc) sheng_wifi_wake();
                if (rc == 0) {
                    __atomic_add_fetch(&gAwdlTxCount, 1u, __ATOMIC_RELAXED);
                    err = 0;
                } else {
                    err = -rc;
                }
            }
            IOFreeData(flat, len);
        }
    }
    mbuf_freem(m);
    if (err != 0) __atomic_add_fetch(&gAwdlTxDrop, 1u, __ATOMIC_RELAXED);
    if (ifp) ifnet_stat_increment_out(ifp, err ? 0 : 1, err ? 0 : len, err ? 1 : 0);
    return err;
}

__attribute__((noinline))
int dispatchAwdlRequest(unsigned long cmd, apple80211req_awdl *rq, void *kernelBuf, uint32_t kernelLen) {
    if (!gAwdlLock || !gAwdlState) return ENXIO;
    if (opd2404_wifi_get_ready && !opd2404_wifi_get_ready()) return ENETDOWN;
    if (!rq || (cmd != OPD_AWDL_SIOCSA80211 && cmd != OPD_AWDL_SIOCGA80211)) return EINVAL;
    const bool isSet = (cmd == OPD_AWDL_SIOCSA80211);
    constexpr uint32_t kMaxBuf = 0x3c00u;

    uint8_t *scratch = nullptr;
    uint8_t *buf = nullptr;
    uint32_t cap = 0u;
    uint32_t reqLen = kernelBuf ? kernelLen : rq->req_len;
    if (reqLen > kMaxBuf) return EINVAL;

    if (kernelBuf) {
        buf = static_cast<uint8_t *>(kernelBuf);
        cap = reqLen;
    } else if (rq->req_data && reqLen > 0u) {
        scratch = static_cast<uint8_t *>(IOMallocData(reqLen));
        if (!scratch) return ENOMEM;
        if (isSet) {
            if (copyin(rq->req_data, scratch, reqLen) != 0) {
                IOFreeData(scratch, reqLen);
                return EFAULT;
            }
        } else {
            memset(scratch, 0, reqLen);
        }
        buf = scratch;
        cap = reqLen;
    }

    int32_t reqVal = rq->req_val;
    uint32_t outLen = reqLen;
    int rc = 0;

    IOLockLock(gAwdlLock);
    rc = sheng_awdl_handle_ioctl(gAwdlState, &kAwdlOps, &kAwdlErrnos,
                                 isSet ? 1 : 0, rq->req_type, &reqVal, &outLen, buf, cap);
    IOLockUnlock(gAwdlLock);
    if (isSet && rq->req_type == SHENG_A80211_AWDL_PEER_PRESENCE) drainAwdlNodes();

    if (rc == 0 && !isSet) {
        rq->req_val = reqVal;
        rq->req_len = outLen;
        if (scratch && rq->req_data && outLen > 0u) {
            uint32_t n = outLen < cap ? outLen : cap;
            if (copyout(scratch, rq->req_data, n) != 0) rc = EFAULT;
        }
    }

    if (scratch) IOFreeData(scratch, cap);

    return rc;
}

int awdlIoctlRequest(unsigned long cmd, void *data) {
    return dispatchAwdlRequest(cmd, static_cast<apple80211req_awdl *>(data), nullptr, 0u);
}

int awdlKernelRequest(unsigned long cmd, void *rq, void *data, uint32_t length) {
    return dispatchAwdlRequest(cmd, static_cast<apple80211req_awdl *>(rq), data, length);
}

void updateStatus(uint64_t now, bool notify) {
    auto &e = gEngine;
    opd_awdl_status status{};
    if (gRunning) {
        status.enabled = status.sync_enabled = 1;
        status.is_master = e.isMaster;
        status.oper_mode = 1;
        status.current_freq_mhz = gFrequency;
        status.self_metric = e.selfMetric;
        status.master_metric = e.topMasterMetric;
        status.master_counter = e.masterCounter;
        status.dist_to_master = static_cast<uint8_t>(e.distToMaster);
        memcpy(status.master_mac, e.topMaster, 6);
        memcpy(status.chanseq, e.chanSeq, sizeof(status.chanseq));
        status.tx_psf = e.txPsfTotal;
        status.tx_mif = e.txMifTotal;
        status.rx_psf = e.rxPsfTotal;
        status.rx_mif = e.rxMifTotal;
        status.tx_data = e.txDataTotal;
        status.rx_data = e.rxDataTotal;
        for (const auto &p : e.peers) {
            if (!p.inUse || status.peer_count == OPD_AWDL_MAX_PEERS) continue;
            auto &peer = status.peers[status.peer_count++];
            memcpy(peer.mac, p.mac, 6);
            peer.rssi_dbm = static_cast<int8_t>(p.lastRssi);
            peer.last_freq_mhz = static_cast<uint16_t>(p.lastFreqMhz);
            peer.age_ms = now >= p.lastSeenMs ? static_cast<uint32_t>(now - p.lastSeenMs) : 0;
            peer.version = p.peerVer;
        }
    }
    IOLockLock(gAwdlLock);
    const auto &old = gRadio->status;
    const bool changed = notify || old.enabled != status.enabled || old.is_master != status.is_master ||
        old.peer_count != status.peer_count || memcmp(old.master_mac, status.master_mac, 6);
    gRadio->status = status;
    IOLockUnlock(gAwdlLock);
    if (changed) onAwdlStateChanged(&status);
}

void stopRadio(bool hardware) {
    IOSimpleLockLock(gRxLock);
    gRxOpen = false;
    gRadio->rx.count = 0;
    gTsfSample = 0;
    IOSimpleLockUnlock(gRxLock);
    if (hardware) opd2404_ath12k_awdl_stop();
    gFrequency = 0;
    gRetryAt = gNextPsf = gNextMif = gNextStatus = 0;
    if (gRunning) {
        gRunning = false;
        opd2404_ethernet_awdl_link(false);
        updateStatus(0, true);
    }
}

void sendSync(uint8_t subtype, uint64_t tsf) {
    auto &e = gEngine;
    AwdlBuildActionParams p{};
    p.srcMac = e.selfMac;
    p.subtype = subtype;
    p.seq80211 = e.tx80211Seq++;
    p.masterChan = e.masterChan;
    p.nextAwChan = e.chanSeq[(e.currentChanSeqSlot(tsf) + 1u) & 15u];
    e.computeSyncFields(tsf, &p.nextAwSeq, &p.txDownCounter, &p.remainingAwLen, &p.phyTxTimeUs);
    p.targetTxTimeUs = p.phyTxTimeUs;
    memcpy(p.chanSeq, e.chanSeq, sizeof(p.chanSeq));
    memcpy(p.country, e.country, sizeof(p.country));
    memcpy(p.topMaster, e.topMaster, 6);
    memcpy(p.syncAddr, e.syncAddr, 6);
    p.selfMetric = e.selfMetric;
    p.topMasterMetric = e.topMasterMetric;
    p.distToMaster = e.distToMaster;
    p.masterCounter = e.masterCounter;
    p.selfCounter = static_cast<uint32_t>(tsf / kAwdlAwUs);
    p.extraTlvs = gRadio->tlvs;
    p.extraTlvsLen = static_cast<uint32_t>(gRadio->tlvLen);
    uint32_t n = buildAwdlActionFrame80211(gRadio->raw, sizeof(gRadio->raw), p);
    if (!n || opd2404_ath12k_awdl_tx(gRadio->raw, n, gFrequency)) return;
    if (subtype == kAwdlSubtypePsf) ++e.txPsfTotal;
    else ++e.txMifTotal;
}

void receiveFrames(uint64_t now) {
    auto &e = gEngine;
    RxFrame &f = gRadio->rxScratch;
    for (unsigned i = 0; i < kQueueSlots; ++i) {
        IOSimpleLockLock(gRxLock);
        const bool have = gRadio->rx.count != 0;
        if (have) gRadio->rx.pop(f);
        IOSimpleLockUnlock(gRxLock);
        if (!have) break;
        const uint8_t *src = f.bytes + 10;
        if (!memcmp(src, e.selfMac, 6) || (src[0] & 1u)) continue;
        if (!(f.bytes[4] & 1u) && memcmp(f.bytes + 4, e.selfMac, 6)) continue;
        if (f.kind == FrameKind::Action) {
            const uint64_t tsf = e.clock.nowTsfUs(f.ticks);
            bool fresh = false, evicted = false;
            uint8_t previous[6]{};
            auto *peer = e.onRxActionBody(f.bytes + 24, f.len - 24, src, kAwdlBssid, f.rssi,
                                          f.freq, tsf, now, nullptr, &fresh, previous, &evicted);
            if (evicted) (void)opd2404_ath12k_awdl_peer(previous, 0);
            if (peer && fresh) {
                (void)opd2404_ath12k_awdl_peer(src, 1);
                gNextMif = 0;
                updateStatus(now, true);
            }
            opd_awdl_action_meta meta{};
            memcpy(meta.src_mac, src, 6);
            memcpy(meta.bssid, kAwdlBssid, 6);
            meta.rssi_dbm = static_cast<int8_t>(f.rssi);
            meta.subtype = f.bytes[30];
            meta.freq_mhz = static_cast<uint16_t>(f.freq);
            meta.rx_ts_us = tsf;
            onAwdlActionRx(&meta, f.bytes + 24, f.len - 24);
        } else {
            if (!(f.bytes[4] & 1u)) e.notePeerUnicastRx(src, now);
            e.rxDataTotal += decapAwdlRaw80211Multi(f.bytes, f.len, gRadio->eth, sizeof(gRadio->eth),
                &e.drops, [](const uint8_t *eth, uint32_t len) { onAwdlRx(eth, len); });
        }
    }
}

void transmitFrames(uint64_t tsf, uint8_t channel) {
    auto &e = gEngine;
    Frame &f = gRadio->scratch;
    // 每轮最多看一次已有帧，跨信道等待不阻塞当前信道的报文。
    IOLockLock(gAwdlLock);
    const unsigned budget = gRadio->tx.count < 16 ? gRadio->tx.count : 16;
    IOLockUnlock(gAwdlLock);
    for (unsigned i = 0; i < budget; ++i) {
        IOLockLock(gAwdlLock);
        const bool have = radioWanted() && gRadio->tx.count && !memcmp(e.selfMac, gAwdlState->mac, 6);
        if (have) gRadio->tx.pop(f);
        IOLockUnlock(gAwdlLock);
        if (!have) return;
        if (counterTicks() - f.ticks > 2u * e.clock.cntfrqHz) continue;
        if (f.kind == FrameKind::Presence) {
            (void)opd2404_ath12k_awdl_peer(f.dst, 1);
            continue;
        }
        const bool ready = (!f.freq || f.freq == gFrequency) && e.isPeerOnChanNow(f.dst, tsf, channel);
        int rc = -EBUSY;
        if (ready) {
            if (!(f.dst[0] & 1u) && opd2404_ath12k_awdl_peer(f.dst, 1)) continue;
            uint8_t *raw = gRadio->raw;
            uint32_t n;
            if (f.kind == FrameKind::Action) {
                memset(raw, 0, 24);
                raw[0] = 0xd0;
                memcpy(raw + 4, f.dst, 6);
                memcpy(raw + 10, e.selfMac, 6);
                memcpy(raw + 16, kAwdlBssid, 6);
                wrLe16(raw + 22, static_cast<uint16_t>(e.tx80211Seq++ << 4));
                memcpy(raw + 24, f.bytes, f.len);
                n = 24 + f.len;
            } else {
                n = encapEthToAwdlRaw80211(f.bytes, f.len, kAwdlBssid, e.tx80211Seq++,
                                           e.txDataSeq++, raw, sizeof(gRadio->raw), &e.drops);
            }
            if (!n) continue;
            rc = opd2404_ath12k_awdl_tx(raw, n, gFrequency);
            if (!rc && f.kind == FrameKind::Ethernet) ++e.txDataTotal;
        }
        if (rc == -EBUSY) {
            IOLockLock(gAwdlLock);
            if (radioWanted()) {
                Frame *retry = gRadio->tx.reserve();
                if (retry) *retry = f;
            }
            IOLockUnlock(gAwdlLock);
            if (ready) return;
        }
    }
}

} // namespace

extern "C" int opd2404_ath12k_awdl_rx(const uint8_t *raw, size_t len, uint32_t freq, int rssi) {
    if (!started() || !raw || len < 40 || len > kRxAggregateBytes ||
        (raw[1] & 3u) || memcmp(raw + 16, kAwdlBssid, 6)) return 0;
    const bool aggregate = raw[0] == 0x88 && (raw[24] & 0x80u);
    if (len > kFrameBytes && !aggregate) return 0;
    const bool action = raw[0] == 0xd0;
    if (action) {
        if (!isAwdlActionBody(raw + 24, static_cast<uint32_t>(len - 24))) return 0;
    } else if (raw[0] != 0x88 && raw[0] != 0x08) return 0;
    IOSimpleLockLock(gRxLock);
    RxFrame *f = gRxOpen ? gRadio->rx.reserve() : nullptr;
    if (f) {
        f->kind = action ? FrameKind::Action : FrameKind::Ethernet;
        f->ticks = counterTicks();
        f->len = static_cast<uint32_t>(len);
        f->freq = freq;
        f->rssi = rssi;
        memcpy(f->bytes, raw, len);
    }
    const bool claimed = f != nullptr;
    if (gRxOpen && !claimed) {
        uint32_t *drops = action ? &gAwdlAfRxDrop : &gAwdlRxDrop;
        __atomic_add_fetch(drops, 1u, __ATOMIC_RELAXED);
    }
    IOSimpleLockUnlock(gRxLock);
    return claimed ? 1 : 0;
}

extern "C" void opd2404_ath12k_awdl_tsf(uint64_t tsf) {
    if (!tsf || !started() || !radioWanted()) return;
    IOSimpleLockLock(gRxLock);
    // The first TSF request is issued inside ath12k start, before RX opens.
    // Check intent again under the lock in case cancellation raced the event.
    if (radioWanted()) {
        gTsfTicks = counterTicks();
        gTsfSample = tsf;
    }
    IOSimpleLockUnlock(gRxLock);
}

// 与启停操作均在无线工作线程执行。
extern "C" bool opd2404_wifi_awdl_running(void) { return gRunning; }

extern "C" bool opd2404_wifi_awdl_step(uint64_t now) {
    if (!started()) return false;
    if (!radioWanted()) {
        if (gRunning || gRetryAt) stopRadio(true);
        gAwdlRetry.reset();
        return false;
    }
    if (now < gRetryAt) return false;
    auto &e = gEngine;
    IOLockLock(gAwdlLock);
    const bool want = radioWanted();
    const bool restart = want && (!gRunning || memcmp(e.selfMac, gAwdlState->mac, 6));
    uint8_t mac[6], seq[16];
    char cc[3];
    uint32_t master = 0;
    if (want) {
        if (restart || now >= gNextStatus) opd2404_wifi_country(gRadio->country);
        sheng_awdl_refresh_country(gAwdlState, &kAwdlOps, cc);
        memcpy(mac, gAwdlState->mac, 6);
        memcpy(seq, gAwdlState->chanseq, sizeof(seq));
        master = gAwdlState->master_chan;
        gRadio->tlvLen = gRadio->queuedLen;
        memcpy(gRadio->tlvs, gRadio->queuedTlvs, gRadio->tlvLen);
    }
    IOLockUnlock(gAwdlLock);
    if (!want) {
        if (gRunning || gRetryAt) stopRadio(true);
        gAwdlRetry.reset();
        return false;
    }
    // 国家码变化后，即使信道号相同也重新校验监管限制与发射功率。
    if (restart || memcmp(e.country, cc, 2)) {
        if (gRunning) stopRadio(true);
        e.init(mac, cc);
        e.clock.calibrate(now * 1000u, counterTicks(), AwdlTsfClock::counterHz());
    }
    memcpy(e.country, cc, 2);
    memcpy(e.chanSeq, seq, sizeof(seq));
    e.masterChan = static_cast<uint8_t>(master);
    IOSimpleLockLock(gRxLock);
    if (gTsfSample) {
        e.clock.calibrate(gTsfSample, gTsfTicks, AwdlTsfClock::counterHz());
        gTsfSample = 0;
    }
    IOSimpleLockUnlock(gRxLock);
    const uint64_t tsf = e.clock.nowTsfUs(counterTicks());
    uint8_t channel = seq[e.currentChanSeqSlot(tsf)];
    if (!channel && !gRunning) channel = e.masterChan;
    const uint32_t freq = chanToFreqMhz(channel);
    if (channel && (freq != gFrequency || !gRunning)) {
        const int startRc = freq ? opd2404_ath12k_awdl_start(mac, freq) : -EINVAL;
        if (startRc) {
            stopRadio(true);
            if (startRc == -EOPNOTSUPP) {
                if (gAwdlLock) {
                    IOLockLock(gAwdlLock);
                    resetRadioIntent();
                    IOLockUnlock(gAwdlLock);
                } else {
                    resetRadioIntent();
                }
                gAwdlRetry.reset();
                return false;
            }
            gRetryAt = now + gAwdlRetry.failed();
            return false;
        }
        gAwdlRetry.reset();
        gFrequency = freq;
        gRetryAt = gNextPsf = gNextMif = 0;
        IOSimpleLockLock(gRxLock);
        gRxOpen = true;
        IOSimpleLockUnlock(gRxLock);
        if (!gRunning) {
            gRunning = true;
            opd2404_ethernet_awdl_link(true);
            updateStatus(now, true);
        }
    }
    receiveFrames(now);
    if (now >= gNextStatus) {
        uint8_t stale[OPD_AWDL_MAX_PEERS][6];
        const uint32_t n = e.expirePeers(now, 5000, stale, OPD_AWDL_MAX_PEERS);
        for (uint32_t i = 0; i < n; ++i) (void)opd2404_ath12k_awdl_peer(stale[i], 0);
        updateStatus(now, n != 0);
        gNextStatus = now + 250;
    }
    if (channel && gRunning) {
        if (now >= gNextPsf) { sendSync(kAwdlSubtypePsf, tsf); gNextPsf = now + 110; }
        if (now >= gNextMif) { sendSync(kAwdlSubtypeMif, tsf); gNextMif = now + 64; }
        transmitFrames(tsf, channel);
    }
    return true;
}

extern "C" void opd2404_wifi_awdl_wake(void) {
    if (!started()) return;
    IOLockLock(gAwdlLock);
    opd2404_wifi_country(gRadio->country);
    sheng_awdl_handle_wake(gAwdlState, &kAwdlOps);
    IOLockUnlock(gAwdlLock);
}

extern "C" void opd2404_wifi_awdl_sleep_quiesce(bool hardware) {
    if (!started() || !gAwdlLock || !gAwdlState) return;
    IOLockLock(gAwdlLock);
    sheng_awdl_handle_sleep(gAwdlState, &kAwdlOps);
    IOLockUnlock(gAwdlLock);
    if (gAwdlNodeLock && gAwdlNodes) {
        IOLockLock(gAwdlNodeLock);
        sheng_awdl_nodes_clear(gAwdlNodes);
        IOLockUnlock(gAwdlNodeLock);
        drainAwdlNodes();
    }
    stopRadio(hardware);
    gAwdlRetry.reset();
}

extern "C" void opd2404_wifi_awdl_radio_power(int on) {
    if (!started() || !gAwdlLock || !gAwdlState) return;
    IOLockLock(gAwdlLock);
    sheng_awdl_handle_radio_power(gAwdlState, &kAwdlOps, on);
    IOLockUnlock(gAwdlLock);
    if (!on && gAwdlNodeLock && gAwdlNodes) {
        IOLockLock(gAwdlNodeLock);
        sheng_awdl_nodes_clear(gAwdlNodes);
        IOLockUnlock(gAwdlNodeLock);
        drainAwdlNodes();
    }
}

extern "C" void opd2404_wifi_awdl_on_mac_changed(const uint8_t mac[6]) {
    if (!mac || (mac[0] & 1u) != 0u) return;
    if (gAwdlLock && gAwdlState) {
        IOLockLock(gAwdlLock);
        if (memcmp(gAwdlState->mac, mac, 6)) gRadio->tx.count = 0;
        memcpy(gAwdlState->mac, mac, 6u);
        IOLockUnlock(gAwdlLock);
    }
    sheng_wifi_wake();
}

extern "C" void opd2404_wifi_awdl_dump_stats(void) {
    IOLog(
        "[awdl-k] started=%u tx=%u(drop=%u) rx=%u(drop=%u) afRx=%u(drop=%u) ifnet=%p\n",
        started() ? 1u : 0u,
        __atomic_load_n(&gAwdlTxCount, __ATOMIC_RELAXED), __atomic_load_n(&gAwdlTxDrop, __ATOMIC_RELAXED),
        __atomic_load_n(&gAwdlRxCount, __ATOMIC_RELAXED), __atomic_load_n(&gAwdlRxDrop, __ATOMIC_RELAXED),
        __atomic_load_n(&gAwdlAfRxCount, __ATOMIC_RELAXED), __atomic_load_n(&gAwdlAfRxDrop, __ATOMIC_RELAXED),
        opd2404_ethernet_awdl_ifnet());
}

extern "C" void opd2404_wifi_awdl_start(const uint8_t primary_mac[6]) {
    unsigned enabled = 0u;
    if (!PE_parse_boot_argn("awdl", &enabled, sizeof(enabled)) || enabled != 1u) return;
    if (started() || !primary_mac) return;

    gAwdlLock = IOLockAlloc();
    if (!gAwdlLock) {
        IOLog("[awdl-k] lock allocation failed\n");
        return;
    }
    gAwdlState = static_cast<sheng_awdl_ioctl_state *>(IOMallocData(sizeof(*gAwdlState)));
    if (!gAwdlState) {
        IOLockFree(gAwdlLock);
        gAwdlLock = nullptr;
        IOLog("[awdl-k] state allocation failed\n");
        return;
    }
    sheng_awdl_state_init(gAwdlState, primary_mac);
    gAwdlNodeLock = IOLockAlloc();
    gAwdlNodes = static_cast<sheng_awdl_nodes *>(IOMallocData(sizeof(*gAwdlNodes)));
    gRxLock = IOSimpleLockAlloc();
    gRadio = static_cast<RadioBuffers *>(IOMallocData(sizeof(RadioBuffers)));
    if (gRadio) {
        memset(gRadio, 0, sizeof(*gRadio));
        opd2404_wifi_country(gRadio->country);
    }
    if (gAwdlNodes) sheng_awdl_nodes_init(gAwdlNodes);
    uint8_t ethMac[6] = {};
    if (opd2404_ethernet_awdl_mac(ethMac)) {
        memcpy(gAwdlState->mac, ethMac, 6u);
    }

    if (!gRxLock || !gRadio || !gAwdlNodeLock || !gAwdlNodes ||
        !opd2404_ethernet_awdl_attach(awdlOutput, awdlIoctlRequest, awdlKernelRequest)) {
        if (gRxLock) IOSimpleLockFree(gRxLock);
        if (gRadio) IOFreeData(gRadio, sizeof(*gRadio));
        gRxLock = nullptr;
        gRadio = nullptr;
        if (gAwdlNodes) IOFreeData(gAwdlNodes, sizeof(*gAwdlNodes));
        if (gAwdlNodeLock) IOLockFree(gAwdlNodeLock);
        gAwdlNodes = nullptr;
        gAwdlNodeLock = nullptr;
        IOFreeData(gAwdlState, sizeof(*gAwdlState));
        gAwdlState = nullptr;
        IOLockFree(gAwdlLock);
        gAwdlLock = nullptr;
        IOLog("[awdl-k] awdl0 ShengEthernet controller not ready\n");
        return;
    }
    __atomic_store_n(&gAwdlStarted, true, __ATOMIC_RELEASE);
    uint32_t avail = 1u;
    postAwdlEvent(nullptr, SHENG_A80211_EV_DRIVER_AVAILABLE, &avail, sizeof(avail));
}
