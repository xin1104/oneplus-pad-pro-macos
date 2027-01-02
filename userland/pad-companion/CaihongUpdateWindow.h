/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * 一加平板 Pro（OPD2404）原生系统更新看板窗口（纯 Objective-C AppKit，零 Swift / 零 QuartzCore）。
 * 展示 GitHub 在线更新的实时下载进度、速率、断点续传、网络自动重试状态以及 6 阶段安装看板，
 * 完成后在窗口内提供“立即重启生效”，中止或失败时支持保留断点一键“继续重试”。
 */
#ifndef OPD2404_CAIHONG_UPDATE_WINDOW_H
#define OPD2404_CAIHONG_UPDATE_WINDOW_H

#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#include <math.h>

#import "CaihongStatusPopover.h"

typedef NS_ENUM(NSInteger, CaihongOtaRunState) {
    CaihongOtaIdle = 0,
    CaihongOtaRunning = 1,
    CaihongOtaDone = 2,
    CaihongOtaError = 3,
    CaihongOtaCancelled = 4
};

@interface CaihongOtaSnapshot : NSObject <NSCopying>
@property (nonatomic, assign) CaihongOtaRunState state;
@property (nonatomic, assign) BOOL isRollback;
@property (nonatomic, assign) int percent;
@property (nonatomic, assign) int exactPercent;
@property (nonatomic, assign) int code;
@property (nonatomic, assign) BOOL allowPrerelease;
@property (nonatomic, copy) NSString *stage;
@property (nonatomic, copy) NSString *failedStage;
@property (nonatomic, copy) NSString *errorCategory;
@property (nonatomic, copy) NSString *version;
@property (nonatomic, copy) NSString *currentFile;
@property (nonatomic, copy) NSString *message;
@property (nonatomic, assign) long long doneBytes;
@property (nonatomic, assign) long long totalBytes;
@property (nonatomic, assign) long long resumedBytes;
@property (nonatomic, assign) long long bps;
@property (nonatomic, assign) int retry;
@property (nonatomic, assign) int maxRetry;
@end

@implementation CaihongOtaSnapshot
- (id)copyWithZone:(NSZone *)zone {
    CaihongOtaSnapshot *c = [[CaihongOtaSnapshot allocWithZone:zone] init];
    c.state = self.state;
    c.isRollback = self.isRollback;
    c.percent = self.percent;
    c.exactPercent = self.exactPercent;
    c.code = self.code;
    c.allowPrerelease = self.allowPrerelease;
    c.stage = self.stage;
    c.failedStage = self.failedStage;
    c.errorCategory = self.errorCategory;
    c.version = self.version;
    c.currentFile = self.currentFile;
    c.message = self.message;
    c.doneBytes = self.doneBytes;
    c.totalBytes = self.totalBytes;
    c.resumedBytes = self.resumedBytes;
    c.bps = self.bps;
    c.retry = self.retry;
    c.maxRetry = self.maxRetry;
    return c;
}
@end

@protocol CaihongUpdateWindowDelegate <NSObject>
- (void)updateWindowRequestCheck;
- (void)updateWindowRequestReinstall;
- (void)updateWindowRequestCancel;
- (void)updateWindowRequestRetry;
- (void)updateWindowRequestRetryRollback;
- (void)updateWindowRequestClear;
- (void)updateWindowRequestRestartNow;
- (void)updateWindowRequestHideToMenuBar;
@end

static inline BOOL CaihongOtaStringHasRawTechDetail(NSString *msg) {
    if (![msg isKindOfClass:[NSString class]] || msg.length == 0) return NO;
    NSString *lower = [msg lowercaseString];
    static NSArray<NSString *> *kMarkers = nil;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        kMarkers = @[
            @"/private/", @"/system/", @"/library/", @"/volumes/", @"/usr/", @"/var/", @"/tmp/",
            @"errno", @"traceback", @"exception", @"oserror", @"ioerror", @"urlerror",
            @"httperror", @"sslerror", @"runtimeerror", @"valueerror", @"calledprocesserror",
            @"permissionerror", @"filenotfounderror", @".py", @"error:", @"nscocoaerrordomain",
            @"nsposixerrordomain", @"0x"
        ];
    });
    for (NSString *m in kMarkers) {
        if ([lower rangeOfString:m].location != NSNotFound) return YES;
    }
    return NO;
}

