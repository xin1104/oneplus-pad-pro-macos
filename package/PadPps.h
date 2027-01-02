// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * OPD2404 USB-PD SPR PPS Dual-SC8547A 2:1 Charge-Pump Control Policy.
 * Pure C11 / C++17 freestanding header shared by kernel drivers and host tests.
 * Hardware provenance: dts/opd2404.dts (sc8547_master@66 / sc8547_slave@67),
 * Osilvfe/linux caihong-v7.3 (drivers/power/supply/qcom_battmgr_caihong_policy.inc),
 * Southchip SC8547A / OnePlus oplus_chg_v2 register contract, and USB-PD 3.1 SPR PPS
 * (20 mV / 50 mA step, tPPSRequest <= 10 s).
 */
#ifndef OPD2404_PAD_PPS_H
#define OPD2404_PAD_PPS_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "PadSvoocProto.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    kPadPpsOwner           = 0x800au,
    kPadPpsPdoOpcode       = 0x10004u,
    kPadPpsPdoPayloadBytes = 512u,
    kPadPpsPdoReplyBytes   = 528u, /* 12B hdr + 512B payload + 4B len */
    kPadPpsPdoMaxCount     = 7u,

    kPadUsbPropPpsVolt     = 34u,  /* mV, 20 mV step */
    kPadUsbPropPpsCurr     = 35u,  /* mA, 50 mA step */

    kPadPpsEntryMv         = 5500u,
    kPadPpsEntryMa         = 1750u,
    kPadPpsReqMaxMv        = 10000u, /* compensates 1.1-1.25V cable drop at 4.5-5A */
    kPadPpsReqMaxMa        = 5000u,
    kPadPpsMinApdoMa       = 3000u,
    kPadPpsMinTargetMa     = 1800u,
    kPadPpsBuckReserveMa   = 500u,

    kPadPpsChipVbusMaxMv   = 9400u,  /* chip-side hard physical VBUS cap */
    kPadPpsChipVbusSoftMv  = 9250u,
    kPadPpsChipVbusUpMaxMv = 9200u,
    kPadPpsKeepaliveMs     = 3500u,  /* < 10s USB-PD tPPSRequest */

    kPadPpsLegSoftMa       = 2450u,
    kPadPpsLegUpMaxMa      = 2350u,
    kPadPpsLegNormalMaxMa  = 2650u,
    kPadPpsLegEmergMaxMa   = 2850u,
    kPadPpsEmergMaxSteps   = 3u,
    kPadPpsDieMaxDeciC     = 750u,   /* 75.0 C */

    kPadPpsPrimaryTaperMv  = 4400u,
    kPadPpsPrimaryHardMv   = 4455u,
    kPadPpsSlaveTaperMv    = 4450u,
    kPadPpsSlaveHardMv     = 4500u,
    kPadPpsPathSoftMv      = 175u,
    kPadPpsPathHardMv      = 200u,

    kPadPpsCvEnterMv       = 4400u,
    kPadPpsCvReleaseMv     = 4375u,
    kPadPpsBattHardMa      = 10500u,

    kPadPpsCenterMinDelta  = 60,
    kPadPpsCenterMaxDelta  = 220,
    kPadPpsCenterMaxSteps  = 16u,
    kPadPpsRampMaxStepMv   = 500u,
    kPadPpsAcquireMaxSteps = 18u,

    kPadPpsInputLossGraceMs = 5000u,
    kPadPpsInputLossMinMa   = 100u,
    kPadPpsInputLossChecks  = 4u,
    kPadPpsFullChecks       = 3u,
    kPadPpsScWatchdog5s     = 0x14u
};

enum PadPpsPhase {
    PadPpsIdle        = 0,
    PadPpsStepDown5V  = 1,
    PadPpsQueryPdo    = 2,
    PadPpsPrepareSc   = 3,
    PadPpsPreRamp     = 4,
    PadPpsCenter      = 5,
    PadPpsStartMaster = 6,
    PadPpsStartSlave  = 7,
    PadPpsAcquire     = 8,
    PadPpsHold        = 9,
    PadPpsRecover5V   = 10
};

