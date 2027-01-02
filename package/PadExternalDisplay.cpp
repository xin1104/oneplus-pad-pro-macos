// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 (SM8650) External USB-C DisplayPort macOS IOMobileFramebufferLegacy Driver
//
// Publishes a second genuine IOMobileFramebufferLegacy service under /arm-io/dispext0
// (isMainDisplay() == false) backed by SM8650 DPU CTL_1 + DMA4/5 + LM_4/5 + PP_4/5 +
// MERGE_3D_2 + INTF_0 + DPU SMMU CB4 slots 8..11 + hardware INTF_0 VSync IRQ (bit 25).
// Supports real monitor EDID modes, dynamic hotplug/unplug, live resolution/refresh
// switching, GPU-fenced zero-copy BGRA/&BGA scanout, and RGhA half-float conversion.

#include "NativeLegacyRequest.h"
#include "OriginalLegacyFramebufferABI.h"
#include "NativeHalfCodes.h"
#include "PadDp.h"
#include "PadDpuColor.h"
#include "PadDpuSurface.h"
#include "PadDpuUbwc.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMpowerState.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSharedPtr.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
void clean_dcache64(addr64_t addr, unsigned count, int phys);
void flush_dcache64(addr64_t addr, unsigned count, int phys);
uint64_t mach_continuous_time(void);

// Existing IOMobileFramebufferLegacy bindings from LegacyDisplaySupport27.o / original-bindings.o
IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
uint64_t native_legacy_surface_width(OSObject *);
uint64_t native_legacy_surface_height(OSObject *);
uint64_t native_legacy_surface_stride(OSObject *);
uint64_t native_legacy_surface_plane_stride(OSObject *, uint32_t);
uint64_t native_legacy_surface_allocation(OSObject *);
uint32_t native_legacy_surface_format(OSObject *);
uint32_t native_legacy_surface_planes(OSObject *);
OSObject *pad_surface_copy_value(OSObject *, const char *, uint32_t *) __attribute__((weak_import));

void native_legacy_vsync_notify(void *display, uint64_t timestamp, uint64_t continuousTime, uint64_t interval);
bool native_legacy_set_refresh_properties(void *display);
void native_legacy_swap_info_dispatch(void *display, void *blob);
void native_legacy_hotplug_notify(void *display, uint64_t state);
IOReturn native_legacy_relbuf_notify(void *display, uint32_t swapID, uint64_t time1, uint64_t time2);

OSObject *native_legacy_ioav_timing(const void *data, uint32_t standardType, uint32_t timingStandard);
void native_legacy_ioav_timing_colors(OSObject *timing, OSArray *colors);
OSObject *native_legacy_ioav_color(uint32_t standardType, uint32_t depth, uint32_t encoding,
                                   uint32_t range, uint32_t eotf, uint32_t colorimetry,
                                   bool, const OSDictionary *, const OSDictionary *,
                                   const OSDictionary *, const OSSet *);

// Board DPU SMMU, GPU fences, page attributes, and INTF_0 VSync IRQ
uint32_t native_ufs_dpu_map(unsigned slot, const uint64_t *pages, unsigned count) __attribute__((weak_import));
extern volatile uint32_t native_ufs_dpu_state __attribute__((weak_import));
bool opd2404_surface_fences(const PadDpuSurface *, unsigned, uint32_t *, uint32_t *, uint32_t *) __attribute__((weak_import));
bool native_adreno_fences(uint32_t *submitted, uint32_t *retired) __attribute__((weak_import));
bool opd2404_pages_uncached(const uint64_t *pages, unsigned count) __attribute__((weak_import));
bool opd2404_dpu_ubwc_ready(void) __attribute__((weak_import));
bool opd2404_query_ubwc_surface(uint64_t physical, uint32_t *outTotalBytes,
    uint32_t *outPixelOffset, uint32_t *outPixelPitch, uint32_t *outFlagPitch) __attribute__((weak_import));
bool opd2404_retain_ubwc_companion(uint64_t iosPhysical, IOMemoryDescriptor **outCompDesc,
    uint32_t *outTotalBytes, uint32_t *outPixelOffset, uint32_t *outPixelPitch, uint32_t *outFlagPitch) __attribute__((weak_import));
bool opd2404_ubwc_companion_matches(uint64_t iosPhysical, const IOMemoryDescriptor *compDesc, bool curActive) __attribute__((weak_import));
extern volatile int opd2404_dpu_wide_scanout __attribute__((weak_import));
extern int opd2404_dpu_ubwc_scanout __attribute__((weak_import));

typedef void (*PadExtVblankCb)(uint64_t absTime, uint64_t contTime, void *ctx);
void opd2404_ext_vblank_register(PadExtVblankCb cb, void *ctx) __attribute__((weak_import));
void opd2404_ext_vblank_enable(bool on) __attribute__((weak_import));

IOService *pad_external_display_allocate(void);
void opd2404_ext_display_stats(uint32_t out[12]);
}

IOReturn extSendAsyncResult(io_user_reference_t *reference, IOReturn result,
                            io_user_reference_t *args, UInt32 count, IOOptionBits options)
    __asm("__ZN12IOUserClient28sendAsyncResult64WithOptionsEPyiS0_jj");

namespace {

constexpr unsigned kIOAVElementID    = 16;
constexpr unsigned kIOAVElementScore = 24;
constexpr uint64_t kExtColorID       = 200;
// DP 当前输出 24 bpp RGB 无 HDR 元数据，禁止协商 HDR。
constexpr uint64_t kExtColorIDMax    = kExtColorID + 1;
constexpr uint64_t kExtTimingBase    = 2000;
constexpr size_t   kMacApiPowerOff        = 0x8c;
constexpr size_t   kControllerPowerOffset = 0x21d4;
constexpr size_t   kPanelPowerOffset      = 0x21d8;
constexpr size_t   kRelbufClientsOffset   = 0x2098;

// Dedicated SM8650 DPU SMMU CB4 slots 8..11 (never overlap internal DSI slots 0..7!)
constexpr unsigned kExtSmmuSlotBase   = 8;
constexpr unsigned kExtDirectSlots    = 3;  // slots 8, 9, 10 for zero-copy compositor IOSurfaces
constexpr unsigned kExtScratchSlot    = 11; // slot 11 for solid-black / RGhA conversion scratch
constexpr unsigned kExtMaxModes       = 24; // Match the EDID parser, filter after reading all candidates.
constexpr unsigned kExtMaxPages       = 16384; // 64 MiB in 4 KiB pages

volatile uint32_t gExtStats[12]; // [0]=conn [1]=w [2]=h [3]=hz [4]=timingId [5]=valOk [6]=valRej [7]=rejReason [8]=flips [9]=retires [10]=vsync [11]=hotplugs

inline bool extIsBgra(uint32_t format, uint32_t planes) {
    return (format == 0x42475241u && planes == 0u) || (format == 0x26424741u && planes <= 1u);
}

inline bool extIsTen(uint32_t format, uint32_t planes) {
    return (format == 0x6c313072u && planes == 0u);
}

inline bool extIsHalf(uint32_t format, uint32_t planes) {
    return (format == 0x52476841u && planes == 0u);
}

inline bool extWideDirectEnabled() {
    return !&opd2404_dpu_wide_scanout ||
           __atomic_load_n(&opd2404_dpu_wide_scanout, __ATOMIC_RELAXED) != 0;
}

inline uint8_t extReadTransfer(OSObject *surface, uint32_t fourcc) {
    if (!surface || fourcc == 0x42475241u || fourcc == 0x26424741u)
        return static_cast<uint8_t>(pad_dpu::Transfer::Sdr);
    uint8_t tr = (fourcc == 0x52476841u)
        ? static_cast<uint8_t>(pad_dpu::Transfer::Linear)
        : static_cast<uint8_t>(pad_dpu::Transfer::Sdr);
    if (&pad_surface_copy_value) {
        uint32_t seed = 0u;
        OSObject *attr = pad_surface_copy_value(surface, "TransferFunction", &seed);
        if (attr) {
            if (auto *s = OSDynamicCast(OSString, attr)) {
                if (s->isEqualTo("Linear")) tr = static_cast<uint8_t>(pad_dpu::Transfer::Linear);
                else if (s->isEqualTo("SMPTE_ST_2084_PQ")) tr = static_cast<uint8_t>(pad_dpu::Transfer::Pq);
                else if (s->isEqualTo("ITU_R_2100_HLG")) tr = static_cast<uint8_t>(pad_dpu::Transfer::Hlg);
                else if (s->isEqualTo("sRGB") || s->isEqualTo("ITU_R_709_2") || s->isEqualTo("ITU_R_2020"))
                    tr = static_cast<uint8_t>(pad_dpu::Transfer::Sdr);
            }
            attr->release();
        }
    }
    return tr;
}

inline uint64_t extSurfaceStride(OSObject *surface) {
    if (!surface) return 0;
    if (native_legacy_surface_format(surface) == 0x26424741u &&
        native_legacy_surface_planes(surface) == 1u) {
        const uint64_t pb = native_legacy_surface_plane_stride(surface, 0);
        if (pb) return pb;
    }
    return native_legacy_surface_stride(surface);
}

static uint8_t *extHalfTable() {
    static uint8_t *table = nullptr;
    if (table) return table;
    uint8_t *made = static_cast<uint8_t *>(IOMallocData(32768));
    if (!made) return nullptr;
    unsigned mode = 1;
    PE_parse_boot_argn("fb-half", &mode, sizeof(mode));
    const uint16_t *thresholds = (mode == 2) ? native_half::kEncoded : native_half::kLinear;
    unsigned code = 0;
    for (unsigned bits = 0; bits < 32768; ++bits) {
        while (code < 255 && bits >= thresholds[code]) ++code;
        made[bits] = (bits >= 0x7c00) ? (bits == 0x7c00 ? 255 : 0) : static_cast<uint8_t>(code);
    }
    if (!__sync_bool_compare_and_swap(&table, static_cast<uint8_t *>(nullptr), made)) {
        IOFreeData(made, 32768);
    }
    return table;
}

static bool extConvertHalfToBgra(void *dst, uint64_t dstLen, uint64_t dstStride,
                                 const void *src, uint64_t srcLen, uint64_t srcStride,
                                 uint32_t w, uint32_t h) {
    const uint8_t *tbl = extHalfTable();
    if (!tbl || !w || !h) return false;
    if (dstStride < static_cast<uint64_t>(w) * 4u || srcStride < static_cast<uint64_t>(w) * 8u) return false;
    if (dstStride * (h - 1u) + static_cast<uint64_t>(w) * 4u > dstLen) return false;
    if (srcStride * (h - 1u) + static_cast<uint64_t>(w) * 8u > srcLen) return false;
    for (uint32_t y = 0; y < h; ++y) {
        const uint64_t *in = reinterpret_cast<const uint64_t *>(static_cast<const uint8_t *>(src) + srcStride * y);
        uint32_t *out = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(dst) + dstStride * y);
        for (uint32_t x = 0; x < w; ++x) {
            const uint64_t p = in[x];
            const uint32_t r = static_cast<uint32_t>(p) & 0xffffu;
            const uint32_t g = static_cast<uint32_t>(p >> 16) & 0xffffu;
            const uint32_t b = static_cast<uint32_t>(p >> 32) & 0xffffu;
            const uint32_t rv = (r & 0x8000u) ? 0u : tbl[r];
            const uint32_t gv = (g & 0x8000u) ? 0u : tbl[g];
            const uint32_t bv = (b & 0x8000u) ? 0u : tbl[b];
            out[x] = 0xff000000u | (rv << 16) | (gv << 8) | bv;
        }
    }
    return true;
}

