/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * CaihongStatus 360pt Bento 毛玻璃状态栏控制面板（纯 Objective-C AppKit，零 Swift / 零 QuartzCore）。
 * 对标 ErhaiStatus 视觉体验并深度融合一加平板 Pro（OPD2404）独有硬件控制、SUPERVOOC 闪充遥测、
 * 接收预览版更新 (Beta) 开关、GitHub OTA 实时进度条、全部硬件参数折叠抽屉及多系统切换。
 */
#ifndef OPD2404_CAIHONG_STATUS_POPOVER_H
#define OPD2404_CAIHONG_STATUS_POPOVER_H

#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#include <math.h>
#include <stdio.h>
#include <time.h>

#include "CaihongMetrics.h"
#include "CompanionPolicy.h"

static const CGFloat kCaihongPopoverWidth = 360.0;
static const CGFloat kCaihongOuterPad = 12.0;
static const CGFloat kCaihongCardGap = 8.0;
static const CGFloat kCaihongCardRadius = 12.0;

typedef struct {
    BOOL keepAwake;
    BOOL autoRotateUnlocked;
    BOOL rotateLocked;
    int rotateDegrees;
    BOOL autoFitRotatedWindows;
    BOOL oskFocusMode;
    BOOL oskVisible;
    BOOL oskFloating;
    BOOL bootStatusKnown;
    BOOL reverseMouse;
    BOOL reverseTrackpad;
    BOOL allowPrerelease;
    BOOL disableAutoUpdateCheck;
    BOOL checkingUpdate;
    BOOL updatingOnline;
    int otaPercent;
    int otaRunState; /* 0=idle, 1=running, 2=done, 3=error, 4=cancelled */
    BOOL isRollback;
    PadUpdateState updateState;
    BOOL expandDetails;
    int touchMode;
    int pogoPalmMs;
    BOOL touchWakeEnabled;
    int perfProfile;
    int autoSleepDelaySec;
    double refreshIntervalSec;
    CaihongBarDisplayPrefs barPrefs;
} CaihongPanelControlState;

@protocol CaihongStatusPopoverDelegate <NSObject>
- (void)popoverRequestRefreshNow;
- (void)popoverToggleKeepAwake;
- (void)popoverToggleAutoRotate;
- (void)popoverSetRotateModeAuto:(BOOL)autoRotate degrees:(int)degrees;
- (void)popoverToggleAutoFitRotatedWindows;
- (void)popoverFitRotatedWindowsNow;
- (void)popoverToggleOsk;
- (void)popoverToggleOskFocusMode;
- (void)popoverSetOskLayoutMode:(NSString *)modeKey;
- (void)popoverToggleMacKeys;
- (void)popoverToggleReverseMouse;
- (void)popoverToggleReverseTrackpad;
- (void)popoverSetTorchPercent:(int)percent;
- (void)popoverSetNightShiftKelvin:(int)kelvin;
- (void)popoverSetChargeLimitPercent:(int)percent;
- (void)popoverSetTouchMode:(int)mode;
- (void)popoverSetPogoPalmMs:(int)ms;
- (void)popoverToggleTouchWake;
- (void)popoverSetPerfProfile:(int)profile;
- (void)popoverSetAutoSleepDelaySec:(int)seconds;
- (void)popoverSetPanelAutoMinHz:(int)hz;
- (void)popoverSetPanelHz:(int)hz;
- (void)popoverToggleBetaChannel;
- (void)popoverToggleAutoUpdateCheck;
- (void)popoverCheckUpdatesNow;
- (void)popoverOnlineUpgradeNow;
- (void)popoverReinstallLatestNow;
- (void)popoverShowUpdateWindow;
- (void)popoverClearOtaState;
- (void)popoverRetryRollback;
- (void)popoverShowMaintenanceGuide;
- (void)popoverExportDiagnostics;
- (void)popoverRestartToTarget:(NSString *)target;
- (void)popoverClearNextBootTarget;
- (void)popoverRequestShutdown;
- (void)popoverSetExpandDetails:(BOOL)expanded;
- (void)popoverUpdateBarPrefs:(CaihongBarDisplayPrefs)prefs refreshSec:(double)refreshSec;
- (void)popoverOpenReleasesPage;
- (void)popoverQuitApp;
- (void)popoverDidFinishLiveScrolling;
@end

/* ============================================================================
 * 公共基础视图组件（全部基于 NSBezierPath 自绘，零 QuartzCore 依赖）
 * ============================================================================ */

@interface CaihongFlippedView : NSView
@end

@implementation CaihongFlippedView
+ (BOOL)isCompatibleWithResponsiveScrolling { return YES; }
- (BOOL)isFlipped { return YES; }
@end

static inline BOOL CaihongIsDarkAppearance(NSAppearance *appearance) {
    NSAppearance *a = appearance ?: [NSAppearance currentDrawingAppearance];
    NSAppearanceName best = [a bestMatchFromAppearancesWithNames:@[
        NSAppearanceNameAqua, NSAppearanceNameDarkAqua,
        NSAppearanceNameVibrantLight, NSAppearanceNameVibrantDark
    ]];
    return [best isEqualToString:NSAppearanceNameDarkAqua] ||
           [best isEqualToString:NSAppearanceNameVibrantDark];
}

static inline NSColor *CaihongCardFillColor(NSAppearance *appearance) {
    return CaihongIsDarkAppearance(appearance)
        ? [NSColor colorWithCalibratedWhite:1.0 alpha:0.075]
        : [NSColor colorWithCalibratedWhite:1.0 alpha:0.62];
}

static inline NSColor *CaihongCardBorderColor(NSAppearance *appearance) {
    return CaihongIsDarkAppearance(appearance)
        ? [NSColor colorWithCalibratedWhite:1.0 alpha:0.12]
        : [NSColor colorWithCalibratedWhite:0.0 alpha:0.08];
}

static inline NSColor *CaihongColorForTempLevel(PadTempLevel level) {
    switch (level) {
        case PAD_TEMP_LEVEL_CRITICAL: return [NSColor systemRedColor];
        case PAD_TEMP_LEVEL_HOT:      return [NSColor systemRedColor];
        case PAD_TEMP_LEVEL_WARM:     return [NSColor systemOrangeColor];
        case PAD_TEMP_LEVEL_NORMAL:
        default:                      return [NSColor systemGreenColor];
    }
}

static inline NSColor *CaihongColorForMemPressure(int level) {
    if (level == PAD_MEM_PRESSURE_CRITICAL) return [NSColor systemRedColor];
    if (level == PAD_MEM_PRESSURE_WARN) return [NSColor systemOrangeColor];
    return [NSColor systemGreenColor];
}

static inline NSImage *CaihongSymbol(NSString *name, CGFloat pt, NSFontWeight weight) {
    NSImage *img = [NSImage imageWithSystemSymbolName:name accessibilityDescription:nil];
    if (!img) return nil;
    NSImageSymbolConfiguration *cfg = [NSImageSymbolConfiguration configurationWithPointSize:pt weight:weight];
    return [img imageWithSymbolConfiguration:cfg] ?: img;
}

/* 缓存预光栅化着色后的 SF Symbol 位图，避免每次 drawRect 重新执行离屏 SourceAtop 混合 */
static inline NSImage *CaihongTintedSymbol(NSString *name, CGFloat pt, NSFontWeight weight,
                                            NSColor *color, NSAppearance *appearance) {
    if (!name.length || !color) return nil;
    static NSCache<NSString *, NSImage *> *cache = nil;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        cache = [[NSCache alloc] init];
        cache.countLimit = 128;
    });
    NSAppearance *eff = appearance ?: [NSAppearance currentDrawingAppearance];
    __block NSColor *resolved = nil;
    if (eff) {
        [eff performAsCurrentDrawingAppearance:^{
            resolved = [color colorUsingColorSpace:[NSColorSpace sRGBColorSpace]];
        }];
    } else {
        resolved = [color colorUsingColorSpace:[NSColorSpace sRGBColorSpace]];
    }
    CGFloat r = 0.0, g = 0.0, b = 0.0, a = 1.0;
    BOOL canCache = (resolved != nil);
    if (resolved) {
        [resolved getRed:&r green:&g blue:&b alpha:&a];
    } else {
        resolved = color;
    }
    NSString *key = canCache
        ? [NSString stringWithFormat:@"%@|%.1f|%.2f|%.3f,%.3f,%.3f,%.3f|%@",
           name, (double)pt, (double)weight, (double)r, (double)g, (double)b, (double)a, eff.name ?: @""]
        : nil;
    if (key) {
        NSImage *hit = [cache objectForKey:key];
        if (hit) return hit;
    }
    NSImage *sym = CaihongSymbol(name, pt, weight);
    if (!sym) return nil;
    NSSize symSize = sym.size;
    if (symSize.width <= 0.0 || symSize.height <= 0.0) return sym;
    const CGFloat scale = 2.0;
    NSInteger pixW = (NSInteger)ceil(symSize.width * scale);
    NSInteger pixH = (NSInteger)ceil(symSize.height * scale);
    if (pixW < 2) pixW = 2;
    if (pixH < 2) pixH = 2;
    NSBitmapImageRep *rep = [[NSBitmapImageRep alloc]
        initWithBitmapDataPlanes:NULL
                      pixelsWide:pixW
                      pixelsHigh:pixH
                   bitsPerSample:8
                 samplesPerPixel:4
                        hasAlpha:YES
                        isPlanar:NO
                  colorSpaceName:NSCalibratedRGBColorSpace
                    bitmapFormat:0
                     bytesPerRow:0
                    bitsPerPixel:0];
    NSImage *tinted = nil;
    if (rep) {
        rep.size = symSize;
        [NSGraphicsContext saveGraphicsState];
        NSGraphicsContext *ctx = [NSGraphicsContext graphicsContextWithBitmapImageRep:rep];
        [NSGraphicsContext setCurrentContext:ctx];
        ctx.imageInterpolation = NSImageInterpolationHigh;
        NSRect dstRect = NSMakeRect(0.0, 0.0, symSize.width, symSize.height);
        void (^drawBlock)(void) = ^{
            [sym drawInRect:dstRect fromRect:NSZeroRect operation:NSCompositingOperationSourceOver fraction:1.0];
            [resolved set];
            NSRectFillUsingOperation(dstRect, NSCompositingOperationSourceAtop);
        };
        if (eff) {
            [eff performAsCurrentDrawingAppearance:drawBlock];
        } else {
            drawBlock();
        }
        [NSGraphicsContext restoreGraphicsState];
        tinted = [[NSImage alloc] initWithSize:symSize];
        [tinted addRepresentation:rep];
        tinted.template = NO;
    } else {
        tinted = sym;
    }
    if (key && tinted) {
        [cache setObject:tinted forKey:key];
    }
    return tinted;
}

static inline NSTextField *CaihongMakeLabel(NSString *text, NSFont *font, NSColor *color, NSTextAlignment align) {
    NSTextField *lbl = [[NSTextField alloc] initWithFrame:NSZeroRect];
    lbl.stringValue = text ?: @"";
    lbl.font = font;
    lbl.textColor = color ?: [NSColor labelColor];
    lbl.alignment = align;
    lbl.bordered = NO;
    lbl.bezeled = NO;
    lbl.drawsBackground = NO;
    lbl.editable = NO;
    lbl.selectable = NO;
    lbl.lineBreakMode = NSLineBreakByTruncatingTail;
    return lbl;
}

static inline void CaihongSetLabelTextIfChanged(NSTextField *lbl, NSString *text) {
    if (!lbl) return;
    NSString *next = text ?: @"";
    if (![lbl.stringValue isEqualToString:next]) {
        lbl.stringValue = next;
    }
}

static inline void CaihongSetLabelColorIfChanged(NSTextField *lbl, NSColor *color) {
    if (!lbl || !color) return;
    if (lbl.textColor != color && ![lbl.textColor isEqual:color]) {
        lbl.textColor = color;
    }
}

/* Bento 卡片容器：12pt 圆角毛玻璃内层卡片 + 0.5pt 细描边（可选内建标题绘制减少子视图层） */
@interface CaihongBentoCardView : NSView
@property (nonatomic, strong) NSColor *customFillColor;
@property (nonatomic, copy) NSString *cardTitle;
@property (nonatomic, assign) CGFloat cardTitleMaxWidth;
@end

@implementation CaihongBentoCardView
+ (BOOL)isCompatibleWithResponsiveScrolling { return YES; }
- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        self.wantsLayer = YES;
        self.canDrawSubviewsIntoLayer = YES;
        self.layerContentsRedrawPolicy = NSViewLayerContentsRedrawOnSetNeedsDisplay;
    }
    return self;
}
- (BOOL)isFlipped { return YES; }
- (void)viewDidChangeEffectiveAppearance {
    [super viewDidChangeEffectiveAppearance];
    [self setNeedsDisplay:YES];
}
- (void)setCustomFillColor:(NSColor *)customFillColor {
    _customFillColor = customFillColor;
    [self setNeedsDisplay:YES];
}
- (void)setCardTitle:(NSString *)cardTitle {
    if (_cardTitle == cardTitle || [_cardTitle isEqualToString:cardTitle]) return;
    _cardTitle = [cardTitle copy];
    [self setNeedsDisplay:YES];
}
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect bounds = NSInsetRect(self.bounds, 0.5, 0.5);
    NSBezierPath *path = [NSBezierPath bezierPathWithRoundedRect:bounds
                                                         xRadius:kCaihongCardRadius
                                                         yRadius:kCaihongCardRadius];
    NSColor *fill = self.customFillColor ?: CaihongCardFillColor(self.effectiveAppearance);
    [fill setFill];
    [path fill];

    [CaihongCardBorderColor(self.effectiveAppearance) setStroke];
    path.lineWidth = 0.5;
    [path stroke];

    if (self.cardTitle.length > 0) {
        static NSFont *cardTitleFont = nil;
        static NSMutableParagraphStyle *cardTitlePs = nil;
        static dispatch_once_t cardTitleOnce;
        dispatch_once(&cardTitleOnce, ^{
            cardTitleFont = [NSFont systemFontOfSize:11.0 weight:NSFontWeightSemibold];
            cardTitlePs = [[NSMutableParagraphStyle alloc] init];
            cardTitlePs.alignment = NSTextAlignmentLeft;
            cardTitlePs.lineBreakMode = NSLineBreakByTruncatingTail;
        });
        CGFloat maxW = (self.cardTitleMaxWidth > 0.0) ? self.cardTitleMaxWidth : fmax(20.0, self.bounds.size.width - 20.0);
        NSDictionary *attrs = @{
            NSFontAttributeName: cardTitleFont,
            NSForegroundColorAttributeName: [NSColor secondaryLabelColor],
            NSParagraphStyleAttributeName: cardTitlePs
        };
        [self.cardTitle drawInRect:NSMakeRect(10.0, 8.0, maxW, 15.0) withAttributes:attrs];
    }
}
@end

/* 单图层合并绘制卡片折叠详情键值行，避免展开详情时生成 60+ 独立 NSTextField */
@interface CaihongDetailRowsView : NSView
@property (nonatomic, copy) NSArray<NSArray<NSString *> *> *rows;
@end

@implementation CaihongDetailRowsView
+ (BOOL)isCompatibleWithResponsiveScrolling { return YES; }
- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        self.wantsLayer = YES;
        self.layerContentsRedrawPolicy = NSViewLayerContentsRedrawOnSetNeedsDisplay;
    }
    return self;
}
- (BOOL)isFlipped { return YES; }
- (void)viewDidChangeEffectiveAppearance {
    [super viewDidChangeEffectiveAppearance];
    [self setNeedsDisplay:YES];
}
- (void)setRows:(NSArray<NSArray<NSString *> *> *)rows {
    NSArray<NSArray<NSString *> *> *next = rows ? [rows copy] : @[];
    if (_rows && [_rows isEqualToArray:next]) return;
    _rows = next;
    [self setNeedsDisplay:YES];
}
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    if (_rows.count == 0) return;
    CGFloat w = self.bounds.size.width;
    [[[NSColor separatorColor] colorWithAlphaComponent:0.45] setFill];
    NSRectFillUsingOperation(NSMakeRect(10.0, 3.0, fmax(0.0, w - 20.0), 0.5),
                             NSCompositingOperationSourceOver);

    static NSMutableParagraphStyle *leftPs = nil;
    static NSMutableParagraphStyle *rightPs = nil;
    static NSFont *kFont = nil;
    static NSFont *vFont = nil;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        leftPs = [[NSMutableParagraphStyle alloc] init];
        leftPs.alignment = NSTextAlignmentLeft;
        leftPs.lineBreakMode = NSLineBreakByTruncatingTail;
        rightPs = [[NSMutableParagraphStyle alloc] init];
        rightPs.alignment = NSTextAlignmentRight;
        rightPs.lineBreakMode = NSLineBreakByTruncatingTail;
        kFont = [NSFont systemFontOfSize:10.5 weight:NSFontWeightRegular];
        vFont = [NSFont monospacedDigitSystemFontOfSize:10.5 weight:NSFontWeightMedium];
    });
    NSDictionary *kAttrs = @{
        NSFontAttributeName: kFont,
        NSForegroundColorAttributeName: [NSColor secondaryLabelColor],
        NSParagraphStyleAttributeName: leftPs
    };
    NSDictionary *vAttrs = @{
        NSFontAttributeName: vFont,
        NSForegroundColorAttributeName: [NSColor labelColor],
        NSParagraphStyleAttributeName: rightPs
    };
    CGFloat innerW = fmax(0.0, w - 20.0);
    CGFloat kW = innerW * 0.42;
    CGFloat vW = innerW * 0.58;
    CGFloat y = 9.0;
    for (NSArray<NSString *> *pair in _rows) {
        if (pair.count < 2) continue;
        NSString *k = pair[0];
        NSString *v = pair[1];
        if (v.length == 0) continue;
        [k drawInRect:NSMakeRect(10.0, y, kW, 15.0) withAttributes:kAttrs];
        [v drawInRect:NSMakeRect(10.0 + kW, y, vW, 15.0) withAttributes:vAttrs];
        y += 17.0;
    }
}
@end

/* 顶栏 34×34 平板圆角徽章 */
@interface CaihongSquircleIconView : NSView
@property (nonatomic, copy) NSString *symbolName;
@end

@implementation CaihongSquircleIconView
+ (BOOL)isCompatibleWithResponsiveScrolling { return YES; }
- (void)viewDidChangeEffectiveAppearance {
    [super viewDidChangeEffectiveAppearance];
    [self setNeedsDisplay:YES];
}
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSBezierPath *bg = [NSBezierPath bezierPathWithRoundedRect:self.bounds xRadius:9.0 yRadius:9.0];
    [[[NSColor controlAccentColor] colorWithAlphaComponent:0.16] setFill];
    [bg fill];

    NSImage *tinted = CaihongTintedSymbol(self.symbolName ?: @"ipad.landscape", 16.0,
                                          NSFontWeightSemibold, [NSColor controlAccentColor],
                                          self.effectiveAppearance);
    if (tinted) {
        CGFloat w = fmin(tinted.size.width, 22.0);
        CGFloat h = fmin(tinted.size.height, 22.0);
        [tinted drawInRect:NSMakeRect((self.bounds.size.width - w) * 0.5,
                                      (self.bounds.size.height - h) * 0.5,
                                      w, h)
                  fromRect:NSZeroRect
                 operation:NSCompositingOperationSourceOver
                  fraction:1.0];
    }
}
@end

/* 保留 AppKit 对翻转坐标、滚动裁剪、拖出取消和键盘操作的原生处理。
 * 首次点击直接交给按钮，跟踪结束前保持同一个控件和 target。 */
@interface CaihongControlButton : NSButton
@end

@implementation CaihongControlButton
+ (BOOL)isCompatibleWithResponsiveScrolling { return YES; }
- (instancetype)initWithFrame:(NSRect)frame {
    self = [super initWithFrame:frame];
    if (self) {
        [self setButtonType:NSButtonTypeMomentaryPushIn];
        [self sendActionOn:NSEventMaskLeftMouseUp];
    }
    return self;
}
- (BOOL)acceptsFirstMouse:(NSEvent *)event {
    (void)event;
    return self.enabled;
}
- (void)viewDidChangeEffectiveAppearance {
    [super viewDidChangeEffectiveAppearance];
    [self setNeedsDisplay:YES];
}
@end

static inline BOOL CaihongInteractionInProgress(void) {
    return [NSEvent pressedMouseButtons] != 0 || NSApp.modalWindow != nil ||
           [[NSRunLoop mainRunLoop].currentMode isEqualToString:NSEventTrackingRunLoopMode];
}

/* 顶栏圆形功能按钮（支持更新提示红点） */
@interface CaihongCircleIconButton : CaihongControlButton
@property (nonatomic, copy) NSString *symbolName;
@property (nonatomic, assign) BOOL showBadgeDot;
@property (nonatomic, assign) BOOL activeTint;
@end

@implementation CaihongCircleIconButton
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = NSInsetRect(self.bounds, 1.0, 1.0);
    NSBezierPath *circle = [NSBezierPath bezierPathWithOvalInRect:b];
    if (self.activeTint) {
        [[[NSColor controlAccentColor] colorWithAlphaComponent:0.20] setFill];
    } else if (self.isHighlighted) {
        [[[NSColor labelColor] colorWithAlphaComponent:0.14] setFill];
    } else {
        [[[NSColor labelColor] colorWithAlphaComponent:0.06] setFill];
    }
    [circle fill];

    NSColor *tint = self.activeTint ? [NSColor controlAccentColor] : [NSColor labelColor];
    NSImage *tinted = CaihongTintedSymbol(self.symbolName ?: @"ellipsis", 12.5,
                                          NSFontWeightMedium, tint, self.effectiveAppearance);
    if (tinted) {
        CGFloat w = fmin(tinted.size.width, 15.0);
        CGFloat h = fmin(tinted.size.height, 15.0);
        [tinted drawInRect:NSMakeRect((self.bounds.size.width - w) * 0.5,
                                      (self.bounds.size.height - h) * 0.5,
                                      w, h)
                  fromRect:NSZeroRect
                 operation:NSCompositingOperationSourceOver
                  fraction:1.0];
    }

    if (self.showBadgeDot) {
        [[NSColor systemRedColor] setFill];
        NSBezierPath *dot = [NSBezierPath bezierPathWithOvalInRect:
            NSMakeRect(self.bounds.size.width - 7.5, self.bounds.size.height - 7.5, 6.0, 6.0)];
        [dot fill];
    }
}
@end

/* 胶囊徽章（支持 SUPERVOOC 闪充专属高亮、快充、普通与点击按钮模式） */
typedef NS_ENUM(NSInteger, CaihongPillStyle) {
    CaihongPillNeutral = 0,
    CaihongPillAccentSubtle = 1,
    CaihongPillAccentSolid = 2,
    CaihongPillSupervooc = 3,
    CaihongPillFastCharge = 4,
    CaihongPillWarning = 5
};

@interface CaihongPillButton : CaihongControlButton
@property (nonatomic, assign) CaihongPillStyle pillStyle;
@property (nonatomic, copy) NSString *pillText;
+ (NSFont *)pillFont;
+ (CGFloat)preferredWidthForText:(NSString *)text minWidth:(CGFloat)minW maxWidth:(CGFloat)maxW;
- (void)updatePillStyle:(CaihongPillStyle)style text:(NSString *)text;
@end

