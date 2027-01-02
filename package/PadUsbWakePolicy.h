/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * OPD2404 / SM8650 (PM8550B) USB-C VBUS/USBIN sleep wake-edge confirmation
 * and empty-port DRP spurious-wakeup governance policy.
 *
 * Freestanding C11 / C++17 header (no libc / IOKit dependencies) shared by
 * PadWatchdog.cpp, PadSleep.cpp, and host-side regression tests.
 *
 * Hardware and specification provenance:
 * - SM8650 SPMI PMIC arbiter periph_irq -> PDC pin 1 -> SPI 481 -> GIC INTID 513
 *   (shared by PMK8550 PON power button, PMK8550 RTC alarm, and PM8550B SCHG/Type-C
 *   peripherals; see package/PadSleep.cpp and package/PadPowerButton.cpp).
 * - PM8550B (SPMI SID 7) SCHG USBIN peripheral (base + shift + 0x300):
 *     reg 0x10 = INT_RT_STS, bit 4 (0x10) = USBIN_PLUGIN_RT_STS
 *     (Qualcomm SMB5 / SCHG charger driver: drivers/power/supply/qcom/smb5-reg.h).
 * - PM8550B (SPMI SID 7) SCHG TYPEC peripheral (base + shift + 0x600):
 *     reg 0x0B = TYPEC_MISC_STATUS_REG, bit 5 (0x20) = VBUS_DETECTED
 *     (Linux mainline drivers/usb/typec/tcpm/qcom/qcom_pmic_typec_port.h).
 * - Debounce timing:
 *     USB Type-C Cable and Connector Specification (Rev 2.x, Section 4.5.2.2 /
 *     Table 4-29) defines tDRPTransition max = 1 ms for DRP role toggling between
 *     Unattached.SRC and Unattached.SNK, while real attach debounce tPDDebounce is
 *     10-20 ms. Spacing confirmation reads by 1000 us and requiring 2 consecutive
 *     consistent confirmation reads after the initial edge sample (3 total consistent
 *     reads across 2 ms >= 2 * tDRPTransition) filters transient empty-port DRP/VBUS
 *     comparator glitches while bounding IRQ-masked dwell to <= 3 ms (3 attempts max,
 *     matching the existing 3-attempt SPMI retry budget and tolerating 1 transient
 *     SPMI observer bus failure).
 */
#ifndef OPD2404_PAD_USB_WAKE_POLICY_H
#define OPD2404_PAD_USB_WAKE_POLICY_H

#include <stdbool.h>
#include <stdint.h>

/* PM8550B SPMI peripheral / register bit provenance constants */
#define OPD2404_PM8550B_SPMI_SID              7u
#define OPD2404_SPMI_PERIPH_WAKE_INTID        513u

#define OPD2404_SCHG_USBIN_INT_RT_STS_REG     0x10u
#define OPD2404_SCHG_USBIN_PLUGIN_BIT         0x10u /* INT_RT_STS bit 4: USBIN_PLUGIN_RT_STS */
#define OPD2404_TYPEC_MISC_STATUS_REG         0x0bu
#define OPD2404_TYPEC_VBUS_DETECTED_BIT       0x20u /* TYPEC_MISC_STATUS bit 5: VBUS_DETECTED */

/* Packed dual-bit SPMI observer mask exported by opd2404_sleep_usbin_status_raw */
#define OPD2404_USB_WAKE_RAW_USBIN_VALID      (1u << 0)
#define OPD2404_USB_WAKE_RAW_USBIN_PLUGIN     (1u << 1)
#define OPD2404_USB_WAKE_RAW_TYPEC_VALID      (1u << 2)
#define OPD2404_USB_WAKE_RAW_TYPEC_VBUS       (1u << 3)

/* Consecutive-sample confirmation parameters (see USB Type-C Spec Table 4-29 above) */
#define OPD2404_USB_WAKE_SAMPLE_DELAY_US      1000u /* >= tDRPTransition max (1 ms) */
#define OPD2404_USB_WAKE_CONFIRM_SAMPLES      2u    /* consecutive confirms after initial read (3 total) */
#define OPD2404_USB_WAKE_MAX_CONFIRM_ATTEMPTS 3u    /* <= 3 ms IRQ-masked dwell; tolerates 1 SPMI read fail */