static inline NSString *CaihongOtaFriendlyErrorText(NSString *category, BOOL isRollback, BOOL zh) {
    NSString *cat = [category isKindOfClass:[NSString class]] ? category : @"";
    if ([cat isEqualToString:@"busy"]) {
        return zh ? @"已有更新或回退任务正在进行中" : @"An update or rollback is already in progress";
    }
    if ([cat isEqualToString:@"disk_space"]) {
        return zh ? @"存储空间不足" : @"Not enough storage space";
    }
    if ([cat isEqualToString:@"permission"]) {
        return zh ? @"没有写入权限或存储卷为只读" : @"Write access denied or volume is read-only";
    }
    if ([cat isEqualToString:@"recovery_failed"]) {
        return zh ? @"启动文件自动恢复未完成" : @"Boot files could not be restored automatically";
    }
    if ([cat isEqualToString:@"rollback_failed"]) {
        return zh ? @"无法确认回退结果" : @"Could not confirm the rollback result";
    }
    if ([cat isEqualToString:@"update_failed"]) {
        return zh ? @"系统更新未完成" : @"The system update did not complete";
    }
    if ([cat isEqualToString:@"cancelled"]) {
        return isRollback ? (zh ? @"回退已取消" : @"Rollback cancelled")
                          : (zh ? @"更新已取消" : @"Update cancelled");
    }
    /* 旧版引导服务使用 integrity 和 signature。 */
    if ([cat isEqualToString:@"verify"] || [cat isEqualToString:@"integrity"]) {
        return isRollback ? (zh ? @"回退文件校验未通过" : @"Rollback file verification failed")
                          : (zh ? @"更新文件校验未通过" : @"Update file verification failed");
    }
    if ([cat isEqualToString:@"signature"]) {
        return zh ? @"签名校验未通过" : @"Signature verification failed";
    }
    if (isRollback) {
        if ([cat isEqualToString:@"network"]) {
            return zh ? @"网络连接失败" : @"Network connection failed";
        }
        if ([cat isEqualToString:@"storage"]) {
            return zh ? @"无法访问回退所需的文件" : @"Cannot access the files needed for rollback";
        }
        if ([cat isEqualToString:@"no_backup"]) {
            return zh ? @"未检测到可用的上一版本备份" : @"No valid previous boot backup was found";
        }
        if ([cat isEqualToString:@"runtime"]) {
            return zh ? @"无法准备回退环境" : @"Could not prepare for rollback";
        }
        return zh ? @"版本回退未完成" : @"Rollback did not complete";
    }
    if ([cat isEqualToString:@"network"]) {
        return zh ? @"网络连接失败，请检查网络后重试" : @"Check your network connection and try again";
    }
    if ([cat isEqualToString:@"storage"]) {
        return zh ? @"无法访问更新所需的文件" : @"Cannot access the files needed for the update";
    }
    if ([cat isEqualToString:@"runtime"]) {
        return zh ? @"本机更新运行环境准备失败，请重试" : @"Failed to prepare update runtime. Please retry";
    }
    return zh ? @"更新过程未能完成，请重试" : @"The update did not complete. Please try again";
}

static inline BOOL CaihongOtaStepStopped(CaihongOtaSnapshot *snap) {
    return snap.state == CaihongOtaError || snap.state == CaihongOtaCancelled ||
           [snap.stage isEqualToString:@"failed"] || [snap.stage isEqualToString:@"cancelled"];
}

static inline NSString *CaihongOtaStepStage(CaihongOtaSnapshot *snap) {
    return CaihongOtaStepStopped(snap) && snap.failedStage.length > 0 ? snap.failedStage : (snap.stage ?: @"");
}

static inline NSInteger CaihongRollbackStepIndex(CaihongOtaSnapshot *snap) {
    if (!snap) return 0;
    if (snap.state == CaihongOtaDone) return 3;
    NSString *stage = CaihongOtaStepStage(snap);
    BOOL stopped = CaihongOtaStepStopped(snap);
    if ([stage isEqualToString:@"done"] || [stage isEqualToString:@"complete"]) return stopped ? 2 : 3;
    if ([stage isEqualToString:@"prepare"] || [stage isEqualToString:@"preparing"] || [stage isEqualToString:@"starting"] ||
        [stage hasPrefix:@"python_"]) return 0;
    if ([stage isEqualToString:@"verify_commit"]) return 2;
    if ([stage isEqualToString:@"switch"]) return 1;
    if ([stage isEqualToString:@"rollback"]) {
        if (snap.percent < 15) return 0;
        return !stopped && snap.percent >= 80 ? 2 : 1;
    }
    if (snap.percent >= 80) return 2;
    return snap.percent >= 25 ? 1 : 0;
}

/* 6 阶段步骤索引映射：0=准备环境, 1=下载校验, 2=内核缓存, 3=预链接与驱动, 4=备份写入, 5=回读校验 */
static inline NSInteger CaihongOtaStepIndex(NSString *stage, CaihongOtaRunState state) {
    if (state == CaihongOtaDone || [stage isEqualToString:@"complete"] || [stage isEqualToString:@"done"]) {
        return 6;
    }
    if ([stage isEqualToString:@"verify_commit"]) return 5;
    if ([stage isEqualToString:@"backup"] || [stage isEqualToString:@"switch"] || [stage isEqualToString:@"commit"]) return 4;
    if ([stage isEqualToString:@"verify_boot"] || [stage isEqualToString:@"verify_kernel"] ||
        [stage isEqualToString:@"verify_userland"] || [stage isEqualToString:@"extract"] ||
        [stage isEqualToString:@"prelink"] || [stage isEqualToString:@"inherit"] ||
        [stage isEqualToString:@"compose"]) return 3;
    if ([stage isEqualToString:@"esp"] || [stage isEqualToString:@"kernelcache"]) return 2;
    if ([stage isEqualToString:@"download"] || [stage isEqualToString:@"downloading_release"]) return 1;
    return 0;
}

