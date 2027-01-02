/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * 一加平板 Pro（OPD2404 / OPD2403）双 SC8547A 电荷泵策略、充电电量上限保护与电芯温控阶梯曲线。
 * 无框架依赖（纯 C11 / C++17 freestanding），供内核驱动与主机侧单元测试直接包含验证。
 */
#ifndef OPD2404_PAD_CHARGE_POLICY_H
#define OPD2404_PAD_CHARGE_POLICY_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define OPD2404_CHARGE_LIMIT_MIN_PCT     60
#define OPD2404_CHARGE_LIMIT_MAX_PCT     100
#define OPD2404_CHARGE_LIMIT_DEFAULT_PCT 100
#define OPD2404_CHARGE_HYSTERESIS_PCT    3

enum PadChargeProtocol {
    PAD_CHARGE_PROTO_NONE     = 0,
    PAD_CHARGE_PROTO_SDP      = 1,
    PAD_CHARGE_PROTO_CDP      = 2,
    PAD_CHARGE_PROTO_DCP      = 3,
    PAD_CHARGE_PROTO_TYPEC    = 4,
    PAD_CHARGE_PROTO_PD5V     = 5,
    PAD_CHARGE_PROTO_PD9V     = 6,
    PAD_CHARGE_PROTO_QC5V     = 7,
    PAD_CHARGE_PROTO_QC9V     = 8,
    PAD_CHARGE_PROTO_SVOOC_CP = 9,
    PAD_CHARGE_PROTO_VOOC     = 10,
    PAD_CHARGE_PROTO_PPS_CP   = 11,
};

enum PadChargeThermalTier {
    PAD_CHG_THERMAL_COLD_STOP     = 0,
    PAD_CHG_THERMAL_COOL          = 1,
    PAD_CHG_THERMAL_NORMAL        = 2,
    PAD_CHG_THERMAL_WARM          = 3,
    PAD_CHG_THERMAL_HOT           = 4,
    PAD_CHG_THERMAL_CRITICAL_STOP = 5,
};

typedef struct {
    bool suspended_by_limit;
    int last_limit_pct;
} PadChargeLimitState;

typedef struct {
    bool allow_charging;
    bool allow_charge_pump;
    bool suspended_by_limit;
    uint8_t thermal_tier;
    uint32_t max_current_ma;
    uint32_t max_power_mw;
} PadChargePolicyDecision;

static inline int opd2404_charge_limit_clamp(int pct) {
    if (pct < OPD2404_CHARGE_LIMIT_MIN_PCT) return OPD2404_CHARGE_LIMIT_MIN_PCT;
    if (pct > OPD2404_CHARGE_LIMIT_MAX_PCT) return OPD2404_CHARGE_LIMIT_MAX_PCT;
    return pct;
}

static inline bool opd2404_charge_limit_valid(int pct) {
    return pct >= OPD2404_CHARGE_LIMIT_MIN_PCT && pct <= OPD2404_CHARGE_LIMIT_MAX_PCT;
}

/*
 * 电量上限保护评估（带 3% 滞回区间防止在阈值附近反复启停）：
 * - limit_pct == 100 时关闭养护上限，始终允许充电；
 * - soc_pct >= limit_pct 时暂停充电并锁存 suspended_by_limit；
 * - 暂停后需回落至 <= limit_pct - OPD2404_CHARGE_HYSTERESIS_PCT 才恢复充电。
 */
static inline bool opd2404_charge_limit_eval(PadChargeLimitState *st, int soc_pct, int limit_pct) {
    int limit = opd2404_charge_limit_clamp(limit_pct);
    if (!st) {
        return limit >= OPD2404_CHARGE_LIMIT_MAX_PCT || soc_pct < limit;
    }
    st->last_limit_pct = limit;
    if (limit >= OPD2404_CHARGE_LIMIT_MAX_PCT) {
        st->suspended_by_limit = false;
        return true;
    }
    if (soc_pct < 0) {
        /* 电量读数无效时保持上次状态，避免误触发抖动 */
        return !st->suspended_by_limit;
    }
    if (soc_pct >= limit) {
        st->suspended_by_limit = true;
        return false;
    }
    if (st->suspended_by_limit) {
        int resume_pct = limit - OPD2404_CHARGE_HYSTERESIS_PCT;
        if (soc_pct <= resume_pct) {
            st->suspended_by_limit = false;
            return true;
        }
        return false;
    }
    return true;
}

/*
 * 电芯温控安全阶梯曲线（temp_deci_c 单位为 0.1°C，对齐一加官方平板 SUPERVOOC 策略）：
 * - < 0.0°C       : 低温停充（0 mA，关闭电荷泵）
 * - 0.0..15.0°C   : 低温缓充（1500 mA，关闭电荷泵）
 * - 15.1..42.0°C  : 正常全速（6000 mA / 67W，允许双 SC8547A 电荷泵）
 * - 42.1..44.5°C  : 常温高段（4500 mA / ~38W，允许双电荷泵高速闪充）
 * - 44.6..48.0°C  : 温热持续（3000 mA / ~25W，允许双电荷泵维持闪充协议）
 * - 48.1..51.0°C  : 高温限流（1500 mA，关闭电荷泵切回主充）
 * - > 51.0°C      : 过温停充（0 mA，关闭电荷泵）
 */