typedef enum {
    PAD_USB_WAKE_SIGNAL_INVALID = 0,         /* neither SPMI peripheral readable */
    PAD_USB_WAKE_SIGNAL_NONE = 1,            /* readable, neither USBIN_PLUGIN nor TYPEC_VBUS set */
    PAD_USB_WAKE_SIGNAL_USBIN_ONLY = 2,      /* only SCHG USBIN_PLUGIN_RT_STS asserted */
    PAD_USB_WAKE_SIGNAL_TYPEC_VBUS_ONLY = 3, /* only TYPEC_MISC_STATUS.VBUS_DETECTED asserted */
    PAD_USB_WAKE_SIGNAL_BOTH = 4,            /* both USBIN_PLUGIN_RT_STS and TYPEC_VBUS asserted */
    PAD_USB_WAKE_SIGNAL_COMBINED_ONLINE = 5  /* legacy single-bool online=1 without per-bit split */
} PadUsbWakeSignalClass;

typedef enum {
    PAD_USB_WAKE_STEP_CONTINUE = 0,          /* need more confirmation samples */
    PAD_USB_WAKE_STEP_CONFIRMED = 1,         /* consecutive consistent confirmation threshold met */
    PAD_USB_WAKE_STEP_REJECTED = 2           /* reversed/glitched reading observed; stop immediately */
} PadUsbWakeStepStatus;

typedef enum {
    PAD_USB_WAKE_OUTCOME_NO_CHANGE = 0,            /* initial reading matches sleep baseline */
    PAD_USB_WAKE_OUTCOME_PLUG_CONFIRMED = 1,       /* 0 -> 1 confirmed by consecutive matching reads */
    PAD_USB_WAKE_OUTCOME_PLUG_FAILOPEN_BUS = 2,    /* 0 -> 1 preserved when confirm hit SPMI bus errors (0 mismatches) */
    PAD_USB_WAKE_OUTCOME_PLUG_FAILOPEN_NO_READ = 3,/* initial SPMI read unavailable on !maintenance && !chg_before */
    PAD_USB_WAKE_OUTCOME_PLUG_GLITCH_REJECTED = 4, /* 0 -> 1 transient glitch reversed during confirm */
    PAD_USB_WAKE_OUTCOME_UNPLUG_CONFIRMED = 5,     /* 1 -> 0 confirmed by consecutive matching reads */
    PAD_USB_WAKE_OUTCOME_UNPLUG_REJECTED_GLITCH = 6,/* 1 -> 0 reversed during confirm */
    PAD_USB_WAKE_OUTCOME_UNPLUG_REJECTED_BUS = 7,  /* 1 -> 0 could not confirm due to SPMI bus failures */
    PAD_USB_WAKE_OUTCOME_UNREADABLE_IGNORED = 8    /* initial SPMI read failed during maintenance or chg_before==1 */
} PadUsbWakeOutcome;

typedef struct {
    bool read_ok;
    bool online;
    uint32_t raw_mask;
    PadUsbWakeSignalClass signal_class;
} PadUsbWakeSample;

typedef struct {
    bool target_online;
    uint8_t required_confirms;
    uint8_t max_attempts;
    uint8_t attempts;
    uint8_t consecutive_matches;
    uint8_t total_matches;
    uint8_t mismatches;
    uint8_t bus_failures;
    PadUsbWakeSignalClass initial_signal;
    PadUsbWakeSignalClass last_signal;
} PadUsbWakeConfirmState;

typedef struct {
    bool should_wake;
    bool update_charger_online;
    bool next_charger_online;
    bool count_spurious_usb;
    PadUsbWakeOutcome outcome;
    PadUsbWakeSignalClass initial_signal;
    PadUsbWakeSignalClass final_signal;
    uint8_t total_reads;
    uint8_t confirm_matches;
    uint8_t bus_failures;
} PadUsbWakeDecision;

typedef struct {
    uint32_t spurious_empty_port;
    uint32_t plug_glitch_rejected;
    uint32_t plug_confirmed;
    uint32_t plug_failopen;
    uint32_t unplug_confirmed;
    uint32_t unplug_rejected;
    uint32_t typec_vbus_only_events;
    uint32_t usbin_only_events;
} PadUsbWakeStats;

