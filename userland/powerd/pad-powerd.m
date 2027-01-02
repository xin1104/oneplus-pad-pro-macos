/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * 一加平板 Pro（OPD2404 / OPD2403）电源与低电量模式守护进程（pad-powerd）。
 * - 监听 macOS 低电量模式（NSProcessInfoPowerStateDidChangeNotification），
 *   自动联动板级 GPU 性能上限（hw.opd2404_gpu_max_level），不覆盖动态刷新率，
 *   并在退出低电量模式或进程终止时精准还原原始设定。
 * - 持续监控电池电量与净放电状态，在电量极低（<= 3%）连续确认且不在唤醒宽限期内时，
 *   先刷新文件系统缓存再触发系统睡眠（IOPMSleepSystem），保护 APFS 卷不因硬掉电损坏。
 */
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/IOMessage.h>
#import <IOKit/ps/IOPowerSources.h>
#import <IOKit/ps/IOPSKeys.h>
#import <IOKit/pwr_mgt/IOPMLib.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <libkern/OSThermalNotification.h>
#include <libproc.h>
#include <notify.h>
#include <os/log.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/ucred.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "PowerPolicy.h"

#define PAD_POWERD_ID           "org.opd2404.powerd"
#define PAD_BOOTD_SOCKET        "/private/var/run/opd2404-boot.sock"
#define PAD_OTA_INSTALL_LOCK    "/private/var/db/opd2404-update/.install.lock"
#define PAD_OTA_RUNTIME_LOCK    "/private/var/db/opd2404-update/.runtime.lock"

static os_log_t gLog;
static PadPowerGuard gGuard;
static PadLpmState gLpm;
static PadPerfState gPerf;
static int gPerfProfile = PAD_PERF_PROFILE_BALANCED;
static int gPerfNotifyToken = NOTIFY_TOKEN_INVALID;
static int gLastThermalLevel = 0;
static int gTouchMode = 0;
static int gTouchModeNotifyToken = NOTIFY_TOKEN_INVALID;
static int gPogoPalmMs = OPD2404_POGO_PALM_DEFAULT_MS;
static int gPogoPalmNotifyToken = NOTIFY_TOKEN_INVALID;
static int gTouchWakeEnabled = OPD2404_TOUCH_WAKE_DEFAULT;
static int gTouchWakeNotifyToken = NOTIFY_TOKEN_INVALID;
static PadAutoSleepGuard gAutoSleep;
static PadSleepBlockerLogState gSleepBlockerLog;
static uint32_t gAutoSleepDelaySec = OPD2404_AUTO_SLEEP_DEFAULT_SEC;
static int gAutoSleepNotifyToken = NOTIFY_TOKEN_INVALID;
static NSTimer *gAutoSleepFastTimer = nil;
static bool gDesiredLpm = false;
static bool gLpmRetryPending = false;
static bool gTouchModeRetryPending = false;
static bool gPogoPalmRetryPending = false;
static bool gTouchWakeRetryPending = false;
static int gEffectivePerfProfile = PAD_PERF_PROFILE_BALANCED;
static int gEffectiveTouchMode = 0;
static int gEffectivePogoPalmMs = OPD2404_POGO_PALM_DEFAULT_MS;
static int gEffectiveTouchWakeEnabled = OPD2404_TOUCH_WAKE_DEFAULT;
static io_connect_t gRootPowerPort = IO_OBJECT_NULL;
static IONotificationPortRef gPowerNotifyPort = NULL;
static io_object_t gPowerNotifier = IO_OBJECT_NULL;
static int gThermalNotifyToken = NOTIFY_TOKEN_INVALID;
static uint64_t gLastThermalPressure = OPD2404_THERMAL_PRESSURE_UNKNOWN;
static int gControlSockFd = -1;
static dispatch_source_t gControlSockSource = nil;
static dispatch_queue_t gControlQueue = nil;
static volatile int32_t gControlInFlight = 0;
static int32_t gStopping = 0;

static void persist_powerd_int_pref(CFStringRef key, int val);
static bool write_all_fd(int fd, const char *buf, size_t len);

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static bool read_sysctl_int(const char *name, int *out) {
    int val = 0;
    size_t len = sizeof(val);
    if (sysctlbyname(name, &val, &len, NULL, 0) == 0 && len == sizeof(val)) {
        if (out) *out = val;
        return true;
    }
    return false;
}

static bool write_sysctl_int(const char *name, int val) {
    return sysctlbyname(name, NULL, NULL, &val, sizeof(val)) == 0;
}

static bool read_sysctl_string(const char *name, char *buf, size_t cap) {
    if (!name || !buf || cap < 2) return false;
    size_t len = cap - 1;
    if (sysctlbyname(name, buf, &len, NULL, 0) == 0) {
        if (len >= cap) len = cap - 1;
        buf[len] = '\0';
        return true;
    }
    return false;
}

static void refresh_auto_sleep_config(void) {
    int sec = -1;
    if (gAutoSleepNotifyToken != NOTIFY_TOKEN_INVALID) {
        uint64_t raw = 0;
        if (notify_get_state(gAutoSleepNotifyToken, &raw) == NOTIFY_STATUS_OK &&
            opd2404_auto_sleep_unpack_notify(raw, &sec)) {
            gAutoSleepDelaySec = (uint32_t)sec;
            return;
        }
    }
    CFTypeRef pref = CFPreferencesCopyValue(CFSTR(OPD2404_AUTO_SLEEP_PREFS_KEY),
                                            CFSTR(OPD2404_AUTO_SLEEP_PREFS_DOMAIN),
                                            kCFPreferencesAnyUser,
                                            kCFPreferencesCurrentHost);
    if (pref) {
        id obj = CFBridgingRelease(pref);
        if ([obj respondsToSelector:@selector(intValue)]) {
            gAutoSleepDelaySec = (uint32_t)opd2404_auto_sleep_normalize_sec([obj intValue]);
            return;
        }
    }
    gAutoSleepDelaySec = OPD2404_AUTO_SLEEP_DEFAULT_SEC;
}

static bool is_display_asleep(void) {
    int sleepFlag = 0;
    if (read_sysctl_int("hw.opd2404_display_sleep", &sleepFlag)) {
        return sleepFlag == 1;
    }
    io_service_t wrangler = IOServiceGetMatchingService(kIOMainPortDefault,
                                                        IOServiceMatching("IODisplayWrangler"));
    if (wrangler != IO_OBJECT_NULL) {
        CFTypeRef raw = IORegistryEntryCreateCFProperty(wrangler, CFSTR("CurrentPowerState"),
                                                        kCFAllocatorDefault, 0);
        IOObjectRelease(wrangler);
        if (raw) {
            id obj = CFBridgingRelease(raw);
            if ([obj isKindOfClass:[NSNumber class]]) {
                return [(NSNumber *)obj intValue] <= 2;
            }
        }
    }
    return false;
}

