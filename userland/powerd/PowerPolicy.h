/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * 一加平板 Pro（OPD2404 / OPD2403）低电量模式硬件降频与极低电量自动休眠保护纯 C 策略引擎。
 * 无框架依赖，供 pad-powerd.m 包含及主机侧 C11/C++17 单元测试直接编译验证。
 */
#ifndef OPD2404_POWER_POLICY_H
#define OPD2404_POWER_POLICY_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define OPD2404_PWR_WARN_PCT            10
#define OPD2404_PWR_CRITICAL_PCT        3
#define OPD2404_PWR_CONFIRM_SAMPLES     3u
#define OPD2404_PWR_MIN_SAMPLE_GAP_MS   10000ULL
#define OPD2404_PWR_WEAK_CHARGE_MS      30000ULL
#define OPD2404_PWR_WAKE_GRACE_MS       90000ULL
#define OPD2404_PWR_SLEEP_COOLDOWN_MS   120000ULL
#define OPD2404_PWR_SLEEP_RETRY_MS      15000ULL
#define OPD2404_PWR_SLEEP_MAX_RETRIES   3u

#define OPD2404_LPM_GPU_MAX_LEVEL       3
#define OPD2404_LPM_CPU_SWEETSPOT_MHZ   1800
#define OPD2404_LPM_CPU_MIN_CAP_MHZ     800
#define OPD2404_LPM_CPU_MAX_CAP_MHZ     3300

#define OPD2404_THERMAL_NOTIFY_NAME     "com.apple.system.thermalpressurelevel"
#define OPD2404_THERMAL_PRESSURE_UNKNOWN UINT64_MAX

enum PadThermalPressureLevel {
    PAD_THERMAL_PRESSURE_NOMINAL  = 0,
    PAD_THERMAL_PRESSURE_MODERATE = 1,
    PAD_THERMAL_PRESSURE_HEAVY    = 2,
    PAD_THERMAL_PRESSURE_TRAPPING = 3,
    PAD_THERMAL_PRESSURE_SLEEPING = 4,
};

enum PadPowerAction {
    PAD_PWR_ACTION_NONE  = 0,
    PAD_PWR_ACTION_WARN  = 1,
    PAD_PWR_ACTION_SLEEP = 2,
};

typedef struct {
    int percent;          /* 0..100, <0 表示样本无效 */
    bool battery_present;
    bool external_power;
    bool is_charging;
    int current_ma;       /* >0 充电, <0 放电, 0 未知 */
    uint64_t now_ms;      /* 单调时钟毫秒 */
} PadPowerSample;

typedef struct {
    bool initialized;
    bool warn_emitted;
    bool weak_drain_active;
    uint64_t weak_drain_since_ms;
    uint64_t last_wake_ms;
    uint64_t last_sleep_req_ms;
    bool has_sleep_req;
    bool sleep_pending_commit;
    uint8_t sleep_fail_streak;
    unsigned critical_streak;
    bool has_last_crit_sample;
    uint64_t last_crit_sample_ms;
} PadPowerGuard;

typedef struct {
    bool active;
    bool gpu_overridden;
    int saved_gpu_max_level;
    int applied_gpu_max_level;
} PadLpmState;

typedef struct {
    bool target_active;
    bool defer_commit;
    bool write_gpu;
    int gpu_max_level;
    bool next_gpu_overridden;
    int next_saved_gpu_max_level;
    int next_applied_gpu_max_level;
} PadLpmPlan;

static inline void opd2404_power_guard_init(PadPowerGuard *g, uint64_t now_ms) {
    memset(g, 0, sizeof(*g));
    g->initialized = true;
    g->last_wake_ms = now_ms;
}

static inline void opd2404_power_guard_on_wake(PadPowerGuard *g, uint64_t now_ms) {
    if (!g) return;
    g->last_wake_ms = now_ms;
    g->critical_streak = 0;
    g->has_last_crit_sample = false;
    g->weak_drain_active = false;
    g->weak_drain_since_ms = 0;
    g->sleep_pending_commit = false;
    g->sleep_fail_streak = 0;
}

/* 回执系统休眠执行结果：成功进入 120s 冷却，失败采用受限短退避重试而非误入 120s 冷却 */
static inline void opd2404_power_on_sleep_result(PadPowerGuard *g, uint64_t now_ms, bool succeeded) {
    if (!g) return;
    g->sleep_pending_commit = false;
    g->has_sleep_req = true;
    g->last_sleep_req_ms = now_ms;
    if (succeeded) {
        g->sleep_fail_streak = 0;
        g->critical_streak = 0;
        g->has_last_crit_sample = false;
    } else {
        if (g->sleep_fail_streak < OPD2404_PWR_SLEEP_MAX_RETRIES) {
            g->sleep_fail_streak++;
        }
        g->critical_streak = OPD2404_PWR_CONFIRM_SAMPLES;
        g->has_last_crit_sample = true;
        g->last_crit_sample_ms = now_ms;
    }
}

/* 判定当前是否处于不可维持负载的净放电状态 */
static inline bool opd2404_power_is_draining(PadPowerGuard *g, const PadPowerSample *s) {
    if (!s->external_power) {
        g->weak_drain_active = false;
        return !s->is_charging;
    }
    /* 外接电源但电池仍净放电（电流 < -50 mA）：需连续持续满 30 秒才认定弱充无法支撑负载 */
    if (!s->is_charging && s->current_ma < -50) {
        if (!g->weak_drain_active) {
            g->weak_drain_active = true;
            g->weak_drain_since_ms = s->now_ms;
            return false;
        }
        return (s->now_ms >= g->weak_drain_since_ms) &&
               (s->now_ms - g->weak_drain_since_ms >= OPD2404_PWR_WEAK_CHARGE_MS);
    }
    g->weak_drain_active = false;
    return false;
}

static inline enum PadPowerAction opd2404_power_step(PadPowerGuard *g, const PadPowerSample *s) {
    if (!g || !s || !s->battery_present || s->percent < 0 || s->percent > 100) {
        if (g) {
            g->critical_streak = 0;
            g->has_last_crit_sample = false;
            g->weak_drain_active = false;
        }
        return PAD_PWR_ACTION_NONE;
    }
    if (!g->initialized) {
        opd2404_power_guard_init(g, s->now_ms);
    }

    bool draining = opd2404_power_is_draining(g, s);
    if (!draining) {
        g->critical_streak = 0;
        g->has_last_crit_sample = false;
        g->sleep_pending_commit = false;
        g->sleep_fail_streak = 0;
        if (s->percent > OPD2404_PWR_WARN_PCT) {
            g->warn_emitted = false;
        }
        return PAD_PWR_ACTION_NONE;
    }

    if (s->percent <= OPD2404_PWR_CRITICAL_PCT) {
        /* 限制最小确认采样间隔，防止短时多次电源通知在 1 秒内连打 3 次绕过防抖 */
        bool allow_count = !g->has_last_crit_sample ||
                           (s->now_ms >= g->last_crit_sample_ms &&
                            s->now_ms - g->last_crit_sample_ms >= OPD2404_PWR_MIN_SAMPLE_GAP_MS);
        if (allow_count) {
            g->has_last_crit_sample = true;
            g->last_crit_sample_ms = s->now_ms;
            if (g->critical_streak < OPD2404_PWR_CONFIRM_SAMPLES) {
                g->critical_streak++;
            }
        }
        bool in_wake_grace = (s->now_ms >= g->last_wake_ms) &&
                             (s->now_ms - g->last_wake_ms < OPD2404_PWR_WAKE_GRACE_MS);
        uint64_t cooldown_ms = (g->sleep_fail_streak > 0 && g->sleep_fail_streak < OPD2404_PWR_SLEEP_MAX_RETRIES)
                                   ? OPD2404_PWR_SLEEP_RETRY_MS
                                   : OPD2404_PWR_SLEEP_COOLDOWN_MS;
        bool in_cooldown = g->has_sleep_req && (s->now_ms >= g->last_sleep_req_ms) &&
                           (s->now_ms - g->last_sleep_req_ms < cooldown_ms);
        if (g->critical_streak >= OPD2404_PWR_CONFIRM_SAMPLES && !in_wake_grace && !in_cooldown) {
            g->last_sleep_req_ms = s->now_ms;
            g->has_sleep_req = true;
            g->sleep_pending_commit = true;
            g->critical_streak = 0;
            g->has_last_crit_sample = false;
            return PAD_PWR_ACTION_SLEEP;
        }
        return PAD_PWR_ACTION_NONE;
    }

    g->critical_streak = 0;
    g->has_last_crit_sample = false;
    if (s->percent <= OPD2404_PWR_WARN_PCT) {
        if (!g->warn_emitted) {
            g->warn_emitted = true;
            return PAD_PWR_ACTION_WARN;
        }
    } else {
        g->warn_emitted = false;
    }
    return PAD_PWR_ACTION_NONE;
}

static inline void opd2404_lpm_init(PadLpmState *st) {
    memset(st, 0, sizeof(*st));
}

/*
 * 纯计算低电量模式 GPU 限频计划（绝不提前修改内部状态，仅在 sysctl 写入成功后调用 opd2404_lpm_commit）。
 * 注意：当前内核 hw.opd2404_panel_hz 写入非 0 值会关闭自适应刷新率且无法只读还原自动标志，
 * 因此用户态仅无损联动确定可还原的 hw.opd2404_gpu_max_level。
 */
