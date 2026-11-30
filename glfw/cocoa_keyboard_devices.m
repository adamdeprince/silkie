/*
 * Copyright (C) 2026 Silkie contributors
 * Distributed under the terms of the GPL3 license.
 */

#include "internal.h"
#include <IOKit/hid/IOHIDManager.h>
#include <IOKit/hid/IOHIDUsageTables.h>

// Values are one greater than the Carbon virtual key so zero means unmapped.
// USB keyboard usages through the eight modifiers fit in this table.
#define K(usage, vk) [kHIDUsage_Keyboard##usage] = 1 + kVK_##vk
static const uint16_t virtual_keys[kHIDUsage_KeyboardRightGUI + 1] = {
    K(A, ANSI_A), K(B, ANSI_B), K(C, ANSI_C), K(D, ANSI_D), K(E, ANSI_E), K(F, ANSI_F), K(G, ANSI_G), K(H, ANSI_H),
    K(I, ANSI_I), K(J, ANSI_J), K(K, ANSI_K), K(L, ANSI_L), K(M, ANSI_M), K(N, ANSI_N), K(O, ANSI_O), K(P, ANSI_P),
    K(Q, ANSI_Q), K(R, ANSI_R), K(S, ANSI_S), K(T, ANSI_T), K(U, ANSI_U), K(V, ANSI_V), K(W, ANSI_W), K(X, ANSI_X),
    K(Y, ANSI_Y), K(Z, ANSI_Z),
    K(1, ANSI_1), K(2, ANSI_2), K(3, ANSI_3), K(4, ANSI_4), K(5, ANSI_5),
    K(6, ANSI_6), K(7, ANSI_7), K(8, ANSI_8), K(9, ANSI_9), K(0, ANSI_0),
    K(ReturnOrEnter, Return), K(Escape, Escape), K(DeleteOrBackspace, Delete), K(Tab, Tab), K(Spacebar, Space),
    K(Hyphen, ANSI_Minus), K(EqualSign, ANSI_Equal), K(OpenBracket, ANSI_LeftBracket), K(CloseBracket, ANSI_RightBracket),
    K(Backslash, ANSI_Backslash), K(NonUSPound, ANSI_Backslash), K(Semicolon, ANSI_Semicolon),
    K(Quote, ANSI_Quote), K(GraveAccentAndTilde, ANSI_Grave), K(Comma, ANSI_Comma), K(Period, ANSI_Period),
    K(Slash, ANSI_Slash), K(CapsLock, CapsLock), K(NonUSBackslash, ISO_Section),
    K(F1, F1), K(F2, F2), K(F3, F3), K(F4, F4), K(F5, F5), K(F6, F6), K(F7, F7), K(F8, F8), K(F9, F9),
    K(F10, F10), K(F11, F11), K(F12, F12), K(F13, F13), K(F14, F14), K(F15, F15), K(F16, F16),
    K(F17, F17), K(F18, F18), K(F19, F19), K(F20, F20),
    K(Insert, Help), K(Home, Home), K(PageUp, PageUp), K(DeleteForward, ForwardDelete), K(End, End),
    K(PageDown, PageDown), K(RightArrow, RightArrow), K(LeftArrow, LeftArrow), K(DownArrow, DownArrow), K(UpArrow, UpArrow),
    K(Application, ContextualMenu),
    K(Clear, ANSI_KeypadClear),
    K(LeftControl, Control), K(LeftShift, Shift), K(LeftAlt, Option), K(LeftGUI, Command),
    K(RightControl, RightControl), K(RightShift, RightShift), K(RightAlt, RightOption), K(RightGUI, RightCommand),
#undef K
#define K(usage, vk) [kHIDUsage_Keypad##usage] = 1 + kVK_ANSI_Keypad##vk
    K(NumLock, Clear), K(Slash, Divide), K(Asterisk, Multiply), K(Hyphen, Minus), K(Plus, Plus), K(Enter, Enter),
    K(0, 0), K(1, 1), K(2, 2), K(3, 3), K(4, 4), K(5, 5), K(6, 6), K(7, 7), K(8, 8), K(9, 9),
    K(Period, Decimal), K(EqualSign, Equals),
#undef K
};

typedef struct KeyboardDevice {
    struct KeyboardDevice *next;
    IOHIDDeviceRef handle;
    uint64_t target, participant;
    // One held state for each of the USB usages in virtual_keys.
    bool held[arraysz(virtual_keys)], caps_lock, enrolled, unused;
    UInt32 dead_key_state;
    NSTimer *repeat;
    uint32_t repeat_usage;
} KeyboardDevice;

static IOHIDManagerRef manager;
static KeyboardDevice *devices;
static GLFWkeyboarddevicefun deliver;
static uint64_t pending_target, next_participant;

