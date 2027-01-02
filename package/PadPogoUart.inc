// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 Tinno one-wire cover, QUP1 SE7. The worker is the sole UART/HID owner.
#include <sys/errno.h>
#include "PadPogoPower.h"
extern "C" IOService *opd2404_pogo_attach(IOService *, void *, void *, const uint8_t *, unsigned);
extern "C" void opd2404_pogo_close(IOService *);
extern "C" IOReturn opd2404_pogo_send(IOService *, const uint8_t *, unsigned);
extern "C" void opd2404_pogo_sync_status(IOService *, const uint8_t *, unsigned);
extern "C" bool opd2404_pogo_keys(IOService *, const uint8_t *);
extern "C" bool opd2404_pogo_peek_led(IOService *, uint64_t *, uint8_t *, bool *, int *);
extern "C" bool opd2404_pogo_consumer(IOService *, uint16_t);
extern "C" int opd2404_backlight_step(int32_t) __attribute__((weak_import));
extern "C" void opd2404_pogo_set_serial(IOService *, const char *);
extern "C" void opd2404_pogo_battery(IOService *, uint8_t, uint8_t, uint8_t, int);
extern "C" void opd2404_cover_wireless_set_provider(IOService *);
extern "C" void opd2404_cover_wireless_release(void);
extern "C" void opd2404_pogo_set_pad_releasing(IOService *, bool);
extern "C" void opd2404_cover_wired_state(bool);
extern "C" int opd2404_sensors_hall_closed(void) __attribute__((weak_import));

extern "C" unsigned opd2404_hid_clients(IOService *);
extern "C" IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
extern "C" IOReturn armcpu_spi_mask(uint32_t, bool);

// Stock interrupts-extended on QUP1 SE7: GIC SPI 579, level high.
static constexpr unsigned pogoIntid = 32 + 579;
static constexpr uint32_t pogoRxEvents = (1u << 26) | (1u << 27); // watermark and last word
static unsigned pogoIrqs;

struct PadPogoStats {
    unsigned stage, firmware, interface, clock, status, wake, power, bytes, frames;
    unsigned syncs, bad, attaches, reports, rejected, awakeAcks, presses, releases, clients;
    unsigned padFrames, padContacts, padBad, padMoves, padScrolls, padClicks, padTaps, padRejected;
    unsigned padGestures, mediaKeys, padTouchReports, padLifts, padPalmSuppressed;
    unsigned battValid, battLevel, battCharge, battRawState, battCurrentMa, battPackets, battQueries, battLastSub;
    unsigned irqReady, waits, timeouts, polls;
};
static PadPogoStats pogoStats;
#define POGO_SET(field, value) __atomic_store_n(&pogoStats.field, unsigned(value), __ATOMIC_RELAXED)
#define POGO_COUNT(field) __atomic_add_fetch(&pogoStats.field, 1u, __ATOMIC_RELAXED)

static uint16_t pogoCrc(const uint8_t *data, unsigned length)
{
    uint16_t crc = 0xc596;
    while (length--) {
        crc ^= uint16_t(*data++) << 8;
        for (unsigned i = 0; i < 8; ++i)
            crc = (crc & 0x8000) ? uint16_t((crc << 1) ^ 0x8005) : uint16_t(crc << 1);
    }
    return crc;
}

struct PadPogoRx {
    uint8_t frame[5 + 255 + 5]{}; // start, addresses, command, size, payload, CRC, FE AA AA
    unsigned preamble = 0, used = 0;
    bool feed(uint8_t b) {
        if (!used) {
            if (b == 0x55) { if (preamble < 8) ++preamble; return false; }
            bool start = preamble >= 4 && (b == 0xf1 || b == 0xf2);
            preamble = 0;
            if (!start) return false;
        }
        frame[used++] = b;
        if ((used == 2 && b != 0xa1) || (used == 3 && b != 0xa2)) { used = 0; return false; }
        if (used < 5 || used != 10u + frame[4]) return false;
        unsigned end = 5u + frame[4];
        used = 0;
        bool valid = frame[end + 2] == 0xfe && frame[end + 3] == 0xaa && b == 0xaa &&
                     pogoCrc(frame, end) == ((uint16_t(frame[end]) << 8) | frame[end + 1]);
        if (!valid) POGO_COUNT(bad);
        return valid;
    }
};

// Tinno power-up and heartbeat packets put the cover's wireless identity at
// different offsets. Publish one complete value so a quick swap cannot mix the
// name of one cover with the address of another. Bytes are in HCI wire order.
static constexpr char pogoLastIdentity[] = "CaihongLastContactCoverIdentity";
static void pogoWirelessIdentity(IOService *keyboard, IORegistryEntry *radioNode,
                                 const uint8_t *data, unsigned size)
{
    if (size < 2 || data[1] != 2 || (data[0] != 1 && data[0] != 5)) return;
    const unsigned brandAt = data[0] == 1 ? 2 : 3;
    if (size < brandAt + 7) return;
    static const char *const names[] = {
        "OPPO Pad 3 Pro Keyboard", "OnePlus Pad Pro Keyboard", "OnePlus Pad Smart Keyboard"
    };
    const unsigned brand = data[brandAt];
    const uint8_t *addr = data + brandAt + 1;
    static const uint8_t zero[6]{}, ones[6] = {255,255,255,255,255,255};
    static const char property[] = "CaihongCoverBluetoothIdentity";
    auto *prior = OSDynamicCast(OSDictionary, keyboard->getProperty(property));
    if (!memcmp(addr, zero, 6) || !memcmp(addr, ones, 6)) {
        if (prior) keyboard->removeProperty(property);
        if (radioNode) radioNode->removeProperty(pogoLastIdentity);
        return;
    }
    if (prior) {
        auto *bytes = OSDynamicCast(OSData, prior->getObject("AddressLE"));
        auto *number = OSDynamicCast(OSNumber, prior->getObject("Brand"));
        if (bytes && number && bytes->getLength() == 6 && number->unsigned8BitValue() == brand &&
            !memcmp(bytes->getBytesNoCopy(), addr, 6)) {
            if (radioNode && radioNode->getProperty(pogoLastIdentity) != prior)
                radioNode->setProperty(pogoLastIdentity, prior);
            return;
        }
        keyboard->removeProperty(property);
        if (radioNode) radioNode->removeProperty(pogoLastIdentity);
    }
    auto *identity = OSDictionary::withCapacity(3);
    auto *bytes = OSData::withBytes(addr, 6);
    auto *number = OSNumber::withNumber(brand, 8);
    auto *name = brand && brand <= sizeof(names)/sizeof(names[0]) ? OSString::withCString(names[brand-1]) : nullptr;
    if (identity && bytes && number && identity->setObject("AddressLE", bytes) &&
        identity->setObject("Brand", number) && (!name || identity->setObject("Name", name))) {
        if (keyboard->setProperty(property, identity) && radioNode)
            radioNode->setProperty(pogoLastIdentity, identity);
        char macStr[20];
        snprintf(macStr, sizeof(macStr), "%02x:%02x:%02x:%02x:%02x:%02x",
                 addr[5], addr[4], addr[3], addr[2], addr[1], addr[0]);
        opd2404_pogo_set_serial(keyboard, macStr);
    }
    OSSafeReleaseNULL(name);
    OSSafeReleaseNULL(number);
    OSSafeReleaseNULL(bytes);
    OSSafeReleaseNULL(identity);
}

