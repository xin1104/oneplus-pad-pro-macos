# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Falsifiable host tests for PM8550B USB-C VBUS/USBIN wake-edge governance."""
from pathlib import Path
import os
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / "package/PadUsbWakePolicy.h"
SLEEP_SRC = (ROOT / "package/PadSleep.cpp").read_text(encoding="utf-8")
WATCHDOG_SRC = (ROOT / "package/PadWatchdog.cpp").read_text(encoding="utf-8")
CC = os.environ.get("CC", "gcc")
CXX = os.environ.get("CXX", "g++")


POLICY_C_HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "PadUsbWakePolicy.h"

typedef struct {
    PadUsbWakeSample seq[16];
    unsigned count;
    unsigned idx;
    unsigned delay_calls;
    uint32_t total_delay_us;
} ProbeCtx;

static PadUsbWakeSample mock_read(void *arg)
{
    ProbeCtx *c = (ProbeCtx *)arg;
    if (c->idx < c->count) {
        return c->seq[c->idx++];
    }
    return opd2404_usb_wake_sample_from_online(false, false);
}

static void mock_delay(void *arg, uint32_t us)
{
    ProbeCtx *c = (ProbeCtx *)arg;
    c->delay_calls++;
    c->total_delay_us += us;
}

static PadUsbWakeSample mk_raw(bool u_ok, uint8_t u_reg, bool t_ok, uint8_t t_reg, bool strict)
{
    uint32_t m = opd2404_usb_wake_pack_raw(u_ok, u_reg, t_ok, t_reg);
    return opd2404_usb_wake_sample_from_raw(m, strict);
}

/* Exact pre-fix PadSleep.cpp first-success-exit loop for falsifiability proof. */
static bool legacy_first_success_exit_would_wake(bool chg_before, ProbeCtx *c)
{
    PadUsbWakeSample init = mock_read(c);
    if (!init.read_ok) return !chg_before;
    if (init.online != chg_before) {
        PadUsbWakeSample confirm = opd2404_usb_wake_sample_from_online(false, false);
        bool sampled = false;
        for (unsigned i = 0; i < 3u && !sampled; ++i) {
            mock_delay(c, 500u);
            confirm = mock_read(c);
            sampled = confirm.read_ok;
        }
        if (sampled ? (confirm.online != init.online) : !init.online) return false;
    }
    return !chg_before && init.online;
}

/* Exact PR #89 PadS2Idle.inc !sampled bug on unplug for falsifiability proof. */
static bool pr89_unplug_would_overwrite_baseline(bool chg_before, ProbeCtx *c)
{
    PadUsbWakeSample init = mock_read(c);
    if (!init.read_ok) return false;
    if (init.online != chg_before) {
        PadUsbWakeSample confirm = opd2404_usb_wake_sample_from_online(false, false);
        bool sampled = false;
        for (unsigned i = 0; i < 3u && !sampled; ++i) {
            confirm = mock_read(c);
            sampled = confirm.read_ok;
        }
        if (!sampled || confirm.online == init.online) {
            return true; /* overwrites gChargerOnlineAtSleep even when !sampled on unplug */
        }
    }
    return false;
}

