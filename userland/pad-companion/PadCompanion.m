/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * 一加平板 Pro（OPD2404 / OPD2403）macOS 顶部状态栏伴侣控制面板。
 * 视觉排版、矢量模板图标、硬件状态遥测、快捷开关与中英文双语文案均由项目亲自设计；
 * 后端通过特权 UNIX 域套接字与 boot-switch daemon 通信，通过标准 IOKit/AppKit 框架实现
 * 硬件遥测、保持唤醒防休眠、外设独立自然滚动反转、自动旋屏锁与屏幕软键盘联动。
 */
#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/ps/IOPowerSources.h>
#import <IOKit/ps/IOPSKeys.h>
#import <IOKit/pwr_mgt/IOPMLib.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <libproc.h>
#include <limits.h>
#include <mach/mach.h>
#include <math.h>
#include <net/if.h>
#include <notify.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "CompanionPolicy.h"
#include "PadGithubUpdateBackend.h"
#import "CaihongMetrics.h"
#import "CaihongMenuBarRenderer.h"
#import "CaihongStatusPopover.h"
#import "CaihongUpdateWindow.h"

#ifndef OPD2404_PROJECT_VERSION
#define OPD2404_PROJECT_VERSION "0.6.60"
#endif

static NSString *PadCurrentProjectVersion(void) {
    static NSString *cachedVer = nil;
    static dispatch_once_t verOnce;
    dispatch_once(&verOnce, ^{
        io_registry_entry_t chosen = IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/chosen");
        if (chosen != IO_OBJECT_NULL) {
            CFTypeRef raw = IORegistryEntryCreateCFProperty(chosen, CFSTR("opd2404-project-version"),
                                                            kCFAllocatorDefault, 0);
            IOObjectRelease(chosen);
            if (raw) {
                id obj = CFBridgingRelease(raw);
                NSString *ver = nil;
                if ([obj isKindOfClass:[NSData class]]) {
                    NSData *data = (NSData *)obj;
                    const char *bytes = (const char *)data.bytes;
                    size_t len = data.length;
                    while (len > 0 && bytes[len - 1] == '\0') --len;
                    if (len > 0) {
                        ver = [[NSString alloc] initWithBytes:bytes length:len encoding:NSASCIIStringEncoding];
                    }
                } else if ([obj isKindOfClass:[NSString class]]) {
                    ver = (NSString *)obj;
                }
                if (ver.length > 0) {
                    ver = [ver stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
                    if ([ver hasPrefix:@"v"] && ver.length > 1) {
                        ver = [ver substringFromIndex:1];
                    }
                    const char *cstr = ver.UTF8String;
                    PadGhPart core[3];
                    const char *pre = NULL;
                    if (cstr && padGhVersion(cstr, core, &pre)) {
                        cachedVer = ver;
                    }
                }
            }
        }
        if (!cachedVer) {
            NSString *bundleVer = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleShortVersionString"];
            if ([bundleVer isKindOfClass:[NSString class]] && bundleVer.length > 0) {
                cachedVer = bundleVer;
            }
        }
        if (!cachedVer) {
            cachedVer = @OPD2404_PROJECT_VERSION;
        }
    });
    return cachedVer;
}

#define PAD_BOOTD_SOCK_PATH "/private/var/run/opd2404-boot.sock"
#define PAD_OSK_BIN_PATH    "/private/var/ngpu/bin/pad-osk"
#define PAD_TOUCH_IME_PATH  "/Library/Input Methods/PadTouchKeyboard.app"
#define PAD_UPDATE_BIN_PATH "/private/var/ngpu/bin/pad-update"
#define PAD_COMPANION_ID    "org.opd2404.companion"

/* 私有 CoreGraphics/IOKit 与 ApplicationServices AX 符号通过 dlsym 动态解析，保证仅依赖标准 AppKit/Foundation/IOKit */
typedef const void *(*PadCGEventCopyIOHIDEventFn)(CGEventRef event);
typedef CFArrayRef (*PadCGWindowListCopyWindowInfoFn)(uint32_t option, uint32_t relativeToWindow);
typedef Boolean (*PadCGRectMakeWithDictFn)(CFDictionaryRef dict, CGRect *rect);
typedef uint64_t (*PadIOHIDEventGetSenderIDFn)(const void *hidEvent);
typedef double (*PadIOHIDEventGetFloatValueFn)(const void *hidEvent, uint32_t field);
typedef void (*PadIOHIDEventSetFloatValueFn)(const void *hidEvent, uint32_t field, double value);

typedef const void *PadAXUIElementRef;
typedef const void *PadAXValueRef;
typedef int32_t PadAXError;
enum {
    kPadAXErrorSuccess = 0,
    kPadAXValueCGPointType = 1,
    kPadAXValueCGSizeType = 2,
};

typedef Boolean (*PadAXIsProcessTrustedFn)(void);
typedef PadAXUIElementRef (*PadAXUIElementCreateApplicationFn)(pid_t pid);
typedef PadAXError (*PadAXUIElementSetMessagingTimeoutFn)(PadAXUIElementRef element, float timeoutInSeconds);
typedef PadAXError (*PadAXUIElementCopyAttributeValueFn)(PadAXUIElementRef element, CFStringRef attribute, CFTypeRef *value);
typedef PadAXError (*PadAXUIElementSetAttributeValueFn)(PadAXUIElementRef element, CFStringRef attribute, CFTypeRef value);
typedef PadAXError (*PadAXUIElementIsAttributeSettableFn)(PadAXUIElementRef element, CFStringRef attribute, Boolean *settable);
typedef Boolean (*PadAXValueGetValueFn)(PadAXValueRef value, uint32_t theType, void *valuePtr);
typedef PadAXValueRef (*PadAXValueCreateFn)(uint32_t theType, const void *valuePtr);

static PadCGEventCopyIOHIDEventFn           gCopyHidEvent = NULL;
static PadCGWindowListCopyWindowInfoFn      gCopyWindowListInfo = NULL;
static PadCGRectMakeWithDictFn              gRectFromDict = NULL;
static PadIOHIDEventGetSenderIDFn           gGetSenderID = NULL;
static PadIOHIDEventGetFloatValueFn         gGetHidFloat = NULL;
static PadIOHIDEventSetFloatValueFn         gSetHidFloat = NULL;
static PadAXIsProcessTrustedFn              gAxTrusted = NULL;
static PadAXUIElementCreateApplicationFn    gAxCreateApp = NULL;
static PadAXUIElementSetMessagingTimeoutFn  gAxSetTimeout = NULL;
static PadAXUIElementCopyAttributeValueFn   gAxCopyAttr = NULL;
static PadAXUIElementSetAttributeValueFn    gAxSetAttr = NULL;
static PadAXUIElementIsAttributeSettableFn  gAxIsSettable = NULL;
static PadAXValueGetValueFn                 gAxValueGet = NULL;
static PadAXValueCreateFn                   gAxValueCreate = NULL;

static void PadLoadDynamicSymbols(void) {
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        void *cg = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", RTLD_LAZY | RTLD_LOCAL);
        if (cg) {
            gCopyHidEvent = (PadCGEventCopyIOHIDEventFn)dlsym(cg, "CGEventCopyIOHIDEvent");
            gCopyWindowListInfo = (PadCGWindowListCopyWindowInfoFn)dlsym(cg, "CGWindowListCopyWindowInfo");
            gRectFromDict = (PadCGRectMakeWithDictFn)dlsym(cg, "CGRectMakeWithDictionaryRepresentation");
        }
        void *io = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY | RTLD_LOCAL);
        if (io) {
            gGetSenderID = (PadIOHIDEventGetSenderIDFn)dlsym(io, "IOHIDEventGetSenderID");
            gGetHidFloat = (PadIOHIDEventGetFloatValueFn)dlsym(io, "IOHIDEventGetFloatValue");
            gSetHidFloat = (PadIOHIDEventSetFloatValueFn)dlsym(io, "IOHIDEventSetFloatValue");
        }
        void *as = dlopen("/System/Library/Frameworks/ApplicationServices.framework/ApplicationServices",
                          RTLD_LAZY | RTLD_LOCAL);
        if (as) {
            gAxTrusted = (PadAXIsProcessTrustedFn)dlsym(as, "AXIsProcessTrusted");
            gAxCreateApp = (PadAXUIElementCreateApplicationFn)dlsym(as, "AXUIElementCreateApplication");
            gAxSetTimeout = (PadAXUIElementSetMessagingTimeoutFn)dlsym(as, "AXUIElementSetMessagingTimeout");
            gAxCopyAttr = (PadAXUIElementCopyAttributeValueFn)dlsym(as, "AXUIElementCopyAttributeValue");
            gAxSetAttr = (PadAXUIElementSetAttributeValueFn)dlsym(as, "AXUIElementSetAttributeValue");
            gAxIsSettable = (PadAXUIElementIsAttributeSettableFn)dlsym(as, "AXUIElementIsAttributeSettable");
            gAxValueGet = (PadAXValueGetValueFn)dlsym(as, "AXValueGetValue");
            gAxValueCreate = (PadAXValueCreateFn)dlsym(as, "AXValueCreate");
        }
    });
}


static BOOL PadPrefersChinese(void) {
    NSArray<NSString *> *langs = [NSLocale preferredLanguages];
    return (langs.count > 0 && [langs[0] hasPrefix:@"zh"]);
}

static NSString *PadL(NSString *zh, NSString *en) {
    return PadPrefersChinese() ? zh : en;
}

static NSString *PadLocalizedOtaStageForJob(NSString *stage, int percent, BOOL isRollback) {
    if ([stage isEqualToString:@"python_check"] || [stage isEqualToString:@"starting"]) {
        return isRollback
            ? PadL(@"正在准备回退运行环境…", @"Preparing rollback runtime…")
            : PadL(@"正在准备本机更新环境…", @"Preparing update runtime…");
    }
    if ([stage isEqualToString:@"python_download"]) {
        return PadL(@"正在下载官方更新运行时…", @"Downloading update runtime…");
    }
    if ([stage isEqualToString:@"python_verify"] || [stage isEqualToString:@"python_extract"]) {
        return PadL(@"正在校验并部署更新运行时…", @"Verifying & unpacking runtime…");
    }
    if ([stage isEqualToString:@"release"]) {
        return PadL(@"正在查询目标发布版本…", @"Resolving release version…");
    }
    if ([stage isEqualToString:@"download"] || [stage isEqualToString:@"downloading_release"]) {
        return [NSString stringWithFormat:PadL(@"正在下载并校验更新包 (%d%%)…", @"Downloading release (%d%%)…"), percent];
    }
    if ([stage isEqualToString:@"esp"]) {
        return PadL(@"正在定位启动分区…", @"Locating boot partition…");
    }
    if ([stage isEqualToString:@"kernelcache"]) {
        return [NSString stringWithFormat:PadL(@"正在准备内核基础缓存 (%d%%)…", @"Preparing kernel cache (%d%%)…"), percent];
    }
    if ([stage isEqualToString:@"verify_boot"] || [stage isEqualToString:@"verify_kernel"] ||
        [stage isEqualToString:@"verify_userland"] || [stage isEqualToString:@"extract"]) {
        return [NSString stringWithFormat:PadL(@"正在校验并解压更新包 (%d%%)…", @"Verifying & unpacking (%d%%)…"), percent];
    }
    if ([stage isEqualToString:@"prelink"] || [stage isEqualToString:@"prelinking_kernel"]) {
        return [NSString stringWithFormat:PadL(@"正在本机预链接新版内核 (%d%%)…", @"Prelinking updated kernel (%d%%)…"), percent];
    }
    if ([stage isEqualToString:@"inherit"]) {
        return PadL(@"正在继承本机硬件身份与固件…", @"Inheriting device identity & firmware…");
    }
    if ([stage isEqualToString:@"compose"]) {
        return PadL(@"正在封装驱动与信任清单…", @"Packaging drivers & trust manifest…");
    }
    if ([stage isEqualToString:@"rollback"]) {
        return PadL(@"正在校验并回退至上一引导版本…", @"Verifying & rolling back previous boot…");
    }
    if ([stage isEqualToString:@"backup"] || [stage isEqualToString:@"switch"] ||
        [stage isEqualToString:@"commit"] || [stage isEqualToString:@"committing_esp"]) {
        return isRollback
            ? PadL(@"正在切换上一版本启动文件…", @"Swapping previous boot files…")
            : [NSString stringWithFormat:PadL(@"正在备份旧版并写入启动分区 (%d%%)…", @"Backing up & writing boot files (%d%%)…"), percent];
    }
    if ([stage isEqualToString:@"verify_commit"]) {
        return isRollback
            ? PadL(@"正在回读校验回退后的启动分区…", @"Verifying restored boot partition…")
            : PadL(@"正在回读校验新系统载荷…", @"Verifying committed system…");
    }
    if ([stage isEqualToString:@"done"] || [stage isEqualToString:@"complete"]) {
        return isRollback
            ? PadL(@"已切换至上一引导版本，校验通过，重启后生效", @"Rolled back and verified. Restart to apply.")
            : PadL(@"新版本已写入并校验通过，重启后生效", @"Update verified. Restart to apply.");
    }
    if ([stage isEqualToString:@"cancelled"]) {
        return isRollback
            ? PadL(@"版本回退未完成，当前系统不受影响", @"Rollback did not complete.")
            : PadL(@"更新已暂停，已下载进度已保存", @"Update paused. Progress saved.");
    }
    if ([stage isEqualToString:@"failed"]) {
        return isRollback
            ? PadL(@"版本回退未完成，请稍后重试", @"Rollback did not complete. Please retry.")
            : PadL(@"更新未能完成，可点击重试续传", @"Update stopped. Retry to resume.");
    }
    if (isRollback) {
        return percent > 0
            ? [NSString stringWithFormat:PadL(@"正在回退至上一引导版本 (%d%%)…", @"Rolling back (%d%%)…"), percent]
            : PadL(@"正在回退至上一引导版本…", @"Rolling back previous boot…");
    }
    if (percent > 0) {
        return [NSString stringWithFormat:PadL(@"正在更新系统 (%d%%)…", @"Updating system (%d%%)…"), percent];
    }
    return PadL(@"正在更新系统…", @"Updating system…");
}

static BOOL PadHasOtaErrorCategory(NSString *category) {
    return category.length > 0 && ![category isEqualToString:@"none"];
}

static BOOL PadOtaSnapshotIndicatesRollback(CaihongOtaSnapshot *snap) {
    return [snap.stage isEqualToString:@"rollback"] || [snap.failedStage isEqualToString:@"rollback"] ||
           [snap.errorCategory isEqualToString:@"no_backup"] || [snap.errorCategory isEqualToString:@"rollback_failed"];
}

static NSString *PadSanitizedOtaUserMessage(NSString *rawMsg, NSString *errorCategory, BOOL isRollback) {
    NSString *trimmed = [rawMsg isKindOfClass:[NSString class]]
        ? [rawMsg stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]]
        : @"";
    BOOL diagnostic = CaihongOtaStringHasRawTechDetail(trimmed);
    if (diagnostic) {
        NSLog(@"[PadCompanion] OTA diagnostic detail (job=%@ category=%@): %@",
              isRollback ? @"rollback" : @"update",
              errorCategory.length > 0 ? errorCategory : @"none",
              trimmed);
    }
    /* 弹窗和菜单没有更新窗口的提示横幅，保留必要的操作提示。 */
    if ([errorCategory isEqualToString:@"recovery_failed"]) {
        return PadL(@"启动文件未能自动恢复，请保持供电，暂勿重启。",
                    @"Boot files could not be restored. Keep the device powered on and do not restart.");
    }
    if ([errorCategory isEqualToString:@"no_backup"]) {
        return PadL(@"未找到可用的上一版本备份。", @"No usable backup of the previous version was found.");
    }
    if ([errorCategory isEqualToString:@"runtime"]) {
        return isRollback ? PadL(@"无法准备回退，请稍后重试。", @"Could not prepare for rollback. Try again later.")
                          : PadL(@"无法准备更新，请稍后重试。", @"Could not prepare the update. Try again later.");
    }
    if ([errorCategory isEqualToString:@"rollback_failed"]) {
        return PadL(@"回退未完成，请先检查启动文件。", @"Rollback did not complete. Check the boot files.");
    }
    if ([errorCategory isEqualToString:@"cancelled"] && !isRollback) {
        return PadL(@"更新已暂停，下载进度已保存。", @"Update paused. Download progress saved.");
    }
    /* 服务端的友好消息也可能是固定中文。按类别复用更新窗口的双语映射。 */
    if (PadHasOtaErrorCategory(errorCategory) || trimmed.length == 0 || diagnostic) {
        return CaihongOtaFriendlyErrorText(errorCategory, isRollback, PadPrefersChinese());
    }
    return trimmed;
}

static NSString *PadOtaDaemonMessage(CaihongOtaSnapshot *snap, NSString *rawMsg) {
    NSString *category = snap.errorCategory;
    if (snap.state == CaihongOtaCancelled) category = @"cancelled";
    if (snap.state == CaihongOtaError && !PadHasOtaErrorCategory(category)) {
        category = snap.isRollback ? @"rollback_failed" : @"update_failed";
    }
    if (PadHasOtaErrorCategory(category)) {
        return PadSanitizedOtaUserMessage(rawMsg, category, snap.isRollback);
    }
    if (snap.state == CaihongOtaIdle) return @"";
    if (snap.state == CaihongOtaDone) return PadLocalizedOtaStageForJob(@"done", 100, snap.isRollback);
    /* 暂停请求生效前，服务仍报告原下载阶段。 */
    if ([rawMsg isEqualToString:@"正在安全暂停并保存已下载进度"]) {
        return PadL(@"正在暂停并保存下载进度…", @"Pausing and saving progress…");
    }
    if (snap.retry > 0) {
        return snap.maxRetry > 0
            ? [NSString stringWithFormat:PadL(@"正在重试 %d/%d…", @"Retry %d of %d…"), snap.retry, snap.maxRetry]
            : [NSString stringWithFormat:PadL(@"正在第 %d 次重试…", @"Retry %d…"), snap.retry];
    }
    return PadLocalizedOtaStageForJob(snap.stage ?: @"", snap.percent, snap.isRollback);
}

static void PadSetOtaSnapshotJob(CaihongOtaSnapshot *snap, BOOL isRollback) {
    if (snap.isRollback == isRollback) return;
    snap.isRollback = isRollback;
    snap.message = PadOtaDaemonMessage(snap, nil);
}

static BOOL PadReadSysctlInt(const char *name, int *outVal) {
    int val = 0;
    size_t len = sizeof(val);
    if (sysctlbyname(name, &val, &len, NULL, 0) == 0 && len == sizeof(val)) {
        if (outVal) *outVal = val;
        return YES;
    }
    return NO;
}

/* 自动刷新模式写入 0 后，panel_hz 回读的是当前物理频率。 */
static BOOL PadReadControlValue(const char *key, int expected, int *value) {
    if (!strcmp(key, OPD2404_SYSCTL_PANEL_HZ) && expected == 0) {
        NSString *pacing = CaihongReadSysctlString("hw.opd2404_display_pacing", 2048);
        if (!pacing) return NO;
        if ([pacing containsString:@"(auto=1,"] || [pacing containsString:@"(auto=2,"]) {
            *value = 0;
            return YES;
        }
    }
    return PadReadSysctlInt(key, value);
}


static NSString *PadReadSysctlString(const char *name, size_t maxBytes) {
    if (!name || maxBytes < 2) return nil;
    /* 直接按上限一次性分配并读取，避免两次 sysctl 之间动态重采样导致长度竞争 ENOMEM */
    char *buf = (char *)calloc(1, maxBytes + 1);
    if (!buf) return nil;
    size_t outLen = maxBytes;
    NSString *result = nil;
    if (sysctlbyname(name, buf, &outLen, NULL, 0) == 0 && outLen > 0) {
        if (outLen > maxBytes) outLen = maxBytes;
        buf[outLen] = '\0';
        result = [NSString stringWithUTF8String:buf];
    }
    free(buf);
    return result;
}

static NSString *PadBootdRequest(NSString *command, NSString **errorOut) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        if (errorOut) *errorOut = PadL(@"无法创建系统通信连接。", @"Unable to open boot service socket.");
        return nil;
    }

    int noSigPipe = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, sizeof(noSigPipe));
    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    addr.sun_len = sizeof(addr);
    strlcpy(addr.sun_path, PAD_BOOTD_SOCK_PATH, sizeof(addr.sun_path));

    while (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        if (errno == EINTR) continue;
        close(fd);
        if (errorOut) *errorOut = PadL(@"引导切换服务未就绪，请稍后重试。", @"Boot switch service is not ready.");
        return nil;
    }

    NSString *line = [command stringByAppendingString:@"\n"];
    NSData *payload = [line dataUsingEncoding:NSUTF8StringEncoding];
    const uint8_t *bytes = (const uint8_t *)payload.bytes;
    size_t totalWritten = 0;
    while (totalWritten < payload.length) {
        ssize_t written = write(fd, bytes + totalWritten, payload.length - totalWritten);
        if (written < 0) {
            if (errno == EINTR) continue;
            close(fd);
            if (errorOut) *errorOut = PadL(@"发送切换指令失败。", @"Failed to send switch command.");
            return nil;
        }
        if (written == 0) {
            close(fd);
            if (errorOut) *errorOut = PadL(@"发送切换指令失败。", @"Failed to send switch command.");
            return nil;
        }
        totalWritten += (size_t)written;
    }

    char buf[2048];
    size_t totalRead = 0;
    while (totalRead < sizeof(buf) - 1) {
        ssize_t n = read(fd, buf + totalRead, sizeof(buf) - 1 - totalRead);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        totalRead += (size_t)n;
        if (memchr(buf, '\n', totalRead) != NULL) break;
    }
    close(fd);
    if (totalRead == 0 || buf[totalRead - 1] != '\n' || memchr(buf, '\0', totalRead)) {
        if (errorOut) *errorOut = PadL(@"引导服务未返回结果。", @"No response from boot service.");
        return nil;
    }
    buf[totalRead] = '\0';
    NSString *reply = [[NSString stringWithUTF8String:buf]
        stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    if ([reply hasPrefix:@"ERR"]) {
        if (errorOut) *errorOut = [reply substringFromIndex:MIN((NSUInteger)4, reply.length)];
        return nil;
    }
    if (![reply isEqualToString:@"OK"] && ![reply hasPrefix:@"OK "]) {
        if (errorOut) *errorOut = PadL(@"引导服务返回格式无效。", @"Invalid boot service reply.");
        return nil;
    }
    return reply;
}

static NSString *PadLocalizedBootdError(NSString *rawErr) {
    NSString *trimmed = [rawErr isKindOfClass:[NSString class]]
        ? [rawErr stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]]
        : @"";
    if ([trimmed hasPrefix:@"ERR "]) {
        trimmed = [[trimmed substringFromIndex:4]
            stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    } else if ([trimmed isEqualToString:@"ERR"]) {
        trimmed = @"";
    }
    if ([trimmed isEqualToString:@"busy"] || [trimmed isEqualToString:@"updating"]) {
        return PadL(@"已有更新或回退任务正在进行中，请等待当前任务完成。",
                    @"An update or rollback task is already in progress.");
    }
    if ([trimmed isEqualToString:@"committing"] || [trimmed isEqualToString:@"critical_stage"]) {
        return PadL(@"已进入关键写入或回退阶段，无法取消。",
                    @"Cannot cancel during a critical write or rollback stage.");
    }
    if ([trimmed isEqualToString:@"ota-rollback"]) {
        return PadL(@"无法启动版本回退，请确认存在可用的上一版本备份。",
                    @"Unable to start rollback. Verify a valid previous backup exists.");
    }
    if ([trimmed isEqualToString:@"ota-start"]) {
        return PadL(@"无法启动在线更新，请稍后重试。",
                    @"Unable to start the online update. Please try again.");
    }
    if ([trimmed isEqualToString:@"invalid version"]) {
        return PadL(@"目标版本号无效，请重新检查更新后再试。",
                    @"The target version is invalid. Please check for updates again.");
    }
    if ([trimmed isEqualToString:@"unauthorized"]) {
        return PadL(@"当前会话无权执行此操作，请重新登录后重试。",
                    @"Current session is not authorized for this operation.");
    }
    if ([trimmed isEqualToString:@"set-next"]) {
        return PadL(@"未能写入下次启动目标，请稍后重试。",
                    @"Failed to set the next boot target. Please try again.");
    }
    if ([trimmed isEqualToString:@"status"] || [trimmed isEqualToString:@"ota-detail"] ||
        [trimmed isEqualToString:@"invalid command"]) {
        return PadL(@"后台引导服务暂不可用，请稍后重试。",
                    @"The boot service is temporarily unavailable. Please try again.");
    }
    if (trimmed.length == 0) {
        return PadL(@"操作未能完成，请稍后重试。", @"The operation could not be completed. Please try again.");
    }
    if (CaihongOtaStringHasRawTechDetail(trimmed)) {
        NSLog(@"[PadCompanion] bootd diagnostic detail: %@", trimmed);
        return PadL(@"后台引导服务返回异常，请稍后重试。",
                    @"The boot service reported an error. Please try again.");
    }
    /* 隐藏未识别的错误码和英文界面下未翻译的服务消息。 */
    BOOL hasNonAscii = NO;
    for (NSUInteger i = 0; i < trimmed.length; ++i) {
        if ([trimmed characterAtIndex:i] > 0x7F) {
            hasNonAscii = YES;
            break;
        }
    }
    if ((hasNonAscii && !PadPrefersChinese()) ||
        (!hasNonAscii && ([trimmed rangeOfString:@"_"].location != NSNotFound ||
                          [trimmed rangeOfString:@"ota-"].location != NSNotFound ||
                          [trimmed rangeOfString:@" "].location == NSNotFound))) {
        return PadL(@"后台引导服务返回异常，请稍后重试。",
                    @"The boot service reported an error. Please try again.");
    }
    return trimmed;
}

static PadBatteryMetrics PadReadBatteryMetrics(void) {
    PadBatteryMetrics m;
    memset(&m, 0, sizeof(m));
    m.percent = -1;
    m.temp_deci_c = INT32_MIN;

    /* 优先读取 IORegistry IOPMPowerSource 获取完整电压、电流与温度 */
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOPMPowerSource"));
    if (svc != IO_OBJECT_NULL) {
        CFMutableDictionaryRef props = NULL;
        if (IORegistryEntryCreateCFProperties(svc, &props, kCFAllocatorDefault, 0) == KERN_SUCCESS && props) {
            NSDictionary *dict = CFBridgingRelease(props);
            NSNumber *cur = [dict[@"CurrentCapacity"] isKindOfClass:[NSNumber class]] ? dict[@"CurrentCapacity"] : nil;
            NSNumber *max = [dict[@"MaxCapacity"] isKindOfClass:[NSNumber class]] ? dict[@"MaxCapacity"] : nil;
            if (cur && max && max.intValue > 0) {
                m.percent = opd2404_clamp_percent(cur.intValue, max.intValue);
            }
            NSNumber *ext = [dict[@"ExternalConnected"] isKindOfClass:[NSNumber class]] ? dict[@"ExternalConnected"] : nil;
            NSNumber *chg = [dict[@"IsCharging"] isKindOfClass:[NSNumber class]] ? dict[@"IsCharging"] : nil;
            NSNumber *full = [dict[@"FullyCharged"] isKindOfClass:[NSNumber class]] ? dict[@"FullyCharged"] : nil;
            NSNumber *volt = [dict[@"Voltage"] isKindOfClass:[NSNumber class]] ? dict[@"Voltage"] : nil;
            NSNumber *amp = [dict[@"InstantAmperage"] isKindOfClass:[NSNumber class]]
                                ? dict[@"InstantAmperage"]
                                : ([dict[@"Amperage"] isKindOfClass:[NSNumber class]] ? dict[@"Amperage"] : nil);
            NSNumber *temp = [dict[@"Temperature"] isKindOfClass:[NSNumber class]] ? dict[@"Temperature"] : nil;
            m.external_power = ext.boolValue;
            m.is_charging = chg.boolValue;
            m.fully_charged = full.boolValue;
            if (volt) m.voltage_mv = volt.intValue;
            if (amp) m.current_ma = amp.intValue;
            if (temp) m.temp_deci_c = opd2404_normalize_battery_temp_deci_c(temp.intValue);
        }
        IOObjectRelease(svc);
    }

    /* 缺失百分比时回退标准 IOPSCopyPowerSourcesInfo */
    if (m.percent < 0) {
        CFTypeRef blob = IOPSCopyPowerSourcesInfo();
        if (blob) {
            CFArrayRef list = IOPSCopyPowerSourcesList(blob);
            if (list && CFArrayGetCount(list) > 0) {
                CFDictionaryRef desc = IOPSGetPowerSourceDescription(blob, CFArrayGetValueAtIndex(list, 0));
                if (desc) {
                    NSNumber *cur = (__bridge NSNumber *)CFDictionaryGetValue(desc, CFSTR(kIOPSCurrentCapacityKey));
                    NSNumber *max = (__bridge NSNumber *)CFDictionaryGetValue(desc, CFSTR(kIOPSMaxCapacityKey));
                    NSNumber *chg = (__bridge NSNumber *)CFDictionaryGetValue(desc, CFSTR(kIOPSIsChargingKey));
                    if ([cur isKindOfClass:[NSNumber class]] && [max isKindOfClass:[NSNumber class]]) {
                        m.percent = opd2404_clamp_percent(cur.intValue, max.intValue);
                    }
                    if ([chg isKindOfClass:[NSNumber class]]) {
                        m.is_charging = chg.boolValue;
                    }
                }
            }
            if (list) CFRelease(list);
            CFRelease(blob);
        }
    }
    return m;
}

static PadCpuTicks PadReadCpuTicks(void) {
    PadCpuTicks ticks;
    memset(&ticks, 0, sizeof(ticks));
    host_cpu_load_info_data_t info;
    mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
    mach_port_t host = mach_host_self();
    if (host_statistics(host, HOST_CPU_LOAD_INFO, (host_info_t)&info, &count) == KERN_SUCCESS) {
        ticks.user = info.cpu_ticks[CPU_STATE_USER];
        ticks.system = info.cpu_ticks[CPU_STATE_SYSTEM];
        ticks.idle = info.cpu_ticks[CPU_STATE_IDLE];
        ticks.nice = info.cpu_ticks[CPU_STATE_NICE];
        ticks.valid = true;
    }
    mach_port_deallocate(mach_task_self(), host);
    return ticks;
}


static NSString *PadThermalLabel(void) {
    switch ([NSProcessInfo processInfo].thermalState) {
        case NSProcessInfoThermalStateFair:
            return PadL(@"偏暖", @"Fair");
        case NSProcessInfoThermalStateSerious:
            return PadL(@"较热", @"Serious");
        case NSProcessInfoThermalStateCritical:
            return PadL(@"过热", @"Critical");
        case NSProcessInfoThermalStateNominal:
        default:
            return PadL(@"正常", @"Nominal");
    }
}

static NSString *PadBatterySummaryText(const PadBatteryMetrics *m) {
    if (!m || m->percent < 0) return nil;
    PadBatteryDerived d = opd2404_derive_battery(m);
    NSMutableArray<NSString *> *parts = [NSMutableArray array];

    if (m->fully_charged && m->external_power) {
        [parts addObject:[NSString stringWithFormat:PadL(@"电量 %d%% · 已充满", @"Battery %d%% · Full"), m->percent]];
    } else if (m->is_charging) {
        if (d.fast_charge) {
            [parts addObject:[NSString stringWithFormat:PadL(@"电量 %d%% · 快充中", @"Battery %d%% · Fast Charging"), m->percent]];
        } else {
            [parts addObject:[NSString stringWithFormat:PadL(@"电量 %d%% · 充电中", @"Battery %d%% · Charging"), m->percent]];
        }
    } else {
        [parts addObject:[NSString stringWithFormat:PadL(@"电量 %d%%", @"Battery %d%%"), m->percent]];
    }

    if (d.power_deci_w > 0) {
        NSString *sign = m->is_charging ? @"+" : @"-";
        [parts addObject:[NSString stringWithFormat:@"%@%.1f W", sign, d.power_deci_w / 10.0]];
    }
    if (d.valid_temp) {
        [parts addObject:[NSString stringWithFormat:@"%.1f°C", d.temp_deci_c / 10.0]];
    }
    return [parts componentsJoinedByString:@" · "];
}