bool
_glfwCocoaCapturingKeyboardDevices(void) {
    // An enrolled keyboard without a target must stay muted even if every target was unchecked.
    if (!_glfw.ns.pairProgrammingEnabled || !manager || !NSApp.active || IsSecureEventInputEnabled()) return false;
    bool capture = pending_target != 0;
    for (const KeyboardDevice *d = devices; d && !capture; d = d->next) capture = d->enrolled || d->unused;
    if (!capture) return false;
    NSWindow *key_window = NSApp.keyWindow;
    if (!key_window || key_window.attachedSheet || [key_window.firstResponder isKindOfClass:[NSText class]]) return false;
    for (_GLFWwindow *w = _glfw.windowListHead; w; w = w->next) {
        if (w->ns.object == key_window) return true;
    }
    return false;
}

static void
cancel_repeat(KeyboardDevice *d) {
    [d->repeat invalidate];
    [d->repeat release];
    d->repeat = nil;
}

static NSUInteger
key_flags(const KeyboardDevice *d) {
    static const NSEventModifierFlags modifiers[] = {
        NSEventModifierFlagControl, NSEventModifierFlagShift, NSEventModifierFlagOption, NSEventModifierFlagCommand,
    };
    NSUInteger result = d->caps_lock ? NSEventModifierFlagCapsLock : 0;
    for (size_t i = 0; i < arraysz(modifiers); i++) {
        if (d->held[kHIDUsage_KeyboardLeftControl + i] || d->held[kHIDUsage_KeyboardRightControl + i]) result |= modifiers[i];
    }
    if (d->held[kHIDUsage_KeyboardLeftAlt]) result |= NX_DEVICELALTKEYMASK;
    if (d->held[kHIDUsage_KeyboardRightAlt]) result |= NX_DEVICERALTKEYMASK;
    return result;
}

NSUInteger
_glfwCocoaPairPointerFlags(uint64_t participant) {
    if (participant) {
        for (const KeyboardDevice *d = devices; d; d = d->next)
            if (d->participant == participant && d->enrolled) return key_flags(d);
        return 0;
    }
    return NSEvent.modifierFlags;
}

static void
emit_key(KeyboardDevice *d, uint32_t usage, int action) {
    _glfwCocoaTranslateKeyboardDeviceKey(
        virtual_keys[usage] - 1, key_flags(d), &d->dead_key_state, action, d->target, d->participant, deliver);
}

static void
clear_held_keys(KeyboardDevice *d) {
    cancel_repeat(d);
    if (d->target) {
        for (size_t i = 0; i < arraysz(d->held); i++) {
            if (d->held[i]) {
                d->held[i] = false;
                emit_key(d, (uint32_t)i, GLFW_RELEASE);
            }
        }
    }
    memset(d->held, 0, sizeof(d->held));
    d->dead_key_state = 0;
}

void
_glfwCocoaSuspendKeyboardDevices(void) {
    for (KeyboardDevice *d = devices; d; d = d->next) clear_held_keys(d);
}

static void
unassign(KeyboardDevice *d) {
    clear_held_keys(d);
    if (d->target) deliver(d->target, d->participant, NULL, false);
    d->target = 0;
}

static bool
set_keyboard_target(KeyboardDevice *d, uint64_t target) {
    if (target && d->unused) return false;
    if (d->target == target) return true;
    unassign(d);
    if (target && !deliver(target, d->participant, NULL, true)) return false;
    d->target = target;
    if (target) d->enrolled = true;
    return true;
}

static void
free_device(KeyboardDevice *d) {
    unassign(d);
    CFRelease(d->handle);
    free(d);
}

static void
device_removed(void *context UNUSED, IOReturn result UNUSED, void *sender UNUSED, IOHIDDeviceRef device) {
    for (KeyboardDevice **p = &devices; *p; p = &(*p)->next) {
        if (CFEqual((*p)->handle, device)) {
            KeyboardDevice *d = *p;
            *p = d->next;
            _glfwCocoaPairingDeviceRemoved(device, d->participant);
            free_device(d);
            return;
        }
    }
    _glfwCocoaPairingDeviceRemoved(device, 0);
}

static void
start_repeat(KeyboardDevice *d, uint32_t usage) {
    cancel_repeat(d);
    const NSTimeInterval delay = NSEvent.keyRepeatDelay, interval = NSEvent.keyRepeatInterval;
    if (delay <= 0 || interval <= 0) return;
    d->repeat_usage = usage;
    d->repeat = [[NSTimer timerWithTimeInterval:interval repeats:YES block:^(NSTimer *timer UNUSED) {
        if (!_glfwCocoaCapturingKeyboardDevices()) {
            clear_held_keys(d);
            return;
        }
        emit_key(d, usage, GLFW_REPEAT);
    }] retain];
    d->repeat.fireDate = [NSDate dateWithTimeIntervalSinceNow:delay];
    [[NSRunLoop mainRunLoop] addTimer:d->repeat forMode:NSDefaultRunLoopMode];
}