typedef PadUsbWakeSample (*PadUsbWakeReadFn)(void *ctx);
typedef void (*PadUsbWakeDelayUsFn)(void *ctx, uint32_t delay_us);

static inline uint32_t opd2404_usb_wake_pack_raw(
    bool usbin_valid,
    uint8_t usbin_rt_sts,
    bool typec_valid,
    uint8_t typec_misc_sts)
{
    uint32_t mask = 0u;
    if (usbin_valid) {
        mask |= OPD2404_USB_WAKE_RAW_USBIN_VALID;
        if ((usbin_rt_sts & OPD2404_SCHG_USBIN_PLUGIN_BIT) != 0u) {
            mask |= OPD2404_USB_WAKE_RAW_USBIN_PLUGIN;
        }
    }
    if (typec_valid) {
        mask |= OPD2404_USB_WAKE_RAW_TYPEC_VALID;
        if ((typec_misc_sts & OPD2404_TYPEC_VBUS_DETECTED_BIT) != 0u) {
            mask |= OPD2404_USB_WAKE_RAW_TYPEC_VBUS;
        }
    }
    return mask;
}

static inline PadUsbWakeSignalClass opd2404_usb_wake_classify_raw(uint32_t raw_mask)
{
    bool u_valid = (raw_mask & OPD2404_USB_WAKE_RAW_USBIN_VALID) != 0u;
    bool t_valid = (raw_mask & OPD2404_USB_WAKE_RAW_TYPEC_VALID) != 0u;
    bool u_on = u_valid && ((raw_mask & OPD2404_USB_WAKE_RAW_USBIN_PLUGIN) != 0u);
    bool t_on = t_valid && ((raw_mask & OPD2404_USB_WAKE_RAW_TYPEC_VBUS) != 0u);

    if (!u_valid && !t_valid) return PAD_USB_WAKE_SIGNAL_INVALID;
    if (u_on && t_on) return PAD_USB_WAKE_SIGNAL_BOTH;
    if (u_on) return PAD_USB_WAKE_SIGNAL_USBIN_ONLY;
    if (t_on) return PAD_USB_WAKE_SIGNAL_TYPEC_VBUS_ONLY;
    return PAD_USB_WAKE_SIGNAL_NONE;
}

static inline PadUsbWakeSample opd2404_usb_wake_sample_from_raw(
    uint32_t raw_mask,
    bool require_usbin_if_valid)
{
    PadUsbWakeSample s;
    PadUsbWakeSignalClass cls = opd2404_usb_wake_classify_raw(raw_mask);
    bool u_valid = (raw_mask & OPD2404_USB_WAKE_RAW_USBIN_VALID) != 0u;

    s.read_ok = (cls != PAD_USB_WAKE_SIGNAL_INVALID);
    s.raw_mask = raw_mask;
    s.signal_class = cls;
    if (!s.read_ok) {
        s.online = false;
    } else if (require_usbin_if_valid && u_valid) {
        s.online = (cls == PAD_USB_WAKE_SIGNAL_BOTH || cls == PAD_USB_WAKE_SIGNAL_USBIN_ONLY);
    } else {
        s.online = (cls == PAD_USB_WAKE_SIGNAL_BOTH ||
                    cls == PAD_USB_WAKE_SIGNAL_USBIN_ONLY ||
                    cls == PAD_USB_WAKE_SIGNAL_TYPEC_VBUS_ONLY);
    }
    return s;
}

static inline PadUsbWakeSample opd2404_usb_wake_sample_from_online(bool read_ok, bool online)
{
    PadUsbWakeSample s;
    s.read_ok = read_ok;
    s.online = read_ok && online;
    s.raw_mask = 0u;
    if (!read_ok) {
        s.signal_class = PAD_USB_WAKE_SIGNAL_INVALID;
    } else if (online) {
        s.signal_class = PAD_USB_WAKE_SIGNAL_COMBINED_ONLINE;
    } else {
        s.signal_class = PAD_USB_WAKE_SIGNAL_NONE;
    }
    return s;
}