enum PadPpsFault {
    PadPpsOk            = 0,
    PadPpsPort          = 1,
    PadPpsNoApdo        = 2,
    PadPpsPdoTimeout    = 3,
    PadPpsCmdErr        = 4,
    PadPpsScPrep        = 5,
    PadPpsCenterTimeout = 6,
    PadPpsMasterStart   = 7,
    PadPpsSlaveStart    = 8,
    PadPpsChipVbusOvp   = 9,
    PadPpsLegOcp        = 10,
    PadPpsOutputOvp     = 11,
    PadPpsPathDrop      = 12,
    PadPpsThermal       = 13,
    PadPpsBattOcp       = 14,
    PadPpsInputLoss     = 15,
    PadPpsFullDone      = 16,
    PadPpsLimitDone     = 17
};

enum PadPpsRegAction {
    PadPpsRegHold   = 0,
    PadPpsRegAdjust = 1,
    PadPpsRegStop   = 2
};

typedef struct {
    bool valid;
    bool powerLimited;
    bool hasFixed5v;
    bool usbCommOrDrd;
    uint8_t pos;          /* 1-based PDO index */
    uint8_t pdoCount;
    uint16_t rawLen;
    uint32_t rawPdo;
    uint32_t minMv;
    uint32_t maxMv;
    uint32_t maxMa;
    uint32_t ratedWatts;
} PadPpsApdo;

/* UCSI GET_CONNECTOR_STATUS sink check for USB-PD PPS wall adapters:
 * bit 19 (Connected) == 1, bit 20 (Power Direction) == 0 (Sink), bit 22 (AltMode) == 0;
 * bits 31:29 (Partner Type) <= 2 (DFP or UFP after UCSI SET_UOR data-role swap).
 */
static inline bool padPpsWallSink(uint32_t status) {
    const uint32_t partner = (status >> 29) & 7u;
    return ((status >> 19) & 0xbu) == 1u && (partner <= 2u);
}

typedef struct {
    uint32_t curReqMv;
    uint32_t curReqMa;
    uint32_t targetMa;
    uint32_t cellMv;
    int32_t battCurrentUa; /* negative into cell on OPD2404 */
    int socPct;
    int tempDeciC;
    bool pastInputGrace;
    bool checkFullNow;
    PadPumpAdc leg[2];
} PadPpsRegInput;

typedef struct {
    uint8_t emergSteps;
    uint8_t lowIbusCount;
    uint8_t fullCount;
    uint8_t acquireSteps;
    bool cvActive;
    bool outputTaper;
} PadPpsRegState;

typedef struct {
    enum PadPpsRegAction action;
    enum PadPpsFault fault;
    uint32_t nextReqMv;
    uint32_t nextReqMa;
    uint32_t pathDropMv;
} PadPpsRegOutput;

static inline uint32_t padPpsReadLe32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline uint32_t padPpsMinU32(uint32_t a, uint32_t b) { return a < b ? a : b; }
static inline uint32_t padPpsMaxU32(uint32_t a, uint32_t b) { return a > b ? a : b; }

static inline uint32_t padPpsQuantizeMv(const PadPpsApdo *apdo, uint32_t mv) {
    uint32_t lo = 5000u;
    uint32_t hi = kPadPpsReqMaxMv;
    if (apdo && apdo->valid) {
        if (apdo->minMv > lo) lo = apdo->minMv;
        if (apdo->maxMv < hi) hi = apdo->maxMv;
    }
    if (hi < lo) hi = lo;
    if (mv < lo) mv = lo;
    if (mv > hi) mv = hi;
    mv = (mv / 20u) * 20u;
    if (mv < lo) mv = ((lo + 19u) / 20u) * 20u;
    if (mv > hi) mv = (hi / 20u) * 20u;
    return mv;
}

static inline uint32_t padPpsQuantizeMa(const PadPpsApdo *apdo, uint32_t ma) {
    uint32_t hi = kPadPpsReqMaxMa;
    if (apdo && apdo->valid && apdo->maxMa < hi) hi = apdo->maxMa;
    if (ma > hi) ma = hi;
    return (ma / 50u) * 50u;
}

/*
 * Parse the 528-byte ADSP reply to {0x800a, 1, 0x10004, 512}:
 *   [0..11]   : GLINK header {0x800a, 1, 0x10004}
 *   [12..523] : 512-byte OEM payload (data[0]=imax_raw, data[1]=vmax_raw, PDOs at 20 + 4*i)
 *   [524..527]: payload length = (2 + pdo_count) * 4 bytes (real ADSP: 12..36 for 1..7 PDOs)
 */