int main(void)
{
    /* 1. Hardware bit constants and dual-bit signal classification */
    assert(OPD2404_SCHG_USBIN_INT_RT_STS_REG == 0x10u);
    assert(OPD2404_SCHG_USBIN_PLUGIN_BIT == 0x10u);
    assert(OPD2404_TYPEC_MISC_STATUS_REG == 0x0bu);
    assert(OPD2404_TYPEC_VBUS_DETECTED_BIT == 0x20u);
    assert(OPD2404_USB_WAKE_SAMPLE_DELAY_US >= 1000u);
    assert(OPD2404_USB_WAKE_CONFIRM_SAMPLES >= 2u);
    assert(OPD2404_USB_WAKE_MAX_CONFIRM_ATTEMPTS >= OPD2404_USB_WAKE_CONFIRM_SAMPLES);

    {
        PadUsbWakeSample s_inv = mk_raw(false, 0xffu, false, 0xffu, false);
        PadUsbWakeSample s_none = mk_raw(true, 0xefu, true, 0xdfu, false);
        PadUsbWakeSample s_usbin = mk_raw(true, 0x10u, true, 0x00u, false);
        PadUsbWakeSample s_typec_compat = mk_raw(true, 0x00u, true, 0x20u, false);
        PadUsbWakeSample s_typec_strict = mk_raw(true, 0x00u, true, 0x20u, true);
        PadUsbWakeSample s_typec_only_ch = mk_raw(false, 0x00u, true, 0x20u, true);
        PadUsbWakeSample s_both = mk_raw(true, 0x10u, true, 0x20u, true);

        assert(!s_inv.read_ok && !s_inv.online && s_inv.signal_class == PAD_USB_WAKE_SIGNAL_INVALID);
        assert(s_none.read_ok && !s_none.online && s_none.signal_class == PAD_USB_WAKE_SIGNAL_NONE);
        assert(s_usbin.read_ok && s_usbin.online && s_usbin.signal_class == PAD_USB_WAKE_SIGNAL_USBIN_ONLY);
        assert(s_typec_compat.read_ok && s_typec_compat.online &&
               s_typec_compat.signal_class == PAD_USB_WAKE_SIGNAL_TYPEC_VBUS_ONLY);
        /* Strict mode treats TYPEC_VBUS_ONLY as offline when USBIN channel is readable,
         * but preserves TYPEC_VBUS when USBIN channel is absent. */
        assert(s_typec_strict.read_ok && !s_typec_strict.online &&
               s_typec_strict.signal_class == PAD_USB_WAKE_SIGNAL_TYPEC_VBUS_ONLY);
        assert(s_typec_only_ch.read_ok && s_typec_only_ch.online &&
               s_typec_only_ch.signal_class == PAD_USB_WAKE_SIGNAL_TYPEC_VBUS_ONLY);
        assert(s_both.read_ok && s_both.online && s_both.signal_class == PAD_USB_WAKE_SIGNAL_BOTH);
        assert(strcmp(opd2404_usb_wake_signal_name(s_both.signal_class), "both") == 0);
        assert(strcmp(opd2404_usb_wake_signal_name(s_typec_compat.signal_class), "typec_vbus_only") == 0);
    }

    PadUsbWakeStats stats;
    opd2404_usb_wake_stats_init(&stats);

    /* 2. Falsifiability: transient glitch [1, 1, 0] fools old first-success-exit loop,
     *    but is cleanly rejected by consecutive-sample confirmation and counted as spurious. */
    {
        ProbeCtx old_ctx;
        ProbeCtx new_ctx;
        PadUsbWakeSample hi = mk_raw(true, 0x00u, true, 0x20u, false);
        PadUsbWakeSample lo = mk_raw(true, 0x00u, true, 0x00u, false);
        memset(&old_ctx, 0, sizeof(old_ctx));
        old_ctx.seq[0] = hi;
        old_ctx.seq[1] = hi;
        old_ctx.seq[2] = lo;
        old_ctx.count = 3u;
        new_ctx = old_ctx;

        assert(legacy_first_success_exit_would_wake(false, &old_ctx));

        PadUsbWakeDecision d = opd2404_usb_wake_evaluate(
            false, false, false, mock_read, mock_delay, &new_ctx);
        assert(!d.should_wake);
        assert(!d.update_charger_online);
        assert(!d.next_charger_online);
        assert(d.count_spurious_usb);
        assert(d.outcome == PAD_USB_WAKE_OUTCOME_PLUG_GLITCH_REJECTED);
        assert(d.initial_signal == PAD_USB_WAKE_SIGNAL_TYPEC_VBUS_ONLY);
        assert(d.final_signal == PAD_USB_WAKE_SIGNAL_NONE);
        assert(d.total_reads == 3u);
        assert(d.confirm_matches == 1u);
        assert(new_ctx.delay_calls == 2u);
        assert(new_ctx.total_delay_us == 2u * OPD2404_USB_WAKE_SAMPLE_DELAY_US);

        opd2404_usb_wake_stats_record(&stats, &d);
        assert(stats.spurious_empty_port == 1u);
        assert(stats.plug_glitch_rejected == 1u);
        assert(stats.typec_vbus_only_events == 1u);
    }

    /* 3. Single-sample immediate bounce [1, 0] rejects on first confirmation read */
    {
        ProbeCtx ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.seq[0] = mk_raw(true, 0x10u, true, 0x00u, false);
        ctx.seq[1] = mk_raw(true, 0x00u, true, 0x00u, false);
        ctx.count = 2u;

        PadUsbWakeDecision d = opd2404_usb_wake_evaluate(
            false, false, false, mock_read, mock_delay, &ctx);
        assert(!d.should_wake && !d.update_charger_online && d.count_spurious_usb);
        assert(d.outcome == PAD_USB_WAKE_OUTCOME_PLUG_GLITCH_REJECTED);
        assert(d.total_reads == 2u && ctx.delay_calls == 1u);
        opd2404_usb_wake_stats_record(&stats, &d);
        assert(stats.spurious_empty_port == 2u && stats.plug_glitch_rejected == 2u && stats.usbin_only_events == 1u);
    }

    /* 4. Real plug-in [1, 1, 1] confirms across 2 consecutive confirmation reads (3 total) */
    {
        ProbeCtx ctx;
        PadUsbWakeSample hi = mk_raw(true, 0x10u, true, 0x20u, false);
        memset(&ctx, 0, sizeof(ctx));
        ctx.seq[0] = hi;
        ctx.seq[1] = hi;
        ctx.seq[2] = hi;
        ctx.count = 3u;

        PadUsbWakeDecision d = opd2404_usb_wake_evaluate(
            false, false, false, mock_read, mock_delay, &ctx);
        assert(d.should_wake && d.update_charger_online && d.next_charger_online);
        assert(!d.count_spurious_usb);
        assert(d.outcome == PAD_USB_WAKE_OUTCOME_PLUG_CONFIRMED);
        assert(d.total_reads == 3u && d.confirm_matches == 2u && d.bus_failures == 0u);
        assert(ctx.delay_calls == 2u && ctx.total_delay_us == 2u * OPD2404_USB_WAKE_SAMPLE_DELAY_US);
        opd2404_usb_wake_stats_record(&stats, &d);
        assert(stats.plug_confirmed == 1u);
    }

    /* 5. Real plug-in with 1 transient SPMI bus failure [1, FAIL, 1, 1] confirms cleanly */
    {
        ProbeCtx ctx;
        PadUsbWakeSample hi = mk_raw(true, 0x10u, true, 0x20u, false);
        PadUsbWakeSample fail = opd2404_usb_wake_sample_from_online(false, false);
        memset(&ctx, 0, sizeof(ctx));
        ctx.seq[0] = hi;
        ctx.seq[1] = fail;
        ctx.seq[2] = hi;
        ctx.seq[3] = hi;
        ctx.count = 4u;

        PadUsbWakeDecision d = opd2404_usb_wake_evaluate(
            false, false, false, mock_read, mock_delay, &ctx);
        assert(d.should_wake && d.update_charger_online && d.next_charger_online);
        assert(d.outcome == PAD_USB_WAKE_OUTCOME_PLUG_CONFIRMED);
        assert(d.total_reads == 4u && d.confirm_matches == 2u && d.bus_failures == 1u);
    }

    /* 6. Plug-in with total SPMI bus outage during confirm [1, FAIL, FAIL, FAIL] fails open */
    {
        ProbeCtx ctx;
        PadUsbWakeSample hi = mk_raw(true, 0x10u, true, 0x20u, false);
        PadUsbWakeSample fail = opd2404_usb_wake_sample_from_online(false, false);
        memset(&ctx, 0, sizeof(ctx));
        ctx.seq[0] = hi;
        ctx.seq[1] = fail;
        ctx.seq[2] = fail;
        ctx.seq[3] = fail;
        ctx.count = 4u;

        PadUsbWakeDecision d = opd2404_usb_wake_evaluate(
            false, false, false, mock_read, mock_delay, &ctx);
        assert(d.should_wake && d.update_charger_online && d.next_charger_online);
        assert(!d.count_spurious_usb);
        assert(d.outcome == PAD_USB_WAKE_OUTCOME_PLUG_FAILOPEN_BUS);
        assert(d.total_reads == 4u && d.bus_failures == 3u);
        opd2404_usb_wake_stats_record(&stats, &d);
        assert(stats.plug_failopen == 1u);
    }

    /* 7. Unplug with SPMI bus outage [0, FAIL, FAIL, FAIL] MUST fail closed (contrast with PR #89 bug) */
    {
        ProbeCtx pr89_ctx;
        ProbeCtx new_ctx;
        PadUsbWakeSample lo = mk_raw(true, 0x00u, true, 0x00u, false);
        PadUsbWakeSample fail = opd2404_usb_wake_sample_from_online(false, false);
        memset(&pr89_ctx, 0, sizeof(pr89_ctx));
        pr89_ctx.seq[0] = lo;
        pr89_ctx.seq[1] = fail;
        pr89_ctx.seq[2] = fail;
        pr89_ctx.seq[3] = fail;
        pr89_ctx.count = 4u;
        new_ctx = pr89_ctx;

        assert(pr89_unplug_would_overwrite_baseline(true, &pr89_ctx));

        PadUsbWakeDecision d = opd2404_usb_wake_evaluate(
            true, false, false, mock_read, mock_delay, &new_ctx);
        assert(!d.should_wake);
        assert(!d.update_charger_online);
        assert(d.next_charger_online); /* baseline preserved as online */
        assert(!d.count_spurious_usb);
        assert(d.outcome == PAD_USB_WAKE_OUTCOME_UNPLUG_REJECTED_BUS);
        assert(d.total_reads == 4u && d.bus_failures == 3u);
        opd2404_usb_wake_stats_record(&stats, &d);
        assert(stats.unplug_rejected == 1u);
    }

    /* 8. Unplug with middle bus failure [0, 0, FAIL, 0] does not have 2 consecutive confirms -> fail closed */
    {
        ProbeCtx ctx;
        PadUsbWakeSample lo = mk_raw(true, 0x00u, true, 0x00u, false);
        PadUsbWakeSample fail = opd2404_usb_wake_sample_from_online(false, false);
        memset(&ctx, 0, sizeof(ctx));
        ctx.seq[0] = lo;
        ctx.seq[1] = lo;
        ctx.seq[2] = fail;
        ctx.seq[3] = lo;
        ctx.count = 4u;

        PadUsbWakeDecision d = opd2404_usb_wake_evaluate(
            true, false, false, mock_read, mock_delay, &ctx);
        assert(!d.should_wake && !d.update_charger_online && d.next_charger_online);
        assert(d.outcome == PAD_USB_WAKE_OUTCOME_UNPLUG_REJECTED_BUS);
    }

    /* 9. Unplug confirmed [0, 0, 0] clears baseline without waking and without counting spurious USB */
    {
        ProbeCtx ctx;
        PadUsbWakeSample lo = mk_raw(true, 0x00u, true, 0x00u, false);
        memset(&ctx, 0, sizeof(ctx));
        ctx.seq[0] = lo;
        ctx.seq[1] = lo;
        ctx.seq[2] = lo;
        ctx.count = 3u;

        PadUsbWakeDecision d = opd2404_usb_wake_evaluate(
            true, false, false, mock_read, mock_delay, &ctx);
        assert(!d.should_wake && d.update_charger_online && !d.next_charger_online);
        assert(!d.count_spurious_usb);
        assert(d.outcome == PAD_USB_WAKE_OUTCOME_UNPLUG_CONFIRMED);
        assert(d.total_reads == 3u && d.confirm_matches == 2u);
        opd2404_usb_wake_stats_record(&stats, &d);
        assert(stats.unplug_confirmed == 1u);
    }

    /* 10. Empty-port DRP quiet wake (chgBefore=0, init=0) increments spurious ONLY on non-maintenance empty port */
    {
        ProbeCtx ctx;
        PadUsbWakeSample lo = mk_raw(true, 0x00u, true, 0x00u, false);

        memset(&ctx, 0, sizeof(ctx));
        ctx.seq[0] = lo;
        ctx.count = 1u;
        PadUsbWakeDecision d_drp = opd2404_usb_wake_evaluate(
            false, false, false, mock_read, mock_delay, &ctx);
        assert(!d_drp.should_wake && !d_drp.update_charger_online && d_drp.count_spurious_usb);
        assert(d_drp.outcome == PAD_USB_WAKE_OUTCOME_NO_CHANGE);
        assert(d_drp.total_reads == 1u && ctx.delay_calls == 0u);

        /* Routine 10s RTC maintenance tick on battery must NOT inflate spurious_usb */
        memset(&ctx, 0, sizeof(ctx));
        ctx.seq[0] = lo;
        ctx.count = 1u;
        PadUsbWakeDecision d_rtc = opd2404_usb_wake_evaluate(
            false, true, false, mock_read, mock_delay, &ctx);
        assert(!d_rtc.should_wake && !d_rtc.count_spurious_usb);

        /* Active enumerated USB device must NOT count as empty-port DRP spurious */
        memset(&ctx, 0, sizeof(ctx));
        ctx.seq[0] = lo;
        ctx.count = 1u;
        PadUsbWakeDecision d_busy = opd2404_usb_wake_evaluate(
            false, false, true, mock_read, mock_delay, &ctx);
        assert(!d_busy.should_wake && !d_busy.count_spurious_usb);
    }

    /* 11. Initial SPMI read unavailable: fail-open only on !maintenance && !chg_before */
    {
        ProbeCtx ctx;
        memset(&ctx, 0, sizeof(ctx));
        PadUsbWakeDecision d_open = opd2404_usb_wake_evaluate(
            false, false, false, mock_read, mock_delay, &ctx);
        assert(d_open.should_wake && !d_open.update_charger_online && d_open.bus_failures == 1u);
        assert(d_open.outcome == PAD_USB_WAKE_OUTCOME_PLUG_FAILOPEN_NO_READ);

        memset(&ctx, 0, sizeof(ctx));
        PadUsbWakeDecision d_maint = opd2404_usb_wake_evaluate(
            false, true, false, mock_read, mock_delay, &ctx);
        assert(!d_maint.should_wake && d_maint.bus_failures == 1u &&
               d_maint.outcome == PAD_USB_WAKE_OUTCOME_UNREADABLE_IGNORED);

        memset(&ctx, 0, sizeof(ctx));
        PadUsbWakeDecision d_already = opd2404_usb_wake_evaluate(
            true, false, false, mock_read, mock_delay, &ctx);
        assert(!d_already.should_wake && d_already.outcome == PAD_USB_WAKE_OUTCOME_UNREADABLE_IGNORED);
    }

    assert(strcmp(opd2404_usb_wake_outcome_name(PAD_USB_WAKE_OUTCOME_PLUG_GLITCH_REJECTED),
                  "plug_glitch_rejected") == 0);
    return 0;
}
"""


WATCHDOG_HELPER_HARNESS = r"""
#include <cassert>
#include <cstdint>
#include "PadUsbWakePolicy.h"