static bool has_sleep_blocking_assertion(char *summaryBuf, size_t summaryCap) {
    if (summaryBuf && summaryCap > 0u) {
        summaryBuf[0] = '\0';
    }
    CFDictionaryRef status = NULL;
    if (IOPMCopyAssertionsStatus(&status) != kIOReturnSuccess || !status) {
        if (status) CFRelease(status);
        /* 查询失败时保守拦截自动深睡，避免误中断活跃任务 */
        if (summaryBuf && summaryCap > 0u) {
            snprintf(summaryBuf, summaryCap, "api_error:IOPMCopyAssertionsStatus");
        }
        return true;
    }
    NSDictionary *dict = CFBridgingRelease(status);
    static const char *const kBlockingTypes[] = {
        "PreventUserIdleSystemSleep",
        "PreventSystemSleep",
        "NoIdleSleepAssertion",
        "ExternalMedia",
        "PreventUserIdleDisplaySleep",
        "NoDisplaySleepAssertion",
    };
    char aggSummary[OPD2404_SLEEP_BLOCKER_SUMMARY_CAP];
    size_t aggUsed = 0u;
    aggSummary[0] = '\0';
    bool blocked = false;
    for (size_t i = 0u; i < sizeof(kBlockingTypes) / sizeof(kBlockingTypes[0]); ++i) {
        if (!opd2404_is_sleep_blocking_assertion_type(kBlockingTypes[i])) continue;
        NSString *key = [NSString stringWithUTF8String:kBlockingTypes[i]];
        id val = key ? dict[key] : nil;
        if ([val isKindOfClass:[NSNumber class]] && [(NSNumber *)val intValue] > 0) {
            blocked = true;
            int count = [(NSNumber *)val intValue];
            int n = snprintf(aggSummary + aggUsed, sizeof(aggSummary) - aggUsed,
                             "%s%s=%d", aggUsed > 0u ? "," : "aggregate:", kBlockingTypes[i], count);
            if (n > 0) {
                size_t rem = sizeof(aggSummary) - aggUsed;
                aggUsed += ((size_t)n < rem) ? (size_t)n : (rem - 1u);
            }
        }
    }
    if (!blocked) {
        return false;
    }
    if (!summaryBuf || summaryCap == 0u) {
        return true;
    }

    /* 仅只读归因当前阻睡进程与断言名，绝不强杀或释放用户进程持有的合法电源断言。 */
    CFDictionaryRef byProcRef = NULL;
    IOReturn byProcRc = IOPMCopyAssertionsByProcess(&byProcRef);
    if (byProcRc == kIOReturnSuccess && byProcRef) {
        NSDictionary *byProc = CFBridgingRelease(byProcRef);
        PadSleepBlockerList list;
        opd2404_sleep_blocker_list_init(&list);
        NSString *typeKey = (__bridge NSString *)kIOPMAssertionTypeKey;
        NSString *nameKey = (__bridge NSString *)kIOPMAssertionNameKey;
        NSString *levelKey = (__bridge NSString *)kIOPMAssertionLevelKey;
        for (id pidKey in byProc) {
            id entriesObj = byProc[pidKey];
            if (![entriesObj isKindOfClass:[NSArray class]]) continue;
            int32_t pid = [pidKey respondsToSelector:@selector(intValue)] ? (int32_t)[pidKey intValue] : -1;
            char procBuf[OPD2404_SLEEP_BLOCKER_PROC_CAP];
            procBuf[0] = '\0';
            if (pid > 0) {
                if (proc_name((int)pid, procBuf, (uint32_t)sizeof(procBuf)) <= 0) {
                    procBuf[0] = '\0';
                } else {
                    procBuf[sizeof(procBuf) - 1u] = '\0';
                }
            }
            for (id itemObj in (NSArray *)entriesObj) {
                if (![itemObj isKindOfClass:[NSDictionary class]]) continue;
                NSDictionary *entry = (NSDictionary *)itemObj;
                id levelObj = entry[levelKey];
                if ([levelObj isKindOfClass:[NSNumber class]] && [(NSNumber *)levelObj intValue] <= 0) {
                    continue;
                }
                id typeObj = entry[typeKey];
                if (![typeObj isKindOfClass:[NSString class]]) continue;
                const char *typeStr = [(NSString *)typeObj UTF8String];
                if (!opd2404_is_sleep_blocking_assertion_type(typeStr)) continue;
                const char *procStr = procBuf;
                if (!procStr[0]) {
                    id procNameObj = entry[@"Process Name"];
                    if ([procNameObj isKindOfClass:[NSString class]]) {
                        procStr = [(NSString *)procNameObj UTF8String];
                    }
                }
                id nameObj = entry[nameKey];
                const char *nameStr = [nameObj isKindOfClass:[NSString class]]
                                          ? [(NSString *)nameObj UTF8String]
                                          : "";
                (void)opd2404_sleep_blocker_list_add(&list, pid, procStr, typeStr, nameStr);
            }
        }
        if (opd2404_sleep_blocker_list_format(&list, summaryBuf, summaryCap) > 0u) {
            return true;
        }
        snprintf(summaryBuf, summaryCap, "%s", aggSummary[0] ? aggSummary : "aggregate:unknown");
    } else {
        if (byProcRef) CFRelease(byProcRef);
        snprintf(summaryBuf, summaryCap, "%s (by_process_err=0x%x)",
                 aggSummary[0] ? aggSummary : "aggregate:unknown", (unsigned)byProcRc);
    }
    return true;
}

static void log_sleep_blocker_state(bool displayAsleep, bool blocked, const char *summary, uint64_t nowMs) {
    enum PadSleepBlockerLogAction act = opd2404_sleep_blocker_log_step(
        &gSleepBlockerLog, displayAsleep, blocked, summary, nowMs);
    if (act == PAD_SLEEP_BLOCKER_LOG_ACTIVE) {
        os_log(gLog, "息屏阻睡断言归因 (auto_sleep=%u s, held=%llu s, suppressed=%u): %{public}s",
               (unsigned)gAutoSleepDelaySec,
               (unsigned long long)(gSleepBlockerLog.last_blocked_ms / 1000ULL),
               (unsigned)gSleepBlockerLog.last_suppressed_polls,
               gSleepBlockerLog.last_summary);
    } else if (act == PAD_SLEEP_BLOCKER_LOG_CLEARED) {
        os_log(gLog, "息屏阻睡断言已清除 (held=%llu s, suppressed=%u)",
               (unsigned long long)(gSleepBlockerLog.last_blocked_ms / 1000ULL),
               (unsigned)gSleepBlockerLog.last_suppressed_polls);
    }
}

static bool trigger_auto_deep_sleep(uint32_t delay_sec) {
    os_log(gLog, "息屏满 %u 秒且无活跃阻塞任务，执行落盘并触发自动深睡", (unsigned)delay_sec);
    sync();
    bool ok = false;
    io_connect_t port = (gRootPowerPort != IO_OBJECT_NULL) ? gRootPowerPort : IOPMFindPowerManagement(MACH_PORT_NULL);
    if (port != IO_OBJECT_NULL) {
        IOReturn rc = IOPMSleepSystem(port);
        if (rc == kIOReturnSuccess) {
            ok = true;
        } else {
            os_log_error(gLog, "自动深睡 IOPMSleepSystem 返回错误 0x%x", rc);
        }
        if (port != gRootPowerPort) {
            IOServiceClose(port);
        }
    }
    return ok;
}

static void poll_auto_sleep_guard(bool allowTimer);

static void update_auto_sleep_fast_timer(bool displayAsleep) {
    bool enabled = (gAutoSleepDelaySec > 0u);
    bool want = opd2404_auto_sleep_needs_fast_poll(&gAutoSleep, enabled, gAutoSleepDelaySec, displayAsleep);
    if (want && !gAutoSleepFastTimer) {
        gAutoSleepFastTimer = [NSTimer scheduledTimerWithTimeInterval:2.0
                                                              repeats:YES
                                                                block:^(NSTimer * _Nonnull t) {
            (void)t;
            poll_auto_sleep_guard(true);
        }];
    } else if (!want && gAutoSleepFastTimer) {
        [gAutoSleepFastTimer invalidate];
        gAutoSleepFastTimer = nil;
    }
}

static bool is_flock_held(const char *path) {
    int lockFd = open(path, O_RDONLY | O_CLOEXEC);
    if (lockFd < 0) return false;
    bool held = false;
    for (;;) {
        if (flock(lockFd, LOCK_EX | LOCK_NB) == 0) {
            (void)flock(lockFd, LOCK_UN);
            break;
        }
        if (errno == EINTR) continue;
        if (errno == EWOULDBLOCK || errno == EAGAIN) {
            held = true;
        }
        break;
    }
    close(lockFd);
    return held;
}

static bool is_install_lock_held(void) {
    return is_flock_held(PAD_OTA_INSTALL_LOCK) || is_flock_held(PAD_OTA_RUNTIME_LOCK);
}

static enum PadBootdOtaProbeState probe_bootd_ota_running(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return PAD_BOOTD_OTA_UNKNOWN;
    int noSigPipe = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, sizeof(noSigPipe));
    struct timeval tv = { .tv_sec = 0, .tv_usec = 200000 };
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    addr.sun_len = sizeof(addr);
    strlcpy(addr.sun_path, PAD_BOOTD_SOCKET, sizeof(addr.sun_path));

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return PAD_BOOTD_OTA_UNKNOWN;
    }

    static const char kCmd[] = "ota-status\n";
    ssize_t sent = write(fd, kCmd, sizeof(kCmd) - 1u);
    if (sent != (ssize_t)(sizeof(kCmd) - 1u)) {
        close(fd);
        return PAD_BOOTD_OTA_UNKNOWN;
    }

    char reply[256];
    size_t used = 0;
    bool gotLine = false;
    while (used < sizeof(reply) - 1u) {
        ssize_t n = read(fd, reply + used, sizeof(reply) - 1u - used);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        used += (size_t)n;
        if (memchr(reply, '\n', used) != NULL) {
            gotLine = true;
            break;
        }
    }
    close(fd);
    if (!gotLine) return PAD_BOOTD_OTA_UNKNOWN;
    reply[used] = '\0';
    if (strncmp(reply, "OK ", 3u) != 0) return PAD_BOOTD_OTA_UNKNOWN;
    return opd2404_bootd_ota_status_is_running(reply) ? PAD_BOOTD_OTA_RUNNING : PAD_BOOTD_OTA_IDLE;
}