static inline PadLpmPlan opd2404_lpm_plan(const PadLpmState *st, bool enable,
                                          bool have_gpu, int cur_gpu_max) {
    PadLpmPlan plan;
    memset(&plan, 0, sizeof(plan));
    if (!st) return plan;
    plan.target_active = enable;

    if (enable) {
        if (st->active) {
            plan.next_gpu_overridden = st->gpu_overridden;
            plan.next_saved_gpu_max_level = st->saved_gpu_max_level;
            plan.next_applied_gpu_max_level = st->applied_gpu_max_level;
            return plan;
        }
        if (!have_gpu) {
            /* 读取 GPU 上限失败时暂缓提交，等待后续通知或重试时再完整探测并限频 */
            plan.defer_commit = true;
            return plan;
        }
        if (cur_gpu_max == 0 || cur_gpu_max > OPD2404_LPM_GPU_MAX_LEVEL) {
            plan.write_gpu = true;
            plan.gpu_max_level = OPD2404_LPM_GPU_MAX_LEVEL;
            plan.next_gpu_overridden = true;
            plan.next_saved_gpu_max_level = cur_gpu_max;
            plan.next_applied_gpu_max_level = OPD2404_LPM_GPU_MAX_LEVEL;
        }
        return plan;
    }

    if (!st->active) return plan;
    if (st->gpu_overridden && !have_gpu) {
        /* 退出低电量模式时若临时读取失败，保留原始覆盖状态避免丢失还原机会 */
        plan.defer_commit = true;
        return plan;
    }
    /* 仅当当前值仍等于 LPM 施加值时才还原，防止覆盖用户在 LPM 期间手动调整的档位 */
    if (st->gpu_overridden && have_gpu && cur_gpu_max == st->applied_gpu_max_level) {
        plan.write_gpu = true;
        plan.gpu_max_level = st->saved_gpu_max_level;
    }
    return plan;
}

static inline void opd2404_lpm_commit(PadLpmState *st, const PadLpmPlan *plan, bool write_ok) {
    if (!st || !plan) return;
    if (plan->defer_commit || (plan->write_gpu && !write_ok)) {
        /* sysctl 读取或写入失败时不提交状态，保留原始保存值以便下次通知或退出时安全重试 */
        return;
    }
    st->active = plan->target_active;
    st->gpu_overridden = plan->next_gpu_overridden;
    st->saved_gpu_max_level = plan->next_saved_gpu_max_level;
    st->applied_gpu_max_level = plan->next_applied_gpu_max_level;
}

static inline bool opd2404_lpm_needs_retry(const PadLpmState *st, bool desired_active) {
    return st && (st->active != desired_active);
}

/* 计算低电量模式大核/超大核甜点频率上限（MHz）；关闭 LPM 返回 0（不限制）。 */
static inline int opd2404_lpm_cpu_cap_mhz(bool lpm_enabled, int configured_mhz) {
    if (!lpm_enabled) return 0;
    int cap = (configured_mhz > 0) ? configured_mhz : OPD2404_LPM_CPU_SWEETSPOT_MHZ;
    if (cap < OPD2404_LPM_CPU_MIN_CAP_MHZ) cap = OPD2404_LPM_CPU_MIN_CAP_MHZ;
    if (cap > OPD2404_LPM_CPU_MAX_CAP_MHZ) cap = OPD2404_LPM_CPU_MAX_CAP_MHZ;
    return cap;
}

/* 保留用户显式设置 0（关闭限频）语义的扩展版本 */
static inline int opd2404_lpm_cpu_cap_mhz_ex(bool lpm_enabled, bool have_cfg, int configured_mhz) {
    if (!lpm_enabled) return 0;
    if (have_cfg && configured_mhz == 0) return 0;
    return opd2404_lpm_cpu_cap_mhz(lpm_enabled, configured_mhz);
}

/* 将内核 mTPL 温控压力等级（0..4）映射为 macOS OSThermalPressureLevel。 */
static inline uint64_t opd2404_thermal_pressure_from_level(int raw_level) {
    if (raw_level < 0) return OPD2404_THERMAL_PRESSURE_UNKNOWN;
    if (raw_level == 0) return PAD_THERMAL_PRESSURE_NOMINAL;
    if (raw_level == 1) return PAD_THERMAL_PRESSURE_MODERATE;
    if (raw_level == 2) return PAD_THERMAL_PRESSURE_HEAVY;
    if (raw_level == 3) return PAD_THERMAL_PRESSURE_TRAPPING;
    return PAD_THERMAL_PRESSURE_SLEEPING;
}

static inline bool opd2404_thermal_pressure_should_post(uint64_t last, uint64_t next) {
    return next != OPD2404_THERMAL_PRESSURE_UNKNOWN && next != last;
}

/* ============================================================================
 * 息屏自动深睡编排与防误睡守卫（对标 OPPO Pad Mini opd-sleepd）
 * 默认息屏 10 秒后，在无防休眠断言、无外接显示、无活跃 USB 主机设备且无在线更新时
 * 触发平台深睡；任何活跃任务变化均重置计时，连续失败 3 次锁定直至下次亮屏复位。
 * ============================================================================ */

#define OPD2404_AUTO_SLEEP_NOTIFY_NAME      "org.opd2404.powerd.autoSleep"
#define OPD2404_AUTO_SLEEP_PREFS_DOMAIN     "org.opd2404.powerd"
#define OPD2404_AUTO_SLEEP_PREFS_KEY        "AutoSleepDelaySec"
#ifndef OPD2404_AUTO_SLEEP_DEFAULT_SEC
#define OPD2404_AUTO_SLEEP_DEFAULT_SEC      0
#endif
#ifndef OPD2404_POWERD_SOCKET_PATH
#define OPD2404_POWERD_SOCKET_PATH          "/private/var/run/opd2404-powerd.sock"
#endif
#define OPD2404_AUTO_SLEEP_STATE_VALID_BIT  (1ULL << 63)
#define OPD2404_AUTO_SLEEP_WAKE_GRACE_MS    30000ULL
#define OPD2404_AUTO_SLEEP_COOLDOWN_MS      60000ULL
#define OPD2404_AUTO_SLEEP_RETRY_MS         30000ULL
#define OPD2404_AUTO_SLEEP_MAX_FAILS        3u

#ifndef OPD2404_AUTO_SLEEP_IS_VALID_PRESET_DEFINED
#define OPD2404_AUTO_SLEEP_IS_VALID_PRESET_DEFINED
static inline bool opd2404_auto_sleep_is_valid_preset(int sec) {
    return sec == 0 || sec == 10 || sec == 30 || sec == 60;
}
#endif

static inline int opd2404_auto_sleep_normalize_sec(int sec) {
    if (sec <= 0) return 0;
    if (sec <= 20) return 10;
    if (sec <= 45) return 30;
    return 60;
}

static inline uint64_t opd2404_auto_sleep_pack_notify(int sec) {
    return OPD2404_AUTO_SLEEP_STATE_VALID_BIT | (uint64_t)(uint32_t)opd2404_auto_sleep_normalize_sec(sec);
}

static inline bool opd2404_auto_sleep_unpack_notify(uint64_t raw, int *out_sec) {
    if ((raw & OPD2404_AUTO_SLEEP_STATE_VALID_BIT) == 0ULL) return false;
    uint32_t val = (uint32_t)(raw & 0xFFFFFFFFULL);
    if (!opd2404_auto_sleep_is_valid_preset((int)val)) return false;
    if (out_sec) *out_sec = (int)val;
    return true;
}