@implementation CaihongPillButton
+ (NSFont *)pillFont {
    static NSFont *pillFont = nil;
    static dispatch_once_t pillFontOnce;
    dispatch_once(&pillFontOnce, ^{
        pillFont = [NSFont monospacedDigitSystemFontOfSize:10.5 weight:NSFontWeightSemibold];
    });
    return pillFont;
}
+ (CGFloat)preferredWidthForText:(NSString *)text minWidth:(CGFloat)minW maxWidth:(CGFloat)maxW {
    NSString *t = text ?: @"";
    NSSize sz = [t sizeWithAttributes:@{ NSFontAttributeName: [self pillFont] }];
    return fmin(fmax(minW, ceil(sz.width) + 16.0), maxW);
}
- (void)updatePillStyle:(CaihongPillStyle)style text:(NSString *)text {
    NSString *next = text ?: @"";
    BOOL sameText = (_pillText == next) || (_pillText && [_pillText isEqualToString:next]);
    if (_pillStyle == style && sameText) return;
    _pillStyle = style;
    _pillText = [next copy];
    [self setNeedsDisplay:YES];
}
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = NSInsetRect(self.bounds, 0.5, 0.5);
    NSBezierPath *pill = [NSBezierPath bezierPathWithRoundedRect:b xRadius:b.size.height * 0.5 yRadius:b.size.height * 0.5];

    NSColor *bg = nil;
    NSColor *fg = nil;
    switch (self.pillStyle) {
        case CaihongPillAccentSolid:
            bg = [NSColor controlAccentColor];
            fg = [NSColor whiteColor];
            break;
        case CaihongPillSupervooc:
            bg = [NSColor systemTealColor];
            fg = [NSColor whiteColor];
            break;
        case CaihongPillFastCharge:
            bg = [[NSColor systemGreenColor] colorWithAlphaComponent:0.20];
            fg = [NSColor systemGreenColor];
            break;
        case CaihongPillWarning:
            bg = [[NSColor systemOrangeColor] colorWithAlphaComponent:0.20];
            fg = [NSColor systemOrangeColor];
            break;
        case CaihongPillAccentSubtle:
            bg = [[NSColor controlAccentColor] colorWithAlphaComponent:0.15];
            fg = [NSColor controlAccentColor];
            break;
        case CaihongPillNeutral:
        default:
            bg = [[NSColor labelColor] colorWithAlphaComponent:0.08];
            fg = [NSColor secondaryLabelColor];
            break;
    }
    if (self.isHighlighted) {
        bg = [bg blendedColorWithFraction:0.18 ofColor:[NSColor blackColor]] ?: bg;
    }
    [bg setFill];
    [pill fill];

    NSDictionary *attrs = @{
        NSFontAttributeName: [CaihongPillButton pillFont],
        NSForegroundColorAttributeName: fg
    };
    NSString *t = self.pillText ?: @"";
    NSSize sz = [t sizeWithAttributes:attrs];
    [t drawAtPoint:NSMakePoint(floor((self.bounds.size.width - sz.width) * 0.5),
                               floor((self.bounds.size.height - sz.height) * 0.5))
        withAttributes:attrs];
}
@end

/* 28 点平滑面积折线图（支持双曲线叠加用于实时网速下行/上行） */
@interface CaihongSparklineView : NSView
@property (nonatomic, strong) NSColor *primaryColor;
@property (nonatomic, strong) NSColor *secondaryColor;
@property (nonatomic, assign) double maxFloor;
- (void)setPrimaryValues:(const double *)vals count:(unsigned)count;
- (void)setSecondaryValues:(const double *)vals count:(unsigned)count;
@end

@implementation CaihongSparklineView {
    double _pVals[OPD2404_SPARKLINE_CAP];
    unsigned _pCount;
    double _sVals[OPD2404_SPARKLINE_CAP];
    unsigned _sCount;
    NSColor *_cachedGradColor;
    NSString *_cachedGradAppearanceName;
    NSGradient *_cachedGrad;
}

+ (BOOL)isCompatibleWithResponsiveScrolling { return YES; }

- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        _primaryColor = [NSColor systemBlueColor];
        _secondaryColor = [NSColor systemGreenColor];
        _maxFloor = 100.0;
    }
    return self;
}

- (void)viewDidChangeEffectiveAppearance {
    [super viewDidChangeEffectiveAppearance];
    _cachedGrad = nil;
    _cachedGradAppearanceName = nil;
    [self setNeedsDisplay:YES];
}

- (void)setPrimaryValues:(const double *)vals count:(unsigned)count {
    unsigned n = count > OPD2404_SPARKLINE_CAP ? OPD2404_SPARKLINE_CAP : count;
    if (n == _pCount && (n == 0u || (vals && memcmp(_pVals, vals, n * sizeof(double)) == 0))) {
        return;
    }
    if (vals && n > 0u) memcpy(_pVals, vals, n * sizeof(double));
    _pCount = n;
    [self setNeedsDisplay:YES];
}

- (void)setSecondaryValues:(const double *)vals count:(unsigned)count {
    unsigned n = count > OPD2404_SPARKLINE_CAP ? OPD2404_SPARKLINE_CAP : count;
    if (n == _sCount && (n == 0u || (vals && memcmp(_sVals, vals, n * sizeof(double)) == 0))) {
        return;
    }
    if (vals && n > 0u) memcpy(_sVals, vals, n * sizeof(double));
    _sCount = n;
    [self setNeedsDisplay:YES];
}

- (void)drawSeries:(const double *)vals count:(unsigned)count peak:(double)peak color:(NSColor *)color fillArea:(BOOL)fillArea {
    if (count < 2u || peak <= 0.0) return;
    CGFloat w = self.bounds.size.width;
    CGFloat h = self.bounds.size.height - 4.0;
    if (w <= 4.0 || h <= 4.0) return;

    NSBezierPath *line = [NSBezierPath bezierPath];
    line.lineWidth = 1.5;
    line.lineJoinStyle = NSLineJoinStyleRound;
    line.lineCapStyle = NSLineCapStyleRound;

    CGFloat stepX = w / (CGFloat)(OPD2404_SPARKLINE_CAP - 1u);
    CGFloat startX = w - stepX * (CGFloat)(count - 1u);
    NSPoint lastPt = NSZeroPoint;

    for (unsigned i = 0u; i < count; ++i) {
        double ratio = vals[i] / peak;
        if (!isfinite(ratio) || ratio < 0.0) ratio = 0.0;
        if (ratio > 1.0) ratio = 1.0;
        NSPoint pt = NSMakePoint(startX + stepX * (CGFloat)i, 2.0 + (CGFloat)ratio * h);
        if (i == 0u) {
            [line moveToPoint:pt];
        } else {
            NSPoint mid = NSMakePoint((lastPt.x + pt.x) * 0.5, (lastPt.y + pt.y) * 0.5);
            [line curveToPoint:pt controlPoint1:NSMakePoint(mid.x, lastPt.y) controlPoint2:NSMakePoint(mid.x, pt.y)];
        }
        lastPt = pt;
    }

    if (fillArea) {
        NSBezierPath *area = [line copy];
        [area lineToPoint:NSMakePoint(lastPt.x, 1.0)];
        [area lineToPoint:NSMakePoint(startX, 1.0)];
        [area closePath];
        NSString *appName = self.effectiveAppearance.name ?: @"";
        if (!_cachedGrad ||
            (_cachedGradColor != color && ![_cachedGradColor isEqual:color]) ||
            ![_cachedGradAppearanceName isEqualToString:appName]) {
            _cachedGradColor = color;
            _cachedGradAppearanceName = [appName copy];
            _cachedGrad = [[NSGradient alloc]
                initWithStartingColor:[color colorWithAlphaComponent:0.26]
                          endingColor:[color colorWithAlphaComponent:0.02]];
        }
        [_cachedGrad drawInBezierPath:area angle:-90.0];
    }

    [color setStroke];
    [line stroke];

    [color setFill];
    NSBezierPath *dot = [NSBezierPath bezierPathWithOvalInRect:
        NSMakeRect(lastPt.x - 2.2, lastPt.y - 2.2, 4.4, 4.4)];
    [dot fill];
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    /* 柔和底线网格 */
    [[[NSColor separatorColor] colorWithAlphaComponent:0.35] setStroke];
    NSBezierPath *base = [NSBezierPath bezierPath];
    base.lineWidth = 0.5;
    [base moveToPoint:NSMakePoint(0.0, 1.0)];
    [base lineToPoint:NSMakePoint(self.bounds.size.width, 1.0)];
    [base stroke];

    double peak = opd2404_sparkline_peak(_pVals, _pCount, _maxFloor);
    if (_sCount > 0u) {
        double sp = opd2404_sparkline_peak(_sVals, _sCount, _maxFloor);
        if (sp > peak) peak = sp;
    }
    if (_sCount >= 2u) {
        [self drawSeries:_sVals count:_sCount peak:peak color:self.secondaryColor fillArea:NO];
    }
    if (_pCount >= 2u) {
        [self drawSeries:_pVals count:_pCount peak:peak color:self.primaryColor fillArea:YES];
    }
}
@end

/* 双层胶囊进度条（用于内存实占+压缩、电池电量、OTA 实时升级进度） */
@interface CaihongCapsuleBarView : NSView
@property (nonatomic, assign) double primaryFraction;
@property (nonatomic, assign) double secondaryFraction;
@property (nonatomic, strong) NSColor *primaryColor;
@property (nonatomic, strong) NSColor *secondaryColor;
@end

@implementation CaihongCapsuleBarView
+ (BOOL)isCompatibleWithResponsiveScrolling { return YES; }
- (void)viewDidChangeEffectiveAppearance {
    [super viewDidChangeEffectiveAppearance];
    [self setNeedsDisplay:YES];
}
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = self.bounds;
    CGFloat r = b.size.height * 0.5;
    NSBezierPath *track = [NSBezierPath bezierPathWithRoundedRect:b xRadius:r yRadius:r];
    [[[NSColor labelColor] colorWithAlphaComponent:0.10] setFill];
    [track fill];

    double p = fmax(0.0, fmin(1.0, self.primaryFraction));
    double s = fmax(0.0, fmin(1.0 - p, self.secondaryFraction));
    double total = p + s;

    if (total > 0.005) {
        CGFloat totW = fmax(b.size.height, b.size.width * (CGFloat)total);
        NSBezierPath *secPath = [NSBezierPath bezierPathWithRoundedRect:NSMakeRect(0.0, 0.0, totW, b.size.height)
                                                                xRadius:r yRadius:r];
        [(self.secondaryColor ?: [self.primaryColor colorWithAlphaComponent:0.42]) setFill];
        [secPath fill];
    }
    if (p > 0.005) {
        CGFloat priW = fmax(b.size.height, b.size.width * (CGFloat)p);
        NSBezierPath *priPath = [NSBezierPath bezierPathWithRoundedRect:NSMakeRect(0.0, 0.0, priW, b.size.height)
                                                                xRadius:r yRadius:r];
        [(self.primaryColor ?: [NSColor controlAccentColor]) setFill];
        [priPath fill];
    }
}
@end

/* 控制中心圆形快捷磁贴（38pt 圆形图标 + 底部标签） */
@interface CaihongQuickTileButton : CaihongControlButton
@property (nonatomic, copy) NSString *symbolName;
@property (nonatomic, copy) NSString *tileTitle;
@property (nonatomic, assign) BOOL tileActive;
@property (nonatomic, strong) NSColor *activeColor;
- (void)updateTileActive:(BOOL)active enabled:(BOOL)enabled;
@end

@implementation CaihongQuickTileButton
- (BOOL)isFlipped { return YES; }
- (void)updateTileActive:(BOOL)active enabled:(BOOL)enabled {
    if (_tileActive == active && self.enabled == enabled) return;
    _tileActive = active;
    self.enabled = enabled;
    [self setNeedsDisplay:YES];
}
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    CGFloat w = self.bounds.size.width;
    CGFloat circleD = 36.0;
    NSRect cRect = NSMakeRect(floor((w - circleD) * 0.5), 2.0, circleD, circleD);
    NSBezierPath *circle = [NSBezierPath bezierPathWithOvalInRect:cRect];

    NSColor *act = self.activeColor ?: [NSColor controlAccentColor];
    NSColor *bg = self.tileActive
        ? act
        : (CaihongIsDarkAppearance(self.effectiveAppearance)
           ? [NSColor colorWithCalibratedWhite:1.0 alpha:0.11]
           : [NSColor colorWithCalibratedWhite:0.0 alpha:0.065]);
    if (self.isHighlighted) {
        bg = [bg blendedColorWithFraction:0.15 ofColor:[NSColor blackColor]] ?: bg;
    }
    if (!self.isEnabled) {
        bg = [bg colorWithAlphaComponent:0.35];
    }
    [bg setFill];
    [circle fill];

    NSColor *iconColor = self.tileActive ? [NSColor whiteColor] : [NSColor labelColor];
    if (!self.isEnabled) iconColor = [NSColor tertiaryLabelColor];
    NSImage *tinted = CaihongTintedSymbol(self.symbolName ?: @"circle", 15.0,
                                          NSFontWeightMedium, iconColor, self.effectiveAppearance);
    if (tinted) {
        CGFloat sw = fmin(tinted.size.width, 18.0);
        CGFloat sh = fmin(tinted.size.height, 18.0);
        [tinted drawInRect:NSMakeRect(NSMinX(cRect) + (circleD - sw) * 0.5,
                                      NSMinY(cRect) + (circleD - sh) * 0.5,
                                      sw, sh)
                  fromRect:NSZeroRect
                 operation:NSCompositingOperationSourceOver
                  fraction:1.0];
    }

    static NSMutableParagraphStyle *tilePs = nil;
    static NSFont *tileFontReg = nil;
    static NSFont *tileFontBold = nil;
    static dispatch_once_t tileStyleOnce;
    dispatch_once(&tileStyleOnce, ^{
        tilePs = [[NSMutableParagraphStyle alloc] init];
        tilePs.alignment = NSTextAlignmentCenter;
        tilePs.lineBreakMode = NSLineBreakByTruncatingTail;
        tileFontReg = [NSFont systemFontOfSize:10.0 weight:NSFontWeightRegular];
        tileFontBold = [NSFont systemFontOfSize:10.0 weight:NSFontWeightSemibold];
    });
    NSDictionary *attrs = @{
        NSFontAttributeName: self.tileActive ? tileFontBold : tileFontReg,
        NSForegroundColorAttributeName: self.isEnabled ? [NSColor labelColor] : [NSColor tertiaryLabelColor],
        NSParagraphStyleAttributeName: tilePs
    };
    NSString *lbl = self.tileTitle ?: @"";
    [lbl drawInRect:NSMakeRect(0.0, 41.0, w, 14.0) withAttributes:attrs];
}
@end

/* 底部动作胶囊按钮（用于系统切换与维护操作） */
@interface CaihongActionButton : CaihongControlButton
@property (nonatomic, copy) NSString *buttonText;
@property (nonatomic, assign) BOOL destructiveStyle;
@property (nonatomic, assign) BOOL emphasizedStyle;
@end

@implementation CaihongActionButton
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = NSInsetRect(self.bounds, 0.5, 0.5);
    NSBezierPath *path = [NSBezierPath bezierPathWithRoundedRect:b xRadius:8.0 yRadius:8.0];
    NSColor *bg = nil;
    NSColor *fg = nil;
    if (self.emphasizedStyle) {
        bg = [NSColor controlAccentColor];
        fg = [NSColor whiteColor];
    } else if (self.destructiveStyle) {
        bg = [[NSColor systemRedColor] colorWithAlphaComponent:0.14];
        fg = [NSColor systemRedColor];
    } else {
        bg = [[NSColor labelColor] colorWithAlphaComponent:0.08];
        fg = [NSColor labelColor];
    }
    if (!self.isEnabled) {
        bg = [bg colorWithAlphaComponent:0.45];
        fg = [NSColor tertiaryLabelColor];
    } else if (self.isHighlighted) {
        bg = [bg blendedColorWithFraction:0.18 ofColor:[NSColor blackColor]] ?: bg;
    }
    [bg setFill];
    [path fill];

    static NSFont *actionFont = nil;
    static dispatch_once_t actionFontOnce;
    dispatch_once(&actionFontOnce, ^{
        actionFont = [NSFont systemFontOfSize:11.0 weight:NSFontWeightMedium];
    });
    NSDictionary *attrs = @{
        NSFontAttributeName: actionFont,
        NSForegroundColorAttributeName: fg
    };
    NSString *t = self.buttonText ?: @"";
    NSSize sz = [t sizeWithAttributes:attrs];
    [t drawAtPoint:NSMakePoint(floor((self.bounds.size.width - sz.width) * 0.5),
                               floor((self.bounds.size.height - sz.height) * 0.5))
        withAttributes:attrs];
}
@end

/* 轻量纯 AppKit 分段选择条（直接继承 NSControl，零 SwiftUI / RenderBox / 子图层；可选内建左侧行标题） */
@interface CaihongSegmentedBar : NSControl
@property (nonatomic, copy) NSArray<NSString *> *labels;
@property (nonatomic, assign) NSInteger selectedSegment;
@property (nonatomic, copy) NSString *rowTitle;
@property (nonatomic, assign) CGFloat trackLeadingX;
+ (instancetype)segmentedBarWithLabels:(NSArray<NSString *> *)labels
                              selected:(NSInteger)selected
                                target:(id)target
                                action:(SEL)action;
@end

@implementation CaihongSegmentedBar {
    NSArray<NSString *> *_labels;
    NSInteger _selectedSegment;
    NSInteger _pressedSegment;
    NSString *_rowTitle;
    CGFloat _trackLeadingX;
    NSFont *_barFont;
    BOOL _barEnabled;
    __weak id _barTarget;
    SEL _barAction;
}

+ (BOOL)isCompatibleWithResponsiveScrolling { return YES; }

+ (instancetype)segmentedBarWithLabels:(NSArray<NSString *> *)labels
                              selected:(NSInteger)selected
                                target:(id)target
                                action:(SEL)action {
    CaihongSegmentedBar *bar = [[CaihongSegmentedBar alloc] initWithFrame:NSZeroRect];
    bar.labels = labels ?: @[];
    bar.selectedSegment = (selected >= 0 && (NSUInteger)selected < bar.labels.count) ? selected : -1;
    bar.target = target;
    bar.action = action;
    return bar;
}

- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        _labels = @[];
        _selectedSegment = -1;
        _pressedSegment = -1;
        _barEnabled = YES;
    }
    return self;
}

- (BOOL)isFlipped { return YES; }
- (void)viewDidChangeEffectiveAppearance {
    [super viewDidChangeEffectiveAppearance];
    [self setNeedsDisplay:YES];
}
- (BOOL)acceptsFirstMouse:(NSEvent *)event { (void)event; return _barEnabled; }
- (BOOL)isEnabled { return _barEnabled; }
- (void)setEnabled:(BOOL)enabled {
    if (_barEnabled == enabled) return;
    _barEnabled = enabled;
    [self setNeedsDisplay:YES];
}
- (id)target { return _barTarget; }
- (void)setTarget:(id)target { _barTarget = target; }
- (SEL)action { return _barAction; }
- (void)setAction:(SEL)action { _barAction = action; }
- (NSFont *)font { return _barFont; }
- (void)setFont:(NSFont *)font {
    _barFont = font;
    [self setNeedsDisplay:YES];
}
- (NSArray<NSString *> *)labels { return _labels; }
- (void)setLabels:(NSArray<NSString *> *)labels {
    _labels = [labels copy] ?: @[];
    if (_selectedSegment >= (NSInteger)_labels.count) _selectedSegment = -1;
    [self setNeedsDisplay:YES];
}
- (NSInteger)selectedSegment { return _selectedSegment; }
- (void)setSelectedSegment:(NSInteger)selectedSegment {
    NSInteger clamped = (selectedSegment >= 0 && (NSUInteger)selectedSegment < _labels.count) ? selectedSegment : -1;
    if (_selectedSegment == clamped) return;
    _selectedSegment = clamped;
    [self setNeedsDisplay:YES];
}
- (NSString *)rowTitle { return _rowTitle; }
- (void)setRowTitle:(NSString *)rowTitle {
    _rowTitle = [rowTitle copy];
    [self setNeedsDisplay:YES];
}
- (CGFloat)trackLeadingX { return _trackLeadingX; }
- (void)setTrackLeadingX:(CGFloat)trackLeadingX {
    _trackLeadingX = fmax(0.0, trackLeadingX);
    [self setNeedsDisplay:YES];
}

- (NSRect)trackRect {
    NSRect b = self.bounds;
    CGFloat lead = fmin(_trackLeadingX, fmax(0.0, b.size.width - 20.0));
    return NSMakeRect(lead, 0.0, fmax(0.0, b.size.width - lead), b.size.height);
}

- (NSInteger)segmentIndexAtPoint:(NSPoint)pt {
    NSUInteger count = _labels.count;
    NSRect tr = [self trackRect];
    if (count == 0 || !NSPointInRect(pt, tr) || tr.size.width <= 0.0) return -1;
    CGFloat segW = tr.size.width / (CGFloat)count;
    NSInteger idx = (NSInteger)floor((pt.x - tr.origin.x) / segW);
    if (idx < 0) idx = 0;
    if ((NSUInteger)idx >= count) idx = (NSInteger)count - 1;
    return idx;
}

- (void)mouseDown:(NSEvent *)event {
    if (!_barEnabled || _labels.count == 0) return;
    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    _pressedSegment = [self segmentIndexAtPoint:pt];
    [self setNeedsDisplay:YES];

    while (YES) {
        NSEvent *next = [self.window nextEventMatchingMask:(NSEventMaskLeftMouseDragged | NSEventMaskLeftMouseUp)];
        if (!next) break;
        NSPoint cur = [self convertPoint:next.locationInWindow fromView:nil];
        NSInteger hit = [self segmentIndexAtPoint:cur];
        if (next.type == NSEventTypeLeftMouseUp) {
            _pressedSegment = -1;
            if (hit >= 0) {
                _selectedSegment = hit;
                [self setNeedsDisplay:YES];
                if (_barAction) {
                    [NSApp sendAction:_barAction to:_barTarget from:self];
                }
            } else {
                [self setNeedsDisplay:YES];
            }
            break;
        }
        if (hit != _pressedSegment) {
            _pressedSegment = hit;
            [self setNeedsDisplay:YES];
        }
    }
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = self.bounds;
    NSUInteger count = _labels.count;
    if (count == 0 || b.size.width <= 2.0 || b.size.height <= 2.0) return;

    NSRect tr = [self trackRect];
    if (_rowTitle.length > 0 && tr.origin.x > 8.0) {
        static NSFont *rowTitleFont = nil;
        static NSMutableParagraphStyle *rowTitlePs = nil;
        static dispatch_once_t rowTitleOnce;
        dispatch_once(&rowTitleOnce, ^{
            rowTitleFont = [NSFont systemFontOfSize:10.5 weight:NSFontWeightMedium];
            rowTitlePs = [[NSMutableParagraphStyle alloc] init];
            rowTitlePs.alignment = NSTextAlignmentLeft;
            rowTitlePs.lineBreakMode = NSLineBreakByTruncatingTail;
        });
        NSDictionary *tAttrs = @{
            NSFontAttributeName: rowTitleFont,
            NSForegroundColorAttributeName: [NSColor secondaryLabelColor],
            NSParagraphStyleAttributeName: rowTitlePs
        };
        NSSize tsz = [_rowTitle sizeWithAttributes:tAttrs];
        CGFloat tty = floor((b.size.height - tsz.height) * 0.5);
        [_rowTitle drawInRect:NSMakeRect(0.0, tty, fmax(4.0, tr.origin.x - 4.0), ceil(tsz.height) + 1.0)
               withAttributes:tAttrs];
    }

    if (tr.size.width <= 4.0) return;
    BOOL dark = CaihongIsDarkAppearance(self.effectiveAppearance);
    NSBezierPath *track = [NSBezierPath bezierPathWithRoundedRect:tr xRadius:6.0 yRadius:6.0];
    [(dark ? [NSColor colorWithCalibratedWhite:1.0 alpha:0.10]
           : [NSColor colorWithCalibratedWhite:0.0 alpha:0.065]) setFill];
    [track fill];

    CGFloat segW = tr.size.width / (CGFloat)count;

    /* 未选中相邻段之间绘制柔和细分隔线 */
    NSColor *sepColor = dark ? [NSColor colorWithCalibratedWhite:1.0 alpha:0.12]
                             : [NSColor colorWithCalibratedWhite:0.0 alpha:0.10];
    [sepColor setFill];
    for (NSUInteger i = 1; i < count; ++i) {
        if ((NSInteger)i == _selectedSegment || (NSInteger)(i - 1) == _selectedSegment) continue;
        CGFloat sx = floor(tr.origin.x + (CGFloat)i * segW);
        NSRectFillUsingOperation(NSMakeRect(sx, 5.0, 0.5, fmax(2.0, tr.size.height - 10.0)),
                                 NSCompositingOperationSourceOver);
    }

    /* 按压态高亮底 */
    if (_pressedSegment >= 0 && (NSUInteger)_pressedSegment < count && _pressedSegment != _selectedSegment) {
        NSRect pr = NSMakeRect(tr.origin.x + (CGFloat)_pressedSegment * segW + 2.0, 2.0,
                               fmax(2.0, segW - 4.0), fmax(2.0, tr.size.height - 4.0));
        NSBezierPath *pp = [NSBezierPath bezierPathWithRoundedRect:pr xRadius:4.5 yRadius:4.5];
        [(dark ? [NSColor colorWithCalibratedWhite:1.0 alpha:0.10]
               : [NSColor colorWithCalibratedWhite:0.0 alpha:0.07]) setFill];
        [pp fill];
    }

    /* 选中段圆角滑块 */
    if (_selectedSegment >= 0 && (NSUInteger)_selectedSegment < count) {
        NSRect sr = NSMakeRect(tr.origin.x + (CGFloat)_selectedSegment * segW + 2.0, 2.0,
                               fmax(2.0, segW - 4.0), fmax(2.0, tr.size.height - 4.0));
        NSBezierPath *sp = [NSBezierPath bezierPathWithRoundedRect:sr xRadius:4.5 yRadius:4.5];
        NSColor *thumbBg = dark ? [NSColor colorWithCalibratedWhite:1.0 alpha:0.22]
                                : [NSColor colorWithCalibratedWhite:1.0 alpha:0.92];
        if (_pressedSegment == _selectedSegment) {
            thumbBg = [thumbBg blendedColorWithFraction:0.12 ofColor:[NSColor blackColor]] ?: thumbBg;
        }
        [thumbBg setFill];
        [sp fill];
        if (!dark) {
            [[NSColor colorWithCalibratedWhite:0.0 alpha:0.08] setStroke];
            sp.lineWidth = 0.5;
            [sp stroke];
        }
    }

    static NSFont *defaultRegFont = nil;
    static NSFont *defaultBoldFont = nil;
    static NSMutableParagraphStyle *segPs = nil;
    static dispatch_once_t segStyleOnce;
    dispatch_once(&segStyleOnce, ^{
        defaultRegFont = [NSFont monospacedDigitSystemFontOfSize:10.0 weight:NSFontWeightMedium];
        defaultBoldFont = [NSFont monospacedDigitSystemFontOfSize:10.0 weight:NSFontWeightSemibold];
        segPs = [[NSMutableParagraphStyle alloc] init];
        segPs.alignment = NSTextAlignmentCenter;
        segPs.lineBreakMode = NSLineBreakByTruncatingTail;
    });

    NSFont *regFont = _barFont ?: defaultRegFont;
    NSFont *selFont = _barFont ? [NSFont monospacedDigitSystemFontOfSize:_barFont.pointSize weight:NSFontWeightSemibold] : defaultBoldFont;

    for (NSUInteger i = 0; i < count; ++i) {
        BOOL isSel = ((NSInteger)i == _selectedSegment);
        NSColor *fg = !_barEnabled ? [NSColor tertiaryLabelColor]
                                   : (isSel ? [NSColor labelColor] : [NSColor secondaryLabelColor]);
        NSDictionary *attrs = @{
            NSFontAttributeName: isSel ? selFont : regFont,
            NSForegroundColorAttributeName: fg,
            NSParagraphStyleAttributeName: segPs
        };
        NSString *txt = _labels[i] ?: @"";
        NSSize sz = [txt sizeWithAttributes:attrs];
        CGFloat ty = floor((tr.size.height - sz.height) * 0.5);
        [txt drawInRect:NSMakeRect(tr.origin.x + (CGFloat)i * segW + 2.0, ty, fmax(2.0, segW - 4.0), ceil(sz.height) + 1.0)
         withAttributes:attrs];
    }
}
@end