static uint32_t fakeUsbinCh[1], fakeTypecCh[1];
static volatile uint32_t *usbinReadCh = nullptr;
static volatile uint32_t *typecReadCh = nullptr;
static bool usbinOk = false, typecOk = false;
static uint32_t usbinRegVal = 0, typecRegVal = 0;

static bool rtcIo(volatile uint32_t *ch, unsigned reg, uint32_t *val, unsigned n)
{
    assert(n == 1u && val != nullptr);
    if (ch == usbinReadCh) {
        assert(reg == OPD2404_SCHG_USBIN_INT_RT_STS_REG);
        if (!usbinOk) return false;
        *val = usbinRegVal;
        return true;
    }
    if (ch == typecReadCh) {
        assert(reg == OPD2404_TYPEC_MISC_STATUS_REG);
        if (!typecOk) return false;
        *val = typecRegVal;
        return true;
    }
    return false;
}

@WATCHDOG_FUNCS@

int main()
{
    uint32_t mask = 0xdeadbeefu;
    int online = -1;

    /* Neither channel mapped -> false */
    assert(!opd2404_sleep_usbin_status_raw(&mask));
    assert(!opd2404_sleep_usbin_online_raw(&online));
    assert(!opd2404_sleep_usbin_status_raw(nullptr));
    assert(!opd2404_sleep_usbin_online_raw(nullptr));

    /* Both mapped, both fail -> false */
    usbinReadCh = fakeUsbinCh;
    typecReadCh = fakeTypecCh;
    usbinOk = false;
    typecOk = false;
    assert(!opd2404_sleep_usbin_status_raw(&mask));
    assert(!opd2404_sleep_usbin_online_raw(&online));

    /* Both readable, neither bit set -> NONE / online=0 */
    usbinOk = true;
    typecOk = true;
    usbinRegVal = 0xefu;
    typecRegVal = 0xdfu;
    assert(opd2404_sleep_usbin_status_raw(&mask));
    assert(opd2404_usb_wake_classify_raw(mask) == PAD_USB_WAKE_SIGNAL_NONE);
    assert(opd2404_sleep_usbin_online_raw(&online) && online == 0);

    /* USBIN plugin only -> USBIN_ONLY / online=1 */
    usbinRegVal = 0x10u;
    typecRegVal = 0x00u;
    assert(opd2404_sleep_usbin_status_raw(&mask));
    assert(opd2404_usb_wake_classify_raw(mask) == PAD_USB_WAKE_SIGNAL_USBIN_ONLY);
    assert(opd2404_sleep_usbin_online_raw(&online) && online == 1);

    /* Type-C VBUS only -> TYPEC_VBUS_ONLY / online=1 (compatible ABI preserved) */
    usbinRegVal = 0x00u;
    typecRegVal = 0x20u;
    assert(opd2404_sleep_usbin_status_raw(&mask));
    assert(opd2404_usb_wake_classify_raw(mask) == PAD_USB_WAKE_SIGNAL_TYPEC_VBUS_ONLY);
    assert(opd2404_sleep_usbin_online_raw(&online) && online == 1);

    /* Both bits asserted -> BOTH / online=1 */
    usbinRegVal = 0x10u;
    typecRegVal = 0x20u;
    assert(opd2404_sleep_usbin_status_raw(&mask));
    assert(opd2404_usb_wake_classify_raw(mask) == PAD_USB_WAKE_SIGNAL_BOTH);
    assert(opd2404_sleep_usbin_online_raw(&online) && online == 1);

    /* USBIN channel read fails while Type-C succeeds -> still readable */
    usbinOk = false;
    typecOk = true;
    typecRegVal = 0x20u;
    assert(opd2404_sleep_usbin_status_raw(&mask));
    assert((mask & OPD2404_USB_WAKE_RAW_USBIN_VALID) == 0u);
    assert((mask & OPD2404_USB_WAKE_RAW_TYPEC_VALID) != 0u);
    assert(opd2404_usb_wake_classify_raw(mask) == PAD_USB_WAKE_SIGNAL_TYPEC_VBUS_ONLY);
    assert(opd2404_sleep_usbin_online_raw(&online) && online == 1);
    return 0;
}
"""


SLEEP_INTEGRATION_MOCK = r"""
#include <cassert>
#include <cstdint>
#include "PadUsbWakePolicy.h"