static inline bool opd2404_is_ident_char(char ch) {
    return (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') ||
           (ch >= 'a' && ch <= 'z') || ch == '_';
}

static inline bool opd2404_find_exact_flag_one(const char *report, const char *token) {
    if (!report || !token || !token[0]) return false;
    size_t tlen = strlen(token);
    const char *p = report;
    while ((p = strstr(p, token)) != NULL) {
        bool leftOk = (p == report) || !opd2404_is_ident_char(p[-1]);
        char next = p[tlen];
        bool rightOk = (next < '0' || next > '9');
        if (leftOk && rightOk) {
            return true;
        }
        p += tlen;
    }
    return false;
}

/* 解析 hw.opd2404_dp_status：识别精确词边界 ext: conn=1、dpu: on=1 或握手态 hpd=1 */
static inline bool opd2404_dp_status_is_active(const char *report) {
    if (!report || !report[0]) return false;
    return opd2404_find_exact_flag_one(report, "ext: conn=1") ||
           opd2404_find_exact_flag_one(report, "dpu: on=1") ||
           opd2404_find_exact_flag_one(report, "hpd=1");
}

/* 解析 hw.opd2404_usb_status：优先定位 xhci: 段内的 devs=<N>，N > 0 视为挂载活跃 USB 主机设备 */
static inline bool opd2404_usb_status_has_host_devices(const char *report) {
    if (!report || !report[0]) return false;
    const char *scope = strstr(report, "xhci:");
    if (!scope) scope = report;
    const char *p = strstr(scope, "devs=");
    if (!p) return false;
    p += 5;
    if (*p < '0' || *p > '9') return false;
    uint64_t count = 0;
    while (*p >= '0' && *p <= '9') {
        if (count < 1000000ULL) {
            count = count * 10ULL + (uint64_t)(*p - '0');
        }
        ++p;
    }
    return count > 0ULL;
}

enum PadAutoSleepAction {
    PAD_AUTO_SLEEP_ACTION_NONE  = 0,
    PAD_AUTO_SLEEP_ACTION_SLEEP = 1,
};

typedef struct {
    bool enabled;
    uint32_t delay_sec;
    bool display_asleep;
    bool assertion_blocks;
    bool dp_active;
    bool usb_host_active;
    bool ota_active;
    uint64_t now_ms;
} PadAutoSleepSample;

#define OPD2404_AUTO_SLEEP_OTA_PROBE_DEFER_MS 30000ULL

enum PadBootdOtaProbeState {
    PAD_BOOTD_OTA_IDLE    = 0,
    PAD_BOOTD_OTA_RUNNING = 1,
    PAD_BOOTD_OTA_UNKNOWN = 2,
};

typedef struct {
    bool initialized;
    bool dark_tracking;
    uint64_t dark_since_ms;
    uint64_t last_wake_ms;
    bool has_sleep_req;
    uint64_t last_sleep_req_ms;
    bool sleep_pending_commit;
    uint8_t fail_streak;
    bool latched_until_bright;
    bool ota_unknown_active;
    uint64_t ota_unknown_since_ms;
} PadAutoSleepGuard;

static inline void opd2404_auto_sleep_init(PadAutoSleepGuard *g, uint64_t now_ms) {
    if (!g) return;
    memset(g, 0, sizeof(*g));
    g->initialized = true;
    g->last_wake_ms = now_ms;
}

static inline void opd2404_auto_sleep_on_wake(PadAutoSleepGuard *g, uint64_t now_ms) {
    if (!g) return;
    g->initialized = true;
    g->last_wake_ms = now_ms;
    g->dark_tracking = false;
    g->dark_since_ms = 0;
    g->sleep_pending_commit = false;
    g->fail_streak = 0;
    g->latched_until_bright = false;
    g->ota_unknown_active = false;
    g->ota_unknown_since_ms = 0;
}

static inline void opd2404_auto_sleep_on_result(PadAutoSleepGuard *g, uint64_t now_ms, bool succeeded) {
    if (!g) return;
    g->sleep_pending_commit = false;
    g->has_sleep_req = true;
    g->last_sleep_req_ms = now_ms;
    g->dark_tracking = false;
    g->dark_since_ms = 0;
    if (succeeded) {
        g->fail_streak = 0;
        g->latched_until_bright = false;
    } else {
        if (g->fail_streak < OPD2404_AUTO_SLEEP_MAX_FAILS) {
            g->fail_streak++;
        }
        if (g->fail_streak >= OPD2404_AUTO_SLEEP_MAX_FAILS) {
            g->latched_until_bright = true;
        }
    }
}

static inline enum PadAutoSleepAction opd2404_auto_sleep_step_ex(PadAutoSleepGuard *g,
                                                                 const PadAutoSleepSample *s,
                                                                 bool ota_probe_unknown) {
    if (!g || !s) return PAD_AUTO_SLEEP_ACTION_NONE;
    if (!g->initialized) {
        opd2404_auto_sleep_init(g, s->now_ms);
    }

    if (!s->enabled || s->delay_sec == 0u) {
        g->dark_tracking = false;
        g->dark_since_ms = 0;
        g->fail_streak = 0;
        g->latched_until_bright = false;
        g->ota_unknown_active = false;
        g->ota_unknown_since_ms = 0;
        return PAD_AUTO_SLEEP_ACTION_NONE;
    }

    if (!s->display_asleep) {
        g->dark_tracking = false;
        g->dark_since_ms = 0;
        g->fail_streak = 0;
        g->latched_until_bright = false;
        g->ota_unknown_active = false;
        g->ota_unknown_since_ms = 0;
        return PAD_AUTO_SLEEP_ACTION_NONE;
    }

    if (s->assertion_blocks || s->dp_active || s->usb_host_active || s->ota_active) {
        g->dark_tracking = false;
        g->dark_since_ms = 0;
        g->ota_unknown_active = false;
        g->ota_unknown_since_ms = 0;
        return PAD_AUTO_SLEEP_ACTION_NONE;
    }

    if (ota_probe_unknown) {
        /* 探测 boot-switch 超时或瞬态不可达时保守短暂推迟自动深睡，避免打断 Python 运行时准备或在线更新。 */
        if (!g->ota_unknown_active) {
            g->ota_unknown_active = true;
            g->ota_unknown_since_ms = s->now_ms;
        }
        if (s->now_ms >= g->ota_unknown_since_ms &&
            s->now_ms - g->ota_unknown_since_ms < OPD2404_AUTO_SLEEP_OTA_PROBE_DEFER_MS) {
            return PAD_AUTO_SLEEP_ACTION_NONE;
        }
    } else {
        g->ota_unknown_active = false;
        g->ota_unknown_since_ms = 0;
    }

    if (g->sleep_pending_commit || g->latched_until_bright) {
        return PAD_AUTO_SLEEP_ACTION_NONE;
    }

    if (s->now_ms >= g->last_wake_ms &&
        s->now_ms - g->last_wake_ms < OPD2404_AUTO_SLEEP_WAKE_GRACE_MS) {
        g->dark_tracking = false;
        g->dark_since_ms = 0;
        return PAD_AUTO_SLEEP_ACTION_NONE;
    }

    if (g->has_sleep_req) {
        uint64_t cooldown_ms = (g->fail_streak > 0u)
                                   ? OPD2404_AUTO_SLEEP_RETRY_MS
                                   : OPD2404_AUTO_SLEEP_COOLDOWN_MS;
        if (s->now_ms >= g->last_sleep_req_ms &&
            s->now_ms - g->last_sleep_req_ms < cooldown_ms) {
            g->dark_tracking = false;
            g->dark_since_ms = 0;
            return PAD_AUTO_SLEEP_ACTION_NONE;
        }
    }

    if (!g->dark_tracking) {
        g->dark_tracking = true;
        g->dark_since_ms = s->now_ms;
        return PAD_AUTO_SLEEP_ACTION_NONE;
    }

    if (s->now_ms >= g->dark_since_ms &&
        s->now_ms - g->dark_since_ms >= (uint64_t)s->delay_sec * 1000ULL) {
        g->sleep_pending_commit = true;
        g->has_sleep_req = true;
        g->last_sleep_req_ms = s->now_ms;
        g->dark_tracking = false;
        g->dark_since_ms = 0;
        return PAD_AUTO_SLEEP_ACTION_SLEEP;
    }

    return PAD_AUTO_SLEEP_ACTION_NONE;
}

static inline enum PadAutoSleepAction opd2404_auto_sleep_step(PadAutoSleepGuard *g, const PadAutoSleepSample *s) {
    return opd2404_auto_sleep_step_ex(g, s, false);
}

static inline bool opd2404_auto_sleep_needs_fast_poll(const PadAutoSleepGuard *g,
                                                      bool enabled, uint32_t delay_sec,
                                                      bool display_asleep) {
    return g && enabled && delay_sec > 0u && display_asleep && !g->latched_until_bright;
}

/* ============================================================================
 * 息屏阻睡电源断言归因、隐私脱敏与限频日志状态机（Issue #92 可观测性加固）
 * - 严格只读归因，绝不强杀用户合法电源断言（遵循 macOS 原生行为参照）。
 * - 息屏轮询周期最短 2 秒（快速定时器）/ 15 秒（主定时器）；相同阻睡断言每 5 分钟
 *   （300000 ms）最多重报一次，断言集合变化或全部释放时立即上报，防止整夜日志刷屏。
 * ============================================================================ */

#define OPD2404_SLEEP_BLOCKER_LOG_INTERVAL_MS 300000ULL
#define OPD2404_SLEEP_BLOCKER_SUMMARY_CAP     256u
#define OPD2404_SLEEP_BLOCKER_PROC_CAP        40u
#define OPD2404_SLEEP_BLOCKER_TYPE_CAP        40u
#define OPD2404_SLEEP_BLOCKER_NAME_CAP        64u
#define OPD2404_SLEEP_BLOCKER_COLLECT_CAP     16u
#define OPD2404_SLEEP_BLOCKER_MAX_SHOW        4u

/* macOS IOPM 阻止系统/显示休眠的断言类型单一事实源（供聚合与按进程归因共用）。 */
static inline bool opd2404_is_sleep_blocking_assertion_type(const char *assert_type) {
    if (!assert_type || !assert_type[0]) return false;
    return strcmp(assert_type, "PreventUserIdleSystemSleep") == 0 ||
           strcmp(assert_type, "PreventSystemSleep") == 0 ||
           strcmp(assert_type, "NoIdleSleepAssertion") == 0 ||
           strcmp(assert_type, "ExternalMedia") == 0 ||
           strcmp(assert_type, "PreventUserIdleDisplaySleep") == 0 ||
           strcmp(assert_type, "NoDisplaySleepAssertion") == 0;
}

static inline bool opd2404_ascii_is_digit(char c) {
    return c >= '0' && c <= '9';
}

static inline bool opd2404_ascii_is_hex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static inline bool opd2404_ascii_is_alpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static inline bool opd2404_ascii_is_alnum(char c) {
    return opd2404_ascii_is_alpha(c) || opd2404_ascii_is_digit(c);
}

static inline char opd2404_ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static inline bool opd2404_ascii_istarts_with(const char *s, const char *prefix, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        if (s[i] == '\0' || opd2404_ascii_lower(s[i]) != prefix[i]) return false;
    }
    return true;
}

static inline bool opd2404_match_uuid(const char *src, const char *p, size_t *out_len) {
    if (p > src && opd2404_ascii_is_alnum(p[-1])) return false;
    static const uint8_t kGroups[5] = {8u, 4u, 4u, 4u, 12u};
    size_t idx = 0;
    for (size_t g = 0; g < 5u; ++g) {
        if (g > 0u) {
            if (p[idx] != '-') return false;
            ++idx;
        }
        for (uint8_t k = 0; k < kGroups[g]; ++k) {
            if (!opd2404_ascii_is_hex(p[idx])) return false;
            ++idx;
        }
    }
    if (opd2404_ascii_is_alnum(p[idx])) return false;
    *out_len = idx;
    return true;
}