/* 轻量纯 AppKit 复选框（直接继承 NSControl，零 SwiftUI / RenderBox / 子图层） */
@interface CaihongCheckboxButton : NSControl
@property (nonatomic, copy) NSString *title;
@property (nonatomic, assign) NSControlStateValue state;
+ (instancetype)checkboxWithTitle:(NSString *)title target:(id)target action:(SEL)action;
@end

@implementation CaihongCheckboxButton {
    NSString *_chkTitle;
    NSControlStateValue _chkState;
    NSFont *_chkFont;
    BOOL _chkEnabled;
    BOOL _chkHighlighted;
    __weak id _chkTarget;
    SEL _chkAction;
}

+ (BOOL)isCompatibleWithResponsiveScrolling { return YES; }

+ (instancetype)checkboxWithTitle:(NSString *)title target:(id)target action:(SEL)action {
    CaihongCheckboxButton *btn = [[CaihongCheckboxButton alloc] initWithFrame:NSZeroRect];
    btn.title = title ?: @"";
    btn.target = target;
    btn.action = action;
    return btn;
}

- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        _chkTitle = @"";
        _chkState = NSControlStateValueOff;
        _chkEnabled = YES;
        _chkHighlighted = NO;
    }
    return self;
}

- (BOOL)isFlipped { return YES; }
- (void)viewDidChangeEffectiveAppearance {
    [super viewDidChangeEffectiveAppearance];
    [self setNeedsDisplay:YES];
}
- (BOOL)acceptsFirstMouse:(NSEvent *)event { (void)event; return _chkEnabled; }
- (BOOL)isEnabled { return _chkEnabled; }
- (void)setEnabled:(BOOL)enabled {
    if (_chkEnabled == enabled) return;
    _chkEnabled = enabled;
    [self setNeedsDisplay:YES];
}
- (id)target { return _chkTarget; }
- (void)setTarget:(id)target { _chkTarget = target; }
- (SEL)action { return _chkAction; }
- (void)setAction:(SEL)action { _chkAction = action; }
- (NSFont *)font { return _chkFont; }
- (void)setFont:(NSFont *)font {
    _chkFont = font;
    [self setNeedsDisplay:YES];
}
- (NSString *)title { return _chkTitle; }
- (void)setTitle:(NSString *)title {
    _chkTitle = [title copy] ?: @"";
    [self setNeedsDisplay:YES];
}
- (NSControlStateValue)state { return _chkState; }
- (void)setState:(NSControlStateValue)state {
    if (_chkState == state) return;
    _chkState = state;
    [self setNeedsDisplay:YES];
}

- (void)mouseDown:(NSEvent *)event {
    if (!_chkEnabled) return;
    (void)event;
    _chkHighlighted = YES;
    [self setNeedsDisplay:YES];

    while (YES) {
        NSEvent *next = [self.window nextEventMatchingMask:(NSEventMaskLeftMouseDragged | NSEventMaskLeftMouseUp)];
        if (!next) break;
        NSPoint cur = [self convertPoint:next.locationInWindow fromView:nil];
        BOOL inside = NSPointInRect(cur, self.bounds);
        if (next.type == NSEventTypeLeftMouseUp) {
            _chkHighlighted = NO;
            if (inside) {
                _chkState = (_chkState == NSControlStateValueOn) ? NSControlStateValueOff : NSControlStateValueOn;
                [self setNeedsDisplay:YES];
                if (_chkAction) {
                    [NSApp sendAction:_chkAction to:_chkTarget from:self];
                }
            } else {
                [self setNeedsDisplay:YES];
            }
            break;
        }
        if (inside != _chkHighlighted) {
            _chkHighlighted = inside;
            [self setNeedsDisplay:YES];
        }
    }
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = self.bounds;
    BOOL dark = CaihongIsDarkAppearance(self.effectiveAppearance);
    BOOL checked = (_chkState == NSControlStateValueOn);

    CGFloat boxSize = 14.0;
    NSRect boxRect = NSMakeRect(1.0, floor((b.size.height - boxSize) * 0.5), boxSize, boxSize);
    NSBezierPath *box = [NSBezierPath bezierPathWithRoundedRect:boxRect xRadius:3.5 yRadius:3.5];

    if (checked) {
        NSColor *fill = [NSColor controlAccentColor];
        if (!_chkEnabled) fill = [fill colorWithAlphaComponent:0.42];
        else if (_chkHighlighted) fill = [fill blendedColorWithFraction:0.18 ofColor:[NSColor blackColor]] ?: fill;
        [fill setFill];
        [box fill];

        NSBezierPath *tick = [NSBezierPath bezierPath];
        tick.lineWidth = 1.6;
        tick.lineCapStyle = NSLineCapStyleRound;
        tick.lineJoinStyle = NSLineJoinStyleRound;
        [tick moveToPoint:NSMakePoint(NSMinX(boxRect) + 3.4, NSMinY(boxRect) + 7.2)];
        [tick lineToPoint:NSMakePoint(NSMinX(boxRect) + 6.0, NSMinY(boxRect) + 9.9)];
        [tick lineToPoint:NSMakePoint(NSMinX(boxRect) + 10.6, NSMinY(boxRect) + 4.3)];
        [[NSColor whiteColor] setStroke];
        [tick stroke];
    } else {
        NSColor *fill = dark ? [NSColor colorWithCalibratedWhite:1.0 alpha:_chkHighlighted ? 0.16 : 0.08]
                             : [NSColor colorWithCalibratedWhite:_chkHighlighted ? 0.88 : 1.0 alpha:0.75];
        NSColor *stroke = dark ? [NSColor colorWithCalibratedWhite:1.0 alpha:_chkEnabled ? 0.28 : 0.14]
                               : [NSColor colorWithCalibratedWhite:0.0 alpha:_chkEnabled ? 0.24 : 0.12];
        [fill setFill];
        [box fill];
        [stroke setStroke];
        box.lineWidth = 0.8;
        [box stroke];
    }

    static NSFont *defaultChkFont = nil;
    static NSMutableParagraphStyle *chkPs = nil;
    static dispatch_once_t chkStyleOnce;
    dispatch_once(&chkStyleOnce, ^{
        defaultChkFont = [NSFont systemFontOfSize:11.0 weight:NSFontWeightRegular];
        chkPs = [[NSMutableParagraphStyle alloc] init];
        chkPs.alignment = NSTextAlignmentLeft;
        chkPs.lineBreakMode = NSLineBreakByTruncatingTail;
    });

    NSFont *useFont = _chkFont ?: defaultChkFont;
    NSDictionary *attrs = @{
        NSFontAttributeName: useFont,
        NSForegroundColorAttributeName: _chkEnabled ? [NSColor labelColor] : [NSColor tertiaryLabelColor],
        NSParagraphStyleAttributeName: chkPs
    };
    NSString *t = _chkTitle ?: @"";
    NSSize sz = [t sizeWithAttributes:attrs];
    CGFloat tx = NSMaxX(boxRect) + 6.0;
    CGFloat tw = fmax(0.0, b.size.width - tx);
    CGFloat ty = floor((b.size.height - sz.height) * 0.5);
    [t drawInRect:NSMakeRect(tx, ty, tw, ceil(sz.height) + 1.0) withAttributes:attrs];
}
@end

/* 极简 1pt 卡片内部分隔线（替代 NSBox 分隔线） */
@interface CaihongSeparatorView : NSView
@end

@implementation CaihongSeparatorView
+ (BOOL)isCompatibleWithResponsiveScrolling { return YES; }
- (void)viewDidChangeEffectiveAppearance {
    [super viewDidChangeEffectiveAppearance];
    [self setNeedsDisplay:YES];
}
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    [[[NSColor separatorColor] colorWithAlphaComponent:0.45] setFill];
    NSRectFillUsingOperation(self.bounds, NSCompositingOperationSourceOver);
}
@end

/* ============================================================================
 * CaihongStatusPopoverController：主 Bento 面板视图控制器
 * ============================================================================ */

@interface CaihongStatusPopoverController : NSViewController
@property (nonatomic, weak) id<CaihongStatusPopoverDelegate> delegate;
- (void)updateWithSnapshot:(const CaihongTelemetrySnapshot *)snap
              controlState:(CaihongPanelControlState)ctrl
            currentVersion:(NSString *)currentVersion
                checkedTag:(NSString *)checkedTag
                  otaStage:(NSString *)otaStage
             nextBootLabel:(NSString *)nextBootLabel
         hasPendingBootReq:(BOOL)hasPendingBoot;
- (void)setCustomizeMode:(BOOL)customize;
- (void)resetTransientLayoutStateAndRebuild:(BOOL)rebuild;
- (void)invalidateAppearance;
@property (nonatomic, assign) BOOL transitioning;
@property (nonatomic, readonly) BOOL isLiveScrolling;
- (CGFloat)preferredPopoverHeightForScreen:(NSScreen *)screen;
@end

@implementation CaihongStatusPopoverController {
    NSVisualEffectView *_effectView;
    NSScrollView *_scrollView;
    CaihongFlippedView *_contentView;

    /* 状态缓存 */
    CaihongTelemetrySnapshot _snap;
    CaihongPanelControlState _ctrl;
    NSString *_currentVersion;
    NSString *_checkedTag;
    NSString *_otaStage;
    NSString *_nextBootLabel;
    BOOL _hasPendingBoot;
    BOOL _customizeMode;
    BOOL _layoutPending;
    BOOL _customizeRendered;
    BOOL _liveScrolling;
    uint64_t _scrollEndGen;
    uint64_t _lastScrollTickNs;
    BOOL _scrollRecoveryScheduled;
    NSPoint _lastScrollOrigin;
    CGFloat _lastContentHeight;
    NSString *_lastLayoutKey;
    NSMutableDictionary<NSString *, CaihongDetailRowsView *> *_detailViews;
    NSMutableDictionary<NSString *, NSNumber *> *_detailRowCounts;

    /* 动态遥测控件引用，支持结构未变时就地刷新，避免定时重建分段条与按钮 */
    CaihongPillButton *_verPill;
    NSTextField *_cpuPctLbl;
    CaihongSparklineView *_cpuSpark;
    NSTextField *_cpuFreqLbl;
    NSTextField *_cpuTempLbl;
    NSTextField *_memPctLbl;
    CaihongCapsuleBarView *_memBar;
    NSTextField *_memFootLbl;
    NSTextField *_memPressLbl;
    NSTextField *_netTitleLbl;
    NSTextField *_netSessLbl;
    NSTextField *_netRxLbl;
    NSTextField *_netTxLbl;
    CaihongSparklineView *_netSpark;
    NSTextField *_pwrTitleLbl;
    CaihongPillButton *_pwrPill;
    CaihongCapsuleBarView *_batBar;
    NSTextField *_pwrFootLLbl;
    NSTextField *_pwrFootRLbl;
    CaihongCapsuleBarView *_otaBar;
    NSTextField *_otaStageLbl;

    /* 快捷控制与开关控件引用，支持交互时就地更新状态而非全树重建 */
    CaihongQuickTileButton *_tileAutoRotate;
    CaihongQuickTileButton *_tileKeepAwake;
    CaihongQuickTileButton *_tileTorch;
    CaihongQuickTileButton *_tileNightShift;
    CaihongQuickTileButton *_tileChargeLimit;
    CaihongQuickTileButton *_tileOsk;
    CaihongQuickTileButton *_tileReverseMouse;
    CaihongQuickTileButton *_tileReverseTrackpad;
    CaihongSegmentedBar *_segRotate;
    CaihongSegmentedBar *_segOskMode;
    CaihongSegmentedBar *_segTouchMode;
    CaihongSegmentedBar *_segPogoPalm;
    CaihongSegmentedBar *_segPanelHz;
    CaihongSegmentedBar *_segPanelMin;
    CaihongSegmentedBar *_segTorch;
    CaihongSegmentedBar *_segNightShift;
    CaihongSegmentedBar *_segChargeLimit;
    CaihongSegmentedBar *_segPerfProfile;
    CaihongSegmentedBar *_segAutoSleep;
    CaihongCheckboxButton *_chkTouchWake;
    CaihongCheckboxButton *_chkAutoFitWindows;
    CaihongCheckboxButton *_chkMacKeys;
    CaihongCheckboxButton *_chkOskFocus;
    CaihongCheckboxButton *_chkAutoUpd;
    CaihongCheckboxButton *_chkBeta;

    /* 复用的本地化辅助 */
    BOOL _zh;

    /* 自定义设置模式控件引用 */
    CaihongCheckboxButton *_chkLiveBar;
    CaihongCheckboxButton *_chkBarPower;
    CaihongCheckboxButton *_chkBarTemp;
    CaihongCheckboxButton *_chkBarCpu;
    CaihongCheckboxButton *_chkBarMem;
    CaihongCheckboxButton *_chkBarNet;
    CaihongCheckboxButton *_chkBarNetDual;
    CaihongCheckboxButton *_chkExpandDefault;
    CaihongSegmentedBar *_segRefresh;
}

- (NSString *)L:(NSString *)zh en:(NSString *)en {
    return _zh ? zh : en;
}

- (void)loadView {
    NSArray<NSString *> *langs = [NSLocale preferredLanguages];
    _zh = (langs.count > 0 && [langs[0] hasPrefix:@"zh"]);
    _lastContentHeight = 560.0;
    _detailViews = [NSMutableDictionary dictionary];
    _detailRowCounts = [NSMutableDictionary dictionary];

    _effectView = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(0.0, 0.0, kCaihongPopoverWidth, 560.0)];
    _effectView.material = NSVisualEffectMaterialPopover;
    if (NSClassFromString(@"NSGlassEffectView") != nil) {
        /* macOS 26/27+ NSPopover 已自带液态玻璃背景窗口，避免叠加第二层 BehindWindow 实时模糊 */
        _effectView.blendingMode = NSVisualEffectBlendingModeWithinWindow;
        _effectView.state = NSVisualEffectStateInactive;
    } else {
        _effectView.blendingMode = NSVisualEffectBlendingModeBehindWindow;
        _effectView.state = NSVisualEffectStateFollowsWindowActiveState;
    }
    _effectView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;

    _scrollView = [[NSScrollView alloc] initWithFrame:_effectView.bounds];
    _scrollView.drawsBackground = NO;
    _scrollView.hasVerticalScroller = YES;
    _scrollView.autohidesScrollers = YES;
    _scrollView.scrollerStyle = NSScrollerStyleOverlay;
    _scrollView.borderType = NSNoBorder;
    _scrollView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    _scrollView.wantsLayer = YES;
    _scrollView.contentView.wantsLayer = YES;
    _scrollView.contentView.copiesOnScroll = NO;
    _scrollView.contentView.postsBoundsChangedNotifications = YES;

    _contentView = [[CaihongFlippedView alloc] initWithFrame:NSMakeRect(0.0, 0.0, kCaihongPopoverWidth, 560.0)];
    _contentView.wantsLayer = YES;
    _contentView.layerContentsRedrawPolicy = NSViewLayerContentsRedrawOnSetNeedsDisplay;
    _scrollView.documentView = _contentView;
    [_effectView addSubview:_scrollView];

    NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
    [nc addObserver:self selector:@selector(handleWillStartLiveScroll:)
               name:NSScrollViewWillStartLiveScrollNotification object:_scrollView];
    [nc addObserver:self selector:@selector(handleDidEndLiveScroll:)
               name:NSScrollViewDidEndLiveScrollNotification object:_scrollView];
    [nc addObserver:self selector:@selector(handleContentBoundsDidChange:)
               name:NSViewBoundsDidChangeNotification object:_scrollView.contentView];

    self.view = _effectView;
}

- (void)dealloc {
    [[NSNotificationCenter defaultCenter] removeObserver:self];
}

- (BOOL)isLiveScrolling {
    return _liveScrolling;
}

- (void)notifyScrollIdleFinished {
    [self.delegate popoverDidFinishLiveScrolling];
}

- (void)armScrollIdleCheckAfterMs:(int64_t)delayMs {
    if (_scrollRecoveryScheduled) return;
    _scrollRecoveryScheduled = YES;
    uint64_t gen = _scrollEndGen;
    __weak typeof(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delayMs * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        __strong typeof(weakSelf) owner = weakSelf;
        if (!owner || owner->_scrollEndGen != gen) return;
        owner->_scrollRecoveryScheduled = NO;
        uint64_t nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        uint64_t elapsedMs = (nowNs >= owner->_lastScrollTickNs)
            ? ((nowNs - owner->_lastScrollTickNs) / 1000000ULL) : 450ULL;
        if (elapsedMs < 400ULL) {
            int64_t remainMs = (int64_t)(450ULL - elapsedMs);
            if (remainMs < 60) remainMs = 60;
            [owner armScrollIdleCheckAfterMs:remainMs];
            return;
        }
        owner->_liveScrolling = NO;
        [owner notifyScrollIdleFinished];
        if (owner->_layoutPending) {
            owner->_layoutPending = NO;
            if (owner->_contentView.window.isVisible) {
                [owner refreshLayoutWhenIdle];
            }
        }
    });
}