static inline const char *opd2404_usb_wake_signal_name(PadUsbWakeSignalClass cls)
{
    switch (cls) {
    case PAD_USB_WAKE_SIGNAL_NONE:            return "none";
    case PAD_USB_WAKE_SIGNAL_USBIN_ONLY:      return "usbin_only";
    case PAD_USB_WAKE_SIGNAL_TYPEC_VBUS_ONLY: return "typec_vbus_only";
    case PAD_USB_WAKE_SIGNAL_BOTH:            return "both";
    case PAD_USB_WAKE_SIGNAL_COMBINED_ONLINE: return "combined_online";
    default:                                  return "invalid";
    }
}

static inline const char *opd2404_usb_wake_outcome_name(PadUsbWakeOutcome outcome)
{
    switch (outcome) {
    case PAD_USB_WAKE_OUTCOME_NO_CHANGE:              return "no_change";
    case PAD_USB_WAKE_OUTCOME_PLUG_CONFIRMED:         return "plug_confirmed";
    case PAD_USB_WAKE_OUTCOME_PLUG_FAILOPEN_BUS:      return "plug_failopen_bus";
    case PAD_USB_WAKE_OUTCOME_PLUG_FAILOPEN_NO_READ:  return "plug_failopen_no_read";
    case PAD_USB_WAKE_OUTCOME_PLUG_GLITCH_REJECTED:   return "plug_glitch_rejected";
    case PAD_USB_WAKE_OUTCOME_UNPLUG_CONFIRMED:       return "unplug_confirmed";
    case PAD_USB_WAKE_OUTCOME_UNPLUG_REJECTED_GLITCH: return "unplug_rejected_glitch";
    case PAD_USB_WAKE_OUTCOME_UNPLUG_REJECTED_BUS:    return "unplug_rejected_bus";
    case PAD_USB_WAKE_OUTCOME_UNREADABLE_IGNORED:     return "unreadable_ignored";
    default:                                          return "unknown";
    }
}

static inline void opd2404_usb_wake_confirm_init(
    PadUsbWakeConfirmState *st,
    bool target_online,
    PadUsbWakeSignalClass initial_signal,
    uint8_t required_confirms,
    uint8_t max_attempts)
{
    if (!st) return;
    if (required_confirms == 0u) required_confirms = OPD2404_USB_WAKE_CONFIRM_SAMPLES;
    if (max_attempts < required_confirms) max_attempts = required_confirms;

    st->target_online = target_online;
    st->required_confirms = required_confirms;
    st->max_attempts = max_attempts;
    st->attempts = 0u;
    st->consecutive_matches = 0u;
    st->total_matches = 0u;
    st->mismatches = 0u;
    st->bus_failures = 0u;
    st->initial_signal = initial_signal;
    st->last_signal = initial_signal;
}

static inline PadUsbWakeStepStatus opd2404_usb_wake_confirm_step(
    PadUsbWakeConfirmState *st,
    PadUsbWakeSample sample)
{
    if (!st) return PAD_USB_WAKE_STEP_REJECTED;
    if (st->attempts < 255u) st->attempts++;

    if (!sample.read_ok) {
        if (st->bus_failures < 255u) st->bus_failures++;
        /* Require uninterrupted consecutive confirmation reads; bus failure breaks the streak. */
        st->consecutive_matches = 0u;
        return PAD_USB_WAKE_STEP_CONTINUE;
    }

    st->last_signal = sample.signal_class;
    if (sample.online != st->target_online) {
        if (st->mismatches < 255u) st->mismatches++;
        st->consecutive_matches = 0u;
        return PAD_USB_WAKE_STEP_REJECTED;
    }

    if (st->total_matches < 255u) st->total_matches++;
    if (st->consecutive_matches < 255u) st->consecutive_matches++;
    if (st->consecutive_matches >= st->required_confirms) {
        return PAD_USB_WAKE_STEP_CONFIRMED;
    }
    return PAD_USB_WAKE_STEP_CONTINUE;
}