static void pogoBits(void *baseAddr, unsigned offset, uint32_t mask, uint32_t value)
{
    writeRegister(baseAddr, offset, (readRegister(baseAddr, offset) & ~mask) | (value & mask));
}

// Match the SM8650 GCC's actual DFS table before selecting an engine level.
// Without DFS use the stock S7 RCG entry for 14.7456 MHz from GPLL0_OUT_EVEN.
static unsigned pogoBaudClock(void *clock, void *se)
{
    constexpr unsigned rcg = 0x770;
    uint32_t dfs = readRegister(clock, rcg + 0x14);
    if (dfs == UINT32_MAX) return 0;
    if (dfs & 1) {
        for (unsigned level = 0; level < 8; ++level) {
            const uint32_t cfg = readRegister(clock, rcg + 0x1c + 4 * level);
            if (((cfg >> 8) & 7) != 6 || ((cfg >> 12) & 3) != 2) continue;
            const uint32_t m = readRegister(clock, rcg + 0x5c + 4 * level) & 0xffff;
            const uint32_t n = m + (~readRegister(clock, rcg + 0x9c + 4 * level) & 0xffff);
            const unsigned prediv = (cfg & 31) ? (cfg & 31) + 1 : 2;
            uint64_t target = uint64_t(14745600) * n * prediv;
            uint64_t numerator = uint64_t(600000000) * m;
            if (!target || !numerator || numerator % target) continue;
            unsigned div = unsigned(numerator / target);
            if (div > 0xfff) continue;
            writeRegister(se, SE_GENI_CLK_SEL, level);
            return div;
        }
        return 0;
    }
    if (readRegister(clock, rcg) & 1) return 0;
    pogoBits(clock, rcg + 8, 0xffff, 768);
    pogoBits(clock, rcg + 12, 0xffff, ~(15625u - 768u));
    pogoBits(clock, rcg + 16, 0xffff, ~15625u);
    pogoBits(clock, rcg + 4, 0x371f, 0x2601);
    pogoBits(clock, rcg, 1, 1);
    for (unsigned i = 0; i < 100; ++i) {
        if (!(readRegister(clock, rcg) & 1)) return 1;
        IODelay(1);
    }
    return 0;
}

static bool pogoInitUart(void *clock, void *se)
{
    const uint32_t fw = readRegister(se, GENI_FW_REVISION_RO);
    const uint32_t interface = readRegister(se, GENI_IF_DISABLE_RO);
    const uint32_t status = readRegister(se, SE_GENI_STATUS);
    POGO_SET(firmware, fw); POGO_SET(interface, interface); POGO_SET(status, status);
    if (((fw >> 8) & 255) != 2 || (interface & GENI_FIFO_IF_DISABLE) || (status & 0x1001)) return false;
    const unsigned depth = (readRegister(se, 0xe28) >> 16) & 0xff;
    if (depth < 8) return false;
    const unsigned divider = pogoBaudClock(clock, se);
    POGO_SET(clock, divider);
    if (!divider) return false;
    writeRegister(se, GENI_SER_M_CLK_CFG, (divider << 4) | 1);
    writeRegister(se, 0x4c, (divider << 4) | 1);
    pogoBits(se, SE_GENI_CGC_CTRL, 0x7f, 0x7f);
    pogoBits(se, SE_DMA_GENERAL_CFG, 0xf, 0xf);
    writeRegister(se, GENI_OUTPUT_CTRL, 0x7f);
    writeRegister(se, GENI_FORCE_DEFAULT_REG, 1);
    writeRegister(se, SE_GSI_EVENT_EN, 0);
    writeRegister(se, SE_IRQ_EN, 0); // keep the line quiet until its owner is registered
    pogoBits(se, SE_GENI_DMA_MODE_EN, 1, 0);
    writeRegister(se, 0x240, 0x431c); // stock four-pad UART routing, TX2/RX3
    writeRegister(se, 0x22c, 0);
    writeRegister(se, 0x25c, 2); // ignore CTS
    writeRegister(se, 0x268, 8);
    writeRegister(se, 0x26c, 0);
    writeRegister(se, 0x280, 0);
    writeRegister(se, 0x28c, 8);
    writeRegister(se, 0x294, 160);
    writeRegister(se, 0x2a4, 0);
    writeRegister(se, 0x2a8, 0);
    // Four 8-bit words, LSB first, low byte in FIFO bits 7:0.
    const unsigned packing[] = {SE_GENI_TX_PACKING_CFG0, SE_GENI_RX_PACKING_CFG0};
    for (unsigned off : packing) {
        writeRegister(se, off, 0xe | (0x10eu << 10));
        writeRegister(se, off + 4, 0x20e | (0x30fu << 10));
    }
    writeRegister(se, SE_GENI_BYTE_GRAN, 0);
    writeRegister(se, SE_GENI_RX_WATERMARK_REG, 1);
    writeRegister(se, SE_GENI_RX_RFR_WATERMARK_REG, depth - 2);
    writeRegister(se, SE_GENI_M_IRQ_CLEAR, UINT32_MAX);
    writeRegister(se, SE_GENI_S_IRQ_CLEAR, UINT32_MAX);
    writeRegister(se, 0x630, (1u << 27) | 0xe0); // start continuous RX, drop framing/break errors
    IODelay(40);
    const uint32_t active = readRegister(se, SE_GENI_STATUS);
    POGO_SET(status, active);
    return active & (1u << 12);
}

