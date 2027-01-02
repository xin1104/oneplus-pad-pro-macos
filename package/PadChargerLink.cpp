// SPDX-License-Identifier: BSD-2-Clause-Patent
// Observe the AP/ADSP transport used by the OPD2404 PM8550 charger.
// Snapshot the current descriptors without consuming the remote's messages.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSSharedPtr.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include "QcomSmem.h"
#include "QcomSmp2p.h"

namespace {
inline uint32_t readBe32(const volatile uint8_t *p)
{
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}
} // namespace

// Pure read-only capture of ABL's live Entry FDT sitting in reserved Kernel tail
// (0xB6A1B000 on OPD2404, strictly below PadAudio 0xB7000000). Never writes DRAM.
extern "C" int opd2404_entry_fdt_copy(void *dst, size_t cap, size_t *out_len, uint64_t *out_pa)
{
    constexpr uint64_t kDefaultFdtPa = 0xB6A1B000ULL;
    constexpr uint64_t kMinPa = 0xB6000000ULL;
    constexpr uint64_t kMaxPa = 0xB7000000ULL; // strictly below PadAudio 0xB7000000
    constexpr uint32_t kMaxBytes = 0x200000u;

    uint64_t pa = kDefaultFdtPa;
    (void)PE_parse_boot_argn("opd2404-fdt-pa", &pa, sizeof(pa));
    if (pa < kMinPa || pa >= kMaxPa || (pa & 3ULL) != 0ULL) {
        return EINVAL;
    }

    const uint64_t hdrBase = pa & ~0xFFFULL;
    const uint64_t hdrOff = pa - hdrBase;
    const uint32_t hdrMapLen = static_cast<uint32_t>(((hdrOff + 40ULL + 0xFFFULL) & ~0xFFFULL));
    if (hdrBase + hdrMapLen > kMaxPa) {
        return EINVAL;
    }
    uint32_t total = 0;
    {
        OSSharedPtr<IOMemoryDescriptor> mem(IOMemoryDescriptor::withPhysicalAddress(
            hdrBase, hdrMapLen, kIODirectionIn), OSNoRetain);
        OSSharedPtr<IOMemoryMap> map(mem ? mem->map(kIOMapInhibitCache | kIOMapReadOnly) : nullptr,
                                     OSNoRetain);
        if (!map) {
            return ENOMEM;
        }
        const volatile uint8_t *hdr = reinterpret_cast<const volatile uint8_t *>(map->getVirtualAddress()) + hdrOff;
        const uint32_t magic = readBe32(hdr);
        total = readBe32(hdr + 4);
        const uint32_t version = readBe32(hdr + 20);
        const uint32_t lastComp = readBe32(hdr + 24);
        if (magic != 0xD00DFEEDu || total < 64u || total > kMaxBytes ||
            version < 17u || lastComp > 17u || pa + total > kMaxPa) {
            return ENOENT;
        }
    }

    if (out_len) *out_len = total;
    if (out_pa) *out_pa = pa;
    if (!dst) {
        return 0;
    }
    if (cap < total) {
        return ENOSPC;
    }

    const uint64_t mapLen = ((hdrOff + total + 0xFFFULL) & ~0xFFFULL);
    if (hdrBase + mapLen > kMaxPa) {
        return EINVAL;
    }
    OSSharedPtr<IOMemoryDescriptor> fullMem(IOMemoryDescriptor::withPhysicalAddress(
        hdrBase, static_cast<IOByteCount>(mapLen), kIODirectionIn), OSNoRetain);
    OSSharedPtr<IOMemoryMap> fullMap(fullMem ? fullMem->map(kIOMapInhibitCache | kIOMapReadOnly) : nullptr,
                                     OSNoRetain);
    if (!fullMap) {
        return ENOMEM;
    }
    const volatile uint8_t *src = reinterpret_cast<const volatile uint8_t *>(fullMap->getVirtualAddress()) + hdrOff;
    uint8_t *out = static_cast<uint8_t *>(dst);
    for (uint32_t i = 0; i < total; ++i) {
        out[i] = src[i];
    }
    return 0;
}

extern "C" unsigned opd2404_charger_report(char *out, size_t room)
{
    // /reserved-memory/smem_region@81d00000, /soc/qcom,smp2p-adsp.
    constexpr uint32_t length = 0x200000;
    OSSharedPtr<IOMemoryDescriptor> memory(IOMemoryDescriptor::withPhysicalAddress(
        0x81d00000, length, kIODirectionIn), OSNoRetain);
    OSSharedPtr<IOMemoryMap> map(memory ? memory->map(kIOMapInhibitCache | kIOMapReadOnly) : nullptr,
                                 OSNoRetain);
    int partition = QcomSmemNoTable, slave = -1;
    uint32_t present = 0, fifo[4] = {};
    if (map) {
        QcomSmem smem{reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress()), length};
        QcomSmemPartition part{};
        partition = qcom_smem_partition(&smem, QCOM_SMEM_HOST_APPS, 2, &part);
        constexpr uint16_t items[] = {443, 429, 478, 479, 480};
        if (partition == QcomSmemOk) {
            for (unsigned i = 0; i < sizeof(items) / sizeof(items[0]); ++i) {
                uint32_t at, bytes;
                if (qcom_smem_find(&smem, &part, items[i], &at, &bytes) ||
                    (at & 3) || at > length || bytes > length - at) continue;
                present |= 1u << i;
                if (items[i] == 443 && bytes >= QCOM_SMP2P_ITEM_BYTES) {
                    QcomSmp2p state{};
                    state.in = reinterpret_cast<volatile uint32_t *>(smem.base + at);
                    if (qcom_smp2p_check_in(state.in, 0, 2) == 0) {
                        int entry = qcom_smp2p_find_in(&state, "slave-kernel");
                        if (entry >= 0) slave = static_cast<int>(qcom_smp2p_in_value(&state, entry));
                    }
                } else if (items[i] == 478 && bytes >= 32) {
                    for (unsigned word = 0; word < 4; ++word)
                        fifo[word] = qcom_smem_read32(&smem, at + word * 4);
                }
            }
        }
    }
    int n = snprintf(out, room, "OPD2404 charger-link: map=%u partition=%d items=%x slave=%d fifo=%u,%u,%u,%u\n",
                     map ? 1u : 0u, partition, present, slave, fifo[0], fifo[1], fifo[2], fifo[3]);
    return n > 0 && static_cast<size_t>(n) < room ? static_cast<unsigned>(n) : 0;
}