static inline bool opd2404_match_mac(const char *src, const char *p, size_t *out_len) {
    if (p > src && opd2404_ascii_is_alnum(p[-1])) return false;
    if (!opd2404_ascii_is_hex(p[0]) || !opd2404_ascii_is_hex(p[1])) return false;
    char sep = p[2];
    if (sep != ':' && sep != '-') return false;
    size_t idx = 0;
    for (size_t oct = 0; oct < 6u; ++oct) {
        if (oct > 0u) {
            if (p[idx] != sep) return false;
            ++idx;
        }
        if (!opd2404_ascii_is_hex(p[idx]) || !opd2404_ascii_is_hex(p[idx + 1u])) return false;
        idx += 2u;
    }
    if (opd2404_ascii_is_alnum(p[idx]) || (p[idx] == sep && opd2404_ascii_is_hex(p[idx + 1u]))) {
        return false;
    }
    *out_len = idx;
    return true;
}

static inline bool opd2404_match_ipv4(const char *src, const char *p, size_t *out_len) {
    if (p > src && (opd2404_ascii_is_alnum(p[-1]) || p[-1] == '.')) return false;
    size_t idx = 0;
    for (size_t oct = 0; oct < 4u; ++oct) {
        if (oct > 0u) {
            if (p[idx] != '.') return false;
            ++idx;
        }
        if (!opd2404_ascii_is_digit(p[idx])) return false;
        int val = 0;
        size_t digits = 0;
        while (opd2404_ascii_is_digit(p[idx]) && digits < 3u) {
            val = val * 10 + (p[idx] - '0');
            ++idx;
            ++digits;
        }
        if (opd2404_ascii_is_digit(p[idx]) || val > 255) return false;
    }
    if (opd2404_ascii_is_alnum(p[idx]) || p[idx] == '.') return false;
    *out_len = idx;
    return true;
}

static inline bool opd2404_match_ipv6(const char *src, const char *p, size_t *out_len) {
    if (p > src && opd2404_ascii_is_alnum(p[-1])) return false;
    if (p >= src + 2 && p[-1] == ':' && (opd2404_ascii_is_hex(p[-2]) || p[-2] == ':')) return false;
    if (!opd2404_ascii_is_hex(p[0]) && !(p[0] == ':' && p[1] == ':')) return false;
    size_t idx = 0;
    size_t colons = 0;
    size_t double_colons = 0;
    size_t hex_digits = 0;
    size_t cur_group = 0;
    bool prev_colon = false;
    while (opd2404_ascii_is_hex(p[idx]) || p[idx] == ':') {
        if (p[idx] == ':') {
            ++colons;
            if (prev_colon) {
                ++double_colons;
                if (idx >= 2u && p[idx - 2u] == ':') return false;
            }
            cur_group = 0;
            prev_colon = true;
        } else {
            ++hex_digits;
            ++cur_group;
            if (cur_group > 4u) return false;
            prev_colon = false;
        }
        ++idx;
    }
    if (double_colons > 1u || hex_digits == 0u) return false;
    bool valid = (double_colons == 1u) || (colons >= 3u && p[0] != ':' && !prev_colon);
    if (!valid) return false;
    if (p[idx] == '%' && opd2404_ascii_is_alnum(p[idx + 1u])) {
        ++idx;
        while (opd2404_ascii_is_alnum(p[idx]) || p[idx] == '_' || p[idx] == '-' || p[idx] == '.') {
            ++idx;
        }
    }
    if (opd2404_ascii_is_alnum(p[idx]) || p[idx] == ':') return false;
    *out_len = idx;
    return true;
}

static inline bool opd2404_match_user_path(const char *src, const char *p, size_t *out_len) {
    if (p > src && opd2404_ascii_is_alnum(p[-1])) return false;
    if (!opd2404_ascii_istarts_with(p, "/users/", 7u)) return false;
    size_t idx = 7u;
    while (p[idx] != '\0') {
        unsigned char uc = (unsigned char)p[idx];
        if (uc <= 0x20u || uc == 0x7Fu || p[idx] == '"' || p[idx] == '\'' ||
            p[idx] == ';' || p[idx] == ',' || p[idx] == ')' || p[idx] == ']' ||
            p[idx] == '}' || p[idx] == '<' || p[idx] == '>') {
            break;
        }
        ++idx;
    }
    if (idx <= 7u) return false;
    *out_len = idx;
    return true;
}

static inline bool opd2404_match_serial_kv(const char *src, const char *p, size_t *out_len) {
    if (p > src && (opd2404_ascii_is_alnum(p[-1]) || p[-1] == '_' || p[-1] == '/')) return false;
    size_t klen = 0;
    if (opd2404_ascii_istarts_with(p, "serialnumber", 12u)) klen = 12u;
    else if (opd2404_ascii_istarts_with(p, "serial", 6u)) klen = 6u;
    else if (opd2404_ascii_istarts_with(p, "s/n", 3u)) klen = 3u;
    else if (opd2404_ascii_istarts_with(p, "sn", 2u)) klen = 2u;
    else return false;
    if (p[klen] != '=' && p[klen] != ':') return false;
    size_t idx = klen + 1u;
    if (p[klen] == ':') {
        while (p[idx] == ' ') ++idx;
    }
    size_t vstart = idx;
    while (opd2404_ascii_is_alnum(p[idx]) || p[idx] == '_' || p[idx] == '-' || p[idx] == '.') {
        ++idx;
    }
    if (idx == vstart) return false;
    *out_len = idx;
    return true;
}

static inline bool opd2404_match_email(const char *src, const char *p, size_t *out_len) {
    if (p > src && (opd2404_ascii_is_alnum(p[-1]) || p[-1] == '.' || p[-1] == '_' ||
                    p[-1] == '-' || p[-1] == '+' || p[-1] == '%')) {
        return false;
    }
    size_t idx = 0;
    while (opd2404_ascii_is_alnum(p[idx]) || p[idx] == '.' || p[idx] == '_' ||
           p[idx] == '-' || p[idx] == '+' || p[idx] == '%') {
        ++idx;
    }
    if (idx == 0u || p[idx] != '@') return false;
    ++idx;
    size_t dom_start = idx;
    size_t last_dot = 0u;
    size_t label_len = 0u;
    while (opd2404_ascii_is_alnum(p[idx]) || p[idx] == '-' || p[idx] == '.') {
        if (p[idx] == '.') {
            if (label_len == 0u) return false;
            last_dot = idx;
            label_len = 0u;
        } else {
            ++label_len;
        }
        ++idx;
    }
    if (last_dot <= dom_start || label_len < 2u) return false;
    for (size_t k = last_dot + 1u; k < idx; ++k) {
        if (!opd2404_ascii_is_alpha(p[k])) return false;
    }
    if (opd2404_ascii_is_alnum(p[idx]) || p[idx] == '@' || p[idx] == '.') return false;
    *out_len = idx;
    return true;
}

static inline bool opd2404_append_bounded(char *dst, size_t cap, size_t *len, const char *tok) {
    size_t tlen = strlen(tok);
    if (*len + tlen >= cap) return false;
    memcpy(dst + *len, tok, tlen);
    *len += tlen;
    return true;
}

/* 对进程名/断言名执行严格脱敏与单行化：清除控制符、隔离分隔符并遮蔽路径/IP/MAC/UUID/邮箱/序列号。 */
static inline size_t opd2404_sleep_blocker_sanitize_text(const char *src, char *dst, size_t cap) {
    if (!dst || cap == 0u) return 0u;
    dst[0] = '\0';
    if (!src || cap == 1u) return 0u;

    size_t len = 0u;
    bool truncated = false;
    bool pending_space = false;
    const char *p = src;
    while (*p != '\0') {
        size_t mlen = 0u;
        const char *repl = NULL;
        if (opd2404_match_uuid(src, p, &mlen)) {
            repl = "<uuid>";
        } else if (opd2404_match_mac(src, p, &mlen)) {
            repl = "<mac>";
        } else if (opd2404_match_ipv6(src, p, &mlen)) {
            repl = "<ip>";
        } else if (opd2404_match_ipv4(src, p, &mlen)) {
            repl = "<ip>";
        } else if (opd2404_match_user_path(src, p, &mlen)) {
            repl = "/Users/<redacted>";
        } else if (opd2404_match_serial_kv(src, p, &mlen)) {
            repl = "serial=<redacted>";
        } else if (opd2404_match_email(src, p, &mlen)) {
            repl = "<email>";
        }

        if (repl) {
            if (pending_space && len > 0u) {
                if (len + 1u >= cap) {
                    truncated = true;
                    break;
                }
                dst[len++] = ' ';
                pending_space = false;
            }
            if (!opd2404_append_bounded(dst, cap, &len, repl)) {
                truncated = true;
                break;
            }
            p += mlen;
            continue;
        }

        unsigned char uc = (unsigned char)*p;
        ++p;
        if (uc <= 0x20u || uc == 0x7Fu) {
            if (len > 0u) pending_space = true;
            continue;
        }
        char ch = (char)uc;
        if (ch == '"') ch = '\'';
        else if (ch == ';') ch = ',';

        if (pending_space && len > 0u) {
            if (len + 1u >= cap) {
                truncated = true;
                break;
            }
            dst[len++] = ' ';
            pending_space = false;
        }
        if (len + 1u >= cap) {
            truncated = true;
            break;
        }
        dst[len++] = ch;
    }

    while (len > 0u && dst[len - 1u] == ' ') --len;
    if (truncated && cap >= 5u) {
        size_t keep = cap - 4u;
        if (len > keep) len = keep;
        while (len > 0u && dst[len - 1u] == ' ') --len;
        dst[len++] = '.';
        dst[len++] = '.';
        dst[len++] = '.';
    }
    dst[len] = '\0';
    return len;
}

typedef struct {
    int32_t pid;
    char proc[OPD2404_SLEEP_BLOCKER_PROC_CAP];
    char assert_type[OPD2404_SLEEP_BLOCKER_TYPE_CAP];
    char assert_name[OPD2404_SLEEP_BLOCKER_NAME_CAP];
} PadSleepBlockerItem;