static KeyboardDevice *
find_keyboard(IOHIDDeviceRef handle, bool create) {
    KeyboardDevice **link = &devices;
    while (*link && !CFEqual((*link)->handle, handle)) link = &(*link)->next;
    KeyboardDevice *d = *link;
    if (!d && create) {
        if (next_participant == UINT64_MAX || !(d = calloc(1, sizeof(*d)))) {
            _glfwInputError(GLFW_OUT_OF_MEMORY, "Cocoa: Could not identify the keyboard");
            return NULL;
        }
        *link = d;
        d->handle = (IOHIDDeviceRef)CFRetain(handle);
        d->participant = ++next_participant;
    }
    return d;
}

static void
handle_device_key(IOHIDDeviceRef handle, uint32_t usage, bool down) {
    const bool modifier = usage >= kHIDUsage_KeyboardLeftControl || usage == kHIDUsage_KeyboardCapsLock;
    KeyboardDevice *d = find_keyboard(handle, pending_target && down && !modifier);
    if (!d) {
        if (down && !modifier) pending_target = 0;
        return;
    }
    if (d->unused) return;
    const NSUInteger trial_mods = NSEventModifierFlagControl | NSEventModifierFlagOption | NSEventModifierFlagShift;
    if (usage == kHIDUsage_KeyboardI && ((key_flags(d) | [NSEvent modifierFlags]) &
        (trial_mods | NSEventModifierFlagCommand)) == trial_mods) return;
    if (pending_target && down && !modifier && !d->held[usage]) {
        set_keyboard_target(d, pending_target);
        pending_target = 0;
        return;  // The enrollment key is not an input for either pane.
    }
    if (!d->target || d->held[usage] == down) return;
    d->held[usage] = down;
    if (usage == kHIDUsage_KeyboardCapsLock && down) d->caps_lock = !d->caps_lock;
    emit_key(d, usage, down ? GLFW_PRESS : GLFW_RELEASE);
    if (!down && d->repeat && usage == d->repeat_usage) cancel_repeat(d);
    if (down && !modifier && (usage < kHIDUsage_KeyboardF1 || usage >= kHIDUsage_KeyboardDeleteForward)) start_repeat(d, usage);
}

static void
keyboard_value(void *context UNUSED, IOReturn result, void *sender UNUSED, IOHIDValueRef value) {
    if (result != kIOReturnSuccess || !NSApp.active || IsSecureEventInputEnabled()) return;
    const bool trial = _glfwCocoaInputTrialHasFocus();
    const bool keyboards = _glfwCocoaCapturingKeyboardDevices();
    IOHIDElementRef element = IOHIDValueGetElement(value);
    IOHIDDeviceRef device = IOHIDElementGetDevice(element);
    if (!device) return;
    const uint32_t page = IOHIDElementGetUsagePage(element);
    if (page != kHIDPage_KeyboardOrKeypad) {
        if ((trial || _glfwCocoaPairPointersEligible()) &&
            IOHIDDeviceConformsTo(device, kHIDPage_GenericDesktop, kHIDUsage_GD_Mouse))
            _glfwCocoaPairingMouseValue(device, element, IOHIDValueGetIntegerValue(value));
        return;
    }
    const uint32_t usage = IOHIDElementGetUsage(element);
    const bool down = IOHIDValueGetIntegerValue(value) != 0;
    if (trial) {
        if (usage < kHIDUsage_KeyboardA || usage > UINT16_MAX) return;
        KeyboardDevice *d = find_keyboard(device, down);
        if (d) _glfwCocoaTrialKeyboard(d->participant, (uint16_t)usage, down);
        return;
    }
    if (!keyboards) _glfwCocoaSuspendKeyboardDevices();
    else if (usage < arraysz(virtual_keys) && virtual_keys[usage]) handle_device_key(device, usage, down);
}

const char *
_glfwCocoaStartPairingHID(bool request_permission) {
    if (IsSecureEventInputEnabled()) return "Turn off Secure Keyboard Entry before opening input devices.";
    if (!manager) {
        if (!CGPreflightListenEventAccess() && !(request_permission && CGRequestListenEventAccess()))
            return "Allow Silkie under System Settings → Privacy & Security → Input Monitoring, then try again.";
        manager = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
        if (!manager) return "Could not create the HID device manager.";
        NSDictionary *keyboard = @{@(kIOHIDDeviceUsagePageKey): @(kHIDPage_GenericDesktop), @(kIOHIDDeviceUsageKey): @(kHIDUsage_GD_Keyboard)};
        NSDictionary *mouse = @{@(kIOHIDDeviceUsagePageKey): @(kHIDPage_GenericDesktop), @(kIOHIDDeviceUsageKey): @(kHIDUsage_GD_Mouse)};
        IOHIDManagerSetDeviceMatchingMultiple(manager, (CFArrayRef)@[keyboard, mouse]);
        IOHIDManagerRegisterInputValueCallback(manager, keyboard_value, NULL);
        IOHIDManagerRegisterDeviceRemovalCallback(manager, device_removed, NULL);
        if (IOHIDManagerOpen(manager, kIOHIDOptionsTypeNone) != kIOReturnSuccess) {
            CFRelease(manager);
            manager = NULL;
            return "Could not open the HID input devices.";
        }
        IOHIDManagerScheduleWithRunLoop(manager, CFRunLoopGetMain(), kCFRunLoopDefaultMode);
    }
    return NULL;
}