@BOARD@

static uintptr_t gTlmm = 1;
static uint32_t pins[kGpioCount][4];
static bool initChargerOnline = false;
static bool usbEnumerated = false;
static bool rtcFiredFlag = false;
static bool rtcArmOk = true;
static unsigned delayCount = 0;
static uint32_t totalDelayUs = 0;

struct RawStep {
    bool ok;
    uint32_t mask;
};
static RawStep rawSteps[16];
static unsigned rawStepCount = 0;
static unsigned rawStepIdx = 0;

static void setRawSeq(std::initializer_list<RawStep> list)
{
    rawStepCount = 0;
    rawStepIdx = 0;
    delayCount = 0;
    totalDelayUs = 0;
    for (const auto &s : list) {
        assert(rawStepCount < 16u);
        rawSteps[rawStepCount++] = s;
    }
}

static void IODelay(unsigned us) { ++delayCount; totalDelayUs += us; }
static bool opd2404_wdt_sleep_ready() { return true; }
static constexpr uint32_t kIpccIntid = 32U + 229U;
static int opd2404_sleep_ready = 0;
static bool gPrepared = false, gParked = false, gRtcArmed = false, gClientsReady = false, gRtcAvailable = false;
static uint32_t gAlarmTicks = 0, gAborted = 0, gDiskFailures = 0;
static void drainDoorbells() {}
static volatile uint32_t *tlmmReg(uint32_t pin, uint32_t offset) { return &pins[pin][offset / 4]; }
static uint32_t readHallRaw() { return *tlmmReg(kHallGpio, kRegIo) & 1u; }
static bool readChargerOnline() { return initChargerOnline; }
static bool opd2404_power_button_irq_clear() { return false; }
static int opd2404_power_button_pressed_raw() { return 0; }
static void opd2404_power_button_swallow() {}
static bool opd2404_usb_device_enumerated() { return usbEnumerated; }
static bool opd2404_sleep_usbin_status_raw(uint32_t *outMask)
{
    if (rawStepIdx >= rawStepCount) return false;
    const RawStep s = rawSteps[rawStepIdx++];
    if (!s.ok) return false;
    *outMask = s.mask;
    return true;
}
static bool opd2404_sleep_usbin_online_raw(int *) { assert(false); return false; }
static bool opd2404_gop_asleep() { return true; }
static bool opd2404_gpu_sleep_ready() { return true; }
static bool opd2404_ufs_sleep_park() { return true; }
static bool opd2404_ufs_sleep_unpark() { return true; }
static bool opd2404_ufs_sleep_ready() { return true; }
static bool opd2404_sleep_rtc_arm() { rtcFiredFlag = false; return rtcArmOk; }
static bool opd2404_sleep_rtc_fired() { return rtcFiredFlag; }
static void opd2404_sleep_rtc_disarm() {}
static void opd2404_bcast_sleep_disarm() {}
static void opd2404_wdt_sleep_prepare() {}
static void opd2404_wdt_sleep_tick() {}
static void opd2404_wdt_restore_guard() {}
static void opd2404_wdt_sleep_resume() {}
static bool opd2404_ufs_unpark() { return true; }
static int opd2404_rpmh_program_sleep_wake(bool) { return 1; }

