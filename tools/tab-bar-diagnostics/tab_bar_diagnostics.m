// License: GPLv3. Loaded by the diagnostic kitten on Silkie's AppKit thread.
#import <AppKit/AppKit.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static NSMutableDictionary *latest;
static NSTimeInterval started;

static id rect(NSRect r) {
    return @[@(r.origin.x), @(r.origin.y), @(r.size.width), @(r.size.height)];
}

static id group_state(NSWindow *w) {
    NSWindowTabGroup *g = w.tabGroup;
    return @{
        @"window": @(w.windowNumber), @"selected": @(g.selectedWindow.windowNumber),
        @"members": @(g.windows.count), @"tab_bar_visible": @(g.tabBarVisible),
        @"overview": @(g.overviewVisible), @"fullscreen": @((w.styleMask & NSWindowStyleMaskFullScreen) != 0)
    };
}

void silkie_tab_diagnostics_start(void) {
    if (latest) return;
    latest = [NSMutableDictionary new];
    started = [NSProcessInfo processInfo].systemUptime;
    // Keep the most recent observation of each kind, including the click before AppKit handles it.
    // No timer, event stream on disk, or terminal input is needed.
    [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskLeftMouseDown handler:^NSEvent *(NSEvent *e) {
        NSWindow *w = e.window;
        NSView *root = w.contentView.superview;
        NSPoint point = root.superview ? [root.superview convertPoint:e.locationInWindow fromView:nil] : e.locationInWindow;
        NSView *hit = [root hitTest:point];
        latest[@"left_mouse_down"] = @{
            @"uptime_s": @(e.timestamp), @"event_window": group_state(w),
            @"window_class": NSStringFromClass(w.class) ?: @"", @"hit_view_class": NSStringFromClass(hit.class) ?: @"",
            @"click_count": @(e.clickCount), @"point_in_window": @[@(e.locationInWindow.x), @(e.locationInWindow.y)],
            @"key_window": @(NSApp.keyWindow.windowNumber)
        };
        return e;
    }];
    for (NSString *name in @[NSWindowDidBecomeKeyNotification, NSWindowDidResignKeyNotification,
            NSWindowDidEnterFullScreenNotification, NSWindowDidExitFullScreenNotification,
            NSWindowDidResizeNotification, NSWindowDidChangeOcclusionStateNotification]) {
        [[NSNotificationCenter defaultCenter] addObserverForName:name object:nil queue:nil usingBlock:^(NSNotification *n) {
            NSWindow *w = n.object;
            if (![w isKindOfClass:NSWindow.class] || !NSThread.isMainThread) return;
            latest[name] = @{@"uptime_s": @(NSProcessInfo.processInfo.systemUptime), @"state": group_state(w),
                @"frame": rect(w.frame), @"occlusion_visible": @((w.occlusionState & NSWindowOcclusionStateVisible) != 0)};
        }];
    }
}

// AppKit can host the full-screen tab bar in a separate window. Observe the view if present.
// The public tab group's visibility flag is reported independently of this class-name probe.
static void find_tab_bars(NSView *view, NSMutableArray *bars) {
    if (!view) return;
    if ([NSStringFromClass(view.class) isEqualToString:@"NSTabBar"]) {
        NSRect visible = [view convertRect:view.visibleRect toView:nil];
        [bars addObject:@{@"hidden": @(view.hiddenOrHasHiddenAncestor), @"alpha": @(view.alphaValue),
            @"frame_on_screen": rect([view.window convertRectToScreen:[view convertRect:view.bounds toView:nil]]),
            @"visible_rect_on_screen": rect([view.window convertRectToScreen:visible])}];
        return;
    }
    for (NSView *child in view.subviews) find_tab_bars(child, bars);
}

static NSDictionary *native_snapshot(void) {
    NSMutableArray *windows = [NSMutableArray array], *groups = [NSMutableArray array], *screens = [NSMutableArray array];
    NSMutableSet *seen = [NSMutableSet set];
    for (NSScreen *s in NSScreen.screens) {
        [screens addObject:@{@"display": s.deviceDescription[@"NSScreenNumber"] ?: NSNull.null,
            @"frame": rect(s.frame), @"usable_frame": rect(s.visibleFrame), @"scale": @(s.backingScaleFactor)}];
    }
    for (NSWindow *w in NSApp.windows) {
        NSMutableArray *bars = [NSMutableArray array];
        find_tab_bars(w.contentView.superview, bars);
        NSWindowTabGroup *g = w.tabGroup;
        if (g && ![seen containsObject:g]) {
            [seen addObject:g];
            [groups addObject:@{@"members": [g.windows valueForKey:@"windowNumber"], @"selected": @(g.selectedWindow.windowNumber),
                @"tab_bar_visible": @(g.tabBarVisible), @"overview": @(g.overviewVisible)}];
        }
        [windows addObject:@{@"window": @(w.windowNumber), @"class": NSStringFromClass(w.class),
            @"display": w.screen.deviceDescription[@"NSScreenNumber"] ?: NSNull.null, @"frame": rect(w.frame),
            @"content_frame_on_screen": rect([w convertRectToScreen:[w.contentView convertRect:w.contentView.bounds toView:nil]]),
            @"zoomed": @(w.zoomed), @"fullscreen": @((w.styleMask & NSWindowStyleMaskFullScreen) != 0),
            @"style_mask": @(w.styleMask), @"level": @(w.level), @"visible": @(w.visible),
            @"on_active_space": @(w.onActiveSpace), @"miniaturized": @(w.miniaturized),
            @"occlusion_visible": @((w.occlusionState & NSWindowOcclusionStateVisible) != 0), @"tab_bar_views": bars}];
    }
    // Window server order, front to back. Read only geometry and IDs from our own on-screen windows.
    NSArray *stack = CFBridgingRelease(CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly, kCGNullWindowID));
    NSMutableArray *onscreen = [NSMutableArray array];
    for (NSDictionary *w in stack) {
        if ([w[(id)kCGWindowOwnerPID] intValue] == getpid()) {
            [onscreen addObject:@{@"window": w[(id)kCGWindowNumber], @"layer": w[(id)kCGWindowLayer],
                @"alpha": w[(id)kCGWindowAlpha] ?: NSNull.null, @"bounds": w[(id)kCGWindowBounds]}];
        }
    }
    return @{@"bundle_build": [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleVersion"] ?: NSNull.null,
        @"capture_uptime_s": @(NSProcessInfo.processInfo.systemUptime), @"observers_started_uptime_s": latest ? @(started) : NSNull.null,
        @"latest_events": latest ?: @{}, @"key_window": @(NSApp.keyWindow.windowNumber), @"main_window": @(NSApp.mainWindow.windowNumber),
        @"application_active": @(NSApp.active), @"presentation_options": @(NSApp.currentSystemPresentationOptions),
        @"screens": screens, @"groups": groups, @"windows": windows, @"onscreen_front_to_back": stack ? onscreen : NSNull.null};
}

char *silkie_tab_diagnostics_json(void) {
    @autoreleasepool {
        NSData *data = [NSJSONSerialization dataWithJSONObject:native_snapshot() options:0 error:nil];
        if (!data) return NULL;
        return strdup([[[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] UTF8String]);
    }
}

void silkie_tab_diagnostics_free(void *report) { free(report); }