static inline NSString *CaihongFormatBytesMB(long long bytes) {
    if (bytes <= 0) return @"0 MB";
    if (bytes < 1024 * 1024) {
        return [NSString stringWithFormat:@"%.0f KB", (double)bytes / 1024.0];
    }
    return [NSString stringWithFormat:@"%.1f MB", (double)bytes / (1024.0 * 1024.0)];
}

static inline NSString *CaihongFormatEta(long long done, long long total, long long bps) {
    if (bps <= 0 || total <= done || done < 0) return @"";
    long long secs = (total - done) / bps;
    if (secs <= 1) return @"< 1 秒";
    if (secs < 60) return [NSString stringWithFormat:@"约 %lld 秒", secs];
    long long mins = secs / 60;
    long long rem = secs % 60;
    return [NSString stringWithFormat:@"约 %lld 分 %lld 秒", mins, rem];
}

@interface CaihongUpdateWindowController : NSWindowController <NSWindowDelegate>
@property (nonatomic, weak) id<CaihongUpdateWindowDelegate> delegate;
- (void)showAndFocus;
- (void)applySnapshot:(CaihongOtaSnapshot *)snap currentVersion:(NSString *)currentVersion;
@end

@implementation CaihongUpdateWindowController {
    NSVisualEffectView *_bgView;
    CaihongFlippedView *_body;
    CaihongOtaSnapshot *_snap;
    NSString *_currentVersion;
    BOOL _zh;
    BOOL _refreshPending;
}

static const CGFloat kUpdateWinW = 440.0;
static const CGFloat kUpdateWinH = 500.0;

- (instancetype)init {
    NSRect frame = NSMakeRect(0.0, 0.0, kUpdateWinW, kUpdateWinH);
    NSWindow *win = [[NSWindow alloc]
        initWithContentRect:frame
                  styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                             NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskFullSizeContentView)
                    backing:NSBackingStoreBuffered
                      defer:NO];
    win.title = @"系统更新";
    win.titleVisibility = NSWindowTitleHidden;
    win.titlebarAppearsTransparent = YES;
    win.movableByWindowBackground = YES;
    win.releasedWhenClosed = NO;
    win.level = NSNormalWindowLevel;
    [win center];

    self = [super initWithWindow:win];
    if (self) {
        NSArray<NSString *> *langs = [NSLocale preferredLanguages];
        _zh = (langs.count > 0 && [langs[0] hasPrefix:@"zh"]);
        win.delegate = self;

        _bgView = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(0.0, 0.0, kUpdateWinW, kUpdateWinH)];
        _bgView.material = NSVisualEffectMaterialPopover;
        _bgView.blendingMode = NSVisualEffectBlendingModeBehindWindow;
        _bgView.state = NSVisualEffectStateFollowsWindowActiveState;
        _bgView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;

        _body = [[CaihongFlippedView alloc] initWithFrame:_bgView.bounds];
        _body.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [_bgView addSubview:_body];

        win.contentView = _bgView;
        _snap = [[CaihongOtaSnapshot alloc] init];
        _currentVersion = @"";
        [self rebuildUI];
    }
    return self;
}

- (NSString *)L:(NSString *)zh en:(NSString *)en {
    return _zh ? zh : en;
}

- (BOOL)windowShouldClose:(NSWindow *)sender {
    /* 关闭窗口只隐藏到状态栏，绝不中断后台更新任务。 */
    [sender orderOut:nil];
    return NO;
}

- (void)showAndFocus {
    [NSApp activateIgnoringOtherApps:YES];
    [self.window makeKeyAndOrderFront:nil];
}

- (void)applySnapshot:(CaihongOtaSnapshot *)snap currentVersion:(NSString *)currentVersion {
    if (snap) _snap = [snap copy];
    if (currentVersion) _currentVersion = [currentVersion copy];
    [self refreshWhenIdle];
}

- (void)refreshWhenIdle {
    if (_refreshPending) return;
    if (self.window.isVisible && CaihongInteractionInProgress()) {
        _refreshPending = YES;
        __weak typeof(self) weakSelf = self;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
            __strong typeof(weakSelf) owner = weakSelf;
            if (!owner) return;
            owner->_refreshPending = NO;
            [owner refreshWhenIdle];
        });
        return;
    }
    [self rebuildUI];
}