__attribute__((noreturn, noinline, used))
void padExtBackendGuard(unsigned slot, void *object, void *caller) {
    panic("PadExternalDisplay: unimplemented IOMFB slot=%u obj=%p caller=%p conn=%u mode=%ux%u@%u",
          slot, object, caller, gExtStats[0], gExtStats[1], gExtStats[2], gExtStats[3]);
}

} // namespace

class PadExternalDisplay : public IOMobileFramebufferLegacy {
    OSDeclareDefaultStructors(PadExternalDisplay)

    struct DirectSlot {
        OSObject *surface;
        IOMemoryDescriptor *memory;
        IOMemoryDescriptor *compMem;
        uint32_t iova;
        uint64_t used;
        uint64_t iosPa0;
        bool uncached;
        bool ubwcActive;
        uint32_t ubwcTotal;
        uint32_t ubwcOffset;
        uint32_t ubwcPitch;
        uint32_t ubwcFlagPitch;
        PadDpuSurface target;
    };
    struct SwapInfo {
        uint32_t swapID;
        uint32_t pad;
        uint64_t words[5];
    };
    static_assert(sizeof(SwapInfo) == 48, "IOMobileFramebufferLegacy::SwapInfoBlob");

    // IOKit objects are zero-initialized; avoid member initializers in constructor body
    bool logicalPM;
    bool apiPowered;
    bool connected;
    bool transferred;
    bool kicking;
    bool rekick;
    bool displayChildAttached;

    PadDpTiming modes[kExtMaxModes];
    unsigned modeCount;
    unsigned activeModeIdx;
    PadDpTiming activeMode;
    uint32_t activeTimingID;
    uint32_t activeColorID;
    uint32_t activeWidth;
    uint32_t activeHeight;
    uint32_t vsyncHz;
    uint64_t vsyncInterval;
    uint32_t colorRemapMode;

    // Hardware INTF_0 VSync & fallback timers (all run on work loop; IOTimerEventSource is IRQ-safe!)
    IOTimerEventSource *vblankTimer;
    IOTimerEventSource *vsyncFallbackTimer;
    IOTimerEventSource *fenceTimer;
    IOTimerEventSource *latchTimer;
    IOTimerEventSource *reannounceTimer;
    uint32_t reannounceTries;
    volatile uint64_t hwVblankAbs;
    volatile uint64_t hwVblankCont;
    volatile uint32_t hwVblankSeq;
    uint32_t lastHandledVblankSeq;
    uint64_t lastVsyncSent;

    // Direct zero-copy SMMU slots 8..10 + scratch slot 11
    DirectSlot directSlots[kExtDirectSlots];
    uint64_t *pageList;
    uint64_t directClock;
    int shownSlot;
    int pendingSlot;

    IOBufferMemoryDescriptor *scratchBuf;
    uint32_t scratchIova;
    uint32_t scratchBytes;
    uint32_t scratchStride;
    uint32_t scratchW;
    uint32_t scratchH;

    // Swap queue / GPU fence / latch tracking
    const OriginalLegacySwapRequest *validated[8];
    const OriginalLegacySwapRequest *fenceFor;
    uint32_t fenceTarget;
    uint64_t fenceSince;
    bool fenceCaptured;

    const OriginalLegacySwapRequest *latchRequest;
    uint64_t latchStart;
    uint32_t latchFrameCount;

    static constexpr unsigned kSwapInfoRing = 6;
    SwapInfo swapInfo[kSwapInfoRing];
    unsigned swapInfoRead;
    unsigned swapInfoWrite;

    IOService *childDisplay;

    // Helper dictionary utilities
    static bool putNumber(OSDictionary *d, const char *key, uint64_t value, unsigned bits = 32) {
        OSNumber *n = OSNumber::withNumber(value, bits);
        const bool ok = n && d->setObject(key, n);
        OSSafeReleaseNULL(n);
        return ok;
    }
    static bool putString(OSDictionary *d, const char *key, const char *value) {
        OSString *s = OSString::withCString(value);
        const bool ok = s && d->setObject(key, s);
        OSSafeReleaseNULL(s);
        return ok;
    }
    static OSDictionary *makePoint(uint32_t x, uint32_t y) {
        OSDictionary *d = OSDictionary::withCapacity(3);
        if (d && (!putNumber(d, "X", x) || !putNumber(d, "Y", y))) OSSafeReleaseNULL(d);
        return d;
    }
    static bool putPoint(OSDictionary *d, const char *key, uint32_t x, uint32_t y) {
        OSDictionary *v = makePoint(x, y);
        const bool ok = v && d->setObject(key, v);
        OSSafeReleaseNULL(v);
        return ok;
    }