static inline PadUsbWakeOutcome opd2404_usb_wake_confirm_finalize(const PadUsbWakeConfirmState *st)
{
    if (!st) return PAD_USB_WAKE_OUTCOME_UNREADABLE_IGNORED;

    if (st->mismatches > 0u) {
        return st->target_online
            ? PAD_USB_WAKE_OUTCOME_PLUG_GLITCH_REJECTED
            : PAD_USB_WAKE_OUTCOME_UNPLUG_REJECTED_GLITCH;
    }

    if (st->consecutive_matches >= st->required_confirms) {
        return st->target_online
            ? PAD_USB_WAKE_OUTCOME_PLUG_CONFIRMED
            : PAD_USB_WAKE_OUTCOME_UNPLUG_CONFIRMED;
    }

    if (st->target_online) {
        /*
         * Plug-in edge saw zero disagreeing samples and could not finish
         * consecutive confirmation strictly due to SPMI observer bus failures:
         * preserve the initial plug-in event (fail-open) so a real charger
         * insertion is never dropped during SPMI contention.
         */
        if (st->bus_failures > 0u) {
            return PAD_USB_WAKE_OUTCOME_PLUG_FAILOPEN_BUS;
        }
        return PAD_USB_WAKE_OUTCOME_PLUG_GLITCH_REJECTED;
    }

    /* Unplug MUST be confirmed by consecutive consistent reads; never overwrite on SPMI error. */
    return PAD_USB_WAKE_OUTCOME_UNPLUG_REJECTED_BUS;
}

static inline PadUsbWakeDecision opd2404_usb_wake_evaluate_cfg(
    bool charger_online_at_sleep,
    bool maintenance_wake,
    bool usb_device_enumerated,
    uint8_t required_confirms,
    uint8_t max_attempts,
    uint32_t sample_delay_us,
    PadUsbWakeReadFn read_fn,
    PadUsbWakeDelayUsFn delay_fn,
    void *ctx)
{
    PadUsbWakeDecision d;
    PadUsbWakeSample init;
    PadUsbWakeConfirmState st;
    uint8_t i;

    d.should_wake = false;
    d.update_charger_online = false;
    d.next_charger_online = charger_online_at_sleep;
    d.count_spurious_usb = false;
    d.outcome = PAD_USB_WAKE_OUTCOME_NO_CHANGE;
    d.initial_signal = PAD_USB_WAKE_SIGNAL_INVALID;
    d.final_signal = PAD_USB_WAKE_SIGNAL_INVALID;
    d.total_reads = 0u;
    d.confirm_matches = 0u;
    d.bus_failures = 0u;

    if (!read_fn) {
        init = opd2404_usb_wake_sample_from_online(false, false);
    } else {
        init = read_fn(ctx);
        d.total_reads = 1u;
    }
    d.initial_signal = init.signal_class;
    d.final_signal = init.signal_class;

    if (!init.read_ok) {
        if (read_fn) d.bus_failures = 1u;
        /* If SPMI observer is unavailable, never swallow an unknown non-maintenance plug IRQ. */
        if (!maintenance_wake && !charger_online_at_sleep) {
            d.outcome = PAD_USB_WAKE_OUTCOME_PLUG_FAILOPEN_NO_READ;
            d.should_wake = true;
        } else {
            d.outcome = PAD_USB_WAKE_OUTCOME_UNREADABLE_IGNORED;
        }
        return d;
    }

    if (init.online == charger_online_at_sleep) {
        d.outcome = PAD_USB_WAKE_OUTCOME_NO_CHANGE;
        /*
         * INTID 513 fired on battery with neither power button nor RTC alarm
         * asserted and no USB device enumerated: count as empty-port DRP /
         * PMIC spurious USB wakeup without waking the system.
         */
        if (!maintenance_wake && !init.online && !usb_device_enumerated) {
            d.count_spurious_usb = true;
        }
        return d;
    }

    opd2404_usb_wake_confirm_init(
        &st, init.online, init.signal_class, required_confirms, max_attempts);

    for (i = 0u; i < st.max_attempts; ++i) {
        PadUsbWakeSample probe;
        PadUsbWakeStepStatus step;
        if (delay_fn && sample_delay_us > 0u) {
            delay_fn(ctx, sample_delay_us);
        }
        probe = read_fn(ctx);
        if (d.total_reads < 255u) d.total_reads++;
        step = opd2404_usb_wake_confirm_step(&st, probe);
        if (step != PAD_USB_WAKE_STEP_CONTINUE) {
            break;
        }
    }

    d.final_signal = st.last_signal;
    d.confirm_matches = st.total_matches;
    d.bus_failures = st.bus_failures;
    d.outcome = opd2404_usb_wake_confirm_finalize(&st);

    switch (d.outcome) {
    case PAD_USB_WAKE_OUTCOME_PLUG_CONFIRMED:
    case PAD_USB_WAKE_OUTCOME_PLUG_FAILOPEN_BUS:
        d.update_charger_online = true;
        d.next_charger_online = true;
        d.should_wake = true;
        break;
    case PAD_USB_WAKE_OUTCOME_UNPLUG_CONFIRMED:
        d.update_charger_online = true;
        d.next_charger_online = false;
        d.should_wake = false;
        break;
    case PAD_USB_WAKE_OUTCOME_PLUG_GLITCH_REJECTED:
        d.should_wake = false;
        d.count_spurious_usb = !usb_device_enumerated;
        break;
    case PAD_USB_WAKE_OUTCOME_UNPLUG_REJECTED_GLITCH:
    case PAD_USB_WAKE_OUTCOME_UNPLUG_REJECTED_BUS:
    default:
        d.should_wake = false;
        break;
    }

    return d;
}