typedef struct {
    PadSleepBlockerItem items[OPD2404_SLEEP_BLOCKER_COLLECT_CAP];
    uint32_t count;
    uint32_t overflow;
} PadSleepBlockerList;

static inline void opd2404_sleep_blocker_list_init(PadSleepBlockerList *list) {
    if (!list) return;
    memset(list, 0, sizeof(*list));
}

static inline int opd2404_sleep_blocker_item_cmp(const PadSleepBlockerItem *a,
                                                 const PadSleepBlockerItem *b) {
    int c = strcmp(a->proc, b->proc);
    if (c != 0) return c;
    if (a->pid < b->pid) return -1;
    if (a->pid > b->pid) return 1;
    c = strcmp(a->assert_type, b->assert_type);
    if (c != 0) return c;
    return strcmp(a->assert_name, b->assert_name);
}

/* 收集并按确定性顺序去重存储活跃阻睡断言，消除 CFDictionary 遍历乱序导致的伪变更。 */
static inline bool opd2404_sleep_blocker_list_add(PadSleepBlockerList *list,
                                                  int32_t pid,
                                                  const char *proc,
                                                  const char *assert_type,
                                                  const char *assert_name) {
    if (!list || !opd2404_is_sleep_blocking_assertion_type(assert_type)) return false;

    PadSleepBlockerItem item;
    memset(&item, 0, sizeof(item));
    item.pid = pid;
    if (opd2404_sleep_blocker_sanitize_text(proc, item.proc, sizeof(item.proc)) == 0u) {
        (void)snprintf(item.proc, sizeof(item.proc), "%s", "unknown");
    }
    (void)snprintf(item.assert_type, sizeof(item.assert_type), "%s", assert_type);
    if (opd2404_sleep_blocker_sanitize_text(assert_name, item.assert_name, sizeof(item.assert_name)) == 0u) {
        (void)snprintf(item.assert_name, sizeof(item.assert_name), "%s", "unnamed");
    }

    uint32_t insert_at = list->count;
    for (uint32_t i = 0u; i < list->count; ++i) {
        int cmp = opd2404_sleep_blocker_item_cmp(&item, &list->items[i]);
        if (cmp == 0) return true; /* 完全重复条目去重 */
        if (cmp < 0 && insert_at == list->count) {
            insert_at = i;
        }
    }
    if (list->count >= OPD2404_SLEEP_BLOCKER_COLLECT_CAP) {
        if (list->overflow < UINT32_MAX) list->overflow++;
        if (insert_at < OPD2404_SLEEP_BLOCKER_COLLECT_CAP) {
            for (uint32_t j = OPD2404_SLEEP_BLOCKER_COLLECT_CAP - 1u; j > insert_at; --j) {
                list->items[j] = list->items[j - 1u];
            }
            list->items[insert_at] = item;
            return true;
        }
        return false;
    }
    for (uint32_t j = list->count; j > insert_at; --j) {
        list->items[j] = list->items[j - 1u];
    }
    list->items[insert_at] = item;
    list->count++;
    return true;
}

static inline size_t opd2404_sleep_blocker_list_format(const PadSleepBlockerList *list,
                                                       char *out, size_t cap) {
    if (!out || cap == 0u) return 0u;
    out[0] = '\0';
    if (!list || list->count == 0u || cap == 1u) return 0u;

    size_t used = 0u;
    uint32_t shown = 0u;
    uint32_t limit = (list->count < OPD2404_SLEEP_BLOCKER_MAX_SHOW)
                         ? list->count : OPD2404_SLEEP_BLOCKER_MAX_SHOW;
    for (uint32_t i = 0u; i < limit; ++i) {
        const PadSleepBlockerItem *it = &list->items[i];
        char entry[192];
        int n = (it->pid > 0)
                    ? snprintf(entry, sizeof(entry), "%s[%d]:%s(\"%s\")",
                               it->proc, (int)it->pid, it->assert_type, it->assert_name)
                    : snprintf(entry, sizeof(entry), "%s:%s(\"%s\")",
                               it->proc, it->assert_type, it->assert_name);
        if (n <= 0) continue;
        size_t elen = ((size_t)n < sizeof(entry)) ? (size_t)n : (sizeof(entry) - 1u);
        size_t sep_len = (shown > 0u) ? 2u : 0u;
        if (used + sep_len + elen >= cap) {
            if (shown == 0u) {
                size_t avail = cap - 1u;
                if (avail >= 4u) {
                    size_t copy_len = (avail - 3u < elen) ? (avail - 3u) : elen;
                    memcpy(out, entry, copy_len);
                    out[copy_len] = '.';
                    out[copy_len + 1u] = '.';
                    out[copy_len + 2u] = '.';
                    out[copy_len + 3u] = '\0';
                    used = copy_len + 3u;
                } else {
                    size_t copy_len = (avail < elen) ? avail : elen;
                    memcpy(out, entry, copy_len);
                    out[copy_len] = '\0';
                    used = copy_len;
                }
                shown = 1u;
            }
            break;
        }
        if (sep_len > 0u) {
            out[used++] = ';';
            out[used++] = ' ';
        }
        memcpy(out + used, entry, elen);
        used += elen;
        out[used] = '\0';
        shown++;
    }

    uint32_t omitted = (list->count > shown ? list->count - shown : 0u) + list->overflow;
    if (omitted > 0u) {
        char suffix[32];
        int sn = snprintf(suffix, sizeof(suffix), " (+%u more)", (unsigned)omitted);
        if (sn > 0 && used + (size_t)sn < cap) {
            memcpy(out + used, suffix, (size_t)sn);
            used += (size_t)sn;
            out[used] = '\0';
        }
    }
    return used;
}

enum PadSleepBlockerLogAction {
    PAD_SLEEP_BLOCKER_LOG_NONE    = 0,
    PAD_SLEEP_BLOCKER_LOG_ACTIVE  = 1,
    PAD_SLEEP_BLOCKER_LOG_CLEARED = 2,
};

typedef struct {
    bool active;
    uint64_t blocked_since_ms;
    uint64_t last_log_ms;
    uint64_t last_blocked_ms;
    uint32_t suppressed_polls;
    uint32_t last_suppressed_polls;
    char last_summary[OPD2404_SLEEP_BLOCKER_SUMMARY_CAP];
} PadSleepBlockerLogState;

static inline void opd2404_sleep_blocker_log_init(PadSleepBlockerLogState *st) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
}

static inline void opd2404_sleep_blocker_log_reset(PadSleepBlockerLogState *st) {
    opd2404_sleep_blocker_log_init(st);
}

static inline void opd2404_sleep_blocker_copy_summary(const char *summary, char *dst, size_t cap) {
    if (!dst || cap == 0u) return;
    const char *src = (summary && summary[0]) ? summary : "unknown";
    size_t len = 0u;
    for (const char *p = src; *p != '\0' && len + 1u < cap; ++p) {
        unsigned char uc = (unsigned char)*p;
        dst[len++] = (uc < 0x20u || uc == 0x7Fu) ? ' ' : (char)uc;
    }
    while (len > 0u && dst[len - 1u] == ' ') --len;
    if (len == 0u && cap > 1u) {
        (void)snprintf(dst, cap, "%s", "unknown");
        return;
    }
    dst[len] = '\0';
}

static inline enum PadSleepBlockerLogAction opd2404_sleep_blocker_log_step(
    PadSleepBlockerLogState *st,
    bool display_asleep,
    bool blocked,
    const char *summary,
    uint64_t now_ms) {
    if (!st) return PAD_SLEEP_BLOCKER_LOG_NONE;

    if (!display_asleep) {
        opd2404_sleep_blocker_log_reset(st);
        return PAD_SLEEP_BLOCKER_LOG_NONE;
    }

    if (!blocked) {
        if (st->active) {
            uint64_t held_ms = (now_ms >= st->blocked_since_ms) ? (now_ms - st->blocked_since_ms) : 0ULL;
            uint32_t suppressed = st->suppressed_polls;
            opd2404_sleep_blocker_log_reset(st);
            st->last_blocked_ms = held_ms;
            st->last_suppressed_polls = suppressed;
            return PAD_SLEEP_BLOCKER_LOG_CLEARED;
        }
        return PAD_SLEEP_BLOCKER_LOG_NONE;
    }

    char norm[OPD2404_SLEEP_BLOCKER_SUMMARY_CAP];
    opd2404_sleep_blocker_copy_summary(summary, norm, sizeof(norm));

    if (!st->active) {
        st->active = true;
        st->blocked_since_ms = now_ms;
        st->last_log_ms = now_ms;
        st->last_blocked_ms = 0ULL;
        st->suppressed_polls = 0u;
        st->last_suppressed_polls = 0u;
        memcpy(st->last_summary, norm, sizeof(st->last_summary));
        return PAD_SLEEP_BLOCKER_LOG_ACTIVE;
    }

    bool changed = (strcmp(st->last_summary, norm) != 0);
    bool due = (now_ms >= st->last_log_ms) &&
               (now_ms - st->last_log_ms >= OPD2404_SLEEP_BLOCKER_LOG_INTERVAL_MS);
    if (changed || due) {
        st->last_log_ms = now_ms;
        st->last_blocked_ms = (now_ms >= st->blocked_since_ms) ? (now_ms - st->blocked_since_ms) : 0ULL;
        st->last_suppressed_polls = st->suppressed_polls;
        st->suppressed_polls = 0u;
        memcpy(st->last_summary, norm, sizeof(st->last_summary));
        return PAD_SLEEP_BLOCKER_LOG_ACTIVE;
    }

    if (st->suppressed_polls < UINT32_MAX) {
        st->suppressed_polls++;
    }
    return PAD_SLEEP_BLOCKER_LOG_NONE;
}