static PadChargerDetail PadReadChargerDetail(void) {
    PadChargerDetail out;
    memset(&out, 0, sizeof(out));
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOPMPowerSource"));
    if (svc == IO_OBJECT_NULL) return out;
    CFMutableDictionaryRef props = NULL;
    if (IORegistryEntryCreateCFProperties(svc, &props, kCFAllocatorDefault, 0) == KERN_SUCCESS && props) {
        NSDictionary *dict = CFBridgingRelease(props);
        NSDictionary *cc = [dict[@"CaihongCharger"] isKindOfClass:[NSDictionary class]] ? dict[@"CaihongCharger"] : nil;
        if (cc) {
            NSNumber *mode = [cc[@"Mode"] isKindOfClass:[NSNumber class]] ? cc[@"Mode"] : nil;
            NSNumber *fastEn = [cc[@"FastChargeEnabled"] isKindOfClass:[NSNumber class]] ? cc[@"FastChargeEnabled"] : nil;
            NSNumber *thermSusp = [cc[@"ThermalSuspended"] isKindOfClass:[NSNumber class]] ? cc[@"ThermalSuspended"] : nil;
            NSNumber *usbMv = [cc[@"UsbVoltageMV"] isKindOfClass:[NSNumber class]] ? cc[@"UsbVoltageMV"] : nil;
            NSNumber *usbMa = [cc[@"UsbCurrentMA"] isKindOfClass:[NSNumber class]] ? cc[@"UsbCurrentMA"] : nil;
            NSNumber *pumpMv = [cc[@"PumpVbusMV"] isKindOfClass:[NSNumber class]] ? cc[@"PumpVbusMV"] : nil;
            NSNumber *pumpMa = [cc[@"PumpIbusMA"] isKindOfClass:[NSNumber class]] ? cc[@"PumpIbusMA"] : nil;
            NSNumber *ratedW = [cc[@"AdapterRatedWatts"] isKindOfClass:[NSNumber class]] ? cc[@"AdapterRatedWatts"] : nil;
            if (mode) out.protocol = opd2404_charger_protocol_from_mode(mode.intValue);
            out.fast_charge_enabled = fastEn ? fastEn.boolValue : NO;
            out.thermal_suspended = thermSusp ? thermSusp.boolValue : NO;
            if (pumpMv && pumpMv.intValue > 0) out.usb_voltage_mv = pumpMv.intValue;
            else if (usbMv) out.usb_voltage_mv = usbMv.intValue;
            if (pumpMa && pumpMa.intValue > 0) out.usb_current_ma = pumpMa.intValue;
            else if (usbMa) out.usb_current_ma = usbMa.intValue;
            if (ratedW && ratedW.intValue > 0) out.adapter_watts = ratedW.intValue;
            out.valid = (out.protocol != PAD_CHG_PROTO_NONE || out.usb_voltage_mv > 0 || out.thermal_suspended);
        }
        NSDictionary *ad = [dict[@"AdapterDetails"] isKindOfClass:[NSDictionary class]] ? dict[@"AdapterDetails"] : nil;
        if (ad) {
            NSNumber *watts = [ad[@"Watts"] isKindOfClass:[NSNumber class]] ? ad[@"Watts"] : nil;
            NSNumber *adMv = [ad[@"AdapterVoltage"] isKindOfClass:[NSNumber class]] ? ad[@"AdapterVoltage"] : nil;
            NSNumber *adMa = [ad[@"Current"] isKindOfClass:[NSNumber class]] ? ad[@"Current"] : nil;
            if (watts && watts.intValue > 0 && out.adapter_watts <= 0) out.adapter_watts = watts.intValue;
            if (out.usb_voltage_mv <= 0 && adMv && adMv.intValue > 0) out.usb_voltage_mv = adMv.intValue;
            if (out.usb_current_ma <= 0 && adMa && adMa.intValue > 0) out.usb_current_ma = adMa.intValue;
            if (out.adapter_watts > 0 || out.usb_voltage_mv > 0) out.valid = true;
        }
    }
    IOObjectRelease(svc);
    return out;
}

static NSString *PadChargerSummaryText(const PadBatteryMetrics *m, const PadChargerDetail *chg) {
    if (!m || !m->external_power || !chg || !chg->valid) return nil;
    NSMutableArray<NSString *> *parts = [NSMutableArray array];
    const char *protoLabel = opd2404_charger_protocol_label(chg->protocol, PadPrefersChinese());
    [parts addObject:[NSString stringWithUTF8String:protoLabel]];

    if (chg->usb_voltage_mv > 0 && chg->usb_current_ma > 0) {
        [parts addObject:[NSString stringWithFormat:@"%.1fV %.2fA",
                          chg->usb_voltage_mv / 1000.0, chg->usb_current_ma / 1000.0]];
    } else if (chg->adapter_watts > 0) {
        [parts addObject:[NSString stringWithFormat:@"%d W", chg->adapter_watts]];
    }

    if (chg->thermal_suspended) {
        [parts addObject:PadL(@"温控暂停充电", @"Thermal Hold")];
    } else if (opd2404_charger_is_bypass_or_hold(m, chg)) {
        [parts addObject:PadL(@"旁路直供", @"Bypass Power")];
    }
    return [NSString stringWithFormat:PadL(@"充电协议：%@", @"Charger: %@"),
                                      [parts componentsJoinedByString:@" · "]];
}


static BOOL PadOskFocusModeEnabled(void);

/* 触控键盘发布实际可见性及进程号，进程退出后不沿用旧状态。 */
static BOOL PadOskVisible(void) {
    if (PadOskFocusModeEnabled() && access(PAD_TOUCH_IME_PATH, F_OK) == 0) {
        static int visToken = -1;
        static dispatch_once_t visTokenOnce;
        dispatch_once(&visTokenOnce, ^{
            int tok = -1;
            if (notify_register_check("org.opd2404.touchkeyboard.visible", &tok) == NOTIFY_STATUS_OK) {
                visToken = tok;
            }
        });
        uint64_t value = 0;
        if (visToken >= 0 && notify_get_state(visToken, &value) == NOTIFY_STATUS_OK && (value & 1u)) {
            NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:(pid_t)(value >> 1)];
            if ([app.bundleIdentifier isEqualToString:@"org.opd2404.inputmethod.touchkeyboard"]) return YES;
        }
        return NO;
    }
    static Boolean (*isEnabled)(void);
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        void *ua = dlopen("/System/Library/PrivateFrameworks/UniversalAccess.framework/Frameworks/UniversalAccessCore.framework/UniversalAccessCore",
                          RTLD_LAZY | RTLD_LOCAL);
        if (ua) isEnabled = (Boolean (*)(void))dlsym(ua, "UAVirtualKeyboardIsEnabled");
    });
    CFPreferencesAppSynchronize(CFSTR("com.apple.universalaccess"));
    return isEnabled && isEnabled();
}

static double gOskPrefsLastSyncSec = 0.0;
static double gRotatePrefsLastSyncSec = 0.0;

static void PadInvalidateExternalPrefsSyncCache(void) {
    gOskPrefsLastSyncSec = 0.0;
    gRotatePrefsLastSyncSec = 0.0;
}

static void PadSyncPrefsDomainIfStale(CFStringRef domain, double *lastSyncSec, double minIntervalSec) {
    double now = CaihongMonotonicSeconds();
    if (*lastSyncSec <= 0.0 || (now - *lastSyncSec) >= minIntervalSec) {
        CFPreferencesAppSynchronize(domain);
        *lastSyncSec = now;
    }
}

static BOOL PadOskFocusModeEnabled(void) {
    PadSyncPrefsDomainIfStale(CFSTR(OPD2404_OSK_PREFS_DOMAIN), &gOskPrefsLastSyncSec, 2.0);
    id val = CFBridgingRelease(CFPreferencesCopyAppValue(CFSTR(OPD2404_OSK_PREFS_MODE_KEY),
                                                         CFSTR(OPD2404_OSK_PREFS_DOMAIN)));
    if ([val isKindOfClass:[NSString class]]) {
        return [(NSString *)val isEqualToString:@"focus"] || [(NSString *)val isEqualToString:@"on-demand"];
    }
    /* 已安装原生触控输入法时默认按需随输入框焦点自动升降 */
    return (access(PAD_TOUCH_IME_PATH, F_OK) == 0);
}

static BOOL PadSetOskFocusModeEnabled(BOOL focusMode) {
    CFPreferencesSetAppValue(CFSTR(OPD2404_OSK_PREFS_MODE_KEY),
                             focusMode ? CFSTR("focus") : CFSTR("always"),
                             CFSTR(OPD2404_OSK_PREFS_DOMAIN));
    if (!focusMode) {
        /* 切回系统虚拟键盘时默认立即启用并记忆开启意图 */
        CFPreferencesSetAppValue(CFSTR(OPD2404_OSK_PREFS_SYS_DESIRED_KEY),
                                 kCFBooleanTrue,
                                 CFSTR(OPD2404_OSK_PREFS_DOMAIN));
    }
    BOOL ok = CFPreferencesAppSynchronize(CFSTR(OPD2404_OSK_PREFS_DOMAIN)) &&
              notify_post(OPD2404_OSK_NOTIFY_NAME) == NOTIFY_STATUS_OK;
    gOskPrefsLastSyncSec = CaihongMonotonicSeconds();
    return ok;
}

static NSString *PadReadOskLayoutMode(void) {
    PadSyncPrefsDomainIfStale(CFSTR(OPD2404_OSK_PREFS_DOMAIN), &gOskPrefsLastSyncSec, 2.0);
    id raw = CFBridgingRelease(CFPreferencesCopyAppValue(CFSTR(OPD2404_OSK_PREFS_LAYOUT_KEY),
                                                         CFSTR(OPD2404_OSK_PREFS_DOMAIN)));
    if ([raw isKindOfClass:[NSString class]] && ((NSString *)raw).length > 0) {
        const char *norm = opd2404_companion_normalize_osk_layout(((NSString *)raw).UTF8String);
        return [NSString stringWithUTF8String:norm];
    }
    NSString *legacy = [[NSUserDefaults standardUserDefaults] stringForKey:@OPD2404_COMPANION_PREF_OSK_LAYOUT];
    if (legacy.length > 0) {
        const char *norm = opd2404_companion_normalize_osk_layout(legacy.UTF8String);
        CFPreferencesSetAppValue(CFSTR(OPD2404_OSK_PREFS_LAYOUT_KEY),
                                 strcmp(norm, "floating") == 0 ? CFSTR("floating") : CFSTR("docked"),
                                 CFSTR(OPD2404_OSK_PREFS_DOMAIN));
        CFPreferencesAppSynchronize(CFSTR(OPD2404_OSK_PREFS_DOMAIN));
        gOskPrefsLastSyncSec = CaihongMonotonicSeconds();
        return [NSString stringWithUTF8String:norm];
    }
    return @"docked";
}

static NSString *PadWriteOskLayoutMode(NSString *modeKey) {
    const char *norm = opd2404_companion_normalize_osk_layout(modeKey.UTF8String);
    NSString *normalized = [NSString stringWithUTF8String:norm];
    CFPreferencesSetAppValue(CFSTR(OPD2404_OSK_PREFS_LAYOUT_KEY),
                             strcmp(norm, "floating") == 0 ? CFSTR("floating") : CFSTR("docked"),
                             CFSTR(OPD2404_OSK_PREFS_DOMAIN));
    CFPreferencesAppSynchronize(CFSTR(OPD2404_OSK_PREFS_DOMAIN));
    gOskPrefsLastSyncSec = CaihongMonotonicSeconds();
    [[NSUserDefaults standardUserDefaults] setObject:normalized forKey:@OPD2404_COMPANION_PREF_OSK_LAYOUT];
    notify_post(OPD2404_OSK_NOTIFY_NAME);
    return normalized;
}

static BOOL PadAutoRotateIsLocked(void) {
    PadSyncPrefsDomainIfStale(CFSTR(OPD2404_ROTATE_PREFS_DOMAIN), &gRotatePrefsLastSyncSec, 2.0);
    Boolean valid = false;
    Boolean locked = CFPreferencesGetAppBooleanValue(CFSTR(OPD2404_ROTATE_PREFS_KEY),
                                                     CFSTR(OPD2404_ROTATE_PREFS_DOMAIN), &valid);
    /* 与 pad-rotated 保持一致：未显式解锁前默认锁定横屏，避免脱离键盘时误转竖屏 */
    return !valid || locked;
}

static int PadAutoRotateLockedDegrees(void) {
    PadSyncPrefsDomainIfStale(CFSTR(OPD2404_ROTATE_PREFS_DOMAIN), &gRotatePrefsLastSyncSec, 2.0);
    Boolean valid = false;
    CFIndex deg = CFPreferencesGetAppIntegerValue(CFSTR(OPD2404_ROTATE_PREFS_DEGREES_KEY),
                                                  CFSTR(OPD2404_ROTATE_PREFS_DOMAIN), &valid);
    if (valid && opd2404_rotate_deg_is_valid((int)deg)) {
        return (int)deg;
    }
    return -1;
}

static int PadCurrentBuiltinRotationDegrees(void) {
    CGDirectDisplayID ids[16];
    uint32_t count = 0;
    CGDirectDisplayID target = kCGNullDirectDisplay;
    if (CGGetOnlineDisplayList(16, ids, &count) == kCGErrorSuccess) {
        for (uint32_t i = 0; i < count; ++i) {
            if (CGDisplayIsBuiltin(ids[i])) {
                target = ids[i];
                break;
            }
        }
    }
    if (target == kCGNullDirectDisplay) target = CGMainDisplayID();
    int deg = (((int)(CGDisplayRotation(target) + 0.5)) % 360 + 360) % 360;
    return opd2404_rotate_deg_is_valid(deg) ? deg : 0;
}

static BOOL PadHasSignedInICloudAccount(void) {
    NSString *plistPath = [NSHomeDirectory() stringByAppendingPathComponent:
                           @"Library/Preferences/MobileMeAccounts.plist"];
    NSDictionary *dict = [NSDictionary dictionaryWithContentsOfFile:plistPath];
    if (![dict isKindOfClass:[NSDictionary class]]) return NO;
    NSArray *accounts = dict[@"Accounts"];
    if (![accounts isKindOfClass:[NSArray class]]) return NO;
    for (id item in accounts) {
        if (![item isKindOfClass:[NSDictionary class]]) continue;
        NSString *accountId = item[@"AccountID"];
        NSNumber *loggedIn = item[@"LoggedIn"];
        BOOL hasId = [accountId isKindOfClass:[NSString class]] && accountId.length > 0;
        BOOL isActive = (loggedIn == nil) || ![loggedIn respondsToSelector:@selector(boolValue)] || loggedIn.boolValue;
        if (hasId && isActive) return YES;
    }
    return NO;
}

static NSString *PadRunLaunchctlCapture(NSArray<NSString *> *args, int *outStatus) {
    NSTask *task = [[NSTask alloc] init];
    task.launchPath = @"/bin/launchctl";
    task.arguments = args;
    NSPipe *pipe = [NSPipe pipe];
    task.standardOutput = pipe;
    task.standardError = [NSFileHandle fileHandleWithNullDevice];
    @try {
        [task launch];
    } @catch (NSException *ex) {
        (void)ex;
        if (outStatus) *outStatus = -1;
        return @"";
    }
    NSData *data = [pipe.fileHandleForReading readDataToEndOfFile];
    [task waitUntilExit];
    if (outStatus) *outStatus = task.terminationStatus;
    return data.length > 0 ? ([[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] ?: @"") : @"";
}

/* Issue #35: 未登录 iCloud 时可逆禁用 4 个会循环崩溃的同步代理，登录后自动恢复。 */
static void PadReconcileICloudSyncAgents(void) {
    static NSArray<NSString *> *kAgents = nil;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        kAgents = @[
            @"com.apple.SafariBookmarksSyncAgent",
            @"com.apple.guidedbrowsingd",
            @"com.apple.AuthenticationServicesCore.AuthenticationServicesAgent",
            @"com.apple.Safari.PasswordBreachAgent",
        ];
    });
    NSString *domain = [NSString stringWithFormat:@"gui/%u", (unsigned)getuid()];
    int status = -1;
    NSString *disabledDump = PadRunLaunchctlCapture(@[@"print-disabled", domain], &status);
    if (status != 0) return;
    BOOL signedIn = PadHasSignedInICloudAccount();
    for (NSString *label in kAgents) {
        NSString *needleTrue = [NSString stringWithFormat:@"\"%@\" => disabled", label];
        NSString *needleAlt = [NSString stringWithFormat:@"\"%@\" => true", label];
        BOOL currentlyDisabled = [disabledDump containsString:needleTrue] ||
                                 [disabledDump containsString:needleAlt];
        NSString *target = [NSString stringWithFormat:@"%@/%@", domain, label];
        if (!signedIn && !currentlyDisabled) {
            (void)PadRunLaunchctlCapture(@[@"disable", target], NULL);
        } else if (signedIn && currentlyDisabled) {
            (void)PadRunLaunchctlCapture(@[@"enable", target], NULL);
        }
    }
}

/* PR #19 老用户一次性自动迁移：仅在键值缺失时补写 Dock 四向三指手势与触控板三指偏好，不覆盖用户显式设置。 */
static void PadMigrateDockThreeFingerGesturesOnce(void) {
    NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
    if ([defaults boolForKey:@"DockThreeFingerGesturesMigratedV1"]) return;

    BOOL dockUpdated = NO;
    CFStringRef dockDomain = CFSTR("com.apple.dock");
    CFStringRef dockKeys[] = {
        CFSTR("showMissionControlGestureEnabled"),
        CFSTR("showAppExposeGestureEnabled"),
        CFSTR("showDesktopGestureEnabled"),
        CFSTR("showLaunchpadGestureEnabled"),
    };
    CFPreferencesAppSynchronize(dockDomain);
    for (size_t i = 0; i < sizeof(dockKeys) / sizeof(dockKeys[0]); ++i) {
        id cur = CFBridgingRelease(CFPreferencesCopyAppValue(dockKeys[i], dockDomain));
        if (!cur) {
            CFPreferencesSetAppValue(dockKeys[i], kCFBooleanTrue, dockDomain);
            dockUpdated = YES;
        }
    }
    if (dockUpdated) {
        CFPreferencesAppSynchronize(dockDomain);
    }

    CFStringRef tpDomains[] = {
        CFSTR("com.apple.AppleMultitouchTrackpad"),
        CFSTR("com.apple.driver.AppleBluetoothMultitouch.trackpad"),
    };
    CFStringRef tpKeys[] = {
        CFSTR("TrackpadThreeFingerHorizSwipeGesture"),
        CFSTR("TrackpadThreeFingerVertSwipeGesture"),
    };
    int two = 2;
    CFNumberRef twoNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &two);
    if (twoNum) {
        for (size_t d = 0; d < sizeof(tpDomains) / sizeof(tpDomains[0]); ++d) {
            BOOL tpUpdated = NO;
            CFPreferencesAppSynchronize(tpDomains[d]);
            for (size_t k = 0; k < sizeof(tpKeys) / sizeof(tpKeys[0]); ++k) {
                id cur = CFBridgingRelease(CFPreferencesCopyAppValue(tpKeys[k], tpDomains[d]));
                if (!cur) {
                    CFPreferencesSetAppValue(tpKeys[k], twoNum, tpDomains[d]);
                    tpUpdated = YES;
                }
            }
            if (tpUpdated) CFPreferencesAppSynchronize(tpDomains[d]);
        }
        CFRelease(twoNum);
    }

    [defaults setBool:YES forKey:@"DockThreeFingerGesturesMigratedV1"];
    if (dockUpdated) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            NSTask *killDock = [[NSTask alloc] init];
            killDock.executableURL = [NSURL fileURLWithPath:@"/usr/bin/killall"];
            killDock.arguments = @[@"Dock"];
            [killDock launchAndReturnError:nil];
        });
    }
}

static int64_t PadMonotonicNowMs(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static void PadTerminateTaskWithGrace(NSTask *task, dispatch_semaphore_t exitSem) {
    if (!task) return;
    if (task.isRunning) {
        [task terminate];
        if (dispatch_semaphore_wait(exitSem,
                                    dispatch_time(DISPATCH_TIME_NOW, (int64_t)(500 * NSEC_PER_MSEC))) != 0) {
            pid_t pid = task.processIdentifier;
            if (pid > 0 && task.isRunning) {
                kill(pid, SIGKILL);
                (void)dispatch_semaphore_wait(exitSem,
                                              dispatch_time(DISPATCH_TIME_NOW, (int64_t)(500 * NSEC_PER_MSEC)));
            }
        }
    }
}

/*
 * 带单调时钟超时与有界流式扫描的子进程执行器（防止管道满死锁或内存膨胀）。
 * 仅当子进程正常读取至 EOF（如需扫描）且以退出码 0 正常结束时返回 YES。
 */
static BOOL PadRunBoundedTaskScan(NSString *execPath,
                                  NSArray<NSString *> *args,
                                  int64_t timeoutMs,
                                  size_t maxScanBytes,
                                  const char *needle,
                                  BOOL *outMatched) {
    if (outMatched) *outMatched = NO;
    if (execPath.length == 0 || timeoutMs <= 0) return NO;
    if (access(execPath.fileSystemRepresentation, X_OK) != 0) return NO;

    NSTask *task = [[NSTask alloc] init];
    task.executableURL = [NSURL fileURLWithPath:execPath];
    task.arguments = args ?: @[];
    task.standardError = [NSFileHandle fileHandleWithNullDevice];

    NSPipe *pipe = nil;
    if (needle != NULL && needle[0] != '\0') {
        pipe = [NSPipe pipe];
        task.standardOutput = pipe;
    } else {
        task.standardOutput = [NSFileHandle fileHandleWithNullDevice];
    }

    dispatch_semaphore_t exitSem = dispatch_semaphore_create(0);
    task.terminationHandler = ^(NSTask *terminatedTask) {
        (void)terminatedTask;
        dispatch_semaphore_signal(exitSem);
    };

    NSError *launchErr = nil;
    if (![task launchAndReturnError:&launchErr]) {
        task.terminationHandler = nil;
        return NO;
    }
    if (pipe) {
        (void)[pipe.fileHandleForWriting closeAndReturnError:nil];
    }

    const int64_t deadlineMs = PadMonotonicNowMs() + timeoutMs;
    BOOL matched = NO;

    if (pipe) {
        int fd = pipe.fileHandleForReading.fileDescriptor;
        if (fd < 0) {
            PadTerminateTaskWithGrace(task, exitSem);
            return NO;
        }
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0) {
            (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        }

        const size_t needleLen = strlen(needle);
        const size_t overlapCap = (needleLen > 1) ? (needleLen - 1) : 0;
        if (overlapCap > 256) {
            (void)[pipe.fileHandleForReading closeAndReturnError:nil];
            PadTerminateTaskWithGrace(task, exitSem);
            return NO;
        }

        char buf[8192 + 256];
        size_t carryLen = 0;
        size_t totalBytes = 0;
        BOOL eofReached = NO;
        BOOL failed = NO;

        for (;;) {
            int64_t remMs = deadlineMs - PadMonotonicNowMs();
            if (remMs <= 0) {
                failed = YES;
                break;
            }
            int pollMs = (remMs > 1000) ? 1000 : (int)remMs;
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLIN;
            pfd.revents = 0;

            int prc = poll(&pfd, 1, pollMs);
            if (prc < 0) {
                if (errno == EINTR) continue;
                failed = YES;
                break;
            }
            if (prc == 0) continue;

            if (pfd.revents & (POLLIN | POLLHUP)) {
                ssize_t n = read(fd, buf + carryLen, 8192);
                if (n < 0) {
                    if (errno == EINTR || errno == EAGAIN) continue;
                    failed = YES;
                    break;
                }
                if (n == 0) {
                    eofReached = YES;
                    break;
                }
                size_t chunk = (size_t)n;
                if (maxScanBytes > 0 && chunk > maxScanBytes - totalBytes) {
                    failed = YES;
                    break;
                }
                totalBytes += chunk;

                size_t avail = carryLen + chunk;
                if (!matched && avail >= needleLen) {
                    if (memmem(buf, avail, needle, needleLen) != NULL) {
                        matched = YES;
                    }
                }
                size_t keep = (overlapCap > 0) ? ((avail < overlapCap) ? avail : overlapCap) : 0;
                if (keep > 0) {
                    memmove(buf, buf + avail - keep, keep);
                }
                carryLen = keep;
            } else if (pfd.revents & (POLLERR | POLLNVAL)) {
                failed = YES;
                break;
            }
        }

        (void)[pipe.fileHandleForReading closeAndReturnError:nil];
        if (failed || !eofReached) {
            PadTerminateTaskWithGrace(task, exitSem);
            return NO;
        }
    }

    int64_t waitRemMs = deadlineMs - PadMonotonicNowMs();
    dispatch_time_t waitUntil = (waitRemMs > 0)
        ? dispatch_time(DISPATCH_TIME_NOW, waitRemMs * (int64_t)NSEC_PER_MSEC)
        : DISPATCH_TIME_NOW;
    if (dispatch_semaphore_wait(exitSem, waitUntil) != 0) {
        PadTerminateTaskWithGrace(task, exitSem);
        return NO;
    }

    if (task.terminationReason != NSTaskTerminationReasonExit || task.terminationStatus != 0) {
        return NO;
    }
    if (outMatched) *outMatched = matched;
    return YES;
}

/* 校验缓存根目录是否属于白名单（~/Library/Caches 或 Darwin 用户临时缓存目录），显式拒绝跨应用容器路径。 */
static BOOL PadIsAllowedCacheRootPath(NSString *cacheRoot, BOOL *outIsDarwinTemp) {
    if (outIsDarwinTemp) *outIsDarwinTemp = NO;
    if (cacheRoot.length <= 1 || ![cacheRoot hasPrefix:@"/"]) return NO;
    if ([cacheRoot containsString:@"/../"] || [cacheRoot hasSuffix:@"/.."]) return NO;
    if ([cacheRoot containsString:@"/Library/Containers/"] ||
        [cacheRoot containsString:@"/Library/Group Containers/"]) {
        return NO;
    }
    if ([cacheRoot hasSuffix:@"/Library/Caches"] &&
        ![cacheRoot isEqualToString:@"/Library/Caches"]) {
        return YES;
    }
    if ([cacheRoot hasPrefix:@"/private/var/folders/"] || [cacheRoot hasPrefix:@"/var/folders/"]) {
        if (outIsDarwinTemp) *outIsDarwinTemp = YES;
        return YES;
    }
    return NO;
}

/* 逐级 lstat 校验目标子目录：每一级均为真实目录（S_ISDIR）且非符号链接，拒绝路径穿越。 */
static NSString *PadResolveVerifiedSubdir(NSString *baseDir,
                                          NSArray<NSString *> *components,
                                          BOOL *outExists) {
    if (outExists) *outExists = NO;
    if (baseDir.length <= 1 || ![baseDir hasPrefix:@"/"] || components.count == 0) {
        return nil;
    }

    struct stat st;
    if (lstat(baseDir.fileSystemRepresentation, &st) != 0) {
        if (outExists) *outExists = (errno != ENOENT);
        return nil;
    }
    if (!S_ISDIR(st.st_mode)) {
        if (outExists) *outExists = YES;
        return nil;
    }

    NSString *cur = baseDir;
    for (NSString *comp in components) {
        if (comp.length == 0 ||
            [comp containsString:@"/"] ||
            [comp isEqualToString:@"."] ||
            [comp isEqualToString:@".."]) {
            if (outExists) *outExists = YES;
            return nil;
        }
        cur = [cur stringByAppendingPathComponent:comp];
        if (lstat(cur.fileSystemRepresentation, &st) != 0) {
            if (outExists) *outExists = (errno != ENOENT);
            return nil;
        }
        if (!S_ISDIR(st.st_mode)) {
            if (outExists) *outExists = YES;
            return nil;
        }
    }

    if (outExists) *outExists = YES;
    return cur;
}

/* 解析并逐级校验当前用户的 Darwin 临时缓存目录（/var/folders/... 或 /private/var/folders/...，且属主为当前 UID）。 */
static NSString *PadResolveDarwinUserCacheDir(BOOL *outExists) {
    if (outExists) *outExists = NO;
    char rawBuf[PATH_MAX];
    size_t len = confstr(_CS_DARWIN_USER_CACHE_DIR, rawBuf, sizeof(rawBuf));
    if (len == 0 || len >= sizeof(rawBuf)) {
        return nil;
    }

    size_t slen = strlen(rawBuf);
    while (slen > 1 && rawBuf[slen - 1] == '/') {
        rawBuf[--slen] = '\0';
    }
    NSString *rawPath = [NSString stringWithUTF8String:rawBuf];
    if (rawPath.length == 0 || [rawPath containsString:@".."]) {
        return nil;
    }

    NSString *relTail = nil;
    if ([rawPath hasPrefix:@"/private/var/folders/"]) {
        relTail = [rawPath substringFromIndex:[@"/private/var/folders/" length]];
    } else if ([rawPath hasPrefix:@"/var/folders/"]) {
        relTail = [rawPath substringFromIndex:[@"/var/folders/" length]];
    } else {
        return nil;
    }
    if (relTail.length == 0) {
        return nil;
    }

    NSArray<NSString *> *parts = [relTail componentsSeparatedByString:@"/"];
    NSMutableArray<NSString *> *components = [NSMutableArray arrayWithCapacity:parts.count];
    for (NSString *part in parts) {
        if (part.length == 0 || [part isEqualToString:@"."] || [part isEqualToString:@".."]) {
            return nil;
        }
        [components addObject:part];
    }
    if (components.count == 0) {
        return nil;
    }

    BOOL exists = NO;
    NSString *verified = PadResolveVerifiedSubdir(@"/private/var/folders", components, &exists);
    if (outExists) *outExists = exists;
    if (!verified) {
        return nil;
    }

    struct stat st;
    if (lstat(verified.fileSystemRepresentation, &st) != 0) {
        if (outExists) *outExists = (errno != ENOENT);
        return nil;
    }
    if (!S_ISDIR(st.st_mode) || st.st_uid != getuid()) {
        return nil;
    }
    return verified;
}

static BOOL PadIsIgnorableCacheErrno(int errnum) {
    return (errnum == ENOENT || errnum == EPERM || errnum == EACCES);
}

static BOOL PadIsIgnorableCacheRemovalError(NSError *err) {
    if (!err) return NO;
    if ([err.domain isEqualToString:NSCocoaErrorDomain]) {
        if (err.code == NSFileNoSuchFileError ||
            err.code == NSFileWriteNoPermissionError ||
            err.code == NSFileReadNoPermissionError) {
            return YES;
        }
    } else if ([err.domain isEqualToString:NSPOSIXErrorDomain]) {
        if (err.code >= 0 && err.code <= INT_MAX && PadIsIgnorableCacheErrno((int)err.code)) {
            return YES;
        }
    }
    id underlying = err.userInfo[NSUnderlyingErrorKey];
    if ([underlying isKindOfClass:[NSError class]]) {
        NSError *uerr = (NSError *)underlying;
        if ([uerr.domain isEqualToString:NSPOSIXErrorDomain] &&
            uerr.code >= 0 && uerr.code <= INT_MAX &&
            PadIsIgnorableCacheErrno((int)uerr.code)) {
            return YES;
        }
    }
    return NO;
}

/* 仅清理已校验缓存根下指定单段 com.apple.* 瞬态缓存项（拒绝路径穿越与符号链接跳转；不存在或权限被拒按非致命跳过）。 */
static BOOL PadRemoveUserCacheEntry(NSString *cachesDir, NSString *entryName) {
    BOOL isDarwinTemp = NO;
    if (!PadIsAllowedCacheRootPath(cachesDir, &isDarwinTemp)) {
        return NO;
    }
    if (entryName.length == 0 ||
        [entryName containsString:@"/"] ||
        [entryName isEqualToString:@"."] ||
        [entryName isEqualToString:@".."] ||
        ![entryName hasPrefix:@"com.apple."]) {
        return NO;
    }

    struct stat cachesSt;
    if (lstat(cachesDir.fileSystemRepresentation, &cachesSt) != 0) {
        return PadIsIgnorableCacheErrno(errno);
    }
    if (!S_ISDIR(cachesSt.st_mode)) {
        return NO;
    }
    if (isDarwinTemp && cachesSt.st_uid != getuid()) {
        return NO;
    }

    NSString *target = [cachesDir stringByAppendingPathComponent:entryName];
    struct stat st;
    if (lstat(target.fileSystemRepresentation, &st) != 0) {
        return PadIsIgnorableCacheErrno(errno);
    }
    if (S_ISLNK(st.st_mode)) {
        return (unlink(target.fileSystemRepresentation) == 0 || PadIsIgnorableCacheErrno(errno));
    }

    NSFileManager *fm = [NSFileManager defaultManager];
    NSError *err = nil;
    if ([fm removeItemAtPath:target error:&err]) {
        return YES;
    }
    return PadIsIgnorableCacheRemovalError(err);
}

/*
 * 仅在前台 App Store 未运行时，向当前用户会话下 6 个商店地区配置后台守护进程发送温和 SIGTERM，
 * 由 launchd 按需以干净内存重新拉起，不触碰系统登录守护、正在运行的前台商店会话或活动下载上下文。
 */
static void PadRefreshAppStoreDaemonsOnce(void) {
    if ([NSRunningApplication runningApplicationsWithBundleIdentifier:@"com.apple.AppStore"].count > 0) {
        return;
    }
    static const char *const kStoreDaemons[] = {
        "appstoreagent",
        "appstorecomponentsd",
        "amsaccountsd",
        "amsengagementd",
        "commerce",
        "storeaccountd",
    };
    const uid_t myUid = getuid();
    const pid_t myPid = getpid();

    int bytesNeeded = proc_listpids(PROC_UID_ONLY, (uint32_t)myUid, NULL, 0);
    if (bytesNeeded <= 0) return;
    size_t count = (size_t)bytesNeeded / sizeof(pid_t) + 64u;
    if (count > 32768u) count = 32768u;
    pid_t *pids = (pid_t *)calloc(count, sizeof(pid_t));
    if (!pids) return;

    int filledBytes = proc_listpids(PROC_UID_ONLY, (uint32_t)myUid, pids, (int)(count * sizeof(pid_t)));
    if (filledBytes > 0) {
        size_t actual = (size_t)filledBytes / sizeof(pid_t);
        if (actual > count) actual = count;
        for (size_t i = 0; i < actual; ++i) {
            pid_t pid = pids[i];
            if (pid <= 1 || pid == myPid) continue;

            struct proc_bsdinfo bsdInfo;
            memset(&bsdInfo, 0, sizeof(bsdInfo));
            if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &bsdInfo, (int)sizeof(bsdInfo)) != (int)sizeof(bsdInfo)) {
                continue;
            }
            if (bsdInfo.pbi_uid != myUid) continue;

            char pathBuf[PROC_PIDPATHINFO_MAXSIZE];
            int pathLen = proc_pidpath(pid, pathBuf, (uint32_t)sizeof(pathBuf));
            if (pathLen <= 0 || (size_t)pathLen >= sizeof(pathBuf)) continue;
            pathBuf[pathLen] = '\0';

            if (strncmp(pathBuf, "/System/Library/", 16) != 0 &&
                strncmp(pathBuf, "/usr/libexec/", 13) != 0) {
                continue;
            }
            const char *slash = strrchr(pathBuf, '/');
            const char *base = slash ? (slash + 1) : pathBuf;
            if (base[0] == '\0') continue;

            for (size_t k = 0; k < sizeof(kStoreDaemons) / sizeof(kStoreDaemons[0]); ++k) {
                if (strcmp(base, kStoreDaemons[k]) == 0) {
                    (void)kill(pid, SIGTERM);
                    break;
                }
            }
        }
    }
    free(pids);
}