static void evaluate_auto_sleep_guard(bool allowTimer, bool asleep, bool otaActive, bool otaProbeUnknown) {
    @autoreleasepool {
        bool enabled = (gAutoSleepDelaySec > 0u);
        bool assertionBlocks = false;
        bool dpActive = false;
        bool usbHostActive = false;
        char blockerSummary[OPD2404_SLEEP_BLOCKER_SUMMARY_CAP];
        blockerSummary[0] = '\0';
        uint64_t nowMs = monotonic_ms();
        if (asleep) {
            assertionBlocks = has_sleep_blocking_assertion(blockerSummary, sizeof(blockerSummary));
            log_sleep_blocker_state(true, assertionBlocks, blockerSummary, nowMs);
        } else {
            log_sleep_blocker_state(false, false, "", nowMs);
        }
        if (enabled && asleep) {
            char dpBuf[4096];
            if (read_sysctl_string("hw.opd2404_dp_status", dpBuf, sizeof(dpBuf))) {
                dpActive = opd2404_dp_status_is_active(dpBuf);
            }
            char usbBuf[2048];
            if (read_sysctl_string("hw.opd2404_usb_status", usbBuf, sizeof(usbBuf))) {
                usbHostActive = opd2404_usb_status_has_host_devices(usbBuf);
            }
        }
        PadAutoSleepSample sample;
        memset(&sample, 0, sizeof(sample));
        sample.enabled = enabled;
        sample.delay_sec = gAutoSleepDelaySec;
        sample.display_asleep = asleep;
        sample.assertion_blocks = assertionBlocks;
        sample.dp_active = dpActive;
        sample.usb_host_active = usbHostActive;
        sample.ota_active = otaActive;
        sample.now_ms = nowMs;

        enum PadAutoSleepAction act = opd2404_auto_sleep_step_ex(&gAutoSleep, &sample, otaProbeUnknown);
        if (act == PAD_AUTO_SLEEP_ACTION_SLEEP) {
            bool ok = trigger_auto_deep_sleep(gAutoSleepDelaySec);
            opd2404_auto_sleep_on_result(&gAutoSleep, monotonic_ms(), ok);
        }
        if (allowTimer) {
            update_auto_sleep_fast_timer(asleep);
        }
    }
}

static void poll_auto_sleep_guard(bool allowTimer) {
    /* 仅在主队列读写，合并定时器与控制命令触发的重叠探测。 */
    static bool probePending = false;
    bool asleep = is_display_asleep();
    if (!asleep) {
        evaluate_auto_sleep_guard(allowTimer, false, false, false);
        return;
    }
    if (!gAutoSleepDelaySec) {
        /* 即使默认关闭自动深睡（0），息屏期间仍以 15 秒主定时器低频记录阻睡断言归因，不启动快速定时器。 */
        evaluate_auto_sleep_guard(allowTimer, true, false, false);
        return;
    }
    /* --once 不等待后台探测。写盘锁/运行时锁被占用或 OTA 状态未知时保守阻止深睡。 */
    if (!allowTimer || is_install_lock_held()) {
        evaluate_auto_sleep_guard(allowTimer, true, true, false);
        return;
    }
    if (probePending) return;
    probePending = true;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        enum PadBootdOtaProbeState state = probe_bootd_ota_running();
        dispatch_async(dispatch_get_main_queue(), ^{
            probePending = false;
            if (__atomic_load_n(&gStopping, __ATOMIC_ACQUIRE)) return;
            /* 探测期间可能已亮屏、关闭自动深睡或开始 CLI / SSH / 运行时锁写盘。 */
            bool asleepNow = is_display_asleep();
            bool autoSleepOn = (gAutoSleepDelaySec > 0u);
            bool lockHeld = is_install_lock_held();
            bool otaActive = asleepNow && autoSleepOn && (lockHeld || state == PAD_BOOTD_OTA_RUNNING);
            bool otaUnknown = asleepNow && autoSleepOn && !otaActive && (state == PAD_BOOTD_OTA_UNKNOWN);
            evaluate_auto_sleep_guard(true, asleepNow, otaActive, otaUnknown);
        });
    });
}

static void refresh_perf_profile_config(void) {
    int profile = -1;
    if (gPerfNotifyToken != NOTIFY_TOKEN_INVALID) {
        uint64_t raw = 0;
        if (notify_get_state(gPerfNotifyToken, &raw) == NOTIFY_STATUS_OK &&
            opd2404_perf_unpack_notify(raw, &profile)) {
            gPerfProfile = profile;
            return;
        }
    }
    CFTypeRef pref = CFPreferencesCopyValue(CFSTR(OPD2404_PERF_PREFS_KEY),
                                            CFSTR(OPD2404_PERF_PREFS_DOMAIN),
                                            kCFPreferencesAnyUser,
                                            kCFPreferencesCurrentHost);
    if (pref) {
        id obj = CFBridgingRelease(pref);
        if ([obj respondsToSelector:@selector(intValue)]) {
            gPerfProfile = opd2404_perf_normalize_profile([obj intValue]);
            return;
        }
    }
    gPerfProfile = PAD_PERF_PROFILE_BALANCED;
}

static bool apply_touch_mode_state(void) {
    int cur = -1;
    if (!read_sysctl_int("hw.opd2404_touch_mode", &cur)) {
        gTouchModeRetryPending = true;
        os_log_error(gLog, "读取触控模式 sysctl 失败，等待后续重试");
        return false;
    }
    gEffectiveTouchMode = opd2404_touch_mode_normalize(cur);
    if (cur == gTouchMode) {
        gTouchModeRetryPending = false;
        return true;
    }
    if (write_sysctl_int("hw.opd2404_touch_mode", gTouchMode)) {
        gEffectiveTouchMode = gTouchMode;
        gTouchModeRetryPending = false;
        os_log(gLog, "触控模式切换：%s", gTouchMode ? "虚拟触控板" : "直接触控");
        return true;
    }
    gTouchModeRetryPending = true;
    os_log_error(gLog, "写入触控模式 sysctl 失败 (target=%d errno=%d)，等待后续重试", gTouchMode, errno);
    return false;
}

static void refresh_touch_mode_config(void) {
    int mode = -1;
    if (gTouchModeNotifyToken != NOTIFY_TOKEN_INVALID) {
        uint64_t raw = 0;
        if (notify_get_state(gTouchModeNotifyToken, &raw) == NOTIFY_STATUS_OK &&
            opd2404_touch_mode_unpack_notify(raw, &mode)) {
            gTouchMode = mode;
            return;
        }
    }
    CFTypeRef pref = CFPreferencesCopyValue(CFSTR(OPD2404_TOUCH_MODE_PREFS_KEY),
                                            CFSTR(OPD2404_TOUCH_MODE_PREFS_DOMAIN),
                                            kCFPreferencesAnyUser,
                                            kCFPreferencesCurrentHost);
    if (pref) {
        id obj = CFBridgingRelease(pref);
        if ([obj respondsToSelector:@selector(intValue)]) {
            gTouchMode = opd2404_touch_mode_normalize([obj intValue]);
            return;
        }
    }
    gTouchMode = 0;
}

static bool apply_pogo_palm_state(void) {
    int cur = -1;
    if (!read_sysctl_int("hw.opd2404_pogo_palm_ms", &cur)) {
        gPogoPalmRetryPending = true;
        os_log_error(gLog, "读取磁吸键盘防误触窗口 sysctl 失败，等待后续重试");
        return false;
    }
    gEffectivePogoPalmMs = opd2404_pogo_palm_bucket_ms(cur);
    if (cur == gPogoPalmMs) {
        gPogoPalmRetryPending = false;
        return true;
    }
    if (write_sysctl_int("hw.opd2404_pogo_palm_ms", gPogoPalmMs)) {
        gEffectivePogoPalmMs = gPogoPalmMs;
        gPogoPalmRetryPending = false;
        os_log(gLog, "磁吸键盘打字防误触窗口更新：%d ms", gPogoPalmMs);
        return true;
    }
    gPogoPalmRetryPending = true;
    os_log_error(gLog, "写入磁吸键盘防误触窗口 sysctl 失败 (target=%d errno=%d)，等待后续重试", gPogoPalmMs, errno);
    return false;
}

