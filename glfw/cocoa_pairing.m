/*
 * Copyright (C) 2026 Silkie contributors
 * Distributed under the terms of the GPL3 license.
 */

#include "internal.h"
#include <IOKit/hid/IOHIDUsageTables.h>
#include <math.h>

@interface PairMouse : NSObject
@property(nonatomic) IOHIDDeviceRef device;
@property(nonatomic) uint64_t number, participant, capture;
@property(nonatomic) NSPoint position, preview;
@property(nonatomic) unsigned buttons, delivered;
@property(nonatomic) bool located, relative, unused;
@end

@implementation PairMouse
- (void)dealloc {
    if (_device) CFRelease(_device);
    [super dealloc];
}
@end

@interface PairPointerView : NSView
@end

@interface InputTrialPanel : NSPanel <NSWindowDelegate>
- (void)refreshDevices;
- (void)updateSelection:(id)sender;
- (void)pairSelected:(id)sender;
- (void)unpairSelected:(id)sender;
@end

static NSMutableArray<PairMouse *> *mice;
static uint64_t next_mouse;
static PairMouse *observed_mouse, *drag_owner, *dispatch_mouse;
static _GLFWwindow *pointer_window;
static NSWindow *pointer_overlay;
static InputTrialPanel *trial_panel;
static NSPopUpButton *keyboard_picker, *mouse_picker;
static NSButton *unused_keyboard_checkbox, *unused_mouse_checkbox, *pair_button, *unpair_button;
static NSTextField *pairing_status;
static NSView *trial_view;
static NSMutableDictionary<NSNumber *, NSMutableIndexSet *> *keyboard_activity;
static NSMutableDictionary<NSNumber *, NSNumber *> *trial_tablets;
static uint64_t observed_keyboard, observed_tablet, observed_tool;
static NSPoint tablet_point;
static CGFloat tablet_pressure;
static bool tablet_present, suspending_pointers;
static GLFWpairpointerpanefun pane_callback;
static GLFWpairmousefun mouse_callback;
static NSMutableDictionary<NSNumber *, NSNumber *> *tablet_participants;
static NSButton *pair_tablet;

GLFWAPI void
glfwCocoaSetPairMouseCallback(GLFWpairmousefun callback) {
    mouse_callback = callback;
}

uint64_t
_glfwCocoaTabletParticipant(uint64_t tablet) {
    return [tablet_participants[@(tablet)] unsignedLongLongValue];
}

static double
move_axis(double position, double delta, double lower, double upper) {
    return fmax(lower, fmin(upper, position + delta));
}

static NSColor *
pointer_color(const PairMouse *mouse) {
    uint64_t n = mouse.participant ? mouse.participant : mouse.number;
    return [NSColor colorWithCalibratedHue:fmod(n * 0.61803398875, 1.0) saturation:0.7 brightness:1.0 alpha:1.0];
}

static void
draw_arrow(const PairMouse *mouse, NSPoint pos) {
    NSBezierPath *shape = [NSBezierPath bezierPath];
    [shape moveToPoint:pos];
    [shape lineToPoint:NSMakePoint(pos.x + 4, pos.y + 18)];
    [shape lineToPoint:NSMakePoint(pos.x + 9, pos.y + 13)];
    [shape lineToPoint:NSMakePoint(pos.x + 14, pos.y + 19)];
    [shape lineToPoint:NSMakePoint(pos.x + 17, pos.y + 17)];
    [shape lineToPoint:NSMakePoint(pos.x + 12, pos.y + 10)];
    [shape lineToPoint:NSMakePoint(pos.x + 18, pos.y + 9)];
    [shape closePath];
    [pointer_color(mouse) setFill];
    [shape fill];
    [NSColor.blackColor setStroke];
    shape.lineWidth = 1.5;
    [shape stroke];
}

static NSDictionary *
pointer_label_attributes(void) {
    return @{NSFontAttributeName: [NSFont monospacedDigitSystemFontOfSize:11 weight:NSFontWeightSemibold],
             NSForegroundColorAttributeName: NSColor.whiteColor, NSBackgroundColorAttributeName: NSColor.blackColor};
}

static NSString *
pointer_label(const PairMouse *mouse) {
    return [NSString stringWithFormat:@"%@%llu", mouse.participant ? @"K" : @"M",
        (unsigned long long)(mouse.participant ? mouse.participant : mouse.number)];
}

static NSRect
pointer_drawing_bounds(const PairMouse *mouse) {
    const NSSize label = [pointer_label(mouse) sizeWithAttributes:pointer_label_attributes()];
    return NSMakeRect(mouse.position.x - 2, mouse.position.y - 2, 22 + label.width, 23);
}

@implementation PairPointerView
- (BOOL)isFlipped { return YES; }
- (NSView *)hitTest:(NSPoint)point UNUSED { return nil; }
- (void)drawRect:(NSRect)dirtyRect {
    [NSColor.clearColor setFill];
    NSRectFillUsingOperation(dirtyRect, NSCompositingOperationCopy);
    for (PairMouse *mouse in mice) {
        if (!mouse.located || mouse.unused || !NSIntersectsRect(dirtyRect, pointer_drawing_bounds(mouse))) continue;
        draw_arrow(mouse, mouse.position);
        [pointer_label(mouse) drawAtPoint:NSMakePoint(mouse.position.x + 18, mouse.position.y + 4) withAttributes:pointer_label_attributes()];
    }
}
@end