/*
 * 校验 DiskImageMounter 通过 LaunchServices 解析出的应用包路径位于
 * /System/Library/CoreServices/ 下、不含 /System/Library/coreos/ 且目录真实存在。
 */
static BOOL PadIsDiskImageMounterInCoreServices(void) {
    NSURL *url = [[NSWorkspace sharedWorkspace]
        URLForApplicationWithBundleIdentifier:@"com.apple.DiskImageMounter"];
    NSString *path = url.path;
    if (path.length == 0 ||
        ![path hasPrefix:@"/System/Library/CoreServices/"] ||
        [path containsString:@"/System/Library/coreos/"]) {
        return NO;
    }
    BOOL isDir = NO;
    return [[NSFileManager defaultManager] fileExistsAtPath:path isDirectory:&isDir] && isDir;
}

/*
 * 升级残留缓存一次性后台自愈：
 * 1) LaunchServicesCoreosHealedV3：延迟 20 秒避开登录高峰，仅对 /System/Library/CoreServices/ 下
 *    固定 5 个核心系统应用包定向执行轻量 lsregister -f 注册（杜绝全盘递归扫描风暴），复核
 *    DiskImageMounter 落于 CoreServices 后清理图标缓存并落盘标记；
 * 2) AppStoreRegionCacheHealedV3：若旧键 AppStoreRegionCacheHealedV2 已完成则直接迁移跳过；否则仅清理
 *    2 类已校验缓存根（~/Library/Caches 与 Darwin 用户临时缓存目录）下 9 项商店瞬态缓存（保留
 *    com.apple.appstoreagent 与 com.apple.storedownloadd 以保护活动下载数据库），并在前台 App Store
 *    未运行时温和刷新后台守护进程。
 */
static void PadHealUpgradeCachesOnce(void) {
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        static NSString *const kLsHealKey = @"LaunchServicesCoreosHealedV3";
        static NSString *const kAppStoreHealKey = @"AppStoreRegionCacheHealedV3";
        static NSString *const kAppStoreHealLegacyKey = @"AppStoreRegionCacheHealedV2";
        static NSString *const kLsRegisterPath =
            @"/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister";

        NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
        BOOL lsHealed = [defaults boolForKey:kLsHealKey];
        BOOL storeHealed = [defaults boolForKey:kAppStoreHealKey];
        if (!storeHealed && [defaults boolForKey:kAppStoreHealLegacyKey]) {
            [defaults setBool:YES forKey:kAppStoreHealKey];
            storeHealed = YES;
        }
        if (lsHealed && storeHealed) return;

        dispatch_queue_attr_t attr =
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
        dispatch_queue_t healQueue = dispatch_queue_create("org.opd2404.companion.upgrade-heal", attr);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(20 * NSEC_PER_SEC)), healQueue, ^{
            @autoreleasepool {
                NSUserDefaults *bgDefaults = [NSUserDefaults standardUserDefaults];
                NSString *homeDir = NSHomeDirectory();
                BOOL validHome = (homeDir.length > 1 && [homeDir hasPrefix:@"/"]);
                BOOL userCachesExists = NO;
                NSString *userCachesDir = validHome
                    ? PadResolveVerifiedSubdir(homeDir, @[ @"Library", @"Caches" ], &userCachesExists)
                    : nil;

                if (![bgDefaults boolForKey:kLsHealKey] || !PadIsDiskImageMounterInCoreServices()) {
                    NSArray<NSString *> *coreApps = @[
                        @"/System/Library/CoreServices/DiskImageMounter.app",
                        @"/System/Library/CoreServices/ArchiveUtility.app",
                        @"/System/Library/CoreServices/Installer.app",
                        @"/System/Library/CoreServices/CoreServicesUIAgent.app",
                        @"/System/Library/CoreServices/Finder.app",
                    ];
                    NSFileManager *fm = [NSFileManager defaultManager];
                    BOOL allTargetedOk = YES;
                    for (NSString *appPath in coreApps) {
                        BOOL isDir = NO;
                        if (![fm fileExistsAtPath:appPath isDirectory:&isDir] || !isDir) {
                            continue;
                        }
                        if (!PadRunBoundedTaskScan(kLsRegisterPath,
                                                   @[ @"-f", appPath ],
                                                   15000,
                                                   0,
                                                   NULL,
                                                   NULL)) {
                            allTargetedOk = NO;
                        }
                    }
                    if (allTargetedOk && PadIsDiskImageMounterInCoreServices()) {
                        if (userCachesDir.length > 0) {
                            (void)PadRemoveUserCacheEntry(userCachesDir, @"com.apple.iconservices.store");
                        }
                        [bgDefaults setBool:YES forKey:kLsHealKey];
                    }
                }

                if (![bgDefaults boolForKey:kAppStoreHealKey]) {
                    if ([bgDefaults boolForKey:kAppStoreHealLegacyKey]) {
                        [bgDefaults setBool:YES forKey:kAppStoreHealKey];
                    } else if (validHome) {
                        NSMutableArray<NSString *> *cacheRoots = [NSMutableArray array];
                        if (userCachesDir.length > 0) {
                            [cacheRoots addObject:userCachesDir];
                        }

                        BOOL darwinExists = NO;
                        NSString *darwinCaches = PadResolveDarwinUserCacheDir(&darwinExists);
                        if (darwinCaches.length > 0) {
                            [cacheRoots addObject:darwinCaches];
                        }

                        NSArray<NSString *> *storeCacheEntries = @[
                            @"com.apple.appstore",
                            @"com.apple.AppStore",
                            @"com.apple.appstorecomponentsd",
                            @"com.apple.amsaccountsd",
                            @"com.apple.amsengagementd",
                            @"com.apple.AppleMediaServices",
                            @"com.apple.commerce",
                            @"com.apple.storeaccountd",
                            @"com.apple.storeuid",
                        ];

                        BOOL allCleaned = YES;
                        for (NSString *rootDir in cacheRoots) {
                            for (NSString *entry in storeCacheEntries) {
                                if (!PadRemoveUserCacheEntry(rootDir, entry) &&
                                    !PadRemoveUserCacheEntry(rootDir, entry)) {
                                    allCleaned = NO;
                                }
                            }
                        }
                        PadRefreshAppStoreDaemonsOnce();
                        if (allCleaned) {
                            [bgDefaults setBool:YES forKey:kAppStoreHealKey];
                        }
                    }
                }
            }
        });
    });
}

static BOOL PadSetAutoRotateMode(BOOL locked, int lockedDegrees) {
    CFPreferencesSetAppValue(CFSTR(OPD2404_ROTATE_PREFS_KEY),
                             locked ? kCFBooleanTrue : kCFBooleanFalse,
                             CFSTR(OPD2404_ROTATE_PREFS_DOMAIN));
    if (locked && opd2404_rotate_deg_is_valid(lockedDegrees)) {
        CFNumberRef num = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &lockedDegrees);
        if (num) {
            CFPreferencesSetAppValue(CFSTR(OPD2404_ROTATE_PREFS_DEGREES_KEY), num,
                                     CFSTR(OPD2404_ROTATE_PREFS_DOMAIN));
            CFRelease(num);
        }
    } else {
        CFPreferencesSetAppValue(CFSTR(OPD2404_ROTATE_PREFS_DEGREES_KEY), NULL,
                                 CFSTR(OPD2404_ROTATE_PREFS_DOMAIN));
    }
    BOOL ok = CFPreferencesAppSynchronize(CFSTR(OPD2404_ROTATE_PREFS_DOMAIN)) &&
              notify_post(OPD2404_ROTATE_NOTIFY_NAME) == NOTIFY_STATUS_OK;
    gRotatePrefsLastSyncSec = CaihongMonotonicSeconds();
    return ok;
}

static void PadPostOskLayoutMode(NSString *modeKey) {
    if (!modeKey.length) return;
    NSArray<NSRunningApplication *> *running =
        [NSRunningApplication runningApplicationsWithBundleIdentifier:@"org.opd2404.inputmethod.touchkeyboard"];
    if (!running.count && access(PAD_OSK_BIN_PATH, X_OK) == 0) {
        NSString *presentArg = [modeKey isEqualToString:@"portrait"] ? @"docked" : modeKey;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            NSTask *task = [[NSTask alloc] init];
            task.executableURL = [NSURL fileURLWithPath:@PAD_OSK_BIN_PATH];
            task.arguments = @[@"--present", presentArg];
            [task launchAndReturnError:nil];
        });
        return;
    }
    uint64_t cmd = opd2404_osk_command_for_mode_key(modeKey.UTF8String);
    int token = -1;
    if (notify_register_check(OPD2404_OSK_MODE_NOTIFY_NAME, &token) == NOTIFY_STATUS_OK && token >= 0) {
        notify_set_state(token, cmd);
        notify_post(OPD2404_OSK_MODE_NOTIFY_NAME);
        notify_cancel(token);
    } else {
        notify_post(OPD2404_OSK_MODE_NOTIFY_NAME);
    }
}

static BOOL PadReadReopenWindowsPref(void) {
    CFPreferencesAppSynchronize(CFSTR(PAD_COMPANION_ID));
    CFTypeRef raw = CFPreferencesCopyAppValue(CFSTR(OPD2404_COMPANION_PREF_REOPEN_WINDOWS),
                                              CFSTR(PAD_COMPANION_ID));
    if (raw != NULL) {
        id obj = CFBridgingRelease(raw);
        return [obj respondsToSelector:@selector(boolValue)] ? ([obj boolValue] ? YES : NO) : NO;
    }
    return NO;
}

static void PadWriteReopenWindowsPref(BOOL reopenWindows) {
    CFPreferencesSetAppValue(CFSTR(OPD2404_COMPANION_PREF_REOPEN_WINDOWS),
                             reopenWindows ? kCFBooleanTrue : kCFBooleanFalse,
                             CFSTR(PAD_COMPANION_ID));
    CFPreferencesAppSynchronize(CFSTR(PAD_COMPANION_ID));
    [[NSUserDefaults standardUserDefaults] removeObjectForKey:@OPD2404_COMPANION_PREF_REOPEN_WINDOWS];
}

static void PadApplyReloginReopenPreference(BOOL reopenWindows) {
    CFBooleanRef flag = reopenWindows ? kCFBooleanTrue : kCFBooleanFalse;
    CFPreferencesSetValue(CFSTR("TALLogoutSavesState"),
                          flag,
                          CFSTR("com.apple.loginwindow"),
                          kCFPreferencesCurrentUser,
                          kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("LoginwindowLaunchesRelaunchApps"),
                          flag,
                          CFSTR("com.apple.loginwindow"),
                          kCFPreferencesCurrentUser,
                          kCFPreferencesAnyHost);
    CFPreferencesSynchronize(CFSTR("com.apple.loginwindow"),
                             kCFPreferencesCurrentUser,
                             kCFPreferencesAnyHost);
    if (!reopenWindows) {
        /* 同时清空 ByHost 域下的历史 TAL 重开列表，防止硬关机回退后残留旧应用记录 */
        CFPreferencesSetValue(CFSTR("TALAppsToRelaunchAtLogin"),
                              NULL,
                              CFSTR("com.apple.loginwindow"),
                              kCFPreferencesCurrentUser,
                              kCFPreferencesCurrentHost);
        CFPreferencesSynchronize(CFSTR("com.apple.loginwindow"),
                                 kCFPreferencesCurrentUser,
                                 kCFPreferencesCurrentHost);
    }
}

static NSArray<NSNumber *> *PadTerminateWindowlessCalendarIfNeeded(void) {
    PadLoadDynamicSymbols();
    if (!gCopyWindowListInfo || !gRectFromDict) return @[];
    NSArray<NSRunningApplication *> *apps =
        [NSRunningApplication runningApplicationsWithBundleIdentifier:@"com.apple.iCal"];
    if (!apps.count) return @[];
    /* 使用 kCGWindowListOptionAll | kCGWindowListExcludeDesktopElements（0 | 16）覆盖最小化及其他 Space，防止误杀 */
    NSArray *windows = CFBridgingRelease(gCopyWindowListInfo((1u << 4), 0u));
    if (![windows isKindOfClass:[NSArray class]]) return @[];
    NSMutableArray<NSNumber *> *pids = [NSMutableArray array];
    for (NSRunningApplication *app in apps) {
        if (app.terminated || app.isHidden) continue;
        pid_t pid = app.processIdentifier;
        BOOL hasVisibleWindow = NO;
        for (id entry in windows) {
            if (![entry isKindOfClass:[NSDictionary class]]) continue;
            NSDictionary *info = (NSDictionary *)entry;
            NSNumber *ownerPid = info[@"kCGWindowOwnerPID"];
            if (![ownerPid isKindOfClass:[NSNumber class]] || ownerPid.intValue != (int)pid) continue;
            NSNumber *layerNum = info[@"kCGWindowLayer"];
            NSDictionary *boundsDict = info[@"kCGWindowBounds"];
            CGRect bounds = CGRectZero;
            if ([boundsDict isKindOfClass:[NSDictionary class]] &&
                gRectFromDict((__bridge CFDictionaryRef)boundsDict, &bounds)) {
                int layer = [layerNum isKindOfClass:[NSNumber class]] ? layerNum.intValue : -1;
                if (opd2404_window_is_regular_visible(layer, bounds.size.width, bounds.size.height)) {
                    hasVisibleWindow = YES;
                    break;
                }
            }
        }
        if (opd2404_should_terminate_windowless_calendar(YES, hasVisibleWindow ? true : false)) {
            [app terminate];
            if (pid > 0) [pids addObject:@((int)pid)];
        }
    }
    return pids;
}

/* 在后台线程通过 POSIX kill(pid, 0) 实时等待无窗残留日历退出，绝不阻塞主线程 RunLoop */
static void PadWaitPidsExitBriefly(NSArray<NSNumber *> *pids) {
    if (!pids.count) return;
    for (int attempt = 0; attempt < 10; ++attempt) {
        BOOL allGone = YES;
        for (NSNumber *num in pids) {
            pid_t pid = (pid_t)num.intValue;
            if (pid <= 0) continue;
            if (kill(pid, 0) == 0 || errno != ESRCH) {
                allGone = NO;
                break;
            }
        }
        if (allGone) break;
        usleep(20000);
    }
}

static BOOL PadTriggerGracefulLoginwindowPower(BOOL powerOff) {
    NSTask *task = [[NSTask alloc] init];
    task.launchPath = @"/usr/bin/osascript";
    /* 使用 kAEShutDown (aevtshut) / kAERestart (aevtrest) 执行无二次弹窗优雅关机/重启 */
    NSString *script = powerOff
        ? @"tell application \"loginwindow\" to \u00abevent aevtshut\u00bb"
        : @"tell application \"loginwindow\" to \u00abevent aevtrest\u00bb";
    task.arguments = @[@"-e", script];
    task.standardOutput = [NSFileHandle fileHandleWithNullDevice];
    task.standardError = [NSFileHandle fileHandleWithNullDevice];
    @try {
        [task launch];
    } @catch (NSException *ex) {
        (void)ex;
        return NO;
    }
    for (int i = 0; i < 60 && task.isRunning; ++i) {
        usleep(50000);
    }
    if (task.isRunning) {
        [task terminate];
        return NO;
    }
    return task.terminationStatus == 0;
}

/* 滚动事件发送者分类缓存（16 槽环形缓存，避免每次滚轮都遍历 IORegistry） */
typedef struct {
    uint64_t sender_id;
    bool is_trackpad;
    bool used;
} PadSenderCacheEntry;

typedef struct {
    BOOL reverseMouse;
    BOOL reverseTrackpad;
    PadSenderCacheEntry cache[16];
    unsigned nextSlot;
    CFMachPortRef tapPort;
} PadScrollTapContext;

static BOOL PadLookupSenderIsTrackpad(PadScrollTapContext *ctx, uint64_t senderId,
                                      BOOL continuous, BOOL hasPhase) {
    if (senderId != 0) {
        for (unsigned i = 0; i < 16; ++i) {
            if (ctx->cache[i].used && ctx->cache[i].sender_id == senderId) {
                return ctx->cache[i].is_trackpad;
            }
        }
    }
    char accelBuf[64] = {0};
    char classBuf[64] = {0};
    if (senderId != 0) {
        io_service_t entry = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(senderId));
        if (entry != IO_OBJECT_NULL) {
            id accel = CFBridgingRelease(IORegistryEntrySearchCFProperty(
                entry, kIOServicePlane, CFSTR("HIDScrollAccelerationType"), kCFAllocatorDefault,
                kIORegistryIterateRecursively | kIORegistryIterateParents));
            if ([accel isKindOfClass:[NSString class]]) {
                strlcpy(accelBuf, [(NSString *)accel UTF8String], sizeof(accelBuf));
            }
            io_name_t cls = {0};
            if (IOObjectGetClass(entry, cls) == KERN_SUCCESS) {
                strlcpy(classBuf, cls, sizeof(classBuf));
            }
            IOObjectRelease(entry);
        }
    }
    bool isTrackpad = opd2404_classify_trackpad(accelBuf[0] ? accelBuf : NULL,
                                                classBuf[0] ? classBuf : NULL,
                                                continuous, hasPhase);
    if (senderId != 0) {
        unsigned slot = ctx->nextSlot % 16;
        ctx->nextSlot = (slot + 1) % 16;
        ctx->cache[slot].sender_id = senderId;
        ctx->cache[slot].is_trackpad = isTrackpad;
        ctx->cache[slot].used = true;
    }
    return isTrackpad;
}

static CGEventRef PadScrollEventTapCallback(CGEventTapProxy proxy, CGEventType type,
                                            CGEventRef event, void *refcon) {
    (void)proxy;
    PadScrollTapContext *ctx = (PadScrollTapContext *)refcon;
    if (!ctx) return event;
    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        if (ctx->tapPort) CGEventTapEnable(ctx->tapPort, true);
        return event;
    }
    if (type != kCGEventScrollWheel) return event;
    if (!ctx->reverseMouse && !ctx->reverseTrackpad) return event;

    uint64_t senderId = 0;
    const void *hid = NULL;
    if (gCopyHidEvent && gGetSenderID) {
        hid = gCopyHidEvent(event);
        if (hid) senderId = gGetSenderID(hid);
    }
    BOOL continuous = CGEventGetIntegerValueField(event, kCGScrollWheelEventIsContinuous) != 0;
    BOOL hasPhase = CGEventGetIntegerValueField(event, kCGScrollWheelEventScrollPhase) != 0 ||
                    CGEventGetIntegerValueField(event, kCGScrollWheelEventMomentumPhase) != 0;
    BOOL isTrackpad = PadLookupSenderIsTrackpad(ctx, senderId, continuous, hasPhase);

    if (opd2404_should_reverse_scroll(isTrackpad, ctx->reverseMouse, ctx->reverseTrackpad)) {
        int64_t d1 = CGEventGetIntegerValueField(event, kCGScrollWheelEventDeltaAxis1);
        int64_t d2 = CGEventGetIntegerValueField(event, kCGScrollWheelEventDeltaAxis2);
        double f1 = CGEventGetDoubleValueField(event, kCGScrollWheelEventFixedPtDeltaAxis1);
        double f2 = CGEventGetDoubleValueField(event, kCGScrollWheelEventFixedPtDeltaAxis2);
        int64_t p1 = CGEventGetIntegerValueField(event, kCGScrollWheelEventPointDeltaAxis1);
        int64_t p2 = CGEventGetIntegerValueField(event, kCGScrollWheelEventPointDeltaAxis2);

        CGEventSetIntegerValueField(event, kCGScrollWheelEventDeltaAxis1, -d1);
        CGEventSetIntegerValueField(event, kCGScrollWheelEventDeltaAxis2, -d2);
        CGEventSetDoubleValueField(event, kCGScrollWheelEventFixedPtDeltaAxis1, -f1);
        CGEventSetDoubleValueField(event, kCGScrollWheelEventFixedPtDeltaAxis2, -f2);
        CGEventSetIntegerValueField(event, kCGScrollWheelEventPointDeltaAxis1, -p1);
        CGEventSetIntegerValueField(event, kCGScrollWheelEventPointDeltaAxis2, -p2);

        if (hid && gGetHidFloat && gSetHidFloat) {
            const uint32_t kScrollX = (6u << 16) | 0u;
            const uint32_t kScrollY = (6u << 16) | 1u;
            gSetHidFloat(hid, kScrollX, -gGetHidFloat(hid, kScrollX));
            gSetHidFloat(hid, kScrollY, -gGetHidFloat(hid, kScrollY));
        }
    }
    if (hid) CFRelease(hid);
    return event;
}

static NSImage *PadCreateMenuBarIcon(void) {
    NSSize size = NSMakeSize(18.0, 18.0);
    NSImage *image = [NSImage imageWithSize:size flipped:NO drawingHandler:^BOOL(NSRect dstRect) {
        (void)dstRect;
        [[NSColor labelColor] setStroke];
        [[NSColor labelColor] setFill];

        // 极简平板外框
        NSBezierPath *frame = [NSBezierPath bezierPathWithRoundedRect:NSMakeRect(1.5, 3.0, 15.0, 12.0)
                                                              xRadius:2.2
                                                              yRadius:2.2];
        frame.lineWidth = 1.4;
        [frame stroke];

        // 中央双向切换箭头
        NSBezierPath *arrows = [NSBezierPath bezierPath];
        arrows.lineWidth = 1.3;
        arrows.lineCapStyle = NSLineCapStyleRound;
        arrows.lineJoinStyle = NSLineJoinStyleRound;

        [arrows moveToPoint:NSMakePoint(5.2, 10.6)];
        [arrows lineToPoint:NSMakePoint(12.6, 10.6)];
        [arrows lineToPoint:NSMakePoint(10.6, 12.3)];

        [arrows moveToPoint:NSMakePoint(12.8, 7.4)];
        [arrows lineToPoint:NSMakePoint(5.4, 7.4)];
        [arrows lineToPoint:NSMakePoint(7.4, 5.7)];
        [arrows stroke];

        return YES;
    }];
    image.template = YES;
    return image;
}

@interface PadCompanionController : NSObject <NSApplicationDelegate, NSPopoverDelegate, CaihongStatusPopoverDelegate, CaihongUpdateWindowDelegate>
@property (nonatomic, strong) NSStatusItem *statusItem;
@property (nonatomic, strong) NSPopover *popover;
@property (nonatomic, strong) CaihongStatusPopoverController *popoverController;
@property (nonatomic, strong) CaihongUpdateWindowController *updateWindowController;
@property (nonatomic, strong) CaihongOtaSnapshot *otaSnapshot;
@property (nonatomic, copy) NSString *otaPendingTag;
@property (nonatomic, assign) BOOL otaPendingPrerelease;
@property (nonatomic, assign) BOOL otaPendingForceReinstall;
@property (nonatomic, strong) CaihongMetricsCollector *metricsCollector;
@property (nonatomic, strong) CaihongMenuBarRenderer *barRenderer;
@property (nonatomic, copy) NSString *currentNextTarget;
@property (nonatomic, strong) NSTimer *liveTimer;
@property (nonatomic, assign) BOOL keepAwakeActive;
@property (nonatomic, assign) IOPMAssertionID keepAwakeAssertion;
@property (nonatomic, assign) BOOL showLiveTelemetry;
@property (nonatomic, assign) BOOL expandDetails;
@property (nonatomic, assign) int touchMode;
@property (nonatomic, assign) int pogoPalmMs;
@property (nonatomic, assign) BOOL touchWakeEnabled;
@property (nonatomic, assign) int perfProfile;
@property (nonatomic, assign) int autoSleepDelaySec;
@property (nonatomic, assign) BOOL powerdInitialSyncDone;
@property (nonatomic, assign) int powerdSyncRetries;
@property (nonatomic, assign) uint64_t powerdMutationSeq;
@property (nonatomic, strong) dispatch_queue_t powerdQueue;
@property (nonatomic, assign) double refreshIntervalSec;
@property (nonatomic, assign) BOOL displayAsleep;
@property (nonatomic, assign) PadCpuTicks lastCpuTicks;
@property (nonatomic, assign) int lastCpuPercent;
@property (nonatomic, assign) CFRunLoopSourceRef scrollRunLoopSource;
@property (nonatomic, assign) BOOL checkingUpdate;
@property (nonatomic, assign) BOOL updatingOnline;
@property (nonatomic, assign) int otaPercent;
@property (nonatomic, copy) NSString *otaStage;
@property (nonatomic, strong) NSTimer *otaPollTimer;
@property (nonatomic, strong) NSTimer *icloudSyncTimer;
@property (nonatomic, strong) dispatch_queue_t otaPollQueue;
@property (nonatomic, strong) dispatch_queue_t telemetryQueue;
@property (nonatomic, assign) BOOL telemetryInFlight;
@property (nonatomic, assign) BOOL telemetryPendingRefresh;
@property (nonatomic, assign) BOOL otaPollInFlight;
@property (nonatomic, assign) BOOL bootPollInFlight;
@property (nonatomic, assign) BOOL otaCommandPending;
@property (nonatomic, assign) BOOL otaJobIsRollback;
@property (nonatomic, assign) NSUInteger otaGeneration;
@property (nonatomic, assign) PadUpdateState lastUpdateState;
@property (nonatomic, copy) NSString *lastCheckedTag;
@property (nonatomic, copy) NSString *lastCheckedUrl;
@property (nonatomic, assign) BOOL lastCheckedPrerelease;
@property (nonatomic, assign) BOOL allowPrereleaseUpdates;
@property (nonatomic, assign) BOOL disableAutoUpdateCheck;
@property (nonatomic, assign) BOOL autoFitRotatedWindows;
@property (nonatomic, copy) NSString *oskLayoutMode;
@property (nonatomic, assign) int oskPrefsNotifyToken;
@property (nonatomic, strong) dispatch_queue_t axQueue;
@property (nonatomic, strong) id<NSObject> popoverActivity;
@property (nonatomic, strong) id popoverGlobalClickMonitor;
@property (nonatomic, strong) id popoverLocalKeyMonitor;
@property (nonatomic, assign) double popoverClosedAtSec;
@property (nonatomic, assign) NSInteger popoverClosedEventNumber;
@property (nonatomic, assign) BOOL popoverCloseRecorded;
@property (nonatomic, assign) BOOL pendingStatusBarRenderAfterScroll;
@property (nonatomic, assign) BOOL initialPanelPrimed;
@end

typedef NS_ENUM(NSUInteger, PadPowerdSettingKey) {
    PadPowerdSettingTouchMode = 0,
    PadPowerdSettingPogoPalm = 1,
    PadPowerdSettingTouchWake = 2,
    PadPowerdSettingPerfProfile = 3,
    PadPowerdSettingAutoSleep = 4,
    PadPowerdSettingCount = 5,
};

static BOOL PadReadDisableAutoUpdateCheckPref(void) {
    CFPreferencesAppSynchronize(CFSTR(PAD_COMPANION_ID));
    CFTypeRef raw = CFPreferencesCopyAppValue(
        CFSTR(OPD2404_COMPANION_PREF_DISABLE_AUTO_UPDATE),
        CFSTR(PAD_COMPANION_ID));
    if (raw != NULL) {
        id obj = CFBridgingRelease(raw);
        if ([obj respondsToSelector:@selector(boolValue)]) {
            return [obj boolValue] ? YES : NO;
        }
        return NO;
    }
    NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
    if ([defaults objectForKey:@OPD2404_COMPANION_PREF_DISABLE_AUTO_UPDATE] != nil) {
        return [defaults boolForKey:@OPD2404_COMPANION_PREF_DISABLE_AUTO_UPDATE];
    }
    return NO;
}

static void PadWriteDisableAutoUpdateCheckPref(BOOL disabled) {
    CFPreferencesSetAppValue(CFSTR(OPD2404_COMPANION_PREF_DISABLE_AUTO_UPDATE),
                             disabled ? kCFBooleanTrue : kCFBooleanFalse,
                             CFSTR(PAD_COMPANION_ID));
    CFPreferencesAppSynchronize(CFSTR(PAD_COMPANION_ID));
    /* 清理裸可执行文件默认域残留键值，防止覆盖 org.opd2404.companion 权威偏好域 */
    [[NSUserDefaults standardUserDefaults] removeObjectForKey:@OPD2404_COMPANION_PREF_DISABLE_AUTO_UPDATE];
}

@implementation PadCompanionController {
    PadScrollTapContext _scrollCtx;
    CaihongTelemetrySnapshot _latestSnapshot;
    CaihongBarDisplayPrefs _barPrefs;
    uint64_t _powerdKeySeq[PadPowerdSettingCount];
}

- (instancetype)init {
    self = [super init];
    if (self) {
        _oskPrefsNotifyToken = -1;
    }
    return self;
}

- (void)loadBarDisplayPreferences {
    NSUserDefaults *d = [NSUserDefaults standardUserDefaults];
    self.showLiveTelemetry = [d boolForKey:@OPD2404_COMPANION_PREF_SHOW_LIVE_TEXT];
    _barPrefs.liveBarEnabled = self.showLiveTelemetry ? true : false;
    _barPrefs.showPower = ([d objectForKey:@OPD2404_COMPANION_PREF_BAR_POWER] == nil)
        ? true : ([d boolForKey:@OPD2404_COMPANION_PREF_BAR_POWER] ? true : false);
    _barPrefs.showTemp = ([d objectForKey:@OPD2404_COMPANION_PREF_BAR_TEMP] == nil)
        ? true : ([d boolForKey:@OPD2404_COMPANION_PREF_BAR_TEMP] ? true : false);
    _barPrefs.showCpu = ([d objectForKey:@OPD2404_COMPANION_PREF_BAR_CPU] == nil)
        ? true : ([d boolForKey:@OPD2404_COMPANION_PREF_BAR_CPU] ? true : false);
    _barPrefs.showMemory = ([d objectForKey:@OPD2404_COMPANION_PREF_BAR_MEM] == nil)
        ? false : ([d boolForKey:@OPD2404_COMPANION_PREF_BAR_MEM] ? true : false);
    _barPrefs.showNetwork = ([d objectForKey:@OPD2404_COMPANION_PREF_BAR_NET] == nil)
        ? false : ([d boolForKey:@OPD2404_COMPANION_PREF_BAR_NET] ? true : false);
    _barPrefs.netDualRow = [d boolForKey:@OPD2404_COMPANION_PREF_BAR_NET_DUAL] ? true : false;
    self.expandDetails = [d boolForKey:@OPD2404_COMPANION_PREF_EXPAND_DETAILS];
    double sec = [d doubleForKey:@OPD2404_COMPANION_PREF_REFRESH_SEC];
    if (sec < 1.0 || sec > 10.0) sec = 2.0;
    self.refreshIntervalSec = sec;
}

- (void)registerLifecycleObservers {
    NSNotificationCenter *ws = [[NSWorkspace sharedWorkspace] notificationCenter];
    [ws addObserver:self selector:@selector(handleSystemSleep:)
               name:NSWorkspaceScreensDidSleepNotification object:nil];
    [ws addObserver:self selector:@selector(handleSystemSleep:)
               name:NSWorkspaceWillSleepNotification object:nil];
    [ws addObserver:self selector:@selector(handleSystemSleep:)
               name:NSWorkspaceSessionDidResignActiveNotification object:nil];
    [ws addObserver:self selector:@selector(handleSystemWake:)
               name:NSWorkspaceScreensDidWakeNotification object:nil];
    [ws addObserver:self selector:@selector(handleSystemWake:)
               name:NSWorkspaceDidWakeNotification object:nil];
    [ws addObserver:self selector:@selector(handleSystemWake:)
               name:NSWorkspaceSessionDidBecomeActiveNotification object:nil];
    [ws addObserver:self selector:@selector(handleSystemPowerOff:)
               name:NSWorkspaceWillPowerOffNotification object:nil];
    [ws addObserver:self selector:@selector(handleWorkspaceActivatedApp:)
               name:NSWorkspaceDidActivateApplicationNotification object:nil];

    [[NSNotificationCenter defaultCenter]
        addObserver:self
           selector:@selector(handleApplicationResignedActive:)
               name:NSApplicationDidResignActiveNotification
             object:nil];

    [[NSDistributedNotificationCenter defaultCenter]
        addObserver:self
           selector:@selector(handleAppearanceChanged:)
               name:@"AppleInterfaceThemeChangedNotification"
             object:nil];
}

static NSInteger PadMouseClickEventNumber(NSEvent *ev) {
    if (!ev) return 0;
    switch (ev.type) {
        case NSEventTypeLeftMouseDown:
        case NSEventTypeLeftMouseUp:
        case NSEventTypeRightMouseDown:
        case NSEventTypeRightMouseUp:
        case NSEventTypeOtherMouseDown:
        case NSEventTypeOtherMouseUp:
            return ev.eventNumber;
        default:
            return 0;
    }
}

typedef struct {
    double closedAtMonoSec;
    NSInteger closedEventNumber;
    BOOL hasPendingCloseRecord;
} PadPopoverCloseGuard;

static void PadPopoverResetCloseGuard(PadPopoverCloseGuard *guard) {
    if (!guard) return;
    guard->closedAtMonoSec = 0.0;
    guard->closedEventNumber = 0;
    guard->hasPendingCloseRecord = NO;
}

static void PadPopoverRecordClose(PadPopoverCloseGuard *guard, NSEvent *ev, double nowMono) {
    if (!guard) return;
    const NSInteger evNum = PadMouseClickEventNumber(ev);
    if (!guard->hasPendingCloseRecord) {
        guard->closedAtMonoSec = nowMono;
        guard->closedEventNumber = evNum;
        guard->hasPendingCloseRecord = YES;
    } else if (guard->closedEventNumber == 0 && evNum != 0) {
        guard->closedEventNumber = evNum;
    }
}

static BOOL PadPopoverShouldSuppressReopen(PadPopoverCloseGuard *guard,
                                           NSEvent *ev,
                                           double nowMono,
                                           double debounceSec) {
    if (!guard || !guard->hasPendingCloseRecord) return NO;
    const double elapsed = nowMono - guard->closedAtMonoSec;
    if (elapsed < 0.0 || elapsed >= debounceSec) {
        PadPopoverResetCloseGuard(guard);
        return NO;
    }
    const NSInteger evNum = PadMouseClickEventNumber(ev);
    if (evNum != 0 && guard->closedEventNumber != 0) {
        const BOOL sameClick = (evNum == guard->closedEventNumber);
        PadPopoverResetCloseGuard(guard);
        return sameClick;
    }
    return YES;
}