static inline PadUsbWakeDecision opd2404_usb_wake_evaluate(
    bool charger_online_at_sleep,
    bool maintenance_wake,
    bool usb_device_enumerated,
    PadUsbWakeReadFn read_fn,
    PadUsbWakeDelayUsFn delay_fn,
    void *ctx)
{
    return opd2404_usb_wake_evaluate_cfg(
        charger_online_at_sleep,
        maintenance_wake,
        usb_device_enumerated,
        OPD2404_USB_WAKE_CONFIRM_SAMPLES,
        OPD2404_USB_WAKE_MAX_CONFIRM_ATTEMPTS,
        OPD2404_USB_WAKE_SAMPLE_DELAY_US,
        read_fn,
        delay_fn,
        ctx);
}

static inline void opd2404_usb_wake_stats_init(PadUsbWakeStats *stats)
{
    if (!stats) return;
    stats->spurious_empty_port = 0u;
    stats->plug_glitch_rejected = 0u;
    stats->plug_confirmed = 0u;
    stats->plug_failopen = 0u;
    stats->unplug_confirmed = 0u;
    stats->unplug_rejected = 0u;
    stats->typec_vbus_only_events = 0u;
    stats->usbin_only_events = 0u;
}

static inline void opd2404_usb_wake_stats_record(
    PadUsbWakeStats *stats,
    const PadUsbWakeDecision *d)
{
    if (!stats || !d) return;
    if (d->count_spurious_usb) stats->spurious_empty_port++;
    if (d->initial_signal == PAD_USB_WAKE_SIGNAL_TYPEC_VBUS_ONLY) {
        stats->typec_vbus_only_events++;
    } else if (d->initial_signal == PAD_USB_WAKE_SIGNAL_USBIN_ONLY) {
        stats->usbin_only_events++;
    }
    switch (d->outcome) {
    case PAD_USB_WAKE_OUTCOME_PLUG_GLITCH_REJECTED:
        stats->plug_glitch_rejected++;
        break;
    case PAD_USB_WAKE_OUTCOME_PLUG_CONFIRMED:
        stats->plug_confirmed++;
        break;
    case PAD_USB_WAKE_OUTCOME_PLUG_FAILOPEN_BUS:
    case PAD_USB_WAKE_OUTCOME_PLUG_FAILOPEN_NO_READ:
        stats->plug_failopen++;
        break;
    case PAD_USB_WAKE_OUTCOME_UNPLUG_CONFIRMED:
        stats->unplug_confirmed++;
        break;
    case PAD_USB_WAKE_OUTCOME_UNPLUG_REJECTED_GLITCH:
    case PAD_USB_WAKE_OUTCOME_UNPLUG_REJECTED_BUS:
        stats->unplug_rejected++;
        break;
    default:
        break;
    }
}

#endif /* OPD2404_PAD_USB_WAKE_POLICY_H */