static inline void opd2404_charge_thermal_step(int temp_deci_c, uint8_t *out_tier,
                                               uint32_t *out_max_ma, bool *out_cp_ok) {
    uint8_t tier = PAD_CHG_THERMAL_NORMAL;
    uint32_t max_ma = 6000u;
    bool cp_ok = true;

    if (temp_deci_c < 0) {
        tier = PAD_CHG_THERMAL_COLD_STOP;
        max_ma = 0u;
        cp_ok = false;
    } else if (temp_deci_c <= 150) {
        tier = PAD_CHG_THERMAL_COOL;
        max_ma = 1500u;
        cp_ok = false;
    } else if (temp_deci_c <= 420) {
        tier = PAD_CHG_THERMAL_NORMAL;
        max_ma = 6000u;
        cp_ok = true;
    } else if (temp_deci_c <= 445) {
        tier = PAD_CHG_THERMAL_WARM;
        max_ma = 4500u;
        cp_ok = true;
    } else if (temp_deci_c <= 480) {
        tier = PAD_CHG_THERMAL_WARM;
        max_ma = 3000u;
        cp_ok = true;
    } else if (temp_deci_c <= 510) {
        tier = PAD_CHG_THERMAL_HOT;
        max_ma = 1500u;
        cp_ok = false;
    } else {
        tier = PAD_CHG_THERMAL_CRITICAL_STOP;
        max_ma = 0u;
        cp_ok = false;
    }

    if (out_tier) *out_tier = tier;
    if (out_max_ma) *out_max_ma = max_ma;
    if (out_cp_ok) *out_cp_ok = cp_ok;
}

// v5 request units are 100 mA on the input side. Keep the legacy
// charger-policy estimate distinct from this negotiated PHY ceiling.
static inline uint32_t opd2404_charge_float_mv(int deci_c) {
    return deci_c >= 450 ? 4130u : (deci_c < 50 ? 4430u : 4455u);
}
static inline uint8_t opd2404_charge_request_code(int deci_c) {
    if (deci_c <= 150 || deci_c > 480) return 0;
    if (deci_c > 445) return 30;
    if (deci_c > 420) return 45;
    return 61;
}

// 原机在 5 V 识别期间最多取 10 W，保留较低的适配器限额。
static inline uint32_t padIdentifyIclUa(int32_t maxUa, int32_t measuredUa) {
    int32_t limit = maxUa > 0 ? maxUa : measuredUa;
    if (limit <= 0) return 0;
    return limit > 2000000 ? 2000000u : (uint32_t)limit;
}
static inline const char *opd2404_charge_protocol_name(uint8_t proto) {
    switch (proto) {
    case PAD_CHARGE_PROTO_SDP:      return "sdp";
    case PAD_CHARGE_PROTO_CDP:      return "cdp";
    case PAD_CHARGE_PROTO_DCP:      return "dcp";
    case PAD_CHARGE_PROTO_TYPEC:    return "typec";
    case PAD_CHARGE_PROTO_PD5V:     return "pd5v";
    case PAD_CHARGE_PROTO_PD9V:     return "pd9v";
    case PAD_CHARGE_PROTO_QC5V:     return "qc5v";
    case PAD_CHARGE_PROTO_QC9V:     return "qc9v";
    case PAD_CHARGE_PROTO_SVOOC_CP: return "svooc-cp";
    case PAD_CHARGE_PROTO_VOOC:     return "vooc";
    case PAD_CHARGE_PROTO_PPS_CP:   return "pps-cp";
    default:                        return "battery";
    }
}

static inline PadChargePolicyDecision opd2404_charge_policy_evaluate(
    PadChargeLimitState *st, int soc_pct, int limit_pct, int temp_deci_c,
    uint8_t protocol, uint32_t vbus_mv, bool dual_cp_ready) {
    PadChargePolicyDecision d;
    memset(&d, 0, sizeof(d));

    bool limit_allow = opd2404_charge_limit_eval(st, soc_pct, limit_pct);
    d.suspended_by_limit = st ? st->suspended_by_limit : !limit_allow;

    uint8_t tier = PAD_CHG_THERMAL_NORMAL;
    uint32_t max_ma = 0u;
    bool cp_ok = false;
    opd2404_charge_thermal_step(temp_deci_c, &tier, &max_ma, &cp_ok);
    d.thermal_tier = tier;

    if (!limit_allow || max_ma == 0u || protocol == PAD_CHARGE_PROTO_NONE) {
        d.allow_charging = false;
        d.allow_charge_pump = false;
        d.max_current_ma = 0u;
        d.max_power_mw = 0u;
        return d;
    }

    bool hv_proto = (protocol == PAD_CHARGE_PROTO_PD9V ||
                     protocol == PAD_CHARGE_PROTO_QC9V ||
                     protocol == PAD_CHARGE_PROTO_SVOOC_CP ||
                     protocol == PAD_CHARGE_PROTO_PPS_CP);
    d.allow_charging = true;
    d.allow_charge_pump = dual_cp_ready && cp_ok && hv_proto;
    if (!d.allow_charge_pump && max_ma > 3000u) {
        max_ma = 3000u;
    }
    d.max_current_ma = max_ma;
    uint32_t mv = (vbus_mv >= 4000u && vbus_mv <= 22000u) ? vbus_mv : (hv_proto ? 9000u : 5000u);
    d.max_power_mw = (uint32_t)(((uint64_t)mv * (uint64_t)max_ma) / 1000ULL);
    return d;
}

#endif /* OPD2404_PAD_CHARGE_POLICY_H */