- (void)recordPopoverCloseFromCurrentEvent {
    [self recordPopoverCloseWithEvent:[NSApp currentEvent]];
}

- (void)recordPopoverCloseWithEvent:(NSEvent *)event {
    PadPopoverCloseGuard guard = {
        .closedAtMonoSec = self.popoverClosedAtSec,
        .closedEventNumber = self.popoverClosedEventNumber,
        .hasPendingCloseRecord = self.popoverCloseRecorded,
    };
    PadPopoverRecordClose(&guard, event, CaihongMonotonicSeconds());
    self.popoverClosedAtSec = guard.closedAtMonoSec;
    self.popoverClosedEventNumber = guard.closedEventNumber;
    self.popoverCloseRecorded = guard.hasPendingCloseRecord;
}

- (void)resetPopoverCloseGuard {
    self.popoverClosedAtSec = 0.0;
    self.popoverClosedEventNumber = 0;
    self.popoverCloseRecorded = NO;
}

- (void)closePopoverWithEvent:(NSEvent *)event {
    if (self.popover.isShown) {
        [self recordPopoverCloseWithEvent:event];
        [self.popover performClose:nil];
    }
}

- (void)closePopoverIfShown {
    [self closePopoverWithEvent:[NSApp currentEvent]];
}

- (void)handleWorkspaceActivatedApp:(NSNotification *)note {
    if (!self.popover.isShown || NSApp.modalWindow != nil) return;
    NSRunningApplication *app = note.userInfo[NSWorkspaceApplicationKey];
    if (app && app.processIdentifier != getpid()) {
        [self closePopoverIfShown];
    }
}

- (void)handleApplicationResignedActive:(NSNotification *)note {
    (void)note;
    if (!self.popover.isShown || self.popoverController.transitioning || NSApp.modalWindow != nil) return;
    [self closePopoverIfShown];
}

- (void)installPopoverDismissMonitors {
    __weak typeof(self) weakSelf = self;
    if (self.popoverGlobalClickMonitor == nil) {
        self.popoverGlobalClickMonitor = [NSEvent addGlobalMonitorForEventsMatchingMask:
            (NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown | NSEventMaskOtherMouseDown)
                                                                                handler:^(NSEvent *event) {
            (void)event;
            __strong typeof(weakSelf) owner = weakSelf;
            if (!owner || !owner.popover.isShown || owner.popoverController.transitioning) return;
            if (NSApp.modalWindow != nil) return;
            NSPoint screenPt = [NSEvent mouseLocation];
            NSWindow *popWin = owner.popoverController.view.window;
            if (popWin && NSPointInRect(screenPt, popWin.frame)) return;
            NSStatusBarButton *btn = owner.statusItem.button;
            if (btn && btn.window) {
                NSRect btnWinRect = [btn convertRect:btn.bounds toView:nil];
                NSRect btnScreenRect = [btn.window convertRectToScreen:btnWinRect];
                if (NSPointInRect(screenPt, btnScreenRect)) return;
            }
            // Global clicks happen in another app; pass nil so a stale [NSApp currentEvent]
            // cannot poison closedEventNumber.
            [owner closePopoverWithEvent:nil];
        }];
    }
    if (self.popoverLocalKeyMonitor == nil) {
        self.popoverLocalKeyMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskKeyDown
                                                                            handler:^NSEvent *(NSEvent *event) {
            __strong typeof(weakSelf) owner = weakSelf;
            if (owner && owner.popover.isShown && NSApp.modalWindow == nil && event.keyCode == 53) {
                [owner closePopoverIfShown];
                return nil;
            }
            return event;
        }];
    }
}

- (void)removePopoverDismissMonitors {
    if (self.popoverGlobalClickMonitor != nil) {
        [NSEvent removeMonitor:self.popoverGlobalClickMonitor];
        self.popoverGlobalClickMonitor = nil;
    }
    if (self.popoverLocalKeyMonitor != nil) {
        [NSEvent removeMonitor:self.popoverLocalKeyMonitor];
        self.popoverLocalKeyMonitor = nil;
    }
}

- (void)handleSystemSleep:(NSNotification *)note {
    (void)note;
    self.displayAsleep = YES;
    [self closePopoverIfShown];
    [self updateLiveTimer];
}

- (void)handleSystemWake:(NSNotification *)note {
    (void)note;
    self.displayAsleep = NO;
    [self.barRenderer invalidateCache];
    [self updateLiveTimer];
    [self refreshStatusBarTitle];
}

- (void)handleSystemPowerOff:(NSNotification *)note {
    (void)note;
    (void)PadTerminateWindowlessCalendarIfNeeded();
}

- (void)handleAppearanceChanged:(NSNotification *)note {
    (void)note;
    __weak typeof(self) weakSelf = self;
    dispatch_async(dispatch_get_main_queue(), ^{
        [weakSelf.barRenderer invalidateCache];
        [weakSelf refreshStatusBarTitle];
        [weakSelf.popoverController invalidateAppearance];
        if (weakSelf.popover.isShown) {
            [weakSelf pushSnapshotToPopover];
        }
    });
}

static BOOL PadPowerdRequest(NSString *command, NSString **replyOut) {
    if (!command.length) return NO;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return NO;

    int noSigPipe = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, sizeof(noSigPipe));
    /* 覆盖服务端 200 ms 排队和 800 ms 提交等待，并为回包留出余量。 */
    const struct timeval receiveTimeout = { .tv_sec = 1, .tv_usec = 500000 };
    const struct timeval sendTimeout = { .tv_sec = 0, .tv_usec = 200000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &receiveTimeout, sizeof(receiveTimeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sendTimeout, sizeof(sendTimeout));

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    addr.sun_len = sizeof(addr);
    strlcpy(addr.sun_path, OPD2404_POWERD_SOCKET_PATH, sizeof(addr.sun_path));

    while (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        if (errno == EINTR) continue;
        close(fd);
        return NO;
    }

    NSString *line = [command stringByAppendingString:@"\n"];
    NSData *payload = [line dataUsingEncoding:NSUTF8StringEncoding];
    const uint8_t *bytes = (const uint8_t *)payload.bytes;
    size_t sent = 0;
    while (sent < payload.length) {
        ssize_t n = write(fd, bytes + sent, payload.length - sent);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return NO;
        }
        if (n == 0) {
            close(fd);
            return NO;
        }
        sent += (size_t)n;
    }

    char buf[256];
    size_t used = 0;
    BOOL sawNewline = NO;
    while (used < sizeof(buf) - 1) {
        ssize_t n = read(fd, buf + used, sizeof(buf) - 1 - used);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        used += (size_t)n;
        if (memchr(buf, '\n', used) != NULL) {
            sawNewline = YES;
            break;
        }
    }
    close(fd);
    if (!sawNewline) return NO;
    buf[used] = '\0';
    NSString *reply = [[NSString stringWithUTF8String:buf]
        stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    if (replyOut) *replyOut = reply;
    return [reply hasPrefix:@"OK"];
}

typedef NS_ENUM(NSInteger, PadPowerdSendResult) {
    PadPowerdSendOK = 0,
    PadPowerdSendApplyFailed = 1,
    PadPowerdSendServiceUnavailable = 2,
    PadPowerdSendTimeout = 3,
    PadPowerdSendPending = 4,
};

static PadPowerdSendResult PadPowerdSendSet(NSString *command, const char *notifyName, uint64_t notifyState) {
    NSString *reply = nil;
    if (PadPowerdRequest(command, &reply)) {
        return PadPowerdSendOK;
    }
    if (reply.length > 0) {
        if ([reply isEqualToString:@"ERR pending"]) {
            return PadPowerdSendPending;
        }
        NSLog(@"[PadCompanion] powerd rejected '%@': %@", command, reply);
        if ([reply isEqualToString:@"ERR timeout"] || [reply hasPrefix:@"ERR timeout "]) {
            return PadPowerdSendTimeout;
        }
        if ([reply isEqualToString:@"ERR apply_failed"] || [reply hasPrefix:@"ERR apply_failed "]) {
            return PadPowerdSendApplyFailed;
        }
        return PadPowerdSendServiceUnavailable;
    }
    if (notifyName && notifyName[0] != '\0') {
        int token = NOTIFY_TOKEN_INVALID;
        if (notify_register_check(notifyName, &token) == NOTIFY_STATUS_OK &&
            token != NOTIFY_TOKEN_INVALID) {
            (void)notify_set_state(token, notifyState);
            (void)notify_post(notifyName);
            (void)notify_cancel(token);
        }
    }
    return PadPowerdSendServiceUnavailable;
}

static void PadBroadcastAutoSleepDelay(int sec) {
    NSString *cmd = [NSString stringWithFormat:@"set auto_sleep %d", opd2404_auto_sleep_bucket_sec(sec)];
    (void)PadPowerdSendSet(cmd, OPD2404_AUTO_SLEEP_NOTIFY_NAME, opd2404_auto_sleep_pack_notify_state(sec));
}

static void PadBroadcastPerfProfile(int profile) {
    NSString *cmd = [NSString stringWithFormat:@"set perf %d", opd2404_perf_profile_bucket(profile)];
    (void)PadPowerdSendSet(cmd, OPD2404_PERF_NOTIFY_NAME, opd2404_perf_pack_notify_state(profile));
}

static void PadBroadcastTouchMode(int mode) {
    NSString *cmd = [NSString stringWithFormat:@"set touch_mode %d", opd2404_touch_mode_bucket(mode)];
    (void)PadPowerdSendSet(cmd, OPD2404_TOUCH_MODE_NOTIFY_NAME, opd2404_touch_mode_pack_notify_state(mode));
}

static void PadBroadcastPogoPalmMs(int ms) {
    NSString *cmd = [NSString stringWithFormat:@"set pogo_palm_ms %d", opd2404_pogo_palm_bucket_ms(ms)];
    (void)PadPowerdSendSet(cmd, OPD2404_POGO_PALM_NOTIFY_NAME, opd2404_pogo_palm_pack_notify(ms));
}

static void PadBroadcastTouchWake(BOOL enabled) {
    NSString *cmd = [NSString stringWithFormat:@"set touch_wake %d", enabled ? 1 : 0];
    (void)PadPowerdSendSet(cmd, OPD2404_TOUCH_WAKE_NOTIFY_NAME, opd2404_touch_wake_pack_notify(enabled ? 1 : 0));
}

/* 启用纯平板虚拟触控板前确保 macOS 轻点点击与双指右键已开启，避免无物理按键时无法点击切回 */
static void PadEnsureTrackpadTapToClickEnabled(void) {
    BOOL changed = NO;
    NSArray<NSString *> *domains = @[
        @"com.apple.AppleMultitouchTrackpad",
        @"com.apple.driver.AppleBluetoothMultitouch.trackpad",
    ];
    NSArray<NSString *> *keys = @[ @"Clicking", @"TrackpadRightClick" ];
    for (NSString *domain in domains) {
        CFStringRef cfDomain = (__bridge CFStringRef)domain;
        CFPreferencesAppSynchronize(cfDomain);
        BOOL domainChanged = NO;
        for (NSString *key in keys) {
            CFStringRef cfKey = (__bridge CFStringRef)key;
            Boolean valid = false;
            Boolean cur = CFPreferencesGetAppBooleanValue(cfKey, cfDomain, &valid);
            if (!valid || !cur) {
                CFPreferencesSetAppValue(cfKey, kCFBooleanTrue, cfDomain);
                domainChanged = YES;
            }
        }
        if (domainChanged) {
            CFPreferencesAppSynchronize(cfDomain);
            changed = YES;
        }
    }

    CFPreferencesAppSynchronize(kCFPreferencesAnyApplication);
    Boolean tapValid = false;
    CFIndex tapBehavior = CFPreferencesGetAppIntegerValue(CFSTR("com.apple.mouse.tapBehavior"),
                                                          kCFPreferencesAnyApplication, &tapValid);
    if (!tapValid || tapBehavior != 1) {
        CFPreferencesSetAppValue(CFSTR("com.apple.mouse.tapBehavior"),
                                 (__bridge CFNumberRef)@1,
                                 kCFPreferencesAnyApplication);
        CFPreferencesAppSynchronize(kCFPreferencesAnyApplication);
        changed = YES;
    }

    if (!changed) return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        static const char *const kActivate =
            "/System/Library/PrivateFrameworks/SystemAdministration.framework/Resources/activateSettings";
        if (access(kActivate, X_OK) != 0) return;
        NSTask *task = [[NSTask alloc] init];
        task.launchPath = [NSString stringWithUTF8String:kActivate];
        task.arguments = @[ @"-u" ];
        task.standardOutput = [NSFileHandle fileHandleWithNullDevice];
        task.standardError = [NSFileHandle fileHandleWithNullDevice];
        @try {
            [task launch];
            [task waitUntilExit];
        } @catch (NSException *ex) {
            (void)ex;
        }
    });
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;
    PadLoadDynamicSymbols();
    memset(&_scrollCtx, 0, sizeof(_scrollCtx));
    memset(&_latestSnapshot, 0, sizeof(_latestSnapshot));
    self.axQueue = dispatch_queue_create("org.opd2404.companion.ax", DISPATCH_QUEUE_SERIAL);
    self.lastCpuPercent = -1;
    self.lastCpuTicks = PadReadCpuTicks();

    self.metricsCollector = [[CaihongMetricsCollector alloc] init];
    self.barRenderer = [[CaihongMenuBarRenderer alloc] init];
    self.otaPollQueue = dispatch_queue_create("org.opd2404.companion.ota-poll", DISPATCH_QUEUE_SERIAL);
    self.powerdQueue = dispatch_queue_create("org.opd2404.companion.powerd", DISPATCH_QUEUE_SERIAL);
    dispatch_queue_attr_t teleAttr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
    self.telemetryQueue = dispatch_queue_create("org.opd2404.companion.telemetry", teleAttr);

    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    NSStatusBarButton *btn = self.statusItem.button;
    btn.image = PadCreateMenuBarIcon();
    btn.imagePosition = NSImageOnly;
    btn.toolTip = PadL(@"一加平板 Pro 控制面板",
                       @"OnePlus Pad Pro Control Panel");
    btn.target = self;
    btn.action = @selector(handleStatusBarClick:);
    [btn sendActionOn:(NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown)];

    self.popoverController = [[CaihongStatusPopoverController alloc] init];
    self.popoverController.delegate = self;
    self.popover = [[NSPopover alloc] init];
    self.popover.contentViewController = self.popoverController;
    self.popover.behavior = NSPopoverBehaviorTransient;
    self.popover.animates = NO;
    self.popover.delegate = self;

    NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
    if ([defaults boolForKey:@OPD2404_COMPANION_PREF_KEEP_AWAKE]) {
        [self setKeepAwakeEnabled:YES persist:NO];
    }
    if ([defaults objectForKey:@OPD2404_COMPANION_PREF_TOUCH_MODE] != nil) {
        self.touchMode = opd2404_touch_mode_bucket(
            (int)[defaults integerForKey:@OPD2404_COMPANION_PREF_TOUCH_MODE]);
    } else {
        self.touchMode = OPD2404_TOUCH_MODE_DEFAULT;
    }
    if (self.touchMode == 1) {
        PadEnsureTrackpadTapToClickEnabled();
    }
    if ([defaults objectForKey:@OPD2404_COMPANION_PREF_POGO_PALM_MS] != nil) {
        self.pogoPalmMs = opd2404_pogo_palm_bucket_ms(
            (int)[defaults integerForKey:@OPD2404_COMPANION_PREF_POGO_PALM_MS]);
    } else {
        self.pogoPalmMs = OPD2404_POGO_PALM_DEFAULT_MS;
    }
    if ([defaults objectForKey:@OPD2404_COMPANION_PREF_TOUCH_WAKE] != nil) {
        self.touchWakeEnabled = [defaults boolForKey:@OPD2404_COMPANION_PREF_TOUCH_WAKE];
    } else {
        self.touchWakeEnabled = (OPD2404_TOUCH_WAKE_DEFAULT != 0);
    }
    if ([defaults objectForKey:@OPD2404_COMPANION_PREF_PERF_PROFILE] != nil) {
        self.perfProfile = opd2404_perf_profile_bucket(
            (int)[defaults integerForKey:@OPD2404_COMPANION_PREF_PERF_PROFILE]);
    } else {
        self.perfProfile = OPD2404_PERF_DEFAULT_PROFILE;
    }
    if ([defaults objectForKey:@OPD2404_COMPANION_PREF_AUTO_SLEEP_SEC] != nil) {
        self.autoSleepDelaySec = opd2404_auto_sleep_bucket_sec(
            (int)[defaults integerForKey:@OPD2404_COMPANION_PREF_AUTO_SLEEP_SEC]);
    } else {
        self.autoSleepDelaySec = OPD2404_AUTO_SLEEP_DEFAULT_SEC;
    }
    [self syncPreferencesWithPowerdAllowRetry:YES];
    [self loadBarDisplayPreferences];
    self.allowPrereleaseUpdates = [defaults boolForKey:@OPD2404_COMPANION_PREF_BETA_CHANNEL];
    self.disableAutoUpdateCheck = PadReadDisableAutoUpdateCheckPref();
    if ([defaults objectForKey:@OPD2404_COMPANION_PREF_FIT_WINDOWS] != nil) {
        self.autoFitRotatedWindows = [defaults boolForKey:@OPD2404_COMPANION_PREF_FIT_WINDOWS];
    } else {
        self.autoFitRotatedWindows = YES;
    }
    self.oskLayoutMode = PadReadOskLayoutMode();
    self.oskPrefsNotifyToken = -1;
    __weak typeof(self) weakOskSelf = self;
    int oskTok = -1;
    if (notify_register_dispatch(OPD2404_OSK_NOTIFY_NAME, &oskTok, dispatch_get_main_queue(), ^(int token) {
        (void)token;
        __strong typeof(weakOskSelf) strongSelf = weakOskSelf;
        if (!strongSelf) return;
        strongSelf.oskLayoutMode = PadReadOskLayoutMode();
        if (strongSelf.popover.isShown) {
            [strongSelf pushSnapshotToPopover];
        }
    }) == NOTIFY_STATUS_OK) {
        self.oskPrefsNotifyToken = oskTok;
    }
    _scrollCtx.reverseMouse = [defaults boolForKey:@OPD2404_COMPANION_PREF_REV_MOUSE];
    _scrollCtx.reverseTrackpad = [defaults boolForKey:@OPD2404_COMPANION_PREF_REV_TRACKPAD];
    if ((_scrollCtx.reverseMouse || _scrollCtx.reverseTrackpad) && ![self syncScrollTapWithPrompt:NO]) {
        _scrollCtx.reverseMouse = NO;
        _scrollCtx.reverseTrackpad = NO;
    }

    [self registerLifecycleObservers];
    [[NSDistributedNotificationCenter defaultCenter]
        addObserver:self
           selector:@selector(handleDisplayRotatedNotification:)
               name:@OPD2404_ROTATE_DID_CHANGE_NOTIFY
             object:nil];
    PadMigrateDockThreeFingerGesturesOnce();
    PadHealUpgradeCachesOnce();
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC),
                   dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        PadReconcileICloudSyncAgents();
    });
    self.icloudSyncTimer = [NSTimer scheduledTimerWithTimeInterval:600.0
                                                           repeats:YES
                                                             block:^(NSTimer * _Nonnull timer) {
        (void)timer;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            PadReconcileICloudSyncAgents();
        });
    }];
    self.icloudSyncTimer.tolerance = 60.0;
    [self updateLiveTimer];
    [self refreshStatusBarTitle];

    /* 登录片刻后在后台异步预采一次完整面板快照并预热初始视图树，保证首次点击即刻打开 */
    {
        __weak typeof(self) weakPrime = self;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1200 * NSEC_PER_MSEC)),
                       dispatch_get_main_queue(), ^{
            __strong typeof(weakPrime) strongSelf = weakPrime;
            if (!strongSelf || strongSelf.initialPanelPrimed || strongSelf.displayAsleep) return;
            strongSelf.initialPanelPrimed = YES;
            [strongSelf refreshBootStatus];
            if (strongSelf.telemetryInFlight || !strongSelf.telemetryQueue) return;
            strongSelf.telemetryInFlight = YES;
            BOOL includeExpanded = strongSelf.expandDetails;
            CaihongMetricsCollector *collector = strongSelf.metricsCollector;
            dispatch_async(strongSelf.telemetryQueue, ^{
                @autoreleasepool {
                    CaihongTelemetrySnapshot snap;
                    memset(&snap, 0, sizeof(snap));
                    [collector sampleFullPanelInto:&snap includeExpanded:includeExpanded];
                    dispatch_async(dispatch_get_main_queue(), ^{
                        __strong typeof(weakPrime) owner = weakPrime;
                        if (!owner) return;
                        owner.telemetryInFlight = NO;
                        owner->_latestSnapshot = snap;
                        if (snap.cpuTotalPct >= 0) owner.lastCpuPercent = snap.cpuTotalPct;
                        [owner renderStatusBarWidgetFromSnapshot:&owner->_latestSnapshot];
                        [owner pushSnapshotToPopover];
                    });
                }
            });
        });
    }

    /* 启动时主动探查后台是否已有进行中或刚完成的更新任务，恢复实时进度显示 */
    [self pollOtaStatus];

    /* 开机静默检测一次 GitHub 最新版本，不弹窗打扰；支持 DisableAutoUpdateCheck 偏好跳过 */
    if (opd2404_should_run_silent_update_check(self.disableAutoUpdateCheck ? true : false)) {
        __weak typeof(self) weakSelf = self;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(8 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            __strong typeof(weakSelf) strongSelf = weakSelf;
            if (!strongSelf) return;
            if (!opd2404_should_run_silent_update_check(strongSelf.disableAutoUpdateCheck ? true : false)) {
                return;
            }
            [strongSelf checkUpdatesSilently:YES];
        });
    }
}

- (void)applicationWillTerminate:(NSNotification *)notification {
    (void)notification;
    if (self.oskPrefsNotifyToken >= 0) {
        notify_cancel(self.oskPrefsNotifyToken);
        self.oskPrefsNotifyToken = -1;
    }
    [[[NSWorkspace sharedWorkspace] notificationCenter] removeObserver:self];
    [[NSNotificationCenter defaultCenter] removeObserver:self];
    [[NSDistributedNotificationCenter defaultCenter] removeObserver:self];
    [self removePopoverDismissMonitors];
    [self.liveTimer invalidate];
    self.liveTimer = nil;
    [self.icloudSyncTimer invalidate];
    self.icloudSyncTimer = nil;
    [self.otaPollTimer invalidate];
    self.otaPollTimer = nil;
    [self endPopoverInteractiveActivity];
    [self setKeepAwakeEnabled:NO persist:NO];
    [self teardownScrollTap];
}

- (void)setKeepAwakeEnabled:(BOOL)enabled persist:(BOOL)persist {
    if (enabled == self.keepAwakeActive) {
        if (persist) {
            [[NSUserDefaults standardUserDefaults] setBool:enabled forKey:@OPD2404_COMPANION_PREF_KEEP_AWAKE];
        }
        return;
    }
    if (enabled) {
        IOPMAssertionID aid = kIOPMNullAssertionID;
        IOReturn rc = IOPMAssertionCreateWithName(
            kIOPMAssertPreventUserIdleDisplaySleep,
            kIOPMAssertionLevelOn,
            CFSTR("PadCompanion Keep Awake"),
            &aid);
        if (rc == kIOReturnSuccess && aid != kIOPMNullAssertionID) {
            self.keepAwakeAssertion = aid;
            self.keepAwakeActive = YES;
        }
    } else {
        if (self.keepAwakeAssertion != kIOPMNullAssertionID) {
            if (IOPMAssertionRelease(self.keepAwakeAssertion) == kIOReturnSuccess) {
                self.keepAwakeAssertion = kIOPMNullAssertionID;
                self.keepAwakeActive = NO;
            }
        } else {
            self.keepAwakeActive = NO;
        }
    }
    if (persist) {
        [[NSUserDefaults standardUserDefaults] setBool:self.keepAwakeActive forKey:@OPD2404_COMPANION_PREF_KEEP_AWAKE];
    }
}

- (void)teardownScrollTap {
    if (self.scrollRunLoopSource) {
        CFRunLoopRemoveSource(CFRunLoopGetMain(), self.scrollRunLoopSource, kCFRunLoopCommonModes);
        CFRelease(self.scrollRunLoopSource);
        self.scrollRunLoopSource = NULL;
    }
    if (_scrollCtx.tapPort) {
        CGEventTapEnable(_scrollCtx.tapPort, false);
        CFMachPortInvalidate(_scrollCtx.tapPort);
        CFRelease(_scrollCtx.tapPort);
        _scrollCtx.tapPort = NULL;
    }
}

- (BOOL)syncScrollTapWithPrompt:(BOOL)promptUser {
    BOOL needTap = _scrollCtx.reverseMouse || _scrollCtx.reverseTrackpad;
    if (!needTap) {
        [self teardownScrollTap];
        return YES;
    }
    if (_scrollCtx.tapPort) {
        CGEventTapEnable(_scrollCtx.tapPort, true);
        return YES;
    }
    if (gAxTrusted && !gAxTrusted()) {
        if (promptUser) {
            [NSApp activateIgnoringOtherApps:YES];
            NSAlert *alert = [[NSAlert alloc] init];
            alert.alertStyle = NSAlertStyleInformational;
            alert.messageText = PadL(@"需要辅助功能权限以分别反转滚动方向",
                                     @"Accessibility Permission Required for Scroll Direction");
            alert.informativeText = PadL(
                @"独立控制外接鼠标与触控板滚轮方向需要辅助功能权限。\n\n操作步骤：\n1. 点击下方“打开系统设置”进入“隐私与安全性 > 辅助功能”；\n2. 启用本控制面板的辅助功能权限；\n3. 授权完成后，重新开启滚动方向开关即可生效。",
                @"Controlling mouse and trackpad scroll directions independently requires Accessibility permission.\n\nSteps:\n1. Click Open Settings to go to Privacy & Security > Accessibility;\n2. Enable Accessibility access for this control panel;\n3. Toggle the scroll direction option again to activate.");
            [alert addButtonWithTitle:PadL(@"打开系统设置", @"Open Settings")];
            [alert addButtonWithTitle:PadL(@"稍后", @"Later")];
            if ([alert runModal] == NSAlertFirstButtonReturn) {
                NSURL *url = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"];
                if (url) [[NSWorkspace sharedWorkspace] openURL:url];
            }
        }
        return NO;
    }
    CFMachPortRef tap = CGEventTapCreate(
        kCGSessionEventTap,
        kCGHeadInsertEventTap,
        kCGEventTapOptionDefault,
        CGEventMaskBit(kCGEventScrollWheel),
        PadScrollEventTapCallback,
        &_scrollCtx);
    if (!tap) {
        return NO;
    }
    CFRunLoopSourceRef source = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, tap, 0);
    if (!source) {
        CFMachPortInvalidate(tap);
        CFRelease(tap);
        return NO;
    }
    _scrollCtx.tapPort = tap;
    self.scrollRunLoopSource = source;
    CFRunLoopAddSource(CFRunLoopGetMain(), source, kCFRunLoopCommonModes);
    CGEventTapEnable(tap, true);
    return YES;
}

- (void)updateLiveTimer {
    [self.liveTimer invalidate];
    self.liveTimer = nil;
    if (self.displayAsleep) {
        return;
    }
    BOOL popoverOpen = self.popover.isShown;
    if (!popoverOpen && !self.showLiveTelemetry) {
        return;
    }
    /* 面板打开时尊重用户刷新档位，关闭时后台轮询不低于 5.0s 以进一步降功耗 */
    NSTimeInterval interval = popoverOpen ? fmax(1.0, self.refreshIntervalSec) : fmax(5.0, self.refreshIntervalSec);
    __weak typeof(self) weakSelf = self;
    self.liveTimer = [NSTimer scheduledTimerWithTimeInterval:interval
                                                     repeats:YES
                                                       block:^(NSTimer * _Nonnull timer) {
        (void)timer;
        if (weakSelf.popover.isShown) {
            if (!weakSelf.popoverController.isLiveScrolling) {
                [weakSelf refreshPopoverAndBarAsync];
            }
        } else {
            [weakSelf refreshStatusBarTitleAsync];
        }
    }];
    self.liveTimer.tolerance = 0.25;
}

- (void)sampleCpu {
    PadCpuTicks now = PadReadCpuTicks();
    int pct = opd2404_cpu_usage_percent(&_lastCpuTicks, &now);
    if (pct >= 0) {
        self.lastCpuPercent = pct;
    }
    if (now.valid) {
        self.lastCpuTicks = now;
    }
}

- (void)renderStatusBarWidgetFromSnapshot:(const CaihongTelemetrySnapshot *)snap {
    NSStatusBarButton *btn = self.statusItem.button;
    if (!btn) return;
    CGFloat scale = btn.window.backingScaleFactor > 0.0
        ? btn.window.backingScaleFactor
        : ([NSScreen mainScreen].backingScaleFactor > 0.0 ? [NSScreen mainScreen].backingScaleFactor : 2.0);
    BOOL hasUpdate = (self.lastUpdateState == PAD_UPDATE_STATE_AVAILABLE && self.lastCheckedTag.length > 0);
    CGFloat widthPt = 0.0;
    BOOL needsResize = NO;
    NSImage *img = [self.barRenderer renderIfNeededForSnapshot:snap
                                                         prefs:_barPrefs
                                                     hasUpdate:hasUpdate
                                                    appearance:btn.effectiveAppearance
                                                         scale:scale
                                                      outWidth:&widthPt
                                                   needsResize:&needsResize];
    if (img) {
        btn.title = @"";
        btn.imagePosition = NSImageOnly;
        btn.image = img;
        if (needsResize && widthPt > 0.0) {
            self.statusItem.length = widthPt;
        }
    }
}

static void PadMergeBarSnapshotInto(CaihongTelemetrySnapshot *dst,
                                    const CaihongTelemetrySnapshot *bar,
                                    CaihongBarDisplayPrefs prefs) {
    if (!dst || !bar) return;
    if (prefs.showCpu) {
        dst->cpuTotalPct = bar->cpuTotalPct;
        dst->cpuUserPct = bar->cpuUserPct;
        dst->cpuSysPct = bar->cpuSysPct;
    }
    if (prefs.showMemory) {
        dst->memory = bar->memory;
    }
    if (prefs.showNetwork) {
        dst->netKind = bar->netKind;
        dst->rxBytesPerSec = bar->rxBytesPerSec;
        dst->txBytesPerSec = bar->txBytesPerSec;
        dst->sessionRxBytes = bar->sessionRxBytes;
        dst->sessionTxBytes = bar->sessionTxBytes;
        dst->totalRxPackets = bar->totalRxPackets;
        dst->totalTxPackets = bar->totalTxPackets;
        dst->totalNetErrors = bar->totalNetErrors;
        memcpy(dst->primaryIfName, bar->primaryIfName, sizeof(dst->primaryIfName));
        memcpy(dst->primaryIpv4, bar->primaryIpv4, sizeof(dst->primaryIpv4));
        dst->wifiReady = bar->wifiReady;
    }
    if (prefs.showPower) {
        dst->battery = bar->battery;
        dst->charger = bar->charger;
        dst->chargerEx = bar->chargerEx;
        dst->power = bar->power;
        dst->batteryHealthPct = bar->batteryHealthPct;
        dst->batteryCycleCount = bar->batteryCycleCount;
        dst->hasBatteryCurrent = bar->hasBatteryCurrent;
        dst->battTempLevel = bar->battTempLevel;
    }
    if (prefs.showTemp) {
        dst->thermal = bar->thermal;
        dst->cpuTempLevel = bar->cpuTempLevel;
        dst->osThermalState = bar->osThermalState;
    }
    memcpy(dst->cpuHistory, bar->cpuHistory, sizeof(dst->cpuHistory));
    dst->cpuHistoryCount = bar->cpuHistoryCount;
    memcpy(dst->rxHistory, bar->rxHistory, sizeof(dst->rxHistory));
    dst->rxHistoryCount = bar->rxHistoryCount;
    memcpy(dst->txHistory, bar->txHistory, sizeof(dst->txHistory));
    dst->txHistoryCount = bar->txHistoryCount;
}

- (void)refreshStatusBarTitle {
    _barPrefs.liveBarEnabled = self.showLiveTelemetry ? true : false;
    if (self.showLiveTelemetry) {
        CaihongTelemetrySnapshot barSnap;
        memset(&barSnap, 0, sizeof(barSnap));
        [self.metricsCollector sampleBarMetricsInto:&barSnap prefs:_barPrefs];
        PadMergeBarSnapshotInto(&_latestSnapshot, &barSnap, _barPrefs);
        if (barSnap.cpuTotalPct >= 0) {
            self.lastCpuPercent = barSnap.cpuTotalPct;
        }
        [self renderStatusBarWidgetFromSnapshot:&barSnap];
        return;
    }
    [self renderStatusBarWidgetFromSnapshot:&_latestSnapshot];
}

- (void)refreshStatusBarTitleAsync {
    _barPrefs.liveBarEnabled = self.showLiveTelemetry ? true : false;
    if (!self.showLiveTelemetry) {
        [self renderStatusBarWidgetFromSnapshot:&_latestSnapshot];
        return;
    }
    if (self.telemetryInFlight || !self.telemetryQueue) return;
    self.telemetryInFlight = YES;
    CaihongBarDisplayPrefs prefsCopy = _barPrefs;
    CaihongMetricsCollector *collector = self.metricsCollector;
    __weak typeof(self) weakSelf = self;
    dispatch_async(self.telemetryQueue, ^{
        @autoreleasepool {
            CaihongTelemetrySnapshot barSnap;
            memset(&barSnap, 0, sizeof(barSnap));
            [collector sampleBarMetricsInto:&barSnap prefs:prefsCopy];
            dispatch_async(dispatch_get_main_queue(), ^{
                __strong typeof(weakSelf) owner = weakSelf;
                if (!owner) return;
                owner.telemetryInFlight = NO;
                PadMergeBarSnapshotInto(&owner->_latestSnapshot, &barSnap, prefsCopy);
                if (barSnap.cpuTotalPct >= 0) {
                    owner.lastCpuPercent = barSnap.cpuTotalPct;
                }
                [owner renderStatusBarWidgetFromSnapshot:&barSnap];
                if (owner.telemetryPendingRefresh) {
                    owner.telemetryPendingRefresh = NO;
                    if (owner.popover.isShown) {
                        [owner refreshPopoverAndBarAsync];
                    }
                }
            });
        }
    });
}

