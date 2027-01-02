"""Reuse sheng's portable ath12k platform callbacks with the OPD2404 transport."""
from pathlib import Path
import subprocess


def network_source(device: Path, name: str) -> str:
    source = device / "sources/UniXNU-sheng/package" / name
    patch = device / "patches/wifi" / (source.stem + ".patch")
    return subprocess.check_output(
        ["patch", "--silent", "--batch", "--fuzz=0", "--output=-", source, patch],
        text=True,
    )


def compose(device: Path, output: Path):
    donor = device / "sources/UniXNU-sheng/package"
    source = (donor / "WifiProbe.cpp").read_text()

    def part(first, end):
        if source.count(first) != 1 or source.count(end) != 1:
            raise ValueError(f"Review the upstream Wi-Fi platform section starting at {first}")
        return source[source.index(first):source.index(end, source.index(first))]

    arena = part("constexpr unsigned kArenaBlocks", "// Each line carries")
    arena = arena.replace("if (&native_ufs_extra_va == nullptr || !native_ufs_extra_va", "if (!native_ufs_extra_va")
    arena = arena.replace("    n = (n + 63)", "    if (!n || n > gArena.bytes) return nullptr;\n    n = (n + 63)")
    lock_helpers = (
        "#if defined(KERNEL) || defined(XNU_KERNEL_PRIVATE)\n"
        "static IOLock *gArenaLock;\n"
        "static inline void arenaLock() { if (gArenaLock) IOLockLock(gArenaLock); }\n"
        "static inline void arenaUnlock() { if (gArenaLock) IOLockUnlock(gArenaLock); }\n"
        "#else\n"
        "static volatile int gArenaLock;\n"
        "static inline void arenaLock() {\n"
        "#if defined(__aarch64__)\n"
        "    while (__atomic_exchange_n(&gArenaLock, 1, __ATOMIC_ACQUIRE)) __asm__ volatile(\"yield\");\n"
        "#else\n"
        "    while (__atomic_exchange_n(&gArenaLock, 1, __ATOMIC_ACQUIRE)) {}\n"
        "#endif\n"
        "}\n"
        "static inline void arenaUnlock() {\n"
        "    __atomic_store_n(&gArenaLock, 0, __ATOMIC_RELEASE);\n"
        "}\n"
        "#endif\n"
        "struct ArenaFailDiag {\n"
        "    bool failed;\n"
        "    size_t want;\n"
        "    uint32_t freeTotal, freeMax, blocks;\n"
        "    uint32_t cnt[4], kib[4], big[4];\n"
        "};\n"
    )
    arena_init_body = (
        "    gArena.va = native_ufs_extra_va; gArena.iova = native_ufs_extra_iova; gArena.bytes = native_ufs_extra_bytes;\n"
        "    gArena.blocks[0] = {4096, (uint32_t)(gArena.bytes - 4096), false}; gArena.count = 1;   // the first page is the interrupt sink\n"
        "    gArena.used = gArena.peak = 4096; gArena.failures = 0;\n"
        "    bzero(gArena.va, gArena.bytes);"
    )
    arena_init_locked = (
        "#if defined(KERNEL) || defined(XNU_KERNEL_PRIVATE)\n"
        "    if (!gArenaLock) gArenaLock = IOLockAlloc();\n"
        "    if (!gArenaLock) return false;\n"
        "#else\n"
        "    gArenaLock = 0;\n"
        "#endif\n"
        "    arenaLock();\n"
        "    gArena.va = native_ufs_extra_va; gArena.iova = native_ufs_extra_iova; gArena.bytes = native_ufs_extra_bytes;\n"
        "    gArena.blocks[0] = {4096, (uint32_t)(gArena.bytes - 4096), false}; gArena.count = 1;   // the first page is the interrupt sink\n"
        "    gArena.used = gArena.peak = 4096; gArena.failures = 0;\n"
        "    uint8_t *initVa = gArena.va; const size_t initBytes = gArena.bytes;\n"
        "    arenaUnlock();\n"
        "    bzero(initVa, initBytes);"
    )
    alloc_ok_old = (
        "        bzero(p, n);\n"
        "        if (bus) *bus = gArena.iova + start;\n"
        "        return p;"
    )
    alloc_ok_new = (
        "        if (outLen) *outLen = n;\n"
        "        if (bus) *bus = gArena.iova + start;\n"
        "        return p;"
    )
    alloc_fail_old = (
        "    ++gArena.failures;\n"
        "    uint32_t freeTotal = 0, freeMax = 0;\n"
        "    for (unsigned i = 0; i < gArena.count; ++i) if (!gArena.blocks[i].used) {freeTotal += gArena.blocks[i].size; if (gArena.blocks[i].size > freeMax) freeMax = gArena.blocks[i].size;}\n"
        "    char line[96];\n"
        '    snprintf(line, sizeof line, "dma window full: want %zu free %u largest %u blocks %u", n, freeTotal, freeMax, gArena.count);\n'
        "    pLog(3, line);\n"
        "    // used blocks by size class: up to 4 KiB, 64 KiB, 512 KiB, larger (count and KiB)\n"
        "    uint32_t cnt[4] = {0, 0, 0, 0}, kib[4] = {0, 0, 0, 0}, big[4] = {0, 0, 0, 0};\n"
        "    for (unsigned i = 0; i < gArena.count; ++i) if (gArena.blocks[i].used) {\n"
        "        const uint32_t sz = gArena.blocks[i].size;\n"
        "        const unsigned c = sz <= 4096 ? 0 : sz <= 65536 ? 1 : sz <= 524288 ? 2 : 3;\n"
        "        ++cnt[c]; kib[c] += sz / 1024;\n"
        "        for (unsigned k = 0; k < 4; ++k) if (sz > big[k]) {for (unsigned m = 3; m > k; --m) big[m] = big[m - 1]; big[k] = sz; break;}\n"
        "    }\n"
        '    snprintf(line, sizeof line, "dma used: <=4K %u/%uK <=64K %u/%uK <=512K %u/%uK more %u/%uK", cnt[0], kib[0], cnt[1], kib[1], cnt[2], kib[2], cnt[3], kib[3]);\n'
        "    pLog(3, line);\n"
        '    snprintf(line, sizeof line, "dma largest used: %u %u %u %u", big[0], big[1], big[2], big[3]);\n'
        "    pLog(3, line);\n"
        "    return nullptr;"
    )
    alloc_fail_new = (
        "    ++gArena.failures;\n"
        "    diag.failed = true;\n"
        "    diag.want = n;\n"
        "    diag.blocks = gArena.count;\n"
        "    for (unsigned i = 0; i < gArena.count; ++i) if (!gArena.blocks[i].used) {diag.freeTotal += gArena.blocks[i].size; if (gArena.blocks[i].size > diag.freeMax) diag.freeMax = gArena.blocks[i].size;}\n"
        "    for (unsigned i = 0; i < gArena.count; ++i) if (gArena.blocks[i].used) {\n"
        "        const uint32_t sz = gArena.blocks[i].size;\n"
        "        const unsigned c = sz <= 4096 ? 0 : sz <= 65536 ? 1 : sz <= 524288 ? 2 : 3;\n"
        "        ++diag.cnt[c]; diag.kib[c] += sz / 1024;\n"
        "        for (unsigned k = 0; k < 4; ++k) if (sz > diag.big[k]) {for (unsigned m = 3; m > k; --m) diag.big[m] = diag.big[m - 1]; diag.big[k] = sz; break;}\n"
        "    }\n"
        "    return nullptr;"
    )
    alloc_wrapper = (
        "void *arenaAlloc(size_t n, uint64_t *bus) {\n"
        "    size_t allocLen = 0;\n"
        "    ArenaFailDiag diag{};\n"
        "    arenaLock();\n"
        "    void *r = arenaAllocLocked(n, bus, &allocLen, diag);\n"
        "    arenaUnlock();\n"
        "    if (r) {\n"
        "        bzero(r, allocLen);\n"
        "        return r;\n"
        "    }\n"
        "    if (diag.failed) {\n"
        "        char line[96];\n"
        '        snprintf(line, sizeof line, "dma window full: want %zu free %u largest %u blocks %u", diag.want, diag.freeTotal, diag.freeMax, diag.blocks);\n'
        "        pLog(3, line);\n"
        '        snprintf(line, sizeof line, "dma used: <=4K %u/%uK <=64K %u/%uK <=512K %u/%uK more %u/%uK", diag.cnt[0], diag.kib[0], diag.cnt[1], diag.kib[1], diag.cnt[2], diag.kib[2], diag.cnt[3], diag.kib[3]);\n'
        "        pLog(3, line);\n"
        '        snprintf(line, sizeof line, "dma largest used: %u %u %u %u", diag.big[0], diag.big[1], diag.big[2], diag.big[3]);\n'
        "        pLog(3, line);\n"
        "    }\n"
        "    return nullptr;\n"
        "}\n"
        "static void arenaFreeLocked(void *p) {"
    )
    for anchor, label in (
        ("constexpr unsigned kArenaBlocks", "arena header for gArenaLock"),
        (arena_init_body, "arenaInit body for gArenaLock"),
        ("void *arenaAlloc(size_t n, uint64_t *bus) {", "arenaAlloc signature"),
        (alloc_ok_old, "arenaAlloc success bzero"),
        (alloc_fail_old, "arenaAlloc failure diagnostics"),
        ("void arenaFree(void *p) {", "arenaFree signature"),
        ("bool gMsiAttached;", "pPoll gMsiAttached declaration"),
        ("nw_wifi_irq_mode(gMsiAttached);", "pPoll gMsiAttached atomic load"),
    ):
        if arena.count(anchor) != 1:
            raise ValueError(f"Review {label}")
    arena = lock_helpers + arena
    arena = arena.replace(arena_init_body, arena_init_locked, 1)
    arena = arena.replace("void *arenaAlloc(size_t n, uint64_t *bus) {",
                          "static void *arenaAllocLocked(size_t n, uint64_t *bus, size_t *outLen, ArenaFailDiag &diag) {", 1)
    arena = arena.replace(alloc_ok_old, alloc_ok_new, 1)
    arena = arena.replace(alloc_fail_old, alloc_fail_new, 1)
    arena = arena.replace("void arenaFree(void *p) {", alloc_wrapper, 1)
    arena = arena.replace(
        "bool gMsiAttached;",
        "constexpr uint32_t kMsiIdle = 0u;\n"
        "constexpr uint32_t kMsiAttached = 1u;\n"
        "constexpr uint32_t kMsiStormMuted = 2u;\n"
        "volatile uint32_t gMsiState;",
        1,
    )
    arena = arena.replace(
        "nw_wifi_irq_mode(gMsiAttached);",
        "nw_wifi_irq_mode(__atomic_load_n(&gMsiState, __ATOMIC_ACQUIRE) == kMsiAttached);",
        1,
    )
    arena += "void arenaFree(void *p) { arenaLock(); arenaFreeLocked(p); arenaUnlock(); }\n"
    alloc = part("void pHalt() {", "// Data-backed firmware files")
    alloc = alloc.replace("uint64_t pDmaMap(void *p, size_t, int)", "uint64_t pDmaMap(void *p, size_t n, int)")
    alloc = alloc.replace("return gArena.iova + ((uint8_t *)p - gArena.va);",
                          "const size_t offset=(uint8_t *)p-gArena.va;\n"
                          "    return n <= gArena.bytes-offset ? gArena.iova+offset : 0;")
    alloc = alloc.replace("void pDmaSync(uint64_t, size_t, int) {}", 'void pDmaSync(uint64_t, size_t, int) { __asm__ volatile("dsb sy" ::: "memory"); }')
    firmware = part("struct FwCache {", "// Configuration space of the endpoint")
    cfg = part("uint32_t gPcieCap, gMsiCap;", "// The network side (WifiNet.cpp)")
    cfg = cfg.replace("    const uint32_t w = gCfg[(o & ~3u) / 4];",
                      "    if ((size != 1 && size != 2 && size != 4) || o > 4096u-size || (o & (size-1))) return -1;\n"
                      "    const uint32_t w = gCfg[(o & ~3u) / 4];")
    cfg = cfg.replace("    if (size == 4)", "    if ((size != 1 && size != 2 && size != 4) || o > 4096u-size || (o & (size-1))) return -1;\n    if (size == 4)")
    control = part("struct ControlClient {", "void wifiStack(volatile")
    control += (
        "\nvoid controlKickClient() {\n"
        "    if (!gControlLock) return;\n"
        "    IOLockLock(gControlLock);\n"
        "    nw_control_stats stats{};\n"
        "    nw_wifi_control_stats_get(&stats);\n"
        "    const bool active = gControlRef && gControlClient && stats.active_session != gControlClient->session;\n"
        "    const uint32_t unit = active ? gControlClient->unit : 0;\n"
        "    IOLockUnlock(gControlLock);\n"
        "    if (active) {\n"
        "        uint8_t bye = 0;\n"
        "        if (ctl_enqueuedata(gControlRef, unit, &bye, sizeof(bye), CTL_DATA_EOR))\n"
        "            native_wifi_logf(3, \"wifi: stale control client, retry on next session check\");\n"
        "    }\n"
        "}\n"
    )
    (output / "PadAth12kCallbacks.inc").write_text(arena + alloc + firmware + cfg + control)
    (output / "WifiFirmware.c").write_text(network_source(device, "WifiFirmware.c"))
    # The donor's optional scheduler diagnostics depend on its BootUiTraceProbe.
    # Keep the traffic and stall counters on this board.
    net = network_source(device, "WifiNet.cpp")
    # Count the public Apple80211 calls that reach this board. Auto-join and
    # the station's own scans do not pass this entry point.
    dispatch = "    int e = apple80211(cmd == SIOCSA80211, *rq);"
    if net.count(dispatch) != 1:
        raise ValueError("Review sheng's Apple80211 dispatch entry")
    # Count requests with ciaddr set (renewing or rebinding), and replies, at
    # the same en0 boundaries where the donor already inspects DHCP options.
    dhcp_log = '  static unsigned shown[2]; if (shown[out]++ < 24 && bl >= 240)'
    if net.count(dhcp_log) != 1:
        raise ValueError("Review the donor DHCP message decoder")
    net = net.replace(dhcp_log,
                      '  if (bl >= 240 && b[1] == 1 && b[2] == 6 && !memcmp(b + 28, gMac, 6)\n'
                      '      && b[236] == 99 && b[237] == 130 && b[238] == 83 && b[239] == 99\n'
                      '      && ((out && sp == 68 && dp == 67 && b[0] == 1) || (!out && sp == 67 && dp == 68 && b[0] == 2))) {\n'
                      '    observe_dhcp(out, msg, (b[12] | b[13] | b[14] | b[15]) != 0,\n'
                      '        uint32_t(b[4]) << 24 | uint32_t(b[5]) << 16 | uint32_t(b[6]) << 8 | b[7]);\n'
                      '    if (!out && msg == 5 && opd2404_wifi_ipv4_addr_observed) opd2404_wifi_ipv4_addr_observed(b + 16);\n'
                      '  }\n' + dhcp_log)
    sample = '  lastIn = stats.packets_in; lastFrames = gRxFrames;'
    if net.count(sample) != 1:
        raise ValueError("Review the en0 input accounting sample")
    net = net.replace(sample, sample + '\n  opd2404_wifi_input_progress(lastFrames, lastIn, !moving && offered && !stalled);')
    ipv4_seen = '    seen = b[0] && b[0] != 127 && b[0] < 224 && !(b[0] == 169 && b[1] == 254);'
    if net.count(ipv4_seen) != 1:
        raise ValueError("Review has_ipv4_address() in WifiNet.cpp")
    net = net.replace(ipv4_seen, ipv4_seen + '\n    if (seen && opd2404_wifi_ipv4_addr_observed) opd2404_wifi_ipv4_addr_observed(b);')
    net = ('#include <stdint.h>\n'
           'extern "C" void opd2404_wifi_request_observed(bool, bool, bool, int);\n'
           'extern "C" void opd2404_wifi_dhcp(bool, unsigned, bool, uint32_t);\n'
           'extern "C" void opd2404_wifi_ipv4_addr_observed(const uint8_t *) __attribute__((weak_import));\n'
           'extern "C" void opd2404_wifi_input_progress(unsigned, uint64_t, bool);\n'
           'extern "C" void opd2404_wifi_country_get(unsigned, int);\n' +
           net.replace(dispatch, dispatch +
                       "\n    if (cmd == SIOCGA80211 && rq->req_type == kCountryCode) opd2404_wifi_country_get(len, e);"
                       "\n    opd2404_wifi_request_observed(ifp == kKernelRequest,\n"
                       "        cmd == SIOCSA80211 && (rq->req_type == kScanReq || rq->req_type == kScanReqMultiple),\n"
                       "        cmd == SIOCSA80211 && rq->req_type == kAssociate, e);"))
    first = net.index("    // Where the interface's input thread stands")
    end = net.index("\n  }", first)
    net = net[:first] + net[end:]
    first = net.index("  if (stalled > 3) return;")
    end = net.index("\n}", first)
    (output / "WifiNet.cpp").write_text(net[:first] + net[end:])