// Send one framed Tinno host->cover packet (0x55*8, 0xf1, 0xa2, 0xa1, payload, CRC16, 0xfe, 0xaa*4).
extern "C" IOReturn opd2404_pogo_uart_write(void *se, void *txEnable, const uint8_t *payload, unsigned len)
{
    if (!payload || !len || len > 24) return kIOReturnBadArgument;
    if (readRegister(se, SE_GENI_STATUS) & 1) return kIOReturnBusy;
    uint8_t packet[8 + 3 + 24 + 2 + 5]{};
    memset(packet, 0x55, 8);
    packet[8] = 0xf1;
    packet[9] = 0xa2;
    packet[10] = 0xa1;
    memcpy(packet + 11, payload, len);
    const unsigned crcOffset = 11 + len;
    const uint16_t crc = pogoCrc(packet + 8, 3 + len);
    packet[crcOffset] = uint8_t(crc >> 8);
    packet[crcOffset + 1] = uint8_t(crc);
    packet[crcOffset + 2] = 0xfe;
    memset(packet + crcOffset + 3, 0xaa, 4);
    const unsigned total = crcOffset + 7;

    writeRegister(txEnable, 4, 2);
    IODelay(450);
    writeRegister(se, SE_GENI_M_IRQ_CLEAR, 1); // command done; RX interrupt belongs to worker
    writeRegister(se, 0x270, total);
    writeRegister(se, SE_GENI_M_CMD0, 1u << 27);
    for (unsigned i = 0; i < total; i += 4) {
        uint32_t word = 0;
        for (unsigned j = 0; j < 4 && i + j < total; ++j)
            word |= uint32_t(packet[i + j]) << (8 * j);
        writeRegister(se, SE_GENI_TX_FIFOn, word);
    }
    for (unsigned i = 0; i < 100 && !(readRegister(se, SE_GENI_M_IRQ_STATUS) & 1); ++i) IODelay(10);
    const bool finished = (readRegister(se, SE_GENI_M_IRQ_STATUS) & 1) != 0;
    IODelay(300);
    writeRegister(txEnable, 4, 0);
    return finished ? kIOReturnSuccess : kIOReturnTimeout;
}

extern "C" void opd2404_display_sleep_request(bool sleep) __attribute__((weak_import));
extern "C" bool opd2404_system_sleep_in_progress(void) __attribute__((weak_import));

static inline bool pogoWiredInputBlocked()
{
    const bool lidClosed = opd2404_sensors_hall_closed && opd2404_sensors_hall_closed() != 0;
    const bool sysSleeping = opd2404_system_sleep_in_progress && opd2404_system_sleep_in_progress();
    return lidClosed || sysSleeping;
}

static void pogoWakeDisplayForInput()
{
    if (opd2404_display_sleep_request && padDisplayAsleep() && !pogoWiredInputBlocked())
        opd2404_display_sleep_request(false);
}

static void pogoWakeCover(IOService *keyboard)
{
    static const uint8_t cmd[] = {0x3a, 3, 2, 1, 0};
    opd2404_pogo_send(keyboard, cmd, sizeof(cmd));
}

static void pogoSleepCover(IOService *keyboard)
{
    static const uint8_t cmd[] = {0x3a, 3, 2, 1, 1};
    opd2404_pogo_send(keyboard, cmd, sizeof(cmd));
}

static void pogoQueryBattery(IOService *keyboard, uint8_t subCmd)
{
    const uint8_t cmd[] = {0x3a, 3, subCmd, 1, 1};
    if (opd2404_pogo_send(keyboard, cmd, sizeof(cmd)) == kIOReturnSuccess) POGO_COUNT(battQueries);
}

static uint64_t pogoTicks()
{
    uint64_t value;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(value));
    return value;
}

#include "PadPogoTrackpad.inc"

static IOLock *pogoPadLock;
static IOService *pogoActiveKeyboard;
static PadPogoTrackpad *pogoActivePad;
static uint64_t pogoLastInjectTicks;
static int32_t pogoPowerEnable = 1;

extern "C" int opd2404_pogo_get_power(int32_t *out)
{
    if (!out) return EINVAL;
    *out = __atomic_load_n(&pogoPowerEnable, __ATOMIC_ACQUIRE);
    return 0;
}

extern "C" int opd2404_pogo_set_power(int32_t enable)
{
    const int32_t val = enable ? 1 : 0;
    __atomic_store_n(&pogoPowerEnable, val, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&pogoIrqs);
    return 0;
}

static PadPogoTrackpad pogoWirelessPad;

static void pogoReleasePad(IOService *kb, PadPogoTrackpad &pad)
{
    if (pad.count || pad.buttons) {
        opd2404_pogo_set_pad_releasing(kb, true);
        const bool released = pad.submit(kb, nullptr, 0, 0);
        opd2404_pogo_set_pad_releasing(kb, false);
        if (!released) return;
    }
    pad = {};
}

extern "C" bool opd2404_pogo_wireless_pad_pending(void)
{
    return pogoWirelessPad.pendingRelease() || pogoWirelessPad.count != 0 || pogoWirelessPad.buttons != 0;
}

extern "C" void opd2404_pogo_wireless_pad_update(IOService *kb, const uint8_t *buf, size_t len)
{
    if (!kb || !buf || !len) return;
    if (len == 1 && buf[0] == 0xff) {
        pogoReleasePad(kb, pogoWirelessPad);
    } else if (len >= 2 && len <= 30) {
        pogoWirelessPad.update(kb, buf, static_cast<unsigned>(len));
    }
}

extern "C" int opd2404_pogo_pad_inject(const uint8_t *buf, size_t len)
{
    IOLock *lock = __atomic_load_n(&pogoPadLock, __ATOMIC_ACQUIRE);
    if (!lock) return ENXIO;
    IOLockLock(lock);
    IOService *kb = pogoActiveKeyboard;
    PadPogoTrackpad *pad = pogoActivePad;
    int rc = ENXIO;
    if (kb && pad && pogoWiredInputBlocked()) {
        pogoReleasePad(kb, *pad);
        rc = 0;
    } else if (kb && pad) {
        __atomic_store_n(&pogoLastInjectTicks, pogoTicks(), __ATOMIC_RELEASE);
        if (len == 1 && buf[0] == 0xff) {
            rc = pad->submit(kb, nullptr, 0, 0) ? 0 : EIO;
        } else if (len >= 2 && len <= 30) {
            pad->update(kb, buf, static_cast<unsigned>(len));
            rc = 0;
        } else {
            rc = EINVAL;
        }
    }
    IOLockUnlock(lock);
    return rc;
}