- (CaihongPanelControlState)currentPanelControlState {
    CaihongPanelControlState ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.keepAwake = self.keepAwakeActive;
    BOOL rotLocked = PadAutoRotateIsLocked();
    int lockedDeg = PadAutoRotateLockedDegrees();
    int shownDeg = PadCurrentBuiltinRotationDegrees();
    ctrl.autoRotateUnlocked = !rotLocked;
    ctrl.rotateLocked = rotLocked;
    ctrl.rotateDegrees = (lockedDeg >= 0) ? lockedDeg : shownDeg;
    ctrl.autoFitRotatedWindows = self.autoFitRotatedWindows;
    ctrl.oskFocusMode = PadOskFocusModeEnabled();
    ctrl.oskVisible = PadOskVisible();
    self.oskLayoutMode = PadReadOskLayoutMode();
    ctrl.oskFloating = [self.oskLayoutMode isEqualToString:@"floating"];
    ctrl.bootStatusKnown = self.currentNextTarget.length > 0;
    ctrl.reverseMouse = _scrollCtx.reverseMouse;
    ctrl.reverseTrackpad = _scrollCtx.reverseTrackpad;
    ctrl.allowPrerelease = self.allowPrereleaseUpdates;
    ctrl.disableAutoUpdateCheck = self.disableAutoUpdateCheck;
    ctrl.checkingUpdate = self.checkingUpdate;
    ctrl.updatingOnline = self.updatingOnline;
    ctrl.otaPercent = self.otaPercent;
    ctrl.otaRunState = self.otaSnapshot ? (int)self.otaSnapshot.state : 0;
    ctrl.isRollback = self.otaJobIsRollback || (self.otaSnapshot != nil && self.otaSnapshot.isRollback);
    ctrl.updateState = self.lastUpdateState;
    ctrl.expandDetails = self.expandDetails;
    ctrl.touchMode = self.touchMode;
    ctrl.pogoPalmMs = self.pogoPalmMs;
    ctrl.touchWakeEnabled = self.touchWakeEnabled;
    ctrl.perfProfile = self.perfProfile;
    ctrl.autoSleepDelaySec = self.autoSleepDelaySec;
    ctrl.refreshIntervalSec = self.refreshIntervalSec;
    ctrl.barPrefs = _barPrefs;
    return ctrl;
}

- (void)pushSnapshotToPopover {
    if (!self.popoverController) return;
    NSString *ver = PadCurrentProjectVersion();
    NSString *stageText = @"";
    BOOL isRollback = self.otaJobIsRollback || (self.otaSnapshot != nil && self.otaSnapshot.isRollback);
    if (self.otaSnapshot && self.otaSnapshot.state != CaihongOtaIdle) {
        if (PadHasOtaErrorCategory(self.otaSnapshot.errorCategory) ||
            (self.otaSnapshot.message.length > 0 && self.otaSnapshot.state == CaihongOtaRunning && self.otaSnapshot.retry > 0)) {
            stageText = PadSanitizedOtaUserMessage(self.otaSnapshot.message, self.otaSnapshot.errorCategory, isRollback);
        } else if (!isRollback && self.otaSnapshot.state == CaihongOtaRunning && self.otaSnapshot.bps > 0) {
            stageText = [NSString stringWithFormat:@"%@ · %@/s",
                         PadLocalizedOtaStageForJob(self.otaStage ?: @"", self.otaPercent, NO),
                         CaihongFormatBytesMB(self.otaSnapshot.bps)];
        } else if (self.otaSnapshot.message.length > 0) {
            stageText = PadSanitizedOtaUserMessage(self.otaSnapshot.message, self.otaSnapshot.errorCategory, isRollback);
        } else {
            stageText = PadLocalizedOtaStageForJob(self.otaStage ?: @"", self.otaPercent, isRollback);
        }
    } else if (self.updatingOnline) {
        stageText = PadLocalizedOtaStageForJob(self.otaStage ?: @"", self.otaPercent, isRollback);
    }
    BOOL pendingBoot = (self.currentNextTarget.length > 0 && ![self.currentNextTarget isEqualToString:@"none"]);
    [self.popoverController updateWithSnapshot:&_latestSnapshot
                                  controlState:[self currentPanelControlState]
                                currentVersion:ver
                                    checkedTag:self.lastCheckedTag
                                      otaStage:stageText
                                 nextBootLabel:[self displayNameForTarget:self.currentNextTarget]
                             hasPendingBootReq:pendingBoot];
    NSScreen *scr = self.statusItem.button.window.screen ?: [NSScreen mainScreen];
    CGFloat h = [self.popoverController preferredPopoverHeightForScreen:scr];
    if (!self.popover.isShown ||
        (!self.popoverController.transitioning && !self.popoverController.isLiveScrolling && !CaihongInteractionInProgress())) {
        NSSize size = NSMakeSize(kCaihongPopoverWidth, h);
        if (!NSEqualSizes(self.popover.contentSize, size)) self.popover.contentSize = size;
    }
}

- (void)refreshPopoverAndBar {
    [self refreshBootStatus];
    [self.metricsCollector sampleFullPanelInto:&_latestSnapshot includeExpanded:self.expandDetails];
    if (_latestSnapshot.cpuTotalPct >= 0) {
        self.lastCpuPercent = _latestSnapshot.cpuTotalPct;
    }
    [self renderStatusBarWidgetFromSnapshot:&_latestSnapshot];
    [self pushSnapshotToPopover];
}

- (void)refreshPopoverAndBarAsync {
    /* 滚动期间或每 2 秒轮询不再重复拉起 boot-switch 子进程；仅在打开面板、手动刷新或切换启动项后查询。 */
    if (self.telemetryInFlight || !self.telemetryQueue) {
        if (self.telemetryInFlight) self.telemetryPendingRefresh = YES;
        return;
    }
    self.telemetryInFlight = YES;
    self.telemetryPendingRefresh = NO;
    BOOL includeExpanded = self.expandDetails;
    int cachedW = _latestSnapshot.screenWidthPx;
    int cachedH = _latestSnapshot.screenHeightPx;
    if (includeExpanded) {
        NSScreen *mainScreen = self.statusItem.button.window.screen ?: [NSScreen mainScreen];
        if (mainScreen.backingScaleFactor > 0.0) {
            CGFloat scale = mainScreen.backingScaleFactor;
            cachedW = (int)(mainScreen.frame.size.width * scale + 0.5);
            cachedH = (int)(mainScreen.frame.size.height * scale + 0.5);
        }
    }
    CaihongMetricsCollector *collector = self.metricsCollector;
    __weak typeof(self) weakSelf = self;
    dispatch_async(self.telemetryQueue, ^{
        @autoreleasepool {
            CaihongTelemetrySnapshot snap;
            memset(&snap, 0, sizeof(snap));
            [collector sampleFullPanelInto:&snap includeExpanded:includeExpanded];
            if (includeExpanded && snap.screenWidthPx <= 0 && cachedW > 0 && cachedH > 0) {
                snap.screenWidthPx = cachedW;
                snap.screenHeightPx = cachedH;
            }
            dispatch_async(dispatch_get_main_queue(), ^{
                __strong typeof(weakSelf) owner = weakSelf;
                if (!owner) return;
                owner.telemetryInFlight = NO;
                owner->_latestSnapshot = snap;
                if (snap.cpuTotalPct >= 0) {
                    owner.lastCpuPercent = snap.cpuTotalPct;
                }
                if (owner.popover.isShown && owner.popoverController.isLiveScrolling) {
                    owner.pendingStatusBarRenderAfterScroll = YES;
                } else {
                    owner.pendingStatusBarRenderAfterScroll = NO;
                    [owner renderStatusBarWidgetFromSnapshot:&owner->_latestSnapshot];
                    if (owner.popover.isShown) {
                        [owner pushSnapshotToPopover];
                    }
                }
                if (owner.telemetryPendingRefresh) {
                    owner.telemetryPendingRefresh = NO;
                    if (owner.popover.isShown) {
                        [owner refreshPopoverAndBarAsync];
                    }
                }
            });
        }
    });
}

- (void)syncPreferencesWithPowerdAllowRetry:(BOOL)allowRetry {
    dispatch_queue_t q = self.powerdQueue ?: dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    const uint64_t reqSeq = self.powerdMutationSeq;
    __weak typeof(self) weakSelf = self;
    dispatch_async(q, ^{
        NSString *reply = nil;
        PadPowerdStatus st;
        memset(&st, 0, sizeof(st));
        BOOL ok = PadPowerdRequest(@"get", &reply) &&
                  opd2404_powerd_parse_status_reply(reply.UTF8String, &st);
        dispatch_async(dispatch_get_main_queue(), ^{
            __strong typeof(weakSelf) owner = weakSelf;
            if (!owner) return;
            if (!ok) {
                if (allowRetry && owner.powerdSyncRetries < 5) {
                    owner.powerdSyncRetries += 1;
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2 * NSEC_PER_SEC)),
                                   dispatch_get_main_queue(), ^{
                        if (weakSelf && !weakSelf.powerdInitialSyncDone) {
                            [weakSelf syncPreferencesWithPowerdAllowRetry:YES];
                        }
                    });
                }
                return;
            }
            if (owner.powerdMutationSeq != reqSeq) {
                owner.powerdInitialSyncDone = YES;
                return;
            }
            owner.powerdInitialSyncDone = YES;
            NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];

            BOOL pushTouchMode = NO, pushPogoPalm = NO, pushTouchWake = NO, pushPerf = NO, pushAutoSleep = NO;
            int touchModeVal = owner.touchMode;
            int pogoPalmVal = owner.pogoPalmMs;
            BOOL touchWakeVal = owner.touchWakeEnabled;
            int perfVal = owner.perfProfile;
            int autoSleepVal = owner.autoSleepDelaySec;

            if ([defaults objectForKey:@OPD2404_COMPANION_PREF_TOUCH_MODE] == nil && st.has_touch_mode) {
                owner.touchMode = st.touch_mode;
                [defaults setInteger:st.touch_mode forKey:@OPD2404_COMPANION_PREF_TOUCH_MODE];
            } else if (st.has_touch_mode && st.touch_mode != owner.touchMode) {
                pushTouchMode = YES;
            }

            if ([defaults objectForKey:@OPD2404_COMPANION_PREF_POGO_PALM_MS] == nil && st.has_pogo_palm) {
                owner.pogoPalmMs = st.pogo_palm_ms;
                [defaults setInteger:st.pogo_palm_ms forKey:@OPD2404_COMPANION_PREF_POGO_PALM_MS];
            } else if (st.has_pogo_palm && st.pogo_palm_ms != owner.pogoPalmMs) {
                pushPogoPalm = YES;
            }

            if ([defaults objectForKey:@OPD2404_COMPANION_PREF_TOUCH_WAKE] == nil && st.has_touch_wake) {
                owner.touchWakeEnabled = (st.touch_wake != 0);
                [defaults setBool:owner.touchWakeEnabled forKey:@OPD2404_COMPANION_PREF_TOUCH_WAKE];
            } else if (st.has_touch_wake && (st.touch_wake != 0) != owner.touchWakeEnabled) {
                pushTouchWake = YES;
            }

            if ([defaults objectForKey:@OPD2404_COMPANION_PREF_PERF_PROFILE] == nil && st.has_perf) {
                owner.perfProfile = st.perf_profile;
                [defaults setInteger:st.perf_profile forKey:@OPD2404_COMPANION_PREF_PERF_PROFILE];
            } else if (st.has_perf && st.perf_profile != owner.perfProfile) {
                pushPerf = YES;
            }

            if ([defaults objectForKey:@OPD2404_COMPANION_PREF_AUTO_SLEEP_SEC] == nil && st.has_auto_sleep) {
                owner.autoSleepDelaySec = st.auto_sleep_sec;
                [defaults setInteger:st.auto_sleep_sec forKey:@OPD2404_COMPANION_PREF_AUTO_SLEEP_SEC];
            } else if (st.has_auto_sleep && st.auto_sleep_sec != owner.autoSleepDelaySec) {
                pushAutoSleep = YES;
            }

            if (pushTouchMode || pushPogoPalm || pushTouchWake || pushPerf || pushAutoSleep) {
                dispatch_async(q, ^{
                    if (pushTouchMode) PadBroadcastTouchMode(touchModeVal);
                    if (pushPogoPalm) PadBroadcastPogoPalmMs(pogoPalmVal);
                    if (pushTouchWake) PadBroadcastTouchWake(touchWakeVal);
                    if (pushPerf) PadBroadcastPerfProfile(perfVal);
                    if (pushAutoSleep) PadBroadcastAutoSleepDelay(autoSleepVal);
                });
            }

            if (owner.touchMode == 1) {
                PadEnsureTrackpadTapToClickEnabled();
            }
            if (owner.popover.isShown) {
                [owner pushSnapshotToPopover];
            }
        });
    });
}

- (void)refreshPreferencesFromPowerd {
    dispatch_queue_t q = self.powerdQueue ?: dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    const uint64_t reqSeq = self.powerdMutationSeq;
    __weak typeof(self) weakSelf = self;
    dispatch_async(q, ^{
        NSString *reply = nil;
        PadPowerdStatus st;
        if (!PadPowerdRequest(@"get", &reply) ||
            !opd2404_powerd_parse_status_reply(reply.UTF8String, &st)) {
            return;
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            __strong typeof(weakSelf) owner = weakSelf;
            if (!owner || owner.powerdMutationSeq != reqSeq) return;
            NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
            int prevTouchMode = owner.touchMode;
            if (st.has_touch_mode) {
                owner.touchMode = st.touch_mode;
                [defaults setInteger:st.touch_mode forKey:@OPD2404_COMPANION_PREF_TOUCH_MODE];
            }
            if (st.has_pogo_palm) {
                owner.pogoPalmMs = st.pogo_palm_ms;
                [defaults setInteger:st.pogo_palm_ms forKey:@OPD2404_COMPANION_PREF_POGO_PALM_MS];
            }
            if (st.has_touch_wake) {
                owner.touchWakeEnabled = (st.touch_wake != 0);
                [defaults setBool:owner.touchWakeEnabled forKey:@OPD2404_COMPANION_PREF_TOUCH_WAKE];
            }
            if (st.has_perf) {
                owner.perfProfile = st.perf_profile;
                [defaults setInteger:st.perf_profile forKey:@OPD2404_COMPANION_PREF_PERF_PROFILE];
            }
            if (st.has_auto_sleep) {
                owner.autoSleepDelaySec = st.auto_sleep_sec;
                [defaults setInteger:st.auto_sleep_sec forKey:@OPD2404_COMPANION_PREF_AUTO_SLEEP_SEC];
            }
            if (prevTouchMode != 1 && owner.touchMode == 1) {
                PadEnsureTrackpadTapToClickEnabled();
            }
            if (owner.popover.isShown && !owner.popoverController.isLiveScrolling) {
                [owner pushSnapshotToPopover];
            }
        });
    });
}

- (void)beginPopoverInteractiveActivity {
    if (self.popoverActivity) return;
    self.popoverActivity = [[NSProcessInfo processInfo]
        beginActivityWithOptions:(NSActivityUserInitiatedAllowingIdleSystemSleep | NSActivityLatencyCritical)
                          reason:@"PadCompanion Popover Interactive"];
}

- (void)endPopoverInteractiveActivity {
    if (!self.popoverActivity) return;
    [[NSProcessInfo processInfo] endActivity:self.popoverActivity];
    self.popoverActivity = nil;
}

- (void)openPopoverInCustomizeMode:(BOOL)customize {
    NSStatusBarButton *btn = self.statusItem.button;
    if (!btn) return;
    PadInvalidateExternalPrefsSyncCache();
    [self beginPopoverInteractiveActivity];
    self.initialPanelPrimed = YES;
    self.popoverController.transitioning = NO;
    [self.popoverController setCustomizeMode:customize];
    /* 点击瞬间先用内存缓存快照直接就地呈现并立即弹出窗口，所有遥测与后台同步全部异步执行，避免阻塞主线程 */
    [self pushSnapshotToPopover];
    if (!self.popover.isShown) {
        [NSApp activateIgnoringOtherApps:YES];
        self.popoverController.transitioning = YES;
        [self.popover showRelativeToRect:btn.bounds ofView:btn preferredEdge:NSRectEdgeMinY];
        self.popoverController.transitioning = NO;
        [self installPopoverDismissMonitors];
    }
    if (!self.powerdInitialSyncDone) {
        [self syncPreferencesWithPowerdAllowRetry:NO];
    } else {
        [self refreshPreferencesFromPowerd];
    }
    [self refreshBootStatus];
    [self refreshPopoverAndBarAsync];
    [self updateLiveTimer];
}

- (void)handleStatusBarClick:(id)sender {
    (void)sender;
    if (self.popover.isShown) {
        [self closePopoverIfShown];
    } else {
        /* 保留 Transient + animates=NO + MouseDown 瞬开：
         * 二次按下状态栏图标时 AppKit 先同步关闭 popover 再派发同一点击事件到 action，
         * 命中同一 eventNumber 或非鼠标关闭后的 200 ms 单调时钟防抖窗口则吞掉；
         * 独立的新点击 eventNumber 不受误伤。 */
        PadPopoverCloseGuard guard = {
            .closedAtMonoSec = self.popoverClosedAtSec,
            .closedEventNumber = self.popoverClosedEventNumber,
            .hasPendingCloseRecord = self.popoverCloseRecorded,
        };
        const BOOL suppress = PadPopoverShouldSuppressReopen(
            &guard, [NSApp currentEvent], CaihongMonotonicSeconds(), 0.20);
        self.popoverClosedAtSec = guard.closedAtMonoSec;
        self.popoverClosedEventNumber = guard.closedEventNumber;
        self.popoverCloseRecorded = guard.hasPendingCloseRecord;
        if (suppress) return;
        [self openPopoverInCustomizeMode:NO];
    }
}

- (void)popoverDidShow:(NSNotification *)notification {
    (void)notification;
    self.popoverController.transitioning = NO;
    [self resetPopoverCloseGuard];
    [self.popoverController resetTransientLayoutStateAndRebuild:NO];
    [self installPopoverDismissMonitors];
    [self updateLiveTimer];
}

- (void)popoverWillClose:(NSNotification *)notification {
    (void)notification;
    self.popoverController.transitioning = YES;
    [self recordPopoverCloseFromCurrentEvent];
    [self removePopoverDismissMonitors];
}

- (void)popoverDidClose:(NSNotification *)notification {
    self.popoverController.transitioning = NO;
    (void)notification;
    [self recordPopoverCloseFromCurrentEvent];
    [self removePopoverDismissMonitors];
    self.pendingStatusBarRenderAfterScroll = NO;
    [self endPopoverInteractiveActivity];
    [self.popoverController resetTransientLayoutStateAndRebuild:NO];
    [self.popoverController setCustomizeMode:NO];
    [self updateLiveTimer];
}

- (void)popoverDidFinishLiveScrolling {
    if (!self.pendingStatusBarRenderAfterScroll) return;
    self.pendingStatusBarRenderAfterScroll = NO;
    [self renderStatusBarWidgetFromSnapshot:&_latestSnapshot];
}

- (NSString *)displayNameForTarget:(NSString *)target {
    if (!target.length) return PadL(@"未知", @"Unknown");
    if ([target isEqualToString:@"android"]) return @"Android";
    if ([target isEqualToString:@"menu"]) return PadL(@"启动菜单", @"Boot Menu");
    if ([target isEqualToString:@"fastboot"]) return @"Fastboot";
    return @"macOS";
}

- (void)presentControlError:(NSString *)message {
    [NSApp activateIgnoringOtherApps:YES];
    NSAlert *alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleWarning;
    alert.messageText = PadL(@"操作未完成", @"Action Not Completed");
    alert.informativeText = message ?: PadL(@"请确认后台服务已启动。", @"Check that the service is running.");
    [alert runModal];
}

- (void)requestBootCommand:(NSString *)command completion:(void (^)(NSString *, NSString *))completion {
    dispatch_async(self.otaPollQueue, ^{
        @autoreleasepool {
            NSString *error = nil;
            NSString *reply = PadBootdRequest(command, &error);
            dispatch_async(dispatch_get_main_queue(), ^{
                completion(reply, error);
            });
        }
    });
}

- (void)refreshBootStatus {
    if (self.bootPollInFlight) return;
    self.bootPollInFlight = YES;
    [self requestBootCommand:@"status" completion:^(NSString *reply, NSString *error) {
        (void)error;
        self.bootPollInFlight = NO;
        NSString *next = nil;
        for (NSString *token in [reply componentsSeparatedByCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]]) {
            if (![token hasPrefix:@"next="]) continue;
            NSString *target = [token substringFromIndex:5];
            if ([@[@"none", @"android", @"macos", @"menu", @"fastboot"] containsObject:target]) next = target;
            break;
        }
        if (self.currentNextTarget == next || [self.currentNextTarget isEqualToString:next]) return;
        self.currentNextTarget = next;
        if (self.popover.isShown) [self pushSnapshotToPopover];
    }];
}

- (void)sendPowerCommand:(NSString *)command {
    PadApplyReloginReopenPreference(PadReadReopenWindowsPref());
    NSArray<NSNumber *> *calPids = PadTerminateWindowlessCalendarIfNeeded();
    if ([command isEqualToString:@"shutdown"]) {
        __weak typeof(self) weakSelf = self;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            PadWaitPidsExitBriefly(calPids);
            if (PadTriggerGracefulLoginwindowPower(YES)) {
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC),
                               dispatch_get_main_queue(), ^{
                    [weakSelf refreshBootStatus];
                });
                return;
            }
            dispatch_async(dispatch_get_main_queue(), ^{
                __strong typeof(weakSelf) strongSelf = weakSelf;
                if (!strongSelf) return;
                [strongSelf requestBootCommand:command completion:^(NSString *reply, NSString *error) {
                    if (!reply) [strongSelf presentControlError:PadLocalizedBootdError(error)];
                    [strongSelf refreshBootStatus];
                }];
            });
        });
        return;
    }
    if ([command hasPrefix:@"restart "]) {
        NSString *target = [command substringFromIndex:8];
        if (target.length > 0) {
            NSString *setNextCmd = [NSString stringWithFormat:@"set-next %@", target];
            __weak typeof(self) weakSelf = self;
            [self requestBootCommand:setNextCmd completion:^(NSString *reply, NSString *error) {
                __strong typeof(weakSelf) strongSelf = weakSelf;
                if (!strongSelf) return;
                if (!reply) {
                    [strongSelf presentControlError:PadLocalizedBootdError(error)];
                    [strongSelf refreshBootStatus];
                    return;
                }
                dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                    PadWaitPidsExitBriefly(calPids);
                    if (PadTriggerGracefulLoginwindowPower(NO)) {
                        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC),
                                       dispatch_get_main_queue(), ^{
                            [weakSelf refreshBootStatus];
                        });
                        return;
                    }
                    dispatch_async(dispatch_get_main_queue(), ^{
                        __strong typeof(weakSelf) innerSelf = weakSelf;
                        if (!innerSelf) return;
                        [innerSelf requestBootCommand:command completion:^(NSString *fbReply, NSString *fbError) {
                            if (!fbReply) [innerSelf presentControlError:PadLocalizedBootdError(fbError)];
                            [innerSelf refreshBootStatus];
                        }];
                    });
                });
            }];
            return;
        }
    }
    [self requestBootCommand:command completion:^(NSString *reply, NSString *error) {
        if (!reply) {
            [self presentControlError:PadLocalizedBootdError(error)];
        }
        [self refreshBootStatus];
    }];
}

- (void)refreshAfterControlChange {
    if (self.popover.isShown) {
        [self pushSnapshotToPopover];
        [self refreshPopoverAndBarAsync];
    } else {
        [self refreshBootStatus];
        [self refreshStatusBarTitleAsync];
    }
}

- (void)actionToggleKeepAwake:(id)sender {
    (void)sender;
    BOOL requested = !self.keepAwakeActive;
    [self setKeepAwakeEnabled:requested persist:YES];
    if (self.keepAwakeActive != requested) {
        [self presentControlError:PadL(@"保持唤醒设置未生效。", @"Unable to change the keep-awake assertion.")];
    }
    [self refreshAfterControlChange];
}

- (void)actionToggleAutoRotate:(id)sender {
    (void)sender;
    BOOL currentlyLocked = PadAutoRotateIsLocked();
    if (!PadSetAutoRotateMode(!currentlyLocked, currentlyLocked ? -1 : PadCurrentBuiltinRotationDegrees()) ||
        PadAutoRotateIsLocked() == currentlyLocked) {
        [self presentControlError:PadL(@"自动旋转偏好未生效。", @"Could not apply rotation preferences.")];
    }
    [self refreshAfterControlChange];
}

- (void)actionSetRotateAuto:(id)sender {
    (void)sender;
    PadSetAutoRotateMode(NO, -1);
    [self refreshAfterControlChange];
}

- (void)actionSetRotateLockedDegrees:(id)sender {
    NSMenuItem *item = [sender isKindOfClass:[NSMenuItem class]] ? (NSMenuItem *)sender : nil;
    NSNumber *num = [item.representedObject isKindOfClass:[NSNumber class]] ? item.representedObject : nil;
    if (!num) return;
    int deg = num.intValue;
    if (!opd2404_rotate_deg_is_valid(deg)) return;
    PadSetAutoRotateMode(YES, deg);
    [self refreshAfterControlChange];
}

- (void)promptAccessibilityForWindowFit {
    [NSApp activateIgnoringOtherApps:YES];
    NSAlert *alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleInformational;
    alert.messageText = PadL(@"旋屏后自动收拢越界窗口需要辅助功能权限",
                             @"Accessibility Permission Required for Window Auto-Fit");
    alert.informativeText = PadL(
        @"收拢超出屏幕边界的应用窗口需要辅助功能权限。\n\n操作步骤：\n1. 点击下方“打开系统设置”进入“隐私与安全性 > 辅助功能”；\n2. 启用本控制面板的辅助功能权限；\n3. 授权完成后，每次旋屏将自动整理越界窗口。",
        @"Fitting off-screen application windows after display rotation requires Accessibility permission.\n\nSteps:\n1. Click Open Settings to go to Privacy & Security > Accessibility;\n2. Enable Accessibility access for this control panel;\n3. Off-screen windows will automatically fit on future rotations.");
    [alert addButtonWithTitle:PadL(@"打开系统设置", @"Open Settings")];
    [alert addButtonWithTitle:PadL(@"稍后", @"Later")];
    if ([alert runModal] == NSAlertFirstButtonReturn) {
        NSURL *url = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"];
        if (url) [[NSWorkspace sharedWorkspace] openURL:url];
    }
}

- (void)actionToggleAutoFitWindows:(id)sender {
    (void)sender;
    BOOL next = !self.autoFitRotatedWindows;
    self.autoFitRotatedWindows = next;
    [[NSUserDefaults standardUserDefaults] setBool:next forKey:@OPD2404_COMPANION_PREF_FIT_WINDOWS];
    if (next && (!gAxTrusted || !gAxTrusted())) {
        [self promptAccessibilityForWindowFit];
    }
    [self refreshAfterControlChange];
}

- (void)actionFitWindowsNow:(id)sender {
    (void)sender;
    if (!gAxTrusted || !gAxTrusted()) {
        [self promptAccessibilityForWindowFit];
        return;
    }
    [self scheduleFitOffscreenWindowsAfterDelay:0.05];
}

- (void)actionSelectOskLayoutMode:(id)sender {
    NSMenuItem *item = [sender isKindOfClass:[NSMenuItem class]] ? (NSMenuItem *)sender : nil;
    NSString *modeKey = [item.representedObject isKindOfClass:[NSString class]] ? item.representedObject : nil;
    if (!modeKey.length) return;
    NSString *normalized = PadWriteOskLayoutMode(modeKey);
    self.oskLayoutMode = normalized;
    PadPostOskLayoutMode(normalized);
    [self refreshAfterControlChange];
}

- (void)handleDisplayRotatedNotification:(NSNotification *)notification {
    (void)notification;
    if (!self.autoFitRotatedWindows) return;
    if (!gAxTrusted || !gAxTrusted()) return;
    [self scheduleFitOffscreenWindowsAfterDelay:0.35];
}

- (void)scheduleFitOffscreenWindowsAfterDelay:(NSTimeInterval)delaySec {
    if (!self.axQueue || !gAxTrusted || !gAxTrusted()) return;
    if (!gAxCreateApp || !gAxSetTimeout || !gAxCopyAttr || !gAxSetAttr ||
        !gAxIsSettable || !gAxValueGet || !gAxValueCreate) {
        return;
    }
    __weak typeof(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(delaySec * (double)NSEC_PER_SEC)),
                   dispatch_get_main_queue(), ^{
        __strong typeof(weakSelf) strongSelf = weakSelf;
        if (!strongSelf) return;

        /* 在主线程采集当前内屏可见区（换算为 AX 左上角坐标系）及常规前台应用 PID 列表 */
        NSArray<NSScreen *> *screens = [NSScreen screens];
        if (screens.count == 0) return;

        double primaryHeight = CGDisplayBounds(CGMainDisplayID()).size.height;
        if (primaryHeight <= 1.0) primaryHeight = screens[0].frame.size.height;

        NSScreen *builtinScreen = nil;
        NSMutableArray<NSValue *> *externalRects = [NSMutableArray array];
        for (NSScreen *scr in screens) {
            NSNumber *num = scr.deviceDescription[@"NSScreenNumber"];
            CGDirectDisplayID did = num ? (CGDirectDisplayID)num.unsignedIntValue : kCGNullDirectDisplay;
            if (did != kCGNullDirectDisplay && CGDisplayIsBuiltin(did)) {
                builtinScreen = scr;
            } else {
                NSRect f = scr.frame;
                NSRect axExt = NSMakeRect(f.origin.x, primaryHeight - (f.origin.y + f.size.height),
                                          f.size.width, f.size.height);
                [externalRects addObject:[NSValue valueWithRect:axExt]];
            }
        }
        if (!builtinScreen) builtinScreen = [NSScreen mainScreen] ?: screens[0];

        NSRect vis = builtinScreen.visibleFrame;
        PadRectD visAx = {
            .x = vis.origin.x,
            .y = primaryHeight - (vis.origin.y + vis.size.height),
            .width = vis.size.width,
            .height = vis.size.height,
        };
        if (visAx.width <= 100.0 || visAx.height <= 100.0) return;

        pid_t selfPid = getpid();
        NSMutableArray<NSNumber *> *pids = [NSMutableArray array];
        for (NSRunningApplication *app in [[NSWorkspace sharedWorkspace] runningApplications]) {
            if (app.terminated || app.hidden) continue;
            if (app.activationPolicy != NSApplicationActivationPolicyRegular) continue;
            if (app.processIdentifier <= 0 || app.processIdentifier == selfPid) continue;
            [pids addObject:@(app.processIdentifier)];
        }
        if (pids.count == 0) return;

        NSArray<NSValue *> *extSnapshot = [externalRects copy];
        NSArray<NSNumber *> *pidSnapshot = [pids copy];

        /* 所有 AX IPC 均在后台串行 axQueue 执行，并设置超时防止卡顿应用死锁主线程 */
        dispatch_async(strongSelf.axQueue, ^{
            @autoreleasepool {
                for (NSNumber *pidNum in pidSnapshot) {
                    PadAXUIElementRef appElem = gAxCreateApp((pid_t)pidNum.intValue);
                    if (!appElem) continue;
                    gAxSetTimeout(appElem, 0.35f);

                    CFTypeRef winsRef = NULL;
                    PadAXError rc = gAxCopyAttr(appElem, CFSTR("AXWindows"), &winsRef);
                    if (rc == kPadAXErrorSuccess && winsRef && CFGetTypeID(winsRef) == CFArrayGetTypeID()) {
                        CFArrayRef wins = (CFArrayRef)winsRef;
                        CFIndex count = CFArrayGetCount(wins);
                        for (CFIndex i = 0; i < count; ++i) {
                            PadAXUIElementRef win = (PadAXUIElementRef)CFArrayGetValueAtIndex(wins, i);
                            if (!win) continue;
                            gAxSetTimeout(win, 0.35f);

                            /* 仅调整标准窗口（跳过弹窗、面板与最小化窗口） */
                            CFTypeRef subroleRef = NULL;
                            BOOL isStandard = NO;
                            if (gAxCopyAttr(win, CFSTR("AXSubrole"), &subroleRef) == kPadAXErrorSuccess && subroleRef) {
                                if (CFGetTypeID(subroleRef) == CFStringGetTypeID() &&
                                    CFStringCompare((CFStringRef)subroleRef, CFSTR("AXStandardWindow"), 0) == kCFCompareEqualTo) {
                                    isStandard = YES;
                                }
                                CFRelease(subroleRef);
                            }
                            if (!isStandard) continue;

                            CFTypeRef minRef = NULL;
                            BOOL minimized = NO;
                            if (gAxCopyAttr(win, CFSTR("AXMinimized"), &minRef) == kPadAXErrorSuccess && minRef) {
                                if (CFGetTypeID(minRef) == CFBooleanGetTypeID()) {
                                    minimized = CFBooleanGetValue((CFBooleanRef)minRef) ? YES : NO;
                                }
                                CFRelease(minRef);
                            }
                            if (minimized) continue;

                            Boolean posSettable = false, sizeSettable = false;
                            if (gAxIsSettable(win, CFSTR("AXPosition"), &posSettable) != kPadAXErrorSuccess || !posSettable) continue;
                            if (gAxIsSettable(win, CFSTR("AXSize"), &sizeSettable) != kPadAXErrorSuccess || !sizeSettable) continue;

                            CFTypeRef posRef = NULL, sizeRef = NULL;
                            CGPoint pos = CGPointZero;
                            CGSize size = CGSizeZero;
                            BOOL gotPos = (gAxCopyAttr(win, CFSTR("AXPosition"), &posRef) == kPadAXErrorSuccess &&
                                           posRef && gAxValueGet(posRef, kPadAXValueCGPointType, &pos));
                            BOOL gotSize = (gAxCopyAttr(win, CFSTR("AXSize"), &sizeRef) == kPadAXErrorSuccess &&
                                            sizeRef && gAxValueGet(sizeRef, kPadAXValueCGSizeType, &size));
                            if (posRef) CFRelease(posRef);
                            if (sizeRef) CFRelease(sizeRef);
                            if (!gotPos || !gotSize || size.width <= 1.0 || size.height <= 1.0) continue;

                            /* 若窗口中心已落在外接显示器内，则保留在原显示器不误挪 */
                            NSPoint center = NSMakePoint(pos.x + size.width * 0.5, pos.y + size.height * 0.5);
                            BOOL onExternal = NO;
                            for (NSValue *v in extSnapshot) {
                                if (NSPointInRect(center, v.rectValue)) {
                                    onExternal = YES;
                                    break;
                                }
                            }
                            if (onExternal) continue;

                            PadRectD curRect = { pos.x, pos.y, size.width, size.height };
                            PadRectD fitted = { 0, 0, 0, 0 };
                            if (!opd2404_fit_window_rect(visAx, curRect, &fitted)) continue;

                            CGSize newSize = CGSizeMake(fitted.width, fitted.height);
                            CGPoint newPos = CGPointMake(fitted.x, fitted.y);

                            if (newSize.width < size.width - 1.0 || newSize.height < size.height - 1.0) {
                                PadAXValueRef szVal = gAxValueCreate(kPadAXValueCGSizeType, &newSize);
                                if (szVal) {
                                    gAxSetAttr(win, CFSTR("AXSize"), szVal);
                                    CFRelease(szVal);
                                }
                            }
                            PadAXValueRef posVal = gAxValueCreate(kPadAXValueCGPointType, &newPos);
                            if (posVal) {
                                gAxSetAttr(win, CFSTR("AXPosition"), posVal);
                                CFRelease(posVal);
                            }
                            if (fabs(newSize.width - size.width) > 1.0 || fabs(newSize.height - size.height) > 1.0) {
                                PadAXValueRef szVal2 = gAxValueCreate(kPadAXValueCGSizeType, &newSize);
                                if (szVal2) {
                                    gAxSetAttr(win, CFSTR("AXSize"), szVal2);
                                    CFRelease(szVal2);
                                }
                            }
                        }
                    }
                    if (winsRef) CFRelease(winsRef);
                    CFRelease(appElem);
                }
            }
        });
    });
}