- (void)handleWillStartLiveScroll:(NSNotification *)notification {
    (void)notification;
    _liveScrolling = YES;
    _scrollEndGen += 1u;
    _scrollRecoveryScheduled = NO;
    _lastScrollTickNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

- (void)handleContentBoundsDidChange:(NSNotification *)notification {
    (void)notification;
    if (!_scrollView) return;
    NSPoint origin = _scrollView.contentView.bounds.origin;
    if (fabs(origin.y - _lastScrollOrigin.y) < 0.5 && fabs(origin.x - _lastScrollOrigin.x) < 0.5) {
        return;
    }
    _lastScrollOrigin = origin;
    _liveScrolling = YES;
    _lastScrollTickNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    [self armScrollIdleCheckAfterMs:450];
}

- (void)viewWillAppear {
    [super viewWillAppear];
    [self resetTransientLayoutStateAndRebuild:NO];
    if (_contentView.subviews.count == 0) {
        [self rebuildLayout];
    } else if (_contentView.bounds.size.height > 0.0) {
        [_contentView prepareContentInRect:_contentView.bounds];
    }
}

- (void)viewDidDisappear {
    [super viewDidDisappear];
    [self resetTransientLayoutStateAndRebuild:NO];
}

static void CaihongMarkSubtreeNeedsDisplay(NSView *view) {
    if (!view) return;
    [view setNeedsDisplay:YES];
    for (NSView *sub in view.subviews) {
        CaihongMarkSubtreeNeedsDisplay(sub);
    }
}

- (void)invalidateAppearance {
    if (!self.isViewLoaded) return;
    CaihongMarkSubtreeNeedsDisplay(_contentView);
}

- (void)resetTransientLayoutStateAndRebuild:(BOOL)rebuild {
    _scrollEndGen += 1u;
    _scrollRecoveryScheduled = NO;
    _liveScrolling = NO;
    _layoutPending = NO;
    if (_scrollView) {
        _lastScrollOrigin = _scrollView.contentView.bounds.origin;
    }
    if (rebuild) {
        if (!self.isViewLoaded) (void)self.view;
        NSString *layoutKey = [self currentLayoutKey];
        if (!_customizeMode && _contentView.subviews.count > 0 && [_lastLayoutKey isEqualToString:layoutKey]) {
            if ([self updateExpandedDetailLabelsInPlace]) {
                [self updateDynamicViewsInPlace];
                return;
            }
        }
        [self rebuildLayout];
    }
}

- (void)handleDidEndLiveScroll:(NSNotification *)notification {
    (void)notification;
    _lastScrollTickNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    [self armScrollIdleCheckAfterMs:450];
}

- (void)setCustomizeMode:(BOOL)customize {
    if (_customizeMode == customize) return;
    _customizeMode = customize;
    _customizeRendered = NO;
    _lastLayoutKey = nil;
}

- (CGFloat)preferredPopoverHeightForScreen:(NSScreen *)screen {
    CGFloat visH = screen ? screen.visibleFrame.size.height : 800.0;
    CGFloat maxH = (CGFloat)opd2404_popover_max_height((double)visH);
    return fmin(fmax(_lastContentHeight, 320.0), maxH);
}

- (void)updateWithSnapshot:(const CaihongTelemetrySnapshot *)snap
              controlState:(CaihongPanelControlState)ctrl
            currentVersion:(NSString *)currentVersion
                checkedTag:(NSString *)checkedTag
                  otaStage:(NSString *)otaStage
             nextBootLabel:(NSString *)nextBootLabel
         hasPendingBootReq:(BOOL)hasPendingBoot {
    if (snap) _snap = *snap;
    _ctrl = ctrl;
    _currentVersion = [currentVersion copy] ?: @"";
    _checkedTag = [checkedTag copy];
    _otaStage = [otaStage copy];
    _nextBootLabel = [nextBootLabel copy] ?: @"macOS";
    _hasPendingBoot = hasPendingBoot;
    /* 首次打开前强制加载文档视图，避免第一帧为空。设置页由原控件保留编辑状态。 */
    if (!self.isViewLoaded) (void)self.view;
    if (!_customizeMode || !_customizeRendered) [self refreshLayoutWhenIdle];
}

- (NSString *)currentLayoutKey {
    /* 仅包含会影响卡片数量、显隐或高度的结构键；纯开关/分段选中态均在 updateDynamicViewsInPlace 中就地刷新 */
    return [NSString stringWithFormat:
        @"c%d|e%d|b%d,%d,%@|o%d,%d,%d,%d,%d,%@|v%d,%d,%d,%d,%d,%d,%d,%d,%d",
        _customizeMode ? 1 : 0,
        _ctrl.expandDetails ? 1 : 0,
        _ctrl.bootStatusKnown ? 1 : 0,
        _hasPendingBoot ? 1 : 0,
        _nextBootLabel ?: @"",
        _ctrl.otaRunState,
        _ctrl.isRollback ? 1 : 0,
        _ctrl.updatingOnline ? 1 : 0,
        _ctrl.checkingUpdate ? 1 : 0,
        (int)_ctrl.updateState,
        _checkedTag ?: @"",
        _snap.hasTorch ? 1 : 0,
        _snap.hasNightShift ? 1 : 0,
        _snap.hasChargeLimit ? 1 : 0,
        _snap.hasPogoMacKeys ? 1 : 0,
        _snap.panelHz > 0 ? 1 : 0,
        (_snap.hasPanelAutoMinHz && _snap.panelAutoMode != 0) ? 1 : 0,
        _snap.memory.valid ? 1 : 0,
        _snap.crashlogHasPanic ? 1 : 0,
        _ctrl.oskFocusMode ? 1 : 0];
}

- (void)clearDynamicViewRefs {
    _verPill = nil;
    _cpuPctLbl = nil;
    _cpuSpark = nil;
    _cpuFreqLbl = nil;
    _cpuTempLbl = nil;
    _memPctLbl = nil;
    _memBar = nil;
    _memFootLbl = nil;
    _memPressLbl = nil;
    _netTitleLbl = nil;
    _netSessLbl = nil;
    _netRxLbl = nil;
    _netTxLbl = nil;
    _netSpark = nil;
    _pwrTitleLbl = nil;
    _pwrPill = nil;
    _batBar = nil;
    _pwrFootLLbl = nil;
    _pwrFootRLbl = nil;
    _otaBar = nil;
    _otaStageLbl = nil;
    _tileAutoRotate = nil;
    _tileKeepAwake = nil;
    _tileTorch = nil;
    _tileNightShift = nil;
    _tileChargeLimit = nil;
    _tileOsk = nil;
    _tileReverseMouse = nil;
    _tileReverseTrackpad = nil;
    _segRotate = nil;
    _segOskMode = nil;
    _segTouchMode = nil;
    _segPogoPalm = nil;
    _segPanelHz = nil;
    _segPanelMin = nil;
    _segTorch = nil;
    _segNightShift = nil;
    _segChargeLimit = nil;
    _segPerfProfile = nil;
    _segAutoSleep = nil;
    _chkTouchWake = nil;
    _chkAutoFitWindows = nil;
    _chkMacKeys = nil;
    _chkOskFocus = nil;
    _chkAutoUpd = nil;
    _chkBeta = nil;
    [_detailViews removeAllObjects];
    [_detailRowCounts removeAllObjects];
}

- (NSArray<NSArray<NSString *> *> *)cpuDetailRows {
    char tBuf[24] = {0};
    NSMutableArray<NSArray<NSString *> *> *rows = [NSMutableArray array];
    if (_snap.cpuUserPct >= 0 && _snap.cpuSysPct >= 0) {
        [rows addObject:@[[self L:@"用户 / 系统" en:@"User / Sys"],
                          [NSString stringWithFormat:@"%d%% / %d%%", _snap.cpuUserPct, _snap.cpuSysPct]]];
    }
    if (_snap.cpuFreq.valid) {
        if (_snap.cpuFreq.domain_mhz[0] > 0)
            [rows addObject:@[[self L:@"2E 能效核" en:@"2E Eff"], [NSString stringWithFormat:@"%d MHz", _snap.cpuFreq.domain_mhz[0]]]];
        if (_snap.cpuFreq.domain_mhz[3] > 0)
            [rows addObject:@[[self L:@"1X 超大核" en:@"1X Prime"], [NSString stringWithFormat:@"%d MHz", _snap.cpuFreq.domain_mhz[3]]]];
        if (_snap.cpuFreq.l3_mhz > 0)
            [rows addObject:@[@"L3", [NSString stringWithFormat:@"%d MHz", _snap.cpuFreq.l3_mhz]]];
    }
    if (_snap.thermal.has_cpu_hotspot) {
        opd2404_format_temp_deci_c(_snap.thermal.cpu_hotspot_deci_c, tBuf, sizeof(tBuf));
        [rows addObject:@[[self L:@"核心热点" en:@"CPU Hotspot"], [NSString stringWithUTF8String:tBuf]]];
    }
    if (_snap.thermal.has_gpu) {
        opd2404_format_temp_deci_c(_snap.thermal.gpu_deci_c, tBuf, sizeof(tBuf));
        [rows addObject:@[[self L:@"GPU 温度" en:@"GPU Temp"], [NSString stringWithUTF8String:tBuf]]];
    }
    if (_snap.hasLoadAvg) {
        [rows addObject:@[[self L:@"负载" en:@"Load"],
                          [NSString stringWithFormat:@"%.1f %.1f %.1f",
                           _snap.loadAvg[0], _snap.loadAvg[1], _snap.loadAvg[2]]]];
    }
    return rows;
}

- (NSArray<NSArray<NSString *> *> *)memDetailRows {
    if (!_snap.memory.valid) return @[];
    char b1[24] = {0}, b2[24] = {0}, b3[24] = {0}, b4[24] = {0};
    return @[
        @[[self L:@"应用" en:@"App"], [NSString stringWithUTF8String:opd2404_format_memory_gb(_snap.memory.app_bytes, b1, sizeof(b1))]],
        @[[self L:@"常驻内存" en:@"Wired"], [NSString stringWithUTF8String:opd2404_format_memory_gb(_snap.memory.wired_bytes, b2, sizeof(b2))]],
        @[[self L:@"压缩" en:@"Compressed"], [NSString stringWithUTF8String:opd2404_format_memory_gb(_snap.memory.compressed_bytes, b3, sizeof(b3))]],
        @[[self L:@"交换" en:@"Swap"], _snap.memory.has_swap_usage ? [NSString stringWithUTF8String:opd2404_format_bytes_short(_snap.memory.swap_used_bytes, b4, sizeof(b4))] : @"--"],
    ];
}

- (NSArray<NSArray<NSString *> *> *)netDetailRows {
    NSMutableArray<NSArray<NSString *> *> *rows = [NSMutableArray array];
    if (_snap.primaryIfName[0] != '\0') {
        [rows addObject:@[[self L:@"活动接口" en:@"Interface"], [NSString stringWithUTF8String:_snap.primaryIfName]]];
    }
    if (_snap.primaryIpv4[0] != '\0') {
        [rows addObject:@[[self L:@"本机 IPv4" en:@"Local IPv4"], [NSString stringWithUTF8String:_snap.primaryIpv4]]];
    }
    if (_snap.wifiLink.channel > 0) {
        int mhz = _snap.wifiLink.frequency_mhz;
        NSString *band = mhz < 2500 ? @"2.4 GHz" : (mhz < 5955 ? @"5 GHz" : @"6 GHz");
        [rows addObject:@[[self L:@"Wi-Fi 频段 / 信道" en:@"Wi-Fi Band / Channel"],
                          [NSString stringWithFormat:@"%@ · Ch %d", band, _snap.wifiLink.channel]]];
        int rate = _snap.wifiLink.tx_deci_mbps;
        NSString *rssi = _snap.wifiLink.rssi_dbm < 0
            ? [NSString stringWithFormat:@"%d dBm", _snap.wifiLink.rssi_dbm] : @"--";
        NSString *tx = rate > 0 ? [NSString stringWithFormat:@"%.1f Mbps", rate / 10.0] : @"--";
        [rows addObject:@[[self L:@"信号 / 发送速率" en:@"RSSI / TX Rate"],
                          [NSString stringWithFormat:@"%@ · %@", rssi, tx]]];
    }
    [rows addObject:@[[self L:@"收 / 发 / 错包" en:@"Pkts Rx/Tx/Err"],
                      [NSString stringWithFormat:@"%llu / %llu / %llu",
                       (unsigned long long)_snap.totalRxPackets,
                       (unsigned long long)_snap.totalTxPackets,
                       (unsigned long long)_snap.totalNetErrors]]];
    return rows;
}

- (NSArray<NSArray<NSString *> *> *)pwrDetailRows {
    NSMutableArray<NSArray<NSString *> *> *rows = [NSMutableArray array];
    if (_snap.battery.voltage_mv > 0) {
        [rows addObject:@[[self L:@"电芯电压 / 电流" en:@"Cell V / I"],
                          [NSString stringWithFormat:@"%.2f V · %@",
                           _snap.battery.voltage_mv / 1000.0, _snap.hasBatteryCurrent
                            ? [NSString stringWithFormat:@"%d mA", _snap.battery.current_ma] : @"--"]]];
    }
    if (_snap.chargerEx.pump_vbus_mv > 0 || _snap.chargerEx.pump_ibus_ma > 0) {
        [rows addObject:@[[self L:@"电荷泵输入" en:@"Charge Pump"],
                          [NSString stringWithFormat:@"%.2f V · %.2f A",
                           _snap.chargerEx.pump_vbus_mv / 1000.0, _snap.chargerEx.pump_ibus_ma / 1000.0]]];
    }
    if (_snap.power.rated_watts > 0) {
        [rows addObject:@[[self L:@"适配器额定功率" en:@"Adapter Rated"],
                          [NSString stringWithFormat:@"%d W", _snap.power.rated_watts]]];
    }
    if (_snap.batteryHealthPct > 0) {
        [rows addObject:@[[self L:@"电池健康度" en:@"Battery Health"],
                          [NSString stringWithFormat:@"%d%%", _snap.batteryHealthPct]]];
    }
    if (_snap.batteryCycleCount >= 0) {
        [rows addObject:@[[self L:@"循环次数" en:@"Cycle Count"],
                          [NSString stringWithFormat:@"%d", _snap.batteryCycleCount]]];
    }
    if (_snap.hasChargeLimit) {
        [rows addObject:@[[self L:@"养护充电上限" en:@"Charge Limit"],
                          [NSString stringWithFormat:@"%d%%", _snap.chargeLimitPct]]];
    }
    return rows;
}

- (NSArray<NSArray<NSString *> *> *)hwDetailRows {
    NSMutableArray<NSArray<NSString *> *> *rows = [NSMutableArray array];
    [rows addObject:@[@"SoC", @"Snapdragon 8 Gen 3 (SM8650)"]];
    NSString *modelStr = (_snap.hwModel[0] != '\0')
        ? [NSString stringWithFormat:@"OPD2404 (%@)", [NSString stringWithUTF8String:_snap.hwModel] ?: @""]
        : @"OnePlus Pad Pro (OPD2404)";
    [rows addObject:@[[self L:@"设备型号" en:@"Model"], modelStr]];

    char tBuf[24] = {0};
    NSMutableArray *gpuParts = [NSMutableArray arrayWithObject:@"Adreno 750"];
    if (_snap.thermal.has_gpu) {
        [gpuParts addObject:[NSString stringWithUTF8String:opd2404_format_temp_deci_c(_snap.thermal.gpu_deci_c, tBuf, sizeof(tBuf))]];
    }
    if (_snap.hasGpuMaxLevel) {
        [gpuParts addObject:[NSString stringWithFormat:@"L%d", _snap.gpuMaxLevel]];
    }
    [rows addObject:@[@"GPU", [gpuParts componentsJoinedByString:@" · "]]];

    if (_snap.memory.valid) {
        char mBuf[24] = {0};
        [rows addObject:@[[self L:@"物理内存" en:@"Memory"],
                          [NSString stringWithUTF8String:opd2404_format_memory_gb(_snap.memory.total_bytes, mBuf, sizeof(mBuf))]]];
    }

    NSMutableArray *dispParts = [NSMutableArray array];
    if (_snap.screenWidthPx > 0 && _snap.screenHeightPx > 0) {
        [dispParts addObject:[NSString stringWithFormat:@"%d×%d", _snap.screenWidthPx, _snap.screenHeightPx]];
    }
    if (_snap.panelHz > 0) {
        [dispParts addObject:[NSString stringWithFormat:@"%d Hz", _snap.panelHz]];
    }
    if (_snap.brightnessPct >= 0) {
        [dispParts addObject:[NSString stringWithFormat:[self L:@"亮度 %d%%" en:@"Bri %d%%"], _snap.brightnessPct]];
    }
    if (_snap.hasNightShift && _snap.nightShiftKelvin > 0) {
        [dispParts addObject:[NSString stringWithFormat:@"%dK", _snap.nightShiftKelvin]];
    }
    [rows addObject:@[[self L:@"屏幕" en:@"Display"], [dispParts componentsJoinedByString:@" · "]]];

    if (_snap.wifiSummary[0] != '\0') {
        [rows addObject:@[@"Wi-Fi", [NSString stringWithUTF8String:_snap.wifiSummary]]];
    }
    if (_snap.btSummary[0] != '\0') {
        [rows addObject:@[[self L:@"蓝牙" en:@"Bluetooth"], [NSString stringWithUTF8String:_snap.btSummary]]];
    }
    if (_snap.pencil.present) {
        NSString *pStr = _snap.pencil.attached
            ? (_snap.pencil.soc_percent >= 0
               ? [NSString stringWithFormat:[self L:@"已磁吸 · %d%%" en:@"Attached · %d%%"], _snap.pencil.soc_percent]
               : [self L:@"已磁吸充电" en:@"Attached"])
            : [self L:@"未吸附" en:@"Detached"];
        [rows addObject:@[[self L:@"手写笔" en:@"Stylus"], pStr]];
    }
    if (_snap.diskTotalBytes > 0u) {
        double usedG = (double)_snap.diskUsedBytes / 1e9;
        double totG = (double)_snap.diskTotalBytes / 1e9;
        [rows addObject:@[[self L:@"存储空间" en:@"Storage"],
                          [NSString stringWithFormat:@"%.1f / %.0f GB", usedG, totG]]];
    }
    if (_snap.uptimeSec > 0u) {
        uint64_t hrs = _snap.uptimeSec / 3600u;
        uint64_t mins = (_snap.uptimeSec % 3600u) / 60u;
        NSString *up = (hrs >= 24u)
            ? [NSString stringWithFormat:[self L:@"%llu 天 %llu 小时" en:@"%llud %lluh"],
               (unsigned long long)(hrs / 24u), (unsigned long long)(hrs % 24u)]
            : [NSString stringWithFormat:[self L:@"%llu 小时 %llu 分钟" en:@"%lluh %llum"],
               (unsigned long long)hrs, (unsigned long long)mins];
        [rows addObject:@[[self L:@"运行时长" en:@"Uptime"], up]];
    }
    if (_snap.kernelRelease[0] != '\0') {
        [rows addObject:@[[self L:@"内核版本" en:@"Kernel"],
                          [NSString stringWithFormat:@"XNU %@", [NSString stringWithUTF8String:_snap.kernelRelease] ?: @""]]];
    }
    return rows;
}

- (void)computePowerPillStyle:(CaihongPillStyle *)outStyle text:(NSString **)outText width:(CGFloat *)outWidth {
    char wBuf[24] = {0};
    NSString *badgeText = @"";
    CaihongPillStyle badgeStyle = CaihongPillNeutral;
    if (_snap.battery.external_power) {
        const char *protoName = opd2404_charger_protocol_label(_snap.charger.protocol, _zh ? true : false);
        NSString *protoStr = [NSString stringWithUTF8String:protoName ?: ""] ?: @"";
        int showDw = (_snap.power.input_deci_w > 0) ? _snap.power.input_deci_w : _snap.power.battery_deci_w;
        if (showDw > 0) {
            opd2404_format_watts_compact(showDw, wBuf, sizeof(wBuf));
            NSString *wStr = [NSString stringWithUTF8String:wBuf] ?: @"-- W";
            badgeText = [NSString stringWithFormat:@"⚡ %@ · %@", protoStr, wStr];
        } else {
            badgeText = [NSString stringWithFormat:@"⚡ %@", protoStr];
        }
        if (_snap.power.supervooc_active) badgeStyle = CaihongPillSupervooc;
        else if (_snap.power.fast_charging) badgeStyle = CaihongPillFastCharge;
        else badgeStyle = CaihongPillAccentSubtle;
    } else if (_snap.power.load_deci_w > 0) {
        opd2404_format_watts_compact(_snap.power.load_deci_w, wBuf, sizeof(wBuf));
        NSString *wStr = [NSString stringWithUTF8String:wBuf] ?: @"-- W";
        badgeText = [NSString stringWithFormat:[self L:@"整机功耗 %@" en:@"Load %@"], wStr];
    } else {
        badgeText = [self L:@"待采样" en:@"Sampling"];
    }
    if (outStyle) *outStyle = badgeStyle;
    if (outText) *outText = badgeText;
    if (outWidth) *outWidth = [CaihongPillButton preferredWidthForText:badgeText minWidth:82.0 maxWidth:188.0];
}

- (void)applyPowerPill:(CaihongPillButton *)pill fullWidth:(CGFloat)fullW {
    if (!pill) return;
    CaihongPillStyle badgeStyle = CaihongPillNeutral;
    NSString *badgeText = @"";
    CGFloat pPillW = 82.0;
    [self computePowerPillStyle:&badgeStyle text:&badgeText width:&pPillW];
    [pill updatePillStyle:badgeStyle text:badgeText];
    NSRect nextFrame = NSMakeRect(fullW - 10.0 - pPillW, 7.5, pPillW, 19.0);
    if (fabs(pill.frame.size.width - pPillW) > 0.5 || fabs(pill.frame.origin.x - nextFrame.origin.x) > 0.5) {
        pill.frame = nextFrame;
        [pill setNeedsDisplay:YES];
        [pill.superview setNeedsDisplay:YES];
    }
}

- (BOOL)updateExpandedDetailLabelsInPlace {
    if (!_ctrl.expandDetails) return YES;
    NSArray<NSDictionary *> *groups = @[
        @{ @"g": @"cpu", @"rows": [self cpuDetailRows] },
        @{ @"g": @"mem", @"rows": [self memDetailRows] },
        @{ @"g": @"net", @"rows": [self netDetailRows] },
        @{ @"g": @"pwr", @"rows": [self pwrDetailRows] },
        @{ @"g": @"hw",  @"rows": [self hwDetailRows] },
    ];
    for (NSDictionary *entry in groups) {
        NSString *g = entry[@"g"];
        NSArray<NSArray<NSString *> *> *rows = entry[@"rows"];
        NSMutableArray<NSArray<NSString *> *> *visible = [NSMutableArray arrayWithCapacity:rows.count];
        for (NSArray<NSString *> *pair in rows) {
            if (pair.count >= 2 && pair[1].length > 0) [visible addObject:pair];
        }
        NSUInteger prevCount = [_detailRowCounts[g] unsignedIntegerValue];
        if (visible.count != prevCount) {
            return NO;
        }
        if (visible.count > 0) {
            CaihongDetailRowsView *dv = _detailViews[g];
            if (!dv) return NO;
            dv.rows = visible;
        }
    }
    return YES;
}

- (void)updateDynamicViewsInPlace {
    if (_cpuPctLbl) {
        CaihongSetLabelTextIfChanged(_cpuPctLbl, (_snap.cpuTotalPct >= 0) ? [NSString stringWithFormat:@"%d%%", _snap.cpuTotalPct] : @"--%");
    }
    if (_cpuSpark) {
        [_cpuSpark setPrimaryValues:_snap.cpuHistory count:_snap.cpuHistoryCount];
    }
    if (_cpuFreqLbl) {
        NSString *freqShort = @"SM8650";
        if (_snap.cpuFreq.valid && _snap.cpuFreq.max_mhz > 0) {
            if (_snap.cpuFreq.min_mhz > 0 && _snap.cpuFreq.min_mhz < _snap.cpuFreq.max_mhz) {
                freqShort = [NSString stringWithFormat:@"%.2f·%.2fG",
                             _snap.cpuFreq.min_mhz / 1000.0, _snap.cpuFreq.max_mhz / 1000.0];
            } else {
                freqShort = [NSString stringWithFormat:@"%.2f GHz", _snap.cpuFreq.max_mhz / 1000.0];
            }
        }
        CaihongSetLabelTextIfChanged(_cpuFreqLbl, freqShort);
    }
    char tBuf[24] = {0};
    if (_cpuTempLbl) {
        CaihongSetLabelTextIfChanged(_cpuTempLbl, _snap.thermal.has_cpu
            ? [NSString stringWithUTF8String:opd2404_format_temp_deci_c(_snap.thermal.cpu_deci_c, tBuf, sizeof(tBuf))]
            : @"--°C");
        CaihongSetLabelColorIfChanged(_cpuTempLbl, _snap.thermal.has_cpu
            ? CaihongColorForTempLevel(_snap.cpuTempLevel)
            : [NSColor secondaryLabelColor]);
    }

    NSColor *memColor = _snap.memory.valid ? CaihongColorForMemPressure(_snap.memory.pressure_level) : [NSColor secondaryLabelColor];
    if (_memPctLbl) {
        CaihongSetLabelTextIfChanged(_memPctLbl, _snap.memory.valid ? [NSString stringWithFormat:@"%d%%", _snap.memory.used_percent] : @"--%");
        CaihongSetLabelColorIfChanged(_memPctLbl, memColor);
    }
    if (_memBar) {
        double primaryFrac = 0.0, secondaryFrac = 0.0;
        opd2404_memory_bar_fractions(_snap.memory, &primaryFrac, &secondaryFrac);
        NSColor *secColor = [memColor colorWithAlphaComponent:0.38];
        if (fabs(_memBar.primaryFraction - primaryFrac) > 0.002 ||
            fabs(_memBar.secondaryFraction - secondaryFrac) > 0.002 ||
            ![_memBar.primaryColor isEqual:memColor]) {
            _memBar.primaryColor = memColor;
            _memBar.secondaryColor = secColor;
            _memBar.primaryFraction = primaryFrac;
            _memBar.secondaryFraction = secondaryFrac;
            [_memBar setNeedsDisplay:YES];
        }
    }
    if (_memFootLbl) {
        char usedGb[24] = {0}, totGb[24] = {0};
        CaihongSetLabelTextIfChanged(_memFootLbl, _snap.memory.valid
            ? [NSString stringWithFormat:@"%@ / %@",
               [NSString stringWithUTF8String:opd2404_format_memory_gb(opd2404_memory_display_used_bytes(_snap.memory), usedGb, sizeof(usedGb))] ?: @"--",
               [NSString stringWithUTF8String:opd2404_format_memory_gb(_snap.memory.total_bytes, totGb, sizeof(totGb))] ?: @"--"]
            : @"-- / -- GB");
    }
    if (_memPressLbl) {
        NSString *pressStr = _snap.memory.valid ? [self L:@"正常" en:@"Normal"] : @"--";
        if (_snap.memory.pressure_level == PAD_MEM_PRESSURE_WARN) pressStr = [self L:@"偏高" en:@"Warn"];
        else if (_snap.memory.pressure_level == PAD_MEM_PRESSURE_CRITICAL) pressStr = [self L:@"吃紧" en:@"High"];
        CaihongSetLabelTextIfChanged(_memPressLbl, [@"● " stringByAppendingString:pressStr]);
        CaihongSetLabelColorIfChanged(_memPressLbl, memColor);
    }

    if (_netTitleLbl) {
        NSString *netTitleStr = [self L:@"网络 · 离线" en:@"Network · Offline"];
        if (_snap.netKind == CaihongNetLinkWifi) netTitleStr = [self L:@"Wi-Fi 实时速率" en:@"Wi-Fi Network"];
        else if (_snap.netKind == CaihongNetLinkUsb) netTitleStr = [self L:@"USB 网络速率" en:@"USB Network"];
        else if (_snap.netKind == CaihongNetLinkEthernet) netTitleStr = [self L:@"有线网络速率" en:@"Ethernet"];
        CaihongSetLabelTextIfChanged(_netTitleLbl, netTitleStr);
    }
    if (_netSessLbl) {
        char sRx[24] = {0}, sTx[24] = {0};
        CaihongSetLabelTextIfChanged(_netSessLbl, [NSString stringWithFormat:@"↓ %@  ↑ %@",
                                   [NSString stringWithUTF8String:opd2404_format_bytes_short(_snap.sessionRxBytes, sRx, sizeof(sRx))] ?: @"0 B",
                                   [NSString stringWithUTF8String:opd2404_format_bytes_short(_snap.sessionTxBytes, sTx, sizeof(sTx))] ?: @"0 B"]);
    }
    if (_netRxLbl || _netTxLbl) {
        char rxBuf[24] = {0}, txBuf[24] = {0};
        opd2404_format_net_rate(_snap.rxBytesPerSec, rxBuf, sizeof(rxBuf));
        opd2404_format_net_rate(_snap.txBytesPerSec, txBuf, sizeof(txBuf));
        if (_netRxLbl) CaihongSetLabelTextIfChanged(_netRxLbl, [NSString stringWithFormat:@"↓ %@", [NSString stringWithUTF8String:rxBuf] ?: @"0 KB/s"]);
        if (_netTxLbl) CaihongSetLabelTextIfChanged(_netTxLbl, [NSString stringWithFormat:@"↑ %@", [NSString stringWithUTF8String:txBuf] ?: @"0 KB/s"]);
    }
    if (_netSpark) {
        [_netSpark setPrimaryValues:_snap.rxHistory count:_snap.rxHistoryCount];
        [_netSpark setSecondaryValues:_snap.txHistory count:_snap.txHistoryCount];
    }

    if (_pwrTitleLbl) {
        NSString *batTitleStr = [self L:@"电源与功耗" en:@"Power & Battery"];
        if (_snap.battery.percent >= 0) {
            if (_snap.power.bypass_active) {
                batTitleStr = [NSString stringWithFormat:[self L:@"旁路直供 · %d%%" en:@"Bypass Power · %d%%"], _snap.battery.percent];
            } else if (_snap.battery.fully_charged && _snap.battery.external_power) {
                batTitleStr = [NSString stringWithFormat:[self L:@"已充满 · %d%%" en:@"Fully Charged · %d%%"], _snap.battery.percent];
            } else if (_snap.battery.is_charging) {
                batTitleStr = [NSString stringWithFormat:
                    (_snap.power.supervooc_active ? [self L:@"闪充中 · %d%%" en:@"Flash Charging · %d%%"]
                                                  : (_snap.power.fast_charging
                                                     ? [self L:@"快充中 · %d%%" en:@"Fast Charging · %d%%"]
                                                     : [self L:@"充电中 · %d%%" en:@"Charging · %d%%"])),
                    _snap.battery.percent];
            } else {
                batTitleStr = [NSString stringWithFormat:[self L:@"电池供电 · %d%%" en:@"Battery · %d%%"], _snap.battery.percent];
            }
        }
        CaihongSetLabelTextIfChanged(_pwrTitleLbl, batTitleStr);
    }
    if (_pwrPill) {
        const CGFloat fullW = kCaihongPopoverWidth - kCaihongOuterPad * 2.0;
        [self applyPowerPill:_pwrPill fullWidth:fullW];
    }
    if (_batBar) {
        double nextBatFrac = (_snap.battery.percent >= 0) ? ((double)_snap.battery.percent / 100.0) : 0.0;
        NSColor *nextBatColor = [NSColor systemBlueColor];
        if (_snap.power.supervooc_active) nextBatColor = [NSColor systemTealColor];
        else if (_snap.battery.is_charging) nextBatColor = [NSColor systemGreenColor];
        else if (_snap.battery.percent >= 0 && _snap.battery.percent <= 20) nextBatColor = [NSColor systemRedColor];
        if (fabs(_batBar.primaryFraction - nextBatFrac) > 0.002 || ![_batBar.primaryColor isEqual:nextBatColor]) {
            _batBar.primaryFraction = nextBatFrac;
            _batBar.primaryColor = nextBatColor;
            [_batBar setNeedsDisplay:YES];
        }
    }
    if (_pwrFootLLbl) {
        NSMutableArray<NSString *> *pwrSubParts = [NSMutableArray array];
        if (_snap.battery.external_power) {
            if (_snap.chargerEx.pump_vbus_mv > 0 && _snap.chargerEx.pump_ibus_ma > 0) {
                [pwrSubParts addObject:[NSString stringWithFormat:@"%.1fV %.2fA",
                                        _snap.chargerEx.pump_vbus_mv / 1000.0,
                                        _snap.chargerEx.pump_ibus_ma / 1000.0]];
            } else if (_snap.charger.usb_voltage_mv > 0 && _snap.charger.usb_current_ma > 0) {
                [pwrSubParts addObject:[NSString stringWithFormat:@"%.1fV %.2fA",
                                        _snap.charger.usb_voltage_mv / 1000.0,
                                        _snap.charger.usb_current_ma / 1000.0]];
            }
            if (_snap.power.rated_watts > 0) {
                [pwrSubParts addObject:[NSString stringWithFormat:[self L:@"额定 %dW" en:@"Rated %dW"], _snap.power.rated_watts]];
            }
            if (_snap.chargePolicy.valid && _snap.chargePolicy.holding && _snap.chargePolicy.limit_pct > 0) {
                [pwrSubParts addObject:[NSString stringWithFormat:[self L:@"已达 %d%% 养护上限" en:@"%d%% Cap Hold"],
                                        _snap.chargePolicy.limit_pct]];
            }
        } else if (_snap.chargePolicy.valid &&
                   (_snap.chargePolicy.last_proto[0] != '\0' || _snap.chargePolicy.last_peak_deci_w > 0)) {
            NSString *lp = _snap.chargePolicy.last_proto[0] != '\0'
                ? [NSString stringWithUTF8String:_snap.chargePolicy.last_proto] : @"";
            if (_snap.chargePolicy.last_peak_deci_w > 0) {
                [pwrSubParts addObject:[NSString stringWithFormat:[self L:@"上次 %@ %.1fW" en:@"Last %@ %.1fW"],
                                        lp, _snap.chargePolicy.last_peak_deci_w / 10.0]];
            } else if (lp.length > 0) {
                [pwrSubParts addObject:[NSString stringWithFormat:[self L:@"上次 %@" en:@"Last %@"], lp]];
            }
        }
        if (_snap.pencil.attached) {
            [pwrSubParts addObject:(_snap.pencil.soc_percent >= 0)
                ? [NSString stringWithFormat:[self L:@"✎ 手写笔 %d%%" en:@"✎ Stylus %d%%"], _snap.pencil.soc_percent]
                : [self L:@"✎ 手写笔磁吸充电" en:@"✎ Stylus Charging"]];
        }
        NSString *footL = pwrSubParts.count > 0
            ? [pwrSubParts componentsJoinedByString:@" · "]
            : (_snap.batteryHealthPct > 0
               ? [NSString stringWithFormat:[self L:@"电池健康 %d%%" en:@"Health %d%%"], _snap.batteryHealthPct]
               : [self L:@"实时电源监控" en:@"Live Power Telemetry"]);
        CaihongSetLabelTextIfChanged(_pwrFootLLbl, footL);
    }
    if (_pwrFootRLbl) {
        NSString *batT = [NSString stringWithUTF8String:opd2404_format_temp_deci_c(_snap.battery.temp_deci_c, tBuf, sizeof(tBuf))] ?: @"--";
        NSString *footR = (_snap.battery.temp_deci_c > -400 && _snap.battery.temp_deci_c < 1200)
            ? [NSString stringWithFormat:[self L:@"● 电池 %@" en:@"● Bat %@"], batT]
            : [self L:@"● 温控正常" en:@"● Thermal OK"];
        CaihongSetLabelTextIfChanged(_pwrFootRLbl, footR);
        CaihongSetLabelColorIfChanged(_pwrFootRLbl, CaihongColorForTempLevel(_snap.battTempLevel));
    }
    if (_otaBar) {
        double nextOtaFrac = (_ctrl.otaRunState == 2) ? 1.0 : fmax(0.04, fmin(1.0, (double)_ctrl.otaPercent / 100.0));
        if (fabs(_otaBar.primaryFraction - nextOtaFrac) > 0.002) {
            _otaBar.primaryFraction = nextOtaFrac;
            [_otaBar setNeedsDisplay:YES];
        }
    }
    if (_otaStageLbl) {
        NSString *stageTxt = (_otaStage.length > 0)
            ? _otaStage
            : (_ctrl.isRollback
               ? [NSString stringWithFormat:[self L:@"正在回退至上一引导版本 (%d%%)…" en:@"Rolling back (%d%%)…"], _ctrl.otaPercent]
               : [NSString stringWithFormat:[self L:@"正在更新 (%d%%)…" en:@"Updating (%d%%)…"], _ctrl.otaPercent]);
        CaihongSetLabelTextIfChanged(_otaStageLbl, stageTxt);
    }

    /* 快捷控制磁贴、分段条与复选框就地同步，避免每次点击全树重建 */
    [_tileAutoRotate updateTileActive:_ctrl.autoRotateUnlocked enabled:YES];
    [_tileKeepAwake updateTileActive:_ctrl.keepAwake enabled:YES];
    [_tileTorch updateTileActive:(_snap.torchPct > 0) enabled:_snap.hasTorch];
    [_tileNightShift updateTileActive:(_snap.hasNightShift && _snap.nightShiftKelvin > 0) enabled:_snap.hasNightShift];
    [_tileChargeLimit updateTileActive:(_snap.hasChargeLimit && _snap.chargeLimitPct < 100) enabled:_snap.hasChargeLimit];
    [_tileOsk updateTileActive:_ctrl.oskVisible enabled:YES];
    [_tileReverseMouse updateTileActive:_ctrl.reverseMouse enabled:YES];
    [_tileReverseTrackpad updateTileActive:_ctrl.reverseTrackpad enabled:YES];

    if (_segRotate) {
        NSInteger rotSel = 0;
        if (_ctrl.rotateLocked) {
            if (_ctrl.rotateDegrees == 0) rotSel = 1;
            else if (_ctrl.rotateDegrees == 90) rotSel = 2;
            else if (_ctrl.rotateDegrees == 180) rotSel = 3;
            else if (_ctrl.rotateDegrees == 270) rotSel = 4;
            else rotSel = 1;
        }
        if (_segRotate.selectedSegment != rotSel) _segRotate.selectedSegment = rotSel;
    }
    if (_segOskMode) {
        NSInteger sel = _ctrl.oskFloating ? 1 : 0;
        if (_segOskMode.selectedSegment != sel) _segOskMode.selectedSegment = sel;
    }
    if (_segTouchMode) {
        NSInteger sel = opd2404_touch_mode_bucket(_ctrl.touchMode);
        if (_segTouchMode.selectedSegment != sel) _segTouchMode.selectedSegment = sel;
    }
    if (_segPogoPalm) {
        int palmMs = opd2404_pogo_palm_bucket_ms(_ctrl.pogoPalmMs);
        NSInteger sel = (palmMs == 0) ? 0 : (palmMs == 300 ? 1 : 2);
        if (_segPogoPalm.selectedSegment != sel) _segPogoPalm.selectedSegment = sel;
    }
    if (_segPanelHz) {
        NSInteger sel = -1;
        if (_snap.panelAutoMode > 0) sel = 0;
        else if (_snap.panelAutoMode == 0) {
            sel = _snap.panelHz == 30 ? 1 : (_snap.panelHz == 60 ? 2 :
                  (_snap.panelHz == 120 ? 3 : (_snap.panelHz == 144 ? 4 : -1)));
        }
        if (_segPanelHz.selectedSegment != sel) _segPanelHz.selectedSegment = sel;
    }
    if (_segPanelMin) {
        NSInteger sel = (_snap.panelAutoMinHz == 30 ? 0 : (_snap.panelAutoMinHz == 60 ? 1 : 2));
        if (_segPanelMin.selectedSegment != sel) _segPanelMin.selectedSegment = sel;
    }
    if (_segTorch) {
        int b = opd2404_torch_bucket_percent(_snap.torchPct);
        NSInteger sel = (b == 0) ? 0 : (b == 25 ? 1 : (b == 50 ? 2 : (b == 75 ? 3 : 4)));
        if (_segTorch.selectedSegment != sel) _segTorch.selectedSegment = sel;
    }
    if (_segNightShift) {
        int k = opd2404_night_shift_bucket_kelvin(_snap.nightShiftKelvin);
        NSInteger sel = (k == 0) ? 0 : (k == 4800 ? 1 : (k == 3800 ? 2 : 3));
        if (_segNightShift.selectedSegment != sel) _segNightShift.selectedSegment = sel;
    }
    if (_segChargeLimit) {
        int lim = opd2404_charge_limit_bucket_pct(_snap.chargeLimitPct);
        NSInteger sel = (lim == 80) ? 0 : (lim == 90 ? 1 : 2);
        if (_segChargeLimit.selectedSegment != sel) _segChargeLimit.selectedSegment = sel;
    }
    if (_segPerfProfile) {
        NSInteger sel = opd2404_perf_profile_bucket(_ctrl.perfProfile);
        if (_segPerfProfile.selectedSegment != sel) _segPerfProfile.selectedSegment = sel;
    }
    if (_segAutoSleep) {
        int sleepSec = opd2404_auto_sleep_bucket_sec(_ctrl.autoSleepDelaySec);
        NSInteger sel = (sleepSec == 0) ? 0 : (sleepSec == 10 ? 1 : (sleepSec == 30 ? 2 : 3));
        if (_segAutoSleep.selectedSegment != sel) _segAutoSleep.selectedSegment = sel;
    }
    if (_chkTouchWake) {
        NSControlStateValue st = _ctrl.touchWakeEnabled ? NSControlStateValueOn : NSControlStateValueOff;
        if (_chkTouchWake.state != st) _chkTouchWake.state = st;
    }
    if (_chkAutoFitWindows) {
        NSControlStateValue st = _ctrl.autoFitRotatedWindows ? NSControlStateValueOn : NSControlStateValueOff;
        if (_chkAutoFitWindows.state != st) _chkAutoFitWindows.state = st;
    }
    if (_chkMacKeys) {
        NSControlStateValue st = (_snap.hasPogoMacKeys && _snap.pogoMacKeys != 0)
            ? NSControlStateValueOn : NSControlStateValueOff;
        if (_chkMacKeys.state != st) _chkMacKeys.state = st;
        if (_chkMacKeys.enabled != (_snap.hasPogoMacKeys ? YES : NO)) _chkMacKeys.enabled = _snap.hasPogoMacKeys ? YES : NO;
    }
    if (_chkOskFocus) {
        NSControlStateValue st = _ctrl.oskFocusMode ? NSControlStateValueOn : NSControlStateValueOff;
        if (_chkOskFocus.state != st) _chkOskFocus.state = st;
    }
    if (_chkAutoUpd) {
        NSControlStateValue st = _ctrl.disableAutoUpdateCheck ? NSControlStateValueOff : NSControlStateValueOn;
        if (_chkAutoUpd.state != st) _chkAutoUpd.state = st;
    }
    if (_chkBeta) {
        NSControlStateValue st = _ctrl.allowPrerelease ? NSControlStateValueOn : NSControlStateValueOff;
        if (_chkBeta.state != st) _chkBeta.state = st;
    }
}

- (void)refreshLayoutWhenIdle {
    if (_layoutPending) return;
    if (self.transitioning || _liveScrolling || (_contentView.window.isVisible && CaihongInteractionInProgress())) {
        _layoutPending = YES;
        uint64_t gen = _scrollEndGen;
        __weak typeof(self) weakSelf = self;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 120 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
            __strong typeof(weakSelf) owner = weakSelf;
            if (!owner || owner->_scrollEndGen != gen || owner->_liveScrolling) return;
            owner->_layoutPending = NO;
            if (owner->_contentView.window.isVisible) [owner refreshLayoutWhenIdle];
        });
        return;
    }
    NSString *layoutKey = [self currentLayoutKey];
    if (!_customizeMode &&
        _contentView.subviews.count > 0 &&
        [_lastLayoutKey isEqualToString:layoutKey]) {
        if ([self updateExpandedDetailLabelsInPlace]) {
            [self updateDynamicViewsInPlace];
            return;
        }
    }
    [self rebuildLayout];
}