static void refresh_pogo_palm_config(void) {
    int ms = -1;
    if (gPogoPalmNotifyToken != NOTIFY_TOKEN_INVALID) {
        uint64_t raw = 0;
        if (notify_get_state(gPogoPalmNotifyToken, &raw) == NOTIFY_STATUS_OK &&
            opd2404_pogo_palm_unpack_notify(raw, &ms)) {
            gPogoPalmMs = ms;
            return;
        }
    }
    CFTypeRef pref = CFPreferencesCopyValue(CFSTR(OPD2404_POGO_PALM_PREFS_KEY),
                                            CFSTR(OPD2404_POGO_PALM_PREFS_DOMAIN),
                                            kCFPreferencesAnyUser,
                                            kCFPreferencesCurrentHost);
    if (pref) {
        id obj = CFBridgingRelease(pref);
        if ([obj respondsToSelector:@selector(intValue)]) {
            gPogoPalmMs = opd2404_pogo_palm_bucket_ms([obj intValue]);
            return;
        }
    }
    gPogoPalmMs = OPD2404_POGO_PALM_DEFAULT_MS;
}

static bool apply_touch_wake_state(void) {
    int cur = -1;
    if (!read_sysctl_int("hw.opd2404_touch_wake", &cur)) {
        gTouchWakeRetryPending = true;
        os_log_error(gLog, "读取息屏触控唤醒 sysctl 失败，等待后续重试");
        return false;
    }
    gEffectiveTouchWakeEnabled = opd2404_touch_wake_normalize(cur);
    if (cur == gTouchWakeEnabled) {
        gTouchWakeRetryPending = false;
        return true;
    }
    if (write_sysctl_int("hw.opd2404_touch_wake", gTouchWakeEnabled)) {
        gEffectiveTouchWakeEnabled = gTouchWakeEnabled;
        gTouchWakeRetryPending = false;
        os_log(gLog, "息屏触控唤醒开关更新：%d", gTouchWakeEnabled);
        return true;
    }
    gTouchWakeRetryPending = true;
    os_log_error(gLog, "写入息屏触控唤醒 sysctl 失败 (target=%d errno=%d)，等待后续重试", gTouchWakeEnabled, errno);
    return false;
}

static void refresh_touch_wake_config(void) {
    int en = -1;
    if (gTouchWakeNotifyToken != NOTIFY_TOKEN_INVALID) {
        uint64_t raw = 0;
        if (notify_get_state(gTouchWakeNotifyToken, &raw) == NOTIFY_STATUS_OK &&
            opd2404_touch_wake_unpack_notify(raw, &en)) {
            gTouchWakeEnabled = en;
            return;
        }
    }
    CFTypeRef pref = CFPreferencesCopyValue(CFSTR(OPD2404_TOUCH_WAKE_PREFS_KEY),
                                            CFSTR(OPD2404_TOUCH_WAKE_PREFS_DOMAIN),
                                            kCFPreferencesAnyUser,
                                            kCFPreferencesCurrentHost);
    if (pref) {
        id obj = CFBridgingRelease(pref);
        if ([obj respondsToSelector:@selector(intValue)]) {
            gTouchWakeEnabled = opd2404_touch_wake_normalize([obj intValue]);
            return;
        }
    }
    gTouchWakeEnabled = OPD2404_TOUCH_WAKE_DEFAULT;
}

static void load_perf_baseline(void) {
    int fd = open(OPD2404_PERF_BASELINE_PATH, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0022) != 0 ||
        st.st_size <= 0 || st.st_size > 512) {
        close(fd);
        return;
    }
    char buf[513];
    size_t used = 0;
    while (used < sizeof(buf) - 1u) {
        ssize_t n = read(fd, buf + used, sizeof(buf) - 1u - used);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return;
        }
        if (n == 0) break;
        used += (size_t)n;
    }
    close(fd);
    buf[used] = '\0';
    PadPerfState restored;
    if (opd2404_perf_state_deserialize(buf, &restored) && opd2404_perf_state_has_overrides(&restored)) {
        gPerf = restored;
        if (gPerf.gpu_overridden) {
            gLpm.active = (gPerf.applied_profile == PAD_PERF_PROFILE_ECO);
            gLpm.gpu_overridden = true;
            gLpm.saved_gpu_max_level = gPerf.saved_gpu_max_level;
            gLpm.applied_gpu_max_level = gPerf.applied_gpu_max_level;
        }
        os_log(gLog, "已从运行态基线恢复性能覆盖状态 (profile=%d lpm_ov=%d cpu_ov=%d gpu_ov=%d)",
               gPerf.applied_profile, gPerf.lpm_flag_overridden ? 1 : 0,
               gPerf.cpu_cap_overridden ? 1 : 0, gPerf.gpu_overridden ? 1 : 0);
    }
}