static inline bool padPpsParsePdoReply(const uint8_t *data, uint32_t bytes, PadPpsApdo *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!data || bytes != kPadPpsPdoReplyBytes) return false;
    if (padPpsReadLe32(data + 0) != kPadPpsOwner ||
        padPpsReadLe32(data + 4) != 1u ||
        padPpsReadLe32(data + 8) != kPadPpsPdoOpcode) {
        return false;
    }
    const uint32_t len = padPpsReadLe32(data + 12u + kPadPpsPdoPayloadBytes);
    out->rawLen = (uint16_t)(len <= 0xffffu ? len : 0xffffu);
    if (len < 12u || len > kPadPpsPdoPayloadBytes || (len % 4u) != 0u) return false;

    uint32_t rawWords = (len / 4u) - 2u;
    if (rawWords > kPadPpsPdoMaxCount) rawWords = kPadPpsPdoMaxCount;

    uint64_t bestScore = 0;
    uint32_t bestMa = 0;
    uint32_t fixedWatts = 0;
    uint32_t apdoWatts = 0;
    uint8_t count = 0;

    for (unsigned i = 0; i < rawWords; ++i) {
        const uint32_t pdo = padPpsReadLe32(data + 20u + 4u * i);
        if (!pdo) continue;
        ++count;
        const uint32_t type = (pdo >> 30) & 3u;
        if (type == 0u) {
            /* Fixed Supply PDO */
            const uint32_t mv = ((pdo >> 10) & 0x3ffu) * 50u;
            const uint32_t ma = (pdo & 0x3ffu) * 10u;
            const uint32_t w = (uint32_t)(((uint64_t)mv * ma + 500000ULL) / 1000000ULL);
            if (w > fixedWatts) fixedWatts = w;
            if (mv == 5000u) {
                out->hasFixed5v = true;
                /* Match oplus_chg_v2 PD_SDP: Bit 26 (UsbCommCapable) distinguishes hubs/monitors (0x2f01912c) from wall bricks (0x0a01912c). */
                if ((pdo & (1u << 26)) != 0u) out->usbCommOrDrd = true;
            }
        } else if (type == 3u && ((pdo >> 28) & 3u) == 0u) {
            /* SPR PPS APDO */
            const uint32_t maxMv = ((pdo >> 17) & 0xffu) * 100u;
            const uint32_t minMv = ((pdo >> 8) & 0xffu) * 100u;
            const uint32_t maxMa = (pdo & 0x7fu) * 50u;
            const bool pwrLim = ((pdo >> 27) & 1u) != 0u;
            const uint32_t w = (uint32_t)(((uint64_t)maxMv * maxMa + 500000ULL) / 1000000ULL);
            if (!pwrLim && w > apdoWatts) apdoWatts = w;
            if (minMv > 0u && minMv <= 5500u && maxMv >= 9000u && maxMv >= minMv &&
                maxMa >= kPadPpsMinApdoMa) {
                const uint32_t effMv = padPpsMinU32(maxMv, 11000u);
                const uint64_t score = (uint64_t)effMv * maxMa;
                if (!out->valid || maxMa > bestMa || (maxMa == bestMa && score > bestScore)) {
                    out->valid = true;
                    out->powerLimited = pwrLim;
                    out->pos = (uint8_t)(i + 1u);
                    out->rawPdo = pdo;
                    out->minMv = minMv;
                    out->maxMv = maxMv;
                    out->maxMa = maxMa;
                    bestMa = maxMa;
                    bestScore = score;
                }
            }
        }
    }
    out->pdoCount = count;
    out->ratedWatts = fixedWatts ? fixedWatts : apdoWatts;
    return out->hasFixed5v && out->valid;
}