- (void)actionToggleReverseMouse:(id)sender {
    (void)sender;
    BOOL next = !_scrollCtx.reverseMouse;
    _scrollCtx.reverseMouse = next;
    if (next && ![self syncScrollTapWithPrompt:YES]) {
        _scrollCtx.reverseMouse = NO;
    } else if (!next) {
        [self syncScrollTapWithPrompt:NO];
    }
    [[NSUserDefaults standardUserDefaults] setBool:_scrollCtx.reverseMouse
                                            forKey:@OPD2404_COMPANION_PREF_REV_MOUSE];
    [self refreshAfterControlChange];
}

- (void)actionToggleReverseTrackpad:(id)sender {
    (void)sender;
    BOOL next = !_scrollCtx.reverseTrackpad;
    _scrollCtx.reverseTrackpad = next;
    if (next && ![self syncScrollTapWithPrompt:YES]) {
        _scrollCtx.reverseTrackpad = NO;
    } else if (!next) {
        [self syncScrollTapWithPrompt:NO];
    }
    [[NSUserDefaults standardUserDefaults] setBool:_scrollCtx.reverseTrackpad
                                            forKey:@OPD2404_COMPANION_PREF_REV_TRACKPAD];
    [self refreshAfterControlChange];
}

- (void)actionToggleLiveTelemetry:(id)sender {
    (void)sender;
    self.showLiveTelemetry = !self.showLiveTelemetry;
    _barPrefs.liveBarEnabled = self.showLiveTelemetry ? true : false;
    [[NSUserDefaults standardUserDefaults] setBool:self.showLiveTelemetry
                                            forKey:@OPD2404_COMPANION_PREF_SHOW_LIVE_TEXT];
    [self.barRenderer invalidateCache];
    [self updateLiveTimer];
    [self refreshStatusBarTitle];
    [self refreshAfterControlChange];
}

- (void)actionSetPanelMinHz:(int)hz {
    if (!opd2404_panel_min_hz_is_valid_preset(hz)) return;
    [self writeKernelIntSysctl:OPD2404_SYSCTL_PANEL_AUTO_MIN
                         value:hz
                  featureLabel:PadL(@"屏幕刷新率档位", @"Display Refresh Limit")];
}

- (void)actionShutdownPad:(id)sender {
    (void)sender;
    [NSApp activateIgnoringOtherApps:YES];
    NSAlert *alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleWarning;
    alert.messageText = PadL(@"确定要立即关闭一加平板 Pro 吗？", @"Shut Down OnePlus Pad Pro?");
    alert.informativeText = PadL(@"请先保存当前工作，系统将安全关闭所有应用并断电关机。",
                                 @"Save open documents first. macOS will close apps and power off.");
    alert.showsSuppressionButton = YES;
    alert.suppressionButton.title = PadL(@"再次登录时重新打开窗口", @"Reopen windows when logging back in");
    BOOL savedReopen = PadReadReopenWindowsPref();
    alert.suppressionButton.state = savedReopen ? NSControlStateValueOn : NSControlStateValueOff;
    [alert addButtonWithTitle:PadL(@"取消", @"Cancel")];
    [alert addButtonWithTitle:PadL(@"立即关机", @"Shut Down")];
    if ([alert runModal] != NSAlertSecondButtonReturn) {
        return;
    }
    BOOL reopen = (alert.suppressionButton.state == NSControlStateValueOn);
    PadWriteReopenWindowsPref(reopen);
    PadApplyReloginReopenPreference(reopen);
    [self sendPowerCommand:@"shutdown"];
}

- (void)confirmAndRestartTo:(NSString *)target title:(NSString *)title {
    [NSApp activateIgnoringOtherApps:YES];
    NSAlert *alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleInformational;
    alert.messageText = [NSString stringWithFormat:PadL(@"确定要重启并切换至 %@ 吗？", @"Restart into %@?"), title];
    alert.informativeText = PadL(@"请先保存当前文档，系统将自动关闭应用并重启。",
                                 @"Save open documents first. macOS will close running apps and restart.");
    alert.showsSuppressionButton = YES;
    alert.suppressionButton.title = PadL(@"再次登录时重新打开窗口", @"Reopen windows when logging back in");
    BOOL savedReopen = PadReadReopenWindowsPref();
    alert.suppressionButton.state = savedReopen ? NSControlStateValueOn : NSControlStateValueOff;
    [alert addButtonWithTitle:PadL(@"取消", @"Cancel")];
    [alert addButtonWithTitle:PadL(@"立即重启", @"Restart")];

    if ([alert runModal] != NSAlertSecondButtonReturn) {
        return;
    }
    BOOL reopen = (alert.suppressionButton.state == NSControlStateValueOn);
    PadWriteReopenWindowsPref(reopen);
    PadApplyReloginReopenPreference(reopen);

    [self sendPowerCommand:[NSString stringWithFormat:@"restart %@", target]];
}

- (void)reportPrivilegedOutcome:(PadPrivExecOutcome)outcome
                   featureLabel:(NSString *)label
                       errText:(NSString *)errText
                      expected:(int)expected
                        actual:(int)actual {
    (void)errText;
    (void)expected;
    (void)actual;
    [self refreshAfterControlChange];
    if (outcome == PAD_PRIV_OK) return;

    [NSApp activateIgnoringOtherApps:YES];
    NSAlert *alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleInformational;
    if (outcome == PAD_PRIV_CANCELLED) {
        alert.messageText = [NSString stringWithFormat:
            PadL(@"已取消“%@”授权", @"Authorization Cancelled for %@"), label];
        alert.informativeText = PadL(@"未修改任何硬件设置，当前状态保持不变。",
                                     @"No hardware setting was changed.");
    } else if (outcome == PAD_PRIV_VERIFY_READ_FAILED) {
        alert.messageText = [NSString stringWithFormat:
            PadL(@"无法确认“%@”状态", @"Unable to Verify %@ State"), label];
        alert.informativeText = PadL(@"设置已提交，但暂时无法读取最新状态，请稍后刷新面板确认。",
                                     @"The change was submitted, but the updated status could not be confirmed yet.");
    } else if (outcome == PAD_PRIV_VERIFY_MISMATCH) {
        alert.messageText = [NSString stringWithFormat:
            PadL(@"“%@”未生效", @"%@ Did Not Take Effect"), label];
        alert.informativeText = PadL(@"设置未能生效，请确认硬件驱动已就绪后稍后重试。",
                                     @"The setting did not take effect. Please try again later.");
    } else {
        alert.messageText = [NSString stringWithFormat:
            PadL(@"应用“%@”失败", @"Failed to Apply %@"), label];
        alert.informativeText = PadL(@"管理员授权未能完成，请稍后重试。",
                                     @"Administrator authorization did not complete. Please try again.");
    }
    [alert addButtonWithTitle:PadL(@"好", @"OK")];
    [alert runModal];
}

- (void)runAuthorizedShellCommand:(NSString *)shellCmd
                      verifySysctl:(const char *)verifyKey
                       expectedVal:(int)expectedVal
                      featureLabel:(NSString *)label {
    NSString *appleScript = [NSString stringWithFormat:
        @"do shell script \"%@\" with administrator privileges", shellCmd];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSTask *authTask = [[NSTask alloc] init];
        authTask.executableURL = [NSURL fileURLWithPath:@"/usr/bin/osascript"];
        authTask.arguments = @[@"-e", appleScript];
        NSPipe *errPipe = [NSPipe pipe];
        authTask.standardError = errPipe;

        NSError *authErr = nil;
        BOOL launched = [authTask launchAndReturnError:&authErr];
        int status = -1;
        NSString *errText = @"";
        if (launched) {
            [authTask waitUntilExit];
            status = authTask.terminationStatus;
            NSData *errData = [[errPipe fileHandleForReading] readDataToEndOfFile];
            if (errData.length > 0) {
                errText = [[NSString alloc] initWithData:errData encoding:NSUTF8StringEncoding] ?: @"";
            }
        } else {
            errText = authErr.localizedDescription ?: @"";
        }

        BOOL cancelled = ([errText rangeOfString:@"User canceled" options:NSCaseInsensitiveSearch].location != NSNotFound ||
                          [errText rangeOfString:@"(-128)"].location != NSNotFound);
        int actualVal = expectedVal;
        BOOL verifyRequested = (verifyKey != NULL);
        BOOL hasReadback = verifyRequested && PadReadControlValue(verifyKey, expectedVal, &actualVal);
        PadPrivExecOutcome outcome = opd2404_classify_priv_exec_ex(
            launched, status, cancelled, verifyRequested, hasReadback, expectedVal, actualVal);

        dispatch_async(dispatch_get_main_queue(), ^{
            [self reportPrivilegedOutcome:outcome
                             featureLabel:label
                                  errText:errText
                                 expected:expectedVal
                                   actual:actualVal];
        });
    });
}

- (void)applyTorchPercent:(int)targetPct {
    int clamped = opd2404_torch_clamp_percent(targetPct);
    if (access(OPD2404_TORCH_BIN_PATH, X_OK) != 0) {
        [NSApp activateIgnoringOtherApps:YES];
        NSAlert *alert = [[NSAlert alloc] init];
        alert.alertStyle = NSAlertStyleInformational;
        alert.messageText = PadL(@"后置手电筒功能暂不可用", @"Rear Torch Unavailable");
        alert.informativeText = PadL(@"当前系统未安装手电筒控制组件，请更新至最新系统版本后重试。",
                                     @"The rear torch component is not installed. Update your system and try again.");
        [alert addButtonWithTitle:PadL(@"好", @"OK")];
        [alert runModal];
        return;
    }

    NSArray<NSString *> *args = (clamped == 0)
        ? @[@"off"]
        : @[@"on", [NSString stringWithFormat:@"%d", clamped]];

    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSTask *task = [[NSTask alloc] init];
        task.executableURL = [NSURL fileURLWithPath:@OPD2404_TORCH_BIN_PATH];
        task.arguments = args;
        NSPipe *errPipe = [NSPipe pipe];
        task.standardError = errPipe;

        NSError *launchErr = nil;
        BOOL launched = [task launchAndReturnError:&launchErr];
        int status = -1;
        NSString *errText = @"";
        if (launched) {
            [task waitUntilExit];
            status = task.terminationStatus;
            NSData *errData = [[errPipe fileHandleForReading] readDataToEndOfFile];
            if (errData.length > 0) {
                errText = [[NSString alloc] initWithData:errData encoding:NSUTF8StringEncoding] ?: @"";
            }
        } else {
            errText = launchErr.localizedDescription ?: @"";
        }

        dispatch_async(dispatch_get_main_queue(), ^{
            if (launched && status == 0) {
                [self verifyControl:"hw.opd2404_torch" expected:clamped label:PadL(@"后置手电筒", @"Rear Torch")];
                return;
            }

            BOOL permDenied = ([errText rangeOfString:@"权限不足"].location != NSNotFound ||
                               [errText rangeOfString:@"Operation not permitted" options:NSCaseInsensitiveSearch].location != NSNotFound ||
                               [errText rangeOfString:@"Permission denied" options:NSCaseInsensitiveSearch].location != NSNotFound ||
                               status == 1);
            [NSApp activateIgnoringOtherApps:YES];
            NSAlert *alert = [[NSAlert alloc] init];
            alert.alertStyle = NSAlertStyleInformational;
            if (permDenied) {
                alert.messageText = PadL(@"调节后置手电筒需要管理员权限", @"Administrator Privileges Required for Torch");
                alert.informativeText = PadL(@"调节后置手电筒亮度需要管理员授权，点击“授权并应用”即可立即生效。",
                                             @"Adjusting the rear torch requires administrator privileges. Click Authorize & Apply to continue.");
                [alert addButtonWithTitle:PadL(@"授权并应用", @"Authorize & Apply")];
                [alert addButtonWithTitle:PadL(@"取消", @"Cancel")];
                if ([alert runModal] == NSAlertFirstButtonReturn) {
                    NSString *shellCmd = (clamped == 0)
                        ? [NSString stringWithFormat:@"%s off", OPD2404_TORCH_BIN_PATH]
                        : [NSString stringWithFormat:@"%s on %d", OPD2404_TORCH_BIN_PATH, clamped];
                    [self runAuthorizedShellCommand:shellCmd
                                       verifySysctl:"hw.opd2404_torch"
                                        expectedVal:clamped
                                       featureLabel:PadL(@"后置手电筒", @"Rear Torch")];
                }
            } else {
                alert.messageText = PadL(@"无法调节后置手电筒", @"Unable to Control Rear Torch");
                alert.informativeText = PadL(@"暂时无法控制后置闪光灯，请确认硬件驱动已就绪后重试。",
                                             @"Unable to control the rear flash right now. Please try again later.");
                [alert addButtonWithTitle:PadL(@"好", @"OK")];
                [alert runModal];
            }
        });
    });
}

- (void)actionToggleTorch:(id)sender {
    (void)sender;
    int currentPct = 0;
    PadReadSysctlInt("hw.opd2404_torch", &currentPct);
    int target = opd2404_torch_next_toggle_percent(currentPct, 50);
    [self applyTorchPercent:target];
}

- (void)actionSetTorchLevel:(id)sender {
    NSMenuItem *item = [sender isKindOfClass:[NSMenuItem class]] ? (NSMenuItem *)sender : nil;
    NSNumber *num = [item.representedObject isKindOfClass:[NSNumber class]] ? item.representedObject : nil;
    if (!num) return;
    [self applyTorchPercent:num.intValue];
}

- (void)verifyControl:(const char *)key expected:(int)expected label:(NSString *)label {
    int actual = -1;
    BOOL readOK = PadReadControlValue(key, expected, &actual);
    PadPrivExecOutcome outcome = opd2404_classify_priv_exec_ex(true, 0, false, true, readOK, expected, actual);
    [self reportPrivilegedOutcome:outcome featureLabel:label errText:nil expected:expected actual:actual];
}

- (void)writeKernelIntSysctl:(const char *)key value:(int)val featureLabel:(NSString *)label {
    if (!opd2404_sysctl_key_is_allowed_write(key)) return;
    if (sysctlbyname(key, NULL, NULL, &val, sizeof(val)) == 0) {
        [self verifyControl:key expected:val label:label];
        return;
    }
    int err = errno;
    if (err == EPERM || err == EACCES) {
        [NSApp activateIgnoringOtherApps:YES];
        NSAlert *alert = [[NSAlert alloc] init];
        alert.alertStyle = NSAlertStyleInformational;
        alert.messageText = [NSString stringWithFormat:
            PadL(@"调整“%@”需要管理员权限", @"Administrator Privileges Required for %@"), label];
        alert.informativeText = [NSString stringWithFormat:
            PadL(@"更改“%@”设置需要管理员授权，点击“授权并应用”即可立即生效。",
                 @"Changing %@ requires administrator privileges. Click Authorize & Apply to continue."),
            label];
        [alert addButtonWithTitle:PadL(@"授权并应用", @"Authorize & Apply")];
        [alert addButtonWithTitle:PadL(@"取消", @"Cancel")];
        if ([alert runModal] == NSAlertFirstButtonReturn) {
            NSString *shellCmd = [NSString stringWithFormat:@"/usr/sbin/sysctl -w %s=%d", key, val];
            [self runAuthorizedShellCommand:shellCmd
                               verifySysctl:key
                                expectedVal:val
                               featureLabel:label];
        }
        return;
    }
    [NSApp activateIgnoringOtherApps:YES];
    NSAlert *fail = [[NSAlert alloc] init];
    fail.alertStyle = NSAlertStyleInformational;
    fail.messageText = [NSString stringWithFormat:PadL(@"无法调整“%@”", @"Unable to Change %@"), label];
    fail.informativeText = PadL(@"当前系统版本暂不支持此项硬件调节，请更新至新版系统后重试。",
                                @"This hardware control is not supported in the current system version.");
    [fail addButtonWithTitle:PadL(@"好", @"OK")];
    [fail runModal];
}

- (void)actionToggleMacKeys:(id)sender {
    (void)sender;
    int cur = 0;
    if (!PadReadSysctlInt(OPD2404_SYSCTL_POGO_MAC_KEYS, &cur)) {
        [self presentControlError:PadL(@"无法读取键盘映射。", @"Cannot read keyboard mapping.")];
        return;
    }
    int next = opd2404_pogo_mac_keys_toggle_target(cur);
    [self writeKernelIntSysctl:OPD2404_SYSCTL_POGO_MAC_KEYS
                         value:next
                  featureLabel:PadL(@"磁吸键盘 Mac 键位归位", @"Mac Keyboard Layout")];
}

- (void)actionToggleIdleDrop:(id)sender {
    (void)sender;
    int cur = 30;
    if (!PadReadSysctlInt(OPD2404_SYSCTL_PANEL_AUTO_MIN, &cur)) return;
    int next = opd2404_panel_idle_drop_toggle_target(cur);
    [self writeKernelIntSysctl:OPD2404_SYSCTL_PANEL_AUTO_MIN
                         value:next
                  featureLabel:PadL(@"提笔防断触 / 空闲降频", @"Stylus Anti-Drop / Idle Refresh")];
}

- (void)actionSetChargeLimit:(id)sender {
    NSMenuItem *item = [sender isKindOfClass:[NSMenuItem class]] ? (NSMenuItem *)sender : nil;
    NSNumber *num = [item.representedObject isKindOfClass:[NSNumber class]] ? item.representedObject : nil;
    if (!num) return;
    int pct = num.intValue;
    if (!opd2404_charge_limit_is_valid_preset(pct)) return;
    [self writeKernelIntSysctl:OPD2404_SYSCTL_CHARGE_LIMIT_PCT
                         value:pct
                  featureLabel:PadL(@"电池养护上限", @"Battery Charge Limit")];
}

- (void)actionSetNightShift:(id)sender {
    NSMenuItem *item = [sender isKindOfClass:[NSMenuItem class]] ? (NSMenuItem *)sender : nil;
    NSNumber *num = [item.representedObject isKindOfClass:[NSNumber class]] ? item.representedObject : nil;
    if (!num) return;
    int kelvin = num.intValue;
    if (!opd2404_night_shift_is_valid_preset(kelvin)) return;
    [self writeKernelIntSysctl:OPD2404_SYSCTL_NIGHT_SHIFT_K
                         value:kelvin
                  featureLabel:PadL(@"夜览护眼", @"Night Shift")];
}

- (void)actionToggleOskFocusMode:(id)sender {
    (void)sender;
    BOOL next = !PadOskFocusModeEnabled();
    BOOL hasTouchIme = (access(PAD_TOUCH_IME_PATH, F_OK) == 0);
    if (!hasTouchIme && next && gAxTrusted && !gAxTrusted()) {
        [NSApp activateIgnoringOtherApps:YES];
        NSAlert *alert = [[NSAlert alloc] init];
        alert.alertStyle = NSAlertStyleInformational;
        alert.messageText = PadL(@"启用半屏触控键盘需要辅助功能权限",
                                 @"Accessibility Permission Needed for Touch Keyboard");
        alert.informativeText = PadL(@"请在“系统设置 > 隐私与安全性 > 辅助功能”中允许屏幕键盘服务检测输入框焦点；未授权时将回退为系统虚拟键盘以确保正常输入。",
                                     @"Allow the keyboard service in System Settings > Privacy & Security > Accessibility to detect focused text inputs. Without permission, it falls back to the system keyboard.");
        [alert addButtonWithTitle:PadL(@"仍然启用", @"Enable Anyway")];
        [alert addButtonWithTitle:PadL(@"打开系统设置", @"Open Settings")];
        NSModalResponse resp = [alert runModal];
        if (resp == NSAlertSecondButtonReturn) {
            NSURL *url = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"];
            if (url) [[NSWorkspace sharedWorkspace] openURL:url];
        }
    }
    if (!PadSetOskFocusModeEnabled(next) || PadOskFocusModeEnabled() != next) {
        [self presentControlError:PadL(@"软键盘偏好未生效。", @"Could not apply keyboard preferences.")];
    }
    [self refreshAfterControlChange];
}

- (void)actionToggleOsk:(id)sender {
    (void)sender;
    if (access(PAD_OSK_BIN_PATH, X_OK) == 0) {
        NSTask *task = [[NSTask alloc] init];
        task.executableURL = [NSURL fileURLWithPath:@PAD_OSK_BIN_PATH];
        task.arguments = @[@"--toggle"];
        task.terminationHandler = ^(NSTask *finished) {
            dispatch_async(dispatch_get_main_queue(), ^{
                if (finished.terminationStatus != 0) {
                    [self presentControlError:PadL(@"键盘服务未能切换显示状态。", @"Keyboard service failed to toggle visibility.")];
                }
                if (self.popover.isShown) {
                    [self pushSnapshotToPopover];
                    [self refreshPopoverAndBarAsync];
                }
            });
        };
        NSError *err = nil;
        if ([task launchAndReturnError:&err]) {
            return;
        }
    }
    [self presentControlError:PadL(@"无法启动软键盘组件，请检查安装状态。", @"Unable to launch the keyboard helper.")];
    NSURL *url = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.Accessibility-Settings.extension"];
    if (url) {
        [[NSWorkspace sharedWorkspace] openURL:url];
    }
}

- (void)actionRestartAndroid:(id)sender {
    (void)sender;
    [self confirmAndRestartTo:@"android" title:@"Android"];
}

- (void)actionRestartMenu:(id)sender {
    (void)sender;
    [self confirmAndRestartTo:@"menu" title:PadL(@"启动菜单", @"Boot Menu")];
}

- (void)actionRestartFastboot:(id)sender {
    (void)sender;
    [self confirmAndRestartTo:@"fastboot" title:@"Fastboot"];
}

- (void)actionExportDiagnostics:(id)sender {
    (void)sender;
    NSDateFormatter *fmt = [[NSDateFormatter alloc] init];
    fmt.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"];
    fmt.dateFormat = @"yyyyMMdd-HHmmss";
    NSString *stamp = [fmt stringFromDate:[NSDate date]];
    NSString *desktop = [NSSearchPathForDirectoriesInDomains(NSDesktopDirectory, NSUserDomainMask, YES) firstObject]
        ?: NSTemporaryDirectory();
    NSString *filePath = [desktop stringByAppendingPathComponent:
        [NSString stringWithFormat:@"OPD2404-Diag-%@.txt", stamp]];

    NSMutableString *out = [NSMutableString string];
    NSString *ver = PadCurrentProjectVersion();
    [out appendFormat:@"OnePlus Pad Pro (OPD2404) Hardware Diagnostics\nGenerated: %@\nPadCompanion Version: %@\nmacOS: %@\n\n",
                      stamp, ver, [NSProcessInfo processInfo].operatingSystemVersionString];

    PadBatteryMetrics bat = PadReadBatteryMetrics();
    NSString *batLine = PadBatterySummaryText(&bat);
    PadChargerDetail chg = PadReadChargerDetail();
    NSString *chgLine = PadChargerSummaryText(&bat, &chg);
    [out appendFormat:@"[Battery]\n%@\n", batLine ?: @"unavailable"];
    if (chgLine) {
        [out appendFormat:@"%@\n", chgLine];
    }
    [out appendString:@"\n"];

    int touchRotDeg = -1;
    BOOL hasTouchRot = PadReadSysctlInt(OPD2404_SYSCTL_TOUCH_ROTATION, &touchRotDeg);
    int panelHz = 0;
    BOOL hasPanelHz = PadReadSysctlInt("hw.opd2404_panel_hz", &panelHz);
    int autoMinHz = -1;
    BOOL hasAutoMinHz = PadReadSysctlInt(OPD2404_SYSCTL_PANEL_AUTO_MIN, &autoMinHz);
    int macKeysVal = -1;
    BOOL hasMacKeys = PadReadSysctlInt(OPD2404_SYSCTL_POGO_MAC_KEYS, &macKeysVal);
    int torchPct = 0;
    BOOL hasTorch = PadReadSysctlInt("hw.opd2404_torch", &torchPct);
    int chargeLimitPct = 0;
    BOOL hasChargeLimit = PadReadSysctlInt(OPD2404_SYSCTL_CHARGE_LIMIT_PCT, &chargeLimitPct);
    int nightShiftK = 0;
    BOOL hasNightShift = PadReadSysctlInt(OPD2404_SYSCTL_NIGHT_SHIFT_K, &nightShiftK);
    int wifiReady = 0;
    BOOL hasWifiReady = PadReadSysctlInt("machdep.opd2404_wifi_ready", &wifiReady);
    int airportdPid = 0;
    BOOL hasAirportdPid = PadReadSysctlInt("machdep.opd2404_wifi_airportd_pid", &airportdPid);

    const char *updStateStr = "unknown";
    if (self.lastUpdateState == PAD_UPDATE_STATE_UP_TO_DATE) updStateStr = "up_to_date";
    else if (self.lastUpdateState == PAD_UPDATE_STATE_AVAILABLE) updStateStr = "update_available";
    else if (self.lastUpdateState == PAD_UPDATE_STATE_ERROR) updStateStr = "error";

    [out appendString:@"[UX & Companion Summary]\n"];
    [out appendFormat:@"Thermal Pressure: %@\n", PadThermalLabel()];
    [out appendFormat:@"Low Power Mode: %@\n", [NSProcessInfo processInfo].lowPowerModeEnabled ? @"enabled" : @"disabled"];
    [out appendFormat:@"Auto-Rotate Lock: %@\n", PadAutoRotateIsLocked() ? @"locked" : @"unlocked"];
    [out appendFormat:@"Touch Rotation: %@\n", hasTouchRot ? [NSString stringWithFormat:@"%d deg", touchRotDeg] : @"unavailable"];
    [out appendFormat:@"Panel Refresh: %@ (auto_min_hz=%@)\n",
                      hasPanelHz ? [NSString stringWithFormat:@"%d Hz", panelHz] : @"unavailable",
                      hasAutoMinHz ? [NSString stringWithFormat:@"%d", autoMinHz] : @"unavailable"];
    [out appendFormat:@"OSK Mode: %@\n", PadOskFocusModeEnabled() ? @"focus" : @"always"];
    [out appendFormat:@"Pogo Mac Keys: %@\n", hasMacKeys ? (macKeysVal ? @"enabled" : @"disabled") : @"unavailable"];
    [out appendFormat:@"Charge Limit: %@\n", hasChargeLimit ? [NSString stringWithFormat:@"%d%%", chargeLimitPct] : @"unavailable"];
    [out appendFormat:@"Night Shift: %@\n",
                      hasNightShift ? (nightShiftK > 0 ? [NSString stringWithFormat:@"%dK", nightShiftK] : @"off") : @"unavailable"];
    [out appendFormat:@"Rear Torch: %@\n", hasTorch ? [NSString stringWithFormat:@"%d%%", torchPct] : @"unavailable"];
    [out appendFormat:@"Wi-Fi Ready: %@ (airportd_pid=%@)\n",
                      hasWifiReady ? (wifiReady ? @"yes" : @"no") : @"unavailable",
                      hasAirportdPid ? [NSString stringWithFormat:@"%d", airportdPid] : @"unavailable"];
    NSString *crashSummary = PadReadSysctlString(OPD2404_SYSCTL_CRASHLOG_STATUS, 512);
    [out appendFormat:@"Crash Blackbox: %@\n",
                      crashSummary.length > 0
                          ? [crashSummary stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]]
                          : @"unavailable"];
    [out appendFormat:@"Update Preflight: state=%s channel=%s remote=%@ prerelease=%@\n\n",
                      updStateStr, self.allowPrereleaseUpdates ? "beta" : "stable",
                      self.lastCheckedTag ?: @"none", self.lastCheckedPrerelease ? @"yes" : @"no"];

    static const char *const kDiagKeys[] = {
        "hw.opd2404_wifi_status",
        "hw.opd2404_bluetooth_status",
        "hw.opd2404_cpufreq_status",
        "hw.opd2404_thermal_status",
        "hw.opd2404_sensors_status",
        OPD2404_SYSCTL_PEN_STATUS,
        "hw.opd2404_pencil_status",
        "hw.opd2404_charger_status",
        OPD2404_SYSCTL_CHARGE_POLICY_STATUS,
        OPD2404_SYSCTL_CRASHLOG_STATUS,
        "hw.opd2404_input_status",
        "hw.opd2404_sleep_status",
        "hw.opd2404_usb_status",
        "hw.opd2404_dp_status",
    };
    for (size_t i = 0; i < sizeof(kDiagKeys) / sizeof(kDiagKeys[0]); ++i) {
        NSString *val = PadReadSysctlString(kDiagKeys[i], 8192);
        [out appendFormat:@"[%s]\n%@\n\n", kDiagKeys[i], val ?: @"(unavailable)"];
    }

    if (hasTorch) {
        [out appendFormat:@"[hw.opd2404_torch]\n%d%%\n\n", torchPct];
    }

    NSError *writeErr = nil;
    NSData *bytes = [out dataUsingEncoding:NSUTF8StringEncoding];
    BOOL ok = (bytes != nil) && [bytes writeToFile:filePath options:NSDataWritingAtomic error:&writeErr];
    if (ok) {
        ok = [[NSFileManager defaultManager] setAttributes:@{ NSFilePosixPermissions: @(0600) }
                                              ofItemAtPath:filePath
                                                     error:&writeErr];
    }

    [NSApp activateIgnoringOtherApps:YES];
    NSAlert *alert = [[NSAlert alloc] init];
    if (ok) {
        alert.alertStyle = NSAlertStyleInformational;
        alert.messageText = PadL(@"已导出硬件诊断报告", @"Diagnostics Report Exported");
        alert.informativeText = [NSString stringWithFormat:
            PadL(@"已保存至：\n%@\n\n报告仅包含只读硬件遥测信息，不含账号或 Wi-Fi 密码。",
                 @"Saved to:\n%@\n\nContains read-only hardware telemetry only (no credentials)."),
            filePath];
        [alert addButtonWithTitle:PadL(@"在访达中显示", @"Reveal in Finder")];
        [alert addButtonWithTitle:PadL(@"关闭", @"Close")];
        if ([alert runModal] == NSAlertFirstButtonReturn) {
            [[NSWorkspace sharedWorkspace] activateFileViewerSelectingURLs:@[[NSURL fileURLWithPath:filePath]]];
        }
    } else {
        NSLog(@"[PadCompanion] export diagnostics failed (%@): %@", filePath, writeErr);
        alert.alertStyle = NSAlertStyleWarning;
        alert.messageText = PadL(@"导出诊断报告失败", @"Failed to Export Diagnostics");
        alert.informativeText = PadL(@"无法写入诊断报告文件，请检查桌面目录权限或磁盘空间后重试。",
                                     @"Unable to save the diagnostics report. Check folder permissions and free space.");
        [alert runModal];
    }
}

- (void)actionOpenReleasesPage:(id)sender {
    (void)sender;
    NSString *fallback = @"https://github.com/xin1104/oneplus-pad-pro-macos/releases";
    NSString *chosen = (self.lastCheckedUrl && opd2404_is_safe_release_url(self.lastCheckedUrl.UTF8String))
        ? self.lastCheckedUrl : fallback;
    NSURL *target = [NSURL URLWithString:chosen];
    if (target) {
        [[NSWorkspace sharedWorkspace] openURL:target];
    }
}

- (void)ensureUpdateWindowController {
    if (!self.updateWindowController) {
        self.updateWindowController = [[CaihongUpdateWindowController alloc] init];
        self.updateWindowController.delegate = self;
    }
}