static void save_perf_baseline(void) {
    if (!opd2404_perf_state_has_overrides(&gPerf)) {
        (void)unlink(OPD2404_PERF_BASELINE_PATH);
        return;
    }
    char buf[256];
    size_t len = opd2404_perf_state_serialize(&gPerf, buf, sizeof(buf));
    if (len == 0u) return;

    char tmpPath[256];
    snprintf(tmpPath, sizeof(tmpPath), "%s.tmp.%ld", OPD2404_PERF_BASELINE_PATH, (long)getpid());
    (void)unlink(tmpPath);
    int fd = open(tmpPath, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return;
    bool ok = write_all_fd(fd, buf, len) && fsync(fd) == 0;
    if (close(fd) != 0) ok = false;
    if (!ok || rename(tmpPath, OPD2404_PERF_BASELINE_PATH) != 0) {
        (void)unlink(tmpPath);
    }
}

static bool apply_lpm_state(bool enabled) {
    gDesiredLpm = enabled;
    int curLpm = 0, curCpuCap = 0, curGpu = 0;
    bool haveLpm = read_sysctl_int("hw.opd2404_lpm", &curLpm);
    bool haveCpuCap = read_sysctl_int("hw.opd2404_cpu_lpm_max_mhz", &curCpuCap);
    bool haveGpu = read_sysctl_int("hw.opd2404_gpu_max_level", &curGpu);

    PadPerfPlan perfPlan = opd2404_perf_plan(&gPerf, gPerfProfile, enabled, gLastThermalLevel,
                                             haveLpm, curLpm, haveCpuCap, curCpuCap, haveGpu, curGpu);
    bool cpuCapOk = true;
    bool lpmFlagOk = true;
    /* 仅在状态机明确要求下发或还原 CPU LPM 上限时写入，绝不在默认均衡非 LPM 启动时将其清零废掉低电量降频。 */
    if (!perfPlan.defer_commit && perfPlan.write_cpu_cap && haveCpuCap && perfPlan.cpu_cap_mhz >= 0) {
        cpuCapOk = write_sysctl_int("hw.opd2404_cpu_lpm_max_mhz", perfPlan.cpu_cap_mhz);
    }
    if (!perfPlan.defer_commit && perfPlan.write_lpm_flag) {
        lpmFlagOk = write_sysctl_int("hw.opd2404_lpm", perfPlan.lpm_flag);
        if (lpmFlagOk) {
            os_log(gLog, "性能模式联动：profile=%d eff=%d lpm=%d cpu_cap=%d gpu_cap=%d",
                   gPerfProfile, perfPlan.effective_profile, perfPlan.lpm_flag,
                   perfPlan.write_cpu_cap ? perfPlan.cpu_cap_mhz : curCpuCap,
                   perfPlan.write_gpu ? perfPlan.gpu_max_level : curGpu);
        }
    }
    if (!lpmFlagOk || !cpuCapOk) {
        os_log_error(gLog, "性能/低电量模式 CPU 上限或总开关写入未完成，跳过本次 GPU 档位变更并等待重试");
        opd2404_perf_commit_partial(&gPerf, &perfPlan, lpmFlagOk, cpuCapOk, false);
        save_perf_baseline();
        gLpmRetryPending = true;
        return false;
    }
    bool gpuOk = !perfPlan.defer_commit;
    PadLpmPlan plan = opd2404_lpm_plan(&gLpm, perfPlan.effective_profile == PAD_PERF_PROFILE_ECO,
                                       haveGpu, curGpu);
    if (gpuOk && perfPlan.write_gpu) {
        gpuOk = write_sysctl_int("hw.opd2404_gpu_max_level", perfPlan.gpu_max_level);
    }
    /* 向支持三档性能模式的内核同步当前生效档位；旧内核无该节点时优雅忽略，存在节点但写入失败时标记重试。 */
    bool perfProfileOk = true;
    int curPerf = -1;
    if (read_sysctl_int("hw.opd2404_perf_profile", &curPerf) && curPerf != perfPlan.effective_profile) {
        perfProfileOk = write_sysctl_int("hw.opd2404_perf_profile", perfPlan.effective_profile);
        if (!perfProfileOk) {
            os_log_error(gLog, "写入性能档位 sysctl 失败 (target=%d errno=%d)，等待后续重试",
                         perfPlan.effective_profile, errno);
        }
    }
    opd2404_perf_commit_partial(&gPerf, &perfPlan, lpmFlagOk, cpuCapOk, gpuOk);
    opd2404_lpm_commit(&gLpm, &plan, gpuOk);
    save_perf_baseline();
    bool allOk = !perfPlan.defer_commit && lpmFlagOk && cpuCapOk && gpuOk && perfProfileOk;
    if (allOk) {
        gEffectivePerfProfile = gPerfProfile;
    }
    gLpmRetryPending = !allOk;
    return allOk;
}

static void sync_thermal_pressure(void) {
    if (gThermalNotifyToken == NOTIFY_TOKEN_INVALID) return;
    int rawLevel = -1;
    if (!read_sysctl_int("hw.opd2404_thermal_pressure", &rawLevel)) {
        char buf[1024] = {0};
        size_t len = sizeof(buf) - 1;
        if (sysctlbyname("hw.opd2404_thermal_status", buf, &len, NULL, 0) == 0) {
            const char *p = strstr(buf, "level=");
            if (p) rawLevel = atoi(p + 6);
        }
    }
    uint64_t next = opd2404_thermal_pressure_from_level(rawLevel);
    if (rawLevel >= 0) {
        int prevLevel = gLastThermalLevel;
        gLastThermalLevel = rawLevel;
        if (gPerfProfile == PAD_PERF_PROFILE_PERFORMANCE &&
            ((prevLevel < OPD2404_PERF_BOOST_THERMAL_HOT && rawLevel >= OPD2404_PERF_BOOST_THERMAL_HOT) ||
             (prevLevel >= OPD2404_PERF_BOOST_THERMAL_HOT && rawLevel < OPD2404_PERF_BOOST_THERMAL_HOT))) {
            apply_lpm_state(gDesiredLpm);
        }
    }
    if (!opd2404_thermal_pressure_should_post(gLastThermalPressure, next)) {
        if (next == OPD2404_THERMAL_PRESSURE_UNKNOWN) gLastThermalPressure = next;
        return;
    }
    const char *key = kOSThermalNotificationPressureLevelName ? kOSThermalNotificationPressureLevelName
                                                              : OPD2404_THERMAL_NOTIFY_NAME;
    if (notify_set_state(gThermalNotifyToken, next) == NOTIFY_STATUS_OK &&
        notify_post(key) == NOTIFY_STATUS_OK) {
        gLastThermalPressure = next;
        os_log(gLog, "温控压力桥接：kernel level=%d -> %s=%llu",
               rawLevel, key, (unsigned long long)next);
    }
}

static PadPowerSample read_power_sample(void) {
    PadPowerSample s;
    memset(&s, 0, sizeof(s));
    s.percent = -1;
    s.now_ms = monotonic_ms();

    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOPMPowerSource"));
    if (svc != IO_OBJECT_NULL) {
        CFMutableDictionaryRef props = NULL;
        if (IORegistryEntryCreateCFProperties(svc, &props, kCFAllocatorDefault, 0) == KERN_SUCCESS && props) {
            NSDictionary *dict = CFBridgingRelease(props);
            NSNumber *installed = [dict[@"BatteryInstalled"] isKindOfClass:[NSNumber class]] ? dict[@"BatteryInstalled"] : nil;
            NSNumber *cur = [dict[@"CurrentCapacity"] isKindOfClass:[NSNumber class]] ? dict[@"CurrentCapacity"] : nil;
            NSNumber *max = [dict[@"MaxCapacity"] isKindOfClass:[NSNumber class]] ? dict[@"MaxCapacity"] : nil;
            NSNumber *ext = [dict[@"ExternalConnected"] isKindOfClass:[NSNumber class]] ? dict[@"ExternalConnected"] : nil;
            NSNumber *chg = [dict[@"IsCharging"] isKindOfClass:[NSNumber class]] ? dict[@"IsCharging"] : nil;
            NSNumber *amp = [dict[@"InstantAmperage"] isKindOfClass:[NSNumber class]]
                                ? dict[@"InstantAmperage"]
                                : ([dict[@"Amperage"] isKindOfClass:[NSNumber class]] ? dict[@"Amperage"] : nil);
            s.battery_present = installed ? installed.boolValue : (cur != nil && max != nil);
            if (cur && max && max.intValue > 0) {
                int pct = (int)(((int64_t)cur.intValue * 100) / max.intValue);
                if (pct < 0) pct = 0;
                if (pct > 100) pct = 100;
                s.percent = pct;
            }
            s.external_power = ext.boolValue;
            s.is_charging = chg.boolValue;
            if (amp) s.current_ma = amp.intValue;
        }
        IOObjectRelease(svc);
    }
    return s;
}

static bool trigger_protective_sleep(int percent) {
    os_log_error(gLog, "电池电量极低（%d%%）且处于净放电状态，执行落盘并触发系统睡眠保护数据", percent);
    sync();
    bool ok = false;
    io_connect_t port = (gRootPowerPort != IO_OBJECT_NULL) ? gRootPowerPort : IOPMFindPowerManagement(MACH_PORT_NULL);
    if (port != IO_OBJECT_NULL) {
        IOReturn rc = IOPMSleepSystem(port);
        if (rc == kIOReturnSuccess) {
            ok = true;
        } else {
            os_log_error(gLog, "IOPMSleepSystem 返回错误 0x%x", rc);
        }
        if (port != gRootPowerPort) {
            IOServiceClose(port);
        }
    }
    return ok;
}

static void poll_battery_guard(void) {
    @autoreleasepool {
        PadPowerSample s = read_power_sample();
        enum PadPowerAction act = opd2404_power_step(&gGuard, &s);
        if (act == PAD_PWR_ACTION_WARN) {
            os_log(gLog, "电池电量偏低（%d%%），建议尽快连接充电器", s.percent);
        } else if (act == PAD_PWR_ACTION_SLEEP) {
            bool ok = trigger_protective_sleep(s.percent);
            opd2404_power_on_sleep_result(&gGuard, monotonic_ms(), ok);
        }
    }
}

static void power_source_callback(void *context) {
    (void)context;
    poll_battery_guard();
}

static void system_power_callback(void *refCon, io_service_t service, natural_t messageType, void *messageArgument) {
    (void)refCon;
    (void)service;
    switch (messageType) {
        case kIOMessageCanSystemSleep:
        case kIOMessageSystemWillSleep:
            if (gRootPowerPort != IO_OBJECT_NULL) {
                IOAllowPowerChange(gRootPowerPort, (long)messageArgument);
            }
            break;
        case kIOMessageSystemHasPoweredOn: {
            uint64_t nowMs = monotonic_ms();
            opd2404_power_guard_on_wake(&gGuard, nowMs);
            opd2404_auto_sleep_on_wake(&gAutoSleep, nowMs);
            opd2404_sleep_blocker_log_reset(&gSleepBlockerLog);
            update_auto_sleep_fast_timer(false);
            os_log(gLog, "系统唤醒：重置极低电量保护与自动深睡宽限期");
            break;
        }
        default:
            break;
    }
}

static void install_signal_source(int sig, dispatch_source_t *outSource) {
    void (*prev)(int) = signal(sig, SIG_IGN);
    dispatch_source_t src = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, (uintptr_t)sig, 0,
                                                   dispatch_get_main_queue());
    if (src) {
        dispatch_source_set_event_handler(src, ^{
            __atomic_store_n(&gStopping, 1, __ATOMIC_RELEASE);
            CFRunLoopStop(CFRunLoopGetMain());
        });
        dispatch_resume(src);
    } else {
        /* 创建信号源失败时恢复原有信号处理方式，避免进程无法响应终止信号 */
        signal(sig, prev);
    }
    if (outSource) *outSource = src;
}

static uid_t console_owner(void) {
    struct stat st;
    return stat("/dev/console", &st) ? (uid_t)-1 : st.st_uid;
}