/* ============================================================================
 * 三档性能与温控模式编排（对标 OPPO Pad Mini opd-tuned）
 * 支持节能（0）/ 均衡（1）/ 性能（2）三档策略，与系统低电量模式联动：
 *   - 系统开启低电量模式时优先进入节能上限；
 *   - 退出低电量或手动切回均衡时，仅当当前硬件值仍等于本服务施加值时精准还原。
 * ============================================================================ */

#define OPD2404_PERF_NOTIFY_NAME          "org.opd2404.powerd.perfProfile"
#define OPD2404_PERF_PREFS_DOMAIN         "org.opd2404.powerd"
#define OPD2404_PERF_PREFS_KEY            "PerfProfile"
#define OPD2404_PERF_STATE_VALID_BIT      (1ULL << 63)

#define OPD2404_PERF_ECO_CPU_CAP_MHZ      1600
#define OPD2404_PERF_ECO_GPU_MAX_LEVEL    3
#define OPD2404_PERF_BALANCED_CPU_CAP_MHZ 1800
#define OPD2404_PERF_BALANCED_GPU_LEVEL   0
#define OPD2404_PERF_BOOST_CPU_CAP_MHZ    0
#define OPD2404_PERF_BOOST_GPU_LEVEL      0
#define OPD2404_PERF_BOOST_THERMAL_HOT    2

enum PadPerfProfile {
    PAD_PERF_PROFILE_ECO         = 0, /* 节能模式 */
    PAD_PERF_PROFILE_BALANCED    = 1, /* 均衡模式（默认） */
    PAD_PERF_PROFILE_PERFORMANCE = 2, /* 性能模式 */
};

static inline bool opd2404_perf_is_valid_profile(int profile) {
    return profile == PAD_PERF_PROFILE_ECO ||
           profile == PAD_PERF_PROFILE_BALANCED ||
           profile == PAD_PERF_PROFILE_PERFORMANCE;
}

static inline int opd2404_perf_normalize_profile(int profile) {
    if (profile <= PAD_PERF_PROFILE_ECO) return PAD_PERF_PROFILE_ECO;
    if (profile >= PAD_PERF_PROFILE_PERFORMANCE) return PAD_PERF_PROFILE_PERFORMANCE;
    return PAD_PERF_PROFILE_BALANCED;
}

static inline uint64_t opd2404_perf_pack_notify(int profile) {
    return OPD2404_PERF_STATE_VALID_BIT | (uint64_t)(uint32_t)opd2404_perf_normalize_profile(profile);
}

static inline bool opd2404_perf_unpack_notify(uint64_t raw, int *out_profile) {
    if ((raw & OPD2404_PERF_STATE_VALID_BIT) == 0ULL) return false;
    uint32_t val = (uint32_t)(raw & 0xFFFFFFFFULL);
    if (!opd2404_perf_is_valid_profile((int)val)) return false;
    if (out_profile) *out_profile = (int)val;
    return true;
}

typedef struct {
    bool active_cap;
    int applied_profile;
    bool lpm_flag_overridden;
    int saved_lpm_flag;
    int applied_lpm_flag;
    bool cpu_cap_overridden;
    bool has_saved_max_mhz;
    int saved_cpu_cap_mhz;
    int applied_cpu_cap_mhz;
    bool gpu_overridden;
    int saved_gpu_max_level;
    int applied_gpu_max_level;
} PadPerfState;

typedef struct {
    int effective_profile;
    bool defer_commit;
    bool write_lpm_flag;
    int lpm_flag;
    bool write_cpu_cap;
    int cpu_cap_mhz;
    bool write_gpu;
    int gpu_max_level;
    PadPerfState next_state;
} PadPerfPlan;

static inline void opd2404_perf_init(PadPerfState *st) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->applied_profile = PAD_PERF_PROFILE_BALANCED;
}

/*
 * 根据当前用户档位、系统低电量模式及温控压力计算无损下发计划。
 * - 若系统低电量模式开启或用户选节能档：启用 LPM 标志 + 1600/1800 MHz CPU 上限 + GPU 3 档上限；
 * - 若用户选性能档且未开启系统低电量、无高温重压（< heavy）：解除 LPM 限制，释放满血 CPU/GPU；
 *   若高温压力 >= heavy，自动温和回退至均衡策略防止过热死机。
 */
static inline PadPerfPlan opd2404_perf_plan(const PadPerfState *st,
                                            int requested_profile,
                                            bool system_lpm,
                                            int thermal_level,
                                            bool have_lpm, int cur_lpm,
                                            bool have_cpu, int cur_cpu_mhz,
                                            bool have_gpu, int cur_gpu_level) {
    PadPerfPlan plan;
    memset(&plan, 0, sizeof(plan));
    if (!st) return plan;
    plan.next_state = *st;

    int req = opd2404_perf_normalize_profile(requested_profile);
    int eff = req;
    if (system_lpm) {
        eff = PAD_PERF_PROFILE_ECO;
    } else if (eff == PAD_PERF_PROFILE_PERFORMANCE && thermal_level >= OPD2404_PERF_BOOST_THERMAL_HOT) {
        /* 重度热压力下自动回退至均衡上限，避免持续顶着 95C+ 撞墙 */
        eff = PAD_PERF_PROFILE_BALANCED;
    }
    plan.effective_profile = eff;

    bool want_eco = (eff == PAD_PERF_PROFILE_ECO);
    if (want_eco) {
        if (!have_lpm || !have_cpu || !have_gpu) {
            plan.defer_commit = true;
            return plan;
        }
        bool orig_known = st->has_saved_max_mhz || st->cpu_cap_overridden || have_cpu;
        int orig_cpu = (st->has_saved_max_mhz || st->cpu_cap_overridden)
            ? st->saved_cpu_cap_mhz : cur_cpu_mhz;
        int lpm_cpu = system_lpm ? opd2404_lpm_cpu_cap_mhz_ex(true, orig_known, orig_cpu) : 0;
        int eco_cpu = 0;
        if (req == PAD_PERF_PROFILE_ECO && system_lpm) {
            /* Eco（1600 MHz）与系统 LPM（默认 1800 MHz）同时开启时取更严格上限 */
            eco_cpu = (lpm_cpu > 0 && lpm_cpu < OPD2404_PERF_ECO_CPU_CAP_MHZ)
                ? lpm_cpu : OPD2404_PERF_ECO_CPU_CAP_MHZ;
        } else if (req == PAD_PERF_PROFILE_ECO) {
            eco_cpu = OPD2404_PERF_ECO_CPU_CAP_MHZ;
        } else {
            eco_cpu = lpm_cpu;
        }
        int eco_gpu = OPD2404_PERF_ECO_GPU_MAX_LEVEL;

        /* 1. 保存原始值（仅在实际发起改写覆盖时才标记 *_overridden，避免误改用户预设下限） */
        if (cur_lpm != 1) {
            if (!st->lpm_flag_overridden) {
                plan.next_state.lpm_flag_overridden = true;
                plan.next_state.saved_lpm_flag = cur_lpm;
            }
            plan.write_lpm_flag = true;
            plan.lpm_flag = 1;
            plan.next_state.applied_lpm_flag = 1;
        }

        if (eco_cpu > 0) {
            bool need_cpu_write = (cur_cpu_mhz == 0 || cur_cpu_mhz > eco_cpu ||
                (st->cpu_cap_overridden && cur_cpu_mhz == st->applied_cpu_cap_mhz && cur_cpu_mhz != eco_cpu));
            if (need_cpu_write) {
                if (!st->has_saved_max_mhz && !st->cpu_cap_overridden) {
                    plan.next_state.has_saved_max_mhz = true;
                    plan.next_state.saved_cpu_cap_mhz = cur_cpu_mhz;
                }
                plan.next_state.cpu_cap_overridden = true;
                plan.write_cpu_cap = true;
                plan.cpu_cap_mhz = eco_cpu;
                plan.next_state.applied_cpu_cap_mhz = eco_cpu;
            }
        } else if (st->cpu_cap_overridden && cur_cpu_mhz == st->applied_cpu_cap_mhz) {
            /* 原值为 0（不限频）且退出 Eco 仅剩系统 LPM 不限频时，准确还原 0 */
            plan.write_cpu_cap = true;
            plan.cpu_cap_mhz = st->saved_cpu_cap_mhz;
            plan.next_state.cpu_cap_overridden = false;
            plan.next_state.has_saved_max_mhz = false;
            plan.next_state.saved_cpu_cap_mhz = 0;
            plan.next_state.applied_cpu_cap_mhz = 0;
        }

        if (!st->gpu_overridden && (cur_gpu_level == 0 || cur_gpu_level > eco_gpu)) {
            plan.next_state.gpu_overridden = true;
            plan.next_state.saved_gpu_max_level = cur_gpu_level;
            plan.next_state.applied_gpu_max_level = eco_gpu;
            plan.write_gpu = true;
            plan.gpu_max_level = eco_gpu;
        }
        plan.next_state.active_cap = true;
        plan.next_state.applied_profile = eff;
        return plan;
    }

    /* 均衡或性能档：若此前由本服务施加了约束且当前值未被用户手动改写，则精准还原 */
    if ((st->lpm_flag_overridden && !have_lpm) ||
        ((st->cpu_cap_overridden || st->has_saved_max_mhz) && !have_cpu) ||
        (st->gpu_overridden && !have_gpu)) {
        plan.defer_commit = true;
        return plan;
    }

    bool next_lpm_overridden = false;
    int next_saved_lpm = 0;
    int next_applied_lpm = 0;

    if (eff == PAD_PERF_PROFILE_PERFORMANCE) {
        if (st->lpm_flag_overridden) {
            if (st->saved_lpm_flag != 0) {
                /* 性能档保持 lpm=0，同时保留原有非零低功耗标志，供切回均衡档或守护退出时还原 */
                next_lpm_overridden = true;
                next_saved_lpm = st->saved_lpm_flag;
                next_applied_lpm = 0;
                if (have_lpm && cur_lpm != 0) {
                    plan.write_lpm_flag = true;
                    plan.lpm_flag = 0;
                }
            } else if (have_lpm && cur_lpm == st->applied_lpm_flag && cur_lpm != 0) {
                plan.write_lpm_flag = true;
                plan.lpm_flag = 0;
            } else if (have_lpm && cur_lpm != 0) {
                plan.write_lpm_flag = true;
                plan.lpm_flag = 0;
                next_lpm_overridden = true;
                next_saved_lpm = cur_lpm;
                next_applied_lpm = 0;
            }
        } else if (have_lpm && cur_lpm != 0) {
            /* 性能档主动清零内核已有非零 hw.opd2404_lpm，记录原始值以便后续精准还原 */
            plan.write_lpm_flag = true;
            plan.lpm_flag = 0;
            next_lpm_overridden = true;
            next_saved_lpm = cur_lpm;
            next_applied_lpm = 0;
        }
    } else if (st->lpm_flag_overridden && have_lpm &&
               cur_lpm == st->applied_lpm_flag &&
               cur_lpm != st->saved_lpm_flag) {
        plan.write_lpm_flag = true;
        plan.lpm_flag = st->saved_lpm_flag;
    }

    if ((st->cpu_cap_overridden || st->has_saved_max_mhz) && have_cpu &&
        cur_cpu_mhz == st->applied_cpu_cap_mhz) {
        plan.write_cpu_cap = true;
        plan.cpu_cap_mhz = st->saved_cpu_cap_mhz;
    }

    if (st->gpu_overridden && have_gpu && cur_gpu_level == st->applied_gpu_max_level) {
        plan.write_gpu = true;
        plan.gpu_max_level = st->saved_gpu_max_level;
    } else if (eff == PAD_PERF_PROFILE_PERFORMANCE && have_gpu && cur_gpu_level != 0 &&
               !st->gpu_overridden) {
        /* 仅在用户主动选择性能档且未记录旧覆盖时保持原值，不强行覆盖手动调档 */
    }

    plan.next_state.active_cap = next_lpm_overridden;
    plan.next_state.applied_profile = eff;
    plan.next_state.lpm_flag_overridden = next_lpm_overridden;
    plan.next_state.saved_lpm_flag = next_saved_lpm;
    plan.next_state.applied_lpm_flag = next_applied_lpm;
    plan.next_state.cpu_cap_overridden = false;
    plan.next_state.has_saved_max_mhz = false;
    plan.next_state.saved_cpu_cap_mhz = 0;
    plan.next_state.applied_cpu_cap_mhz = 0;
    plan.next_state.gpu_overridden = false;
    plan.next_state.saved_gpu_max_level = 0;
    plan.next_state.applied_gpu_max_level = 0;
    return plan;
}