/* 使用单图层 CaihongDetailRowsView 合并绘制卡片折叠详情，避免生成 60+ 独立 NSTextField */
- (CGFloat)addDetailRows:(NSArray<NSArray<NSString *> *> *)rows groupKey:(NSString *)groupKey toCard:(NSView *)card startY:(CGFloat)y width:(CGFloat)w {
    NSMutableArray<NSArray<NSString *> *> *visible = [NSMutableArray arrayWithCapacity:rows.count];
    for (NSArray<NSString *> *pair in rows) {
        if (pair.count >= 2 && pair[1].length > 0) [visible addObject:pair];
    }
    if (groupKey.length > 0) {
        _detailRowCounts[groupKey] = @(visible.count);
    }
    if (visible.count == 0) return y;
    CGFloat h = 9.0 + (CGFloat)visible.count * 17.0 + 4.0;
    CaihongDetailRowsView *dv = [[CaihongDetailRowsView alloc] initWithFrame:NSMakeRect(0.0, y, w, h)];
    dv.rows = visible;
    [card addSubview:dv];
    if (groupKey.length > 0) {
        _detailViews[groupKey] = dv;
    }
    return y + h;
}

- (void)rebuildLayout {
    NSPoint savedOrigin = _scrollView ? _scrollView.contentView.bounds.origin : NSZeroPoint;
    [self clearDynamicViewRefs];
    NSArray<NSView *> *oldSubs = [_contentView.subviews copy];
    for (NSView *v in oldSubs) [v removeFromSuperview];
    _lastLayoutKey = [self currentLayoutKey];

    const CGFloat fullW = kCaihongPopoverWidth - kCaihongOuterPad * 2.0; /* 336 pt */
    const CGFloat halfW = (fullW - kCaihongCardGap) * 0.5;               /* 164 pt */
    CGFloat y = kCaihongOuterPad;

    /* --------------------------------------------------------------------
     * 1. 固定顶栏标题区（一加平板 Pro / 版本胶囊 / 刷新 / 自定义 / 更多 ⋯）
     * -------------------------------------------------------------------- */
    NSView *header = [[CaihongFlippedView alloc] initWithFrame:NSMakeRect(kCaihongOuterPad, y, fullW, 38.0)];
    header.wantsLayer = YES;
    header.canDrawSubviewsIntoLayer = YES;
    header.layerContentsRedrawPolicy = NSViewLayerContentsRedrawOnSetNeedsDisplay;
    CaihongSquircleIconView *badge = [[CaihongSquircleIconView alloc] initWithFrame:NSMakeRect(0.0, 2.0, 34.0, 34.0)];
    badge.symbolName = @"ipad.landscape";
    [header addSubview:badge];

    NSString *titleStr = [self L:@"一加平板 Pro" en:@"OnePlus Pad Pro"];
    NSTextField *titleLbl = CaihongMakeLabel(titleStr, [NSFont systemFontOfSize:13.5 weight:NSFontWeightSemibold],
                                             [NSColor labelColor], NSTextAlignmentLeft);
    [titleLbl sizeToFit];
    titleLbl.frame = NSMakeRect(42.0, 2.0, fmin(titleLbl.frame.size.width + 2.0, 120.0), 17.0);
    [header addSubview:titleLbl];

    BOOL hasUpdate = (_ctrl.updateState == PAD_UPDATE_STATE_AVAILABLE && _checkedTag.length > 0);
    CaihongPillButton *verPill = [[CaihongPillButton alloc] initWithFrame:NSZeroRect];
    verPill.bordered = NO;
    verPill.pillStyle = hasUpdate ? CaihongPillAccentSolid : CaihongPillNeutral;
    verPill.pillText = hasUpdate
        ? [NSString stringWithFormat:@"↑ %@", _checkedTag]
        : [NSString stringWithFormat:@"v%@", _currentVersion.length > 0 ? _currentVersion : @"0.6.65"];
    verPill.target = self;
    verPill.action = hasUpdate ? @selector(onOnlineUpgrade:) : @selector(onCheckUpdates:);
    CGFloat pillW = fmax(52.0, verPill.pillText.length * 6.5 + 14.0);
    verPill.frame = NSMakeRect(NSMaxX(titleLbl.frame) + 6.0, 2.5, fmin(pillW, 92.0), 16.0);
    [header addSubview:verPill];
    _verPill = verPill;

    NSOperatingSystemVersion osv = [NSProcessInfo processInfo].operatingSystemVersion;
    NSString *subStr = [NSString stringWithFormat:@"macOS %ld.%ld · SM8650",
                        (long)osv.majorVersion, (long)osv.minorVersion];
    NSTextField *subLbl = CaihongMakeLabel(subStr, [NSFont systemFontOfSize:10.5 weight:NSFontWeightRegular],
                                           [NSColor secondaryLabelColor], NSTextAlignmentLeft);
    subLbl.frame = NSMakeRect(42.0, 20.0, 224.0, 15.0);
    [header addSubview:subLbl];

    CaihongCircleIconButton *custBtn = [[CaihongCircleIconButton alloc] initWithFrame:NSMakeRect(fullW - 28.0, 5.0, 28.0, 28.0)];
    custBtn.bordered = NO;
    custBtn.symbolName = @"slider.horizontal.3";
    custBtn.activeTint = _customizeMode;
    custBtn.showBadgeDot = hasUpdate && !_customizeMode;
    custBtn.toolTip = [self L:@"自定义状态栏显示" en:@"Customize Menu Bar"];
    custBtn.target = self;
    custBtn.action = @selector(onToggleCustomize:);
    [header addSubview:custBtn];

    CaihongCircleIconButton *refBtn = [[CaihongCircleIconButton alloc] initWithFrame:NSMakeRect(fullW - 60.0, 5.0, 28.0, 28.0)];
    refBtn.bordered = NO;
    refBtn.symbolName = @"arrow.clockwise";
    refBtn.toolTip = [self L:@"立即刷新硬件遥测" en:@"Refresh Telemetry Now"];
    refBtn.target = self;
    refBtn.action = @selector(onRefreshNow:);
    [header addSubview:refBtn];

    [_contentView addSubview:header];
    y += 44.0;

    if (_customizeMode) {
        _customizeRendered = YES;
        y = [self buildCustomizeSectionAtY:y width:fullW];
        _lastContentHeight = y + kCaihongOuterPad;
        _contentView.frame = NSMakeRect(0.0, 0.0, kCaihongPopoverWidth, _lastContentHeight);
        return;
    }

    if (_snap.crashlogHasPanic) {
        CaihongBentoCardView *crashCard = [[CaihongBentoCardView alloc] initWithFrame:NSMakeRect(kCaihongOuterPad, y, fullW, 56.0)];
        crashCard.customFillColor = [[NSColor systemOrangeColor] colorWithAlphaComponent:0.16];
        NSTextField *crashTitle = CaihongMakeLabel(
            [self L:@"检测到上次异常重启崩溃记录" en:@"Previous Unexpected Restart Detected"],
            [NSFont systemFontOfSize:11.0 weight:NSFontWeightSemibold],
            [NSColor systemOrangeColor], NSTextAlignmentLeft);
        crashTitle.frame = NSMakeRect(10.0, 8.0, fullW - 110.0, 15.0);
        [crashCard addSubview:crashTitle];

        NSString *sumStr = (_snap.crashlogSummary[0] != '\0')
            ? [NSString stringWithUTF8String:_snap.crashlogSummary]
            : [self L:@"可导出诊断报告查看详情" en:@"Export diagnostics for details"];
        NSTextField *crashSub = CaihongMakeLabel(
            sumStr,
            [NSFont systemFontOfSize:10.0 weight:NSFontWeightRegular],
            [NSColor secondaryLabelColor], NSTextAlignmentLeft);
        crashSub.frame = NSMakeRect(10.0, 26.0, fullW - 110.0, 16.0);
        [crashCard addSubview:crashSub];

        CaihongActionButton *crashExportBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(fullW - 92.0, 14.0, 82.0, 26.0)];
        crashExportBtn.bordered = NO;
        crashExportBtn.buttonText = [self L:@"导出诊断" en:@"Diagnostics"];
        crashExportBtn.target = self;
        crashExportBtn.action = @selector(onExportDiagnostics:);
        [crashCard addSubview:crashExportBtn];

        [_contentView addSubview:crashCard];
        y += 56.0 + kCaihongCardGap;
    }

    /* --------------------------------------------------------------------
     * 2. 第一排双列 Bento 指标卡片：处理器与温控 + 内存压力
     * -------------------------------------------------------------------- */
    CaihongBentoCardView *cpuCard = [[CaihongBentoCardView alloc] initWithFrame:NSMakeRect(kCaihongOuterPad, y, halfW, 92.0)];
    cpuCard.cardTitle = [self L:@"处理器与温控" en:@"CPU & Thermal"];
    cpuCard.cardTitleMaxWidth = 92.0;

    NSString *cpuPctStr = (_snap.cpuTotalPct >= 0) ? [NSString stringWithFormat:@"%d%%", _snap.cpuTotalPct] : @"--%";
    NSTextField *cpuBig = CaihongMakeLabel(cpuPctStr,
                                           [NSFont monospacedDigitSystemFontOfSize:17.0 weight:NSFontWeightBold],
                                           [NSColor labelColor], NSTextAlignmentRight);
    cpuBig.frame = NSMakeRect(halfW - 64.0, 5.0, 54.0, 20.0);
    [cpuCard addSubview:cpuBig];
    _cpuPctLbl = cpuBig;

    CaihongSparklineView *cpuSpark = [[CaihongSparklineView alloc] initWithFrame:NSMakeRect(10.0, 30.0, halfW - 20.0, 34.0)];
    cpuSpark.primaryColor = [NSColor systemBlueColor];
    cpuSpark.maxFloor = 100.0;
    [cpuSpark setPrimaryValues:_snap.cpuHistory count:_snap.cpuHistoryCount];
    [cpuCard addSubview:cpuSpark];
    _cpuSpark = cpuSpark;

    NSString *freqShort = @"SM8650";
    if (_snap.cpuFreq.valid && _snap.cpuFreq.max_mhz > 0) {
        if (_snap.cpuFreq.min_mhz > 0 && _snap.cpuFreq.min_mhz < _snap.cpuFreq.max_mhz) {
            freqShort = [NSString stringWithFormat:@"%.2f·%.2fG",
                         _snap.cpuFreq.min_mhz / 1000.0, _snap.cpuFreq.max_mhz / 1000.0];
        } else {
            freqShort = [NSString stringWithFormat:@"%.2f GHz", _snap.cpuFreq.max_mhz / 1000.0];
        }
    }
    NSTextField *cpuFootL = CaihongMakeLabel(freqShort,
                                             [NSFont monospacedDigitSystemFontOfSize:10.0 weight:NSFontWeightRegular],
                                             [NSColor secondaryLabelColor], NSTextAlignmentLeft);
    cpuFootL.frame = NSMakeRect(10.0, 70.0, 92.0, 14.0);
    [cpuCard addSubview:cpuFootL];
    _cpuFreqLbl = cpuFootL;

    char tBuf[24] = {0};
    NSString *cpuTempStr = _snap.thermal.has_cpu
        ? [NSString stringWithUTF8String:opd2404_format_temp_deci_c(_snap.thermal.cpu_deci_c, tBuf, sizeof(tBuf))]
        : @"--°C";
    NSColor *cpuTempColor = _snap.thermal.has_cpu
        ? CaihongColorForTempLevel(_snap.cpuTempLevel)
        : [NSColor secondaryLabelColor];
    NSTextField *cpuFootR = CaihongMakeLabel(cpuTempStr,
                                             [NSFont monospacedDigitSystemFontOfSize:10.5 weight:NSFontWeightSemibold],
                                             cpuTempColor, NSTextAlignmentRight);
    cpuFootR.frame = NSMakeRect(halfW - 60.0, 70.0, 50.0, 14.0);
    [cpuCard addSubview:cpuFootR];
    _cpuTempLbl = cpuFootR;

    CGFloat cpuH = 90.0;
    if (_ctrl.expandDetails) {
        cpuH = [self addDetailRows:[self cpuDetailRows] groupKey:@"cpu" toCard:cpuCard startY:88.0 width:halfW];
    }

    /* 内存压力卡片 */
    CaihongBentoCardView *memCard = [[CaihongBentoCardView alloc] initWithFrame:NSMakeRect(kCaihongOuterPad + halfW + kCaihongCardGap, y, halfW, 92.0)];
    memCard.cardTitle = [self L:@"内存压力" en:@"Memory"];
    memCard.cardTitleMaxWidth = 82.0;

    NSColor *memColor = _snap.memory.valid ? CaihongColorForMemPressure(_snap.memory.pressure_level) : [NSColor secondaryLabelColor];
    NSString *memPctStr = _snap.memory.valid ? [NSString stringWithFormat:@"%d%%", _snap.memory.used_percent] : @"--%";
    NSTextField *memBig = CaihongMakeLabel(memPctStr,
                                           [NSFont monospacedDigitSystemFontOfSize:17.0 weight:NSFontWeightBold],
                                           memColor, NSTextAlignmentRight);
    memBig.frame = NSMakeRect(halfW - 64.0, 5.0, 54.0, 20.0);
    [memCard addSubview:memBig];
    _memPctLbl = memBig;

    CaihongCapsuleBarView *memBar = [[CaihongCapsuleBarView alloc] initWithFrame:NSMakeRect(10.0, 40.0, halfW - 20.0, 10.0)];
    memBar.primaryColor = memColor;
    memBar.secondaryColor = [memColor colorWithAlphaComponent:0.38];
    double memPrimaryFrac = 0.0, memSecondaryFrac = 0.0;
    opd2404_memory_bar_fractions(_snap.memory, &memPrimaryFrac, &memSecondaryFrac);
    memBar.primaryFraction = memPrimaryFrac;
    memBar.secondaryFraction = memSecondaryFrac;
    [memCard addSubview:memBar];
    _memBar = memBar;

    char usedGb[24] = {0}, totGb[24] = {0};
    NSString *memFootLStr = _snap.memory.valid
        ? [NSString stringWithFormat:@"%@ / %@",
           [NSString stringWithUTF8String:opd2404_format_memory_gb(opd2404_memory_display_used_bytes(_snap.memory), usedGb, sizeof(usedGb))] ?: @"--",
           [NSString stringWithUTF8String:opd2404_format_memory_gb(_snap.memory.total_bytes, totGb, sizeof(totGb))] ?: @"--"]
        : @"-- / -- GB";
    NSTextField *memFootL = CaihongMakeLabel(memFootLStr,
                                             [NSFont monospacedDigitSystemFontOfSize:10.0 weight:NSFontWeightRegular],
                                             [NSColor secondaryLabelColor], NSTextAlignmentLeft);
    memFootL.frame = NSMakeRect(10.0, 70.0, 102.0, 14.0);
    [memCard addSubview:memFootL];
    _memFootLbl = memFootL;

    NSString *pressStr = _snap.memory.valid ? [self L:@"正常" en:@"Normal"] : @"--";
    if (_snap.memory.pressure_level == PAD_MEM_PRESSURE_WARN) pressStr = [self L:@"偏高" en:@"Warn"];
    else if (_snap.memory.pressure_level == PAD_MEM_PRESSURE_CRITICAL) pressStr = [self L:@"吃紧" en:@"High"];
    NSTextField *memFootR = CaihongMakeLabel([@"● " stringByAppendingString:pressStr],
                                             [NSFont systemFontOfSize:10.0 weight:NSFontWeightSemibold],
                                             memColor, NSTextAlignmentRight);
    memFootR.frame = NSMakeRect(halfW - 58.0, 70.0, 48.0, 14.0);
    [memCard addSubview:memFootR];
    _memPressLbl = memFootR;

    CGFloat memH = 90.0;
    if (_ctrl.expandDetails && _snap.memory.valid) {
        memH = [self addDetailRows:[self memDetailRows] groupKey:@"mem" toCard:memCard startY:88.0 width:halfW];
    }

    CGFloat row1H = fmax(cpuH, memH);
    cpuCard.frame = NSMakeRect(kCaihongOuterPad, y, halfW, row1H);
    memCard.frame = NSMakeRect(kCaihongOuterPad + halfW + kCaihongCardGap, y, halfW, row1H);
    [_contentView addSubview:cpuCard];
    [_contentView addSubview:memCard];
    y += row1H + kCaihongCardGap;

    /* --------------------------------------------------------------------
     * 3. 第二排实时网络速率卡片（getifaddrs 差分 + 双曲线波形）
     * -------------------------------------------------------------------- */
    CaihongBentoCardView *netCard = [[CaihongBentoCardView alloc] initWithFrame:NSMakeRect(kCaihongOuterPad, y, fullW, 76.0)];
    NSString *netTitleStr = [self L:@"网络 · 离线" en:@"Network · Offline"];
    if (_snap.netKind == CaihongNetLinkWifi) netTitleStr = [self L:@"Wi-Fi 实时速率" en:@"Wi-Fi Network"];
    else if (_snap.netKind == CaihongNetLinkUsb) netTitleStr = [self L:@"USB 网络速率" en:@"USB Network"];
    else if (_snap.netKind == CaihongNetLinkEthernet) netTitleStr = [self L:@"有线网络速率" en:@"Ethernet"];

    NSTextField *netTitle = CaihongMakeLabel(netTitleStr, [NSFont systemFontOfSize:11.0 weight:NSFontWeightSemibold],
                                             [NSColor secondaryLabelColor], NSTextAlignmentLeft);
    netTitle.frame = NSMakeRect(10.0, 8.0, 150.0, 15.0);
    [netCard addSubview:netTitle];
    _netTitleLbl = netTitle;

    char sRx[24] = {0}, sTx[24] = {0};
    NSString *sessStr = [NSString stringWithFormat:@"↓ %@  ↑ %@",
                         [NSString stringWithUTF8String:opd2404_format_bytes_short(_snap.sessionRxBytes, sRx, sizeof(sRx))] ?: @"0 B",
                         [NSString stringWithUTF8String:opd2404_format_bytes_short(_snap.sessionTxBytes, sTx, sizeof(sTx))] ?: @"0 B"];
    NSTextField *netSess = CaihongMakeLabel(sessStr, [NSFont monospacedDigitSystemFontOfSize:10.0 weight:NSFontWeightRegular],
                                            [NSColor secondaryLabelColor], NSTextAlignmentRight);
    netSess.frame = NSMakeRect(fullW - 172.0, 8.0, 162.0, 14.0);
    [netCard addSubview:netSess];
    _netSessLbl = netSess;

    char rxBuf[24] = {0}, txBuf[24] = {0};
    opd2404_format_net_rate(_snap.rxBytesPerSec, rxBuf, sizeof(rxBuf));
    opd2404_format_net_rate(_snap.txBytesPerSec, txBuf, sizeof(txBuf));

    NSTextField *rxLbl = CaihongMakeLabel([NSString stringWithFormat:@"↓ %@", [NSString stringWithUTF8String:rxBuf] ?: @"0 KB/s"],
                                          [NSFont monospacedDigitSystemFontOfSize:13.0 weight:NSFontWeightBold],
                                          [NSColor systemTealColor], NSTextAlignmentLeft);
    rxLbl.frame = NSMakeRect(10.0, 30.0, 118.0, 18.0);
    [netCard addSubview:rxLbl];
    _netRxLbl = rxLbl;

    NSTextField *txLbl = CaihongMakeLabel([NSString stringWithFormat:@"↑ %@", [NSString stringWithUTF8String:txBuf] ?: @"0 KB/s"],
                                          [NSFont monospacedDigitSystemFontOfSize:12.0 weight:NSFontWeightSemibold],
                                          [NSColor systemGreenColor], NSTextAlignmentLeft);
    txLbl.frame = NSMakeRect(10.0, 50.0, 118.0, 16.0);
    [netCard addSubview:txLbl];
    _netTxLbl = txLbl;

    CaihongSparklineView *netSpark = [[CaihongSparklineView alloc] initWithFrame:NSMakeRect(fullW - 122.0, 29.0, 112.0, 36.0)];
    netSpark.primaryColor = [NSColor systemTealColor];
    netSpark.secondaryColor = [NSColor systemGreenColor];
    netSpark.maxFloor = 64.0 * 1024.0;
    [netSpark setPrimaryValues:_snap.rxHistory count:_snap.rxHistoryCount];
    [netSpark setSecondaryValues:_snap.txHistory count:_snap.txHistoryCount];
    [netCard addSubview:netSpark];
    _netSpark = netSpark;

    CGFloat netH = 74.0;
    if (_ctrl.expandDetails) {
        netH = [self addDetailRows:[self netDetailRows] groupKey:@"net" toCard:netCard startY:72.0 width:fullW];
    }
    netCard.frame = NSMakeRect(kCaihongOuterPad, y, fullW, netH);
    [_contentView addSubview:netCard];
    y += netH + kCaihongCardGap;

    /* --------------------------------------------------------------------
     * 4. 第三排整机功耗与充电卡片（含 SUPERVOOC / VOOC 闪充高亮徽章）
     * -------------------------------------------------------------------- */
    CaihongBentoCardView *pwrCard = [[CaihongBentoCardView alloc] initWithFrame:NSMakeRect(kCaihongOuterPad, y, fullW, 82.0)];
    NSString *batTitleStr = [self L:@"电源与功耗" en:@"Power & Battery"];
    if (_snap.battery.percent >= 0) {
        if (_snap.power.bypass_active) {
            batTitleStr = [NSString stringWithFormat:[self L:@"旁路直供 · %d%%" en:@"Bypass Power · %d%%"], _snap.battery.percent];
        } else if (_snap.battery.fully_charged && _snap.battery.external_power) {
            batTitleStr = [NSString stringWithFormat:[self L:@"已充满 · %d%%" en:@"Fully Charged · %d%%"], _snap.battery.percent];
        } else if (_snap.battery.is_charging) {
            batTitleStr = [NSString stringWithFormat:
                (_snap.power.supervooc_active ? [self L:@"闪充中 · %d%%" en:@"Flash Charging · %d%%"]
                                              : (_snap.power.fast_charging
                                                 ? [self L:@"快充中 · %d%%" en:@"Fast Charging · %d%%"]
                                                 : [self L:@"充电中 · %d%%" en:@"Charging · %d%%"])),
                _snap.battery.percent];
        } else {
            batTitleStr = [NSString stringWithFormat:[self L:@"电池供电 · %d%%" en:@"Battery · %d%%"], _snap.battery.percent];
        }
    }
    NSTextField *pwrTitle = CaihongMakeLabel(batTitleStr, [NSFont systemFontOfSize:11.5 weight:NSFontWeightSemibold],
                                             [NSColor labelColor], NSTextAlignmentLeft);
    pwrTitle.frame = NSMakeRect(10.0, 9.0, 140.0, 16.0);
    [pwrCard addSubview:pwrTitle];
    _pwrTitleLbl = pwrTitle;

    /* 功率与协议胶囊徽章 */
    CaihongPillButton *pwrPill = [[CaihongPillButton alloc] initWithFrame:NSZeroRect];
    pwrPill.bordered = NO;
    pwrPill.enabled = NO;
    [pwrCard addSubview:pwrPill];
    _pwrPill = pwrPill;
    [self applyPowerPill:pwrPill fullWidth:fullW];

    CaihongCapsuleBarView *batBar = [[CaihongCapsuleBarView alloc] initWithFrame:NSMakeRect(10.0, 35.0, fullW - 20.0, 9.0)];
    batBar.primaryFraction = (_snap.battery.percent >= 0) ? ((double)_snap.battery.percent / 100.0) : 0.0;
    if (_snap.power.supervooc_active) batBar.primaryColor = [NSColor systemTealColor];
    else if (_snap.battery.is_charging) batBar.primaryColor = [NSColor systemGreenColor];
    else if (_snap.battery.percent >= 0 && _snap.battery.percent <= 20) batBar.primaryColor = [NSColor systemRedColor];
    else batBar.primaryColor = [NSColor systemBlueColor];
    [pwrCard addSubview:batBar];
    _batBar = batBar;

    /* 电源卡底行左：充放电详情 / 手写笔吸附 / 上次充电记录 */
    NSMutableArray<NSString *> *pwrSubParts = [NSMutableArray array];
    if (_snap.battery.external_power) {
        if (_snap.chargerEx.pump_vbus_mv > 0 && _snap.chargerEx.pump_ibus_ma > 0) {
            [pwrSubParts addObject:[NSString stringWithFormat:@"%.1fV %.2fA",
                                    _snap.chargerEx.pump_vbus_mv / 1000.0,
                                    _snap.chargerEx.pump_ibus_ma / 1000.0]];
        } else if (_snap.charger.usb_voltage_mv > 0 && _snap.charger.usb_current_ma > 0) {
            [pwrSubParts addObject:[NSString stringWithFormat:@"%.1fV %.2fA",
                                    _snap.charger.usb_voltage_mv / 1000.0,
                                    _snap.charger.usb_current_ma / 1000.0]];
        }
        if (_snap.power.rated_watts > 0) {
            [pwrSubParts addObject:[NSString stringWithFormat:[self L:@"额定 %dW" en:@"Rated %dW"], _snap.power.rated_watts]];
        }
        if (_snap.chargePolicy.valid && _snap.chargePolicy.holding && _snap.chargePolicy.limit_pct > 0) {
            [pwrSubParts addObject:[NSString stringWithFormat:[self L:@"已达 %d%% 养护上限" en:@"%d%% Cap Hold"],
                                    _snap.chargePolicy.limit_pct]];
        }
    } else if (_snap.chargePolicy.valid &&
               (_snap.chargePolicy.last_proto[0] != '\0' || _snap.chargePolicy.last_peak_deci_w > 0)) {
        NSString *lp = _snap.chargePolicy.last_proto[0] != '\0'
            ? [NSString stringWithUTF8String:_snap.chargePolicy.last_proto] : @"";
        if (_snap.chargePolicy.last_peak_deci_w > 0) {
            [pwrSubParts addObject:[NSString stringWithFormat:[self L:@"上次 %@ %.1fW" en:@"Last %@ %.1fW"],
                                    lp, _snap.chargePolicy.last_peak_deci_w / 10.0]];
        } else if (lp.length > 0) {
            [pwrSubParts addObject:[NSString stringWithFormat:[self L:@"上次 %@" en:@"Last %@"], lp]];
        }
    }
    if (_snap.pencil.attached) {
        [pwrSubParts addObject:(_snap.pencil.soc_percent >= 0)
            ? [NSString stringWithFormat:[self L:@"✎ 手写笔 %d%%" en:@"✎ Stylus %d%%"], _snap.pencil.soc_percent]
            : [self L:@"✎ 手写笔磁吸充电" en:@"✎ Stylus Charging"]];
    }
    NSString *pwrFootLText = pwrSubParts.count > 0
        ? [pwrSubParts componentsJoinedByString:@" · "]
        : (_snap.batteryHealthPct > 0
           ? [NSString stringWithFormat:[self L:@"电池健康 %d%%" en:@"Health %d%%"], _snap.batteryHealthPct]
           : [self L:@"实时电源监控" en:@"Live Power Telemetry"]);
    NSTextField *pwrFootL = CaihongMakeLabel(pwrFootLText, [NSFont monospacedDigitSystemFontOfSize:10.0 weight:NSFontWeightRegular],
                                             [NSColor secondaryLabelColor], NSTextAlignmentLeft);
    pwrFootL.frame = NSMakeRect(10.0, 54.0, 214.0, 15.0);
    [pwrCard addSubview:pwrFootL];
    _pwrFootLLbl = pwrFootL;

    NSString *batT = [NSString stringWithUTF8String:opd2404_format_temp_deci_c(_snap.battery.temp_deci_c, tBuf, sizeof(tBuf))] ?: @"--";
    NSString *batTempStr = (_snap.battery.temp_deci_c > -400 && _snap.battery.temp_deci_c < 1200)
        ? [NSString stringWithFormat:[self L:@"● 电池 %@" en:@"● Bat %@"], batT]
        : [self L:@"● 温控正常" en:@"● Thermal OK"];
    NSTextField *pwrFootR = CaihongMakeLabel(batTempStr, [NSFont monospacedDigitSystemFontOfSize:10.0 weight:NSFontWeightSemibold],
                                             CaihongColorForTempLevel(_snap.battTempLevel), NSTextAlignmentRight);
    pwrFootR.frame = NSMakeRect(fullW - 112.0, 54.0, 102.0, 15.0);
    [pwrCard addSubview:pwrFootR];
    _pwrFootRLbl = pwrFootR;

    CGFloat pwrH = 76.0;
    if (_ctrl.expandDetails) {
        pwrH = [self addDetailRows:[self pwrDetailRows] groupKey:@"pwr" toCard:pwrCard startY:74.0 width:fullW];
    }
    pwrCard.frame = NSMakeRect(kCaihongOuterPad, y, fullW, pwrH);
    [_contentView addSubview:pwrCard];
    y += pwrH + kCaihongCardGap;

    /* --------------------------------------------------------------------
     * 5. 可折叠展开的「全部硬件参数」抽屉按钮与硬件总览卡片
     * -------------------------------------------------------------------- */
    if (_ctrl.expandDetails) {
        y = [self buildHardwareSummaryCardAtY:y width:fullW];
    }

    CaihongActionButton *expandBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(kCaihongOuterPad, y, fullW, 26.0)];
    expandBtn.wantsLayer = YES;
    expandBtn.layerContentsRedrawPolicy = NSViewLayerContentsRedrawOnSetNeedsDisplay;
    expandBtn.bordered = NO;
    expandBtn.buttonText = _ctrl.expandDetails
        ? [self L:@"⌃ 收起全部硬件参数" en:@"⌃ Hide Full Hardware Specs"]
        : [self L:@"⌄ 展开全部硬件参数" en:@"⌄ Show Full Hardware Specs"];
    expandBtn.target = self;
    expandBtn.action = @selector(onToggleExpandDetails:);
    [_contentView addSubview:expandBtn];
    y += 26.0 + kCaihongCardGap;

    /* --------------------------------------------------------------------
     * 6. 快捷控制中心磁贴与多档分段控制条
     * -------------------------------------------------------------------- */
    y = [self buildQuickControlsCardAtY:y width:fullW];

    /* --------------------------------------------------------------------
     * 7. 系统更新与维护卡片（保留 Beta 预览版渠道开关与 GitHub OTA 实时进度条）
     * -------------------------------------------------------------------- */
    y = [self buildUpdateCardAtY:y width:fullW];

    /* --------------------------------------------------------------------
     * 8. 系统切换卡片（Android / 启动菜单 / Fastboot / 关机）
     * -------------------------------------------------------------------- */
    y = [self buildBootSwitchCardAtY:y width:fullW];

    _lastContentHeight = y + kCaihongOuterPad;
    _contentView.frame = NSMakeRect(0.0, 0.0, kCaihongPopoverWidth, _lastContentHeight);
    if (_contentView.bounds.size.height > 0.0) {
        [_contentView prepareContentInRect:_contentView.bounds];
    }
    if (_scrollView) {
        CGFloat viewH = _scrollView.contentView.bounds.size.height;
        CGFloat maxScrollY = fmax(0.0, _lastContentHeight - viewH);
        CGFloat clampedY = fmin(fmax(0.0, savedOrigin.y), maxScrollY);
        [_scrollView.contentView scrollToPoint:NSMakePoint(0.0, clampedY)];
        [_scrollView reflectScrolledClipView:_scrollView.contentView];
        _lastScrollOrigin = _scrollView.contentView.bounds.origin;
    }
}