static bool is_authorized_peer(int fd) {
    struct xucred cred;
    memset(&cred, 0, sizeof(cred));
    socklen_t size = sizeof(cred);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &cred, &size) != 0 ||
        size != sizeof(cred) || cred.cr_version != XUCRED_VERSION) {
        return false;
    }
    return cred.cr_uid == 0 || (cred.cr_uid != (uid_t)-1 && cred.cr_uid == console_owner());
}

static void persist_powerd_int_pref(CFStringRef key, int val) {
    CFNumberRef num = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &val);
    if (!num) return;
    CFPreferencesSetValue(key, num,
                          CFSTR(OPD2404_AUTO_SLEEP_PREFS_DOMAIN),
                          kCFPreferencesAnyUser,
                          kCFPreferencesCurrentHost);
    CFPreferencesSynchronize(CFSTR(OPD2404_AUTO_SLEEP_PREFS_DOMAIN),
                             kCFPreferencesAnyUser,
                             kCFPreferencesCurrentHost);
    CFRelease(num);
}

static bool write_all_fd(int fd, const char *buf, size_t len) {
    while (len > 0) {
        ssize_t n = write(fd, buf, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        buf += n;
        len -= (size_t)n;
    }
    return true;
}

static void format_control_ok(char *reply, size_t cap) {
    snprintf(reply, cap, "OK auto_sleep=%u perf=%d touch_mode=%d pogo_palm_ms=%d touch_wake=%d\n",
             (unsigned)gAutoSleepDelaySec, gPerfProfile, gTouchMode, gPogoPalmMs, gTouchWakeEnabled);
}

static void format_control_effective_ok(char *reply, size_t cap) {
    if (!gLpmRetryPending && !gTouchModeRetryPending &&
        !gPogoPalmRetryPending && !gTouchWakeRetryPending) {
        format_control_ok(reply, cap);
        return;
    }
    int effPerf = gLpmRetryPending ? gEffectivePerfProfile : gPerfProfile;
    int effTouchMode = gTouchMode;
    if (gTouchModeRetryPending) {
        int cur = -1;
        effTouchMode = read_sysctl_int("hw.opd2404_touch_mode", &cur)
                           ? opd2404_touch_mode_normalize(cur)
                           : gEffectiveTouchMode;
    }
    int effPogoPalm = gPogoPalmMs;
    if (gPogoPalmRetryPending) {
        int cur = -1;
        effPogoPalm = read_sysctl_int("hw.opd2404_pogo_palm_ms", &cur)
                          ? opd2404_pogo_palm_bucket_ms(cur)
                          : gEffectivePogoPalmMs;
    }
    int effTouchWake = gTouchWakeEnabled;
    if (gTouchWakeRetryPending) {
        int cur = -1;
        effTouchWake = read_sysctl_int("hw.opd2404_touch_wake", &cur)
                           ? opd2404_touch_wake_normalize(cur)
                           : gEffectiveTouchWakeEnabled;
    }
    snprintf(reply, cap, "OK auto_sleep=%u perf=%d touch_mode=%d pogo_palm_ms=%d touch_wake=%d\n",
             (unsigned)gAutoSleepDelaySec, effPerf, effTouchMode, effPogoPalm, effTouchWake);
}

static void sync_notify_token_state(int token, uint64_t packed) {
    if (token != NOTIFY_TOKEN_INVALID) {
        (void)notify_set_state(token, packed);
    }
}

static bool apply_control_cmd_on_main(const PadPowerdCmd *cmd, char *reply, size_t cap) {
    bool applied = true;
    switch (cmd->kind) {
        case PAD_POWERD_CMD_GET:
            break;
        case PAD_POWERD_CMD_SET_AUTO_SLEEP:
            gAutoSleepDelaySec = (uint32_t)cmd->value;
            persist_powerd_int_pref(CFSTR(OPD2404_AUTO_SLEEP_PREFS_KEY), cmd->value);
            sync_notify_token_state(gAutoSleepNotifyToken, opd2404_auto_sleep_pack_notify(cmd->value));
            os_log(gLog, "息屏自动深睡档位更新：%u 秒", (unsigned)gAutoSleepDelaySec);
            poll_auto_sleep_guard(true);
            break;
        case PAD_POWERD_CMD_SET_PERF:
            gPerfProfile = cmd->value;
            persist_powerd_int_pref(CFSTR(OPD2404_PERF_PREFS_KEY), cmd->value);
            sync_notify_token_state(gPerfNotifyToken, opd2404_perf_pack_notify(cmd->value));
            os_log(gLog, "性能模式切换请求：%d", gPerfProfile);
            applied = apply_lpm_state([NSProcessInfo processInfo].lowPowerModeEnabled);
            break;
        case PAD_POWERD_CMD_SET_TOUCH_MODE:
            gTouchMode = cmd->value;
            persist_powerd_int_pref(CFSTR(OPD2404_TOUCH_MODE_PREFS_KEY), cmd->value);
            sync_notify_token_state(gTouchModeNotifyToken, opd2404_touch_mode_pack_notify(cmd->value));
            applied = apply_touch_mode_state();
            break;
        case PAD_POWERD_CMD_SET_POGO_PALM:
            gPogoPalmMs = cmd->value;
            persist_powerd_int_pref(CFSTR(OPD2404_POGO_PALM_PREFS_KEY), cmd->value);
            sync_notify_token_state(gPogoPalmNotifyToken, opd2404_pogo_palm_pack_notify(cmd->value));
            applied = apply_pogo_palm_state();
            break;
        case PAD_POWERD_CMD_SET_TOUCH_WAKE:
            gTouchWakeEnabled = cmd->value;
            persist_powerd_int_pref(CFSTR(OPD2404_TOUCH_WAKE_PREFS_KEY), cmd->value);
            sync_notify_token_state(gTouchWakeNotifyToken, opd2404_touch_wake_pack_notify(cmd->value));
            applied = apply_touch_wake_state();
            break;
        default:
            snprintf(reply, cap, "ERR invalid\n");
            return false;
    }
    if (!applied) {
        snprintf(reply, cap, "ERR apply_failed\n");
        return false;
    }
    format_control_effective_ok(reply, cap);
    return true;
}

static void handle_control_client(int clientFd) {
    (void)fcntl(clientFd, F_SETFD, FD_CLOEXEC);
    int cflags = fcntl(clientFd, F_GETFL, 0);
    /* macOS/BSD accept() 会继承监听套接字的 O_NONBLOCK，必须清除以确保读写超时正常生效。 */
    if (cflags < 0 || ((cflags & O_NONBLOCK) && fcntl(clientFd, F_SETFL, cflags & ~O_NONBLOCK) != 0)) {
        return;
    }
    int noSigPipe = 1;
    (void)setsockopt(clientFd, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, sizeof(noSigPipe));
    struct timeval tv = { .tv_sec = 0, .tv_usec = 150000 };
    (void)setsockopt(clientFd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(clientFd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char reply[256];
    const char *resp = "ERR unauthorized\n";
    if (!is_authorized_peer(clientFd)) goto send_reply;

    char line[96];
    size_t used = 0;
    uint64_t readStartMs = monotonic_ms();
    resp = "ERR invalid\n";
    for (;;) {
        if (__atomic_load_n(&gStopping, __ATOMIC_ACQUIRE) || used >= sizeof(line) ||
            (monotonic_ms() - readStartMs) > 300ULL) goto send_reply;
        ssize_t n = read(clientFd, line + used, sizeof(line) - used);
        if (n < 0) {
            if (errno == EINTR) continue;
            goto send_reply;
        }
        if (n == 0 || memchr(line + used, '\0', (size_t)n) != NULL) goto send_reply;
        used += (size_t)n;
        char *end = memchr(line, '\n', used);
        if (!end) continue;
        if (end != line + used - 1) goto send_reply;
        *end = '\0';
        break;
    }

    if (!is_authorized_peer(clientFd)) {
        resp = "ERR unauthorized\n";
        goto send_reply;
    }

    PadPowerdCmd cmd;
    if (!opd2404_powerd_parse_cmd(line, &cmd)) {
        resp = "ERR invalid\n";
        goto send_reply;
    }
    if (__atomic_load_n(&gStopping, __ATOMIC_ACQUIRE)) {
        resp = "ERR stopping\n";
        goto send_reply;
    }
    /* 将 ARC 强引用与 __block 变量隔离在独立局部作用域内，确保所有 goto send_reply 绝不跨越初始化。 */
    {
        enum { kCtrlPending = 0, kCtrlClaimed = 1, kCtrlCancelled = 2 };
        PadPowerdCmd cmdCopy = cmd;
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        __block int ctrlState = 0;
        __block struct { char text[sizeof(reply)]; } replyBuf = {0};
        const uint64_t waitMs = 200;
        const uint64_t queuedMs = monotonic_ms();
        dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, waitMs * NSEC_PER_MSEC);
        dispatch_async(dispatch_get_main_queue(), ^{
            /* 排队过期或工作线程已取消时，绝不写入偏好或内核。 */
            int expected0 = kCtrlPending;
            if (monotonic_ms() - queuedMs >= waitMs ||
                !__atomic_compare_exchange_n(&ctrlState, &expected0, kCtrlClaimed, false,
                                             __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                dispatch_semaphore_signal(sem);
                return;
            }
            if (__atomic_load_n(&gStopping, __ATOMIC_ACQUIRE)) {
                strlcpy(replyBuf.text, "ERR stopping\n", sizeof(replyBuf.text));
            } else {
                (void)apply_control_cmd_on_main(&cmdCopy, replyBuf.text, sizeof(replyBuf.text));
            }
            dispatch_semaphore_signal(sem);
        });
        bool ready = dispatch_semaphore_wait(sem, deadline) == 0;
        resp = "ERR timeout\n";
        if (!ready) {
            int expected = kCtrlPending;
            if (!__atomic_compare_exchange_n(&ctrlState, &expected, kCtrlCancelled, false,
                                             __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                /* 已认领的操作不能撤销。只在收到完成信号后读取应答。 */
                dispatch_time_t finishDeadline = dispatch_time(deadline, 800 * NSEC_PER_MSEC);
                ready = dispatch_semaphore_wait(sem, finishDeadline) == 0;
                if (!ready) resp = "ERR pending\n";
            }
        }
        if (ready && replyBuf.text[0] != '\0') {
            strlcpy(reply, replyBuf.text, sizeof(reply));
            resp = reply;
        }
    }

send_reply:
    (void)write_all_fd(clientFd, resp, strlen(resp));
}

static void start_control_socket(void) {
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    addr.sun_len = sizeof(addr);
    strlcpy(addr.sun_path, OPD2404_POWERD_SOCKET_PATH, sizeof(addr.sun_path));

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        os_log_error(gLog, "创建控制套接字失败 errno=%d", errno);
        return;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) != 0 ||
        (flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) ||
        (unlink(OPD2404_POWERD_SOCKET_PATH) != 0 && errno != ENOENT) ||
        bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        chmod(OPD2404_POWERD_SOCKET_PATH, 0666) != 0 ||
        listen(fd, 8) != 0) {
        os_log_error(gLog, "初始化控制套接字失败 errno=%d", errno);
        close(fd);
        (void)unlink(OPD2404_POWERD_SOCKET_PATH);
        return;
    }
    if (!gControlQueue) {
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
            DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0);
        gControlQueue = dispatch_queue_create("org.opd2404.powerd.control", attr);
    }
    gControlSockFd = fd;
    gControlSockSource = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)fd, 0,
                                                dispatch_get_main_queue());
    if (!gControlSockSource) {
        os_log_error(gLog, "创建控制套接字监听源失败");
        close(gControlSockFd);
        gControlSockFd = -1;
        (void)unlink(OPD2404_POWERD_SOCKET_PATH);
        return;
    }
    dispatch_source_set_cancel_handler(gControlSockSource, ^{
        close(fd);
    });
    dispatch_source_set_event_handler(gControlSockSource, ^{
        /* 每次主循环事件最多接收 8 个连接，未授权或超并发上限立即零阻塞拒连，彻底防止本地 DoS 卡死主队列。 */
        for (int accepted = 0; accepted < 8; ++accepted) {
            int sockFd = gControlSockFd;
            if (sockFd < 0 || __atomic_load_n(&gStopping, __ATOMIC_ACQUIRE)) break;
            int client = accept(sockFd, NULL, NULL);
            if (client < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (!is_authorized_peer(client)) {
                close(client);
                continue;
            }
            int32_t inflight = __atomic_add_fetch(&gControlInFlight, 1, __ATOMIC_ACQ_REL);
            if (inflight > 4) {
                __atomic_sub_fetch(&gControlInFlight, 1, __ATOMIC_RELEASE);
                close(client);
                continue;
            }
            dispatch_async(gControlQueue, ^{
                handle_control_client(client);
                close(client);
                __atomic_sub_fetch(&gControlInFlight, 1, __ATOMIC_RELEASE);
            });
        }
    });
    dispatch_resume(gControlSockSource);
}