extern "C" void opd2404_pogo_wake_worker(void)
{
    thread_wakeup((event_t)&pogoIrqs);
}

static void pogoReceiverIrq(void *)
{
    armcpu_spi_mask(pogoIntid, true);
    __atomic_add_fetch(&pogoIrqs, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&pogoIrqs);
}

static bool pogoWaitForData(unsigned generation, unsigned ms)
{
    uint64_t deadline;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    if (assert_wait_deadline((event_t)&pogoIrqs, THREAD_UNINT, deadline) != THREAD_WAITING)
        return false;
    if (generation != __atomic_load_n(&pogoIrqs, __ATOMIC_ACQUIRE)) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        return false;
    }
    POGO_COUNT(waits);
    return thread_block(THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT;
}

static void pogoServe(IOService *provider, void *se, void *dir, void *wake, void *rail)
{
    IOService *keyboard = nullptr;
    // This boot-local hint survives removal of the wired HID service. Pairing
    // and peer authentication remain the Bluetooth stack's responsibility.
    OSSharedPtr<IORegistryEntry> radioNode(IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane), OSNoRetain);
    PadPogoRx rx{};
    PadPogoTrackpad pad{};
    if (!__atomic_load_n(&pogoPadLock, __ATOMIC_ACQUIRE)) {
        if (IOLock *l = IOLockAlloc()) __atomic_store_n(&pogoPadLock, l, __ATOMIC_RELEASE);
    }
    bool powered = (readRegister(rail, 4) & 2) != 0;
    bool held = false;
    bool backAsEsc = false;
    bool searchHeld = false;
    bool searchCombo = false;
    uint64_t searchDownTicks = 0;
    uint8_t searchLatchOrig[6]{};
    uint8_t searchLatchMapped[6]{};
    bool coverLcdAsleep = false;
    bool needWakeAck = false;
    uint64_t wakeDeadline = 0;
    bool capsPhysDown = false;
    uint64_t capsPressTicks = 0;
    uint64_t capsHoldDeadline = 0;
    uint64_t appliedLedSeq = 0;
    uint64_t lastLedTx = 0;
    uint8_t lastKeys[8]{};
    auto submitMergedKeys = [&](IOService *kb, uint64_t curTicks) -> bool {
        uint8_t merged[8];
        memcpy(merged, lastKeys, sizeof(merged));
        if (capsHoldDeadline && curTicks < capsHoldDeadline) {
            bool present = false;
            for (unsigned slot = 2; slot < 8; ++slot) {
                if (merged[slot] == 0x39) { present = true; break; }
            }
            if (!present) {
                for (unsigned slot = 2; slot < 8; ++slot) {
                    if (merged[slot] == 0) { merged[slot] = 0x39; break; }
                }
            }
        }
        // 先解除已松开物理键的 Search 组合重映射锁存，避免提前松开 Search 键导致仍在按住的键回退为原键码
        for (unsigned j = 0; j < 6; ++j) {
            if (!searchLatchOrig[j]) continue;
            bool stillDown = false;
            for (unsigned slot = 2; slot < 8; ++slot) {
                if (merged[slot] == searchLatchOrig[j]) { stillDown = true; break; }
            }
            if (!stillDown) {
                searchLatchOrig[j] = 0;
                searchLatchMapped[j] = 0;
            }
        }
        bool anySearchKey = false;
        for (unsigned slot = 2; slot < 8; ++slot) {
            const uint8_t orig = merged[slot];
            if (orig <= 3) continue;
            uint8_t latched = 0;
            for (unsigned j = 0; j < 6; ++j) {
                if (searchLatchOrig[j] == orig) { latched = searchLatchMapped[j]; break; }
            }
            if (latched) {
                merged[slot] = latched;
                if (searchHeld) anySearchKey = true;
            } else if (searchHeld) {
                uint8_t remapped = orig;
                switch (orig) {
                case 0x52: remapped = 0x4b; break; // Up -> Page Up
                case 0x51: remapped = 0x4e; break; // Down -> Page Down
                case 0x50: remapped = 0x4a; break; // Left -> Home
                case 0x4f: remapped = 0x4d; break; // Right -> End
                case 0x2a: remapped = 0x4c; break; // Backspace -> Forward Delete
                case 0x35: remapped = 0x29; break; // Grave (~) -> Escape
                default:   merged[0] |= 0x01u; break; // Left Control combo fallback
                }
                if (remapped != orig) {
                    for (unsigned j = 0; j < 6; ++j) {
                        if (!searchLatchOrig[j]) {
                            searchLatchOrig[j] = orig;
                            searchLatchMapped[j] = remapped;
                            break;
                        }
                    }
                }
                merged[slot] = remapped;
                anySearchKey = true;
            }
        }
        if (searchHeld && anySearchKey) searchCombo = true;
        if (backAsEsc) {
            bool present = false;
            for (unsigned slot = 2; slot < 8; ++slot) {
                if (merged[slot] == 0x29) { present = true; break; }
            }
            if (!present) {
                for (unsigned slot = 2; slot < 8; ++slot) {
                    if (merged[slot] == 0) { merged[slot] = 0x29; break; }
                }
            }
        }
        return opd2404_pogo_keys(kb, merged);
    };
    unsigned attempts = 0, battQueryStep = 0;
    uint16_t activeConsumer = 0;
    uint8_t lastBattLevel = 0, lastBattCharge = 0, lastBattRaw = 0;
    int lastBattMa = -1;
    bool haveBattLevel = false;
    uint64_t lastTx = 0, lastBattTx = 0, lastClients = 0, timerHz;

    auto clearWiredResidual = [&](bool detach) {
        const uint8_t released[8]{};
        const bool releaseKeys = held || backAsEsc || searchHeld || capsPhysDown ||
                                 capsHoldDeadline || memcmp(lastKeys, released, sizeof(lastKeys));
        backAsEsc = searchHeld = searchCombo = capsPhysDown = false;
        searchDownTicks = capsPressTicks = capsHoldDeadline = 0;
        memset(searchLatchOrig, 0, sizeof(searchLatchOrig));
        memset(searchLatchMapped, 0, sizeof(searchLatchMapped));
        memset(lastKeys, 0, sizeof(lastKeys));
        if (releaseKeys) (void)opd2404_pogo_keys(keyboard, released);
        if (held) POGO_COUNT(releases);
        held = false;
        if (activeConsumer) {
            (void)opd2404_pogo_consumer(keyboard, 0);
            activeConsumer = 0;
        }
        IOLock *lock = __atomic_load_n(&pogoPadLock, __ATOMIC_ACQUIRE);
        if (lock) IOLockLock(lock);
        if (detach) {
            pogoActiveKeyboard = nullptr;
            pogoActivePad = nullptr;
        }
        __atomic_store_n(&pogoLastInjectTicks, 0ULL, __ATOMIC_RELEASE);
        pogoReleasePad(keyboard, pad);
        if (lock) IOLockUnlock(lock);
        needWakeAck = false;
        wakeDeadline = 0;
    };
    auto detachCover = [&]() {
        if (!keyboard) return;
        opd2404_pogo_close(keyboard);
        clearWiredResidual(true);
        keyboard->terminate();
        OSSafeReleaseNULL(keyboard);
        opd2404_cover_wired_state(false);
        coverLcdAsleep = false;
        appliedLedSeq = lastLedTx = 0;
        lastBattLevel = 0;
        lastBattCharge = 0;
        lastBattRaw = 0;
        haveBattLevel = false;
        lastBattMa = -1;
        lastBattTx = 0;
        battQueryStep = 0;
        POGO_SET(clients, 0);
        POGO_SET(battValid, 0);
        POGO_SET(battLevel, 0);
        POGO_SET(battCharge, 0);
        POGO_SET(battRawState, 0);
        POGO_SET(battCurrentMa, 0);
    };
    // Track the display edge separately from the rate-limited cover command.
    // A fresh physical press may wake the display only with the lid open and system awake.
    bool wasDisplayAsleep = false, wasInputBlocked = false;
    auto syncInputState = [&](bool wantCoverSleep) {
        const bool blocked = pogoWiredInputBlocked();
        if ((wantCoverSleep && !wasDisplayAsleep) || (blocked && !wasInputBlocked)) {
            if (keyboard) clearWiredResidual(false);
            else opd2404_cover_wireless_release();
        }
        wasDisplayAsleep = wantCoverSleep;
        wasInputBlocked = blocked;
        return blocked;
    };

    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(timerHz));
    PadPogoPower supply(timerHz);
    supply.on(pogoTicks());
    unsigned serviced = __atomic_load_n(&pogoIrqs, __ATOMIC_ACQUIRE);
    bool irqWorking = false, timedOut = false;
    const bool irqRegistered = armcpu_spi_attach(pogoIntid, false, pogoReceiverIrq, nullptr, nullptr, nullptr) == kIOReturnSuccess;
    if (irqRegistered) {
        // Most 31-byte heartbeats fit below this threshold. LAST wakes the
        // worker after a short packet. Long bursts wake at half FIFO depth.
        const unsigned depth = (readRegister(se, 0xe28) >> 16) & 0xff;
        writeRegister(se, SE_GENI_RX_WATERMARK_REG, depth / 2);
        writeRegister(se, SE_GENI_M_IRQ_EN, 1u << 31); // secondary status only
        writeRegister(se, SE_GENI_S_IRQ_EN, pogoRxEvents);
        writeRegister(se, SE_IRQ_EN, GENI_IRQ_S | GENI_IRQ_M);
    }
    while (true) {
        (void)syncInputState(padDisplayAsleep());
        uint64_t now = pogoTicks();
        const unsigned detect = readRegister(wake, 4) & 1;
        const bool allowPower = __atomic_load_n(&pogoPowerEnable, __ATOMIC_ACQUIRE) != 0;
        POGO_SET(wake, detect); POGO_SET(power, powered);
        if (!allowPower) {
            if (powered || keyboard) {
                detachCover();
                writeRegister(rail, 4, 0);
                powered = false;
                supply.off(now);
                attempts = 0;
                rx = {};
            }
            IOSleep(50);
            continue;
        }
        if (!powered) {
            if (supply.start(now, !detect)) {
                writeRegister(rail, 4, 2);
                powered = true;
                supply.on(now);
            }
            IOSleep(10);
            continue;
        }
        const unsigned generation = __atomic_load_n(&pogoIrqs, __ATOMIC_ACQUIRE);
        const bool signaled = generation != serviced;
        bool fifoError = false;
        unsigned totalWords = 0;
        for (unsigned drainPass = 0; drainPass < 8; ++drainPass) {
            const uint32_t fifo = readRegister(se, SE_GENI_RX_FIFO_STATUS);
            const unsigned words = fifo & 0x1ffffff;
            if (words > 256) { POGO_SET(stage, 9); fifoError = true; break; }
            if (!words) break;
            if (!totalWords && (signaled || timedOut)) {
                // If a watchdog ever finds unread data without its interrupt,
                // resume fast polling until the route delivers data again.
                irqWorking = signaled;
                POGO_SET(irqReady, irqWorking);
            }
            totalWords += words;
            now = pogoTicks();
            for (unsigned i = 0; i < words; ++i) {
                uint32_t word = readRegister(se, SE_GENI_RX_FIFOn);
                unsigned bytes = 4;
                unsigned tail = (fifo >> 28) & 7;
                if (i+1 == words && (fifo >> 31) && tail && tail < 4) bytes = tail;
                for (unsigned j = 0; j < bytes; ++j, word >>= 8) {
                    POGO_COUNT(bytes);
                    if (!rx.feed(uint8_t(word))) continue;
                    supply.heard();
                    POGO_COUNT(frames);
                    const bool blocked = syncInputState(padDisplayAsleep());
                    if (blocked && rx.frame[3] >= 1 && rx.frame[3] <= 3) continue;
                    if (rx.frame[3] == 0x2f && rx.frame[4] >= 4) {
                        POGO_COUNT(syncs);
                        if (!keyboard) {
                            if (radioNode) radioNode->removeProperty(pogoLastIdentity);
                            opd2404_cover_wired_state(true);
                            keyboard = opd2404_pogo_attach(provider, se, dir, rx.frame + 5, rx.frame[4]);
                            if (keyboard) {
                                POGO_COUNT(attaches);
                                // Retry a failed detach before publishing the new input endpoint.
                                if (pad.pendingRelease()) pogoReleasePad(keyboard, pad);
                                if (IOLock *l = __atomic_load_n(&pogoPadLock, __ATOMIC_ACQUIRE)) {
                                    IOLockLock(l);
                                    pogoActiveKeyboard = keyboard;
                                    pogoActivePad = &pad;
                                    IOLockUnlock(l);
                                }
                            } else opd2404_cover_wired_state(false);
                        } else {
                            opd2404_pogo_sync_status(keyboard, rx.frame + 5, rx.frame[4]);
                            // Tinno 05/02 ends outstanding finger slots. Mechanical
                            // buttons have their own bits in command 3.
                            const uint64_t injectTicks = __atomic_load_n(&pogoLastInjectTicks, __ATOMIC_ACQUIRE);
                            const bool injectActive = injectTicks && (now - injectTicks) < (timerHz / 2);
                            if (IOLock *l = __atomic_load_n(&pogoPadLock, __ATOMIC_ACQUIRE)) IOLockLock(l);
                            if (!injectActive) {
                                if (blocked || wasDisplayAsleep) {
                                    if (pad.pendingRelease()) pogoReleasePad(keyboard, pad);
                                } else if (rx.frame[6] == 2 && (rx.frame[5] == 5 || rx.frame[5] == 1)) {
                                    pad.submit(keyboard, nullptr, 0, rx.frame[5] == 5 ? pad.buttons : 0);
                                } else {
                                    pad.retryReleases(keyboard);
                                }
                            }
                            if (IOLock *l = __atomic_load_n(&pogoPadLock, __ATOMIC_ACQUIRE)) IOLockUnlock(l);
                        }
                        if (keyboard) pogoWirelessIdentity(keyboard, radioNode.get(), rx.frame + 5, rx.frame[4]);
                        if (keyboard && !blocked && !wasDisplayAsleep && !coverLcdAsleep &&
                            (attempts < 3 || needWakeAck) && now - lastTx >= timerHz / 4) {
                            pogoWakeCover(keyboard);
                            lastTx = now;
                            if (attempts < 3) ++attempts;
                        }
                    } else if (rx.frame[3] == 0x3b && rx.frame[4] >= 2) {
                        const uint8_t sub = rx.frame[5];
                        if (rx.frame[4] == 4 && !memcmp(rx.frame + 5, "\x02\x02\x00\x01", 4)) {
                            POGO_COUNT(awakeAcks);
                            attempts = 3;
                            needWakeAck = false;
                            wakeDeadline = 0;
                        } else if (sub == 0x0e && rx.frame[4] >= 4) {
                            // ONE_WIRE_BUS_PACKET_USER_GENERAL_BATTERY_STATUS_CMD
                            const uint8_t pktLevel = rx.frame[7];
                            lastBattRaw = rx.frame[8];
                            lastBattCharge = (lastBattRaw >> 4) & 0x03;
                            if (lastBattCharge != 3u) {
                                lastBattMa = 0;
                                POGO_SET(battCurrentMa, 0u);
                            }
                            POGO_SET(battCharge, lastBattCharge);
                            POGO_SET(battRawState, lastBattRaw);
                            POGO_SET(battLastSub, sub);
                            POGO_COUNT(battPackets);
                            // 过滤上电初始化期偶发 0% 虚假电量包，仅上报有效范围 [1..100]。
                            if (pktLevel >= 1 && pktLevel <= 100) {
                                lastBattLevel = pktLevel;
                                haveBattLevel = true;
                                POGO_SET(battValid, 1);
                                POGO_SET(battLevel, lastBattLevel);
                                if (keyboard)
                                    opd2404_pogo_battery(keyboard, lastBattLevel, lastBattCharge, lastBattRaw, lastBattMa);
                            } else if (haveBattLevel && keyboard) {
                                opd2404_pogo_battery(keyboard, lastBattLevel, lastBattCharge, lastBattRaw, lastBattMa);
                            }
                        } else if (sub == 0x08 && rx.frame[4] >= 3) {
                            // ONE_WIRE_BUS_PACKET_USER_GENERAL_BATTERY_LEVEL_CMD
                            POGO_SET(battLastSub, sub);
                            POGO_COUNT(battPackets);
                            if (rx.frame[4] >= 4 && rx.frame[7] >= 1 && rx.frame[7] <= 100) {
                                lastBattLevel = rx.frame[7];
                                haveBattLevel = true;
                                POGO_SET(battValid, 1);
                                POGO_SET(battLevel, lastBattLevel);
                                if (keyboard)
                                    opd2404_pogo_battery(keyboard, lastBattLevel, lastBattCharge, lastBattRaw, lastBattMa);
                            }
                        } else if (sub == 0x09 && rx.frame[4] >= 6) {
                            // ONE_WIRE_BUS_PACKET_USER_GENERAL_CHARGER_LEVEL_CMD
                            lastBattMa = int(rx.frame[9]) | (int(rx.frame[10]) << 8);
                            POGO_SET(battCurrentMa, unsigned(lastBattMa));
                            POGO_SET(battLastSub, sub);
                            POGO_COUNT(battPackets);
                            if (keyboard && haveBattLevel)
                                opd2404_pogo_battery(keyboard, lastBattLevel, lastBattCharge, lastBattRaw, lastBattMa);
                        }
                    } else if (keyboard && rx.frame[3] == 2 && rx.frame[4] >= 2) {
                        needWakeAck = false;
                        wakeDeadline = 0;
                        // ONE_WIRE_BUS_PACKET_MEDIA_KEY_CMD: 16-bit LE USB HID Consumer usage.
                        // Map the OnePlus cover top-left AC Back key (0x0224) directly to HID Escape (0x29)
                        // so single-pressing Esc works natively across macOS and games without Fn+Esc.
                        const uint16_t rawUsage = uint16_t(rx.frame[5]) | (uint16_t(rx.frame[6]) << 8);
                        const bool wantEsc = (rawUsage == 0x0224);
                        if (wantEsc != backAsEsc) {
                            backAsEsc = wantEsc;
                            if (submitMergedKeys(keyboard, now)) {
                                POGO_COUNT(reports);
                                if (wantEsc && !held) POGO_COUNT(presses);
                                if (!wantEsc && held) POGO_COUNT(releases);
                                held = wantEsc;
                            } else POGO_COUNT(rejected);
                        }
                        // Magnifier / AC Search key (0x0221): short tap (<300 ms, no combo)
                        // switches macOS input source (Ctrl+Space); hold acts as combo Fn/Ctrl modifier.
                        if (rawUsage == 0x0221) {
                            if (!searchHeld) {
                                searchHeld = true;
                                searchCombo = false;
                                searchDownTicks = now;
                            }
                        } else if (rawUsage == 0 && searchHeld) {
                            const bool shortTap = !searchCombo && (now - searchDownTicks) < (timerHz * 3u / 10u);
                            searchHeld = false;
                            searchCombo = false;
                            if (shortTap) {
                                const uint8_t press[8] = { 0x01u, 0, 0x2cu, 0, 0, 0, 0, 0 }; // Ctrl+Space
                                const uint8_t release[8] = {};
                                (void)opd2404_pogo_keys(keyboard, press);
                                (void)opd2404_pogo_keys(keyboard, release);
                                POGO_COUNT(reports);
                            } else {
                                (void)submitMergedKeys(keyboard, now);
                            }
                        }
                        uint16_t hidUsage = 0;
                        switch (rawUsage) {
                            case 0x006f: case 0x0070: case 0x00b5: case 0x00b6:
                            case 0x00cd: case 0x00e2: case 0x00e9: case 0x00ea:
                                hidUsage = rawUsage;
                                break;
                            default:
                                break;
                        }
                        if (hidUsage != activeConsumer) {
                            if (opd2404_pogo_consumer(keyboard, hidUsage)) {
                                activeConsumer = hidUsage;
                                if (hidUsage) POGO_COUNT(mediaKeys);
                                if (opd2404_backlight_step) {
                                    if (hidUsage == 0x006f) (void)opd2404_backlight_step(+1);
                                    else if (hidUsage == 0x0070) (void)opd2404_backlight_step(-1);
                                }
                            }
                        }
                    } else if (keyboard && rx.frame[3] == 3) {
                        needWakeAck = false;
                        wakeDeadline = 0;
                        if (IOLock *l = __atomic_load_n(&pogoPadLock, __ATOMIC_ACQUIRE)) IOLockLock(l);
                        pad.update(keyboard, rx.frame + 5, rx.frame[4]);
                        const bool activePad = (pad.rawCount != 0 || pad.buttons != 0);
                        if (IOLock *l = __atomic_load_n(&pogoPadLock, __ATOMIC_ACQUIRE)) IOLockUnlock(l);
                        if (activePad) pogoWakeDisplayForInput();
                    } else if (keyboard && rx.frame[3] == 1 && rx.frame[4] == 8) {
                        needWakeAck = false;
                        wakeDeadline = 0;
                        const uint8_t *keys = rx.frame + 5;
                        bool hasCaps = false;
                        for (unsigned slot = 2; slot < 8; ++slot) {
                            if (keys[slot] == 0x39) { hasCaps = true; break; }
                        }
                        const uint64_t minCapsTicks = (timerHz * 95u) / 1000u;
                        if (hasCaps && !capsPhysDown) {
                            if (capsHoldDeadline) {
                                // 存在尚未发出的 Caps Lock 展宽释放时，新按下前先补发释放帧防止快速连击合并吞键
                                capsHoldDeadline = 0;
                                submitMergedKeys(keyboard, now);
                            }
                            capsPhysDown = true;
                            capsPressTicks = now;
                            capsHoldDeadline = 0;
                        } else if (!hasCaps && capsPhysDown) {
                            capsPhysDown = false;
                            if (!wasDisplayAsleep && now - capsPressTicks < minCapsTicks) {
                                capsHoldDeadline = capsPressTicks + minCapsTicks;
                            } else {
                                capsHoldDeadline = 0;
                            }
                        }
                        memcpy(lastKeys, keys, sizeof(lastKeys));
                        if (submitMergedKeys(keyboard, now)) {
                            POGO_COUNT(reports);
                            bool down = keys[0] != 0 || backAsEsc;
                            for (unsigned slot = 2; slot < 8; ++slot) down |= keys[slot] > 3;
                            if (down) pogoWakeDisplayForInput();
                            if (down && !held) POGO_COUNT(presses);
                            if (!down && held) POGO_COUNT(releases);
                            held = down;
                        } else POGO_COUNT(rejected);
                    }
                }
            }
        }
        if (fifoError) break;
        if (signaled || totalWords) {
            writeRegister(se, SE_GENI_S_IRQ_CLEAR, pogoRxEvents);
            writeRegister(se, SE_GENI_M_IRQ_CLEAR, 1u << 31);
        }
        if (signaled) {
            serviced = generation;
            armcpu_spi_mask(pogoIntid, false);
        }
        const bool wantCoverSleep = padDisplayAsleep();
        const bool blocked = syncInputState(wantCoverSleep);
        if (keyboard) {
            const bool coverAwake = !blocked && !wantCoverSleep && !coverLcdAsleep;
            if (!blocked && !wantCoverSleep && capsHoldDeadline && now >= capsHoldDeadline) {
                capsHoldDeadline = 0;
                (void)submitMergedKeys(keyboard, now);
            }
            if (wantCoverSleep != coverLcdAsleep && (wantCoverSleep || !blocked) &&
                now - lastTx >= timerHz / 40) {
                if (wantCoverSleep) {
                    pogoSleepCover(keyboard);
                    needWakeAck = false;
                    wakeDeadline = 0;
                } else {
                    pogoWakeCover(keyboard);
                    attempts = 0;
                    needWakeAck = true;
                    wakeDeadline = now + 2 * timerHz;
                }
                coverLcdAsleep = wantCoverSleep;
                lastTx = now;
            } else if (coverAwake && needWakeAck && now - lastTx >= timerHz / 4) {
                pogoWakeCover(keyboard);
                lastTx = now;
            } else if (coverAwake && !needWakeAck && now - lastTx >= timerHz / 50) {
                uint64_t reqSeq = 0;
                uint8_t targetCaps = 0;
                bool hasReq = false;
                int obsInd = -1;
                if (opd2404_pogo_peek_led(keyboard, &reqSeq, &targetCaps, &hasReq, &obsInd)) {
                    const bool newReq = (reqSeq != appliedLedSeq);
                    const bool mismatch = hasReq && obsInd >= 0 && ((obsInd & 1) != (targetCaps & 1)) &&
                                          (now - lastLedTx >= (timerHz * 4u) / 5u);
                    if (newReq || mismatch) {
                        const uint8_t muteBit = obsInd >= 0 ? uint8_t((obsInd >> 2) & 1) : 0u;
                        const uint8_t micBit = obsInd >= 0 ? uint8_t((obsInd >> 3) & 1) : 0u;
                        const uint8_t cmd[] = {0x20, 6, 0x0d, 4, uint8_t(targetCaps & 1u), 0, muteBit, micBit};
                        if (opd2404_pogo_send(keyboard, cmd, sizeof(cmd)) == kIOReturnSuccess) {
                            appliedLedSeq = reqSeq;
                            lastLedTx = now;
                            lastTx = now;
                        }
                    }
                }
            }
            // Poll cover battery level (0x08) and charge current (0x09) periodically
            // once awake handshake finishes and no active touch burst is in progress.
            const uint64_t pollInterval = lastBattTx ? 30 * timerHz : 3 * timerHz;
            if (coverAwake && !needWakeAck && attempts >= 3 && !pad.rawCount && !held &&
                now - lastTx >= timerHz && now - lastBattTx >= pollInterval) {
                pogoQueryBattery(keyboard, (battQueryStep & 1) ? 0x09 : 0x08);
                ++battQueryStep;
                lastBattTx = now;
            }
        } else {
            coverLcdAsleep = false;
            needWakeAck = false;
            wakeDeadline = 0;
        }
        if (keyboard && now-lastClients >= timerHz) {
            POGO_SET(clients, opd2404_hid_clients(keyboard));
            lastClients = now;
        }
        const bool coverSleepHold = (keyboard && (coverLcdAsleep || wantCoverSleep)) || blocked;
        if (coverSleepHold || needWakeAck) supply.heard();
        const bool wakeAckExpired = keyboard && !coverSleepHold && needWakeAck && wakeDeadline && now >= wakeDeadline;
        if (wakeAckExpired || supply.dead(now)) {
            detachCover();
            writeRegister(rail, 4, 0);
            powered = false;
            supply.off(now);
            attempts = 0;
            rx = {};
        } else if (irqRegistered) {
            if ((readRegister(se, SE_GENI_RX_FIFO_STATUS) & 0x1ffffff) != 0) {
                timedOut = false;
                continue;
            }
            // Service the 50 ms power state machine even when no bytes arrive.
            unsigned ms = irqWorking ? (pad.rawCount ? 8 : 50) : 2;
            if (capsHoldDeadline && now < capsHoldDeadline) {
                const uint64_t remMs = ((capsHoldDeadline - now) * 1000ULL + timerHz - 1ULL) / timerHz;
                if (remMs < ms) ms = remMs ? static_cast<unsigned>(remMs) : 1u;
            }
            if (!irqWorking) POGO_COUNT(polls);
            timedOut = pogoWaitForData(serviced, ms);
            if (timedOut) POGO_COUNT(timeouts);
        } else {
            POGO_COUNT(polls);
            IOSleep(2);
        }
    }
    if (irqRegistered) {
        writeRegister(se, SE_IRQ_EN, 0);
        writeRegister(se, SE_GENI_S_IRQ_EN, 0);
        writeRegister(se, SE_GENI_M_IRQ_EN, 0);
        armcpu_spi_mask(pogoIntid, true);
    }
    detachCover();
}