static inline uint32_t padPpsComputeTargetMa(const PadPpsApdo *apdo,
                                             int socPct,
                                             int tempDeciC,
                                             uint32_t cellMv,
                                             uint32_t measuredBuckMa,
                                             uint32_t reqMv,
                                             uint32_t *sessionCeilingMa) {
    if (!apdo || !apdo->valid || apdo->maxMa < kPadPpsMinApdoMa) return 0u;
    if (socPct < 0 || socPct >= 98) return 0u;
    if (tempDeciC < 155 || tempDeciC > 480) return 0u;
    if (cellMv < 3404u || cellMv >= 4445u) return 0u;

    uint32_t tierMa = 0u;
    if (socPct < 75) {
        if (tempDeciC >= 200 && tempDeciC <= 420) tierMa = 4500u;
        else if (tempDeciC <= 445) tierMa = 3000u;
        else tierMa = 2000u;
    } else if (socPct < 82) {
        if (tempDeciC >= 200 && tempDeciC <= 410 && cellMv < 4320u) tierMa = 4000u;
        else if (tempDeciC <= 445) tierMa = 3000u;
        else tierMa = 2000u;
    } else if (socPct < 86) {
        if (tempDeciC <= 445 && cellMv < 4380u) tierMa = 3000u;
        else tierMa = 2000u;
    } else {
        tierMa = 2000u;
    }

    const uint32_t buckReserveMa = padPpsMaxU32(measuredBuckMa, kPadPpsBuckReserveMa);
    uint32_t apdoTotalMa = apdo->maxMa;
    if (apdo->powerLimited && apdo->ratedWatts > 0u && reqMv > 0u) {
        const uint32_t pwrMa = (uint32_t)(((uint64_t)apdo->ratedWatts * 1000000ULL) / reqMv);
        if (pwrMa < apdoTotalMa) apdoTotalMa = pwrMa;
    }
    if (apdoTotalMa <= buckReserveMa + 200u) return 0u;
    const uint32_t budgetMa = apdoTotalMa - buckReserveMa;
    uint32_t targetMa = padPpsMinU32(tierMa, budgetMa);

    if (sessionCeilingMa) {
        if (*sessionCeilingMa == 0u || targetMa < *sessionCeilingMa) {
            *sessionCeilingMa = targetMa;
        } else if (targetMa > *sessionCeilingMa) {
            targetMa = *sessionCeilingMa;
        }
    }
    return targetMa >= kPadPpsMinTargetMa ? targetMa : 0u;
}

static inline uint32_t padPpsRampNextMv(const PadPpsApdo *apdo,
                                        uint32_t curMv,
                                        uint32_t masterVbatMv,
                                        bool *reached) {
    const uint32_t goalMv = padPpsQuantizeMv(apdo, masterVbatMv * 2u + 160u);
    if (curMv >= goalMv) {
        if (reached) *reached = true;
        return goalMv;
    }
    uint32_t nextMv = curMv + kPadPpsRampMaxStepMv;
    if (nextMv >= goalMv) {
        nextMv = goalMv;
        if (reached) *reached = true;
    } else {
        if (reached) *reached = false;
    }
    return padPpsQuantizeMv(apdo, nextMv);
}

/*
 * Pre-start live VBUS centering before asserting Master CHG_EN.
 * Returns:
 *   0 : centered inside [2*VBAT + 80, 2*VBAT + 220] mV
 *   1 : adjust source request to *nextMv and re-sample after settle
 *  -1 : cannot reach window within APDO/request voltage bounds
 */
static inline int padPpsCenterStep(const PadPpsApdo *apdo,
                                   uint32_t curMv,
                                   uint32_t masterVbusMv,
                                   uint32_t masterVbatMv,
                                   uint32_t *nextMv) {
    if (!apdo || !apdo->valid || !nextMv) return -1;
    const int32_t delta = (int32_t)masterVbusMv - (int32_t)(masterVbatMv * 2u);
    if (delta >= kPadPpsCenterMinDelta && delta <= kPadPpsCenterMaxDelta) {
        *nextMv = curMv;
        return 0;
    }
    uint32_t candidate = curMv;
    if (delta < kPadPpsCenterMinDelta) {
        uint32_t step = (uint32_t)(140 - delta);
        step = ((step + 19u) / 20u) * 20u;
        if (step < 20u) step = 20u;
        if (step > 200u) step = 200u;
        candidate = padPpsQuantizeMv(apdo, curMv + step);
        if (candidate <= curMv) return -1;
    } else {
        uint32_t step = (uint32_t)(delta - 160);
        step = ((step + 19u) / 20u) * 20u;
        if (step < 20u) step = 20u;
        if (step > 200u) step = 200u;
        if (curMv <= step) return -1;
        candidate = padPpsQuantizeMv(apdo, curMv - step);
        if (candidate >= curMv) return -1;
    }
    *nextMv = candidate;
    return 1;
}