- (void)actionShowUpdateWindow:(id)sender {
    (void)sender;
    [self closePopoverIfShown];
    [self ensureUpdateWindowController];
    if (!self.otaSnapshot) {
        self.otaSnapshot = [[CaihongOtaSnapshot alloc] init];
    }
    [self.updateWindowController applySnapshot:self.otaSnapshot currentVersion:PadCurrentProjectVersion()];
    [self.updateWindowController showAndFocus];
    [self pollOtaStatus];
}

- (CaihongOtaSnapshot *)fetchOtaSnapshotFromDaemonWithAllowPrerelease:(BOOL)allowPrerelease
                                                        isRollbackOut:(BOOL *)isRollbackOut
                                                   hasAuthoritativeJob:(BOOL *)hasAuthoritativeJobOut {
    if (isRollbackOut) *isRollbackOut = NO;
    if (hasAuthoritativeJobOut) *hasAuthoritativeJobOut = NO;
    NSString *err = nil;
    NSString *detailReply = PadBootdRequest(@"ota-detail", &err);
    if (detailReply && [detailReply hasPrefix:@"OK {"]) {
        NSString *jsonStr = [detailReply substringFromIndex:3];
        NSData *jsonData = [jsonStr dataUsingEncoding:NSUTF8StringEncoding];
        id parsed = jsonData ? [NSJSONSerialization JSONObjectWithData:jsonData options:0 error:nil] : nil;
        if ([parsed isKindOfClass:[NSDictionary class]] &&
            [@[@"idle", @"running", @"done", @"error", @"cancelled"] containsObject:parsed[@"state"]] &&
            [parsed[@"percent"] isKindOfClass:[NSNumber class]] &&
            [parsed[@"percent"] longLongValue] >= 0 && [parsed[@"percent"] longLongValue] <= 100) {
            NSDictionary *d = (NSDictionary *)parsed;
            CaihongOtaSnapshot *snap = [[CaihongOtaSnapshot alloc] init];
            NSString *st = [d[@"state"] isKindOfClass:[NSString class]] ? d[@"state"] : @"idle";
            if ([st isEqualToString:@"running"]) snap.state = CaihongOtaRunning;
            else if ([st isEqualToString:@"done"]) snap.state = CaihongOtaDone;
            else if ([st isEqualToString:@"cancelled"]) snap.state = CaihongOtaCancelled;
            else if ([st isEqualToString:@"error"]) snap.state = CaihongOtaError;
            else snap.state = CaihongOtaIdle;
            snap.percent = [d[@"percent"] respondsToSelector:@selector(intValue)] ? [d[@"percent"] intValue] : 0;
            snap.exactPercent = [d[@"exact_percent"] respondsToSelector:@selector(intValue)] ? [d[@"exact_percent"] intValue] : snap.percent;
            snap.code = [d[@"code"] respondsToSelector:@selector(intValue)] ? [d[@"code"] intValue] : 0;
            snap.allowPrerelease = [d[@"allow_prerelease"] respondsToSelector:@selector(boolValue)] ? [d[@"allow_prerelease"] boolValue] : allowPrerelease;
            snap.stage = [d[@"stage"] isKindOfClass:[NSString class]] ? d[@"stage"] : @"";
            snap.failedStage = [d[@"failed_stage"] isKindOfClass:[NSString class]] ? d[@"failed_stage"] : @"";
            snap.errorCategory = [d[@"error_category"] isKindOfClass:[NSString class]] ? d[@"error_category"] : @"";
            snap.version = [d[@"version"] isKindOfClass:[NSString class]] ? d[@"version"] : @"";
            snap.currentFile = [d[@"file"] isKindOfClass:[NSString class]] ? d[@"file"] : @"";
            snap.doneBytes = [d[@"done"] respondsToSelector:@selector(longLongValue)] ? [d[@"done"] longLongValue] : 0;
            snap.totalBytes = [d[@"total"] respondsToSelector:@selector(longLongValue)] ? [d[@"total"] longLongValue] : 0;
            snap.resumedBytes = [d[@"resumed"] respondsToSelector:@selector(longLongValue)] ? [d[@"resumed"] longLongValue] : 0;
            snap.bps = [d[@"bps"] respondsToSelector:@selector(longLongValue)] ? [d[@"bps"] longLongValue] : 0;
            snap.retry = [d[@"retry"] respondsToSelector:@selector(intValue)] ? [d[@"retry"] intValue] : 0;
            snap.maxRetry = [d[@"max_retry"] respondsToSelector:@selector(intValue)] ? [d[@"max_retry"] intValue] : 0;
            if (snap.exactPercent < snap.percent || snap.exactPercent > 100) snap.exactPercent = snap.percent;
            if (snap.doneBytes < 0 || snap.totalBytes < 0 || snap.resumedBytes < 0 || snap.bps < 0 ||
                snap.retry < 0 || snap.maxRetry < 0 || snap.maxRetry > 1000 || snap.retry > 1000) return nil;
            NSString *job = [d[@"job"] isKindOfClass:[NSString class]] ? d[@"job"] : @"";
            BOOL isRb = [job isEqualToString:@"rollback"] || PadOtaSnapshotIndicatesRollback(snap);
            if (snap.state == CaihongOtaIdle) isRb = NO;
            snap.isRollback = isRb;
            NSString *rawMsg = [d[@"msg"] isKindOfClass:[NSString class]] ? d[@"msg"] : @"";
            snap.message = PadOtaDaemonMessage(snap, rawMsg);
            if (isRollbackOut) *isRollbackOut = isRb;
            if (hasAuthoritativeJobOut) *hasAuthoritativeJobOut = (job.length > 0);
            return snap;
        }
    }

    /* 兼容旧版 boot-switch daemon 的纯文本 ota-status 响应 */
    NSString *reply = PadBootdRequest(@"ota-status", &err);
    if (![reply hasPrefix:@"OK state="]) return nil;
    CaihongOtaSnapshot *snap = [[CaihongOtaSnapshot alloc] init];
    NSString *st = @"idle";
    for (NSString *tok in [reply componentsSeparatedByCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]]) {
        if ([tok hasPrefix:@"state="]) st = [tok substringFromIndex:6];
        else if ([tok hasPrefix:@"stage="]) snap.stage = [tok substringFromIndex:6];
        else if ([tok hasPrefix:@"percent="]) snap.percent = [[tok substringFromIndex:8] intValue];
        else if ([tok hasPrefix:@"code="]) snap.code = [[tok substringFromIndex:5] intValue];
        else if ([tok hasPrefix:@"error_category="]) snap.errorCategory = [tok substringFromIndex:@"error_category=".length];
    }
    if (snap.percent < 0 || snap.percent > 100 ||
        ![@[@"idle", @"running", @"done", @"error", @"cancelled"] containsObject:st]) return nil;
    snap.exactPercent = snap.percent;
    snap.allowPrerelease = allowPrerelease;
    if ([st isEqualToString:@"running"]) snap.state = CaihongOtaRunning;
    else if ([st isEqualToString:@"done"]) snap.state = CaihongOtaDone;
    else if ([st isEqualToString:@"cancelled"]) snap.state = CaihongOtaCancelled;
    else if ([st isEqualToString:@"error"]) snap.state = CaihongOtaError;
    else snap.state = CaihongOtaIdle;
    BOOL legacyRollback = PadOtaSnapshotIndicatesRollback(snap);
    snap.isRollback = legacyRollback;
    snap.message = PadOtaDaemonMessage(snap, nil);
    if (isRollbackOut) *isRollbackOut = legacyRollback;
    return snap;
}

- (void)startOtaPolling {
    [self.otaPollTimer invalidate];
    __weak typeof(self) weakSelf = self;
    self.otaPollTimer = [NSTimer scheduledTimerWithTimeInterval:0.5
                                                        repeats:YES
                                                          block:^(NSTimer * _Nonnull timer) {
        (void)timer;
        [weakSelf pollOtaStatus];
    }];
}

- (void)pollOtaStatus {
    if (self.otaPollInFlight || self.otaCommandPending || !self.otaPollQueue) return;
    /* 派发至后台串行队列前在主线程捕获渠道快照，避免跨线程直接读取属性 */
    BOOL allowPrerelease = self.allowPrereleaseUpdates;
    NSUInteger generation = self.otaGeneration;
    self.otaPollInFlight = YES;
    __weak typeof(self) weakSelf = self;
    dispatch_async(self.otaPollQueue, ^{
        BOOL daemonIsRollback = NO;
        BOOL hasAuthoritativeJob = NO;
        CaihongOtaSnapshot *snap = [weakSelf fetchOtaSnapshotFromDaemonWithAllowPrerelease:allowPrerelease
                                                                             isRollbackOut:&daemonIsRollback
                                                                        hasAuthoritativeJob:&hasAuthoritativeJob];
        dispatch_async(dispatch_get_main_queue(), ^{
            __strong typeof(weakSelf) strongSelf = weakSelf;
            if (!strongSelf) return;
            strongSelf.otaPollInFlight = NO;
            if (generation != strongSelf.otaGeneration) return;
            if (!snap) {
                if (strongSelf.otaSnapshot && (strongSelf.updatingOnline || strongSelf.updateWindowController.window.isVisible)) {
                    strongSelf.otaSnapshot.bps = 0;
                    strongSelf.otaSnapshot.message = PadL(@"正在等待后台更新服务响应…", @"Waiting for update service…");
                    if (strongSelf.updateWindowController) {
                        [strongSelf.updateWindowController applySnapshot:strongSelf.otaSnapshot currentVersion:PadCurrentProjectVersion()];
                    }
                    if (strongSelf.popover.isShown) [strongSelf pushSnapshotToPopover];
                }
                return;
            }

            CaihongOtaRunState prevState = strongSelf.otaSnapshot ? strongSelf.otaSnapshot.state : CaihongOtaIdle;
            if (snap.state == CaihongOtaIdle) {
                /* 若上次仅为本地回退 IPC 启动失败且后台仍为空闲，保留本地回退失败终态供用户明确处理或清除 */
                if (strongSelf.otaJobIsRollback && prevState == CaihongOtaError && !strongSelf.updatingOnline) {
                    if (strongSelf.updateWindowController) {
                        [strongSelf.updateWindowController applySnapshot:strongSelf.otaSnapshot currentVersion:PadCurrentProjectVersion()];
                    }
                    if (strongSelf.popover.isShown) [strongSelf pushSnapshotToPopover];
                    return;
                }
                strongSelf.otaJobIsRollback = NO;
                snap.isRollback = NO;
            } else if (hasAuthoritativeJob) {
                strongSelf.otaJobIsRollback = daemonIsRollback;
                snap.isRollback = daemonIsRollback;
            } else {
                if (daemonIsRollback) {
                    strongSelf.otaJobIsRollback = YES;
                }
                PadSetOtaSnapshotJob(snap, strongSelf.otaJobIsRollback);
            }
            strongSelf.otaSnapshot = snap;
            strongSelf.otaPercent = snap.exactPercent > snap.percent ? snap.exactPercent : snap.percent;
            strongSelf.otaStage = snap.stage ?: @"";
            PadGhPart core[3];
            const char *pre = NULL;
            if (!snap.isRollback && snap.version.length > 0 && padGhVersion(snap.version.UTF8String, core, &pre)) {
                NSString *bare = [snap.version hasPrefix:@"v"] ? [snap.version substringFromIndex:1] : snap.version;
                strongSelf.otaPendingTag = [@"v" stringByAppendingString:bare];
            }
            if (!snap.isRollback && snap.state != CaihongOtaIdle) {
                strongSelf.otaPendingPrerelease = snap.allowPrerelease;
            }

            if (snap.state == CaihongOtaIdle) {
                if (strongSelf.updatingOnline || prevState != CaihongOtaIdle || strongSelf.updateWindowController.window.isVisible) {
                    strongSelf.updatingOnline = NO;
                    strongSelf.otaJobIsRollback = NO;
                    [strongSelf.otaPollTimer invalidate];
                    strongSelf.otaPollTimer = nil;
                    [strongSelf refreshAfterControlChange];
                    if (strongSelf.updateWindowController) {
                        [strongSelf.updateWindowController applySnapshot:snap currentVersion:PadCurrentProjectVersion()];
                    }
                }
                return;
            }

            if (snap.state == CaihongOtaRunning) {
                strongSelf.updatingOnline = YES;
                if (!strongSelf.otaPollTimer) {
                    [strongSelf startOtaPolling];
                }
                if (strongSelf.updateWindowController) {
                    [strongSelf.updateWindowController applySnapshot:snap currentVersion:PadCurrentProjectVersion()];
                }
                if (strongSelf.popover.isShown) [strongSelf pushSnapshotToPopover];
                return;
            }

            /* 完成、取消或失败：停止高频轮询，区分在线升级与版本回退并刷新引导槽状态 */
            [strongSelf.otaPollTimer invalidate];
            strongSelf.otaPollTimer = nil;
            strongSelf.updatingOnline = NO;
            BOOL isRollback = snap.isRollback || strongSelf.otaJobIsRollback;
            [strongSelf refreshBootStatus];
            [strongSelf refreshAfterControlChange];

            if (isRollback) {
                if (strongSelf.updateWindowController) {
                    [strongSelf.updateWindowController applySnapshot:snap currentVersion:PadCurrentProjectVersion()];
                }
                if (prevState == CaihongOtaRunning) {
                    [NSApp activateIgnoringOtherApps:YES];
                    NSAlert *res = [[NSAlert alloc] init];
                    if (snap.state == CaihongOtaDone) {
                        res.alertStyle = NSAlertStyleInformational;
                        res.messageText = PadL(@"已切换至上一引导版本", @"Rolled Back to Previous Version");
                        res.informativeText = PadSanitizedOtaUserMessage(
                            snap.message.length > 0
                                ? snap.message
                                : PadL(@"启动文件校验通过，重启后即可进入上一版本。",
                                       @"Boot files verified. Restart to boot the previous version."),
                            snap.errorCategory, YES);
                        [res addButtonWithTitle:PadL(@"立即重启", @"Restart Now")];
                        [res addButtonWithTitle:PadL(@"稍后重启", @"Restart Later")];
                        if ([res runModal] == NSAlertFirstButtonReturn) {
                            [strongSelf sendPowerCommand:@"restart macos"];
                        }
                    } else {
                        res.alertStyle = NSAlertStyleWarning;
                        res.messageText = PadL(@"回退未完成", @"Rollback Failed");
                        res.informativeText = PadSanitizedOtaUserMessage(snap.message, snap.errorCategory, YES);
                        [res addButtonWithTitle:PadL(@"好", @"OK")];
                        [res runModal];
                    }
                }
                return;
            }

            [strongSelf ensureUpdateWindowController];
            [strongSelf.updateWindowController applySnapshot:snap currentVersion:PadCurrentProjectVersion()];
            if (prevState == CaihongOtaRunning) {
                [strongSelf.updateWindowController showAndFocus];
            }
        });
    });
}

- (void)applySyncedDaemonOtaSnapshot:(CaihongOtaSnapshot *)snap
                      daemonIsRollback:(BOOL)daemonIsRollback
                   hasAuthoritativeJob:(BOOL)hasAuthoritativeJob
                    defaultIsRollback:(BOOL)defaultIsRollback
                         showRollbackUI:(BOOL)showRollbackUI {
    BOOL effRollback = hasAuthoritativeJob ? daemonIsRollback : (daemonIsRollback || defaultIsRollback);
    self.otaJobIsRollback = effRollback;
    PadSetOtaSnapshotJob(snap, effRollback);
    self.otaSnapshot = snap;
    self.otaPercent = snap.exactPercent > snap.percent ? snap.exactPercent : snap.percent;
    self.otaStage = snap.stage ?: @"";

    if (snap.state == CaihongOtaRunning) {
        self.updatingOnline = YES;
        [self startOtaPolling];
        if (!effRollback) [self ensureUpdateWindowController];
        if (self.updateWindowController) {
            [self.updateWindowController applySnapshot:snap currentVersion:PadCurrentProjectVersion()];
            if (!effRollback) [self.updateWindowController showAndFocus];
        }
        [self refreshAfterControlChange];
        return;
    }

    [self.otaPollTimer invalidate];
    self.otaPollTimer = nil;
    self.updatingOnline = NO;
    [self refreshBootStatus];
    [self refreshAfterControlChange];

    if (effRollback) {
        if (self.updateWindowController) {
            [self.updateWindowController applySnapshot:snap currentVersion:PadCurrentProjectVersion()];
        }
        if (showRollbackUI) {
            [NSApp activateIgnoringOtherApps:YES];
            NSAlert *res = [[NSAlert alloc] init];
            if (snap.state == CaihongOtaDone) {
                res.alertStyle = NSAlertStyleInformational;
                res.messageText = PadL(@"已切换至上一引导版本", @"Rolled Back to Previous Version");
                res.informativeText = PadSanitizedOtaUserMessage(
                    snap.message.length > 0
                        ? snap.message
                        : PadL(@"启动文件校验通过，重启后即可进入上一版本。",
                               @"Boot files verified. Restart to boot the previous version."),
                    snap.errorCategory, YES);
                [res addButtonWithTitle:PadL(@"立即重启", @"Restart Now")];
                [res addButtonWithTitle:PadL(@"稍后重启", @"Restart Later")];
                if ([res runModal] == NSAlertFirstButtonReturn) {
                    [self sendPowerCommand:@"restart macos"];
                }
            } else {
                res.alertStyle = NSAlertStyleWarning;
                res.messageText = PadL(@"回退未完成", @"Rollback Failed");
                res.informativeText = PadSanitizedOtaUserMessage(snap.message, snap.errorCategory, YES);
                [res addButtonWithTitle:PadL(@"好", @"OK")];
                [res runModal];
            }
        }
        return;
    }

    [self ensureUpdateWindowController];
    [self.updateWindowController applySnapshot:snap currentVersion:PadCurrentProjectVersion()];
    [self.updateWindowController showAndFocus];
}

- (void)reconcileOtaLaunchFailure:(NSString *)err
                       isRollback:(BOOL)isRollback
                          normTag:(NSString *)normTag
                  allowPrerelease:(BOOL)allowPre
                       generation:(NSUInteger)generation {
    __weak typeof(self) weakSelf = self;
    dispatch_async(self.otaPollQueue, ^{
        BOOL daemonIsRollback = NO;
        BOOL hasAuthoritativeJob = NO;
        CaihongOtaSnapshot *snap = [weakSelf fetchOtaSnapshotFromDaemonWithAllowPrerelease:allowPre
                                                                             isRollbackOut:&daemonIsRollback
                                                                        hasAuthoritativeJob:&hasAuthoritativeJob];
        dispatch_async(dispatch_get_main_queue(), ^{
            __strong typeof(weakSelf) strongSelf = weakSelf;
            if (!strongSelf || generation != strongSelf.otaGeneration) return;
            strongSelf.otaCommandPending = NO;
            if (snap && snap.state != CaihongOtaIdle) {
                [strongSelf applySyncedDaemonOtaSnapshot:snap
                                        daemonIsRollback:daemonIsRollback
                                     hasAuthoritativeJob:hasAuthoritativeJob
                                      defaultIsRollback:isRollback
                                          showRollbackUI:YES];
                return;
            }

            NSString *cleanMsg = PadLocalizedBootdError(err);
            strongSelf.updatingOnline = NO;
            if (isRollback) {
                /* 保留 isRollback = YES 语义，防止失败状态误渲染为更新断点续传或误触发 ota-start */
                strongSelf.otaJobIsRollback = YES;
                strongSelf.otaStage = @"failed";
                CaihongOtaSnapshot *failSnap = [[CaihongOtaSnapshot alloc] init];
                failSnap.state = CaihongOtaError;
                failSnap.isRollback = YES;
                failSnap.stage = @"failed";
                failSnap.failedStage = @"rollback";
                failSnap.message = cleanMsg;
                strongSelf.otaSnapshot = failSnap;
                if (strongSelf.updateWindowController) {
                    [strongSelf.updateWindowController applySnapshot:failSnap currentVersion:PadCurrentProjectVersion()];
                }
                [strongSelf refreshAfterControlChange];
                [NSApp activateIgnoringOtherApps:YES];
                NSAlert *res = [[NSAlert alloc] init];
                res.alertStyle = NSAlertStyleWarning;
                res.messageText = PadL(@"回退未完成", @"Rollback Failed");
                res.informativeText = cleanMsg;
                [res addButtonWithTitle:PadL(@"好", @"OK")];
                [res runModal];
                return;
            }

            CaihongOtaSnapshot *failSnap = [[CaihongOtaSnapshot alloc] init];
            failSnap.state = CaihongOtaError;
            failSnap.allowPrerelease = allowPre;
            failSnap.stage = @"failed";
            failSnap.failedStage = @"starting";
            failSnap.version = normTag ? [normTag substringFromIndex:1] : @"";
            failSnap.message = cleanMsg;
            strongSelf.otaSnapshot = failSnap;
            [strongSelf ensureUpdateWindowController];
            [strongSelf.updateWindowController applySnapshot:failSnap currentVersion:PadCurrentProjectVersion()];
            [strongSelf.updateWindowController showAndFocus];
            [strongSelf refreshAfterControlChange];
        });
    });
}

- (void)launchOnlineUpdateCommandWithTag:(NSString *)cleanTag
                         allowPrerelease:(BOOL)allowPre
                          forceReinstall:(BOOL)forceReinstall {
    if (self.otaCommandPending || self.updatingOnline) return;
    NSString *normTag = nil;
    if (cleanTag.length > 0) {
        NSString *bare = [cleanTag hasPrefix:@"v"] ? [cleanTag substringFromIndex:1] : cleanTag;
        normTag = [@"v" stringByAppendingString:bare];
    }
    /* 先保存待重试参数，即使本次启动请求短暂失败，重试按钮也能精准复用目标版本与渠道 */
    self.otaPendingTag = normTag;
    self.otaPendingPrerelease = allowPre;
    self.otaPendingForceReinstall = forceReinstall;

    NSString *cmd = nil;
    if (forceReinstall) {
        cmd = normTag
            ? [NSString stringWithFormat:@"ota-start --reinstall %@", normTag]
            : (allowPre ? @"ota-start --reinstall --prerelease" : @"ota-start --reinstall");
    } else {
        cmd = normTag
            ? [NSString stringWithFormat:@"ota-start %@", normTag]
            : (allowPre ? @"ota-start --prerelease" : @"ota-start");
    }
    /* 先显示准备状态，再异步发送指令。旧轮询结果不得覆盖新任务。 */
    NSUInteger generation = ++self.otaGeneration;
    self.otaCommandPending = YES;
    self.otaJobIsRollback = NO;
    self.updatingOnline = YES;
    self.otaPercent = 0;
    self.otaStage = @"starting";

    CaihongOtaSnapshot *initSnap = [[CaihongOtaSnapshot alloc] init];
    initSnap.state = CaihongOtaRunning;
    initSnap.allowPrerelease = allowPre;
    initSnap.stage = @"starting";
    initSnap.version = normTag ? [normTag substringFromIndex:1] : @"";
    initSnap.message = PadL(@"正在准备本机更新环境…", @"Preparing update runtime…");
    self.otaSnapshot = initSnap;

    [self closePopoverIfShown];
    [self ensureUpdateWindowController];
    [self.updateWindowController applySnapshot:initSnap currentVersion:PadCurrentProjectVersion()];
    [self.updateWindowController showAndFocus];
    [self refreshAfterControlChange];
    [self requestBootCommand:cmd completion:^(NSString *reply, NSString *err) {
        if (!reply || ![reply hasPrefix:@"OK"]) {
            [self reconcileOtaLaunchFailure:err
                                 isRollback:NO
                                    normTag:normTag
                            allowPrerelease:allowPre
                                 generation:generation];
            return;
        }
        self.otaCommandPending = NO;
        [self startOtaPolling];
        [self pollOtaStatus];
    }];
}

- (void)launchOnlineUpdateCommandWithTag:(NSString *)cleanTag allowPrerelease:(BOOL)allowPre {
    [self launchOnlineUpdateCommandWithTag:cleanTag allowPrerelease:allowPre forceReinstall:NO];
}

- (void)runOnlineUpdateWithTag:(NSString *)tag forceReinstall:(BOOL)forceReinstall {
    if (self.updatingOnline || self.otaCommandPending) {
        if (self.otaJobIsRollback) {
            [self presentControlError:PadL(@"正在回退引导版本，请等待当前任务完成。",
                                           @"A boot rollback is currently in progress. Please wait for it to finish.")];
        } else {
            [self actionShowUpdateWindow:nil];
        }
        return;
    }
    if (access(PAD_UPDATE_BIN_PATH, X_OK) != 0) {
        [NSApp activateIgnoringOtherApps:YES];
        NSAlert *alert = [[NSAlert alloc] init];
        alert.alertStyle = NSAlertStyleInformational;
        alert.messageText = PadL(@"未检测到在线升级组件", @"Online Updater Not Installed");
        alert.informativeText = PadL(@"当前系统未预装内置在线升级工具，请前往项目发布页面下载新版升级。",
                                     @"The built-in online updater is not installed yet. Open the project releases page to upgrade.");
        [alert addButtonWithTitle:PadL(@"打开发布页面", @"Open Releases Page")];
        [alert addButtonWithTitle:PadL(@"关闭", @"Close")];
        if ([alert runModal] == NSAlertFirstButtonReturn) {
            [self actionOpenReleasesPage:nil];
        }
        return;
    }

    NSString *cleanTag = nil;
    if (tag.length > 0 && tag.length <= 44) {
        PadGhPart core[3];
        const char *pre = NULL;
        if (padGhVersion(tag.UTF8String, core, &pre)) {
            cleanTag = tag;
        }
    }

    [NSApp activateIgnoringOtherApps:YES];
    NSAlert *confirm = [[NSAlert alloc] init];
    confirm.alertStyle = NSAlertStyleInformational;
    if (forceReinstall) {
        confirm.messageText = cleanTag
            ? [NSString stringWithFormat:PadL(@"重刷最新版本 %@？", @"Reinstall %@?"), cleanTag]
            : (self.allowPrereleaseUpdates
               ? PadL(@"重刷预览版渠道最新版本？", @"Reinstall Latest Pre-release?")
               : PadL(@"重刷最新版本？", @"Reinstall Latest Release?"));
        confirm.informativeText = PadL(
            @"将清理该版本的本地缓存并重新下载完整更新包，再次组装写入启动分区。个人数据完整保留，当前引导自动备份至回退槽。\n\n通常约需 1~3 分钟。",
            @"Clears the local package cache for this release, downloads a fresh copy, and rewrites the boot partition. Personal data is preserved and current boot files are backed up.\n\nTypically takes 1-3 minutes.");
        [confirm addButtonWithTitle:PadL(@"开始重刷", @"Reinstall")];
    } else {
        confirm.messageText = cleanTag
            ? [NSString stringWithFormat:PadL(@"在线更新至 %@？", @"Update to %@?"), cleanTag]
            : (self.allowPrereleaseUpdates
               ? PadL(@"从预览版渠道在线更新系统？", @"Update from Pre-release Channel?")
               : PadL(@"在线更新系统？", @"Update System Online?"));
        confirm.informativeText = PadL(
            @"更新将在本机直接完成并打开可视化进度看板，完整保留个人数据，旧版引导自动备份至回退槽。若网络波动会自动重试并从断点续传。\n\n通常约需 1~3 分钟。",
            @"Runs directly on this tablet with a live progress dashboard. Personal data is preserved and previous boot files are backed up. Network drops auto-retry and resume.\n\nTypically takes 1-3 minutes.");
        [confirm addButtonWithTitle:PadL(@"开始更新", @"Start Update")];
    }
    [confirm addButtonWithTitle:PadL(@"取消", @"Cancel")];
    if ([confirm runModal] != NSAlertFirstButtonReturn) {
        return;
    }
    if (self.updatingOnline || self.otaCommandPending) {
        return;
    }

    [self launchOnlineUpdateCommandWithTag:cleanTag
                           allowPrerelease:self.allowPrereleaseUpdates
                            forceReinstall:forceReinstall];
}

- (void)runOnlineUpdateWithTag:(NSString *)tag {
    [self runOnlineUpdateWithTag:tag forceReinstall:NO];
}

#pragma mark - CaihongUpdateWindowDelegate

- (void)updateWindowRequestCheck {
    [self actionCheckUpdates:nil];
}

- (void)updateWindowRequestReinstall {
    [self actionReinstallLatestNow:nil];
}

- (void)updateWindowRequestCancel {
    if (self.otaJobIsRollback || self.otaSnapshot.isRollback) return;
    if (self.otaSnapshot.state != CaihongOtaRunning || self.otaCommandPending) return;
    self.otaCommandPending = YES;
    self.otaGeneration++;
    [self requestBootCommand:@"ota-cancel" completion:^(NSString *reply, NSString *error) {
        self.otaCommandPending = NO;
        if (!reply) {
            [self presentControlError:PadLocalizedBootdError(error)];
        } else if ([reply isEqualToString:@"OK"]) {
            self.otaSnapshot.message = PadL(@"正在暂停并保存已下载进度…", @"Pausing and saving progress…");
            [self.updateWindowController applySnapshot:self.otaSnapshot currentVersion:PadCurrentProjectVersion()];
        }
        [self pollOtaStatus];
    }];
}

- (void)updateWindowRequestRetry {
    if (self.otaJobIsRollback || self.otaSnapshot.isRollback) return;
    if (self.otaSnapshot.state != CaihongOtaError && self.otaSnapshot.state != CaihongOtaCancelled) return;
    /* 若尚未进入下载阶段（如准备运行环境/解析远端版本）即中断，继续保留重刷意图；
     * 若已进入下载及后续阶段，则按断点续传重试，避免重复清空已下载的分片缓存。 */
    NSInteger failedStep = CaihongOtaStepIndex(CaihongOtaStepStage(self.otaSnapshot), self.otaSnapshot.state);
    BOOL keepReinstall = self.otaPendingForceReinstall && (failedStep == 0);
    [self launchOnlineUpdateCommandWithTag:self.otaPendingTag
                           allowPrerelease:self.otaPendingPrerelease
                            forceReinstall:keepReinstall];
}

- (void)updateWindowRequestRetryRollback {
    if (self.updatingOnline || self.otaCommandPending) return;
    /* 重试回退前先同步一次后端真实状态，避免上次 IPC 超时后后台已运行或已完成回退却再次触发双向交换 */
    NSUInteger generation = ++self.otaGeneration;
    BOOL allowPre = self.allowPrereleaseUpdates;
    self.otaCommandPending = YES;
    __weak typeof(self) weakSelf = self;
    dispatch_async(self.otaPollQueue, ^{
        BOOL daemonIsRollback = NO;
        BOOL hasAuthoritativeJob = NO;
        CaihongOtaSnapshot *snap = [weakSelf fetchOtaSnapshotFromDaemonWithAllowPrerelease:allowPre
                                                                             isRollbackOut:&daemonIsRollback
                                                                        hasAuthoritativeJob:&hasAuthoritativeJob];
        dispatch_async(dispatch_get_main_queue(), ^{
            __strong typeof(weakSelf) strongSelf = weakSelf;
            if (!strongSelf || generation != strongSelf.otaGeneration) return;
            strongSelf.otaCommandPending = NO;
            if (!snap) {
                [strongSelf presentControlError:PadL(@"引导切换服务未就绪，请稍后重试。",
                                                     @"Boot switch service is not ready.")];
                return;
            }
            if (snap.state == CaihongOtaRunning || snap.state == CaihongOtaDone) {
                [strongSelf applySyncedDaemonOtaSnapshot:snap
                                        daemonIsRollback:daemonIsRollback
                                     hasAuthoritativeJob:hasAuthoritativeJob
                                      defaultIsRollback:YES
                                          showRollbackUI:YES];
                return;
            }
            [strongSelf actionRollbackPreviousBoot:nil];
        });
    });
}

- (void)updateWindowRequestClear {
    if (self.updatingOnline || self.otaCommandPending) return;
    self.otaCommandPending = YES;
    self.otaGeneration++;
    [self requestBootCommand:@"ota-clear" completion:^(NSString *reply, NSString *error) {
        self.otaCommandPending = NO;
        if (!reply || (![reply isEqualToString:@"OK"] && ![reply hasPrefix:@"OK "])) {
            [self presentControlError:PadLocalizedBootdError(error)];
            [self pollOtaStatus];
            return;
        }
        self.updatingOnline = NO;
        self.otaJobIsRollback = NO;
        self.otaPendingForceReinstall = NO;
        self.otaPercent = 0;
        self.otaStage = @"idle";
        CaihongOtaSnapshot *idleSnap = [[CaihongOtaSnapshot alloc] init];
        idleSnap.state = CaihongOtaIdle;
        idleSnap.isRollback = NO;
        idleSnap.stage = @"idle";
        self.otaSnapshot = idleSnap;
        if (self.updateWindowController) {
            [self.updateWindowController applySnapshot:idleSnap currentVersion:PadCurrentProjectVersion()];
            [self.updateWindowController.window orderOut:nil];
        }
        [self refreshAfterControlChange];
    }];
}

- (void)updateWindowRequestRestartNow {
    if (self.otaSnapshot.state == CaihongOtaDone) [self sendPowerCommand:@"restart macos"];
}

- (void)updateWindowRequestHideToMenuBar {
    [self pushSnapshotToPopover];
}

- (void)actionOnlineUpgradeNow:(id)sender {
    (void)sender;
    NSString *targetTag = (self.lastUpdateState == PAD_UPDATE_STATE_AVAILABLE && self.lastCheckedTag.length > 0)
        ? self.lastCheckedTag
        : nil;
    [self runOnlineUpdateWithTag:targetTag];
}

- (void)actionReinstallLatestNow:(id)sender {
    (void)sender;
    NSString *targetTag = nil;
    if (self.lastCheckedTag.length > 0 &&
        (self.allowPrereleaseUpdates || !self.lastCheckedPrerelease) &&
        (self.lastUpdateState == PAD_UPDATE_STATE_UP_TO_DATE ||
         self.lastUpdateState == PAD_UPDATE_STATE_AVAILABLE)) {
        targetTag = self.lastCheckedTag;
    }
    [self runOnlineUpdateWithTag:targetTag forceReinstall:YES];
}