GLFWAPI const char*
glfwCocoaAssignKeyboardDevice(uint64_t target, GLFWkeyboarddevicefun callback) {
    if (!_glfw.ns.pairProgrammingEnabled) return "Turn on Pair Programming in the Shell menu before assigning a keyboard.";
    const char *error = _glfwCocoaStartPairingHID(true);
    if (error) return error;
    deliver = callback;
    pending_target = target;
    return NULL;
}

GLFWAPI void
glfwCocoaForgetKeyboardTarget(uint64_t target) {
    if (pending_target == target) pending_target = 0;
    for (KeyboardDevice *d = devices; d; d = d->next) if (d->target == target) unassign(d);
}

GLFWAPI void
glfwCocoaVisitKeyboardFocus(GLFWkeyboardfocusfun callback, void *context) {
    if (!_glfw.ns.pairProgrammingEnabled) return;
    for (const KeyboardDevice *d = devices; d; d = d->next)
        if (d->enrolled && !d->unused) callback(d->participant, d->target, context);
}

void
_glfwCocoaVisitTrialKeyboards(_GLFWtrialkeyboardfun callback, void *context) {
    for (const KeyboardDevice *d = devices; d; d = d->next) callback(d->participant, d->unused, context);
}

static KeyboardDevice *
keyboard_for_participant(uint64_t participant) {
    for (KeyboardDevice *d = devices; d; d = d->next) if (d->participant == participant) return d;
    return NULL;
}

bool
_glfwCocoaTrialKeyboardAvailable(uint64_t participant) {
    const KeyboardDevice *d = keyboard_for_participant(participant);
    return d && !d->unused;
}

void
_glfwCocoaSetTrialKeyboardUnused(uint64_t participant, bool unused) {
    KeyboardDevice *d = keyboard_for_participant(participant);
    if (!d || d->unused == unused) return;
    d->unused = unused;
    if (unused) {
        unassign(d);
        _glfwCocoaUnpairKeyboard(participant);
    }
}

GLFWAPI bool
glfwCocoaSetPairedKeyboardPane(uint64_t participant, uint64_t target, GLFWkeyboarddevicefun callback) {
    if (!_glfw.ns.pairProgrammingEnabled || !target) return false;
    KeyboardDevice *d = keyboard_for_participant(participant);
    if (!d || d->unused) return false;
    deliver = callback;
    if (!set_keyboard_target(d, target)) return false;
    pending_target = 0;
    return true;
}

GLFWAPI bool
glfwCocoaToggleKeyboardFocus(uint64_t participant, uint64_t target) {
    if (!_glfw.ns.pairProgrammingEnabled || !target) return false;
    KeyboardDevice *d = keyboard_for_participant(participant);
    if (!d || !set_keyboard_target(d, d->target == target ? 0 : target)) return false;
    pending_target = 0;
    return true;
}

GLFWAPI void
glfwCocoaReportKeyboardParticipants(uint64_t target) {
    for (KeyboardDevice *d = devices; d; d = d->next) {
        if (d->target == target) deliver(target, d->participant, NULL, true);
    }
}

GLFWAPI void
glfwCocoaStopKeyboardDevices(void) {
    _glfwCocoaClosePairing();
    if (manager) {
        IOHIDManagerUnscheduleFromRunLoop(manager, CFRunLoopGetMain(), kCFRunLoopDefaultMode);
        IOHIDManagerClose(manager, kIOHIDOptionsTypeNone);
        CFRelease(manager);
        manager = NULL;
    }
    pending_target = 0;
    while (devices) {
        KeyboardDevice *d = devices;
        devices = d->next;
        free_device(d);
    }
    deliver = NULL;
}

GLFWAPI bool
glfwCocoaPairProgrammingEnabled(void) {
    return _glfw.ns.pairProgrammingEnabled;
}

GLFWAPI void
glfwCocoaSetPairProgrammingEnabled(bool enabled) {
    _glfw.ns.pairProgrammingEnabled = enabled;
    if (!enabled) glfwCocoaStopKeyboardDevices();
    else _glfwCocoaUpdatePairPointers();
}