static void stop_control_socket(void) {
    if (gControlSockSource) {
        dispatch_source_cancel(gControlSockSource);
        gControlSockSource = nil;
        gControlSockFd = -1;
        (void)unlink(OPD2404_POWERD_SOCKET_PATH);
    } else if (gControlSockFd >= 0) {
        close(gControlSockFd);
        gControlSockFd = -1;
        (void)unlink(OPD2404_POWERD_SOCKET_PATH);
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        signal(SIGPIPE, SIG_IGN);
        bool once = false;
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--once") == 0) once = true;
            else {
                fprintf(stderr, "用法: pad-powerd [--once]\n");
                return 2;
            }
        }

        gLog = os_log_create(PAD_POWERD_ID, "daemon");
        uint64_t bootMs = monotonic_ms();
        opd2404_power_guard_init(&gGuard, bootMs);
        opd2404_auto_sleep_init(&gAutoSleep, bootMs);
        opd2404_sleep_blocker_log_init(&gSleepBlockerLog);
        opd2404_perf_init(&gPerf);
        opd2404_lpm_init(&gLpm);
        load_perf_baseline();
        {
            int curVal = -1;
            if (read_sysctl_int("hw.opd2404_perf_profile", &curVal) && opd2404_perf_is_valid_profile(curVal)) {
                gEffectivePerfProfile = curVal;
            }
            if (read_sysctl_int("hw.opd2404_touch_mode", &curVal)) {
                gEffectiveTouchMode = opd2404_touch_mode_normalize(curVal);
            }
            if (read_sysctl_int("hw.opd2404_pogo_palm_ms", &curVal)) {
                gEffectivePogoPalmMs = opd2404_pogo_palm_bucket_ms(curVal);
            }
            if (read_sysctl_int("hw.opd2404_touch_wake", &curVal)) {
                gEffectiveTouchWakeEnabled = opd2404_touch_wake_normalize(curVal);
            }
        }

        const char *thermalKey = kOSThermalNotificationPressureLevelName
                                     ? kOSThermalNotificationPressureLevelName
                                     : OPD2404_THERMAL_NOTIFY_NAME;
        (void)notify_register_check(thermalKey, &gThermalNotifyToken);

        if (once) {
            (void)notify_register_check(OPD2404_PERF_NOTIFY_NAME, &gPerfNotifyToken);
            (void)notify_register_check(OPD2404_AUTO_SLEEP_NOTIFY_NAME, &gAutoSleepNotifyToken);
            (void)notify_register_check(OPD2404_TOUCH_MODE_NOTIFY_NAME, &gTouchModeNotifyToken);
            (void)notify_register_check(OPD2404_POGO_PALM_NOTIFY_NAME, &gPogoPalmNotifyToken);
            (void)notify_register_check(OPD2404_TOUCH_WAKE_NOTIFY_NAME, &gTouchWakeNotifyToken);
        } else {
            (void)notify_register_dispatch(OPD2404_PERF_NOTIFY_NAME, &gPerfNotifyToken,
                                           dispatch_get_main_queue(), ^(int token) {
                (void)token;
                refresh_perf_profile_config();
                persist_powerd_int_pref(CFSTR(OPD2404_PERF_PREFS_KEY), gPerfProfile);
                os_log(gLog, "性能模式切换请求：%d", gPerfProfile);
                apply_lpm_state([NSProcessInfo processInfo].lowPowerModeEnabled);
            });
            (void)notify_register_dispatch(OPD2404_AUTO_SLEEP_NOTIFY_NAME, &gAutoSleepNotifyToken,
                                           dispatch_get_main_queue(), ^(int token) {
                (void)token;
                refresh_auto_sleep_config();
                persist_powerd_int_pref(CFSTR(OPD2404_AUTO_SLEEP_PREFS_KEY), (int)gAutoSleepDelaySec);
                os_log(gLog, "息屏自动深睡档位更新：%u 秒", (unsigned)gAutoSleepDelaySec);
                poll_auto_sleep_guard(true);
            });
            (void)notify_register_dispatch(OPD2404_TOUCH_MODE_NOTIFY_NAME, &gTouchModeNotifyToken,
                                           dispatch_get_main_queue(), ^(int token) {
                (void)token;
                refresh_touch_mode_config();
                persist_powerd_int_pref(CFSTR(OPD2404_TOUCH_MODE_PREFS_KEY), gTouchMode);
                apply_touch_mode_state();
            });
            (void)notify_register_dispatch(OPD2404_POGO_PALM_NOTIFY_NAME, &gPogoPalmNotifyToken,
                                           dispatch_get_main_queue(), ^(int token) {
                (void)token;
                refresh_pogo_palm_config();
                persist_powerd_int_pref(CFSTR(OPD2404_POGO_PALM_PREFS_KEY), gPogoPalmMs);
                apply_pogo_palm_state();
            });
            (void)notify_register_dispatch(OPD2404_TOUCH_WAKE_NOTIFY_NAME, &gTouchWakeNotifyToken,
                                           dispatch_get_main_queue(), ^(int token) {
                (void)token;
                refresh_touch_wake_config();
                persist_powerd_int_pref(CFSTR(OPD2404_TOUCH_WAKE_PREFS_KEY), gTouchWakeEnabled);
                apply_touch_wake_state();
            });
        }
        refresh_perf_profile_config();
        refresh_auto_sleep_config();
        refresh_touch_mode_config();
        refresh_pogo_palm_config();
        refresh_touch_wake_config();

        apply_lpm_state([NSProcessInfo processInfo].lowPowerModeEnabled);
        apply_touch_mode_state();
        apply_pogo_palm_state();
        apply_touch_wake_state();
        poll_battery_guard();
        sync_thermal_pressure();
        poll_auto_sleep_guard(!once);
        if (once) {
            if (gTouchWakeNotifyToken != NOTIFY_TOKEN_INVALID) {
                notify_cancel(gTouchWakeNotifyToken);
                gTouchWakeNotifyToken = NOTIFY_TOKEN_INVALID;
            }
            if (gPogoPalmNotifyToken != NOTIFY_TOKEN_INVALID) {
                notify_cancel(gPogoPalmNotifyToken);
                gPogoPalmNotifyToken = NOTIFY_TOKEN_INVALID;
            }
            if (gTouchModeNotifyToken != NOTIFY_TOKEN_INVALID) {
                notify_cancel(gTouchModeNotifyToken);
                gTouchModeNotifyToken = NOTIFY_TOKEN_INVALID;
            }
            if (gPerfNotifyToken != NOTIFY_TOKEN_INVALID) {
                notify_cancel(gPerfNotifyToken);
                gPerfNotifyToken = NOTIFY_TOKEN_INVALID;
            }
            if (gAutoSleepNotifyToken != NOTIFY_TOKEN_INVALID) {
                notify_cancel(gAutoSleepNotifyToken);
                gAutoSleepNotifyToken = NOTIFY_TOKEN_INVALID;
            }
            if (gThermalNotifyToken != NOTIFY_TOKEN_INVALID) {
                notify_cancel(gThermalNotifyToken);
                gThermalNotifyToken = NOTIFY_TOKEN_INVALID;
            }
            return 0;
        }

        start_control_socket();

        dispatch_source_t sigTermSrc = nil, sigIntSrc = nil;
        install_signal_source(SIGTERM, &sigTermSrc);
        install_signal_source(SIGINT, &sigIntSrc);

        id lpmObs = [[NSNotificationCenter defaultCenter]
            addObserverForName:NSProcessInfoPowerStateDidChangeNotification
                        object:nil
                         queue:[NSOperationQueue mainQueue]
                    usingBlock:^(NSNotification * _Nonnull note) {
            (void)note;
            apply_lpm_state([NSProcessInfo processInfo].lowPowerModeEnabled);
        }];

        gRootPowerPort = IORegisterForSystemPower(NULL, &gPowerNotifyPort, system_power_callback, &gPowerNotifier);
        if (gRootPowerPort != IO_OBJECT_NULL && gPowerNotifyPort != NULL) {
            CFRunLoopAddSource(CFRunLoopGetMain(),
                               IONotificationPortGetRunLoopSource(gPowerNotifyPort),
                               kCFRunLoopCommonModes);
        }

        CFRunLoopSourceRef psSource = IOPSNotificationCreateRunLoopSource(power_source_callback, NULL);
        if (psSource) {
            CFRunLoopAddSource(CFRunLoopGetMain(), psSource, kCFRunLoopCommonModes);
        }

        NSTimer *timer = [NSTimer scheduledTimerWithTimeInterval:15.0
                                                         repeats:YES
                                                           block:^(NSTimer * _Nonnull t) {
            (void)t;
            const bool wantEco = gDesiredLpm || (gPerfProfile == PAD_PERF_PROFILE_ECO);
            if (gLpmRetryPending || opd2404_lpm_needs_retry(&gLpm, wantEco)) {
                (void)apply_lpm_state(gDesiredLpm);
            }
            if (gTouchModeRetryPending) {
                (void)apply_touch_mode_state();
            }
            if (gPogoPalmRetryPending) {
                (void)apply_pogo_palm_state();
            }
            if (gTouchWakeRetryPending) {
                (void)apply_touch_wake_state();
            }
            poll_battery_guard();
            sync_thermal_pressure();
            poll_auto_sleep_guard(true);
        }];

        CFRunLoopRun();

        [timer invalidate];
        stop_control_socket();
        if (gAutoSleepFastTimer) {
            [gAutoSleepFastTimer invalidate];
            gAutoSleepFastTimer = nil;
        }
        if (gTouchWakeNotifyToken != NOTIFY_TOKEN_INVALID) {
            notify_cancel(gTouchWakeNotifyToken);
            gTouchWakeNotifyToken = NOTIFY_TOKEN_INVALID;
        }
        if (gPogoPalmNotifyToken != NOTIFY_TOKEN_INVALID) {
            notify_cancel(gPogoPalmNotifyToken);
            gPogoPalmNotifyToken = NOTIFY_TOKEN_INVALID;
        }
        if (gTouchModeNotifyToken != NOTIFY_TOKEN_INVALID) {
            notify_cancel(gTouchModeNotifyToken);
            gTouchModeNotifyToken = NOTIFY_TOKEN_INVALID;
        }
        if (gPerfNotifyToken != NOTIFY_TOKEN_INVALID) {
            notify_cancel(gPerfNotifyToken);
            gPerfNotifyToken = NOTIFY_TOKEN_INVALID;
        }
        if (gAutoSleepNotifyToken != NOTIFY_TOKEN_INVALID) {
            notify_cancel(gAutoSleepNotifyToken);
            gAutoSleepNotifyToken = NOTIFY_TOKEN_INVALID;
        }
        if (gThermalNotifyToken != NOTIFY_TOKEN_INVALID) {
            notify_cancel(gThermalNotifyToken);
            gThermalNotifyToken = NOTIFY_TOKEN_INVALID;
        }
        if (sigTermSrc) dispatch_source_cancel(sigTermSrc);
        if (sigIntSrc) dispatch_source_cancel(sigIntSrc);
        if (psSource) {
            CFRunLoopRemoveSource(CFRunLoopGetMain(), psSource, kCFRunLoopCommonModes);
            CFRelease(psSource);
        }
        if (gPowerNotifyPort) {
            CFRunLoopRemoveSource(CFRunLoopGetMain(),
                                  IONotificationPortGetRunLoopSource(gPowerNotifyPort),
                                  kCFRunLoopCommonModes);
            IODeregisterForSystemPower(&gPowerNotifier);
            IOServiceClose(gRootPowerPort);
            IONotificationPortDestroy(gPowerNotifyPort);
            gPowerNotifyPort = NULL;
            gRootPowerPort = IO_OBJECT_NULL;
        }
        [[NSNotificationCenter defaultCenter] removeObserver:lpmObs];
        gPerfProfile = PAD_PERF_PROFILE_BALANCED;
        if (gPerf.active_cap || gPerf.lpm_flag_overridden || gPerf.cpu_cap_overridden ||
            gPerf.gpu_overridden || gLpm.gpu_overridden ||
            gPerf.applied_profile != PAD_PERF_PROFILE_BALANCED) {
            apply_lpm_state(false);
            int curPerf = -1;
            if (read_sysctl_int("hw.opd2404_perf_profile", &curPerf) &&
                curPerf != PAD_PERF_PROFILE_BALANCED) {
                (void)write_sysctl_int("hw.opd2404_perf_profile", PAD_PERF_PROFILE_BALANCED);
            }
        }
    }
    return 0;
}