static inline PadPpsRegOutput padPpsRegulateStep(const PadPpsApdo *apdo,
                                                 const PadPpsRegInput *in,
                                                 PadPpsRegState *st) {
    PadPpsRegOutput out;
    memset(&out, 0, sizeof(out));
    out.action = PadPpsRegStop;
    out.fault = PadPpsPort;
    if (!apdo || !apdo->valid || !in || !st) return out;

    const PadPumpAdc *m = &in->leg[0];
    const PadPumpAdc *s = &in->leg[1];
    const uint32_t maxVbus = padPpsMaxU32(m->vbus, s->vbus);
    const uint32_t maxLegMa = padPpsMaxU32(m->ibus, s->ibus);
    const uint32_t totalIbus = m->ibus + s->ibus;
    const uint32_t pathDropMv = (s->vsys > m->vbat && m->vbat >= 3000u) ? (s->vsys - m->vbat) : 0u;
    const uint32_t wantMa = padPpsQuantizeMa(apdo, padPpsMinU32(kPadPpsReqMaxMa, apdo->maxMa));
    out.pathDropMv = pathDropMv;
    out.nextReqMv = in->curReqMv;
    out.nextReqMa = wantMa;

    /* 1. Hard fail-closed electrical & thermal cutoffs */
    if (maxVbus > kPadPpsChipVbusMaxMv) {
        out.fault = PadPpsChipVbusOvp;
        return out;
    }
    if (maxLegMa > kPadPpsLegEmergMaxMa) {
        out.fault = PadPpsLegOcp;
        return out;
    }
    if (m->vbat > kPadPpsPrimaryHardMv || s->vsys > kPadPpsSlaveHardMv) {
        out.fault = PadPpsOutputOvp;
        return out;
    }
    if (pathDropMv >= kPadPpsPathHardMv) {
        out.fault = PadPpsPathDrop;
        return out;
    }
    if (m->dieDeciC >= kPadPpsDieMaxDeciC || s->dieDeciC >= kPadPpsDieMaxDeciC ||
        in->tempDeciC < 151 || in->tempDeciC > 480) {
        out.fault = PadPpsThermal;
        return out;
    }
    const int64_t absBattUa = in->battCurrentUa < 0 ? -(int64_t)in->battCurrentUa : (int64_t)in->battCurrentUa;
    if (absBattUa > (int64_t)kPadPpsBattHardMa * 1000LL) {
        out.fault = PadPpsBattOcp;
        return out;
    }
    if (in->targetMa < kPadPpsMinTargetMa) {
        out.fault = PadPpsLimitDone;
        return out;
    }

    /* Post-5s input-loss guard */
    if (in->pastInputGrace) {
        if (totalIbus < kPadPpsInputLossMinMa) {
            if (++st->lowIbusCount >= kPadPpsInputLossChecks) {
                out.fault = PadPpsInputLoss;
                return out;
            }
        } else {
            st->lowIbusCount = 0u;
        }
    } else {
        st->lowIbusCount = 0u;
    }

    /* Consecutive full/tail completion (negative battCurrentUa = into cell) */
    if (in->checkFullNow) {
        const int32_t chgMa = -(in->battCurrentUa / 1000);
        if (in->socPct >= 95 && in->cellMv >= kPadPpsCvEnterMv && chgMa > 0 && chgMa < 600) {
            if (++st->fullCount >= kPadPpsFullChecks) {
                out.fault = PadPpsFullDone;
                return out;
            }
        } else {
            st->fullCount = 0u;
        }
    }

    /* Loaded cell voltage CV hysteresis */
    if (in->cellMv >= kPadPpsCvEnterMv) st->cvActive = true;
    else if (in->cellMv <= kPadPpsCvReleaseMv) st->cvActive = false;

    const uint32_t minFloorMv = padPpsQuantizeMv(apdo, kPadPpsEntryMv);

    /* 2. Emergency per-leg current backoff (2651..2850 mA): -100 mV, max 3 consecutive steps */
    if (maxLegMa > kPadPpsLegNormalMaxMa) {
        if (++st->emergSteps > kPadPpsEmergMaxSteps || in->curReqMv < minFloorMv + 100u) {
            out.fault = PadPpsLegOcp;
            return out;
        }
        out.nextReqMv = padPpsQuantizeMv(apdo, in->curReqMv - 100u);
        out.action = PadPpsRegAdjust;
        out.fault = PadPpsOk;
        return out;
    }
    st->emergSteps = 0u;

    /* 3. Output voltage or secondary path-drop soft taper: latch & -100 mV */
    if (m->vbat >= kPadPpsPrimaryTaperMv || s->vsys >= kPadPpsSlaveTaperMv ||
        pathDropMv >= kPadPpsPathSoftMv) {
        st->outputTaper = true;
        if (in->curReqMv >= minFloorMv + 100u) {
            out.nextReqMv = padPpsQuantizeMv(apdo, in->curReqMv - 100u);
            out.action = (out.nextReqMv != in->curReqMv) ? PadPpsRegAdjust : PadPpsRegHold;
        } else {
            out.action = PadPpsRegHold;
        }
        out.fault = PadPpsOk;
        return out;
    }

    /* 4. Chip-side VBUS soft ceiling (>= 9250 mV): -60 mV */
    if (maxVbus >= kPadPpsChipVbusSoftMv) {
        if (in->curReqMv >= minFloorMv + 60u) {
            out.nextReqMv = padPpsQuantizeMv(apdo, in->curReqMv - 60u);
            out.action = (out.nextReqMv != in->curReqMv) ? PadPpsRegAdjust : PadPpsRegHold;
        } else {
            out.action = PadPpsRegHold;
        }
        out.fault = PadPpsOk;
        return out;
    }

    /* 5. CV active, per-leg soft cap (> 2450 mA), or over-target (> target + 150 mA): -40 mV */
    if ((st->cvActive && in->cellMv >= kPadPpsCvEnterMv) ||
        maxLegMa > kPadPpsLegSoftMa ||
        totalIbus > in->targetMa + 150u) {
        if (in->curReqMv >= minFloorMv + 40u) {
            out.nextReqMv = padPpsQuantizeMv(apdo, in->curReqMv - 40u);
            out.action = (out.nextReqMv != in->curReqMv) ? PadPpsRegAdjust : PadPpsRegHold;
        } else {
            out.action = PadPpsRegHold;
        }
        out.fault = PadPpsOk;
        return out;
    }

    /* 6. Upward acquisition/hold tracking (blocked when outputTaper or cvActive) */
    if (!st->outputTaper && !st->cvActive &&
        maxLegMa <= kPadPpsLegUpMaxMa &&
        maxVbus < kPadPpsChipVbusUpMaxMv &&
        totalIbus + 250u < in->targetMa) {
        uint32_t step = 20u;
        if (st->acquireSteps < kPadPpsAcquireMaxSteps && totalIbus + 600u < in->targetMa) {
            step = 60u;
            ++st->acquireSteps;
        } else if (totalIbus + 350u < in->targetMa) {
            step = 40u;
            if (st->acquireSteps < kPadPpsAcquireMaxSteps) ++st->acquireSteps;
        }
        const uint32_t nextMv = padPpsQuantizeMv(apdo, in->curReqMv + step);
        if (nextMv > in->curReqMv) {
            out.nextReqMv = nextMv;
            out.action = PadPpsRegAdjust;
            out.fault = PadPpsOk;
            return out;
        }
    }

    out.action = (wantMa != in->curReqMa) ? PadPpsRegAdjust : PadPpsRegHold;
    out.fault = PadPpsOk;
    return out;
}

static inline const char *padPpsPhaseName(unsigned phase) {
    static const char *const names[] = {
        "idle", "step5v", "pdo", "prep", "ramp", "center",
        "m-on", "s-on", "acq", "hold", "rec5v"
    };
    return phase < sizeof(names) / sizeof(names[0]) ? names[phase] : "unk";
}

static inline const char *padPpsFaultName(unsigned fault) {
    static const char *const names[] = {
        "ok", "port", "no-apdo", "pdo-to", "cmd", "sc-prep", "center",
        "m-start", "s-start", "vbus-ovp", "leg-ocp", "out-ovp", "path-drop",
        "thermal", "batt-ocp", "in-loss", "full", "limit"
    };
    return fault < sizeof(names) / sizeof(names[0]) ? names[fault] : "unk";
}

#ifdef __cplusplus
}
#endif

#endif /* OPD2404_PAD_PPS_H */
