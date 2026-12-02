/* ios_menu.m - the Recomp menu on iOS: the Android port's in-game menu (android/java/.../InGameMenu.java), in UIKit.
 *
 * iOS port (2026-11-30). Opened by the controller's guide (Home) button (ios_app.m) or the touch controls' EX button.
 * As on Android: a panel on the right, the game held and still visible on the left, so a change to the picture is seen at
 * once; the same settings, written to config/graphics.ini and config/controls.ini, the picture's ones read again at once
 * (gfx_options_reload_live, the game let run for a moment so the held picture is drawn again); a note when a changed
 * option needs the game started again; Resume, Restart, Exit (Restart and Exit take a second press).
 * Different on iOS: an app cannot start itself again, so Restart closes the app after any save (open it again); the
 * menu is driven by a controller too (up / down: the row, left / right: the value, A: choose, B or START: close) or
 * by touch; resolution_scale has "Screen" (the phone's own height: 2868 x 1320 on an iPhone 18 Pro Max).
 * The menu's text is English, as the Android port's. */
#import <UIKit/UIKit.h>
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "plat.h"
#include "ios_host.h"

#define PREVIEW_MS 150

/* ---------------------------------------------------------------- a .ini file: key = value lines, the rest kept */
typedef struct { char path[PLAT_MAX_PATH]; } Ini;
static void ini_path(Ini *i, const char *name) { snprintf(i->path, sizeof i->path, "%s/config/%s", plat_data_root(), name); }
static NSString *ini_get(Ini *i, const char *key, const char *def) {
    FILE *f = fopen(i->path, "r");
    char line[512], k[96], v[256];
    NSString *r = nil;
    while (f && fgets(line, sizeof line, f)) {
        if (line[0] == ';' || line[0] == '#') continue;
        if (sscanf(line, " %95[^= \t] = %255[^\r\n]", k, v) == 2 && !strcmp(k, key)) {
            char *e = v + strlen(v);
            while (e > v && (e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
            r = [NSString stringWithUTF8String:v];
        }
    }
    if (f) fclose(f);
    return r ?: [NSString stringWithUTF8String:def];
}
static void ini_set(Ini *i, const char *key, const char *val) {
    FILE *f = fopen(i->path, "r");
    char line[512], k[96];
    NSMutableString *out = [NSMutableString string];
    int done = 0;
    while (f && fgets(line, sizeof line, f)) {
        if (line[0] != ';' && line[0] != '#' && sscanf(line, " %95[^= \t] =", k) == 1 && !strcmp(k, key)) {
            [out appendFormat:@"%s = %s\n", key, val]; done = 1; continue;
        }
        [out appendString:[NSString stringWithUTF8String:line] ?: @""];
    }
    if (f) fclose(f);
    if (!done) [out appendFormat:@"%s = %s\n", key, val];
    [out writeToFile:[NSString stringWithUTF8String:i->path] atomically:YES encoding:NSUTF8StringEncoding error:nil];
}

/* ---------------------------------------------------------------- the rows */
typedef NS_ENUM(int, RowKind) { R_HEADER, R_CHOICE, R_SLIDER, R_NOTE, R_BUTTON };
@interface MenuRow : NSObject
@property RowKind kind;
@property(copy) NSString *label, *help;
@property int ini;                   /* 0 graphics.ini, 1 controls.ini */
@property const char *key;
@property(copy) NSArray<NSString *> *vals, *names;
@property(copy) NSString *def;
@property BOOL picture, restart;     /* picture: read again at once; restart: needs the game started again */
@property float lo, hi, step, mul;   /* slider: shown lo..hi, stored as shown * mul */
@property(copy) NSString *unit;
@property(copy) void (^action)(MenuRow *r);
@property UIView *view;
@property UILabel *value;
@end
@implementation MenuRow
@end

@interface RecompMenu : UIView
@end

static RecompMenu *g_menu;
static Ini g_gfx, g_ctl;
static NSArray<NSString *> *k_restart_keys;
static NSMutableDictionary<NSString *, NSString *> *g_started;      /* the restart keys' values when the game started */

@implementation RecompMenu {
    UIView *_panel;
    UIScrollView *_scroll;
    UIStackView *_stack;
    UILabel *_info, *_restartNote;
    NSMutableArray<MenuRow *> *_rows;
    int _focus;
    MenuRow *_armed;                 /* Restart / Exit waiting for the second press */
    NSTimer *_disarm, *_rehold;
    BOOL _leaving;
}

- (instancetype)initWithFrame:(CGRect)frame {
    if (!(self = [super initWithFrame:frame])) return nil;
    self.backgroundColor = [UIColor colorWithWhite:0 alpha:0.25];      /* the game stays visible */
    self.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    UITapGestureRecognizer *tap = [[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(tapOutside:)];
    tap.cancelsTouchesInView = NO;
    [self addGestureRecognizer:tap];
    CGFloat w = MIN(400, frame.size.width - 32);
    UIEdgeInsets safe = UIApplication.sharedApplication.connectedScenes.count ? ((UIWindowScene *)UIApplication.sharedApplication.connectedScenes.anyObject).windows.firstObject.safeAreaInsets : UIEdgeInsetsZero;
    _panel = [[UIView alloc] initWithFrame:CGRectMake(frame.size.width - w - safe.right, 0, w + safe.right, frame.size.height)];
    _panel.autoresizingMask = UIViewAutoresizingFlexibleLeftMargin | UIViewAutoresizingFlexibleHeight;
    _panel.backgroundColor = [UIColor colorWithRed:0.09 green:0.10 blue:0.13 alpha:0.97];
    _panel.layer.cornerRadius = 22;
    _panel.layer.maskedCorners = kCALayerMinXMinYCorner | kCALayerMinXMaxYCorner;
    [self addSubview:_panel];
    UILabel *title = [self label:@"Paused" size:26 bold:YES color:UIColor.whiteColor];
    _info = [self label:@"" size:12 bold:NO color:[UIColor colorWithWhite:0.65 alpha:1]];
    UIStackView *head = [[UIStackView alloc] initWithArrangedSubviews:@[title, _info]];
    head.axis = UILayoutConstraintAxisVertical; head.spacing = 2;
    _scroll = [UIScrollView new];
    _stack = [UIStackView new];
    _stack.axis = UILayoutConstraintAxisVertical; _stack.spacing = 4;
    [_scroll addSubview:_stack];
    _restartNote = [self label:@"One or more changed options need the game started again: iOS cannot restart an app, so \"Close to apply\" closes it (after the save); open it again from LiveContainer."
                          size:13 bold:YES color:[UIColor colorWithRed:0.96 green:0.65 blue:0.14 alpha:1]];
    _restartNote.numberOfLines = 0;
    UIStackView *col = [[UIStackView alloc] initWithArrangedSubviews:@[head, _scroll, _restartNote]];
    col.axis = UILayoutConstraintAxisVertical; col.spacing = 10;
    col.translatesAutoresizingMaskIntoConstraints = NO;
    _stack.translatesAutoresizingMaskIntoConstraints = NO;
    [_panel addSubview:col];
    [NSLayoutConstraint activateConstraints:@[
        [col.leadingAnchor constraintEqualToAnchor:_panel.leadingAnchor constant:20],
        [col.trailingAnchor constraintEqualToAnchor:_panel.trailingAnchor constant:-20 - safe.right],
        [col.topAnchor constraintEqualToAnchor:_panel.topAnchor constant:18],
        [col.bottomAnchor constraintEqualToAnchor:_panel.bottomAnchor constant:-14],
        [_stack.leadingAnchor constraintEqualToAnchor:_scroll.contentLayoutGuide.leadingAnchor],
        [_stack.trailingAnchor constraintEqualToAnchor:_scroll.contentLayoutGuide.trailingAnchor],
        [_stack.topAnchor constraintEqualToAnchor:_scroll.contentLayoutGuide.topAnchor],
        [_stack.bottomAnchor constraintEqualToAnchor:_scroll.contentLayoutGuide.bottomAnchor],
        [_stack.widthAnchor constraintEqualToAnchor:_scroll.frameLayoutGuide.widthAnchor],
    ]];
    [self build];
    return self;
}
- (UILabel *)label:(NSString *)t size:(CGFloat)s bold:(BOOL)b color:(UIColor *)c {
    UILabel *l = [UILabel new];
    l.text = t; l.textColor = c; l.font = b ? [UIFont boldSystemFontOfSize:s] : [UIFont systemFontOfSize:s];
    l.numberOfLines = 0;
    return l;
}
- (Ini *)ini:(MenuRow *)r { return r.ini ? &g_ctl : &g_gfx; }

/* ------------------------------------------------------------ the settings, as InGameMenu.build() */
- (MenuRow *)header:(NSString *)t { MenuRow *r = [MenuRow new]; r.kind = R_HEADER; r.label = t; return r; }
- (MenuRow *)note:(NSString *)t { MenuRow *r = [MenuRow new]; r.kind = R_NOTE; r.label = t; return r; }
- (MenuRow *)choice:(int)ini key:(const char *)k label:(NSString *)l vals:(NSArray *)v names:(NSArray *)n def:(NSString *)d picture:(BOOL)p restart:(BOOL)rs {
    MenuRow *r = [MenuRow new];
    r.kind = R_CHOICE; r.ini = ini; r.key = k; r.label = l; r.vals = v; r.names = n; r.def = d; r.picture = p; r.restart = rs;
    return r;
}
- (MenuRow *)toggle:(int)ini key:(const char *)k label:(NSString *)l def:(NSString *)d picture:(BOOL)p restart:(BOOL)rs {
    return [self choice:ini key:k label:l vals:@[@"off", @"on"] names:@[@"Off", @"On"] def:d picture:p restart:rs];
}
- (MenuRow *)slider:(int)ini key:(const char *)k label:(NSString *)l lo:(float)lo hi:(float)hi step:(float)st def:(NSString *)d unit:(NSString *)u mul:(float)m picture:(BOOL)p restart:(BOOL)rs {
    MenuRow *r = [MenuRow new];
    r.kind = R_SLIDER; r.ini = ini; r.key = k; r.label = l; r.lo = lo; r.hi = hi; r.step = st; r.def = d; r.unit = u; r.mul = m; r.picture = p; r.restart = rs;
    return r;
}
- (MenuRow *)button:(NSString *)t action:(void (^)(MenuRow *))a { MenuRow *r = [MenuRow new]; r.kind = R_BUTTON; r.label = t; r.action = a; return r; }

- (void)build {
    for (UIView *v in _stack.arrangedSubviews.copy) { [_stack removeArrangedSubview:v]; [v removeFromSuperview]; }
    _rows = [NSMutableArray array];
    NSString *up = ini_get(&g_gfx, "upscaling", "bilinear").lowercaseString;
    __weak RecompMenu *me = self;
    [_rows addObject:[self button:@"Resume" action:^(MenuRow *r) { (void)r; ios_menu_toggle(); }]];
    [_rows addObject:[self button:@"Close to apply" action:^(MenuRow *r) { [me twoPress:r go:^{ [me leave:YES]; }]; }]];
    [_rows addObject:[self button:@"Exit" action:^(MenuRow *r) { [me twoPress:r go:^{ [me leave:NO]; }]; }]];
    [_rows addObject:[self header:@"Graphics"]];
    [_rows addObject:[self choice:0 key:"console_mode" label:@"Console mode" vals:@[@"docked", @"handheld"] names:@[@"Docked", @"Handheld"] def:@"docked" picture:NO restart:YES]];
    [_rows addObject:[self toggle:0 key:"widescreen" label:@"Widescreen (fills the screen)" def:@"on" picture:NO restart:YES]];
    [_rows addObject:[self choice:0 key:"resolution_scale" label:@"Resolution" vals:@[@"screen", @"auto", @"1.00", @"0.75", @"0.50"]
                            names:@[@"Screen", @"Console", @"1x", @"0.75x", @"0.5x"] def:@"screen" picture:NO restart:YES]];
    [_rows addObject:[self note:@"Screen: the phone's own height (1320 lines on an iPhone 18 Pro Max), 1:1 with its pixels. Console: 1080p docked, 720p handheld. Lower it if the game cannot hold its frame rate."]];
    [_rows addObject:[self choice:0 key:"upscaling" label:@"Upscaler" vals:@[@"bilinear", @"bicubic", @"fsr", @"gsr"] names:@[@"Bilinear", @"Bicubic", @"FSR 1", @"GSR"] def:@"bilinear" picture:YES restart:NO]];
    if ([up isEqualToString:@"fsr"]) [_rows addObject:[self slider:0 key:"fsr_sharpness" label:@"FSR sharpness" lo:0 hi:100 step:5 def:@"90" unit:@"%" mul:1 picture:YES restart:NO]];
    else if ([up isEqualToString:@"gsr"]) [_rows addObject:[self slider:0 key:"gsr_sharpness" label:@"GSR sharpness" lo:0 hi:100 step:5 def:@"50" unit:@"%" mul:1 picture:YES restart:NO]];
    else [_rows addObject:[self slider:0 key:"sharpening" label:@"Sharpening" lo:0 hi:100 step:5 def:@"75" unit:@"%" mul:1 picture:YES restart:NO]];
    [_rows addObject:[self choice:0 key:"anti_aliasing" label:@"Anti-aliasing" vals:@[@"off", @"fxaa"] names:@[@"Off", @"FXAA"] def:@"fxaa" picture:YES restart:NO]];
    [_rows addObject:[self choice:0 key:"anisotropic_filtering" label:@"Anisotropic filtering" vals:@[@"game", @"2", @"4", @"8", @"16"] names:@[@"Game", @"2x", @"4x", @"8x", @"16x"] def:@"game" picture:NO restart:YES]];
    [_rows addObject:[self toggle:0 key:"steady_speed" label:@"Steady game speed" def:@"off" picture:YES restart:NO]];
    [_rows addObject:[self note:@"Keeps the game at normal speed when fps is below 60. Turn it on if you limit fps below 60."]];
    [_rows addObject:[self slider:0 key:"fps_cap" label:@"FPS limit" lo:20 hi:60 step:5 def:@"60" unit:@"" mul:1 picture:YES restart:NO]];
    [_rows addObject:[self choice:0 key:"frame_generation" label:@"Frame generation" vals:@[@"off", @"on", @"auto"] names:@[@"Off", @"On", @"Auto"] def:@"off" picture:YES restart:NO]];
    [_rows addObject:[self choice:0 key:"frame_generation_quality" label:@"Frame generation quality" vals:@[@"high", @"fast"] names:@[@"High", @"Fast"] def:@"high" picture:YES restart:NO]];
    [_rows addObject:[self note:@"Makes one extra frame after each real one: 60 on screen while the game runs at 30. Auto: on only while the game cannot hold 60."]];
    [_rows addObject:[self header:@"Performance overlay"]];
    struct { const char *k; NSString *l; const char *d; } ov[] = {
        {"fps_counter", @"FPS", "on"}, {"fps_average", @"Average FPS", "off"}, {"fps_low", @"1% low", "off"}, {"frame_time", @"Frame time", "off"},
        {"overlay_gpu", @"GPU time", "off"}, {"overlay_battery", @"Battery", "off"}, {"overlay_ram", @"Memory", "off"},
        {"overlay_thermal", @"Throttle dot", "off"}, {"overlay_graph", @"Frame graph", "off"}, {"overlay_driver", @"Graphics driver", "off"}};
    for (size_t i = 0; i < sizeof ov / sizeof ov[0]; i++) [_rows addObject:[self toggle:0 key:ov[i].k label:ov[i].l def:[NSString stringWithUTF8String:ov[i].d] picture:YES restart:NO]];
    [_rows addObject:[self slider:0 key:"fps_size" label:@"Overlay size" lo:50 hi:200 step:10 def:@"100" unit:@"%" mul:1 picture:YES restart:NO]];
    [_rows addObject:[self header:@"Controls"]];
    [_rows addObject:[self choice:1 key:"touch" label:@"Touch controls" vals:@[@"auto", @"on", @"off"] names:@[@"Auto", @"Always", @"Off"] def:@"auto" picture:NO restart:NO]];
    [_rows addObject:[self slider:1 key:"touch_opacity" label:@"Opacity" lo:10 hi:100 step:5 def:@"0.45" unit:@"%" mul:0.01f picture:NO restart:NO]];
    [_rows addObject:[self slider:1 key:"touch_scale" label:@"Size" lo:60 hi:160 step:5 def:@"1.0" unit:@"%" mul:0.01f picture:NO restart:NO]];
    [_rows addObject:[self slider:1 key:"camera_speed" label:@"Camera speed" lo:20 hi:400 step:10 def:@"1.0" unit:@"%" mul:0.01f picture:NO restart:NO]];
    [_rows addObject:[self choice:1 key:"touch_player" label:@"Touch is" vals:@[@"1", @"2"] names:@[@"Player 1", @"Player 2"] def:@"1" picture:NO restart:NO]];
    [_rows addObject:[self toggle:1 key:"rumble" label:@"Controller rumble" def:@"on" picture:NO restart:NO]];
    [_rows addObject:[self toggle:1 key:"motion" label:@"Phone motion sensors" def:@"on" picture:NO restart:NO]];
    for (MenuRow *r in _rows) [_stack addArrangedSubview:[self viewFor:r]];
    int info[5] = {0};
    nvn_vk_present_info(info);
    _info.text = info[0] > 0 && info[2] > 0 ? [NSString stringWithFormat:@"Game picture %dx%d → %dx%d on screen", info[0], info[1], info[2], info[3]] : @"";
    [self noteRestart];
    if (_focus >= (int)_rows.count || ![self focusable:_rows[_focus]]) _focus = 0;
    [self showFocus];
}
- (BOOL)focusable:(MenuRow *)r { return r.kind == R_CHOICE || r.kind == R_SLIDER || r.kind == R_BUTTON; }
- (NSString *)valueText:(MenuRow *)r {
    NSString *cur = ini_get([self ini:r], r.key, r.def.UTF8String);
    if (r.kind == R_CHOICE) {
        for (NSUInteger i = 0; i < r.vals.count; i++) if ([r.vals[i] caseInsensitiveCompare:cur] == NSOrderedSame) return r.names[i];
        return cur;
    }
    float v = cur.floatValue / r.mul;
    return [NSString stringWithFormat:@"%d%@", (int)lroundf(v), r.unit];
}
- (UIView *)viewFor:(MenuRow *)r {
    if (r.kind == R_HEADER) {
        UILabel *l = [self label:r.label size:17 bold:YES color:[UIColor colorWithRed:0.45 green:0.75 blue:1 alpha:1]];
        UIView *v = [UIView new];
        l.translatesAutoresizingMaskIntoConstraints = NO;
        [v addSubview:l];
        [NSLayoutConstraint activateConstraints:@[[l.leadingAnchor constraintEqualToAnchor:v.leadingAnchor], [l.trailingAnchor constraintEqualToAnchor:v.trailingAnchor],
                                                  [l.topAnchor constraintEqualToAnchor:v.topAnchor constant:14], [l.bottomAnchor constraintEqualToAnchor:v.bottomAnchor constant:-2]]];
        r.view = v;
        return v;
    }
    if (r.kind == R_NOTE) { UILabel *l = [self label:r.label size:12 bold:NO color:[UIColor colorWithWhite:0.6 alpha:1]]; r.view = l; return l; }
    UIView *v = [UIView new];
    v.layer.cornerRadius = 10;
    UILabel *name = [self label:r.label size:15 bold:r.kind == R_BUTTON color:UIColor.whiteColor];
    name.translatesAutoresizingMaskIntoConstraints = NO;
    [v addSubview:name];
    UILabel *val = nil;
    if (r.kind != R_BUTTON) {
        val = [self label:[self valueText:r] size:15 bold:YES color:[UIColor colorWithRed:0.45 green:0.75 blue:1 alpha:1]];
        val.textAlignment = NSTextAlignmentRight;
        val.translatesAutoresizingMaskIntoConstraints = NO;
        [val setContentCompressionResistancePriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
        [v addSubview:val];
        [NSLayoutConstraint activateConstraints:@[[val.trailingAnchor constraintEqualToAnchor:v.trailingAnchor constant:-10], [val.centerYAnchor constraintEqualToAnchor:v.centerYAnchor],
                                                  [name.trailingAnchor constraintLessThanOrEqualToAnchor:val.leadingAnchor constant:-8]]];
    } else {
        v.backgroundColor = [r.label isEqualToString:@"Exit"] ? [UIColor colorWithRed:0.75 green:0.22 blue:0.22 alpha:1]
                          : [r.label isEqualToString:@"Resume"] ? [UIColor colorWithRed:0.18 green:0.45 blue:0.85 alpha:1] : [UIColor colorWithWhite:0.22 alpha:1];
        [name.trailingAnchor constraintLessThanOrEqualToAnchor:v.trailingAnchor constant:-10].active = YES;
    }
    [NSLayoutConstraint activateConstraints:@[[name.leadingAnchor constraintEqualToAnchor:v.leadingAnchor constant:10], [name.topAnchor constraintEqualToAnchor:v.topAnchor constant:11],
                                              [name.bottomAnchor constraintEqualToAnchor:v.bottomAnchor constant:-11]]];
    UITapGestureRecognizer *tap = [[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(tapRow:)];
    [v addGestureRecognizer:tap];
    r.view = v; r.value = val;
    return v;
}
- (void)showFocus {
    for (int i = 0; i < (int)_rows.count; i++) {
        MenuRow *r = _rows[i];
        if (![self focusable:r] || r.kind == R_BUTTON) { if ([self focusable:r]) r.view.layer.borderWidth = i == _focus ? 2 : 0; r.view.layer.borderColor = UIColor.whiteColor.CGColor; continue; }
        r.view.backgroundColor = i == _focus ? [UIColor colorWithWhite:1 alpha:0.12] : UIColor.clearColor;
    }
    if (_focus < (int)_rows.count) [_scroll scrollRectToVisible:[_scroll convertRect:_rows[_focus].view.bounds fromView:_rows[_focus].view] animated:YES];
}
- (void)noteRestart {
    BOOL need = NO;
    for (NSString *k in k_restart_keys) need |= ![ini_get(&g_gfx, k.UTF8String, "") isEqualToString:g_started[k] ?: @""];
    _restartNote.hidden = !need;
}

/* ------------------------------------------------------------ changing a value */
- (void)change:(MenuRow *)r by:(int)d {
    Ini *ini = [self ini:r];
    NSString *cur = ini_get(ini, r.key, r.def.UTF8String);
    char out[64];
    if (r.kind == R_CHOICE) {
        NSInteger i = 0;
        for (NSUInteger k = 0; k < r.vals.count; k++) if ([r.vals[k] caseInsensitiveCompare:cur] == NSOrderedSame) i = (NSInteger)k;
        i = (i + d + (NSInteger)r.vals.count) % (NSInteger)r.vals.count;
        snprintf(out, sizeof out, "%s", r.vals[i].UTF8String);
    } else if (r.kind == R_SLIDER) {
        float v = cur.floatValue / r.mul + d * r.step;
        v = v < r.lo ? r.lo : v > r.hi ? r.hi : v;
        if (r.mul != 1) snprintf(out, sizeof out, "%.2f", v * r.mul); else snprintf(out, sizeof out, "%d", (int)lroundf(v));
    } else return;
    ini_set(ini, r.key, out);
    printf("menu: %s = %s\n", r.key, out);
    if (r.picture) [self applyPicture];
    if (!strcmp(r.key, "upscaling")) { [self build]; return; }      /* the sharpness row follows the upscaler */
    r.value.text = [self valueText:r];
    [self noteRestart];
}
/* graphics.ini changed: read again at once, the game let run for a moment so the held picture shows the change */
- (void)applyPicture {
    gfx_options_reload_live();
    display_menu_hold(0);
    [_rehold invalidate];
    _rehold = [NSTimer scheduledTimerWithTimeInterval:PREVIEW_MS / 1000.0 repeats:NO block:^(NSTimer *t) { (void)t; if (g_menu) display_menu_hold(1); }];
}
- (void)twoPress:(MenuRow *)r go:(void (^)(void))go {
    if (_leaving) return;
    if (_armed == r) { [_disarm invalidate]; _armed = nil; go(); return; }
    _armed = r;
    ((UILabel *)r.view.subviews.firstObject).text = @"Again?";
    [_disarm invalidate];
    __weak RecompMenu *me = self;
    _disarm = [NSTimer scheduledTimerWithTimeInterval:3 repeats:NO block:^(NSTimer *t) { (void)t; RecompMenu *m = me; if (m) [m disarm]; }];
}
- (void)disarm { if (_armed) { ((UILabel *)_armed.view.subviews.firstObject).text = _armed.label; _armed = nil; } }
- (void)leave:(BOOL)restart {
    _leaving = YES;
    _info.text = restart ? @"Closing after any save: open the app again to start the game again." : @"Leaving after any save…";
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ ios_request_quit(); });
}
- (void)activate:(MenuRow *)r {
    if (r.kind == R_BUTTON) r.action(r);
    else [self change:r by:1];
}
- (void)tapRow:(UITapGestureRecognizer *)g {
    for (int i = 0; i < (int)_rows.count; i++) if (_rows[i].view == g.view) { _focus = i; [self showFocus]; [self activate:_rows[i]]; return; }
}
- (void)tapOutside:(UITapGestureRecognizer *)g {
    if (!CGRectContainsPoint(_panel.frame, [g locationInView:self])) ios_menu_toggle();
}
- (void)nav:(int)dx dy:(int)dy ok:(int)ok back:(int)back {
    if (back) { ios_menu_toggle(); return; }
    if (dy) {
        int n = (int)_rows.count, i = _focus;
        for (int k = 0; k < n; k++) { i = (i + dy + n) % n; if ([self focusable:_rows[i]]) break; }
        _focus = i;
        [self showFocus];
    }
    if (dx && _focus < (int)_rows.count && _rows[_focus].kind != R_BUTTON) [self change:_rows[_focus] by:dx];
    if (ok && _focus < (int)_rows.count) [self activate:_rows[_focus]];
}
@end

/* ---------------------------------------------------------------- ios_host.h */
int ios_menu_open(void) { return g_menu != nil; }
void ios_menu_toggle(void) {
    if (g_menu) {
        [g_menu removeFromSuperview];
        g_menu = nil;
        display_menu_hold(0);
        printf("menu: closed\n");
        return;
    }
    if (!k_restart_keys) {
        ini_path(&g_gfx, "graphics.ini");
        ini_path(&g_ctl, "controls.ini");
        k_restart_keys = @[@"resolution_scale", @"console_mode", @"anisotropic_filtering", @"widescreen"];
        g_started = [NSMutableDictionary dictionary];
        for (NSString *k in k_restart_keys) g_started[k] = ini_get(&g_gfx, k.UTF8String, "");      /* made at the first opening: the values the game started with */
    }
    UIWindowScene *sc = (UIWindowScene *)UIApplication.sharedApplication.connectedScenes.anyObject;
    UIView *root = [sc isKindOfClass:UIWindowScene.class] ? sc.windows.firstObject.rootViewController.view : nil;
    if (!root) return;
    display_menu_hold(1);
    g_menu = [[RecompMenu alloc] initWithFrame:root.bounds];
    [root addSubview:g_menu];
    printf("menu: open (the game is held)\n");
}
void ios_menu_nav(int dx, int dy, int ok, int back) { if (g_menu) [g_menu nav:dx dy:dy ok:ok back:back]; }
int ios_pad_menu_button(uint32_t id, int button, int down) {
    (void)id;
    if (!g_menu || !down) return g_menu != nil;
    switch (button) {
    case SDL_GAMEPAD_BUTTON_DPAD_UP: ios_menu_nav(0, -1, 0, 0); break;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: ios_menu_nav(0, 1, 0, 0); break;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: ios_menu_nav(-1, 0, 0, 0); break;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: ios_menu_nav(1, 0, 0, 0); break;
    case SDL_GAMEPAD_BUTTON_SOUTH: ios_menu_nav(0, 0, 1, 0); break;       /* the confirm button of iOS controllers (A on a Backbone) */
    case SDL_GAMEPAD_BUTTON_EAST: case SDL_GAMEPAD_BUTTON_START: ios_menu_nav(0, 0, 0, 1); break;
    default: break;
    }
    return 1;
}