static _GLFWwindow *
fullscreen_window(void) {
    if (!_glfw.ns.pairProgrammingEnabled || !NSApp.active || _glfwCocoaInputTrialVisible() || IsSecureEventInputEnabled()) return NULL;
    NSWindow *key = NSApp.keyWindow;
    if (!key || key.attachedSheet || [key.firstResponder isKindOfClass:[NSText class]]) return NULL;
    for (_GLFWwindow *window = _glfw.windowListHead; window; window = window->next) {
        if (window->ns.object == key && !window->ns.in_fullscreen_transition && window->cursorMode != GLFW_CURSOR_DISABLED &&
            (window->ns.in_traditional_fullscreen || (key.styleMask & NSWindowStyleMaskFullScreen))) return window;
    }
    return NULL;
}

bool
_glfwCocoaPairPointersEligible(void) {
    return fullscreen_window() != NULL;
}

static bool
has_usable_mouse(void) {
    for (PairMouse *mouse in mice) if (mouse.relative && !mouse.unused) return true;
    return false;
}

static NSRect
pointer_frame(_GLFWwindow *window) {
    NSView *view = window->ns.view;
    return [window->ns.object convertRectToScreen:[view convertRect:view.bounds toView:nil]];
}

static void
position_mouse(PairMouse *mouse, _GLFWwindow *window, double dx, double dy) {
    NSSize size = [(NSView *)window->ns.view bounds].size;
    if (!mouse.located) {
        mouse.position = NSMakePoint(size.width / 2 + mouse.preview.x - 60, size.height / 2 + mouse.preview.y - 42);
        mouse.located = true;
    }
    mouse.position = NSMakePoint(move_axis(mouse.position.x, dx, 0, fmax(0, size.width - 1)),
                                move_axis(mouse.position.y, dy, 0, fmax(0, size.height - 1)));
}

bool
_glfwCocoaPairPointerPosition(_GLFWwindow *window, double *x, double *y) {
    if (window != pointer_window || !dispatch_mouse) return false;
    if (x) *x = dispatch_mouse.position.x;
    if (y) *y = dispatch_mouse.position.y;
    return true;
}

static void
release_mouse_buttons(PairMouse *mouse) {
    if (mouse.capture && mouse_callback && pointer_window) {
        for (int b = 0; b <= GLFW_MOUSE_BUTTON_LAST; b++) {
            if (!(mouse.buttons & (1u << b))) continue;
            mouse.buttons &= ~(1u << b);
            mouse_callback((GLFWwindow *)pointer_window, mouse.participant, mouse.capture, mouse.position.x,
                mouse.position.y, b, false, mouse.buttons, 0, 0, 0);
        }
        mouse.capture = 0;
    }
    if (pointer_window && mouse.delivered) {
        PairMouse *previous = dispatch_mouse;
        dispatch_mouse = mouse;
        _glfwInputCursorPos(pointer_window, mouse.position.x, mouse.position.y);
        const unsigned released = mouse.delivered;
        mouse.delivered = 0;
        const int mods = _glfwCocoaTranslateModifierFlags(_glfwCocoaPairPointerFlags(mouse.participant));
        for (int i = 0; i <= GLFW_MOUSE_BUTTON_LAST && pointer_window; i++) {
            if (released & (1u << i)) _glfwInputMouseClick(pointer_window, i, GLFW_RELEASE, mods);
        }
        dispatch_mouse = previous;
    }
}

void
_glfwCocoaSuspendPairPointers(void) {
    if (!pointer_window || suspending_pointers) return;
    suspending_pointers = true;
    // Clear the overlay before sending synthetic releases that can invoke application callbacks.
    if (pointer_overlay) {
        [pointer_overlay.parentWindow removeChildWindow:pointer_overlay];
        [pointer_overlay orderOut:nil];
        [pointer_overlay release];
        pointer_overlay = nil;
    }
    CGAssociateMouseAndMouseCursorPosition(true);
    CGDisplayShowCursor(kCGNullDirectDisplay);
    PairMouse *owner = drag_owner;
    drag_owner = nil;
    release_mouse_buttons(owner);
    for (PairMouse *mouse in mice) {
        release_mouse_buttons(mouse);
        mouse.located = false;
        mouse.buttons = 0;
    }
    pointer_window = NULL;
    suspending_pointers = false;
}

void
_glfwCocoaSuspendPairPointerWindow(_GLFWwindow *window) {
    if (pointer_window == window) _glfwCocoaSuspendPairPointers();
}