    static void makeExternalUuid(uint8_t uuid[16]) {
        uint64_t seed = 0;
        if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
            OSData *id = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"));
            if (id && id->getLength() >= sizeof(seed)) memcpy(&seed, id->getBytesNoCopy(), sizeof(seed));
            chosen->release();
        }
        static const char label[] = "external-dp-display-0";
        uint64_t h = 0xcbf29ce484222325ull;
        for (unsigned i = 0; i < 8; ++i) h = (h ^ ((seed >> (8 * i)) & 0xff)) * 0x100000001b3ull;
        for (unsigned half = 0; half < 2; ++half) {
            for (const char *c = label; *c; ++c) h = (h ^ static_cast<uint8_t>(*c)) * 0x100000001b3ull;
            h = (h ^ half) * 0x100000001b3ull;
            for (unsigned i = 0; i < 8; ++i) uuid[half * 8 + i] = static_cast<uint8_t>(h >> (8 * i));
        }
        uuid[6] = static_cast<uint8_t>((uuid[6] & 0x0f) | 0x50);
        uuid[8] = static_cast<uint8_t>((uuid[8] & 0x3f) | 0x80);
    }

    bool isValidated(const OriginalLegacySwapRequest *request) const {
        if (!request) return false;
        for (auto entry : validated) if (entry == request) return true;
        return false;
    }
    void addValidated(const OriginalLegacySwapRequest *request) {
        if (isValidated(request)) return;
        for (auto &entry : validated) {
            if (!entry) { entry = request; return; }
        }
        validated[0] = request;
    }
    void removeValidated(const OriginalLegacySwapRequest *request) {
        for (auto &entry : validated) if (entry == request) entry = nullptr;
    }

    bool vsyncWanted() const {
        const void *head = nullptr;
        memcpy(&head, reinterpret_cast<const unsigned char *>(this) + kLegacyVsyncClients, sizeof(head));
        return head != nullptr;
    }

    // Scratch buffer in SMMU slot 11 (for initial black screen, blank swaps, and RGhA conversion)
    bool ensureScratch(uint32_t w, uint32_t h) {
        if (!w || !h) return false;
        if (!&native_ufs_dpu_map || !&native_ufs_dpu_state ||
            !(native_ufs_dpu_state >> 31) || (native_ufs_dpu_state & 0xFFFF0000u) == 0xDEAD0000u) return false;
        const uint32_t stride = (w * 4u + 63u) & ~63u;
        const uint32_t bytes  = (stride * h + 16383u) & ~16383u;
        if (bytes > kExtMaxPages * 4096u) return false;

        if (scratchBuf && scratchIova && scratchBytes >= bytes && scratchW == w && scratchH == h) {
            return true;
        }
        if (scratchIova) {
            native_ufs_dpu_map(kExtScratchSlot, nullptr, 0);
            scratchIova = 0;
        }
        if (scratchBuf) {
            scratchBuf->release();
            scratchBuf = nullptr;
        }
        scratchBuf = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, static_cast<IOOptionBits>(kIODirectionInOut), bytes, 16384);
        if (!scratchBuf) return false;
        void *va = scratchBuf->getBytesNoCopy();
        if (!va) {
            scratchBuf->release();
            scratchBuf = nullptr;
            return false;
        }
        bzero(va, bytes);
        clean_dcache64(reinterpret_cast<addr64_t>(va), bytes, 0);

        const unsigned pageCount = bytes / 4096u;
        if (!pageList || pageCount > kExtMaxPages) return false;
        for (unsigned i = 0; i < pageCount; ++i) {
            IOByteCount segLen = 0;
            const uint64_t pa = scratchBuf->getPhysicalSegment(static_cast<IOByteCount>(i) * 4096u,
                                                               &segLen, kIOMemoryMapperNone);
            if (!pa || segLen < 4096u || (pa & 4095u) || pa >= (1ULL << 36)) {
                scratchBuf->release();
                scratchBuf = nullptr;
                return false;
            }
            pageList[i] = pa;
        }
        const uint32_t iova = native_ufs_dpu_map(kExtScratchSlot, pageList, pageCount);
        if (!iova) {
            scratchBuf->release();
            scratchBuf = nullptr;
            return false;
        }
        scratchIova   = iova;
        scratchBytes  = bytes;
        scratchStride = stride;
        scratchW      = w;
        scratchH      = h;
        return true;
    }

    void releaseDirectSlots() {
        for (unsigned k = 0; k < kExtDirectSlots; ++k) {
            DirectSlot &s = directSlots[k];
            if (s.surface) {
                if (&native_ufs_dpu_map) native_ufs_dpu_map(kExtSmmuSlotBase + k, nullptr, 0);
                if (s.compMem) {
                    s.compMem->complete();
                    s.compMem->release();
                } else if (s.memory) {
                    s.memory->complete();
                }
                if (s.memory) s.memory->release();
                s.surface->release();
                s = {};
            }
        }
        shownSlot = -1;
        pendingSlot = -1;
    }

    int mapDirectSlot(OSObject *surface, IOMemoryDescriptor *memory) {
        if (!pageList || !&native_ufs_dpu_map || !&native_ufs_dpu_state ||
            !(native_ufs_dpu_state >> 31) || (native_ufs_dpu_state & 0xFFFF0000u) == 0xDEAD0000u) {
            return -1;
        }
        ++directClock;
        for (unsigned k = 0; k < kExtDirectSlots; ++k) {
            if (directSlots[k].surface == surface && directSlots[k].memory == memory) {
                const bool match = !&opd2404_ubwc_companion_matches ||
                    opd2404_ubwc_companion_matches(directSlots[k].iosPa0, directSlots[k].compMem, directSlots[k].ubwcActive);
                if (match) {
                    directSlots[k].used = directClock;
                    return static_cast<int>(k);
                }
                if (static_cast<int>(k) != shownSlot && static_cast<int>(k) != pendingSlot) {
                    if (native_ufs_dpu_map(kExtSmmuSlotBase + k, nullptr, 0)) {
                        if (directSlots[k].compMem) {
                            directSlots[k].compMem->complete();
                            OSSafeReleaseNULL(directSlots[k].compMem);
                        } else if (directSlots[k].memory) {
                            directSlots[k].memory->complete();
                        }
                        OSSafeReleaseNULL(directSlots[k].memory);
                        OSSafeReleaseNULL(directSlots[k].surface);
                        directSlots[k] = {};
                        continue;
                    }
                }
                directSlots[k].used = 0;
            }
        }
        int pick = -1;
        for (unsigned k = 0; k < kExtDirectSlots; ++k) {
            if (static_cast<int>(k) == shownSlot || static_cast<int>(k) == pendingSlot) continue;
            if (pick < 0 || !directSlots[k].surface ||
                (directSlots[pick].surface && directSlots[k].used < directSlots[pick].used)) {
                pick = static_cast<int>(k);
            }
        }
        if (pick < 0) return -1;

        DirectSlot &slot = directSlots[pick];
        if (slot.surface) {
            if (!native_ufs_dpu_map(kExtSmmuSlotBase + static_cast<unsigned>(pick), nullptr, 0)) return -1;
            if (slot.compMem) {
                slot.compMem->complete();
                OSSafeReleaseNULL(slot.compMem);
            } else {
                slot.memory->complete();
            }
            OSSafeReleaseNULL(slot.memory);
            OSSafeReleaseNULL(slot.surface);
            slot = {};
        }

        const IOByteCount memLen = memory->getLength();
        if (!memLen || memLen > static_cast<IOByteCount>(kExtMaxPages) * 4096u) return -1;
        if (memory->prepare() != kIOReturnSuccess) return -1;

        IOByteCount iosSeg0Len = 0;
        const uint64_t iosPa0 = memory->getPhysicalSegment(0, &iosSeg0Len, kIOMemoryMapperNone);
        IOMemoryDescriptor *compMem = nullptr;
        bool ubwcActive = false;
        uint32_t uTotal = 0u, uOff = 0u, uPitch = 0u, uFlag = 0u;
        if (iosPa0 && &opd2404_retain_ubwc_companion &&
            opd2404_retain_ubwc_companion(iosPa0, &compMem, &uTotal, &uOff, &uPitch, &uFlag)) {
            if (compMem) {
                if (compMem->getLength() <= static_cast<IOByteCount>(kExtMaxPages) * 4096u &&
                    compMem->getLength() >= static_cast<IOByteCount>(uTotal)) {
                    ubwcActive = true;
                } else {
                    compMem->complete();
                    OSSafeReleaseNULL(compMem);
                    memory->complete();
                    return -2;
                }
            } else if (memLen >= static_cast<IOByteCount>(uTotal)) {
                ubwcActive = true;
            } else {
                memory->complete();
                return -2;
            }
        } else if (iosPa0 && &opd2404_query_ubwc_surface &&
                   opd2404_query_ubwc_surface(iosPa0, nullptr, nullptr, nullptr, nullptr)) {
            memory->complete();
            return -2;
        }

        IOMemoryDescriptor *scanMem = compMem ? compMem : memory;
        if (compMem) memory->complete();
        const IOByteCount scanLen = scanMem->getLength();
        unsigned count = 0;
        bool ok = (scanLen > 0 && scanLen <= static_cast<IOByteCount>(kExtMaxPages) * 4096u);
        for (IOByteCount off = 0; off < scanLen && ok; ) {
            IOByteCount segLen = 0;
            const addr64_t pa = scanMem->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
            if (!pa || (pa & 0xfffu) || !segLen || pa >= (1ULL << 36) ||
                (segLen < scanLen - off && (segLen & 0xfffu))) {
                ok = false;
                break;
            }
            for (IOByteCount at = 0; at < segLen && off + at < scanLen; at += 4096u) {
                if (count >= kExtMaxPages) { ok = false; break; }
                pageList[count++] = pa + at;
            }
            off += segLen;
        }
        const uint32_t iova = ok ? native_ufs_dpu_map(kExtSmmuSlotBase + static_cast<unsigned>(pick), pageList, count) : 0u;
        if (!iova) {
            if (compMem) {
                compMem->complete();
                OSSafeReleaseNULL(compMem);
            } else {
                memory->complete();
            }
            return ubwcActive ? -2 : -1;
        }
        surface->retain();
        memory->retain();
        slot.surface       = surface;
        slot.memory        = memory;
        slot.compMem       = compMem;
        slot.iova          = iova;
        slot.used          = directClock;
        slot.iosPa0        = iosPa0;
        slot.ubwcActive    = ubwcActive;
        slot.ubwcTotal     = uTotal;
        slot.ubwcOffset    = uOff;
        slot.ubwcPitch     = uPitch;
        slot.ubwcFlagPitch = uFlag;
        slot.target = {pageList[0],pageList[count/2],pageList[count-1],iova,uint32_t(count)};
        slot.uncached = (&opd2404_pages_uncached != nullptr) && opd2404_pages_uncached(pageList, count);
        return pick;
    }

    void clearEdidProperties() {
        modeCount = activeModeIdx = activeTimingID = 0;
        activeWidth = activeHeight = vsyncHz = 0;
        activeMode = {};
        bzero(modes, sizeof(modes));
        for (unsigned i = 1; i <= 4; ++i) gExtStats[i] = 0;
        removeProperty("TimingElements");
        removeProperty("ColorElements");
        removeProperty("DisplayAttributes");
        removeProperty("NativeDisplayEDID");
        removeProperty("DPTimingModeId");
        removeProperty("DisplayWidth");
        removeProperty("DisplayHeight");
        if (childDisplay) {
            childDisplay->removeProperty("IODisplayEDID");
            childDisplay->removeProperty("DisplayVendorID");
            childDisplay->removeProperty("DisplayProductID");
        }
    }

    void updateChildEdid(OSData *edid) {
        if (!childDisplay || !edid || edid->getLength() < 128) return;
        const auto *b = static_cast<const uint8_t *>(edid->getBytesNoCopy());
        childDisplay->setProperty("IODisplayEDID", edid);
        childDisplay->setProperty("DisplayVendorID", static_cast<unsigned long long>((b[8] << 8) | b[9]), 32);
        childDisplay->setProperty("DisplayProductID", static_cast<unsigned long long>(b[10] | (b[11] << 8)), 32);
    }

    // Build macOS IOAV TimingElements, ColorElements, DisplayAttributes, and child IODisplayEDID
    bool publishEdidProperties() {
        PadDpTiming raw[kExtMaxModes];
        const unsigned rawCount = opd2404_dp_get_modes(raw, kExtMaxModes);
        const uint32_t maxPclk = opd2404_dp_max_pclk_khz();

        modeCount = 0;
        PadDpTiming cur{};
        const bool validActive = opd2404_dp_get_active_mode(&cur) && !(cur.hActive & 1u);
        if (!maxPclk || !validActive) return false;
        activeModeIdx = kExtMaxModes;
        for (unsigned i = 0; i < rawCount && modeCount < kExtMaxModes; ++i) {
            const auto &m = raw[i];
            if (!m.hActive || !m.vActive || (m.hActive & 1u) || m.hActive > 3840 || m.vActive > 2160) continue;
            const uint64_t stride = (static_cast<uint64_t>(m.hActive) * 4u + 63u) & ~63ull;
            if (stride * m.vActive > static_cast<uint64_t>(kExtMaxPages) * 4096u) continue;
            if (!m.pixelClockKhz || m.pixelClockKhz > maxPclk) continue;
            if (cur.hActive == m.hActive && cur.vActive == m.vActive &&
                cur.refreshHz == m.refreshHz && cur.pixelClockKhz == m.pixelClockKhz) activeModeIdx = modeCount;
            modes[modeCount++] = m;
        }
        // Only advertise a list that includes the actual post-training timing.
        if (activeModeIdx >= modeCount) {
            modeCount = 0;
            return false;
        }
        activeMode     = modes[activeModeIdx];
        activeTimingID = static_cast<uint32_t>(kExtTimingBase + activeModeIdx);
        activeWidth    = activeMode.hActive;
        activeHeight   = activeMode.vActive;
        vsyncHz        = activeMode.refreshHz ? activeMode.refreshHz : 60u;
        nanoseconds_to_absolutetime(1000000000ull / vsyncHz, &vsyncInterval);

        char mfg[4] = {};
        char name[16] = {};
        uint16_t prodId = 0;
        uint8_t wCm = 0, hCm = 0;
        opd2404_dp_get_identity(mfg, &prodId, &wCm, &hCm, name);
        if (!mfg[0]) { mfg[0] = 'D'; mfg[1] = 'P'; mfg[2] = 'X'; mfg[3] = 0; }
        if (!name[0]) strlcpy(name, "External Display", sizeof(name));

        OSObject *color = native_legacy_ioav_color(2, 8, 0, 0, 0, 16, false, nullptr, nullptr, nullptr, nullptr);
        OSArray *colors = OSArray::withCapacity(2);
        OSArray *timingColors = OSArray::withCapacity(2);
        OSArray *timings = OSArray::withCapacity(modeCount);
        OSDictionary *attributes = OSDictionary::withCapacity(16);
        OSDictionary *product = OSDictionary::withCapacity(8);
        OSDictionary *chromaticity = OSDictionary::withCapacity(3);
        OSDictionary *white = makePoint(20493, 21561);
        OSDictionary *transport = OSDictionary::withCapacity(2);
        OSDictionary *source = OSDictionary::withCapacity(8);
        OSDictionary *scaling = OSDictionary::withCapacity(2);

        bool done = false;
        do {
            if (!color || !colors || !timingColors || !timings || !attributes ||
                !product || !chromaticity || !white || !transport || !source || !scaling) break;

            auto setElemId = [](OSObject *elem, uint64_t id, uint32_t score) {
                uint8_t *base = reinterpret_cast<uint8_t *>(elem);
                memcpy(base + kIOAVElementID, &id, 8);
                memcpy(base + kIOAVElementScore, &score, 4);
            };
            setElemId(color, kExtColorID, static_cast<uint32_t>(kExtColorID));
            if (!colors->setObject(color) || !timingColors->setObject(color)) break;
            OSObject *srgb = native_legacy_ioav_color(2u, 8u, 0u, 0u, 0u, 10u, false,
                                                        nullptr, nullptr, nullptr, nullptr);
            if (!srgb) break;
            setElemId(srgb, kExtColorIDMax, static_cast<uint32_t>(kExtColorIDMax));
            const bool colorsOk = colors->setObject(srgb) && timingColors->setObject(srgb);
            srgb->release();
            if (!colorsOk) break;

            bool timingsOk = true;
            for (unsigned i = 0; i < modeCount; ++i) {
                const auto &m = modes[i];
                uint8_t td[80] = {};
                auto putW = [&](unsigned off, uint32_t val) { memcpy(td + off, &val, 4); };
                const uint32_t hTotal = static_cast<uint32_t>(m.hActive) + m.hBlank;
                const uint32_t vTotal = static_cast<uint32_t>(m.vActive) + m.vBlank;
                const uint32_t hBp = (m.hBlank > m.hFrontPorch + m.hSyncWidth)
                    ? static_cast<uint32_t>(m.hBlank - m.hFrontPorch - m.hSyncWidth) : 16u;
                const uint32_t vBp = (m.vBlank > m.vFrontPorch + m.vSyncWidth)
                    ? static_cast<uint32_t>(m.vBlank - m.vFrontPorch - m.vSyncWidth) : 4u;
                const uint32_t hz = m.refreshHz ? m.refreshHz : 60u;

                putW(4,  hTotal);
                putW(8,  m.hActive);
                putW(12, m.hSyncWidth);
                putW(16, hBp);
                putW(20, m.hFrontPorch);
                putW(28, m.hSyncNeg ? 0u : 1u);
                putW(36, vTotal);
                putW(40, m.vActive);
                putW(44, m.vSyncWidth);
                putW(48, vBp);
                putW(52, m.vFrontPorch);
                putW(56, hz << 16);
                putW(68, m.pixelClockKhz * 1000u);

                OSObject *te = native_legacy_ioav_timing(td, 2, 4);
                if (!te) { timingsOk = false; break; }
                const uint64_t tid = kExtTimingBase + i;
                const uint32_t score = (i == activeModeIdx) ? 200000u : (100000u - i);
                setElemId(te, tid, score);
                native_legacy_ioav_timing_colors(te, timingColors);
                if (!timings->setObject(te)) { te->release(); timingsOk = false; break; }
                te->release();
            }
            if (!timingsOk) break;

            if (!putString(product, "ManufacturerID", mfg) ||
                !putNumber(product, "ProductID", prodId) ||
                !putNumber(product, "SerialNumber", 0) ||
                !putString(product, "ProductName", name)) break;

            if (!putPoint(chromaticity, "Red", 41943, 21627) ||
                !putPoint(chromaticity, "Green", 19661, 39322) ||
                !putPoint(chromaticity, "Blue", 9830, 3932) ||
                !putNumber(white, "Gamma", 144179)) break;

            if (!attributes->setObject("SupportsPQEOTF", kOSBooleanFalse) ||
                !attributes->setObject("SupportsHLGEOTF", kOSBooleanFalse) ||
                !attributes->setObject("ProductAttributes", product) ||
                !attributes->setObject("Chromaticity", chromaticity) ||
                !attributes->setObject("DefaultColorSpaceIsSRGB", kOSBooleanTrue) ||
                !attributes->setObject("DefaultWhitePoint", white) ||
                !attributes->setObject("SupportsStandby", kOSBooleanTrue) ||
                !putNumber(attributes, "ContinuousFrequencySupport", 3) ||
                !putNumber(attributes, "NativeFormatHorizontalPixels", activeWidth) ||
                !putNumber(attributes, "NativeFormatVerticalPixels", activeHeight) ||
                !putNumber(attributes, "PreciseAspectRatio", (static_cast<uint64_t>(activeWidth) << 16) / activeHeight)) break;

            if (wCm && hCm) {
                putNumber(attributes, "MaxHorizontalImageSize", wCm);
                putNumber(attributes, "MaxVerticalImageSize", hCm);
            }
            if (!putString(transport, "Upstream", "DisplayPort") ||
                !putString(transport, "Downstream", "HDMI")) break;
            if (!putNumber(source, "MaxSrcBufferWidth", 16384) ||
                !putNumber(source, "MaxSrcBufferHeight", 16384) ||
                !putNumber(source, "MaxSrcRectWidth", 8192) ||
                !putNumber(source, "MaxSrcRectTotal", 0) ||
                !putNumber(source, "IOMFBMaxCompressedSizeInBytes", 32u * 1024u * 1024u) ||
                !putNumber(source, "IOMFBCompressionSupport", 1) ||
                !putNumber(source, "IOMFBAsyncRGBCompressionSupport", 0)) break;
            if (!putNumber(scaling, "RGBLayer_MinScaleFraction", 1) ||
                !putNumber(scaling, "RGBLayer_MaxScale", 1)) break;

            done = setProperty("DisplayAttributes", attributes) &&
                   setProperty("Transport", transport) &&
                   setProperty("ColorElements", colors) &&
                   setProperty("TimingElements", timings) &&
                   setProperty("IOMFBMaxSrcPixels", source) &&
                   setProperty("IOMFBScalingLimits", scaling);
        } while (false);

        OSSafeReleaseNULL(attributes);
        OSSafeReleaseNULL(product);
        OSSafeReleaseNULL(chromaticity);
        OSSafeReleaseNULL(white);
        OSSafeReleaseNULL(transport);
        OSSafeReleaseNULL(source);
        OSSafeReleaseNULL(scaling);
        OSSafeReleaseNULL(colors);
        OSSafeReleaseNULL(timings);
        OSSafeReleaseNULL(timingColors);
        OSSafeReleaseNULL(color);

        // Publish raw monitor EDID onto child IODisplay (CoreDisplay / System Settings reads it)
        uint8_t edid[512] = {};
        const unsigned edidLen = opd2404_dp_get_edid(edid, sizeof(edid));
        if (!done || edidLen < 128) return false;
        OSData *edidData = OSData::withBytes(edid, edidLen);
        if (!edidData) return false;
        done = setProperty("NativeDisplayEDID", edidData);
        if (done && childDisplay) {
            updateChildEdid(edidData);
        } else if (done && !displayChildAttached) {
            displayChildAttached = true;
            retain();
            thread_t th = nullptr;
            if (kernel_thread_start(attachChildDisplayThread, this, &th) == KERN_SUCCESS && th) {
                thread_deallocate(th);
            } else {
                displayChildAttached = false;
                release();
            }
        }
        edidData->release();
        return done;
    }

    static void attachChildDisplayThread(void *ctx, wait_result_t) {
        auto *self = static_cast<PadExternalDisplay *>(ctx);
        const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily");
        OSObject *obj = (loaded == kOSReturnSuccess || loaded == kOSKextReturnStartStopError)
                            ? OSMetaClass::allocClassWithName("IODisplay")
                            : nullptr;
        IOService *disp = OSDynamicCast(IOService, obj);
        bool attached = false;
        if (disp && disp->init()) {
            disp->setName("ExternalDisplay");
            attached = disp->attach(self);
        }
        // Kext loading may outlive the original monitor. Only read or
        // publish EDID on the same gate as disconnect and replacement.
        if (IOWorkLoop *loop = self->getWorkLoop()) {
            loop->runAction([](OSObject *owner, void *arg, void *, void *, void *) -> IOReturn {
                auto *display = static_cast<PadExternalDisplay *>(owner);
                display->displayChildAttached = arg != nullptr;
                if (arg) {
                    display->childDisplay = static_cast<IOService *>(arg);
                    display->childDisplay->retain();
                    display->updateChildEdid(OSDynamicCast(OSData, display->getProperty("NativeDisplayEDID")));
                }
                return kIOReturnSuccess;
            }, self, attached ? disp : nullptr);
        }
        IOLog("PadExternalDisplay: IODisplay child %s (kext %d)\n", attached ? "attached" : "failed", (int)loaded);
        OSSafeReleaseNULL(obj);
        self->release();
        thread_terminate(current_thread());
    }

    // Hardware INTF_0 VSync ISR callback (runs in SPI 83 IRQ context; uses IRQ-safe IOTimerEventSource!)
    static void extVblankIsr(uint64_t absTime, uint64_t contTime, void *ctx) {
        auto *self = static_cast<PadExternalDisplay *>(ctx);
        if (!self || !self->vblankTimer) return;
        self->hwVblankAbs = absTime;
        self->hwVblankCont = contTime;
        __atomic_fetch_add(&self->hwVblankSeq, 1u, __ATOMIC_RELEASE);
        self->vblankTimer->setTimeoutUS(1);
    }

    static void vblankTimerFired(OSObject *owner, IOTimerEventSource *) {
        static_cast<PadExternalDisplay *>(owner)->handleVblankOnGate();
    }

    void handleVblankOnGate() {
        const uint32_t seq = __atomic_load_n(&hwVblankSeq, __ATOMIC_ACQUIRE);
        if (seq == lastHandledVblankSeq) return;
        lastHandledVblankSeq = seq;

        const uint64_t absT = hwVblankAbs ? hwVblankAbs : mach_absolute_time();
        const uint64_t contT = hwVblankCont ? hwVblankCont : mach_continuous_time();

        if (connected && vsyncWanted()) {
            lastVsyncSent = absT;
            native_legacy_vsync_notify(this, absT, contT, vsyncInterval);
            __atomic_fetch_add(&gExtStats[10], 1u, __ATOMIC_RELAXED);
        }
        checkLatchComplete();
    }

    static void fallbackVsyncFired(OSObject *owner, IOTimerEventSource *) {
        static_cast<PadExternalDisplay *>(owner)->fallbackVsyncTick();
    }

    void fallbackVsyncTick() {
        if (!connected || !vsyncWanted()) return;
        const uint64_t now = mach_absolute_time();
        if (!lastVsyncSent || now - lastVsyncSent >= 2 * vsyncInterval) {
            lastVsyncSent = now;
            native_legacy_vsync_notify(this, now, mach_continuous_time(), vsyncInterval);
            __atomic_fetch_add(&gExtStats[10], 1u, __ATOMIC_RELAXED);
        }
        if (vsyncFallbackTimer) vsyncFallbackTimer->setTimeoutUS(static_cast<UInt32>(2000000u / (vsyncHz ? vsyncHz : 60u)));
    }

    void armFallbackVsync() {
        if (vsyncFallbackTimer && connected && vsyncWanted()) {
            vsyncFallbackTimer->setTimeoutUS(static_cast<UInt32>(2000000u / (vsyncHz ? vsyncHz : 60u)));
        }
    }

    // GPU fence synchronization before scanout
    bool gpuWrote(const OriginalLegacySwapRequest *request) {
        if (fenceFor != request) {
            fenceFor = request;
            fenceTarget = 0;
            fenceSince = 0;
            fenceCaptured = false;
        }
        if (!&native_adreno_fences) {
            fenceFor = nullptr;
            return true;
        }
        uint32_t submitted = 0, retired = 0;
        bool known = false;
        if (!fenceCaptured && &opd2404_surface_fences) {
            OSObject *surface = nullptr;
            memcpy(&surface, reinterpret_cast<const uint8_t *>(request) + kRequestSurfaces, sizeof(surface));
            for (const auto &slot : directSlots) {
                if (!surface || slot.surface != surface || !slot.memory ||
                    slot.memory != native_legacy_surface_descriptor(surface)) continue;
                if (&opd2404_ubwc_companion_matches &&
                    !opd2404_ubwc_companion_matches(slot.iosPa0, slot.compMem, slot.ubwcActive)) continue;
                uint32_t status = 0;
                known = opd2404_surface_fences(&slot.target, 1, &submitted, &retired, &status);
                break;
            }
        }
        if (!known) known = native_adreno_fences(&submitted, &retired);
        if (known && !fenceCaptured) {
            fenceTarget = submitted;
            fenceCaptured = true;
        }
        if (known && static_cast<int32_t>(retired - fenceTarget) >= 0) {
            fenceFor = nullptr;
            return true;
        }
        if (!fenceSince) fenceSince = mach_absolute_time();
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - fenceSince, &ns);
        // Back off on a slow producer. An expired timer is not evidence
        // of completion. Keep the last known-good slot pinned until the
        // producer retires or the IOMFB family cancels this request.
        if (fenceTimer) fenceTimer->setTimeoutUS(ns >= 250000000ull ? 8000 : 200);
        return false;
    }

    static void fenceTimerFired(OSObject *owner, IOTimerEventSource *) {
        auto *self = static_cast<PadExternalDisplay *>(owner);
        self->transferred = false;
        self->kickSwapQueue();
    }

    static void latchTimerFired(OSObject *owner, IOTimerEventSource *) {
        static_cast<PadExternalDisplay *>(owner)->checkLatchComplete();
    }

    void checkLatchComplete() {
        if (!latchRequest) return;
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - latchStart, &ns);
        const bool pending = opd2404_dp_dpu_flush_pending();
        const uint32_t curFc = opd2404_dp_dpu_frame_count();
        if (connected && (pending || curFc == latchFrameCount)) {
            if (latchTimer) latchTimer->setTimeoutUS(ns >= 50000000ull ? 8000 : 1000);
            return;
        }
        if (latchTimer) latchTimer->cancelTimeout();
        if (pendingSlot >= 0) {
            shownSlot = pendingSlot;
            pendingSlot = -1;
        }
        const OriginalLegacySwapRequest *req = latchRequest;
        latchRequest = nullptr;
        finishTransfer(req);
    }

    void finishTransfer(const OriginalLegacySwapRequest *request) {
        if (activateOnlyPendingSwap(request)) {
            removeValidated(request);
            IOMobileFramebufferLegacy::completeCurrentSwap();
            __atomic_fetch_add(&gExtStats[9], 1u, __ATOMIC_RELAXED);
        }
        transferred = false;
        kickSwapQueue();
    }

    void kickOnce() {
        if (!logicalPM || !connected) return;
        if (transferred) return;
        const OriginalLegacySwapRequest *request = pendingSwapRequest();
        if (!request || !isValidated(request)) return;

        auto bytes = reinterpret_cast<const unsigned char *>(request);
        OSObject *surface = nullptr;
        memcpy(&surface, bytes + kRequestSurfaces, sizeof(surface));

        if (!surface) {
            // Blank swap: scan out solid black via DMA4 constant color
            transferred = true;
            if (ensureScratch(activeWidth, activeHeight)) {
                opd2404_dp_dpu_flip(scratchIova, scratchStride, activeWidth, activeHeight, true);
                shownSlot = -1;
                __atomic_fetch_add(&gExtStats[8], 1u, __ATOMIC_RELAXED);
            }
            finishTransfer(request);
            return;
        }

        if (!gpuWrote(request)) {
            transferred = true;
            return;
        }

        IOMemoryDescriptor *memory = native_legacy_surface_descriptor(surface);
        if (!memory) { finishTransfer(request); return; }

        const uint32_t fmt = native_legacy_surface_format(surface);
        const uint32_t planes = native_legacy_surface_planes(surface);
        const uint64_t srcStride = extSurfaceStride(surface);
        const uint64_t allocBytes = native_legacy_surface_allocation(surface);
        const bool isHalf = extIsHalf(fmt, planes);
        const bool isTen = extIsTen(fmt, planes);
        const uint64_t minRowBytes = static_cast<uint64_t>(activeWidth) * (isHalf ? 8u : 4u);
        if (native_legacy_surface_width(surface) < activeWidth ||
            native_legacy_surface_height(surface) < activeHeight ||
            srcStride < minRowBytes || srcStride > 0xffffu || (srcStride & 3u) != 0u ||
            srcStride * activeHeight > allocBytes ||
            srcStride * activeHeight > memory->getLength()) {
            finishTransfer(request);
            return;
        }
        const bool allowDirect = extIsBgra(fmt, planes) || ((isTen || isHalf) && extWideDirectEnabled());
        uint32_t layer0Flags = 0u;
        memcpy(&layer0Flags, bytes + 0x268u, 4);
        uint8_t flip = 0u;
        (void)pad_dpu::decodeIomfbTransform(layer0Flags, flip);
        const uint8_t srcTr = extReadTransfer(surface, fmt);
        const uint8_t dstTr = static_cast<uint8_t>(pad_dpu::Transfer::Sdr);

        if (allowDirect) {
            const int slotIdx = mapDirectSlot(surface, memory);
            if (slotIdx == -2) {
                // UBWC surface cannot fall back to linear CPU copy without corrupting pixels.
                finishTransfer(request);
                return;
            }
            if (slotIdx >= 0) {
                DirectSlot &s = directSlots[slotIdx];
                bool useUbwc = false;
                uint32_t scanStride = static_cast<uint32_t>(srcStride);
                if (extIsBgra(fmt, planes) && s.ubwcActive &&
                    &opd2404_dpu_ubwc_ready && opd2404_dpu_ubwc_ready() &&
                    &opd2404_dpu_ubwc_scanout && __atomic_load_n(&opd2404_dpu_ubwc_scanout, __ATOMIC_RELAXED) != 0) {
                    const bool pitchOk = s.compMem ? (srcStride <= s.ubwcPitch) : (srcStride == s.ubwcPitch);
                    if (pitchOk && s.ubwcTotal <= s.target.pages * 4096u &&
                        pad_dpu::ubwcCovers(s.ubwcTotal, s.ubwcOffset, s.ubwcPitch, s.ubwcFlagPitch,
                                            activeWidth, activeHeight)) {
                        useUbwc = true;
                        scanStride = s.ubwcPitch;
                    }
                }
                if (s.ubwcActive && !useUbwc) {
                    // Never scan a UBWC-compressed buffer (especially companion memory) as linear BGRA.
                    finishTransfer(request);
                    return;
                }
                // Clean D-cache for cached CPU-written surfaces so DPU DMA4/5 reads coherent pixels
                if (!s.uncached) {
                    IOMemoryDescriptor *cleanMem = s.compMem ? s.compMem : memory;
                    IOMemoryMap *view = cleanMem->map(kIOMapAnywhere | kIOMapReadOnly | kIOMapDefaultCache);
                    if (view && view->getVirtualAddress()) {
                        const uint64_t cleanBytes = useUbwc ? s.ubwcTotal : (srcStride * activeHeight);
                        const unsigned n = static_cast<unsigned>(cleanBytes <= view->getLength() ? cleanBytes : view->getLength());
                        clean_dcache64(static_cast<addr64_t>(view->getVirtualAddress()), n, 0);
                    }
                    OSSafeReleaseNULL(view);
                }
                transferred = true;
                pendingSlot = slotIdx;
                latchRequest = request;
                latchStart = mach_absolute_time();
                latchFrameCount = opd2404_dp_dpu_frame_count();
                const bool flipped = opd2404_dp_dpu_flip_ex(s.iova, scanStride, activeWidth, activeHeight,
                                                            false, fmt, srcTr, useUbwc,
                                                            useUbwc ? s.ubwcOffset : 0u,
                                                            useUbwc ? s.ubwcFlagPitch : 0u,
                                                            dstTr, flip);
                if (!flipped) {
                    pendingSlot = -1;
                    latchRequest = nullptr;
                    finishTransfer(request);
                    return;
                }
                __atomic_fetch_add(&gExtStats[8], 1u, __ATOMIC_RELAXED);
                if (latchTimer) latchTimer->setTimeoutUS(2000);
                return;
            }
        }

        // Fallback path (RGhA half-float conversion or direct slot unavailable -> scratch slot 11).
        // Do not copy 10-bit 'l10r' into a BGRA scratch buffer unless hardware wide scanout decodes it.
        if ((!isTen || extWideDirectEnabled()) && ensureScratch(activeWidth, activeHeight)) {
            IOMemoryMap *view = memory->map(kIOMapAnywhere | kIOMapReadOnly | kIOMapDefaultCache);
            if (view && view->getVirtualAddress() && view->getLength() >= allocBytes) {
                flush_dcache64(static_cast<addr64_t>(view->getVirtualAddress()),
                               static_cast<unsigned>(view->getLength()), 0);
                void *dst = scratchBuf->getBytesNoCopy();
                bool ok = false;
                if (isHalf) {
                    ok = extConvertHalfToBgra(dst, scratchBytes, scratchStride,
                                              reinterpret_cast<const void *>(view->getVirtualAddress()),
                                              view->getLength(), srcStride, activeWidth, activeHeight);
                } else {
                    const uint32_t rowBytes = activeWidth * 4u;
                    if (srcStride >= rowBytes && scratchStride >= rowBytes &&
                        srcStride * activeHeight <= view->getLength()) {
                        for (uint32_t y = 0; y < activeHeight; ++y) {
                            memcpy(static_cast<uint8_t *>(dst) + y * scratchStride,
                                   reinterpret_cast<const uint8_t *>(view->getVirtualAddress()) + y * srcStride,
                                   rowBytes);
                        }
                        ok = true;
                    }
                }
                if (ok) {
                    clean_dcache64(reinterpret_cast<addr64_t>(dst), scratchBytes, 0);
                    transferred = true;
                    pendingSlot = -1;
                    latchRequest = request;
                    latchStart = mach_absolute_time();
                    latchFrameCount = opd2404_dp_dpu_frame_count();
                    const bool flipped = opd2404_dp_dpu_flip_ex(scratchIova, scratchStride, activeWidth, activeHeight,
                                                                false, isTen ? fmt : 0u, isTen ? srcTr : 0u,
                                                                false, 0u, 0u, dstTr, flip);
                    OSSafeReleaseNULL(view);
                    if (!flipped) {
                        latchRequest = nullptr;
                        finishTransfer(request);
                        return;
                    }
                    __atomic_fetch_add(&gExtStats[8], 1u, __ATOMIC_RELAXED);
                    if (latchTimer) latchTimer->setTimeoutUS(2000);
                    return;
                }
            }
            OSSafeReleaseNULL(view);
        }
        finishTransfer(request);
    }

    static void dpHotplugCallback(bool plug, void *ctx) {
        auto *self = static_cast<PadExternalDisplay *>(ctx);
        if (!self) return;
        IOWorkLoop *loop = self->getWorkLoop();
        if (!loop) return;
        loop->runAction([](OSObject *owner, void *a0, void *, void *, void *) -> IOReturn {
            static_cast<PadExternalDisplay *>(owner)->handleHotplugOnGate(a0 != nullptr);
            return kIOReturnSuccess;
        }, self, reinterpret_cast<void *>(static_cast<uintptr_t>(plug ? 1u : 0u)));
    }

    void handleHotplugOnGate(bool plug) {
        __atomic_fetch_add(&gExtStats[11], 1u, __ATOMIC_RELAXED);
        if (plug) {
            if (connected) {
                if (opd2404_dp_is_active()) return;
                bool dpuOk = false;
                if (ensureScratch(activeWidth, activeHeight)) {
                    dpuOk = opd2404_dp_dpu_start(&activeMode, scratchIova, scratchStride);
                } else {
                    dpuOk = opd2404_dp_dpu_start(&activeMode, 0u, activeWidth * 4u);
                }
                if (!dpuOk) {
                    IOLog("PadExternalDisplay: DPU restart failed after link recovery for %ux%u@%uHz\n",
                          activeWidth, activeHeight, vsyncHz);
                    return;
                }
                shownSlot = -1;
                pendingSlot = -1;
                transferred = false;
                announcePowered(true);
                armFallbackVsync();
                kickSwapQueue();
                return;
            }
            if (!publishEdidProperties()) {
                clearEdidProperties();
                IOLog("PadExternalDisplay: failed to publish EDID properties\n");
                return;
            }
            installBootDimensions(activeWidth, activeHeight);
            setProperty("DisplayWidth", activeWidth, 32);
            setProperty("DisplayHeight", activeHeight, 32);
            setProperty("DPTimingModeId", activeTimingID, 32);
            native_legacy_set_refresh_properties(this);

            bool dpuOk = false;
            if (ensureScratch(activeWidth, activeHeight)) {
                dpuOk = opd2404_dp_dpu_start(&activeMode, scratchIova, scratchStride);
            } else {
                dpuOk = opd2404_dp_dpu_start(&activeMode, 0u, activeWidth * 4u);
            }
            if (!dpuOk) {
                IOLog("PadExternalDisplay: DPU start failed for %ux%u@%uHz\n",
                      activeWidth, activeHeight, vsyncHz);
                clearEdidProperties();
                return;
            }
            connected = true;
            gExtStats[0] = 1;
            gExtStats[1] = activeWidth;
            gExtStats[2] = activeHeight;
            gExtStats[3] = vsyncHz;
            gExtStats[4] = activeTimingID;

            IOLog("PadExternalDisplay: plugged %ux%u@%uHz (modes=%u timingID=%u)\n",
                  activeWidth, activeHeight, vsyncHz, modeCount, activeTimingID);
            announcePowered(true);
            native_legacy_hotplug_notify(this, 1);
            armFallbackVsync();
        } else {
            connected = false;
            gExtStats[0] = 0;
            if (vsyncFallbackTimer) vsyncFallbackTimer->cancelTimeout();
            if (fenceTimer) fenceTimer->cancelTimeout();
            if (latchTimer) latchTimer->cancelTimeout();
            fenceFor = nullptr;
            fenceCaptured = false;
            if (latchRequest) {
                const OriginalLegacySwapRequest *req = latchRequest;
                latchRequest = nullptr;
                if (activateOnlyPendingSwap(req)) {
                    removeValidated(req);
                    IOMobileFramebufferLegacy::completeCurrentSwap();
                }
            }
            transferred = false;
            opd2404_dp_dpu_stop();
            releaseDirectSlots();
            clearEdidProperties();
            IOLog("PadExternalDisplay: unplugged\n");
            announcePowered(false);
            native_legacy_hotplug_notify(this, 0);
        }
    }

    void publishOneLayer() {
        OSDictionary *layers = OSDictionary::withCapacity(1);
        OSNumber *count = OSNumber::withNumber(1ULL, 32);
        if (layers && count && layers->setObject("MaxNumLayers", count)) {
            setProperty("IOMFBNumLayers", layers);
        }
        OSSafeReleaseNULL(count);
        OSSafeReleaseNULL(layers);
    }

    void publishBaselineLimits() {
        OSDictionary *transport = OSDictionary::withCapacity(2);
        OSDictionary *source = OSDictionary::withCapacity(8);
        OSDictionary *scaling = OSDictionary::withCapacity(2);
        if (transport && putString(transport, "Upstream", "DisplayPort") && putString(transport, "Downstream", "HDMI")) {
            setProperty("Transport", transport);
        }
        if (source &&
            putNumber(source, "MaxSrcBufferWidth", 16384) &&
            putNumber(source, "MaxSrcBufferHeight", 16384) &&
            putNumber(source, "MaxSrcRectWidth", 8192) &&
            putNumber(source, "MaxSrcRectTotal", 0) &&
            putNumber(source, "IOMFBMaxCompressedSizeInBytes", 32u * 1024u * 1024u) &&
            putNumber(source, "IOMFBCompressionSupport", 1) &&
            putNumber(source, "IOMFBAsyncRGBCompressionSupport", 0)) {
            setProperty("IOMFBMaxSrcPixels", source);
        }
        if (scaling && putNumber(scaling, "RGBLayer_MinScaleFraction", 1) && putNumber(scaling, "RGBLayer_MaxScale", 1)) {
            setProperty("IOMFBScalingLimits", scaling);
        }
        setProperty("SupportRelbufInfoCb", 1ULL, 32);
        OSSafeReleaseNULL(transport);
        OSSafeReleaseNULL(source);
        OSSafeReleaseNULL(scaling);
    }

    void setPowerWords(uint32_t on) {
        auto *obj = reinterpret_cast<unsigned char *>(this);
        memcpy(obj + kControllerPowerOffset, &on, sizeof(on));
        memcpy(obj + kPanelPowerOffset, &on, sizeof(on));
    }

    void announcePowered(bool on = true) {
        const uint32_t v = on ? 1u : 0u;
        setPowerWords(v);
        OriginalLegacyStateRequest req = {0, v, 0, v, 1, {}};
        applyStateRequest(&req, false);
    }