- (CGFloat)buildHardwareSummaryCardAtY:(CGFloat)y width:(CGFloat)fullW {
    CaihongBentoCardView *hwCard = [[CaihongBentoCardView alloc] initWithFrame:NSMakeRect(kCaihongOuterPad, y, fullW, 120.0)];
    hwCard.cardTitle = [self L:@"全部硬件与系统参数" en:@"Hardware & System Specs"];

    CGFloat h = [self addDetailRows:[self hwDetailRows] groupKey:@"hw" toCard:hwCard startY:24.0 width:fullW];
    hwCard.frame = NSMakeRect(kCaihongOuterPad, y, fullW, h);
    [_contentView addSubview:hwCard];
    return y + h + kCaihongCardGap;
}

- (CGFloat)buildQuickControlsCardAtY:(CGFloat)y width:(CGFloat)fullW {
    CaihongBentoCardView *card = [[CaihongBentoCardView alloc] initWithFrame:NSMakeRect(kCaihongOuterPad, y, fullW, 200.0)];
    card.cardTitle = [self L:@"快捷控制中心" en:@"Control Center"];

    CGFloat cy = 28.0;
    const CGFloat tileW = (fullW - 20.0) / 4.0;
    const CGFloat tileH = 56.0;

    /* 2 行 × 4 列控制中心圆形磁贴 */
    NSArray<NSDictionary *> *tiles = @[
        @{ @"title": [self L:@"自动旋转" en:@"Rotate"],
           @"sym": @"rotate.right",
           @"on": @(_ctrl.autoRotateUnlocked),
           @"en": @(YES),
           @"sel": @"onTileAutoRotate:" },
        @{ @"title": [self L:@"保持唤醒" en:@"Awake"],
           @"sym": @"cup.and.saucer.fill",
           @"on": @(_ctrl.keepAwake),
           @"en": @(YES),
           @"sel": @"onTileKeepAwake:" },
        @{ @"title": [self L:@"手电筒" en:@"Torch"],
           @"sym": @"flashlight.on.fill",
           @"on": @(_snap.torchPct > 0),
           @"en": @(_snap.hasTorch),
           @"sel": @"onTileTorch:" },
        @{ @"title": [self L:@"夜览护眼" en:@"Night"],
           @"sym": @"sun.max.fill",
           @"on": @(_snap.hasNightShift && _snap.nightShiftKelvin > 0),
           @"en": @(_snap.hasNightShift),
           @"sel": @"onTileNightShift:" },
        @{ @"title": [self L:@"电池养护" en:@"Cap"],
           @"sym": @"leaf.fill",
           @"on": @(_snap.hasChargeLimit && _snap.chargeLimitPct < 100),
           @"en": @(_snap.hasChargeLimit),
           @"sel": @"onTileChargeLimit:" },
        @{ @"title": [self L:@"软键盘" en:@"OSK"],
           @"sym": @"keyboard",
           @"on": @(_ctrl.oskVisible),
           @"en": @(YES),
           @"sel": @"onTileOsk:" },
        @{ @"title": [self L:@"鼠标反向" en:@"Mouse"],
           @"sym": @"computermouse",
           @"on": @(_ctrl.reverseMouse),
           @"en": @(YES),
           @"sel": @"onTileReverseMouse:" },
        @{ @"title": [self L:@"触控反向" en:@"Trackpad"],
           @"sym": @"rectangle.and.hand.point.up.left",
           @"on": @(_ctrl.reverseTrackpad),
           @"en": @(YES),
           @"sel": @"onTileReverseTrackpad:" },
    ];

    for (NSUInteger i = 0; i < tiles.count; ++i) {
        NSDictionary *t = tiles[i];
        NSUInteger row = i / 4;
        NSUInteger col = i % 4;
        CaihongQuickTileButton *btn = [[CaihongQuickTileButton alloc]
            initWithFrame:NSMakeRect(10.0 + col * tileW, cy + row * (tileH + 4.0), tileW, tileH)];
        btn.bordered = NO;
        btn.symbolName = t[@"sym"];
        btn.tileTitle = t[@"title"];
        btn.tileActive = [t[@"on"] boolValue];
        btn.enabled = [t[@"en"] boolValue];
        btn.target = self;
        btn.action = NSSelectorFromString(t[@"sel"]);
        [card addSubview:btn];
        if (i == 0) _tileAutoRotate = btn;
        else if (i == 1) _tileKeepAwake = btn;
        else if (i == 2) _tileTorch = btn;
        else if (i == 3) _tileNightShift = btn;
        else if (i == 4) _tileChargeLimit = btn;
        else if (i == 5) _tileOsk = btn;
        else if (i == 6) _tileReverseMouse = btn;
        else if (i == 7) _tileReverseTrackpad = btn;
    }
    cy += 2.0 * (tileH + 4.0) + 4.0;

    /* 屏幕方向锁定与手动切换分段条（自动 / 0° / 90° / 180° / 270°） */
    {
        NSInteger rotSel = 0;
        if (_ctrl.rotateLocked) {
            if (_ctrl.rotateDegrees == 0) rotSel = 1;
            else if (_ctrl.rotateDegrees == 90) rotSel = 2;
            else if (_ctrl.rotateDegrees == 180) rotSel = 3;
            else if (_ctrl.rotateDegrees == 270) rotSel = 4;
            else rotSel = 1;
        }
        cy = [self addSegmentRowTitle:[self L:@"屏幕方向" en:@"Orientation"]
                               labels:@[[self L:@"自动" en:@"Auto"], @"0°", @"90°", @"180°", @"270°"]
                             selected:rotSel
                               action:@selector(onSegRotateChanged:)
                               toCard:card atY:cy width:fullW outControl:&_segRotate];
    }

    /* 键盘形态切换分段条（仅启用半屏触控键盘时显示：停靠 / 悬浮） */
    if (_ctrl.oskFocusMode) {
        cy = [self addSegmentRowTitle:[self L:@"键盘形态" en:@"Keyboard"]
                               labels:@[[self L:@"停靠" en:@"Docked"], [self L:@"悬浮" en:@"Floating"]]
                             selected:(_ctrl.oskFloating ? 1 : 0)
                               action:@selector(onSegOskModeChanged:)
                               toCard:card atY:cy width:fullW outControl:&_segOskMode];
    }

    /* 触控输入模式分段条（直触 / 触控板） */
    cy = [self addSegmentRowTitle:[self L:@"触控模式" en:@"Touch Mode"]
                           labels:@[[self L:@"直触" en:@"Direct"], [self L:@"触控板" en:@"Trackpad"]]
                         selected:opd2404_touch_mode_bucket(_ctrl.touchMode)
                           action:@selector(onSegTouchModeChanged:)
                           toCard:card atY:cy width:fullW outControl:&_segTouchMode];

    /* 磁吸键盘打字防误触分段条（关 / 标准 / 加强） */
    {
        int palmMs = opd2404_pogo_palm_bucket_ms(_ctrl.pogoPalmMs);
        NSInteger palmSel = (palmMs == 0) ? 0 : (palmMs == 300 ? 1 : 2);
        cy = [self addSegmentRowTitle:[self L:@"打字防误触" en:@"Palm Reject"]
                               labels:@[[self L:@"关" en:@"Off"], [self L:@"标准" en:@"Standard"],
                                        [self L:@"加强" en:@"Strong"]]
                             selected:palmSel
                               action:@selector(onSegPogoPalmChanged:)
                               toCard:card atY:cy width:fullW outControl:&_segPogoPalm];
    }

    /* 息屏点触亮屏开关 */
    {
        CaihongCheckboxButton *wakeChk = [CaihongCheckboxButton checkboxWithTitle:[self L:@"息屏点触亮屏" en:@"Tap screen to wake"]
                                                                           target:self action:@selector(onToggleTouchWake:)];
        wakeChk.state = _ctrl.touchWakeEnabled ? NSControlStateValueOn : NSControlStateValueOff;
        wakeChk.font = [NSFont systemFontOfSize:11.0];
        wakeChk.frame = NSMakeRect(10.0, cy + 2.0, fullW - 20.0, 18.0);
        [card addSubview:wakeChk];
        _chkTouchWake = wakeChk;
        cy += 22.0;
    }

    /* 旋屏自动收拢越界窗口与立即整理 */
    {
        CaihongCheckboxButton *fitChk = [CaihongCheckboxButton checkboxWithTitle:[self L:@"旋屏自动收拢窗口" en:@"Auto-fit windows on rotate"]
                                                                          target:self action:@selector(onToggleAutoFitWindows:)];
        fitChk.state = _ctrl.autoFitRotatedWindows ? NSControlStateValueOn : NSControlStateValueOff;
        fitChk.font = [NSFont systemFontOfSize:11.0];
        fitChk.frame = NSMakeRect(10.0, cy + 3.0, fullW - 96.0, 18.0);
        [card addSubview:fitChk];
        _chkAutoFitWindows = fitChk;

        CaihongActionButton *fitNowBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(fullW - 82.0, cy, 72.0, 22.0)];
        fitNowBtn.bordered = NO;
        fitNowBtn.buttonText = [self L:@"立即整理" en:@"Fit Now"];
        fitNowBtn.target = self;
        fitNowBtn.action = @selector(onFitWindowsNow:);
        [card addSubview:fitNowBtn];
        cy += 26.0;
    }

    /* 固定刷新率写 panel_hz，写 0 恢复自适应。空闲下限只接受三档。 */
    if (_snap.panelHz > 0) {
        NSInteger selected = -1;
        if (_snap.panelAutoMode > 0) selected = 0;
        else if (_snap.panelAutoMode == 0) {
            selected = _snap.panelHz == 30 ? 1 : (_snap.panelHz == 60 ? 2 :
                       (_snap.panelHz == 120 ? 3 : (_snap.panelHz == 144 ? 4 : -1)));
        }
        cy = [self addSegmentRowTitle:[self L:@"刷新率 Hz" en:@"Refresh Hz"]
                               labels:@[[self L:@"自动" en:@"Auto"], @"30", @"60", @"120", @"144"]
                             selected:selected action:@selector(onSegPanelHzChanged:)
                               toCard:card atY:cy width:fullW outControl:&_segPanelHz];
    }
    if (_snap.hasPanelAutoMinHz && _snap.panelAutoMode != 0) {
        cy = [self addSegmentRowTitle:[self L:@"空闲下限" en:@"Idle Min"]
                               labels:@[@"30 Hz", @"60 Hz", @"120 Hz"]
                             selected:(_snap.panelAutoMinHz == 30 ? 0 : (_snap.panelAutoMinHz == 60 ? 1 : 2))
                               action:@selector(onSegPanelMinChanged:)
                               toCard:card atY:cy width:fullW outControl:&_segPanelMin];
    }

    /* 手电筒多档亮度分段条 */
    if (_snap.hasTorch) {
        int b = opd2404_torch_bucket_percent(_snap.torchPct);
        NSInteger sel = (b == 0) ? 0 : (b == 25 ? 1 : (b == 50 ? 2 : (b == 75 ? 3 : 4)));
        cy = [self addSegmentRowTitle:[self L:@"手电筒亮度" en:@"Torch"]
                               labels:@[[self L:@"关" en:@"Off"], @"25%", @"50%", @"75%", @"100%"]
                             selected:sel
                               action:@selector(onSegTorchChanged:)
                               toCard:card atY:cy width:fullW outControl:&_segTorch];
    }

    /* 夜览暖色温分段条 */
    if (_snap.hasNightShift) {
        int k = opd2404_night_shift_bucket_kelvin(_snap.nightShiftKelvin);
        NSInteger sel = (k == 0) ? 0 : (k == 4800 ? 1 : (k == 3800 ? 2 : 3));
        cy = [self addSegmentRowTitle:[self L:@"夜览色温" en:@"Night Shift"]
                               labels:@[[self L:@"关" en:@"Off"], @"4800K", @"3800K", @"3000K"]
                             selected:sel
                               action:@selector(onSegNightShiftChanged:)
                               toCard:card atY:cy width:fullW outControl:&_segNightShift];
    }

    /* 电池养护上限分段条 */
    if (_snap.hasChargeLimit) {
        int lim = opd2404_charge_limit_bucket_pct(_snap.chargeLimitPct);
        NSInteger sel = (lim == 80) ? 0 : (lim == 90 ? 1 : 2);
        cy = [self addSegmentRowTitle:[self L:@"电池养护" en:@"Charge Cap"]
                               labels:@[@"80%", @"90%", @"100%"]
                             selected:sel
                               action:@selector(onSegChargeLimitChanged:)
                               toCard:card atY:cy width:fullW outControl:&_segChargeLimit];
    }

    /* 性能与温控模式分段条（节能 / 均衡 / 性能） */
    {
        int perf = opd2404_perf_profile_bucket(_ctrl.perfProfile);
        cy = [self addSegmentRowTitle:[self L:@"性能模式" en:@"Power Mode"]
                               labels:@[[self L:@"节能" en:@"Eco"], [self L:@"均衡" en:@"Balanced"],
                                        [self L:@"性能" en:@"Boost"]]
                             selected:perf
                               action:@selector(onSegPerfProfileChanged:)
                               toCard:card atY:cy width:fullW outControl:&_segPerfProfile];
    }

    /* 息屏自动深睡延迟分段条 */
    {
        int sleepSec = opd2404_auto_sleep_bucket_sec(_ctrl.autoSleepDelaySec);
        NSInteger sel = (sleepSec == 0) ? 0 : (sleepSec == 10 ? 1 : (sleepSec == 30 ? 2 : 3));
        cy = [self addSegmentRowTitle:[self L:@"息屏深睡" en:@"Auto Sleep"]
                               labels:@[[self L:@"关" en:@"Off"], [self L:@"10秒" en:@"10s"],
                                        [self L:@"30秒" en:@"30s"], [self L:@"60秒" en:@"60s"]]
                             selected:sel
                               action:@selector(onSegAutoSleepChanged:)
                               toCard:card atY:cy width:fullW outControl:&_segAutoSleep];
    }

    /* 磁吸键盘 Mac 键位与软键盘焦点联动开关行 */
    {
        NSString *macTitle = _snap.hasPogoMacKeys
            ? [self L:@"磁吸键盘 Mac 键位归位 (Cmd/Opt)" en:@"Mac Keyboard Layout (Cmd/Opt)"]
            : [self L:@"磁吸键盘 Mac 键位归位（需更新键盘驱动）" en:@"Mac Keyboard Layout (Driver Update Required)"];
        CaihongCheckboxButton *macChk = [CaihongCheckboxButton checkboxWithTitle:macTitle
                                                                          target:self action:@selector(onToggleMacKeys:)];
        macChk.state = (_snap.hasPogoMacKeys && _snap.pogoMacKeys != 0)
            ? NSControlStateValueOn : NSControlStateValueOff;
        macChk.enabled = _snap.hasPogoMacKeys ? YES : NO;
        macChk.font = [NSFont systemFontOfSize:11.0];
        macChk.frame = NSMakeRect(10.0, cy + 2.0, fullW - 20.0, 18.0);
        [card addSubview:macChk];
        _chkMacKeys = macChk;
        cy += 22.0;
    }

    CaihongCheckboxButton *oskFocusChk = [CaihongCheckboxButton checkboxWithTitle:[self L:@"半屏触控键盘" en:@"Touch Keyboard"]
                                                                           target:self action:@selector(onToggleOskFocus:)];
    oskFocusChk.state = _ctrl.oskFocusMode ? NSControlStateValueOn : NSControlStateValueOff;
    oskFocusChk.font = [NSFont systemFontOfSize:11.0];
    oskFocusChk.frame = NSMakeRect(10.0, cy + 2.0, fullW - 20.0, 18.0);
    [card addSubview:oskFocusChk];
    _chkOskFocus = oskFocusChk;
    cy += 26.0;

    card.frame = NSMakeRect(kCaihongOuterPad, y, fullW, cy + 4.0);
    [_contentView addSubview:card];
    return y + cy + 4.0 + kCaihongCardGap;
}