@FUNCTIONS@

int main()
{
    const uint32_t kNone = opd2404_usb_wake_pack_raw(true, 0x00u, true, 0x00u);
    const uint32_t kTypecOnly = opd2404_usb_wake_pack_raw(true, 0x00u, true, 0x20u);
    const uint32_t kBoth = opd2404_usb_wake_pack_raw(true, 0x10u, true, 0x20u);

    gButtonIrqRc = 0;
    initChargerOnline = false;
    usbEnumerated = false;
    gClientsReady = true;
    gRtcAvailable = true;
    opd2404_sleep_ready = 1;

    sleepPrepare();
    assert(gChargerOnlineAtSleep == 0u);
    assert(gSpuriousUsb == 0u && gSpuriousUsbGlitch == 0u);

    /* A. Empty-port DRP quiet wake on INTID 513 -> suppressed + gSpuriousUsb++ */
    setRawSeq({{true, kNone}});
    assert(sleepShouldWake(kSpmiPeriphIntid) == 0);
    assert(gSpuriousUsb == 1u && gSpuriousUsbGlitch == 0u && delayCount == 0u);

    /* B. Routine 10s RTC maintenance tick on battery -> NOT counted as spurious USB */
    rtcFiredFlag = true;
    setRawSeq({{true, kNone}});
    assert(sleepShouldWake(kSpmiPeriphIntid) == 0);
    assert(gAlarmTicks == 1u && gSpuriousUsb == 1u && gSpuriousUsbGlitch == 0u);

    /* C. Transient 1ms Type-C VBUS glitch [1, 1, 0] -> rejected (old code falsely woke!),
     *    increments BOTH gSpuriousUsb and gSpuriousUsbGlitch, keeps baseline offline. */
    setRawSeq({{true, kTypecOnly}, {true, kTypecOnly}, {true, kNone}});
    assert(sleepShouldWake(kSpmiPeriphIntid) == 0);
    assert(gWakeSource == kWakeNone && gChargerOnlineAtSleep == 0u);
    assert(gSpuriousUsb == 2u && gSpuriousUsbGlitch == 1u);
    assert(delayCount == 2u && totalDelayUs == 2u * OPD2404_USB_WAKE_SAMPLE_DELAY_US);

    /* D. Sustained real charger plug-in [1, 1, 1] -> wakes with kWakeCharger */
    setRawSeq({{true, kBoth}, {true, kBoth}, {true, kBoth}});
    assert(sleepShouldWake(kSpmiPeriphIntid) == 1);
    assert(gWakeSource == kWakeCharger && gChargerOnlineAtSleep == 1u);
    assert(gSpuriousUsb == 2u && gSpuriousUsbGlitch == 1u);
    assert(delayCount == 2u);
    sleepRestore();
    assert(gChargerWakes == 1u);

    /* E. Enter sleep on charger, unplug during SPMI bus failure -> fails closed */
    initChargerOnline = true;
    sleepPrepare();
    assert(gChargerOnlineAtSleep == 1u);
    setRawSeq({{true, kNone}, {false, 0u}, {false, 0u}, {false, 0u}});
    assert(sleepShouldWake(kSpmiPeriphIntid) == 0);
    assert(gChargerOnlineAtSleep == 1u && gSpuriousUsb == 2u);

    /* F. Real unplug [0, 0, 0] -> updates baseline to 0 without waking or bumping gSpuriousUsb */
    setRawSeq({{true, kNone}, {true, kNone}, {true, kNone}});
    assert(sleepShouldWake(kSpmiPeriphIntid) == 0);
    assert(gChargerOnlineAtSleep == 0u && gSpuriousUsb == 2u);

    /* G. Subsequent replug [1, FAIL, 1, 1] -> tolerates 1 SPMI error and wakes */
    setRawSeq({{true, kBoth}, {false, 0u}, {true, kBoth}, {true, kBoth}});
    assert(sleepShouldWake(kSpmiPeriphIntid) == 1);
    assert(gWakeSource == kWakeCharger && gChargerOnlineAtSleep == 1u);
    sleepRestore();
    assert(gChargerWakes == 2u);

    /* H. Enumerated USB device active on battery -> quiet wake NOT counted as empty-port DRP */
    initChargerOnline = false;
    usbEnumerated = true;
    sleepPrepare();
    setRawSeq({{true, kNone}});
    assert(sleepShouldWake(kSpmiPeriphIntid) == 0);
    assert(gSpuriousUsb == 2u);
    return 0;
}
"""


class UsbWakePolicyTests(unittest.TestCase):
    def test_header_hygiene_and_provenance(self):
        raw = HEADER.read_bytes()
        self.assertNotIn(b"\r\n", raw, "PadUsbWakePolicy.h must use LF line endings")
        text = raw.decode("utf-8")
        self.assertTrue(text.startswith("/* SPDX-License-Identifier: BSD-2-Clause-Patent */"))
        for provenance_token in (
            "qcom_pmic_typec_port.h",
            "smb5-reg.h",
            "tDRPTransition",
            "USBIN_PLUGIN_RT_STS",
            "VBUS_DETECTED",
            "OPD2404_USB_WAKE_CONFIRM_SAMPLES",
            "OPD2404_USB_WAKE_SAMPLE_DELAY_US",
        ):
            self.assertIn(provenance_token, text)

    @unittest.skipUnless(shutil.which("gcc") and shutil.which("g++"), "gcc and g++ required")
    def test_freestanding_c11_and_cpp17_compilation(self):
        snippet = '#include "package/PadUsbWakePolicy.h"\n'
        subprocess.run(
            ["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-ffreestanding", "-fsyntax-only", "-x", "c", "-"],
            cwd=ROOT,
            input=snippet,
            text=True,
            check=True,
        )
        subprocess.run(
            ["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-ffreestanding", "-fsyntax-only", "-x", "c++", "-"],
            cwd=ROOT,
            input=snippet,
            text=True,
            check=True,
        )

    @unittest.skipUnless(shutil.which(CC) and shutil.which(CXX), "C11 and C++17 compilers required")
    def test_policy_state_machine_c11_and_cpp17(self):
        for compiler, std, ext in ((CC, "c11", ".c"), (CXX, "c++17", ".cpp")):
            with self.subTest(compiler=compiler, std=std), tempfile.TemporaryDirectory() as td:
                src = Path(td) / ("policy" + ext)
                exe = Path(td) / "policy_test"
                src.write_text(POLICY_C_HARNESS, encoding="utf-8", newline="\n")
                subprocess.run(
                    [compiler, f"-std={std}", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "package"), str(src), "-o", str(exe)],
                    check=True,
                )
                subprocess.run([str(exe)], check=True, timeout=10)

    @unittest.skipUnless(shutil.which(CXX), "C++17 compiler required")
    def test_watchdog_raw_status_and_abi_compat(self):
        start = WATCHDOG_SRC.index('extern "C" bool opd2404_sleep_usbin_status_raw(')
        end = WATCHDOG_SRC.index('extern "C" void opd2404_sleep_rtc_disarm()', start)
        funcs = WATCHDOG_SRC[start:end]
        code = WATCHDOG_HELPER_HARNESS.replace("@WATCHDOG_FUNCS@", funcs)
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "watchdog_usb.cpp"
            exe = Path(td) / "watchdog_usb"
            src.write_text(code, encoding="utf-8", newline="\n")
            subprocess.run(
                [CXX, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "package"), str(src), "-o", str(exe)],
                check=True,
            )
            subprocess.run([str(exe)], check=True, timeout=10)

    @unittest.skipUnless(shutil.which(CXX), "C++17 compiler required")
    def test_pad_sleep_integration_and_report_compat(self):
        def section(first, last):
            a = SLEEP_SRC.index(first)
            return SLEEP_SRC[a:SLEEP_SRC.index(last, a)]

        # Verify legacy broken loop is gone and PadUsbWakePolicy.h is wired in.
        self.assertIn('#include "PadUsbWakePolicy.h"', SLEEP_SRC)
        self.assertNotIn("for (unsigned i = 0; i < 3 && !sampled; ++i)", SLEEP_SRC)
        self.assertIn("opd2404_usb_wake_evaluate(", SLEEP_SRC)
        self.assertIn("spur_usb=%u", SLEEP_SRC)
        self.assertIn("usb_glitch=%u", SLEEP_SRC)

        board = section("constexpr uint32_t kGpioCount", "constexpr IOOptionBits kWakeEventSource")
        board += section("enum PadWakeSource", "OSSharedPtr<IOMemoryMap> gTlmmMap")
        board += section("uint32_t gSavedIntrCfg", "volatile uint32_t gStartOnce")
        board += section("volatile uint32_t gHallRawAtSleep", "uint32_t gPdcVer")
        board += section("inline bool pinUsable", "inline volatile uint32_t *tlmmReg")
        functions = section("void sleepPrepare()", "const armcpu_sleep_board gBoard")
        code = SLEEP_INTEGRATION_MOCK.replace("@BOARD@", board).replace("@FUNCTIONS@", functions)
        code = re.sub(r"__asm__ volatile\([^;]*\);", ";", code)
        code = "#include <initializer_list>\n" + code

        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "sleep_usb_wake.cpp"
            exe = Path(td) / "sleep_usb_wake"
            src.write_text(code, encoding="utf-8", newline="\n")
            subprocess.run(
                [CXX, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-address", "-I", str(ROOT / "package"), str(src), "-o", str(exe)],
                check=True,
            )
            subprocess.run([str(exe)], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