static inline void opd2404_perf_commit(PadPerfState *st, const PadPerfPlan *plan, bool all_writes_ok) {
    if (!st || !plan) return;
    if (plan->defer_commit || !all_writes_ok) {
        return;
    }
    *st = plan->next_state;
}

static inline void opd2404_perf_commit_partial(PadPerfState *st, const PadPerfPlan *plan,
                                               bool lpm_ok, bool cpu_ok, bool gpu_ok) {
    if (!st || !plan || plan->defer_commit) return;
    if (lpm_ok && cpu_ok && gpu_ok) {
        *st = plan->next_state;
        return;
    }
    /* 保留已成功写入内核字段的 saved_* 记录，防止后续重试把本服务写入的限频值误当成用户原值。 */
    if (lpm_ok) {
        st->lpm_flag_overridden = plan->next_state.lpm_flag_overridden;
        st->saved_lpm_flag = plan->next_state.saved_lpm_flag;
        st->applied_lpm_flag = plan->next_state.applied_lpm_flag;
    }
    if (cpu_ok) {
        st->cpu_cap_overridden = plan->next_state.cpu_cap_overridden;
        st->has_saved_max_mhz = plan->next_state.has_saved_max_mhz;
        st->saved_cpu_cap_mhz = plan->next_state.saved_cpu_cap_mhz;
        st->applied_cpu_cap_mhz = plan->next_state.applied_cpu_cap_mhz;
    }
    if (gpu_ok) {
        st->gpu_overridden = plan->next_state.gpu_overridden;
        st->saved_gpu_max_level = plan->next_state.saved_gpu_max_level;
        st->applied_gpu_max_level = plan->next_state.applied_gpu_max_level;
    }
    st->active_cap = st->lpm_flag_overridden || st->cpu_cap_overridden || st->gpu_overridden;
}

#define OPD2404_PERF_BASELINE_PATH "/private/var/run/opd2404-powerd-baseline.state"

static inline bool opd2404_perf_state_has_overrides(const PadPerfState *st) {
    return st && (st->active_cap || st->lpm_flag_overridden ||
                  st->cpu_cap_overridden || st->has_saved_max_mhz || st->gpu_overridden);
}

static inline size_t opd2404_perf_state_serialize(const PadPerfState *st, char *buf, size_t cap) {
    if (!st || !buf || cap < 2u) return 0u;
    int n = snprintf(buf, cap,
                     "v1 active=%d profile=%d lpm_ov=%d lpm_saved=%d lpm_app=%d "
                     "cpu_ov=%d cpu_has=%d cpu_saved=%d cpu_app=%d "
                     "gpu_ov=%d gpu_saved=%d gpu_app=%d\n",
                     st->active_cap ? 1 : 0,
                     opd2404_perf_normalize_profile(st->applied_profile),
                     st->lpm_flag_overridden ? 1 : 0, st->saved_lpm_flag, st->applied_lpm_flag,
                     st->cpu_cap_overridden ? 1 : 0, st->has_saved_max_mhz ? 1 : 0,
                     st->saved_cpu_cap_mhz, st->applied_cpu_cap_mhz,
                     st->gpu_overridden ? 1 : 0, st->saved_gpu_max_level, st->applied_gpu_max_level);
    if (n <= 0 || (size_t)n >= cap) {
        buf[0] = '\0';
        return 0u;
    }
    return (size_t)n;
}

static inline bool opd2404_perf_find_uint(const char *text, const char *key, int *out_val) {
    if (!text || !key || !out_val) return false;
    size_t klen = strlen(key);
    const char *p = text;
    while ((p = strstr(p, key)) != NULL) {
        if ((p == text || p[-1] == ' ' || p[-1] == '\t' || p[-1] == '\n') && p[klen] == '=') {
            const char *v = p + klen + 1u;
            if (*v < '0' || *v > '9') return false;
            int val = 0;
            while (*v >= '0' && *v <= '9') {
                int digit = *v - '0';
                if (val > (1000000 - digit) / 10) return false;
                val = val * 10 + digit;
                ++v;
            }
            if (*v != '\0' && *v != ' ' && *v != '\t' && *v != '\n' && *v != '\r') return false;
            *out_val = val;
            return true;
        }
        p += klen;
    }
    return false;
}

static inline bool opd2404_perf_state_deserialize(const char *text, PadPerfState *out) {
    if (!out) return false;
    opd2404_perf_init(out);
    if (!text || strncmp(text, "v1 ", 3u) != 0) return false;

    int active = 0, profile = 0;
    int lpm_ov = 0, lpm_saved = 0, lpm_app = 0;
    int cpu_ov = 0, cpu_has = 0, cpu_saved = 0, cpu_app = 0;
    int gpu_ov = 0, gpu_saved = 0, gpu_app = 0;
    if (!opd2404_perf_find_uint(text, "active", &active) ||
        !opd2404_perf_find_uint(text, "profile", &profile) ||
        !opd2404_perf_find_uint(text, "lpm_ov", &lpm_ov) ||
        !opd2404_perf_find_uint(text, "lpm_saved", &lpm_saved) ||
        !opd2404_perf_find_uint(text, "lpm_app", &lpm_app) ||
        !opd2404_perf_find_uint(text, "cpu_ov", &cpu_ov) ||
        !opd2404_perf_find_uint(text, "cpu_has", &cpu_has) ||
        !opd2404_perf_find_uint(text, "cpu_saved", &cpu_saved) ||
        !opd2404_perf_find_uint(text, "cpu_app", &cpu_app) ||
        !opd2404_perf_find_uint(text, "gpu_ov", &gpu_ov) ||
        !opd2404_perf_find_uint(text, "gpu_saved", &gpu_saved) ||
        !opd2404_perf_find_uint(text, "gpu_app", &gpu_app)) {
        return false;
    }
    if ((active != 0 && active != 1) || !opd2404_perf_is_valid_profile(profile) ||
        (lpm_ov != 0 && lpm_ov != 1) || lpm_saved > 1 || lpm_app > 1 ||
        (cpu_ov != 0 && cpu_ov != 1) || (cpu_has != 0 && cpu_has != 1) ||
        cpu_saved > 10000 || cpu_app > 10000 ||
        (gpu_ov != 0 && gpu_ov != 1) || gpu_saved > 32 || gpu_app > 32) {
        return false;
    }

    out->active_cap = (active != 0);
    out->applied_profile = profile;
    out->lpm_flag_overridden = (lpm_ov != 0);
    out->saved_lpm_flag = lpm_saved;
    out->applied_lpm_flag = lpm_app;
    out->cpu_cap_overridden = (cpu_ov != 0);
    out->has_saved_max_mhz = (cpu_has != 0);
    out->saved_cpu_cap_mhz = cpu_saved;
    out->applied_cpu_cap_mhz = cpu_app;
    out->gpu_overridden = (gpu_ov != 0);
    out->saved_gpu_max_level = gpu_saved;
    out->applied_gpu_max_level = gpu_app;
    return true;
}