- (CGFloat)addSegmentRowTitle:(NSString *)title
                       labels:(NSArray<NSString *> *)labels
                     selected:(NSInteger)selected
                       action:(SEL)action
                       toCard:(NSView *)card
                          atY:(CGFloat)y
                        width:(CGFloat)fullW
                   outControl:(CaihongSegmentedBar * __strong *)outControl {
    CaihongSegmentedBar *seg = [CaihongSegmentedBar segmentedBarWithLabels:labels
                                                                  selected:selected
                                                                    target:self
                                                                    action:action];
    seg.rowTitle = title;
    seg.trackLeadingX = 76.0;
    seg.font = [NSFont monospacedDigitSystemFontOfSize:10.0 weight:NSFontWeightMedium];
    seg.frame = NSMakeRect(10.0, y, fullW - 20.0, 22.0);
    [card addSubview:seg];
    if (outControl) *outControl = seg;
    return y + 27.0;
}

- (CGFloat)buildUpdateCardAtY:(CGFloat)y width:(CGFloat)fullW {
    CaihongBentoCardView *card = [[CaihongBentoCardView alloc] initWithFrame:NSMakeRect(kCaihongOuterPad, y, fullW, 88.0)];
    CGFloat cy = 9.0;

    NSString *statusTitle = [self L:@"系统更新与维护" en:@"Updates & Maintenance"];
    if (_ctrl.updatingOnline || _ctrl.otaRunState == 1) {
        statusTitle = _ctrl.isRollback
            ? [self L:@"正在回退至上一引导版本…" en:@"Rolling Back Previous Boot…"]
            : [self L:@"正在在线更新系统…" en:@"Updating System…"];
    } else if (_ctrl.otaRunState == 2) {
        statusTitle = _ctrl.isRollback
            ? [self L:@"已回退至上一引导版本，待重启生效" en:@"Rollback Ready to Restart"]
            : [self L:@"新版本已写入，待重启生效" en:@"Update Ready to Restart"];
    } else if (_ctrl.otaRunState == 3 || _ctrl.otaRunState == 4) {
        statusTitle = _ctrl.isRollback
            ? [self L:@"版本回退未完成" en:@"Rollback Incomplete"]
            : [self L:@"更新已暂停（可断点续传）" en:@"Update Paused (Resumable)"];
    } else if (_ctrl.checkingUpdate) {
        statusTitle = [self L:@"正在检查更新…" en:@"Checking for Updates…"];
    } else if (_ctrl.updateState == PAD_UPDATE_STATE_AVAILABLE && _checkedTag.length > 0) {
        statusTitle = [NSString stringWithFormat:[self L:@"发现新版本 %@" en:@"Update Available: %@"], _checkedTag];
    } else if (_ctrl.updateState == PAD_UPDATE_STATE_UP_TO_DATE && _checkedTag.length > 0) {
        statusTitle = [NSString stringWithFormat:[self L:@"已是最新（%@）" en:@"Up to Date (%@)"], _checkedTag];
    }

    NSTextField *hdr = CaihongMakeLabel(statusTitle, [NSFont systemFontOfSize:11.0 weight:NSFontWeightSemibold],
                                        [NSColor labelColor], NSTextAlignmentLeft);
    hdr.frame = NSMakeRect(10.0, cy, fullW - 20.0, 16.0);
    [card addSubview:hdr];
    cy += 20.0;

    /* 启动静默检查与预览版渠道开关 */
    CaihongCheckboxButton *autoUpdChk = [CaihongCheckboxButton checkboxWithTitle:[self L:@"启动检查更新" en:@"Check on Launch"]
                                                                          target:self action:@selector(onToggleAutoUpdateCheck:)];
    autoUpdChk.state = _ctrl.disableAutoUpdateCheck ? NSControlStateValueOff : NSControlStateValueOn;
    autoUpdChk.font = [NSFont systemFontOfSize:10.5 weight:NSFontWeightMedium];
    autoUpdChk.frame = NSMakeRect(10.0, cy - 1.0, fullW - 140.0, 18.0);
    [card addSubview:autoUpdChk];
    _chkAutoUpd = autoUpdChk;

    CaihongCheckboxButton *betaChk = [CaihongCheckboxButton checkboxWithTitle:[self L:@"预览版 (Beta)" en:@"Beta Channel"]
                                                                       target:self action:@selector(onToggleBetaChannel:)];
    betaChk.state = _ctrl.allowPrerelease ? NSControlStateValueOn : NSControlStateValueOff;
    betaChk.font = [NSFont systemFontOfSize:10.5 weight:NSFontWeightMedium];
    betaChk.frame = NSMakeRect(fullW - 122.0, cy - 1.0, 114.0, 18.0);
    [card addSubview:betaChk];
    _chkBeta = betaChk;
    cy += 22.0;

    /* GitHub OTA 实时下载/安装或回退进度条 */
    if (_ctrl.updatingOnline || _ctrl.otaRunState >= 1) {
        CaihongCapsuleBarView *otaBar = [[CaihongCapsuleBarView alloc] initWithFrame:NSMakeRect(10.0, cy, fullW - 20.0, 8.0)];
        otaBar.primaryFraction = (_ctrl.otaRunState == 2) ? 1.0 : fmax(0.04, fmin(1.0, (double)_ctrl.otaPercent / 100.0));
        otaBar.primaryColor = (_ctrl.otaRunState == 2)
            ? [NSColor systemGreenColor]
            : ((_ctrl.otaRunState == 3 || _ctrl.otaRunState == 4)
               ? [NSColor systemOrangeColor] : [NSColor controlAccentColor]);
        [card addSubview:otaBar];
        _otaBar = otaBar;
        cy += 12.0;

        NSString *stageTxt = (_otaStage.length > 0)
            ? _otaStage
            : (_ctrl.isRollback
               ? [NSString stringWithFormat:[self L:@"正在回退至上一引导版本 (%d%%)…" en:@"Rolling back (%d%%)…"], _ctrl.otaPercent]
               : [NSString stringWithFormat:[self L:@"正在更新 (%d%%)…" en:@"Updating (%d%%)…"], _ctrl.otaPercent]);
        NSTextField *stageLbl = CaihongMakeLabel(stageTxt, [NSFont systemFontOfSize:10.5 weight:NSFontWeightRegular],
                                                 [NSColor secondaryLabelColor], NSTextAlignmentLeft);
        stageLbl.frame = NSMakeRect(10.0, cy, fullW - 20.0, 15.0);
        [card addSubview:stageLbl];
        _otaStageLbl = stageLbl;
        cy += 20.0;
    }

    CGFloat btnW = (fullW - 20.0 - 8.0) * 0.5;
    BOOL canUpgrade = (_ctrl.updateState == PAD_UPDATE_STATE_AVAILABLE && _checkedTag.length > 0);
    BOOL hasBoardState = (_ctrl.updatingOnline || _ctrl.otaRunState >= 1);
    BOOL isRollbackFailed = (_ctrl.isRollback && (_ctrl.otaRunState == 3 || _ctrl.otaRunState == 4));

    if (isRollbackFailed) {
        CaihongActionButton *clearBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(10.0, cy, btnW, 26.0)];
        clearBtn.bordered = NO;
        clearBtn.buttonText = [self L:@"关闭提示 / 恢复检查更新" en:@"Dismiss & Reset"];
        clearBtn.target = self;
        clearBtn.action = @selector(onClearOtaState:);
        [card addSubview:clearBtn];

        CaihongActionButton *retryRbBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(10.0 + btnW + 8.0, cy, btnW, 26.0)];
        retryRbBtn.bordered = NO;
        retryRbBtn.emphasizedStyle = YES;
        retryRbBtn.buttonText = [self L:@"重新尝试回退" en:@"Retry Rollback"];
        retryRbBtn.target = self;
        retryRbBtn.action = @selector(onRetryRollback:);
        [card addSubview:retryRbBtn];
        cy += 34.0;

        CaihongActionButton *diagBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(10.0, cy, btnW, 26.0)];
        diagBtn.bordered = NO;
        diagBtn.buttonText = [self L:@"导出诊断报告" en:@"Export Diagnostics"];
        diagBtn.target = self;
        diagBtn.action = @selector(onExportDiagnostics:);
        [card addSubview:diagBtn];

        CaihongActionButton *boardBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(10.0 + btnW + 8.0, cy, btnW, 26.0)];
        boardBtn.bordered = NO;
        boardBtn.buttonText = [self L:@"查看回退详情" en:@"Rollback Details"];
        boardBtn.target = self;
        boardBtn.action = @selector(onShowUpdateWindow:);
        [card addSubview:boardBtn];
        cy += 34.0;
    } else {
        CaihongActionButton *updBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(10.0, cy, btnW, 26.0)];
        updBtn.bordered = NO;
        updBtn.emphasizedStyle = (hasBoardState || canUpgrade);
        updBtn.enabled = hasBoardState || !_ctrl.checkingUpdate;
        if (_ctrl.updatingOnline || _ctrl.otaRunState == 1) {
            updBtn.buttonText = _ctrl.isRollback
                ? [self L:@"查看回退进度" en:@"Rollback Progress"]
                : [self L:@"打开更新看板" en:@"Open Progress"];
            updBtn.action = @selector(onShowUpdateWindow:);
        } else if (_ctrl.otaRunState == 2) {
            updBtn.buttonText = [self L:@"查看结果 / 重启" en:@"View & Restart"];
            updBtn.action = @selector(onShowUpdateWindow:);
        } else if (_ctrl.otaRunState == 3 || _ctrl.otaRunState == 4) {
            updBtn.buttonText = [self L:@"查看 / 继续重试" en:@"Resume Update"];
            updBtn.action = @selector(onShowUpdateWindow:);
        } else if (canUpgrade) {
            updBtn.buttonText = [self L:@"立即在线升级" en:@"Upgrade Now"];
            updBtn.action = @selector(onOnlineUpgrade:);
        } else {
            updBtn.buttonText = [self L:@"检查更新" en:@"Check Updates"];
            updBtn.action = @selector(onCheckUpdates:);
        }
        updBtn.target = self;
        [card addSubview:updBtn];

        PadMaintenancePreflight maintPf = {
            .state = _ctrl.updateState,
            .has_remote_tag = (_checkedTag.length > 0),
            .remote_is_prerelease = _ctrl.allowPrerelease,
            .can_reboot_to_menu = true
        };
        NSString *maintLabel = opd2404_maintenance_should_suggest_upgrade(&maintPf)
            ? [self L:@"重装 / 升级维护指引（有新版）" en:@"Upgrade Guide (New)"]
            : [self L:@"重装 / 升级维护指引" en:@"Upgrade & Maintenance Guide"];

        if (!hasBoardState) {
            CaihongActionButton *reinstallBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(10.0 + btnW + 8.0, cy, btnW, 26.0)];
            reinstallBtn.bordered = NO;
            reinstallBtn.enabled = !_ctrl.checkingUpdate;
            reinstallBtn.buttonText = [self L:@"重刷最新版" en:@"Reinstall Latest"];
            reinstallBtn.target = self;
            reinstallBtn.action = @selector(onReinstallLatest:);
            [card addSubview:reinstallBtn];
            cy += 34.0;

            CaihongActionButton *dashboard = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(10.0, cy, btnW, 26.0)];
            dashboard.bordered = NO;
            dashboard.buttonText = [self L:@"打开更新看板" en:@"Open Update Dashboard"];
            dashboard.target = self;
            dashboard.action = @selector(onShowUpdateWindow:);
            [card addSubview:dashboard];

            CaihongActionButton *diagBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(10.0 + btnW + 8.0, cy, btnW, 26.0)];
            diagBtn.bordered = NO;
            diagBtn.buttonText = [self L:@"导出诊断报告" en:@"Export Diagnostics"];
            diagBtn.target = self;
            diagBtn.action = @selector(onExportDiagnostics:);
            [card addSubview:diagBtn];
            cy += 34.0;

            CaihongActionButton *guideBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(10.0, cy, fullW - 20.0, 26.0)];
            guideBtn.bordered = NO;
            guideBtn.buttonText = maintLabel;
            guideBtn.target = self;
            guideBtn.action = @selector(onShowMaintenanceGuide:);
            [card addSubview:guideBtn];
            cy += 34.0;
        } else {
            CaihongActionButton *diagBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(10.0 + btnW + 8.0, cy, btnW, 26.0)];
            diagBtn.bordered = NO;
            diagBtn.buttonText = [self L:@"导出诊断报告" en:@"Export Diagnostics"];
            diagBtn.target = self;
            diagBtn.action = @selector(onExportDiagnostics:);
            [card addSubview:diagBtn];
            cy += 34.0;

            CaihongActionButton *guideBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(10.0, cy, fullW - 20.0, 26.0)];
            guideBtn.bordered = NO;
            guideBtn.buttonText = maintLabel;
            guideBtn.target = self;
            guideBtn.action = @selector(onShowMaintenanceGuide:);
            [card addSubview:guideBtn];
            cy += 34.0;
        }
    }

    card.frame = NSMakeRect(kCaihongOuterPad, y, fullW, cy);
    [_contentView addSubview:card];
    return y + cy + kCaihongCardGap;
}