static void pogoRun(IOService *provider)
{
    auto votes = mapRegion(0x152000, 0x1000, true);
    auto clock = mapRegion(0x118000, 0x1000, true);
    auto wrapper = mapRegion(0x123000, 0x1000);
    auto engine = mapRegion(0xa9c000, 0x4000, true);
    auto io = mapRegion(0xf13e000, 0x2000, true); // GPIO 62 and 63
    auto dir = mapRegion(0xf10e000, 0x1000, true);
    auto wake = mapRegion(0xf189000, 0x1000, true);
    auto rail = mapRegion(0xf164000, 0x1000, true);
    if (!votes || !clock || !wrapper || !engine || !io || !dir || !wake || !rail) return;
    void *v = base(votes), *se = base(engine);
    // Touch has finished its S4 handoff inspection before this worker starts.
    constexpr unsigned core = 0xfu << 18, s7 = 1u << 16;
    const uint32_t v0 = readRegister(v, 8);
    if (v0 == UINT32_MAX || readRegister(v, 16) == UINT32_MAX) return;
    pogoBits(v, 8, core, core);
    auto *serialVotes = static_cast<volatile uint32_t *>(v) + 16 / 4;
    const uint32_t v1 = padUpdateQupSerialVotes(serialVotes, s7, s7);
    if (v1 == UINT32_MAX) {
        pogoBits(v, 8, core & ~v0, 0);
        return;
    }
    bool ready = false;
    for (unsigned i = 0; i < 25 && !ready; ++i) {
        ready = !(readRegister(base(clock), 0x764) & (1u << 31));
        const unsigned branches[] = {0x154,0x144,0x13c,0x140};
        for (unsigned offset : branches) {
            uint32_t branch = readRegister(base(wrapper), offset);
            ready &= branch != UINT32_MAX && (!(branch >> 31) || (offset <= 0x140 && (branch & 2)));
        }
        if (!ready) IOSleep(1);
    }
    POGO_SET(stage, ready ? 3 : 2);
    if (ready && pogoInitUart(base(clock), se)) {
        void *pins = base(io), *txEnable = base(dir), *detect = base(wake), *power = base(rail);
        // GPIO14 is the transceiver direction, GPIO100 the cover supply.
        // The stock mux for both UART pins is function 1. The detect input is active low.
        writeRegister(txEnable, 4, 0);
        pogoBits(txEnable, 0, 0x3ff, 1u << 9);
        pogoBits(detect, 0, 0x3ff, 3); // input with pull-up
        pogoBits(pins, 0, 0x3ff, (3u << 6) | 4);
        pogoBits(pins, 0x1000, 0x3ff, 4);
        pogoBits(power, 0, 0x3ff, 1u << 9);
        POGO_SET(stage, 4);
        pogoServe(provider, se, txEnable, detect, power);
        writeRegister(power, 4, 0);
        writeRegister(se, 0x634, 2); // abort our secondary command on abnormal exit
        IODelay(100);
    }
    if (!(v1 & s7)) padUpdateQupSerialVotes(serialVotes, s7, 0);
    pogoBits(v, 8, core & ~v0, 0);
}

static void pogoWorker(void *arg, wait_result_t)
{
    thread_set_thread_name(current_thread(), "caihong-pogo");
    auto *provider = static_cast<IOService *>(arg);
    pogoRun(provider);
    provider->release();
    thread_terminate(current_thread());
}

extern "C" void opd2404_pogo_start(IOService *provider)
{
    opd2404_cover_wireless_set_provider(provider);
    provider->retain();
    POGO_SET(stage, 1);
    thread_t worker = THREAD_NULL;
    if (kernel_thread_start(pogoWorker, provider, &worker) == KERN_SUCCESS) thread_deallocate(worker);
    else provider->release();
}
#undef POGO_SET
#undef POGO_COUNT