- (void)actionShowMaintenanceGuide:(id)sender {
    (void)sender;
    NSString *ver = PadCurrentProjectVersion();
    PadUpdateState effState = self.lastCheckedTag.length > 0
        ? opd2404_classify_update_state(ver.UTF8String, self.lastCheckedTag.UTF8String)
        : self.lastUpdateState;
    PadMaintenancePreflight pf = {
        .state = effState,
        .has_remote_tag = (self.lastCheckedTag.length > 0),
        .remote_is_prerelease = self.lastCheckedPrerelease,
        .can_reboot_to_menu = true
    };
    NSString *preflightLine = opd2404_maintenance_should_suggest_upgrade(&pf)
        ? [NSString stringWithFormat:
            PadL(@"当前已安装版本 v%@，检测到新版本 %@，可保留数据无损升级。",
                 @"Installed version v%@. Update %@ is available for data-preserving upgrade."),
            ver, self.lastCheckedTag.length > 0 ? self.lastCheckedTag : @""]
        : [NSString stringWithFormat:
            PadL(@"当前已安装版本 v%@，暂未检测到待升级版本。",
                 @"Installed version v%@. No pending upgrade detected."),
            ver];
    [NSApp activateIgnoringOtherApps:YES];
    NSAlert *alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleInformational;
    alert.messageText = [NSString stringWithFormat:
        PadL(@"无损升级与重装维护指引（当前 v%@）", @"Upgrade & Maintenance Guide (Current v%@)"), ver];
    alert.informativeText = [NSString stringWithFormat:
        @"%@\n\n%@",
        preflightLine,
        PadL(
            @"操作步骤：\n"
            @"1. 平板本机在线更新：在控制面板点击“检查更新”或“立即在线升级”，完整保留个人数据，旧版引导会自动备份至回退槽，需要时可随时一键回退。\n\n"
            @"2. 引导恢复与维护：如需离线重装或恢复原厂系统，可重启进入启动菜单或 Fastboot 模式，配合电脑端安装工具完成维护。\n\n"
            @"提示：升级前请确保电量充足，并提前备份重要文件。",
            @"Steps:\n"
            @"1. On-Device Online Update: Click 'Check Updates' or 'Upgrade Now' in the panel to upgrade while preserving all data; previous boot files are backed up automatically for one-click rollback.\n\n"
            @"2. Offline Recovery & Maintenance: Restart into Boot Menu or Fastboot mode and use the desktop installer tool to upgrade or restore stock.\n\n"
            @"Tip: Keep sufficient battery charge and back up important files before upgrading.")];
    [alert addButtonWithTitle:PadL(@"打开发布页面", @"Open Releases Page")];
    [alert addButtonWithTitle:PadL(@"回退至上一引导版本", @"Roll Back Previous Boot")];
    [alert addButtonWithTitle:PadL(@"关闭", @"Close")];
    NSModalResponse guideResp = [alert runModal];
    if (guideResp == NSAlertFirstButtonReturn) {
        [self actionOpenReleasesPage:nil];
    } else if (guideResp == NSAlertSecondButtonReturn) {
        [self actionRollbackPreviousBoot:nil];
    }
}

- (void)actionRollbackPreviousBoot:(id)sender {
    (void)sender;
    if (self.updatingOnline || self.otaCommandPending) {
        [self presentControlError:PadL(@"已有更新或回退任务正在进行中，请等待当前任务完成。",
                                       @"An update or rollback task is already in progress.")];
        return;
    }
    [NSApp activateIgnoringOtherApps:YES];
    NSAlert *confirm = [[NSAlert alloc] init];
    confirm.alertStyle = NSAlertStyleWarning;
    confirm.messageText = PadL(@"确认回退至上一引导版本？", @"Roll back to the previous boot version?");
    confirm.informativeText = PadL(
        @"将交换当前与上一版本的启动文件，个人数据与软件保持不变，重启后生效。",
        @"This swaps the active and previous boot files while keeping all personal data. Restart to take effect.");
    [confirm addButtonWithTitle:PadL(@"确认回退", @"Roll Back")];
    [confirm addButtonWithTitle:PadL(@"取消", @"Cancel")];
    if ([confirm runModal] != NSAlertFirstButtonReturn) return;

    /* 弹窗确认期间可能并发触发更新/回退，确认后执行二次互斥校验 */
    if (self.updatingOnline || self.otaCommandPending) {
        [self presentControlError:PadL(@"已有更新或回退任务正在进行中，请等待当前任务完成。",
                                       @"An update or rollback task is already in progress.")];
        return;
    }

    NSUInteger generation = ++self.otaGeneration;
    BOOL allowPre = self.allowPrereleaseUpdates;
    self.otaCommandPending = YES;
    self.otaJobIsRollback = YES;
    self.updatingOnline = YES;
    self.otaPercent = 5;
    self.otaStage = @"rollback";

    CaihongOtaSnapshot *initSnap = [[CaihongOtaSnapshot alloc] init];
    initSnap.state = CaihongOtaRunning;
    initSnap.isRollback = YES;
    initSnap.percent = 5;
    initSnap.exactPercent = 5;
    initSnap.stage = @"rollback";
    initSnap.message = PadL(@"正在校验并回退至上一引导版本…", @"Verifying and rolling back previous boot…");
    self.otaSnapshot = initSnap;
    if (self.updateWindowController) {
        [self.updateWindowController applySnapshot:initSnap currentVersion:PadCurrentProjectVersion()];
    }
    [self refreshAfterControlChange];

    [self requestBootCommand:@"ota-rollback" completion:^(NSString *reply, NSString *err) {
        if (!reply || ![reply hasPrefix:@"OK"]) {
            [self reconcileOtaLaunchFailure:err
                                 isRollback:YES
                                    normTag:nil
                            allowPrerelease:allowPre
                                 generation:generation];
            return;
        }
        self.otaCommandPending = NO;
        [self startOtaPolling];
        [self pollOtaStatus];
    }];
}

static int PadCompareUpdateVersions(NSString *currentVer, NSString *remoteTag) {
    if (!currentVer.length || !remoteTag.length) return -2;
    int order = 0;
    if (PadGithubCompareVersions(currentVer.UTF8String, remoteTag.UTF8String, &order)) {
        return order;
    }
    return opd2404_compare_release_tag(currentVer.UTF8String, remoteTag.UTF8String);
}

- (void)presentUpdateResultWithTag:(NSString *)tag
                           htmlUrl:(NSString *)htmlUrl
                        prerelease:(BOOL)isPrerelease
                        currentVer:(NSString *)currentVer {
    self.checkingUpdate = NO;
    self.lastCheckedTag = tag;
    self.lastCheckedUrl = htmlUrl;
    self.lastCheckedPrerelease = isPrerelease;
    int cmp = PadCompareUpdateVersions(currentVer, tag);
    if (tag.length == 0) {
        self.lastUpdateState = PAD_UPDATE_STATE_UNKNOWN;
    } else if (cmp == -1) {
        self.lastUpdateState = PAD_UPDATE_STATE_AVAILABLE;
    } else if (cmp == 0 || cmp == 1) {
        self.lastUpdateState = PAD_UPDATE_STATE_UP_TO_DATE;
    } else {
        self.lastUpdateState = opd2404_classify_update_state(currentVer.UTF8String, tag.UTF8String);
    }
    [self refreshAfterControlChange];

    [NSApp activateIgnoringOtherApps:YES];
    NSAlert *alert = [[NSAlert alloc] init];

    NSString *tagLabel = isPrerelease
        ? [NSString stringWithFormat:PadL(@"%@（预览版）", @"%@ (Pre-release)"), tag ?: @""]
        : (tag ?: @"");

    if (cmp == -1) {
        BOOL canOnlineUpdate = (access(PAD_UPDATE_BIN_PATH, X_OK) == 0);
        alert.alertStyle = NSAlertStyleInformational;
        alert.messageText = [NSString stringWithFormat:PadL(@"发现新版本 %@", @"Update Available: %@"), tagLabel];
        alert.informativeText = [NSString stringWithFormat:
            PadL(@"当前已安装 v%@，最新版本为 %@。无需退回 Android，可直接在线无损升级并保留所有个人数据。",
                 @"Installed: v%@, Latest: %@. You can upgrade directly in macOS without erasing data."),
            currentVer, tagLabel];
        if (canOnlineUpdate) {
            [alert addButtonWithTitle:PadL(@"立即在线升级", @"Upgrade Now")];
            [alert addButtonWithTitle:PadL(@"打开发布页面", @"Open Releases Page")];
            [alert addButtonWithTitle:PadL(@"稍后", @"Later")];
            NSModalResponse resp = [alert runModal];
            if (resp == NSAlertFirstButtonReturn) {
                [self runOnlineUpdateWithTag:tag];
            } else if (resp == NSAlertSecondButtonReturn) {
                [self actionOpenReleasesPage:nil];
            }
        } else {
            [alert addButtonWithTitle:PadL(@"打开发布页面", @"Open Releases Page")];
            [alert addButtonWithTitle:PadL(@"稍后", @"Later")];
            if ([alert runModal] == NSAlertFirstButtonReturn) {
                [self actionOpenReleasesPage:nil];
            }
        }
    } else if (cmp == 0 || cmp == 1) {
        BOOL canOnlineUpdate = (access(PAD_UPDATE_BIN_PATH, X_OK) == 0 && tag.length > 0);
        alert.alertStyle = NSAlertStyleInformational;
        alert.messageText = PadL(@"当前已是最新版本", @"Up to Date");
        alert.informativeText = [NSString stringWithFormat:
            PadL(@"当前版本 v%@（远端最新 %@）。", @"Current version v%@ (latest %@)."),
            currentVer, tagLabel];
        [alert addButtonWithTitle:PadL(@"好", @"OK")];
        if (canOnlineUpdate) {
            [alert addButtonWithTitle:PadL(@"重刷最新版", @"Reinstall Latest")];
            [alert addButtonWithTitle:PadL(@"打开发布页面", @"Open Releases Page")];
            NSModalResponse resp = [alert runModal];
            if (resp == NSAlertSecondButtonReturn) {
                [self runOnlineUpdateWithTag:tag forceReinstall:YES];
            } else if (resp == NSAlertThirdButtonReturn) {
                [self actionOpenReleasesPage:nil];
            }
        } else {
            [alert runModal];
        }
    } else {
        alert.alertStyle = NSAlertStyleInformational;
        alert.messageText = PadL(@"未能解析远端版本号", @"Could Not Parse Remote Version");
        alert.informativeText = PadL(@"请直接前往项目页面查看发布说明。", @"Please visit the project page for release details.");
        [alert addButtonWithTitle:PadL(@"好", @"OK")];
        [alert runModal];
    }
}

- (void)presentUpdateUnavailableAlert {
    self.checkingUpdate = NO;
    self.lastUpdateState = PAD_UPDATE_STATE_ERROR;
    [self refreshAfterControlChange];
    [NSApp activateIgnoringOtherApps:YES];
    NSAlert *alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleInformational;
    alert.messageText = PadL(@"暂时无法获取最新版本信息", @"Unable to Check for Updates");
    alert.informativeText = PadL(@"请检查网络连接或稍后访问项目发布页面手动查看。",
                                 @"Check your network connection or open the project releases page manually.");
    [alert addButtonWithTitle:PadL(@"好", @"OK")];
    [alert runModal];
}

- (void)fetchReleasesListFallbackWithCurrentVer:(NSString *)currentVer {
    NSURL *listURL = [NSURL URLWithString:@"https://api.github.com/repos/xin1104/oneplus-pad-pro-macos/releases?per_page=10"];
    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:listURL
                                                       cachePolicy:NSURLRequestReloadIgnoringLocalCacheData
                                                   timeoutInterval:8.0];
    [req setValue:@"application/vnd.github+json" forHTTPHeaderField:@"Accept"];
    [req setValue:@"OPD2404-PadCompanion" forHTTPHeaderField:@"User-Agent"];

    __weak typeof(self) weakSelf = self;
    NSURLSessionDataTask *task = [[NSURLSession sharedSession]
        dataTaskWithRequest:req
          completionHandler:^(NSData * _Nullable data, NSURLResponse * _Nullable response, NSError * _Nullable error) {
        dispatch_async(dispatch_get_main_queue(), ^{
            __strong typeof(weakSelf) strongSelf = weakSelf;
            if (!strongSelf) return;

            NSHTTPURLResponse *http = [response isKindOfClass:[NSHTTPURLResponse class]] ? (NSHTTPURLResponse *)response : nil;
            if (error || !data || !http || http.statusCode != 200) {
                [strongSelf presentUpdateUnavailableAlert];
                return;
            }

            id obj = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
            NSArray *arr = [obj isKindOfClass:[NSArray class]] ? (NSArray *)obj : nil;
            if (!arr || arr.count == 0) {
                [strongSelf presentUpdateResultWithTag:nil htmlUrl:nil prerelease:NO currentVer:currentVer];
                return;
            }

            NSUInteger count = MIN(arr.count, (NSUInteger)32);
            PadReleaseCandidate candidates[32];
            memset(candidates, 0, sizeof(candidates));
            NSUInteger validCount = 0;
            NSMutableArray<NSDictionary *> *kept = [NSMutableArray arrayWithCapacity:count];

            for (NSUInteger i = 0; i < count; ++i) {
                NSDictionary *entry = [arr[i] isKindOfClass:[NSDictionary class]] ? arr[i] : nil;
                if (!entry) continue;
                NSString *tag = [entry[@"tag_name"] isKindOfClass:[NSString class]] ? entry[@"tag_name"] : nil;
                NSString *url = [entry[@"html_url"] isKindOfClass:[NSString class]] ? entry[@"html_url"] : nil;
                BOOL draft = [entry[@"draft"] respondsToSelector:@selector(boolValue)] ? [entry[@"draft"] boolValue] : NO;
                BOOL pre = [entry[@"prerelease"] respondsToSelector:@selector(boolValue)] ? [entry[@"prerelease"] boolValue] : NO;
                candidates[validCount].tag_name = tag ? tag.UTF8String : NULL;
                candidates[validCount].html_url = url ? url.UTF8String : NULL;
                candidates[validCount].draft = draft;
                candidates[validCount].prerelease = pre;
                [kept addObject:entry];
                ++validCount;
            }

            int bestIdx = opd2404_select_latest_release(candidates, validCount);
            if (bestIdx < 0 || (NSUInteger)bestIdx >= kept.count) {
                [strongSelf presentUpdateResultWithTag:nil htmlUrl:nil prerelease:NO currentVer:currentVer];
                return;
            }
            NSDictionary *best = kept[(NSUInteger)bestIdx];
            NSString *tag = [best[@"tag_name"] isKindOfClass:[NSString class]] ? best[@"tag_name"] : nil;
            NSString *htmlUrl = [best[@"html_url"] isKindOfClass:[NSString class]] ? best[@"html_url"] : nil;
            BOOL pre = [best[@"prerelease"] respondsToSelector:@selector(boolValue)] ? [best[@"prerelease"] boolValue] : NO;
            [strongSelf presentUpdateResultWithTag:tag htmlUrl:htmlUrl prerelease:pre currentVer:currentVer];
        });
    }];
    [task resume];
}

- (void)checkUpdatesSilently:(BOOL)silent {
    if (self.checkingUpdate) {
        if (!silent) [self presentControlError:PadL(@"正在检查更新，请稍候。", @"A check is already in progress.")];
        return;
    }
    self.checkingUpdate = YES;
    if (!silent) [self refreshAfterControlChange];

    NSString *currentVer = PadCurrentProjectVersion();
    BOOL allowPre = self.allowPrereleaseUpdates;
    __weak typeof(self) weakSelf = self;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        NSDictionary *res = PadGithubCheckLatestForChannel(currentVer, nil, allowPre);
        dispatch_async(dispatch_get_main_queue(), ^{
            __strong typeof(weakSelf) strongSelf = weakSelf;
            if (!strongSelf) return;
            if (allowPre != strongSelf.allowPrereleaseUpdates) {
                strongSelf.checkingUpdate = NO;
                [strongSelf checkUpdatesSilently:silent];
                return;
            }
            NSString *errCode = [res[@"error_code"] isKindOfClass:[NSString class]] ? res[@"error_code"] : @"";
            if (errCode.length > 0) {
                strongSelf.checkingUpdate = NO;
                if (!silent) {
                    [strongSelf presentUpdateUnavailableAlert];
                } else {
                    [strongSelf refreshAfterControlChange];
                }
                return;
            }
            NSString *latest = [res[@"latest_version"] isKindOfClass:[NSString class]] ? res[@"latest_version"] : @"";
            NSString *tag = latest.length > 0 ? [@"v" stringByAppendingString:latest] : nil;
            NSString *url = [res[@"release_url"] isKindOfClass:[NSString class]] ? res[@"release_url"] : nil;
            BOOL pre = [res[@"is_prerelease"] respondsToSelector:@selector(boolValue)]
                ? [res[@"is_prerelease"] boolValue]
                : [latest containsString:@"-"];
            if (silent) {
                strongSelf.checkingUpdate = NO;
                strongSelf.lastCheckedTag = tag;
                strongSelf.lastCheckedUrl = url;
                strongSelf.lastCheckedPrerelease = pre;
                int cmp = PadCompareUpdateVersions(currentVer, tag);
                if (cmp == -1) {
                    strongSelf.lastUpdateState = PAD_UPDATE_STATE_AVAILABLE;
                } else if (cmp == 0 || cmp == 1) {
                    strongSelf.lastUpdateState = PAD_UPDATE_STATE_UP_TO_DATE;
                } else {
                    strongSelf.lastUpdateState = [res[@"has_update"] boolValue]
                        ? PAD_UPDATE_STATE_AVAILABLE : PAD_UPDATE_STATE_UP_TO_DATE;
                }
                [strongSelf refreshAfterControlChange];
            } else {
                [strongSelf presentUpdateResultWithTag:tag htmlUrl:url prerelease:pre currentVer:currentVer];
            }
        });
    });
}

- (void)actionCheckUpdates:(id)sender {
    (void)sender;
    [self checkUpdatesSilently:NO];
}

- (void)actionToggleAutoUpdateCheck:(id)sender {
    (void)sender;
    self.disableAutoUpdateCheck = !self.disableAutoUpdateCheck;
    PadWriteDisableAutoUpdateCheckPref(self.disableAutoUpdateCheck);
    [self refreshAfterControlChange];
}

- (void)actionToggleBetaChannel:(id)sender {
    (void)sender;
    self.allowPrereleaseUpdates = !self.allowPrereleaseUpdates;
    [[NSUserDefaults standardUserDefaults] setBool:self.allowPrereleaseUpdates
                                            forKey:@OPD2404_COMPANION_PREF_BETA_CHANNEL];
    self.lastCheckedTag = nil;
    self.lastCheckedUrl = nil;
    self.lastCheckedPrerelease = NO;
    self.lastUpdateState = PAD_UPDATE_STATE_UNKNOWN;
    [self refreshAfterControlChange];
    if (!self.checkingUpdate) {
        [self checkUpdatesSilently:YES];
    }
}

- (void)actionClearNext:(id)sender {
    (void)sender;
    [self requestBootCommand:@"set-next none" completion:^(NSString *reply, NSString *error) {
        if (!reply) [self presentControlError:PadLocalizedBootdError(error)];
        [self refreshBootStatus];
    }];
}

#pragma mark - CaihongStatusPopoverDelegate

- (void)popoverRequestRefreshNow {
    [self refreshBootStatus];
    [self pushSnapshotToPopover];
    [self refreshPopoverAndBarAsync];
}
- (void)popoverToggleKeepAwake { [self actionToggleKeepAwake:nil]; }
- (void)popoverToggleAutoRotate { [self actionToggleAutoRotate:nil]; }
- (void)popoverSetRotateModeAuto:(BOOL)autoRotate degrees:(int)degrees {
    if (autoRotate) {
        PadSetAutoRotateMode(NO, -1);
    } else if (opd2404_rotate_deg_is_valid(degrees)) {
        PadSetAutoRotateMode(YES, degrees);
    }
    [self refreshAfterControlChange];
}
- (void)popoverToggleAutoFitRotatedWindows { [self actionToggleAutoFitWindows:nil]; }
- (void)popoverFitRotatedWindowsNow { [self actionFitWindowsNow:nil]; }
- (void)popoverSetOskLayoutMode:(NSString *)modeKey {
    if (!modeKey.length) return;
    NSString *normalized = PadWriteOskLayoutMode(modeKey);
    self.oskLayoutMode = normalized;
    PadPostOskLayoutMode(normalized);
    [self refreshAfterControlChange];
}
- (void)popoverOpenReleasesPage { [self actionOpenReleasesPage:nil]; }
- (void)popoverQuitApp { [NSApp terminate:nil]; }
- (void)popoverToggleOsk { [self actionToggleOsk:nil]; }
- (void)popoverToggleOskFocusMode { [self actionToggleOskFocusMode:nil]; }
- (void)popoverToggleMacKeys { [self actionToggleMacKeys:nil]; }
- (void)popoverToggleReverseMouse { [self actionToggleReverseMouse:nil]; }
- (void)popoverToggleReverseTrackpad { [self actionToggleReverseTrackpad:nil]; }
- (void)popoverSetTorchPercent:(int)percent { [self applyTorchPercent:percent]; }
- (void)popoverSetPanelHz:(int)hz {
    if (!opd2404_panel_hz_is_valid_preset(hz)) return;
    [self writeKernelIntSysctl:OPD2404_SYSCTL_PANEL_HZ value:hz
                  featureLabel:PadL(@"屏幕刷新率", @"Display Refresh Rate")];
}
- (void)popoverSetPanelAutoMinHz:(int)hz { [self actionSetPanelMinHz:hz]; }
- (void)popoverToggleBetaChannel { [self actionToggleBetaChannel:nil]; }
- (void)popoverToggleAutoUpdateCheck { [self actionToggleAutoUpdateCheck:nil]; }
- (void)popoverCheckUpdatesNow { [self actionCheckUpdates:nil]; }
- (void)popoverOnlineUpgradeNow { [self actionOnlineUpgradeNow:nil]; }
- (void)popoverReinstallLatestNow { [self actionReinstallLatestNow:nil]; }
- (void)popoverShowUpdateWindow { [self actionShowUpdateWindow:nil]; }
- (void)popoverClearOtaState { [self updateWindowRequestClear]; }
- (void)popoverRetryRollback { [self updateWindowRequestRetryRollback]; }
- (void)popoverShowMaintenanceGuide { [self actionShowMaintenanceGuide:nil]; }
- (void)popoverExportDiagnostics { [self actionExportDiagnostics:nil]; }
- (void)popoverClearNextBootTarget { [self actionClearNext:nil]; }
- (void)popoverRequestShutdown { [self actionShutdownPad:nil]; }

- (void)popoverSetNightShiftKelvin:(int)kelvin {
    if (!opd2404_night_shift_is_valid_preset(kelvin)) return;
    [self writeKernelIntSysctl:OPD2404_SYSCTL_NIGHT_SHIFT_K
                         value:kelvin
                  featureLabel:PadL(@"夜览护眼", @"Night Shift")];
}

- (void)popoverSetChargeLimitPercent:(int)percent {
    if (!opd2404_charge_limit_is_valid_preset(percent)) return;
    [self writeKernelIntSysctl:OPD2404_SYSCTL_CHARGE_LIMIT_PCT
                         value:percent
                  featureLabel:PadL(@"电池养护上限", @"Battery Charge Limit")];
}

- (void)applyPowerdSettingCommand:(NSString *)command
                       notifyName:(const char *)notifyName
                      notifyState:(uint64_t)notifyState
                     featureLabel:(NSString *)featureLabel
                       settingKey:(PadPowerdSettingKey)settingKey
                           keySeq:(uint64_t)reqKeySeq
                        onSuccess:(void (^)(void))onSuccess
                        onFailure:(void (^)(void))onFailure {
    dispatch_queue_t q = self.powerdQueue ?: dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    __weak typeof(self) weakSelf = self;
    dispatch_async(q, ^{
        PadPowerdSendResult res = PadPowerdSendSet(command, notifyName, notifyState);
        dispatch_async(dispatch_get_main_queue(), ^{
            __strong typeof(weakSelf) owner = weakSelf;
            if (!owner || settingKey >= PadPowerdSettingCount ||
                owner->_powerdKeySeq[settingKey] != reqKeySeq) {
                return;
            }
            if (res == PadPowerdSendOK) {
                if (onSuccess) onSuccess();
                [owner refreshAfterControlChange];
                return;
            }
            if (res == PadPowerdSendPending) {
                /* 主队列仍在提交，回读生效值，避免回滚或重复下发。 */
                [owner refreshPreferencesFromPowerd];
                return;
            }
            if (onFailure) onFailure();
            [owner refreshAfterControlChange];
            NSString *msg = nil;
            if (res == PadPowerdSendApplyFailed) {
                msg = [NSString stringWithFormat:
                    PadL(@"“%@”暂时未能生效，后台服务将继续重试，请稍后确认。",
                         @"%@ could not be applied right now. The background service will retry automatically."),
                    featureLabel];
            } else if (res == PadPowerdSendTimeout) {
                msg = [NSString stringWithFormat:
                    PadL(@"“%@”设置请求超时，未能生效，请稍后重试。",
                         @"The request to update %@ timed out and was not applied. Please try again later."),
                    featureLabel];
            } else {
                msg = [NSString stringWithFormat:
                    PadL(@"电源管理服务未响应，“%@”设置未能生效，请稍后重试。",
                         @"Power service did not respond. %@ could not be applied."),
                    featureLabel];
            }
            [owner presentControlError:msg];
        });
    });
}

- (void)popoverSetTouchMode:(int)mode {
    int normalized = opd2404_touch_mode_bucket(mode);
    if (!opd2404_touch_mode_is_valid(normalized)) return;
    int prev = self.touchMode;
    self.touchMode = normalized;
    ++self.powerdMutationSeq;
    uint64_t keySeq = ++_powerdKeySeq[PadPowerdSettingTouchMode];
    [self refreshAfterControlChange];
    NSString *cmd = [NSString stringWithFormat:@"set touch_mode %d", normalized];
    [self applyPowerdSettingCommand:cmd
                         notifyName:OPD2404_TOUCH_MODE_NOTIFY_NAME
                        notifyState:opd2404_touch_mode_pack_notify_state(normalized)
                       featureLabel:PadL(@"触控模式", @"Touch Mode")
                         settingKey:PadPowerdSettingTouchMode
                             keySeq:keySeq
                          onSuccess:^{
        [[NSUserDefaults standardUserDefaults] setInteger:normalized
                                                   forKey:@OPD2404_COMPANION_PREF_TOUCH_MODE];
        if (normalized == 1) {
            PadEnsureTrackpadTapToClickEnabled();
        }
    }
                          onFailure:^{
        self.touchMode = prev;
    }];
}

- (void)popoverSetPogoPalmMs:(int)ms {
    int normalized = opd2404_pogo_palm_bucket_ms(ms);
    if (!opd2404_pogo_palm_is_valid_preset(normalized)) return;
    int prev = self.pogoPalmMs;
    self.pogoPalmMs = normalized;
    ++self.powerdMutationSeq;
    uint64_t keySeq = ++_powerdKeySeq[PadPowerdSettingPogoPalm];
    [self refreshAfterControlChange];
    NSString *cmd = [NSString stringWithFormat:@"set pogo_palm_ms %d", normalized];
    [self applyPowerdSettingCommand:cmd
                         notifyName:OPD2404_POGO_PALM_NOTIFY_NAME
                        notifyState:opd2404_pogo_palm_pack_notify(normalized)
                       featureLabel:PadL(@"打字防误触", @"Palm Reject")
                         settingKey:PadPowerdSettingPogoPalm
                             keySeq:keySeq
                          onSuccess:^{
        [[NSUserDefaults standardUserDefaults] setInteger:normalized
                                                   forKey:@OPD2404_COMPANION_PREF_POGO_PALM_MS];
    }
                          onFailure:^{
        self.pogoPalmMs = prev;
    }];
}

- (void)popoverToggleTouchWake {
    BOOL prev = self.touchWakeEnabled;
    BOOL next = !prev;
    self.touchWakeEnabled = next;
    ++self.powerdMutationSeq;
    uint64_t keySeq = ++_powerdKeySeq[PadPowerdSettingTouchWake];
    [self refreshAfterControlChange];
    NSString *cmd = [NSString stringWithFormat:@"set touch_wake %d", next ? 1 : 0];
    [self applyPowerdSettingCommand:cmd
                         notifyName:OPD2404_TOUCH_WAKE_NOTIFY_NAME
                        notifyState:opd2404_touch_wake_pack_notify(next ? 1 : 0)
                       featureLabel:PadL(@"息屏点触亮屏", @"Tap Screen to Wake")
                         settingKey:PadPowerdSettingTouchWake
                             keySeq:keySeq
                          onSuccess:^{
        [[NSUserDefaults standardUserDefaults] setBool:next
                                                forKey:@OPD2404_COMPANION_PREF_TOUCH_WAKE];
    }
                          onFailure:^{
        self.touchWakeEnabled = prev;
    }];
}

- (void)popoverSetPerfProfile:(int)profile {
    int normalized = opd2404_perf_profile_bucket(profile);
    if (!opd2404_perf_profile_is_valid(normalized)) return;
    int prev = self.perfProfile;
    self.perfProfile = normalized;
    ++self.powerdMutationSeq;
    uint64_t keySeq = ++_powerdKeySeq[PadPowerdSettingPerfProfile];
    [self refreshAfterControlChange];
    NSString *cmd = [NSString stringWithFormat:@"set perf %d", normalized];
    [self applyPowerdSettingCommand:cmd
                         notifyName:OPD2404_PERF_NOTIFY_NAME
                        notifyState:opd2404_perf_pack_notify_state(normalized)
                       featureLabel:PadL(@"性能模式", @"Power Mode")
                         settingKey:PadPowerdSettingPerfProfile
                             keySeq:keySeq
                          onSuccess:^{
        [[NSUserDefaults standardUserDefaults] setInteger:normalized
                                                   forKey:@OPD2404_COMPANION_PREF_PERF_PROFILE];
    }
                          onFailure:^{
        self.perfProfile = prev;
    }];
}

- (void)popoverSetAutoSleepDelaySec:(int)seconds {
    int normalized = opd2404_auto_sleep_bucket_sec(seconds);
    if (!opd2404_auto_sleep_is_valid_preset(normalized)) return;
    int prev = self.autoSleepDelaySec;
    self.autoSleepDelaySec = normalized;
    ++self.powerdMutationSeq;
    uint64_t keySeq = ++_powerdKeySeq[PadPowerdSettingAutoSleep];
    [self refreshAfterControlChange];
    NSString *cmd = [NSString stringWithFormat:@"set auto_sleep %d", normalized];
    [self applyPowerdSettingCommand:cmd
                         notifyName:OPD2404_AUTO_SLEEP_NOTIFY_NAME
                        notifyState:opd2404_auto_sleep_pack_notify_state(normalized)
                       featureLabel:PadL(@"息屏深睡", @"Auto Sleep")
                         settingKey:PadPowerdSettingAutoSleep
                             keySeq:keySeq
                          onSuccess:^{
        [[NSUserDefaults standardUserDefaults] setInteger:normalized
                                                   forKey:@OPD2404_COMPANION_PREF_AUTO_SLEEP_SEC];
    }
                          onFailure:^{
        self.autoSleepDelaySec = prev;
    }];
}

- (void)popoverRestartToTarget:(NSString *)target {
    if ([target isEqualToString:@"android"]) [self actionRestartAndroid:nil];
    else if ([target isEqualToString:@"menu"]) [self actionRestartMenu:nil];
    else if ([target isEqualToString:@"fastboot"]) [self actionRestartFastboot:nil];
}

- (void)popoverSetExpandDetails:(BOOL)expanded {
    self.expandDetails = expanded;
    [[NSUserDefaults standardUserDefaults] setBool:expanded forKey:@OPD2404_COMPANION_PREF_EXPAND_DETAILS];
    [self pushSnapshotToPopover];
    [self refreshPopoverAndBarAsync];
}

- (void)popoverUpdateBarPrefs:(CaihongBarDisplayPrefs)prefs refreshSec:(double)refreshSec {
    _barPrefs = prefs;
    self.showLiveTelemetry = prefs.liveBarEnabled ? YES : NO;
    if (refreshSec < 1.0 || refreshSec > 10.0) refreshSec = 2.0;
    self.refreshIntervalSec = refreshSec;

    NSUserDefaults *d = [NSUserDefaults standardUserDefaults];
    [d setBool:self.showLiveTelemetry forKey:@OPD2404_COMPANION_PREF_SHOW_LIVE_TEXT];
    [d setBool:prefs.showPower ? YES : NO forKey:@OPD2404_COMPANION_PREF_BAR_POWER];
    [d setBool:prefs.showTemp ? YES : NO forKey:@OPD2404_COMPANION_PREF_BAR_TEMP];
    [d setBool:prefs.showCpu ? YES : NO forKey:@OPD2404_COMPANION_PREF_BAR_CPU];
    [d setBool:prefs.showMemory ? YES : NO forKey:@OPD2404_COMPANION_PREF_BAR_MEM];
    [d setBool:prefs.showNetwork ? YES : NO forKey:@OPD2404_COMPANION_PREF_BAR_NET];
    [d setBool:prefs.netDualRow ? YES : NO forKey:@OPD2404_COMPANION_PREF_BAR_NET_DUAL];
    [d setDouble:refreshSec forKey:@OPD2404_COMPANION_PREF_REFRESH_SEC];

    [self.barRenderer invalidateCache];
    [self updateLiveTimer];
    [self renderStatusBarWidgetFromSnapshot:&_latestSnapshot];
    [self pushSnapshotToPopover];
    [self refreshPopoverAndBarAsync];
}

@end

int main(int argc, const char *argv[]) {
    (void)argc;
    (void)argv;
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
        /* NSApplication 的委托不持有控制器，优化构建也要覆盖整个事件循环。 */
        __attribute__((objc_precise_lifetime)) PadCompanionController *controller = [[PadCompanionController alloc] init];
        app.delegate = controller;
        [app run];
    }
    return 0;
}