- (CGFloat)buildBootSwitchCardAtY:(CGFloat)y width:(CGFloat)fullW {
    CaihongBentoCardView *card = [[CaihongBentoCardView alloc] initWithFrame:NSMakeRect(kCaihongOuterPad, y, fullW, 80.0)];
    card.cardTitle = [self L:@"系统切换与电源" en:@"Boot Switch & Power"];
    CGFloat cy = 29.0;

    if (!_ctrl.bootStatusKnown) {
        NSTextField *unknown = CaihongMakeLabel([self L:@"暂时无法读取下次启动目标" en:@"Next boot target unavailable"],
            [NSFont systemFontOfSize:10.5], [NSColor secondaryLabelColor], NSTextAlignmentLeft);
        unknown.frame = NSMakeRect(10.0, cy, fullW - 20.0, 16.0);
        [card addSubview:unknown];
        cy += 20.0;
    } else if (_hasPendingBoot) {
        NSTextField *pendLbl = CaihongMakeLabel(
            [NSString stringWithFormat:[self L:@"下次启动：%@" en:@"Next Boot: %@"], _nextBootLabel ?: @"macOS"],
            [NSFont systemFontOfSize:10.5 weight:NSFontWeightSemibold],
            [NSColor controlAccentColor], NSTextAlignmentLeft);
        pendLbl.frame = NSMakeRect(10.0, cy + 3.0, fullW - 118.0, 16.0);
        [card addSubview:pendLbl];

        CaihongActionButton *cancelBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(fullW - 104.0, cy, 94.0, 22.0)];
        cancelBtn.bordered = NO;
        cancelBtn.buttonText = [self L:@"恢复默认" en:@"Reset Default"];
        cancelBtn.target = self;
        cancelBtn.action = @selector(onClearNextBoot:);
        [card addSubview:cancelBtn];
        cy += 28.0;
    }

    const CGFloat gap = 6.0;
    const CGFloat btnW = (fullW - 20.0 - gap * 3.0) / 4.0;
    NSArray<NSDictionary *> *btns = @[
        @{ @"t": @"Android", @"sel": @"onBootAndroid:", @"d": @(NO) },
        @{ @"t": [self L:@"启动菜单" en:@"Boot Menu"], @"sel": @"onBootMenu:", @"d": @(NO) },
        @{ @"t": @"Fastboot", @"sel": @"onBootFastboot:", @"d": @(NO) },
        @{ @"t": [self L:@"关机" en:@"Shut Down"], @"sel": @"onShutdown:", @"d": @(YES) },
    ];
    for (NSUInteger i = 0; i < btns.count; ++i) {
        CaihongActionButton *b = [[CaihongActionButton alloc]
            initWithFrame:NSMakeRect(10.0 + i * (btnW + gap), cy, btnW, 27.0)];
        b.bordered = NO;
        b.buttonText = btns[i][@"t"];
        b.destructiveStyle = [btns[i][@"d"] boolValue];
        b.target = self;
        b.action = NSSelectorFromString(btns[i][@"sel"]);
        [card addSubview:b];
    }
    cy += 36.0;

    card.frame = NSMakeRect(kCaihongOuterPad, y, fullW, cy);
    [_contentView addSubview:card];
    return y + cy + kCaihongCardGap;
}

- (CGFloat)buildCustomizeSectionAtY:(CGFloat)y width:(CGFloat)fullW {
    CaihongBentoCardView *card = [[CaihongBentoCardView alloc] initWithFrame:NSMakeRect(kCaihongOuterPad, y, fullW, 240.0)];
    CGFloat cy = 10.0;

    NSTextField *hdr = CaihongMakeLabel([self L:@"自定义状态栏微件与刷新策略" en:@"Customize Menu Bar & Refresh"],
                                        [NSFont systemFontOfSize:11.5 weight:NSFontWeightSemibold],
                                        [NSColor labelColor], NSTextAlignmentLeft);
    hdr.frame = NSMakeRect(10.0, cy, fullW - 20.0, 16.0);
    [card addSubview:hdr];
    cy += 24.0;

    _chkLiveBar = [CaihongCheckboxButton checkboxWithTitle:[self L:@"在顶栏显示实时指标微件" en:@"Show live telemetry in menu bar"]
                                                    target:self action:@selector(onCustomizeChanged:)];
    _chkLiveBar.state = _ctrl.barPrefs.liveBarEnabled ? NSControlStateValueOn : NSControlStateValueOff;
    _chkLiveBar.frame = NSMakeRect(10.0, cy, fullW - 20.0, 18.0);
    [card addSubview:_chkLiveBar];
    cy += 22.0;

    _chkBarPower = [CaihongCheckboxButton checkboxWithTitle:[self L:@"显示整机功耗 / 快充功率" en:@"Show Power / Charging Watts"]
                                                     target:self action:@selector(onCustomizeChanged:)];
    _chkBarPower.state = _ctrl.barPrefs.showPower ? NSControlStateValueOn : NSControlStateValueOff;
    _chkBarPower.frame = NSMakeRect(22.0, cy, fullW - 32.0, 18.0);
    [card addSubview:_chkBarPower];
    cy += 21.0;

    _chkBarTemp = [CaihongCheckboxButton checkboxWithTitle:[self L:@"显示芯片实时温度" en:@"Show CPU Temperature"]
                                                    target:self action:@selector(onCustomizeChanged:)];
    _chkBarTemp.state = _ctrl.barPrefs.showTemp ? NSControlStateValueOn : NSControlStateValueOff;
    _chkBarTemp.frame = NSMakeRect(22.0, cy, fullW - 32.0, 18.0);
    [card addSubview:_chkBarTemp];
    cy += 21.0;

    _chkBarCpu = [CaihongCheckboxButton checkboxWithTitle:[self L:@"显示 CPU 占用率" en:@"Show CPU Usage"]
                                                   target:self action:@selector(onCustomizeChanged:)];
    _chkBarCpu.state = _ctrl.barPrefs.showCpu ? NSControlStateValueOn : NSControlStateValueOff;
    _chkBarCpu.frame = NSMakeRect(22.0, cy, fullW - 32.0, 18.0);
    [card addSubview:_chkBarCpu];
    cy += 21.0;

    _chkBarMem = [CaihongCheckboxButton checkboxWithTitle:[self L:@"显示内存占用率" en:@"Show Memory Usage"]
                                                   target:self action:@selector(onCustomizeChanged:)];
    _chkBarMem.state = _ctrl.barPrefs.showMemory ? NSControlStateValueOn : NSControlStateValueOff;
    _chkBarMem.frame = NSMakeRect(22.0, cy, fullW - 32.0, 18.0);
    [card addSubview:_chkBarMem];
    cy += 21.0;

    _chkBarNet = [CaihongCheckboxButton checkboxWithTitle:[self L:@"显示实时网络速率" en:@"Show Live Network Speed"]
                                                   target:self action:@selector(onCustomizeChanged:)];
    _chkBarNet.state = _ctrl.barPrefs.showNetwork ? NSControlStateValueOn : NSControlStateValueOff;
    _chkBarNet.frame = NSMakeRect(22.0, cy, fullW - 32.0, 18.0);
    [card addSubview:_chkBarNet];
    cy += 21.0;

    _chkBarNetDual = [CaihongCheckboxButton checkboxWithTitle:[self L:@"网速使用上下行双排紧凑视图" en:@"Use dual-row compact network speed"]
                                                       target:self action:@selector(onCustomizeChanged:)];
    _chkBarNetDual.state = _ctrl.barPrefs.netDualRow ? NSControlStateValueOn : NSControlStateValueOff;
    _chkBarNetDual.frame = NSMakeRect(22.0, cy, fullW - 32.0, 18.0);
    [card addSubview:_chkBarNetDual];
    cy += 24.0;

    _chkExpandDefault = [CaihongCheckboxButton checkboxWithTitle:[self L:@"默认展开全部硬件参数抽屉" en:@"Expand full hardware specs by default"]
                                                          target:self action:@selector(onCustomizeChanged:)];
    _chkExpandDefault.state = _ctrl.expandDetails ? NSControlStateValueOn : NSControlStateValueOff;
    _chkExpandDefault.frame = NSMakeRect(10.0, cy, fullW - 20.0, 18.0);
    [card addSubview:_chkExpandDefault];
    cy += 26.0;

    NSTextField *refLbl = CaihongMakeLabel([self L:@"后台刷新间隔" en:@"Bar Refresh"],
                                           [NSFont systemFontOfSize:10.5 weight:NSFontWeightMedium],
                                           [NSColor secondaryLabelColor], NSTextAlignmentLeft);
    refLbl.frame = NSMakeRect(10.0, cy + 4.0, 84.0, 15.0);
    [card addSubview:refLbl];

    NSInteger rSel = (_ctrl.refreshIntervalSec <= 1.2) ? 0
        : (_ctrl.refreshIntervalSec <= 2.5 ? 1 : (_ctrl.refreshIntervalSec <= 4.0 ? 2 : 3));
    _segRefresh = [CaihongSegmentedBar segmentedBarWithLabels:@[@"1s", @"2s", @"3s", @"5s"]
                                                     selected:rSel
                                                       target:self
                                                       action:@selector(onCustomizeChanged:)];
    _segRefresh.frame = NSMakeRect(96.0, cy, fullW - 106.0, 22.0);
    [card addSubview:_segRefresh];
    cy += 34.0;

    CaihongActionButton *doneBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(10.0, cy, fullW - 20.0, 27.0)];
    doneBtn.bordered = NO;
    doneBtn.emphasizedStyle = YES;
    doneBtn.buttonText = [self L:@"完成并返回面板" en:@"Done"];
    doneBtn.target = self;
    doneBtn.action = @selector(onToggleCustomize:);
    [card addSubview:doneBtn];
    cy += 34.0;

    CGFloat footBtnW = (fullW - 20.0 - 8.0) * 0.5;
    CaihongActionButton *relBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(10.0, cy, footBtnW, 25.0)];
    relBtn.bordered = NO;
    relBtn.buttonText = [self L:@"项目发布页" en:@"Releases Page"];
    relBtn.target = self;
    relBtn.action = @selector(onOpenReleases:);
    [card addSubview:relBtn];

    CaihongActionButton *quitBtn = [[CaihongActionButton alloc] initWithFrame:NSMakeRect(10.0 + footBtnW + 8.0, cy, footBtnW, 25.0)];
    quitBtn.bordered = NO;
    quitBtn.destructiveStyle = YES;
    quitBtn.buttonText = [self L:@"退出面板" en:@"Quit Panel"];
    quitBtn.target = self;
    quitBtn.action = @selector(onQuitApp:);
    [card addSubview:quitBtn];
    cy += 34.0;

    card.frame = NSMakeRect(kCaihongOuterPad, y, fullW, cy);
    [_contentView addSubview:card];
    return y + cy + kCaihongCardGap;
}

/* ============================================================================
 * 交互事件转发至 PadCompanionController
 * ============================================================================ */

- (void)onRefreshNow:(id)sender { (void)sender; [self.delegate popoverRequestRefreshNow]; }
- (void)onToggleCustomize:(id)sender { (void)sender; [self setCustomizeMode:!_customizeMode]; [self.delegate popoverRequestRefreshNow]; }
- (void)onToggleExpandDetails:(id)sender { (void)sender; [self.delegate popoverSetExpandDetails:!_ctrl.expandDetails]; }
- (void)onTileAutoRotate:(id)sender { (void)sender; [self.delegate popoverToggleAutoRotate]; }
- (void)onToggleAutoFitWindows:(id)sender { (void)sender; [self.delegate popoverToggleAutoFitRotatedWindows]; }
- (void)onFitWindowsNow:(id)sender { (void)sender; [self.delegate popoverFitRotatedWindowsNow]; }
- (void)onOpenReleases:(id)sender { (void)sender; [self.delegate popoverOpenReleasesPage]; }
- (void)onQuitApp:(id)sender { (void)sender; [self.delegate popoverQuitApp]; }
- (void)onSegRotateChanged:(CaihongSegmentedBar *)sender {
    NSInteger idx = sender.selectedSegment;
    if (idx == 0) {
        [self.delegate popoverSetRotateModeAuto:YES degrees:-1];
    } else if (idx == 1) {
        [self.delegate popoverSetRotateModeAuto:NO degrees:0];
    } else if (idx == 2) {
        [self.delegate popoverSetRotateModeAuto:NO degrees:90];
    } else if (idx == 3) {
        [self.delegate popoverSetRotateModeAuto:NO degrees:180];
    } else if (idx == 4) {
        [self.delegate popoverSetRotateModeAuto:NO degrees:270];
    }
}
- (void)onSegOskModeChanged:(CaihongSegmentedBar *)sender {
    NSString *modeKey = (sender.selectedSegment == 1) ? @"floating" : @"docked";
    [self.delegate popoverSetOskLayoutMode:modeKey];
}
- (void)onTileKeepAwake:(id)sender { (void)sender; [self.delegate popoverToggleKeepAwake]; }
- (void)onTileOsk:(id)sender { (void)sender; [self.delegate popoverToggleOsk]; }
- (void)onTileReverseMouse:(id)sender { (void)sender; [self.delegate popoverToggleReverseMouse]; }
- (void)onTileReverseTrackpad:(id)sender { (void)sender; [self.delegate popoverToggleReverseTrackpad]; }
- (void)onToggleMacKeys:(id)sender { (void)sender; [self.delegate popoverToggleMacKeys]; }
- (void)onToggleOskFocus:(id)sender { (void)sender; [self.delegate popoverToggleOskFocusMode]; }
- (void)onToggleBetaChannel:(id)sender { (void)sender; [self.delegate popoverToggleBetaChannel]; }
- (void)onToggleAutoUpdateCheck:(id)sender { (void)sender; [self.delegate popoverToggleAutoUpdateCheck]; }
- (void)onCheckUpdates:(id)sender { (void)sender; [self.delegate popoverCheckUpdatesNow]; }
- (void)onOnlineUpgrade:(id)sender { (void)sender; [self.delegate popoverOnlineUpgradeNow]; }
- (void)onReinstallLatest:(id)sender { (void)sender; [self.delegate popoverReinstallLatestNow]; }
- (void)onShowUpdateWindow:(id)sender { (void)sender; [self.delegate popoverShowUpdateWindow]; }
- (void)onClearOtaState:(id)sender { (void)sender; [self.delegate popoverClearOtaState]; }
- (void)onRetryRollback:(id)sender { (void)sender; [self.delegate popoverRetryRollback]; }
- (void)onShowMaintenanceGuide:(id)sender { (void)sender; [self.delegate popoverShowMaintenanceGuide]; }
- (void)onExportDiagnostics:(id)sender { (void)sender; [self.delegate popoverExportDiagnostics]; }
- (void)onBootAndroid:(id)sender { (void)sender; [self.delegate popoverRestartToTarget:@"android"]; }
- (void)onBootMenu:(id)sender { (void)sender; [self.delegate popoverRestartToTarget:@"menu"]; }
- (void)onBootFastboot:(id)sender { (void)sender; [self.delegate popoverRestartToTarget:@"fastboot"]; }
- (void)onClearNextBoot:(id)sender { (void)sender; [self.delegate popoverClearNextBootTarget]; }
- (void)onShutdown:(id)sender { (void)sender; [self.delegate popoverRequestShutdown]; }

- (void)onTileTorch:(id)sender {
    (void)sender;
    int next = opd2404_torch_next_toggle_percent(_snap.torchPct, 50);
    [self.delegate popoverSetTorchPercent:next];
}

- (void)onTileNightShift:(id)sender {
    (void)sender;
    int next = (_snap.nightShiftKelvin > 0) ? 0 : 3800;
    [self.delegate popoverSetNightShiftKelvin:next];
}

- (void)onTileChargeLimit:(id)sender {
    (void)sender;
    int next = (_snap.chargeLimitPct < 100) ? 100 : 80;
    [self.delegate popoverSetChargeLimitPercent:next];
}

- (void)onSegPanelHzChanged:(CaihongSegmentedBar *)sender {
    static const int kPresets[] = { 0, 30, 60, 120, 144 };
    NSInteger idx = sender.selectedSegment;
    if (idx >= 0 && idx < 5) [self.delegate popoverSetPanelHz:kPresets[idx]];
}

- (void)onSegPanelMinChanged:(CaihongSegmentedBar *)sender {
    static const int kPresets[] = { 30, 60, 120 };
    NSInteger idx = sender.selectedSegment;
    if (idx >= 0 && idx < 3) [self.delegate popoverSetPanelAutoMinHz:kPresets[idx]];
}

- (void)onSegTorchChanged:(CaihongSegmentedBar *)sender {
    static const int kPresets[5] = { 0, 25, 50, 75, 100 };
    NSInteger idx = sender.selectedSegment;
    if (idx >= 0 && idx < 5) [self.delegate popoverSetTorchPercent:kPresets[idx]];
}

- (void)onSegNightShiftChanged:(CaihongSegmentedBar *)sender {
    static const int kPresets[4] = { 0, 4800, 3800, 3000 };
    NSInteger idx = sender.selectedSegment;
    if (idx >= 0 && idx < 4) [self.delegate popoverSetNightShiftKelvin:kPresets[idx]];
}

- (void)onSegChargeLimitChanged:(CaihongSegmentedBar *)sender {
    static const int kPresets[3] = { 80, 90, 100 };
    NSInteger idx = sender.selectedSegment;
    if (idx >= 0 && idx < 3) [self.delegate popoverSetChargeLimitPercent:kPresets[idx]];
}

- (void)onSegTouchModeChanged:(CaihongSegmentedBar *)sender {
    NSInteger idx = sender.selectedSegment;
    if (idx == 0 || idx == 1) [self.delegate popoverSetTouchMode:(int)idx];
}

- (void)onSegPogoPalmChanged:(CaihongSegmentedBar *)sender {
    static const int kPresets[3] = { 0, 300, 500 };
    NSInteger idx = sender.selectedSegment;
    if (idx >= 0 && idx < 3) [self.delegate popoverSetPogoPalmMs:kPresets[idx]];
}

- (void)onToggleTouchWake:(id)sender {
    (void)sender;
    [self.delegate popoverToggleTouchWake];
}

- (void)onSegPerfProfileChanged:(CaihongSegmentedBar *)sender {
    NSInteger idx = sender.selectedSegment;
    if (idx >= 0 && idx <= 2) [self.delegate popoverSetPerfProfile:(int)idx];
}

- (void)onSegAutoSleepChanged:(CaihongSegmentedBar *)sender {
    static const int kPresets[4] = { 0, 10, 30, 60 };
    NSInteger idx = sender.selectedSegment;
    if (idx >= 0 && idx < 4) [self.delegate popoverSetAutoSleepDelaySec:kPresets[idx]];
}

- (void)onCustomizeChanged:(id)sender {
    (void)sender;
    CaihongBarDisplayPrefs prefs = _ctrl.barPrefs;
    prefs.liveBarEnabled = (_chkLiveBar.state == NSControlStateValueOn);
    prefs.showPower = (_chkBarPower.state == NSControlStateValueOn);
    prefs.showTemp = (_chkBarTemp.state == NSControlStateValueOn);
    prefs.showCpu = (_chkBarCpu.state == NSControlStateValueOn);
    prefs.showMemory = (_chkBarMem.state == NSControlStateValueOn);
    prefs.showNetwork = (_chkBarNet.state == NSControlStateValueOn);
    prefs.netDualRow = (_chkBarNetDual.state == NSControlStateValueOn);

    static const double kRefSecs[4] = { 1.0, 2.0, 3.0, 5.0 };
    NSInteger rIdx = _segRefresh.selectedSegment;
    double sec = (rIdx >= 0 && rIdx < 4) ? kRefSecs[rIdx] : 2.0;

    BOOL expanded = _chkExpandDefault.state == NSControlStateValueOn;
    if (expanded != _ctrl.expandDetails) [self.delegate popoverSetExpandDetails:expanded];
    [self.delegate popoverUpdateBarPrefs:prefs refreshSec:sec];
}

@end

#endif /* OPD2404_CAIHONG_STATUS_POPOVER_H */