/* 解析 boot-switch daemon `ota-status` 返回值，精确识别 `state=running`（紧邻空白或行尾）。 */
static inline bool opd2404_bootd_ota_status_is_running(const char *reply) {
    if (!reply || !reply[0]) return false;
    static const char kNeedle[] = "state=running";
    const size_t nlen = sizeof(kNeedle) - 1u;
    const char *p = reply;
    while ((p = strstr(p, kNeedle)) != NULL) {
        bool leftOk = (p == reply || p[-1] == ' ' || p[-1] == '\t' || p[-1] == '\n' || p[-1] == '\r');
        char right = p[nlen];
        bool rightOk = (right == '\0' || right == ' ' || right == '\t' || right == '\n' || right == '\r');
        if (leftOk && rightOk) return true;
        p += nlen;
    }
    return false;
}

/* ============================================================================
 * 纯平板触控模式编排（0=直接触控，1=虚拟触控板）
 * ============================================================================ */

#define OPD2404_TOUCH_MODE_NOTIFY_NAME      "org.opd2404.powerd.touchMode"
#define OPD2404_TOUCH_MODE_PREFS_DOMAIN     "org.opd2404.powerd"
#define OPD2404_TOUCH_MODE_PREFS_KEY        "TouchMode"
#define OPD2404_TOUCH_MODE_STATE_VALID_BIT  (1ULL << 63)

#ifndef OPD2404_TOUCH_MODE_IS_VALID_DEFINED
#define OPD2404_TOUCH_MODE_IS_VALID_DEFINED
static inline bool opd2404_touch_mode_is_valid(int mode) {
    return mode == 0 || mode == 1;
}
#endif

static inline int opd2404_touch_mode_normalize(int mode) {
    return mode ? 1 : 0;
}

static inline uint64_t opd2404_touch_mode_pack_notify(int mode) {
    return OPD2404_TOUCH_MODE_STATE_VALID_BIT | (uint64_t)(uint32_t)opd2404_touch_mode_normalize(mode);
}

static inline bool opd2404_touch_mode_unpack_notify(uint64_t raw, int *out_mode) {
    if ((raw & OPD2404_TOUCH_MODE_STATE_VALID_BIT) == 0ULL) return false;
    uint32_t val = (uint32_t)(raw & 0xFFFFFFFFULL);
    if (!opd2404_touch_mode_is_valid((int)val)) return false;
    if (out_mode) *out_mode = (int)val;
    return true;
}

/* ============================================================================
 * 官方磁吸键盘双模打字防误触窗口编排（0=关，300=标准，500=加强）
 * ============================================================================ */

#ifndef OPD2404_POGO_PALM_NOTIFY_NAME
#define OPD2404_POGO_PALM_NOTIFY_NAME      "org.opd2404.powerd.pogoPalmMs"
#endif
#define OPD2404_POGO_PALM_PREFS_DOMAIN     "org.opd2404.powerd"
#define OPD2404_POGO_PALM_PREFS_KEY        "PogoPalmRejectMs"
#ifndef OPD2404_POGO_PALM_STATE_VALID_BIT
#define OPD2404_POGO_PALM_STATE_VALID_BIT  (1ULL << 63)
#endif
#ifndef OPD2404_POGO_PALM_DEFAULT_MS
#define OPD2404_POGO_PALM_DEFAULT_MS       300
#endif

#ifndef OPD2404_POGO_PALM_SHARED_HELPERS_DEFINED
#define OPD2404_POGO_PALM_SHARED_HELPERS_DEFINED
static inline bool opd2404_pogo_palm_is_valid_preset(int ms) {
    return ms == 0 || ms == 300 || ms == 500;
}

static inline int opd2404_pogo_palm_bucket_ms(int ms) {
    if (ms <= 0) return 0;
    if (ms <= 400) return 300;
    return 500;
}

static inline uint64_t opd2404_pogo_palm_pack_notify(int ms) {
    return OPD2404_POGO_PALM_STATE_VALID_BIT | (uint64_t)(uint32_t)opd2404_pogo_palm_bucket_ms(ms);
}

static inline bool opd2404_pogo_palm_unpack_notify(uint64_t raw, int *out_ms) {
    if ((raw & OPD2404_POGO_PALM_STATE_VALID_BIT) == 0ULL) return false;
    uint32_t val = (uint32_t)(raw & 0xFFFFFFFFULL);
    if (!opd2404_pogo_palm_is_valid_preset((int)val)) return false;
    if (out_ms) *out_ms = (int)val;
    return true;
}
#endif

/* ============================================================================
 * 息屏触控唤醒开关编排（0=关，1=开）
 * ============================================================================ */

#ifndef OPD2404_TOUCH_WAKE_NOTIFY_NAME
#define OPD2404_TOUCH_WAKE_NOTIFY_NAME      "org.opd2404.powerd.touchWake"
#endif
#define OPD2404_TOUCH_WAKE_PREFS_DOMAIN     "org.opd2404.powerd"
#define OPD2404_TOUCH_WAKE_PREFS_KEY        "TouchWakeEnabled"
#ifndef OPD2404_TOUCH_WAKE_STATE_VALID_BIT
#define OPD2404_TOUCH_WAKE_STATE_VALID_BIT  (1ULL << 63)
#endif
#ifndef OPD2404_TOUCH_WAKE_DEFAULT
#define OPD2404_TOUCH_WAKE_DEFAULT          1
#endif

#ifndef OPD2404_TOUCH_WAKE_SHARED_HELPERS_DEFINED
#define OPD2404_TOUCH_WAKE_SHARED_HELPERS_DEFINED
static inline bool opd2404_touch_wake_is_valid(int en) {
    return en == 0 || en == 1;
}

static inline int opd2404_touch_wake_normalize(int en) {
    return en ? 1 : 0;
}

static inline uint64_t opd2404_touch_wake_pack_notify(int en) {
    return OPD2404_TOUCH_WAKE_STATE_VALID_BIT | (uint64_t)(uint32_t)opd2404_touch_wake_normalize(en);
}

static inline bool opd2404_touch_wake_unpack_notify(uint64_t raw, int *out_en) {
    if ((raw & OPD2404_TOUCH_WAKE_STATE_VALID_BIT) == 0ULL) return false;
    uint32_t val = (uint32_t)(raw & 0xFFFFFFFFULL);
    if (!opd2404_touch_wake_is_valid((int)val)) return false;
    if (out_en) *out_en = (int)val;
    return true;
}
#endif

/* ============================================================================
 * 跨 UID 控制套接字单行命令协议解析（供 pad-powerd 与桌面伴侣通信）
 * ============================================================================ */

enum PadPowerdCmdKind {
    PAD_POWERD_CMD_INVALID        = 0,
    PAD_POWERD_CMD_GET            = 1,
    PAD_POWERD_CMD_SET_AUTO_SLEEP = 2,
    PAD_POWERD_CMD_SET_PERF       = 3,
    PAD_POWERD_CMD_SET_TOUCH_MODE = 4,
    PAD_POWERD_CMD_SET_POGO_PALM  = 5,
    PAD_POWERD_CMD_SET_TOUCH_WAKE = 6,
};

typedef struct {
    enum PadPowerdCmdKind kind;
    int value;
} PadPowerdCmd;

static inline bool opd2404_powerd_parse_strict_uint(const char *s, int *out_val) {
    if (!s || !s[0] || !out_val) return false;
    int val = 0;
    for (const char *p = s; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') return false;
        int digit = *p - '0';
        if (val > (1000000 - digit) / 10) return false;
        val = val * 10 + digit;
    }
    *out_val = val;
    return true;
}

static inline bool opd2404_powerd_parse_cmd(const char *line, PadPowerdCmd *out) {
    if (!line || !out) return false;
    out->kind = PAD_POWERD_CMD_INVALID;
    out->value = 0;
    if (strcmp(line, "get") == 0) {
        out->kind = PAD_POWERD_CMD_GET;
        return true;
    }
    if (strncmp(line, "set ", 4) != 0) return false;
    const char *rest = line + 4;
    const char *sp = strchr(rest, ' ');
    if (!sp || sp == rest || sp[1] == '\0') return false;
    size_t klen = (size_t)(sp - rest);
    int val = 0;
    if (!opd2404_powerd_parse_strict_uint(sp + 1, &val)) return false;

    if (klen == 10 && strncmp(rest, "auto_sleep", 10) == 0 && opd2404_auto_sleep_is_valid_preset(val)) {
        out->kind = PAD_POWERD_CMD_SET_AUTO_SLEEP;
        out->value = val;
        return true;
    }
    if (klen == 4 && strncmp(rest, "perf", 4) == 0 && opd2404_perf_is_valid_profile(val)) {
        out->kind = PAD_POWERD_CMD_SET_PERF;
        out->value = val;
        return true;
    }
    if (klen == 10 && strncmp(rest, "touch_mode", 10) == 0 && opd2404_touch_mode_is_valid(val)) {
        out->kind = PAD_POWERD_CMD_SET_TOUCH_MODE;
        out->value = val;
        return true;
    }
    if (klen == 12 && strncmp(rest, "pogo_palm_ms", 12) == 0 && opd2404_pogo_palm_is_valid_preset(val)) {
        out->kind = PAD_POWERD_CMD_SET_POGO_PALM;
        out->value = val;
        return true;
    }
    if (klen == 10 && strncmp(rest, "touch_wake", 10) == 0 && opd2404_touch_wake_is_valid(val)) {
        out->kind = PAD_POWERD_CMD_SET_TOUCH_WAKE;
        out->value = val;
        return true;
    }
    return false;
}

#endif /* OPD2404_POWER_POLICY_H */