- (void)rebuildUI {
    for (NSView *v in [_body.subviews copy]) [v removeFromSuperview];

    const CGFloat pad = 18.0;
    const CGFloat fullW = kUpdateWinW - pad * 2.0;
    CGFloat y = 30.0;

    int displayPct = _snap.exactPercent > _snap.percent ? _snap.exactPercent : _snap.percent;
    if (displayPct < 0) displayPct = 0;
    if (displayPct > 100) displayPct = 100;
    if (_snap.state == CaihongOtaDone) displayPct = 100;

    BOOL isRollback = _snap.isRollback;
    BOOL isStopped = (_snap.state == CaihongOtaError || _snap.state == CaihongOtaCancelled);
    NSInteger curIdx = isRollback ? CaihongRollbackStepIndex(_snap)
                                  : CaihongOtaStepIndex(CaihongOtaStepStage(_snap), _snap.state);
    NSString *category = _snap.state == CaihongOtaCancelled ? @"cancelled" : _snap.errorCategory;

    /* 1. 顶部标题区 */
    CaihongSquircleIconView *badge = [[CaihongSquircleIconView alloc] initWithFrame:NSMakeRect(pad, y, 40.0, 40.0)];
    if (isRollback) {
        badge.symbolName = (_snap.state == CaihongOtaDone)
            ? @"checkmark.circle.fill"
            : ((_snap.state == CaihongOtaError || _snap.state == CaihongOtaCancelled)
               ? @"exclamationmark.triangle.fill" : @"arrow.uturn.backward.circle.fill");
    } else {
        badge.symbolName = (_snap.state == CaihongOtaDone)
            ? @"checkmark.circle.fill"
            : ((_snap.state == CaihongOtaError || _snap.state == CaihongOtaCancelled)
               ? @"arrow.clockwise.circle.fill" : @"arrow.down.circle.fill");
    }
    [_body addSubview:badge];

    NSString *verStr = _snap.version.length > 0 ? _snap.version : @"";
    NSString *headline = [self L:@"系统在线更新" en:@"System Update"];
    if (isRollback) {
        if (_snap.state == CaihongOtaRunning) {
            headline = [self L:@"正在回退至上一引导版本" en:@"Rolling Back Previous Boot"];
        } else if (_snap.state == CaihongOtaDone) {
            headline = [self L:@"已回退至上一引导版本" en:@"Rolled Back to Previous Boot"];
        } else if (_snap.state == CaihongOtaError || _snap.state == CaihongOtaCancelled) {
            headline = [self L:@"版本回退未完成" en:@"Rollback Incomplete"];
        } else {
            headline = [self L:@"引导版本回退" en:@"Boot Rollback"];
        }
    } else if (_snap.state == CaihongOtaRunning) {
        headline = verStr.length > 0
            ? [NSString stringWithFormat:[self L:@"正在更新至 v%@" en:@"Updating to v%@"], verStr]
            : [self L:@"正在下载并更新系统" en:@"Updating System"];
    } else if (_snap.state == CaihongOtaDone) {
        headline = verStr.length > 0
            ? [NSString stringWithFormat:[self L:@"已更新至 v%@" en:@"Updated to v%@"], verStr]
            : [self L:@"系统更新已完成" en:@"Update Complete"];
    } else if (_snap.state == CaihongOtaCancelled) {
        headline = [self L:@"更新已暂停" en:@"Update Paused"];
    } else if (_snap.state == CaihongOtaError) {
        headline = [self L:@"更新暂时中止" en:@"Update Interrupted"];
    }

    NSTextField *titleLbl = CaihongMakeLabel(headline, [NSFont systemFontOfSize:15.5 weight:NSFontWeightSemibold],
                                             [NSColor labelColor], NSTextAlignmentLeft);
    titleLbl.frame = NSMakeRect(pad + 50.0, y + 1.0, fullW - 122.0, 20.0);
    [_body addSubview:titleLbl];

    NSString *channelTxt = isRollback
        ? [self L:@"引导版本回退" en:@"Boot Rollback"]
        : (_snap.allowPrerelease
           ? [self L:@"预览版通道" en:@"Beta Channel"]
           : [self L:@"正式版通道" en:@"Stable Channel"]);
    NSString *subTxt = [NSString stringWithFormat:@"%@ · %@ v%@",
                        channelTxt,
                        [self L:@"当前" en:@"Current"],
                        _currentVersion.length > 0 ? _currentVersion : @"--"];
    NSTextField *subLbl = CaihongMakeLabel(subTxt, [NSFont systemFontOfSize:11.0 weight:NSFontWeightRegular],
                                           [NSColor secondaryLabelColor], NSTextAlignmentLeft);
    subLbl.frame = NSMakeRect(pad + 50.0, y + 22.0, fullW - 122.0, 16.0);
    [_body addSubview:subLbl];

    NSTextField *pctLbl = CaihongMakeLabel([NSString stringWithFormat:@"%d%%", displayPct],
                                           [NSFont monospacedDigitSystemFontOfSize:22.0 weight:NSFontWeightBold],
                                           (_snap.state == CaihongOtaDone)
                                               ? [NSColor systemGreenColor]
                                               : ((_snap.state == CaihongOtaError || _snap.state == CaihongOtaCancelled)
                                                  ? [NSColor systemOrangeColor]
                                                  : [NSColor controlAccentColor]),
                                           NSTextAlignmentRight);
    pctLbl.frame = NSMakeRect(pad + fullW - 72.0, y + 6.0, 72.0, 28.0);
    [_body addSubview:pctLbl];
    y += 54.0;

    /* 2. 总进度卡片（进度条 + 文件/大小/速率/断点续传/网络重试提示） */
    CaihongBentoCardView *progCard = [[CaihongBentoCardView alloc] initWithFrame:NSMakeRect(pad, y, fullW, 92.0)];
    CGFloat py = 12.0;

    NSString *msgText = _snap.message;
    BOOL useFallback = msgText.length == 0 || CaihongOtaStringHasRawTechDetail(msgText);
    if (isStopped && (useFallback || (category.length > 0 && ![category isEqualToString:@"none"]))) {
        msgText = CaihongOtaFriendlyErrorText(category, isRollback, _zh);
    } else if (isRollback && _snap.state == CaihongOtaRunning && curIdx == 0) {
        msgText = [self L:@"正在准备回退环境…" en:@"Preparing for rollback…"];
    } else if (useFallback) {
        if (_snap.state == CaihongOtaDone) {
            msgText = isRollback
                ? [self L:@"已切换至上一引导版本，校验通过，重启后生效" en:@"Switched to previous boot version. Restart to apply."]
                : [self L:@"新版本已写入并校验通过，重启后生效" en:@"Update verified. Restart to apply."];
        } else if (isRollback) {
            msgText = [self L:@"正在校验并回退至上一引导版本…" en:@"Verifying and rolling back previous boot…"];
        } else {
            msgText = [self L:@"正在准备更新任务…" en:@"Preparing update…"];
        }
    }
    NSTextField *msgLbl = CaihongMakeLabel(msgText, [NSFont systemFontOfSize:12.0 weight:NSFontWeightMedium],
                                           [NSColor labelColor], NSTextAlignmentLeft);
    msgLbl.frame = NSMakeRect(12.0, py, fullW - 24.0, 17.0);
    [progCard addSubview:msgLbl];
    py += 23.0;

    CaihongCapsuleBarView *bar = [[CaihongCapsuleBarView alloc] initWithFrame:NSMakeRect(12.0, py, fullW - 24.0, 9.0)];
    bar.primaryFraction = fmax(_snap.state == CaihongOtaRunning ? 0.03 : 0.0, fmin(1.0, (double)displayPct / 100.0));
    bar.primaryColor = (_snap.state == CaihongOtaDone)
        ? [NSColor systemGreenColor]
        : ((_snap.state == CaihongOtaError || _snap.state == CaihongOtaCancelled)
           ? [NSColor systemOrangeColor]
           : [NSColor controlAccentColor]);
    [progCard addSubview:bar];
    py += 16.0;

    /* 实时字节与速率信息行 */
    NSMutableArray<NSString *> *stats = [NSMutableArray array];
    if (!isRollback) {
        if (_snap.currentFile.length > 0) {
            [stats addObject:_snap.currentFile];
        }
        if (_snap.totalBytes > 0) {
            [stats addObject:[NSString stringWithFormat:@"%@ / %@",
                              CaihongFormatBytesMB(_snap.doneBytes), CaihongFormatBytesMB(_snap.totalBytes)]];
        } else if (_snap.doneBytes > 0) {
            [stats addObject:CaihongFormatBytesMB(_snap.doneBytes)];
        }
        if (_snap.state == CaihongOtaRunning && _snap.bps > 0) {
            [stats addObject:[NSString stringWithFormat:@"%@/s", CaihongFormatBytesMB(_snap.bps)]];
            NSString *eta = CaihongFormatEta(_snap.doneBytes, _snap.totalBytes, _snap.bps);
            if (eta.length > 0) [stats addObject:eta];
        }
        if (_snap.resumedBytes > 0) {
            [stats addObject:[NSString stringWithFormat:[self L:@"已续传 %@" en:@"Resumed %@"],
                              CaihongFormatBytesMB(_snap.resumedBytes)]];
        }
    }
    NSString *statLine = stats.count > 0
        ? [stats componentsJoinedByString:@" · "]
        : (_snap.state == CaihongOtaRunning
           ? (isRollback
              ? [self L:@"回退期间请勿断电或强制重启" en:@"Do not power off or force a restart during rollback"]
              : [self L:@"请保持网络连接与电量充足" en:@"Keep network connected"])
           : @"");
    if (statLine.length > 0) {
        NSTextField *stLbl = CaihongMakeLabel(statLine,
                                              [NSFont monospacedDigitSystemFontOfSize:10.5 weight:NSFontWeightRegular],
                                              [NSColor secondaryLabelColor], NSTextAlignmentLeft);
        stLbl.frame = NSMakeRect(12.0, py, fullW - 24.0, 15.0);
        [progCard addSubview:stLbl];
        py += 18.0;
    }

    if (!isRollback && _snap.state == CaihongOtaRunning && _snap.retry > 0) {
        NSString *retryTxt = _snap.maxRetry > 0
            ? [NSString stringWithFormat:[self L:@"网络波动，正在第 %d/%d 次自动重连并从断点续传" en:@"Reconnecting (%d/%d) from saved offset"],
               _snap.retry, _snap.maxRetry]
            : [NSString stringWithFormat:[self L:@"网络波动，正在第 %d 次自动重连并续传" en:@"Reconnecting (attempt %d)"],
               _snap.retry];
        NSTextField *rLbl = CaihongMakeLabel(retryTxt,
                                             [NSFont systemFontOfSize:10.5 weight:NSFontWeightMedium],
                                             [NSColor systemOrangeColor], NSTextAlignmentLeft);
        rLbl.frame = NSMakeRect(12.0, py, fullW - 24.0, 15.0);
        [progCard addSubview:rLbl];
        py += 18.0;
    }

    CGFloat progH = py + 8.0;
    progCard.frame = NSMakeRect(pad, y, fullW, progH);
    [_body addSubview:progCard];
    y += progH + 12.0;

    /* 3. 可视化进度看板（在线更新 6 阶段 / 版本回退 3 阶段分轨渲染） */
    CaihongBentoCardView *boardCard = [[CaihongBentoCardView alloc] initWithFrame:NSMakeRect(pad, y, fullW, 180.0)];
    NSTextField *bHdr = CaihongMakeLabel(
        isRollback ? [self L:@"回退进度看板" en:@"Rollback Steps"]
                   : [self L:@"安装进度看板" en:@"Installation Steps"],
        [NSFont systemFontOfSize:11.0 weight:NSFontWeightSemibold],
        [NSColor secondaryLabelColor], NSTextAlignmentLeft);
    bHdr.frame = NSMakeRect(12.0, 10.0, fullW - 24.0, 15.0);
    [boardCard addSubview:bHdr];

    NSArray<NSString *> *stepTitles = isRollback
        ? @[
            [self L:@"准备本机回退环境" en:@"Prepare Rollback Runtime"],
            [self L:@"校验并交换上一版本启动文件" en:@"Verify & Swap Previous Boot Files"],
            [self L:@"回读校验启动分区" en:@"Verify Boot Partition"],
          ]
        : @[
            [self L:@"准备本机更新环境" en:@"Prepare Update Runtime"],
            [self L:@"下载并校验更新包" en:@"Download & Verify Release"],
            [self L:@"定位启动分区与基础缓存" en:@"Locate Boot Partition & Cache"],
            [self L:@"组装新内核与本机驱动" en:@"Prelink Kernel & Drivers"],
            [self L:@"备份旧版并写入启动分区" en:@"Backup Previous & Write Boot"],
            [self L:@"回读校验新系统载荷" en:@"Verify Committed System"],
          ];

    CGFloat sy = 32.0;
    for (NSInteger i = 0; i < (NSInteger)stepTitles.count; ++i) {
        BOOL completed = (_snap.state == CaihongOtaDone) || (i < curIdx);
        BOOL active = (_snap.state == CaihongOtaRunning && i == curIdx);
        BOOL failedHere = (isStopped && i == curIdx);

        NSString *symName = completed ? @"checkmark.circle.fill"
                          : (failedHere ? @"exclamationmark.circle.fill"
                          : (active ? @"record.circle.fill" : @"circle"));
        NSColor *tint = completed ? [NSColor systemGreenColor]
                      : (failedHere ? [NSColor systemOrangeColor]
                      : (active ? [NSColor controlAccentColor] : [NSColor tertiaryLabelColor]));

        NSImage *img = CaihongSymbol(symName, 14.0, NSFontWeightMedium);
        if (img) {
            NSImageView *iv = [[NSImageView alloc] initWithFrame:NSMakeRect(12.0, sy + 2.0, 16.0, 16.0)];
            iv.image = img;
            iv.contentTintColor = tint;
            [boardCard addSubview:iv];
        }

        NSTextField *sl = CaihongMakeLabel(stepTitles[(NSUInteger)i],
                                           [NSFont systemFontOfSize:12.0 weight:(active || failedHere) ? NSFontWeightSemibold : NSFontWeightRegular],
                                           (completed || active || failedHere) ? [NSColor labelColor] : [NSColor secondaryLabelColor],
                                           NSTextAlignmentLeft);
        sl.frame = NSMakeRect(34.0, sy + 1.0, fullW - 122.0, 17.0);
        [boardCard addSubview:sl];

        NSString *tagTxt = completed ? [self L:@"已完成" en:@"Done"]
                         : (failedHere ? [self L:@"未完成" en:@"Stopped"]
                         : (active ? [self L:@"进行中" en:@"Active"] : [self L:@"等待" en:@"Pending"]));
        NSTextField *tl = CaihongMakeLabel(tagTxt,
                                           [NSFont systemFontOfSize:10.5 weight:NSFontWeightMedium],
                                           tint, NSTextAlignmentRight);
        tl.frame = NSMakeRect(fullW - 86.0, sy + 2.0, 74.0, 15.0);
        [boardCard addSubview:tl];
        sy += 24.0;
    }

    CGFloat boardH = sy + 8.0;
    boardCard.frame = NSMakeRect(pad, y, fullW, boardH);
    [_body addSubview:boardCard];
    y += boardH + 12.0;

    /* 4. 结果提示横幅（按更新 / 回退分轨呈现） */
    if (_snap.state == CaihongOtaDone || isStopped) {
        CaihongBentoCardView *noteCard = [[CaihongBentoCardView alloc] initWithFrame:NSMakeRect(pad, y, fullW, 56.0)];
        noteCard.customFillColor = (_snap.state == CaihongOtaDone)
            ? [[NSColor systemGreenColor] colorWithAlphaComponent:0.12]
            : [[NSColor systemOrangeColor] colorWithAlphaComponent:0.12];
        NSString *noteStr = nil;
        if (isStopped && [category isEqualToString:@"recovery_failed"]) {
            noteStr = [self L:@"请保持供电，暂勿重启。请先检查并修复启动文件。"
                            en:@"Keep the device powered on. Check and repair the boot files before restarting."];
        } else if (isRollback) {
            if (_snap.state == CaihongOtaDone) {
                noteStr = [self L:@"已切换至上一引导版本并完成回读校验，个人数据与软件保持不变。重启后即可生效。"
                                en:@"Switched to the previous boot version and verified. Personal data is unchanged. Restart to apply."];
            } else if ([category isEqualToString:@"no_backup"]) {
                noteStr = [self L:@"回退需要上一版本的启动文件备份。可关闭提示，继续检查更新。"
                                en:@"Rollback requires a previous boot backup. Dismiss this message to check for updates."];
            } else if ([category isEqualToString:@"busy"]) {
                noteStr = [self L:@"请等待当前任务结束后再试。" en:@"Wait for the current task to finish before trying again."];
            } else if ([category isEqualToString:@"network"]) {
                noteStr = [self L:@"请检查网络连接后重试。" en:@"Check your network connection and try again."];
            } else if ([category isEqualToString:@"disk_space"]) {
                noteStr = [self L:@"请释放存储空间后重试。" en:@"Free up storage space and try again."];
            } else if ([category isEqualToString:@"permission"] || [category isEqualToString:@"storage"]) {
                noteStr = [self L:@"请确认能写入所需文件后再试。" en:@"Check that the required files are writable before trying again."];
            } else if ([category isEqualToString:@"runtime"]) {
                noteStr = [self L:@"请稍后重新尝试回退。" en:@"Try rolling back again later."];
            } else {
                noteStr = [self L:@"请先检查启动文件，确认可用后再重试或重启。"
                                en:@"Check that the boot files are usable before trying again or restarting."];
            }
        } else {
            noteStr = (_snap.state == CaihongOtaDone)
                ? [self L:@"新版本已完整写入启动分区并完成回读校验，旧版本已自动备份至回退槽。重启后即可生效。"
                          en:@"The update is verified and ready. Previous boot files are safely backed up. Restart to apply."]
                : (curIdx >= 4
                   ? [self L:@"写入或校验启动分区时已中止并触发回滚保护。请勿强行断电，点击重试或重启后确认回退状态。"
                             en:@"Stopped during boot write/verify with rollback protection active. Retry carefully before rebooting."]
                   : [self L:@"已下载的进度已自动保存，点击“继续重试”将从断点续传。当前系统与个人数据未受影响。"
                             en:@"Download progress is saved. Click Retry to resume from where it stopped. Your system and data remain intact."]);
        }
        NSTextField *nl = CaihongMakeLabel(noteStr, [NSFont systemFontOfSize:11.0 weight:NSFontWeightRegular],
                                           [NSColor labelColor], NSTextAlignmentLeft);
        nl.maximumNumberOfLines = 3;
        nl.lineBreakMode = NSLineBreakByWordWrapping;
        nl.frame = NSMakeRect(12.0, 10.0, fullW - 24.0, 36.0);
        [noteCard addSubview:nl];
        [_body addSubview:noteCard];
        y += 66.0;
    }

    /* 5. 底部操作按钮区 */
    CGFloat btnW = (fullW - 10.0) * 0.5;
    CGFloat btnY = y + 2.0;
    if (_snap.state == CaihongOtaDone) {
        CaihongActionButton *laterBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(pad, btnY, btnW, 32.0)];
        laterBtn.bordered = NO;
        laterBtn.buttonText = [self L:@"稍后重启" en:@"Restart Later"];
        laterBtn.target = self;
        laterBtn.action = @selector(onHide:);
        [_body addSubview:laterBtn];

        CaihongActionButton *rebootBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(pad + btnW + 10.0, btnY, btnW, 32.0)];
        rebootBtn.bordered = NO;
        rebootBtn.emphasizedStyle = YES;
        rebootBtn.buttonText = [self L:@"立即重启生效" en:@"Restart Now"];
        rebootBtn.target = self;
        rebootBtn.action = @selector(onRestartNow:);
        [_body addSubview:rebootBtn];
    } else if (isStopped) {
        if (isRollback) {
            CaihongActionButton *clearBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(pad, btnY, btnW, 32.0)];
            clearBtn.bordered = NO;
            clearBtn.buttonText = [self L:@"关闭提示 / 恢复检查更新" en:@"Dismiss & Reset"];
            clearBtn.target = self;
            clearBtn.action = @selector(onClear:);
            [_body addSubview:clearBtn];

            CaihongActionButton *retryRbBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(pad + btnW + 10.0, btnY, btnW, 32.0)];
            retryRbBtn.bordered = NO;
            retryRbBtn.emphasizedStyle = YES;
            retryRbBtn.buttonText = [self L:@"重新尝试回退" en:@"Retry Rollback"];
            retryRbBtn.target = self;
            retryRbBtn.action = @selector(onRetryRollback:);
            [_body addSubview:retryRbBtn];
        } else {
            CaihongActionButton *closeBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(pad, btnY, btnW, 32.0)];
            closeBtn.bordered = NO;
            closeBtn.buttonText = [self L:@"关闭" en:@"Close"];
            closeBtn.target = self;
            closeBtn.action = @selector(onHide:);
            [_body addSubview:closeBtn];

            CaihongActionButton *retryBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(pad + btnW + 10.0, btnY, btnW, 32.0)];
            retryBtn.bordered = NO;
            retryBtn.emphasizedStyle = YES;
            retryBtn.buttonText = [self L:@"继续重试（断点续传）" en:@"Retry & Resume"];
            retryBtn.target = self;
            retryBtn.action = @selector(onRetry:);
            [_body addSubview:retryBtn];

            btnY += 40.0;
            CaihongActionButton *clearBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(pad, btnY, btnW, 32.0)];
            clearBtn.bordered = NO;
            clearBtn.buttonText = [self L:@"放弃并重置" en:@"Reset"];
            clearBtn.target = self;
            clearBtn.action = @selector(onClear:);
            [_body addSubview:clearBtn];

            CaihongActionButton *reinstallBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(pad + btnW + 10.0, btnY, btnW, 32.0)];
            reinstallBtn.bordered = NO;
            reinstallBtn.buttonText = [self L:@"重刷最新版" en:@"Reinstall Latest"];
            reinstallBtn.target = self;
            reinstallBtn.action = @selector(onReinstall:);
            [_body addSubview:reinstallBtn];
        }
    } else if (_snap.state == CaihongOtaIdle) {
        CGFloat triW = (fullW - 16.0) / 3.0;
        CaihongActionButton *closeBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(pad, btnY, triW, 32.0)];
        closeBtn.bordered = NO;
        closeBtn.buttonText = [self L:@"关闭" en:@"Close"];
        closeBtn.target = self;
        closeBtn.action = @selector(onHide:);
        [_body addSubview:closeBtn];

        CaihongActionButton *reinstallBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(pad + triW + 8.0, btnY, triW, 32.0)];
        reinstallBtn.bordered = NO;
        reinstallBtn.buttonText = [self L:@"重刷最新版" en:@"Reinstall Latest"];
        reinstallBtn.target = self;
        reinstallBtn.action = @selector(onReinstall:);
        [_body addSubview:reinstallBtn];

        CaihongActionButton *check = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(pad + (triW + 8.0) * 2.0, btnY, triW, 32.0)];
        check.bordered = NO;
        check.emphasizedStyle = YES;
        check.buttonText = [self L:@"检查更新" en:@"Check Updates"];
        check.target = self;
        check.action = @selector(onCheck:);
        [_body addSubview:check];
    } else if (isRollback) {
        /* 回退运行中属于不可取消临界操作，隐藏无效取消按钮 */
        CaihongActionButton *minBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(pad, btnY, fullW, 32.0)];
        minBtn.bordered = NO;
        minBtn.emphasizedStyle = YES;
        minBtn.buttonText = [self L:@"隐藏到状态栏" en:@"Hide to Menu Bar"];
        minBtn.target = self;
        minBtn.action = @selector(onHide:);
        [_body addSubview:minBtn];
    } else {
        BOOL inCommit = (curIdx >= 4);
        CaihongActionButton *cancelBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(pad, btnY, btnW, 32.0)];
        cancelBtn.bordered = NO;
        cancelBtn.destructiveStyle = YES;
        cancelBtn.enabled = !inCommit;
        cancelBtn.buttonText = inCommit
            ? [self L:@"正在安全写入…" en:@"Committing…"]
            : [self L:@"取消更新" en:@"Cancel Update"];
        cancelBtn.target = self;
        cancelBtn.action = @selector(onCancel:);
        [_body addSubview:cancelBtn];

        CaihongActionButton *minBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(pad + btnW + 10.0, btnY, btnW, 32.0)];
        minBtn.bordered = NO;
        minBtn.emphasizedStyle = YES;
        minBtn.buttonText = [self L:@"隐藏到状态栏" en:@"Hide to Menu Bar"];
        minBtn.target = self;
        minBtn.action = @selector(onHide:);
        [_body addSubview:minBtn];
    }

    CGFloat targetH = btnY + 48.0;
    NSRect winFrame = self.window.frame;
    CGFloat diff = targetH - self.window.contentLayoutRect.size.height;
    if (fabs(diff) > 1.0) {
        winFrame.origin.y -= diff;
        winFrame.size.height += diff;
        [self.window setFrame:winFrame display:YES];
    }
}

- (void)onHide:(id)sender {
    (void)sender;
    [self.window orderOut:nil];
    [self.delegate updateWindowRequestHideToMenuBar];
}

- (void)onCheck:(id)sender {
    (void)sender;
    [self.delegate updateWindowRequestCheck];
}

- (void)onReinstall:(id)sender {
    (void)sender;
    [self.delegate updateWindowRequestReinstall];
}

- (void)onCancel:(id)sender {
    (void)sender;
    [self.delegate updateWindowRequestCancel];
}

- (void)onRetry:(id)sender {
    (void)sender;
    [self.delegate updateWindowRequestRetry];
}

- (void)onRetryRollback:(id)sender {
    (void)sender;
    [self.delegate updateWindowRequestRetryRollback];
}

- (void)onClear:(id)sender {
    (void)sender;
    [self.delegate updateWindowRequestClear];
}

- (void)onRestartNow:(id)sender {
    (void)sender;
    [self.delegate updateWindowRequestRestartNow];
}

@end

#endif /* OPD2404_CAIHONG_UPDATE_WINDOW_H */