public:
    void free() override {
        if (&opd2404_ext_vblank_register) opd2404_ext_vblank_register(nullptr, nullptr);
        opd2404_dp_set_hotplug_cb(nullptr, nullptr);
        releaseDirectSlots();
        if (scratchIova && &native_ufs_dpu_map) {
            native_ufs_dpu_map(kExtScratchSlot, nullptr, 0);
            scratchIova = 0;
        }
        OSSafeReleaseNULL(scratchBuf);
        if (pageList) {
            IOFreeData(pageList, kExtMaxPages * sizeof(uint64_t));
            pageList = nullptr;
        }
        OSSafeReleaseNULL(childDisplay);
        if (logicalPM) { PMstop(); logicalPM = false; }
        IOMobileFramebufferLegacy::free();
    }

    void stop(IOService *provider) override {
        if (&opd2404_ext_vblank_register) opd2404_ext_vblank_register(nullptr, nullptr);
        opd2404_dp_set_hotplug_cb(nullptr, nullptr);
        if (IOWorkLoop *loop = getWorkLoop()) {
            if (vblankTimer) { vblankTimer->cancelTimeout(); loop->removeEventSource(vblankTimer); OSSafeReleaseNULL(vblankTimer); }
            if (vsyncFallbackTimer) { vsyncFallbackTimer->cancelTimeout(); loop->removeEventSource(vsyncFallbackTimer); OSSafeReleaseNULL(vsyncFallbackTimer); }
            if (fenceTimer) { fenceTimer->cancelTimeout(); loop->removeEventSource(fenceTimer); OSSafeReleaseNULL(fenceTimer); }
            if (latchTimer) { latchTimer->cancelTimeout(); loop->removeEventSource(latchTimer); OSSafeReleaseNULL(latchTimer); }
            if (reannounceTimer) { reannounceTimer->cancelTimeout(); loop->removeEventSource(reannounceTimer); OSSafeReleaseNULL(reannounceTimer); }
        }
        opd2404_dp_dpu_stop();
        releaseDirectSlots();
        if (logicalPM) { PMstop(); logicalPM = false; }
        IOMobileFramebufferLegacy::stop(provider);
    }

    bool startHardware() override {
        colorRemapMode = 6;
        activeWidth = 1920;
        activeHeight = 1080;
        vsyncHz = 60;
        activeTimingID = static_cast<uint32_t>(kExtTimingBase);
        activeColorID = static_cast<uint32_t>(kExtColorID);
        nanoseconds_to_absolutetime(1000000000ull / 60u, &vsyncInterval);
        shownSlot = -1;
        pendingSlot = -1;

        installBootDimensions(activeWidth, activeHeight);
        if (!installDefaultSurface(activeWidth, activeHeight)) {
            IOLog("PadExternalDisplay: installDefaultSurface failed\n");
            return false;
        }
        // Enable API power capability so WindowServer can drive external display power state
        reinterpret_cast<uint8_t *>(this)[kMacApiPowerOff] = 1;
        apiPowered = true;

        // Publish unique IOMFBUUID distinct from internal builtin panel (keeps touch bound to internal panel!)
        uint8_t u[16];
        makeExternalUuid(u);
        char uuidStr[37];
        snprintf(uuidStr, sizeof(uuidStr),
                 "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                 u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7],
                 u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
        setProperty("IOMFBUUID", uuidStr);
        setProperty("external", kOSBooleanTrue);
        setProperty("IOMFBDisableFlip", kOSBooleanFalse);
        setProperty("DPColorModeId", activeColorID, 32);
        publishBaselineLimits();

        // Start unplugged until DP link training completes and triggers hotPlug_notify(1)
        native_legacy_hotplug_notify(this, 0);
        return true;
    }

    bool start(IOService *provider) override {
        if (!IOMobileFramebufferLegacy::start(provider)) return false;

        pageList = static_cast<uint64_t *>(IOMallocData(kExtMaxPages * sizeof(uint64_t)));
        if (!pageList) {
            IOMobileFramebufferLegacy::stop(provider);
            return false;
        }

        announcePowered();
        publishOneLayer();

        static IOPMPowerState states[2] = {};
        states[0].version = states[1].version = 1;
        states[1].capabilityFlags = kIOPMDeviceUsable;
        PMinit();
        logicalPM = initialized;
        if (logicalPM) {
            provider->joinPMtree(this);
            if (registerPowerDriver(this, states, 2) == kIOReturnSuccess) {
                changePowerStateToPriv(1);
            }
        }

        IOWorkLoop *loop = getWorkLoop();
        if (loop) {
            vblankTimer = IOTimerEventSource::timerEventSource(this, &PadExternalDisplay::vblankTimerFired);
            vsyncFallbackTimer = IOTimerEventSource::timerEventSource(this, &PadExternalDisplay::fallbackVsyncFired);
            fenceTimer = IOTimerEventSource::timerEventSource(this, &PadExternalDisplay::fenceTimerFired);
            latchTimer = IOTimerEventSource::timerEventSource(this, &PadExternalDisplay::latchTimerFired);
            reannounceTimer = IOTimerEventSource::timerEventSource(this, &PadExternalDisplay::reannounceTimerFired);
            if (vblankTimer) loop->addEventSource(vblankTimer);
            if (vsyncFallbackTimer) loop->addEventSource(vsyncFallbackTimer);
            if (fenceTimer) loop->addEventSource(fenceTimer);
            if (latchTimer) loop->addEventSource(latchTimer);
            if (reannounceTimer) loop->addEventSource(reannounceTimer);
        }

        if (&opd2404_ext_vblank_register) {
            opd2404_ext_vblank_register(&PadExternalDisplay::extVblankIsr, this);
        }
        opd2404_dp_set_hotplug_cb(&PadExternalDisplay::dpHotplugCallback, this);

        // If DP already finished training before we registered, bring up immediately!
        if (opd2404_dp_is_ready()) {
            dpHotplugCallback(true, this);
        }

        IOLog("PadExternalDisplay: started under %s (pm=%u)\n",
              provider->getName(), logicalPM ? 1u : 0u);
        return true;
    }

    void registerService(IOOptionBits options = 0) override {
        IOService::registerService(options);
    }

    bool isMainDisplay() override { return false; }
    uint64_t protectionBits() override { return 0; }

    bool getRefreshAttributes(uint64_t *words, bool fixed) override {
        if (!IOMobileFramebufferLegacy::getRefreshAttributes(words, fixed) || !words) return false;
        const uint32_t hz = vsyncHz ? vsyncHz : 60u;
        const uint64_t interval = (1ull << 32) / hz;
        uint64_t machTime = 0;
        nanoseconds_to_absolutetime((interval * 1000000000ull) >> 32, &machTime);
        words[0] = interval;
        words[1] = machTime;
        if (fixed) {
            words[2] = interval;
            words[3] = machTime;
        }
        return true;
    }

    IOReturn setPowerState(unsigned long ordinal, IOService *device) override {
        if (!logicalPM) return IOMobileFramebufferLegacy::setPowerState(ordinal, device);
        if (ordinal > 1) return kIOReturnUnsupported;
        if (ordinal == 1 && connected) setPowerWords(1u);
        return IOMobileFramebufferLegacy::setPowerState(ordinal, device);
    }

    IOReturn setAPIPowerState(unsigned long ordinal, IOService *) override {
        if (ordinal > 1 || !logicalPM) return kIOReturnUnsupported;
        IOWorkLoop *loop = getWorkLoop();
        if (!loop) return kIOReturnNotReady;
        return loop->runAction([](OSObject *owner, void *arg, void *, void *, void *) -> IOReturn {
            auto *self = static_cast<PadExternalDisplay *>(owner);
            const uint32_t on = arg != nullptr;
            self->setPowerWords(on);
            OriginalLegacyStateRequest st = {0, on, 0, on, 1, {}};
            const IOReturn rc = self->applyStateRequest(&st, false);
            if (rc == kIOReturnSuccess && self->connected) {
                if (!on) {
                    if (self->scratchIova) {
                        opd2404_dp_dpu_flip(self->scratchIova, self->scratchStride,
                                            self->activeWidth, self->activeHeight, true);
                    }
                    (void)opd2404_dp_set_sink_power(false);
                } else {
                    (void)opd2404_dp_set_sink_power(true);
                    self->armFallbackVsync();
                    self->kickSwapQueue();
                }
            }
            return rc;
        }, this, reinterpret_cast<void *>(ordinal));
    }

    IOReturn getDigitalModeBlock(task_t, uint32_t block, uint32_t offset,
                                 const uint64_t *, uint32_t parameterCount,
                                 uint8_t *output, size_t length) const override {
        if (block != 65) return kIOReturnUnsupported;
        if (offset != 0 || parameterCount != 0 || !output || length != 44) return kIOReturnBadArgument;
        if (!connected || !opd2404_dp_is_ready()) return kIOReturnNotReady;
        uint32_t mode[11] = {0, activeColorID ? activeColorID : static_cast<uint32_t>(kExtColorID), activeTimingID};
        memcpy(output, mode, sizeof(mode));
        return kIOReturnSuccess;
    }

    IOReturn setDigitalOutMode(uint32_t colorID, uint32_t timingID) override {
        if (!connected || !opd2404_dp_is_ready()) return kIOReturnNotReady;
        if (colorID < kExtColorID || colorID > kExtColorIDMax) return kIOReturnBadArgument;
        if (timingID < kExtTimingBase || timingID >= kExtTimingBase + modeCount) return kIOReturnBadArgument;
        const unsigned idx = timingID - static_cast<uint32_t>(kExtTimingBase);
        const PadDpTiming m = modes[idx];
        if (!m.pixelClockKhz || m.pixelClockKhz > opd2404_dp_max_pclk_khz()) return kIOReturnNotReady;
        const unsigned prevModeIdx = activeModeIdx;
        const PadDpTiming prevMode = activeMode;
        const uint32_t prevTimingID = activeTimingID;
        const uint32_t prevColorID = activeColorID;
        const uint32_t prevWidth = activeWidth;
        const uint32_t prevHeight = activeHeight;
        const uint32_t prevVsyncHz = vsyncHz;
        const uint64_t prevVsyncInterval = vsyncInterval;

        const bool timingChanged = (idx != activeModeIdx) || (m.hActive != activeWidth) ||
                                   (m.vActive != activeHeight) || (m.refreshHz != vsyncHz) ||
                                   (m.pixelClockKhz != activeMode.pixelClockKhz) ||
                                   (connected && !opd2404_dp_is_active());

        auto publishModeState = [&](unsigned modeIdx, const PadDpTiming &tm, uint32_t tid, uint32_t cid,
                                    uint32_t w, uint32_t h, uint32_t hz, uint64_t interval) {
            activeModeIdx  = modeIdx;
            activeMode     = tm;
            activeTimingID = tid;
            activeColorID  = cid;
            activeWidth    = w;
            activeHeight   = h;
            vsyncHz        = hz;
            vsyncInterval  = interval;

            installBootDimensions(activeWidth, activeHeight);
            setProperty("DisplayWidth", activeWidth, 32);
            setProperty("DisplayHeight", activeHeight, 32);
            setProperty("DPTimingModeId", activeTimingID, 32);
            setProperty("DPColorModeId", activeColorID, 32);
            native_legacy_set_refresh_properties(this);

            gExtStats[1] = activeWidth;
            gExtStats[2] = activeHeight;
            gExtStats[3] = vsyncHz;
            gExtStats[4] = activeTimingID;
        };

        const uint32_t nextHz = m.refreshHz ? m.refreshHz : 60u;
        uint64_t nextInterval = 0;
        nanoseconds_to_absolutetime(1000000000ull / nextHz, &nextInterval);

        if (timingChanged) {
            // Hold a connection-generation-scoped modeset guard (with DP audio STOP ACK)
            // across stop, start, and rollback so audio cannot restart mid-modeset.
            uint32_t modesetGen = 0u;
            if (!opd2404_dp_begin_modeset(&modesetGen)) {
                IOLog("PadExternalDisplay: mode switch deferred -> %ux%u@%uHz (audio quiesce refused)\n",
                      m.hActive, m.vActive, nextHz);
                return kIOReturnNotReady;
            }
            struct ModesetGuard {
                uint32_t gen;
                ~ModesetGuard() { opd2404_dp_end_modeset(gen); }
            } modesetGuard{modesetGen};
            if (!connected || !opd2404_dp_is_ready() ||
                !m.pixelClockKhz || m.pixelClockKhz > opd2404_dp_max_pclk_khz()) {
                return kIOReturnNotReady;
            }
            if (fenceTimer) fenceTimer->cancelTimeout();
            if (latchTimer) latchTimer->cancelTimeout();
            fenceFor = nullptr;
            fenceCaptured = false;
            if (latchRequest) {
                const OriginalLegacySwapRequest *req = latchRequest;
                latchRequest = nullptr;
                if (activateOnlyPendingSwap(req)) {
                    removeValidated(req);
                    IOMobileFramebufferLegacy::completeCurrentSwap();
                }
            }
            transferred = false;
            opd2404_dp_dpu_stop();
            releaseDirectSlots();
            const bool started = ensureScratch(m.hActive, m.vActive)
                ? opd2404_dp_dpu_start(&m, scratchIova, scratchStride)
                : opd2404_dp_dpu_start(&m, 0u, m.hActive * 4u);
            if (!started) {
                IOLog("PadExternalDisplay: mode switch FAILED -> %ux%u@%uHz (timingID=%u), rolling back\n",
                      m.hActive, m.vActive, nextHz, timingID);
                bool restored = false;
                if (prevWidth && prevHeight && prevMode.pixelClockKhz) {
                    restored = ensureScratch(prevWidth, prevHeight)
                        ? opd2404_dp_dpu_start(&prevMode, scratchIova, scratchStride)
                        : opd2404_dp_dpu_start(&prevMode, 0u, prevWidth * 4u);
                }
                if (restored) {
                    publishModeState(prevModeIdx, prevMode, prevTimingID, prevColorID,
                                     prevWidth, prevHeight, prevVsyncHz, prevVsyncInterval);
                    announcePowered(true);
                    armFallbackVsync();
                } else {
                    handleHotplugOnGate(false);
                }
                return kIOReturnNotReady;
            }
        }
        publishModeState(idx, m, timingID, colorID, m.hActive, m.vActive, nextHz, nextInterval);
        if (timingChanged) {
            announcePowered(true);
            armFallbackVsync();
            IOLog("PadExternalDisplay: mode switch -> %ux%u@%uHz (timingID=%u)\n",
                  activeWidth, activeHeight, vsyncHz, activeTimingID);
        }
        return kIOReturnSuccess;
    }

    bool validateSwap(const OriginalLegacySwapRequest *request) override {
        auto bytes = reinterpret_cast<const unsigned char *>(request);
        auto word = [&](unsigned off) {
            uint32_t v = 0;
            memcpy(&v, bytes + off, 4);
            return v;
        };
        OSObject *surface = nullptr;
        unsigned reason = 1;
        bool accepted = false;

        if (logicalPM && connected && request) {
            reason = 2;
            OSObject *surfaces[4] = {};
            memcpy(surfaces, bytes + kRequestSurfaces, sizeof(surfaces));
            surface = surfaces[0];
            uint32_t width = 0, height = 0;
            getDisplayDimensions(&width, &height);

            if (surface && surface->metaCast("IOSurface") &&
                !surfaces[1] && !surfaces[2] && !surfaces[3] &&
                native_legacy_single_layer_state(word(kRequestMasks), word(kRequestMasks + 4), word(kRequestMasks + 8))) {
                reason = 3;
                bool rectsOk = true;
                const unsigned rectOffsets[] = {kRequestRect0, kRequestRect1};
                for (unsigned off : rectOffsets) {
                    uint32_t rect[4] = {};
                    memcpy(rect, bytes + off, sizeof(rect));
                    rectsOk = rectsOk && rect[0] == 0 && rect[1] == 0 && rect[2] == width && rect[3] == height;
                }
                bool optsOk = true;
                for (unsigned off = kRequestOptions; off <= kRequestOptions + 8; off += 4) {
                    optsOk = optsOk && word(off) == 0;
                }
                uint8_t extFlip = 0u;
                if (width && height && rectsOk && optsOk &&
                    pad_dpu::decodeIomfbTransform(word(0x268), extFlip) &&
                    word(kRequestDims) == width && word(kRequestDims + 4) == height) {
                    reason = 4;
                    IOMemoryDescriptor *memory = native_legacy_surface_descriptor(surface);
                    const uint32_t fmt = native_legacy_surface_format(surface);
                    const uint32_t planes = native_legacy_surface_planes(surface);
                    const uint64_t stride = extSurfaceStride(surface);
                    const uint64_t allocBytes = native_legacy_surface_allocation(surface);
                    const uint64_t minRowBytes = static_cast<uint64_t>(width) * (extIsHalf(fmt, planes) ? 8u : 4u);
                    if (native_legacy_surface_width(surface) >= width &&
                        native_legacy_surface_height(surface) >= height &&
                        (extIsBgra(fmt, planes) || (extIsTen(fmt, planes) && extWideDirectEnabled()) || extIsHalf(fmt, planes)) &&
                        memory && memory->metaCast("IOMemoryDescriptor") &&
                        stride >= minRowBytes && stride <= 0xffffu && (stride & 3u) == 0u &&
                        stride * height <= allocBytes && stride * height <= memory->getLength() &&
                        native_legacy_surface_bounds(width, height, stride,
                                                     allocBytes,
                                                     memory->getLength())) {
                        reason = 0;
                        accepted = true;
                    }
                }
            } else if (!surface) {
                // Blank screen swap
                bool optsOk = true;
                for (unsigned off = kRequestOptions; off <= kRequestOptions + 8; off += 4) {
                    optsOk = optsOk && word(off) == 0;
                }
                if (!surfaces[1] && !surfaces[2] && !surfaces[3] && width && height && optsOk &&
                    word(kRequestDims) == width && word(kRequestDims + 4) == height &&
                    native_legacy_blank_state(word(kRequestMasks), word(kRequestMasks + 4), word(kRequestMasks + 8))) {
                    reason = 0;
                    accepted = true;
                }
            }
        }

        if (accepted) {
            addValidated(request);
            __atomic_fetch_add(&gExtStats[5], 1u, __ATOMIC_RELAXED);
        } else {
            removeValidated(request);
            __atomic_fetch_add(&gExtStats[6], 1u, __ATOMIC_RELAXED);
            gExtStats[7] = reason;
        }
        return accepted;
    }

    void kickSwapQueue() override {
        armFallbackVsync();
        if (kicking) { rekick = true; return; }
        kicking = true;
        do {
            rekick = false;
            kickOnce();
        } while (rekick && !transferred);
        kicking = false;
    }

    bool are_timings_enabled() const override { return false; }

    void clear_up_swap_queue_gated() override {
        if (fenceTimer) fenceTimer->cancelTimeout();
        if (latchTimer) latchTimer->cancelTimeout();
        fenceFor = nullptr;
        fenceTarget = 0;
        fenceSince = 0;
        fenceCaptured = false;
        latchRequest = nullptr;
        pendingSlot = -1;
        for (auto &entry : validated) entry = nullptr;
        transferred = false;
        IOMobileFramebufferLegacy::clear_up_swap_queue_gated();
    }

    IOReturn collectCompletionReports(uint32_t swapID, void *, uint32_t *, uint32_t) override {
        auto self = reinterpret_cast<unsigned char *>(this);
        const unsigned char *swap = nullptr;
        memcpy(&swap, self + kLegacyCurrentSwap, sizeof(swap));
        uint32_t dropped = 0;
        if (swap) memcpy(&dropped, swap + kRequestDropReasons, 4);
        if (!swap || dropped) return kIOReturnUnsupported;
        const uint64_t nowTs = mach_absolute_time();
        const uint64_t shownTs = (hwVblankAbs && hwVblankAbs <= nowTs && nowTs - hwVblankAbs < vsyncInterval * 2ULL)
                                     ? hwVblankAbs : nowTs;
        memcpy(self + kLegacySwapInfoTime, &shownTs, sizeof(shownTs));
        SwapInfo &info = swapInfo[swapInfoWrite];
        info = {};
        info.swapID = swapID;
        memcpy(&info.words[0], self + kLegacySwapInfoTime, 8);
        memcpy(&info.words[2], swap + kRequestSwapInfoA, 8);
        uint32_t second = 0;
        memcpy(&second, swap + kRequestSwapInfoB, 4);
        info.words[3] = second;
        void *relbufHead = nullptr;
        memcpy(&relbufHead, self + kRelbufClientsOffset, sizeof(relbufHead));
        if (relbufHead && swapID) {
            native_legacy_relbuf_notify(this, swapID, shownTs, shownTs);
        }
        uint16_t held = 0;
        memcpy(&held, self + kLegacySwapInfoHeld, 2);
        if (held) {
            swapInfoWrite = (swapInfoWrite + 1) % kSwapInfoRing;
            return kIOReturnSuccess;
        }
        for (; swapInfoRead != swapInfoWrite; swapInfoRead = (swapInfoRead + 1) % kSwapInfoRing) {
            native_legacy_swap_info_dispatch(this, &swapInfo[swapInfoRead]);
        }
        native_legacy_swap_info_dispatch(this, &info);
        return kIOReturnSuccess;
    }

    IOReturn doSwapInfoNotify(void *request, const void *blob) override {
        auto r = static_cast<unsigned char *>(request);
        auto info = static_cast<const SwapInfo *>(blob);
        uint32_t mask = 0;
        memcpy(&mask, r + kNotifyMask, 4);
        uint64_t last = 0;
        memcpy(&last, r + kNotifyLastTime, 8);
        io_user_reference_t args[12] = {mask, info->swapID};
        unsigned count = 2;
        for (unsigned word = 0; word < 5; ++word) {
            if (!((mask >> word) & 1u)) continue;
            const uint64_t value = (word == 1) ? (info->words[0] - last) : info->words[word];
            const unsigned need = (mask >> 31) ? 2u : 1u;
            if (count + need > 12) continue;
            if (need == 2) {
                args[count++] = static_cast<uint32_t>(value);
                args[count++] = value >> 32;
            } else {
                args[count++] = value;
            }
        }
        memcpy(r + kNotifyLastTime, &info->words[0], 8);
        return extSendAsyncResult(reinterpret_cast<io_user_reference_t *>(r + kNotifyAsyncReference),
                                  kIOReturnSuccess, args, count, kIOUserNotifyOptionCanDrop);
    }

    IOReturn setNotifyTagMaskGated(uint32_t type, void *request, uint32_t mask) override {
        if (type != 3) return kIOReturnBadArgument;
        memcpy(static_cast<unsigned char *>(request) + kNotifyMask, &mask, 4);
        return kIOReturnSuccess;
    }

    IOReturn getDotPitch(uint32_t *pitch) override {
        if (!pitch) return kIOReturnBadArgument;
        uint8_t wCm = 0, hCm = 0;
        opd2404_dp_get_identity(nullptr, nullptr, &wCm, &hCm, nullptr);
        if (wCm && activeWidth) {
            *pitch = static_cast<uint32_t>((static_cast<uint64_t>(activeWidth) * 254ull + (wCm * 50ull)) / (wCm * 100ull));
            return kIOReturnSuccess;
        }
        *pitch = 96;
        return kIOReturnSuccess;
    }

    IOReturn supportedFrameInfo(uint32_t, uint32_t *count, char *key, uint32_t *mask) override {
        if (!count || !key || !mask) return kIOReturnBadArgument;
        *count = 0;
        *mask = 0;
        bzero(key, 64);
        return kIOReturnUnsupported;
    }

    static void reannounceTimerFired(OSObject *owner, IOTimerEventSource *) {
        auto *self = OSDynamicCast(PadExternalDisplay, owner);
        if (!self || !self->connected) return;
        // If WindowServer has not yet submitted a single swap to Display 2 after connecting,
        // re-deliver hotplug(1) + power-on once WindowServer's IOMFB client has registered its
        // hotplug callback (fixes cold-boot black external monitor when DP trained before WS started).
        if (__atomic_load_n(&gExtStats[8], __ATOMIC_RELAXED) == 0u) {
            self->announcePowered(true);
            native_legacy_hotplug_notify(self, 1);
            self->armFallbackVsync();
            if (++self->reannounceTries < 4u && self->reannounceTimer) {
                self->reannounceTimer->setTimeoutMS(750);
            }
        }
    }

    IOReturn newUserClient(task_t task, void *security, UInt32 type, IOUserClient **client) override {
        const IOReturn rc = IOMobileFramebufferLegacy::newUserClient(task, security, type, client);
        if (rc == kIOReturnSuccess && connected &&
            __atomic_load_n(&gExtStats[8], __ATOMIC_RELAXED) == 0u && reannounceTimer) {
            reannounceTries = 0;
            reannounceTimer->setTimeoutMS(350);
        }
        return rc;
    }

    bool finfoSupportIOSharedQueue() override { return false; }
    IOReturn factoryPortal(void *, task_t) override { return kIOReturnUnsupported; }
    IOReturn executeFactoryConfigurations() override { return kIOReturnUnsupported; }
    IOReturn setFrameInfoNotificationState(void *, bool) override { return kIOReturnSuccess; }
    IOReturn notifyCrcReady(uint32_t) override { return kIOReturnSuccess; }
    IOReturn setDisplayDevice(uint32_t) override { return kIOReturnSuccess; }
    // DSPP0..3 belong to CTL0. Never report a successful external
    // transform by writing the internal panel's color controls.
    IOReturn getGammaTable(void *) override { return kIOReturnUnsupported; }
    IOReturn setGammaTable(void *) override { return kIOReturnUnsupported; }
    IOReturn getDisplayMatrix(uint32_t, void *) const override { return kIOReturnUnsupported; }
    IOReturn setDisplayMatrix(uint32_t, const void *) override { return kIOReturnUnsupported; }
    IOReturn setColorRemapMode(uint32_t mode) override { colorRemapMode = mode; return kIOReturnSuccess; }
    IOReturn getColorRemapMode(uint32_t *mode) override {
        if (!mode) return kIOReturnBadArgument;
        *mode = colorRemapMode;
        return kIOReturnSuccess;
    }
    IOReturn swapSetColorMatrix(void *m, uint32_t, uint32_t) override {
        return m ? kIOReturnUnsupported : kIOReturnSuccess;
    }

#define LEAF(n) __attribute__((noreturn, noinline)) void opaque##n() override { padExtBackendGuard(n, this, __builtin_return_address(0)); }
    NATIVE_LEGACY_LEAVES(LEAF)
#undef LEAF
};

OSDefineMetaClassAndStructors(PadExternalDisplay, IOMobileFramebufferLegacy)

extern "C" {
IOService *pad_external_display_allocate(void) {
    return new PadExternalDisplay;
}
void opd2404_ext_display_stats(uint32_t out[12]) {
    if (!out) return;
    for (unsigned i = 0; i < 12; ++i) out[i] = gExtStats[i];
}
}