void
_glfwCocoaUpdatePairPointers(void) {
    if (suspending_pointers) return;
    _GLFWwindow *window = fullscreen_window();
    if (pointer_window && pointer_window != window) _glfwCocoaSuspendPairPointers();
    if (!window || _glfwCocoaStartPairingHID(false)) return;
    if (!has_usable_mouse()) return;
    const NSRect frame = pointer_frame(window);
    if (!pointer_overlay) {
        if (CGAssociateMouseAndMouseCursorPosition(false) != kCGErrorSuccess) return;
        if (CGDisplayHideCursor(kCGNullDirectDisplay) != kCGErrorSuccess) {
            CGAssociateMouseAndMouseCursorPosition(true);
            return;
        }
        pointer_window = window;
        NSSize size = [(NSView *)window->ns.view bounds].size;
        _glfwPlatformSetCursorPos(window, size.width / 2, size.height / 2);
        pointer_overlay = [[NSWindow alloc] initWithContentRect:frame styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
        pointer_overlay.opaque = NO;
        pointer_overlay.backgroundColor = NSColor.clearColor;
        pointer_overlay.hasShadow = NO;
        pointer_overlay.ignoresMouseEvents = YES;
        pointer_overlay.collectionBehavior = NSWindowCollectionBehaviorFullScreenAuxiliary | NSWindowCollectionBehaviorIgnoresCycle;
        PairPointerView *view = [[PairPointerView alloc] initWithFrame:NSMakeRect(0, 0, frame.size.width, frame.size.height)];
        pointer_overlay.contentView = view;
        [view release];
        [window->ns.object addChildWindow:pointer_overlay ordered:NSWindowAbove];
    } else if (!NSEqualRects(pointer_overlay.frame, frame)) {
        [pointer_overlay setFrame:frame display:NO];
    } else return;
    for (PairMouse *mouse in mice) if (mouse.relative && !mouse.unused) position_mouse(mouse, window, 0, 0);
    pointer_overlay.contentView.needsDisplay = YES;
}

static void
deliver_pointer(PairMouse *mouse, int button, bool down, double scroll_x, double scroll_y) {
    _GLFWwindow *window = pointer_window;
    if (!window || !pointer_overlay || mouse.unused) return;
    const int mods = _glfwCocoaTranslateModifierFlags(_glfwCocoaPairPointerFlags(mouse.participant));
    if (mouse_callback && mouse.participant && !mouse.delivered) {
        const uint64_t capture = mouse.capture;
        const uint64_t target = mouse_callback((GLFWwindow *)window, mouse.participant, capture, mouse.position.x,
            mouse.position.y, button, down, mouse.buttons, mods, scroll_x, scroll_y);
        if (capture || target) {
            mouse.capture = mouse.buttons ? (capture ? capture : target) : 0;
            return;
        }
    }
    if (drag_owner && drag_owner != mouse) return;
    PairMouse *previous = dispatch_mouse;
    dispatch_mouse = mouse;
    _glfwInputCursorPos(window, mouse.position.x, mouse.position.y);
    if (pointer_window == window && button >= 0) {
        const unsigned flag = 1u << button;
        if (down && !(mouse.delivered & flag)) {
            drag_owner = mouse;
            mouse.delivered |= flag;
            if (button == GLFW_MOUSE_BUTTON_LEFT && mouse.participant && pane_callback)
                pane_callback((GLFWwindow *)window, mouse.participant);
            if (pointer_window == window) _glfwInputMouseClick(window, button, GLFW_PRESS, mods);
        } else if (!down && (mouse.delivered & flag)) {
            mouse.delivered &= ~flag;
            if (!mouse.delivered) drag_owner = nil;
            _glfwInputMouseClick(window, button, GLFW_RELEASE, mods);
        }
    } else if (pointer_window == window && (scroll_x != 0 || scroll_y != 0)) {
        GLFWScrollEvent event = {.participant = mouse.participant, .x_offset = scroll_x, .y_offset = scroll_y, .unscaled = {scroll_x, scroll_y},
            .offset_type = GLFW_SCROLL_OFFSET_LINES, .keyboard_modifiers = mods};
        _glfwInputScroll(window, &event);
    }
    dispatch_mouse = previous;
}

void
_glfwCocoaPairingMouseValue(IOHIDDeviceRef device, IOHIDElementRef element, CFIndex value) {
    const bool trial = _glfwCocoaInputTrialHasFocus();
    _GLFWwindow *window = trial ? NULL : fullscreen_window();
    if (!trial && !window) return;
    const uint32_t usage = IOHIDElementGetUsage(element);
    const uint32_t page = IOHIDElementGetUsagePage(element);
    const bool motion = page == kHIDPage_GenericDesktop && (usage == kHIDUsage_GD_X || usage == kHIDUsage_GD_Y) && IOHIDElementIsRelative(element);
    const bool wheel = page == kHIDPage_GenericDesktop && usage == kHIDUsage_GD_Wheel;
    const bool pan = page == kHIDPage_Consumer && usage == kHIDUsage_Csmr_ACPan;
    if (!motion && !wheel && !pan && !(page == kHIDPage_Button && usage && usage <= GLFW_MOUSE_BUTTON_LAST + 1)) return;
    PairMouse *mouse = nil;
    for (PairMouse *item in mice) {
        if (CFEqual(item.device, device)) { mouse = item; break; }
    }
    if (!mouse) {
        if (!motion && (!trial || !value)) return;
        if (next_mouse == UINT64_MAX) { _glfwInputError(GLFW_PLATFORM_ERROR, "Cocoa: mouse IDs exhausted"); return; }
        if (!mice) mice = [[NSMutableArray alloc] init];
        mouse = [[PairMouse alloc] init];
        mouse.device = (IOHIDDeviceRef)CFRetain(device);
        mouse.number = ++next_mouse;
        mouse.preview = NSMakePoint(60, 42);
        [mice addObject:mouse];
        [mouse release];
        [trial_panel refreshDevices];
    }
    if (motion) mouse.relative = true;
    if (!trial && (!mouse.relative || mouse.unused)) return;
    // HID usages 2 and 3 denote the right and middle buttons in that order, as GLFW does.
    const int button = page == kHIDPage_Button ? (int)usage - 1 : -1;
    if (button >= 0) {
        if (value) mouse.buttons |= 1u << button;
        else mouse.buttons &= ~(1u << button);
    }
    const double dx = motion && usage == kHIDUsage_GD_X ? (double)value : 0;
    const double dy = motion && usage == kHIDUsage_GD_Y ? (double)value : 0;
    if (trial) {
        mouse.preview = NSMakePoint(move_axis(mouse.preview.x, dx, 0, 122), move_axis(mouse.preview.y, dy, 0, 84));
        observed_mouse = mouse;
        trial_view.needsDisplay = YES;
    } else {
        _glfwCocoaUpdatePairPointers();
        if (!pointer_overlay) return;
        if (mouse.located && motion) [pointer_overlay.contentView setNeedsDisplayInRect:pointer_drawing_bounds(mouse)];
        position_mouse(mouse, window, dx, dy);
        if (motion) [pointer_overlay.contentView setNeedsDisplayInRect:pointer_drawing_bounds(mouse)];
        deliver_pointer(mouse, button, value != 0, pan ? (double)value : 0, wheel ? (double)value : 0);
    }
}

void
_glfwCocoaUnpairKeyboard(uint64_t participant) {
    if (!participant) return;
    for (NSNumber *tablet in [tablet_participants allKeysForObject:@(participant)])
        [tablet_participants removeObjectForKey:tablet];
    for (PairMouse *mouse in mice) {
        if (mouse.participant == participant) {
            release_mouse_buttons(mouse);
            mouse.participant = 0;
            break;
        }
    }
}

void
_glfwCocoaPairingDeviceRemoved(IOHIDDeviceRef device, uint64_t participant) {
    if (participant) [keyboard_activity removeObjectForKey:@(participant)];
    if (observed_keyboard == participant) observed_keyboard = 0;
    _glfwCocoaUnpairKeyboard(participant);
    for (NSUInteger i = 0; i < mice.count; i++) {
        PairMouse *mouse = mice[i];
        if (!CFEqual(mouse.device, device)) continue;
        if (observed_mouse == mouse) observed_mouse = nil;
        if (drag_owner == mouse) drag_owner = nil;
        release_mouse_buttons(mouse);
        [mice removeObjectAtIndex:i];
        break;
    }
    if (!has_usable_mouse()) _glfwCocoaSuspendPairPointers();
    pointer_overlay.contentView.needsDisplay = YES;
    [trial_panel refreshDevices];
}

GLFWAPI void
glfwCocoaSetPairPointerPaneCallback(GLFWpairpointerpanefun callback) {
    pane_callback = callback;
}

bool
_glfwCocoaInputTrialVisible(void) {
    return trial_panel != nil && trial_panel.visible;
}

bool
_glfwCocoaInputTrialHasFocus(void) {
    return _glfwCocoaInputTrialVisible() && NSApp.keyWindow == trial_panel;
}

void
_glfwCocoaTrialKeyboard(uint64_t participant, uint16_t key, bool down) {
    NSMutableIndexSet *held = keyboard_activity[@(participant)];
    if (!held) {
        held = [NSMutableIndexSet indexSet];
        keyboard_activity[@(participant)] = held;
        [trial_panel refreshDevices];
    }
    if (down) [held addIndex:key];
    else [held removeIndex:key];
    observed_keyboard = participant;
    trial_view.needsDisplay = YES;
}

NSEvent *
_glfwCocoaFilterPairPointerEvent(NSEvent *event) {
    if (!_glfw.ns.pairProgrammingEnabled) return event;
    _glfwCocoaUpdatePairPointers();
    const NSEventType type = event.type;
    const bool mouse_event = type != NSEventTypeTabletPoint && type != NSEventTypeTabletProximity && type != NSEventTypeScrollWheel;
    const bool proximity = type == NSEventTypeTabletProximity || (mouse_event && event.subtype == NSEventSubtypeTabletProximity);
    const bool tablet = proximity || type == NSEventTypeTabletPoint || (mouse_event && event.subtype == NSEventSubtypeTabletPoint);
    if (tablet && _glfwCocoaInputTrialHasFocus()) {
        const uint64_t tool_id = (uint64_t)event.deviceID;
        NSNumber *tool = @(tool_id);
        if (proximity) {
            if ([event isEnteringProximity]) {
                tablet_present = true;
                observed_tool = tool_id;
                observed_tablet = (uint64_t)event.systemTabletID + 1;
                trial_tablets[tool] = @(observed_tablet);
                tablet_pressure = 0;
            } else {
                if (observed_tool == tool_id) tablet_present = false;
                [trial_tablets removeObjectForKey:tool];
            }
        } else {
            tablet_present = true;
            observed_tool = tool_id;
            observed_tablet = [trial_tablets[tool] unsignedLongLongValue];
            NSPoint pos = event.window == trial_panel ? event.locationInWindow : trial_panel.mouseLocationOutsideOfEventStream;
            tablet_point = NSMakePoint(fmax(0, fmin(1, pos.x / trial_panel.contentView.bounds.size.width)),
                                       fmax(0, fmin(1, pos.y / trial_panel.contentView.bounds.size.height)));
            tablet_pressure = event.pressure;
        }
        [trial_panel updateSelection:nil];
        trial_view.needsDisplay = YES;
    }
    return pointer_overlay && !tablet && event.window == pointer_window->ns.object ? nil : event;
}

@interface InputTrialView : NSView
@end

typedef struct { unsigned usage; const char *label; } TrialKey;

static void
draw_text(NSString *text, NSPoint position, CGFloat size) {
    [text drawAtPoint:position withAttributes:@{
        NSFontAttributeName: [NSFont systemFontOfSize:size], NSForegroundColorAttributeName: NSColor.labelColor
    }];
}

static void
fill_rounded_rect(NSRect rect, CGFloat radius, NSColor *color) {
    [color setFill];
    [[NSBezierPath bezierPathWithRoundedRect:rect xRadius:radius yRadius:radius] fill];
}

static void
draw_keys(const TrialKey *keys, size_t count, CGFloat x, CGFloat y, CGFloat step, NSIndexSet *held) {
    for (size_t i = 0; i < count; i++, x += step) {
        if (!keys[i].label) continue;
        const bool pressed = [held containsIndex:keys[i].usage] ||
            (keys[i].usage == kHIDUsage_KeypadNumLock && [held containsIndex:kHIDUsage_KeyboardClear]);
        fill_rounded_rect(NSMakeRect(x, y, step - 3, 27), 4, pressed ? NSColor.controlAccentColor : NSColor.controlColor);
        NSString *label = [NSString stringWithUTF8String:keys[i].label];
        NSDictionary *attributes = @{
            NSFontAttributeName: [NSFont systemFontOfSize:10],
            NSForegroundColorAttributeName: pressed ? NSColor.whiteColor : NSColor.labelColor
        };
        const CGFloat width = [label sizeWithAttributes:attributes].width;
        [label drawAtPoint:NSMakePoint(x + (step - 3 - width) / 2, y + 7) withAttributes:attributes];
    }
}

#define KEYS(name, ...) static const TrialKey name[] = { __VA_ARGS__ }
#define KEY(usage, label) {kHIDUsage_Keyboard##usage, label}
#define DRAW_KEYS(name, x, y, step) draw_keys(name, sizeof(name) / sizeof(*name), x, y, step, held)

@implementation InputTrialView
- (BOOL)isFlipped { return YES; }

- (void)drawRect:(NSRect)dirtyRect UNUSED {
    NSIndexSet *held = keyboard_activity[@(observed_keyboard)];
    NSString *keyboard = observed_keyboard ? [NSString stringWithFormat:@"Keyboard %llu", (unsigned long long)observed_keyboard] : @"Press a key to identify a keyboard";
    draw_text(keyboard, NSMakePoint(0, 0), 13);

    KEYS(function, KEY(Escape, "Esc"), KEY(F1, "F1"), KEY(F2, "F2"), KEY(F3, "F3"), KEY(F4, "F4"), KEY(F5, "F5"),
        KEY(F6, "F6"), KEY(F7, "F7"), KEY(F8, "F8"), KEY(F9, "F9"), KEY(F10, "F10"), KEY(F11, "F11"),
        KEY(F12, "F12"), KEY(F13, "F13"), KEY(F14, "F14"), KEY(F15, "F15"), KEY(F16, "F16"), KEY(F17, "F17"),
        KEY(F18, "F18"), KEY(F19, "F19"), KEY(F20, "F20"));
    KEYS(digits, KEY(GraveAccentAndTilde, "`"), KEY(1, "1"), KEY(2, "2"), KEY(3, "3"), KEY(4, "4"), KEY(5, "5"),
        KEY(6, "6"), KEY(7, "7"), KEY(8, "8"), KEY(9, "9"), KEY(0, "0"), KEY(Hyphen, "-"), KEY(EqualSign, "="), KEY(DeleteOrBackspace, "⌫"));
    KEYS(top, KEY(Tab, "Tab"), KEY(Q, "Q"), KEY(W, "W"), KEY(E, "E"), KEY(R, "R"), KEY(T, "T"), KEY(Y, "Y"),
        KEY(U, "U"), KEY(I, "I"), KEY(O, "O"), KEY(P, "P"), KEY(OpenBracket, "["), KEY(CloseBracket, "]"), KEY(Backslash, "\\"));
    KEYS(home, KEY(CapsLock, "Caps"), KEY(A, "A"), KEY(S, "S"), KEY(D, "D"), KEY(F, "F"), KEY(G, "G"), KEY(H, "H"),
        KEY(J, "J"), KEY(K, "K"), KEY(L, "L"), KEY(Semicolon, ";"), KEY(Quote, "'"), KEY(ReturnOrEnter, "↩"));
    KEYS(bottom, KEY(LeftShift, "⇧"), KEY(NonUSBackslash, "§"), KEY(Z, "Z"), KEY(X, "X"), KEY(C, "C"), KEY(V, "V"), KEY(B, "B"), KEY(N, "N"),
        KEY(M, "M"), KEY(Comma, ","), KEY(Period, "."), KEY(Slash, "/"), KEY(RightShift, "⇧"));
    KEYS(modifiers, KEY(LeftControl, "⌃"), KEY(LeftAlt, "⌥"), KEY(LeftGUI, "⌘"), KEY(Spacebar, "Space"), KEY(RightGUI, "⌘"), KEY(RightAlt, "⌥"), KEY(RightControl, "⌃"));
    KEYS(navigation, KEY(DeleteForward, "⌦"), KEY(Home, "Home"), KEY(PageUp, "PgUp"));
    KEYS(navigation2, KEY(Insert, "Ins"), KEY(End, "End"), KEY(PageDown, "PgDn"));
    KEYS(arrow_up, KEY(UpArrow, "↑"));
    KEYS(arrows, KEY(LeftArrow, "←"), KEY(DownArrow, "↓"), KEY(RightArrow, "→"));
    static const TrialKey keypad[] = {{kHIDUsage_KeypadNumLock, "Clear"}, {kHIDUsage_KeypadEqualSign, "="}, {kHIDUsage_KeypadSlash, "/"}, {kHIDUsage_KeypadAsterisk, "*"},
        {kHIDUsage_Keypad7, "7"}, {kHIDUsage_Keypad8, "8"}, {kHIDUsage_Keypad9, "9"}, {kHIDUsage_KeypadHyphen, "-"},
        {kHIDUsage_Keypad4, "4"}, {kHIDUsage_Keypad5, "5"}, {kHIDUsage_Keypad6, "6"}, {kHIDUsage_KeypadPlus, "+"},
        {kHIDUsage_Keypad1, "1"}, {kHIDUsage_Keypad2, "2"}, {kHIDUsage_Keypad3, "3"}, {kHIDUsage_KeypadEnter, "↵"},
        {kHIDUsage_Keypad0, "0"}, {kHIDUsage_KeypadPeriod, "."}};

    DRAW_KEYS(function, 0, 22, 36);
    DRAW_KEYS(digits, 0, 56, 34);
    DRAW_KEYS(top, 0, 86, 34);
    DRAW_KEYS(home, 14, 116, 34);
    DRAW_KEYS(bottom, 24, 146, 34);
    DRAW_KEYS(modifiers, 0, 176, 52);
    DRAW_KEYS(navigation, 486, 56, 38);
    DRAW_KEYS(navigation2, 486, 86, 38);
    DRAW_KEYS(arrow_up, 524, 146, 38);
    DRAW_KEYS(arrows, 486, 176, 38);
    for (size_t i = 0; i < sizeof(keypad) / sizeof(*keypad); i += 4)
        draw_keys(keypad + i, i == 16 ? 2 : 4, 608, 56 + 30 * (i / 4), 37, held);

    draw_text(observed_mouse ? [NSString stringWithFormat:@"Mouse %llu", (unsigned long long)observed_mouse.number] : @"Move or click a mouse",
              NSMakePoint(0, 220), 13);
    fill_rounded_rect(NSMakeRect(0, 242, 148, 108), 6, NSColor.controlBackgroundColor);
    fill_rounded_rect(NSMakeRect(158, 246, 52, 75), 20, NSColor.controlColor);
    fill_rounded_rect(NSMakeRect(161, 251, 19, 22), 4, observed_mouse.buttons & 1 ? NSColor.controlAccentColor : NSColor.controlBackgroundColor);
    fill_rounded_rect(NSMakeRect(188, 251, 19, 22), 4, observed_mouse.buttons & 2 ? NSColor.controlAccentColor : NSColor.controlBackgroundColor);
    fill_rounded_rect(NSMakeRect(180, 252, 8, 18), 4, observed_mouse.buttons & 4 ? NSColor.controlAccentColor : NSColor.secondaryLabelColor);
    if (observed_mouse) {
        draw_arrow(observed_mouse, NSMakePoint(4 + observed_mouse.preview.x, 246 + observed_mouse.preview.y));
        for (int button = 3; button <= GLFW_MOUSE_BUTTON_LAST; button++) {
            fill_rounded_rect(NSMakeRect(158 + 12 * (button - 3), 330, 9, 9), 3,
                observed_mouse.buttons & (1u << button) ? NSColor.controlAccentColor : NSColor.controlColor);
        }
    }

    NSString *tablet_status = @"Bring a tablet pen into range";
    if (tablet_present) {
        tablet_status = [NSString stringWithFormat:@"%@ %llu   Pressure %.0f%%", observed_tablet ? @"Tablet" : @"Pen",
            (unsigned long long)(observed_tablet ? observed_tablet : observed_tool), tablet_pressure * 100];
    }
    draw_text(tablet_status, NSMakePoint(248, 220), 13);
    fill_rounded_rect(NSMakeRect(248, 242, 148, 108), 6, NSColor.controlBackgroundColor);
    if (tablet_present) {
        const CGFloat radius = 3 + tablet_pressure * 5;
        const NSPoint p = NSMakePoint(256 + 132 * tablet_point.x, 250 + 92 * (1 - tablet_point.y));
        fill_rounded_rect(NSMakeRect(p.x - radius, p.y - radius, 2 * radius, 2 * radius), radius, NSColor.controlAccentColor);
    }
}
@end

#undef DRAW_KEYS
#undef KEY
#undef KEYS

static void
add_keyboard_choice(uint64_t participant, bool unused, void *context) {
    size_t *used = context;
    if (!unused) (*used)++;
    [keyboard_picker addItemWithTitle:[NSString stringWithFormat:@"Keyboard %llu%@", (unsigned long long)participant,
        unused ? @" (unused)" : @""]];
    keyboard_picker.lastItem.representedObject = @(participant);
}

static uint64_t
selected_keyboard(void) {
    return [keyboard_picker.selectedItem.representedObject unsignedLongLongValue];
}

static PairMouse *
selected_mouse(void) {
    uint64_t number = [mouse_picker.selectedItem.representedObject unsignedLongLongValue];
    for (PairMouse *mouse in mice) if (mouse.number == number) return mouse;
    return nil;
}

static void
pair_mouse(PairMouse *mouse, uint64_t keyboard) {
    if (!mouse || mouse.unused || !_glfwCocoaTrialKeyboardAvailable(keyboard) || mouse.participant == keyboard) return;
    for (PairMouse *other in mice) {
        if (other.participant == keyboard) {
            release_mouse_buttons(other);
            other.participant = mouse.participant;
            break;
        }
    }
    release_mouse_buttons(mouse);
    mouse.participant = keyboard;
}

static void
set_mouse_unused(PairMouse *mouse, bool unused) {
    mouse.unused = unused;
    if (unused) { release_mouse_buttons(mouse); mouse.participant = 0; }
}

static NSString *
matching_status(size_t keyboards, size_t used_mice, size_t pairs) {
    if (!keyboards && !used_mice) return @"No devices in use. Press a key or move a mouse to find more devices.";
    if (pairs == keyboards && pairs == used_mice)
        return [NSString stringWithFormat:@"All devices in use are matched (%zu %@).", pairs, pairs == 1 ? @"pair" : @"pairs"];
    const size_t unmatched_keyboards = keyboards - pairs, unmatched_mice = used_mice - pairs;
    return [NSString stringWithFormat:@"Still to match   %zu %@ and %zu %@", unmatched_keyboards,
        unmatched_keyboards == 1 ? @"keyboard" : @"keyboards", unmatched_mice, unmatched_mice == 1 ? @"mouse" : @"mice"];
}

static void
select_choice(NSPopUpButton *picker, NSNumber *choice) {
    const NSInteger index = [picker.menu indexOfItemWithRepresentedObject:choice];
    if (index >= 0) [picker selectItemAtIndex:index];
}

static void
step_choice(NSPopUpButton *picker, NSInteger increment) {
    const NSInteger count = picker.numberOfItems;
    if (count) [picker selectItemAtIndex:(picker.indexOfSelectedItem + count + increment) % count];
}

@implementation InputTrialPanel
- (void)updateSelection:(id)sender UNUSED {
    const uint64_t keyboard = selected_keyboard();
    PairMouse *mouse = selected_mouse();
    const bool keyboard_available = _glfwCocoaTrialKeyboardAvailable(keyboard);
    unused_keyboard_checkbox.enabled = keyboard != 0;
    unused_keyboard_checkbox.state = keyboard && !keyboard_available ? NSControlStateValueOn : NSControlStateValueOff;
    unused_mouse_checkbox.enabled = mouse != nil;
    unused_mouse_checkbox.state = mouse.unused ? NSControlStateValueOn : NSControlStateValueOff;
    pair_button.enabled = keyboard_available && mouse && !mouse.unused && mouse.participant != keyboard;
    pair_tablet.enabled = observed_tablet && keyboard_available;
    pair_tablet.title = _glfwCocoaTabletParticipant(observed_tablet) == keyboard && keyboard ? @"Unpair tablet" : @"Pair tablet";
    unpair_button.enabled = mouse.participant != 0;
}

- (void)refreshDevices {
    NSNumber *keyboard = [keyboard_picker.selectedItem.representedObject retain];
    NSNumber *mouse_number = [mouse_picker.selectedItem.representedObject retain];
    size_t keyboards = 0, used_mice = 0, pairs = 0;
    [keyboard_picker removeAllItems];
    _glfwCocoaVisitTrialKeyboards(add_keyboard_choice, &keyboards);
    if (!keyboard_picker.numberOfItems) [keyboard_picker addItemWithTitle:@"Press a key"];
    else if (keyboard) select_choice(keyboard_picker, keyboard);
    [keyboard release];
    [mouse_picker removeAllItems];
    for (PairMouse *mouse in mice) {
        if (!mouse.unused) used_mice++;
        if (mouse.participant) pairs++;
        NSString *title = mouse.participant ?
            [NSString stringWithFormat:@"Mouse %llu → Keyboard %llu", (unsigned long long)mouse.number, (unsigned long long)mouse.participant] :
            [NSString stringWithFormat:@"Mouse %llu%@", (unsigned long long)mouse.number, mouse.unused ? @" (unused)" : @""];
        [mouse_picker addItemWithTitle:title];
        mouse_picker.lastItem.representedObject = @(mouse.number);
    }
    if (!mouse_picker.numberOfItems) [mouse_picker addItemWithTitle:@"Move a mouse"];
    else if (mouse_number) select_choice(mouse_picker, mouse_number);
    [mouse_number release];
    pairing_status.stringValue = matching_status(keyboards, used_mice, pairs);
    [self updateSelection:nil];
}

- (void)pairTablet:(id)sender UNUSED {
    uint64_t keyboard = selected_keyboard();
    if (!observed_tablet || !_glfwCocoaTrialKeyboardAvailable(keyboard)) return;
    if (!tablet_participants) tablet_participants = [[NSMutableDictionary alloc] init];
    if (_glfwCocoaTabletParticipant(observed_tablet) == keyboard)
        [tablet_participants removeObjectForKey:@(observed_tablet)];
    else tablet_participants[@(observed_tablet)] = @(keyboard);
    [self refreshDevices];
}

- (void)pairSelected:(id)sender UNUSED {
    if (!pair_button.enabled) return;
    pair_mouse(selected_mouse(), selected_keyboard());
    [self refreshDevices];
}

- (void)unpairSelected:(id)sender UNUSED {
    PairMouse *mouse = selected_mouse();
    if (!mouse.participant) return;
    release_mouse_buttons(mouse);
    mouse.participant = 0;
    [self refreshDevices];
}

- (void)setSelectedKeyboardUnused:(NSButton *)sender {
    _glfwCocoaSetTrialKeyboardUnused(selected_keyboard(), sender.state == NSControlStateValueOn);
    [self refreshDevices];
}

- (void)setSelectedMouseUnused:(NSButton *)sender {
    set_mouse_unused(selected_mouse(), sender.state == NSControlStateValueOn);
    [self refreshDevices];
}

- (void)sendEvent:(NSEvent *)event {
    const NSEventModifierFlags mods = event.modifierFlags & (NSEventModifierFlagCommand | NSEventModifierFlagControl | NSEventModifierFlagOption | NSEventModifierFlagShift);
    if (event.type == NSEventTypeKeyDown && mods == NSEventModifierFlagOption) {
        if (event.keyCode == kVK_ANSI_K || event.keyCode == kVK_ANSI_M) {
            if (!event.isARepeat) [event.keyCode == kVK_ANSI_K ? unused_keyboard_checkbox : unused_mouse_checkbox performClick:nil];
            return;
        }
    }
    if (event.type == NSEventTypeKeyDown && !mods) {
        switch (event.keyCode) {
            case kVK_LeftArrow: step_choice(keyboard_picker, -1); [self updateSelection:nil]; return;
            case kVK_RightArrow: step_choice(keyboard_picker, 1); [self updateSelection:nil]; return;
            case kVK_UpArrow: step_choice(mouse_picker, -1); [self updateSelection:nil]; return;
            case kVK_DownArrow: step_choice(mouse_picker, 1); [self updateSelection:nil]; return;
            case kVK_Return: case kVK_ANSI_KeypadEnter: [self pairSelected:nil]; return;
            case kVK_Delete: case kVK_ForwardDelete: [self unpairSelected:nil]; return;
        }
    }
    [super sendEvent:event];
}

- (void)windowDidResignKey:(NSNotification *)notification UNUSED {
    [keyboard_activity removeAllObjects];
    [trial_tablets removeAllObjects];
    for (PairMouse *mouse in mice) mouse.buttons = 0;
    tablet_present = false;
    trial_view.needsDisplay = YES;
}
@end

static void
make_trial_panel(void) {
    trial_panel = [[InputTrialPanel alloc] initWithContentRect:NSMakeRect(0, 0, 792, 512)
        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable backing:NSBackingStoreBuffered defer:NO];
    trial_panel.title = @"Pair Programming Input Trial";
    trial_panel.releasedWhenClosed = NO;
    trial_panel.collectionBehavior = NSWindowCollectionBehaviorFullScreenAuxiliary | NSWindowCollectionBehaviorMoveToActiveSpace;
    trial_panel.delegate = trial_panel;
    NSView *content = trial_panel.contentView;
    trial_view = [[[InputTrialView alloc] initWithFrame:NSMakeRect(18, 138, 756, 350)] autorelease];
    [content addSubview:trial_view];
    keyboard_picker = [[[NSPopUpButton alloc] initWithFrame:NSMakeRect(18, 102, 176, 28) pullsDown:NO] autorelease];
    mouse_picker = [[[NSPopUpButton alloc] initWithFrame:NSMakeRect(202, 102, 242, 28) pullsDown:NO] autorelease];
    keyboard_picker.toolTip = @"Choose a keyboard (Left or Right)";
    mouse_picker.toolTip = @"Choose a mouse (Up or Down)";
    keyboard_picker.target = mouse_picker.target = trial_panel;
    keyboard_picker.action = mouse_picker.action = @selector(updateSelection:);
    [content addSubview:keyboard_picker];
    [content addSubview:mouse_picker];

    unused_keyboard_checkbox = [NSButton checkboxWithTitle:@"Unused keyboard (⌥K)" target:trial_panel action:@selector(setSelectedKeyboardUnused:)];
    unused_keyboard_checkbox.frame = NSMakeRect(18, 72, 176, 24);
    [content addSubview:unused_keyboard_checkbox];
    unused_mouse_checkbox = [NSButton checkboxWithTitle:@"Unused mouse (⌥M)" target:trial_panel action:@selector(setSelectedMouseUnused:)];
    unused_mouse_checkbox.frame = NSMakeRect(202, 72, 242, 24);
    [content addSubview:unused_mouse_checkbox];

    pair_button = [NSButton buttonWithTitle:@"Pair" target:trial_panel action:@selector(pairSelected:)];
    pair_button.frame = NSMakeRect(450, 102, 76, 28);
    [content addSubview:pair_button];
    unpair_button = [NSButton buttonWithTitle:@"Unpair" target:trial_panel action:@selector(unpairSelected:)];
    unpair_button.frame = NSMakeRect(528, 102, 88, 28);
    [content addSubview:unpair_button];
    pair_tablet = [NSButton buttonWithTitle:@"Pair tablet" target:trial_panel action:@selector(pairTablet:)];
    pair_tablet.frame = NSMakeRect(624, 102, 144, 28);
    [content addSubview:pair_tablet];
    NSTextField *instructions = [NSTextField labelWithString:@"← → keyboard     ↑ ↓ mouse     Return pairs     Delete unpairs     Esc closes"];
    instructions.frame = NSMakeRect(18, 43, 756, 20);
    [content addSubview:instructions];
    pairing_status = [NSTextField labelWithString:@""];
    pairing_status.frame = NSMakeRect(18, 18, 756, 20);
    [content addSubview:pairing_status];
    [trial_panel center];
}

static const char *
toggle_trial(void) {
    if (!_glfw.ns.pairProgrammingEnabled) return "Turn on Pair Programming to open Input Trial.";
    if (_glfwCocoaInputTrialVisible()) {
        [trial_panel close];
        return NULL;
    }
    if (IsSecureEventInputEnabled()) return "Turn off Secure Keyboard Entry to use Input Trial.";
    const char *error = _glfwCocoaStartPairingHID(true);
    if (error) return error;
    _glfwCocoaSuspendPairPointers();
    _glfwCocoaSuspendKeyboardDevices();
    if (!keyboard_activity) keyboard_activity = [[NSMutableDictionary alloc] init];
    if (!trial_tablets) trial_tablets = [[NSMutableDictionary alloc] init];
    if (!trial_panel) make_trial_panel();
    [trial_panel makeKeyAndOrderFront:nil];
    [trial_panel refreshDevices];
    return NULL;
}

GLFWAPI void
glfwCocoaToggleInputTrial(void) {
    const char *error = toggle_trial();
    if (!error) return;
    NSAlert *alert = [[[NSAlert alloc] init] autorelease];
    alert.messageText = @"Pair Programming Input Trial";
    alert.informativeText = [NSString stringWithUTF8String:error];
    if (NSApp.keyWindow) [alert beginSheetModalForWindow:NSApp.keyWindow completionHandler:nil];
    else [alert runModal];
}

void
_glfwCocoaClosePairing(void) {
    _glfwCocoaSuspendPairPointers();
    [trial_panel close];
    [trial_panel release];
    trial_panel = nil;
    trial_view = nil;
    keyboard_picker = mouse_picker = nil;
    unused_keyboard_checkbox = unused_mouse_checkbox = pair_button = unpair_button = nil;
    pairing_status = nil;
    observed_mouse = nil;
    observed_keyboard = observed_tablet = observed_tool = 0;
    tablet_present = false;
    [keyboard_activity release];
    keyboard_activity = nil;
    [trial_tablets release];
    trial_tablets = nil;
    [tablet_participants release];
    tablet_participants = nil;
    pair_tablet = nil;
    [mice release];
    mice = nil;
    next_mouse = 0;
}
